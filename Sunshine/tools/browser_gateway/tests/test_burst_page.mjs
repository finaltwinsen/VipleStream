// 大變動離線模型（網頁端）：讀 test_burst_sim 產生的逐張追蹤檔，接上正式的 video.js / playout.js /
// recovery.js / rtc.js 模組，模擬 WebRTC 解碼器能力（720p60 剛好夠、充裕）、畫面排程與降階判斷。
//   node test_burst_page.mjs [test_burst_sim 的輸出資料夾]
import fs from 'node:fs';
import path from 'node:path';
import { spawnSync } from 'node:child_process';
import { fileURLToPath, pathToFileURL } from 'node:url';

const here = path.dirname(fileURLToPath(import.meta.url));
const browserDir = process.env.BROWSER_DIR ? path.resolve(process.env.BROWSER_DIR) : path.resolve(here, '../../../src_assets/common/assets/browser');
const load = (f) => import(pathToFileURL(path.join(browserDir, f)).href);

// ── 假的瀏覽器環境 ──
let clock = 0;
let rafPeriod = 1000 / 60;
let rafCallbacks = [];
let nextRafTime = null;
let mode = 'idle';
Object.defineProperty(globalThis, 'performance', { value: { now: () => clock }, configurable: true, writable: true });
globalThis.self = globalThis;
globalThis.window = globalThis;
globalThis.document = { hidden: false };
globalThis.setInterval = () => 1;
globalThis.clearInterval = () => {};
globalThis.setTimeout = () => 1;
globalThis.clearTimeout = () => {};
globalThis.requestAnimationFrame = (cb) => {
  rafCallbacks.push(cb);
  if (nextRafTime === null) {
    nextRafTime = mode === 'tick' ? clock + rafPeriod : Math.ceil((clock + 1e-6) / rafPeriod) * rafPeriod;
  }
  return rafCallbacks.length;
};
globalThis.cancelAnimationFrame = () => {};
globalThis.OffscreenCanvas = class {
  constructor(w, h) {
    this.width = w;
    this.height = h;
  }
  getContext() {
    return { drawImage: (src) => { this.__frameK = src && (src.__frameK ?? src.k); } };
  }
};
globalThis.EncodedVideoChunk = class {
  constructor(o) { Object.assign(this, o); }
};
let wssDecoderHook = null;
globalThis.VideoDecoder = class {
  constructor(cb) {
    this.cb = cb;
    this.state = 'configured';
    wssDecoderHook.onNew(this);
  }
  configure() {}
  get decodeQueueSize() { return wssDecoderHook.queue.length; }
  decode(chunk) { wssDecoderHook.onDecode(chunk); }
  close() { this.state = 'closed'; }
};

const { VideoPipe } = await load('video.js');
const { QualityWatch, qualityStep } = await load('recovery.js');
const { FrameWatch } = await load('rtc.js');
await load('playout.js');

const settle = async (n = 12) => {
  for (let i = 0; i < n; i++) await Promise.resolve();
};

let done = 0;
const test = async (name, f) => {
  await f();
  done++;
  console.log('ok   ' + name);
};

function parseTrace(text) {
  const frames = [];
  const stats = [];
  const meta = {};
  for (const line of text.split(/\r?\n/)) {
    if (!line) continue;
    if (line.startsWith('# stat\t')) {
      const [, t, lost] = line.split('\t');
      stats.push({ t_us: +t, lost: +lost });
      continue;
    }
    if (line.startsWith('# ')) {
      const p = line.slice(2).split(/\s+/);
      if (p.length >= 2 && /^[a-z_]+$/.test(p[0])) meta[p[0]] = +p[1];
      continue;
    }
    if (line.startsWith('#')) continue;
    const p = line.split('\t');
    frames.push({
      idx: +p[0], source_us: +p[1], bytes: +p[2], key: p[3] === '1', burst: +p[4], sent: p[5] === '1',
      gate: p[6], status: p[7], at_us: +p[8], retrans: p[9] === '1', keyReq: +p[10], hostKeys: +p[11],
      frameRule: +p[12], rateDowns: +p[13], target: +p[14], hostFps: +p[15],
    });
  }
  return { frames, stats, meta };
}

function lossAt(stats, ms) {
  // stats 是每 250 毫秒的累計掉包
  let lo = 0;
  let hi = stats.length - 1;
  let ans = 0;
  const us = ms * 1000;
  while (lo <= hi) {
    const mid = (lo + hi) >> 1;
    if (stats[mid].t_us <= us) {
      ans = stats[mid].lost;
      lo = mid + 1;
    } else hi = mid - 1;
  }
  return ans;
}

