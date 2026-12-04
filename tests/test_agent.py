"""The porting loop's tools on small test programs: init, run, diagnose, scaffold, learn,
lookup and the regression comparison."""

import json
import shutil
import struct

import pytest

from animus import agent, knowledge, profile, scaffold
from animus.cli import main
from pebuild import DATA, PEBuilder


@pytest.fixture
def sandbox(tmp_path, monkeypatch):
    """Profiles, work folders, the fix log and the Windows layer redirected into tmp_path."""
    profiles = tmp_path / "profiles"
    work = tmp_path / "work"
    monkeypatch.setattr(profile, "PROFILES", profiles)
    monkeypatch.setattr(profile, "WORK", work)
    monkeypatch.setattr(knowledge, "PROFILES", profiles)
    monkeypatch.setattr(knowledge, "FIXES", tmp_path / "knowledge" / "fixes.jsonl")
    monkeypatch.setattr(knowledge, "LOCAL_CONFIG", tmp_path / "no-config.toml")
    win32 = tmp_path / "win32"
    shutil.copytree(scaffold.WIN32, win32)
    monkeypatch.setattr(scaffold, "WIN32", win32)
    monkeypatch.setattr(scaffold, "REGISTRY_C", win32 / "registry.c")
    monkeypatch.setattr(scaffold, "COVERED", tmp_path / "imports_covered.txt")
    return tmp_path


def missing_import_exe(path):
    b = PEBuilder()
    iat = b.add_imports({"kernel32.dll": ["ExitProcess"], "mystery.dll": ["DoThing"]})
    b.set_entry(b.add_code(f"""
        push 3
        push 2
        call dword ptr [{iat[('mystery.dll', 'DoThing')]:#x}]
        push 0
        call dword ptr [{iat[('kernel32.dll', 'ExitProcess')]:#x}]
    """))
    path.write_bytes(b.build())


def window_exe(path):
    """Registers a class, creates a window and exits."""
    b = PEBuilder()
    iat = b.add_imports({"kernel32.dll": ["ExitProcess"],
                         "user32.dll": ["RegisterClassA", "CreateWindowExA", "DefWindowProcA"]})
    data_va = b.base + b.next_rva + 0x1000
    wc, cls = data_va, data_va + 0x40
    k = lambda d, n: f"{iat[(d, n)]:#x}"
    b.set_entry(b.add_code(f"""
        mov eax, dword ptr [{k('user32.dll', 'DefWindowProcA')}]
        mov dword ptr [{wc + 4:#x}], eax
        push {wc:#x}
        call dword ptr [{k('user32.dll', 'RegisterClassA')}]
        push 0
        push 0x400000
        push 0
        push 0
        push 240
        push 320
        push 0
        push 0
        push 0x10000000
        push {cls:#x}
        push {cls:#x}
        push 0
        call dword ptr [{k('user32.dll', 'CreateWindowExA')}]
        push 0
        call dword ptr [{k('kernel32.dll', 'ExitProcess')}]
    """))
    data = bytearray(0x80)
    struct.pack_into("<I", data, 36, cls)
    data[0x40:0x48] = b"TestWin\0"
    b.add_section(".data", bytes(data), DATA)
    path.write_bytes(b.build())


def test_init_run_and_diagnose_missing_import(sandbox, capsys):
    game = sandbox / "game"
    game.mkdir()
    missing_import_exe(game / "thing.exe")
    assert main(["init", str(game), "--id", "testgame", "--exe", "thing.exe"]) == 0
    capsys.readouterr()
    prof = profile.load_profile("testgame")
    assert prof.sha256 and {g.name for g in prof.goals()} == {"entry", "window", "first-frame"}
    result = agent.run_goal("testgame", "entry")
    d = result["diagnosis"]
    assert d["outcome"] == "goal-reached"          # the entry point started
    result = agent.run_goal("testgame", "window", rebuild=False)
    d = result["diagnosis"]
    assert d["outcome"] == "unimplemented-import"
    assert d["detail"] == "mystery.dll!DoThing"
    passed = json.loads((prof.work / "goals_passed.json").read_text())
    assert "entry" in passed
    # `animus diagnose` reads the last run, or the one --run names.
    capsys.readouterr()
    assert main(["diagnose", "testgame"]) == 0
    assert json.loads(capsys.readouterr().out)["outcome"] == "unimplemented-import"
    assert main(["diagnose", "testgame", "--run", "1"]) == 0
    assert json.loads(capsys.readouterr().out)["outcome"] == "goal-reached"


