// 快轉三小時：每秒 60 張影像＋聲音，每 20 分鐘一次斷線重連與一次 MSE↔WebRTC 切換。
// 用假的時鐘、DOM 與 WebSocket 跑真正的 compat.js，前後量物件數、佇列長度、計時器、事件監聽與 DOM 節點。
//   node test_soak_three_hours.mjs
import assert from 'node:assert/strict';
import fs from 'node:fs';
import path from 'node:path';
import vm from 'node:vm';
import { fileURLToPath } from 'node:url';

const here = path.dirname(fileURLToPath(import.meta.url));
const browserDir = path.join(here, '../../../src_assets/common/assets/browser');
const compatSrc = fs.readFileSync(path.join(browserDir, 'compat.js'), 'utf8');
const i18nSource = fs.readFileSync(path.join(browserDir, 'i18n.js'), 'utf8');

const OFFER = 'v=0\r\nm=video 9 UDP/TLS/RTP/SAVPF 96\r\na=rtpmap:96 H264/90000\r\n';
const TOTAL_FRAMES = 60 * 60 * 60 * 3; // 三小時
const EVENT_EVERY = 60 * 60 * 20; // 每 20 分鐘
const flush = async () => {
  for (let i = 0; i < 12; i++) await Promise.resolve();
};

