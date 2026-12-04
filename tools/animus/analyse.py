"""Find every reachable function in a 32-bit x86 image and record its instructions.

Discovery is recursive descent from a set of entry points: the image entry, TLS
callbacks, exports, 32-bit relocated values that point into executable code, extra
entries from the profile, and direct call and jump targets found while decoding. Images
without relocations name many functions only by value (vtables, callback tables, window
procedures), so once descent settles, immediates in decoded code and every 4-byte value
in the non-code sections that lands in code are probed as further entries; a candidate
is kept when its straight-line decode reaches a return or jump cleanly. Each
function is split into basic blocks. A bounds-checked `jmp [table + reg*4]` is read as a
jump table, and its targets become block starts.

The result is written as `image.json`, which the translator reads.
"""

from __future__ import annotations

import json
import re
import struct
from dataclasses import dataclass, field

import capstone
from capstone import x86 as csx86

from .pe import PEFile

# Instructions that end a basic block.
_UNCOND_JUMP = {csx86.X86_INS_JMP}
_RET = {csx86.X86_INS_RET, csx86.X86_INS_RETF, csx86.X86_INS_IRET, csx86.X86_INS_IRETD}
_COND_JUMP = {
    csx86.X86_INS_JA, csx86.X86_INS_JAE, csx86.X86_INS_JB, csx86.X86_INS_JBE,
    csx86.X86_INS_JE, csx86.X86_INS_JNE, csx86.X86_INS_JG, csx86.X86_INS_JGE,
    csx86.X86_INS_JL, csx86.X86_INS_JLE, csx86.X86_INS_JS, csx86.X86_INS_JNS,
    csx86.X86_INS_JO, csx86.X86_INS_JNO, csx86.X86_INS_JP, csx86.X86_INS_JNP,
    csx86.X86_INS_JCXZ, csx86.X86_INS_JECXZ, csx86.X86_INS_LOOP,
    csx86.X86_INS_LOOPE, csx86.X86_INS_LOOPNE,
}
_TERMINAL = {csx86.X86_INS_HLT, csx86.X86_INS_UD2, csx86.X86_INS_INT3}

# Imports whose call does not return, so the block ends after the call.
_NORETURN_IMPORTS = {"exitprocess", "exitthread", "abort", "_exit", "terminateprocess"}

_BRACKETED = re.compile(r"\[[^\]]*\]")
_HEX = re.compile(r"\b0x[0-9a-f]+\b")


@dataclass
class Instruction:
    address: int
    size: int
    mnemonic: str
    op_str: str
    bytes_hex: str


@dataclass
class Block:
    start: int
    end: int = 0
    instructions: list[Instruction] = field(default_factory=list)
    successors: list[int] = field(default_factory=list)
    terminator: str = ""


@dataclass
class JumpTable:
    at: int            # address of the indirect jump
    base: int          # table address
    count: int         # number of entries
    targets: list[int] = field(default_factory=list)


@dataclass
class Function:
    start: int
    blocks: dict[int, Block] = field(default_factory=dict)
    jump_tables: list[JumpTable] = field(default_factory=list)
    callees: set[int] = field(default_factory=set)
    tail_calls: set[int] = field(default_factory=set)
    incomplete: bool = False

    @property
    def end(self) -> int:
        return max((b.end for b in self.blocks.values()), default=self.start)


@dataclass
class DecodeError:
    address: int
    reason: str