def test_seed_adds_addresses_and_reads_the_last_dispatch_miss(sandbox, capsys):
    game = sandbox / "game"
    game.mkdir()
    missing_import_exe(game / "thing.exe")
    main(["init", str(game), "--id", "g", "--exe", "thing.exe"])
    capsys.readouterr()
    # Explicit addresses are added and kept, without duplicates.
    assert main(["seed", "g", "0x401234", "0x402000"]) == 0
    assert main(["seed", "g", "0x401234", "0x403000"]) == 0
    assert profile.load_profile("g").extra_entries == [0x401234, 0x402000, 0x403000]
    # With no address, seed takes the target of the last run's dispatch miss.
    prof = profile.load_profile("g")
    run = prof.work / "runs" / "0001"
    run.mkdir(parents=True)
    (run / "command.json").write_text(json.dumps({"goal": "entry"}))
    (run / "result.json").write_text(json.dumps({"exit_code": 139, "timed_out": False}))
    (run / "stderr.txt").write_text(json.dumps(
        {"event": "fatal", "kind": "dispatch-miss", "addr": 0x414950, "detail": "from 0x401050"},
        separators=(",", ":")))
    capsys.readouterr()
    assert main(["seed", "g"]) == 0
    assert json.loads(capsys.readouterr().out)["added"] == ["0x00414950"]
    assert 0x414950 in profile.load_profile("g").extra_entries


def test_window_goal(sandbox):
    game = sandbox / "game"
    game.mkdir()
    window_exe(game / "win.exe")
    profile.create_profile("wingame", game, "win.exe")
    d = agent.run_goal("wingame", "window")["diagnosis"]
    assert d["outcome"] == "goal-reached", d


def test_scaffold_reads_argument_count_and_registers(sandbox):
    game = sandbox / "game"
    game.mkdir()
    missing_import_exe(game / "thing.exe")
    profile.create_profile("testgame", game, "thing.exe")
    agent.build_profile(profile.load_profile("testgame"))
    image = profile.load_profile("testgame").work / "build" / "gen" / "image.json"
    r = scaffold.scaffold("mystery.dll", "DoThing", image)
    assert r["status"] == "added" and r["arguments"] == 2 and r["convention"] == "stdcall"
    text = (scaffold.WIN32 / "mystery.c").read_text()
    assert "WINAPI_FN(DoThing)" in text and "RET(2, 0)" in text and "IMPORT(DLL_MYSTERY, DoThing)" in text
    assert "mystery_imports" in (scaffold.WIN32 / "registry.c").read_text()
    assert "mystery.dll!DoThing" in scaffold.COVERED.read_text()
    assert scaffold.scaffold("mystery.dll", "DoThing", image)["status"] == "exists"
    r = scaffold.scaffold("user32.dll", "FlashWindow", None, args=2)
    assert r["status"] == "added" and "WINAPI_FN(FlashWindow)" in (scaffold.WIN32 / "user32.c").read_text()


def test_learn_and_lookup(sandbox):
    game = sandbox / "game"
    game.mkdir()
    missing_import_exe(game / "thing.exe")
    profile.create_profile("somegame", game, "thing.exe", "Some Game")
    knowledge.record_fix("GetDC on an 8-bit surface drew nothing", "gdi32: draw text into palettized surfaces",
                         "tests/c/win32_tests.c test_ddraw", tags=["gdi", "ddraw"])
    with pytest.raises(ValueError):
        knowledge.record_fix("Some Game crashes", "x", "y")
    hits = knowledge.lookup("text on 8-bit surface")
    assert hits["fixes"] and "palettized" in hits["fixes"][0]["change"]


