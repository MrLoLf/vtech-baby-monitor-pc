// AudioWorklet: mic Float32 @ context rate -> downsample to 8 kHz ->
// s16le chunks of 160 samples (20 ms = 320 bytes, SPEEX frame size).
class TalkProcessor extends AudioWorkletProcessor {
  process(inputs) {
    const input = inputs[0];
    if (!input || !input[0] || input[0].length === 0) return true;
    const src = input[0];
    const ratio = sampleRate / 8000;
    // Linear-interpolation decimation to 8 kHz.
    const outLen = Math.floor(src.length / ratio);
    const out = new Float32Array(outLen);
    for (let i = 0; i < outLen; i++) {
      const pos = i * ratio;
      const idx = Math.floor(pos);
      const frac = pos - idx;
      const a = src[idx];
      const b = idx + 1 < src.length ? src[idx + 1] : a;
      out[i] = a + (b - a) * frac;
    }
    // Accumulate into 160-sample frames.
    if (!this._buf) this._buf = new Float32Array(0);
    let merged = new Float32Array(this._buf.length + out.length);
    merged.set(this._buf, 0);
    merged.set(out, this._buf.length);
    let off = 0;
    while (merged.length - off >= 160) {
      const frame = merged.subarray(off, off + 160);
      const i16 = new Int16Array(160);
      for (let j = 0; j < 160; j++) {
        let s = frame[j];
        s = s > 1 ? 1 : s < -1 ? -1 : s;
        i16[j] = s < 0 ? s * 0x8000 : s * 0x7fff;
      }
      this.port.postMessage(i16.buffer, [i16.buffer]);
      off += 160;
    }
    this._buf = merged.slice(off);
    return true;
  }
}
registerProcessor("talk-processor", TalkProcessor);