/** 只做 compat.js 用到的 DOM／計時器／WebSocket／MSE／AudioContext */
function makeEnv() {
  let nowMs = 1000;
  let nextTimer = 0;
  const timers = new Map();
  const addTimer = (fn, ms, every) => {
    const id = ++nextTimer;
    timers.set(id, { id, at: nowMs + Math.max(0, Number(ms) || 0), fn, every: every ? Math.max(1, Number(every)) : 0 });
    return id;
  };
  const env = {
    now: () => nowMs,
    timers,
    sockets: null,
    currentSocket: null,
    lastPc: null,
    currentSb: null,
    sbRemoved: 0,
    appends: 0,
    wantKey: false,
    frameNo: 0,
    pts: 0,
    audioSeq: 0,
    audioAcc: 0,
    videoFrames: 0,
    rtcFrames: 0,
    bufStart: 0,
    appended: false,
    openedSockets: 0,
    pings: 0,
    idrs: 0,
    audioBuffers: 0,
  };
  const classListCache = new WeakMap();
  const classListOf = (el) => {
    let cl = classListCache.get(el);
    if (cl) return cl;
    const list = () => (el.className ? el.className.trim().split(/\s+/).filter(Boolean) : []);
    cl = {
      add(...names) { const s = new Set(list()); names.forEach((n) => s.add(n)); el.className = Array.from(s).join(' '); },
      remove(...names) { const s = new Set(list()); names.forEach((n) => s.delete(n)); el.className = Array.from(s).join(' '); },
      contains(name) { return list().includes(name); },
      toggle(name) { if (cl.contains(name)) { cl.remove(name); return false; } cl.add(name); return true; },
    };
    classListCache.set(el, cl);
    return cl;
  };
  const makeText = (text) => ({ nodeType: 3, textContent: String(text), parentNode: null });
  const makeElement = (tag) => {
    const el = {
      nodeType: 1, id: '', tagName: String(tag).toUpperCase(), parentNode: null, children: [], childNodes: [],
      style: {}, attributes: {}, hidden: false, disabled: false, value: '', className: '', _text: null, _listeners: {},
      appendChild(child) {
        if (!child) return child;
        if (child.parentNode && child.parentNode.removeChild) child.parentNode.removeChild(child);
        child.parentNode = el;
        el.childNodes.push(child);
        if (child.nodeType === 1) el.children.push(child);
        return child;
      },
      removeChild(child) {
        const ci = el.childNodes.indexOf(child);
        if (ci >= 0) el.childNodes.splice(ci, 1);
        const ei = el.children.indexOf(child);
        if (ei >= 0) el.children.splice(ei, 1);
        child.parentNode = null;
        return child;
      },
      setAttribute(name, value) { el.attributes[name] = String(value); if (name === 'class') el.className = String(value); if (name === 'id') el.id = String(value); },
      getAttribute(name) { return Object.prototype.hasOwnProperty.call(el.attributes, name) ? el.attributes[name] : null; },
      removeAttribute(name) { delete el.attributes[name]; if (name === 'src') el.src = ''; },
      addEventListener(type, fn) { (el._listeners[type] = el._listeners[type] || []).push(fn); },
      removeEventListener(type, fn) { const l = el._listeners[type] || []; const i = l.indexOf(fn); if (i >= 0) l.splice(i, 1); },
      focus() { env.document.activeElement = el; },
      click() { if (typeof el.onclick === 'function') el.onclick({ preventDefault() {}, stopPropagation() {}, target: el }); },
      querySelector(sel) { return env.walk(el).find((x) => env.matches(x, sel)) || null; },
      querySelectorAll(sel) { return env.walk(el).filter((x) => env.matches(x, sel)); },
      getBoundingClientRect() { return { left: 0, top: 0, right: 1280, bottom: 720, width: 1280, height: 720 }; },
      pause() { el.paused = true; },
      play() {
        el.paused = false;
        const p = { catch() { return p; }, then(resolve) { if (resolve) resolve(); return p; } };
        return p;
      },
      load() { if (!el.src) { el.currentTime = 0; el.paused = true; } },
    };
    Object.defineProperty(el, 'textContent', {
      get() { return el._text !== null ? el._text : el.childNodes.map((c) => c.textContent || '').join(''); },
      set(v) { el._text = String(v); el.childNodes.length = 0; el.children.length = 0; },
    });
    Object.defineProperty(el, 'firstChild', { get() { return el.childNodes[0] || null; } });
    Object.defineProperty(el, 'classList', { get() { return classListOf(el); } });
    if (el.tagName === 'VIDEO') {
      el.muted = false; el.paused = true; el.currentTime = 0; el.playbackRate = 1;
      el.readyState = 4; el.videoWidth = 1280; el.videoHeight = 720; el.error = null;
      el.disableRemotePlayback = false;
      el.srcObject = null;
      el._q = { totalVideoFrames: 0, droppedVideoFrames: 0 };
      el.buffered = {
        get length() { return !el.classList.contains('rtc') && env.compat()?.player?.ms && env.appended ? 1 : 0; },
        start() { return env.bufStart; },
        end() { return env.compat()?.player?.ms ? env.compat().player.time / 1e6 : 0; },
      };
      el.getVideoPlaybackQuality = () => {
        el._q.totalVideoFrames = el.classList.contains('rtc') ? env.rtcFrames : env.videoFrames;
        return el._q;
      };
    }
    return el;
  };
  env.matches = (el, sel) => sel.split(',').some((raw) => {
    const s = raw.trim();
    if (!s) return false;
    const m = /^([a-z0-9]+)?(?:\.([a-z0-9_-]+))?$/i.exec(s);
    if (!m) return false;
    if (m[1] && el.tagName.toLowerCase() !== m[1].toLowerCase()) return false;
    if (m[2] && !el.classList.contains(m[2])) return false;
    return true;
  });
  env.walk = (node) => {
    const out = [];
    const visit = (n) => {
      for (const c of n.children || []) {
        if (c.nodeType === 1) out.push(c);
        visit(c);
      }
    };
    visit(node);
    return out;
  };
  const root = makeElement('div');
  root.id = 'app';
  env.root = root;
  const document = {
    title: '', hidden: false, activeElement: null,
    documentElement: makeElement('html'),
    body: makeElement('body'),
    getElementById(id) { return id === 'app' ? root : null; },
    createElement(tag) { return makeElement(tag); },
    createTextNode(text) { return makeText(text); },
    addEventListener(type, fn) { (document._listeners[type] = document._listeners[type] || []).push(fn); },
    removeEventListener(type, fn) { const l = document._listeners[type] || []; const i = l.indexOf(fn); if (i >= 0) l.splice(i, 1); },
    _listeners: {},
    querySelector(sel) { return env.walk(root).find((x) => env.matches(x, sel)) || null; },
    querySelectorAll(sel) { return env.walk(root).filter((x) => env.matches(x, sel)); },
  };
  document.activeElement = document.body;
  env.document = document;
  env.video = () => env.walk(root).find((x) => x.tagName === 'VIDEO' && !x.classList.contains('rtc')) || null;
  env.rtcVideo = () => env.walk(root).find((x) => x.tagName === 'VIDEO' && x.classList.contains('rtc')) || null;
  env.nodeCount = () => {
    let n = 0;
    const visit = (x) => { n++; for (const c of x.childNodes || []) if (c.nodeType === 1) visit(c); };
    visit(root);
    return n;
  };
  env.listenerCount = () => {
    let n = 0;
    const count = (obj) => { for (const l of Object.values(obj._listeners || {})) n += l.length; };
    count(document);
    count(sandbox);
    for (const x of env.walk(root)) count(x);
    return n;
  };

  const sandbox = {
    console,
    performance: { now: () => nowMs },
    navigator: { languages: ['en'], language: 'en', userAgent: 'Mozilla/5.0 (X11; Linux x86_64) Gecko/20100101 Firefox/57.0' },
    document,
    localStorage: {
      _m: new Map(),
      getItem(k) { return this._m.has(k) ? this._m.get(k) : null; },
      setItem(k, v) { this._m.set(k, String(v)); },
      removeItem(k) { this._m.delete(k); },
    },
    location: { origin: 'https://example.test', pathname: '/compat.html', replace() {} },
    history: { pushState() {} },
    alert() {}, confirm() { return true; },
    addEventListener(type, fn) { (sandbox._listeners[type] = sandbox._listeners[type] || []).push(fn); },
    removeEventListener(type, fn) { const l = sandbox._listeners[type] || []; const i = l.indexOf(fn); if (i >= 0) l.splice(i, 1); },
    _listeners: {},
    setTimeout(fn, ms) { return addTimer(fn, ms, 0); },
    clearTimeout(id) { timers.delete(id); },
    setInterval(fn, ms) { return addTimer(fn, ms, ms); },
    clearInterval(id) { timers.delete(id); },
    requestAnimationFrame() { return 0; },
    cancelAnimationFrame() {},
    OffscreenCanvas: class { constructor() {} },
    URL: { createObjectURL() { return 'blob:' + (++env.urls || (env.urls = 1)); }, revokeObjectURL() {} },
    XMLHttpRequest: function FakeXHR() { this.readyState = 0; this.status = 0; this.responseText = ''; this.timeout = 0; },
  };
  sandbox.XMLHttpRequest.prototype.open = function (m, u) { this.method = m; this.url = u; };
  sandbox.XMLHttpRequest.prototype.setRequestHeader = function () {};
  sandbox.XMLHttpRequest.prototype.send = function () {
    let res;
    if (this.method === 'GET' && this.url === 'i18n.js') res = { status: 200, body: i18nSource };
    else if (this.method === 'GET' && this.url === 'api/me') res = { status: 200, body: JSON.stringify({ host: { name: 'Soak Host' }, busy: null }) };
    else if (this.method === 'GET' && this.url === 'api/apps') res = { status: 200, body: JSON.stringify([{ id: 'app1', title: 'Soak App' }]) };
    else res = { status: 404, body: '' };
    this.status = res.status; this.responseText = res.body; this.readyState = 4;
    if (this.onload) this.onload({});
  };
  sandbox.WebSocket = function FakeWebSocket(url) {
    this.url = url; this.readyState = 0; this.binaryType = ''; this._id = ++env.openedSockets;
    this.onopen = this.onmessage = this.onclose = null;
    env.currentSocket = this;
    addTimer(() => { if (this.readyState === 0) env.openSocket(this); }, 20, 0);
  };
  sandbox.WebSocket.prototype.send = function (data) {
    if (typeof data !== 'string' || this.readyState !== 1) return;
    const t = data.slice(0, 24);
    if (t.startsWith('{"t":"ping"')) {
      env.pings++;
      const m = JSON.parse(data);
      if (typeof this.onmessage === 'function') this.onmessage({ data: JSON.stringify({ t: 'pong', id: m.id }) });
    } else if (data.startsWith('{"t":"idr"')) {
      env.idrs++;
      env.wantKey = true;
    }
  };
  sandbox.WebSocket.prototype.close = function () { this.readyState = 3; };
  env.openSocket = (ws) => {
    if (ws.readyState !== 0) return;
    ws.readyState = 1;
    if (typeof ws.onopen === 'function') ws.onopen();
  };

  if (env.mse !== false) {
    sandbox.MediaSource = function FakeMediaSource() {
      this.readyState = 'closed';
      this.listeners = {};
    };
    sandbox.MediaSource.isTypeSupported = (type) => /avc1\.(4d402a|64002a)/i.test(type);
    sandbox.MediaSource.prototype.addEventListener = function (type, fn) {
      (this.listeners[type] = this.listeners[type] || []).push(fn);
      if (type === 'sourceopen') {
        this.readyState = 'open';
        env.bufStart = 0;
        env.appended = false;
        const v = env.video();
        if (v) { v.currentTime = 0; v.paused = true; }
        fn({ type: 'sourceopen' });
      }
    };
    sandbox.MediaSource.prototype.addSourceBuffer = function () {
      const sb = {
        mode: 'segments', updating: false, listeners: {},
        addEventListener(t, f) { (this.listeners[t] = this.listeners[t] || []).push(f); },
        appendBuffer(data) {
          env.appends++;
          env.appended = true;
        },
        remove(from, to) {
          env.sbRemoved++;
          if (to > env.bufStart) env.bufStart = to;
        },
      };
      env.currentSb = sb;
      return sb;
    };
  }
  sandbox.RTCPeerConnection = function FakePC() {
    this.connectionState = 'new';
    this.iceConnectionState = 'new';
    this.remoteDescription = null;
    this.localDescription = null;
    this.onicecandidate = this.ontrack = this.ondatachannel = this.onconnectionstatechange = this.oniceconnectionstatechange = null;
    env.lastPc = this;
  };
  sandbox.RTCPeerConnection.prototype = {
    ontrack: null,
    setRemoteDescription() { this.remoteDescription = { type: 'offer' }; return Promise.resolve(); },
    createAnswer() { return Promise.resolve({ type: 'answer', sdp: OFFER }); },
    setLocalDescription() { this.localDescription = { type: 'answer', sdp: OFFER }; return Promise.resolve(); },
    addIceCandidate() { return Promise.resolve(); },
    getStats() {
      env.rtcStat = env.rtcStat || { type: 'inbound-rtp', kind: 'video', id: 'v', framesDecoded: 0, framesDropped: 0, timestamp: 0 };
      env.rtcStat.framesDecoded = env.rtcFrames;
      env.rtcStat.timestamp = nowMs;
      return Promise.resolve(new Map([['v', env.rtcStat]]));
    },
    close() { this.connectionState = 'closed'; },
  };
  sandbox.MediaStream = function MediaStream() { this.tracks = []; };
  sandbox.MediaStream.prototype.addTrack = function (t) { this.tracks.push(t); };

  const audioL = new Float32Array(4096);
  const audioR = new Float32Array(4096);
  sandbox.AudioContext = function FakeAudioContext() {
    this.state = 'running';
    this.destination = {};
    const ctx = this;
    Object.defineProperty(ctx, 'currentTime', { get: () => nowMs / 1000 });
    ctx.listener = {};
  };
  sandbox.AudioContext.prototype = {
    resume() { this.state = 'running'; return Promise.resolve(); },
    suspend() { this.state = 'suspended'; return Promise.resolve(); },
    close() { this.state = 'closed'; return Promise.resolve(); },
    createBuffer(channels, n) {
      env.audioBuffers++;
      return { length: n, getChannelData(c) { return c === 0 ? audioL : audioR; } };
    },
    createBufferSource() {
      return { buffer: null, connect() {}, start() {}, noteOn() {} };
    },
  };
  sandbox.window = sandbox;
  env.sandbox = sandbox;
  env.load = () => vm.runInNewContext('delete Array.prototype.at;\n' + compatSrc, sandbox, { filename: 'compat.js' });
  env.advance = (ms) => {
    const target = nowMs + ms;
    let guard = 0;
    for (;;) {
      let next = null;
      for (const t of timers.values()) {
        if (t.at <= target && (!next || t.at < next.at || (t.at === next.at && t.id < next.id))) next = t;
      }
      if (!next) break;
      if (++guard > 50000) throw new Error('timer loop');
      nowMs = next.at;
      if (next.every) {
        next.at += next.every;
        next.fn();
      } else {
        timers.delete(next.id);
        next.fn();
      }
    }
    nowMs = target;
  };
  env.compat = () => sandbox.vipleCompat;
  env.maxCompatTimers = 0;
  env.maxListeners = 0;
  env.maxNodes = 0;
  return env;
}

