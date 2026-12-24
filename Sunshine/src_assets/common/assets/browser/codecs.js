// 開始前先問瀏覽器哪些格式解得動。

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

/**
 * 傳回照偏好排好的清單；空的代表這個瀏覽器完全不能用。
 * HEVC／AV1（比 1080p 大時連 H.264）只有硬體解得動才列：軟體解 1080p60 會吃掉整顆 CPU，畫面反而更卡。
 */
export async function pickCodecs({ w, h, fps, saver, exclude = [] }) {
  if (typeof VideoDecoder === 'undefined') return [];
  const big = w * h > 1920 * 1088;
  const probe = fps > 60 || big ? FAST : PROBE;
  const test = async (name) => {
    if (exclude.includes(name)) return false;
    for (const c of probe[name]) if (await supported(c, w, h, fps, 'prefer-hardware')) return true;
    if (name !== 'h264' || big) return false;
    for (const c of probe[name]) if (await supported(c, w, h, fps, 'no-preference')) return true;
    return false;
  };
  const order = saver ? ['av1', 'hevc', 'h264'] : ['h264', 'hevc', 'av1'];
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
