// 缺了一小段聲音時，用前面的聲音接下去：找出最像的週期重複放，慢慢變小聲。突然靜音聽起來是「斷掉」，接續的幾乎聽不出來。

const HISTORY = 2048; // 2 的次方
const MASK = HISTORY - 1;
const MIN_LAG = 240; // 5 ms
const MAX_LAG = 960; // 20 ms
const MATCH = 384; // 拿最後 8 ms 來比
const JOIN = 64;
const HOLD = 480; // 前 10 ms 不變小聲
const FADE = 2400; // 之後 50 ms 內變成沒有

export class Fill {
  constructor() {
    this.l = new Float32Array(HISTORY); // 真正放出去的，包含補的
    this.r = new Float32Array(HISTORY);
    this.at = 0;
    this.pl = new Float32Array(MAX_LAG);
    this.pr = new Float32Array(MAX_LAG);
    this.on = false;
    this.n = 0;
    this.lag = MIN_LAG;
    this.dl = this.dr = 0;
    this.outL = this.outR = 0;
  }

  /** 每放一個樣本記一次 */
  played(l, r) {
    const i = this.at++ & MASK;
    this.l[i] = l;
    this.r[i] = r;
  }

  start() {
    this.on = true;
    this.n = 0;
    const T = (this.lag = this.#period());
    const from = this.at - T;
    for (let i = 0; i < T; i++) {
      this.pl[i] = this.l[(from + i) & MASK];
      this.pr[i] = this.r[(from + i) & MASK];
    }
    // 接縫：重複的那一段開頭，跟現在停住的地方差多少，用一小段慢慢抹平
    this.dl = this.l[(this.at - 1) & MASK] - this.l[(from - 1) & MASK];
    this.dr = this.r[(this.at - 1) & MASK] - this.r[(from - 1) & MASK];
  }

  /** 下一個樣本放進 outL、outR */
  next() {
    const n = this.n++;
    const i = n % this.lag;
    const g = n < HOLD ? 1 : Math.max(0, 1 - (n - HOLD) / FADE);
    const k = i < JOIN ? 1 - i / JOIN : 0;
    this.outL = (this.pl[i] + this.dl * k) * g;
    this.outR = (this.pr[i] + this.dr * k) * g;
  }

  #period() {
    const { l, r, at } = this;
    const score = (lag, step) => {
      let ab = 0;
      let bb = 1e-9;
      for (let i = 1; i <= MATCH; i += step) {
        const p = (at - i) & MASK;
        const q = (at - i - lag) & MASK;
        ab += l[p] * l[q] + r[p] * r[q];
        bb += l[q] * l[q] + r[q] * r[q];
      }
      return ab / Math.sqrt(bb);
    };
    let best = MIN_LAG;
    let top = -Infinity;
    for (let lag = MIN_LAG; lag <= MAX_LAG; lag += 4) {
      const s = score(lag, 4);
      if (s > top) {
        top = s;
        best = lag;
      }
    }
    const mid = best;
    top = -Infinity;
    for (let lag = Math.max(MIN_LAG, mid - 3); lag <= Math.min(MAX_LAG, mid + 3); lag++) {
      const s = score(lag, 1);
      if (s > top) {
        top = s;
        best = lag;
      }
    }
    return best;
  }
}
