// 只走 WebSocket 的 MediaSource 直接播：fMP4 封裝、時間軸、參數集改變、緩衝修剪、追趕與每一種退回。
// 瀏覽器全部用假的，不開網路、不播聲音。
import assert from 'node:assert/strict';
import fs from 'node:fs';

const B = '../../../src_assets/common/assets/browser';
const mse = await import(`${B}/mse.js`);
const { mseCodecs } = await import(`${B}/codecs.js`);
const { VideoPipe } = await import(`${B}/video.js`);
const {
  MsePlayer, MSE_KEEP_MIN_FRAMES, chasePlan, directKindFor, frameDurationUs, fragment, hevcCodecString,
  initSegment, mseCanPlay, mseMimeTypes, nextKeepFrames, paramsEqual, parseHevcSps, scanNals, splitFrame, trimPlan,
} = mse;

let done = 0;
const test = async (name, f) => { await f(); done++; console.log('ok   ' + name); };
const tick = async () => { for (let i = 0; i < 5; i++) await Promise.resolve(); };

// ── 小工具 ──
const u32be = (b, at) => ((b[at] << 24) | (b[at + 1] << 16) | (b[at + 2] << 8) | b[at + 3]) >>> 0;
const u16be = (b, at) => ((b[at] << 8) | b[at + 1]) >>> 0;
const text = (b) => String.fromCharCode(...b);
function walk(buf, start = 0, end = buf.length) {
  const out = [];
  for (let i = start; i + 8 <= end;) {
    const size = u32be(buf, i);
    assert.ok(size >= 8 && i + size <= end, `box size ${size} at ${i}`);
    out.push({ type: text(buf.subarray(i + 4, i + 8)), size, start: i, body: i + 8, end: i + size });
    i += size;
  }
  return out;
}
const CONTAINERS = new Set(['moov', 'trak', 'mdia', 'minf', 'stbl', 'mvex', 'traf', 'moof', 'dinf']);
function findBox(buf, type, start = 0, end = buf.length) {
  for (const b of walk(buf, start, end)) {
    if (b.type === type) return b;
    if (CONTAINERS.has(b.type)) {
      const hit = findBox(buf, type, b.body, b.end);
      if (hit) return hit;
    } else if (b.type === 'stsd') { // 前 8 位元組是 version／flags 與 entry 數，之後才是 sample entry
      const hit = findBox(buf, type, b.body + 8, b.end);
      if (hit) return hit;
    } else if ((b.type === 'avc1' || b.type === 'hvc1') && (type === 'avcC' || type === 'hvcC')) {
      // sample entry 前面有固定欄位，設定 box 就在後面：直接找 tag
      const needle = [...type].map((c) => c.charCodeAt(0));
      for (let i = b.body; i + 4 <= b.end; i++) {
        if (needle.every((v, j) => buf[i + j] === v)) return { type, start: i - 4, body: i + 4, end: i - 4 + u32be(buf, i - 4) };
      }
    }
  }
  return null;
}
const annex = (...nals) => Uint8Array.from(nals.flatMap((n) => [0, 0, 0, 1, ...n]));

// H.264 假影格
const SPS_A = [0x67, 0x64, 0x00, 0x1f, 0xac, 0xd9, 0x40, 0x78];
const SPS_B = [0x67, 0x4d, 0x40, 0x1e, 0xac, 0xd9, 0x40, 0x78];
const PPS = [0x68, 0xce, 0x3c, 0x80];
const IDR = [0x65, 0x88, 0x84, 0x21];
const NONIDR = [0x41, 0x9a, 0x22];
const h264Key = (sps = SPS_A) => annex([0x09, 0x10], sps, PPS, [0x0c, 0xff], IDR);
const h264Frame = () => annex(NONIDR);

// HEVC SPS 用位元寫入器照規格組（PTL 在第 3..14 位元組）
class BitWriter {
  constructor() { this.bits = []; }
  u(v, n) { for (let i = n - 1; i >= 0; i--) this.bits.push((v >> i) & 1); }
  ue(v) {
    const code = v + 1;
    const zeros = Math.floor(Math.log2(code));
    for (let i = 0; i < zeros; i++) this.u(0, 1);
    this.u(code, zeros + 1);
  }
  bytes() {
    while (this.bits.length % 8) this.bits.push(0);
    const out = new Uint8Array(this.bits.length / 8);
    this.bits.forEach((b, i) => { if (b) out[i >> 3] |= 1 << (7 - (i & 7)); });
    return out;
  }
}
function hevcSps({ maxSubMinus1 = 1, chroma = 1, w = 1920, h = 1080 } = {}) {
  const r = new BitWriter();
  r.u(0, 4); r.u(maxSubMinus1, 3); r.u(1, 1); // vps id、max sub layers、nesting
  r.u(0, 2); r.u(0, 1); r.u(1, 5); // profile_space、tier、profile=1
  r.u(0x60000000, 32); // compat flags
  for (const b of [0xb0, 0, 0, 0, 0, 0]) r.u(b, 8); // constraint indicator
  r.u(156, 8); // level 5.1
  for (let i = 0; i < maxSubMinus1; i++) r.u(1, 2); // 每層交錯：沒有 profile、有 level
  if (maxSubMinus1 > 0) for (let i = maxSubMinus1; i < 8; i++) r.u(0, 2); // reserved，只有一層時沒有
  for (let i = 0; i < maxSubMinus1; i++) r.u(93, 8); // sub_layer_level_idc
  r.ue(0); // sps id
  r.ue(chroma);
  if (chroma === 3) r.u(0, 1);
  r.ue(w); r.ue(h);
  r.u(0, 1); // conformance window
  r.ue(0); r.ue(0); // 位深 - 8
  return Uint8Array.from([0x42, 0x01, ...r.bytes()]);
}
const VPS = [0x40, 0x01, 0x0c, 0x01];
const HEVC_PPS = [0x44, 0x01, 0xc0];
const hevcKey = (sps = hevcSps()) => annex([0x46, 0x01, 0xf0], VPS, sps, HEVC_PPS, [0x26, 0x01, 0xaa]);
const hevcFrame = () => annex([0x02, 0x01, 0xbb]);

