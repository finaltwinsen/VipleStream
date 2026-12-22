// 使用者設定，存在 localStorage（車機可能不給存，讀寫都要容錯）。

const KEY = 'viple.settings';
export const KBPS_MIN = 2000;
export const KBPS_MAX = 20000;

const DEFAULTS = {
  res: '720', // 720 | 900 | 1080 | screen
  fps: 60,
  kbps: 5000,
  auto: true,
  saver: false,
  touch: 'direct', // direct | pad
  fill: false,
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
  o.fps = oneOf(o.fps, [30, 60], DEFAULTS.fps);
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
