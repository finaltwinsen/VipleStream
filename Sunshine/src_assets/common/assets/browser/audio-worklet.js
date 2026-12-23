// 聲音的播放：每一包照序號放回它在時間軸上的位置，晚到的、從後面的封包補回來的只要還沒播到就接得上；
// 真的缺的用前面的聲音延續（audio-fill.js）。該留多少緩衝見 audio-delay.js，用微幅變速慢慢走過去。

import { CEILING, Delay } from './audio-delay.js';
import { Fill } from './audio-fill.js';

const RATE = 48000;
const MS = RATE / 1000;
const FRAME = 480; // 一包 10 ms
const SLOTS = 256; // 約 2.5 秒，比任何緩衝都長
const CAP = SLOTS * FRAME;
const CROSS = 192; // 補的與真的之間 4 ms 內換過去
const PAUSE = 6; // 主機那邊隔了比包數多這麼多格（60 ms）才送下一包：是它沒有聲音，不是路上晚到
const QUIET = 300 * MS; // 舊的閘道不說時間：放完之後這麼久才有下一包，當作主機沒有聲音
const LEAD = 12 * MS; // 剩這麼少時，缺口後面的要先解好送來
const SLACK = 60 * MS; // 超過上限再這麼多才直接跳，其他的用變速；剛接上或剛換路時，比該留的多這麼多就跳

class Ring extends AudioWorkletProcessor {
  constructor() {
    super();
    this.l = new Float32Array(CAP);
    this.r = new Float32Array(CAP);
    this.ids = new Float64Array(SLOTS).fill(-1); // 每一格現在放的是時間軸上的第幾包
    this.delay = new Delay();
    this.fill = new Fill();
    this.clock = 0; // 放了多少樣本，當時鐘用
    this.tick = 0;
    this.underruns = 0;
    this.trimmed = 0;
    this.lost = 0;
    this.rate = 1;
    this.src = null;
    this.reset();
    // 資料通道由主執行緒轉交過來，之後 worker 直接寫進來
    this.port.onmessage = (e) => {
      this.src = e.data.port;
      this.src.onmessage = (ev) => this.push(ev.data);
    };
  }

  reset() {
    this.ids.fill(-1);
    this.delay.reset();
    this.via = 0; // 現在走哪一條路
    this.top = -1; // 收到的最後一包（序號）
    this.topAt = 0; // 主機送出它的時間
    this.shift = 0; // 時間軸上的格子＝序號＋shift；主機停過聲音就往後移
    this.end = 0; // 時間軸上收到的最後一格的下一格
    this.read = 0; // 時間軸上放到哪裡（樣本，帶小數）；還沒開始放時是要從哪裡開始
    this.heard = 0; // 放完時停在哪裡：之前的都放過了
    this.playing = false;
    this.startAt = Infinity; // 什麼時候開始放 read 那一點
    this.dryAt = -1; // 什麼時候放完的；-1＝不是放完，或主機本來就停了
    this.mix = 1; // 真的聲音佔多少，1＝全部
    this.missing = -1;
    this.asked = -1;
  }

  push(m) {
    if (m.reset) {
      this.reset();
      return;
    }
    const { n, t, via = 0, held = 0 } = m; // held＝到了之後為了等前面的缺口，多放了幾毫秒才解；不是路上晚到
    if (m.l && this.top >= 0 && n > this.top) this.#extend(n, t);
    const f = n + this.shift;
    const moved = via >= 0 && via !== this.via;
    if (moved) {
      this.via = via;
      this.delay.reset(); // 換了一條路，舊的那條多會抖不算數
    }
    const target = via < 0 ? this.delay.target : this.delay.saw(this.clock - held * MS - f * FRAME, this.clock);
    if (!m.l) return; // 來不及放的，只算進該留多少
    const done = this.playing ? this.read : this.heard;
    if ((f + 1) * FRAME > done) this.#store(f, m.l, m.r);
    if (n > this.top) {
      this.top = n;
      this.topAt = t;
      this.end = f + 1;
    }
    if (!this.playing) {
      if ((f + 1) * FRAME > done) this.#resume(Math.max(f * FRAME, done), target);
    } else if (this.clock - this.read > (moved ? target + 2 * SLACK : this.delay.base + CEILING + SLACK)) {
      // 換到快很多的路：放得再快也要很久才追得上，直接跳到目標，中間用補的接過去
      this.trimmed++;
      this.read = this.clock - target;
      this.#cover();
    }
  }

