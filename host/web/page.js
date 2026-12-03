// The page around the game: copies the player's game folder into the origin's private file
// system once, starts the engine on a worker, draws frames and forwards input.

import { initGpu } from "./gpu.js";

const config = await (await fetch("config.json")).json();
const $ = (id) => document.getElementById(id);
const canvas = $("screen");
const ctx = canvas.getContext("2d");
const statusEl = $("status");
document.title = $("title").textContent = config.name || "Animus";

function status(text) { statusEl.textContent = text; }

// ---------------------------------------------------------------- private storage

async function opfsRoot() { return navigator.storage.getDirectory(); }

async function hasGame() {
  try {
    const game = await (await opfsRoot()).getDirectoryHandle("game");
    await findFile(game, config.exe);
    return true;
  } catch { return false; }
}

async function findFile(dir, path) {
  const parts = path.split(/[\\/]/);
  let d = dir;
  for (let i = 0; i < parts.length - 1; i++) d = await d.getDirectoryHandle(parts[i]);
  return d.getFileHandle(parts[parts.length - 1]);
}

async function* walk(dirHandle, prefix = "") {
  for await (const [name, handle] of dirHandle.entries()) {
    const path = prefix ? `${prefix}/${name}` : name;
    if (handle.kind === "directory") yield* walk(handle, path);
    else yield [path, handle];
  }
}

async function copyInto(files) {
  // files: array of [relativePath, File]
  const root = await opfsRoot();
  const game = await root.getDirectoryHandle("game", { create: true });
  const total = files.reduce((n, [, f]) => n + f.size, 0) || 1;
  let done = 0;
  const bar = $("copy");
  bar.hidden = false;
  for (const [path, file] of files) {
    const parts = path.split("/");
    let d = game;
    for (let i = 0; i < parts.length - 1; i++) d = await d.getDirectoryHandle(parts[i], { create: true });
    const out = await (await d.getFileHandle(parts[parts.length - 1], { create: true })).createWritable();
    await out.write(file);
    await out.close();
    done += file.size;
    bar.value = done / total;
    status(`Copying ${path} (${Math.round(100 * done / total)}%)`);
  }
  bar.hidden = true;
}

async function pickFolder() {
  let files = [];
  if (window.showDirectoryPicker) {
    const dir = await window.showDirectoryPicker();
    for await (const [path, handle] of walk(dir)) files.push([path, await handle.getFile()]);
  } else {
    const input = Object.assign(document.createElement("input"), { type: "file", webkitdirectory: true });
    await new Promise((resolve) => { input.onchange = resolve; input.click(); });
    files = [...input.files].map((f) => [f.webkitRelativePath.split("/").slice(1).join("/"), f]);
  }
  const exe = files.find(([p]) => p.toLowerCase() === config.exe.toLowerCase());
  if (!exe) { status(`That folder has no ${config.exe}. Choose the folder the game is installed in.`); return; }
  await copyInto(files);
  status("Game files copied.");
  $("picked").textContent = `${files.length} files`;
  $("play").disabled = false;
}

// A same-origin file list (config.files_url): for a copy the player serves to themselves.
async function loadFromServer() {
  const list = await (await fetch(config.files_url)).json();
  const base = new URL(config.files_url, location.href);
  const files = [];
  for (const path of list) {
    const blob = await (await fetch(new URL(path.split("/").map(encodeURIComponent).join("/"), base))).blob();
    files.push([path, blob]);
  }
  await copyInto(files);
  $("picked").textContent = `${files.length} files`;
  $("play").disabled = false;
}

async function forget() {
  const root = await opfsRoot();
  for (const name of ["game", "save"]) {
    try { await root.removeEntry(name, { recursive: true }); } catch {}
  }
  $("play").disabled = true;
  $("picked").textContent = "";
  status("Copied files removed.");
}

// ---------------------------------------------------------------- frames and input

const page = {
  showFrame(rgba, w, h) {
    if (canvas.width !== w || canvas.height !== h) { canvas.width = w; canvas.height = h; }
    ctx.putImageData(new ImageData(new Uint8ClampedArray(rgba), w, h), 0, 0);
  },
};
globalThis.animusPage = page;

// KeyboardEvent.code -> Windows virtual-key code
const VK = {
  Backspace: 8, Tab: 9, Enter: 13, ShiftLeft: 16, ShiftRight: 16, ControlLeft: 17, ControlRight: 17,
  AltLeft: 18, AltRight: 18, Pause: 19, CapsLock: 20, Escape: 27, Space: 32, PageUp: 33, PageDown: 34,
  End: 35, Home: 36, ArrowLeft: 37, ArrowUp: 38, ArrowRight: 39, ArrowDown: 40, Insert: 45, Delete: 46,
  Semicolon: 186, Equal: 187, Comma: 188, Minus: 189, Period: 190, Slash: 191, Backquote: 192,
  BracketLeft: 219, Backslash: 220, BracketRight: 221, Quote: 222,
  NumpadMultiply: 106, NumpadAdd: 107, NumpadSubtract: 109, NumpadDecimal: 110, NumpadDivide: 111,
};
function vkOf(e) {
  if (VK[e.code] !== undefined) return VK[e.code];
  if (/^Key[A-Z]$/.test(e.code)) return e.code.charCodeAt(3);
  if (/^Digit[0-9]$/.test(e.code)) return e.code.charCodeAt(5);
  if (/^F([1-9]|1[0-2])$/.test(e.code)) return 111 + Number(e.code.slice(1));
  if (/^Numpad[0-9]$/.test(e.code)) return 96 + Number(e.code.slice(6));
  return 0;
}

