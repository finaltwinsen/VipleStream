// 使用者設定，存在 localStorage（車機可能不給存，讀寫都要容錯）。

import { linuxTouch, metrics } from './car.js';
import { sampleHz, screenHz } from './hz.js';

const KEY = 'viple.settings';
export const KBPS_MIN = 2000;
export const KBPS_MAX = 50000;

/** 設定「跟螢幕一樣」的張數時存的值 */
export const SCREEN_FPS = 0;
const FPS_MAX = 240; // 閘道收得下的上限（controller.cpp 的 on_start）
const VERSION = 3; // 第 2 版起預設跟螢幕一樣（之前是 720p、60 張）；第 3 版把存著的「自動碼率關」轉成開一次

const DEFAULTS = {
  res: 'screen', // 720 | 900 | 1080 | 2160 | screen
  fps: SCREEN_FPS, // 30 | 60 | 90 | 120 | SCREEN_FPS
  kbps: 5000,
  auto: true, // 碼率完全自動；關掉才用 kbps
  blend: false, // 補幀：跟主機要一半的張數，另一半在這裡補
  touch: 'direct', // direct | pad
  fill: false,
  lock: true, // 遊戲或全螢幕時，點畫面就鎖住滑鼠
  hint: true, // 左下角的快速鍵提示
  padSwap: false,
  desktopMode: false, // 預設桌面模式：不列清單，只顯示開始串流桌面的按鈕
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
  // 按過一次設定就會整份存下來，分不出舊的預設值是不是自己選的：跟舊預設一樣的都當作沒選過
  if (!(s.v >= 2)) {
    if (s.res === '720') delete s.res;
    if (s.fps === 60) delete s.fps;
  }
  if (!(s.v >= 3)) delete s.auto; // 只轉一次：之後自己關掉就照存的
  const o = { ...DEFAULTS };
  for (const k of Object.keys(DEFAULTS)) if (typeof s[k] === typeof DEFAULTS[k]) o[k] = s[k];
  o.res = oneOf(o.res, ['720', '900', '1080', '2160', 'screen'], DEFAULTS.res);
  o.fps = oneOf(o.fps, [30, 60, 90, 120, SCREEN_FPS], DEFAULTS.fps);
  o.touch = oneOf(o.touch, ['direct', 'pad'], DEFAULTS.touch);
  o.transport = oneOf(o.transport, ['auto', 'ws', 'rtc'], DEFAULTS.transport);
  o.kbps = Math.min(KBPS_MAX, Math.max(KBPS_MIN, Math.round(o.kbps) || DEFAULTS.kbps));
  return o;
}

export const settings = load();