// ── 純函式：拆 NAL 與參數集 ──
await test('Annex-B 拆解：3／4 位元組起始碼、尾巴的 0', () => {
  const data = Uint8Array.from([0, 0, 1, ...NONIDR, 0, 0, 0, 1, ...IDR, 0, 0]);
  const nals = scanNals(data, 'h264');
  assert.deepEqual(nals.map((n) => n.type), [1, 5]);
  assert.deepEqual([...nals[1].data], IDR);
  const h = scanNals(hevcKey(), 'hevc');
  assert.deepEqual(h.map((n) => n.type), [35, 32, 33, 34, 19]);
});

await test('splitFrame：參數集拿出來，資料變 AVCC 包法，AUD／填充丟掉', () => {
  const s = splitFrame(h264Key(), 'h264');
  assert.deepEqual([...s.sps], SPS_A);
  assert.deepEqual([...s.pps], PPS);
  assert.equal(u32be(s.data, 0), IDR.length);
  assert.deepEqual([...s.data.subarray(4)], IDR);
  const he = splitFrame(hevcKey(), 'hevc');
  assert.deepEqual([...he.vps], VPS);
  assert.deepEqual([...he.sps], [...hevcSps()]);
  assert.equal(u32be(he.data, 0), 3);
  assert.deepEqual([...he.data.subarray(4)], [0x26, 0x01, 0xaa]);
  assert.equal(paramsEqual(s, splitFrame(h264Key(SPS_B), 'h264')), false);
  assert.equal(paramsEqual(s, splitFrame(h264Key(), 'h264')), true);
});

// ── 純函式：init segment 與 fragment 的 box ──
await test('H.264 init segment：ftyp／moov 與 avcC 內容對得上參數集', () => {
  const p = splitFrame(h264Key(), 'h264');
  const init = initSegment({ kind: 'h264', w: 1920, h: 1080, params: p });
  assert.deepEqual(walk(init).map((b) => b.type), ['ftyp', 'moov']);
  const avcC = findBox(init, 'avcC');
  assert.deepEqual([...init.subarray(avcC.body, avcC.body + 6)], [1, 0x64, 0x00, 0x1f, 0xff, 0xe1]);
  assert.equal(u16be(init, avcC.body + 6), SPS_A.length);
  assert.deepEqual([...init.subarray(avcC.body + 8, avcC.body + 8 + SPS_A.length)], SPS_A);
  const avc1 = findBox(init, 'avc1');
  assert.equal(u16be(init, avc1.body + 24), 1920);
  assert.equal(u16be(init, avc1.body + 26), 1080);
});

await test('HEVC SPS 解析與 codec 字串、hvcC 欄位', () => {
  const sps = hevcSps();
  const parsed = parseHevcSps(sps);
  assert.deepEqual([parsed.w, parsed.h, parsed.chroma, parsed.lumaDepth, parsed.maxSubLayers], [1920, 1080, 1, 8, 2]);
  assert.equal(hevcCodecString(sps), 'hev1.1.6.L156.B0');
  assert.equal(mseMimeTypes('hevc', { sps })[0], 'video/mp4; codecs="hvc1.1.6.L156.B0"');
  const init = initSegment({ kind: 'hevc', w: 1920, h: 1080, params: splitFrame(hevcKey(), 'hevc') });
  const hvcC = findBox(init, 'hvcC');
  const at = hvcC.body;
  assert.equal(init[at], 1);
  assert.equal(init[at + 1], 0x01); // profile_space=0 tier=0 profile=1
  assert.equal(init[at + 12], 156); // level
  assert.deepEqual([...init.subarray(at + 13, at + 15)], [0xf0, 0x00]);
  assert.equal(init[at + 15], 0xfc); // parallelismType；漏掉的話瀏覽器整段不收
  assert.equal(init[at + 16], 0xfd); // chroma 4:2:0
  assert.equal(init[at + 17], 0xf8);
  assert.equal(init[at + 18], 0xf8);
  assert.deepEqual([...init.subarray(at + 19, at + 21)], [0, 0]); // avgFrameRate
  assert.equal(init[at + 21], (2 << 3) | 4 | 3); // numTemporalLayers、temporalIdNested、lengthSizeMinusOne
  assert.equal(init[at + 22], 3); // VPS／SPS／PPS 三組
  let p = at + 23;
  for (const want of [32, 33, 34]) {
    assert.equal(init[p] & 0x3f, want);
    assert.equal(u16be(init, p + 1), 1);
    p += 5 + u16be(init, p + 3); // 型別＋數量＋長度前綴
  }
  assert.equal(findBox(init, 'hvc1').type, 'hvc1');
  assert.equal(p, hvcC.end, 'hvcC 剛好用完，沒有多或少');
});

