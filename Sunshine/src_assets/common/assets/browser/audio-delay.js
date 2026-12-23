// 聲音要留多少緩衝。單位都是樣本（48 kHz）；「晚到」＝收到的時間減掉它在時間軸上的位置，只有相對大小有意義。

const MS = 48;

export const FLOOR = 55 * MS; // 線路再穩也留這麼多：解碼、排程的抖動，10 ms 一包
export const CEILING = 200 * MS; // 比最快的那幾包多等到這裡為止，再多就跟畫面差太多
export const MARGIN = 20 * MS; // 晚的那一包到了之後，還要解碼、交給播放端
const RANK = 3; // 最近最晚的兩包不管：零星一兩包（10～20 ms）用補的聽不出來，為它們多等 30 秒不划算

/** 最近 count 格、每格 size 個樣本裡，第 rank 大的 */
class Top {
  constructor(count, size, rank) {
    this.size = size;
    this.rank = rank;
    this.v = new Float64Array(count * rank).fill(-Infinity);
    this.sorted = new Float64Array(count * rank);
    this.slot = 0;
  }

  add(x, clock) {
    const { v, rank } = this;
    const count = v.length / rank;
    const slot = Math.floor(clock / this.size);
    for (let s = Math.max(this.slot + 1, slot - count + 1); s <= slot; s++) v.fill(-Infinity, (s % count) * rank, (s % count + 1) * rank);
    this.slot = slot;
    // 每格只留最大的 rank 個，由小到大
    const own = v.subarray((slot % count) * rank, (slot % count + 1) * rank);
    if (x > own[0]) {
      own[0] = x;
      own.sort();
    }
    this.sorted.set(v);
    return this.sorted.sort()[v.length - rank];
  }
}

/**
 * 最近晚到的那幾包來得及放，就是剛好的緩衝：晚到馬上加大，之後 30 秒沒有再晚成那樣才收回來。
 * 以前是每斷一次加 20 ms，封包一批一批到的線路要斷好幾次才夠，之後又一直超過上限被砍掉。
 */
export class Delay {
  constructor() {
    this.reset();
  }

  reset() {
    this.slow = new Top(30, 1000 * MS, RANK);
    this.over = new Top(30, 1000 * MS, RANK); // 同樣的東西，但記的是「比當時最快的晚多少」，見 saw()
    // 最快的只看最近半秒，夠蓋住一批一批到的間隔。看更久的話，路變慢（換路、開始塞車）之後每一包都超過上限，會整段沒有聲音
    this.fast = new Top(6, 100 * MS, 1);
    this.base = 0;
    this.target = FLOOR;
  }

  /** 收到一包。傳回現在該有的緩衝（放的位置要比時間軸晚多少，跟 late 同一個基準） */
  saw(late, clock) {
    this.base = -this.fast.add(-late, clock);
    // 基準會動：路變慢時舊的比現在的早（第一個夠小）；音效裝置停了一下、時鐘少走時舊的比現在的晚（第二個夠小）。
    // 只看第一個的話，裝置每停一下就多留那麼久，而且留半分鐘
    const peak = Math.min(this.slow.add(late, clock) - this.base, this.over.add(late - this.base, clock));
    this.target = this.base + Math.min(CEILING, Math.max(FLOOR, peak + MARGIN));
    return this.target;
  }

  /** 目標（毫秒），給狀態面板與紀錄看 */
  get ms() {
    return (this.target - this.base) / MS;
  }
}
