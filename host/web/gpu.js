// Executes the GPU recorder's command stream (runtime/gpu.h) with WebGPU on the page's main
// thread. Render targets, depth-stencil buffers and textures live on the GPU; each Present
// copies the back buffer to the GPU canvas. The fragment shader runs the fixed-function
// texture stages the reference rasterizer (runtime/raster.c) implements.

const CMD = { TARGET: 1, CLEAR: 2, TEXTURE: 3, DRAW: 4, PRESENT: 5, UPLOAD: 6, READBACK: 7, PROGRAM: 8 };
const VERTEX_FLOATS = 32;
const PIPELINE_WORDS = 16;
const MAX_TEX = 8;
const UNIFORM_WORDS = 12 + MAX_TEX * 16 + 32;   // ... then 8 pixel shader constants
const DRAW_WORDS = 8 + PIPELINE_WORDS + MAX_TEX + UNIFORM_WORDS + 1;   // ... then the program key
const UNIFORM_SLOT = 768;              // bytes per draw, a multiple of the 256-byte offset alignment
const NO_ALPHA = new Set([22, 23, 24]); // X8R8G8B8, R5G6B5, X1R5G5B5: alpha reads as 1

const COMMON_WGSL = /* wgsl */ `
struct Stage {
  colorop: i32, ca1: i32, ca2: i32, ca0: i32,
  alphaop: i32, aa1: i32, aa2: i32, aa0: i32,
  temp: i32, tci: i32, au: i32, av: i32,
  mag: i32, minf: i32, mip: i32, has: i32,
}
struct U {
  flags: u32, alpharef: i32, alphafunc: i32, tfactor: u32,
  fog: vec4f,
  size: vec2f, pad: vec2f,
  st: array<Stage, 8>,
  psc: array<vec4f, 8>,
}
@group(0) @binding(0) var<uniform> u: U;
struct VIn {
  @location(0) pos: vec4f, @location(1) diffuse: vec4f, @location(2) specular: vec4f,
  @location(3) t01: vec4f, @location(4) t23: vec4f, @location(5) t45: vec4f, @location(6) t67: vec4f,
  @location(7) misc: vec4f,
}
struct VOut {
  @builtin(position) pos: vec4f,
  @location(0) diffuse: vec4f, @location(1) specular: vec4f,
  @location(2) t01: vec4f, @location(3) t23: vec4f, @location(4) t45: vec4f, @location(5) t67: vec4f,
  @location(6) fog: f32, @location(7) @interpolate(flat) lod: f32,
}

// Screen pixels and rhw to clip space: (ndc.x * w, ndc.y * w, z * w, w) with w = 1 / rhw.
@vertex fn vs(v: VIn) -> VOut {
  var o: VOut;
  let w = 1.0 / v.pos.w;
  let nx = v.pos.x / u.size.x * 2.0 - 1.0;
  let ny = 1.0 - v.pos.y / u.size.y * 2.0;
  o.pos = vec4f(nx * w, ny * w, v.pos.z * w, w);
  o.diffuse = v.diffuse; o.specular = v.specular;
  o.t01 = v.t01; o.t23 = v.t23; o.t45 = v.t45; o.t67 = v.t67;
  o.fog = v.misc.x; o.lod = v.misc.y;
  return o;
}

fn coords(v: VOut, i: i32) -> vec2f {
  switch i {
    case 0: { return v.t01.xy; }
    case 1: { return v.t01.zw; }
    case 2: { return v.t23.xy; }
    case 3: { return v.t23.zw; }
    case 4: { return v.t45.xy; }
    case 5: { return v.t45.zw; }
    case 6: { return v.t67.xy; }
    default: { return v.t67.zw; }
  }
}

fn unpack(c: u32) -> vec4f {
  return vec4f(f32((c >> 16u) & 255u), f32((c >> 8u) & 255u), f32(c & 255u), f32(c >> 24u)) / 255.0;
}

// Texture arguments: 0 diffuse, 1 current, 2 texture, 3 tfactor, 4 specular, 5 temp;
// 0x20 replicates alpha, 0x10 complements.
fn arg(a: i32, d: vec4f, cur: vec4f, tx: vec4f, tf: vec4f, sp: vec4f, tmp: vec4f) -> vec4f {
  var v = cur;
  switch (a & 15) {
    case 0: { v = d; }
    case 2: { v = tx; }
    case 3: { v = tf; }
    case 4: { v = sp; }
    case 5: { v = tmp; }
    default: { v = cur; }
  }
  if ((a & 0x20) != 0) { v = vec4f(v.w); }
  if ((a & 0x10) != 0) { v = vec4f(1.0) - v; }
  return v;
}

fn combine(op: i32, a1: vec4f, a2: vec4f, a0: vec4f, d: vec4f, cur: vec4f, tx: vec4f, tf: vec4f) -> vec4f {
  var r = a1;
  switch op {
    case 3: { r = a2; }
    case 4: { r = a1 * a2; }
    case 5: { r = a1 * a2 * 2.0; }
    case 6: { r = a1 * a2 * 4.0; }
    case 7: { r = a1 + a2; }
    case 8: { r = a1 + a2 - 0.5; }
    case 9: { r = (a1 + a2 - 0.5) * 2.0; }
    case 10: { r = a1 - a2; }
    case 11: { r = a1 + a2 - a1 * a2; }
    case 12: { r = a1 * d.w + a2 * (1.0 - d.w); }
    case 13: { r = a1 * tx.w + a2 * (1.0 - tx.w); }
    case 14: { r = a1 * tf.w + a2 * (1.0 - tf.w); }
    case 15: { r = a1 + a2 * (1.0 - tx.w); }
    case 16: { r = a1 * cur.w + a2 * (1.0 - cur.w); }
    case 25: { r = a0 + a1 * a2; }
    case 26: { r = a0 * a1 + (vec4f(1.0) - a0) * a2; }
    default: { r = a1; }
  }
  return r;
}

// One texture stage: [current, temp] in, [current, temp] out.
fn stage(st: Stage, v: VOut, ct: array<vec4f, 2>, tx: vec4f, tf: vec4f) -> array<vec4f, 2> {
  let cur = ct[0];
  let tmp = ct[1];
  let c1 = arg(st.ca1, v.diffuse, cur, tx, tf, v.specular, tmp);
  let c2 = arg(st.ca2, v.diffuse, cur, tx, tf, v.specular, tmp);
  let c0 = arg(st.ca0, v.diffuse, cur, tx, tf, v.specular, tmp);
  let a1 = arg(st.aa1, v.diffuse, cur, tx, tf, v.specular, tmp);
  let a2 = arg(st.aa2, v.diffuse, cur, tx, tf, v.specular, tmp);
  let a0 = arg(st.aa0, v.diffuse, cur, tx, tf, v.specular, tmp);
  var res: vec4f;
  if (st.colorop == 24) {   // DOTPRODUCT3
    let dp = 4.0 * dot(c1.xyz - 0.5, c2.xyz - 0.5);
    res = vec4f(clamp(dp, 0.0, 1.0));
  } else {
    let rgb = clamp(combine(st.colorop, c1, c2, c0, v.diffuse, cur, tx, tf).xyz, vec3f(0.0), vec3f(1.0));
    var al = cur.w;
    if (st.alphaop > 1) { al = clamp(combine(st.alphaop, a1, a2, a0, v.diffuse, cur, tx, tf).w, 0.0, 1.0); }
    res = vec4f(rgb, al);
  }
  if (st.temp != 0) { return array<vec4f, 2>(cur, res); }
  return array<vec4f, 2>(res, tmp);
}

fn cmp(func: i32, a: f32, b: f32) -> bool {
  switch func {
    case 1: { return false; }
    case 2: { return a < b; }
    case 3: { return a == b; }
    case 4: { return a <= b; }
    case 5: { return a > b; }
    case 6: { return a != b; }
    case 7: { return a >= b; }
    default: { return true; }
  }
}


`;