// 自己組的 SPS 會跟解析器錯在同一個地方：這一份是 NVENC 真的編出來的（1920x1080，一層）
await test('HEVC SPS：真的編碼器輸出', () => {
  const sps = Uint8Array.from('42010101600000030090000003000003007ba003c0801107cb96674a421191bf50c04040000003004000000f1801779440002dc6c0000f424040'.match(/../g).map((x) => parseInt(x, 16)));
  const p = parseHevcSps(sps);
  assert.deepEqual([p.w, p.h, p.chroma, p.lumaDepth, p.chromaDepth, p.maxSubLayers], [1920, 1088, 1, 8, 8, 1]);
  assert.equal(hevcCodecString(sps), 'hev1.1.6.L123.90');
});

await test('fragment：moof 裡的序號、64 位元時間、時長、關鍵旗標與 mdat 內容', () => {
  const data = Uint8Array.from([4, 0x65, 1, 2, 3]);
  const f = fragment({ seq: 7, timeUs: 5000000005, durUs: 16667, key: true, data });
  assert.deepEqual(walk(f).map((b) => b.type), ['moof', 'mdat']);
  assert.equal(u32be(f, findBox(f, 'mfhd').body + 4), 7);
  const tfdt = findBox(f, 'tfdt');
  assert.equal(u32be(f, tfdt.body + 4), 5000000005 / 4294967296 | 0);
  assert.equal(u32be(f, tfdt.body + 8), 5000000005 >>> 0);
  const trun = findBox(f, 'trun');
  assert.equal(u32be(f, trun.body + 4), 1);
  assert.equal(u32be(f, trun.body + 8), 108);
  assert.equal(u32be(f, trun.body + 12), 16667);
  assert.equal(u32be(f, trun.body + 16), data.length);
  assert.equal(u32be(f, trun.body + 20), 0x02000000);
  const f2 = fragment({ seq: 8, timeUs: 0, durUs: 1, key: false, data });
  assert.equal(u32be(f2, findBox(f2, 'trun').body + 20), 0x01010000);
  assert.deepEqual([...f.subarray(findBox(f, 'mdat').body)], [...data]);
});

// ── 純函式：時間軸、修剪、追趕 ──
await test('frameDurationUs：名目、間隔、繞回、重連倒退、稀疏補償', () => {
  assert.equal(frameDurationUs({ fps: 60 }), 16667);
  assert.equal(frameDurationUs({ ptsUs: 20000, lastPtsUs: 10000, fps: 60 }), 10000);
  assert.equal(frameDurationUs({ ptsUs: 5000, lastPtsUs: 0xfffff000 >>> 0, fps: 60 }), 9096); // 繞回後的小間隔
  assert.equal(frameDurationUs({ ptsUs: 100, lastPtsUs: 999999, fps: 60 }), 100000); // 倒退：夾到上限，不出現負數
  assert.equal(frameDurationUs({ ptsUs: 100, lastPtsUs: 100, fps: 60 }), 16667);
  assert.equal(frameDurationUs({ ptsUs: 100, lastPtsUs: 0, fps: 60, arriveGapMs: 2000 }), 250000);
});

await test('trimPlan：只剪超過上限、只在關鍵幀、只剪播過的', () => {
  const keys = [0, 2, 4, 6, 8, 10];
  assert.equal(trimPlan({ start: 0, end: 5, currentTime: 5, keys }), null);
  assert.deepEqual(trimPlan({ start: 0, end: 12, currentTime: 11, keys }), { from: 0, to: 7.999, key: 8 });
  assert.equal(trimPlan({ start: 0, end: 12, currentTime: 1, keys }), null); // 還沒播到可剪的地方
  assert.equal(trimPlan({ start: 0, end: 12, currentTime: 11, keys: [11, 12] }), null); // 關鍵幀都還在可剪範圍外
});

await test('chasePlan 與 nextKeepFrames：落後小追、沒關鍵幀要一張、見底加留量', () => {
  const keys = [0, 0.5, 1.0, 1.9];
  assert.equal(chasePlan({ lagSec: 0.05, keepSec: 0.05, start: 0, end: 2, currentTime: 1.95, keys }).action, 'none');
  assert.equal(chasePlan({ lagSec: 0.082, keepSec: 0.05, start: 0, end: 2, currentTime: 1.918, keys: [0, 0.5, 1.0] }).action, 'rate');
  // 平常多墊的幾張只用倍速收：不可以要關鍵幀
  for (const lagSec of [0.1, 0.2, 0.4, 0.54]) assert.equal(chasePlan({ lagSec, keepSec: 0.05, start: 0, end: 2, currentTime: 2 - lagSec, keys: [0] }).action, 'rate');
  assert.equal(chasePlan({ lagSec: 0.6, keepSec: 0.05, start: 0, end: 2, currentTime: 1.4, keys: [0] }).action, 'key');
  const seek = chasePlan({ lagSec: 2, keepSec: 0.05, start: 0, end: 2, currentTime: 0, keys });
  assert.deepEqual(seek, { action: 'seek', time: 1.9 });
  assert.equal(chasePlan({ lagSec: 2, keepSec: 0.05, start: 0, end: 2, currentTime: 1.95, keys: [0] }).action, 'key');
  assert.equal(chasePlan({ lagSec: 2, keepSec: 0.05, start: 0, end: 2, currentTime: 0, keys, hidden: true }).action, 'none');
  assert.equal(chasePlan({ lagSec: 2, keepSec: 0.05, start: 0, end: 2, currentTime: 0, keys, seeking: true }).action, 'none');
  assert.equal(nextKeepFrames(MSE_KEEP_MIN_FRAMES, 'dry'), MSE_KEEP_MIN_FRAMES + 2);
  assert.equal(nextKeepFrames(15, 'dry'), 15);
  assert.equal(nextKeepFrames(5, 'stable'), 4);
});