def test_compare():
    a = {"outcome": "unimplemented-import", "detail": "user32.dll!A"}
    b = {"outcome": "unimplemented-import", "detail": "user32.dll!B"}
    assert agent.compare(a, b) == "progress"
    assert agent.compare(a, a) == "same"
    assert agent.compare(a, {"outcome": "crash", "detail": "x"}) == "regression"
    assert agent.compare(a, {"outcome": "goal-reached"}) == "goal-reached"


def test_toml_round_trip():
    data = {"game": {"id": "x", "name": "X Game", "exe": "x.exe", "sha256": "ab"},
            "guest": {"root": "C:\\Game", "cd_label": ""}, "analysis": {"extra_entries": [4198400]},
            "registry": {"HKLM\\Software\\X\\Path": "sz:C:\\Game"},
            "overrides": {"0x00401000": {"routine": "raw-inflate-step", "convention": "cdecl",
                                         "args": [0, 1, 2, 3, 4, 5, 6], "values": [16, 2, 0, -2, -1]}}}
    assert profile.toml_loads(profile.toml_dumps(data)) == data
    assert profile.Profile("x", data).overrides[0x401000]["routine"] == "raw-inflate-step"
    goal = profile.toml_loads("seconds = 2.5\nframes = 120\nscale = 1e-3\nbase = 0x400000\n")
    assert goal == {"seconds": 2.5, "frames": 120, "scale": 0.001, "base": 0x400000}
    assert profile.toml_loads(profile.toml_dumps({"g": {"seconds": 2.5}})) == {"g": {"seconds": 2.5}}


def test_stand_ins_follow_the_owner_decision(tmp_path, monkeypatch):
    # A stand-in marked owner_accepts returns its value only after the owner accepted.
    monkeypatch.setattr(profile, "WORK", tmp_path)
    data = {"game": {"id": "x", "name": "X", "exe": "x.exe"},
            "stand_ins": {"ShowAgreement": {"dll": "helpdlg.dll", "convention": "cdecl", "args": 4, "returns": 1,
                                             "declined": 0, "owner_accepts": True}}}
    prof = profile.Profile("x", data)
    assert prof.stand_ins_text() == "helpdlg.dll|ShowAgreement|cdecl|4|0\n"
    (tmp_path / "x").mkdir()
    (tmp_path / "x" / "local.json").write_text(json.dumps({"game_folder": "g", "licence_accepted": True}))
    assert prof.stand_ins_text() == "helpdlg.dll|ShowAgreement|cdecl|4|1\n"


def test_override_replaces_the_translated_body():
    # A profile override: the function calls its host routine instead of a translated body,
    # and keeps its dispatch entry.
    from animus.analyse import analyse_pe
    from animus.pe import PEFile
    from animus.x86.translate import program_from_analysis, translate_program
    from pebuild import PEBuilder
    b = PEBuilder()
    text = b.add_code("call helper\nret\nhelper:\nmov eax, 5\nret")
    b.set_entry(text)
    pe = PEFile(b.build())
    program, functions = program_from_analysis(pe, analyse_pe(pe))
    helper = max(functions)
    ov = {"routine": "raw-inflate-step", "convention": "stdcall", "args": [1, 0], "values": [16, 2]}
    files, stats = translate_program(program, functions, overrides={helper: ov})
    name = f"g_{helper:08x}"
    assert stats["overrides"] == 1
    assert f"void {name}(Cpu *c) {{ override_call(c, &ov_0); }}" in files["overrides.c"]
    assert '"raw-inflate-step", 2, {1, 0}, {16, 2}' in files["overrides.c"]
    assert not any(f"void {name}(Cpu *c) {{" in t for n, t in files.items() if n.startswith("chunk_"))
    assert f"0x{helper:08x}u, {name}" in files["dispatch_table.c"]


def test_host_crash_is_diagnosed(tmp_path):
    # agent 2.1: a host process killed by a signal is a crash, not an unknown outcome.
    from animus.agent import diagnose_run
    (tmp_path / "result.json").write_text(json.dumps({"exit_code": -11, "timed_out": False}))
    (tmp_path / "log.jsonl").write_text("")
    d = diagnose_run(tmp_path)
    assert d["outcome"] == "crash" and "signal 11" in d["detail"]