async function runScenario(line, rtt, loss, decodeMode, trace) {
  const { frames, stats } = parseTrace(trace);
  const n = frames.length;
  const serviceMs = decodeMode === 'just' ? 1000 / 60 : 5;
  // 解碼器：先到先解，一次一張，不能並行
  let free = 0;
  const outputs = [];
  for (const f of frames) {
    if (f.status === 'ok' || f.status === 'retrans_ok') {
      f.arriveMs = f.at_us / 1000;
      free = Math.max(free, f.arriveMs) + serviceMs;
      f.decodedMs = free;
      outputs.push({ t: free, k: f.idx });
    } else if (f.status === 'wait_key') {
      f.arriveMs = f.at_us / 1000;
    }
  }
  outputs.sort((a, b) => a.t - b.t || a.k - b.k);
  const completeTimes = frames.filter((f) => ['ok', 'retrans_ok', 'wait_key'].includes(f.status)).map((f) => f.at_us / 1000).sort((a, b) => a - b);

  const outcome = frames.map((f) => ({
    idx: f.idx, burst: f.burst, sourceMs: f.source_us / 1000, status: f.status, sent: f.sent,
    decoded: false, displayed: false, displayMs: 0, drop: null, dropMode: '',
  }));
  if (!outcome.length) throw new Error('trace has no frames');

  // 正式的 VideoPipe（WebRTC 路徑）
  rafCallbacks = [];
  nextRafTime = null;
  clock = 0;
  mode = 'idle';
  const drawn = new Set();
  const displayedAt = new Map();
  let currentFeedK = -1;
  let feedRafPeriod = 1000 / 60;
  const drawHook = (src) => {
    const k = src && (src.__frameK ?? src.k);
    if (k === undefined || k === null) return;
    const o = outcome[k];
    if (!o || o.displayed) return;
    o.displayed = true;
    o.displayMs = clock;
    drawn.add(k);
  };
  const mainCanvas = {
    width: 1280, height: 720, addEventListener() {}, removeEventListener() {},
    getContext() { return { drawImage: drawHook }; },
  };
  const cb = { requestKey() {}, onFirst() {}, onSize() {}, onCanvasLost() {}, onBlendOff() {}, onNoRtpTime() {}, onFatal() {}, onEvent() {} };
  const v = new VideoPipe(cb);
  v.attach(mainCanvas, false);
  v.configure({ via: 'rtc', fps: 60, codec: 'avc1', w: 1280, h: 720 });

  const markDrop = (k, why) => {
    const o = outcome[k];
    if (!o || o.displayed || o.drop) return;
    o.drop = why;
  };
  // 複製用的畫布在丟掉時會 push 回 spare（那裡沒有 frame.close 回呼，靠 spare.push 抓）
  const origPush = v.spare.push.bind(v.spare);
  v.spare.push = (c) => {
    const k = c && c.__frameK;
    if (k !== undefined && !drawn.has(k)) markDrop(k, mode === 'tick' ? 'page-late' : mode === 'feed' ? 'page-buffer' : 'page-undrawn');
    return origPush(c);
  };

  let pendingRead = null;
  const buffered = [];
  const reader = {
    read() {
      if (buffered.length) return Promise.resolve({ value: buffered.shift(), done: false });
      return new Promise((res) => { pendingRead = res; });
    },
    cancel() { return Promise.resolve(); },
  };
  v.readable({ getReader: () => reader });
  await settle();

  const makeFrame = (k, f) => {
    const sourceMs = f.source_us / 1000;
    const rtp = Math.round(sourceMs * 90) >>> 0;
    let closed = false;
    const frame = {
      k, displayWidth: 1280, displayHeight: 720, timestamp: Math.round(sourceMs * 1000),
      metadata: () => ({ rtpTimestamp: rtp }),
      close: () => {
        if (closed) return;
        closed = true;
        if (drawn.has(k)) return;
        const o = outcome[k];
        if (!o || o.drop) return;
        if (mode === 'feed' && currentFeedK === k) {
          o.drop = 'copied'; // 原畫面被 #copy 收走，之後看複製的那份有沒有畫
          return;
        }
        markDrop(k, mode === 'tick' ? 'page-late' : mode === 'feed' ? 'page-buffer' : 'page-undrawn');
      },
    };
    return frame;
  };

  async function deliver(k) {
    const f = frames[k];
    const val = makeFrame(k, f);
    outcome[k].decoded = true;
    currentFeedK = k;
    mode = 'feed';
    if (pendingRead) {
      const res = pendingRead;
      pendingRead = null;
      res({ value: val, done: false });
    } else {
      buffered.push(val);
    }
    await settle();
    currentFeedK = -1;
    mode = 'idle';
  }

  async function pageTick(t) {
    mode = 'tick';
    clock = t;
    const due = rafCallbacks;
    rafCallbacks = [];
    nextRafTime = null;
    for (const f of due) f(t);
    await settle();
    mode = 'idle';
  }

  // 正式的品質看門狗與 FrameWatch
  const quality = new QualityWatch();
  const frameWatch = new FrameWatch();
  let prevStats = null;
  let lastSecond = 0;
  let lastDrawn = 0;
  let lastBehind = 0;
  let lastDecoded = 0;
  let lastDropped = 0;
  let completePtr = 0;
  let decodedPtr = 0;
  let qualityDowns = 0;
  const qualityDownAt = [];

  function statsSample(t) {
    while (completePtr < completeTimes.length && completeTimes[completePtr] <= t + 1e-6) completePtr++;
    while (decodedPtr < outputs.length && outputs[decodedPtr].t <= t + 1e-6) decodedPtr++;
    const cur = {
      id: 'v', timestamp: Math.round(t),
      framesReceived: completePtr, framesDecoded: decodedPtr, framesDropped: 0,
      packetsLost: lossAt(stats, t),
    };
    if (prevStats) frameWatch.add(prevStats, cur);
    prevStats = cur;
    if (Math.round(t) % 1000 === 0) {
      const rtcBehind = frameWatch.take();
      const seconds = (t - lastSecond) / 1000;
      const drawnNow = v.count.drawn;
      const fps = (drawnNow - lastDrawn) / seconds;
      const behind = Math.max(0, (v.count.behind - lastBehind) + rtcBehind);
      const s = { source: 'rtc', fps, behind, target: v.fps, decoded: (v.count.decoded - lastDecoded) / seconds, dropped: (v.count.dropped - lastDropped) / seconds };
      if (quality.feed(s)) {
        qualityDowns++;
        qualityDownAt.push({ ms: t, step: qualityStep(false, 60, 1280 * 720) });
        quality.reset();
      }
      lastSecond = t;
      lastDrawn = drawnNow;
      lastBehind = v.count.behind;
      lastDecoded = v.count.decoded;
      lastDropped = v.count.dropped;
    }
  }

  const lastOutput = outputs.length ? outputs.at(-1).t : 0;
  const lastComplete = completeTimes.length ? completeTimes.at(-1) : 0;
  const maxTime = Math.min(180000, Math.max(65000, lastOutput + 3000, lastComplete + 3000));
  let oi = 0;
  let nextStat = 250;
  let currentFps = 60;
  for (;;) {
    const tOut = oi < outputs.length ? outputs[oi].t : Infinity;
    const tRaf = nextRafTime !== null ? nextRafTime : Infinity;
    const tStat = nextStat <= maxTime ? nextStat : Infinity;
    const t = Math.min(tOut, tRaf, tStat);
    if (!Number.isFinite(t)) break;
    clock = t;
    while (oi < outputs.length && outputs[oi].t <= t + 1e-6) {
      const k = outputs[oi++].k;
      const hf = frames[k].hostFps;
      if (hf > 0 && hf !== currentFps) {
        currentFps = hf;
        v.setFps(hf);
      }
      await deliver(k);
    }
    if (nextRafTime !== null && nextRafTime <= t + 1e-6) await pageTick(t);
    while (nextStat <= t + 1e-6 && nextStat <= maxTime) {
      statsSample(nextStat);
      nextStat += 250;
    }
  }
  // 最後一輪：已解出、進入 ready 但還沒畫的（若還有 rAF 已被上面跑完）
  for (const f of frames) {
    const o = outcome[f.idx];
    if (!o.drop && !o.displayed) {
      if (f.sent && ['ok', 'retrans_ok'].includes(f.status) && o.decoded) markDrop(f.idx, 'page-undrawn');
    }
  }
  v.dispose();
  // 把 trace 的網路/閘道結果對成單一原因
  for (const f of frames) {
    const o = outcome[f.idx];
    if (!f.sent) o.drop = 'gateway';
    else if (f.status === 'incomplete_evicted') o.drop = 'net-evicted';
    else if (f.status === 'incomplete_lost') o.drop = 'net-loss';
    else if (f.status === 'wait_key') o.drop = 'wait-key';
    else if (!o.displayed) {
      if (!o.drop || o.drop === 'copied') o.drop = 'page-undrawn';
      else if (o.drop === 'page-buffer' || o.drop === 'page-late') o.drop = o.drop;
      else o.drop = 'page-undrawn';
    }
  }

  // 統計每段大變動
  const burstCount = Math.max(0, ...frames.map((f) => f.burst)) + 1;
  const bursts = Array.from({ length: burstCount }, () => ({
    offered: 0, sent: 0, arrived: 0, displayed: 0, dropped: 0,
    gateway: 0, evicted: 0, loss: 0, waitKey: 0, pageBuffer: 0, pageLate: 0, other: 0,
  }));
  let steadySum = 0, steadyN = 0, steadyLat = [];
  const burstEnds = [];
  for (let b = 0; b < burstCount; b++) burstEnds.push(20000 + b * 5000 + 1000);
  for (const f of frames) {
    const o = outcome[f.idx];
    if (f.burst >= 0) {
      const b = bursts[f.burst];
      if (!b) continue;
      b.offered++;
      if (f.sent) b.sent++;
      if (['ok', 'retrans_ok', 'wait_key'].includes(f.status)) b.arrived++;
      if (o.displayed) {
        b.displayed++;
      } else {
        b.dropped++;
        if (!f.sent) b.gateway++;
        else if (f.status === 'incomplete_evicted') b.evicted++;
        else if (f.status === 'incomplete_lost') b.loss++;
        else if (f.status === 'wait_key') b.waitKey++;
        else if (o.drop === 'page-buffer') b.pageBuffer++;
        else if (o.drop === 'page-late') b.pageLate++;
        else b.other++;
      }
    } else if (o.displayed) {
      // 平穩時（離大變動開始／結束各 1.5 秒以上）的顯示延遲
      const src = f.source_us / 1000;
      let calm = true;
      for (let b = 0; b < burstCount; b++) {
        const s = 20000 + b * 5000;
        if (src >= s - 1500 && src <= s + 1000 + 1500) { calm = false; break; }
      }
      if (calm) {
        const lat = o.displayMs - src;
        steadySum += lat;
        steadyLat.push(lat);
        steadyN++;
      }
    }
  }
  if (steadyN) steadyLat.sort((a, b) => a - b);
  const avg = (get) => (burstCount ? bursts.reduce((a, b) => a + get(b), 0) / burstCount : 0);
  const fmt1 = (v) => Math.round(v * 10) / 10;
  if (process.env.BURST_DEBUG && process.env.BURST_DEBUG === `${line}/${rtt}/${loss}/${decodeMode}`) {
    for (const f of frames.filter((x) => x.burst >= 0)) {
      const o = outcome[f.idx];
      if (!o.displayed) {
        console.log('  drop', f.idx, 'burst', f.burst, 'status', f.status, 'atMs', (f.at_us / 1000).toFixed(1), 'decMs', f.decodedMs?.toFixed(1), 'drop', o.drop, 'srcMs', (f.source_us / 1000).toFixed(1));
      }
    }
    console.log('  firstBurst arrivals', frames.filter((x) => x.burst === 0 && (x.status === 'ok' || x.status === 'retrans_ok')).slice(0, 12).map((f) => [f.idx, (f.source_us / 1000).toFixed(1), (f.at_us / 1000).toFixed(1), f.decodedMs?.toFixed(1)]));
  }
  return {
    line, rtt, loss, decode: decodeMode,
    bursts: burstCount,
    offered: fmt1(avg((b) => b.offered)),
    sent: fmt1(avg((b) => b.sent)),
    arrived: fmt1(avg((b) => b.arrived)),
    displayed: fmt1(avg((b) => b.displayed)),
    dropped: fmt1(avg((b) => b.dropped)),
    gateway: fmt1(avg((b) => b.gateway)),
    evicted: fmt1(avg((b) => b.evicted)),
    netLoss: fmt1(avg((b) => b.loss)),
    waitKey: fmt1(avg((b) => b.waitKey)),
    pageBuffer: fmt1(avg((b) => b.pageBuffer)),
    pageLate: fmt1(avg((b) => b.pageLate)),
    other: fmt1(avg((b) => b.other)),
    qualityDowns,
    qualityDownAt,
    frameRule: frames.length ? Math.max(...frames.map((f) => f.frameRule)) : 0,
    rateDowns: frames.length ? Math.max(...frames.map((f) => f.rateDowns)) : 0,
    steadyMs: steadyN ? fmt1(steadySum / steadyN) : 0,
    steadyP95: steadyN ? fmt1(steadyLat[Math.floor(steadyLat.length * 0.95)]) : 0,
    maxDecodeMs: outputs.length ? outputs.at(-1).t : 0,
  };
}