// ── 假瀏覽器 ──
class FakeSB {
  constructor(ms) {
    this.ms = ms; this.type = ''; this.updating = false; this.mode = 'segments';
    this.appended = []; this.removed = []; this.abortCalls = 0; this.listeners = new Map();
    this.throwError = null; // 有值時每次 append 都丟它
  }
  addEventListener(n, f) { this.listeners.set(n, [...(this.listeners.get(n) || []), f]); }
  removeEventListener(n, f) { this.listeners.set(n, (this.listeners.get(n) || []).filter((x) => x !== f)); }
  emit(n) { for (const f of this.listeners.get(n) || []) f(); }
  appendBuffer(d) {
    if (this.throwError) throw this.throwError;
    this.appended.push(Uint8Array.from(d));
    this.emit('updateend');
  }
  remove(from, to) { this.removed.push([from, to]); this.emit('updateend'); }
  abort() { this.abortCalls++; }
}
class FakeMS {
  static instances = [];
  static supported = () => true;
  static failAdd = false;
  static autoOpen = true;
  static reset() { FakeMS.instances = []; FakeMS.supported = () => true; FakeMS.failAdd = false; FakeMS.autoOpen = true; }
  static isTypeSupported(t) { try { return !!FakeMS.supported(t); } catch { return false; } }
  constructor() { this.readyState = 'closed'; this.sbs = []; this.listeners = new Map(); FakeMS.instances.push(this); }
  addEventListener(n, f) { this.listeners.set(n, [...(this.listeners.get(n) || []), f]); }
  removeEventListener(n, f) { this.listeners.set(n, (this.listeners.get(n) || []).filter((x) => x !== f)); }
  emit(n) { for (const f of this.listeners.get(n) || []) f(); }
  addSourceBuffer(type) {
    if (FakeMS.failAdd) { const e = new Error('no'); e.name = 'NotSupportedError'; throw e; }
    const sb = new FakeSB(this); sb.type = type; this.sbs.push(sb); return sb;
  }
  open() { this.readyState = 'open'; this.emit('sourceopen'); }
}
class FakeURLObj {
  static urls = new Map();
  static next = 0;
  static createObjectURL(ms) {
    const u = 'blob:fake' + (++FakeURLObj.next);
    FakeURLObj.urls.set(u, ms);
    if (FakeMS.autoOpen) ms.open();
    return u;
  }
  static revokeObjectURL(u) { FakeURLObj.urls.delete(u); }
}
class FakeVideo {
  constructor() {
    this.listeners = new Map();
    this.hidden = true; this.videoWidth = 0; this.videoHeight = 0; this.readyState = 0; this.paused = true;
    this.currentTime = 0; this.seeking = false; this.playbackRate = 1; this.src = ''; this.srcObject = null;
    this.frames = 0; this.dropped = 0; this.ranges = [];
    const self = this;
    this.buffered = {
      get length() { return self.ranges.length; },
      start: (i) => self.ranges[i][0],
      end: (i) => self.ranges[i][1],
    };
  }
  addEventListener(n, f) { this.listeners.set(n, [...(this.listeners.get(n) || []), f]); }
  removeEventListener(n, f) { this.listeners.set(n, (this.listeners.get(n) || []).filter((x) => x !== f)); }
  fire(n) { for (const f of this.listeners.get(n) || []) f(); }
  play() { this.paused = false; return Promise.resolve(); }
  pause() { this.paused = true; }
  load() {}
  removeAttribute(n) { if (n === 'src') this.src = ''; }
  getVideoPlaybackQuality() { return { totalVideoFrames: this.frames, droppedVideoFrames: this.dropped }; }
}
function makePlayer({ env, now0 = 100000 } = {}) {
  FakeMS.reset();
  FakeURLObj.urls = new Map();
  const video = new FakeVideo();
  const fails = [];
  const events = [];
  const sizes = [];
  let keyAsks = 0;
  let firsts = 0;
  let now = now0;
  const player = new MsePlayer(video, {
    onFail: (w) => fails.push(w),
    onEvent: (e) => events.push(e),
    onSize: (w, h) => sizes.push([w, h]),
    onFirst: () => firsts++,
    requestKey: () => keyAsks++,
  }, { env: env || { MediaSource: FakeMS, URL: FakeURLObj }, now: () => now, timer: false });
  return {
    player, video, fails, events, sizes,
    get keys() { return keyAsks; },
    get firsts() { return firsts; },
    now: () => now,
    setNow: (v) => { now = v; },
    advance: (ms) => { now += ms; },
  };
}
const feedH = (p, dt = 16, o = {}) => p.player.packet({
  data: o.data || (o.key === false ? h264Frame() : h264Key(o.sps)), key: o.key !== false,
  ptsUs: o.ptsUs ?? 0, frameNo: o.frameNo, codec: 'avc1.64001f', w: o.w || 1920, h: o.h || 1080, fps: 60,
});
const fragTimes = (sb) => {
  const all = sb.appended.reduce((a, d) => mseBytesConcat(a, d), new Uint8Array(0));
  const out = [];
  for (const b of walk(all)) {
    if (b.type !== 'moof') continue;
    const t = findBox(all, 'tfdt', b.body, b.end);
    out.push(u32be(all, t.body + 4) * 4294967296 + u32be(all, t.body + 8));
  }
  return out;
};
function mseBytesConcat(a, b) { const o = new Uint8Array(a.length + b.length); o.set(a); o.set(b, a.length); return o; }
async function openKey(m) {
  feedH(m, 16, { key: true, frameNo: 1, ptsUs: 1000000 });
  await tick();
  const ms = FakeMS.instances.at(-1);
  return { ms, sb: ms.sbs[0] };
}