// The fragment shader for draws whose first `n` texture stages are enabled. Each stage reads
// its own texture through its own sampler, so the shader holds only the stages a draw uses.
function stagesWgsl(n) {
  let decl = "", body = "";
  for (let i = 0; i < n; i++) {
    decl += `@group(1) @binding(${i}) var t${i}: texture_2d<f32>;\n@group(1) @binding(${i + 8}) var s${i}: sampler;\n`;
    body += `
  {
    let st = u.st[${i}];
    var tx = vec4f(1.0);
    if (st.has != 0) { tx = textureSampleLevel(t${i}, s${i}, coords(v, st.tci), v.lod); }
    cur_tmp = stage(st, v, cur_tmp, tx, tf);
  }`;
  }
  return COMMON_WGSL + decl + `
@fragment fn fs(v: VOut) -> @location(0) vec4f {
  let tf = unpack(u.tfactor);
  var cur_tmp = array<vec4f, 2>(v.diffuse, vec4f(0.0));${body}
  var c = cur_tmp[0];
  if ((u.flags & 1u) != 0u) { c = vec4f(clamp(c.xyz + v.specular.xyz, vec3f(0.0), vec3f(1.0)), c.w); }
  if ((u.flags & 4u) != 0u && !cmp(u.alphafunc, c.w * 255.0, f32(u.alpharef))) { discard; }
  if ((u.flags & 2u) != 0u) {
    let f = clamp(v.fog, 0.0, 1.0);
    c = vec4f(c.xyz * f + u.fog.xyz * (1.0 - f), c.w);
  }
  return c;
}
`;
}