async function runWssScenario(line, rtt, loss, decodeMode, trace, info = {}) {
  const { frames, meta } = parseTrace(trace);
  let maxFrameOverCap = 0;
  const enc = info.encoder || 'nvenc';
  for (const f of frames) {
    const fps = f.hostFps > 0 ? f.hostFps : 60;
    const kbps = f.target > 0 ? f.target : 20000;
    let cap;
    if (enc === 'nvenc') cap = kbps * 1000 / 8 / fps * 1.2;
    else if (enc === 'ffmpeg') cap = kbps * 1000 / 8 / fps;
    else cap = kbps * 1000 / 8 / Math.max(1, Math.floor(fps * 10 / 15));
    maxFrameOverCap = Math.max(maxFrameOverCap, f.bytes - Math.max(200, cap));
  }
  rafCallbacks = [];
  nextRafTime = null;
  clock = 0;
  mode = 'idle';
  let currentFeedK = -1;
  let currentEvent = '';
  const drawn = new Set();
  const outcome = frames.map((f) => ({
    idx: f.idx, burst: f.burst, sourceMs: f.source_us / 1000, status: f.status, sent: f.sent,
    arrived: false, decoderIn: false, decoded: false, displayed: false, displayMs: 0, drop: null, dropWhy: '',
  }));
  const drawHook = (src) => {
    const k = src && (src.__frameK ?? src.k);
    if (k === undefined || k === null) return;
    const o = outcome[k];
    if (!o || o.displayed) return;
    o.displayed = true;
    o.displayMs = clock;
    drawn.add(k);
  };
  const mainCanvas = {
    width: 1280, height: 720, addEventListener() {}, removeEventListener() {},
    getContext() { return { drawImage: drawHook }; },
  };
  const keyRequests = [];
  const cb = {
    requestKey() { keyRequests.push(clock + rtt / 2); }, onFirst() {}, onSize() {}, onCanvasLost() {}, onBlendOff() {}, onNoRtpTime() {}, onFatal() {},
    onEvent(e) { currentEvent = e; },
  };
  const v = new VideoPipe(cb);
  v.attach(mainCanvas, false);
  v.configure({ via: 'ws', fps: 60, codec: 'avc1', w: 1280, h: 720 });

  const markDrop = (k, why) => {
    const o = outcome[k];
    if (!o || o.displayed || o.drop) return;
    o.drop = why;
  };
  const origPush = v.spare.push.bind(v.spare);
  v.spare.push = (c) => {
    const k = c && c.__frameK;
    if (k !== undefined && !drawn.has(k)) markDrop(k, mode === 'tick' ? 'page-late' : mode === 'feed' ? 'page-buffer' : 'page-undrawn');
    return origPush(c);
  };
  const ptsToK = new Map();
  for (const f of frames) ptsToK.set(f.source_us >>> 0, f.idx);
  const dec = { queue: [], outputs: [], free: 0, serviceMs: decodeMode === 'just' ? 1000 / 60 : 5, inst: null };
  wssDecoderHook = {
    queue: dec.queue,
    onNew(inst) { dec.inst = inst; },
    onDecode(chunk) {
      const k = ptsToK.get(chunk.timestamp);
      if (k === undefined) return;
      outcome[k].decoderIn = true;
      const t = Math.max(clock, dec.free) + dec.serviceMs;
      dec.free = t;
      dec.queue.push({ chunk, k });
      dec.outputs.push({ t, k });
    },
  };
  const makeFrame = (k, f) => {
    const sourceMs = f.source_us / 1000;
    let closed = false;
    return {
      k, displayWidth: 1280, displayHeight: 720, timestamp: f.source_us >>> 0,
      close: () => {
        if (closed) return;
        closed = true;
        if (drawn.has(k)) return;
        const o = outcome[k];
        if (!o || o.drop) return;
        if (mode === 'feed' && currentFeedK === k) {
          o.drop = 'copied';
          return;
        }
        markDrop(k, mode === 'tick' ? 'page-late' : mode === 'feed' ? 'page-buffer' : 'page-undrawn');
      },
    };
  };
  const quality = new QualityWatch();
  let qualityDowns = 0;
  let lastSecond = 0;
  let lastDrawn = 0;
  let lastBehind = 0;
  let lastDropped = 0;
  let currentFps = 60;
  let statsUntil = 65000;

  const packets = frames.filter((f) => f.status === 'arrive_ok' && f.sent).map((f) => ({ at: f.at_us / 1000, f }));
  packets.sort((a, b) => a.at - b.at || a.f.idx - b.f.idx);
  let pi = 0;
  let oi = 0;
  let nextSecond = 1000;
  let maxClock = 0;

  async function statsTick(t) {
    clock = t;
    const seconds = (t - lastSecond) / 1000;
    const drawnNow = v.count.drawn;
    const s = {
      source: 'ws', fps: (drawnNow - lastDrawn) / seconds,
      behind: Math.max(0, v.count.behind - lastBehind),
      target: v.fps,
      decoded: (v.count.decoded - lastSecondDecoded) / seconds,
      dropped: (v.count.dropped - lastDropped) / seconds,
    };
    if (quality.feed(s)) {
      qualityDowns++;
      // 真的降階會重新連線、改成下一階；這裡記次數後重新暖機
      quality.reset();
    }
    lastSecond = t;
    lastDrawn = drawnNow;
    lastBehind = v.count.behind;
    lastDropped = v.count.dropped;
    lastSecondDecoded = v.count.decoded;
  }
  let lastSecondDecoded = 0;

  for (;;) {
    const tPkt = pi < packets.length ? packets[pi].at : Infinity;
    const tDec = oi < dec.outputs.length ? dec.outputs[oi].t : Infinity;
    const tRaf = nextRafTime !== null ? nextRafTime : Infinity;
    const tStat = nextSecond <= statsUntil ? nextSecond : Infinity;
    const t = Math.min(tPkt, tDec, tRaf, tStat);
    if (!Number.isFinite(t)) break;
    clock = t;
    maxClock = Math.max(maxClock, t);
    while (pi < packets.length && packets[pi].at <= t + 1e-6) {
      const f = packets[pi++].f;
      if (f.hostFps > 0 && f.hostFps !== currentFps) {
        currentFps = f.hostFps;
        v.setFps(currentFps);
      }
      outcome[f.idx].arrived = true;
      const buf = new ArrayBuffer(17);
      const dv = new DataView(buf);
      dv.setUint8(0, 1);
      dv.setUint8(1, f.key ? 1 : 0);
      dv.setUint32(4, f.idx >>> 0, true);
      dv.setUint32(8, f.source_us >>> 0, true);
      dv.setUint32(12, (f.source_us / 1000) >>> 0, true);
      dv.setUint8(16, 0);
      currentEvent = '';
      mode = 'packet';
      v.packet(buf);
      mode = 'idle';
      if (!outcome[f.idx].decoderIn) {
        if (currentEvent === 'video-backlog') outcome[f.idx].drop = 'decode-backlog';
        else outcome[f.idx].drop = 'decode-wait-key';
      }
    }
    while (oi < dec.outputs.length && dec.outputs[oi].t <= t + 1e-6) {
      const { k } = dec.outputs[oi++];
      const item = dec.queue.shift();
      if (!item) continue;
      const f = frames[item.k];
      const frame = makeFrame(item.k, f);
      outcome[item.k].decoded = true;
      currentFeedK = item.k;
      mode = 'feed';
      if (dec.inst) dec.inst.cb.output(frame);
      mode = 'idle';
      currentFeedK = -1;
      await settle(2);
      statsUntil = Math.max(statsUntil, t + 2000);
    }
    if (nextRafTime !== null && nextRafTime <= t + 1e-6) {
      mode = 'tick';
      const due = rafCallbacks;
      rafCallbacks = [];
      nextRafTime = null;
      for (const fn of due) fn(t);
      await settle(2);
      mode = 'idle';
    }
    while (nextSecond <= t + 1e-6 && nextSecond <= statsUntil) {
      await statsTick(nextSecond);
      nextSecond += 1000;
    }
    if (pi >= packets.length && oi >= dec.outputs.length && rafCallbacks.length === 0 && clock >= statsUntil) break;
  }
  v.dispose();
  wssDecoderHook = null;
  for (const f of frames) {
    const o = outcome[f.idx];
    if (f.status === 'gateway_drop') o.drop = 'gateway';
    else if (f.status === 'ws_cleared') o.drop = 'ws-cleared';
    else if (!o.displayed) {
      if (!o.drop || o.drop === 'copied') o.drop = o.decoderIn ? 'decoder-queued' : 'decode-wait-key';
    }
  }
  const burstCount = Math.max(0, ...frames.map((f) => f.burst)) + 1;
  const bursts = Array.from({ length: burstCount }, () => ({
    offered: 0, sent: 0, arrived: 0, displayed: 0, dropped: 0,
    gateway: 0, wsClear: 0, waitKey: 0, decBacklog: 0, pageBuffer: 0, pageLate: 0, other: 0,
  }));
  let maxStallMs = 0;
  let prevDisplayMs = null;
  for (const o of outcome.filter((x) => x.displayed).sort((a, b) => a.displayMs - b.displayMs)) {
    if (prevDisplayMs !== null) maxStallMs = Math.max(maxStallMs, o.displayMs - prevDisplayMs);
    prevDisplayMs = o.displayMs;
  }
  const lastBurstStartMs = burstCount ? 20000 + (burstCount - 1) * 5000 : 0;
  const lastTarget = frames.length ? frames.at(-1).target : 0;
  // 碼率收斂：最後一段大變動之前 200 ms 的目標，大變動後掉下去要到什麼時候才回到 98% 以上；
  // 沒掉下去算 0，到來源結束還沒回來算 9999。另外記最後 2 秒（穩定後）的平均目標。
  let preTarget = lastTarget;
  for (const f of frames) {
    const src = f.source_us / 1000;
    if (src >= lastBurstStartMs - 200 && src < lastBurstStartMs) preTarget = f.target;
  }
  let convergeMs = 0;
  let dipAt = null;
  for (const f of frames) {
    const src = f.source_us / 1000;
    if (src >= lastBurstStartMs && f.target < preTarget * 0.98) { dipAt = src; break; }
  }
  if (dipAt !== null) {
    convergeMs = 9999;
    for (const f of frames) {
      const src = f.source_us / 1000;
      if (src >= dipAt && f.target >= preTarget * 0.98) { convergeMs = src - lastBurstStartMs; break; }
    }
  }
  const tailTargets = frames.filter((f) => f.source_us >= 58000000).map((f) => f.target);
  const targetTail = tailTargets.length ? tailTargets.reduce((a, b) => a + b, 0) / tailTargets.length : 0;
  const targetMin = frames.length ? Math.min(...frames.map((f) => f.target)) : 0;
  const targetEnd = lastTarget;
  let steadySum = 0, steadyN = 0, steadyLat = [];
  for (const f of frames) {
    const o = outcome[f.idx];
    if (f.burst >= 0) {
      const b = bursts[f.burst];
      if (!b) continue;
      b.offered++;
      if (f.sent) b.sent++;
      if (f.status === 'arrive_ok') b.arrived++;
      if (o.displayed) b.displayed++;
      else {
        b.dropped++;
        if (o.drop === 'gateway') b.gateway++;
        else if (o.drop === 'ws-cleared') b.wsClear++;
        else if (o.drop === 'decode-wait-key') b.waitKey++;
        else if (o.drop === 'decode-backlog') b.decBacklog++;
        else if (o.drop === 'page-buffer') b.pageBuffer++;
        else if (o.drop === 'page-late') b.pageLate++;
        else b.other++;
      }
    } else if (o.displayed) {
      const src = f.source_us / 1000;
      let calm = true;
      for (let b = 0; b < burstCount; b++) {
        const s = 20000 + b * 5000;
        if (src >= s - 1500 && src <= s + 1000 + 1500) { calm = false; break; }
      }
      if (calm) {
        const lat = o.displayMs - src;
        steadySum += lat;
        steadyLat.push(lat);
        steadyN++;
      }
    }
  }
  steadyLat.sort((a, b) => a - b);
  const avg = (get) => (burstCount ? bursts.reduce((a, b) => a + get(b), 0) / burstCount : 0);
  const fmt1 = (v) => Math.round(v * 10) / 10;
  if (process.env.BURST_DEBUG === `${line}/${rtt}/${loss}/ws-${decodeMode}`) {
    for (let b = 0; b < burstCount; b++) {
      const drops = [];
      for (const f of frames.filter((x) => x.burst === b)) {
        const o = outcome[f.idx];
        if (!o.displayed) drops.push([f.idx, f.status, o.drop, Math.round(f.source_us / 1000), Math.round(f.at_us / 1000)]);
      }
      console.log('  wsburst', b, 'drops', drops.length, 'sample', drops.slice(0, 5), 'of', frames.filter((x) => x.burst === b).length);
    }
  }
  return {
    line, rtt, loss, decode: 'ws-' + decodeMode, bursts: burstCount,
    encoder: info.encoder || 'nvenc', weak: !!info.weak, window: info.window || 'prod',
    audio: info.audio !== false, control: info.control !== false,
    offered: fmt1(avg((b) => b.offered)), sent: fmt1(avg((b) => b.sent)), arrived: fmt1(avg((b) => b.arrived)),
    displayed: fmt1(avg((b) => b.displayed)), dropped: fmt1(avg((b) => b.dropped)),
    gateway: fmt1(avg((b) => b.gateway)), wsClear: fmt1(avg((b) => b.wsClear)),
    evicted: 0, netLoss: 0, waitKey: fmt1(avg((b) => b.waitKey)), decBacklog: fmt1(avg((b) => b.decBacklog)),
    pageBuffer: fmt1(avg((b) => b.pageBuffer)), pageLate: fmt1(avg((b) => b.pageLate)), other: fmt1(avg((b) => b.other)),
    qualityDowns, qualityDownAt: [], frameRule: frames.length ? Math.max(...frames.map((f) => f.frameRule)) : 0,
    rateDowns: frames.length ? Math.max(...frames.map((f) => f.rateDowns)) : 0,
    keyRequests,
    steadyMs: steadyN ? fmt1(steadySum / steadyN) : 0,
    steadyP95: steadyN ? fmt1(steadyLat[Math.floor(steadyLat.length * 0.95)]) : 0,
    audioWorstMs: (meta.audio_worst_us || 0) / 1000,
    inputWorstMs: (meta.input_worst_us || 0) / 1000,
    audioDelivered: meta.audio_delivered || 0,
    controlDelivered: meta.control_delivered || 0,
    tcpLostSegments: meta.tcp_lost_segments || 0,
    maxStallMs: fmt1(maxStallMs),
    convergeMs: fmt1(convergeMs),
    targetMin,
    targetEnd,
    targetTail,
    maxFrameOverCap,
  };
}