// ── 播放器正常路 ──
await test('播放器：關鍵幀建 MediaSource，非關鍵幀接續 append，時間戳不倒退（含繞回與重連）', async () => {
  const m = makePlayer();
  const { sb } = await openKey(m);
  assert.equal(m.fails.length, 0);
  assert.equal(m.player.appended, 1);
  let pts = 1000000;
  for (let i = 2; i <= 6; i++) {
    m.advance(16);
    pts = (pts + 16667) >>> 0;
    assert.equal(feedH(m, 16, { key: false, frameNo: i, ptsUs: pts }), true);
  }
  // 繞回邊界：前一張 pts 在 2^32 附近，下一張回到小數字
  m.advance(16);
  assert.equal(feedH(m, 16, { key: false, frameNo: 7, ptsUs: (0xffff0000 + 16667) >>> 0 }), true);
  m.advance(16);
  assert.equal(feedH(m, 16, { key: false, frameNo: 8, ptsUs: 1000 }), true);
  // 重連後 pts 從頭來：當這一張耗時夾到上限，時間軸還是往前
  m.advance(2000);
  assert.equal(feedH(m, 16, { key: false, frameNo: 9, ptsUs: 42 }), true);
  const times = fragTimes(sb);
  assert.equal(times.length, 9);
  for (let i = 1; i < times.length; i++) assert.ok(times[i] > times[i - 1], `${times[i]}>${times[i - 1]}`);
  m.player.close();
});

await test('播放器：HEVC 關鍵幀也能播（hvc1 型別）', async () => {
  const m = makePlayer();
  const ok = m.player.packet({ data: hevcKey(), key: true, ptsUs: 0, frameNo: 1, codec: 'hev1.1.6.L156.B0', w: 1920, h: 1080, fps: 60 });
  await tick();
  assert.equal(ok, true);
  assert.equal(m.fails.length, 0);
  assert.match(FakeMS.instances[0].sbs[0].type, /hvc1\.1\.6\.L156\.B0/);
  m.player.packet({ data: hevcFrame(), key: false, ptsUs: 16667, frameNo: 2, codec: 'hev1.1.6.L156.B0', w: 1920, h: 1080, fps: 60 });
  assert.equal(m.player.appended, 2);
  m.player.close();
});

// ── 參數集與解析度改變 ──
await test('參數集改變：重新建 MediaSource，舊的釋放', async () => {
  const m = makePlayer();
  const { sb: sb1 } = await openKey(m);
  m.advance(16);
  feedH(m, 16, { key: false, frameNo: 2, ptsUs: 1016667 });
  m.advance(16);
  feedH(m, 16, { key: true, sps: SPS_B, frameNo: 3, ptsUs: 1033334 });
  await tick();
  assert.equal(FakeMS.instances.length, 2);
  assert.equal(m.fails.length, 0);
  assert.ok(sb1.abortCalls > 0, '舊 SourceBuffer 有 abort');
  const sb2 = FakeMS.instances[1].sbs[0];
  assert.ok(sb2.appended[0].some((v, i) => i >= 0 && v === SPS_B[4]), '新 init segment 帶新 SPS');
  assert.equal(fragTimes(sb2)[0], 0); // 新的時間軸從 0 開始
  m.advance(16);
  assert.equal(m.player.packet({ data: annex(SPS_B, IDR), key: true, ptsUs: 1050000, frameNo: 4, codec: 'avc1.64001f', w: 1920, h: 1080, fps: 60 }), true);
  assert.equal(FakeMS.instances.length, 2); // 少帶 PPS 的關鍵幀沿用上一組，不重開
  m.player.close();
});

await test('解析度中途改變：等下一張關鍵幀重開，非關鍵幀先丟掉', async () => {
  const m = makePlayer();
  await openKey(m);
  m.advance(16);
  assert.equal(feedH(m, 16, { key: false, frameNo: 2, ptsUs: 1016667, w: 1280, h: 720 }), false);
  assert.equal(FakeMS.instances.length, 1);
  m.advance(16);
  assert.equal(feedH(m, 16, { key: true, frameNo: 3, ptsUs: 1033334, w: 1280, h: 720 }), true);
  await tick();
  assert.equal(FakeMS.instances.length, 2);
  assert.deepEqual(m.sizes.at(-1), [1280, 720]);
  m.player.close();
});

await test('掉幀後等關鍵幀、參數集不齊的關鍵幀不建 MediaSource', async () => {
  const fresh = makePlayer();
  assert.equal(fresh.player.packet({ data: annex(IDR), key: true, ptsUs: 0, frameNo: 1, codec: 'avc1.64001f', w: 1920, h: 1080, fps: 60 }), false);
  assert.equal(FakeMS.instances.length, 0);
  fresh.player.close();
  const m = makePlayer();
  await openKey(m);
  const before = m.player.appended;
  m.advance(16);
  assert.equal(feedH(m, 16, { key: false, frameNo: 5, ptsUs: 1100000 }), false); // 跳了 3 號
  assert.ok(m.keys >= 1, '有要關鍵幀');
  assert.equal(m.player.appended, before);
  m.advance(16);
  assert.equal(m.player.packet({ data: annex(IDR), key: true, ptsUs: 1200000, frameNo: 6, codec: 'avc1.64001f', w: 1920, h: 1080, fps: 60 }), true); // 已有上一組參數集時，沒帶參數集的關鍵幀照樣能接
  assert.equal(FakeMS.instances.length, 1);
  assert.equal(m.fails.length, 0);
  m.advance(16);
  assert.equal(feedH(m, 16, { key: true, frameNo: 7, ptsUs: 1300000 }), true);
  m.player.close();
});

