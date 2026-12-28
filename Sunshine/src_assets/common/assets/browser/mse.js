// 只走 WebSocket 時用 MediaSource 把 H.264／HEVC 直接播進同一個 <video>。
// 前半是純函式：Annex-B 影格拆參數集、封成 fMP4（init segment 與 moof／mdat）、
// 時間軸與追趕／修剪的決定，都可以在 node 裡測；後半 MsePlayer 才碰瀏覽器。
// 參考相容頁 compat.js 已在實機驗證過的 H.264 封裝，HEVC 照 ISO-BMFF（hvcC）同一套寫法。

export const MSE_TIMESCALE = 1000000;
export const MSE_KEEP_MIN_FRAMES = 3;
export const MSE_KEEP_MAX_FRAMES = 15;
export const MSE_MAX_BUFFER_SEC = 8;
export const MSE_TARGET_BUFFER_SEC = 4;

const MAX_QUEUE_FRAMES = 240;
const KEY_ASK_MS = 1000;
const SEEK_GAP_MS = 1000;
const STALL_MS = 5000;
const CHASE_MS = 100;
const SEEK_LAG_SEC = 0.5; // 多落後這麼多才跳或要關鍵幀；瀏覽器的 MSE 平常就會多墊幾張，太敏感會每秒都在要大張畫面
const MAX_DUR_US = 100000;
const MAX_SPARSE_DUR_US = 250000;
const SPARSE_ARRIVE_MS = 100;

// ---- 小工具（box 組裝共用） ----

const bytesOf = (list) => {
  let n = 0;
  for (const p of list) n += p.length;
  const out = new Uint8Array(n);
  let at = 0;
  for (const p of list) { out.set(p, at); at += p.length; }
  return out;
};
const u16 = (v) => [(v >> 8) & 255, v & 255];
const u32 = (v) => [(v >>> 24) & 255, (v >>> 16) & 255, (v >>> 8) & 255, v & 255];
const zeros = (n) => new Array(n).fill(0);
const tag = (s) => [s.charCodeAt(0), s.charCodeAt(1), s.charCodeAt(2), s.charCodeAt(3)];
function box(type, ...parts) {
  let n = 8;
  for (const p of parts) n += p.length;
  return bytesOf([u32(n), tag(type), ...parts]);
}
function put32(out, at, v) {
  out[at] = (v >>> 24) & 255;
  out[at + 1] = (v >>> 16) & 255;
  out[at + 2] = (v >>> 8) & 255;
  out[at + 3] = v & 255;
}
function putTag(out, at, s) {
  out[at] = s.charCodeAt(0);
  out[at + 1] = s.charCodeAt(1);
  out[at + 2] = s.charCodeAt(2);
  out[at + 3] = s.charCodeAt(3);
}
const hex2 = (v) => (v < 16 ? '0' : '') + (v & 255).toString(16);

/** 兩個 byte 陣列內容一樣嗎（參數集比對用） */
export function bytesEqual(a, b) {
  if (!a || !b || a.length !== b.length) return false;
  for (let i = 0; i < a.length; i++) if (a[i] !== b[i]) return false;
  return true;
}

// ---- Annex-B 拆解 ----

/**
 * @param {Uint8Array} data Annex-B 位元流
 * @param {'h264' | 'hevc'} kind NAL 型別的取法不同（H.264 取低 5 位元，HEVC 取第 2..7 位元）
 * @returns {{type: number, data: Uint8Array}[]} 每個 NAL（不含起始碼，尾端多餘的 0 去掉）
 */
export function scanNals(data, kind = 'h264') {
  const out = [];
  const n = data.length;
  let start = -1;
  const push = (s, e) => {
    while (e > s && data[e - 1] === 0) e--; // 4 位元組起始碼多出來的一個 0
    if (e <= s) return;
    const type = kind === 'hevc' ? (data[s] >> 1) & 0x3f : data[s] & 31;
    out.push({ type, data: data.subarray(s, e) });
  };
  for (let i = 0; i + 2 < n; i++) {
    if (data[i] !== 0 || data[i + 1] !== 0 || data[i + 2] !== 1) continue;
    if (start >= 0) push(start, i);
    start = i + 3;
    i = start - 1;
  }
  if (start >= 0) push(start, n);
  return out;
}

/**
 * 一張編碼影格 → 參數集與 AVCC 包法（4 位元組長度前綴）的資料。
 * 參數集與 AUD、填充拿掉（進 init segment 或直接丟棄），其餘 NAL 原樣保留（含防競爭位元組）。
 * @returns {{vps: Uint8Array | null, sps: Uint8Array | null, pps: Uint8Array | null, data: Uint8Array}}
 */
export function splitFrame(data, kind) {
  const drop = kind === 'hevc' ? new Set([35, 36, 37, 38]) : new Set([9, 12]);
  let vps = null;
  let sps = null;
  let pps = null;
  let total = 0;
  const nals = scanNals(data, kind);
  for (const { type, data: nal } of nals) {
    if (kind === 'hevc' && type === 32 && !vps) vps = nal;
    else if (type === (kind === 'hevc' ? 33 : 7) && !sps) sps = nal;
    else if (type === (kind === 'hevc' ? 34 : 8) && !pps) pps = nal;
    else if (!drop.has(type) && !(kind === 'hevc' ? type === 32 || type === 33 || type === 34 : type === 7 || type === 8)) total += 4 + nal.length;
  }
  const out = new Uint8Array(total);
  let at = 0;
  for (const { type, data: nal } of nals) {
    const isParam = kind === 'hevc' ? type === 32 || type === 33 || type === 34 : type === 7 || type === 8;
    if (isParam || drop.has(type)) continue;
    put32(out, at, nal.length);
    at += 4;
    out.set(nal, at);
    at += nal.length;
  }
  return { vps, sps, pps, data: out };
}