function videoPacket(frame, pts, key) {
  const body = key
    ? [0, 0, 0, 1, 0x67, 0x4d, 0x40, 0x2a, 0xab, 0xcd, 0, 0, 0, 1, 0x68, 0xee, 0x3c, 0x80, 0, 0, 0, 1, 0x65, 0x88, 0x84, 0x21, 0, 1]
    : [0, 0, 0, 1, 0x41, 0x88, 0x84, 0x21, 0, 1];
  const buf = new ArrayBuffer(16 + body.length);
  const v = new DataView(buf);
  v.setUint8(0, 1);
  v.setUint8(1, key ? 1 : 0);
  v.setUint32(4, frame, true);
  v.setUint32(8, pts, true);
  v.setUint32(12, 0, true);
  new Uint8Array(buf, 16).set(body);
  return buf;
}
function audioPacket() {
  const buf = new ArrayBuffer(8 + 16);
  const v = new DataView(buf);
  v.setUint8(0, 4);
  const b = new Uint8Array(buf);
  b.set([0x10, 0x20, 0x30, 0x40, 0x50, 0x60, 0x70, 0x80], 8);
  return buf;
}

function snapshot(env) {
  const c = env.compat();
  if (!c) throw new Error('compat not streaming');
  return {
    via: c.via,
    keys: c.player.keys.length,
    queue: c.player.queue.length,
    jumps: c.player.jumps.length,
    rtcEarly: c.rtc.early.length,
    rtcPending: c.rtc.pendingIce.length,
    rtcPc: c.rtc.pc ? 1 : 0,
    rtcActive: !!c.rtc.active,
    rtcAttached: !!c.rtc.attached,
    timers: env.timers.size,
    listeners: env.listenerCount(),
    nodes: env.nodeCount(),
    socket: !!env.currentSocket && env.currentSocket.readyState === 1 ? 1 : 0,
    soundWait: c.sound.wait.length,
  };
}