export function save(patch) {
  Object.assign(settings, patch);
  try {
    localStorage.setItem(KEY, JSON.stringify({ ...settings, v: VERSION }));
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
const hzWaiting = [];
export { screenHz };

/** 量這個螢幕每秒更新幾次。背景分頁量不到，就當作 60 */
export function measureHz() {
  sampleHz((h) => {
    hz = h;
    hzKnown = true;
    for (const go of hzWaiting.splice(0)) go();
  });
}

const HZ_WAIT_MS = 800; // 60 Hz 的螢幕量一次約 0.7 秒
/** 開始串流前等量完：一打開頁面就按程式的話，高更新率的螢幕會被當成 60。已經量好就不等 */
export const hzReady = () => (hzKnown ? Promise.resolve() : new Promise((go) => {
  hzWaiting.push(go);
  setTimeout(go, HZ_WAIT_MS);
}));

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

/** 螢幕顯示得出來的張數才列；最後一個是跟螢幕一樣 */
export const fpsChoices = () => [...[30, 60, 90, 120].filter((f) => f <= 60 || f <= hz * 1.04 || f === settings.fps), SCREEN_FPS];

const RATES = [60, 72, 75, 80, 90, 100, 120, 144, 160, 165, 175, 180, 200, 240];
/** 量到的更新率會差一兩下（59、143）：換成螢幕真正的那一個 */
const rateNear = (h) => {
  const r = RATES.reduce((a, b) => (Math.abs(b - h) < Math.abs(a - h) ? b : a));
  return Math.abs(r - h) <= r * 0.03 ? r : Math.round(h);
};

// 主機給得出多少：跟螢幕一樣時不要超過它，多要的只是放大或重複的畫面。0＝不知道，不限制
const hostMost = { area: 0, hz: 0, soft: false };

/** @param {{display?: {w: number, h: number, hz: number, any?: boolean}, soft?: boolean} | null} info /api/me 的 host */
export function setHost(info) {
  const d = info?.display;
  hostMost.area = d?.w > 0 && d?.h > 0 ? d.w * d.h : 0;
  hostMost.hz = d?.hz > 0 ? d.hz : 0;
  hostMost.soft = !!info?.soft; // 主機只能用處理器編碼：大的畫面會慢到連原本的張數都編不出來
}

/** 設定要的張數；跟螢幕一樣時是這台螢幕的更新率。不到 60 Hz 的電視照舊由 fpsForScreen 處理 */
export function wantFps(fps = settings.fps, h = hz) {
  if (fps !== SCREEN_FPS) return fps;
  const most = Math.min(FPS_MAX, hostMost.soft ? 60 : FPS_MAX, hostMost.hz ? Math.max(60, rateNear(hostMost.hz)) : FPS_MAX);
  return Math.max(60, Math.min(rateNear(h), most));
}

const FIT = 'viple.fit';
/** 「跟螢幕一樣」在這台裝置上太重、自動降過：記幾天，下次直接從那裡開始，不必每次都重新連線好幾次 */
export function rememberFit({ area, fps, codec }) {
  if (settings.res !== 'screen') area = 0; // 自己選的大小與張數太重，不代表跟螢幕一樣時也是
  if (settings.fps !== SCREEN_FPS) fps = 0;
  try {
    if (area || fps) localStorage.setItem(FIT, JSON.stringify({ area, fps, codec, at: Date.now() }));
    else localStorage.removeItem(FIT);
  } catch {
    // 存不了就每次開始時再降一次
  }
}

/** 只套用在跟螢幕一樣的那幾項；自己選的大小與張數每次都照選的試 */
export function lastFit() {
  const none = { fps: 0, area: 0 };
  try {
    const r = JSON.parse(localStorage.getItem(FIT));
    if (!r || !(Date.now() - r.at < RATE_DAYS * 864e5)) return none;
    const fit = { fps: settings.fps === SCREEN_FPS && r.fps > 0 ? r.fps : 0, area: settings.res === 'screen' && r.area > 0 ? r.area : 0 };
    return (fit.fps || fit.area) && typeof r.codec === 'string' ? { ...fit, codec: r.codec } : fit;
  } catch {
    return none;
  }
}

const DIRECT = 'viple.direct';
const DIRECT_WS_DAYS = 1; // 這條線路走不了 WebRTC：一天後再試一次，網路可能已經好了
const DIRECT_DAYS = RATE_DAYS; // 跟線路能力一樣記七天；太久沒用就再從畫布試一次

/** 這台裝置的畫布畫不動，記下以後直接用 <video> 播；寫不進去就下次再量 */
export function rememberDirect(now = Date.now(), ws = false) {
  try {
    let at = 0; // 第一次發現走不了 WebRTC 的時間；續用時不往後延，一天後才會真的再試
    if (ws) {
      const old = JSON.parse(localStorage.getItem(DIRECT));
      at = directOverWs(now) ? old.wsAt : now;
    }
    localStorage.setItem(DIRECT, JSON.stringify({ on: true, at: now, ...(ws ? { wsAt: at } : {}) }));
  } catch {
    // 存不了就每次開始時再量一次
  }
}

/** 使用者或硬體換了、直接播失敗：忘掉，重新從畫布判斷 */
export function forgetDirect() {
  try {
    localStorage.removeItem(DIRECT);
  } catch {
    // 同上
  }
}

/** 這台裝置上次畫布畫不動、改成直接播，而且還沒過期 */
export function directPreferred(now = Date.now()) {
  try {
    const r = JSON.parse(localStorage.getItem(DIRECT));
    return !!r && r.on === true && Number.isFinite(r.at) && now - r.at >= 0 && now - r.at < DIRECT_DAYS * 864e5;
  } catch {
    return false;
  }
}

/** 上次在這個網址是靠 WebSocket 直接播的（WebRTC 走不通）：不必每場都先卡幾秒等它失敗 */
export function directOverWs(now = Date.now()) {
  try {
    const r = JSON.parse(localStorage.getItem(DIRECT));
    return !!r && r.on === true && Number.isFinite(r.wsAt) && now - r.wsAt >= 0 && now - r.wsAt < DIRECT_WS_DAYS * 864e5;
  } catch {
    return false;
  }
}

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

const SCREEN_AREA = 3840 * 2400; // 4K；再大的螢幕用同比例的 4K
export const HD_AREA = 1920 * 1080;

/** 依設定算出要跟主機要的解析度 */
export function streamSize(res = settings.res) {
  if (res === '900') return { w: 1600, h: 900 };
  if (res === '1080') return { w: 1920, h: 1080 };
  // 電視把網頁的螢幕回報成 1080p、影片圖層其實能到 4K 時，自己選的 4K 不受螢幕回報限制
  if (res === '2160') return { w: 3840, h: 2160 };
  if (res !== 'screen') return { w: 1280, h: 720 };
  const [a, b] = screenPixels();
  const most = hostMost.soft ? 1280 * 720 : Math.min(SCREEN_AREA, hostMost.area || SCREEN_AREA);
  // 直向的手機不要給主機直向的桌面，多數遊戲不支援
  return fitSize(Math.max(a, b), Math.min(a, b), most);
}
