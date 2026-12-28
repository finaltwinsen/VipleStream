// WebRTC 的畫面怎麼進到 worker（rtc.js、video.js），以及手機切到背景再回來（video.js、link.js）。瀏覽器的東西全部用假的：
//   node test_rtc_worker.mjs
import assert from 'node:assert/strict';

// ── 假的瀏覽器 ──
let now = 1000;
const timers = [];
let timerId = 0;
const addTimer = (f, ms, every) => {
  timers.push({ id: ++timerId, at: now + (ms || 0), f, every });
  return timerId;
};
globalThis.setTimeout = (f, ms) => addTimer(f, ms, 0);
globalThis.setInterval = (f, ms) => addTimer(f, ms, ms);
globalThis.clearTimeout = globalThis.clearInterval = (id) => {
  const i = timers.findIndex((t) => t.id === id);
  if (i >= 0) timers.splice(i, 1);
};
Object.defineProperty(globalThis, 'performance', { value: { now: () => now }, configurable: true });
globalThis.self = globalThis;
globalThis.requestAnimationFrame = (f) => addTimer(f, 16, 0);
const settle = async () => {
  for (let i = 0; i < 20; i++) await Promise.resolve();
};
const pass = async (ms) => {
  const end = now + ms;
  for (;;) {
    timers.sort((a, b) => a.at - b.at);
    if (!timers.length || timers[0].at > end) break;
    const t = timers.shift();
    now = Math.max(now, t.at);
    if (t.every) timers.push({ ...t, at: now + t.every });
    t.f();
    await settle();
  }
  now = end;
};

let done = 0;
const test = async (name, f) => {
  await f();
  timers.length = 0;
  done++;
  console.log('ok   ' + name);
};

const { Rtc, bufferEarly, directRtc, lowLatency, rtcMode, statsDelta } = await import('../../../src_assets/common/assets/browser/rtc.js');
const { Link, LostTime } = await import('../../../src_assets/common/assets/browser/link.js');
const { VideoPipe } = await import('../../../src_assets/common/assets/browser/video.js');

// ── 純判斷 ──
await test('where the frames can be read', () => {
  const pc = { RTCPeerConnection: class {} };
  assert.equal(rtcMode({ ...pc, MediaStreamTrackProcessor: class {} }, null), '1');
  assert.equal(rtcMode({ ...pc, MediaStreamTrackProcessor: class {} }, { track: true }), '1');
  assert.equal(rtcMode(pc, { track: true }), 'worker');
  assert.equal(rtcMode(pc, { track: false }), '0');
  assert.equal(rtcMode(pc, null), '0');
  assert.equal(rtcMode({}, { track: true }), '0');
  assert.equal(directRtc({ RTCPeerConnection: class {}, MediaStream: class {} }), true);
  assert.equal(directRtc({ RTCPeerConnection: class {} }), false);
  assert.equal(directRtc({ MediaStream: class {} }), false);
  assert.equal(directRtc(null), false);
});

await test('latency hints', () => {
  const both = { jitterBufferTarget: null, playoutDelayHint: null };
  lowLatency(both);
  assert.deepEqual(both, { jitterBufferTarget: 0, playoutDelayHint: null });
  const old = { playoutDelayHint: null };
  lowLatency(old);
  assert.equal(old.playoutDelayHint, 0);
  const none = {};
  lowLatency(none);
  assert.deepEqual(none, {});
  lowLatency({ get jitterBufferTarget() { return null; }, set jitterBufferTarget(_) { throw new RangeError(); } });
});

