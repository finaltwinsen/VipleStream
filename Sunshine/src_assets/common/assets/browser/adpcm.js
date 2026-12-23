// 解開閘道的 ADPCM 聲音（格式見 docs/specs/browser_streaming.md 5.2，編碼那一半是閘道的 adpcm.h）。
// 只有查表與加減，沒有 AudioDecoder 的瀏覽器（Safari 26 以前）也能放。

const HEADER = 8;
const STEPS = [
  7, 8, 9, 10, 11, 12, 13, 14, 16, 17, 19, 21, 23, 25, 28, 31, 34, 37, 41, 45, 50, 55, 60, 66, 73, 80, 88, 97, 107, 118, 130, 143, 157, 173,
  190, 209, 230, 253, 279, 307, 337, 371, 408, 449, 494, 544, 598, 658, 724, 796, 876, 963, 1060, 1166, 1282, 1411, 1552, 1707, 1878, 2066,
  2272, 2499, 2749, 3024, 3327, 3660, 4026, 4428, 4871, 5358, 5894, 6484, 7132, 7845, 8630, 9493, 10442, 11487, 12635, 13899, 15289, 16818,
  18500, 20350, 22385, 24623, 27086, 29794, 32767,
];
const MOVES = [-1, -1, -1, -1, 2, 4, 6, 8];

function channel(d, at, shift, out) {
  let value = (d[at] | (d[at + 1] << 8)) << 16 >> 16;
  let index = Math.min(88, d[at + 2]);
  for (let i = 0; i < out.length; i++) {
    const code = (d[HEADER + i] >> shift) & 15;
    const step = STEPS[index];
    const delta = (step >> 3) + (code & 4 ? step : 0) + (code & 2 ? step >> 1 : 0) + (code & 1 ? step >> 2 : 0);
    value = Math.max(-32768, Math.min(32767, code & 8 ? value - delta : value + delta));
    index = Math.max(0, Math.min(88, index + MOVES[code & 7]));
    out[i] = value / 32768;
  }
}

/** @param {Uint8Array} d 聲音標頭後面的那一段。傳回 null＝長度不對 */
export function decodeAdpcm(d) {
  const n = d.length - HEADER;
  if (n <= 0) return null;
  const l = new Float32Array(n);
  const r = new Float32Array(n);
  channel(d, 0, 0, l);
  channel(d, 4, 4, r);
  return { l, r };
}
