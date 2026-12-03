import struct

from animus.analyse import analyse_pe
from animus.pe import PEFile
from pebuild import DATA, RDATA, PEBuilder


def analyse_source(source_fn, imports=None, extra_entries=None, data_section=None, relocs=None):
    b = PEBuilder()
    iat = {}
    if imports:
        iat = b.add_imports(imports)
    text = b.add_code(lambda va: source_fn(va, iat))
    b.set_entry(text)
    if data_section is not None:
        b.add_section(".data", data_section(b.base + text), DATA)
    if relocs:
        b.add_relocations(relocs)
    pe = PEFile(b.build())
    a = analyse_pe(pe, extra_entries=[b.base + e for e in (extra_entries or [])])
    return a, b.base + text, b.base


def test_single_function_blocks():
    def src(va, iat):
        return """
            push ebp
            mov ebp, esp
            cmp dword ptr [ebp+8], 0
            je skip
            mov eax, 1
            jmp done
        skip:
            mov eax, 2
        done:
            pop ebp
            ret
        """
    a, start, _ = analyse_source(src)
    assert start in a.functions
    f = a.functions[start]
    # entry (cond-jump), the two arms, and the shared tail
    assert len(f.blocks) == 4
    entry = f.blocks[start]
    assert entry.terminator == "cond-jump"
    assert len(entry.successors) == 2
    assert any(b.terminator == "ret" for b in f.blocks.values())


def test_direct_calls_are_followed():
    def src(va, iat):
        # call forward to a helper placed after the ret
        return """
            call helper
            ret
        helper:
            mov eax, 7
            ret
        """
    a, start, base = analyse_source(src)
    f = a.functions[start]
    assert len(f.callees) == 1
    callee = next(iter(f.callees))
    assert callee in a.functions
    assert callee > start


def test_noreturn_import_ends_block():
    def src(va, iat):
        slot = iat[("kernel32.dll", "ExitProcess")]
        return f"""
            push 0
            call dword ptr [{slot:#x}]
            ud2
        """
    a, start, _ = analyse_source(src, imports={"kernel32.dll": ["ExitProcess"]})
    f = a.functions[start]
    entry = f.blocks[start]
    assert entry.terminator == "noreturn-call"
    assert entry.successors == []


def test_jump_table_recovery():
    from pebuild import assemble

    b = PEBuilder()
    text_va = b.base + b.next_rva

    def body(table_va):
        # cmp eax, 3 / ja default / jmp [table_va + eax*4], then four cases and a default.
        return f"""
            cmp eax, 3
            ja def
            jmp dword ptr [{table_va:#x} + eax*4]
        c0:
            mov eax, 10
            ret
        c1:
            mov eax, 11
            ret
        c2:
            mov eax, 12
            ret
        c3:
            mov eax, 13
            ret
        def:
            xor eax, eax
            ret
        """

    # First pass with a disp32-sized placeholder so the code length is final, then the
    # real table address placed right after the code. Both displacements are 32-bit, so
    # the instruction lengths match.
    probe = assemble(body(0x7FFFF000), text_va)
    table_va = text_va + len(probe)
    code = assemble(body(table_va), text_va)
    assert len(code) == len(probe)
    cases = [text_va + i for i in range(len(code) - 4)
             if code[i] == 0xB8 and 10 <= code[i + 1] <= 13 and code[i + 2:i + 5] == b"\x00\x00\x00"]
    assert len(cases) == 4
    b.add_section(".text", code + struct.pack("<4I", *cases), 0x60000020)
    b.set_entry(0x1000)
    pe = PEFile(b.build())
    a = analyse_pe(pe)
    f = a.functions[text_va]
    assert len(f.jump_tables) == 1
    jt = f.jump_tables[0]
    assert jt.count == 4
    assert jt.targets == cases
    # Every case became a block in the function.
    for case in cases:
        assert case in f.blocks