await test('statistics with every field, and with fields missing', () => {
  const a = { timestamp: 1000, packetsReceived: 100, packetsLost: 0, bytesReceived: 0, framesDecoded: 10, totalDecodeTime: 0.1, jitterBufferDelay: 1, jitterBufferEmittedCount: 10 };
  const b = { timestamp: 2000, packetsReceived: 190, packetsLost: 10, bytesReceived: 125000, framesDecoded: 20, totalDecodeTime: 0.15, jitterBufferDelay: 1.2, jitterBufferEmittedCount: 20 };
  const s = statsDelta(a, b, 12.4);
  assert.equal(s.loss, 100);
  assert.equal(s.rtt, 12);
  assert.equal(s.jb, 20);
  assert.equal(s.kbps, 1000);
  assert.ok(Math.abs(s.decodeMs - 5) < 1e-6);
  assert.deepEqual([s.frames, s.got, s.lost, Math.round(s.waited), s.emitted], [20, 90, 10, 200, 10]);
  assert.deepEqual(statsDelta({ timestamp: 1000 }, { timestamp: 2000 }, undefined), 
    { loss: 0, rtt: 0, jb: 0, kbps: 0, decodeMs: 0, frames: 0, got: 0, lost: 0, waited: 0, emitted: 0 });
  // 只缺一個欄位也不可以變成 NaN
  for (const k of Object.keys(a)) {
    const { [k]: _, ...less } = b;
    for (const v of Object.values(statsDelta(a, less, 1))) assert.ok(Number.isFinite(v), k);
  }
});

await test('early messages keep ICE candidates when an offer arrives', () => {
  const iceA = { t: 'ice', c: 'candidate:1 1 udp 1 192.0.2.1 1000 typ host', mid: '0' };
  const iceB = { t: 'ice', c: 'candidate:2 1 udp 1 198.51.100.1 1001 typ srflx', mid: '0' };
  const old = { t: 'offer', sdp: 'old' };
  const fresh = { t: 'offer', sdp: 'new' };
  assert.deepEqual(bufferEarly(bufferEarly(bufferEarly(bufferEarly([], iceA), old), iceB), fresh), [iceA, iceB, fresh]);
  assert.deepEqual(bufferEarly([iceA], { t: 'pong', id: 1 }), [iceA, { t: 'pong', id: 1 }]);
});

// ── 把軌交給 worker ──
let lastPc;
globalThis.RTCPeerConnection = class {
  constructor() {
    lastPc = this;
    this.connectionState = 'new';
    this.added = [];
  }
  async setRemoteDescription() {
    this.remoteDescription = {};
    this.ontrack({ track: { kind: 'video' }, receiver: { getStats: async () => new Map() } });
  }
  async createAnswer() {
    if (this.closed) throw new Error('closed');
    return {};
  }
  async setLocalDescription() {
    this.localDescription = { sdp: 'v=0' };
  }
  async addIceCandidate(c) {
    this.added.push(c);
  }
  close() {
    this.closed = true;
  }
};
const rtcWith = (mode, extra = {}) => {
  const got = { sent: [], tracks: [], ends: 0, readable: 0, events: [] };
  const rtc = new Rtc({
    send: (m) => got.sent.push(m), onReadable: () => got.readable++, onTrack: (t, id) => got.tracks.push(id), onTrackEnd: () => got.ends++,
    onAudio() {}, onStats() {}, onEvent: (e) => got.events.push(e), onStep() {}, ...extra,
  });
  rtc.mode = mode;
  return { rtc, got };
};

await test('the track goes to the worker and is ended with the connection', async () => {
  const { rtc, got } = rtcWith('worker');
  await rtc.offer('v=0');
  assert.deepEqual(got.tracks, [1]);
  assert.equal(got.readable, 0);
  assert.deepEqual(got.sent, [{ t: 'answer', sdp: 'v=0' }]);
  await rtc.offer('v=0'); // 閘道過一陣子又試一次：舊的要先收掉
  assert.deepEqual(got.tracks, [1, 2]);
  assert.equal(got.ends, 1);
  rtc.trackFailed(1, 'late'); // 舊的那條晚到的失敗不算
  assert.ok(rtc.pc);
  rtc.close();
  rtc.close();
  assert.equal(got.ends, 2);
});