function advanceVideos(env, dt) {
  const c = env.compat();
  if (!c) return;
  const player = c.player;
  const video = env.video();
  if (video && player.ms && !video.paused) {
    const end = player.time / 1e6;
    const next = Math.min(end, video.currentTime + (dt / 1000) * (video.playbackRate || 1));
    if (next > video.currentTime) {
      video.currentTime = next;
      env.videoFrames++;
    }
  }
  const rv = env.rtcVideo();
  if (rv && c.rtc.attached && !rv.paused) {
    rv.currentTime += dt / 1000;
    env.rtcFrames++;
  }
}

async function stepFrame(env, dt = 1000 / 60, send = true) {
  env.advance(dt);
  advanceVideos(env, dt);
  const ws = env.currentSocket;
  if (send && ws && ws.readyState === 1 && typeof ws.onmessage === 'function') {
    const n = env.frameNo++;
    const key = env.wantKey || n % 120 === 0;
    if (key) env.wantKey = false;
    const pts = env.pts;
    env.pts = (env.pts + 16667) >>> 0;
    ws.onmessage({ data: videoPacket(n, pts, key) });
    env.audioAcc += dt;
    while (env.audioAcc >= 40) {
      env.audioAcc -= 40;
      ws.onmessage({ data: audioPacket() });
      env.audioSeq++;
    }
  }
  if (c_via(env) === 'rtc') await flush();
}
const c_via = (env) => env.compat()?.via;

