// Plays the engine's mixed output: a ring of interleaved stereo floats in shared memory, with
// read and write indices (in frames) the engine and this processor share.
class AnimusAudio extends AudioWorkletProcessor {
  constructor() {
    super();
    this.ring = null;
    this.port.onmessage = (e) => {
      const { buffer, ringPtr, frames, readPtr, writePtr } = e.data;
      this.samples = new Float32Array(buffer, ringPtr, frames * 2);
      this.indices = new Int32Array(buffer, readPtr, 1);
      this.writeIndex = new Int32Array(buffer, writePtr, 1);
      this.frames = frames;
    };
  }

  process(_inputs, outputs) {
    const out = outputs[0];
    const left = out[0], right = out[1] || out[0];
    if (!this.samples) { left.fill(0); right.fill(0); return true; }
    let r = Atomics.load(this.indices, 0);
    const w = Atomics.load(this.writeIndex, 0);
    for (let i = 0; i < left.length; i++) {
      if (r === w) { left[i] = 0; right[i] = 0; continue; }
      left[i] = this.samples[2 * r];
      right[i] = this.samples[2 * r + 1];
      r = (r + 1) % this.frames;
    }
    Atomics.store(this.indices, 0, r);
    return true;
  }
}
registerProcessor("animus-audio", AnimusAudio);