await test('direct mode hands the track to the page and ends it with the connection', async () => {
  const got = { sent: [], tracks: [], readable: 0, ends: 0, direct: 0, directEnd: 0 };
  const rtc = new Rtc({
    send: (m) => got.sent.push(m), onReadable: () => got.readable++, onTrack: (t, id) => got.tracks.push(id), onTrackEnd: () => got.ends++,
    onDirectTrack: (t) => got.direct++, onDirectEnd: () => got.directEnd++,
    onAudio() {}, onStats() {}, onEvent() {}, onStep() {},
  });
  rtc.mode = '1';
  rtc.direct = true;
  await rtc.offer('v=0');
  assert.equal(got.direct, 1);
  assert.equal(got.tracks.length, 0);
  assert.equal(got.readable, 0);
  assert.deepEqual(got.sent, [{ t: 'answer', sdp: 'v=0' }]);
  rtc.close();
  assert.equal(got.directEnd, 1);
  rtc.close();
  assert.equal(got.directEnd, 1); // 只收一次
});

await test('ICE candidates received before the offer are added to the new connection', async () => {
  const { rtc, got } = rtcWith('worker');
  const ice = { c: 'candidate:1 1 udp 2122260223 192.0.2.7 40000 typ host', mid: '0' };
  rtc.ice(ice);
  await rtc.offer('v=0');
  assert.deepEqual(lastPc.added, [{ candidate: ice.c, sdpMid: '0' }]);
  assert.deepEqual(got.sent, [{ t: 'answer', sdp: 'v=0' }]);
  // 已經有舊 pc 時的新 offer 不沿用舊的候選
  rtc.close();
  const fresh = rtcWith('worker').rtc;
  await fresh.offer('v=0');
  fresh.close();
  assert.deepEqual(lastPc.added, []);
});

await test('a late old offer does not take the new connection candidates', async () => {
  const Real = globalThis.RTCPeerConnection;
  const pcs = [];
  const waits = [];
  globalThis.RTCPeerConnection = class {
    constructor() {
      this.added = [];
      this.closed = false;
      this.connectionState = 'new';
      pcs.push(this);
    }
    setRemoteDescription() {
      return new Promise((resolve) => waits.push(resolve));
    }
    async createAnswer() {
      return {};
    }
    async setLocalDescription() {
      this.localDescription = { sdp: 'local' + pcs.indexOf(this) };
    }
    async addIceCandidate(c) {
      this.added.push(c);
    }
    getReceivers() {
      return [];
    }
    close() {
      this.closed = true;
    }
  };
  try {
    const { rtc, got } = rtcWith('worker');
    const first = rtc.offer('v=0');
    const second = rtc.offer('v=0');
    const ice = { c: 'candidate:3 1 udp 2122260223 192.0.2.9 40000 typ host', mid: '0' };
    rtc.ice(ice);
    assert.equal(pcs.length, 2);
    assert.equal(waits.length, 2);
    waits[0](); // 舊 offer 先回來
    await first;
    waits[1]();
    await second;
    assert.deepEqual(got.sent, [{ t: 'answer', sdp: 'local1' }]);
    assert.deepEqual(pcs[1].added, [{ candidate: ice.c, sdpMid: '0' }], '候選要留給新的連線');
    assert.equal(pcs[0].added.length, 0, '舊的連線不可以拿走');
    rtc.close();
  } finally {
    globalThis.RTCPeerConnection = Real;
  }
});

await test('Chrome keeps reading on the page', async () => {
  let buffer = 0;
  globalThis.MediaStreamTrackProcessor = class {
    constructor(o) {
      buffer = o.maxBufferSize;
    }
    readable = {};
  };
  const { rtc, got } = rtcWith('1');
  await rtc.offer('v=0');
  assert.equal(got.readable, 1);
  assert.ok(buffer > 1, 'a batch decoded at once is not overwritten');
  assert.deepEqual(got.tracks, []);
  rtc.close();
  assert.equal(got.ends, 0);
  delete globalThis.MediaStreamTrackProcessor;
});

