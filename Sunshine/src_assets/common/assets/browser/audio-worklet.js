// 環形緩衝＋變速：水位偏離目標時把播放速度調快或調慢一點點，聽不出來，
// 但不必丟資料或停下來等，網路的抖動就吸收掉了。

const RATE = 48000;
const MS = RATE / 1000;
const CAP = RATE; // 一秒，2 倍於上限以上，寫入端不會覆蓋到還沒讀的
const BASE_TARGET = 60 * MS;
const MAX_TARGET = 140 * MS;
const MAX_LEVEL = 200 * MS;
const FADE = 96;
const QUIET = 300 * MS; // 放完之後這麼久才有下一包＝主機這段時間沒有聲音

class Ring extends AudioWorkletProcessor {
  constructor() {
    super();
    this.l = new Float32Array(CAP);
    this.r = new Float32Array(CAP);
    this.write = 0; // 絕對樣本數，取餘數才是位置
    this.read = 0; // 帶小數
    this.target = BASE_TARGET;
    this.playing = false;
    this.gain = 0;
    this.smooth = BASE_TARGET;
    this.lastL = 0;
    this.lastR = 0;
    this.underruns = 0;
    this.trimmed = 0;
    this.calm = 0;
    this.tick = 0;
    this.clock = 0; // 放了多少樣本，當時鐘用
    this.cameAt = 0; // 上一包什麼時候到
    this.dryAt = -1; // 什麼時候放完的；-1＝還沒放完，或已經算過
    this.fadeIn = false;
    this.src = null;
    // 資料通道由主執行緒轉交過來，之後 worker 直接寫進來
    this.port.onmessage = (e) => {
      this.src = e.data.port;
      this.src.onmessage = (ev) => this.push(ev.data);
    };
  }

  push(m) {
    if (m.flush) {
      this.read = this.write;
      this.playing = false;
      this.dryAt = -1;
      return;
    }
    // §REVIEW-1224 P10 漏掉的 1：主機沒出聲時根本不送，放完不一定是線路斷。很快又有下一包的才是：這條網路需要更多緩衝，
    // 之後穩定了再慢慢收回來
    if (this.dryAt >= 0 && this.clock - this.dryAt < QUIET) {
      this.underruns++;
      this.calm = 0;
      this.target = Math.min(MAX_TARGET, this.target + 20 * MS);
    }
    this.dryAt = -1;
    this.cameAt = this.clock;
    if (m.gap) {
      // 從最後一個樣本滑到 0，接縫才不會有「啪」一聲
      const i0 = (this.write - 1 + CAP) % CAP;
      const l = this.l[i0];
      const r = this.r[i0];
      for (let i = 0; i < m.gap; i++) {
        const k = i < FADE ? 1 - i / FADE : 0;
        const j = (this.write + i) % CAP;
        this.l[j] = l * k;
        this.r[j] = r * k;
      }
      this.write += m.gap;
      this.fadeIn = true;
      return;
    }
    const n = m.l.length;
    for (let i = 0; i < n; i++) {
      const j = (this.write + i) % CAP;
      const k = this.fadeIn && i < FADE ? i / FADE : 1;
      this.l[j] = m.l[i] * k;
      this.r[j] = m.r[i] * k;
    }
    this.fadeIn = false;
    this.write += n;
    if (this.write - this.read > MAX_LEVEL) {
      // 超過上限（通常是網路停住後一次補齊）：直接跳到目標水位，並重新淡入
      this.trimmed++;
      this.read = this.write - this.target;
      this.smooth = this.target;
      this.gain = 0;
    }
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
    let level = this.write - this.read;

    // 比緩衝還短的聲音湊不到那麼多：後面沒有了就直接放完，不要留到下一次
    if (!this.playing && (level >= this.target || (level >= 4 && this.clock - this.cameAt > this.target))) {
      this.playing = true;
      this.smooth = level;
      this.gain = 0;
    }

    let rate = 1;
    if (this.playing) {
      this.smooth += (level - this.smooth) * 0.01;
      const err = (this.smooth - this.target) / this.target;
      // 平常最多 0.5%，差很多才放寬到 2%
      const lim = Math.abs(err) > 0.7 ? 0.02 : 0.005;
      rate = 1 + Math.max(-lim, Math.min(lim, err * 0.02));
    }

    for (let i = 0; i < n; i++) {
      if (this.playing && this.write - this.read < 4) {
        this.playing = false;
        this.dryAt = this.clock;
      }
      if (this.playing) {
        const p = Math.floor(this.read);
        const f = this.read - p;
        if (this.gain < 1) this.gain = Math.min(1, this.gain + 1 / FADE);
        this.lastL = this.sample(this.l, p, f) * this.gain;
        this.lastR = this.sample(this.r, p, f) * this.gain;
        this.read += rate;
      } else {
        this.lastL *= 0.95;
        this.lastR *= 0.95;
      }
      outL[i] = this.lastL;
      outR[i] = this.lastR;
    }

    this.clock += n;
    this.calm += n;
    if (this.calm > 20 * RATE && this.target > BASE_TARGET) {
      this.target -= 10 * MS;
      this.calm = 0;
    }

    this.tick += n;
    if (this.tick >= RATE / 4) {
      this.tick = 0;
      level = this.write - this.read;
      this.src?.postMessage({
        level: level / MS,
        target: this.target / MS,
        underruns: this.underruns,
        trimmed: this.trimmed,
        rate,
      });
    }
    return true;
  }
}

registerProcessor('viple-ring', Ring);
