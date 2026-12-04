"""Translate analysed x86-32 functions into C.

Each guest function becomes `void g_XXXXXXXX(Cpu *c)`. Instructions become C statements
over the `Cpu` state and guest memory (see runtime/cpu.h). Branches inside a function are
`goto`; transfers to another function's start are direct C calls; everything else goes
through the runtime's dispatch (`call_indirect`, `jump_indirect`).
"""

from __future__ import annotations

import capstone
from capstone import x86 as X

REG32 = ("eax", "ecx", "edx", "ebx", "esp", "ebp", "esi", "edi")
REG16 = {"ax": "eax", "cx": "ecx", "dx": "edx", "bx": "ebx", "sp": "esp", "bp": "ebp", "si": "esi", "di": "edi"}
REG8_LO = {"al": "eax", "cl": "ecx", "dl": "edx", "bl": "ebx"}
REG8_HI = {"ah": "eax", "ch": "ecx", "dh": "edx", "bh": "ebx"}
UTYPE = {1: "uint8_t", 2: "uint16_t", 4: "uint32_t", 8: "uint64_t"}
STYPE = {1: "int8_t", 2: "int16_t", 4: "int32_t", 8: "int64_t"}
BITS = {1: 8, 2: 16, 4: 32}

CONDITIONS = {
    "o": "c->of", "no": "!c->of",
    "b": "c->cf", "ae": "!c->cf",
    "e": "c->zf", "ne": "!c->zf",
    "be": "(c->cf || c->zf)", "a": "(!c->cf && !c->zf)",
    "s": "c->sf", "ns": "!c->sf",
    "p": "PF(c)", "np": "!PF(c)",
    "l": "(c->sf != c->of)", "ge": "(c->sf == c->of)",
    "le": "(c->zf || c->sf != c->of)", "g": "(!c->zf && c->sf == c->of)",
}

TERMINATORS = {"jmp", "ret", "retf", "iret", "iretd", "hlt", "ud2", "int3"}

STRING_OPS = {"movs", "stos", "lods", "scas", "cmps"}

# MMX operations that combine two 64-bit operands lane by lane (runtime/mmx.h: mmx_<name>).
MMX_BINARY = {
    "paddb", "paddw", "paddd", "paddq", "psubb", "psubw", "psubd", "psubq",
    "paddsb", "paddsw", "psubsb", "psubsw", "paddusb", "paddusw", "psubusb", "psubusw",
    "pmullw", "pmulhw", "pmaddwd",
    "pcmpeqb", "pcmpeqw", "pcmpeqd", "pcmpgtb", "pcmpgtw", "pcmpgtd",
    "packsswb", "packssdw", "packuswb",
    "punpcklbw", "punpcklwd", "punpckldq", "punpckhbw", "punpckhwd", "punpckhdq",
}
MMX_SHIFTS = {"psllw", "pslld", "psllq", "psrlw", "psrld", "psrlq", "psraw", "psrad"}
MMX_LOGIC = {"pand": "{a} & {b}", "pandn": "~{a} & {b}", "por": "{a} | {b}", "pxor": "{a} ^ {b}"}
MMX_OPS = MMX_BINARY | MMX_SHIFTS | set(MMX_LOGIC) | {"emms"}


class Unsupported(Exception):
    pass


def fn_name(addr: int) -> str:
    return f"g_{addr:08x}"


class Program:
    """What the translator knows about the whole image."""

    def __init__(self, pe, functions: dict, jump_tables: dict[int, list[int]] | None = None):
        self.pe = pe
        self.base = pe.image_base
        self.functions = functions                      # start -> analysed Function
        self.entries = set(functions)
        self.jump_tables = jump_tables or {}
        self.md = capstone.Cs(capstone.CS_ARCH_X86, capstone.CS_MODE_32)
        self.md.detail = True

    def decode_at(self, addr: int):
        code = self.pe.read(addr - self.base, 16)
        return next(self.md.disasm(code, addr, count=1), None)