// ── 主流程 ──
let outDir = process.argv[2] || path.join(here, '..', '..', '..', '..', 'temp', 'browser_gateway_tests');
let simBinary = process.argv[3] || '';
if (simBinary && !fs.existsSync(simBinary) && fs.existsSync(simBinary + '.exe')) simBinary += '.exe';
const rows = [];
for (const line of [30, 60, 100, 300]) {
  for (const rtt of [5, 30, 80]) {
    for (const loss of [0, 5]) {
      const file = path.join(outDir, `burst_${line}_${rtt}_${loss}.tsv`);
      if (!fs.existsSync(file)) {
        console.error('missing trace: ' + file + ' (run test_burst_sim first)');
        process.exit(1);
      }
      const text = fs.readFileSync(file, 'utf8');
      for (const decode of ['just', 'ample']) {
        rows.push(await runScenario(line, rtt, loss, decode, text));
      }
    }
  }
}
const wssWindow = process.env.BURST_WINDOW || 'prod';
const wssCases = [];
for (const line of [10, 20, 30, 60, 100]) {
  for (const rtt of [5, 30, 80]) {
    wssCases.push({ line, rtt, loss: 0, encoder: 'nvenc', weak: false, window: wssWindow, audio: true, control: true });
    wssCases.push({ line, rtt, loss: 5, encoder: 'nvenc', weak: false, window: wssWindow, audio: true, control: true });
    wssCases.push({ line, rtt, loss: 0, encoder: 'nvenc', weak: true, window: wssWindow, audio: true, control: true });
    wssCases.push({ line, rtt, loss: 0, encoder: 'ffmpeg', weak: false, window: wssWindow, audio: true, control: true });
    wssCases.push({ line, rtt, loss: 0, encoder: 'ffmpeg_soft', weak: false, window: wssWindow, audio: true, control: true });
  }
}
function wssFile(c) {
  let s = `wsburst_${c.line}_${c.rtt}_${c.loss}`;
  if (c.encoder === 'ffmpeg') s += '_ff';
  else if (c.encoder === 'ffmpeg_soft') s += '_ffs';
  if (c.weak) s += '_weak';
  if (!c.audio) s += '_noaudio';
  if (!c.control) s += '_nocontrol';
  if (c.window !== 'prod') s += { x2: '_x2', x3: '_x3', x4: '_x4', adaptive: '_adp' }[c.window] || '';
  return s + '.tsv';
}
const wsRows = [];
for (const c of wssCases) {
  const file = path.join(outDir, wssFile(c));
  if (!fs.existsSync(file)) {
    console.error('missing trace: ' + file + ' (run test_burst_sim first)');
    process.exit(1);
  }
  for (const decode of ['just', 'ample']) {
    let result = null;
    let applied = [];
    if (simBinary && fs.existsSync(simBinary)) {
      // 頁面要關鍵幀會送回閘道（WSS 文字 idr）：把時間餵回正式的閘道模擬，迭代到收斂
      const keyFile = path.join(outDir, `keyreq_${path.basename(file, '.tsv')}_${decode}.txt`);
      for (let iter = 0; iter < 12; iter++) {
        const text = fs.readFileSync(file, 'utf8');
        result = await runWssScenario(c.line, c.rtt, c.loss, decode, text, c);
        const req = [...new Set(result.keyRequests.map((t) => Math.round(t * 100) / 100))].sort((a, b) => a - b);
        if (req.length === applied.length && req.every((v, i) => v === applied[i])) break;
        applied = req;
        fs.writeFileSync(keyFile, applied.map((t) => t.toFixed(2)).join('\n') + (applied.length ? '\n' : ''));
        const spawned = spawnSync(simBinary, [
          outDir, '--wss', String(c.line), String(c.rtt), String(c.loss), keyFile,
          c.encoder, c.weak ? '1' : '0', c.window, c.audio ? '1' : '0', c.control ? '1' : '0',
        ], { encoding: 'utf8' });
        if (spawned.status !== 0) throw new Error('burst sim failed: ' + (spawned.stderr || spawned.stdout));
      }
    } else {
      const text = fs.readFileSync(file, 'utf8');
      result = await runWssScenario(c.line, c.rtt, c.loss, decode, text, c);
    }
    wsRows.push(result);
  }
}

