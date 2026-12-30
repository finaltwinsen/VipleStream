// 開始前先問瀏覽器哪些格式解得動。

import { mseCanPlay } from './mse.js';
import { within } from './within.js';

/** 每種格式最多問這麼久，沒回答就當作不行 */
const ASK_MS = 5000;

// 60 張以上或比 1080p 大時要更高的等級
const FAST = {
  h264: ['avc1.640034', 'avc1.4D4034', 'avc1.42E034'],
  hevc: ['hev1.1.6.L156.B0', 'hvc1.1.6.L156.B0'],
  av1: ['av01.0.13M.08'],
};
const PROBE = {
  h264: ['avc1.64002A', 'avc1.4D402A', 'avc1.42E02A'],
  hevc: ['hev1.1.6.L123.B0', 'hvc1.1.6.L123.B0'],
  av1: ['av01.0.09M.08'],
};

const probeCaches = new WeakMap();

function probeCache() {
  let cache = probeCaches.get(VideoDecoder);
  if (!cache) {
    cache = new Map();
    probeCaches.set(VideoDecoder, cache);
  }
  return cache;
}

async function supported(codec, w, h, fps, accel) {
  if (typeof VideoDecoder === 'undefined') return false;
  const cache = probeCache();
  const key = `${accel}|${codec}|${w}x${h}@${fps}`;
  let probe = cache.get(key);
  if (!probe) {
    probe = (async () => {
      try {
        const r = await VideoDecoder.isConfigSupported({
          codec, codedWidth: w, codedHeight: h, framerate: fps, optimizeForLatency: true, hardwareAcceleration: accel,
        });
        return !!r.supported;
      } catch {
        cache.delete(key); // 問不到不是不支援，下次再問
        return false;
      }
    })();
    cache.set(key, probe);
  }
  return probe;
}

/** decodingInfo 的詳細結果；沒有這個 API 或問不到回 null，跟上面共用同一份快取 */
async function capDetail(codec, w, h, fps) {
  const caps = typeof navigator !== 'undefined' ? navigator.mediaCapabilities : null;
  if (!caps?.decodingInfo) return null;
  const cache = probeCache();
  const key = `cap|${codec}|${w}x${h}@${fps}`;
  let probe = cache.get(key);
  if (!probe) {
    probe = (async () => {
      try {
        const r = await caps.decodingInfo({
          type: 'file',
          video: {
            contentType: `video/mp4; codecs="${codec}"`, width: w, height: h,
            bitrate: Math.round(w * h * fps * 0.1), framerate: fps,
          },
        });
        return { supported: !!r?.supported, smooth: !!r?.smooth, powerEfficient: !!r?.powerEfficient };
      } catch {
        cache.delete(key); // 問不到不是不支援，下次再問
        return null;
      }
    })();
    cache.set(key, probe);
  }
  return probe;
}

/**
 * 部分瀏覽器對 isConfigSupported 的「prefer-hardware」回答得不老實（Firefox 對沒有硬體解碼的 AV1 也說支援）。
 * decodingInfo 的 powerEfficient 是瀏覽器自己說這條路走不走硬體：三個旗標都成立才算這台真的解得動。
 * 沒有這個 API 就略過這個訊號（worker 裡也不一定有），結果跟上面的查詢共用同一份快取。
 */
async function mediaCapable(w, h, fps, codec) {
  const caps = typeof navigator !== 'undefined' ? navigator.mediaCapabilities : null;
  if (!caps?.decodingInfo) return true;
  const d = await capDetail(codec, w, h, fps);
  return !!(d?.supported && d?.smooth && d?.powerEfficient);
}

/**
 * 硬體解碼完全不能用時，處理器解 AV1 值不值得列的規則（純邏輯，參數都由呼叫端給，方便測）：
 * AV1 與 H.264 的 powerEfficient 都是 false 表示這台本來就只能用處理器解（H.264 也是），這時同碼率 AV1
 * 反而清楚；但核心數、畫面大小、張數不夠，或不是用精準指標的裝置（手機、電視）就不可以改用軟體 AV1。
 * decodingInfo 不存在或問不到（結果是 null）不列。
 */
export function softwareAv1Ok({ av1, h264, cores, fine, w, h, fps }) {
  return !!(
    av1?.supported && av1.smooth && av1.powerEfficient === false &&
    h264?.powerEfficient === false &&
    cores >= 8 && fine &&
    w * h <= 1920 * 1088 && fps > 0 && fps <= 60
  );
}