async function waitFor(env, cond, maxMs = 5000, dt = 1000 / 60) {
  for (let waited = 0; waited < maxMs; waited += dt) {
    if (cond()) return true;
    await stepFrame(env, dt, env.currentSocket?.readyState === 1 && typeof env.currentSocket?.onmessage === 'function');
  }
  return cond();
}

async function reconnectAndSwitch(env) {
  // 1) 斷線：目前的 WebSocket 關掉，閘道會退到等待，瀏覽器退到 WebSocket/MSE
  const ws = env.currentSocket;
  assert.ok(ws && ws.readyState === 1, '應該連著才斷線');
  ws.readyState = 3;
  if (typeof ws.onclose === 'function') ws.onclose({ code: 1006 });
  env.wantKey = true;
  await waitFor(env, () => {
    const s = env.currentSocket;
    return s && s.readyState === 1 && typeof s.onmessage === 'function' && s._id > ws._id;
  }, 3000, 50);
  // 新連線第一張要關鍵幀，讓 MSE 重新開起來
  await waitFor(env, () => env.compat().player.ms && env.compat().player.started && env.compat().via === 'ws', 4000, 1000 / 60);

  // 2) 切到 WebRTC：offer → 建立 pc → attach track → 兩個 tick 後 promote
  env.currentSocket.onmessage({ data: JSON.stringify({ t: 'offer', sdp: OFFER }) });
  await flush();
  const pc = env.lastPc;
  assert.ok(pc, '要建立 WebRTC 連線');
  pc.ontrack({ track: { kind: 'video' }, streams: [] });
  const rv = env.rtcVideo();
  assert.ok(rv && rv.srcObject, 'WebRTC 影像軌要掛上');
  await waitFor(env, () => env.compat().via === 'rtc', 3000, 150);
  assert.equal(env.compat().via, 'rtc');
  // 在直連多跑一下，讓 getStats 與每秒回報也走過
  for (let i = 0; i < 120; i++) await stepFrame(env, 1000 / 60);
  // 3) 閘道說直連收了：切回 WebSocket/MSE
  env.currentSocket.onmessage({ data: JSON.stringify({ t: 'rtcoff' }) });
  env.wantKey = true;
  await waitFor(env, () => env.compat().via === 'ws' && env.compat().player.ms && env.compat().player.started, 4000, 1000 / 60);
  assert.equal(env.compat().via, 'ws');
}

