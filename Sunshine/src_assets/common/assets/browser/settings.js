// 使用者設定，存在 localStorage（車機可能不給存，讀寫都要容錯）。

const KEY = 'viple.settings';
export const KBPS_MIN = 2000;
export const KBPS_MAX = 50000;

const DEFAULTS = {
  res: '720', // 720 | 900 | 1080 | screen
  fps: 60,
  kbps: 5000,
  auto: true, // 碼率完全自動；關掉才用 kbps
  blend: false, // 補幀：跟主機要一半的張數，另一半在這裡補
  saver: false,
  touch: 'direct', // direct | pad
  fill: false,
  lock: true, // 遊戲或全螢幕時，點畫面就鎖住滑鼠
  padSwap: false,
  stats: false,
  transport: 'auto', // 不放進介面；排查問題時手動改
  noticeSeen: false,
};

const oneOf = (v, list, d) => (list.includes(v) ? v : d);

function load() {
  let s = {};
  try {
    s = JSON.parse(localStorage.getItem(KEY)) || {};
  } catch {
    // 壞掉或不能讀就用預設值
  }
  const o = { ...DEFAULTS };
  for (const k of Object.keys(DEFAULTS)) if (typeof s[k] === typeof DEFAULTS[k]) o[k] = s[k];
  o.res = oneOf(o.res, ['720', '900', '1080', 'screen'], DEFAULTS.res);
  o.fps = oneOf(o.fps, [30, 60, 90, 120], DEFAULTS.fps);
  o.touch = oneOf(o.touch, ['direct', 'pad'], DEFAULTS.touch);
  o.transport = oneOf(o.transport, ['auto', 'ws', 'rtc'], DEFAULTS.transport);
  o.kbps = Math.min(KBPS_MAX, Math.max(KBPS_MIN, Math.round(o.kbps) || DEFAULTS.kbps));
  return o;
}

export const settings = load();

export function save(patch) {
  Object.assign(settings, patch);
  try {
    localStorage.setItem(KEY, JSON.stringify(settings));
  } catch {
    // 存不了就只在這次有效
  }
}

const RATE = 'viple.rate';
const RATE_DAYS = 7;

/** 自動碼率的上限：再高也看不出差別的量，一個像素約 0.1 位元；張數少一半時每張可以多用一點 */
export const autoLimit = (w, h, fps) => Math.round(Math.max(6000, (w * h * Math.min(60, fps * 1.3) * 0.1) / 1000));

/** 直連時的上限。家裡的網路撐得住，快速轉鏡頭時看得出差別；撐不住時閘道會自己降 */
export const directLimit = (w, h, fps) => Math.round(Math.min(KBPS_MAX, Math.max(15000, (w * h * Math.max(60, fps) * 0.25) / 1000)));

let hz = 60;
/** 量這個螢幕每秒更新幾次。背景分頁量不到，就當作 60 */
export function measureHz() {
  const at = [];
  const step = (t) => {
    at.push(t);
    if (at.length < 40) {
      requestAnimationFrame(step);
      return;
    }
    const d = at.slice(1).map((v, i) => v - at[i]).sort((a, b) => a - b);
    hz = 1000 / Math.max(1, d[d.length >> 1]);
  };
  requestAnimationFrame(step);
}

/** 螢幕顯示得出來的張數才列 */
export const fpsChoices = () => [30, 60, 90, 120].filter((f) => f <= 60 || f <= hz * 1.04 || f === settings.fps);

/** 上次這條線路撐得住多少，下次從附近開始；太舊的不算 */
export function lastRate() {
  try {
    const r = JSON.parse(localStorage.getItem(RATE));
    return r && Date.now() - r.at < RATE_DAYS * 864e5 && r.kbps >= 500 && r.kbps <= 50000 ? Math.round(r.kbps) : 0;
  } catch {
    return 0;
  }
}

export function rememberRate(kbps) {
  try {
    localStorage.setItem(RATE, JSON.stringify({ kbps, at: Date.now() }));
  } catch {
    // 存不了就每次從預設值開始
  }
}

/** 這份儲存空間是第幾次用。每次都是 1＝瀏覽器不替這個視窗留資料 */
export function visits() {
  try {
    const n = (Number(localStorage.getItem('viple.visits')) || 0) + 1;
    localStorage.setItem('viple.visits', String(n));
    return n;
  } catch {
    return 0;
  }
}

/** 依設定算出要跟主機要的解析度 */
export function streamSize(res = settings.res, vw = innerWidth, vh = innerHeight, dpr = devicePixelRatio || 1) {
  if (res === '900') return { w: 1600, h: 900 };
  if (res === '1080') return { w: 1920, h: 1080 };
  if (res !== 'screen') return { w: 1280, h: 720 };
  // 直向的手機不要給主機直向的桌面，多數遊戲不支援
  const pw = Math.max(vw, vh) * dpr;
  const ph = Math.min(vw, vh) * dpr;
  // 總像素不超過 1080p、不低於 720p，寬高取 8 的倍數（有些編碼器只收這種）
  const area = Math.min(1920 * 1080, Math.max(1280 * 720, pw * ph));
  const k = Math.sqrt(area / (pw * ph));
  return { w: Math.floor((pw * k) / 8) * 8, h: Math.floor((ph * k) / 8) * 8 };
}