/** 上次列出的 AV1 是要靠處理器解的 */
export const av1OnCpu = () => cpuAv1;
let cpuAv1 = false;

const finePointer = () => {
  try {
    return typeof matchMedia !== 'undefined' && !!matchMedia('(pointer: fine)').matches;
  } catch {
    return false;
  }
};

const RTC_MIME = { av1: 'video/av1', hevc: 'video/h265' };

/** MediaSource 直接播（只走 WebSocket 時）收得了的格式：只留 H.264／HEVC，AV1 不試（MediaSource 不存在或型別不支援就整組回空） */
export function mseCodecs(codecs, env = globalThis) {
  return codecs.filter((c) => (c === 'h264' || c === 'hevc') && mseCanPlay(c, env));
}

/** WebRTC 也收得了的格式。解得動、但 WebRTC 收不了的會讓直連用不上，改走 TCP 比 H.264 直連更差，所以不列；H.264 一定留著 */
export function rtcCodecs(codecs) {
  let list = [];
  try {
    list = RTCRtpReceiver.getCapabilities('video').codecs.map((c) => c.mimeType.toLowerCase());
  } catch {
    // 問不到就只用 H.264 走直連
  }
  return codecs.filter((c) => c === 'h264' || list.includes(RTC_MIME[c]));
}

/**
 * 傳回照偏好排好的清單；空的代表這個瀏覽器完全不能用。
 * 順序固定 AV1 → HEVC → H.264。AV1／HEVC 只有硬體解得動才列（isConfigSupported 要 prefer-hardware，
 * decodingInfo 有的時候還要 smooth 且 powerEfficient）：軟體解 1080p60 會吃掉整顆 CPU，畫面反而更卡。
 * 例外：兩種的 powerEfficient 都是 false（硬體解碼完全不能用、H.264 本來就是處理器解）且核心數等條件
 * 都成立時也列 AV1，見 softwareAv1Ok。比 1080p 大時連 H.264 也只列硬體的；hardwareOnly 時 H.264 也要求
 * decodingInfo 的 powerEfficient，直接播要更高的解析度時不挑只有處理器解的格式。
 */
export async function pickCodecs({ w, h, fps, exclude = [], hardwareOnly = false, cores = typeof navigator !== 'undefined' ? navigator.hardwareConcurrency : undefined, fine = finePointer() }) {
  if (typeof VideoDecoder === 'undefined') return [];
  const big = w * h > 1920 * 1088;
  const probe = fps > 60 || big ? FAST : PROBE;
  const softwareAv1 = async () => {
    if (big || fps > 60 || !(cores >= 8) || !fine) return false;
    const h264 = capDetail(probe.h264[0], w, h, fps);
    for (const c of probe.av1) {
      if (!softwareAv1Ok({ av1: await capDetail(c, w, h, fps), h264: await h264, cores, fine, w, h, fps })) continue;
      if ((await supported(c, w, h, fps, 'prefer-hardware')) || (await supported(c, w, h, fps, 'no-preference'))) return true;
    }
    return false;
  };
  const test = async (name) => {
    if (exclude.includes(name)) return false;
    for (const c of probe[name]) {
      if (!(await supported(c, w, h, fps, 'prefer-hardware'))) continue;
      if ((name === 'h264' && !hardwareOnly) || (await mediaCapable(w, h, fps, c))) {
        if (name === 'av1') cpuAv1 = false; // 換了大小或張數後是硬體解了，不要再當成處理器在解
        return true;
      }
    }
    if (name === 'av1' && !hardwareOnly && (await softwareAv1())) {
      cpuAv1 = true;
      return true;
    }
    if (name !== 'h264' || big || hardwareOnly) return false;
    for (const c of probe[name]) if (await supported(c, w, h, fps, 'no-preference')) return true;
    return false;
  };
  const order = ['av1', 'hevc', 'h264'];
  const ok = await Promise.all(order.map((name) => within(test(name), ASK_MS).catch(() => false)));
  return order.filter((_, i) => ok[i]);
}

/** video 訊息裡的編碼字串 → 清單用的名稱 */
export function codecName(codec) {
  if (/^avc/.test(codec)) return 'h264';
  if (/^(hev|hvc)/.test(codec)) return 'hevc';
  return /^av01/.test(codec) ? 'av1' : codec;
}
export const CODEC_LABEL = { h264: 'H.264', hevc: 'HEVC', av1: 'AV1' };