// The fragment shader for a pixel shader program: its translated `ps` (made by the engine
// from the shader's bytecode) with all eight textures, then alpha test and fog.
function programWgsl(ps) {
  let decl = "";
  for (let i = 0; i < 8; i++) decl += `@group(1) @binding(${i}) var t${i}: texture_2d<f32>;\n@group(1) @binding(${i + 8}) var s${i}: sampler;\n`;
  let cases = "";
  for (let i = 0; i < 7; i++) cases += `    case ${i}: { return textureSampleLevel(t${i}, s${i}, uv, 0.0); }\n`;
  return COMMON_WGSL + decl + `
fn tcoord(v: VOut, i: i32) -> vec4f { return vec4f(coords(v, i), 0.0, 1.0); }
fn tsample(i: i32, uv: vec2f) -> vec4f {
  switch i {
${cases}    default: { return textureSampleLevel(t7, s7, uv, 0.0); }
  }
}
` + ps + `
@fragment fn fs(v: VOut) -> @location(0) vec4f {
  var c = ps(v);
  if ((u.flags & 4u) != 0u && !cmp(u.alphafunc, c.w * 255.0, f32(u.alpharef))) { discard; }
  if ((u.flags & 2u) != 0u) {
    let f = clamp(v.fog, 0.0, 1.0);
    c = vec4f(c.xyz * f + u.fog.xyz * (1.0 - f), c.w);
  }
  return c;
}
`;
}

// Clears draw one triangle over the scissor rectangle: the colour is the blend constant, the
// depth comes from a viewport whose depth range is the clear value, the stencil value from
// the stencil reference.
const CLEAR_WGSL = /* wgsl */ `
@vertex fn vs(@builtin(vertex_index) i: u32) -> @builtin(position) vec4f {
  let p = vec2f(f32((i << 1u) & 2u), f32(i & 2u)) * 2.0 - 1.0;
  return vec4f(p, 0.5, 1.0);
}
@fragment fn fs() -> @location(0) vec4f { return vec4f(1.0); }
`;

const BLIT_WGSL = /* wgsl */ `
@group(0) @binding(0) var src: texture_2d<f32>;
@vertex fn vs(@builtin(vertex_index) i: u32) -> @builtin(position) vec4f {
  let p = vec2f(f32((i << 1u) & 2u), f32(i & 2u)) * 2.0 - 1.0;
  return vec4f(p, 0.0, 1.0);
}
@fragment fn fs(@builtin(position) p: vec4f) -> @location(0) vec4f {
  return vec4f(textureLoad(src, vec2i(p.xy), 0).xyz, 1.0);
}
`;

const COMPARE = [null, "never", "less", "equal", "less-equal", "greater", "not-equal", "greater-equal", "always"];
const STENCIL_OP = [null, "keep", "zero", "replace", "increment-clamp", "decrement-clamp", "invert", "increment-wrap",
                    "decrement-wrap"];
const BLEND_FACTOR = [null, "zero", "one", "src", "one-minus-src", "src-alpha", "one-minus-src-alpha", "dst-alpha",
                      "one-minus-dst-alpha", "dst", "one-minus-dst", "src-alpha-saturated", "src-alpha",
                      "one-minus-src-alpha"];
const BLEND_OP = [null, "add", "subtract", "reverse-subtract", "min", "max"];
const compareOf = (f) => COMPARE[f] || "always";
const stencilOpOf = (o) => STENCIL_OP[o] || "keep";
const factorOf = (f) => BLEND_FACTOR[f] || "one";

