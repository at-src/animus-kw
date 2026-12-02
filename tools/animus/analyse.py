"""Find every reachable function in a 32-bit x86 image and record its instructions.

Discovery is recursive descent from a set of entry points: the image entry, TLS
callbacks, exports, 32-bit relocated values that point into executable code, extra
entries from the profile, and direct call and jump targets found while decoding. Each
function is split into basic blocks. A bounds-checked `jmp [table + reg*4]` is read as a
jump table, and its targets become block starts.

The result is written as `image.json`, which the translator reads.
"""

from __future__ import annotations

import json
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
    def __init__(self, pe: PEFile, extra_entries: list[int] | None = None):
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
        work = list(self._entries)
        seen: set[int] = set()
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
            block.successors.append(next_va)
            block.terminator = "call"
            return True
        if gid in _UNCOND_JUMP:
            target = self._branch_target(ins)
            if target is not None:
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
            "errors": [{"address": e.address, "reason": e.reason} for e in self.errors],
        }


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