class FunctionTranslator:
    def __init__(self, program: Program, start: int, instruction_addrs: list[int]):
        self.p = program
        self.start = start
        self.addrs = sorted(set(instruction_addrs))
        self.addr_set = set(self.addrs)
        self.labels: set[int] = set()
        self.cur = start
        self.unsupported: list[str] = []

    # ------------------------------------------------------------ operands

    def reg(self, name: str) -> str:
        if name in REG32:
            return f"c->{name}"
        if name in REG16:
            return f"((uint16_t)c->{REG16[name]})"
        if name in REG8_LO:
            return f"((uint8_t)c->{REG8_LO[name]})"
        if name in REG8_HI:
            return f"((uint8_t)(c->{REG8_HI[name]} >> 8))"
        raise Unsupported(f"register {name}")

    def set_reg(self, name: str, value: str) -> str:
        if name in REG32:
            return f"c->{name} = (uint32_t)({value});"
        if name in REG16:
            r = REG16[name]
            return f"c->{r} = (c->{r} & 0xffff0000u) | (uint16_t)({value});"
        if name in REG8_LO:
            r = REG8_LO[name]
            return f"c->{r} = (c->{r} & 0xffffff00u) | (uint8_t)({value});"
        if name in REG8_HI:
            r = REG8_HI[name]
            return f"c->{r} = (c->{r} & 0xffff00ffu) | ((uint32_t)(uint8_t)({value}) << 8);"
        raise Unsupported(f"register write {name}")

    def address(self, ins, op) -> str:
        m = op.mem
        terms = []
        if m.base:
            terms.append(self.reg(ins.reg_name(m.base)))
        if m.index:
            idx = self.reg(ins.reg_name(m.index))
            terms.append(idx if m.scale == 1 else f"{idx} * {m.scale}u")
        if m.disp or not terms:
            terms.append(f"0x{m.disp & 0xffffffff:x}u")
        if m.segment and ins.reg_name(m.segment) == "fs":
            terms.append("c->fs_base")
        return "(uint32_t)(" + " + ".join(terms) + ")"

    def load(self, ins, op, size: int | None = None) -> str:
        size = size or op.size
        if op.type == X.X86_OP_REG:
            return self.reg(ins.reg_name(op.reg))
        if op.type == X.X86_OP_IMM:
            return f"(({UTYPE[size]})0x{op.imm & ((1 << (8 * size)) - 1):x}u)"
        if op.type == X.X86_OP_MEM:
            return f"R{BITS[size]}({self.address(ins, op)})"
        raise Unsupported("operand kind")

    def store(self, ins, op, value: str, size: int | None = None) -> str:
        size = size or op.size
        if op.type == X.X86_OP_REG:
            return self.set_reg(ins.reg_name(op.reg), value)
        if op.type == X.X86_OP_MEM:
            return f"W{BITS[size]}({self.address(ins, op)}, ({UTYPE[size]})({value}));"
        raise Unsupported("store to operand kind")

    def modify(self, ins, op, fn) -> str:
        """Read-modify-write that computes a memory address once."""
        if op.type == X.X86_OP_MEM:
            b = BITS[op.size]
            return (f"{{ uint32_t a_ = {self.address(ins, op)}; "
                    f"W{b}(a_, ({UTYPE[op.size]})({fn(f'R{b}(a_)')})); }}")
        return self.store(ins, op, fn(self.load(ins, op)))

    # ------------------------------------------------------------ control transfers

    def goto(self, target: int) -> str:
        if target in self.addr_set:
            self.labels.add(target)
            return f"goto L_{target:08x};"
        if target in self.p.entries:
            return f"{{ {fn_name(target)}(c); return; }}"
        return f"{{ jump_indirect(c, 0x{target:08x}u, 0x{self.cur:08x}u); return; }}"

    def call(self, ins, target_expr: str | None, direct: int | None = None) -> str:
        ret = ins.address + ins.size
        if direct is not None:
            if direct in self.p.entries:
                return f"PUSH32(c, 0x{ret:08x}u); {fn_name(direct)}(c);"
            return f"PUSH32(c, 0x{ret:08x}u); call_indirect(c, 0x{direct:08x}u);"
        return f"{{ uint32_t t_ = {target_expr}; PUSH32(c, 0x{ret:08x}u); call_indirect(c, t_); }}"

    # ------------------------------------------------------------ obfuscated calls

    PUSH_JMP_GAP = 16   # matches the analyser: how far past the jmp R may lie
    @staticmethod
    def _imm_push(ins) -> int | None:
        if ins.mnemonic != "push" or not ins.operands or ins.operands[0].type != X.X86_OP_IMM:
            return None
        return ins.operands[0].imm & 0xffffffff

    def _obfuscated_calls(self, insns) -> tuple[dict[int, str], set[int]]:
        """`push R; push T; ret` is a hidden call to T returning to R (obfuscated code writes
        calls this way). The runtime's `ret` returns from the C function rather than jumping
        to the popped address, so the literal form would never reach T. Emit a real call to T
        and continue at R. Returns ({anchor address: statement}, {addresses to drop})."""
        combos: dict[int, str] = {}
        skip: set[int] = set()
        for k in range(len(insns) - 1):
            a, b = insns[k], insns[k + 1]
            if b.address != a.address + a.size:
                continue
            # push R; jmp T, with R just past the jmp: a hidden call to T returning to R.
            if b.mnemonic == "jmp" and b.operands and b.operands[0].type == X.X86_OP_IMM:
                r, t = self._imm_push(a), b.operands[0].imm & 0xffffffff
                if r is not None and 0 <= r - (b.address + b.size) <= self.PUSH_JMP_GAP:
                    self.cur = a.address
                    combos[a.address] = self._obf_call(t, r)
                    skip.add(b.address)
                continue
            if k + 2 >= len(insns):
                continue
            c = insns[k + 2]
            if c.address != b.address + b.size:
                continue
            if c.mnemonic != "ret" or c.op_str:
                continue
            r, t = self._imm_push(a), self._imm_push(b)
            if r is None or t is None:
                continue
            self.cur = a.address
            combos[a.address] = self._obf_call(t, r)
            skip.update({b.address, c.address})
        return combos, skip

    def _obf_call(self, target: int, cont: int) -> str:
        call = f"{fn_name(target)}(c);" if target in self.p.entries else f"call_indirect(c, 0x{target:08x}u);"
        if cont in self.addr_set:
            self.labels.add(cont)
            after = f"goto L_{cont:08x};"
        elif cont in self.p.entries:
            after = f"{fn_name(cont)}(c); return;"
        else:
            after = f"jump_indirect(c, 0x{cont:08x}u, 0x{self.cur:08x}u); return;"
        return f"PUSH32(c, 0x{cont:08x}u); {call} {after}"

    # ------------------------------------------------------------ function

    def translate(self) -> str:
        insns = []
        for a in self.addrs:
            ins = self.p.decode_at(a)
            if ins is not None:
                insns.append(ins)
        combos, skip = self._obfuscated_calls(insns)
        body: list[tuple[object, str]] = []
        for k, ins in enumerate(insns):
            if ins.address in skip:
                continue
            self.cur = ins.address
            if ins.address in combos:
                body.append((ins, combos[ins.address]))
                continue
            try:
                stmt = self.instruction(ins)
            except Unsupported as e:
                self.unsupported.append(f"{ins.mnemonic} ({e})")
                text = f"{ins.mnemonic} {ins.op_str}".replace('"', "'")
                stmt = f'guest_trap(c, 0x{ins.address:08x}u, "unsupported: {text}"); return;'
            if self.is_atomic(ins):
                stmt = f"{{ atomic_enter(); {stmt} atomic_leave(); }}"
            body.append((ins, stmt))
            nxt = ins.address + ins.size
            following = insns[k + 1].address if k + 1 < len(insns) else None
            if following != nxt and ins.mnemonic not in TERMINATORS:
                self.cur = ins.address
                body.append((None, self.goto(nxt)))
        lines = [f"void {fn_name(self.start)}(Cpu *c) {{"]
        if self.start != (insns[0].address if insns else self.start):
            lines.append(f"    goto L_{self.start:08x};")
            self.labels.add(self.start)
        for ins, stmt in body:
            if ins is not None:
                if ins.address in self.labels:
                    lines.append(f"L_{ins.address:08x}:;")
                comment = f"{ins.mnemonic} {ins.op_str}".replace("*/", "* /")
                lines.append(f"    {stmt} /* {ins.address:08x}: {comment} */")
            else:
                lines.append(f"    {stmt}")
        lines.append("}")
        return "\n".join(lines) + "\n"

    @staticmethod
    def is_atomic(ins) -> bool:
        if X.X86_PREFIX_LOCK in ins.prefix:
            return True
        return ins.mnemonic == "xchg" and any(op.type == X.X86_OP_MEM for op in ins.operands)

    # ------------------------------------------------------------ instructions

    def instruction(self, ins) -> str:
        m = ins.mnemonic
        ops = ins.operands
        prefix = ""
        if " " in m:
            prefix, m = m.split(" ", 1)
        base = m[:-1]
        if base in STRING_OPS and m[-1] in "bwd" and (m != "movsd" or self._is_string_movsd(ops)) \
                and (m != "cmpsd" or len(ops) != 3):
            return self.string_op(ins, base, m[-1], prefix)
        if m in MMX_OPS or (m in ("movd", "movq") and self._is_mmx_move(ins, ops)):
            return self.mmx(ins, m, ops)
        handler = getattr(self, "op_" + m, None)
        if handler is not None:
            return handler(ins, ops)
        if m.startswith("j") and m[1:] in CONDITIONS:
            return f"if ({CONDITIONS[m[1:]]}) {self.goto(ops[0].imm)}"
        if m.startswith("set") and m[3:] in CONDITIONS:
            return self.store(ins, ops[0], f"{CONDITIONS[m[3:]]} ? 1 : 0")
        if m.startswith("cmov") and m[4:] in CONDITIONS:
            return f"if ({CONDITIONS[m[4:]]}) {self.store(ins, ops[0], self.load(ins, ops[1]))}"
        if m.startswith("f"):
            return self.x87(ins, m, ops)
        raise Unsupported(m)

    @staticmethod
    def _is_string_movsd(ops) -> bool:
        return len(ops) == 2 and all(o.type == X.X86_OP_MEM for o in ops)

    # --- data movement

    def op_mov(self, ins, o):
        return self.store(ins, o[0], self.load(ins, o[1], o[0].size))

    def op_movzx(self, ins, o):
        return self.store(ins, o[0], f"(uint32_t){self.load(ins, o[1])}")

    def op_movsx(self, ins, o):
        return self.store(ins, o[0], f"(uint32_t)(int32_t)({STYPE[o[1].size]}){self.load(ins, o[1])}")

    def op_lea(self, ins, o):
        a = self.address(ins, o[1]).replace(" + c->fs_base", "")
        return self.store(ins, o[0], a)

    def op_xchg(self, ins, o):
        a, b = o
        t = UTYPE[a.size]
        if a.type == X.X86_OP_MEM or b.type == X.X86_OP_MEM:
            mem, reg = (a, b) if a.type == X.X86_OP_MEM else (b, a)
            bits = BITS[mem.size]
            return (f"{{ uint32_t a_ = {self.address(ins, mem)}; {t} t_ = R{bits}(a_); "
                    f"W{bits}(a_, ({t}){self.load(ins, reg)}); {self.store(ins, reg, 't_')} }}")
        return f"{{ {t} t_ = {self.load(ins, a)}; {self.store(ins, a, self.load(ins, b))} {self.store(ins, b, 't_')} }}"

    def op_push(self, ins, o):
        if o[0].size == 2:
            return f"PUSH16(c, {self.load(ins, o[0], 2)});"
        if o[0].type == X.X86_OP_REG and ins.reg_name(o[0].reg) == "esp":
            return "{ uint32_t v_ = c->esp; PUSH32(c, v_); }"
        return f"{{ uint32_t v_ = {self.load(ins, o[0], 4)}; PUSH32(c, v_); }}"

    def op_pop(self, ins, o):
        if o[0].size == 2:
            return f"{{ uint16_t v_ = POP16(c); {self.store(ins, o[0], 'v_', 2)} }}"
        if o[0].type == X.X86_OP_MEM:
            # The address is computed after ESP has been incremented.
            return f"{{ uint32_t v_ = POP32(c); {self.store(ins, o[0], 'v_', 4)} }}"
        return f"{{ uint32_t v_ = POP32(c); {self.store(ins, o[0], 'v_', 4)} }}"

    def op_pushal(self, ins, o):
        return ("{ uint32_t s_ = c->esp; PUSH32(c, c->eax); PUSH32(c, c->ecx); PUSH32(c, c->edx); "
                "PUSH32(c, c->ebx); PUSH32(c, s_); PUSH32(c, c->ebp); PUSH32(c, c->esi); PUSH32(c, c->edi); }")

    def op_popal(self, ins, o):
        return ("c->edi = POP32(c); c->esi = POP32(c); c->ebp = POP32(c); c->esp += 4; "
                "c->ebx = POP32(c); c->edx = POP32(c); c->ecx = POP32(c); c->eax = POP32(c);")

    def op_pushfd(self, ins, o):
        return "PUSH32(c, get_eflags(c));"

    def op_popfd(self, ins, o):
        return "set_eflags(c, POP32(c));"

    def op_lahf(self, ins, o):
        return self.set_reg("ah", "get_eflags(c) & 0xff")

    def op_sahf(self, ins, o):
        return "set_eflags(c, (get_eflags(c) & ~0xffu) | ((c->eax >> 8) & 0xd5u));"

    def op_cdq(self, ins, o):
        return "c->edx = (c->eax & 0x80000000u) ? 0xffffffffu : 0;"

    def op_cwde(self, ins, o):
        return "c->eax = (uint32_t)(int32_t)(int16_t)c->eax;"

    def op_cbw(self, ins, o):
        return self.set_reg("ax", "(uint16_t)(int16_t)(int8_t)c->eax")

    def op_cwd(self, ins, o):
        return self.set_reg("dx", "(c->eax & 0x8000u) ? 0xffff : 0")

    def op_bswap(self, ins, o):
        r = self.load(ins, o[0])
        return self.store(ins, o[0], f"__builtin_bswap32({r})")

    def op_xlatb(self, ins, o):
        return self.set_reg("al", "R8(c->ebx + (uint8_t)c->eax)")

    # --- arithmetic and logic

    def _arith(self, ins, o, fn, store=True):
        bits = BITS[o[0].size]
        src = self.load(ins, o[1], o[0].size)
        if not store:
            return f"(void){fn}{bits}(c, {self.load(ins, o[0])}, {src});"
        return self.modify(ins, o[0], lambda d: f"{fn}{bits}(c, {d}, {src})")

    def op_add(self, ins, o): return self._arith(ins, o, "add")
    def op_adc(self, ins, o): return self._arith(ins, o, "adc")
    def op_sub(self, ins, o): return self._arith(ins, o, "sub")
    def op_sbb(self, ins, o): return self._arith(ins, o, "sbb")
    def op_cmp(self, ins, o): return self._arith(ins, o, "sub", store=False)

    def _logic(self, ins, o, cop, store=True):
        bits = BITS[o[0].size]
        src = self.load(ins, o[1], o[0].size)
        if not store:
            return f"(void)logic{bits}(c, {self.load(ins, o[0])} {cop} {src});"
        return self.modify(ins, o[0], lambda d: f"logic{bits}(c, {d} {cop} {src})")

    def op_and(self, ins, o): return self._logic(ins, o, "&")
    def op_or(self, ins, o): return self._logic(ins, o, "|")
    def op_xor(self, ins, o): return self._logic(ins, o, "^")
    def op_test(self, ins, o): return self._logic(ins, o, "&", store=False)

    def op_not(self, ins, o):
        return self.modify(ins, o[0], lambda d: f"~{d}")

    def _unary(self, ins, o, fn):
        bits = BITS[o[0].size]
        return self.modify(ins, o[0], lambda d: f"{fn}{bits}(c, {d})")

    def op_inc(self, ins, o): return self._unary(ins, o, "inc")
    def op_dec(self, ins, o): return self._unary(ins, o, "dec")
    def op_neg(self, ins, o): return self._unary(ins, o, "neg")

    def _shift(self, ins, o, fn):
        bits = BITS[o[0].size]
        count = self.load(ins, o[1], 1) if len(o) > 1 else "1u"
        return self.modify(ins, o[0], lambda d: f"{fn}{bits}(c, {d}, {count})")

    def op_shl(self, ins, o): return self._shift(ins, o, "shl")
    def op_sal(self, ins, o): return self._shift(ins, o, "shl")
    def op_shr(self, ins, o): return self._shift(ins, o, "shr")
    def op_sar(self, ins, o): return self._shift(ins, o, "sar")
    def op_rol(self, ins, o): return self._shift(ins, o, "rol")
    def op_ror(self, ins, o): return self._shift(ins, o, "ror")
    def op_rcl(self, ins, o): return self._shift(ins, o, "rcl")
    def op_rcr(self, ins, o): return self._shift(ins, o, "rcr")

    def _double_shift(self, ins, o, fn):
        bits = BITS[o[0].size]
        if bits not in (16, 32):
            raise Unsupported(f"{fn} size")
        src = self.load(ins, o[1])
        count = self.load(ins, o[2], 1)
        return self.modify(ins, o[0], lambda d: f"{fn}{bits}(c, {d}, {src}, {count})")

    def op_shld(self, ins, o): return self._double_shift(ins, o, "shld")
    def op_shrd(self, ins, o): return self._double_shift(ins, o, "shrd")

    def op_imul(self, ins, o):
        size = o[0].size
        if len(o) == 1:
            if size not in (1, 2, 4):
                raise Unsupported("imul size")
            return f"imul1_{BITS[size]}(c, {self.load(ins, o[0])});"
        if size not in (2, 4):
            raise Unsupported("imul size")
        bits = BITS[size]
        if len(o) == 2:
            a, b = self.load(ins, o[0]), self.load(ins, o[1])
        else:
            a, b = self.load(ins, o[1]), self.load(ins, o[2], size)
        return self.store(ins, o[0], f"imul{bits}(c, {a}, {b})")

    def op_mul(self, ins, o):
        return f"mul{BITS[o[0].size]}(c, {self.load(ins, o[0])});"

    def op_div(self, ins, o):
        return f"div{BITS[o[0].size]}(c, {self.load(ins, o[0])});"

    def op_idiv(self, ins, o):
        return f"idiv{BITS[o[0].size]}(c, {self.load(ins, o[0])});"

    def _bitop(self, ins, o, kind):
        bits = BITS[o[0].size]
        t = UTYPE[o[0].size]
        if o[0].type == X.X86_OP_MEM and o[1].type == X.X86_OP_REG:
            # A register bit offset can address beyond the operand: x86 treats memory as a bit string.
            base = self.address(ins, o[0])
            off = f"(int32_t){self.load(ins, o[1], 4)}"
            addr = f"(uint32_t)({base} + (uint32_t)(({off} >> 3) & ~{o[0].size - 1}))" if bits == 32 else \
                   f"(uint32_t)({base} + (uint32_t)(({off} >> 3) & ~{o[0].size - 1}))"
            bit = f"((uint32_t){off} & {bits - 1}u)"
            load, store_op = f"R{bits}(a_)", f"W{bits}(a_, ({t})v_);"
            head = f"uint32_t a_ = {addr}; {t} v_ = {load}; uint32_t n_ = {bit};"
        else:
            bit = f"((uint32_t){self.load(ins, o[1], 1 if o[1].type == X.X86_OP_IMM else o[1].size)} & {bits - 1}u)"
            if o[0].type == X.X86_OP_MEM:
                head = f"uint32_t a_ = {self.address(ins, o[0])}; {t} v_ = R{bits}(a_); uint32_t n_ = {bit};"
                store_op = f"W{bits}(a_, ({t})v_);"
            else:
                head = f"{t} v_ = {self.load(ins, o[0])}; uint32_t n_ = {bit};"
                store_op = self.store(ins, o[0], "v_")
        change = {"bt": "", "bts": f"v_ |= ({t})(1u << n_); {store_op}",
                  "btr": f"v_ &= ({t})~(1u << n_); {store_op}", "btc": f"v_ ^= ({t})(1u << n_); {store_op}"}[kind]
        return f"{{ {head} c->cf = (v_ >> n_) & 1; {change} }}"

    def op_bt(self, ins, o): return self._bitop(ins, o, "bt")
    def op_bts(self, ins, o): return self._bitop(ins, o, "bts")
    def op_btr(self, ins, o): return self._bitop(ins, o, "btr")
    def op_btc(self, ins, o): return self._bitop(ins, o, "btc")

    def op_bsf(self, ins, o):
        v = self.load(ins, o[1])
        return (f"{{ uint32_t v_ = {v}; c->zf = v_ == 0; "
                f"if (v_) {{ {self.store(ins, o[0], '__builtin_ctz(v_)')} }} }}")

    def op_bsr(self, ins, o):
        v = self.load(ins, o[1])
        return (f"{{ uint32_t v_ = {v}; c->zf = v_ == 0; "
                f"if (v_) {{ {self.store(ins, o[0], '31 - __builtin_clz(v_)')} }} }}")

    def op_xadd(self, ins, o):
        bits = BITS[o[0].size]
        t = UTYPE[o[0].size]
        if o[0].type == X.X86_OP_MEM:
            return (f"{{ uint32_t a_ = {self.address(ins, o[0])}; {t} d_ = R{bits}(a_); {t} s_ = {self.load(ins, o[1])}; "
                    f"W{bits}(a_, add{bits}(c, d_, s_)); {self.store(ins, o[1], 'd_')} }}")
        return (f"{{ {t} d_ = {self.load(ins, o[0])}; {t} s_ = {self.load(ins, o[1])}; "
                f"{self.store(ins, o[0], f'add{bits}(c, d_, s_)')} {self.store(ins, o[1], 'd_')} }}")

    def op_cmpxchg(self, ins, o):
        bits = BITS[o[0].size]
        t = UTYPE[o[0].size]
        acc = {8: "al", 16: "ax", 32: "eax"}[bits]
        if o[0].type == X.X86_OP_MEM:
            get, put = f"R{bits}(a_)", f"W{bits}(a_, ({t}){self.load(ins, o[1])});"
            head = f"uint32_t a_ = {self.address(ins, o[0])}; "
        else:
            get, put, head = self.load(ins, o[0]), self.store(ins, o[0], self.load(ins, o[1])), ""
        return (f"{{ {head}{t} d_ = {get}; (void)sub{bits}(c, {self.reg(acc)}, d_); "
                f"if (c->zf) {{ {put} }} else {{ {self.set_reg(acc, 'd_')} }} }}")

    def op_clc(self, ins, o): return "c->cf = 0;"
    def op_stc(self, ins, o): return "c->cf = 1;"
    def op_cmc(self, ins, o): return "c->cf ^= 1;"
    def op_cld(self, ins, o): return "c->df = 0;"
    def op_std(self, ins, o): return "c->df = 1;"
    def op_nop(self, ins, o): return ";"
    def op_wait(self, ins, o): return ";"
    def op_pause(self, ins, o): return ";"
    def op_cpuid(self, ins, o): return "cpu_cpuid(c);"

    def op_rdtsc(self, ins, o):
        return "{ uint64_t t_ = cpu_rdtsc(c); c->eax = (uint32_t)t_; c->edx = (uint32_t)(t_ >> 32); }"

    def op_int3(self, ins, o): return f'guest_trap(c, 0x{ins.address:08x}u, "int3"); return;'
    def op_hlt(self, ins, o): return f'guest_trap(c, 0x{ins.address:08x}u, "hlt"); return;'
    def op_ud2(self, ins, o): return f'guest_trap(c, 0x{ins.address:08x}u, "ud2"); return;'
    def op_int(self, ins, o): return f'guest_trap(c, 0x{ins.address:08x}u, "int {ins.op_str}"); return;'

    # --- control flow

    def op_jmp(self, ins, o):
        if o[0].type == X.X86_OP_IMM:
            return self.goto(o[0].imm)
        value = self.load(ins, o[0], 4)
        targets = [t for t in self.p.jump_tables.get(ins.address, []) if t in self.addr_set]
        for t in targets:
            self.labels.add(t)
        cases = " ".join(f"case 0x{t:08x}u: goto L_{t:08x};" for t in sorted(set(targets)))
        slot_fn = self._slot_function(o[0])
        if slot_fn is not None and slot_fn not in targets:
            # A stolen prologue: the slot names a whole function. Jump to it directly while
            # the slot still holds it; a slot rewritten at run time goes through dispatch.
            cases = (cases + " " if cases else "") + f"case 0x{slot_fn:08x}u: {{ {fn_name(slot_fn)}(c); return; }}"
        return (f"{{ uint32_t t_ = {value}; switch (t_) {{ {cases} "
                f"default: jump_indirect(c, t_, 0x{ins.address:08x}u); return; }} }}")

    def _slot_function(self, op) -> int | None:
        """The translated function a fixed slot (`jmp dword ptr [slot]`) holds in the image."""
        if op.type != X.X86_OP_MEM or op.mem.base or op.mem.index or op.mem.segment:
            return None
        slot = op.mem.disp & 0xffffffff
        try:
            raw = self.p.pe.read(slot - self.p.base, 4)
        except (ValueError, IndexError):
            return None
        if len(raw) != 4:
            return None
        value = int.from_bytes(raw, "little")
        return value if value in self.p.entries else None

    def op_call(self, ins, o):
        if o[0].type == X.X86_OP_IMM:
            return self.call(ins, None, o[0].imm)
        return self.call(ins, self.load(ins, o[0], 4))

    def op_ret(self, ins, o):
        extra = o[0].imm if o else 0
        return f"c->esp += {4 + extra}u; return;"

    def op_leave(self, ins, o):
        return "c->esp = c->ebp; c->ebp = POP32(c);"

    def op_enter(self, ins, o):
        size, level = o[0].imm, o[1].imm
        if level:
            raise Unsupported("enter with nesting level")
        return f"PUSH32(c, c->ebp); c->ebp = c->esp; c->esp -= {size}u;"

    def op_jecxz(self, ins, o):
        return f"if (c->ecx == 0) {self.goto(o[0].imm)}"

    def op_jcxz(self, ins, o):
        return f"if ((c->ecx & 0xffff) == 0) {self.goto(o[0].imm)}"

    def op_loop(self, ins, o):
        return f"if (--c->ecx != 0) {self.goto(o[0].imm)}"

    def op_loope(self, ins, o):
        return f"if (--c->ecx != 0 && c->zf) {self.goto(o[0].imm)}"

    def op_loopne(self, ins, o):
        return f"if (--c->ecx != 0 && !c->zf) {self.goto(o[0].imm)}"

    # --- strings

    def string_op(self, ins, base, width, prefix):
        size = {"b": 1, "w": 2, "d": 4}[width]
        bits, t = BITS[size], UTYPE[size]
        step = f"(c->df ? (uint32_t)-{size} : {size}u)"
        acc = {1: "al", 2: "ax", 4: "eax"}[size]
        if base == "movs":
            one = f"W{bits}(c->edi, R{bits}(c->esi)); c->esi += {step}; c->edi += {step};"
        elif base == "stos":
            one = f"W{bits}(c->edi, ({t}){self.reg(acc)}); c->edi += {step};"
        elif base == "lods":
            one = self.set_reg(acc, f"R{bits}(c->esi)") + f" c->esi += {step};"
        elif base == "scas":
            one = f"(void)sub{bits}(c, {self.reg(acc)}, R{bits}(c->edi)); c->edi += {step};"
        else:  # cmps
            one = f"(void)sub{bits}(c, R{bits}(c->esi), R{bits}(c->edi)); c->esi += {step}; c->edi += {step};"
        if not prefix:
            return one
        if base in ("movs", "stos", "lods"):
            return f"while (c->ecx) {{ {one} c->ecx--; }}"
        stop = "!c->zf" if prefix in ("rep", "repe", "repz") else "c->zf"
        return f"while (c->ecx) {{ {one} c->ecx--; if ({stop}) break; }}"

    # --- MMX

    @staticmethod
    def _is_mmx_move(ins, ops) -> bool:
        names = [ins.reg_name(o.reg) for o in ops if o.type == X.X86_OP_REG]
        if any(n.startswith("xmm") for n in names):
            raise Unsupported("SSE register")
        return any(n.startswith("mm") for n in names)

    def mm(self, ins, op) -> str:
        name = ins.reg_name(op.reg)
        if not name.startswith("mm") or name.startswith("xmm"):
            raise Unsupported(f"MMX register {name}")
        return f"c->mm[{int(name[2])}]"

    def mload(self, ins, op) -> str:
        if op.type == X.X86_OP_REG:
            return self.mm(ins, op)
        if op.type == X.X86_OP_MEM:
            return f"R64({self.address(ins, op)})"
        raise Unsupported("MMX operand kind")

    def mmx(self, ins, m, o) -> str:
        if m == "emms":
            # The x87 stack is empty again: tags all free, top back to 0.
            return "c->top = 0; c->fpu_tw = 0xffff;"
        if m == "movd":
            if o[0].type == X.X86_OP_REG and ins.reg_name(o[0].reg).startswith("mm"):
                return f"{self.mm(ins, o[0])} = (uint64_t){self.load(ins, o[1], 4)};"
            return self.store(ins, o[0], f"(uint32_t){self.mm(ins, o[1])}", 4)
        if m == "movq":
            if o[0].type == X.X86_OP_MEM:
                return f"W64({self.address(ins, o[0])}, {self.mm(ins, o[1])});"
            return f"{self.mm(ins, o[0])} = {self.mload(ins, o[1])};"
        dst = self.mm(ins, o[0])
        if m in MMX_LOGIC:
            return f"{dst} = {MMX_LOGIC[m].format(a=dst, b=self.mload(ins, o[1]))};"
        if m in MMX_SHIFTS:
            n = f"{o[1].imm & 0xff}u" if o[1].type == X.X86_OP_IMM else self.mload(ins, o[1])
            return f"{dst} = mmx_{m}({dst}, (uint64_t){n});"
        return f"{dst} = mmx_{m}({dst}, {self.mload(ins, o[1])});"

    # --- x87

    def st_index(self, ins, op) -> int:
        name = ins.reg_name(op.reg)
        if not name.startswith("st"):
            raise Unsupported(f"x87 register {name}")
        return int(name[3]) if "(" in name else 0

    def fmem(self, ins, op, integer=False) -> str:
        a = self.address(ins, op)
        if integer:
            return {2: f"(double)(int16_t)R16({a})", 4: f"(double)(int32_t)R32({a})",
                    8: f"(double)(int64_t)R64({a})"}[op.size]
        return {4: f"(double)RF32({a})", 8: f"RF64({a})", 10: f"RF80({a})"}[op.size]

    def x87(self, ins, m, o):
        binary = {"add": "{a} + {b}", "mul": "{a} * {b}", "sub": "{a} - {b}", "subr": "{b} - {a}",
                  "div": "{a} / {b}", "divr": "{b} / {a}"}
        if m[:2] == "fi" and m[2:] in binary:
            e = binary[m[2:]].format(a="ST(c, 0)", b=self.fmem(ins, o[0], integer=True))
            return f"ST(c, 0) = {e};"
        name = m[1:]
        pop = False
        if name.endswith("p") and name[:-1] in binary:
            name, pop = name[:-1], True
        if name in binary:
            e = binary[name]
            if not o:
                return f"ST(c, 1) = {e.format(a='ST(c, 1)', b='ST(c, 0)')}; (void)fpop(c);"
            if o[0].type == X.X86_OP_MEM:
                return f"ST(c, 0) = {e.format(a='ST(c, 0)', b=self.fmem(ins, o[0]))};"
            if len(o) == 1:
                i = self.st_index(ins, o[0])
                if pop:
                    return f"ST(c, {i}) = {e.format(a=f'ST(c, {i})', b='ST(c, 0)')}; (void)fpop(c);"
                return f"ST(c, 0) = {e.format(a='ST(c, 0)', b=f'ST(c, {i})')};"
            d, s = self.st_index(ins, o[0]), self.st_index(ins, o[1])
            stmt = f"ST(c, {d}) = {e.format(a=f'ST(c, {d})', b=f'ST(c, {s})')};"
            return stmt + (" (void)fpop(c);" if pop else "")
        if m == "fld":
            if o[0].type == X.X86_OP_MEM:
                return f"fpush(c, {self.fmem(ins, o[0])});"
            return f"{{ double v_ = ST(c, {self.st_index(ins, o[0])}); fpush(c, v_); }}"
        if m == "fild":
            return f"fpush(c, {self.fmem(ins, o[0], integer=True)});"
        if m in ("fst", "fstp"):
            tail = " (void)fpop(c);" if m == "fstp" else ""
            if o[0].type == X.X86_OP_MEM:
                a = self.address(ins, o[0])
                w = {4: f"WF32({a}, (float)ST(c, 0));", 8: f"WF64({a}, ST(c, 0));",
                     10: f"WF80({a}, ST(c, 0));"}[o[0].size]
                return w + tail
            return f"ST(c, {self.st_index(ins, o[0])}) = ST(c, 0);" + tail
        if m in ("fist", "fistp", "fisttp"):
            a = self.address(ins, o[0])
            size = o[0].size
            conv = f"fpu_store_int(c, ST(c, 0), {size * 8}, {1 if m == 'fisttp' else 0})"
            w = {2: f"W16({a}, (uint16_t){conv});", 4: f"W32({a}, (uint32_t){conv});",
                 8: f"W64({a}, {conv});"}[size]
            return w + ("" if m == "fist" else " (void)fpop(c);")
        if m == "fxch":
            i = self.st_index(ins, o[-1]) if o else 1
            return f"{{ double t_ = ST(c, 0); ST(c, 0) = ST(c, {i}); ST(c, {i}) = t_; }}"
        constants = {"fld1": "1.0", "fldz": "0.0", "fldpi": "3.14159265358979323846",
                     "fldl2e": "1.44269504088896340736", "fldln2": "0.69314718055994530942",
                     "fldlg2": "0.30102999566398119521", "fldl2t": "3.32192809488736234787"}
        if m in constants:
            return f"fpush(c, {constants[m]});"
        unary = {"fchs": "-ST(c, 0)", "fabs": "fabs(ST(c, 0))", "fsqrt": "sqrt(ST(c, 0))",
                 "fsin": "sin(ST(c, 0))", "fcos": "cos(ST(c, 0))",
                 "frndint": "(double)fpu_round(c, ST(c, 0))", "f2xm1": "(exp2(ST(c, 0)) - 1.0)"}
        if m in unary:
            return f"ST(c, 0) = {unary[m]};"
        if m == "fsincos":
            return "{ double v_ = ST(c, 0); ST(c, 0) = sin(v_); fpush(c, cos(v_)); }"
        if m == "fptan":
            return "ST(c, 0) = tan(ST(c, 0)); fpush(c, 1.0);"
        if m == "fpatan":
            return "ST(c, 1) = atan2(ST(c, 1), ST(c, 0)); (void)fpop(c);"
        if m == "fyl2x":
            return "ST(c, 1) = ST(c, 1) * log2(ST(c, 0)); (void)fpop(c);"
        if m == "fscale":
            return "ST(c, 0) = ldexp(ST(c, 0), (int)trunc(ST(c, 1)));"
        if m in ("fprem", "fprem1"):
            fn = "fmod" if m == "fprem" else "remainder"
            return f"ST(c, 0) = {fn}(ST(c, 0), ST(c, 1)); c->fpu_sw &= ~0x0400;"
        if m in ("fcom", "fcomp", "fucom", "fucomp", "ficom", "ficomp"):
            if not o:
                b = "ST(c, 1)"
            elif o[0].type == X.X86_OP_MEM:
                b = self.fmem(ins, o[0], integer=m.startswith("fi"))
            else:
                b = f"ST(c, {self.st_index(ins, o[-1])})"
            return f"fcom_set(c, ST(c, 0), {b});" + (" (void)fpop(c);" if m.endswith("p") else "")
        if m in ("fcompp", "fucompp"):
            return "fcom_set(c, ST(c, 0), ST(c, 1)); (void)fpop(c); (void)fpop(c);"
        if m in ("fcompi", "fucompi"):
            m = m[:-2] + "ip"
        if m in ("fcomi", "fucomi", "fcomip", "fucomip"):
            i = self.st_index(ins, o[-1])
            return f"fcomi_set(c, ST(c, 0), ST(c, {i}));" + (" (void)fpop(c);" if m.endswith("p") else "")
        fcmov = {"fcmovb": "c->cf", "fcmove": "c->zf", "fcmovbe": "(c->cf || c->zf)", "fcmovu": "PF(c)",
                 "fcmovnb": "!c->cf", "fcmovne": "!c->zf", "fcmovnbe": "(!c->cf && !c->zf)", "fcmovnu": "!PF(c)"}
        if m in fcmov:
            return f"if ({fcmov[m]}) ST(c, 0) = ST(c, {self.st_index(ins, o[-1])});"
        if m == "ftst":
            return "fcom_set(c, ST(c, 0), 0.0);"
        if m == "fxam":
            return ("{ double v_ = ST(c, 0); uint16_t s_ = c->fpu_sw & ~0x4700; if (signbit(v_)) s_ |= 0x0200; "
                    "if (isnan(v_)) s_ |= 0x0100; else if (isinf(v_)) s_ |= 0x0500; else if (v_ == 0) s_ |= 0x4000; "
                    "else s_ |= 0x0400; c->fpu_sw = s_; }")
        if m in ("fnstsw", "fstsw"):
            if o and o[0].type == X.X86_OP_REG:
                return self.set_reg("ax", "fpu_status(c)")
            return f"W16({self.address(ins, o[0])}, fpu_status(c));"
        if m in ("fnstcw", "fstcw"):
            return f"W16({self.address(ins, o[0])}, c->fpu_cw);"
        if m == "fldcw":
            return f"c->fpu_cw = R16({self.address(ins, o[0])});"
        if m in ("fnclex", "fclex"):
            return "c->fpu_sw &= 0x7f00;"
        if m in ("fninit", "finit"):
            return "c->fpu_cw = 0x037f; c->fpu_sw = 0; c->top = 0;"
        if m in ("ffree", "fnop", "fwait"):
            return ";"
        if m == "fincstp":
            return "c->top = (c->top + 1) & 7;"
        if m == "fdecstp":
            return "c->top = (c->top - 1) & 7;"
        raise Unsupported(m)