class Executor {
  constructor(device, canvas, features) {
    this.device = device;
    this.queue = device.queue;
    this.canvas = canvas;
    this.unclipped = features.has("depth-clip-control");
    this.depthFormat = features.has("depth32float-stencil8") ? "depth32float-stencil8" : "depth24plus-stencil8";
    this.targets = new Map();
    this.depths = new Map();
    this.textures = new Map();
    this.pipelines = new Map();
    this.texGroups = new Map();
    this.serial = 0;
    this.presented = null;
    this.frames = 0;
    this.errors = [];
    device.addEventListener?.("uncapturederror", (e) => {
      if (this.errors.length < 20) this.errors.push(e.error.message);
      console.warn("webgpu: " + e.error.message);
    });
    device.lost?.then((info) => console.warn(`webgpu: device lost: ${info.message}`));
    this.stageModules = [];
    this.programs = new Map();
    this.programModules = new Map();
    const clear = device.createShaderModule({ code: CLEAR_WGSL });
    const blit = device.createShaderModule({ code: BLIT_WGSL });
    this.modules = { clear, blit };
    this.samplers = new Map();
    this.uniformLayout = device.createBindGroupLayout({ entries: [{
      binding: 0, visibility: GPUShaderStage.VERTEX | GPUShaderStage.FRAGMENT,
      buffer: { type: "uniform", hasDynamicOffset: true, minBindingSize: UNIFORM_WORDS * 4 } }] });
    this.textureLayout = device.createBindGroupLayout({ entries: [
      ...Array.from({ length: MAX_TEX }, (_, i) => ({
        binding: i, visibility: GPUShaderStage.FRAGMENT, texture: { sampleType: "float" } })),
      ...Array.from({ length: MAX_TEX }, (_, i) => ({
        binding: i + MAX_TEX, visibility: GPUShaderStage.FRAGMENT, sampler: { type: "filtering" } })),
    ] });
    this.drawLayout = device.createPipelineLayout({ bindGroupLayouts: [this.uniformLayout, this.textureLayout] });
    this.clearLayout = device.createPipelineLayout({ bindGroupLayouts: [] });
    this.white = device.createTexture({ size: [1, 1], format: "bgra8unorm",
                                        usage: GPUTextureUsage.TEXTURE_BINDING | GPUTextureUsage.COPY_DST });
    this.queue.writeTexture({ texture: this.white }, new Uint8Array([255, 255, 255, 255]), { bytesPerRow: 4 }, [1, 1]);
    this.whiteView = this.white.createView();
    if (canvas) {
      this.context = canvas.getContext("webgpu");
      this.canvasFormat = navigator.gpu.getPreferredCanvasFormat();
      this.context.configure({ device, format: this.canvasFormat, alphaMode: "opaque" });
      this.blitPipeline = device.createRenderPipeline({
        layout: "auto",
        vertex: { module: blit, entryPoint: "vs" },
        fragment: { module: blit, entryPoint: "fs", targets: [{ format: this.canvasFormat }] },
        primitive: { topology: "triangle-list" },
      });
    }
  }

  // ------------------------------------------------------------ resources

  target(addr, w, h, format) {
    let t = this.targets.get(addr);
    if (!t || t.w !== w || t.h !== h) {
      const tex = this.device.createTexture({ size: [w, h], format: "rgba8unorm",
        usage: GPUTextureUsage.RENDER_ATTACHMENT | GPUTextureUsage.COPY_SRC | GPUTextureUsage.TEXTURE_BINDING |
               GPUTextureUsage.COPY_DST });
      t = { tex, view: tex.createView(), w, h, fresh: true };
      this.targets.set(addr, t);
    }
    t.noAlpha = NO_ALPHA.has(format);
    return t;
  }

  depth(id, w, h) {
    if (!id) return null;
    const key = `${id}:${w}x${h}`;
    let d = this.depths.get(key);
    if (!d) {
      const tex = this.device.createTexture({ size: [w, h], format: this.depthFormat,
                                              usage: GPUTextureUsage.RENDER_ATTACHMENT });
      d = { tex, view: tex.createView(), fresh: true };
      this.depths.set(key, d);
    }
    return d;
  }

  upload(words, at) {
    const id = words[at + 1], gen = words[at + 2], levels = words[at + 3];
    let p = at + 4;
    const sizes = [];
    for (let l = 0; l < levels; l++) {
      const w = words[p], h = words[p + 1];
      sizes.push([w, h, p + 2]);
      p += 2 + w * h;
    }
    // Only a level chain the GPU can hold: each level half the size of the one before.
    let usable = 1;
    while (usable < sizes.length && sizes[usable][0] === Math.max(1, sizes[0][0] >> usable) &&
           sizes[usable][1] === Math.max(1, sizes[0][1] >> usable)) usable++;
    const [w0, h0] = sizes[0];
    const tex = this.device.createTexture({ size: [w0, h0], mipLevelCount: usable, format: "bgra8unorm",
                                            usage: GPUTextureUsage.TEXTURE_BINDING | GPUTextureUsage.COPY_DST });
    for (let l = 0; l < usable; l++) {
      const [w, h, off] = sizes[l];
      const data = words.slice(off, off + w * h);
      this.queue.writeTexture({ texture: tex, mipLevel: l }, data, { bytesPerRow: w * 4 }, [w, h]);
    }
    const old = this.textures.get(id);
    if (old) this.garbage.push(old.tex);
    this.textures.set(id, { tex, view: tex.createView(), gen, serial: ++this.serial });
    return p;
  }

  programModule(key) {
    let m = this.programModules.get(key);
    if (!m) {
      m = this.device.createShaderModule({ code: programWgsl(this.programs.get(key) || "fn ps(v: VOut) -> vec4f { return v.diffuse; }") });
      this.programModules.set(key, m);
    }
    return m;
  }