/** 這組參數集跟上一組一樣嗎（任一邊缺就當不同） */
export function paramsEqual(a, b) {
  if (!a || !b) return false;
  return bytesEqual(a.sps, b.sps) && bytesEqual(a.pps, b.pps) && (!a.vps || !b.vps || bytesEqual(a.vps, b.vps));
}

/** 關鍵幀的參數集齊不齊（沒有就不能建 init segment） */
export function paramsReady(kind, p) {
  if (!p || !p.sps || !p.pps) return false;
  return kind !== 'hevc' || !!p.vps;
}

/** gateway／設定用的名稱 → mse.js 的格式名；AV1 與未知回空字串（不試） */
export function mseKindOfCodec(codec) {
  if (/^avc/.test(codec || '')) return 'h264';
  if (/^(hev|hvc)/.test(codec || '')) return 'hevc';
  return '';
}

// ---- HEVC SPS 解析（只取 hvcC 與 codec 字串要的） ----

/** 去掉防競爭位元組（00 00 03 → 00 00）的 RBSP */
function rbsp(nal) {
  const out = [];
  let zeros = 0;
  for (let i = 0; i < nal.length; i++) {
    const b = nal[i];
    if (zeros >= 2 && b === 3) { zeros = 0; continue; }
    zeros = b === 0 ? zeros + 1 : 0;
    out.push(b);
  }
  return Uint8Array.from(out);
}

class Bits {
  constructor(data) { this.d = data; this.pos = 0; }
  u(n) {
    let v = 0;
    for (let i = 0; i < n; i++) {
      const byte = this.d[this.pos >> 3];
      if (byte === undefined) throw new Error('sps short');
      v = v * 2 + ((byte >> (7 - (this.pos & 7))) & 1);
      this.pos++;
    }
    return v;
  }
  ue() {
    let zeros = 0;
    while (this.u(1) === 0) { if (++zeros > 31) throw new Error('sps ue'); }
    return (1 << zeros) - 1 + (zeros ? this.u(zeros) : 0);
  }
}

/** profile_tier_level：回傳原始 12 個位元組（hvcC 用）與解析欄位；maxSubLayers＝明示的子層數 */
function readPtl(r, maxSubLayers) {
  const first = (r.u(2) << 6) | (r.u(1) << 5) | r.u(5);
  const compat = r.u(32);
  const constraint = [];
  for (let i = 0; i < 6; i++) constraint.push(r.u(8));
  const level = r.u(8);
  const subProfile = [];
  const subLevel = [];
  for (let i = 0; i < 8; i++) subProfile.push(r.u(1));
  for (let i = 0; i < 8; i++) subLevel.push(r.u(1));
  for (let i = maxSubLayers; i < 8; i++) r.u(2);
  for (let i = 0; i < maxSubLayers; i++) {
    if (subProfile[i]) { r.u(2); r.u(1); r.u(5); r.u(32); for (let j = 0; j < 6; j++) r.u(8); }
  }
  for (let i = 0; i < maxSubLayers; i++) if (subLevel[i]) r.u(8);
  const bytes = [first, (compat >>> 24) & 255, (compat >>> 16) & 255, (compat >>> 8) & 255, compat & 255, ...constraint, level];
  return { bytes, space: first >> 6, tier: (first >> 5) & 1, profile: first & 31, compat, level };
}

/**
 * 解析 HEVC SPS 拿 chroma、位深、子層數、寬高（寬高只在設定沒給時備用）。
 * 解析不到回 null，呼叫端用最常見的 4:2:0／8 位元假設。
 */
export function parseHevcSps(sps) {
  if (!sps || sps.length < 4) return null;
  try {
    const r = new Bits(rbsp(sps));
    r.u(16); // NAL 標頭
    r.u(4); // sps_video_parameter_set_id
    const maxSubMinus1 = r.u(3);
    r.u(1); // temporal_id_nesting_flag
    const ptl = readPtl(r, maxSubMinus1);
    r.ue(); // sps_seq_parameter_set_id
    const chroma = r.ue();
    if (chroma === 3) r.u(1);
    const w = r.ue();
    const h = r.ue();
    if (r.u(1)) { r.ue(); r.ue(); r.ue(); r.ue(); }
    const lumaDepth = r.ue() + 8;
    const chromaDepth = chroma ? r.ue() + 8 : lumaDepth;
    return { ptlBytes: ptl.bytes, maxSubLayers: maxSubMinus1 + 1, chroma, lumaDepth, chromaDepth, w, h };
  } catch {
    return null;
  }
}

