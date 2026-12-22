// 聲音解碼（在 worker 裡跑）：Opus → PCM，直接交給 AudioWorklet，中間不經過主執行緒，
// 主執行緒被版面或系統卡住時聲音才不會跟著斷。

import { parseAudio } from './protocol.js';

const FRAME = 480;

export class AudioPipe {
  constructor(onEvent) {
    this.onEvent = onEvent;
    this.port = null;
    this.dec = null;
    this.enabled = false;
    this.lastSeq = -1;
    this.errors = 0;
    this.info = { level: 0, target: 0, underruns: 0, trimmed: 0 };
    this.lost = 0;
    this.pts = 0;
  }

  setPort(port) {
    this.port = port;
    port.onmessage = (e) => {
      this.info = e.data;
    };
  }

  /** AudioContext 沒在跑的時候 worklet 不會取走資料，繼續送只會在記憶體裡越堆越多 */
  setEnabled(on) {
    if (this.enabled === on) return;
    this.enabled = on;
    this.lastSeq = -1;
    this.port?.postMessage({ flush: true });
  }

  relink() {
    this.lastSeq = -1;
  }

  packet(buf) {
    if (!this.enabled || !this.port || typeof AudioDecoder === 'undefined') return;
    const p = parseAudio(buf);
    if (!p) return;
    if (this.lastSeq >= 0) {
      const step = (p.seq - this.lastSeq) & 0xffff;
      // 不保序的通道會有晚到的封包，時間已經過了就不要插回去
      if (step === 0 || step > 0x8000) return;
      if (step > 1) {
        this.lost += step - 1;
        // 補上等長的空檔，水位才不會因為掉包越來越低；掉太多就當成重新開始
        if (step <= 6) this.#gap(step - 1);
      }
    }
    this.lastSeq = p.seq;
    const d = this.#decoder();
    if (!d) return;
    // 解碼器給的時間戳記沒有用到，用自己的計數避開 ptsMs 繞回
    this.pts += 10000;
    try {
      d.decode(new EncodedAudioChunk({ type: 'key', timestamp: this.pts, data: p.data }));
    } catch {
      this.#failed();
    }
  }

  #gap(n) {
    this.port.postMessage({ gap: n * FRAME });
  }

  #decoder() {
    if (this.dec && this.dec.state === 'configured') return this.dec;
    const d = new AudioDecoder({
      output: (a) => {
        const n = a.numberOfFrames;
        const l = new Float32Array(n);
        const r = new Float32Array(n);
        a.copyTo(l, { planeIndex: 0, format: 'f32-planar' });
        a.copyTo(r, { planeIndex: a.numberOfChannels > 1 ? 1 : 0, format: 'f32-planar' });
        a.close();
        if (d === this.dec && this.enabled) this.port.postMessage({ l, r }, [l.buffer, r.buffer]);
      },
      error: () => {
        if (d === this.dec) this.#failed();
      },
    });
    this.dec = d;
    try {
      d.configure({ codec: 'opus', sampleRate: 48000, numberOfChannels: 2 });
    } catch {
      this.#failed();
      return null;
    }
    return d;
  }

  #failed() {
    const d = this.dec;
    this.dec = null;
    if (d && d.state !== 'closed') d.close();
    if (++this.errors <= 5) this.onEvent(`audio-decoder-error count=${this.errors}`);
  }

  dispose() {
    const d = this.dec;
    this.dec = null;
    if (d && d.state !== 'closed') d.close();
    this.port?.close();
    this.port = null;
  }
}
