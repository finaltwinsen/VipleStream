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

// ---- 主頁面串流中途太慢：裝置解不動或畫不完就降一階 ----
const Q_WARMUP = 8; // 剛接上或換路的秒數不算：第一次建立 WebRTC 時強的裝置解碼器也會停兩三秒
const Q_STREAK = 6; // 連續這麼多秒、每一秒都太慢才算；網路一陣一陣到的時候不會每秒都這樣
const Q_BEHIND = 0.2;
const Q_QHD = 2560 * 1440;
const Q_HD = 1920 * 1080;
const Q_720 = 1280 * 720;
const Q_480 = 854 * 480;

// 解碼跟不上時換一種格式就好，不必少張數，所以比上面早說。看的東西也更窄，只有解碼器自己來不及的才算：
// 出畫面之後 D_WARMUP 秒不算（第一次建立 WebRTC 的那兩三秒在裡面），再看最近 D_WINDOW 秒。
// 解不完的那一秒不一定丟很多張：每一兩秒積壓一次、等一張關鍵幀，畫面就一直在糊與清楚之間跳，所以積壓過也算。
// 線路一陣一陣到、單張要 30 ms 但每秒照樣 60 張的硬體解碼器都不會有這兩種（見 video.js 的 slowBacklog）
const D_WARMUP = 5;
const D_WINDOW = 6;
const D_NEED = 4; // 一秒算一分，丟掉一半以上的算兩分
// 用處理器試著解 AV1 時早一點換：H.264 一定解得動，等久了只是多頓幾次
const D_TRY_WINDOW = 12;
const D_TRY_NEED = 2;

/** 下一個較小的畫面大小上限（總像素）；已經小的就回 0。留一點餘裕給對齊後的寬高 */
export function nextArea(area) {
  for (const a of [Q_QHD, Q_HD, Q_720, Q_480]) if (area > a * 1.02) return a;
  return 0;
}

/** 降一階想要的顯示張數；已經低的就回 0 */
export function nextFps(fps) {
  return fps > 150 ? 120 : fps > 60 ? 60 : fps > 30 ? 30 : fps > 20 ? 20 : 0;
}

/**
 * 太慢時下一步：超過 60 張先降張數，再把比 1080p 大的降下來（1080p60 比 4K30 好用）；然後才是更少的張數，
 * 張數已經最低（或補幀要一半、降了主機仍至少送 30 張）就再降大小
 * @returns {{fps: number} | {area: number} | null}
 */
export function qualityStep(motion, fps, area) {
  const f = nextFps(fps);
  if (fps <= 60 && area > Q_HD * 1.02) return { area: nextArea(area) };
  if (f && (!motion || f >= 60)) return { fps: f };
  const a = nextArea(area);
  return a ? { area: a } : null;
}

/**
 * 每秒的 worker 統計：連續太慢就回 true，通知主執行緒降一階。
 * 只看 behind（到了卻來不及解或來不及畫的張數）。網路掉包後等關鍵幀丟掉的不算，那是線路的問題；
 * 也不看單張解碼花多久：那是延遲，很多硬體解碼器一張要 30 ms 照樣每秒 60 張。
 */
export class QualityWatch {
  constructor() {
    this.reset();
  }

  reset() {
    this.warm = 0;
    this.source = '';
    this.slow = 0;
  }

  /**
   * @param {{source: string, fps: number, behind: number, target: number} | null} s
   * @returns {boolean}
   */
  feed(s) {
    if (!s || !(s.target > 0)) return false;
    if (s.source !== this.source) {
      this.source = s.source;
      this.warm = 0;
      this.slow = 0;
    }
    if (this.warm < Q_WARMUP) {
      this.warm++;
      return false;
    }
    const behind = s.behind > 0 ? s.behind : 0;
    const frames = (s.fps > 0 ? s.fps : 0) + behind;
    this.slow = frames >= Math.max(10, s.target * 0.5) && behind > frames * Q_BEHIND ? this.slow + 1 : 0;
    if (this.slow < Q_STREAK) return false;
    this.reset();
    return true;
  }
}

/**
 * 解碼器自己解不完時（跟上面的「畫不完」分開）：這種換一種格式就可能好，不必先降張數。
 * 每秒統計只看 undecoded（到了卻來不及解）與 stalls（積壓到丟佇列等關鍵幀的次數）：
 * 線路一陣一陣到、單張解碼要 30 ms 但每秒照樣滿張的硬體解碼器這兩項都是 0，不會誤觸發。
 * 出畫面後 D_WARMUP 秒不算，再看最近 D_WINDOW 秒的總分：一秒有解不完的算 1 分，丟掉一半以上的算 2 分。
 */
export class DecodeWatch {
  constructor() {
    this.reset();
  }

  reset() {
    this.warm = 0;
    this.source = '';
    this.scores = [];
  }