/** 跟閘道 codec_info.cpp 的 hevc_string 同一個算法（輸出 hev1.…）；參數不足回常見的預設 */
export function hevcCodecString(sps) {
  const parsed = sps ? parseHevcSps(sps) : null;
  let ptl = parsed?.ptlBytes;
  if (!ptl && sps && sps.length >= 15) ptl = [...sps.subarray(3, 15)];
  if (!ptl || ptl.length < 12) return 'hev1.1.6.L123.B0';
  const spaces = ['', 'A', 'B', 'C'];
  // 相容旗標反位元序（與閘道 codec_info.cpp 相同）
  let reversed = 0;
  const flags = ((ptl[1] << 24) | (ptl[2] << 16) | (ptl[3] << 8) | ptl[4]) >>> 0;
  for (let i = 0; i < 32; i++) if (flags & (1 << i)) reversed |= 1 << (31 - i);
  let last = 10;
  while (last >= 5 && ptl[last] === 0) last--;
  let extra = '';
  for (let i = 5; i <= last; i++) extra += '.' + ptl[i].toString(16).toUpperCase();
  return `hev1.${spaces[(ptl[0] >> 6) & 3]}${ptl[0] & 31}.${(reversed >>> 0).toString(16).toUpperCase()}.${ptl[0] & 32 ? 'H' : 'L'}${ptl[11]}${extra}`;
}

/** 實際 SPS 對應的 SourceBuffer 型別（依序試：小寫、hev1／hvc1 換寫法、大寫） */
export function mseMimeTypes(kind, params) {
  if (kind === 'h264' && params?.sps?.length >= 4) {
    const c = hex2(params.sps[1]) + hex2(params.sps[2]) + hex2(params.sps[3]);
    return [`video/mp4; codecs="avc1.${c}"`, `video/mp4; codecs="avc1.${c.toUpperCase()}"`];
  }
  if (kind === 'hevc' && params?.sps) {
    const base = hevcCodecString(params.sps);
    const hvc = 'hvc1' + base.slice(4);
    return [`video/mp4; codecs="${hvc}"`, `video/mp4; codecs="${base}"`];
  }
  return [];
}

/** 還沒拿到關鍵幀前，先問瀏覽器收不收的常見型別 */
export function mseGenericTypes(kind) {
  if (kind === 'h264') return ['avc1.640034', 'avc1.4D4034', 'avc1.42E034'].map((c) => `video/mp4; codecs="${c}"`);
  if (kind === 'hevc') return ['hvc1.1.6.L156.B0', 'hev1.1.6.L156.B0', 'hvc1.1.6.L123.B0'].map((c) => `video/mp4; codecs="${c}"`);
  return [];
}

/** 這個環境的 MediaSource 收不收這一種（不存在、問不到、型別不支援都回 false；AV1 一律不試） */
export function mseCanPlay(kind, env = globalThis) {
  if (kind !== 'h264' && kind !== 'hevc') return false;
  const MS = env?.MediaSource;
  if (!MS) return false;
  if (typeof MS.isTypeSupported !== 'function') return true; // 有建構子但問不到：讓 addSourceBuffer 決定
  try {
    return mseGenericTypes(kind).some((t) => MS.isTypeSupported(t));
  } catch {
    return false;
  }
}

/** 兩種格式任一種能播嗎（開場探測用） */
export function mseSupported(env = globalThis) {
  return mseCanPlay('h264', env) || mseCanPlay('hevc', env);
}

/**
 * 決定這一場直連走哪種：WebRTC 能用就維持原本的 rtc；只有 WebSocket 的路才輪到 mse。
 * 純函式，session.js 的參數選擇與單元測試共用同一份規則。
 * @returns {'rtc' | 'mse' | ''}
 */
export function directKindFor({ motion = false, video = false, transport = 'auto', rtc = false, mse = false, prefer = false, directBroken = false, rtcBroken = false, mseBroken = false } = {}) {
  if (motion || !video || directBroken || !prefer) return '';
  if (transport !== 'ws' && rtc && !rtcBroken) return 'rtc';
  if (transport !== 'rtc' && mse && !mseBroken) return 'mse';
  return '';
}

// ---- fMP4 封裝 ----

const MATRIX = [...u32(0x10000), ...zeros(12), ...u32(0x10000), ...zeros(12), ...u32(0x40000000)];

/** hvcC：一般 profile／level 從 SPS 的 PTL 取，chroma 與位深從 SPS 解析（解析不到用 4:2:0／8 位元） */
export function hvcConfig(params) {
  const { vps, sps, pps } = params;
  const parsed = parseHevcSps(sps);
  let ptl = parsed?.ptlBytes;
  if (!ptl && sps && sps.length >= 15) ptl = [...sps.subarray(3, 15)];
  if (!ptl || ptl.length < 12) ptl = [0x60, 0, 0, 0, 0, 0x90, 0, 0, 0, 0, 0, 0x78];
  const chroma = parsed?.chroma ?? 1;
  const luma = Math.min(7, Math.max(0, (parsed?.lumaDepth ?? 8) - 8));
  const chromaDepth = Math.min(7, Math.max(0, (parsed?.chromaDepth ?? 8) - 8));
  const layers = Math.min(7, Math.max(1, parsed?.maxSubLayers ?? 1));
  const temporal = ((layers - 1) << 3) | (1 << 2) | 3; // constantFrameRate=0、temporalIdNested=1、lengthSizeMinusOne=3（4 位元組長度）
  const arrays = [];
  for (const [type, nal] of [[32, vps], [33, sps], [34, pps]]) {
    if (!nal?.length) continue;
    arrays.push([0x80 | type, ...u16(1), ...u16(nal.length)], nal);
  }
  return box('hvcC',
    [1, ptl[0], ptl[1], ptl[2], ptl[3], ptl[4], ptl[5], ptl[6], ptl[7], ptl[8], ptl[9], ptl[10], ptl[11],
      0xf0, 0x00, 0xfc | (chroma & 3), 0xf8 | luma, 0xf8 | chromaDepth, 0, 0, temporal, arrays.length / 2],
    ...arrays);
}