# ---------------------------------------------------------------- whole program

HEADER = """/* Generated by animus translate. Do not edit; regenerate from the executable. */
#include <math.h>
#include "cpu.h"
"""


def translate_program(program: Program, functions: dict[int, list[int]], chunk_lines: int = 20000,
                      overrides: dict[int, dict] | None = None):
    """Translate every function. `functions` maps start -> instruction addresses.
    A function in `overrides` (start -> profile override) is not translated: it calls its
    host routine instead (`overrides.c`). Returns (files {name: text}, stats)."""
    overrides = {a: o for a, o in (overrides or {}).items() if a in functions}
    prototypes = "".join(f"void {fn_name(s)}(Cpu *c);\n" for s in sorted(functions))
    files: dict[str, str] = {"functions.h": "#pragma once\n#include \"cpu.h\"\n" + prototypes}
    chunk, chunk_no, lines_in_chunk = [], 0, 0
    stats = {"functions": 0, "instructions": 0, "unsupported": {}, "overrides": len(overrides)}

    def flush():
        nonlocal chunk, chunk_no, lines_in_chunk
        if chunk:
            files[f"chunk_{chunk_no:03d}.c"] = HEADER + '#include "functions.h"\n\n' + "\n".join(chunk)
            chunk_no += 1
            chunk, lines_in_chunk = [], 0

    for start in sorted(functions):
        if start in overrides:
            continue
        ft = FunctionTranslator(program, start, functions[start])
        text = ft.translate()
        chunk.append(text)
        lines_in_chunk += text.count("\n")
        stats["functions"] += 1
        stats["instructions"] += len(ft.addrs)
        for u in ft.unsupported:
            key = u.split(" ", 1)[0]
            stats["unsupported"][key] = stats["unsupported"].get(key, 0) + 1
        if lines_in_chunk >= chunk_lines:
            flush()
    flush()
    if overrides:
        files["overrides.c"] = override_source(overrides)

    entries = ",\n".join(f"    {{0x{s:08x}u, {fn_name(s)}}}" for s in sorted(functions))
    files["dispatch_table.c"] = (
        HEADER + '#include "functions.h"\n#include "dispatch.h"\n\n'
        f"const DispatchEntry g_dispatch_table[] = {{\n{entries}\n}};\n"
        f"const uint32_t g_dispatch_count = {len(functions)}u;\n"
    )
    return files, stats