def test_relocated_pointer_is_an_entry():
    # A function whose only reference is a relocated pointer stored in .data.
    def src(va, iat):
        return """
            mov eax, 1
            ret
            nop
        orphan:
            mov eax, 99
            ret
        """
    b = PEBuilder()
    from pebuild import assemble
    text_va = b.base + b.next_rva
    code = assemble("mov eax, 1\nret\nnop\nmov eax, 99\nret", text_va)
    text = b.add_code("mov eax, 1\nret\nnop\nmov eax, 99\nret")
    orphan = text_va + code.index(b"\xb8\x63\x00\x00\x00")  # mov eax, 99
    data = b.add_section(".data", struct.pack("<I", orphan), DATA)
    b.set_entry(text)
    b.add_relocations([data])
    pe = PEFile(b.build())
    a = analyse_pe(pe)
    assert orphan in a.functions


def test_unrelocated_pointers_are_probed():
    # Without relocations, a function named only by a table in .rdata or by an immediate
    # is still found; a value that points into the middle of an instruction is not.
    from pebuild import assemble
    b = PEBuilder()
    text_va = b.base + b.next_rva
    body = ("push {cb:#x}\npop eax\nret\nint3\n"
            "mov eax, 3\nret\nint3\n"      # in a table only
            "mov eax, 0x12345678\nret\n")  # named by the immediate pushed above
    probe = assemble(body.format(cb=text_va), text_va)
    by_table = text_va + probe.index(b"\xb8\x03\x00\x00\x00")
    by_imm = text_va + probe.index(b"\xb8\x78\x56\x34\x12")
    code = body.format(cb=by_imm)
    assert len(assemble(code, text_va)) == len(probe)
    text = b.add_code(code)
    b.set_entry(text)
    b.add_section(".rdata", struct.pack("<II", by_table, by_imm + 2) + b"text", RDATA)
    a = analyse_pe(PEFile(b.build()))
    assert by_table in a.functions
    assert by_imm in a.functions
    assert by_imm + 2 not in a.functions
    assert a.pointer_entries >= {by_table, by_imm}


def test_extra_entry_from_profile():
    def src(va, iat):
        return """
            mov eax, 1
            ret
            int3
            mov eax, 2
            ret
        """
    b = PEBuilder()
    from pebuild import assemble
    text_va = b.base + b.next_rva
    code = assemble("mov eax, 1\nret\nint3\nmov eax, 2\nret", text_va)
    extra = text_va + code.index(b"\xb8\x02\x00\x00\x00")
    text = b.add_code("mov eax, 1\nret\nint3\nmov eax, 2\nret")
    b.set_entry(text)
    pe = PEFile(b.build())
    a = analyse_pe(pe, extra_entries=[extra])
    assert text_va in a.functions and extra in a.functions


def test_decode_error_is_recorded(monkeypatch):
    # Deterministically exercise the decode-error path: the disassembler yields nothing
    # for the bytes at the entry, so the block ends with a recorded error.
    def src(va, iat):
        return "mov eax, 1\nret"
    a, start, _ = analyse_source(src)
    # Re-run with a disassembler that fails once at the entry.
    b = PEBuilder()
    text = b.add_code("mov eax, 1\nret")
    b.set_entry(text)
    pe = PEFile(b.build())
    from animus.analyse import Analyser
    analyser = Analyser(pe)
    real_disasm = analyser.md.disasm
    calls = {"n": 0}

    def flaky(code, addr, count=0):
        calls["n"] += 1
        if calls["n"] == 1:
            return iter(())  # first instruction cannot be decoded
        return real_disasm(code, addr, count=count)

    monkeypatch.setattr(analyser.md, "disasm", flaky)
    analyser.analyse()
    assert analyser.errors
    assert analyser.functions[pe.image_base + text].incomplete


def test_to_dict_round_trips():
    def src(va, iat):
        return "mov eax, 1\nret"
    a, start, _ = analyse_source(src)
    d = a.to_dict()
    assert d["entry"] == start
    assert any(fn["start"] == start for fn in d["functions"])
    fn = next(fn for fn in d["functions"] if fn["start"] == start)
    assert fn["blocks"][0]["instructions"][0]["mnemonic"] == "mov"
    import json
    assert json.loads(json.dumps(d))["entry"] == start