/**
 * init segment（ftyp＋moov）。寬高用這次串流的設定（閘道給的實際大小），參數集來自關鍵幀。
 * @param {{kind: 'h264' | 'hevc', w: number, h: number, params: object, timescale?: number}} o
 */
export function initSegment({ kind, w = 1280, h = 720, params, timescale = MSE_TIMESCALE }) {
  const cfg = kind === 'hevc'
    ? hvcConfig(params)
    : box('avcC', [1, params.sps[1], params.sps[2], params.sps[3], 0xff, 0xe1], u16(params.sps.length), params.sps, [1], u16(params.pps.length), params.pps);
  const entry = box(kind === 'hevc' ? 'hvc1' : 'avc1', zeros(6), u16(1), zeros(16), u16(w), u16(h),
    u32(0x480000), u32(0x480000), zeros(4), u16(1), zeros(32), u16(24), u16(0xffff), cfg);
  const stbl = box('stbl', box('stsd', zeros(4), u32(1), entry), box('stts', zeros(8)), box('stsc', zeros(8)), box('stsz', zeros(12)), box('stco', zeros(8)));
  const minf = box('minf', box('vmhd', [0, 0, 0, 1], zeros(8)), box('dinf', box('dref', zeros(4), u32(1), box('url ', [0, 0, 0, 1]))), stbl);
  const mdia = box('mdia', box('mdhd', zeros(12), u32(timescale), zeros(4), u16(0x55c4), zeros(2)),
    box('hdlr', zeros(8), tag('vide'), zeros(12), [0x76, 0]), minf);
  const trak = box('trak', box('tkhd', [0, 0, 0, 3], zeros(8), u32(1), zeros(4), zeros(4), zeros(8), zeros(8), MATRIX, u32(w * 65536), u32(h * 65536)), mdia);
  const moov = box('moov', box('mvhd', zeros(12), u32(timescale), zeros(4), u32(0x10000), u16(0x100), zeros(10), MATRIX, zeros(24), u32(2)), trak,
    box('mvex', box('trex', zeros(4), u32(1), u32(1), zeros(12))));
  const brand = kind === 'hevc' ? 'hvc1' : 'avc1';
  return bytesOf([box('ftyp', tag('iso5'), u32(1), tag('iso5'), tag(brand)), moov]);
}

/**
 * 一張的 media segment：moof（mfhd／traf 的 tfhd、tfdt、trun）＋ mdat，data 是 AVCC 包法。
 * 版面與 compat.js 實機驗證過的相同（100＋8 標頭），只是時間軸由呼叫端累加保證不倒退。
 */
export function fragment({ seq = 1, timeUs = 0, durUs = 16667, key = false, data }) {
  const flags = key ? 0x02000000 : 0x01010000;
  const len = data.length;
  const out = new Uint8Array(108 + len);
  put32(out, 0, 100); putTag(out, 4, 'moof');
  put32(out, 8, 16); putTag(out, 12, 'mfhd');
  put32(out, 16, 0);
  put32(out, 20, seq);
  put32(out, 24, 76); putTag(out, 28, 'traf');
  put32(out, 32, 16); putTag(out, 36, 'tfhd');
  put32(out, 40, 0x00020000);
  put32(out, 44, 1);
  put32(out, 48, 20); putTag(out, 52, 'tfdt');
  put32(out, 56, 0x01000000);
  put32(out, 60, Math.floor(timeUs / 4294967296));
  put32(out, 64, timeUs >>> 0);
  put32(out, 68, 32); putTag(out, 72, 'trun');
  put32(out, 76, 0x00000701);
  put32(out, 80, 1);
  put32(out, 84, 108);
  put32(out, 88, durUs);
  put32(out, 92, len);
  put32(out, 96, flags);
  put32(out, 100, len + 8); putTag(out, 104, 'mdat');
  out.set(data, 108);
  return out;
}

// ---- 時間軸、緩衝修剪、追趕（純規則） ----

/**
 * 這一張要佔多久（微秒）。跟 compat.js 同一套：稀疏時用實際到達間隔，密集時用主機時間戳差，夾在上限內。
 * 主機時間戳是 32 位元、會繞回也會在重連後重來：差用無號減，0 或大到不合理就用名目張數，呼叫端累加後時間軸永遠往前。
 */
export function frameDurationUs({ ptsUs = null, lastPtsUs = null, fps = 60, arriveGapMs = 0 } = {}) {
  const nominal = Math.round(1000000 / (fps > 0 ? fps : 60));
  if (arriveGapMs > SPARSE_ARRIVE_MS) return Math.min(MAX_SPARSE_DUR_US, Math.max(1000, Math.round(arriveGapMs * 1000)));
  if (ptsUs === null || lastPtsUs === null) return nominal;
  const gap = (ptsUs - lastPtsUs) >>> 0;
  if (!gap) return nominal;
  return Math.min(MAX_DUR_US, Math.max(1000, gap));
}

/**
 * 舊緩衝剪到哪裡：總長超過上限才剪，剪在關鍵幀上，而且只剪已經播過的（不刪還沒播到的）。
 * @returns {{from: number, to: number, key: number} | null}
 */
