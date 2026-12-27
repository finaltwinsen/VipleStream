// 使用者設定，存在 localStorage（車機可能不給存，讀寫都要容錯）。

import { linuxTouch, metrics } from './car.js';
import { sampleHz, screenHz } from './hz.js';

const KEY = 'viple.settings';
export const KBPS_MIN = 2000;
export const KBPS_MAX = 50000;

const DEFAULTS = {
  res: '720', // 720 | 900 | 1080 | screen
  fps: 60,
  kbps: 5000,
  auto: true, // 碼率完全自動；關掉才用 kbps
  blend: false, // 補幀：跟主機要一半的張數，另一半在這裡補
  touch: 'direct', // direct | pad
  fill: false,
  lock: true, // 遊戲或全螢幕時，點畫面就鎖住滑鼠
  hint: true, // 左下角的快速鍵提示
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
const RATE_DIRECT = 'viple.rate.direct';
const RATE_DAYS = 7;

/** 自動碼率的上限：再高也看不出差別的量，一個像素約 0.1 位元；張數少一半時每張可以多用一點 */
export const autoLimit = (w, h, fps) => Math.round(Math.min(20000, Math.max(6000, (w * h * Math.min(60, fps * 1.3) * 0.1) / 1000)));

/** 直連時的上限。家裡的網路撐得住，快速轉鏡頭時看得出差別；撐不住時閘道會自己降。張數少一半（補幀）時跟上面一樣，每張多給三成 */
export const directLimit = (w, h, fps) => Math.round(Math.min(KBPS_MAX, Math.max(15000, (w * h * Math.max(fps, Math.min(60, fps * 1.3)) * 0.25) / 1000)));

/** 網址就是家裡的私有位址（或 .local）：中間沒有外網入口 */
export function lanHost(host) {
  const m = /^(\d+)\.(\d+)\.\d+\.\d+$/.exec(host || '');
  if (m) return +m[1] === 10 || (+m[1] === 192 && +m[2] === 168) || (+m[1] === 172 && +m[2] >= 16 && +m[2] < 32);
  return /^\[f[cd][0-9a-f]{2}:/i.test(host || '') || /\.local$/i.test(host || '');
}

/** 走 WebSocket 時的上限。autoLimit 是給經過外網入口的；家裡直接連的網路撐得住更多，撐不住時閘道一樣會自己降 */
export const entryLimit = (w, h, fps, host) => (lanHost(host) ? Math.min(30000, directLimit(w, h, fps)) : autoLimit(w, h, fps));

const BLEND = 'viple.blend';
/** 「太慢」量測方法版本的紀錄：第 2 版起量測含 blend.js 的 copyTo 上傳，舊版量出來的結果不算數 */
export const BLEND_VERSION = 2;
const BLEND_SLOW_DAYS = 1; // 太慢的紀錄只記一天：瀏覽器更新或換了顯示卡之後要能再試

/** 這台裝置補幀補不動，記幾天就好：瀏覽器更新或換了顯示卡之後要能再試 */
export function blockBlend(why, { w, h, fps, codec = '' } = {}) {
  try {
    // 瀏覽器不給 WebGL 時跟大小無關；太慢的話，之後選小一點或慢一點仍然可以試
    localStorage.setItem(BLEND, JSON.stringify({ why, v: BLEND_VERSION, area: why === 'slow' ? w * h : 0, fps: why === 'slow' ? fps : 0, codec, at: Date.now() }));
  } catch {
    // 存不了就每次開始時再量一次
  }
}

/** 使用者重新打開補幀：再試一次 */
export function allowBlend() {
  try {
    localStorage.removeItem(BLEND);
  } catch {
    // 同上
  }
}

/**
 * 傳回停用的原因；空的＝可以補。太慢可能是當時那種格式解得慢：給了 codecs（這次會用的）而當時那種不在裡面，就再試一次。
 * 太慢的紀錄只算一天，而且要同一個量測版本（沒有版本欄位的舊紀錄、或版本不同的都不算）；畫不起來的 gl 維持七天、與版本無關。
 */
export function blendBlocked(area, fps, codecs = null) {
  try {
    const r = JSON.parse(localStorage.getItem(BLEND));
    if (!r || !['gl', 'slow'].includes(r.why)) return '';
    const days = r.why === 'slow' ? BLEND_SLOW_DAYS : RATE_DAYS;
    if (!(Date.now() - r.at < days * 864e5)) return '';
    if (r.why === 'slow' && r.v !== BLEND_VERSION) return '';
    if (r.why === 'slow' && codecs && r.codec && !codecs.includes(r.codec)) return '';
    return area >= r.area && fps >= r.fps ? r.why : '';
  } catch {
    return '';
  }
}

const CODEC_SLOW = 'viple.codecSlow';

/** 這台裝置解不動某種格式：照格式記下當時的「面積×張數」，幾天後或負載輕一點就再試 */
export function blockCodec(codec, { w, h, fps } = {}) {
  if (!codec || !(w > 0) || !(h > 0) || !(fps > 0)) return;
  try {
    let r = {};
    try {
      r = JSON.parse(localStorage.getItem(CODEC_SLOW)) || {};
    } catch {
      // 舊紀錄壞掉就從這一種開始記
    }
    r[codec] = { load: w * h * fps, at: Date.now() };
    localStorage.setItem(CODEC_SLOW, JSON.stringify(r));
  } catch {
    // 存不了就每次開始時再試一次
  }
}

/** 這種格式在這個負載以上擋掉；比紀錄輕、換了格式或太舊的都不擋 */
export function codecBlocked(codec, area, fps) {
  try {
    const r = JSON.parse(localStorage.getItem(CODEC_SLOW))?.[codec];
    return !!r && r.load > 0 && Date.now() - r.at < RATE_DAYS * 864e5 && area * fps >= r.load;
  } catch {
    return false;
  }
}

let hz = 60;
let hzKnown = false;
export { screenHz };

/** 量這個螢幕每秒更新幾次。背景分頁量不到，就當作 60 */
export function measureHz() {
  sampleHz((h) => {
    hz = h;
    hzKnown = true;
  });
}

/** 這次量到的螢幕更新率；還沒量到是 60 */
export const measuredHz = () => hz;

/** 螢幕顯示不出來的張數不要跟主機要：只會白費解碼。50 Hz 的電視照舊 */
export const fpsForScreen = (want, h) => (!h || h >= 45 ? want : Math.min(want, h >= 27 ? 30 : 24));

/**
 * 這次要顯示幾張：真的量到螢幕顯示不出設定的張數時，降到它顯示得出來的那一級（設定可能是在另一台螢幕選的）。
 * 不降的話一半的張數解了又丟，十幾秒後還會被當成裝置太慢而重新連線。沒量到就照設定
 */
export function shownFps(want, h = hz, known = hzKnown) {
  const v = fpsForScreen(want, h);
  if (!known || h < 45 || v <= 60 || v <= h * 1.04) return v;
  return [120, 90, 60].find((f) => f < v && f <= h * 1.04) || 60;
}

/** 螢幕顯示得出來的張數才列 */
export const fpsChoices = () => [30, 60, 90, 120].filter((f) => f <= 60 || f <= hz * 1.04 || f === settings.fps);

/** 上次這條線路撐得住多少，下次從附近開始；太舊的不算。直連常是經過入口的好幾倍，分開記（§REVIEW-1224 P10-6） */
export function lastRate(direct = false) {
  try {
    const r = JSON.parse(localStorage.getItem(direct ? RATE_DIRECT : RATE));
    return r && Date.now() - r.at < RATE_DAYS * 864e5 && r.kbps >= 500 && r.kbps <= 50000 ? Math.round(r.kbps) : 0;
  } catch {
    return 0;
  }
}

export function rememberRate(kbps, direct = false) {
  try {
    localStorage.setItem(direct ? RATE_DIRECT : RATE, JSON.stringify({ kbps, at: Date.now() }));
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

// 主機顯示器通常有的模式。差一點點的都算同一個：不是剛好的尺寸，主機只能用附近的模式再縮一次，畫面會變糊
const COMMON = [
  [1280, 720], [1280, 800], [1600, 900], [1680, 1050], [1920, 1080], [1920, 1200], [2560, 1080], [2560, 1440],
  [2560, 1600], [2880, 1800], [3440, 1440], [3840, 1600], [3840, 2160], [3840, 2400],
];
const ZOOMS = [0.5, 0.67, 0.75, 0.8, 0.9, 1, 1.1, 1.25, 1.5, 1.75, 2];

const near = (w, h) => COMMON.find(([a, b]) => Math.abs(a - w) <= a * 0.006 && Math.abs(b - h) <= b * 0.006);

/** 寬高（實際像素）→ 要跟主機要的尺寸。總像素限制在 720p 到 maxArea 之間 */
export function fitSize(pw, ph, maxArea) {
  const native = near(pw, ph);
  if (native && native[0] * native[1] <= maxArea) return { w: native[0], h: native[1] };
  // 螢幕太大：改用同比例裡最大的（4K → 2560x1440）
  if (pw * ph > maxArea) {
    const same = COMMON.filter(([a, b]) => a * b <= maxArea && Math.abs((a * ph) / (b * pw) - 1) < 0.01).pop();
    if (same) return { w: same[0], h: same[1] };
  }
  const area = Math.min(maxArea, Math.max(1280 * 720, pw * ph));
  const k = Math.sqrt(area / (pw * ph));
  const c = near(pw * k, ph * k);
  if (c) return { w: c[0], h: c[1] };
  // 有些編碼器只收 8 的倍數
  return { w: Math.round((pw * k) / 8) * 8, h: Math.round((ph * k) / 8) * 8 };
}

/**
 * 能全螢幕就照整個螢幕的大小要，不看視窗：之後切全螢幕不用重新連線，也不會有黑邊。
 * 瀏覽器給的是換算過的尺寸（例如 2560x1440 在 160% 縮放下是 1600x901），要乘回去；頁面自己的縮放要先扣掉。
 */
function screenPixels() {
  const dpr = devicePixelRatio || 1;
  // 車機（Linux 加觸控）的全螢幕藏不掉網址列，能用多大只能看視窗
  if (!document.fullscreenEnabled || linuxTouch(metrics())) return [innerWidth * dpr, innerHeight * dpr];
  const ratio = outerWidth / innerWidth || 1;
  const zoom = ZOOMS.reduce((a, b) => (Math.abs(b - ratio) < Math.abs(a - ratio) ? b : a));
  const at = (z) => [(screen.width * dpr) / z, (screen.height * dpr) / z];
  // 開著側邊欄時比例會誤判成縮放：算出來不像一般的螢幕，就看當成沒有縮放時像不像
  return !near(...at(zoom)) && near(...at(1)) ? at(1) : at(zoom);
}

// 再大就太吃碼率與解碼能力，畫面不會更好
const DESKTOP_AREA = 3440 * 1440;
export const HD_AREA = 1920 * 1080;

/** 依設定算出要跟主機要的解析度 */
export function streamSize(res = settings.res) {
  if (res === '900') return { w: 1600, h: 900 };
  if (res === '1080') return { w: 1920, h: 1080 };
  if (res !== 'screen') return { w: 1280, h: 720 };
  const [a, b] = screenPixels();
  // 電腦照螢幕原本的大小；手機、平板與車機的解碼能力有限，最多 1080p
  const desktop = matchMedia('(pointer: fine)').matches;
  // 直向的手機不要給主機直向的桌面，多數遊戲不支援
  return fitSize(Math.max(a, b), Math.min(a, b), desktop ? DESKTOP_AREA : HD_AREA);
}