function hookInput(module) {
  const key = (down) => (e) => {
    const vk = vkOf(e);
    if (!vk) return;
    e.preventDefault();
    module._animus_key(vk, down ? 1 : 0);
  };
  canvas.addEventListener("keydown", key(true));
  canvas.addEventListener("keyup", key(false));
  const pos = (e) => {
    const r = canvas.getBoundingClientRect();
    // object-fit: contain letterboxes the picture inside the element
    const scale = Math.min(r.width / canvas.width, r.height / canvas.height);
    const ox = (r.width - canvas.width * scale) / 2, oy = (r.height - canvas.height * scale) / 2;
    return [Math.round((e.clientX - r.left - ox) / scale), Math.round((e.clientY - r.top - oy) / scale)];
  };
  canvas.addEventListener("mousemove", (e) => module._animus_mouse_move(...pos(e)));
  canvas.addEventListener("mousedown", (e) => {
    canvas.focus();
    module._animus_mouse_move(...pos(e));
    module._animus_mouse_button([0, 2, 1][e.button] ?? 0, 1);
    e.preventDefault();
  });
  canvas.addEventListener("mouseup", (e) => { module._animus_mouse_button([0, 2, 1][e.button] ?? 0, 0); e.preventDefault(); });
  canvas.addEventListener("contextmenu", (e) => e.preventDefault());
  document.addEventListener("keydown", (e) => {
    if (e.altKey && e.code === "Enter") { canvas.requestFullscreen?.(); e.preventDefault(); }
  });
}

// ---------------------------------------------------------------- audio

async function startAudio(module) {
  const ctx = new AudioContext({ sampleRate: 44100 });
  await ctx.audioWorklet.addModule("audio-worklet.js");
  const node = new AudioWorkletNode(ctx, "animus-audio", { outputChannelCount: [2] });
  node.connect(ctx.destination);
  const info = module._animus_audio_info() >> 2;
  const [ringPtr, frames, readPtr, writePtr] = module.HEAP32.slice(info, info + 4);
  node.port.postMessage({ buffer: module.wasmMemory.buffer, ringPtr, frames, readPtr, writePtr });
  const resume = () => ctx.state !== "running" && ctx.resume();
  canvas.addEventListener("pointerdown", resume);
  canvas.addEventListener("keydown", resume);
  resume();
}

// ---------------------------------------------------------------- start

async function play() {
  if (!crossOriginIsolated) { status("This page must be served with cross-origin isolation (use `animus serve`)."); return; }
  $("play").disabled = true;
  status("Starting...");
  const args = ["--game", "/opfs/game", "--exe", config.exe, "--save", "/opfs/save",
                "--guest-root", config.guest_root || "C:\\Game"];
  if (config.cd_label) args.push("--cd-label", config.cd_label);
  if (config.cd_folder) args.push("--cd-folder", config.cd_folder);
  if (config.registry) args.push("--host", "registry=/registry.txt");
  if (config.stand_ins) args.push("--host", "stand_ins=/stand_ins.txt");
  // With a WebGPU device the engine draws Direct3D on the GPU (gpu.js); without one, in software.
  const gpu = await initGpu($("gpu"));
  const { default: createModule } = await import("./animus.mjs");
  const module = await createModule({
    arguments: args,
    print: (t) => console.log(t),
    printErr: (t) => { console.warn(t); if (t.includes('"fatal"')) { document.body.classList.remove("running"); status(t); } },
    preRun: [(m) => {
      if (config.registry) m.FS.writeFile("/registry.txt", config.registry);
      if (config.stand_ins) m.FS.writeFile("/stand_ins.txt", config.stand_ins);
    }],
  });
  // The last frame the GPU presented, as { w, h, data } with RGBA bytes, or null.
  module.gpuSnapshot = () => (gpu ? gpu.snapshot() : Promise.resolve(null));
  hookInput(module);
  startAudio(module);
  canvas.focus();
  status("Running. Click the picture to give it the keyboard; Alt+Enter for full screen.");
  document.body.classList.add("running");
}

$("pick").onclick = () => pickFolder().catch((e) => status(String(e)));
$("forget").onclick = () => forget().catch((e) => status(String(e)));
$("play").onclick = () => play().catch((e) => status(String(e)));

const params = new URLSearchParams(location.search);
if (await hasGame()) { $("play").disabled = false; $("picked").textContent = "Game files already copied."; }
else if (config.files_url && params.has("autoload")) await loadFromServer().catch((e) => status(String(e)));
else status(`Choose the folder where ${config.name || "the game"} is installed (it contains ${config.exe}).`);
if (params.has("autoplay") && !$("play").disabled) play().catch((e) => status(String(e)));