def test_immediates_are_swept_from_code_bytes():
    # push imm32, mov reg, imm32 and mov r/m32, imm32 (window procedures stored on the
    # stack, for instance) are read from raw code bytes, decoded or not.
    from animus.analyse import _sweep_immediates
    from pebuild import assemble
    code = assemble("push 0x401111\nmov ecx, 0x402222\nmov dword ptr [esp+0x10], 0x403333\n"
                    "mov dword ptr [0x500000], 0x404444\nret", 0x401000)
    assert {0x401111, 0x402222, 0x403333, 0x404444} <= _sweep_immediates(code)


def test_code_section_table_names_a_resume_point():
    # A table of fragment addresses kept in the code section, one of them an instruction
    # inside an already decoded function, makes that instruction an entry of its own.
    from pebuild import assemble
    b = PEBuilder()
    text_va = b.base + b.next_rva
    body = "mov eax, 1\nmov ecx, 2\nadd eax, ecx\nret\nint3\nmov eax, 5\nret\nint3\nmov eax, 6\nret\nint3\n"
    code = assemble(body, text_va)
    mid = text_va + code.index(b"\xb9\x02\x00\x00\x00")       # mov ecx, 2
    frag5 = text_va + code.index(b"\xb8\x05\x00\x00\x00")
    frag6 = text_va + code.index(b"\xb8\x06\x00\x00\x00")
    b.add_section(".text", code + struct.pack("<3I", mid, frag5, frag6), 0x60000020)
    b.set_entry(0x1000)
    a = analyse_pe(PEFile(b.build()))
    assert {text_va, mid, frag5, frag6} <= set(a.functions)


def test_call_through_a_table_finds_its_targets():
    # call [table + eax*4], with a two-entry table inside the code section and no other
    # reference to the targets.
    from pebuild import assemble
    b = PEBuilder()
    text_va = b.base + b.next_rva

    def body(table_va):
        return f"""
            cmp eax, 1
            ja out
            call dword ptr [{table_va:#x} + eax*4]
        out:
            ret
            int3
            mov eax, 21
            ret
            int3
            mov eax, 22
            ret
            int3
        """

    probe = assemble(body(0x7FFFF000), text_va)
    table_va = text_va + len(probe)
    code = assemble(body(table_va), text_va)
    assert len(code) == len(probe)
    t1 = text_va + code.index(b"\xb8\x15\x00\x00\x00")
    t2 = text_va + code.index(b"\xb8\x16\x00\x00\x00")
    b.add_section(".text", code + struct.pack("<2I", t1, t2), 0x60000020)
    b.set_entry(0x1000)
    from animus.analyse import Analyser
    an = Analyser(PEFile(b.build()), scan_pointers=False)
    an.analyse()
    assert {t1, t2} <= an.functions[text_va].callees
    assert t1 in an.functions and t2 in an.functions


def test_jump_table_with_a_segment_prefix():
    # jmp dword ptr cs:[table + reg*4] with no bound before it is still read as a table.
    from pebuild import assemble
    b = PEBuilder()
    text_va = b.base + b.next_rva

    def body(table_va):
        return f"""
            and eax, 1
            jmp dword ptr cs:[{table_va:#x} + eax*4]
        c0:
            mov eax, 30
            ret
        c1:
            mov eax, 31
            ret
            int3
        """

    probe = assemble(body(0x7FFFF000), text_va)
    table_va = text_va + len(probe)
    code = assemble(body(table_va), text_va)
    assert b"\x2e\xff\x24" in code  # the cs: prefix is there
    c0 = text_va + code.index(b"\xb8\x1e\x00\x00\x00")
    c1 = text_va + code.index(b"\xb8\x1f\x00\x00\x00")
    b.add_section(".text", code + struct.pack("<2I", c0, c1) + b"\0" * 8, 0x60000020)
    b.set_entry(0x1000)
    from animus.analyse import Analyser
    an = Analyser(PEFile(b.build()), scan_pointers=False)
    an.analyse()
    f = an.functions[text_va]
    assert f.jump_tables and f.jump_tables[0].targets == [c0, c1]
