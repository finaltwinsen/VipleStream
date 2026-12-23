// 聲音解碼（在 worker 裡跑）：Opus 或 ADPCM → PCM，直接交給 AudioWorklet，中間不經過主執行緒，
// 主執行緒被版面或系統卡住時聲音才不會跟著斷。

import { decodeAdpcm } from './adpcm.js';
import { parseAudio } from './protocol.js';

const FRAME = 480;
const OPUS = { codec: 'opus', sampleRate: 48000, numberOfChannels: 2 };
const MAX_BAD = 3; // 連續失敗這麼多次，中間一次都沒解出來：這個解碼器不能用
const NO_SOUND = 500; // 要了 ADPCM 還一直來 Opus（約 5 秒）：閘道做不到

export class AudioPipe {
  /**
   * @param {(e: string) => void} onEvent
   * @param {() => void} onPlain 這裡解不開 Opus，要請閘道改送 ADPCM。每次重新連上都要再說一次，看 plain
   * @param {() => void} onSilent 確定不會有聲音
   */
  constructor(onEvent, onPlain, onSilent) {
    this.onEvent = onEvent;
    this.onPlain = onPlain;
    this.onSilent = onSilent;
    this.plain = typeof AudioDecoder === 'undefined';
    this.bad = 0;
    this.unusable = 0;
    this.port = null;
    this.dec = null;
    this.enabled = false;
    this.lastSeq = -1;
    this.errors = 0;
    this.info = { level: 0, target: 0, underruns: 0, trimmed: 0 };
    this.lost = 0;
    this.pts = 0;
  }

  /** §REVIEW-1223 R4 M2：Safari 26 以前沒有 AudioDecoder，也有瀏覽器有它卻不收 Opus。以前是默默丟掉、整場無聲 */
  async probe() {
    if (this.plain) return;
    const ok = await AudioDecoder.isConfigSupported(OPUS).then((r) => r.supported, () => false);
    if (!ok) this.#goPlain();
  }

  #goPlain() {
    if (this.plain) return;
    this.plain = true;
    this.onEvent('audio opus not supported');
    this.onPlain();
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
    if (!this.enabled || !this.port) return;
    const p = parseAudio(buf);
    if (!p) return;
    if (p.type !== 4 && this.plain) {
      if (++this.unusable === NO_SOUND) this.onSilent(); // 剛換過來時會有幾包舊的，不算
      return;
    }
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
    if (p.type === 4) {
      const a = decodeAdpcm(p.data);
      if (a) this.port.postMessage(a, [a.l.buffer, a.r.buffer]);
      return;
    }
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
        this.bad = 0;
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
      d.configure(OPUS);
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
    if (++this.bad >= MAX_BAD) this.#goPlain();
  }

  dispose() {
    const d = this.dec;
    this.dec = null;
    if (d && d.state !== 'closed') d.close();
    this.port?.close();
    this.port = null;
  }
}
