"""Direct3D 8 scenes drawn by the reference rasterizer and by the WebGPU backend in headless
Chromium give the same pixels (tests/c/gpu_parity.c, host/web/gpu.js).

Needs Emscripten, Node with playwright-core, and a Chromium with WebGPU; ANIMUS_CHROMIUM names
its executable when it is not on the default path."""

import json
import os
import re
import shutil
import subprocess
import threading

import pytest

from animus import web
from animus.build import ROOT, emcc, engine_sources
from test_browser import CHECK, pytestmark  # noqa: F401  (same skip: Emscripten and playwright-core)

SCENES = ["triangle", "textured", "blend", "alphatest", "depth", "stencil", "lock", "rtt", "pixelshader"]

# A channel may differ by this much; a scene may have this share of pixels beyond it, at
# triangle edges and where the depths of two triangles cross.
CHANNEL_TOLERANCE = 6
PIXEL_SHARE = 0.01

PAGE = """<!doctype html>
<meta charset="utf-8">
<canvas id="gpu" width="160" height="120"></canvas>
<script type="module">
import { initGpu } from "./gpu.js";
const names = %(names)s;
const reference = [], frames = [];
const finish = (line) => { console.log(line); globalThis.parityResult = line; };
globalThis.parity = {
  reference(scene, data, w, h) { reference[scene] = { w, h, data }; },
  gpu(scene) { frames[scene] = globalThis.animusGpu.snapshot(); },
  async done(n, failures, heap, flag) {
    const results = [];
    for (let i = 0; i < n; i++) {
      let g = null;
      try { g = await frames[i]; } catch (e) { console.warn(`parity scene ${names[i]}: ${e}`); }
      const r = reference[i];
      if (!r || !g || r.w !== g.w || r.h !== g.h) { results.push({ name: names[i], ok: false, off: -1, worst: -1 }); continue; }
      let off = 0, worst = 0;
      for (let p = 0; p < r.data.length; p += 4) {
        const d = Math.max(Math.abs(r.data[p] - g.data[p]), Math.abs(r.data[p + 1] - g.data[p + 1]),
                           Math.abs(r.data[p + 2] - g.data[p + 2]));
        if (d > worst) worst = d;
        if (d > %(tol)d) off++;
      }
      results.push({ name: names[i], ok: off <= r.w * r.h * %(share)f, off, worst });
    }
    for (const r of results) console.log(`parity scene ${r.name}: ${r.off} pixels off, worst channel difference ${r.worst}`);
    const ok = results.filter((r) => r.ok).length;
    const errors = globalThis.animusGpu ? globalThis.animusGpu.errors.length : 0;
    finish(`parity: ${ok} of ${n} scenes match, ${failures} call failures, ${errors} WebGPU errors`);
    if (heap) Atomics.store(heap, flag, 1);
  },
};
// The comparison reads the offscreen render targets; a headless software adapter cannot always
// present a WebGPU canvas, so none is attached here.
const gpu = await initGpu(null);
if (!gpu) finish("parity: no WebGPU adapter");
else {
  const { default: createModule } = await import("./parity.mjs");
  await createModule({ print: (t) => console.log(t), printErr: (t) => console.warn(t) });
}
</script>
"""

# Run from tools/animus so playwright-core resolves from its node_modules.
DRIVER = """
import { chromium } from "playwright-core";
const [url, executablePath] = [process.env.PARITY_URL, process.env.ANIMUS_CHROMIUM];
const browser = await chromium.launch({ executablePath: executablePath || undefined,
  args: ["--enable-unsafe-webgpu", "--enable-features=Vulkan", "--use-angle=swiftshader"] });
const page = await browser.newPage();
const logs = [];
page.on("console", (m) => logs.push(`${m.type()}: ${m.text()}`));
page.on("pageerror", (e) => logs.push(`pageerror: ${e.message}`));
let crashed = false;
page.on("crash", () => { crashed = true; logs.push("page crashed"); });
await page.goto(url);
let result = null;
const deadline = Date.now() + 150000;
while (!result && !crashed && Date.now() < deadline) {
  result = await page.evaluate(() => globalThis.parityResult || null).catch(() => null);
  if (!result && !crashed) await page.waitForTimeout(500).catch(() => {});
}
console.log(JSON.stringify({ result, logs: logs.slice(-60) }));
await browser.close().catch(() => {});
"""


def _build(out):
    sources = [p for p in engine_sources("web") if p.name not in ("main.c", "headless.c", "web.c")]
    cmd = emcc() + ["-O1", "-std=gnu11", "-w", "-fno-strict-aliasing", "-pthread", f"-I{ROOT / 'runtime'}",
                    str(ROOT / "tests" / "c" / "gpu_parity.c")] + [str(s) for s in sources] + [
        "-sALLOW_MEMORY_GROWTH=1", "-sMAXIMUM_MEMORY=4GB", "-sINITIAL_MEMORY=2048MB", "-sSTACK_SIZE=8MB",
        "-sPTHREAD_POOL_SIZE=4", "-sDEFAULT_PTHREAD_STACK_SIZE=4MB", "-sPROXY_TO_PTHREAD=1",
        "-sENVIRONMENT=web,worker", "-sMODULARIZE=1", "-sEXPORT_ES6=1", "-o", str(out / "parity.mjs")]
    r = subprocess.run(cmd, capture_output=True, text=True)
    assert r.returncode == 0, r.stderr[-4000:]


def test_gpu_matches_reference_rasterizer(tmp_path):
    # Requirement: the GPU backend draws what the reference rasterizer draws.
    out = tmp_path / "web"
    out.mkdir()
    _build(out)
    shutil.copy2(ROOT / "host" / "web" / "gpu.js", out / "gpu.js")
    page = PAGE % {"names": json.dumps(SCENES), "tol": CHANNEL_TOLERANCE, "share": PIXEL_SHARE}
    (out / "index.html").write_text(page, encoding="utf-8")
    with web.serve_dir(out, 0) as httpd:
        port = httpd.server_address[1]
        threading.Thread(target=httpd.serve_forever, daemon=True).start()
        env = dict(os.environ, PARITY_URL=f"http://127.0.0.1:{port}/index.html")
        r = subprocess.run(["node", "--input-type=module"], input=DRIVER, capture_output=True, text=True,
                           timeout=240, cwd=CHECK.parent, env=env)
        httpd.shutdown()
    report = json.loads(r.stdout.strip().splitlines()[-1]) if r.stdout.strip() else {"raw": r.stderr}
    detail = json.dumps(report, indent=1)[-6000:]
    result = report.get("result") or ""
    print(result)
    for line in report.get("logs", []):
        if "parity scene" in line:
            print(line)
    if result.startswith("parity: no WebGPU"):
        pytest.skip("this Chromium has no WebGPU adapter")
    m = re.match(r"parity: (\d+) of (\d+) scenes match, (\d+) call failures, (\d+) WebGPU errors", result)
    assert m, detail
    assert m.groups() == (str(len(SCENES)), str(len(SCENES)), "0", "0"), detail