class Analyser:
    def __init__(self, pe: PEFile, extra_entries: list[int] | None = None, scan_pointers: bool = True):
        if not pe.is_x86:
            raise ValueError("the analyser handles 32-bit x86 images only")
        self.pe = pe
        self.md = capstone.Cs(capstone.CS_ARCH_X86, capstone.CS_MODE_32)
        self.md.detail = True
        self.functions: dict[int, Function] = {}
        self.errors: list[DecodeError] = []
        self.import_thunks = self._import_thunks()
        self._exec_ranges = [
            (pe.image_base + s.virtual_address, pe.image_base + s.virtual_address + s.mapped_size)
            for s in pe.sections if s.is_executable
        ]
        self._entries = self._seed_entries(extra_entries or [])
        self._seen: set[int] = set()
        self.scan_pointers = scan_pointers
        self.pointer_entries: set[int] = set()
        self._code_values: tuple[set[int], set[int]] | None = None

    # ------------------------------------------------------------ addressing

    def _is_exec(self, va: int) -> bool:
        return any(lo <= va < hi for lo, hi in self._exec_ranges)

    def _read(self, va: int, size: int) -> bytes:
        return self.pe.read(va - self.pe.image_base, size)

    def _import_thunks(self) -> dict[int, tuple[str, str]]:
        """IAT slot address -> (dll, label); a call through the slot reaches an import."""
        return {imp.iat_va: (imp.dll, imp.label) for imp in self.pe.imports}

    # -------------------------------------------------------------- entries

    def _seed_entries(self, extra: list[int]) -> set[int]:
        pe = self.pe
        entries: set[int] = set()
        if self._is_exec(pe.entry_va):
            entries.add(pe.entry_va)
        tls = pe.tls
        if tls:
            entries.update(va for va in tls.callbacks if self._is_exec(va))
        for ex in pe.exports:
            if ex.forwarder is None:
                va = pe.image_base + ex.rva
                if self._is_exec(va):
                    entries.add(va)
        for rva in pe.relocations:
            va = pe.read_u32(rva)
            if self._is_exec(va):
                entries.add(va)
        entries.update(e for e in extra if self._is_exec(e))
        return entries

    # --------------------------------------------------------------- decode

    def analyse(self) -> None:
        self._descend(list(self._entries))
        if not self.scan_pointers:
            return
        # Function pointers that only data or an immediate names (vtables, callback and
        # handler tables, window procedures passed by value). Each round can uncover more,
        # since newly decoded code has immediates of its own.
        for _ in range(8):
            found = self._pointer_candidates()
            if not found:
                break
            self.pointer_entries |= found
            self._descend(sorted(found))

    def _descend(self, work: list[int]) -> None:
        seen = self._seen
        while work:
            start = work.pop()
            if start in seen or not self._is_exec(start):
                continue
            seen.add(start)
            func = self._decode_function(start)
            self.functions[start] = func
            for callee in func.callees | func.tail_calls:
                if callee not in seen and self._is_exec(callee):
                    work.append(callee)

    def _decode_function(self, start: int) -> Function:
        func = Function(start=start)
        block_work = [start]
        block_starts = {start}
        while block_work:
            addr = block_work.pop()
            if addr in func.blocks:
                continue
            block = self._decode_block(func, addr, block_starts)
            func.blocks[addr] = block
            for succ in block.successors:
                if self._is_exec(succ) and succ not in func.blocks:
                    block_starts.add(succ)
                    block_work.append(succ)
        self._split_overlaps(func)
        return func

    def _decode_block(self, func: Function, start: int, block_starts: set[int]) -> Block:
        block = Block(start=start)
        va = start
        for _ in range(100000):
            code = self._read(va, 16)
            insns = list(self.md.disasm(code, va, count=1))
            if not insns:
                self.errors.append(DecodeError(va, "cannot decode"))
                func.incomplete = True
                block.terminator = "decode-error"
                break
            ins = insns[0]
            block.instructions.append(Instruction(ins.address, ins.size, ins.mnemonic, ins.op_str,
                                                   code[:ins.size].hex()))
            va = ins.address + ins.size
            if self._ends_block(func, block, ins, va, block_starts):
                break
            if va in block_starts and va != start:
                block.successors.append(va)
                block.terminator = "fallthrough"
                break
        block.end = va
        return block

    def _ends_block(self, func, block, ins, next_va, block_starts) -> bool:
        gid = ins.id
        if gid in _RET and not ins.op_str:
            obf = self._obfuscated_call(block)
            if obf is not None:
                target, cont = obf
                if self._is_exec(target):
                    func.callees.add(target)
                block.successors.append(cont)
                block.terminator = "obfuscated-call"
                return True
            block.terminator = "ret"
            return True
        if gid in _RET:
            block.terminator = "ret"
            return True
        if gid in _TERMINAL:
            block.terminator = "terminal"
            return True
        if gid == csx86.X86_INS_CALL:
            target = self._branch_target(ins)
            thunk = self._call_thunk(ins)
            if thunk and thunk[1].lower() in _NORETURN_IMPORTS:
                block.terminator = "noreturn-call"
                return True
            if target is not None and self._is_exec(target):
                func.callees.add(target)
            elif target is None and thunk is None:
                # `call [table + reg*4]`: every entry of the table is a function.
                table = self._recover_jump_table(ins)
                if table is not None:
                    func.callees.update(t for t in table.targets if self._is_exec(t))
            block.successors.append(next_va)
            block.terminator = "call"
            return True
        if gid in _UNCOND_JUMP:
            target = self._branch_target(ins)
            if target is not None:
                cont = self._push_jmp_call(block, ins, target)
                if cont is not None:
                    func.callees.add(target)
                    block.successors.append(cont)
                    block.terminator = "obfuscated-call"
                    return True
                if self._is_exec(target):
                    if self._looks_like_tail_call(func, target):
                        func.tail_calls.add(target)
                        block.terminator = "tail-call"
                    else:
                        block.successors.append(target)
                        block.terminator = "jmp"
                else:
                    block.terminator = "jmp-external"
                return True
            table = self._recover_jump_table(ins)
            if table is not None:
                func.jump_tables.append(table)
                block.successors.extend(t for t in table.targets if self._is_exec(t))
                block.terminator = "jump-table"
            else:
                thunk = self._call_thunk(ins)
                slot_target = None if thunk else self._slot_target(ins)
                if slot_target is not None:
                    # A stolen prologue: the slot names a whole function, so this is a tail jump.
                    func.tail_calls.add(slot_target)
                    block.terminator = "tail-call-pointer"
                    return True
                block.terminator = "jmp-indirect-import" if thunk else "jmp-indirect"
                if thunk:
                    func.tail_calls_import = True
            return True
        if gid in _COND_JUMP:
            target = self._branch_target(ins)
            if target is not None and self._is_exec(target):
                block.successors.append(target)
            block.successors.append(next_va)
            block.terminator = "cond-jump"
            return True
        return False

    # ------------------------------------------------------ pointer discovery

    # Instructions that ordinary compiled user-mode code does not contain. A candidate
    # whose straight-line decode meets one is data that happens to look like an address.
    _IMPLAUSIBLE = {
        "in", "out", "insb", "insw", "insd", "outsb", "outsw", "outsd", "hlt", "arpl", "bound",
        "into", "cli", "sti", "iret", "iretd", "retf", "lds", "les", "lfs", "lgs", "lss", "aaa",
        "aas", "aam", "aad", "daa", "das", "salc", "int1", "icebp", "lgdt", "lidt", "sgdt", "sidt",
        "lldt", "sldt", "ltr", "str", "lmsw", "smsw", "invd", "wbinvd", "wrmsr", "rdmsr", "clts",
        "ljmp", "lcall", "pushal", "popal", "enter", "xlatb", "wait", "cmc", "into",
    }

    def _covered(self) -> tuple[set[int], set[int]]:
        """Addresses where decoded instructions start, and addresses inside them."""
        starts: set[int] = set()
        inside: set[int] = set()
        for f in self.functions.values():
            for b in f.blocks.values():
                for ins in b.instructions:
                    starts.add(ins.address)
                    inside.update(range(ins.address + 1, ins.address + ins.size))
        return starts, inside

    def _pointer_candidates(self) -> set[int]:
        starts, inside = self._covered()
        raw: set[int] = set()
        # Values that name code from data: these may also point at an instruction inside a
        # decoded function (a resume point or a fragment reached by an indirect jump).
        stored: set[int] = set()
        # Immediate operands of decoded code (not memory displacements, not branches).
        for f in self.functions.values():
            for b in f.blocks.values():
                for ins in b.instructions:
                    if ins.mnemonic.startswith(("j", "call", "loop")):
                        continue
                    for token in _HEX.findall(_BRACKETED.sub("", ins.op_str)):
                        raw.add(int(token, 16))
        pe = self.pe
        for s in pe.sections:
            if not s.raw_size:
                continue
            data = pe.read(s.virtual_address, min(s.raw_size, s.mapped_size))
            if s.is_executable:
                # Code that descent has not reached still holds addresses as immediates,
                # and code sections can hold pointer tables of their own. The bytes do not
                # change between rounds, so this is read once.
                if self._code_values is None:
                    self._code_values = (set(), set())
                    for cs in pe.sections:
                        if cs.is_executable and cs.raw_size:
                            cdata = pe.read(cs.virtual_address, min(cs.raw_size, cs.mapped_size))
                            self._code_values[0].update(_sweep_immediates(cdata))
                            self._code_values[1].update(self._code_section_tables(cdata))
                raw.update(self._code_values[0])
                stored.update(self._code_values[1])
                continue
            # Every byte offset of the sections that are not code: struct arrays put
            # pointers at unaligned offsets. Only aligned values may name an instruction
            # inside a decoded function; unaligned ones are probed like immediates.
            for shift in range(4):
                n = (len(data) - shift) // 4
                if n <= 0:
                    continue
                values = {v for (v,) in struct.iter_unpack("<I", data[shift:shift + 4 * n])}
                (stored if shift == 0 else raw).update(values)
        found = set()
        claimed: set[int] = set()
        # A stored value at an instruction start inside a decoded function is an entry
        # as it stands: its code is already known to decode. Targets of a recovered jump
        # table are reached from their own function and are left as blocks.
        table_targets = {t for f in self.functions.values() for jt in f.jump_tables for t in jt.targets}
        for va in stored:
            if va in starts and va not in self._seen and va not in table_targets and self._is_exec(va):
                found.add(va)
        raw |= stored
        # Lowest first: a real start comes before stray values that point into its body.
        for va in sorted(raw):
            if va in self._seen or va in found or va in starts or va in inside or va in claimed \
                    or not self._is_exec(va):
                continue
            body = self._probe(va, starts, inside)
            if body is not None:
                found.add(va)
                claimed |= body
        return found

    def _code_section_tables(self, data: bytes) -> set[int]:
        """Values from runs of at least three aligned 4-byte words that all point into
        code: tables of handlers or fragments kept inside a code section."""
        out: set[int] = set()
        n = len(data) // 4
        words = struct.unpack(f"<{n}I", data[:4 * n])
        run: list[int] = []
        for w in words + (0,):
            if self._is_exec(w):
                run.append(w)
                continue
            if len(run) >= 3:
                out.update(run)
            run = []
        return out

    def _probe(self, va: int, starts: set[int], inside: set[int]) -> set[int] | None:
        """The interior addresses of straight-line code from `va` if it decodes cleanly to
        a return or a jump without meeting an implausible instruction or the middle of
        decoded code; otherwise None."""
        zero_adds = 0
        body: set[int] = set()
        for i in range(512):
            if i and (va in starts or va in self._seen):
                return body
            if va in inside or not self._is_exec(va):
                return None
            code = self._read(va, 16)
            insns = list(self.md.disasm(code, va, count=1))
            if not insns:
                return None
            ins = insns[0]
            m = ins.mnemonic
            if i == 0 and (m in ("int3", "nop") or code[0] == 0):
                return None
            if m in self._IMPLAUSIBLE:
                return None
            if m == "add" and code[:2] == b"\x00\x00":
                zero_adds += 1
                if zero_adds >= 2:
                    return None
            else:
                zero_adds = 0
            body.update(range(va + 1, va + ins.size))
            if ins.id in _RET or ins.id in _UNCOND_JUMP:
                return body
            if ins.id in _TERMINAL:
                return None
            va = ins.address + ins.size
        return None

    # ------------------------------------------------------------- operands

    def _branch_target(self, ins):
        op = ins.operands[0] if ins.operands else None
        if op is not None and op.type == csx86.X86_OP_IMM:
            return op.imm
        return None

    def _call_thunk(self, ins):
        """If this call/jmp goes through an IAT slot, return (dll, label)."""
        for op in ins.operands:
            if op.type == csx86.X86_OP_MEM and op.mem.base == 0 and op.mem.index == 0:
                return self.import_thunks.get(op.mem.disp & 0xFFFFFFFF)
        return None

    @staticmethod
    def _push_imm(ins: "Instruction") -> int | None:
        if ins.mnemonic != "push":
            return None
        s = ins.op_str.strip()
        return int(s, 16) if re.fullmatch(r"0x[0-9a-fA-F]+", s) else None

    def _obfuscated_call(self, block: Block) -> tuple[int, int] | None:
        """`push R; push T; ret` is a call to T that returns to R, with junk between the ret
        and R: obfuscated code hides calls this way. Returns (T, R), or None for a plain return."""
        ins = block.instructions
        if len(ins) < 3:
            return None
        r = self._push_imm(ins[-3])
        t = self._push_imm(ins[-2])
        if r is None or t is None or not self._in_image(r) or not self._in_image(t):
            return None
        return t, r

    # How far past a `push R; jmp T` the continuation R may lie; obfuscated code puts junk there.
    _PUSH_JMP_GAP = 16

    def _push_jmp_call(self, block: Block, ins, target: int) -> int | None:
        """`push R; jmp T` is a call to T that returns to R, R a few bytes past the jmp with
        junk between: obfuscated code hides calls this way. Returns R, or None for a plain jump."""
        if len(block.instructions) < 2 or not self._is_exec(target):
            return None
        push = block.instructions[-2]
        r = self._push_imm(push)
        end = ins.address + ins.size
        if r is None or push.address + push.size != ins.address:
            return None
        if not (0 <= r - end <= self._PUSH_JMP_GAP) or not self._is_exec(r):
            return None
        return r

    def _slot_target(self, ins) -> int | None:
        """For `jmp dword ptr [slot]` with a fixed slot in the image (not an import), the
        function the slot holds, if it points at code."""
        op = ins.operands[0] if ins.operands else None
        if op is None or op.type != csx86.X86_OP_MEM or op.mem.base or op.mem.index or op.mem.segment:
            return None
        slot = op.mem.disp & 0xFFFFFFFF
        if not self._in_image(slot):
            return None
        (value,) = struct.unpack("<I", self._read(slot, 4))
        return value if self._is_exec(value) else None
    def _looks_like_tail_call(self, func: Function, target: int) -> bool:
        """A jump to another known function's start, or far outside this function's
        bytes, is a tail call rather than a branch within the function."""
        if target in self.functions and target != func.start:
            return True
        if target < func.start or target > func.start + 0x8000:
            return True
        return False

    def _recover_jump_table(self, ins) -> JumpTable | None:
        """Read `jmp dword ptr [base + reg*4]` as a table. The number of entries comes
        from a preceding `cmp reg, N` / `ja/jae` bound; without one a small default is
        used and entries that leave the code section stop the table."""
        if not ins.operands:
            return None
        op = ins.operands[0]
        if op.type != csx86.X86_OP_MEM or op.mem.scale != 4 or op.mem.index == 0:
            return None
        base = op.mem.disp & 0xFFFFFFFF
        if base == 0 or not self._in_image(base):
            return None
        count = self._bound_before(ins.address)
        limit = count if count is not None else 256
        targets = []
        for i in range(limit):
            slot = base + 4 * i
            if not self._in_image(slot):
                break
            target = self.pe.read_u32(slot - self.pe.image_base)
            if not self._is_exec(target):
                if count is None:
                    break
                continue
            targets.append(target)
        if not targets:
            return None
        return JumpTable(at=ins.address, base=base, count=len(targets), targets=targets)

    def _bound_before(self, jmp_addr: int) -> int | None:
        """Look back a short way for `cmp reg, N` guarding the indirect jump; the table
        then has N+1 entries."""
        window_start = max(jmp_addr - 64, min(self.functions, default=jmp_addr) if self.functions else jmp_addr - 64)
        code = self._read(jmp_addr - 64, 64)
        last_cmp = None
        for ins in self.md.disasm(code, jmp_addr - 64):
            if ins.address >= jmp_addr:
                break
            if ins.id == csx86.X86_INS_CMP and ins.operands and ins.operands[-1].type == csx86.X86_OP_IMM:
                last_cmp = ins.operands[-1].imm
        if last_cmp is not None and 0 <= last_cmp < 4096:
            return last_cmp + 1
        return None

    def _in_image(self, va: int) -> bool:
        return self.pe.rva_to_offset(va - self.pe.image_base) is not None

    def _split_overlaps(self, func: Function) -> None:
        """If a later block starts inside an earlier block, cut the earlier block at
        that point and chain them, so each byte belongs to one block."""
        starts = sorted(func.blocks)
        for s in starts:
            block = func.blocks.get(s)
            if block is None:
                continue
            for ins in list(block.instructions):
                if ins.address != s and ins.address in func.blocks:
                    keep = [i for i in block.instructions if i.address < ins.address]
                    block.instructions = keep
                    block.end = ins.address
                    block.successors = [ins.address]
                    block.terminator = "fallthrough"
                    break

    # ----------------------------------------------------------------- JSON

    def to_dict(self) -> dict:
        pe = self.pe
        functions = []
        for start in sorted(self.functions):
            f = self.functions[start]
            functions.append({
                "start": start,
                "end": f.end,
                "incomplete": f.incomplete,
                "callees": sorted(f.callees),
                "tail_calls": sorted(f.tail_calls),
                "jump_tables": [
                    {"at": t.at, "base": t.base, "count": t.count, "targets": t.targets}
                    for t in f.jump_tables
                ],
                "blocks": [
                    {
                        "start": b.start, "end": b.end, "terminator": b.terminator,
                        "successors": sorted(set(b.successors)),
                        "instructions": [
                            {"address": i.address, "size": i.size, "mnemonic": i.mnemonic,
                             "op_str": i.op_str, "bytes": i.bytes_hex}
                            for i in b.instructions
                        ],
                    }
                    for b in sorted(f.blocks.values(), key=lambda b: b.start)
                ],
            })
        return {
            "image_base": pe.image_base,
            "entry": pe.entry_va,
            "sections": [
                {"name": s.name, "rva": s.virtual_address, "size": s.mapped_size,
                 "executable": s.is_executable, "writable": s.is_writable}
                for s in pe.sections
            ],
            "imports": [
                {"dll": i.dll, "name": i.name, "ordinal": i.ordinal, "iat_va": i.iat_va}
                for i in pe.imports
            ],
            "functions": functions,
            "pointer_entries": sorted(self.pointer_entries),
            "errors": [{"address": e.address, "reason": e.reason} for e in self.errors],
        }