await test('the answer declares motion only when the video transform is installed', async () => {
  let receiver = null;
  const on = rtcWith('worker', { onMotion: (r) => { receiver = r; r.transform = {}; return true; } });
  await on.rtc.offer('v=0');
  assert.ok(receiver && receiver.transform);
  assert.deepEqual(on.got.sent.at(-1), { t: 'answer', sdp: 'v=0', motionRtp: true });
  on.rtc.close();
  assert.equal(on.rtc.videoMotion, false);
  const no = rtcWith('worker', { onMotion: () => false });
  await no.rtc.offer('v=0');
  assert.deepEqual(no.got.sent.at(-1), { t: 'answer', sdp: 'v=0' });
  const failed = rtcWith('worker', { onMotion: () => { throw new TypeError('no'); } });
  await failed.rtc.offer('v=0');
  assert.deepEqual(failed.got.sent.at(-1), { t: 'answer', sdp: 'v=0' });
  assert.equal(failed.rtc.videoMotion, false);
  failed.rtc.close();
  no.rtc.close();
});

await test('a track that cannot be transferred is refused once and for all', async () => {
  const { rtc, got } = rtcWith('worker', {
    onTrack() {
      throw Object.assign(new Error('x'), { name: 'DataCloneError' });
    },
  });
  await rtc.offer('v=0');
  assert.deepEqual(got.sent, [{ t: 'answer', sdp: '' }]); // 空的 answer：閘道不再試
  assert.deepEqual(got.events, ['rtc track-failed DataCloneError']);
  assert.ok(lastPc.closed);
  assert.equal(rtc.pc, null);
  const before = lastPc;
  await rtc.offer('v=0');
  assert.equal(lastPc, before);
  assert.equal(got.sent.length, 2);
});

await test('a worker that cannot open the track closes the connection', async () => {
  const { rtc, got } = rtcWith('worker');
  await rtc.offer('v=0');
  rtc.trackFailed(1, 'TypeError');
  assert.equal(rtc.pc, null);
  assert.equal(got.ends, 1);
  assert.deepEqual(got.sent.at(-1), { t: 'answer', sdp: '' });
});

// ── worker 這一邊：讀到畫面才換過去 ──
const decoders = [];
globalThis.VideoDecoder = class {
  constructor(cb) {
    this.cb = cb;
    this.state = 'unconfigured';
    this.decodeQueueSize = 0;
    this.chunks = [];
    decoders.push(this);
  }
  configure() {
    this.state = 'configured';
  }
  decode(c) {
    this.chunks.push(c);
    if (!this.mute) this.cb.output(frame(c.timestamp));
  }
  close() {
    this.state = 'closed';
  }
  fail(name) {
    this.state = 'closed';
    this.cb.error({ name });
  }
};
globalThis.EncodedVideoChunk = class {
  constructor(o) {
    Object.assign(this, o);
  }
};
let open = 0;
const frame = (timestamp) => {
  open++;
  return { timestamp, displayWidth: 1280, displayHeight: 720, close: () => open-- };
};
const packet = (n, key) => {
  const b = new ArrayBuffer(32);
  const v = new DataView(b);
  v.setUint8(0, 1);
  v.setUint8(1, key ? 1 : 0);
  v.setUint32(4, n, true);
  v.setUint32(8, n * 16667, true);
  return b;
};
/** 假的影像軌與處理器：由測試決定什麼時候有畫面 */
const fakeTrack = () => {
  const t = { stopped: false, stop: () => (t.stopped = true), feed: null, end: null };
  t.stream = new ReadableStream({
    start(c) {
      t.feed = (f) => c.enqueue(f);
      t.end = () => c.close();
    },
  });
  return t;
};
globalThis.MediaStreamTrackProcessor = class {
  constructor({ track }) {
    if (track.bad) throw new TypeError('ended');
    this.readable = track.stream;
  }
};
const pipe = () => {
  const got = { keys: 0, events: [], fatal: [], first: [], lost: 0 };
  const v = new VideoPipe({
    requestKey: () => got.keys++, onFirst: (via) => got.first.push(via), onSize() {}, onFatal: (c) => got.fatal.push(c),
    onEvent: (e) => got.events.push(e), onCanvasLost: () => got.lost++,
  });
  v.attach({ width: 0, height: 0, getContext: () => ({ drawImage() {} }) }, false);
  v.configure({ codec: 'avc1.64002a', w: 1280, h: 720, fps: 60, via: 'ws' });
  return { v, got };
};
/** 串流的讀取要過真正的微任務，多等幾輪 */
const flow = async () => {
  for (let i = 0; i < 10; i++) await settle();
};

