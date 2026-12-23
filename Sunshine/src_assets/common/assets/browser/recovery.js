// 解不出畫面、補不出中間那張時怎麼辦。只有規則，不碰瀏覽器，tests/test_browser_logic.mjs 直接測。

/** 次數有上限：每一次都要重新連線，一直換下去等於卡在「正在連線」 */
const MAX_TRIES = 6;
const MAX_WAITS = 3;
const WINDOW_MS = 300000;
export const SMALL_AREA = 1280 * 720;

/** §REVIEW-1223 R4 M4：解碼器的三種加速方式都失敗之後的下一步 */
export class DecodeRecovery {
  constructor() {
    this.small = false; // 解析度已經降到 720p
    this.at = [];
    this.waits = [];
  }

  get tried() {
    return this.at.length + this.waits.length > 0;
  }

  /**
   * @param {boolean} others 不算剛失敗的，還有沒有別的格式
   * @param {number} area 這次的像素數
   * @returns {'codec' | 'small' | 'wait' | 'stop'} wait＝沒有別的可換了，再等一下看看；一直好了又壞也有上限，那時才是 stop
   */
  next(others, area, now) {
    const recent = (t) => now - t < WINDOW_MS;
    this.at = this.at.filter(recent);
    this.waits = this.waits.filter(recent);
    if (this.at.length < MAX_TRIES) {
      const step = others ? 'codec' : !this.small && area > SMALL_AREA ? 'small' : '';
      if (step) {
        this.at.push(now);
        if (step === 'small') this.small = true;
        return step;
      }
    }
    if (this.waits.length >= MAX_WAITS) return 'stop';
    this.waits.push(now);
    return 'wait';
  }
}

/** 主機每張都會附向量（畫面沒動也有）。連續這麼多張沒有，就是沒開、不支援或算不動，再等也不會有 */
const NO_VECTORS = 90;

/** §REVIEW-1223 R4 M5：主機那邊一直沒有能用的向量時，補幀只會剩一半的張數 */
export class VectorWatch {
  constructor() {
    this.none = 0;
  }

  /** @param {{off: boolean} | null} m 這一張的向量。傳回 true＝不要再等了，只會說一次 */
  feed(m) {
    this.none = m && !m.off ? 0 : this.none + 1;
    return this.none === NO_VECTORS;
  }
}
