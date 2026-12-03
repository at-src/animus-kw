import json
import os

import pytest

from animus.cli import main
from animus.survey import survey, survey_file
from pebuild import CODE, DATA, PEBuilder

SYSWOW64 = os.path.join(os.environ.get("SystemRoot", r"C:\Windows"), "SysWOW64")


def write_exe(tmp_path, name, imports, extra_data=b"", sections=(), machine=0x14C):
    b = PEBuilder(machine=machine)
    iat = b.add_imports(imports)
    first = next(iter(iat.values()))
    text = b.add_code(f"call dword ptr [{first:#x}]\nret")
    b.set_entry(text)
    if extra_data:
        b.add_section(".data", extra_data, DATA)
    for sname, data in sections:
        b.add_section(sname, data, CODE)
    path = tmp_path / name
    path.write_bytes(b.build())
    return str(path)


REGISTRY = {"kernel32.dll": {"GetTickCount", "ExitProcess"}}


def test_go_for_directdraw(tmp_path):
    exe = write_exe(tmp_path, "g.exe", {"kernel32.dll": ["GetTickCount", "Sleep"], "ddraw.dll": ["DirectDrawCreate"]})
    r = survey_file(exe, REGISTRY)
    assert r.verdict == "GO"
    assert r.graphics.startswith("DirectDraw")
    assert r.imports_total == 3 and r.imports_implemented == 1
    assert r.imports_missing == {"kernel32.dll": ["Sleep"], "ddraw.dll": ["DirectDrawCreate"]}


def test_go_for_d3d8_loaded_at_run_time(tmp_path):
    exe = write_exe(tmp_path, "g.exe", {"kernel32.dll": ["LoadLibraryA"]}, extra_data=b"D3D8.DLL\0dsound.dll\0")
    r = survey_file(exe, REGISTRY)
    assert r.verdict == "GO" and r.graphics == "Direct3D 8"
    assert "DirectSound" in r.other_apis


def test_hard_for_d3d9(tmp_path):
    exe = write_exe(tmp_path, "g.exe", {"d3d9.dll": ["Direct3DCreate9"]})
    r = survey_file(exe, REGISTRY)
    assert r.verdict == "HARD" and r.graphics == "Direct3D 9"


def test_protection_markers_with_readable_code(tmp_path):
    # engine 1.4: a section name left behind by protection, over code that is readable as
    # supplied, is reported but does not stop the port.
    exe = write_exe(tmp_path, "g.exe", {"kernel32.dll": ["ExitProcess"]}, sections=[(".securom", b"\x90" * 16)])
    r = survey_file(exe, REGISTRY)
    assert r.verdict == "GO"
    assert any("SecuROM" in p for p in r.protection)
    assert any("readable as supplied" in reason for reason in r.reasons)


def test_stop_for_protection_section_over_encrypted_code(tmp_path):
    # engine 1.4: the same marker over encrypted code stops the port.
    noise = bytes((i * 2654435761 >> 13) & 0xFF for i in range(65536))
    exe = write_exe(tmp_path, "g.exe", {"kernel32.dll": ["ExitProcess"]}, sections=[(".securom", noise)])
    r = survey_file(exe, REGISTRY)
    assert r.verdict == "STOP"
    assert any("SecuROM" in p for p in r.protection) and any("entropy" in p for p in r.protection)


def test_stop_for_protection_import(tmp_path):
    exe = write_exe(tmp_path, "g.exe", {"kernel32.dll": ["ExitProcess"], "dplayerx.dll": [1]})
    assert survey_file(exe, REGISTRY).verdict == "STOP"


def test_stop_for_packed_code(tmp_path):
    noise = bytes((i * 2654435761 >> 13) & 0xFF for i in range(65536))
    exe = write_exe(tmp_path, "g.exe", {"kernel32.dll": ["ExitProcess"]}, sections=[(".text2", noise)])
    r = survey_file(exe, REGISTRY)
    assert r.verdict == "STOP"
    assert any("entropy" in p for p in r.protection)


def test_stop_for_non_x86(tmp_path):
    exe = write_exe(tmp_path, "g.exe", {"kernel32.dll": ["ExitProcess"]}, machine=0x8664)
    r = survey_file(exe, REGISTRY)
    assert r.verdict == "STOP" and "only 32-bit x86" in r.reasons[0]


def test_stop_for_non_pe(tmp_path):
    p = tmp_path / "readme.exe"
    p.write_bytes(b"not an executable")
    assert survey_file(str(p), REGISTRY).verdict == "STOP"


def test_folder_and_cli(tmp_path, capsys):
    write_exe(tmp_path, "game.exe", {"kernel32.dll": ["ExitProcess"], "ddraw.dll": ["DirectDrawCreate"]})
    (tmp_path / "sub").mkdir()
    write_exe(tmp_path / "sub", "helper.dll", {"kernel32.dll": ["ExitProcess"]})
    reports = survey(str(tmp_path), REGISTRY)
    assert [os.path.basename(r.path) for r in reports] == ["game.exe", "helper.dll"]
    before = {f: os.path.getmtime(tmp_path / f) for f in ["game.exe"]}
    assert main(["survey", str(tmp_path), "--json"]) == 0
    data = json.loads(capsys.readouterr().out)
    assert data[0]["verdict"] == "GO"
    assert os.path.getmtime(tmp_path / "game.exe") == before["game.exe"]
    assert main(["survey", str(tmp_path / "game.exe")]) == 0
    assert "verdict: GO" in capsys.readouterr().out


def test_cli_missing_path(capsys):
    assert main(["survey", "Z:/does/not/exist"]) == 2


@pytest.mark.skipif(not os.path.isfile(os.path.join(SYSWOW64, "notepad.exe")), reason="needs SysWOW64")
def test_real_system_executable():
    r = survey_file(os.path.join(SYSWOW64, "notepad.exe"), REGISTRY)
    assert r.machine == "x86" and r.imports_total > 0


def test_host_coverage_is_read_from_the_windows_layer():
    # engine 1.2: the survey knows which imports the host implements without a generated file.
    from animus.survey import scan_host_imports
    reg = scan_host_imports()
    assert "GetTickCount" in reg["kernel32.dll"]
    assert "DirectDrawCreate" in reg["ddraw.dll"]
    assert "Direct3DCreate8" in reg["d3d8.dll"]
    assert "GetComputerNameA" in reg["kernel32.dll"]   # literal DLL name in IMPORT(...)
    assert sum(len(v) for v in reg.values()) > 300


def test_imports_by_ordinal_count_by_their_export_name(tmp_path):
    # dsound.dll ordinal 1 is DirectSoundCreate; an ordinal the loader does not know stays missing.
    exe = write_exe(tmp_path, "g.exe", {"dsound.dll": [1, 5]})
    r = survey_file(exe, {"dsound.dll": {"DirectSoundCreate"}})
    assert r.imports_implemented == 1
    assert r.imports_missing == {"dsound.dll": ["#5"]}
