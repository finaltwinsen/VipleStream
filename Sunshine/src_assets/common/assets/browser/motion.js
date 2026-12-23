// 主機協力補幀的動態向量：主機在編碼前算好，附在每張影像的位元流尾端。格式見 Sunshine/src/flat_mv_wire.h。
// 純邏輯，不碰 DOM，可以用 node 測。

const UUID = [0x7a, 0x1c, 0x56, 0x69, 0x70, 0x6c, 0x65, 0x46, 0x4d, 0x56, 0x9e, 0x31, 0x42, 0xd8, 0x0b, 0x6e];
const HEADER = 16;
const FLAG = { still: 1, reset: 2, unsure: 4, off: 8 };

const isUuid = (d, at) => UUID.every((b, i) => d[at + i] === b);

function leb128(d, at) {
  let v = 0;
  for (let i = 0; i < 5; i++) {
    const b = d[at + i];
    if (b === undefined) return null;
    v += (b & 0x7f) * 2 ** (7 * i);
    if (!(b & 0x80)) return { v, next: at + i + 1 };
  }
  return null;
}

/** AV1：最後一個 OBU 是不是我們的 OBU_PADDING */
function av1Body(d) {
  let at = 0;
  let last = null;
  while (at < d.length) {
    const start = at;
    const hdr = d[at++];
    if (hdr & 0x80 || !(hdr & 2)) return null;
    if (hdr & 4) at++;
    const n = leb128(d, at);
    if (!n || n.next + n.v > d.length) return null;
    last = { start, hdr, at: n.next, size: n.v };
    at = n.next + n.v;
  }
  if (!last || last.hdr !== 0x7a || last.size < UUID.length + HEADER || !isUuid(d, last.at)) return null;
  return { end: last.start, body: d.subarray(last.at + UUID.length, last.at + last.size) };
}

/** H.264／HEVC：最後一個 NAL 是不是我們的 SEI */
function seiBody(d, hevc) {
  const stop = Math.max(0, d.length - 262144);
  let sc = d.length - 3;
  while (sc >= stop && !(d[sc] === 0 && d[sc + 1] === 0 && d[sc + 2] === 1)) sc--;
  if (sc < stop) return null;
  let p = sc + 3;
  if (hevc) {
    if (d[p] !== 80 || d[p + 1] !== 1) return null;
    p += 2;
  } else if (d[p++] !== 6) return null;
  const r = new Uint8Array(d.length - p);
  let n = 0;
  let zeros = 0;
  for (; p < d.length; p++) {
    const b = d[p];
    if (zeros >= 2 && b === 3) {
      zeros = 0;
      continue;
    }
    r[n++] = b;
    zeros = b ? 0 : zeros + 1;
  }
  let q = 1;
  let size = 0;
  if (r[0] !== 5) return null;
  while (r[q] === 0xff && q < n) {
    size += 255;
    q++;
  }
  size += r[q++];
  if (!(size >= UUID.length + HEADER) || q + size > n || !isUuid(r, q)) return null;
  return { end: sc, body: r.subarray(q + UUID.length, q + size) };
}

const median = (a, b, c) => {
  const mx = a > b ? a : b;
  const mn = a > b ? b : a;
  return c >= mx ? mn : c <= mn ? mx : a + b - c;
};

/**
 * @param {Uint8Array} d 一張影像
 * @param {string} codec `avc1…`、`hev1…`、`av01…`
 * @returns {null | {end: number, reset: boolean, unsure: boolean, off: boolean, w: number, h: number, cell: number, sw: number, sh: number, field: Float32Array | null}}
 *   end＝扣掉向量之後的影像長度；field＝每格 (x, y)，單位是主機畫面的像素，方向是「上一張的位置 − 這一張的位置」；靜止時為 null
 */
export function takeMotion(d, codec) {
  const f = codec.startsWith('av01') ? av1Body(d) : seiBody(d, /^h(ev|vc)1/.test(codec));
  if (!f) return null;
  const v = new DataView(f.body.buffer, f.body.byteOffset, f.body.byteLength);
  const flags = v.getUint8(1);
  const step = v.getUint8(3) / 8;
  const w = v.getUint16(4, true);
  const h = v.getUint16(6, true);
  const out = {
    end: f.end, reset: !!(flags & FLAG.reset), unsure: !!(flags & FLAG.unsure), off: !!(flags & FLAG.off),
    w, h, cell: 1 << v.getUint8(2), sw: v.getUint16(8, true), sh: v.getUint16(10, true), field: null,
  };
  if (v.getUint8(0) !== 1 || !step || !w || !h || w > 1024 || h > 1024 || !out.sw || !out.sh) return { ...out, reset: true };
  if (flags & (FLAG.still | FLAG.reset | FLAG.off)) return out;

  const bits = f.body.subarray(HEADER);
  const limit = Math.min(bits.length * 8, v.getUint32(12, true));
  let pos = 0;
  const q = new Int32Array(w * h);
  const field = new Float32Array(w * h * 2);
  for (let plane = 0; plane < 2; plane++) {
    for (let y = 0, i = 0; y < h; y++) {
      for (let x = 0; x < w; x++, i++) {
        let len = 0;
        while (pos < limit && !((bits[pos >> 3] >> (7 - (pos & 7))) & 1)) {
          pos++;
          len++;
        }
        if (len > 17 || pos + len + 1 > limit) return { ...out, reset: true };
        let z = 0;
        for (let k = 0; k <= len; k++, pos++) z = (z << 1) | ((bits[pos >> 3] >> (7 - (pos & 7))) & 1);
        z--;
        const a = x ? q[i - 1] : 0;
        const b = y ? q[i - w] : 0;
        const c = x && y ? q[i - w - 1] : 0;
        q[i] = (z & 1 ? (z + 1) >> 1 : -(z >> 1)) + median(a, b, c);
        field[i * 2 + plane] = q[i] * step;
      }
    }
  }
  out.field = field;
  return out;
}