// ── 緩衝修剪與追趕（播放器層） ──
await test('播放器修剪：剪到關鍵幀，key 表跟著剪', async () => {
  const m = makePlayer();
  await openKey(m);
  const sb = FakeMS.instances[0].sbs[0];
  m.player.keys = [0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11];
  m.video.ranges = [[0, 12]];
  m.video.currentTime = 11;
  assert.equal(m.player.trim(), true);
  assert.deepEqual(sb.removed, [[0, 7.999]]);
  assert.equal(m.player.keys[0], 8);
  m.player.close();
});

await test('播放器追趕：落後很多跳到直播邊的關鍵幀，小落後不跳', async () => {
  const m = makePlayer();
  await openKey(m);
  m.video.videoWidth = 1920; m.video.videoHeight = 1080; m.video.readyState = 2;
  m.player.keys = [0, 0.5, 1.0, 1.9];
  m.video.ranges = [[0, 2]];
  m.video.currentTime = 0;
  m.player.chase(m.now());
  assert.equal(m.video.currentTime, 1.9);
  m.video.currentTime = 0;
  m.player.chase(m.now() + 10); // 一秒內不連續跳
  assert.equal(m.video.currentTime, 0);
  m.player.close();
});

await test('背景再回來：背景不餵影格，回來要關鍵幀並追趕', async () => {
  const m = makePlayer();
  await openKey(m);
  m.video.videoWidth = 1920; m.video.videoHeight = 1080; m.video.readyState = 2;
  m.player.setHidden(true);
  const recv = m.player.recv;
  assert.equal(feedH(m, 16, { key: true, frameNo: 9, ptsUs: 2000000 }), false);
  assert.equal(m.player.recv, recv);
  const before = m.keys;
  m.video.ranges = [[0, 3]];
  m.video.currentTime = 0;
  m.player.keys = [0, 2.9];
  m.advance(1000);
  m.player.setHidden(false);
  assert.ok(m.keys > before, '回來有要關鍵幀');
  assert.equal(m.video.currentTime, 2.9);
  m.player.close();
});

// ── 每一種退回 ──
await test('退回：沒有 MediaSource、型別不支援、AV1', async () => {
  const noMs = makePlayer({ env: { URL: FakeURLObj } });
  assert.equal(feedH(noMs, 16, { key: true, frameNo: 1, ptsUs: 0 }), false);
  assert.deepEqual(noMs.fails, ['unsupported']);
  noMs.player.close();

  const bad = makePlayer();
  FakeMS.supported = () => false;
  assert.equal(feedH(bad, 16, { key: true, frameNo: 1, ptsUs: 0 }), false);
  assert.deepEqual(bad.fails, ['type']);
  assert.equal(FakeMS.instances.length, 0, '型別不支援就不建 MediaSource');
  bad.player.close();

  const av1 = makePlayer();
  assert.equal(av1.player.packet({ data: annex([0x12, 0x00]), key: true, ptsUs: 0, frameNo: 1, codec: 'av01.0.13M.08', w: 1920, h: 1080, fps: 60 }), false);
  assert.deepEqual(av1.fails, ['unsupported codec']);
  av1.player.close();

  assert.equal(mseCanPlay('av1', { MediaSource: FakeMS }), false);
  assert.equal(mseCanPlay('h264', {}), false);
  assert.deepEqual(mseCodecs(['av1', 'hevc', 'h264'], { MediaSource: FakeMS }), ['hevc', 'h264']);
});

await test('退回：addSourceBuffer 全失敗、append 一般錯誤（只回報一次）', async () => {
  const a = makePlayer();
  FakeMS.failAdd = true;
  feedH(a, 16, { key: true, frameNo: 1, ptsUs: 0 });
  assert.equal(a.fails.length, 1);
  assert.match(a.fails[0], /^buffer /);
  a.player.close();

  const b = makePlayer();
  const { sb } = await openKey(b);
  const err = new Error('x'); err.name = 'EncodingError';
  sb.throwError = err;
  b.advance(16);
  feedH(b, 16, { key: false, frameNo: 2, ptsUs: 1016667 });
  assert.deepEqual(b.fails, ['append EncodingError']);
  b.advance(16);
  assert.equal(feedH(b, 16, { key: false, frameNo: 3, ptsUs: 1033334 }), false);
  assert.equal(b.fails.length, 1);
  b.player.close();
});

