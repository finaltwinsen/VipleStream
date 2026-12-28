// 影像要多等多久才顯示。行動網路的封包常常一批一批到，不等的話一批裡只有幾張來得及顯示，其餘只能丟掉。
// 看每張「到達的時間減掉內容的時間」：最早的當作線路本來的延遲，其他的比它晚多少就是晚到。
// 線路整個變慢（排隊、換基地台）時大家一起晚，那不是抖，多等也補不回來，所以晚到只跟前後不到一秒的比。
// 只算不動作，何時顯示由 video.js 決定。時間都是毫秒。

/**
 * 影像軌的讀取緩衝：滿了，最舊的會被瀏覽器直接丟掉。行動網路一次湧來十幾張，畫一張要好幾毫秒的裝置（車機）來不及讀，4 張時
 * 60 張只顯示得出 49 張；8 張幾乎不再漏，16 張沒有更好。沒讀的畫面也佔著解碼器的位置，不要再加大
 */
export const TRACK_BUFFER = 8;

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
const NEAR = 1; // 每段跟前後各幾段裡最早的那一張比
const WARM_MS = 500; // 剛換一條路時解碼器還在暖機，那幾張不算
const CALM_MS = 3000; // 需要的連續變少這麼久才降
const DROP_MS = 2;

export class Playout {
  constructor() {
    this.lateBuf = new Float64Array(STEPS + 1);
    this.rankBuf = new Float64Array(STEPS + 1);
    this.reset();
  }

  /** 換了一條路、從背景回來：之前量的都不算 */
  reset() {
    this.steps = []; // {at, off: 每一張, min, max}
    this.warmUntil = 0; // 0＝還沒開始，-1＝暖機完了
    this.base = NaN;
    this.play = NaN; // 內容的時間加上這個，就是該顯示的時間
    this.want = 0; // 要多等多久
    this.low = 0;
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
    }
    let s = this.steps.at(-1);
    if (!s || now - s.at >= STEP_MS) {
      this.steps.push((s = { at: now, off: [], min: Infinity, max: -Infinity }));
      while (this.steps.length > STEPS || now - this.steps[0].at > STEPS * STEP_MS) this.steps.shift();
    }
    s.off.push(off);
    s.min = Math.min(s.min, off);
    s.max = Math.max(s.max, off);
    const steps = this.steps;
    const count = steps.length;
    let base = Infinity;
    for (let i = Math.max(0, count - RECENT); i < count; i++) {
      if (steps[i].min < base) base = steps[i].min;
    }
    this.base = base;
    if (this.warmUntil > 0) {
      this.play = this.base;
      return;
    }
    // 零星頓一下（每秒不到一次）不算抖：為了它讓每一張都多等，操作的延遲划不來。最近 2 秒有一半都晚到才是真的開始抖了。
    // 晚到不滿一格的也照算：試過不算，省不到 2 毫秒，間隔卻比沒有緩衝時還不平均
    const late = this.lateBuf;
    for (let i = 0; i < count; i++) {
      let floor = Infinity;
      const lo = Math.max(0, i - NEAR);
      const hi = Math.min(count - 1, i + NEAR);
      for (let j = lo; j <= hi; j++) {
        if (steps[j].min < floor) floor = steps[j].min;
      }
      late[i] = steps[i].max - floor;
    }
    const need = Math.max(
      kthLargest(late, 0, count, Math.floor(count / 5), this.rankBuf),
      count > RECENT ? kthLargest(late, count - RECENT, RECENT, RECENT / 2 - 1, this.rankBuf) : 0,
    );
    // 快升慢降：線路變抖的下一刻就要夠；變好了要確定一陣子，不然每次來回都會頓一下
    if (need >= this.want - DROP_MS) {
      this.want = Math.max(need, this.want);
      this.calm = now;
      this.low = 0;
    } else {
      this.low = Math.max(this.low, need);
      if (now - this.calm >= CALM_MS) {
        this.want = this.low;
        this.calm = now;
        this.low = 0;
      }
    }
    this.want = Math.min(this.want, most);
    this.play = this.base + this.want;
  }

  /** 這一段附近最早的那一張 */
  #floor(i) {
    return Math.min(...this.steps.slice(Math.max(0, i - NEAR), i + NEAR + 1).map((x) => x.min));
  }

  /** 比最早的多等多久 */
  get target() {
    return this.play > this.base ? this.play - this.base : 0;
  }

  /** 最近 10 秒裡 95% 的畫面晚到不超過多少 */
  get late() {
    const all = this.steps.flatMap((s, i) => s.off.map((x) => x - this.#floor(i))).sort((a, b) => a - b);
    return all.length ? all[Math.floor(all.length * 0.95)] : 0;
  }
}

/** 第 n 大的（從 0 起算）：零星的一次停頓不必讓每一張都多等。重用 rankBuf，不在每張配一個排序陣列 */
function kthLargest(values, from, length, n, rankBuf) {
  rankBuf.fill(-Infinity);
  for (let i = 0; i < length; i++) rankBuf[i] = values[from + i];
  rankBuf.sort();
  return rankBuf[rankBuf.length - 1 - n];
}
