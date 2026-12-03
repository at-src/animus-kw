// Opens a staged browser build in headless Chromium, lets it load the game files from the
// same origin and play, then reports whether frames were drawn (read back from the GPU when
// the page draws Direct3D with WebGPU) and saves a screenshot.
//   node browser_check.mjs <url> <screenshot.png> <seconds> [chromium executable]
import { chromium } from "playwright-core";

const [url, shot, seconds = "20", executablePath] = process.argv.slice(2);
const browser = await chromium.launch({
  executablePath: executablePath || undefined,
  // A WebGPU canvas presents in headless Chromium only with ANGLE on SwiftShader.
  args: ["--enable-unsafe-webgpu", "--enable-features=Vulkan", "--use-angle=swiftshader",
         "--autoplay-policy=no-user-gesture-required"],
});
const page = await browser.newPage();
const logs = [];
page.on("console", (m) => logs.push(`${m.type()}: ${m.text()}`));
page.on("pageerror", (e) => logs.push(`pageerror: ${e.message}`));
await page.goto(url);
const deadline = Date.now() + Number(seconds) * 1000;
let drawn = false, size = [0, 0], gpuFrames = false;
while (Date.now() < deadline) {
  const r = await page.evaluate(async () => {
    const status = document.getElementById("status").textContent;
    const count = (d) => {
      let lit = 0;
      for (let i = 0; i < d.length; i += 4 * 97) if (d[i] || d[i + 1] || d[i + 2]) lit++;
      return lit;
    };
    // Direct3D frames drawn with WebGPU are read back from the GPU (gpu.js).
    const gpu = globalThis.animusGpu;
    if (gpu && gpu.presented) {
      const s = await gpu.snapshot();
      if (s) return { lit: count(s.data), w: s.w, h: s.h, status, gpu: true };
    }
    const c = document.getElementById("screen");
    const d = c.getContext("2d").getImageData(0, 0, c.width, c.height).data;
    return { lit: count(d), w: c.width, h: c.height, status, gpu: false };
  });
  size = [r.w, r.h];
  gpuFrames = r.gpu;
  if (r.lit > 20) { drawn = true; break; }
  await page.waitForTimeout(500);
}
await page.waitForTimeout(500);
await page.locator("#screen").screenshot({ path: shot });
const status = await page.evaluate(() => document.getElementById("status").textContent);
console.log(JSON.stringify({ drawn, size, gpu: gpuFrames, status, logs: logs.slice(-40) }));
await browser.close();
process.exit(drawn ? 0 : 1);