const t0 = Date.now();
const env = makeEnv();
env.load();
const poster = env.root.querySelector('.poster');
assert.ok(poster, '要有清單');
poster.click();
env.advance(100);
const ws0 = env.currentSocket;
assert.ok(ws0 && ws0.readyState === 1, '第一個 WebSocket 要連上');
ws0.onmessage({ data: JSON.stringify({ t: 'video', w: 1280, h: 720, fps: 60, codec: 'avc1.4d402a' }) });
let warm = null;
let events = 0;
let nextEvent = EVENT_EVERY;
const targetFrames = TOTAL_FRAMES + 1;
const steady = () => {
  const c = env.compat();
  return c.via === 'ws' && c.player.started && c.player.keys.length === 2 && c.sound.wait.length === 0 && !!env.currentSocket && env.currentSocket.readyState === 1;
};
for (;;) {
  await stepFrame(env, 1000 / 60, true);
  if (!warm && env.frameNo >= 3601 && steady()) warm = snapshot(env); // 開場一分鐘後對照
  if (env.frameNo >= nextEvent && events < 9) {
    nextEvent += EVENT_EVERY;
    await reconnectAndSwitch(env);
    events++;
  }
  if (env.frameNo >= targetFrames && steady()) break;
}
// 最後一次事件可能在 180 分鐘邊界；等一次性的喚醒計時器過去，再對齊到同樣的相位
for (let i = 0; i < 200; i++) await stepFrame(env, 1000 / 60);
for (let guard = 0; guard < 500 && !steady(); guard++) await stepFrame(env, 1000 / 60);
assert.ok(steady(), '最後要回到播放中的 MSE');
const last = snapshot(env);
const summary = {
  seconds: (Date.now() - t0) / 1000,
  frames: env.frameNo,
  audio: env.audioSeq,
  events,
  warm,
  last,
};
assert.equal(events, 9);
assert.equal(warm.via, 'ws');
assert.equal(last.via, 'ws');
assert.equal(last.queue, 0);
assert.equal(last.rtcPc, 0);
assert.equal(last.rtcActive, false);
assert.equal(last.rtcAttached, false);
assert.equal(last.rtcEarly, 0);
assert.equal(last.rtcPending, 0);
assert.equal(last.keys, warm.keys, '關鍵幀追蹤數前後相同');
assert.equal(last.queue, warm.queue, 'MSE 佇列前後相同');
assert.equal(last.jumps, warm.jumps, '跳轉紀錄前後相同');
assert.equal(last.soundWait, warm.soundWait, '聲音佇列前後相同');
assert.ok(last.keys <= 2, `keys ${last.keys}`);
assert.equal(last.nodes, warm.nodes, 'DOM 節點數不可以隨時間增加');
assert.equal(last.listeners, warm.listeners, '事件監聽數不可以隨時間增加');
assert.equal(last.timers, warm.timers, '計時器數不可以隨時間增加');
assert.ok(summary.seconds < 30, `real time ${summary.seconds}s`);