await test('WebSocket keeps the picture until the first frame of the track', async () => {
  const { v } = pipe();
  const t = fakeTrack();
  v.packet(packet(0, true));
  assert.equal(v.openTrack(t), null);
  await flow();
  v.packet(packet(1));
  assert.equal(v.source, 'ws'); // 軌開了但沒有畫面：不換
  assert.equal(v.count.decoded, 2);
  t.feed(frame(1));
  await flow();
  assert.equal(v.source, 'rtc');
  v.packet(packet(2));
  assert.equal(v.count.decoded, 3); // 兩條同時有時以 WebRTC 為準
  v.endTrack();
  assert.ok(t.stopped);
  v.packet(packet(3, true));
  assert.equal(v.source, 'ws'); // 關掉之後馬上接手，不等 700 毫秒
  v.dispose();
  await pass(100);
  assert.equal(open, 0, 'every frame is closed');
});

await test('a track that ends by itself hands the picture back', async () => {
  const { v } = pipe();
  const t = fakeTrack();
  v.openTrack(t);
  t.feed(frame(1));
  await flow();
  t.end();
  await flow();
  v.packet(packet(5, true));
  assert.equal(v.source, 'ws');
  v.dispose();
  assert.ok(t.stopped);
});

await test('a track that cannot be opened reports why', () => {
  const { v } = pipe();
  const t = fakeTrack();
  t.bad = true;
  assert.equal(v.openTrack(t), 'TypeError');
  assert.ok(t.stopped);
  assert.equal(v.source, 'ws');
  v.dispose();
});

await test('a new track replaces the old one', async () => {
  const { v } = pipe();
  const a = fakeTrack();
  const b = fakeTrack();
  v.openTrack(a);
  v.openTrack(b);
  assert.ok(a.stopped);
  b.feed(frame(1));
  await flow();
  assert.equal(v.source, 'rtc');
  v.dispose();
});

await test('closing and disposing release stale state and timers', () => {
  const { rtc } = rtcWith('worker');
  for (let i = 0; i < 100; i++) rtc.ice({ c: `candidate:${i} 1 udp 1 127.0.0.1 1 typ host`, mid: '0' });
  assert.equal(rtc.pending.length, 64);
  const id = setInterval(() => {}, 100);
  rtc.timer = id;
  rtc.prev = { id: 'old' };
  rtc.close();
  assert.equal(rtc.prev, null);
  assert.equal(rtc.timer, 0);
  assert.ok(!timers.some((t) => t.id === id));
  assert.equal(rtc.pending.length, 0);

  const { v } = pipe();
  v.source = 'rtc';
  v.setHidden(true);
  v.setHidden(false);
  const wake = v.wakeTimer;
  assert.ok(wake);
  v.dispose();
  assert.equal(v.wakeTimer, 0);
  assert.ok(!timers.some((t) => t.id === wake));
});