if (!process.env.BURST_SUMMARY) {
  console.log('RTC line rtt loss dec | offrd sent arrvd shown drop | gate evict nloss wkey pbuf plate other | qdown fpsRule | calmMs p95');
  for (const r of rows) {
    console.log(`RTC ${String(r.line).padStart(4)} ${String(r.rtt).padStart(3)} ${r.loss === 0 ? '  0' : '0.5'} ${r.decode.padEnd(4)} | ${r.offered.toFixed(0).padStart(5)} ${r.sent.toFixed(0).padStart(4)} ${r.arrived.toFixed(0).padStart(5)} ${r.displayed.toFixed(1).padStart(5)} ${r.dropped.toFixed(1).padStart(4)} | ${r.gateway.toFixed(1).padStart(4)} ${r.evicted.toFixed(1).padStart(5)} ${r.netLoss.toFixed(1).padStart(5)} ${r.waitKey.toFixed(1).padStart(4)} ${r.pageBuffer.toFixed(1).padStart(4)} ${r.pageLate.toFixed(1).padStart(5)} ${r.other.toFixed(1).padStart(5)} | ${String(r.qualityDowns).padStart(5)} ${String(r.frameRule).padStart(7)} | ${r.steadyMs.toFixed(1).padStart(6)} ${r.steadyP95.toFixed(1).padStart(5)}`);
  }
  console.log('WSS line rtt loss dec  enc weak | offrd sent arrvd shown drop | gate wclr wkey dback pbuf plate other | qdown fpsRule | calmMs p95 | audMs inMs stall conv target');
  for (const r of wsRows) {
    const encName = r.encoder === 'nvenc' ? 'nv' : r.encoder === 'ffmpeg_soft' ? 'ffs' : 'ffh';
    console.log(`WSS ${String(r.line).padStart(4)} ${String(r.rtt).padStart(3)} ${r.loss === 0 ? '  0' : '0.5'} ${r.decode.slice(3).padEnd(4)} ${encName.padEnd(3)} ${String(r.weak ? 'w' : '-').padEnd(4)} | ${r.offered.toFixed(0).padStart(5)} ${r.sent.toFixed(0).padStart(4)} ${r.arrived.toFixed(0).padStart(5)} ${r.displayed.toFixed(1).padStart(5)} ${r.dropped.toFixed(1).padStart(4)} | ${r.gateway.toFixed(1).padStart(4)} ${r.wsClear.toFixed(1).padStart(4)} ${r.waitKey.toFixed(1).padStart(4)} ${r.decBacklog.toFixed(1).padStart(5)} ${r.pageBuffer.toFixed(1).padStart(4)} ${r.pageLate.toFixed(1).padStart(5)} ${r.other.toFixed(1).padStart(5)} | ${String(r.qualityDowns).padStart(5)} ${String(r.frameRule).padStart(7)} | ${r.steadyMs.toFixed(1).padStart(6)} ${r.steadyP95.toFixed(1).padStart(5)} | ${r.audioWorstMs.toFixed(1).padStart(6)} ${r.inputWorstMs.toFixed(1).padStart(5)} ${r.maxStallMs.toFixed(1).padStart(5)} ${r.convergeMs.toFixed(0).padStart(4)} ${r.targetTail.toFixed(0).padStart(5)}`);
  }
}

