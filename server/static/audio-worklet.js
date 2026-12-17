// AudioWorkletProcessor reading 48 kHz stereo float PCM from WASM SharedArrayBuffer ring buffer.
class HookshotAudioProcessor extends AudioWorkletProcessor {
  constructor() {
    super();
    this.ringPtr = 0;
    this.memory = null;
    this.port.onmessage = (ev) => {
      if (ev.data && ev.data.type === "init") {
        this.ringPtr = ev.data.ringPtr;
        this.memory = ev.data.memory;
      }
    };
  }

  process(_inputs, outputs) {
    const out = outputs[0];
    if (!out || out.length === 0) return true;
    const chL = out[0];
    const chR = out[1] || out[0];
    chL.fill(0);
    if (chR !== chL) chR.fill(0);

    if (!this.memory || !this.ringPtr) return true;

    const buf = this.memory.buffer;
    const u32 = new Uint32Array(buf, this.ringPtr, 6);
    const capacity = u32[4] || 8192;
    const writePos = Atomics.load(u32, 0);
    let readPos = Atomics.load(u32, 1);
    const avail = (writePos - readPos) >>> 0;
    const frames = Math.min(chL.length, avail);

    if (frames > 0) {
      const samples = new Float32Array(buf, this.ringPtr + 24, capacity * 2);
      for (let i = 0; i < frames; i++) {
        const idx = ((readPos + i) % capacity) * 2;
        chL[i] = samples[idx];
        if (chR !== chL) chR[i] = samples[idx + 1];
      }
      Atomics.store(u32, 1, (readPos + frames) >>> 0);
    }
    return true;
  }
}

registerProcessor("hookshot-audio-processor", HookshotAudioProcessor);