  /**
   * @param {{source: string, target: number, undecoded: number, stalls: number} | null} s
   * @param {boolean} trying 這種格式只是試試看（處理器解 AV1）
   * @returns {boolean}
   */
  feed(s, trying = false) {
    if (!s || !(s.target > 0)) return false;
    if (s.source !== this.source) {
      this.source = s.source;
      this.warm = 0;
      this.scores = [];
    }
    if (this.warm < D_WARMUP) {
      this.warm++;
      return false;
    }
    const undecoded = s.undecoded > 0 ? s.undecoded : 0;
    const pts = undecoded * 2 > s.target ? 2 : undecoded > 0 || s.stalls > 0 ? 1 : 0;
    this.scores.push(pts);
    if (this.scores.length > (trying ? D_TRY_WINDOW : D_WINDOW)) this.scores.shift();
    if (this.scores.reduce((a, b) => a + b, 0) < (trying ? D_TRY_NEED : D_NEED)) return false;
    this.reset();
    return true;
  }
}


// ---- 一般頁的自動改用 <video> 直接播：畫布畫不完、解碼有跟上時才換 ----
const V_WARMUP = 4; // 開場與換路的前幾秒不算
const V_STREAK = 3; // 連續這麼多秒都畫不完才換；先換直接播，再談降張數
const V_MIN_TARGET = 20; // 張數本來就很少時分不出是畫布慢還是主機送得少
const V_SHOWN = 0.8; // 畫出來的張數不到目標的八成
const V_TURNS = 0.75; // 畫面迴圈每秒轉不到 min(螢幕 Hz, target) 的這個比例
const V_HZ = 60; // 統計沒帶螢幕更新率時當作 60 Hz

/**
 * 這一秒是不是「畫面迴圈轉不動、畫布來不及畫，但解碼還有產出」。
 * turns 低於 min(螢幕 Hz, target) 的 V_TURNS 倍、顯示張數不到目標的八成，
 * 而且有解出來卻沒顯示的張數（decoded 比 fps 多）或 undecoded > 0 才算。
 * 不看單次畫圖尖峰，也不要求 decoded 幾乎等於 target 或 stalls 為 0：GPU 忙時解碼也會變慢。
 * 網路掉張時解出多少就顯示多少、沒有解出來沒顯示的；主機畫面靜止時 decoded 和 fps 一樣少；
 * 解碼慢但迴圈照常轉（turns 接近螢幕 Hz）也不算；直接播自己的統計不算。
 * @param {{target: number, fps: number, turns?: number, hz?: number, decoded?: number,
 *          undecoded?: number, stalls?: number, behind?: number, dropped?: number, direct?: boolean}} s
 */
export function canvasSlow(s) {
  if (!s || s.direct || s.hidden) return false;
  if (!(s.target >= V_MIN_TARGET)) return false;
  const target = s.target;
  const fps = s.fps > 0 ? s.fps : 0;
  if (fps >= target * V_SHOWN) return false;
  const hz = s.hz > 0 ? s.hz : V_HZ;
  const turns = s.turns > 0 ? s.turns : 0;
  if (!(turns > 0) || turns >= Math.min(hz, target) * V_TURNS) return false;
  const decoded = s.decoded > 0 ? s.decoded : 0;
  const undecoded = s.undecoded > 0 ? s.undecoded : 0;
  if (!(decoded - fps > 1e-6) && !(undecoded > 0)) return false; // 沒有解出來卻沒顯示的，也沒有來不及解的
  return true;
}

/**
 * 畫面迴圈轉得有沒有螢幕快（每秒餵一次，取平滑值）。跟要求的張數無關：60 Hz 螢幕只轉 30 圈就是網頁畫不動，
 * 就算剛好只要 30 張也一樣。只在本來就要降級時才問，所以強的裝置一次抖動不會換。
 */
export class LoopRate {
  constructor() {
    this.ratio = 1;
  }

  feed(s) {
    if (!s || s.direct || s.hidden || !(s.turns > 0) || !(s.hz > 0)) return;
    this.ratio += (Math.min(1, s.turns / s.hz) - this.ratio) * 0.3;
  }

  slow() {
    return this.ratio < V_TURNS;
  }
}

/**
 * 每秒的統計：連續幾秒都符合 canvasSlow() 就回 true，通知主執行緒改用直接播一次。
 * 中間有一秒跟得上就重新算，避免開場或換路時的幾次抖動誤判。
 */
export class DirectWatch {
  constructor() {
    this.reset();
  }

  reset() {
    this.warm = 0;
    this.streak = 0;
    this.source = '';
  }

  /** @param {object} s 每秒統計，同 canvasSlow() @returns {boolean} */
  feed(s) {
    if (!s || !(s.target > 0)) return false;
    if (s.direct || s.hidden) {
      this.streak = 0;
      return false;
    }
    if (s.source !== this.source) {
      this.source = s.source || '';
      this.warm = 0;
      this.streak = 0;
    }
    if (this.warm < V_WARMUP) {
      this.warm++;
      return false;
    }
    this.streak = canvasSlow(s) ? this.streak + 1 : 0;
    if (this.streak < V_STREAK) return false;
    this.reset();
    return true;
  }
}
