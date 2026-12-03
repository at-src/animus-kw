"""Test programs run natively through the headless host: frames are presented, screenshots
match what the program drew."""

import subprocess

from animus.build import build
from programs import big_exe, gdi_window_exe, seh_exe, two_dlls_exe


def read_ppm(path):
    data = path.read_bytes()
    parts = data.split(b"\n", 3)
    w, h = map(int, parts[1].split())
    return w, h, parts[3]


def test_gdi_window_presents_frames(tmp_path):
    game = tmp_path / "game"
    game.mkdir()
    gdi_window_exe(game / "gdi.exe", seconds_ms=1500)
    binary, stats = build(str(game / "gdi.exe"), str(tmp_path / "out"), "native")
    assert not stats["unsupported"]
    shots = tmp_path / "shots"
    shots.mkdir()
    r = subprocess.run([str(binary), "--game", str(game), "--exe", "gdi.exe", "--save", str(tmp_path / "save"),
                        "--host", "shots=1", "--host", f"shots_dir={shots}", "--host", f"audio={tmp_path / 'sound.wav'}"],
                       capture_output=True, timeout=60)
    assert r.returncode == 5, r.stderr[-2000:]
    # The sound file's header gives the size of what was written, however short the run.
    wav = (tmp_path / "sound.wav").read_bytes()
    assert wav[:4] == b"RIFF" and wav[8:16] == b"WAVEfmt "
    assert int.from_bytes(wav[40:44], "little") == len(wav) - 44
    assert int.from_bytes(wav[4:8], "little") == len(wav) - 8
    w, h, px = read_ppm(next(shots.glob("frame_*.ppm")))
    assert (w, h) == (640, 480)
    # The window's area is blue (COLORREF 0x00c04020 = r 0x20, g 0x40, b 0xc0).
    assert px[(100 * w + 200) * 3:(100 * w + 200) * 3 + 3] == bytes([0x20, 0x40, 0xc0])
    yellow = sum(1 for i in range(0, len(px), 3) if px[i:i + 3] == b"\xff\xff\x00")
    assert yellow > 50


def test_structured_exceptions(tmp_path):
    game = tmp_path / "game"
    game.mkdir()
    seh_exe(game / "seh.exe")
    seh_exe(game / "lost.exe", unhandled=True)
    def run(exe):
        binary, _ = build(str(game / exe), str(tmp_path / exe.replace(".", "_")), "native")
        return subprocess.run([str(binary), "--game", str(game), "--exe", exe, "--save", str(tmp_path / "save")],
                              capture_output=True, timeout=60)
    r = run("seh.exe")
    assert r.returncode == 5, r.stderr[-2000:]
    r = run("lost.exe")
    assert r.returncode == 3
    assert b'"kind":"raise-exception"' in r.stderr and b"not handled" in r.stderr

def test_large_executable_loads(tmp_path):
    # engine 4.1: an image larger than the allocator's mapping threshold loads and runs.
    game = tmp_path / "game"
    game.mkdir()
    big_exe(game / "big.exe")
    binary, _ = build(str(game / "big.exe"), str(tmp_path / "out"), "native")
    r = subprocess.run([str(binary), "--game", str(game), "--exe", "big.exe", "--save", str(tmp_path / "save")],
                       capture_output=True, timeout=60)
    assert r.returncode == 4, r.stderr[-2000:]

def test_game_dlls_are_translated_and_moved(tmp_path):
    # engine 4.1, 4.2: the game's own DLLs are translated with the executable; a DLL whose
    # preferred base is taken loads elsewhere with its relocations applied, at the base it
    # was translated at, and its entry point runs on load.
    game = tmp_path / "game"
    game.mkdir()
    two_dlls_exe(game)
    binary, stats = build(str(game / "dlls.exe"), str(tmp_path / "out"), "native")
    assert len(stats["dlls"]) == 2 and stats["dlls"][0] != stats["dlls"][1]
    r = subprocess.run([str(binary), "--game", str(game), "--exe", "dlls.exe", "--save", str(tmp_path / "save")],
                       capture_output=True, timeout=60)
    assert r.returncode == 34, r.stderr[-2000:]