await test('QuotaExceededError：先剪舊緩衝重試一次，再失敗才退回', async () => {
  const m = makePlayer();
  const { sb } = await openKey(m);
  m.advance(16);
  feedH(m, 16, { key: true, frameNo: 2, ptsUs: 1016667 });
  m.video.ranges = [[0, 1]];
  m.video.currentTime = 0.02;
  const q = new Error('full'); q.name = 'QuotaExceededError';
  sb.throwError = q;
  m.advance(16);
  feedH(m, 16, { key: false, frameNo: 3, ptsUs: 1033334 });
  assert.equal(m.fails.length, 1);
  assert.match(m.fails[0], /QuotaExceededError/);
  assert.ok(sb.removed.length >= 1, '有先剪舊緩衝');
  m.player.close();

  // 只爆一次：剪完要能接回去
  const n = makePlayer();
  const opened = await openKey(n);
  n.advance(16);
  feedH(n, 16, { key: true, frameNo: 2, ptsUs: 1016667 });
  n.video.ranges = [[0, 1]];
  n.video.currentTime = 0.02;
  const sb2 = opened.sb;
  const origAppend = sb2.appendBuffer.bind(sb2);
  let once = true;
  sb2.appendBuffer = (d) => { if (once) { once = false; const e = new Error('full'); e.name = 'QuotaExceededError'; throw e; } return origAppend(d); };
  const appendedBefore = n.player.appended;
  n.advance(16);
  feedH(n, 16, { key: false, frameNo: 3, ptsUs: 1033334 });
  assert.equal(n.fails.length, 0);
  assert.ok(n.player.appended > appendedBefore, '剪完有接回去');
  n.player.close();
});

await test('退回：佇列爆掉、video error、停滯', async () => {
  const q = makePlayer();
  FakeMS.autoOpen = false; // sourceopen 不來，片段就一直排著
  feedH(q, 16, { key: true, frameNo: 1, ptsUs: 0 });
  for (let i = 2; i < 250 && !q.fails.length; i++) feedH(q, 16, { key: false, frameNo: i, ptsUs: i * 16667 });
  assert.deepEqual(q.fails, ['queue']);
  q.player.close();

  const e = makePlayer();
  await openKey(e);
  e.video.fire('error');
  e.video.fire('error');
  assert.deepEqual(e.fails, ['video error']);
  e.player.close();

  const s = makePlayer();
  await openKey(s);
  s.video.videoWidth = 1920; s.video.videoHeight = 1080; s.video.readyState = 2;
  s.video.frames = 10;
  s.video.ranges = [[0, 0.04]];
  s.player.chase(s.now()); // started
  let no = 1;
  for (let round = 0; round < 4 && !s.fails.length; round++) {
    s.advance(6000);
    feedH(s, 16, { key: false, frameNo: ++no + 10, ptsUs: 1000000 + no * 16667 });
    s.player.chase(s.now());
  }
  assert.deepEqual(s.fails, ['stall']);
  s.player.close();
});

await test('waiting 加留量、close 釋放資源且可重複呼叫', async () => {
  const m = makePlayer();
  const { sb } = await openKey(m);
  const url = m.video.src;
  m.video.fire('waiting');
  assert.equal(m.player.keepFrames, MSE_KEEP_MIN_FRAMES + 2);
  m.player.close();
  m.player.close();
  assert.ok(sb.abortCalls > 0);
  assert.equal(FakeURLObj.urls.has(url), false);
  assert.equal(m.video.src, '');
  assert.equal(m.fails.length, 0);
});

// ── VideoPipe 接出點（非 worker 的直接實例，與 worker 共用同一條 packet()） ──
await test('VideoPipe.tapEncoded：編碼影格在解碼之前接出去，沒關鍵幀時先擋下', async () => {
  const seen = [];
  let keyAsks = 0;
  const v = new VideoPipe(new Proxy({}, { get: (_t, k) => (k === 'onEncoded'
    ? (f, buf, config) => seen.push({ ...f, data: Uint8Array.from(f.data), bufLen: buf.length, config })
    : k === 'requestKey' ? () => keyAsks++ : () => {}) }));
  v.enterDirect();
  v.tapEncoded = true;
  v.configure({ via: 'ws', fps: 60, codec: 'avc1.640034', w: 1920, h: 1080 });
  const packet = (frameNo, key, data) => {
    const b = new Uint8Array(16 + data.length);
    const d = new DataView(b.buffer);
    b[0] = 1; b[1] = key ? 1 : 0;
    d.setUint32(4, frameNo, true); d.setUint32(8, 1000000 + frameNo * 16667, true);
    b.set(data, 16);
    v.packet(b);
    return b;
  };
  packet(1, false, h264Frame());
  assert.equal(seen.length, 0); // 還沒關鍵幀先擋下
  const whole = packet(2, true, h264Key());
  assert.equal(seen.length, 1);
  assert.equal(seen[0].key, true);
  assert.deepEqual([...seen[0].data], [...h264Key()]);
  assert.equal(seen[0].bufLen, whole.length); // 整包轉傳的來源
  assert.equal(seen[0].config.codec, 'avc1.640034');
  packet(3, false, h264Frame());
  assert.equal(seen.length, 2);
  assert.equal(v.decoder, null); // 沒有進 VideoDecoder
  v.dispose();
});

// ── 選法：WebRTC 能用時維持原來那條（純函式與 Session 兩層） ──
await test('directKindFor：WebRTC 優先、強制 ws 才輪到 mse、補幀不換', () => {
  const base = { motion: false, video: true, transport: 'auto', rtc: true, mse: true, prefer: true };
  assert.equal(directKindFor(base), 'rtc');
  assert.equal(directKindFor({ ...base, transport: 'ws' }), 'mse');
  assert.equal(directKindFor({ ...base, rtcBroken: true }), 'mse');
  assert.equal(directKindFor({ ...base, rtc: false }), 'mse');
  assert.equal(directKindFor({ ...base, transport: 'rtc', rtc: false }), '');
  assert.equal(directKindFor({ ...base, motion: true }), '');
  assert.equal(directKindFor({ ...base, mseBroken: true, rtcBroken: true }), '');
  assert.equal(directKindFor({ ...base, prefer: false }), '');
});