def _modrm_imm_offset(code: bytes, i: int) -> int | None:
    """For `C7 /0` at `code[i]`, the offset of its 32-bit immediate from `i`, or None
    when the ModRM byte is not `/0`."""
    if i + 1 >= len(code):
        return None
    modrm = code[i + 1]
    mod, reg, rm = modrm >> 6, (modrm >> 3) & 7, modrm & 7
    if reg != 0 or mod == 3:
        return None if reg != 0 else 2
    n = 2
    if rm == 4:
        if i + 2 >= len(code):
            return None
        base = code[i + 2] & 7
        n += 1
        if mod == 0 and base == 5:
            n += 4
    elif mod == 0 and rm == 5:
        n += 4
    n += {0: 0, 1: 1, 2: 4}[mod]
    return n


def _sweep_immediates(code: bytes) -> set[int]:
    """32-bit immediates of `push imm32`, `mov reg, imm32` and `mov r/m32, imm32` at every
    byte offset of a code section, whether or not descent has decoded it. Candidates
    only: each is probed before it becomes an entry."""
    out: set[int] = set()
    end = len(code) - 4
    find = code.find
    for op in (0x68,) + tuple(range(0xB8, 0xC0)):
        i = find(bytes([op]))
        while 0 <= i < end:
            out.add(struct.unpack_from("<I", code, i + 1)[0])
            i = find(bytes([op]), i + 1)
    i = find(b"\xc7")
    while 0 <= i < end:
        off = _modrm_imm_offset(code, i)
        if off is not None and i + off + 4 <= len(code):
            out.add(struct.unpack_from("<I", code, i + off)[0])
        i = find(b"\xc7", i + 1)
    return out


def analyse_pe(pe: PEFile, extra_entries: list[int] | None = None) -> Analyser:
    a = Analyser(pe, extra_entries)
    a.analyse()
    return a


def analyse_file(path: str, extra_entries: list[int] | None = None) -> dict:
    return analyse_pe(PEFile.load(path), extra_entries).to_dict()


def write_image_json(path: str, out_path: str, extra_entries: list[int] | None = None) -> dict:
    data = analyse_file(path, extra_entries)
    with open(out_path, "w", encoding="utf-8") as f:
        json.dump(data, f)
    return data