await test('大變動模擬：正式前端模組跑完 RTC 48 與 WSS 新矩陣', () => {
  if (rows.length !== 48) throw new Error('rows != 48');
  for (const r of rows) {
    if (r.bursts !== 8) throw new Error(`expected 8 bursts, got ${r.bursts} (${r.line}/${r.rtt}/${r.loss}/${r.decode})`);
    if (Math.abs(r.sent + r.gateway - r.offered) > 0.2) throw new Error(`sent mismatch ${r.line}/${r.rtt}/${r.loss}/${r.decode}`);
  }
  if (wsRows.length !== wssCases.length * 2) throw new Error(`wsRows ${wsRows.length} != ${wssCases.length * 2}`);
  for (const r of wsRows) {
    if (r.bursts !== 8) throw new Error(`expected 8 bursts, got ${r.bursts} (ws ${r.line}/${r.rtt}/${r.loss}/${r.decode})`);
    if (Math.abs(r.sent + r.gateway - r.offered) > 0.2) throw new Error(`ws sent mismatch ${r.line}/${r.rtt}/${r.loss}/${r.decode}`);
    // 第 1 項前提：每張大小都不超過該編碼器當時碼率／張數的 VBV 單張上限（200 bytes 下限例外）
    if (r.maxFrameOverCap > 0.51) throw new Error(`frame over encoder cap by ${r.maxFrameOverCap.toFixed(1)} at ${r.line}/${r.rtt}/${r.loss}/${r.encoder}/${r.decode}`);
    // 第 2 項：聲音與控制訊息都要有送到，而且最壞延遲有量到
    if (!(r.audioDelivered > 0 && r.audioWorstMs > 0)) throw new Error(`audio metrics missing at ${r.line}/${r.rtt}/${r.loss}/${r.decode}`);
    if (!(r.controlDelivered > 0 && r.inputWorstMs > 0)) throw new Error(`control metrics missing at ${r.line}/${r.rtt}/${r.loss}/${r.decode}`);
    if (r.loss === 5 && !(r.tcpLostSegments > 0)) throw new Error(`TCP loss not modeled at ${r.line}/${r.rtt}/${r.decode}`);
    if (!(r.maxStallMs >= 0 && r.convergeMs >= 0 && r.targetMin > 0 && r.targetEnd > 0)) throw new Error(`metrics invalid at ${r.line}/${r.rtt}/${r.loss}/${r.decode}`);
  }
  // 弱裝置的主執行緒每張多花 8～12 ms，最壞聲音／控制延遲要比同情境正常裝置晚
  for (const r of wsRows.filter((x) => !x.weak && x.loss === 0 && x.encoder === 'nvenc')) {
    const w = wsRows.find((x) => x.weak && x.line === r.line && x.rtt === r.rtt && x.decode === r.decode);
    if (!w) throw new Error(`weak row missing at ${r.line}/${r.rtt}/${r.decode}`);
    if (w.audioWorstMs < r.audioWorstMs || w.inputWorstMs < r.inputWorstMs) {
      throw new Error(`weak device not slower at ${r.line}/${r.rtt}/${r.decode}: aud ${w.audioWorstMs} < ${r.audioWorstMs}, in ${w.inputWorstMs} < ${r.inputWorstMs}`);
    }
  }
  // 補包緩衝夠大：300 Mbps、0.5% 掉包時大張不能再因為 NACK 晚到被擠掉
  for (const r of rows.filter((x) => x.line === 300 && x.loss === 5)) {
    if (r.evicted > 0.5) throw new Error(`NACK evicted ${r.evicted}/burst at 300/${r.rtt}/${r.decode}`);
    if (r.displayed < 50) throw new Error(`only ${r.displayed} displayed at 300/${r.rtt}/${r.decode}`);
  }
});

console.log(`burst_page: ${done} checks passed`);