  stageModule(n) {
    if (!this.stageModules[n]) this.stageModules[n] = this.device.createShaderModule({ code: stagesWgsl(n) });
    return this.stageModules[n];
  }

  // The number of leading texture stages a draw enables (colorop above DISABLE).
  static activeStages(words, uAt) {
    let n = 0;
    while (n < MAX_TEX && words[uAt + 12 + 16 * n] > 1) n++;
    return n;
  }

  // A sampler for a stage: 1 wrap, 2 mirror, 3 clamp, 4 border (clamped, as the reference
  // rasterizer does); point or linear filtering; nearest mip level, or level 0 without mips.
  sampler(au, av, mag, min, mip) {
    const key = `${au},${av},${mag},${min},${mip}`;
    let smp = this.samplers.get(key);
    if (!smp) {
      const mode = (m) => (m === 2 ? "mirror-repeat" : m === 3 || m === 4 ? "clamp-to-edge" : "repeat");
      smp = this.device.createSampler({ addressModeU: mode(au), addressModeV: mode(av),
        magFilter: mag >= 2 ? "linear" : "nearest", minFilter: min >= 2 ? "linear" : "nearest",
        mipmapFilter: "nearest", lodMaxClamp: mip ? 32 : 0 });
      this.samplers.set(key, smp);
    }
    return smp;
  }

  textureGroup(words, at, uAt) {
    const entries = [];
    let key = "";
    for (let i = 0; i < MAX_TEX; i++) {
      const t = words[at + i] ? this.textures.get(words[at + i]) : null;
      const b = uAt + 12 + 16 * i;
      const sk = [words[b + 10], words[b + 11], words[b + 12], words[b + 13], words[b + 14]];
      key += (t ? t.serial : 0) + ":" + sk.join(".") + ",";
      entries.push({ binding: i, resource: t ? t.view : this.whiteView });
      entries.push({ binding: i + MAX_TEX, resource: this.sampler(...sk) });
    }
    let g = this.texGroups.get(key);
    if (!g) {
      if (this.texGroups.size > 1024) this.texGroups.clear();
      g = this.device.createBindGroup({ layout: this.textureLayout, entries });
      this.texGroups.set(key, g);
    }
    return g;
  }

  // ------------------------------------------------------------ pipelines

  depthStencil(p, hasDepth) {
    if (!hasDepth) return undefined;
    const [zen, zwrite, zfunc, sen, sfunc, sfail, szfail, spass, , smask, swmask] = p.slice(4, 15);
    const face = sen ? { compare: compareOf(sfunc), failOp: stencilOpOf(sfail), depthFailOp: stencilOpOf(szfail),
                         passOp: stencilOpOf(spass) }
                     : { compare: "always", failOp: "keep", depthFailOp: "keep", passOp: "keep" };
    return { format: this.depthFormat, depthWriteEnabled: !!(zen && zwrite), depthCompare: zen ? compareOf(zfunc) : "always",
             stencilFront: face, stencilBack: face, stencilReadMask: sen ? smask & 255 : 0xff,
             stencilWriteMask: sen ? swmask & 255 : 0 };
  }

  drawPipeline(p, topology, hasDepth, noAlpha, stages, program) {
    // The stencil reference is set per draw, so it is not part of the pipeline.
    const key = `${program ? "p" + program : stages}|${topology}|${hasDepth}|${noAlpha}|${Array.from(p, (v, i) => (i === 12 ? 0 : v)).join(",")}`;
    let pipe = this.pipelines.get(key);
    if (pipe) return pipe;
    const [blend, src, dst, op] = p;
    let blendState;
    if (blend) {
      const operation = BLEND_OP[op] || "add";
      const minmax = operation === "min" || operation === "max";
      const comp = { operation, srcFactor: minmax ? "one" : factorOf(src), dstFactor: minmax ? "one" : factorOf(dst) };
      blendState = { color: comp, alpha: comp };
    }
    let writeMask = p[15] & 0xf;
    if (noAlpha) writeMask &= 7;
    const primitive = { topology: ["triangle-list", "line-list", "point-list"][topology], cullMode: "none" };
    if (this.unclipped && hasDepth) primitive.unclippedDepth = true;
    const attributes = Array.from({ length: 8 }, (_, i) => ({ shaderLocation: i, offset: 16 * i, format: "float32x4" }));
    pipe = this.device.createRenderPipeline({
      layout: this.drawLayout,
      vertex: { module: program ? this.programModule(program) : this.stageModule(stages), entryPoint: "vs",
                buffers: [{ arrayStride: VERTEX_FLOATS * 4, attributes }] },
      fragment: { module: program ? this.programModule(program) : this.stageModule(stages), entryPoint: "fs", targets: [{ format: "rgba8unorm", blend: blendState, writeMask }] },
      primitive,
      depthStencil: this.depthStencil(p, hasDepth),
    });
    this.pipelines.set(key, pipe);
    return pipe;
  }