export function trimPlan({ start = 0, end = 0, currentTime = 0, keys = [], maxSpanSec = MSE_MAX_BUFFER_SEC, targetSpanSec = MSE_TARGET_BUFFER_SEC } = {}) {
  if (!(end - start > maxSpanSec)) return null;
  const limit = Math.min(end - targetSpanSec, currentTime);
  let key = null;
  for (const k of keys) {
    if (k > limit) break;
    if (k > start + 0.001) key = k;
  }
  return key === null ? null : { from: start, to: key - 0.001, key };
}

/**
 * 落後追趕：落後太多就跳到離直播邊 keep 的那張關鍵幀；附近沒關鍵幀就先要一張；小落後用 1.1 倍速收。
 * @returns {{action: 'seek', time: number} | {action: 'key'} | {action: 'rate', rate: number} | {action: 'none', rate: 1}}
 */
export function chasePlan({ lagSec = 0, keepSec = 0.05, start = 0, end = 0, currentTime = 0, keys = [], seeking = false, started = true, hidden = false, fps = 60 } = {}) {
  if (hidden || seeking || !(end > start)) return { action: 'none', rate: 1 };
  const frameSec = 1 / (fps > 0 ? fps : 60);
  const target = end - keepSec;
  if (lagSec > keepSec + SEEK_LAG_SEC) {
    let key = null;
    for (const k of keys) {
      if (k > target) break;
      if (k >= start) key = k;
    }
    if (key !== null && key > currentTime + frameSec) return { action: 'seek', time: key };
    if (started) return { action: 'key' };
    return { action: 'none', rate: 1 }; // 還沒起播：從頭播比較快，跳到 0 沒有意義
  }
  if (lagSec > keepSec * 1.25 + frameSec) return { action: 'rate', rate: 1.1 };
  return { action: 'none', rate: 1 };
}

/** 見底（waiting）就多留幾張，穩定很久才慢慢降回下限；其餘事件不動 */
export function nextKeepFrames(keep, event) {
  const cur = Number.isFinite(keep) ? Math.min(MSE_KEEP_MAX_FRAMES, Math.max(MSE_KEEP_MIN_FRAMES, Math.round(keep))) : MSE_KEEP_MIN_FRAMES;
  if (event === 'dry') return Math.min(MSE_KEEP_MAX_FRAMES, cur + 2);
  if (event === 'stable') return Math.max(MSE_KEEP_MIN_FRAMES, cur - 1);
  return cur;
}

// ---- 播放器 ----

/**
 * MediaSource 播放器：餵它一張張編碼影格（Annex-B），它封 fMP4 appendBuffer 進 <video>，
 * 維持約 2～3 張的直播緩衝（見底才加）、落後跳關鍵幀追趕、舊緩衝定時修剪。
 * 任何失敗只回報一次 onFail，由呼叫端退回畫布；這個類別不自己重連。
 */
export class MsePlayer {
  /**
   * @param {object} video <video> 元素（測試可用假的）
   * @param {{onFail?: (why: string) => void, onFirst?: () => void, onSize?: (w: number, h: number) => void,
   *          onEvent?: (e: string) => void, requestKey?: () => void}} cb
   * @param {{env?: object, now?: () => number, timer?: boolean}} [opts] env 可注入假的 MediaSource／URL 供測試
   */
  constructor(video, cb = {}, opts = {}) {
    this.video = video;
    this.cb = cb;
    this.env = opts.env || globalThis;
    this.nowFn = opts.now || (() => (typeof performance !== 'undefined' && performance.now ? performance.now() : Date.now()));
    this.config = null;
    this.params = null;
    this.ms = null;
    this.sb = null;
    this.url = null;
    this.queue = []; // {data, frames}
    this.queuedFrames = 0;
    this.seq = 0;
    this.timeUs = 0;
    this.lastPtsUs = null;
    this.lastArriveAt = 0;
    this.lastFrameNo = null;
    this.waitKey = true;
    this.renew = false;
    this.started = false;
    this.closed = false;
    this.failed = false;
    this.appended = 0; // 已 appendBuffer 的影格累計（統計的 decoded 用）
    this.recv = 0;
    this.keys = []; // 時間軸上關鍵幀的位置（秒）
    this.keepFrames = MSE_KEEP_MIN_FRAMES;
    this.keepRaisedAt = 0;
    this.hidden = false;
    this.quotaRetried = false;
    this.keyAskedAt = -1e9;
    this.seekAt = -1e9;
    this.lastSig = null;
    this.progressAt = this.nowFn();
    this.recvAtProgress = 0;
    this.stallKeys = 0;
    this.timer = 0;
    this.onVideoError = () => this.#fail('video error');
    this.onWaiting = () => {
      this.keepFrames = nextKeepFrames(this.keepFrames, 'dry');
      this.keepRaisedAt = this.nowFn();
      this.cb.onEvent?.('mse waiting keep=' + this.keepFrames);
    };
    if (video?.addEventListener) {
      video.addEventListener('error', this.onVideoError);
      video.addEventListener('waiting', this.onWaiting);
    }
    if (opts.timer !== false && typeof this.env.setInterval === 'function') {
      this.timer = this.env.setInterval(() => this.chase(), CHASE_MS);
    }
  }

  /** 這一個播放器的環境收不收這一種格式（建構前先問，避免白建 MediaSource） */
  canPlay(kind) {
    return mseCanPlay(kind, this.env);
  }