def override_source(overrides: dict[int, dict]) -> str:
    """C for the functions a profile hands to host routines: one `Override` record and one
    function that calls it per address."""
    out = [HEADER, '#include "functions.h"\n#include "override.h"\n\n']
    for n, addr in enumerate(sorted(overrides)):
        o = overrides[addr]
        slots = list(o.get("args", []))
        values = list(o.get("values", []))
        if len(slots) > 8 or len(values) > 8:
            raise ValueError(f"override 0x{addr:08x}: at most 8 args and 8 values")
        conv = o.get("convention", "cdecl")
        if conv not in ("cdecl", "stdcall"):
            raise ValueError(f"override 0x{addr:08x}: convention must be cdecl or stdcall")
        pops = int(o.get("stdcall_args", len(slots))) if conv == "stdcall" else -1
        routine = str(o["routine"]).replace("\\", "").replace('"', "")
        slot_c = ", ".join(str(int(s)) for s in slots) or "0"
        value_c = ", ".join(f"{int(v)}" for v in values) or "0"
        out.append(f"static const Override ov_{n} = {{0x{addr:08x}u, \"{routine}\", {pops}, "
                   f"{{{slot_c}}}, {{{value_c}}}}};\n")
        out.append(f"void {fn_name(addr)}(Cpu *c) {{ override_call(c, &ov_{n}); }}\n\n")
    return "".join(out)


def program_from_analysis(pe, analyser):
    """Build the translator inputs from an Analyser run."""
    jump_tables = {}
    functions = {}
    for start, f in analyser.functions.items():
        addrs = [i.address for b in f.blocks.values() for i in b.instructions]
        functions[start] = addrs
        for jt in f.jump_tables:
            jump_tables[jt.at] = jt.targets
    return Program(pe, analyser.functions, jump_tables), functions