  clearPipeline(flags, hasDepth) {
    const key = `clear|${flags}|${hasDepth}`;
    let pipe = this.pipelines.get(key);
    if (pipe) return pipe;
    const comp = { operation: "add", srcFactor: "constant", dstFactor: "zero" };
    const face = { compare: "always", failOp: "keep", depthFailOp: "keep", passOp: "replace" };
    pipe = this.device.createRenderPipeline({
      layout: this.clearLayout,
      vertex: { module: this.modules.clear, entryPoint: "vs" },
      fragment: { module: this.modules.clear, entryPoint: "fs",
                  targets: [{ format: "rgba8unorm", blend: { color: comp, alpha: comp }, writeMask: flags & 1 ? 0xf : 0 }] },
      primitive: { topology: "triangle-list" },
      depthStencil: hasDepth ? { format: this.depthFormat, depthWriteEnabled: !!(flags & 2), depthCompare: "always",
                                 stencilFront: face, stencilBack: face, stencilReadMask: 0xff,
                                 stencilWriteMask: flags & 4 ? 0xff : 0 } : undefined,
    });
    this.pipelines.set(key, pipe);
    return pipe;
  }

  // ------------------------------------------------------------ the stream

  execute(buffer, ptr, nwords, vptr, nverts) {
    const words = new Uint32Array(buffer, ptr, nwords);
    const floats = new Float32Array(buffer, ptr, nwords);
    this.garbage = [];
    let draws = 0;
    for (let at = 0; at < nwords;) {
      const c = words[at];
      if (c === CMD.TARGET) at += 6;
      else if (c === CMD.CLEAR) at += 9;
      else if (c === CMD.PRESENT) at += 5;
      else if (c === CMD.UPLOAD) at += 5 + words[at + 2] * words[at + 3];
      else if (c === CMD.READBACK) at += 8;
      else if (c === CMD.PROGRAM) at += 3 + Math.ceil(words[at + 2] / 4);
      else if (c === CMD.DRAW) { draws++; at += DRAW_WORDS; }
      else if (c === CMD.TEXTURE) {
        let p = at + 4;
        for (let l = 0; l < words[at + 3]; l++) p += 2 + words[p] * words[p + 1];
        at = p;
      } else { console.warn(`webgpu: unknown command ${c}`); return; }
    }
    const device = this.device;
    let vbuf = null, ubuf = null, ugroup = null, ustage = null;
    if (nverts) {
      vbuf = device.createBuffer({ size: nverts * VERTEX_FLOATS * 4, usage: GPUBufferUsage.VERTEX | GPUBufferUsage.COPY_DST });
      this.queue.writeBuffer(vbuf, 0, new Float32Array(buffer, vptr, nverts * VERTEX_FLOATS).slice());
    }
    if (draws) {
      ubuf = device.createBuffer({ size: draws * UNIFORM_SLOT, usage: GPUBufferUsage.UNIFORM | GPUBufferUsage.COPY_DST });
      ugroup = device.createBindGroup({ layout: this.uniformLayout,
                                        entries: [{ binding: 0, resource: { buffer: ubuf, size: UNIFORM_WORDS * 4 } }] });
      ustage = new Uint32Array(draws * UNIFORM_SLOT / 4);
    }
    const enc = device.createCommandEncoder();
    let pass = null, passColor = null, passDepth = null;
    let color = null, depth = null;
    let slot = 0;
    const endPass = () => { if (pass) { pass.end(); pass = null; } };
    const readbacks = [];
    const beginPass = () => {
      if (pass && passColor === color && passDepth === depth) return;
      endPass();
      const att = { view: color.view, loadOp: color.fresh ? "clear" : "load", storeOp: "store",
                    clearValue: { r: 0, g: 0, b: 0, a: color.noAlpha ? 1 : 0 } };
      const desc = { colorAttachments: [att] };
      if (depth) {
        desc.depthStencilAttachment = { view: depth.view, depthLoadOp: depth.fresh ? "clear" : "load", depthStoreOp: "store",
                                        depthClearValue: 1, stencilLoadOp: depth.fresh ? "clear" : "load",
                                        stencilStoreOp: "store", stencilClearValue: 0 };
        depth.fresh = false;
      }
      color.fresh = false;
      pass = enc.beginRenderPass(desc);
      passColor = color;
      passDepth = depth;
      if (vbuf) pass.setVertexBuffer(0, vbuf);
      pass.setViewport(0, 0, color.w, color.h, 0, 1);
    };
    const scissor = (x0, y0, x1, y1) => {
      x0 = Math.min(x0, color.w); y0 = Math.min(y0, color.h);
      x1 = Math.min(Math.max(x1, x0), color.w); y1 = Math.min(Math.max(y1, y0), color.h);
      if (x1 <= x0 || y1 <= y0) return false;
      pass.setScissorRect(x0, y0, x1 - x0, y1 - y0);
      return true;
    };
    for (let at = 0; at < nwords;) {
      const c = words[at];
      if (c === CMD.TARGET) {
        color = this.target(words[at + 1], words[at + 2], words[at + 3], words[at + 4]);
        depth = this.depth(words[at + 5], words[at + 2], words[at + 3]);
        at += 6;
      } else if (c === CMD.CLEAR) {
        const [x0, y0, x1, y1, flags, argb] = words.subarray(at + 1, at + 7);
        const z = Math.min(1, Math.max(0, floats[at + 7]));
        at += 9;
        if (!color) continue;
        beginPass();
        if (!scissor(x0, y0, x1, y1)) continue;
        pass.setPipeline(this.clearPipeline(flags & (depth ? 7 : 1), !!depth));
        pass.setBlendConstant({ r: ((argb >>> 16) & 255) / 255, g: ((argb >>> 8) & 255) / 255, b: (argb & 255) / 255,
                                a: color.noAlpha ? 1 : (argb >>> 24) / 255 });
        pass.setStencilReference(words[at - 1] & 255);
        pass.setViewport(0, 0, color.w, color.h, z, z);
        pass.draw(3);
        pass.setViewport(0, 0, color.w, color.h, 0, 1);
      } else if (c === CMD.UPLOAD) {
        // The guest's pixels for a target, as ARGB words.
        const t = this.target(words[at + 1], words[at + 2], words[at + 3], words[at + 4]);
        const n = t.w * t.h;
        const rgba = new Uint8Array(n * 4);
        const src = words.subarray(at + 5, at + 5 + n);
        for (let i = 0; i < n; i++) {
          const v = src[i];
          rgba[4 * i] = (v >>> 16) & 255; rgba[4 * i + 1] = (v >>> 8) & 255; rgba[4 * i + 2] = v & 255;
          rgba[4 * i + 3] = t.noAlpha ? 255 : v >>> 24;
        }
        at += 5 + n;
        if (pass && passColor === t) endPass();
        this.queue.writeTexture({ texture: t.tex }, rgba, { bytesPerRow: t.w * 4 }, [t.w, t.h]);
        t.fresh = false;
      } else if (c === CMD.PROGRAM) {
        const key = words[at + 1], n = words[at + 2];
        const bytes = new Uint8Array(buffer, ptr + 4 * (at + 3), n).slice();
        if (!this.programs.has(key)) this.programs.set(key, new TextDecoder().decode(bytes));
        at += 3 + Math.ceil(n / 4);
      } else if (c === CMD.READBACK) {
        const t = this.target(words[at + 1], words[at + 2], words[at + 3], words[at + 4]);
        const job = { t, format: words[at + 4], dst: words[at + 5], pitch: words[at + 6], flag: words[at + 7] };
        at += 8;
        endPass();
        job.row = Math.ceil(t.w * 4 / 256) * 256;
        job.buf = device.createBuffer({ size: job.row * t.h, usage: GPUBufferUsage.COPY_DST | GPUBufferUsage.MAP_READ });
        enc.copyTextureToBuffer({ texture: t.tex }, { buffer: job.buf, bytesPerRow: job.row }, [t.w, t.h]);
        readbacks.push(job);
      } else if (c === CMD.TEXTURE) {
        at = this.upload(words, at);
      } else if (c === CMD.DRAW) {
        const topology = words[at + 1], first = words[at + 2], count = words[at + 3];
        const [x0, y0, x1, y1] = words.subarray(at + 4, at + 8);
        const p = words.subarray(at + 8, at + 8 + PIPELINE_WORDS);
        const texAt = at + 8 + PIPELINE_WORDS;
        const uAt = texAt + MAX_TEX;
        ustage.set(words.subarray(uAt, uAt + UNIFORM_WORDS), slot * UNIFORM_SLOT / 4);
        const mySlot = slot++;
        at += DRAW_WORDS;
        if (!color || !count) continue;
        beginPass();
        if (!scissor(x0, y0, x1, y1)) continue;
        const program = words[uAt + UNIFORM_WORDS];
        pass.setPipeline(this.drawPipeline(p, topology, !!depth, color.noAlpha, Executor.activeStages(words, uAt), program));
        pass.setBindGroup(0, ugroup, [mySlot * UNIFORM_SLOT]);
        pass.setBindGroup(1, this.textureGroup(words, texAt, uAt));
        pass.setStencilReference(p[12] & 255);
        pass.draw(count, 1, first, 0);
      } else if (c === CMD.PRESENT) {
        const t = this.target(words[at + 1], words[at + 2], words[at + 3], words[at + 4]);
        at += 5;
        endPass();
        this.presented = t;
        this.frames++;
        if (this.context) {
          if (this.canvas.width !== t.w || this.canvas.height !== t.h) { this.canvas.width = t.w; this.canvas.height = t.h; }
          const blit = enc.beginRenderPass({ colorAttachments: [{ view: this.context.getCurrentTexture().createView(),
                                                                  loadOp: "clear", storeOp: "store" }] });
          blit.setPipeline(this.blitPipeline);
          blit.setBindGroup(0, device.createBindGroup({ layout: this.blitPipeline.getBindGroupLayout(0),
                                                        entries: [{ binding: 0, resource: t.view }] }));
          blit.draw(3);
          blit.end();
          this.canvas.hidden = false;
        }
      } else break;
    }
    endPass();
    if (ubuf) this.queue.writeBuffer(ubuf, 0, ustage);
    this.queue.submit([enc.finish()]);
    vbuf?.destroy();
    ubuf?.destroy();
    for (const t of this.garbage) t.destroy();
    this.garbage = [];
    for (const job of readbacks) this.finishReadback(buffer, job);
  }

