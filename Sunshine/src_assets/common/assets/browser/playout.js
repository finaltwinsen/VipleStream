// 影像要多等多久才顯示。行動網路的封包常常一批一批到，不等的話一批裡只有幾張來得及顯示，其餘只能丟掉。
// 看每張「到達的時間減掉內容的時間」：最早的當作線路本來的延遲，其他的比它晚多少就是晚到。
// 只算不動作，何時顯示由 video.js 決定。時間都是毫秒。

/** 影像軌的讀取緩衝。只有 1 張的話，一批同時解出來的來不及讀就被蓋掉，而且不會有人知道 */
export const TRACK_BUFFER = 4;

/** 影像軌解出來、我們卻沒讀到的張數：瀏覽器丟掉時不會說，只能拿它自己統計的張數來比 */
export class Unread {
  constructor() {
    this.count = 0;
    this.reset();
  }

  /** 換了一條軌，兩邊的張數都重新算 */
  reset() {
    this.told = 0;
    this.recent = [];
  }

  /** 每 250 毫秒一次。差的可能只是還沒輪到讀，連著一秒都差才算 */
  add(decoded, read) {
    if (!decoded) return; // 瀏覽器不給這個數字
    this.recent = [...this.recent.slice(-3), decoded - read];
    const sure = this.recent.length < 4 ? 0 : Math.min(...this.recent);
    if (sure <= this.told) return;
    this.count += sure - this.told;
    this.told = sure;
  }
}

const STEP_MS = 250; // 一小段；每段只看最晚的那一張，因為停一下就是頓一下，跟那一下晚了幾張無關
const STEPS = 40; // 看最近 10 秒
const RECENT = 8; // 剛開始變抖時只看最近 2 秒，不必等
const WARM_MS = 500; // 剛換一條路時解碼器還在暖機，那幾張不算
const CALM_MS = 3000; // 需要的連續變少這麼久才降
const DROP_MS = 2;

export class Playout {
  constructor() {
    this.reset();
  }

  /** 換了一條路、從背景回來：之前量的都不算 */
  reset() {
    this.steps = []; // {at, off: 每一張, min, max}
    this.warmUntil = 0; // 0＝還沒開始，-1＝暖機完了
    this.base = NaN;
    this.play = NaN; // 內容的時間加上這個，就是該顯示的時間
    this.low = -Infinity;
    this.calm = 0;
  }

  /**
   * @param {number} off 到達的時間減內容的時間
   * @param {number} now
   * @param {number} most 最多可以多等多久
   */
  arrive(off, now, most) {
    if (!this.warmUntil) this.warmUntil = now + WARM_MS;
    else if (this.warmUntil > 0 && now >= this.warmUntil) {
      this.warmUntil = -1;
      this.steps = [];
      this.play = NaN;
    }
    let s = this.steps.at(-1);
    if (!s || now - s.at >= STEP_MS) {
      this.steps.push((s = { at: now, off: [], min: Infinity, max: -Infinity }));
      while (this.steps.length > STEPS || now - this.steps[0].at > STEPS * STEP_MS) this.steps.shift();
    }
    s.off.push(off);
    s.min = Math.min(s.min, off);
    s.max = Math.max(s.max, off);
    this.base = Math.min(...this.steps.map((x) => x.min));
    if (this.warmUntil > 0) {
      this.play = this.base;
      return;
    }
    // 零星頓一下（每秒不到一次）不算抖：為了它讓每一張都多等，操作的延遲划不來。最近 2 秒有一半都晚到才是真的開始抖了。
    // 晚到不滿一格的也照算：試過不算，省不到 2 毫秒，間隔卻比沒有緩衝時還不平均
    const need = Math.max(rank(this.steps, Math.floor(this.steps.length / 5)), this.steps.length > RECENT ? rank(this.steps.slice(-RECENT), RECENT / 2 - 1) : -Infinity);
    // 快升慢降：線路變抖的下一刻就要夠；變好了要確定一陣子，不然每次來回都會頓一下
    if (!(need < this.play - DROP_MS)) {
      this.play = Math.max(need, this.play || need);
      this.calm = now;
      this.low = -Infinity;
    } else {
      this.low = Math.max(this.low, need);
      if (now - this.calm >= CALM_MS) {
        this.play = this.low;
        this.calm = now;
        this.low = -Infinity;
      }
    }
    this.play = Math.min(this.play, this.base + most);
  }

  /** 比最早的多等多久 */
  get target() {
    return this.play > this.base ? this.play - this.base : 0;
  }

  /** 最近 10 秒裡 95% 的畫面晚到不超過多少 */
  get late() {
    const all = this.steps.flatMap((s) => s.off).sort((a, b) => a - b);
    return all.length ? all[Math.floor(all.length * 0.95)] - this.base : 0;
  }
}

/** 第 n 大的（從 0 起算）：零星的一次停頓不必讓每一張都多等 */
const rank = (steps, n) => steps.map((s) => s.max).sort((a, b) => b - a)[n];
