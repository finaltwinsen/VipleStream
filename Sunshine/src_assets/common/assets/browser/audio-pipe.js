// 聲音解碼（在 worker 裡跑）：Opus 或 ADPCM → PCM，直接交給 AudioWorklet，中間不經過主執行緒，
// 主執行緒被版面或系統卡住時聲音才不會跟著斷。這裡只認「是第幾包」，什麼時候放由 audio-worklet.js 決定。

import { decodeAdpcm } from './adpcm.js';
import { parseAudio } from './protocol.js';

const OPUS = { codec: 'opus', sampleRate: 48000, numberOfChannels: 2 };
const MAX_BAD = 3; // 連續失敗這麼多次，中間一次都沒解出來：這個解碼器不能用
const NO_SOUND = 500; // 要了 ADPCM 還一直來 Opus（約 5 秒）：閘道做不到
const SEEN = 256; // 記住最近收過哪些；同一包可能從兩條路、又跟著後面的封包再來一次
const WAITING = 100; // 缺口後面最多等這麼多包（1 秒），再多就是播放端沒在動
const JUMP = 1000; // 重新連上：跟之前的分開，不要被當成掉了一大段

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
    this.errors = 0;
    this.info = { level: 0, target: 0, underruns: 0, trimmed: 0, lost: 0 };
    this.top = 65536; // 收到的最後一包，序號展開成不會繞回的
    this.fresh = true; // 還沒有上一包可以比
    this.seen = new Float64Array(SEEN).fill(-1);
    this.first = 0; // 這一段從哪一包開始；更前面的是夾帶來的，不需要
    this.next = 0; // 下一個要解的
    this.wait = new Map(); // 到了、前面還有缺口的
    this.hurry = false; // 播放端快沒東西放了：缺口不等了
    this.fed = 0; // 送進解碼器幾包了
    this.meta = new Map(); // 送進解碼器、還沒出來的：第幾個送進去的 → 它是哪一包
    this.via = 0;
    this.parsed = { type: 0, seq: 0, clock: undefined, old: [], data: null };
    this.chunkInit = { type: 'key', timestamp: 0, data: null };
    this.freeWait = []; // 重用每包的排隊物件，不在每包配置一個
    this.freeMeta = [];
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
      if (!e.data.hurry) {
        this.info = e.data;
        return;
      }
      this.hurry = true;
      this.#drain();
    };
  }

  /** AudioContext 沒在跑的時候 worklet 不會取走資料，繼續送只會在記憶體裡越堆越多 */
  setEnabled(on) {
    if (this.enabled === on) return;
    this.enabled = on;
    this.relink();
  }

  relink() {
    this.fresh = true;
    this.hurry = false;
    this.wait.clear();
    this.meta.clear();
    this.freeWait.length = 0;
    this.freeMeta.length = 0;
    this.parsed.old.length = 0;
    this.port?.postMessage({ reset: true });
  }

  /** @param {0|1|2} [via] 從哪裡來的：WebSocket、DataChannel、RTP */
  packet(buf, via = 0) {
    if (!this.enabled || !this.port) return;
    const p = parseAudio(buf, this.parsed);
    if (!p) return;
    if (p.type !== 4 && this.plain) {
      if (++this.unusable === NO_SOUND) this.onSilent(); // 剛換過來時會有幾包舊的，不算
      return;
    }
    if (this.fresh) {
      this.fresh = false;
      this.top += JUMP;
      this.top += (p.seq - this.top) & 0xffff;
      this.first = this.next = this.top--;
    }
    const n = this.top + (((p.seq - this.top) << 16) >> 16);
    // DataChannel 那一份只是 RTP 確定收得到之前的備份，常常晚很多，不算換路
    if (n > this.top && !(via === 1 && this.via === 2)) this.via = via;
    for (const o of p.old) this.#frame(n - o.back, p.type, o.data, p.clock - o.ago, via);
    this.#frame(n, p.type, p.data, p.clock, via);
    this.#drain();
  }

  /** 換路之後才從舊的那條來的：照放，但不算進該留多少（via＝-1） */
  #frame(n, type, data, t, from) {
    if (n < this.first || n <= this.top - SEEN || this.seen[n % SEEN] === n) return;
    this.seen[n % SEEN] = n;
    this.top = Math.max(this.top, n);
    const via = from === this.via ? from : -1;
    if (n >= this.next) {
      let item = this.freeWait.pop();
      if (item) { item.type = type; item.data = data; item.t = t; item.via = via; item.at = performance.now(); }
      else item = { type, data, t, via, at: performance.now() };
      this.wait.set(n, item);
    } else this.port.postMessage({ n, t, via }); // 已經放棄的才來：不解了，但播放端要知道它晚了多少，下次才留得夠
  }

  /**
   * 照順序解。Opus 前後包互相參考，補回來的那一包照到達的順序解的話，它跟後面幾包都會壞：實測掉 10%、一次掉 3 包時
   * 有 15% 的聲音壞掉，照順序只有 0.5%。所以缺口後面的先等著，播放端快放到那裡了才跳過去
   */
  #drain() {
    for (;;) {
      if (!this.wait.has(this.next)) {
        if (!this.wait.size || !(this.hurry || this.wait.size > WAITING)) return;
        this.next = Math.min(...this.wait.keys());
      }
      const f = this.wait.get(this.next);
      this.wait.delete(this.next);
      this.hurry = false; // 只跳這一個缺口；還是不夠的話播放端會再說一次
      this.#decode(this.next++, f);
      if (this.freeWait.length < SEEN) { f.data = null; this.freeWait.push(f); }
    }
  }

  #decode(n, { type, data, t, via, at }) {
    const held = performance.now() - at;
    if (type === 4) {
      const a = decodeAdpcm(data);
      if (a) this.port.postMessage({ n, t, via, held, ...a }, [a.l.buffer, a.r.buffer]);
      return;
    }
    const d = this.#decoder();
    if (!d) return;
    // 時間戳給「第幾個送進去的」，不給它在時間軸上的位置：Chrome 解出來的時間是自己從頭累計的，中間缺一包之後就全部對不上
    const k = this.fed++;
    let m = this.freeMeta.pop();
    if (m) { m.n = n; m.t = t; m.via = via; m.held = held; }
    else m = { n, t, via, held };
    this.meta.set(k, m);
    if (this.meta.size > SEEN) this.meta.delete(this.meta.keys().next().value); // 解壞掉的不會出來
    try {
      const chunk = this.chunkInit;
      chunk.timestamp = k * 10000;
      chunk.data = data;
      d.decode(new EncodedAudioChunk(chunk));
    } catch {
      this.#failed();
    }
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
        const k = Math.round(a.timestamp / 10000);
        a.close();
        const meta = this.meta.get(k);
        if (d !== this.dec || !meta) return; // 解碼器換過，或中間重新連上了
        this.meta.delete(k);
        this.port.postMessage({ ...meta, l, r }, [l.buffer, r.buffer]);
        if (this.freeMeta.length < SEEN) this.freeMeta.push(meta);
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
    this.meta.clear();
    if (d && d.state !== 'closed') d.close();
    if (++this.errors <= 5) this.onEvent(`audio-decoder-error count=${this.errors}`);
    if (++this.bad >= MAX_BAD) this.#goPlain();
  }

  dispose() {
    const d = this.dec;
    this.dec = null;
    if (d && d.state !== 'closed') d.close();
    this.wait.clear();
    this.meta.clear();
    this.freeWait.length = 0;
    this.freeMeta.length = 0;
    this.parsed.old.length = 0;
    this.port?.close();
    this.port = null;
  }
}