  // Writes a target's pixels into guest memory in the target's format, then raises the flag
  // the program's thread waits on.
  async finishReadback(buffer, job) {
    const { t, format, dst, pitch, flag } = job;
    try {
      await job.buf.mapAsync(GPUMapMode.READ);
      const src = new Uint8Array(job.buf.getMappedRange());
      const out = new Uint8Array(buffer);
      for (let y = 0; y < t.h; y++) {
        const s0 = y * job.row, d0 = dst + y * pitch;
        for (let x = 0; x < t.w; x++) {
          const r = src[s0 + 4 * x], g = src[s0 + 4 * x + 1], b = src[s0 + 4 * x + 2];
          const a = t.noAlpha ? 255 : src[s0 + 4 * x + 3];
          if (format === 22 || format === 21) {
            const d = d0 + 4 * x;
            out[d] = b; out[d + 1] = g; out[d + 2] = r; out[d + 3] = a;
          } else {
            let v;
            if (format === 23) v = ((r >> 3) << 11) | ((g >> 2) << 5) | (b >> 3);
            else v = ((r >> 3) << 10) | ((g >> 3) << 5) | (b >> 3) | (format === 25 && a >= 128 ? 0x8000 : 0);
            const d = d0 + 2 * x;
            out[d] = v & 255; out[d + 1] = v >> 8;
          }
        }
      }
      job.buf.unmap();
    } catch (e) {
      console.warn(`webgpu: read-back: ${e}`);
    }
    job.buf.destroy();
    const flags = new Int32Array(buffer);
    Atomics.store(flags, flag >>> 2, 1);
    Atomics.notify(flags, flag >>> 2);
  }