  /** 設定（閘道的 video 訊息）：格式／寬高變了就等下一張關鍵幀重開，張數變了只更新節奏 */
  configure(m = {}) {
    const kind = m.kind || mseKindOfCodec(m.codec || '');
    const next = {
      kind,
      w: m.w > 0 ? m.w : this.config?.w || 0,
      h: m.h > 0 ? m.h : this.config?.h || 0,
      fps: m.fps > 0 ? m.fps : this.config?.fps || 60,
    };
    const cur = this.config;
    if (cur && (cur.kind !== next.kind || (next.w && cur.w && next.w !== cur.w) || (next.h && cur.h && next.h !== cur.h))) {
      this.renew = true;
      this.waitKey = true;
    }
    this.config = next;
    return next;
  }

  /**
   * 一張編碼影格（Annex-B payload，不含 WebSocket 標頭）。
   * @param {{data: Uint8Array, key: boolean, ptsUs?: number, frameNo?: number, codec?: string, kind?: string, w?: number, h?: number, fps?: number}} f
   * @returns {boolean} 有沒有收下
   */
  packet(f = {}) {
    if (this.closed || this.failed) return false;
    if (this.hidden) { // 背景時瀏覽器會停下解碼：不要讓緩衝無上限長大，回來再要關鍵幀
      this.waitKey = true;
      return false;
    }
    if (!f.data?.length) return false;
    const cfg = this.configure(f);
    const { kind } = cfg;
    if (kind !== 'h264' && kind !== 'hevc') {
      this.#fail('unsupported codec');
      return false;
    }
    this.recv++;
    const now = this.nowFn();
    const frameNo = Number.isFinite(f.frameNo) ? f.frameNo >>> 0 : null;
    if (frameNo !== null && this.lastFrameNo !== null && frameNo !== ((this.lastFrameNo + 1) >>> 0) && !f.key) {
      this.waitKey = true;
      this.#askKey(now);
    }
    if (frameNo !== null) this.lastFrameNo = frameNo;
    if (this.waitKey && !f.key) return false;
    const split = splitFrame(f.data, kind);
    if (f.key) {
      // 後面的關鍵幀可能只帶一部分參數集：缺的沿用上一組（有帶的必須跟上一組一樣），齊的才拿去比對／重開
      const reuse = this.params && (!split.sps || bytesEqual(split.sps, this.params.sps))
        && (!split.pps || bytesEqual(split.pps, this.params.pps)) && (!split.vps || bytesEqual(split.vps, this.params.vps));
      const effective = paramsReady(kind, split) ? split
        : reuse ? { vps: split.vps || this.params.vps, sps: split.sps || this.params.sps, pps: split.pps || this.params.pps } : null;
      if (!effective) { // 參數集不齊又沒有上一組可沿用：等下一張關鍵幀，不要拿壞資料去建 MediaSource
        this.waitKey = true;
        this.#askKey(now);
        return false;
      }
      if (!this.ms || this.renew || !paramsEqual(effective, this.params)) {
        if (!this.#open(effective)) return false;
      }
    } else if (!this.ms || !split.data.length) {
      return false;
    }
    const dur = frameDurationUs({
      ptsUs: Number.isFinite(f.ptsUs) ? f.ptsUs >>> 0 : null,
      lastPtsUs: this.lastPtsUs,
      fps: cfg.fps,
      arriveGapMs: this.lastArriveAt ? now - this.lastArriveAt : 0,
    });
    this.lastArriveAt = now;
    if (Number.isFinite(f.ptsUs)) this.lastPtsUs = f.ptsUs >>> 0;
    const timeUs = this.timeUs;
    this.timeUs += dur; // 只加正數，時間軸不會倒退（繞回與重連都夾在 frameDurationUs 裡）
    const frag = fragment({ seq: ++this.seq, timeUs, durUs: dur, key: !!f.key, data: split.data });
    if (f.key) {
      this.keys.push(timeUs / MSE_TIMESCALE);
      if (this.keys.length > 10000) this.keys.splice(0, this.keys.length - 10000);
    }
    this.queue.push({ data: frag, frames: 1 });
    this.queuedFrames++;
    if (this.queuedFrames > MAX_QUEUE_FRAMES) {
      this.#fail('queue');
      return false;
    }
    this.waitKey = false;
    this.pump();
    return true;
  }

  /** 關掉這一輪 MediaSource 重新來：參數集（或解析度）變了、或第一次 */
  #open(params) {
    const { kind, w, h } = this.config;
    const types = mseMimeTypes(kind, params);
    const MS = this.env.MediaSource;
    if (!MS) { this.#fail('unsupported'); return false; }
    let candidates = types;
    if (typeof MS.isTypeSupported === 'function') {
      candidates = types.filter((t) => {
        try { return MS.isTypeSupported(t); } catch { return false; }
      });
      if (!candidates.length) { this.#fail('type'); return false; }
    }
    let ms;
    try {
      ms = new MS();
    } catch (e) {
      this.#fail('source ' + ((e && e.name) || 'error'));
      return false;
    }
    // 新 MediaSource 從 0 重新算時間軸
    this.#teardownSourceOnly();
    this.ms = ms;
    this.params = params;
    this.renew = false;
    this.seq = 0;
    this.timeUs = 0;
    this.lastPtsUs = null;
    this.lastArriveAt = 0;
    this.keys = [];
    this.quotaRetried = false;
    this.stallKeys = 0;
    this.started = false;
    this.queue = [{ data: initSegment({ kind, w: w || 1920, h: h || 1080, params }), frames: 0 }];
    this.queuedFrames = 0;
    ms.addEventListener?.('sourceopen', () => {
      if (this.closed || this.ms !== ms || this.sb) return;
      let lastErr = null;
      for (const t of candidates) {
        try {
          this.sb = ms.addSourceBuffer(t);
          break;
        } catch (e) { lastErr = e; }
      }
      if (!this.sb) { this.#fail('buffer ' + ((lastErr && lastErr.name) || 'error')); return; }
      try { if ('mode' in this.sb && this.sb.mode !== 'segments') this.sb.mode = 'segments'; } catch { /* 只支援預設模式 */ }
      this.sb.addEventListener?.('updateend', () => { if (!this.closed && this.ms === ms) this.pump(); });
      this.sb.addEventListener?.('error', () => { if (!this.closed && this.ms === ms) this.#fail('sourcebuffer'); });
      if (this.video) {
        this.video.muted = true;
        this.video.playsInline = true;
        this.#play();
      }
      this.cb.onSize?.(w, h);
      this.pump();
    });
    const URLobj = this.env.URL;
    if (!URLobj?.createObjectURL) { this.#fail('url'); return false; }
    try {
      if (this.url) URLobj.revokeObjectURL?.(this.url);
      this.url = URLobj.createObjectURL(ms);
      if (this.video) {
        if (this.video.srcObject) this.video.srcObject = null; // 先前接過 WebRTC 的軌：srcObject 優先於 src，不清掉新的來源不會播
        this.video.src = this.url;
      }
    } catch (e) {
      this.#fail('url ' + ((e && e.name) || 'error'));
      return false;
    }
    return true;
  }

  /** 只收掉舊的 MediaSource 本身（換新的之前），不動 <video> 的播放（馬上會掛上新的） */
  #teardownSourceOnly() {
    try { this.sb?.abort?.(); } catch { /* 已經結束 */ }
    this.sb = null;
    this.ms = null;
    if (this.url && this.env.URL?.revokeObjectURL) {
      try { this.env.URL.revokeObjectURL(this.url); } catch { /* 已經收了 */ }
      this.url = null;
    }
  }

  #play() {
    try {
      const p = this.video?.play?.();
      if (p && typeof p.catch === 'function') p.catch(() => {});
    } catch { /* 自動播放被擋時由 chase 再試 */ }
  }

  #askKey(now) {
    if (now - this.keyAskedAt < KEY_ASK_MS) return;
    this.keyAskedAt = now;
    this.cb.requestKey?.();
  }

  /** 把佇列裡的片段 appendBuffer 進去；正在 updating 就等 updateend */
  pump() {
    const sb = this.sb;
    if (this.closed || this.failed || !sb || sb.updating || !this.ms || this.ms.readyState !== 'open') return;
    if (!this.queue.length) return;
    if (this.#trim()) return; // 先剪舊的，updateend 後再 append
    const entry = this.queue.length === 1 ? this.queue[0] : { data: bytesOf(this.queue.map((q) => q.data)), frames: this.queue.reduce((a, q) => a + q.frames, 0) };
    const taken = this.queue;
    this.queue = [];
    try {
      sb.appendBuffer(entry.data);
    } catch (e) {
      this.queue = taken.concat(this.queue);
      this.queuedFrames = this.queue.reduce((a, q) => a + q.frames, 0);
      if (e && e.name === 'QuotaExceededError' && !this.quotaRetried) {
        this.quotaRetried = true;
        if (this.#trimHard()) {
          this.cb.onEvent?.('mse quota trim');
          this.pump();
          return;
        }
      }
      this.#fail('append ' + ((e && e.name) || 'error'));
      return;
    }
    this.quotaRetried = false;
    this.appended += entry.frames;
    this.queuedFrames = Math.max(0, this.queuedFrames - entry.frames);
  }

  #range() {
    try {
      const b = this.video?.buffered;
      if (!b || !b.length) return null;
      const ct = this.video.currentTime || 0;
      for (let i = 0; i < b.length; i++) {
        if (ct >= b.start(i) && ct <= b.end(i)) return { start: b.start(i), end: b.end(i) };
      }
      return { start: b.start(0), end: b.end(b.length - 1) };
    } catch {
      return null;
    }
  }

  /** 修剪舊緩衝成功回 true（真的剪掉一段）；正在 updating 或沒有可剪的回 false */
  trim() {
    if (this.closed || this.failed || !this.sb || this.sb.updating) return false;
    return this.#trim();
  }

  #trim() {
    const r = this.#range();
    if (!r || !this.sb) return false;
    const plan = trimPlan({ ...r, currentTime: this.video.currentTime || 0, keys: this.keys });
    if (!plan) return false;
    try {
      this.sb.remove(plan.from, plan.to);
    } catch {
      return false;
    }
    this.keys = this.keys.filter((k) => k >= plan.key);
    return true;
  }

  /** 配額爆掉時：把播過的部分剪到最近的關鍵幀，先騰出空間再重試一次 */
  #trimHard() {
    const r = this.#range();
    if (!r || !this.sb || this.sb.updating) return false;
    const ct = this.video.currentTime || 0;
    let key = null;
    for (const k of this.keys) {
      if (k > ct) break;
      if (k > r.start + 0.001) key = k;
    }
    if (key === null) return false;
    try {
      this.sb.remove(r.start, key - 0.001);
    } catch {
      return false;
    }
    this.keys = this.keys.filter((k) => k >= key);
    return true;
  }

  /** 直播追趕＋停滯檢查；計時器每 100 ms 叫一次，測試可直接傳時間叫 */
  chase(now = this.nowFn()) {
    if (this.closed || this.failed) return;
    const range = this.#range();
    const v = this.video;
    if (!this.started && v && v.readyState >= 2 && v.videoWidth > 0) {
      this.started = true;
      this.lastSig = this.#shownSig();
      this.progressAt = now;
      this.recvAtProgress = this.recv;
      this.cb.onFirst?.();
    }
    if (this.started) this.#checkStall(now);
    if (!range || !this.sb) return;
    if (this.trim()) return;
    const fps = this.config?.fps || 60;
    const keepSec = this.keepFrames / fps;
    const plan = chasePlan({
      lagSec: range.end - (v.currentTime || 0),
      keepSec,
      start: range.start,
      end: range.end,
      currentTime: v.currentTime || 0,
      keys: this.keys,
      seeking: !!v.seeking,
      started: this.started,
      hidden: this.hidden,
      fps,
    });
    if (plan.action === 'seek') {
      if (now - this.seekAt >= SEEK_GAP_MS && Math.abs((v.currentTime || 0) - plan.time) > 1 / fps) {
        this.seekAt = now;
        const lag = range.end - (v.currentTime || 0);
        try { v.currentTime = plan.time; } catch { /* 還不能跳 */ }
        this.cb.onEvent?.('mse chase seek lag=' + Math.round(lag * 1000));
      }
    } else if (plan.action === 'key') {
      this.#askKey(now);
    } else if (plan.action === 'rate') {
      try { if (v.playbackRate !== 1.1) v.playbackRate = 1.1; } catch { /* 不給改 */ }
    } else {
      try { if (v.playbackRate && v.playbackRate !== 1) v.playbackRate = 1; } catch { /* 同上 */ }
    }
    if (v.paused && this.started && !this.hidden) this.#play();
    // 穩定很久就把見底時加的留量慢慢降回去
    if (this.keepFrames > MSE_KEEP_MIN_FRAMES && this.keepRaisedAt && now - this.keepRaisedAt > 60000) {
      this.keepFrames = nextKeepFrames(this.keepFrames, 'stable');
      this.keepRaisedAt = now;
    }
  }

  #shownSig() {
    try {
      const q = this.video?.getVideoPlaybackQuality?.();
      if (q && Number.isFinite(q.totalVideoFrames)) return q.totalVideoFrames - (q.droppedVideoFrames || 0);
    } catch { /* 沒有就看播放位置 */ }
    return this.video?.currentTime || 0;
  }