// ── worker 這邊的影像／聲音管線：每秒 60 張、Opus 解碼、每 20 分鐘重連一次 ──
const { VideoPipe } = await import('../../../src_assets/common/assets/browser/video.js');
const { AudioPipe } = await import('../../../src_assets/common/assets/browser/audio-pipe.js');
let mnow = 1000;
Object.defineProperty(globalThis, 'performance', { value: { now: () => mnow }, configurable: true });
globalThis.self = globalThis;
let rafFn = null;
globalThis.requestAnimationFrame = (f) => { rafFn = f; return 1; };
globalThis.cancelAnimationFrame = () => {};
globalThis.setInterval = () => 1;
globalThis.clearInterval = () => {};
globalThis.OffscreenCanvas = class {};
globalThis.EncodedVideoChunk = class { constructor(o) { Object.assign(this, o); } };
let videoOpen = 0;
globalThis.VideoDecoder = class {
  constructor(cb) { this.cb = cb; this.state = 'configured'; this.decodeQueueSize = 0; }
  configure() {}
  decode(c) {
    const f = { timestamp: c.timestamp, displayWidth: 1280, displayHeight: 720, closed: false, close() { if (!this.closed) { this.closed = true; videoOpen--; } } };
    videoOpen++;
    this.cb.output(f);
  }
  close() { this.state = 'closed'; }
};
globalThis.EncodedAudioChunk = class { constructor(o) { Object.assign(this, o); } };
let audioDecoded = 0;
globalThis.AudioDecoder = class {
  static isConfigSupported = async () => ({ supported: true });
  constructor(cb) { this.cb = cb; this.state = 'configured'; }
  configure() {}
  decode(c) {
    const ts = c.timestamp;
    this.cb.output({
      numberOfFrames: 480, numberOfChannels: 2, timestamp: ts,
      copyTo() {}, close() {},
    });
    audioDecoded++;
  }
  close() { this.state = 'closed'; }
};
const vp = new VideoPipe({
  requestKey() {}, onFirst() {}, onSize() {}, onCanvasLost() {}, onBlendOff() {}, onNoRtpTime() {}, onFatal() {}, onEvent() {},
});
vp.attach({ width: 0, height: 0, getContext: () => ({ drawImage() {} }) }, false);
vp.configure({ via: 'ws', fps: 60, codec: 'avc1', w: 1280, h: 720 });
const ap = new AudioPipe(() => {}, () => {}, () => {});
const audioPort = { postMessage() {}, close() {} };
ap.setPort(audioPort);
ap.setEnabled(true);
const vb = new ArrayBuffer(16 + 24);
const vu = new Uint8Array(vb);
const vdv = new DataView(vb);
vu[0] = 1;
vu.set([0, 0, 0, 1, 0x41, 0, 0, 16, 0xaa, 0xbb, 0xcc, 0xdd, 1, 2, 3, 4, 5, 6, 7], 16);
const ab = new ArrayBuffer(12);
const au = new Uint8Array(ab);
const adv = new DataView(ab);
au[0] = 2; au[1] = 1;
au.set([1, 2, 3, 4], 8);
let audioAccM = 0;
let audioSeqM = 0;
const mSnap = () => ({
  ready: vp.ready.length,
  motions: vp.motions.size,
  arrival: vp.arrival.size,
  gaps: vp.gaps.length,
  errors: vp.errors.length,
  trials: vp.trials ? vp.trials.length : 0,
  spare: vp.spare.length,
  playSteps: vp.play.steps.length,
  audioWait: ap.wait.size,
  audioMeta: ap.meta.size,
  audioFreeWait: ap.freeWait.length,
  audioFreeMeta: ap.freeMeta.length,
  videoOpen,
});
let mwarm = null;
let mlast = null;
let mEvents = 0;
for (let i = 0; i <= TOTAL_FRAMES; i++) {
  mnow += 1000 / 60;
  if (rafFn) { const f = rafFn; rafFn = null; f(mnow); }
  if (i === 3600 || i === TOTAL_FRAMES) {
    // 同樣在螢幕更新之後、下一張之前
    const s = mSnap();
    if (i === 3600) mwarm = s; else mlast = s;
    if (i === TOTAL_FRAMES) break;
  }
  if (i > 0 && i % 72000 === 0) { vp.relink(); ap.relink(); mEvents++; }
  const key = i % 120 === 0;
  vdv.setUint8(1, key ? 1 : 0);
  vdv.setUint32(4, i, true);
  vdv.setUint32(8, i * 16667, true);
  vdv.setUint32(12, Math.round(mnow), true);
  vp.packet(vb);
  audioAccM += 1000 / 60;
  while (audioAccM >= 40) {
    audioAccM -= 40;
    adv.setUint16(2, ++audioSeqM & 0xffff, true);
    adv.setUint32(4, audioSeqM * 10, true);
    ap.packet(ab);
  }
}
assert.equal(mEvents, 8);
assert.deepEqual(mlast, mwarm, 'worker 管線的物件數與佇列前後相同');
assert.equal(mlast.ready, 0);
assert.equal(mlast.arrival, 0);
assert.equal(mlast.videoOpen, 0, '每一張影像都要 close');
assert.equal(vp.count.received, TOTAL_FRAMES);
assert.ok(vp.count.decoded > TOTAL_FRAMES * 0.9, `decoded ${vp.count.decoded}`);
assert.ok(audioDecoded > 200000, `audio decoded ${audioDecoded}`);
vp.dispose();
ap.dispose();
assert.equal(videoOpen, 0);
const totalSec = (Date.now() - t0) / 1000;
assert.ok(totalSec < 30, `real time ${totalSec}s`);
console.log(`soak three hours: ok (${totalSec.toFixed(2)} s, ${events} reconnect+switch events, ${mEvents} worker relinks)`);