  // The last presented frame as RGBA bytes, read back from the GPU.
  async snapshot() {
    const t = this.presented;
    if (!t) return null;
    const row = Math.ceil(t.w * 4 / 256) * 256;
    const buf = this.device.createBuffer({ size: row * t.h, usage: GPUBufferUsage.COPY_DST | GPUBufferUsage.MAP_READ });
    const enc = this.device.createCommandEncoder();
    enc.copyTextureToBuffer({ texture: t.tex }, { buffer: buf, bytesPerRow: row }, [t.w, t.h]);
    this.queue.submit([enc.finish()]);
    await buf.mapAsync(GPUMapMode.READ);
    const src = new Uint8Array(buf.getMappedRange());
    const data = new Uint8Array(t.w * t.h * 4);
    for (let y = 0; y < t.h; y++) data.set(src.subarray(y * row, y * row + t.w * 4), y * t.w * 4);
    buf.unmap();
    buf.destroy();
    if (t.noAlpha) for (let i = 3; i < data.length; i += 4) data[i] = 255;
    return { w: t.w, h: t.h, data };
  }
}

// Requests a WebGPU device. Returns the executor, also as globalThis.animusGpu, or null when
// the browser has no adapter; the engine then draws with the reference rasterizer.
export async function initGpu(canvas) {
  if (!navigator.gpu) return null;
  try {
    const adapter = await navigator.gpu.requestAdapter();
    if (!adapter) return null;
    const wanted = ["depth-clip-control", "depth32float-stencil8"].filter((f) => adapter.features.has(f));
    const device = await adapter.requestDevice({ requiredFeatures: wanted });
    const gpu = new Executor(device, canvas, new Set(wanted));
    gpu.adapter = adapter;   // keeps the adapter, and the instance behind it, alive with the device
    globalThis.animusGpu = gpu;
    return gpu;
  } catch (e) {
    console.warn(`webgpu: ${e}`);
    return null;
  }
}