  /** 有影格在進來、畫面卻不動：先要關鍵幀，還是沒有就失敗退回畫布 */
  #checkStall(now) {
    if (this.hidden) return;
    const sig = this.#shownSig();
    if (sig !== this.lastSig) {
      this.lastSig = sig;
      this.progressAt = now;
      this.recvAtProgress = this.recv;
      this.stallKeys = 0;
      return;
    }
    if (now - this.progressAt < STALL_MS || this.recv <= this.recvAtProgress) return;
    if (this.stallKeys < 2) {
      this.stallKeys++;
      this.progressAt = now;
      this.recvAtProgress = this.recv;
      this.cb.onEvent?.('mse stall key #' + this.stallKeys);
      this.#askKey(now);
      return;
    }
    this.#fail('stall');
  }

  /** 分頁切到背景／回來：背景不餵影格，回來立刻要關鍵幀並追到直播邊 */
  setHidden(on) {
    if (on === this.hidden || this.closed) return;
    this.hidden = on;
    if (on) {
      this.queue = [];
      this.queuedFrames = 0;
      this.waitKey = true;
      try { this.video?.pause?.(); } catch { /* 已經停了 */ }
      return;
    }
    const now = this.nowFn();
    this.lastSig = this.#shownSig();
    this.progressAt = now;
    this.recvAtProgress = this.recv;
    this.stallKeys = 0;
    this.#askKey(now);
    this.#play();
    this.chase(now);
  }

  #fail(why) {
    if (this.closed || this.failed) return;
    this.failed = true;
    this.cb.onEvent?.('mse fail ' + why);
    this.cb.onFail?.(why);
  }

  /** 釋放一切；重複呼叫沒事 */
  close() {
    if (this.closed) return;
    this.closed = true;
    if (this.timer) {
      try { this.env.clearInterval?.(this.timer); } catch { /* 已經停了 */ }
      this.timer = 0;
    }
    if (this.video?.removeEventListener) {
      try { this.video.removeEventListener('error', this.onVideoError); } catch { /* 同上 */ }
      try { this.video.removeEventListener('waiting', this.onWaiting); } catch { /* 同上 */ }
    }
    this.queue = [];
    this.queuedFrames = 0;
    this.#teardownSourceOnly();
    const v = this.video;
    if (v) {
      try { v.pause?.(); } catch { /* 已經停了 */ }
      try {
        if (typeof v.removeAttribute === 'function') v.removeAttribute('src');
        else if ('src' in v) v.src = '';
      } catch { /* 同上 */ }
      try { v.load?.(); } catch { /* 舊瀏覽器 */ }
    }
  }
}