  /** 新的一包跟上一包之間，主機有沒有停過聲音 */
  #extend(n, t) {
    let pause;
    if (t !== undefined && this.topAt !== undefined) {
      pause = Math.round(((t - this.topAt) | 0) / 10) - (n - this.top);
      if (pause < PAUSE) return;
    } else {
      if (this.dryAt < 0 || this.clock - this.dryAt < QUIET) return;
      pause = Math.round((this.clock - (n + this.shift) * FRAME - this.delay.base) / FRAME);
      if (pause < 1) return;
    }
    // 沒有聲音的那一段也是內容：不必補，更不算線路斷
    const from = this.top + this.shift + 1;
    this.shift += pause;
    const to = n + this.shift;
    const quiet = new Float32Array(FRAME);
    for (let f = Math.max(from, to - SLOTS + 8); f < to; f++) this.#store(f, quiet, quiet, f === from);
    if (!this.playing) this.dryAt = -1;
  }

  /** soft：從前一格的最後一個樣本滑到 0，接縫才不會有「啪」一聲 */
  #store(f, l, r, soft) {
    const slot = f % SLOTS;
    const at = slot * FRAME;
    const len = Math.min(FRAME, l.length);
    const before = (at - 1 + CAP) % CAP;
    const after = (at + FRAME) % CAP;
    if (soft && this.ids[(f - 1) % SLOTS] === f - 1) {
      for (let i = 0; i < CROSS; i++) {
        this.l[at + i] = this.l[before] * (1 - i / CROSS);
        this.r[at + i] = this.r[before] * (1 - i / CROSS);
      }
      this.l.fill(0, at + CROSS, at + FRAME);
      this.r.fill(0, at + CROSS, at + FRAME);
    } else {
      this.l.set(len === l.length ? l : l.subarray(0, len), at);
      this.r.set(len === r.length ? r : r.subarray(0, len), at);
      if (len < FRAME) {
        this.l.fill(0, at + len, at + FRAME);
        this.r.fill(0, at + len, at + FRAME);
      }
    }
    this.ids[slot] = f;
    // 內插要多看前一個與後兩個樣本；隔壁那一格還沒有的話先放接得上的值
    if (this.ids[(f - 1 + SLOTS) % SLOTS] !== f - 1) {
      this.l[before] = this.l[at];
      this.r[before] = this.r[at];
    }
    if (this.ids[(f + 1) % SLOTS] !== f + 1) {
      const last = at + FRAME - 1;
      for (let i = 0; i < 2; i++) {
        this.l[after + i] = this.l[last];
        this.r[after + i] = this.r[last];
      }
    }
  }

  /** 沒有東西可放的時候來了一包：從哪裡、什麼時候繼續。前面用補的撐著，多等一點換之後不再斷 */
  #resume(from, target) {
    if (this.startAt === Infinity) {
      if (this.dryAt >= 0) {
        this.underruns++;
        this.lost += Math.max(0, Math.round((from - this.heard) / FRAME));
        this.dryAt = -1;
      }
      this.read = from;
    } else this.read = Math.min(this.read, from);
    this.startAt = this.read + target;
  }

  #cover() {
    this.fill.start();
    this.mix = 0;
  }

  sample(buf, i, f) {
    // 四點 Hermite；線性內插在變速時會吃掉高頻
    const a = buf[(i - 1 + CAP) % CAP];
    const b = buf[i % CAP];
    const c = buf[(i + 1) % CAP];
    const d = buf[(i + 2) % CAP];
    const c1 = 0.5 * (c - a);
    const c2 = a - 2.5 * b + 2 * c - 0.5 * d;
    const c3 = 0.5 * (d - a) + 1.5 * (b - c);
    return ((c3 * f + c2) * f + c1) * f + b;
  }

  process(_in, outs) {
    const outL = outs[0][0];
    const outR = outs[0][1] || outL;
    const n = outL.length;
    const { fill, delay } = this;

    // 緩衝太多就放快一點、太少就放慢：0.5% 聽不出來，差很多時放寬。多太多（剛換到快的路、停住之後一次補齊）時跟以前一樣用 2%：
    // 1% 的話多出來的 0.2 秒要 20 秒才消得掉。真的不夠會先斷，那時直接補到目標，不靠這個
    const err = (this.clock - this.read - delay.target) / MS;
    const most = err > 40 ? 0.02 : err < -40 ? 0.01 : 0.005;
    this.rate = 1 + Math.max(-most, Math.min(most, err * 0.0005));

    for (let i = 0; i < n; i++) {
      let l = 0;
      let r = 0;
      if (!this.playing && this.clock + i >= this.startAt) {
        this.playing = true;
        // 該開始的時間已經過了：手上最早的那一包也放，不要為了追回目標跳掉它，之後用變速追；太晚的才跳
        this.read = Math.max(this.read, this.clock + i - Math.min(delay.base + CEILING, delay.target + SLACK));
        this.startAt = Infinity;
        this.mix = 0;
      }
      const at = Math.floor(this.read / FRAME);
      if (this.playing && this.ids[at % SLOTS] === at) {
        const p = Math.floor(this.read);
        const x = this.read - p;
        const q = p % CAP;
        l = this.sample(this.l, q, x);
        r = this.sample(this.r, q, x);
        if (this.mix < 1) {
          fill.next();
          l = l * this.mix + fill.outL * (1 - this.mix);
          r = r * this.mix + fill.outR * (1 - this.mix);
          this.mix = Math.min(1, this.mix + 1 / CROSS);
          fill.on = this.mix < 1;
        }
        this.read += this.rate;
      } else {
        if (!fill.on || this.mix > 0) this.#cover();
        fill.next();
        l = fill.outL;
        r = fill.outR;
        if (this.playing) {
          if (at < this.end) {
            // 後面的都到了，就缺這一包：時間照走
            if (at !== this.missing) {
              this.missing = at;
              this.lost++;
            }
            this.read += 1;
          } else {
            // 後面什麼都還沒到：停在這裡等，等多久緩衝就變大多少
            this.playing = false;
            this.dryAt = this.clock + i;
            this.heard = this.read;
          }
        }
      }
      fill.played(l, r);
      outL[i] = l;
      outR[i] = r;
    }

    this.clock += n;
    this.tick += n;
    const left = this.end * FRAME - this.read + (this.playing || this.dryAt >= 0 ? 0 : this.startAt - this.clock);
    if (this.asked !== this.end && left < LEAD) {
      this.asked = this.end;
      this.src?.postMessage({ hurry: true });
    }
    if (this.tick >= RATE / 4) {
      this.tick = 0;
      this.src?.postMessage({
        level: Math.max(0, this.end * FRAME - this.read) / MS,
        target: delay.ms,
        underruns: this.underruns,
        trimmed: this.trimmed,
        lost: this.lost,
        rate: this.rate,
      });
    }
    return true;
  }
}

registerProcessor('viple-ring', Ring);