await test('Session 參數選擇：WebRTC 能用選 rtc、強制 ws 選 mse、只有 AV1 維持畫布', async () => {
  const define = (k, value) => Object.defineProperty(globalThis, k, { value, configurable: true, writable: true });
  define('self', globalThis);
  define('location', new URL('https://host.example/'));
  globalThis.localStorage = {
    m: new Map(),
    getItem(k) { return this.m.get(k) ?? null; },
    setItem(k, v) { this.m.set(k, v); },
    removeItem(k) { this.m.delete(k); },
  };
  globalThis.document = { hidden: false, fullscreenEnabled: true, addEventListener() {}, removeEventListener() {} };
  define('navigator', { userAgent: 'Chrome/140', hardwareConcurrency: 4, deviceMemory: 4 });
  Object.assign(globalThis, { innerWidth: 1920, innerHeight: 1080, outerWidth: 1920, outerHeight: 1080, devicePixelRatio: 1, screen: { width: 1920, height: 1080 } });
  globalThis.addEventListener = () => {};
  globalThis.removeEventListener = () => {};
  globalThis.matchMedia = () => ({ matches: false });
  globalThis.requestAnimationFrame = () => 1;
  const setSupported = (fn) => { globalThis.VideoDecoder = { isConfigSupported: async (c) => ({ supported: fn(c.codec) }) }; };
  setSupported((c) => /^avc/.test(c));
  globalThis.RTCPeerConnection = class {};
  globalThis.MediaStream = class { constructor(tracks) { this.tracks = tracks; } };
  globalThis.MediaSource = class {
    static isTypeSupported(t) { return /avc1|hvc1|hev1/.test(t); }
  };

  const { Session } = await import(`${B}/session.js`);
  const { rememberDirect, settings } = await import(`${B}/settings.js`);
  const kept = { transport: settings.transport, blend: settings.blend };
  const fakeVideo = () => ({
    hidden: true, videoWidth: 0, videoHeight: 0, readyState: 0, paused: true, srcObject: null, src: '',
    addEventListener() {}, removeEventListener() {},
    play() { this.paused = false; return Promise.resolve(); },
    pause() { this.paused = true; },
    load() {}, removeAttribute() {},
    requestVideoFrameCallback() { return 1; },
    cancelVideoFrameCallback() {},
    getVideoPlaybackQuality() { return { totalVideoFrames: 0, droppedVideoFrames: 0 }; },
  });
  const make = async (video) => {
    const sent = [];
    const events = [];
    const on = new Proxy({}, { get: (_, k) => (...a) => events.push([k, ...a]) });
    const canvas = { hidden: false, transferControlToOffscreen: () => ({}), cloneNode: () => canvas, replaceWith() {} };
    const s = new Session(canvas, on, { video });
    s.worker = { postMessage: (m) => { if (m.k === 'restart') sent.push(m); }, terminate() {} };
    s.mode = Promise.resolve('0');
    s.linkState = 'open';
    return { s, sent };
  };
  try {
    Object.assign(settings, { res: '1080', fps: 60, blend: false, auto: false });
    rememberDirect();

    settings.transport = 'auto';
    setSupported((c) => /^avc/.test(c));
    const rtcCase = await make(fakeVideo());
    await rtcCase.s.restart();
    assert.deepEqual([rtcCase.s.display, rtcCase.s.want.directKind], ['direct', 'rtc']);
    assert.equal(rtcCase.sent.at(-1).start.transport, 'auto');
    assert.deepEqual(rtcCase.sent.at(-1).start.codecs, ['h264']);
    rtcCase.s.close();

    settings.transport = 'ws';
    const mseCase = await make(fakeVideo());
    await mseCase.s.restart();
    assert.deepEqual([mseCase.s.display, mseCase.s.want.directKind], ['direct', 'mse']);
    assert.equal(mseCase.sent.at(-1).start.transport, 'ws');
    mseCase.s.close();

    settings.transport = 'auto';
    const brokenCase = await make(fakeVideo());
    brokenCase.s.rtcDirectBroken = true;
    await brokenCase.s.restart();
    assert.equal(brokenCase.s.want.directKind, 'mse');
    brokenCase.s.close();

    settings.transport = 'ws';
    setSupported((c) => /^av01/.test(c));
    const av1Case = await make(fakeVideo());
    await av1Case.s.restart();
    assert.deepEqual([av1Case.s.display, av1Case.s.want.directKind], ['canvas', '']);
    av1Case.s.close();
  } finally {
    Object.assign(settings, kept);
    localStorage.removeItem('viple.direct');
  }
});

// ── 登記檢查：mse.js 由 session.js 相對 import，閘道掃描 assets 目錄自動帶版本 ──
await test('接線：session 引用 mse.js、worker 轉傳 mseFrame、30 秒行標 direct=mse', () => {
  const session = fs.readFileSync(new URL(`${B}/session.js`, import.meta.url), 'utf8');
  const worker = fs.readFileSync(new URL(`${B}/stream-worker.js`, import.meta.url), 'utf8');
  assert.match(session, /from '.\/mse\.js'/);
  assert.match(worker, /k: 'mseFrame'/);
  assert.match(worker, /direct=mse/);
  assert.match(worker, /tapEncoded = mse/);
  const video = fs.readFileSync(new URL('../../../src_assets/common/assets/browser/video.js', import.meta.url), 'utf8');
  assert.match(video, /attach\(canvas, blend\) \{\s+this\.tapEncoded = false/); // 退回畫布後影格要回來解碼
});

console.log(`mse: ${done} tests passed`);
process.exit(0);