// ── 切到背景再回來 ──
await test('decoder errors in the background do not change the decoder, and the picture comes back', async () => {
  const { v, got } = pipe();
  v.packet(packet(0, true));
  const count = decoders.length;
  v.setHidden(true);
  decoders.at(-1).fail('EncodingError');
  for (let i = 1; i < 20; i++) v.packet(packet(i, i % 5 === 0));
  assert.equal(decoders.length, count, 'no decoder is made in the background');
  assert.equal(got.keys, 0);
  assert.equal(v.accel, 0);
  assert.deepEqual(got.fatal, []);
  v.setHidden(false);
  assert.equal(got.keys, 1, 'a key frame is asked for at once');
  v.packet(packet(20, true));
  assert.equal(decoders.length, count + 1);
  assert.equal(v.count.decoded, 2);
  v.dispose();
});

await test('an error reported only after coming back also recovers', async () => {
  const { v, got } = pipe();
  v.packet(packet(0, true));
  v.setHidden(true);
  await pass(60000);
  v.setHidden(false);
  decoders.at(-1).fail('EncodingError');
  assert.equal(v.accel, 0);
  assert.equal(got.keys, 1);
  v.packet(packet(1, true));
  assert.equal(v.count.decoded, 2);
  v.dispose();
});

await test('WebRTC: a key frame is asked for only when nothing is decoded after coming back', async () => {
  const { v, got } = pipe();
  const t = fakeTrack();
  v.openTrack(t);
  t.feed(frame(1));
  await flow();
  v.setHidden(true);
  v.setHidden(false);
  t.feed(frame(2));
  await flow();
  await pass(600);
  assert.equal(got.keys, 0);
  v.setHidden(true);
  v.setHidden(false);
  await pass(600);
  assert.equal(got.keys, 1);
  v.dispose();
});

// ── 連線 ──
const sockets = [];
globalThis.WebSocket = class {
  constructor() {
    this.readyState = 0;
    this.sent = [];
    this.bufferedAmount = 0;
    sockets.push(this);
  }
  open() {
    this.readyState = 1;
    this.onopen();
  }
  send(s) {
    this.sent.push(JSON.parse(s));
  }
  close() {
    this.readyState = 3;
  }
};
const link = () => {
  const states = [];
  const l = new Link('wss://x', { hello: () => ({ t: 'start' }), onJson() {}, onBinary() {}, onState: (s) => states.push(s) });
  l.start();
  sockets.at(-1).open();
  return { l, states };
};

await test('coming back to a dead socket reconnects in about three seconds', async () => {
  const { l, states } = link();
  sockets.at(-1).onmessage({ data: '{"t":"stats"}' });
  now += 60000; // 整個頁面被停住，計時器都沒有跑
  const count = sockets.length;
  l.retryNow();
  assert.equal(sockets.at(-1).sent.at(-1).t, 'ping');
  await pass(4500);
  assert.equal(states.find((s) => s.state === 'waiting').why, 'silent');
  assert.equal(sockets.length, count + 1);
  l.stop();
});

await test('a socket that still works is kept', async () => {
  const { l, states } = link();
  now += 60000;
  l.retryNow();
  sockets.at(-1).onmessage({ data: '{"t":"stats"}' });
  await pass(6000); // 之後照平常的 8 秒算
  assert.ok(!states.some((s) => s.state === 'waiting'));
  const pings = sockets.at(-1).sent.length;
  sockets.at(-1).onmessage({ data: '{"t":"stats"}' });
  l.retryNow(); // 剛剛才有資料：不必問
  assert.equal(sockets.at(-1).sent.length, pings);
  l.stop();
});

await test('time spent frozen in the background does not count towards giving up', () => {
  const t = new LostTime();
  assert.equal(t.step(1000), 0);
  assert.ok(t.step(1000 + 300000) < 20000);
  t.reset();
  // 一直在前景、一直連不上：每一輪最長 10 秒逾時加 4 秒等待，滿 1 分鐘就要算得到
  let at = 0;
  let lost = 0;
  while (at <= 70000) {
    lost = t.step(at);
    at += 14000;
  }
  assert.equal(lost, 70000);
});

console.log(`rtc_worker: ${done} tests passed`);
process.exit(0);
