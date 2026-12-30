// 前端不靠畫面就能測的規則：畫面的節拍、輸入的開關、手把、解碼失敗怎麼退、補幀停用、文字分段、換路時的順序、ADPCM。瀏覽器的東西全部用假的：
//   node test_browser_logic.mjs [test_audio_convert 產生檔案的資料夾]
import assert from 'node:assert/strict';
import fs from 'node:fs';
import path from 'node:path';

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
globalThis.requestAnimationFrame = () => 1;
globalThis.cancelAnimationFrame = () => {};
const define = (k, value) => Object.defineProperty(globalThis, k, { value, configurable: true, writable: true });
define('performance', { now: () => now });
const settle = async () => {
  for (let i = 0; i < 40; i++) await Promise.resolve();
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
const target = (more = {}) => {
  const on = new Map();
  const add = (n, f) => on.set(n, [...(on.get(n) || []), f]);
  const remove = (n, f) => on.set(n, (on.get(n) || []).filter((x) => x !== f));
  return Object.assign({
    addEventListener: (n, f, opt) => {
      add(n, f);
      opt?.signal?.addEventListener?.('abort', () => remove(n, f), { once: true });
    },
    removeEventListener: remove,
    fire: (n, e = {}) => [...(on.get(n) || [])].forEach((f) => f({ preventDefault() {}, ...e })),
  }, more);
};
globalThis.self = globalThis;
globalThis.location = new URL('https://host.example/');
globalThis.localStorage = {
  m: new Map(),
  getItem(k) { return this.m.get(k) ?? null; },
  setItem(k, v) { this.m.set(k, v); },
  removeItem(k) { this.m.delete(k); },
};
globalThis.window = target();
globalThis.document = target({ hidden: false, pointerLockElement: null, hasFocus: () => true });
globalThis.matchMedia = () => ({ matches: true });
let pads = [];
define('navigator', { userAgent: 'Chrome/140', getGamepads: () => pads });
Object.assign(globalThis, { innerWidth: 1280, innerHeight: 720, outerWidth: 1280, outerHeight: 800, devicePixelRatio: 1, screen: { width: 1280, height: 720 } });

const dir = process.env.BROWSER_DIR || '../../../src_assets/common/assets/browser'; // 拿舊版來跑時改這裡
const load = (f) => import(`${dir}/${f}`);
const { SurfaceInput } = await load('input.js');
const { Gamepads } = await load('gamepad.js');
const { Session, prewarm } = await load('session.js');
const { settings } = await load('settings.js');

let done = 0;
const test = async (name, f) => {
  timers.length = 0;
  await f();
  done++;
  console.log('ok   ' + name);
};
const kinds = (list) => list.map((b) => new Uint8Array(b)[0]);

// ── 換路時的順序（L3） ──
function session() {
  const events = [];
  const on = new Proxy({}, { get: (_, k) => (...a) => events.push([k, ...a]) });
  const canvas = { transferControlToOffscreen: () => ({}), cloneNode: () => canvas, replaceWith() {} };
  const s = new Session(canvas, on);
  const sent = []; // 照閘道看到的先後：[走哪條, 第一個位元組或文字]
  s.worker = {
    postMessage: (m) => {
      if (m.k === 'in') sent.push(['ws', new Uint8Array(m.b)[0]]);
      if (m.k === 'json') sent.push(['ws', m.m.t === 'text' ? m.m.s : m.m.t]);
      if (['restart', 'halt'].includes(m.k)) sent.push([m.k, m.start]);
      if (m.k === 'json' && m.m.t === 'ping') s.ping = m.m.id;
    },
    terminate() {},
  };
  s.connect = () => {
    s.rtc.pc = { connectionState: 'connected', close() {} };
    s.rtc.input = { readyState: 'open', send: (b) => sent.push(['dc', new Uint8Array(b)[0]]) };
  };
  s.pong = () => s.worker && s.fromWorker({ k: 'msg', m: { t: 'pong', id: s.ping } });
  return { s, sent, events };
}
const one = (n) => new Uint8Array([n]).buffer;

await test('輸入改走直連時，要等前面走 WebSocket 的都處理完', async () => {
  const { s, sent } = session();
  s.input(one(1), false); // 按下，走 WebSocket
  s.connect();
  s.input(one(2), false); // 放開
  assert.deepEqual(sent.map((x) => x.join()), ['ws,1', 'ws,ping'], '放開不可以搶先從直連送出去');
  s.input(one(3), false);
  await pass(1600); // 沒有 pong 也不會永遠扣著
  assert.deepEqual(sent.slice(2).map((x) => x.join()), ['dc,2', 'dc,3']);
  s.input(one(4), false);
  assert.deepEqual(sent.at(-1), ['dc', 4]); // 換過之後不必再等
  s.text('a'); // 走 WebSocket，不可以追過剛才那一下
  s.input(one(5), false);
  assert.deepEqual(sent.slice(-2).map((x) => x.join()), ['dc,4', 'ws,ping']);
  s.pong?.();
  await pass(1600);
  await pass(1600);
  assert.deepEqual(sent.filter((x) => x[1] !== 'ping').slice(-2).map((x) => x.join()), ['ws,a', 'dc,5']);
});

// ── 畫面的節拍（§REVIEW-1224 P10-1、P10-2、P10-5） ──
const { VideoPipe, passVideoWithMotion, encodedRtpTime, blendVerdict } = await load('video.js');

/** WebRTC 時另外送來的向量，只有一格、沒有位移（AV1 的格式最短） */
function vectorPacket(n, rtp) {
  const b = new Uint8Array(12 + 2 + 33);
  const d = new DataView(b.buffer);
  d.setUint8(0, 3);
  d.setUint32(4, n, true);
  d.setUint32(8, rtp, true);
  b.set([0x7a, 33, 0x7a, 0x1c, 0x56, 0x69, 0x70, 0x6c, 0x65, 0x46, 0x4d, 0x56, 0x9e, 0x31, 0x42, 0xd8, 0x0b, 0x6e, 1, 0, 5, 8], 12);
  [1, 1, 1920, 1080, 2].forEach((x, i) => d.setUint16(34 + i * 2, x, true));
  b[46] = 0xc0;
  return b.buffer;
}

/**
 * 正式的 VideoPipe＋假的螢幕與假的時鐘：照 times（主機畫這張的時間，毫秒）送畫面進去，記下每次螢幕更新畫了哪一張。
 * @param {{fps: number, hz?: number, times?: number[], secs?: number, blend?: boolean, field?: (k: number) => boolean,
 *          late?: (k: number, t: number) => number, line?: (t: number) => number, rtp?: boolean, via?: 'rtc' | 'ws',
 *          vectorLate?: (k: number) => number, w?: number, h?: number, at?: (v: VideoPipe, t: number) => void}} o
 *          field：這張有沒有向量（可以補）；late：這張晚到多久；line：t 時到這裡的封包什麼時候放行（一批一批到的線路）；
 *          rtp：畫面帶不帶 RTP 時間（Safari 不帶）；vectorLate：WebRTC 的向量比畫面晚到多久；at：每次螢幕更新之前叫一次
 */
async function pace({ fps, hz = 60, secs = 20, times, blend = false, field = () => true, late = () => 0, line = (t) => t, rtp = true, via = 'rtc', vectorLate = null, rtpMotion = false, rtpShift = 0, w = 1920, h = 1080, at = () => {} }) {
  times ??= Array.from({ length: secs * fps }, (_, i) => (i * 1000) / fps);
  const start = now;
  let calls = [];
  let hit = null;
  let give = null;
  const queue = [];
  const old = globalThis.requestAnimationFrame;
  globalThis.requestAnimationFrame = (f) => calls.push(f);
  const v = new VideoPipe(new Proxy({}, { get: () => () => {} }));
  v.attach({ addEventListener() {}, getContext: () => ({ drawImage: (f) => (hit = { k: (f.copy || f).k, mid: false }) }) }, false);
  if (blend) {
    let cur = null;
    v.trials = null; // 不量顯示卡的速度
    v.blender = { w: 1, h: 1, push: (f) => (cur = f.copy || f), between: () => (hit = { k: cur.k, mid: true }), current: () => (hit = { k: cur.k, mid: false }), dispose() {} };
  }
  let out = 0; // 解碼器還沒收回去的畫面
  let most = 0;
  const picture = (k, more) => {
    let open = true;
    most = Math.max(most, ++out);
    return { k, displayWidth: w, displayHeight: h, close: () => void (open && out--, (open = false)), ...more };
  };
  globalThis.OffscreenCanvas = class {
    constructor(w, h) { Object.assign(this, { width: w, height: h }); }
    getContext() { return { drawImage: (f) => (this.k = f.k) }; }
  };
  globalThis.EncodedVideoChunk = class { constructor(o) { Object.assign(this, o); } };
  globalThis.VideoDecoder = class {
    constructor(cb) { this.cb = cb; this.state = 'configured'; this.decodeQueueSize = 0; }
    configure() {}
    decode(c) { this.cb.output(picture(c.data[0] + c.data[1] * 256, { timestamp: c.timestamp })); }
    close() { this.state = 'closed'; }
  };
  v.configure({ via, fps, codec: vectorLate || rtpMotion ? 'av01' : 'avc1', w, h });
  if (via === 'rtc') v.readable({ getReader: () => ({ read: () => (queue.length ? Promise.resolve({ value: queue.shift() }) : new Promise((r) => (give = r))), cancel: async () => {} }) });
  const settled = async () => {
    for (let i = 0; i < 6; i++) await null;
  };
  await settled();
  let before = 0;
  const arrive = times.map((t, k) => (before = Math.max(before + (line(t + 5) > t + 5 ? 1.2 : 0), line(t + 5) + late(k, t)))); // 一批同時到的，解碼也要一張一張來
  const shown = [];
  let ticks = 0;
  let deep = 0;
  let queued = 0;
  const vectors = [];
  let next = 3.1;
  for (let k = 0; k < times.length || next < times.at(-1) + 600; ) {
    while (vectors.length && vectors[0][0] <= Math.min(next, arrive[k] ?? Infinity)) {
      const [t, ...x] = vectors.shift();
      now = start + t;
      v.motion(vectorPacket(...x));
    }
    if (k < times.length && arrive[k] <= next) {
      now = start + arrive[k];
      const rtpTimestamp = (4294000000 + Math.round(times[k] * 90)) % 2 ** 32; // 十秒左右會繞回 0
      const micros = Math.round(4290000000 + times[k] * 1000) % 2 ** 32;
      if (vectorLate) vectors.push([Math.max(vectors.at(-1)?.[0] ?? 0, arrive[k] + vectorLate(k)), k, rtpTimestamp]);
      else if (rtpMotion) v.rtpMotion(new Uint8Array(vectorPacket(k, (rtpTimestamp + rtpShift) >>> 0).slice(12)), (rtpTimestamp + rtpShift) >>> 0);
      else if (blend) v.motions.set(via === 'rtc' ? rtpTimestamp : micros, { n: k, w: 1, h: 1, cell: 32, sw: 1920, sh: 1080, field: field(k) ? [] : null });
      if (via === 'rtc') {
        const value = picture(k, { metadata: () => (rtp ? { rtpTimestamp } : {}) });
        if (give) give({ value });
        else queue.push(value);
        give = null;
        await settled();
      } else {
        const b = new DataView(new ArrayBuffer(18));
        [1, k ? 0 : 1].forEach((x, i) => b.setUint8(i, x));
        b.setUint32(4, k, true);
        b.setUint32(8, micros, true);
        b.setUint16(16, k, true);
        v.packet(b.buffer);
      }
      queued = Math.max(queued, v.ready.length);
      k++;
    } else {
      now = start + next;
      const due = calls;
      calls = [];
      hit = null;
      at(v, next);
      if (due.length) ticks++;
      for (const f of due) f(now);
      if (hit) shown.push({ at: next, mid: hit.mid, of: times[hit.k] - (hit.mid ? 500 / fps : 0) });
      if (v.play?.target > 8) deep++;
      next += 1000 / hz;
    }
  }
  v.dispose();
  globalThis.requestAnimationFrame = old;
  const waits = shown.map((s) => s.at - s.of).sort((a, b) => a - b);
  const tail = shown.filter((s) => s.of > times.at(-1) - 5000);
  const steps = shown.slice(1).map((s, i) => s.at - shown[i].at - (s.of - shown[i].of));
  const r = {
    fps: (shown.length - 1) / ((shown.at(-1).at - shown[0].at) / 1000),
    fpsAt: (from, to) => shown.filter((s) => s.at >= from && s.at < to).length / ((to - from) / 1000),
    endWait: tail.reduce((a, s) => a + s.at - s.of, 0) / tail.length, // 最後 5 秒的
    most, queued,
    wait: waits.reduce((a, b) => a + b, 0) / waits.length, // 主機畫好到上螢幕
    longest: waits.at(-1),
    uneven: steps.filter((d) => Math.abs(d) > 6).length / steps.length, // 上螢幕的間隔跟內容的間隔差多少
    dropped: v.count.dropped, behind: v.count.behind, empty: v.count.empty, ticks: ticks / (times.at(-1) / 1000), deep: deep / (next / (1000 / hz)), hz: 1000 / v.refresh,
    blended: v.count.blended, lost: v.count.lost,
  };
  Object.defineProperty(r, 'shown', { value: shown }); // 不印出來
  return r;
}
/** 每次都一樣的亂數，0～1 */
const dice = () => {
  let x = 7;
  return () => (x = (x * 48271) % 2147483647) / 2147483647;
};

await test('螢幕不是影像的整數倍也不少畫、不丟張', async () => {
  const measured = [];
  for (const [hz, fps] of [[60, 30], [60, 60], [90, 60], [120, 60], [144, 60], [165, 60], [120, 90], [144, 90], [165, 120], [240, 90]]) {
    const r = await pace({ fps, hz });
    const what = `${fps} fps on ${hz} Hz: ${JSON.stringify(r)}`;
    assert.ok(Math.abs(r.fps - fps) < 0.5, what);
    assert.ok(r.dropped <= 1, what);
    assert.ok(r.wait < 5 + 1.6 * (1000 / hz), what);
    measured.push([r.hz, hz, what]);
  }
  for (const [got, hz, what] of measured) assert.ok(Math.abs(got - hz) < 1, what);
});

await test('補幀開著、沒有中間那張可以補時，每張一樣長', async () => {
  const r = await pace({ fps: 30, blend: true, field: () => false });
  assert.ok(r.uneven < 0.01 && r.wait < 40, JSON.stringify(r));
  const all = await pace({ fps: 30, blend: true });
  assert.ok(Math.abs(all.fps - 60) < 0.5 && all.uneven < 0.01 && all.dropped === 0, JSON.stringify(all));
});

await test('螢幕剛好是影像的整數倍時，每張一樣長；線路有一點抖也是', async () => {
  for (const hz of [120, 240]) {
    const r = await pace({ fps: 30, hz, blend: true });
    assert.ok(r.uneven < 0.01, `blend ${hz}: ${JSON.stringify(r)}`);
  }
  for (const [hz, fps, ms] of [[120, 60, 8], [60, 30, 25]]) {
    const roll = dice();
    const r = await pace({ fps, hz, late: () => roll() * ms });
    assert.ok(r.uneven < 0.05, `${fps} on ${hz}: ${JSON.stringify(r)}`);
  }
});

await test('螢幕比補幀後的張數慢一點：中間那張照樣補', async () => {
  const r = await pace({ fps: 30, hz: 50, blend: true });
  assert.ok(Math.abs(r.fps - 50) < 0.5 && r.wait < 45, JSON.stringify(r));
});

await test('線路抖過之後，延遲與間隔都會回到原來的樣子', async () => {
  const roll = dice();
  const late = (k, t) => (t < 10000 && roll() < 0.25 ? roll() * 80 : 0);
  const clean = await pace({ fps: 30, blend: true, field: () => false });
  const times = Array.from({ length: 30 * 90 }, (_, i) => (i * 1000) / 30);
  const r = await pace({ fps: 30, blend: true, field: () => false, times, late });
  assert.ok(r.uneven < 0.02, JSON.stringify(r));
  assert.ok(r.endWait < clean.wait + 2 && r.wait < clean.wait + 20, `${JSON.stringify(r)} / ${JSON.stringify(clean)}`);
});

await test('螢幕比影像慢：只留最新的，不多等', async () => {
  for (const [hz, fps] of [[30, 60], [60, 90], [60, 120], [50, 60]]) {
    const r = await pace({ fps, hz });
    const what = `${fps} fps on ${hz} Hz: ${JSON.stringify(r)}`;
    assert.ok(Math.abs(r.fps - hz) < 0.5, what);
    assert.ok(r.wait < 5 + 1000 / hz, what);
  }
});

/** 桌面：動 on 秒、停 off 秒，停的時候每 every 毫秒才一張（0＝完全不送） */
const bursts = (secs, on, off, every) => {
  const roll = dice();
  const list = [];
  for (let t = 0; t < secs * 1000; ) {
    const still = t + 1000 * (on[0] + roll() * (on[1] - on[0]));
    for (; t < still; t += 1000 / 60) list.push(t);
    const again = t + 1000 * (off[0] + roll() * (off[1] - off[0]));
    for (; every && t < again; t += every) list.push(t);
    t = Math.max(t, again);
  }
  return list;
};

await test('主機畫面不動、隔很久才送一張：不當作晚到，不多留，也不必每格都跑', async () => {
  for (const rtp of [true, false]) {
    const still = await pace({ fps: 60, times: Array.from({ length: 300 }, (_, i) => i * 200), rtp });
    assert.equal(still.empty, 0, JSON.stringify(still));
    assert.ok(still.ticks < 20, JSON.stringify(still));
    const slows = await pace({ fps: 60, times: bursts(60, [1, 3], [1, 4], 200), rtp });
    assert.equal(slows.deep, 0, JSON.stringify(slows));
    assert.ok(slows.wait < 21 && slows.longest < 40, JSON.stringify(slows));
    assert.ok(slows.uneven < 0.01, JSON.stringify(slows));
  }
  const desktop = await pace({ fps: 60, times: bursts(60, [0.1, 0.5], [0.1, 0.4], 0) });
  assert.equal(desktop.deep, 0, JSON.stringify(desktop));
  assert.ok(desktop.wait < 21, JSON.stringify(desktop));
});

/** 封包每 ms 毫秒放行一批 */
const batches = (ms) => (t) => Math.ceil(t / ms) * ms;
/** 每隔 gap 毫秒停 len 毫秒，停的時候到的都等停完才放行 */
const stalls = (gap, len) => {
  const roll = dice();
  const list = [];
  for (let t = 0; t < 200000; t = list.at(-1)[1]) list.push([(t += gap[0] + roll() * (gap[1] - gap[0])), t + len[0] + roll() * (len[1] - len[0])]);
  return (t) => list.find((x) => x[1] > t && x[0] <= t)?.[1] ?? t;
};

// ── 封包一批一批到（行動網路） ──
await test('一批一批到、不規則的停頓：60 張顯示 57 張以上、間隔平均，開頭幾秒就要做到', async () => {
  for (const via of ['rtc', 'ws']) {
    for (const [name, line] of [['50', batches(50)], ['70', batches(70)], ['100', batches(100)], ['stalls', stalls([150, 250], [50, 80])]]) {
      for (const o of [{ fps: 60 }, { fps: 60, hz: 144 }, { fps: 30, blend: true }]) {
        const r = await pace({ ...o, via, line });
        const what = `${via} ${name} ${JSON.stringify(o)}: ${JSON.stringify(r)} first ${r.fpsAt(1000, 4000)}`;
        assert.ok(r.fps > 59 && r.fpsAt(1000, 4000) > 57.5, what);
        assert.ok(r.uneven < 0.02, what);
        assert.ok(r.wait < 125, what);
        assert.ok(r.most <= 5, what); // 手上的 4 張加正在處理的
      }
    }
  }
});

await test('線路平穩時不多等；零星停一下的也不必每一張都多等', async () => {
  const smooth = await pace({ fps: 60 });
  assert.ok(smooth.wait < 21 && smooth.deep === 0 && smooth.dropped === 0, JSON.stringify(smooth));
  for (const len of [80, 300]) {
    const r = await pace({ fps: 60, secs: 40, line: stalls([5000, 5000], [len, len]) });
    assert.ok(r.deep < 0.1 && r.wait < 26, `${len}: ${JSON.stringify(r)}`);
  }
});

await test('變抖一秒內就多等，變好過一陣子收回來', async () => {
  const worse = await pace({ fps: 60, secs: 20, line: (t) => (t < 10000 ? t : batches(70)(t)) });
  assert.ok(worse.fpsAt(11000, 14000) > 58.5, JSON.stringify([worse, worse.fpsAt(11000, 14000)]));
  const better = await pace({ fps: 60, secs: 40, line: (t) => (t < 10000 ? batches(70)(t) : t) });
  assert.ok(better.endWait < 22 && better.dropped < 20, JSON.stringify(better));
  const high = await pace({ fps: 60, secs: 40, line: (t) => t + (t < 15000 ? 0 : 60) }); // 換基地台：整條變長，不是抖
  assert.ok(high.endWait < 82 && high.dropped < 5, JSON.stringify(high));
});

await test('線路整個變慢一陣子再恢復：那不是抖，延遲馬上回來', async () => {
  const clean = await pace({ fps: 60, secs: 30 });
  for (const [len, more] of [[3000, 200], [3000, 60], [1500, 150]]) {
    const r = await pace({ fps: 60, secs: 30, line: (t) => t + (t > 10000 && t < 10000 + len ? more : 0) });
    const after = r.shown.filter((x) => x.at > 11000 + len && x.at < 20000).map((x) => x.at - x.of);
    const wait = after.reduce((q, x) => q + x, 0) / after.length;
    assert.ok(wait < clean.wait + 5, `${len} ms +${more}: ${wait} / ${clean.wait}`);
  }
  // 整條變長之後還是一批一批到：不可以有好幾秒一直丟
  const longer = await pace({ fps: 60, secs: 30, line: (t) => batches(50)(t) + (t < 10000 ? 0 : 150) });
  assert.ok(longer.fpsAt(13000, 20000) > 59, JSON.stringify([longer, longer.fpsAt(13000, 20000)]));
});

await test('剛接上時解碼器還在暖機的那幾張不算', async () => {
  const clean = await pace({ fps: 60, secs: 8 });
  const r = await pace({ fps: 60, secs: 8, line: (t) => t + (t < 400 ? 90 : 0) });
  const early = r.shown.filter((x) => x.at > 1500 && x.at < 5000).map((x) => x.at - x.of);
  const wait = early.reduce((q, x) => q + x, 0) / early.length;
  assert.ok(wait < clean.wait + 5, `${wait} / ${clean.wait}`);
});

await test('換一條影像軌，讀到的張數重新算', async () => {
  const v = new VideoPipe(new Proxy({}, { get: () => () => {} }));
  v.configure({ via: 'rtc', fps: 60, codec: 'avc1', w: 1280, h: 720 });
  const track = (n) => ({ getReader: () => ({ read: async () => (n-- > 0 ? { value: { displayWidth: 1280, displayHeight: 720, metadata: () => ({ rtpTimestamp: n * 1500 }), close() {} } } : { done: true }), cancel: async () => {} }) });
  await v.readable(track(5));
  assert.equal(v.count.read, 5);
  await v.readable(track(2));
  assert.equal(v.count.read, 2);
  v.dispose();
});

await test('停頓比上限還長：延遲有上限', async () => {
  const r = await pace({ fps: 60, line: batches(300) });
  assert.ok(r.wait < 210 && r.longest < 330, JSON.stringify(r)); // 一批裡最早的那一張，到的時候就已經晚了 300 毫秒
});

await test('遊戲少畫幾張時，不把留著的時間用掉', async () => {
  const roll = dice();
  const times = [];
  for (let t = 0; t < 30000; t += (1000 / 60) * (roll() < 0.2 ? 2 : 1)) times.push(t);
  const r = await pace({ fps: 60, times, line: batches(70) });
  assert.ok(r.shown.length > times.length * 0.98 && r.uneven < 0.05, `${JSON.stringify(r)} ${r.shown.length}/${times.length}`);
});

await test('線路會抖時，畫面停了一陣子才動的那一張還是馬上顯示', async () => {
  const times = [...Array.from({ length: 600 }, (_, i) => (i * 1000) / 60), ...Array.from({ length: 30 }, (_, i) => 11000 + i * 700)];
  const r = await pace({ fps: 60, times, line: (t) => (t < 10100 ? batches(70)(t) : t) });
  const still = r.shown.filter((s) => s.of > 10900);
  assert.ok(still.length === 30 && still.every((s) => s.at - s.of < 25), JSON.stringify(still));
});

await test('手上的畫面有上限：解碼器的不超過 5 張，大的畫面少留一點，照樣不會卡住', async () => {
  for (const [w, h, fps, line, least] of [[3840, 2160, 60, batches(50), 58], [2560, 1440, 60, batches(100), 57], [1920, 1080, 120, batches(50), 116], [1280, 720, 60, batches(100), 57]]) {
    const r = await pace({ fps, hz: Math.max(60, fps), w, h, line });
    const what = `${w}x${h} ${fps}: ${JSON.stringify(r)}`;
    assert.ok(r.most <= 5, what);
    assert.ok((r.queued * w * h * 4) / 2 ** 20 < 64 + 4 * ((w * h * 4) / 2 ** 20), what);
    assert.ok(r.fps > least, what);
  }
  const big = await pace({ fps: 120, hz: 120, w: 3840, h: 2160, line: batches(100) }); // 記憶體不夠等那麼久：少畫幾張，不可以越留越多
  assert.ok(big.queued <= 6 && big.fps > 70, JSON.stringify(big));
});

await test('時間偶爾倒退一點、中間斷過幾秒，都不會誤判成抖', async () => {
  const times = Array.from({ length: 1800 }, (_, i) => (i * 1000) / 60 + (i > 900 ? 4000 : 0) - (i % 60 === 30 ? 17 : 0));
  const r = await pace({ fps: 60, times, line: (t) => t });
  assert.ok(r.deep < 0.02 && r.endWait < 22, JSON.stringify(r));
  const jumpy = await pace({ fps: 60, times: times.slice(0, 900), line: batches(70) }); // 已經量到的不可以因此忘掉
  assert.ok(jumpy.fps > 57.5, JSON.stringify(jumpy));
  const cut = await pace({ fps: 60, secs: 30, line: (t) => (t > 10000 && t < 13000 ? 13000 : t) }); // WebSocket 停了三秒再全部補來
  assert.ok(cut.fpsAt(14000, 29000) > 59 && cut.endWait < 22, JSON.stringify([cut, cut.fpsAt(14000, 29000)]));
});

await test('平穩的線路偶爾頓一下，不會讓之後每一張都多等一格', async () => {
  // 每一種到達時間與螢幕更新的先後都要對，所以掃過一整格
  for (const every of [0, 2500]) {
    const roll = dice();
    let extra = 0;
    for (let phase = 0; phase < 16.6; phase += 2.1) {
      const small = Array.from({ length: 1900 }, () => roll() * 3);
      const line = (hit) => (t) => t + phase + small[Math.round(t * 0.06)] + (hit(t) ? 30 : 0);
      const hit = every ? (t) => t % every > every - 17 : (t) => t > 8000 && t < 8017;
      const clean = await pace({ fps: 60, secs: 30, line: line(() => false) });
      const r = await pace({ fps: 60, secs: 30, line: line(hit) });
      assert.ok(r.endWait < clean.endWait + 8, `${every} ${phase} ${JSON.stringify([clean.endWait, r])}`);
      extra += (r.endWait - clean.endWait) / 8;
    }
    assert.ok(extra < 7, `${every} ${extra}`); // 每次頓完要三分之一秒才追得回來，平均起來約 5 毫秒
  }
  // 剛好在螢幕更新之前到：只多一點點也要收回來
  const edge = (ms) => pace({ fps: 60, secs: 30, line: (t) => t + 14.7 + (t > 8000 && t < 8017 ? ms : 0) });
  const none = await edge(0);
  const once = await edge(40);
  assert.ok(once.endWait < none.endWait + 1, JSON.stringify([none.endWait, once]));
});

await test('主機中途改張數、切到背景、換一條路之後都照樣平均', async () => {
  const half = Array.from({ length: 900 }, (_, i) => (i < 600 ? (i * 1000) / 60 : 10000 + ((i - 600) * 1000) / 30));
  let told = false;
  const r = await pace({ fps: 60, times: half, line: batches(70), at: (v, t) => {
    if (!told && t > 10000) told = !v.setFps?.(30);
  } });
  assert.ok(r.fpsAt(11000, 19000) > 29.5 && r.uneven < 0.03, JSON.stringify([r, r.fpsAt(11000, 19000)]));
  let away = false;
  const h = await pace({ fps: 60, line: batches(70), at: (v, t) => {
    if (away !== (t > 10000 && t < 11000)) v.setHidden((away = !away));
  } });
  assert.ok(h.fpsAt(12000, 19000) > 58, JSON.stringify([h, h.fpsAt(12000, 19000)]));
});

await test('螢幕比影像慢，線路又會抖：螢幕畫得滿，也不多等', async () => {
  const r = await pace({ fps: 60, hz: 30, line: batches(70) });
  assert.ok(r.fps > 29.5 && r.uneven < 0.1 && r.wait < 110, JSON.stringify(r));
});

await test('畫面沒有時間可看（Safari）：一批一批到也顯示得完', async () => {
  for (const ms of [50, 70]) {
    const r = await pace({ fps: 60, rtp: false, line: batches(ms) });
    assert.ok(r.fps > 57 && r.wait < 110, `${ms}: ${JSON.stringify(r)}`);
  }
});

await test('真的一直晚到時，照樣算得出來、多等一點', async () => {
  const roll = dice();
  const r = await pace({ fps: 60, hz: 144, secs: 40, late: () => (roll() < 0.25 ? roll() * 50 : 0) });
  assert.ok(r.deep > 0.9 && r.fps > 59.5 && r.uneven < 0.05, JSON.stringify(r));
});

await test('線路一次送來一大批不算裝置太慢；螢幕真的畫不完才算', async () => {
  for (const ms of [100, 300]) {
    const r = await pace({ fps: 60, line: batches(ms) });
    assert.equal(r.behind, 0, `${ms}: ${JSON.stringify(r)}`);
  }
  const slow = await pace({ fps: 60, hz: 20 });
  assert.ok(slow.behind > slow.dropped * 0.8 && slow.dropped > 100, JSON.stringify(slow));
});

await test('解碼積壓：解不完的連同等關鍵幀那幾張都算來不及，線路補來一大批的不算', async () => {
  const was = [globalThis.VideoDecoder, performance.now, globalThis.EncodedVideoChunk];
  let now = 1000;
  performance.now = () => now;
  globalThis.EncodedVideoChunk = class { constructor(o) { Object.assign(this, o); } };
  let dec = null;
  globalThis.VideoDecoder = class {
    constructor(cb) { this.cb = cb; this.state = 'configured'; this.list = []; dec = this; }
    get decodeQueueSize() { return this.list.length; }
    configure() {}
    decode(c) { this.list.push(c.timestamp); }
    close() { this.state = 'closed'; }
    out() { if (this.list.length) this.cb.output({ timestamp: this.list.shift(), displayWidth: 1280, displayHeight: 720, metadata: () => ({}), close() {} }); }
  };
  const run = (decodeMs, arrival) => {
    let asked = Infinity; // 要了關鍵幀，60 ms 後那一張就是
    const v = new VideoPipe(new Proxy({}, { get: (_, n) => () => void (n === 'requestKey' && (asked = now + 60)) }));
    v.configure({ via: 'ws', fps: 60, codec: 'avc1', w: 1280, h: 720 });
    const from = now;
    let k = 0;
    let done = 0;
    for (let t = 0; t < 6000; t++) {
      now = from + t;
      while (k < 360 && arrival(k) <= t) {
        const key = !k || now >= asked;
        if (key) asked = Infinity;
        const b = new DataView(new ArrayBuffer(18));
        [1, key ? 1 : 0].forEach((x, i) => b.setUint8(i, x));
        b.setUint32(4, k, true);
        b.setUint32(8, k * 16667, true);
        v.packet(b.buffer);
        k++;
      }
      if (dec && dec.list.length && t - done >= decodeMs) { done = t; dec.out(); }
    }
    const { behind, dropped } = v.count;
    v.dispose();
    return { behind, dropped };
  };
  const smooth = (k) => k * 16.7;
  const burst = (k) => Math.ceil((k * 16.7) / 700) * 700; // 每 0.7 秒才來一批
  const slow = run(50, smooth);
  const fast = run(4, smooth);
  const bursty = run(5, burst);
  [globalThis.VideoDecoder, performance.now, globalThis.EncodedVideoChunk] = was;
  assert.ok(slow.behind > 200, JSON.stringify(slow)); // 這裡沒有螢幕更新，解出來排不下而丟的那些不在內
  assert.equal(fast.behind, 0, JSON.stringify(fast));
  assert.equal(bursty.behind, 0, JSON.stringify(bursty));
});

// 以下都是這次加的模組，舊版沒有
if (process.env.BROWSER_DIR) process.exit(0);

const { InputGate } = await load('gate.js');
const { DecodeRecovery, DecodeWatch, DirectWatch, LoopRate, QualityWatch, SMALL_AREA, VectorWatch, canvasSlow, nextArea, nextFps, qualityStep } = await load('recovery.js');
const { FrameWatch } = await load('rtc.js');
const { slowBacklog } = await load('video.js');
const { MAX_CHARS, MAX_LINES, splitText } = await load('typing.js');
const { decodeAdpcm } = await load('adpcm.js');
const { AudioPipe } = await load('audio-pipe.js');
const { PAD, packReleaseAll } = await load('protocol.js');
const { Unread } = await load('playout.js');
const { rtcCodecs } = await load('codecs.js');
await test('走直連時只列 WebRTC 也收得了的格式，H.264 一定留著', () => {
  const old = globalThis.RTCRtpReceiver;
  const all = ['av1', 'hevc', 'h264'];
  globalThis.RTCRtpReceiver = { getCapabilities: () => ({ codecs: [{ mimeType: 'video/VP8' }, { mimeType: 'video/AV1' }, { mimeType: 'video/H264' }] }) };
  assert.deepEqual(rtcCodecs(all), ['av1', 'h264']);
  globalThis.RTCRtpReceiver = { getCapabilities: () => null };
  assert.deepEqual(rtcCodecs(all), ['h264']);
  delete globalThis.RTCRtpReceiver;
  assert.deepEqual(rtcCodecs(all), ['h264']);
  assert.deepEqual(rtcCodecs(['hevc']), []);
  if (old) globalThis.RTCRtpReceiver = old;
});
const { BLEND_VERSION, allowBlend, blendBlocked, blockBlend, blockCodec, codecBlocked, directOverWs, directPreferred, entryLimit, forgetDirect, fpsForScreen, lanHost, lastRate, rememberDirect, screenHz, shownFps } = await load('settings.js');
const { needsPacing, refreshHz } = await load('hz.js');
const RELEASE = kinds([packReleaseAll()])[0];

// ── 影像 ──
await test('解出來卻沒讀到的張數：晚一點才讀的不算，換一條軌重新算', () => {
  const u = new Unread();
  for (let i = 1; i < 20; i++) u.add(i * 15 + (i % 3) * 2, i * 15); // 一批剛解出來，還沒輪到讀
  assert.equal(u.count, 0);
  for (let i = 20; i < 40; i++) u.add(i * 15, i * 15 - 7);
  assert.equal(u.count, 7);
  u.reset();
  for (let i = 1; i < 10; i++) u.add(i * 15, i * 15 - 2);
  assert.equal(u.count, 9);
  u.reset();
  for (let i = 1; i < 10; i++) u.add(0, i * 15); // 瀏覽器沒有給
  assert.equal(u.count, 9);
});

await test('向量比畫面晚到，但那一張還沒顯示：照樣補', async () => {
  const roll = dice();
  const r = await pace({ fps: 30, blend: true, line: batches(70), vectorLate: () => (roll() < 0.15 ? 25 : -1) });
  const mids = r.shown.filter((s) => s.mid).length / 600;
  assert.ok(mids > 0.9 && r.fps > 57 && r.dropped < 3, `${mids} ${JSON.stringify(r)}`);
});

await test('RTCRtpScriptTransform 的向量走 RTP：RTP 時間對得上才補', async () => {
  const good = await pace({ fps: 30, secs: 6, blend: true, rtpMotion: true });
  assert.ok(good.blended > 150 && good.fps > 58 && good.lost === 0, JSON.stringify(good));
  const bad = await pace({ fps: 30, secs: 2, blend: true, rtpMotion: true, rtpShift: 1500 });
  assert.equal(bad.blended, 0); // 對不上任何一張的 RTP 時間：不可以亂套
  assert.ok(bad.lost >= 30, JSON.stringify(bad));
});

await test('RTCRtpScriptTransform：先送影像再解析，解析出錯也一定把影像送下去', async () => {
  const frames = [{ id: 1 }, { id: 2 }];
  const order = [];
  const written = [];
  const reader = {
    async read() {
      return frames.length ? { value: frames.shift(), done: false } : { done: true };
    },
    async cancel() {},
  };
  const writer = {
    write(f) {
      order.push(`write${f.id}`);
      written.push(f);
      return Promise.resolve();
    },
    async close() {
      order.push('close');
    },
  };
  const transformer = { readable: { getReader: () => reader }, writable: { getWriter: () => writer } };
  let errors = 0;
  await passVideoWithMotion(transformer, (f) => ({ id: f.id }), (f) => {
    order.push(`parse${f.id}`);
    if (f.id === 1) throw new TypeError('bad vector');
  }, (e) => {
    errors++;
    assert.equal(e.name, 'TypeError');
  });
  assert.deepEqual(order, ['write1', 'parse1', 'write2', 'parse2', 'close']);
  assert.deepEqual(written.map((f) => f.id), [1, 2]);
  assert.equal(errors, 1);

  // prepare 丟例外也不能擋住影像
  const again = [{ id: 9 }];
  const r2 = { async read() { return again.length ? { value: again.shift(), done: false } : { done: true }; }, async cancel() {} };
  const w2 = { write(f) { written.push(f); return Promise.resolve(); }, async close() {} };
  let errors2 = 0;
  await passVideoWithMotion({ readable: { getReader: () => r2 }, writable: { getWriter: () => w2 } },
    () => { throw new RangeError('bad'); }, () => {}, () => { errors2++; });
  assert.equal(errors2, 1);
  assert.equal(written.at(-1).id, 9);
});

await test('補幀量測：第一次不計入，計入的前 5 次就明顯太慢提早停用；差的樣本不影響快裝置', () => {
  const list = (...x) => x.map((v) => [v, 1]);
  assert.equal(blendVerdict(list(999, 1, 2, 3), 30), null); // 計入的只有 3 次，不夠
  assert.equal(blendVerdict(list(999, 20, 20, 20, 20), 30), null); // 第一次不計：計入 4 次還不到提早判的時候
  assert.equal(blendVerdict(list(999, 20, 20, 20, 20, 20), 30).slow, true); // 計入 5 次就停
  assert.equal(blendVerdict(list(999, 2, 2, 2, 2, 2), 30), null); // 一次冷啟動慢（999）不算
  assert.equal(blendVerdict(list(999, 20, 2, 2, 2, 2), 30), null);
  assert.equal(blendVerdict(list(999, ...Array(8).fill(20), ...Array(7).fill(1)), 30).slow, true); // 計入 15 次中位數
  assert.equal(blendVerdict(list(1, ...Array(7).fill(20), ...Array(8).fill(1)), 30).slow, false); // 第一次是多少不影響計入樣本的中位數
  assert.equal(blendVerdict(list(999, 20, 20, 20, 20, 20), 60).slow, true); // 一張影像只有 16.7 ms
  assert.equal(blendVerdict(list(999, ...Array(15).fill(14)), 60).slow, false);
  assert.equal(blendVerdict(list(999, 17, 17, 17, 17, 17), 60), null); // 差一點的等量完
  assert.equal(blendVerdict(list(999, ...Array(15).fill(17)), 60).slow, true);
  assert.equal(blendVerdict(list(999, ...Array(15).fill(12)), 90).slow, true); // 90 張時上限是 10 ms
  const v = blendVerdict(list(999, 20, 20, 20, 20, 25), 30);
  assert.equal(v.ms, 20);
  assert.equal(v.upload, 1);
});

await test('YUV 版面與轉 RGB 係數：奇數寬高進位、601／709 與 limited／full、沒有色彩資訊用 709 limited', async () => {
  const { yuvLayout, yuvCoeffs } = await load('blend.js');
  const i420 = yuvLayout('I420', 1920, 1080);
  assert.deepEqual(i420.planes.map((p) => [p.w, p.h, p.stride, p.offset, p.size]), [
    [1920, 1080, 1920, 0, 1920 * 1080],
    [960, 540, 960, 1920 * 1080, 960 * 540],
    [960, 540, 960, 1920 * 1080 + 960 * 540, 960 * 540],
  ]);
  assert.equal(i420.total, 1920 * 1080 * 3 / 2);
  const nv12 = yuvLayout('NV12', 1920, 1080);
  assert.deepEqual(nv12.planes.map((p) => [p.w, p.h, p.stride, p.offset, p.size]), [
    [1920, 1080, 1920, 0, 1920 * 1080],
    [960, 540, 1920, 1920 * 1080, 960 * 540 * 2],
  ]);
  assert.equal(nv12.total, i420.total);
  const odd = yuvLayout('I420', 853, 481);
  assert.deepEqual([odd.cw, odd.ch], [427, 241]);
  assert.equal(odd.total, 853 * 481 + 427 * 241 * 2);
  assert.equal(yuvLayout('RGB', 16, 16), null);
  assert.equal(yuvLayout('I420', 0, 16), null);

  const apply = (c, s) => c.rows.map((r, i) => r[0] * s[0] + r[1] * s[1] + r[2] * s[2] + c.add[i]);
  const near = (a, b) => a.forEach((v, i) => assert.ok(Math.abs(v - b[i]) < 1e-6, `${a} != ${b}`));
  const lim709 = yuvCoeffs({ primaries: 'bt709', matrix: 'bt709', fullRange: false });
  near(apply(lim709, [16 / 255, 128 / 255, 128 / 255]), [0, 0, 0]);
  near(apply(lim709, [235 / 255, 128 / 255, 128 / 255]), [1, 1, 1]);
  assert.ok(Math.abs(lim709.rows[0][2] - 1.5748 * 255 / 224) < 1e-9);
  assert.ok(Math.abs(lim709.rows[2][1] - 1.8556 * 255 / 224) < 1e-9);
  const full601 = yuvCoeffs({ matrix: 'smpte170m', fullRange: true });
  near(apply(full601, [0.5, 0.5, 0.5]), [0.5, 0.5, 0.5]);
  assert.deepEqual(full601.rows, [[1, 0, 1.402], [1, -0.344136, -0.714136], [1, 1.772, 0]]);
  assert.deepEqual(yuvCoeffs({ matrix: 'bt470bg', fullRange: true }), full601);
  // 純紅的 601 limited（Y=81、U=90、V=240）要還原成紅色
  yuvCoeffs({ matrix: 'smpte170m', fullRange: false }).rows.forEach((r, i) => {
    const c = yuvCoeffs({ matrix: 'smpte170m', fullRange: false });
    const v = r[0] * 81 / 255 + r[1] * 90 / 255 + r[2] * 240 / 255 + c.add[i];
    assert.ok(Math.abs(v - (i === 0 ? 1 : 0)) < 0.01, `${i} ${v}`);
  });
  assert.deepEqual(yuvCoeffs(null), lim709); // 沒有色彩資訊：1080p 用 709 limited
  assert.deepEqual(yuvCoeffs({ matrix: null, fullRange: null }), lim709);
});

await test('處理器畫面的上傳：拷好走 R8／RG8 平面，拷不到與硬體畫面退回 texImage2D', async () => {
  const { Blender } = await load('blend.js');
  const texImages = [];
  const texSubs = [];
  const stores = [];
  let tn = 0;
  const gl = {
    VERTEX_SHADER: 1, FRAGMENT_SHADER: 2, LINK_STATUS: 3, COMPILE_STATUS: 4,
    TEXTURE_2D: 10, TEXTURE_MIN_FILTER: 11, TEXTURE_MAG_FILTER: 12, TEXTURE_WRAP_S: 13, TEXTURE_WRAP_T: 14,
    LINEAR: 20, NEAREST: 21, CLAMP_TO_EDGE: 22,
    RGBA8: 30, RGBA: 31, UNSIGNED_BYTE: 32, RG32F: 33, RG: 34, FLOAT: 35, TRIANGLES: 36,
    FRAMEBUFFER: 40, COLOR_ATTACHMENT0: 41, FRAMEBUFFER_COMPLETE: 'complete', UNPACK_ALIGNMENT: 42,
    RED: 50, RG8: 51, R8: 52,
    TEXTURE0: 100, TEXTURE1: 101, TEXTURE2: 102, TEXTURE3: 103, TEXTURE4: 104, TEXTURE5: 105,
    createProgram: () => ({}), createShader: () => ({}), shaderSource() {}, compileShader() {}, attachShader() {}, linkProgram() {},
    getProgramParameter: () => true, useProgram() {}, getUniformLocation: () => ({}),
    createVertexArray: () => ({}), bindVertexArray() {}, createTexture: () => ({ id: ++tn }), bindTexture() {}, texParameteri() {},
    createFramebuffer: () => ({}), bindFramebuffer() {}, framebufferTexture2D() {}, checkFramebufferStatus: () => 'complete',
    pixelStorei: (k, v) => stores.push([k, v]), activeTexture() {}, viewport() {}, drawArrays() {},
    uniform1i() {}, uniform2f() {}, uniform3f() {}, flush() {},
    SYNC_STATUS: 60, SIGNALED: 61, fenceSync: () => ({ done: false }), deleteSync() {}, getSyncParameter: (f) => (f.done ? 61 : 62),
    texImage2D: (...a) => texImages.push(a), texSubImage2D: (...a) => texSubs.push(a),
  };
  const b = new Blender({ width: 0, height: 0, addEventListener() {} }, gl);
  const subsInfo = () => texSubs.map((a) => [a[4], a[5], a[6], a[8].byteOffset, a[8].byteLength]);
  const usedFrameTex = (f) => texImages.some((a) => a.at(-1) === f);
  const cpuFrame = (format, cs, copyTo) => ({
    format, displayWidth: 4, displayHeight: 2, colorSpace: cs, buf: null,
    copyTo(buf, opts) { this.buf = buf; this.opts = opts; return copyTo ? copyTo(buf) : (new Uint8Array(buf).fill(90), Promise.resolve()); },
    close() {},
  });

  // I420 拷好：Y、U、V 三次 R8 上傳，alignment 在上傳期間是 1，沒有拿整張畫面走 texImage2D
  const f1 = cpuFrame('I420', { matrix: 'bt709', fullRange: false });
  b.prepare(f1);
  assert.deepEqual(f1.opts, { layout: [{ offset: 0, stride: 4 }, { offset: 8, stride: 2 }, { offset: 10, stride: 2 }] });
  await settle();
  assert.equal(b.prepared.get(f1).ready, true);
  texImages.length = texSubs.length = stores.length = 0;
  b.push(f1);
  assert.deepEqual(subsInfo(), [[4, 2, gl.RED, 0, 8], [2, 1, gl.RED, 8, 2], [2, 1, gl.RED, 10, 2]]);
  assert.equal(usedFrameTex(f1), false);
  assert.deepEqual(stores[0], [gl.UNPACK_ALIGNMENT, 1]);
  assert.deepEqual(stores.at(-1), [gl.UNPACK_ALIGNMENT, 4]);
  assert.equal(b.prepared.get(f1), undefined);
  assert.ok(b.pool.includes(f1.buf)); // 緩衝還回池子

  // NV12 拷好：Y 一次 R8、UV 一次 RG8，緩衝是同一顆重複用
  const f2 = cpuFrame('NV12', { matrix: 'smpte170m', fullRange: true });
  b.prepare(f2);
  assert.equal(f2.buf, f1.buf);
  await settle();
  texSubs.length = 0;
  b.push(f2);
  assert.deepEqual(subsInfo(), [[4, 2, gl.RED, 0, 8], [2, 1, gl.RG, 8, 4]]);

  // 硬體解碼的畫面（format 是 null）照舊 texImage2D，prepare 不碰 copyTo
  const f3 = cpuFrame(null, null, () => { throw new Error('should not copy'); });
  b.prepare(f3);
  texImages.length = texSubs.length = 0;
  b.push(f3);
  assert.equal(usedFrameTex(f3), true);
  assert.equal(texSubs.length, 0);

  // copyTo 失敗：退回 texImage2D
  const f4 = cpuFrame('I420', null, () => Promise.reject(new Error('no copy')));
  b.prepare(f4);
  await settle();
  texImages.length = 0;
  b.push(f4);
  assert.equal(usedFrameTex(f4), true);

  // copyTo 還沒拷好就到了畫的時候：先退回 texImage2D，不等它、不重複送
  const f5 = cpuFrame('I420', null, () => new Promise(() => {}));
  b.prepare(f5);
  b.stage(f5); // 還在拷：不搶著傳
  assert.equal(b.staged, null);
  texImages.length = 0;
  b.push(f5);
  assert.equal(usedFrameTex(f5), true);
  assert.equal(b.prepared.get(f5), undefined);

  // 還沒畫就被丟掉的畫面：release 把緩衝還回池子
  const f6 = cpuFrame('I420', null);
  b.prepare(f6);
  await settle();
  b.release(f6);
  assert.equal(b.prepared.get(f6), undefined);
  assert.ok(b.pool.includes(f6.buf));

  // 先傳好的：輪到它時只換紋理、不再傳一次，兩張在用的都沒被蓋掉
  const f7 = cpuFrame(null, null);
  const using = [...b.frames];
  texImages.length = 0;
  b.stage(f7);
  b.stage(f7);
  assert.equal(texImages.filter((c) => c.includes(f7)).length, 1);
  assert.deepEqual(b.frames, using);
  const staged = b.next;
  b.push(f7);
  assert.equal(texImages.filter((c) => c.includes(f7)).length, 1);
  assert.deepEqual(b.frames, [using[1], staged]);
  assert.equal(b.next, using[0]);

  // 還有幾筆沒畫完：照順序消掉
  for (let i = 0; i < 3; i++) b.mark();
  assert.equal(b.pending(), 3);
  b.fences[1].done = true;
  assert.equal(b.pending(), 3); // 前面的還沒好
  b.fences[0].done = true;
  assert.equal(b.pending(), 1);
});

await test('頁面送來的節拍：接手畫圖、worker 自己的更新不重複畫，頁面停了就換回來', async () => {
  const v = new VideoPipe({ requestKey() {}, onFirst() {}, onSize() {}, onCanvasLost() {}, onBlendOff() {}, onNoRtpTime() {}, onFatal() {}, onEvent() {} });
  const old = [self.requestAnimationFrame, performance.now];
  const raf = [];
  let now = 1000;
  self.requestAnimationFrame = (f) => raf.push(f);
  performance.now = () => now;
  try {
    v.pace(now); // 沒有東西要畫時什麼都不做
    assert.equal(v.drawPending, false);
    v.drewAt = now;
    v.drawPending = true;
    v.onTick(now); // worker 自己的更新：頁面剛送過，讓給頁面，只再排一次
    assert.equal(v.drawPending, true);
    assert.equal(raf.length, 1);
    const ticks = v.tickAt;
    now += 5;
    v.pace(now);
    assert.notEqual(v.tickAt, ticks); // 真的跑了一格
    now += 100; // 頁面停了
    v.drawPending = true;
    v.drewAt = now;
    raf.pop()(now);
    assert.equal(v.tickAt, now);
  } finally {
    [self.requestAnimationFrame, performance.now] = old;
  }
});

await test('影像 transform 的解析：向量缺、截斷、沒有 RTP 時間都不套，完整的才存', () => {
  const v = new VideoPipe({ requestKey() {}, onFirst() {}, onSize() {}, onCanvasLost() {}, onBlendOff() {}, onNoRtpTime() {}, onFatal() {}, onEvent() {} });
  v.attach({ addEventListener() {}, getContext: () => ({ drawImage() {} }) }, false);
  v.blender = { dispose() {} };
  v.configure({ via: 'rtc', fps: 30, codec: 'av01', w: 1920, h: 1080 });
  const full = new Uint8Array(vectorPacket(0, 123).slice(12));
  assert.equal(v.rtpMotion(full, 123), true);
  assert.equal(v.motionVia, 'rtp');
  assert.ok(v.motions.has(123));
  assert.equal(v.motions.size, 1);
  assert.equal(v.rtpMotion(new Uint8Array([0x12, 0, 0, 1, 0x26]), 124), false); // 沒有向量
  assert.equal(v.rtpMotion(full.slice(0, full.length - 1), 124), false); // 截斷
  assert.equal(v.rtpMotion(full, undefined), false); // 沒有 RTP 時間
  assert.equal(v.motions.size, 1);
  assert.equal(encodedRtpTime({ getMetadata: () => ({ rtpTimestamp: 1234 }) }), 1234);
  assert.equal(encodedRtpTime({ timestamp: 42 }), 42);
  assert.equal(encodedRtpTime({ getMetadata: () => { throw new Error('x'); }, timestamp: 7 }), 7);
  assert.equal(encodedRtpTime({}), undefined);
  v.dispose();
});

// ── 記住線路撐得住的碼率（P10-6） ──
await test('入口與直連的碼率分開記；剛換過去的前半分鐘不算、還不知道的不記', () => {
  const { s } = session();
  s.entry = 6000;
  const stats = (n, m) => {
    for (let i = 0; i < n; i++) s.fromWorker({ k: 'msg', m: { t: 'stats', ...m } });
  };
  stats(40, { rate: 3600, keep: 0, via: 'ws' }); // 畫面一直沒動：起點不是量到的能力
  assert.deepEqual([lastRate(), lastRate(true)], [0, 0]);
  stats(20, { rate: 5000, keep: 5000, via: 'ws' });
  assert.deepEqual([lastRate(), lastRate(true)], [5000, 0]);
  stats(29, { rate: 14000, keep: 14000, via: 'rtc' });
  assert.deepEqual([lastRate(), lastRate(true)], [5000, 0]);
  stats(1, { rate: 14000, keep: 14000, via: 'rtc' });
  assert.deepEqual([lastRate(), lastRate(true)], [5000, 14000]);
  stats(20, { rate: 4000, keep: 4000, via: 'ws' });
  assert.deepEqual([lastRate(), lastRate(true)], [4000, 14000]);
  stats(10, { rate: 4500, via: 'ws' }); // 舊的閘道
  assert.equal(lastRate(), 4500);
});

await test('量到的螢幕更新率太低就少要張數；50 Hz 以上照原設定', () => {
  assert.equal(screenHz([]), 0);
  assert.equal(screenHz(Array.from({ length: 19 }, () => 16.7)), 0);
  assert.equal(screenHz(Array.from({ length: 40 }, () => 33.3)), 30);
  const oneMissed = Array.from({ length: 40 }, (_, i) => (i === 5 || i === 9 ? 33.4 : 16.7));
  assert.equal(screenHz(oneMissed), 60); // 偶爾慢一格不算更新率低
  // 照螢幕真正的節拍產生時間戳記：skip＝漏掉的格、grid＝時間戳記的精細度、jit＝時間戳記自己的抖動
  const stamps = (hz, { skip = [], grid = 0.1, jit = 0 } = {}) => {
    const at = [];
    for (let k = 0; at.length < 40; k++) if (!skip.includes(k)) at.push(Math.round(((k * 1000) / hz + (k % 2 ? jit : -jit)) / grid) * grid);
    return at.slice(1).map((v, i) => v - at[i]);
  };
  for (const hz of [24, 30, 50, 60, 75, 90, 120, 144, 165, 180, 240]) {
    for (const o of [{}, { grid: 1 }, { skip: [5, 6, 20] }, { skip: [5, 6, 20, 21, 30], grid: 1 }, { skip: Array.from({ length: 12 }, (_, k) => k + 8) }]) {
      assert.ok(Math.abs(refreshHz(stamps(hz, o)) - hz) <= hz * 0.03, `${hz} ${JSON.stringify(o)} -> ${refreshHz(stamps(hz, o))}`);
    }
  }
  assert.equal(refreshHz(stamps(60, { jit: 1 })), 60);
  assert.equal(refreshHz(stamps(60, { skip: Array.from({ length: 30 }, (_, k) => 2 * k + 8) })), 60); // 多半都漏一格
  assert.equal(refreshHz([16, 17]), 0);
  assert.equal(fpsForScreen(60, 30), 30);
  assert.equal(fpsForScreen(90, 27), 30);
  assert.equal(fpsForScreen(60, 26), 24);
  assert.equal(fpsForScreen(60, 24), 24);
  assert.equal(fpsForScreen(60, 50), 60);
  assert.equal(fpsForScreen(60, 60), 60);
  assert.equal(fpsForScreen(120, 0), 120);
  const ip = (...n) => n.join('.');
  // 真的量到才降；沒量到（預設 60）照設定
  assert.deepEqual([shownFps(120, 60, true), shownFps(120, 60, false), shownFps(120, 120, true), shownFps(120, 119, true)], [60, 120, 120, 120]);
  assert.deepEqual([shownFps(120, 100, true), shownFps(120, 180, true), shownFps(90, 60, true), shownFps(60, 50, true), shownFps(60, 30, true)], [90, 120, 60, 60, 30]);
  assert.deepEqual([needsPacing(180, 60), needsPacing(120, 60), needsPacing(60, 60), needsPacing(75, 60), needsPacing(180, 0), needsPacing(60, 180)], [true, true, false, false, false, false]);
  assert.deepEqual([ip(192, 168, 1, 2), ip(10, 0, 0, 1), ip(172, 16, 0, 1), 'pc.local', '[fd00::1]'].map(lanHost), [true, true, true, true, true]);
  assert.deepEqual([ip(100, 64, 0, 1), ip(172, 32, 0, 1), ip(8, 8, 8, 8), 'play.example.com', '', undefined].map(lanHost), [false, false, false, false, false, false]);
  assert.equal(entryLimit(1920, 1080, 60, 'play.example.com'), 12442);
  assert.equal(entryLimit(1920, 1080, 60, ip(192, 168, 1, 2)), 30000);
});

// ── 輸入的開關（M1） ──
function surface(mode = 'direct') {
  const sent = [];
  const el = target({ setPointerCapture() {}, getBoundingClientRect: () => ({ left: 0, top: 0, width: 100, height: 100 }) });
  globalThis.window = target();
  globalThis.document = target({ hidden: false, pointerLockElement: null, hasFocus: () => true });
  let input = null;
  const gate = new InputGate({ send: (b) => sent.push(b), release: () => input.releaseAll() });
  input = new SurfaceInput(el, {
    send: (b, mv) => gate.send(b, mv), video: () => ({ w: 100, h: 100, fill: false }), mode: () => mode, blocked: () => false,
  });
  return { sent, el, gate, input };
}
const press = (el, type, buttons, more = {}) => el.fire(type, { pointerType: 'mouse', button: 0, buttons, clientX: 5, clientY: 5, pointerId: 1, ...more });

await test('線路停住時先放開，恢復後再放開一次才收新的，不補按', () => {
  const { sent, el, gate } = surface();
  gate.set(true);
  assert.deepEqual(kinds(sent), [RELEASE]);
  window.fire('keydown', { code: 'KeyW' });
  press(el, 'pointerdown', 1);
  sent.length = 0;
  gate.set(false);
  assert.deepEqual(kinds(sent), [RELEASE], '停送之前要先放開');
  gate.set(false);
  window.fire('keyup', { code: 'KeyW' });
  press(el, 'pointerup', 0);
  window.fire('keydown', { code: 'KeyA' });
  assert.equal(sent.length, 1); // 關著的時候什麼都不送
  gate.set(true);
  assert.deepEqual(kinds(sent), [RELEASE, RELEASE]);
  window.fire('keydown', { code: 'KeyA', repeat: true }); // 一直按著的
  assert.equal(sent.length, 2);
  window.fire('keyup', { code: 'KeyA' });
  assert.equal(sent.length, 2);
  window.fire('keydown', { code: 'KeyA' });
  assert.equal(sent.length, 3);
  gate.set(true); // 已經開著就不動
  assert.equal(sent.length, 3);
});

await test('切到背景與回來都放開；用點擊回到視窗的那一下不切掉', () => {
  const { sent, el, gate } = surface();
  gate.set(true);
  sent.length = 0;
  document.hidden = true;
  document.fire('visibilitychange');
  document.hidden = false;
  document.fire('visibilitychange');
  assert.deepEqual(kinds(sent), [RELEASE, RELEASE]);
  window.fire('focus');
  assert.equal(sent.length, 3);
  press(el, 'pointerdown', 1);
  const n = sent.length;
  window.fire('focus');
  assert.equal(sent.length, n);
});

// ── 滑鼠移動（§REVIEW-1224 P10-3） ──
await test('滑鼠一動就送，之後最密 4 ms 併成一則，位移不多不少', async () => {
  const { sent, el, gate, input } = surface();
  gate.set(true);
  sent.length = 0;
  const at = [];
  const send = input.send;
  input.send = (b, mv) => {
    at.push(now);
    send(b, mv);
  };
  let frames = 0; // 只有舊的做法才等下一次螢幕更新
  const old = globalThis.requestAnimationFrame;
  globalThis.requestAnimationFrame = () => ++frames;
  document.pointerLockElement = el;
  const began = now;
  let x = 0;
  for (let i = 0; i < 40; i++) { // 1000 Hz 的滑鼠
    const dx = (i % 5) - 1;
    x += dx;
    el.fire('pointerrawupdate', { pointerType: 'mouse', movementX: dx, movementY: 1 });
    if (i % 16 === 15) el.fire('pointermove', { pointerType: 'mouse', button: -1, buttons: 0, movementX: 16, movementY: 16 }); // 同一段位移，不可以再算一次
    await pass(1);
  }
  await pass(20);
  const moves = sent.map((b) => new DataView(b));
  assert.equal(moves.reduce((n, d) => n + d.getInt16(1, true), 0), x);
  assert.equal(moves.reduce((n, d) => n + d.getInt16(3, true), 0), 40);
  assert.equal(at[0], began);
  assert.ok(at.slice(1).every((t, i) => t - at[i] >= 4), at.join());
  assert.ok(at.length >= 9 && at.length <= 12, String(at.length));
  assert.equal(frames, 0);
  // 移動之後馬上點：先送完再送按鍵
  sent.length = 0;
  el.fire('pointerrawupdate', { pointerType: 'mouse', movementX: 3, movementY: 0 });
  el.fire('pointerrawupdate', { pointerType: 'mouse', movementX: 4, movementY: 0 });
  press(el, 'pointerdown', 1);
  assert.deepEqual(kinds(sent), [0x10, 0x10, 0x12]);
  assert.equal(new DataView(sent[1]).getInt16(1, true), 4);
  // 全部放開之後，還在等的那一段不可以再送
  await pass(20);
  el.fire('pointerrawupdate', { pointerType: 'mouse', movementX: 1, movementY: 0 });
  el.fire('pointerrawupdate', { pointerType: 'mouse', movementX: 1, movementY: 0 });
  input.releaseAll();
  sent.length = 0;
  await pass(20);
  assert.equal(sent.length, 0);
  globalThis.requestAnimationFrame = old;
});

await test('沒有鎖住滑鼠時送最後的位置', async () => {
  const { sent, el, gate } = surface();
  gate.set(true);
  sent.length = 0;
  el.fire('pointerrawupdate', { pointerType: 'mouse', clientX: 10, clientY: 20 });
  el.fire('pointerrawupdate', { pointerType: 'mouse', clientX: 30, clientY: 20 });
  el.fire('pointerrawupdate', { pointerType: 'mouse', clientX: 50, clientY: 20 });
  el.fire('pointerrawupdate', { pointerType: 'touch', clientX: 90, clientY: 90 });
  await pass(20);
  assert.deepEqual(sent.map((b) => new DataView(b).getUint16(1, true)), [0.1, 0.5].map((v) => Math.round(v * 65535)));
});

await test('瀏覽器沒有 pointerrawupdate，或給的沒有位移：照舊用 pointermove', () => {
  const { sent, el, gate } = surface();
  gate.set(true);
  sent.length = 0;
  let frame = null;
  const old = globalThis.requestAnimationFrame;
  globalThis.requestAnimationFrame = (f) => ((frame = f), 1);
  document.pointerLockElement = el;
  const move = (n, dx) => el.fire(n, { pointerType: 'mouse', button: -1, buttons: 0, movementX: dx, movementY: 0 });
  for (const raw of [false, true]) {
    sent.length = 0;
    for (const dx of [2, 3]) {
      if (raw) move('pointerrawupdate', 0);
      move('pointermove', dx);
    }
    assert.equal(sent.length, 0); // 等下一次螢幕更新
    frame();
    assert.deepEqual(sent.map((b) => new DataView(b).getInt16(1, true)), [5]);
  }
  globalThis.requestAnimationFrame = old;
});

await test('手把：恢復時還按著的不算，放開再按才送，搖桿照送', () => {
  const button = (on) => ({ pressed: on, value: on ? 1 : 0 });
  const pad = { index: 0, id: 'xbox', mapping: 'standard', connected: true, axes: [0, 0, 0, 0], buttons: Array.from({ length: 17 }, () => button(false)) };
  pads = [pad];
  const sent = [];
  const g = new Gamepads({ send: (b) => sent.push(new DataView(b)), swap: () => false });
  const last = () => sent.at(-1);
  const clear = () => sent.length = 0;
  pad.buttons[0] = pad.buttons[7] = button(true);
  g.poll();
  const pressed = new Uint8Array(last().buffer).join();
  g.rest();
  g.resync();
  clear();
  pad.axes = [1, 0, 0, 0];
  g.poll();
  const muted = new Uint8Array(last().buffer);
  pad.buttons[0] = pad.buttons[7] = button(false);
  clear();
  g.poll();
  assert.equal(sent.length, 0, '主機本來就認為是放開的');
  assert.notEqual(muted.join(), pressed);
  pad.axes = [0, 0, 0, 0];
  pad.buttons[0] = pad.buttons[7] = button(true);
  g.poll();
  assert.equal(new Uint8Array(last().buffer).join(), pressed);
  // 只放開其中一顆
  g.rest();
  g.resync();
  g.poll();
  clear();
  pad.buttons[0] = button(false);
  g.poll();
  pad.buttons[0] = button(true);
  g.poll();
  const again = new Uint8Array(last().buffer).join();
  assert.notEqual(again, pressed); // 板機還沒放開過
  pad.buttons[7] = button(false);
  g.poll();
  pad.buttons[7] = button(true);
  g.poll();
  assert.equal(new Uint8Array(last().buffer).join(), pressed);
  assert.ok(PAD.A);
});

// ── 解碼失敗（M4） ──
await test('換格式、降解析度、等一下，最後一定停', () => {
  const r = new DecodeRecovery();
  assert.equal(r.next(true, 1920 * 1080, 0), 'codec');
  assert.equal(r.next(false, 1920 * 1080, 1), 'small');
  assert.equal(r.next(true, SMALL_AREA, 2), 'codec');
  assert.equal(r.next(false, SMALL_AREA, 3), 'wait');
  let steps = 0;
  while (r.next(true, SMALL_AREA, 4) !== 'stop') assert.ok(++steps < 20);
  assert.equal(r.next(true, SMALL_AREA, 400000), 'codec'); // 很久以前的不算
  assert.equal(new DecodeRecovery().next(false, SMALL_AREA, 0), 'wait');
});

const video = (codec, w = 1280, h = 720) => ({ k: 'msg', m: { t: 'video', codec, w, h, fps: 60 } });
globalThis.VideoDecoder = { isConfigSupported: async (c) => ({ supported: /^(avc|hev)/.test(c.codec) }) };
settings.res = '1080';

await test('場次：每一種都失敗後停下來，重試會從頭再來', async () => {
  const { s, sent, events } = session();
  s.caps = { track: false };
  s.mode = Promise.resolve('0');
  s.size = { w: 1920, h: 1080 };
  const step = async (codec, w, h) => {
    s.fromWorker({ k: 'link', state: 'open', attempt: 0 });
    s.fromWorker(video(codec, w, h));
    s.fromWorker({ k: 'fatal', codec });
    await settle();
    return sent.filter((x) => x[0] === 'restart').at(-1)?.[1];
  };
  let start = await step('avc1.64002A', 1920, 1080);
  assert.deepEqual(start.codecs, ['hevc']);
  s.fromWorker({ k: 'fatal', codec: 'avc1.64002A' }); // 重新連線之前說的，不可以再算一次
  await settle();
  start = await step('hev1.1.6.L123.B0', 1920, 1080);
  assert.deepEqual([start.w, start.h, start.codecs.join()], [1280, 720, 'hevc,h264']);
  start = await step('avc1.64002A');
  assert.deepEqual(start.codecs, ['hevc']);
  await step('hev1.1.6.L123.B0');
  assert.equal(events.filter((e) => e[0] === 'giveUp').length, 0);
  await pass(13000);
  assert.equal(events.filter((e) => e[0] === 'giveUp').length, 1);
  assert.equal(sent.at(-1)[0], 'halt');
  const names = events.map((e) => e[0]);
  assert.deepEqual(names.filter((n) => ['fatal', 'smaller', 'giveUp'].includes(n)), ['fatal', 'smaller', 'fatal', 'giveUp']);
  await s.again();
  start = sent.filter((x) => x[0] === 'restart').at(-1)[1];
  assert.deepEqual([start.w, start.codecs.join()], [1920, 'hevc,h264']);
});

await test('說開始送了卻沒有畫面：等夠久就停，在背景不算', async () => {
  const { s, events } = session();
  const gave = () => events.some((e) => e[0] === 'giveUp');
  s.fromWorker({ k: 'msg', m: { t: 'stage', s: 'streaming' } });
  document.hidden = true;
  await pass(70000);
  assert.equal(gave(), false);
  document.hidden = false;
  await pass(31000);
  assert.equal(gave(), true);
  const b = session();
  b.s.fromWorker({ k: 'msg', m: { t: 'stage', s: 'streaming' } });
  b.s.fromWorker({ k: 'first' });
  await pass(70000);
  assert.equal(b.events.some((e) => e[0] === 'giveUp'), false);
});

await test('太慢時降一階：先降張數，最低或補幀降不了才降大小', () => {
  const area1080 = 1920 * 1080;
  const area720 = 1280 * 720;
  assert.deepEqual(qualityStep(false, 60, area1080), { fps: 30 });
  assert.deepEqual(qualityStep(false, 30, area1080), { fps: 20 });
  assert.deepEqual(qualityStep(false, 20, area1080), { area: area720 });
  assert.deepEqual(qualityStep(false, 20, area720), { area: 854 * 480 });
  assert.equal(qualityStep(false, 20, 856 * 480), null);
  assert.deepEqual(qualityStep(true, 120, area1080), { fps: 60 });
  assert.deepEqual(qualityStep(true, 60, area1080), { area: area720 }); // 主機至少送 30，降張數沒用
  assert.equal(nextFps(120), 60);
  assert.equal(nextFps(60), 30);
  assert.equal(nextFps(30), 20);
  assert.equal(nextFps(20), 0);
  assert.equal(nextArea(2560 * 1440), area1080);
  assert.equal(nextArea(area1080), area720);
  assert.equal(nextArea(area720), 854 * 480);
  assert.equal(nextArea(856 * 480), 0);
});

await test('品質看門狗：開場、網路掉包、解碼延遲長都不算，連續來不及畫才算', () => {
  const stat = (o = {}) => ({ source: 'ws', fps: 60, dropped: 0, behind: 0, decodeMs: 5, target: 60, ...o });
  const slow = { fps: 40, behind: 20 };
  const warmed = () => {
    const w = new QualityWatch();
    for (let i = 0; i < 8; i++) assert.equal(w.feed(stat({ fps: 0, behind: 60 })), false); // 開場 8 秒
    return w;
  };
  const a = warmed();
  for (let i = 0; i < 5; i++) assert.equal(a.feed(stat(slow)), false);
  assert.equal(a.feed(stat(slow)), true); // 連續 6 秒
  const b = warmed();
  for (let i = 0; i < 30; i++) assert.equal(b.feed(stat(i % 5 === 4 ? {} : slow)), false); // 一陣一陣的不算
  for (let i = 0; i < 30; i++) assert.equal(b.feed(stat({ fps: 20, dropped: 40 })), false); // 等關鍵幀丟掉的是線路問題
  for (let i = 0; i < 30; i++) assert.equal(b.feed(stat({ decodeMs: 60 })), false); // 延遲長但每張都畫得出來
  for (let i = 0; i < 30; i++) assert.equal(b.feed(stat({ fps: 3, behind: 2 })), false); // 畫面本來就少
  for (let i = 0; i < 5; i++) b.feed(stat(slow));
  for (let i = 0; i < 9; i++) assert.equal(b.feed(stat({ ...slow, source: 'rtc' })), false); // 換路重新算
});

await test('畫布轉不動才直接播：看 turns／Hz、顯示張數與解出來沒顯示或 undecoded，不看單次尖峰', () => {
  const measured = { source: 'rtc', target: 60, hz: 59, turns: 31, fps: 20, decoded: 34.7, undecoded: 6, stalls: 0.2, drawMs: 4.8, drawMax: 90, behind: 20, dropped: 14 };
  assert.equal(canvasSlow(measured), true); // 電視實測：平均畫很快、decoded 不到目標、stalls 不是 0 也換
  assert.equal(canvasSlow({ ...measured, decoded: 35, undecoded: 0, stalls: 0 }), true); // 有解出來卻沒顯示即可
  assert.equal(canvasSlow({ ...measured, decoded: 20, fps: 20, undecoded: 6, stalls: 5 }), true); // 或是有 undecoded
  assert.equal(canvasSlow({ ...measured, turns: 44, hz: 59 }), true); // 44 < 59 * 0.75
  assert.equal(canvasSlow({ ...measured, turns: 45, hz: 59 }), false); // 45 >= 44.25：迴圈沒有明顯變慢
  assert.equal(canvasSlow({ ...measured, turns: 59, fps: 20, decoded: 20, undecoded: 40, stalls: 5 }), false); // 解碼慢但迴圈轉得滿
  assert.equal(canvasSlow({ ...measured, turns: 59, fps: 59, decoded: 59, undecoded: 0 }), false); // 強裝置
  assert.equal(canvasSlow({ ...measured, turns: 59, fps: 20, drawMs: 1, drawMax: 500 }), false); // 單次畫圖尖峰不算
  assert.equal(canvasSlow({ ...measured, fps: 48, turns: 31 }), false); // 顯示張數達 target 八成
  assert.equal(canvasSlow({ ...measured, turns: 50, hz: 60, target: 120, fps: 40, decoded: 45, undecoded: 0 }), false); // min(60,120)=60，50 沒低於 45
  assert.equal(canvasSlow({ ...measured, turns: 20, hz: 60, target: 120, fps: 40, decoded: 45, undecoded: 0 }), true); // 1920x120 時低於 60 的 0.75 倍
  assert.equal(canvasSlow({ ...measured, fps: 20, decoded: 20, undecoded: 0, dropped: 40, behind: 0 }), false); // 網路掉張：沒有解出來沒顯示的
  assert.equal(canvasSlow({ ...measured, turns: 8, fps: 5, decoded: 5, undecoded: 0, dropped: 0, behind: 0 }), false); // 主機畫面靜止
  assert.equal(canvasSlow({ ...measured, target: 15, hz: 60, turns: 8, fps: 4, decoded: 15, undecoded: 0 }), false); // 本來就很少張
  assert.equal(canvasSlow({ ...measured, direct: true }), false); // 直接播自己的統計不觸發
  assert.equal(canvasSlow({ ...measured, hidden: true }), false); // 背景不算
  assert.equal(canvasSlow(null), false);

  const w = new DirectWatch();
  for (let i = 0; i < 4; i++) assert.equal(w.feed(measured), false); // 開場暖機
  assert.equal(w.feed(measured), false);
  assert.equal(w.feed(measured), false);
  assert.equal(w.feed({ ...measured, turns: 59, fps: 59, decoded: 59, undecoded: 0 }), false); // 中間好了就重新算
  assert.equal(w.feed(measured), false);
  assert.equal(w.feed(measured), false);
  assert.equal(w.feed(measured), true); // 連續三秒才換（第 7 秒，早於 QualityWatch 的暖機 8＋6 秒）
  assert.equal(w.feed(measured), false); // 換過就重新算

  const strong = new DirectWatch();
  for (let i = 0; i < 60; i++) {
    assert.equal(strong.feed({ source: 'rtc', target: 120, hz: 120, turns: 119, fps: 119, decoded: 120, undecoded: 0, drawMs: 1.2, drawMax: 9, behind: 1, dropped: 1 }), false);
  }
  const decodeSlow = new DirectWatch();
  let switched = false;
  for (let i = 0; i < 60; i++) {
    switched ||= decodeSlow.feed({ source: 'rtc', target: 60, hz: 59, turns: 59, fps: 20, decoded: 20, undecoded: 40, stalls: 1, behind: 0, dropped: 40 });
  }
  assert.equal(switched, false);
  const networkSlow = new DirectWatch();
  switched = false;
  for (let i = 0; i < 60; i++) networkSlow.feed({ source: 'ws', target: 60, hz: 59, turns: 31, fps: 20, decoded: 20, undecoded: 0, stalls: 0, behind: 0, dropped: 40 }) && (switched = true);
  assert.equal(switched, false);
  const still = new DirectWatch();
  switched = false;
  for (let i = 0; i < 60; i++) still.feed({ source: 'rtc', target: 60, hz: 59, turns: 8, fps: 5, decoded: 5, undecoded: 0, stalls: 0, behind: 0, dropped: 0 }) && (switched = true);
  assert.equal(switched, false);
  const directStats = new DirectWatch();
  switched = false;
  for (let i = 0; i < 60; i++) directStats.feed({ ...measured, direct: true }) && (switched = true);
  assert.equal(switched, false);
});

await test('記住這台裝置用直接播；過期、壞掉或忘掉就不再用', () => {
  localStorage.removeItem('viple.direct');
  assert.equal(directPreferred(), false);
  const now = Date.now();
  rememberDirect(now, true);
  assert.equal(directOverWs(now), true);
  rememberDirect(now + 36e5, true); // 續用不把期限往後延
  assert.equal(directPreferred(now + 36e5), true);
  assert.equal(directOverWs(now + 864e5 - 1), true);
  assert.equal(directOverWs(now + 864e5), false);
  rememberDirect(now);
  assert.equal(directOverWs(now), false);
  assert.equal(directPreferred(now), true);
  assert.equal(directPreferred(now + 7 * 864e5 - 1), true);
  assert.equal(directPreferred(now + 7 * 864e5), false); // 七天後失效
  assert.equal(directPreferred(now - 1), false); // 時間在未來不算
  forgetDirect();
  assert.equal(directPreferred(now), false);
  localStorage.setItem('viple.direct', '{bad');
  assert.equal(directPreferred(now), false);
  localStorage.setItem('viple.direct', JSON.stringify({ on: false, at: now }));
  assert.equal(directPreferred(now), false);
  localStorage.removeItem('viple.direct');
});

await test('解碼看門狗：暖機不算，解不完或積壓連續幾秒才算，單張慢但滿張不算', () => {
  const stat = (o = {}) => ({ source: 'ws', target: 120, fps: 120, decoded: 120, decodeMs: 30, undecoded: 0, stalls: 0, ...o });
  const bad = { undecoded: 70, stalls: 1 }; // 丟掉一半以上：這一秒算 2 分
  const a = new DecodeWatch();
  for (let i = 0; i < 5; i++) assert.equal(a.feed(stat(bad)), false); // 開場暖機
  assert.equal(a.feed(stat(bad)), false);
  assert.equal(a.feed(stat(bad)), true); // 暖機後第二秒（開場約 7 秒）
  const b = new DecodeWatch();
  for (let i = 0; i < 5; i++) b.feed(stat());
  for (let i = 0; i < 3; i++) assert.equal(b.feed(stat({ stalls: 1 })), false);
  assert.equal(b.feed(stat({ stalls: 1 })), true); // 每秒積壓一次，第四秒
  const c = new DecodeWatch();
  for (let i = 0; i < 30; i++) assert.equal(c.feed(stat({ decodeMs: 60 })), false); // 延遲長但每張都解得完
  const d = new DecodeWatch();
  for (let i = 0; i < 5; i++) d.feed(stat());
  assert.equal(d.feed(stat(bad)), false);
  for (let i = 0; i < 10; i++) assert.equal(d.feed(stat()), false); // 只壞一秒，視窗滑過去就不算
  const t = new DecodeWatch(); // 用處理器試解 AV1：隔幾秒積壓兩次就換
  for (let i = 0; i < 5; i++) assert.equal(t.feed(stat({ stalls: 1 }), true), false);
  assert.equal(t.feed(stat({ stalls: 1 }), true), false);
  for (let i = 0; i < 5; i++) assert.equal(t.feed(stat(), true), false);
  assert.equal(t.feed(stat({ stalls: 1 }), true), true);
  const e = new DecodeWatch();
  for (let i = 0; i < 5; i++) e.feed(stat(bad));
  for (let i = 0; i < 5; i++) assert.equal(e.feed(stat({ ...bad, source: 'rtc' })), false); // 換路重新暖機
  assert.equal(e.feed(stat({ ...bad, source: 'rtc' })), false);
  assert.equal(e.feed(stat({ ...bad, source: 'rtc' })), true);
});

await test('主機太慢時自動降張數，重試才回原本設定；在背景不降', async () => {
  const kept = { res: settings.res, fps: settings.fps, blend: settings.blend, auto: settings.auto };
  const oldVD = globalThis.VideoDecoder;
  Object.assign(settings, { res: '1080', fps: 60, blend: false, auto: false });
  globalThis.VideoDecoder = { isConfigSupported: async (c) => ({ supported: /^avc/.test(c.codec) }) };
  const { s, sent } = session();
  try {
    s.mode = Promise.resolve('0');
    s.linkState = 'open';
    await s.restart();
    assert.deepEqual([s.want.w, s.want.h, s.want.fps], [1920, 1080, 60]);
    sent.length = 0;
    const stat = (o = {}) => ({ k: 'stats', source: 'ws', fps: 60, decoded: 60, dropped: 0, decodeMs: 5, target: 60, ...o });
    for (let i = 0; i < 13; i++) s.fromWorker(stat({ fps: 30, behind: 30 })); // 8 秒暖機＋5 秒
    assert.equal(sent.filter((x) => x[0] === 'restart').length, 0);
    s.fromWorker(stat({ fps: 30, behind: 30 }));
    await settle();
    await settle();
    assert.equal(s.auto.fps, 30);
    const first = sent.filter((x) => x[0] === 'restart').at(-1)[1];
    assert.deepEqual([first.w, first.h, first.fps], [1920, 1080, 30]);
    // 在背景時再慢也不降
    s.setHidden(true);
    sent.length = 0;
    for (let i = 0; i < 20; i++) s.fromWorker(stat({ fps: 15, behind: 45 }));
    await settle();
    assert.equal(sent.filter((x) => x[0] === 'restart').length, 0);
    s.setHidden(false);
    sent.length = 0;
    await s.again();
    const back = sent.filter((x) => x[0] === 'restart').at(-1)[1];
    assert.deepEqual([back.w, back.h, back.fps], [1920, 1080, 60]);
    assert.deepEqual(s.auto, { fps: 0, area: 0 });
  } finally {
    Object.assign(settings, kept);
    if (oldVD === undefined) delete globalThis.VideoDecoder; else globalThis.VideoDecoder = oldVD;
  }
});

await test('解碼跟不上先換格式：原本張數與大小重連、降階與補幀封鎖重新來過、同場不來回', async () => {
  const kept = { res: settings.res, fps: settings.fps, blend: settings.blend, auto: settings.auto };
  const oldVD = globalThis.VideoDecoder;
  const oldCaps = navigator.mediaCapabilities;
  const oldInfo = console.info;
  const notes = [];
  console.info = (...a) => notes.push(a.join(' '));
  delete navigator.mediaCapabilities;
  allowBlend();
  localStorage.removeItem('viple.codecSlow');
  Object.assign(settings, { res: '1080', fps: 60, blend: false, auto: false });
  globalThis.VideoDecoder = class { static isConfigSupported = async () => ({ supported: true }); };
  const { s, sent } = session();
  const slow = (target, undecoded) => s.fromWorker({ k: 'stats', source: 'ws', fps: undecoded, decoded: undecoded, behind: target - undecoded, undecoded, stalls: 1, target });
  const restarts = () => sent.filter((x) => x[0] === 'restart');
  try {
    s.mode = Promise.resolve('0');
    s.linkState = 'open';
    await s.restart();
    assert.deepEqual(restarts().at(-1)[1].codecs, ['av1', 'hevc', 'h264']);
    s.fromWorker(video('av01.0.09M.08', 1920, 1080));
    sent.length = 0;
    s.auto = { fps: 30, area: 1280 * 720 };
    s.blendOff = 'slow';
    blockBlend('slow', { w: 1920, h: 1080, fps: 30, codec: 'av1' });
    settings.blend = true;
    for (let i = 0; i < 5; i++) slow(60, 20); // 暖機
    slow(60, 40);
    await settle();
    assert.equal(restarts().length, 0);
    slow(60, 40);
    await settle();
    await settle();
    assert.ok(notes.some((n) => n.includes('codec slow av1 -> hevc')), notes.join('\n'));
    assert.deepEqual(s.exclude, ['av1']);
    assert.deepEqual(s.auto, { fps: 0, area: 0 });
    assert.equal(s.blendOff, '');
    assert.equal(blendBlocked(1920 * 1080, 30), '');
    assert.equal(codecBlocked('av1', 1920 * 1080, 60), true);
    assert.equal(codecBlocked('av1', 1280 * 720, 60), false); // 輕一點的負載還可以再試
    const first = restarts().at(-1)[1];
    assert.deepEqual([first.w, first.h, first.fps, first.motion, first.codecs[0]], [1920, 1080, 30, true, 'hevc']);
    // HEVC 也解不動就換 H.264；H.264 再慢也不換格式，只走原本的降階
    s.fromWorker(video('hev1.1.6.L123.B0', 1920, 1080));
    sent.length = 0;
    for (let i = 0; i < 5; i++) slow(30, 10);
    slow(30, 20);
    slow(30, 20);
    await settle();
    await settle();
    assert.ok(notes.some((n) => n.includes('codec slow hevc -> h264')), notes.join('\n'));
    assert.deepEqual(s.exclude, ['av1', 'hevc']);
    assert.equal(restarts().at(-1)[1].codecs[0], 'h264');
    s.fromWorker(video('avc1.64002A', 1920, 1080));
    sent.length = 0;
    notes.length = 0;
    for (let i = 0; i < 5; i++) slow(30, 10);
    slow(30, 20);
    slow(30, 20);
    await settle();
    assert.equal(restarts().length, 0);
    assert.equal(notes.some((n) => n.includes('codec slow')), false);
    assert.deepEqual(s.exclude, ['av1', 'hevc']);
    // 沒補幀又要 120 張時，H.264 解不完就馬上降到 60
    s.want = { ...s.want, motion: false, shownFps: 120, fps: 120 };
    for (let i = 0; i < 5; i++) slow(120, 30);
    slow(120, 80);
    slow(120, 80);
    await settle();
    assert.equal(s.auto.fps, 60);
    assert.ok(notes.some((n) => n.includes('quality down fps=60 was=120')), notes.join('\n'));
  } finally {
    console.info = oldInfo;
    Object.assign(settings, kept);
    allowBlend();
    localStorage.removeItem('viple.codecSlow');
    if (oldCaps) navigator.mediaCapabilities = oldCaps;
    else delete navigator.mediaCapabilities;
    if (oldVD === undefined) delete globalThis.VideoDecoder;
    else globalThis.VideoDecoder = oldVD;
  }
});

await test('H.264 解不完才降的張數，之後 AV1 太慢換回 H.264 時不可以還原', async () => {
  const kept = { res: settings.res, fps: settings.fps, blend: settings.blend, auto: settings.auto };
  const oldVD = globalThis.VideoDecoder;
  const oldCaps = navigator.mediaCapabilities;
  const oldInfo = console.info;
  console.info = () => {};
  localStorage.removeItem('viple.codecSlow');
  Object.assign(settings, { res: '1080', fps: 120, blend: false, auto: false });
  globalThis.VideoDecoder = class { static isConfigSupported = async () => ({ supported: true }); };
  // AV1、HEVC 的硬體解碼只到 60 張的裝置：120 張時只剩 H.264 可選
  navigator.mediaCapabilities = {
    decodingInfo: async ({ video: v }) => {
      const ok = /avc/.test(v.contentType) || v.framerate <= 60;
      return { supported: true, powerEfficient: ok, smooth: ok };
    },
  };
  const { s, sent } = session();
  const slow = (target, undecoded) => s.fromWorker({ k: 'stats', source: 'ws', fps: undecoded, decoded: undecoded, behind: target - undecoded, undecoded, stalls: 1, target });
  const last = () => sent.filter((x) => x[0] === 'restart').at(-1)[1];
  try {
    s.mode = Promise.resolve('0');
    s.linkState = 'open';
    await s.restart();
    assert.deepEqual([last().fps, last().codecs[0]], [120, 'h264']);
    s.fromWorker(video('avc1.64002A', 1920, 1080));
    for (let i = 0; i < 5; i++) slow(120, 30); // 暖機
    slow(120, 80);
    slow(120, 80);
    await settle();
    await settle();
    assert.deepEqual([last().fps, s.auto.fps, s.auto.codec], [60, 60, 'h264']);
    const next = last().codecs[0]; // 60 張時又有更好的格式可以選
    assert.notEqual(next, 'h264');
    s.fromWorker(video(next === 'av1' ? 'av01.0.09M.08' : 'hev1.1.6.L123.B0', 1920, 1080));
    for (let i = 0; i < 5; i++) slow(60, 20);
    slow(60, 40);
    slow(60, 40);
    await settle();
    await settle();
    assert.ok(s.exclude.includes(next));
    assert.deepEqual([last().fps, s.auto.fps], [60, 60], '120 張已經知道解不完，不可以再試一次');
    // 使用者按重試才全部重來
    await s.again();
    assert.equal(last().fps, 120);
    assert.deepEqual(s.auto, { fps: 0, area: 0 });
  } finally {
    console.info = oldInfo;
    Object.assign(settings, kept);
    localStorage.removeItem('viple.codecSlow');
    if (oldCaps) navigator.mediaCapabilities = oldCaps;
    else delete navigator.mediaCapabilities;
    if (oldVD === undefined) delete globalThis.VideoDecoder;
    else globalThis.VideoDecoder = oldVD;
  }
});

// ── WebRTC 直連的解碼統計（主頁面降階） ──
const rtcStat = (o = {}) => ({ id: 'v', timestamp: 1000, framesReceived: 0, framesDecoded: 0, framesDropped: 0, packetsLost: 0, freezeCount: 0, ...o });
/** 把一次 getStats 的增量和進 FrameWatch，類似 receiver 每 250 毫秒取樣一次 */
const frameAdd = (w, prev, d = {}, ms = 250) => {
  const next = rtcStat({
    ...prev,
    timestamp: prev.timestamp + ms,
    framesReceived: prev.framesReceived + (d.received || 0),
    framesDecoded: prev.framesDecoded + (d.decoded || 0),
    framesDropped: prev.framesDropped + (d.dropped || 0),
    packetsLost: prev.packetsLost + (d.lost || 0),
    freezeCount: prev.freezeCount + (d.freeze || 0),
  });
  w.add(prev, next);
  return next;
};
/** 一整秒的數字（四個 250 毫秒取樣） */
const frameSec = (w, prev, received, decoded, more = {}) => {
  let s = prev;
  for (let i = 0; i < 4; i++) {
    s = frameAdd(w, s, { received: received / 4, decoded: decoded / 4, dropped: (more.dropped || 0) / 4, lost: (more.lost || 0) / 4, freeze: (more.freeze || 0) / 4 });
  }
  return s;
};
const qStat = (fps, behind, target = 60, source = 'rtc') => ({ source, fps, behind, target });

await test('WebRTC 解碼統計：強的 60/60 不算，收到 60 只解出 28 連續才算；降一階後照新門檻重算', () => {
  const q = new QualityWatch();
  for (let i = 0; i < 8; i++) assert.equal(q.feed(qStat(60, 0)), false); // 暖機
  const w = new FrameWatch();
  let st = rtcStat();
  for (let i = 0; i < 12; i++) {
    st = frameSec(w, st, 60, 60);
    assert.equal(w.take(), 0);
    assert.equal(q.feed(qStat(60, 0)), false);
  }
  const ww = new FrameWatch();
  let sw = rtcStat();
  const qw = new QualityWatch();
  for (let i = 0; i < 8; i++) assert.equal(qw.feed(qStat(28, 32)), false); // 暖機只看不降
  for (let i = 0; i < 5; i++) {
    sw = frameSec(ww, sw, 60, 28);
    assert.equal(ww.take(), 32);
    assert.equal(qw.feed(qStat(28, 32)), false);
  }
  sw = frameSec(ww, sw, 60, 28);
  assert.equal(ww.take(), 32);
  assert.equal(qw.feed(qStat(28, 32)), true); // 第 6 秒才降
  // 降一階後目標改成 30 張：重新暖機，26/30 不再降；10/30 還是會降
  const q30 = new QualityWatch();
  const w30 = new FrameWatch();
  let s30 = rtcStat();
  for (let i = 0; i < 8; i++) assert.equal(q30.feed(qStat(26, 4, 30)), false);
  for (let i = 0; i < 10; i++) {
    s30 = frameSec(w30, s30, 30, 26);
    assert.equal(w30.take(), 4);
    assert.equal(q30.feed(qStat(26, 4, 30)), false);
  }
  const q30b = new QualityWatch();
  for (let i = 0; i < 8; i++) assert.equal(q30b.feed(qStat(10, 20, 30)), false);
  for (let i = 0; i < 5; i++) assert.equal(q30b.feed(qStat(10, 20, 30)), false);
  assert.equal(q30b.feed(qStat(10, 20, 30)), true);
});

await test('WebRTC 解碼統計：缺 framesReceived／framesDecoded 回 0，其他欄位缺也不影響', () => {
  const base = rtcStat({ timestamp: 1000, framesReceived: 100, framesDecoded: 80, framesDropped: 2, packetsLost: 1 });
  const next = (o = {}) => rtcStat({ ...base, timestamp: 2000, framesReceived: 160, framesDecoded: 108, ...o });
  for (const key of ['framesReceived', 'framesDecoded']) {
    const w = new FrameWatch();
    const a = { ...base };
    const b = next();
    delete b[key];
    w.add(a, b);
    assert.equal(w.take(), 0, `缺 ${key} 這一秒`);
    w.add(b, next({ timestamp: 3000 }));
    assert.equal(w.take(), 0, `下一個樣本補回來也要等下一個樣本才當起點`);
  }
  { // 缺難得的欄位就照算 received - decoded
    const w = new FrameWatch();
    const a = { id: 'v', timestamp: 1000, framesReceived: 100, framesDecoded: 80 };
    const b = { id: 'v', timestamp: 2000, framesReceived: 160, framesDecoded: 108 };
    w.add(a, b);
    assert.equal(w.take(), 32);
  }
  { // 四個欄位都缺也不能出現 NaN
    const w = new FrameWatch();
    const a = { id: 'v', timestamp: 1000, framesReceived: 0, framesDecoded: 0 };
    const b = { id: 'v', timestamp: 2000, framesReceived: 60, framesDecoded: 28 };
    w.add(a, b);
    assert.equal(w.take(), 32);
  }
});

await test('WebRTC 解碼統計：掉包後等關鍵幀的那段不算裝置慢', () => {
  const w = new FrameWatch();
  let st = rtcStat();
  st = frameSec(w, st, 60, 60);
  assert.equal(w.take(), 0);
  st = frameSec(w, st, 60, 20, { lost: 8 }); // 掉包這一秒
  assert.equal(w.take(), 0);
  for (let i = 0; i < 2; i++) {
    st = frameSec(w, st, 60, 0); // 還沒等到關鍵幀
    assert.equal(w.take(), 0);
  }
  st = frameSec(w, st, 60, 60); // 關鍵幀回來，先算恢復
  assert.equal(w.take(), 0);
  st = frameSec(w, st, 60, 28); // 恢復之後真的解不動才記
  assert.equal(w.take(), 32);
});

await test('WebRTC 解碼統計：線路停一下再一次補來一批，解碼快的裝置不會被降', () => {
  const w = new FrameWatch();
  let st = rtcStat();
  const q = new QualityWatch();
  for (let i = 0; i < 8; i++) assert.equal(q.feed(qStat(60, 0)), false); // 暖機
  let sawStall = false;
  for (let i = 0; i < 40; i++) {
    // 每 5 秒停一下：那一秒底只解到 30，下一秒補完上一批解出 90
    let dec = 60;
    if (i % 5 === 1) dec = 30;
    else if (i % 5 === 2) dec = 90;
    st = frameSec(w, st, 60, dec);
    const behind = w.take();
    if (i % 5 === 1) {
      sawStall = true;
      assert.equal(behind, 30);
    } else if (i % 5 === 2) assert.equal(behind, 0, '補完就抵銷，不可以一直算');
    else assert.equal(behind, 0);
    assert.equal(q.feed(qStat(Math.min(60, dec), behind)), false, `第 ${i} 秒`);
  }
  assert.ok(sawStall);
});

await test('WebRTC 解碼統計：靜止畫面主機少送不算裝置慢', () => {
  const still = new FrameWatch();
  let ss = rtcStat();
  const qs = new QualityWatch();
  for (let i = 0; i < 8; i++) assert.equal(qs.feed(qStat(2, 0)), false);
  for (let i = 0; i < 30; i++) {
    ss = frameSec(still, ss, 2, 2);
    assert.equal(still.take(), 0);
    assert.equal(qs.feed(qStat(2, 0)), false);
  }
});

await test('WebRTC 解碼統計：剛切到直連的暖機不算', () => {
  const q = new QualityWatch();
  for (let i = 0; i < 8; i++) assert.equal(q.feed(qStat(60, 0, 60, 'ws')), false);
  for (let i = 0; i < 8; i++) assert.equal(q.feed(qStat(0, 60, 60, 'rtc')), false); // 前 8 秒停住也不算
  for (let i = 0; i < 20; i++) assert.equal(q.feed(qStat(60, 0, 60, 'rtc')), false);
});

await test('WebRTC 解碼統計：分頁在背景或畫面凍住的那段不算，回來從新的基準算', () => {
  const w = new FrameWatch();
  let st = rtcStat();
  st = frameSec(w, st, 60, 60);
  assert.equal(w.take(), 0);
  const back = rtcStat({ ...st, timestamp: st.timestamp + 30000, framesReceived: st.framesReceived + 1800, framesDecoded: st.framesDecoded });
  w.add(st, back);
  assert.equal(w.take(), 0);
  st = frameSec(w, back, 60, 28); // 回到前景從新的基準算
  assert.equal(w.take(), 32);
  // 沒掉包卻凍住：多半是解不完，要算
  const f = new FrameWatch();
  frameSec(f, rtcStat(), 60, 10, { freeze: 1 });
  assert.equal(f.take(), 50);
});

await test('WebRTC 解碼統計：重新連線或計數器倒退的那一秒不算，下一筆重新算', () => {
  const w = new FrameWatch();
  let st = rtcStat();
  st = frameSec(w, st, 60, 28);
  assert.equal(w.take(), 32);
  // 同 id 的計數器歸零／倒退，而且同一秒已經先累了一部分也會整個丟掉
  st = frameAdd(w, st, { received: 30, decoded: 14 });
  const zero = rtcStat({ ...st, framesReceived: 0, framesDecoded: 0, timestamp: st.timestamp + 250 });
  w.add(st, zero);
  assert.equal(w.take(), 0);
  st = frameSec(w, zero, 60, 28);
  assert.equal(w.take(), 32);
  // 換一個 receiver id
  const other = rtcStat({ ...st, id: 'v2', timestamp: st.timestamp + 250, framesReceived: 5, framesDecoded: 2 });
  w.add(st, other);
  assert.equal(w.take(), 0);
  st = frameSec(w, other, 60, 28);
  assert.equal(w.take(), 32);
  // 重傳補到時 packetsLost 會變少；這不是重新連線，照算
  for (const key of ['framesDropped', 'packetsLost', 'freezeCount']) {
    const x = new FrameWatch();
    const a = rtcStat({ id: 'v', timestamp: 1000, framesReceived: 100, framesDecoded: 80, framesDropped: 10, packetsLost: 10, freezeCount: 10 });
    const b = rtcStat({ ...a, timestamp: 2000, framesReceived: 160, framesDecoded: 108 });
    b[key] = a[key] - 1;
    x.add(a, b);
    assert.equal(x.take(), 32, key);
  }
  // 時間倒退／停太久（分頁被暫停）也重新當起點
  const t = new FrameWatch();
  const a = rtcStat({ timestamp: 5000, framesReceived: 100, framesDecoded: 80 });
  const b = rtcStat({ ...a, timestamp: 4000, framesReceived: 160, framesDecoded: 108 });
  t.add(a, b);
  assert.equal(t.take(), 0);
});

await test('WebRTC 解碼統計：重傳讓掉包數下降又回升不算新掉包，整秒只看淨變化', () => {
  // 10 → 8 → 9：整秒淨變化是 -1，不是新的掉包
  const w = new FrameWatch();
  let st = rtcStat({ timestamp: 1000, framesReceived: 100, framesDecoded: 100, packetsLost: 10 });
  for (const lost of [8, 8, 8, 9]) st = frameAdd(w, st, { received: 15, decoded: 7, lost: lost - st.packetsLost });
  assert.equal(w.take(), 32);
  // 整秒淨增加才算掉包：10 → 8 → 12，淨 +2，這一秒跳過並等關鍵幀
  const g = new FrameWatch();
  let gs = rtcStat({ timestamp: 1000, framesReceived: 100, framesDecoded: 100, packetsLost: 10 });
  for (const lost of [8, 8, 12, 12]) gs = frameAdd(g, gs, { received: 15, decoded: 7, lost: lost - gs.packetsLost });
  assert.equal(g.take(), 0);
  gs = frameSec(g, gs, 60, 0); // 掉包後還沒等到關鍵幀
  assert.equal(g.take(), 0);
  gs = frameSec(g, gs, 60, 60); // 關鍵幀回來，先算恢復
  assert.equal(g.take(), 0);
  gs = frameSec(g, gs, 60, 28);
  assert.equal(g.take(), 32);
});

await test('WebRTC 解碼統計：切換直連、換 receiver、計數歸零都重新算掉包淨變化', () => {
  // 切換直連（reset）把半秒的起點 20 丟掉：新一秒 5→7 的淨增加要看得到
  const w = new FrameWatch();
  let st = rtcStat({ timestamp: 1000, framesReceived: 100, framesDecoded: 100, packetsLost: 20 });
  st = frameAdd(w, st, { received: 15, decoded: 7, lost: 0 });
  w.reset();
  st = rtcStat({ ...st, timestamp: st.timestamp + 250, framesReceived: st.framesReceived, framesDecoded: st.framesDecoded, packetsLost: 5 });
  st = frameSec(w, st, 60, 28, { lost: 2 });
  assert.equal(w.take(), 0);
  // 換 receiver：舊 receiver 的 20 不可以帶到新的
  const r = new FrameWatch();
  let rs = rtcStat({ id: 'v', timestamp: 1000, framesReceived: 100, framesDecoded: 100, packetsLost: 20 });
  rs = frameAdd(r, rs, { received: 15, decoded: 7, lost: 0 });
  const other = rtcStat({ ...rs, id: 'v2', timestamp: rs.timestamp + 250, framesReceived: rs.framesReceived + 15, framesDecoded: rs.framesDecoded + 7, packetsLost: 5 });
  r.add(rs, other);
  assert.equal(r.take(), 0);
  rs = frameSec(r, other, 60, 28, { lost: 2 });
  assert.equal(r.take(), 0);
  rs = frameSec(r, rs, 60, 28); // 掉包後等關鍵幀恢復的那一秒不算
  assert.equal(r.take(), 0);
  rs = frameSec(r, rs, 60, 28);
  assert.equal(r.take(), 32);
  // packetsLost 自己歸零而畫面照常增加：整秒淨變化是負的，不算掉包
  const z = new FrameWatch();
  let zs = rtcStat({ timestamp: 1000, framesReceived: 100, framesDecoded: 100, packetsLost: 20 });
  zs = frameAdd(z, zs, { received: 15, decoded: 7, lost: 0 });
  zs = frameAdd(z, zs, { received: 15, decoded: 7, lost: -20 });
  zs = frameAdd(z, zs, { received: 15, decoded: 7, lost: 0 });
  zs = frameAdd(z, zs, { received: 15, decoded: 7, lost: 0 });
  assert.equal(z.take(), 32);
  zs = frameSec(z, zs, 60, 28, { lost: 3 });
  assert.equal(z.take(), 0);
});

await test('WebRTC 弱裝置連續 6 秒慢仍會降', () => {
  const q = new QualityWatch();
  for (let i = 0; i < 8; i++) assert.equal(q.feed(qStat(28, 32)), false); // 暖機
  const w = new FrameWatch();
  let st = rtcStat();
  for (let sec = 0; sec < 6; sec++) {
    st = frameSec(w, st, 60, 28);
    assert.equal(w.take(), 32);
    assert.equal(q.feed(qStat(28, 32)), sec === 5, `第 ${sec + 1} 秒`);
  }
});

await test('WebRTC 弱裝置同時有零星重傳波動仍會降；真的有掉包的那一秒跳過', () => {
  const q = new QualityWatch();
  for (let i = 0; i < 8; i++) assert.equal(q.feed(qStat(28, 32)), false); // 暖機
  const w = new FrameWatch();
  let st = rtcStat({ timestamp: 0, framesReceived: 0, framesDecoded: 0, packetsLost: 10 });
  for (let sec = 0; sec < 6; sec++) {
    // 每秒 10→8→8→9：淨變化不為正，重傳補到的波動不是新的掉包
    for (const lost of [10, 8, 8, 9]) st = frameAdd(w, st, { received: 15, decoded: 7, lost: lost - st.packetsLost });
    assert.equal(w.take(), 32, `第 ${sec + 1} 秒`);
    assert.equal(q.feed(qStat(28, 32)), sec === 5, `第 ${sec + 1} 秒降階`);
  }
  // 真的有掉包：那一秒跳過，等關鍵幀恢復後連續 6 秒慢還是會降
  const q2 = new QualityWatch();
  const w2 = new FrameWatch();
  let s2 = rtcStat();
  for (let i = 0; i < 8; i++) assert.equal(q2.feed(qStat(28, 32)), false);
  s2 = frameSec(w2, s2, 60, 20, { lost: 2 });
  assert.equal(w2.take(), 0);
  assert.equal(q2.feed(qStat(20, 0)), false);
  s2 = frameSec(w2, s2, 60, 0);
  assert.equal(w2.take(), 0);
  s2 = frameSec(w2, s2, 60, 60);
  assert.equal(w2.take(), 0);
  for (let sec = 0; sec < 6; sec++) {
    s2 = frameSec(w2, s2, 60, 28);
    assert.equal(w2.take(), 32);
    assert.equal(q2.feed(qStat(28, 32)), sec === 5, `恢復後第 ${sec + 1} 秒`);
  }
});

await test('主頁面 RTC：session 把 receiver 算到的解不出張數加進 behind，降一階後重新算', async () => {
  const kept = { res: settings.res, fps: settings.fps, blend: settings.blend, auto: settings.auto };
  const oldVD = globalThis.VideoDecoder;
  Object.assign(settings, { res: '1080', fps: 60, blend: false, auto: false });
  globalThis.VideoDecoder = { isConfigSupported: async (c) => ({ supported: /^avc/.test(c.codec) }) };
  const { s, sent } = session();
  try {
    s.mode = Promise.resolve('0');
    s.linkState = 'open';
    await s.restart();
    sent.length = 0;
    let st = rtcStat({ timestamp: 0 });
    const tick = (received, decoded, target = 60) => {
      st = frameSec(s.rtc.frameWatch, st, received, decoded);
      s.fromWorker({ k: 'stats', source: 'rtc', fps: decoded, decoded, behind: 0, dropped: 0, target });
    };
    for (let i = 0; i < 8; i++) tick(60, 28); // 暖機
    for (let i = 0; i < 5; i++) tick(60, 28);
    await settle();
    assert.equal(sent.filter((x) => x[0] === 'restart').length, 0);
    tick(60, 28);
    await settle();
    await settle();
    assert.equal(s.auto.fps, 30); // 連續 6 秒降一階
    const first = sent.filter((x) => x[0] === 'restart').at(-1)[1];
    assert.deepEqual([first.w, first.h, first.fps], [1920, 1080, 30]);
    // 降完重新連線：新的 target=30，26/30 不該再降；10/30 連續才降
    sent.length = 0;
    st = rtcStat({ id: 'v2', timestamp: 0 });
    for (let i = 0; i < 8; i++) tick(30, 26, 30);
    for (let i = 0; i < 12; i++) tick(30, 26, 30);
    await settle();
    assert.equal(sent.filter((x) => x[0] === 'restart').length, 0);
    for (let i = 0; i < 5; i++) tick(30, 10, 30);
    await settle();
    assert.equal(sent.filter((x) => x[0] === 'restart').length, 0);
    tick(30, 10, 30);
    await settle();
    await settle();
    assert.equal(s.auto.fps, 20);
    // 在背景時 receiver 的數字也不降
    s.setHidden(true);
    sent.length = 0;
    st = rtcStat({ id: 'v3', timestamp: 0 });
    for (let i = 0; i < 20; i++) tick(60, 20, 60);
    await settle();
    assert.equal(sent.filter((x) => x[0] === 'restart').length, 0);
    s.setHidden(false);
  } finally {
    Object.assign(settings, kept);
    if (oldVD === undefined) delete globalThis.VideoDecoder; else globalThis.VideoDecoder = oldVD;
  }
});

/** 用假的解碼器每 decodeMs 解出一張，每 0.7 秒才一次補來四十幾張（超過 HARD_QUEUE）；前 quiet 張是主機送得少的時候，每 50 毫秒一張 */
const runBurstDecode = (decodeMs, quiet = 0, burstMs = 700, pause = 0) => {
  const was = [globalThis.VideoDecoder, performance.now, globalThis.EncodedVideoChunk];
  let clock = 1000;
  performance.now = () => clock;
  globalThis.EncodedVideoChunk = class { constructor(o) { Object.assign(this, o); } };
  let dec = null;
  globalThis.VideoDecoder = class {
    constructor(cb) { this.cb = cb; this.state = 'configured'; this.list = []; dec = this; }
    get decodeQueueSize() { return this.list.length; }
    configure() {}
    decode(c) { this.list.push(c.timestamp); }
    close() { this.state = 'closed'; }
    out() { if (this.list.length) this.cb.output({ timestamp: this.list.shift(), displayWidth: 1280, displayHeight: 720, metadata: () => ({}), close() {} }); }
  };
  try {
    let asked = Infinity;
    let backlogs = 0;
    const v = new VideoPipe(new Proxy({}, { get: (_, n) => (e) => {
      if (n === 'requestKey') asked = clock + 60;
      if (n === 'onEvent' && String(e).startsWith('video-backlog')) backlogs++;
    } }));
    v.configure({ via: 'ws', fps: 60, codec: 'avc1', w: 1280, h: 720 });
    const from = clock;
    let k = 0;
    let done = 0;
    const arrival = (n) => (n < quiet ? n * 50 : quiet * 50 + Math.ceil(((n - quiet) * 16.7) / burstMs) * burstMs);
    for (let t = 0; t < 6000; t++) {
      clock = from + t;
      while (k < 360 && arrival(k) <= t) {
        const key = !k || clock >= asked;
        if (key) asked = Infinity;
        const b = new DataView(new ArrayBuffer(18));
        [1, key ? 1 : 0].forEach((x, i) => b.setUint8(i, x));
        b.setUint32(4, k, true);
        b.setUint32(8, k * 16667, true);
        b.setUint16(16, k, true);
        v.packet(b.buffer);
        k++;
      }
      if (dec && dec.list.length && t - done >= decodeMs && t % 2000 <= 2000 - pause) { done = t; dec.out(); }
    }
    const c = { behind: v.count.behind, dropped: v.count.dropped, undecoded: v.count.undecoded, stalls: v.count.stalls, backlogs };
    v.dispose();
    return c;
  } finally {
    [globalThis.VideoDecoder, performance.now, globalThis.EncodedVideoChunk] = was;
  }
};

await test('一次到貨超過 HARD_QUEUE：弱的解碼器照樣記成來不及', () => {
  const slow = runBurstDecode(50);
  assert.ok(slow.dropped > 0 && slow.behind > 100, `weak ${JSON.stringify(slow)}`);
  assert.ok(slow.undecoded > 0 && slow.stalls > 0, `weak ${JSON.stringify(slow)}`); // 解不完的跟來不及畫的分開記
});

await test('跟得上、只是淺淺排著幾張：不丟、不要關鍵幀', () => {
  const steady = runBurstDecode(15, 0, 17, 100); // 每兩秒頓 100 ms，之後半秒內慢慢消化完
  assert.equal(steady.backlogs, 0, JSON.stringify(steady));
  const weak = runBurstDecode(25, 0, 17); // 一秒只解得出 40 張：照樣要丟
  assert.ok(weak.backlogs > 0 && weak.stalls > 0, JSON.stringify(weak));
});

await test('一次到貨超過 HARD_QUEUE：解碼快的裝置仍不算 behind', () => {
  const fast = runBurstDecode(5);
  assert.ok(fast.dropped > 0 && fast.behind === 0 && fast.undecoded === 0 && fast.stalls === 0, `fast ${JSON.stringify(fast)}`);
  const still = runBurstDecode(5, 40); // 靜止畫面每秒 20 張，之後才一大批：間隔長是送得少，不是解得慢
  assert.ok(still.dropped > 0 && still.behind === 0 && still.undecoded === 0 && still.stalls === 0, `still ${JSON.stringify(still)}`);
  // 純函式：積壓夠久看實際解出；太短看上一批實際輸出的間隔
  assert.equal(slowBacklog(200, 2, 0, 60), true);
  assert.equal(slowBacklog(200, 20, 0, 60), false);
  assert.equal(slowBacklog(0, 0, 50, 60), true);
  assert.equal(slowBacklog(0, 0, 5, 60), false);
  assert.equal(slowBacklog(0, 0, 0, 60), false); // 還沒量到之前不當慢
  assert.equal(slowBacklog(0, 0, 50, 0), false);
});

await test('佇列排空後不留舊的解碼間隔：之後一次補來一批，快的解碼器不算慢', () => {
  const was = [globalThis.VideoDecoder, performance.now, globalThis.EncodedVideoChunk];
  let clock = 1000;
  performance.now = () => clock;
  globalThis.EncodedVideoChunk = class { constructor(o) { Object.assign(this, o); } };
  let dec = null;
  globalThis.VideoDecoder = class {
    constructor(cb) { this.cb = cb; this.state = 'configured'; this.list = []; dec = this; }
    get decodeQueueSize() { return this.list.length; }
    configure() {}
    decode(c) { this.list.push(c.timestamp); }
    close() { this.state = 'closed'; }
    out() { if (this.list.length) this.cb.output({ timestamp: this.list.shift(), displayWidth: 1280, displayHeight: 720, metadata: () => ({}), close() {} }); }
  };
  try {
    const v = new VideoPipe(new Proxy({}, { get: () => () => {} }));
    v.configure({ via: 'ws', fps: 60, codec: 'avc1', w: 1280, h: 720 });
    let k = 0;
    const send = (key = false) => {
      const b = new DataView(new ArrayBuffer(18));
      b.setUint8(0, 1);
      b.setUint8(1, key ? 1 : 0);
      b.setUint32(4, k, true);
      b.setUint32(8, k * 16667, true);
      b.setUint16(16, k, true);
      v.packet(b.buffer);
      k++;
    };
    // 第一批積壓：一次進來 5 張，解碼間隔 60 毫秒，之後排空
    for (let i = 0; i < 5; i++) send(i === 0);
    for (let i = 0; i < 5; i++) {
      clock += 60;
      dec.out();
    }
    // 過了一陣子線路一次補來一批，解碼器本身很快：沒有可信的間隔就不算慢
    clock += 1000;
    for (let i = 0; i < 35; i++) send();
    assert.equal(v.slowDecode, false);
    assert.equal(v.count.behind, 0);
    assert.deepEqual(v.gaps, []);
    v.dispose();
  } finally {
    [globalThis.VideoDecoder, performance.now, globalThis.EncodedVideoChunk] = was;
  }
});

// ── 補幀停用（M5、L1） ──
await test('補不出來就要求完整的張數，並記住這台裝置', async () => {
  settings.blend = true;
  const { s, sent, events } = session();
  s.mode = Promise.resolve('0');
  s.motion = true;
  s.info.video = { w: 1920, h: 1080, fps: 30 };
  s.fromWorker({ k: 'blendOff', why: 'slow' });
  s.fromWorker({ k: 'blendOff', why: 'slow' });
  await settle();
  const restarts = sent.filter((x) => x[0] === 'restart');
  assert.equal(restarts.length, 1);
  assert.deepEqual([restarts[0][1].motion, restarts[0][1].fps], [false, 60]);
  assert.deepEqual(events.filter((e) => e[0] === 'blendOff'), [['blendOff', 'slow']]);
  assert.equal(s.info.blendOff, 'slow');
  assert.equal(blendBlocked(1920 * 1080, 30), 'slow');
  assert.equal(blendBlocked(1280 * 720, 30), ''); // 小一點的還可以試
  allowBlend();
  assert.equal(blendBlocked(1920 * 1080, 30), '');
  blockBlend('gl');
  assert.equal(blendBlocked(1280 * 720, 30), 'gl');
  allowBlend();
  settings.blend = false;
});

await test('格式與補幀太慢的記錄：同負載以上才擋，輕一點、換格式、太舊都可以再試', () => {
  localStorage.removeItem('viple.codecSlow');
  assert.equal(codecBlocked('av1', 1920 * 1080, 120), false);
  blockCodec('av1', { w: 1920, h: 1080, fps: 120 });
  assert.equal(codecBlocked('av1', 1920 * 1080, 120), true);
  assert.equal(codecBlocked('av1', 2560 * 1440, 120), true);
  assert.equal(codecBlocked('av1', 1920 * 1080, 60), false); // 張數少一半，負載輕一半
  assert.equal(codecBlocked('av1', 1280 * 720, 120), false); // 大小小一點也輕
  assert.equal(codecBlocked('hevc', 1920 * 1080, 120), false); // 換一種格式不受影響
  const stored = JSON.parse(localStorage.getItem('viple.codecSlow'));
  stored.av1.at = Date.now() - 8 * 864e5;
  localStorage.setItem('viple.codecSlow', JSON.stringify(stored));
  assert.equal(codecBlocked('av1', 1920 * 1080, 120), false); // 太舊了
  localStorage.removeItem('viple.codecSlow');

  blockBlend('slow', { w: 1920, h: 1080, fps: 30, codec: 'av1' });
  assert.equal(blendBlocked(1920 * 1080, 30, ['av1', 'h264']), 'slow');
  assert.equal(blendBlocked(1920 * 1080, 30, ['hevc', 'av1']), 'slow'); // 主機編不出第一種時實際用的是後面的，不可以每場都重試
  assert.equal(blendBlocked(1920 * 1080, 30, ['hevc', 'h264']), ''); // 換格式可以再試補幀
  assert.equal(blendBlocked(1920 * 1080, 30), 'slow'); // 沒給格式的舊呼叫照舊
  allowBlend();
  blockBlend('gl', { codec: 'av1' });
  assert.equal(blendBlocked(1920 * 1080, 30, ['hevc']), 'gl'); // 畫不起來跟格式無關
  allowBlend();
});

await test('太慢的補幀紀錄只記一天且要同量測版本；gl 維持七天', () => {
  const key = 'viple.blend';
  const put = (r) => localStorage.setItem(key, JSON.stringify(r));
  const slowRec = (at, v) => ({ why: 'slow', ...(v === undefined ? {} : { v }), area: 1920 * 1080, fps: 30, codec: 'av1', at });
  put(slowRec(Date.now() - 23 * 3600e3, BLEND_VERSION));
  assert.equal(blendBlocked(1920 * 1080, 30), 'slow');
  put(slowRec(Date.now() - 25 * 3600e3, BLEND_VERSION));
  assert.equal(blendBlocked(1920 * 1080, 30), ''); // 太慢的只記一天，不再是七天
  put(slowRec(Date.now() - 1000, BLEND_VERSION - 1));
  assert.equal(blendBlocked(1920 * 1080, 30), ''); // 量測版本不同不算
  put(slowRec(Date.now() - 1000, undefined));
  assert.equal(blendBlocked(1920 * 1080, 30), ''); // 沒有版本欄位的舊紀錄不算
  allowBlend();
  blockBlend('slow', { w: 1920, h: 1080, fps: 30, codec: 'av1' });
  assert.equal(JSON.parse(localStorage.getItem(key)).v, BLEND_VERSION);
  assert.equal(blendBlocked(1920 * 1080, 30), 'slow');
  put({ why: 'gl', area: 0, fps: 0, at: Date.now() - 2 * 864e5 });
  assert.equal(blendBlocked(1920 * 1080, 30), 'gl'); // gl 維持七天、與版本無關
  put({ why: 'gl', area: 0, fps: 0, at: Date.now() - 8 * 864e5 });
  assert.equal(blendBlocked(1920 * 1080, 30), '');
  allowBlend();
});

await test('#params 用這次真的會送的張數查紀錄：auto 降過張數後補幀回得來；換格式就再試的原意保留', async () => {
  const kept = { res: settings.res, fps: settings.fps, blend: settings.blend, auto: settings.auto };
  const oldVD = globalThis.VideoDecoder;
  const oldCaps = navigator.mediaCapabilities;
  delete navigator.mediaCapabilities;
  allowBlend();
  Object.assign(settings, { res: '1080', fps: 120, blend: true, auto: false });
  globalThis.VideoDecoder = { isConfigSupported: async (c) => ({ supported: /^avc/.test(c.codec) }) };
  const { s, sent } = session();
  const last = () => sent.filter((x) => x[0] === 'restart').at(-1)[1];
  try {
    s.mode = Promise.resolve('0');
    s.linkState = 'open';
    blockBlend('slow', { w: 1920, h: 1080, fps: 60, codec: 'h264' });
    await s.restart();
    assert.deepEqual([last().motion, last().fps, s.want.shownFps], [false, 120, 120]); // 還沒降時同負載照舊擋
    s.auto.fps = 60; // 這次真的只送 30，低於紀錄的 60，要能再試
    await s.restart();
    assert.deepEqual([last().motion, last().fps, s.want.shownFps], [true, 30, 60]);
    // 換了格式（紀錄是 av1 量出來的、這次只有 h264）就再試一次
    allowBlend();
    blockBlend('slow', { w: 1920, h: 1080, fps: 30, codec: 'av1' });
    s.auto = { fps: 0, area: 0 };
    await s.restart();
    assert.deepEqual([last().motion, last().fps, s.want.shownFps], [true, 60, 120]);
  } finally {
    Object.assign(settings, kept);
    allowBlend();
    if (oldCaps) navigator.mediaCapabilities = oldCaps;
    if (oldVD === undefined) delete globalThis.VideoDecoder;
    else globalThis.VideoDecoder = oldVD;
  }
});

await test('補幀太慢先降一階再補（120 顯示降到 60、主機送 30），還太慢才停用，最多多一次重連', async () => {
  const kept = { res: settings.res, fps: settings.fps, blend: settings.blend, auto: settings.auto };
  const oldVD = globalThis.VideoDecoder;
  const oldCaps = navigator.mediaCapabilities;
  const oldInfo = console.info;
  const notes = [];
  console.info = (...a) => notes.push(a.join(' '));
  delete navigator.mediaCapabilities;
  allowBlend();
  Object.assign(settings, { res: '1080', fps: 120, blend: true, auto: false });
  globalThis.VideoDecoder = { isConfigSupported: async (c) => ({ supported: /^avc/.test(c.codec) }) };
  const { s, sent, events } = session();
  const restarts = () => sent.filter((x) => x[0] === 'restart');
  try {
    s.mode = Promise.resolve('0');
    s.linkState = 'open';
    await s.restart();
    assert.deepEqual([s.want.shownFps, s.want.fps, s.want.motion], [120, 60, true]);
    s.info.video = { w: 1920, h: 1080, fps: 60, codec: 'avc1.640034' };
    sent.length = 0;
    s.fromWorker({ k: 'blendOff', why: 'slow' });
    await settle();
    await settle();
    assert.equal(restarts().length, 1);
    assert.deepEqual([restarts()[0][1].motion, restarts()[0][1].fps, s.want.shownFps, s.auto.fps], [true, 30, 60, 60]);
    assert.equal(s.blendOff, '');
    assert.equal(s.blendHalved, true);
    assert.equal(events.filter((e) => e[0] === 'blendOff').length, 0); // 先試降張數，不先停用也不記帳
    assert.equal(blendBlocked(1920 * 1080, 60), '');
    assert.ok(notes.some((n) => n.includes('blend slow down fps=60 was=120')), notes.join('\n'));
    s.info.video = { w: 1920, h: 1080, fps: 30, codec: 'avc1.640034' }; // 主機改送 30 之後的下一張才會再被判太慢
    s.fromWorker({ k: 'blendOff', why: 'slow' });
    await settle();
    await settle();
    assert.equal(restarts().length, 2); // 最多多這一次（降階那次）就停用，不來回
    assert.deepEqual([restarts().at(-1)[1].motion, restarts().at(-1)[1].fps], [false, 60]);
    assert.deepEqual(events.filter((e) => e[0] === 'blendOff'), [['blendOff', 'slow']]);
    assert.equal(blendBlocked(1920 * 1080, 60), 'slow'); // 這時才記下來
    allowBlend();
    await s.again();
    assert.equal(s.blendHalved, false); // 重試會重新來過
    assert.deepEqual([s.want.shownFps, s.want.motion], [120, true]);
  } finally {
    console.info = oldInfo;
    Object.assign(settings, kept);
    allowBlend();
    if (oldCaps) navigator.mediaCapabilities = oldCaps;
    if (oldVD === undefined) delete globalThis.VideoDecoder;
    else globalThis.VideoDecoder = oldVD;
  }
});

await test('補幀太慢降不了張數的那一階（顯示 60）照 qualityStep 降大小再試一次', async () => {
  const kept = { res: settings.res, fps: settings.fps, blend: settings.blend, auto: settings.auto };
  const oldVD = globalThis.VideoDecoder;
  const oldCaps = navigator.mediaCapabilities;
  delete navigator.mediaCapabilities;
  allowBlend();
  Object.assign(settings, { res: '1080', fps: 60, blend: true, auto: false });
  globalThis.VideoDecoder = { isConfigSupported: async (c) => ({ supported: /^avc/.test(c.codec) }) };
  const { s, sent, events } = session();
  const restarts = () => sent.filter((x) => x[0] === 'restart');
  try {
    s.mode = Promise.resolve('0');
    s.linkState = 'open';
    await s.restart();
    assert.deepEqual([s.want.shownFps, s.want.fps, s.want.motion], [60, 30, true]);
    s.info.video = { w: 1920, h: 1080, fps: 30, codec: 'avc1.64002A' };
    sent.length = 0;
    s.fromWorker({ k: 'blendOff', why: 'slow' });
    await settle();
    await settle();
    assert.equal(restarts().length, 1);
    assert.deepEqual([restarts()[0][1].w, restarts()[0][1].h, restarts()[0][1].fps, restarts()[0][1].motion], [1280, 720, 30, true]);
    assert.equal(s.auto.area, 1280 * 720);
    assert.equal(events.filter((e) => e[0] === 'blendOff').length, 0);
    s.info.video = { w: 1280, h: 720, fps: 30, codec: 'avc1.64002A' };
    s.fromWorker({ k: 'blendOff', why: 'slow' });
    await settle();
    await settle();
    assert.equal(restarts().length, 2);
    assert.equal(restarts().at(-1)[1].motion, false);
    assert.deepEqual(events.filter((e) => e[0] === 'blendOff'), [['blendOff', 'slow']]);
  } finally {
    Object.assign(settings, kept);
    allowBlend();
    if (oldCaps) navigator.mediaCapabilities = oldCaps;
    if (oldVD === undefined) delete globalThis.VideoDecoder;
    else globalThis.VideoDecoder = oldVD;
  }
});

await test('影像 transform 沒帶出向量：先退回 DataChannel 再試，第二次才停用補幀', async () => {
  settings.blend = true;
  const { s, sent, events } = session();
  s.mode = Promise.resolve('0');
  s.motion = true;
  s.rtpMotion = true;
  s.info.video = { w: 1920, h: 1080, fps: 30 };
  s.fromWorker({ k: 'blendOff', why: 'data' });
  await settle();
  assert.equal(events.filter((e) => e[0] === 'blendOff').length, 0);
  const first = sent.filter((x) => x[0] === 'restart');
  assert.equal(first.length, 1);
  assert.equal(first[0][1].motion, true); // 還是補幀，下一次不宣告 transform
  assert.equal(s.noMotionRtp, true);
  s.fromWorker({ k: 'blendOff', why: 'data' });
  await settle();
  assert.deepEqual(events.filter((e) => e[0] === 'blendOff'), [['blendOff', 'data']]);
  assert.equal(s.blendOff, 'data');
  assert.equal(sent.filter((x) => x[0] === 'restart').at(-1)[1].motion, false);
  settings.blend = false;
});

await test('RTCRtpScriptTransform 影像：掛得上才說讀得到，掛不上就照舊走 DataChannel', () => {
  const { s } = session();
  s.motion = true;
  s.worker = { postMessage() {} };
  const make = class {
    constructor(worker, options) {
      this.worker = worker;
      this.options = options;
    }
  };
  globalThis.RTCRtpScriptTransform = make;
  const receiver = {};
  assert.equal(s.rtc.cb.onMotion(receiver), true);
  assert.equal(receiver.transform.options.k, 'motion');
  assert.equal(s.rtpMotion, true);
  s.noMotionRtp = true;
  assert.equal(s.rtc.cb.onMotion({}), false);
  assert.equal(s.rtpMotion, false);
  s.noMotionRtp = false;
  globalThis.RTCRtpScriptTransform = class {
    constructor() {
      throw new TypeError('blocked');
    }
  };
  assert.equal(s.rtc.cb.onMotion({}), false);
  assert.equal(s.rtpMotion, false);
  delete globalThis.RTCRtpScriptTransform;
  assert.equal(s.rtc.cb.onMotion({}), false);
});

await test('主機一直沒有給向量才算，斷斷續續的不算', () => {
  const w = new VectorWatch();
  let told = 0;
  for (let i = 0; i < 500; i++) told += w.feed(i % 80 ? null : { off: false });
  assert.equal(told, 0);
  for (let i = 0; i < 500; i++) told += w.feed(i % 2 ? null : { off: true });
  assert.equal(told, 1);
});

await test('不能用 WebGL 2 時會說出來', () => {
  const said = [];
  const v = new VideoPipe({ onEvent() {}, onBlendOff: (w) => said.push(w) });
  v.attach({ addEventListener() {}, getContext: (k) => (k === '2d' ? {} : null) }, true);
  assert.deepEqual(said, ['gl']);
  v.dispose();
});

await test('WebRTC 的畫面沒有 RTP 時間：不切過去', async () => {
  let told = 0;
  const v = new VideoPipe({ onEvent() {}, onNoRtpTime: () => told++ });
  v.blender = { dispose() {} };
  let closed = 0;
  const reader = { read: async () => ({ value: { metadata: () => ({}), close: () => closed++ } }), cancel: async () => {} };
  await v.readable({ getReader: () => reader });
  assert.deepEqual([told, closed, v.source], [1, 3, 'ws']);
  v.dispose();
});

// ── 文字（M7） ──
await test('文字分段：順序、長度、換行、不切開字元', () => {
  assert.deepEqual(splitText('a\r\nb\rc'), ['a\nb\nc']);
  assert.deepEqual(splitText('x\ud800y'), ['x\ufffdy']);
  assert.deepEqual(splitText(''), []);
  const face = '\u{1F600}'.repeat(2500);
  const parts = splitText(face);
  assert.equal(parts.join(''), face);
  assert.deepEqual(parts.map((p) => [...p].length), [1000, 1000, 500]);
  assert.ok(parts.every((p) => !/^[\udc00-\udfff]/.test(p)));
  const lines = 'ab\n'.repeat(MAX_LINES);
  assert.equal(splitText(lines).join(''), lines);
  assert.equal(splitText(lines + '\n'), null);
  assert.ok(splitText('a'.repeat(MAX_CHARS)));
  assert.equal(splitText('a'.repeat(MAX_CHARS + 1)), null);
});

await test('長文字分段連續送，按鍵排在最後，還沒送的斷線就不送了', async () => {
  const { s, sent } = session();
  const text = 'x'.repeat(2500);
  assert.equal(s.type(text), true);
  s.input(one(9), false);
  assert.deepEqual(sent.map((x) => String(x[1]).length), [1000, 1000, 500, 1]); // 都走 WebSocket：不必等
  assert.deepEqual(sent.at(-1), ['ws', 9]);
  s.connect();
  sent.length = 0;
  s.input(one(8), false);
  s.pong();
  assert.equal(s.type(text), true); // 剛從直連送出按鍵：先等一下
  s.input(one(9), false);
  assert.equal(sent.filter((x) => /^x/.test(x[1])).length, 0);
  await pass(200);
  s.pong();
  assert.equal(sent.filter((x) => /^x/.test(x[1])).map((x) => x[1]).join(''), text);
  assert.equal(sent.at(-1)[1], 'ping'); // 閘道收下文字之前，按鍵不可以走直連搶先
  s.pong();
  assert.deepEqual(sent.at(-1), ['dc', 9]);
  assert.equal(s.type('y'.repeat(MAX_CHARS + 1)), false);
  sent.length = 0;
  s.input(one(8), false);
  s.type(text);
  s.fromWorker({ k: 'link', state: 'waiting', attempt: 1 });
  await pass(5000);
  assert.equal(sent.filter((x) => /^x/.test(x[1])).length, 0);
});

// ── 聲音（M2；緩衝與掉包在 test_audio_playout.mjs） ──
await test('沒有 AudioDecoder：要求換格式，收到的能直接放', async () => {
  let asked = 0;
  let silent = 0;
  const out = [];
  delete globalThis.AudioDecoder;
  const p = new AudioPipe(() => {}, () => asked++, () => silent++);
  assert.equal(p.plain, true);
  p.setPort({ postMessage: (m) => out.push(m), close() {} });
  p.setEnabled(true);
  out.length = 0;
  const packet = (type, seq, size) => {
    const b = new Uint8Array(8 + size);
    b[0] = type;
    new DataView(b.buffer).setUint16(2, seq, true);
    return b.buffer;
  };
  p.packet(packet(4, 1, 488));
  p.packet(packet(4, 3, 488));
  p.packet(packet(4, 2, 488));
  assert.deepEqual(out.map((m) => m.l.length), [480, 480, 480]);
  assert.deepEqual(out.map((m) => m.n - out[0].n), [0, 1, 2]);
  for (let i = 0; i < 1200; i++) p.packet(packet(2, i, 50));
  assert.equal(silent, 1); // 閘道不會轉：只說一次
  // 有 AudioDecoder 但不收 Opus
  globalThis.AudioDecoder = class { static isConfigSupported = async () => ({ supported: false }); };
  const q = new AudioPipe(() => {}, () => asked++, () => {});
  assert.equal(q.plain, false);
  await q.probe();
  assert.deepEqual([q.plain, asked], [true, 1]);
  delete globalThis.AudioDecoder;
});

await test('開場的等待都有期限：瀏覽器一直不回答也會往下走', async () => {
  const { within } = await load('within.js');
  const { pickCodecs } = await load('codecs.js');
  const never = () => new Promise(() => {});
  let got = '';
  within(never(), 5000).then(() => (got = 'ok'), () => (got = 'late'));
  await pass(4900);
  assert.equal(got, '');
  await pass(200);
  assert.equal(got, 'late');
  assert.equal(await within(Promise.resolve(7), 5000), 7);
  await assert.rejects(within(Promise.reject(new Error('no')), 5000), /no/);

  // 只有 HEVC 一直不回答：其他的照樣能用
  globalThis.VideoDecoder = class { static isConfigSupported = (c) => (/^h/.test(c.codec) ? never() : Promise.resolve({ supported: true })); };
  let list = null;
  pickCodecs({ w: 1280, h: 720, fps: 60 }).then((l) => (list = l));
  await settle();
  await pass(5100);
  assert.deepEqual(list, ['av1', 'h264']);
  globalThis.VideoDecoder = class { static isConfigSupported = never; };
  list = null;
  pickCodecs({ w: 1280, h: 720, fps: 60 }).then((l) => (list = l));
  await settle();
  await pass(5100);
  assert.deepEqual(list, []);
  delete globalThis.VideoDecoder;
});

await test('格式判讀：AV1 固定優先，decodingInfo 要 supported、smooth、powerEfficient 都成立，沒有 API 就略過', async () => {
  const { pickCodecs } = await load('codecs.js');
  const allHw = () => class { static isConfigSupported = async () => ({ supported: true }); };
  try {
    // powerEfficient 為假的 AV1 不列（Firefox 對沒有硬體解碼的 AV1 謊報支援就是這種）
    const asked = [];
    navigator.mediaCapabilities = {
      decodingInfo: async (cfg) => {
        asked.push(cfg);
        return { supported: true, smooth: true, powerEfficient: !cfg.video.contentType.includes('av01') };
      },
    };
    globalThis.VideoDecoder = allHw();
    assert.deepEqual(await pickCodecs({ w: 1280, h: 720, fps: 60 }), ['hevc', 'h264']);
    const av1 = asked.find((c) => c.video.contentType.includes('av01'));
    assert.deepEqual([av1.type, av1.video.width, av1.video.height, av1.video.framerate], ['file', 1280, 720, 60]);
    assert.ok(av1.video.bitrate > 0);
    const again = asked.length;
    await pickCodecs({ w: 1280, h: 720, fps: 60 });
    assert.equal(asked.length, again); // 同一組設定不重問

    // smooth 為假的 HEVC 也不列
    navigator.mediaCapabilities = {
      decodingInfo: async (cfg) => ({ supported: true, smooth: !/hev1|hvc1/.test(cfg.video.contentType), powerEfficient: true }),
    };
    globalThis.VideoDecoder = allHw();
    assert.deepEqual(await pickCodecs({ w: 1280, h: 720, fps: 60 }), ['av1', 'h264']);

    // supported 為假、或問了出錯，都不列
    navigator.mediaCapabilities = {
      decodingInfo: async (cfg) => {
        if (cfg.video.contentType.includes('av01')) return { supported: false, smooth: true, powerEfficient: true };
        if (/hev1|hvc1/.test(cfg.video.contentType)) throw new TypeError('bad config');
        return { supported: true, smooth: true, powerEfficient: true };
      },
    };
    globalThis.VideoDecoder = allHw();
    assert.deepEqual(await pickCodecs({ w: 1280, h: 720, fps: 60 }), ['h264']);

    // 沒有這個 API 就略過這個訊號；順序固定 AV1 → HEVC → H.264，不看舊的省流量設定
    delete navigator.mediaCapabilities;
    globalThis.VideoDecoder = allHw();
    assert.deepEqual(await pickCodecs({ w: 1280, h: 720, fps: 60, saver: false }), ['av1', 'hevc', 'h264']);

    // decodingInfo 一直不回答：到 ASK_MS 就當不支援，不拖住其他的
    navigator.mediaCapabilities = {
      decodingInfo: (cfg) => (cfg.video.contentType.includes('av01') ? new Promise(() => {}) : Promise.resolve({ supported: true, smooth: true, powerEfficient: true })),
    };
    globalThis.VideoDecoder = allHw();
    let list = null;
    pickCodecs({ w: 1280, h: 720, fps: 60 }).then((l) => (list = l));
    await settle();
    await pass(5100);
    assert.deepEqual(list, ['hevc', 'h264']);
  } finally {
    delete navigator.mediaCapabilities;
    delete globalThis.VideoDecoder;
  }
});

await test('軟體 AV1 的規則：兩個 powerEfficient 都是 false、核心與指標與大小張數都成立才列', async () => {
  const { pickCodecs, softwareAv1Ok } = await load('codecs.js');
  const av1 = { supported: true, smooth: true, powerEfficient: false };
  const h264 = { supported: true, smooth: true, powerEfficient: false };
  const base = { av1, h264, cores: 12, fine: true, w: 1920, h: 1080, fps: 60 };
  assert.equal(softwareAv1Ok(base), true);
  assert.equal(softwareAv1Ok({ ...base, av1: { ...av1, powerEfficient: true } }), false); // 硬體解得到時走原本那條
  assert.equal(softwareAv1Ok({ ...base, h264: { ...h264, powerEfficient: true } }), false); // H.264 有硬體解就不必用軟體 AV1
  assert.equal(softwareAv1Ok({ ...base, av1: { ...av1, smooth: false } }), false);
  assert.equal(softwareAv1Ok({ ...base, av1: null }), false); // decodingInfo 不存在或問不到
  assert.equal(softwareAv1Ok({ ...base, h264: null }), false);
  assert.equal(softwareAv1Ok({ ...base, cores: 7 }), false);
  assert.equal(softwareAv1Ok({ ...base, fine: false }), false); // 手機、電視不可以因此改用軟體 AV1
  assert.equal(softwareAv1Ok({ ...base, w: 2560, h: 1440 }), false);
  assert.equal(softwareAv1Ok({ ...base, fps: 61 }), false);
  assert.equal(softwareAv1Ok({ ...base, fps: 30 }), true); // 補幀時主機送一半張數也算

  // Linux Firefox 的實測回答：HEVC 不支援，AV1 與 H.264 都只有處理器解
  const linuxFirefox = (h264Pe) => {
    globalThis.VideoDecoder = { isConfigSupported: async (c) => ({ supported: !/(hev|hvc)/.test(c.codec) }) };
    navigator.mediaCapabilities = {
      decodingInfo: async (cfg) => {
        const ct = cfg.video.contentType;
        if (ct.includes('av01')) return { supported: true, smooth: true, powerEfficient: false };
        if (/hev1|hvc1/.test(ct)) return { supported: false, smooth: false, powerEfficient: false };
        return { supported: true, smooth: true, powerEfficient: h264Pe };
      },
    };
  };
  try {
    linuxFirefox(false);
    assert.deepEqual(await pickCodecs({ w: 1920, h: 1080, fps: 60, cores: 12, fine: true }), ['av1', 'h264']);
    linuxFirefox(true);
    assert.deepEqual(await pickCodecs({ w: 1920, h: 1080, fps: 60, cores: 12, fine: true }), ['h264']);
    linuxFirefox(false);
    assert.deepEqual(await pickCodecs({ w: 1920, h: 1080, fps: 60, cores: 4, fine: true }), ['h264']);
    linuxFirefox(false);
    assert.deepEqual(await pickCodecs({ w: 1920, h: 1080, fps: 60, cores: 12, fine: false }), ['h264']);
    linuxFirefox(false);
    assert.deepEqual(await pickCodecs({ w: 1920, h: 1080, fps: 120, cores: 12, fine: true }), ['h264']);
    linuxFirefox(false);
    assert.deepEqual(await pickCodecs({ w: 2560, h: 1440, fps: 60, cores: 12, fine: true }), ['h264']);
    // decodingInfo 問不到（AV1 出錯）時軟體這條不列；硬體那條已因問不到而不列
    globalThis.VideoDecoder = { isConfigSupported: async (c) => ({ supported: !/(hev|hvc)/.test(c.codec) }) };
    navigator.mediaCapabilities = {
      decodingInfo: async (cfg) => {
        if (cfg.video.contentType.includes('av01')) throw new TypeError('bad config');
        return { supported: true, smooth: true, powerEfficient: false };
      },
    };
    assert.deepEqual(await pickCodecs({ w: 1920, h: 1080, fps: 60, cores: 12, fine: true }), ['h264']);
  } finally {
    delete navigator.mediaCapabilities;
    delete globalThis.VideoDecoder;
  }
});

await test('超過 60 張解不完：只換一次格式，還是不行就降到 60 並放回第一種', async () => {
  const kept = { res: settings.res, fps: settings.fps, blend: settings.blend, auto: settings.auto };
  const oldVD = globalThis.VideoDecoder;
  const oldInfo = console.info;
  const notes = [];
  console.info = (...a) => notes.push(a.join(' '));
  delete navigator.mediaCapabilities;
  localStorage.removeItem('viple.codecSlow');
  Object.assign(settings, { res: '1080', fps: 120, blend: false, auto: false });
  globalThis.VideoDecoder = class { static isConfigSupported = async () => ({ supported: true }); };
  const { s, sent } = session();
  const restarts = () => sent.filter((x) => x[0] === 'restart');
  const slow = (target, undecoded) => s.fromWorker({ k: 'stats', source: 'ws', fps: target - undecoded, decoded: target - undecoded, behind: undecoded, undecoded, stalls: 1, target });
  const stuck = async (target) => {
    for (let i = 0; i < 5; i++) slow(target, 20); // 暖機
    slow(target, target - 20);
    slow(target, target - 20);
    await settle();
    await settle();
  };
  try {
    s.mode = Promise.resolve('0');
    s.linkState = 'open';
    await s.restart();
    s.want = { ...s.want, w: 1920, h: 1080, motion: false, shownFps: 120, fps: 120 };
    s.fromWorker(video('av01.0.09M.08', 1920, 1080));
    await stuck(120);
    assert.ok(notes.some((n) => n.includes('codec slow av1 -> hevc')), notes.join('\n'));
    assert.equal(s.swapped, 'av1');
    s.want = { ...s.want, motion: false, shownFps: 120, fps: 120 };
    s.fromWorker(video('hev1.1.6.L123.B0', 1920, 1080));
    sent.length = 0;
    notes.length = 0;
    await stuck(120);
    assert.equal(notes.some((n) => n.includes('codec slow')), false, notes.join('\n'));
    assert.ok(notes.some((n) => n.includes('quality down fps=60 was=120')), notes.join('\n'));
    assert.deepEqual(s.exclude, []);
    assert.equal(s.swapped, '');
    const last = restarts().at(-1)[1];
    assert.deepEqual([last.fps, last.codecs[0]], [60, 'av1']);
    // 降到 60 之後第一種真的也解不完：照常換格式，張數不再降，也不還原成 120
    s.fromWorker(video('av01.0.09M.08', 1920, 1080));
    sent.length = 0;
    await stuck(60);
    assert.deepEqual(s.exclude, ['av1']);
    assert.deepEqual([restarts().at(-1)[1].fps, restarts().at(-1)[1].codecs[0]], [60, 'hevc']);
  } finally {
    console.info = oldInfo;
    Object.assign(settings, kept);
    localStorage.removeItem('viple.codecSlow');
    if (oldVD === undefined) delete globalThis.VideoDecoder; else globalThis.VideoDecoder = oldVD;
  }
});

await test('軟體 AV1 太慢時：既有的解碼看門狗記下並換回 H.264，不降張數與大小', async () => {
  const kept = { res: settings.res, fps: settings.fps, blend: settings.blend, auto: settings.auto };
  const oldVD = globalThis.VideoDecoder;
  const oldInfo = console.info;
  const notes = [];
  console.info = (...a) => notes.push(a.join(' '));
  allowBlend();
  localStorage.removeItem('viple.codecSlow');
  Object.assign(settings, { res: '1080', fps: 60, blend: false, auto: false });
  navigator.hardwareConcurrency = 12;
  globalThis.VideoDecoder = { isConfigSupported: async (c) => ({ supported: !/(hev|hvc)/.test(c.codec) }) };
  navigator.mediaCapabilities = {
    decodingInfo: async (cfg) => {
      const ct = cfg.video.contentType;
      if (/hev1|hvc1/.test(ct)) return { supported: false, smooth: false, powerEfficient: false };
      return { supported: true, smooth: true, powerEfficient: false };
    },
  };
  const { s, sent } = session();
  const restarts = () => sent.filter((x) => x[0] === 'restart');
  try {
    s.mode = Promise.resolve('0');
    s.linkState = 'open';
    await s.restart();
    assert.deepEqual(restarts().at(-1)[1].codecs, ['av1', 'h264']); // 軟體 AV1 是這時候被列進來的
    s.fromWorker(video('av01.0.09M.08', 1920, 1080));
    sent.length = 0;
    const slow = (target, undecoded) => s.fromWorker({ k: 'stats', source: 'ws', fps: undecoded, decoded: undecoded, behind: target - undecoded, undecoded, stalls: 1, target });
    for (let i = 0; i < 5; i++) slow(60, 20); // 暖機
    slow(60, 20); // 積壓一次還不換
    await settle();
    assert.equal(restarts().length, 0);
    slow(60, 40);
    await settle();
    await settle();
    assert.ok(notes.some((n) => n.includes('codec slow av1 -> h264')), notes.join('\n'));
    assert.deepEqual(s.exclude, ['av1']);
    assert.equal(codecBlocked('av1', 1920 * 1080, 60), true); // 記下來了，同負載以上下次不列
    assert.equal(codecBlocked('av1', 1280 * 720, 60), false); // 輕一點的負載還可以再試
    const first = restarts().at(-1)[1];
    assert.deepEqual([first.w, first.h, first.fps, first.codecs], [1920, 1080, 60, ['h264']]); // 原本大小與張數換格式
    // 之後列出的 AV1 是硬體解的，就不可以還當成處理器在解
    const { av1OnCpu, pickCodecs } = await import('../../../src_assets/common/assets/browser/codecs.js');
    assert.equal(av1OnCpu(), true);
    delete navigator.mediaCapabilities;
    assert.ok((await pickCodecs({ w: 1280, h: 720, fps: 60 })).includes('av1'));
    assert.equal(av1OnCpu(), false);
  } finally {
    console.info = oldInfo;
    Object.assign(settings, kept);
    allowBlend();
    localStorage.removeItem('viple.codecSlow');
    delete navigator.mediaCapabilities;
    delete navigator.hardwareConcurrency;
    if (oldVD === undefined) delete globalThis.VideoDecoder;
    else globalThis.VideoDecoder = oldVD;
  }
});

await test('設定可以選 4K（2160），就算螢幕回報成 1080p 也照選的送', async () => {
  const was = localStorage.getItem('viple.settings');
  try {
    localStorage.setItem('viple.settings', JSON.stringify({ v: 2, res: '2160' }));
    const S = await import('../../../src_assets/common/assets/browser/settings.js?res2160');
    assert.equal(S.settings.res, '2160');
    assert.deepEqual(S.streamSize(), { w: 3840, h: 2160 });
  } finally {
    if (was === null) localStorage.removeItem('viple.settings');
    else localStorage.setItem('viple.settings', was);
  }
});

await test('4K 只用硬體解得動的格式，順序仍是 AV1→HEVC→H.264', async () => {
  const { pickCodecs } = await load('codecs.js');
  const fresh = () => {
    globalThis.VideoDecoder = class { static isConfigSupported = async () => ({ supported: true }); };
  };
  try {
    fresh();
    navigator.mediaCapabilities = {
      decodingInfo: async ({ video: v }) => ({ supported: true, smooth: true, powerEfficient: !/hev1|hvc1/.test(v.contentType) }),
    };
    assert.deepEqual(await pickCodecs({ w: 3840, h: 2160, fps: 60, hardwareOnly: true }), ['av1', 'h264']);
    fresh();
    navigator.mediaCapabilities = {
      decodingInfo: async ({ video: v }) => ({ supported: true, smooth: true, powerEfficient: !/av01|avc/.test(v.contentType) }),
    };
    assert.deepEqual(await pickCodecs({ w: 3840, h: 2160, fps: 60, hardwareOnly: true }), ['hevc']);
    fresh();
    navigator.mediaCapabilities = {
      decodingInfo: async () => ({ supported: true, smooth: true, powerEfficient: false }),
    };
    assert.deepEqual(await pickCodecs({ w: 3840, h: 2160, fps: 60, hardwareOnly: true }), []);
    fresh(); // 沒有 decodingInfo 的舊瀏覽器照原本 prefer-hardware 的查詢
    delete navigator.mediaCapabilities;
    assert.deepEqual(await pickCodecs({ w: 3840, h: 2160, fps: 60, hardwareOnly: true }), ['av1', 'hevc', 'h264']);
    fresh();
    navigator.mediaCapabilities = {
      decodingInfo: async () => ({ supported: true, smooth: true, powerEfficient: false }),
    };
    assert.deepEqual(await pickCodecs({ w: 1920, h: 1080, fps: 60, cores: 12, fine: true, hardwareOnly: true }), []); // 不列軟體 AV1
    assert.deepEqual(await pickCodecs({ w: 1920, h: 1080, fps: 60, cores: 12, fine: true }), ['av1', 'h264']); // 原本的規則不變
  } finally {
    delete navigator.mediaCapabilities;
    delete globalThis.VideoDecoder;
  }
});

await test('舊的省流量設定存過的值會被忽略，設定檔沒有 saver 欄位', async () => {
  assert.equal('saver' in settings, false);
  localStorage.setItem('viple.settings', JSON.stringify({ saver: true, res: '900', fps: 30 }));
  try {
    const fresh = (await load('settings.js?freshSaver')).settings;
    assert.equal('saver' in fresh, false);
    assert.deepEqual([fresh.res, fresh.fps], ['900', 30]);
  } finally {
    localStorage.removeItem('viple.settings');
  }
});

// ── 手把輪詢的省電模式 ──
await test('手把：沒接時每秒保底、事件叫醒，接上照舊每格，拔掉回慢的，stop 拿掉監聽', async () => {
  globalThis.window = target();
  globalThis.document = Object.assign(target(), { hidden: false, hasFocus: () => true });
  pads = [];
  const origGet = navigator.getGamepads;
  let polls = 0;
  navigator.getGamepads = () => {
    polls++;
    return pads;
  };
  let frames = [];
  let nextFrame = 0;
  const oldRaf = globalThis.requestAnimationFrame;
  const oldCancel = globalThis.cancelAnimationFrame;
  globalThis.requestAnimationFrame = (f) => {
    const id = ++nextFrame;
    frames.push({ id, f });
    return id;
  };
  globalThis.cancelAnimationFrame = (id) => {
    frames = frames.filter((x) => x.id !== id);
  };
  const frame = () => {
    const due = frames;
    frames = [];
    for (const x of due) x.f();
  };
  const pad = {
    index: 0, id: 'xbox', mapping: 'standard', connected: true, axes: [0, 0, 0, 0],
    buttons: Array.from({ length: 17 }, () => ({ pressed: false, value: 0 })),
  };
  const g = new Gamepads({ send: () => {}, swap: () => false });
  try {
    g.start();
    assert.equal(polls, 1);
    assert.equal(frames.length, 0, '沒手把不可以排 rAF');
    await pass(999);
    assert.equal(polls, 1);
    await pass(1);
    assert.equal(polls, 2, '約一秒保底輪詢一次');
    assert.equal(frames.length, 0);
    await pass(1000);
    assert.equal(polls, 3);

    pads = [pad];
    window.fire('gamepadconnected');
    assert.equal(polls, 4, 'gamepadconnected 馬上叫醒輪詢');
    assert.equal(frames.length, 1, '有手把時照舊每格');
    frame();
    frame();
    frame();
    assert.equal(polls, 7);
    assert.equal(frames.length, 1);

    document.hidden = true;
    frame();
    assert.equal(polls, 7, '在背景不輪詢');
    assert.equal(frames.length, 1);
    document.hidden = false;

    pads = [];
    window.fire('gamepaddisconnected');
    assert.equal(frames.length, 0, '拔掉最後一支要回到慢的');
    const n = polls;
    await pass(1000);
    assert.equal(polls, n + 1);
    assert.equal(frames.length, 0);

    // 不發事件的瀏覽器：手把在慢的模式下接上，保底輪詢照樣看得到
    pads = [pad];
    await pass(1000);
    assert.equal(frames.length, 1);
    frame();
    assert.ok(polls > n + 1);

    // 虛擬手把也算有手把
    pads = [];
    document.hidden = false;
    g.stop();
    const before = polls;
    window.fire('gamepadconnected');
    await pass(2000);
    assert.equal(polls, before, 'stop 要拿掉事件監聽與計時器');
    assert.equal(frames.length, 0);

    const gv = new Gamepads({ send: () => {}, swap: () => false });
    gv.start();
    const slow = polls;
    const slot = gv.addVirtual();
    assert.ok(slot >= 0);
    await pass(1000);
    assert.equal(polls, slow + 1);
    assert.equal(frames.length, 1, '有虛擬手把時照舊每格');
    gv.removeVirtual(slot);
    frame();
    assert.equal(frames.length, 0, '沒有虛擬手把就回慢的');
    gv.stop();
  } finally {
    g.stop();
    navigator.getGamepads = origGet;
    globalThis.requestAnimationFrame = oldRaf;
    globalThis.cancelAnimationFrame = oldCancel;
    pads = [];
    document.hidden = false;
  }
});

// ── 觸控板移動不跟螢幕更新排隊 ──
const { Trackpad } = await load('input.js');

await test('觸控板移動馬上送、最密 4 ms 併一則，按鍵與捲動順序不變', async () => {
  const sent = [];
  const pad = new Trackpad((b, move) => sent.push({ at: now, b: new Uint8Array(b), move }));
  let frameCalls = 0;
  const oldRaf = globalThis.requestAnimationFrame;
  globalThis.requestAnimationFrame = () => ++frameCalls;
  try {
    pad.down(1, 0, 0, 0);
    pad.move(1, 20, 0, 1000);
    assert.equal(sent.length, 1, '夠久就馬上送');
    assert.equal(sent[0].at, now, '不等下一次螢幕更新');
    assert.equal(sent[0].b[0], 0x10);
    assert.equal(new DataView(sent[0].b.buffer).getInt16(1, true), 50); // 20 * gain(20) = 50.6
    assert.equal(frameCalls, 0, '觸控板不該再排 rAF');

    pad.move(1, 25, 0, 1000);
    assert.equal(sent.length, 1, '間隔還沒到，先等著');
    await pass(3);
    assert.equal(sent.length, 1);
    pad.move(1, 28, 0, 1003);
    await pass(1);
    assert.equal(sent.length, 2);
    assert.equal(sent[1].at - sent[0].at, 4);
    assert.equal(new DataView(sent[1].b.buffer).getInt16(1, true), 9); // (0.6+5.9+3)=9.5
    assert.equal(frameCalls, 0);

    // 實體滑鼠：1:1 位移，按鍵前先把等著的移動送完
    sent.length = 0;
    const p2 = new Trackpad((b) => sent.push({ at: now, b: new Uint8Array(b) }));
    p2.nudge(1, 2);
    assert.equal(sent.length, 1);
    p2.nudge(2, 3);
    p2.nudge(3, 4);
    await pass(4);
    assert.equal(sent.length, 2);
    assert.equal(new DataView(sent[1].b.buffer).getInt16(1, true), 5);
    assert.equal(new DataView(sent[1].b.buffer).getInt16(3, true), 7);

    sent.length = 0;
    p2.nudge(4, 0);
    assert.equal(sent.length, 0, '還在間隔內先等著');
    p2.button(1, true);
    assert.deepEqual(sent.map((x) => x.b[0]), [0x10, 0x12]);
    assert.equal(new DataView(sent[0].b.buffer).getInt16(1, true), 4);
    await pass(20);

    // 兩指捲動：門檻 8、不夠就先留著，捲動事件照舊馬上送
    sent.length = 0;
    const p3 = new Trackpad((b) => sent.push({ at: now, b: new Uint8Array(b) }));
    p3.down(1, 0, 0, 0);
    p3.down(2, 100, 0, 0);
    p3.move(1, 0, 2, 1000);
    p3.move(2, 100, 2, 1000);
    assert.equal(sent.length, 0, '不滿 8 先不送');
    p3.move(1, 0, 4, 1000);
    assert.equal(sent.length, 1);
    assert.equal(sent[0].b[0], 0x13);
    assert.equal(new DataView(sent[0].b.buffer).getInt16(1, true), 9);
    sent.length = 0;
    p3.scroll({ deltaMode: 0, deltaY: -10, deltaX: 0 });
    assert.equal(sent.length, 1);
    assert.equal(sent[0].b[0], 0x13);
    assert.equal(new DataView(sent[0].b.buffer).getInt16(1, true), 12);
    await pass(50);
  } finally {
    globalThis.requestAnimationFrame = oldRaf;
  }
});

await test('串流頁的觸控板模式共用同一條路：移動不等 rAF，點一下前先送完移動', async () => {
  const { sent, el, gate, input } = surface('pad');
  gate.set(true);
  sent.length = 0;
  let frames = 0;
  const oldRaf = globalThis.requestAnimationFrame;
  globalThis.requestAnimationFrame = () => ++frames;
  try {
    el.fire('pointerdown', { pointerType: 'touch', pointerId: 7, clientX: 50, clientY: 50, timeStamp: 1000 });
    el.fire('pointermove', { pointerType: 'touch', pointerId: 7, clientX: 53, clientY: 50, timeStamp: 1100 }); // 微動先不算
    assert.equal(sent.length, 0);
    el.fire('pointermove', { pointerType: 'touch', pointerId: 7, clientX: 56, clientY: 50, timeStamp: 1100 });
    assert.equal(sent.length, 1, '夠了馬上送，不等 rAF');
    assert.equal(new Uint8Array(sent[0])[0], 0x10);
    assert.equal(new DataView(sent[0]).getInt16(1, true), 3);
    assert.equal(frames, 0);
    el.fire('pointermove', { pointerType: 'touch', pointerId: 7, clientX: 59, clientY: 50, timeStamp: 1100 });
    assert.equal(sent.length, 1, '4 ms 內先等著');
    el.fire('pointerup', { pointerType: 'touch', pointerId: 7, clientX: 59, clientY: 50, timeStamp: 1150 });
    assert.deepEqual(sent.slice(0, 3).map((b) => new Uint8Array(b)[0]), [0x10, 0x10, 0x12], '點一下之前先送完移動再按');
    assert.equal(new DataView(sent[1]).getInt16(1, true), 3);
    await pass(40);
    assert.equal(sent.length, 4);
    assert.deepEqual(sent.slice(3).map((b) => new Uint8Array(b)[0]), [0x12]);
    assert.equal(new Uint8Array(sent[3])[2], 0, '按一下要放開');
    input.dispose();
  } finally {
    globalThis.requestAnimationFrame = oldRaf;
  }
});

// ── 動態向量解析：新舊版逐位元相同 ──
const { takeMotion } = await load('motion.js');

const OLD_UUID = [0x7a, 0x1c, 0x56, 0x69, 0x70, 0x6c, 0x65, 0x46, 0x4d, 0x56, 0x9e, 0x31, 0x42, 0xd8, 0x0b, 0x6e];
const oldIsUuid = (d, at) => OLD_UUID.every((b, i) => d[at + i] === b);
function oldLeb128(d, at) {
  let v = 0;
  for (let i = 0; i < 5; i++) {
    const b = d[at + i];
    if (b === undefined) return null;
    v += (b & 0x7f) * 2 ** (7 * i);
    if (!(b & 0x80)) return { v, next: at + i + 1 };
  }
  return null;
}
function oldAv1Body(d) {
  let at = 0;
  let last = null;
  while (at < d.length) {
    const start = at;
    const hdr = d[at++];
    if (hdr & 0x80 || !(hdr & 2)) return null;
    if (hdr & 4) at++;
    const n = oldLeb128(d, at);
    if (!n || n.next + n.v > d.length) return null;
    last = { start, hdr, at: n.next, size: n.v };
    at = n.next + n.v;
  }
  if (!last || last.hdr !== 0x7a || last.size < OLD_UUID.length + 16 || !oldIsUuid(d, last.at)) return null;
  return { end: last.start, body: d.subarray(last.at + OLD_UUID.length, last.at + last.size) };
}
function oldSeiBody(d, hevc) {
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
  if (!(size >= OLD_UUID.length + 16) || q + size > n || !oldIsUuid(r, q)) return null;
  return { end: sc, body: r.subarray(q + OLD_UUID.length, q + size) };
}
const oldMedian = (a, b, c) => {
  const mx = a > b ? a : b;
  const mn = a > b ? b : a;
  return c >= mx ? mn : c <= mn ? mx : a + b - c;
};
function takeMotionOld(d, codec) {
  const f = codec.startsWith('av01') ? oldAv1Body(d) : oldSeiBody(d, /^h(ev|vc)1/.test(codec));
  if (!f) return null;
  const v = new DataView(f.body.buffer, f.body.byteOffset, f.body.byteLength);
  const flags = v.getUint8(1);
  const step = v.getUint8(3) / 8;
  const w = v.getUint16(4, true);
  const h = v.getUint16(6, true);
  const out = {
    end: f.end, reset: !!(flags & 2), unsure: !!(flags & 4), off: !!(flags & 8),
    w, h, cell: 1 << v.getUint8(2), sw: v.getUint16(8, true), sh: v.getUint16(10, true), field: null,
  };
  if (v.getUint8(0) !== 1 || !step || !w || !h || w > 1024 || h > 1024 || !out.sw || !out.sh) return { ...out, reset: true };
  if (flags & (1 | 2 | 8)) return out;
  const bits = f.body.subarray(16);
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
        q[i] = (z & 1 ? (z + 1) >> 1 : -(z >> 1)) + oldMedian(a, b, c);
        field[i * 2 + plane] = q[i] * step;
      }
    }
  }
  out.field = field;
  return out;
}
function sameMotion(a, b, what) {
  if (a === null || b === null) {
    assert.equal(a, b, what);
    return;
  }
  for (const k of ['end', 'reset', 'unsure', 'off', 'w', 'h', 'cell', 'sw', 'sh']) assert.equal(a[k], b[k], `${what} ${k}`);
  if (a.field === null || b.field === null) {
    assert.equal(a.field, b.field, `${what} field`);
    return;
  }
  assert.equal(a.field.length, b.field.length, `${what} field length`);
  const ab = Buffer.from(a.field.buffer, a.field.byteOffset, a.field.byteLength);
  const bb = Buffer.from(b.field.buffer, b.field.byteOffset, b.field.byteLength);
  assert.ok(ab.equals(bb), `${what} field bytes`);
}

function motionBits(gw, gh, qx, qy) {
  const bits = [];
  const put = (v, n) => {
    for (let i = n - 1; i >= 0; i--) bits.push((v >> i) & 1);
  };
  for (let plane = 0; plane < 2; plane++) {
    const p = plane ? qy : qx;
    for (let y = 0; y < gh; y++) {
      for (let x = 0; x < gw; x++) {
        const i = y * gw + x;
        const a = x ? p[i - 1] : 0;
        const b = y ? p[i - gw] : 0;
        const c = x && y ? p[i - gw - 1] : 0;
        const med = oldMedian(a, b, c);
        const r = p[i] - med;
        const z = r > 0 ? 2 * r - 1 : -2 * r;
        const v = z + 1;
        let len = 0;
        while ((v >> len) > 1) len++;
        for (let k = 0; k < len; k++) bits.push(0);
        put(v, len + 1);
      }
    }
  }
  return bits;
}
function lebBytes(v) {
  const out = [];
  do {
    let b = v & 0x7f;
    v >>= 7;
    if (v) b |= 0x80;
    out.push(b);
  } while (v);
  return out;
}
function escapeRbsp(bytes) {
  const out = [];
  let zeros = 0;
  for (const b of bytes) {
    if (zeros >= 2 && b <= 3) {
      out.push(3);
      zeros = 0;
    }
    out.push(b);
    zeros = b === 0 ? zeros + 1 : 0;
  }
  return out;
}
function buildMotionFrame(o) {
  const { gw, gh, cellLog2 = 2, stepQ3 = 8, flags = 0, srcW = 1920, srcH = 1080, bits = [], codec = 'avc1', prefix = codec.startsWith('av01') ? 0 : 20, payloadBits } = o;
  const stream = new Uint8Array(Math.ceil(bits.length / 8));
  for (let i = 0; i < bits.length; i++) if (bits[i]) stream[i >> 3] |= 0x80 >> (i & 7);
  const body = new Uint8Array(16 + stream.length);
  const v = new DataView(body.buffer);
  v.setUint8(0, 1);
  v.setUint8(1, flags);
  v.setUint8(2, cellLog2);
  v.setUint8(3, stepQ3);
  v.setUint16(4, gw, true);
  v.setUint16(6, gh, true);
  v.setUint16(8, srcW, true);
  v.setUint16(10, srcH, true);
  v.setUint32(12, payloadBits ?? bits.length, true);
  body.set(stream, 16);
  let tail;
  if (codec.startsWith('av01')) {
    tail = [0x7a, ...lebBytes(OLD_UUID.length + body.length), ...OLD_UUID, ...body];
  } else {
    const payloadSize = OLD_UUID.length + body.length;
    const rbsp = [5];
    let s = payloadSize;
    while (s >= 255) {
      rbsp.push(255);
      s -= 255;
    }
    rbsp.push(s);
    rbsp.push(...OLD_UUID, ...body);
    const esc = escapeRbsp(rbsp);
    tail = codec.startsWith('hev') || codec.startsWith('hvc') ? [0, 0, 1, 80, 1, ...esc] : [0, 0, 1, 6, ...esc];
  }
  const out = new Uint8Array(prefix + tail.length);
  for (let i = 0; i < prefix; i++) out[i] = (i * 53 + 7) & 0xff;
  // 不要在前段意外出現起始碼
  for (let i = 0; i + 2 < prefix; i++) if (out[i] === 0 && out[i + 1] === 0 && out[i + 2] === 1) out[i + 2] = 2;
  out.set(tail, prefix);
  return out;
}

await test('動態向量解析：新舊版逐位元相同（隨機、00 00 03、截斷、長度 0）', () => {
  const rnd = dice();
  const codes = ['avc1.64002A', 'hev1.1.6.L123.B0', 'av01.0.08M.08'];
  let checked = 0;
  const check = (frame, codec, what) => {
    const a = takeMotionOld(frame, codec);
    const b = takeMotion(frame, codec);
    sameMotion(a, b, what);
    return a;
  };

  // 邊界：空資料、太短、只有起始碼、隨機位元組
  for (const d of [new Uint8Array(0), new Uint8Array(1), new Uint8Array(3), new Uint8Array([0, 0, 1]), new Uint8Array([0, 0, 1, 6])]) {
    for (const c of codes) {
      assert.equal(check(d, c, `tiny ${d.length} ${c}`), null);
      checked++;
    }
  }
  for (let n = 0; n < 120; n++) {
    const d = new Uint8Array(n < 40 ? n : 40 + Math.floor(rnd() * 220));
    for (let i = 0; i < d.length; i++) d[i] = Math.floor(rnd() * 256);
    if (d.length > 5 && rnd() < 0.5) d.set([0, 0, 1, 6], Math.floor(rnd() * (d.length - 4)));
    if (d.length > 5 && rnd() < 0.3) d.set([0, 0, 1, 80, 1], Math.floor(rnd() * (d.length - 5)));
    check(d, codes[n % 3], `fuzz ${n}`);
    checked++;
  }

  // 有效畫面：小網格、大跳動（含 len 16／17 與一串 0，會產生 00 00 03）、全零
  const grids = [
    [13, 7, -3, 3],
    [16, 8, 0, 0],
    [7, 5, -8000, 8000],
    [4, 3, -65536, 65536],
    [19, 5, -40, 40],
  ];
  for (const [gw, gh, lo, hi] of grids) {
    const qx = new Int32Array(gw * gh);
    const qy = new Int32Array(gw * gh);
    for (let i = 0; i < qx.length; i++) {
      if (lo === hi) continue;
      qx[i] = Math.round(lo + rnd() * (hi - lo));
      qy[i] = Math.round(lo + rnd() * (hi - lo));
    }
    const special = [[0, 0], [1, 0], [0, 1], [1, 1], [2, 0], [0, 2]];
    for (const [sx, sy] of special) {
      if (sx < gw && sy < gh) {
        qx[sy * gw + sx] = 65536;
        qy[sy * gw + sx] = -65535;
      }
    }
    const bits = motionBits(gw, gh, qx, qy);
    for (const codec of codes) {
      const f = buildMotionFrame({ gw, gh, bits, codec });
      const out = check(f, codec, `valid ${gw}x${gh} ${codec}`);
      assert.ok(out && out.field, '測試畫面應該解得出向量');
    }
    checked++;
  }
  // 明確的 00 00 03：16 個前導 0 的碼字，包裝時一定會插入防競爭位元組
  {
    const qx = new Int16Array([0, 0, 0, 0]);
    const qy = new Int16Array([0, 0, 0, 0]);
    const bits = motionBits(4, 2, qx, qy);
    const f = buildMotionFrame({ gw: 4, gh: 2, bits, codec: 'avc1' });
    assert.ok(f.includes(0) && f.some((b, i) => b === 3 && f[i - 1] === 0 && f[i - 2] === 0), '包裝要含 00 00 03');
    check(f, 'avc1', 'emulation');
    checked++;
  }
  // payload_bits 邊界：0、比位元流少幾個、比位元流多
  {
    const gw = 5, gh = 3;
    const qx = Int32Array.from({ length: gw * gh }, (_, i) => (i % 4) - 1);
    const qy = Int32Array.from({ length: gw * gh }, (_, i) => (i % 3) - 1);
    const bits = motionBits(gw, gh, qx, qy);
    const counts = [0, 1, 7, 8, 15, 16, bits.length - 17, bits.length - 1, bits.length, bits.length + 1, bits.length + 37, 0xffffffff];
    for (const n of counts) {
      const f = buildMotionFrame({ gw, gh, bits, payloadBits: n });
      check(f, 'avc1', `payload_bits ${n}`);
      checked++;
    }
  }
  // 截斷：每一個長度都比一次（含 NAL 頭、UUID、header、位元流尾）
  {
    const gw = 6, gh = 4;
    const qx = Int32Array.from({ length: gw * gh }, (_, i) => (i % 5 === 0 ? 3 : i % 5 === 1 ? -2 : 0));
    const qy = Int32Array.from({ length: gw * gh }, (_, i) => (i % 7 === 0 ? 5 : 0));
    const bits = motionBits(gw, gh, qx, qy);
    const f = buildMotionFrame({ gw, gh, bits, codec: 'avc1' });
    for (let n = 0; n <= f.length; n++) {
      check(f.subarray(0, n), 'avc1', `truncate ${n}/${f.length}`);
      checked++;
    }
    const fh = buildMotionFrame({ gw, gh, bits, codec: 'hev1' });
    for (let n = 0; n <= fh.length; n += 3) {
      check(fh.subarray(0, n), 'hev1', `truncate hevc ${n}`);
      checked++;
    }
    const fa = buildMotionFrame({ gw, gh, bits, codec: 'av01' });
    for (let n = 0; n <= fa.length; n += 3) {
      check(fa.subarray(0, n), 'av01', `truncate av1 ${n}`);
      checked++;
    }
  }
  // 隨機翻改位元組
  {
    const gw = 8, gh = 5;
    const qx = Int32Array.from({ length: gw * gh }, () => Math.floor(rnd() * 41) - 20);
    const qy = Int32Array.from({ length: gw * gh }, () => Math.floor(rnd() * 41) - 20);
    const f = buildMotionFrame({ gw, gh, bits: motionBits(gw, gh, qx, qy), codec: 'avc1' });
    for (let n = 0; n < 150; n++) {
      const m = f.slice();
      for (let k = 0; k < 1 + Math.floor(rnd() * 3); k++) m[Math.floor(rnd() * m.length)] = Math.floor(rnd() * 256);
      check(m, 'avc1', `mutate ${n}`);
      checked++;
    }
  }
  assert.ok(checked > 300);
});

await test('清單頁先暖機：同一組解碼器查詢只問一次，先開好的 worker 直接接著用', async () => {
  const { pickCodecs } = await load('codecs.js');
  let asked = 0;
  globalThis.VideoDecoder = class {
    static isConfigSupported = () => {
      asked++;
      return Promise.resolve({ supported: true });
    };
  };
  const spawned = [];
  const oldWorker = globalThis.Worker;
  const oldFetch = globalThis.fetch;
  globalThis.Worker = class {
    constructor(url) {
      this.url = String(url);
      this.posted = [];
      spawned.push(this);
      setTimeout(() => this.onmessage?.({ data: { k: 'caps', caps: { track: true, rtpTime: true } } }), 0);
    }
    postMessage(m) {
      this.posted.push(m);
    }
    terminate() {
      this.terminated = true;
    }
  };
  globalThis.fetch = () => Promise.resolve();
  const oldListen = globalThis.addEventListener;
  const oldUnlisten = globalThis.removeEventListener;
  globalThis.addEventListener = () => {};
  globalThis.removeEventListener = () => {};
  const { settings } = await load('settings.js');
  const kept = { res: settings.res, fps: settings.fps, blend: settings.blend };
  Object.assign(settings, { res: '900', fps: 60, blend: false });
  try {
    prewarm();
    await settle();
    await pass(1);
    assert.equal(spawned.length, 1);
    assert.equal(spawned[0].posted.length, 0, '暖機不可以送任何訊息或開場次');
    const first = asked;
    assert.ok(first > 0);
    await pickCodecs({ w: 1600, h: 900, fps: 60 });
    assert.equal(asked, first, '暖機查過的解碼器設定不可以再問一次');
    const events = [];
    const s = new Session({ transferControlToOffscreen: () => ({}) }, new Proxy({}, { get: (_, k) => (...a) => events.push([k, ...a]) }));
    const starting = s.start(1, false);
    await pass(1000); // 螢幕更新率還沒量到，會先等一下
    assert.equal(await starting, true);
    assert.equal(spawned.length, 1, '要接著用先開好的 worker');
    assert.equal(s.worker, spawned[0]);
    assert.deepEqual(s.caps, { track: true, rtpTime: true });
    assert.ok(spawned[0].posted.some((m) => m.k === 'init'));
    s.close(false);
  } finally {
    Object.assign(settings, kept);
    globalThis.Worker = oldWorker;
    globalThis.fetch = oldFetch;
    globalThis.addEventListener = oldListen;
    globalThis.removeEventListener = oldUnlisten;
    delete globalThis.VideoDecoder;
  }
});

const vectors = process.argv[2];
if (vectors) {
  await test('ADPCM 解出來跟閘道算的完全一樣', () => {
    const packets = fs.readFileSync(path.join(vectors, 'adpcm_packets.bin'));
    const answers = fs.readFileSync(path.join(vectors, 'adpcm_answers.bin'));
    assert.equal(packets.length, 60 * 488);
    for (let f = 0; f < 60; f++) {
      const { l, r } = decodeAdpcm(new Uint8Array(packets.subarray(f * 488, (f + 1) * 488)));
      for (let i = 0; i < 480; i++) {
        const at = (f * 480 + i) * 4;
        if (l[i] * 32768 !== answers.readInt16LE(at) || r[i] * 32768 !== answers.readInt16LE(at + 2)) assert.fail(`packet ${f} sample ${i}`);
      }
    }
    assert.equal(decodeAdpcm(new Uint8Array(8)), null);
  });
}

await test('斷線或閘道收掉直連時，等第一張畫面的 offer 計時器要一起取消', async () => {
  for (const m of [{ k: 'link', state: 'waiting', attempt: 1 }, { k: 'msg', m: { t: 'rtcoff' } }]) {
    const { s, sent } = session();
    s.rtcReady = false;
    s.fromWorker({ k: 'msg', m: { t: 'offer', sdp: 'v=0' } });
    assert.equal(s.early.length, 1);
    assert.ok(s.earlyTimer);
    s.fromWorker(m);
    assert.equal(s.early.length, 0);
    assert.equal(s.earlyTimer, 0, 'earlyTimer 要清掉');
    await pass(3100);
    assert.equal(s.rtcReady, false, '等待中的 offer 不可以自己變成可處理');
    assert.equal(s.rtc.pc, null, '不可以建立舊連線');
    assert.equal(sent.length, 0);
  }
});

// ---- 預設跟螢幕一樣 ----
await test('預設的大小與張數跟螢幕一樣，但不超過主機給得出的，主機只能用處理器編碼時維持 720p60', async () => {
  const S = await import('../../../src_assets/common/assets/browser/settings.js?screen-default');
  const keep = { screen: globalThis.screen, dpr: globalThis.devicePixelRatio, fe: document.fullscreenEnabled };
  Object.assign(globalThis, { screen: { width: 1280, height: 720 }, devicePixelRatio: 3 });
  document.fullscreenEnabled = true;
  try {
    assert.deepEqual([S.settings.res, S.settings.fps], ['screen', S.SCREEN_FPS]);
    assert.deepEqual(S.streamSize(), { w: 3840, h: 2160 });
    assert.deepEqual([S.wantFps(0, 180), S.wantFps(0, 143), S.wantFps(0, 59), S.wantFps(0, 50), S.wantFps(0, 360), S.wantFps(30, 180)], [180, 144, 60, 60, 240, 30]);
    S.setHost({ display: { w: 1920, h: 1080, hz: 60 } });
    assert.deepEqual([S.streamSize(), S.wantFps(0, 180)], [{ w: 1920, h: 1080 }, 60]);
    S.setHost({ display: { w: 3840, h: 2160, hz: 244 } });
    assert.deepEqual([S.streamSize(), S.wantFps(0, 180)], [{ w: 3840, h: 2160 }, 180]);
    S.setHost({ display: { w: 1920, h: 1080, hz: 144 }, soft: true });
    assert.deepEqual([S.streamSize(), S.wantFps(0, 144)], [{ w: 1280, h: 720 }, 60]);
    assert.deepEqual([S.streamSize('1080'), S.wantFps(120, 144)], [{ w: 1920, h: 1080 }, 120]); // 自己選的照選的
    assert.deepEqual(S.streamSize('2160'), { w: 3840, h: 2160 }); // 4K 不受螢幕回報限制
    S.setHost(null);
    assert.equal(S.wantFps(0, 120), 120);
  } finally {
    Object.assign(globalThis, { screen: keep.screen, devicePixelRatio: keep.dpr });
    document.fullscreenEnabled = keep.fe;
  }
});

await test('一打開頁面就按程式：等螢幕更新率量完再決定張數，量不到最多等 0.8 秒，量過就不等', async () => {
  const old = globalThis.requestAnimationFrame;
  try {
    let step = null;
    globalThis.requestAnimationFrame = (f) => ((step = f), 1);
    const S = await import('../../../src_assets/common/assets/browser/settings.js?hz-ready');
    S.measureHz();
    let ready = false;
    const wait = S.hzReady().then(() => (ready = true));
    await settle();
    assert.equal(ready, false);
    for (let i = 0; i < 40; i++) step(i * (1000 / 120));
    await wait;
    assert.deepEqual([ready, S.measuredHz(), S.wantFps()], [true, 120, 120]);
    const left = timers.length;
    await S.hzReady();
    assert.equal(timers.length, left, '量過之後不可以再等');

    globalThis.requestAnimationFrame = () => 1; // 背景分頁：一格都不來
    const B = await import('../../../src_assets/common/assets/browser/settings.js?hz-hidden');
    B.measureHz();
    let late = false;
    B.hzReady().then(() => (late = true));
    await pass(700);
    assert.equal(late, false);
    await pass(200);
    assert.deepEqual([late, B.wantFps()], [true, 60]);
  } finally {
    globalThis.requestAnimationFrame = old;
  }
});

await test('自動碼率存成關的只轉開一次，之後自己關掉就照存的', async () => {
  const was = localStorage.getItem('viple.settings');
  const read = async (o, n) => {
    if (o) localStorage.setItem('viple.settings', JSON.stringify(o));
    return import(`../../../src_assets/common/assets/browser/settings.js?abr${n}`);
  };
  try {
    assert.equal((await read({ auto: false }, 1)).settings.auto, true);
    const m = await read({ v: 2, auto: false, kbps: 9000 }, 2);
    assert.deepEqual([m.settings.auto, m.settings.kbps], [true, 9000]);
    m.save({ auto: false });
    assert.equal((await read(null, 3)).settings.auto, false);
  } finally {
    if (was === null) localStorage.removeItem('viple.settings');
    else localStorage.setItem('viple.settings', was);
  }
});

await test('以前整份存下來的舊預設值（720p、60 張）改成跟螢幕一樣，自己選過的別的值留著', async () => {
  const was = localStorage.getItem('viple.settings');
  const read = async (o, n) => {
    localStorage.setItem('viple.settings', JSON.stringify(o));
    const { settings: v } = await import(`../../../src_assets/common/assets/browser/settings.js?old${n}`);
    return [v.res, v.fps];
  };
  try {
    assert.deepEqual(await read({ res: '720', fps: 60 }, 1), ['screen', 0]);
    assert.deepEqual(await read({ res: '1080', fps: 30 }, 2), ['1080', 30]);
    assert.deepEqual(await read({ v: 2, res: '720', fps: 60 }, 3), ['720', 60]); // 新版之後選的
  } finally {
    if (was === null) localStorage.removeItem('viple.settings');
    else localStorage.setItem('viple.settings', was);
  }
});

await test('跟螢幕一樣太重時記住降到哪裡；自己選的不記也不套用', async () => {
  const S = await import('../../../src_assets/common/assets/browser/settings.js?fit');
  S.rememberFit({ area: 1920 * 1080, fps: 60 });
  assert.deepEqual(S.lastFit(), { area: 1920 * 1080, fps: 60 });
  S.rememberFit({ area: 1920 * 1080, fps: 60, codec: 'h264' });
  assert.deepEqual(S.lastFit(), { area: 1920 * 1080, fps: 60, codec: 'h264' }, '當時的格式也要記到下一場');
  S.rememberFit({ area: 1920 * 1080, fps: 60 });
  S.settings.fps = 120;
  assert.deepEqual(S.lastFit(), { area: 1920 * 1080, fps: 0 });
  S.settings.res = '1080';
  S.rememberFit({ area: 1280 * 720, fps: 30 });
  S.settings.res = 'screen';
  assert.deepEqual(S.lastFit(), { area: 0, fps: 0 });
  S.rememberFit({ area: 0, fps: 0 });
  assert.equal(localStorage.getItem('viple.fit'), null);
});

await test('比 1080p 大的先降張數到 60，再降大小，不會變成 4K 30 張', () => {
  const k4 = 3840 * 2160;
  assert.deepEqual(qualityStep(false, 180, k4), { fps: 120 });
  assert.deepEqual(qualityStep(false, 120, k4), { fps: 60 });
  assert.deepEqual(qualityStep(false, 60, k4), { area: 2560 * 1440 });
  assert.deepEqual(qualityStep(false, 60, 2560 * 1440), { area: 1920 * 1080 });
  assert.deepEqual(qualityStep(false, 60, 1920 * 1080), { fps: 30 });
});

await test('畫布畫不動時自動換直接播、不降張數；記住裝置，記得的直接播下次一開始就用', async () => {
  const kept = { res: settings.res, fps: settings.fps, blend: settings.blend, auto: settings.auto, transport: settings.transport };
  const oldVD = globalThis.VideoDecoder;
  const oldPC = globalThis.RTCPeerConnection;
  const oldMS = globalThis.MediaStream;
  const oldRaf = globalThis.requestAnimationFrame;
  const oldDirect = localStorage.getItem('viple.direct');
  allowBlend();
  Object.assign(settings, { res: '1080', fps: 60, blend: false, auto: false, transport: 'auto' });
  localStorage.removeItem('viple.direct');
  allowBlend();
  globalThis.VideoDecoder = { isConfigSupported: async (c) => ({ supported: /^avc/.test(c.codec) }) };
  globalThis.RTCPeerConnection = class {};
  globalThis.MediaStream = class {
    constructor(tracks) {
      this.tracks = tracks;
    }
  };
  globalThis.requestAnimationFrame = () => 1;
  const fakeVideo = () => {
    const on = new Map();
    const v = {
      hidden: true, videoWidth: 0, videoHeight: 0, readyState: 0, paused: true, srcObject: null, frames: 0, dropped: 0, rvfc: null,
      addEventListener(n, f) { on.set(n, [...(on.get(n) || []), f]); },
      removeEventListener(n, f) { on.set(n, (on.get(n) || []).filter((x) => x !== f)); },
      fire(n) { for (const f of on.get(n) || []) f(); },
      play() { this.paused = false; return Promise.resolve(); },
      pause() { this.paused = true; },
      requestVideoFrameCallback(f) { this.rvfc = f; return 1; },
      getVideoPlaybackQuality() { return { totalVideoFrames: this.frames, droppedVideoFrames: this.dropped }; },
      frame(w = 1920, h = 1080) {
        this.videoWidth = w;
        this.videoHeight = h;
        this.readyState = 2;
        this.paused = false;
        this.frames++;
        const f = this.rvfc;
        this.rvfc = null;
        f?.(performance.now(), { width: w, height: h });
      },
    };
    return v;
  };
  const make = (video) => {
    const events = [];
    const sent = [];
    const on = new Proxy({}, { get: (_, k) => (...a) => events.push([k, ...a]) });
    const canvas = { hidden: false, transferControlToOffscreen: () => ({}), cloneNode: () => canvas, replaceWith() {} };
    const s = new Session(canvas, on, { video });
    s.worker = {
      postMessage: (m) => {
        if (['init', 'restart', 'halt'].includes(m.k)) sent.push([m.k, m.start, m.direct]);
        else if (m.k === 'directFrame') sent.push(['frame', m.n]);
        else if (m.k === 'directStats') sent.push(['dstats', m.s]);
      },
      terminate() {},
    };
    s.mode = Promise.resolve('0');
    s.linkState = 'open';
    return { s, sent, events, canvas };
  };
  try {
    // 第一個場次：先走畫布，連續幾秒畫不動就換直接播，不先降張數
    const video = fakeVideo();
    const { s, sent, events, canvas } = make(video);
    await s.restart();
    assert.deepEqual([s.display, s.want.direct, s.canDirect], ['canvas', false, true]);
    sent.length = 0;
    const slow = (o = {}) => s.fromWorker({ k: 'stats', source: 'ws', target: 60, hz: 59, turns: 31, fps: 20, decoded: 35, undecoded: 6, stalls: 0, drawMs: 4.8, drawMax: 90, behind: 20, dropped: 14, ...o });
    for (let i = 0; i < 6; i++) {
      slow();
      await settle();
    }
    assert.equal(sent.filter((x) => x[0] === 'restart').length, 0, '還沒連續三秒不換');
    slow();
    for (let i = 0; i < 8; i++) await settle();
    assert.equal(s.display, 'direct');
    assert.equal(s.want.direct, true);
    assert.deepEqual([s.auto.fps, s.auto.area], [0, 0], '先換直接播，沒有先降張數或解析度');
    assert.equal(directPreferred(), true, '記住這台裝置要直接播');
    assert.equal(events.filter((e) => e[0] === 'giveUp').length, 0);
    assert.equal(s.rtc.direct, true);
    assert.equal(s.rtc.mode, '1');
    const start = sent.filter((x) => x[0] === 'restart').at(-1);
    assert.equal(start[2], true);
    assert.deepEqual([start[1].w, start[1].h, start[1].fps], [1920, 1080, 60]);
    assert.equal(typeof start[1].direct, 'number'); // start.direct 原本就是直連碼率，沒有加欄位
    assert.equal('display' in start[1], false, '主機協定不變');

    // 直接播收到影像軌：<video> 接 srcObject，第一張出現才換掉畫布；尺寸、輸入、音第一張事件照常
    video.videoWidth = 0;
    video.readyState = 0;
    const track = { stop() {} };
    s.rtc.cb.onDirectTrack(track);
    assert.equal(video.srcObject.tracks[0], track);
    video.frame(1920, 1080);
    assert.equal(s.shownMode, 'direct');
    assert.equal(video.hidden, false);
    assert.equal(canvas.hidden, true);
    assert.equal(events.filter((e) => e[0] === 'first').length, 1);
    assert.deepEqual([s.info.w, s.info.h], [1920, 1080]);
    await pass(250);
    assert.ok(sent.some((x) => x[0] === 'frame' && x[1] > 0));

    // 直接播跟不上（4K 或螢幕慢）時照既有規則降一階，仍留在直接播
    const dslow = { k: 'stats', source: 'rtc', direct: true, fps: 20, decoded: 60, behind: 40, dropped: 40, undecoded: 0, stalls: 0, target: 60 };
    for (let i = 0; i < 14; i++) {
      s.fromWorker(dslow);
      await settle();
    }
    for (let i = 0; i < 8; i++) await settle();
    assert.equal(s.auto.fps, 30);
    assert.equal(s.display, 'direct');
    assert.equal(s.want.direct, true);

    // 再開一場：記住了就直接用直接播開始，不必等畫布慢下來
    const video2 = fakeVideo();
    const second = make(video2);
    await second.s.restart();
    assert.deepEqual([second.s.display, second.s.want.direct], ['direct', true]);
    const start2 = second.sent.filter((x) => x[0] === 'restart').at(-1);
    assert.equal(start2[2], true);
    assert.equal(second.s.want.direct, true);
    assert.equal(directPreferred(), true);

    // 直接播明明沒畫面就出錯：這場回畫布，不再來回換，也不重新配對
    second.s.rtc.direct = true;
    second.s.rtc.cb.onDirectTrack({ stop() {} });
    video2.frame(1920, 1080);
    assert.equal(second.s.shownMode, 'direct');
    assert.equal(directPreferred(), true);
    video2.fire('error');
    for (let i = 0; i < 8; i++) await settle();
    assert.equal(second.s.display, 'canvas');
    assert.equal(second.s.want.direct, false);
    assert.equal(second.s.directBroken, true);
    assert.equal(directPreferred(), false, '沒看到畫面就出錯：忘掉直接播');
    await pass(300);
    assert.equal(second.s.directTimer, 0, '回畫布後直接播的計時器要收掉');
  } finally {
    globalThis.requestAnimationFrame = oldRaf;
    if (oldVD === undefined) delete globalThis.VideoDecoder; else globalThis.VideoDecoder = oldVD;
    if (oldPC === undefined) delete globalThis.RTCPeerConnection; else globalThis.RTCPeerConnection = oldPC;
    if (oldMS === undefined) delete globalThis.MediaStream; else globalThis.MediaStream = oldMS;
    Object.assign(settings, kept);
    allowBlend();
    if (oldDirect === null) localStorage.removeItem('viple.direct'); else localStorage.setItem('viple.direct', oldDirect);
  }
});

await test('直接播張數看 getVideoPlaybackQuality 的 total-dropped 差值，rVFC 只判斷第一張；統計不能用才退回 rVFC', async () => {
  const kept = { res: settings.res, fps: settings.fps, blend: settings.blend, auto: settings.auto, transport: settings.transport };
  const oldVD = globalThis.VideoDecoder;
  const oldPC = globalThis.RTCPeerConnection;
  const oldMS = globalThis.MediaStream;
  const oldRaf = globalThis.requestAnimationFrame;
  const oldDirect = localStorage.getItem('viple.direct');
  const oldListen = globalThis.addEventListener;
  const oldUnlisten = globalThis.removeEventListener;
  allowBlend();
  Object.assign(settings, { res: '1080', fps: 60, blend: false, auto: false, transport: 'auto' });
  globalThis.addEventListener = () => {};
  globalThis.removeEventListener = () => {};
  globalThis.VideoDecoder = { isConfigSupported: async (c) => ({ supported: /^avc/.test(c.codec) }) };
  globalThis.RTCPeerConnection = class {};
  globalThis.MediaStream = class {
    constructor(tracks) {
      this.tracks = tracks;
    }
  };
  globalThis.requestAnimationFrame = () => 1;
  const fakeVideo = (quality = 'ok') => {
    const on = new Map();
    const v = {
      hidden: true, videoWidth: 0, videoHeight: 0, readyState: 0, paused: true, srcObject: null, frames: 0, dropped: 0, rvfc: null,
      addEventListener(n, f) { on.set(n, [...(on.get(n) || []), f]); },
      removeEventListener(n, f) { on.set(n, (on.get(n) || []).filter((x) => x !== f)); },
      play() { this.paused = false; return Promise.resolve(); },
      pause() { this.paused = true; },
      requestVideoFrameCallback(f) { this.rvfc = f; return 1; },
      // 假的 60 張畫面，但 rVFC 只回報 48 次（電視實測 47～50）
      add(frames, rvfcCalls) {
        for (let i = 0; i < frames; i++) {
          this.frames++;
          if (!this.videoWidth) {
            this.videoWidth = 1920;
            this.videoHeight = 1080;
            this.readyState = 2;
            this.paused = false;
          }
        }
        for (let i = 0; i < rvfcCalls; i++) {
          const f = this.rvfc;
          this.rvfc = null;
          f?.(performance.now(), { width: 1920, height: 1080 });
        }
      },
    };
    if (quality === 'ok') v.getVideoPlaybackQuality = function () { return { totalVideoFrames: this.frames, droppedVideoFrames: this.dropped }; };
    if (quality === 'zero') v.getVideoPlaybackQuality = () => ({ totalVideoFrames: 0, droppedVideoFrames: 0 });
    return v;
  };
  const make = (video) => {
    const sent = [];
    const events = [];
    const on = new Proxy({}, { get: (_, k) => (...a) => events.push([k, ...a]) });
    const canvas = { hidden: false, transferControlToOffscreen: () => ({}), cloneNode: () => canvas, replaceWith() {} };
    const s = new Session(canvas, on, { video });
    s.worker = {
      postMessage: (m) => {
        if (m.k === 'restart' || m.k === 'init') sent.push([m.k, m.start, m.direct]);
        else if (m.k === 'directStats') sent.push(['dstats', m.s]);
      },
      terminate() {},
    };
    s.mode = Promise.resolve('0');
    s.linkState = 'open';
    return { s, sent, events, canvas };
  };
  const run = async (s, video, rvfcPer250, secs) => {
    for (let i = 0; i < secs * 4; i++) {
      video.add(15, rvfcPer250);
      s.info.rtc = { frames: video.frames, decodeMs: 0 };
      await pass(250);
    }
  };
  try {
    // 品質統計正常：60 張只回報 rVFC 48 次也不算跟不上
    rememberDirect();
    const video = fakeVideo('ok');
    const { s, sent } = make(video);
    await s.restart();
    assert.deepEqual([s.display, s.want.direct], ['direct', true]);
    s.rtc.cb.onDirectTrack({ stop() {} });
    await run(s, video, 12, 3);
    const ds = sent.filter((x) => x[0] === 'dstats').map((x) => x[1]);
    assert.ok(ds.length >= 2);
    const last = ds.at(-1);
    assert.ok(last.fps > 58 && last.fps < 62, `fps 要看品質統計的 60 張，不是 rVFC 的 48：${last.fps}`);
    assert.equal(last.behind, 0, '解出 60、顯示 60，behind 為 0');
    assert.equal(last.dropped, 0);
    // 直接把統計交給看門狗：留在直接播、不觸發 DirectWatch、不降張數
    for (let i = 0; i < 20; i++) {
      s.fromWorker({ k: 'stats', ...last });
      await settle();
    }
    assert.equal(s.display, 'direct');
    assert.deepEqual([s.auto.fps, s.auto.area], [0, 0]);
    assert.equal(sent.filter((x) => x[0] === 'restart').length, 1);
    s.close();
    await pass(200);

    // 沒有 getVideoPlaybackQuality：退回 rVFC 計數
    rememberDirect();
    const noQ = fakeVideo('none');
    const noQS = make(noQ);
    await noQS.s.restart();
    noQS.s.rtc.cb.onDirectTrack({ stop() {} });
    await run(noQS.s, noQ, 15, 3);
    const dq = noQS.sent.filter((x) => x[0] === 'dstats').map((x) => x[1]).at(-1);
    assert.ok(dq.fps > 58 && dq.fps < 62, `沒有品質統計時照 rVFC 的 60 張算：${dq.fps}`);
    assert.equal(noQS.s.directQDead, true);
    noQS.s.close();
    await pass(200);

    // 品質統計一直不動（一直回 0）：一秒後退回 rVFC 計數，不能當成 0 張而一直降階
    rememberDirect();
    const deadQ = fakeVideo('zero');
    const deadQS = make(deadQ);
    await deadQS.s.restart();
    deadQS.s.rtc.cb.onDirectTrack({ stop() {} });
    await run(deadQS.s, deadQ, 15, 3);
    const zd = deadQS.sent.filter((x) => x[0] === 'dstats').map((x) => x[1]).at(-1);
    assert.equal(deadQS.s.directQDead, true);
    assert.ok(zd.fps > 58 && zd.fps < 62, `品質統計不動時退回 rVFC：${zd.fps}`);
    assert.equal(zd.behind, 0);
    deadQS.s.close();
    await pass(200);
  } finally {
    globalThis.requestAnimationFrame = oldRaf;
    globalThis.addEventListener = oldListen;
    globalThis.removeEventListener = oldUnlisten;
    if (oldVD === undefined) delete globalThis.VideoDecoder; else globalThis.VideoDecoder = oldVD;
    if (oldPC === undefined) delete globalThis.RTCPeerConnection; else globalThis.RTCPeerConnection = oldPC;
    if (oldMS === undefined) delete globalThis.MediaStream; else globalThis.MediaStream = oldMS;
    Object.assign(settings, kept);
    allowBlend();
    if (oldDirect === null) localStorage.removeItem('viple.direct'); else localStorage.setItem('viple.direct', oldDirect);
  }
});

await test('換直接播 5 秒沒有第一張就退回畫布；已經自動降過的張數與大小換直接播時還原', async () => {
  const kept = { res: settings.res, fps: settings.fps, blend: settings.blend, auto: settings.auto, transport: settings.transport };
  const oldVD = globalThis.VideoDecoder;
  const oldPC = globalThis.RTCPeerConnection;
  const oldMS = globalThis.MediaStream;
  const oldRaf = globalThis.requestAnimationFrame;
  const oldDirect = localStorage.getItem('viple.direct');
  const oldListen = globalThis.addEventListener;
  const oldUnlisten = globalThis.removeEventListener;
  allowBlend();
  Object.assign(settings, { res: '1080', fps: 60, blend: false, auto: false, transport: 'auto' });
  globalThis.addEventListener = () => {};
  globalThis.removeEventListener = () => {};
  globalThis.VideoDecoder = { isConfigSupported: async (c) => ({ supported: /^avc/.test(c.codec) }) };
  globalThis.RTCPeerConnection = class {};
  globalThis.MediaStream = class {
    constructor(tracks) {
      this.tracks = tracks;
    }
  };
  globalThis.requestAnimationFrame = () => 1;
  const fakeVideo = () => {
    const on = new Map();
    return {
      hidden: true, videoWidth: 0, videoHeight: 0, readyState: 0, paused: true, srcObject: null, frames: 0, dropped: 0, rvfc: null,
      addEventListener(n, f) { on.set(n, [...(on.get(n) || []), f]); },
      removeEventListener(n, f) { on.set(n, (on.get(n) || []).filter((x) => x !== f)); },
      play() { this.paused = false; return Promise.resolve(); },
      pause() { this.paused = true; },
      requestVideoFrameCallback(f) { this.rvfc = f; return 1; },
      getVideoPlaybackQuality() { return { totalVideoFrames: this.frames, droppedVideoFrames: this.dropped }; },
    };
  };
  const make = (video) => {
    const sent = [];
    const events = [];
    const on = new Proxy({}, { get: (_, k) => (...a) => events.push([k, ...a]) });
    const canvas = { hidden: false, transferControlToOffscreen: () => ({}), cloneNode: () => canvas, replaceWith() {} };
    const s = new Session(canvas, on, { video });
    s.worker = {
      postMessage: (m) => {
        if (m.k === 'restart' || m.k === 'init') sent.push([m.k, m.start, m.direct]);
      },
      terminate() {},
    };
    s.mode = Promise.resolve('0');
    s.linkState = 'open';
    return { s, sent, events, canvas };
  };
  try {
    // 記住直接播，但一直沒有第一張：5 秒到就退回畫布，忘掉直接播
    rememberDirect();
    const video = fakeVideo();
    const { s, sent } = make(video);
    await s.restart();
    assert.deepEqual([s.display, s.want.direct], ['direct', true]);
    await pass(4900);
    await settle();
    assert.equal(s.display, 'direct', '還沒滿 5 秒');
    await pass(200);
    for (let i = 0; i < 8; i++) await settle();
    assert.equal(s.display, 'canvas');
    assert.equal(s.want.direct, false);
    assert.equal(s.directBroken, true);
    assert.equal(directPreferred(), false, '沒看到第一張：忘掉直接播');
    assert.equal(s.directWaitTimer, 0);
    assert.equal(sent.filter((x) => x[0] === 'restart').at(-1)[2], false);
    s.close();
    await pass(200);

    // 畫布已經自動降過張數與大小：換成直接播時還原再試
    localStorage.removeItem('viple.direct');
    const v2 = fakeVideo();
    const two = make(v2);
    await two.s.restart();
    assert.deepEqual([two.s.display, two.s.want.direct], ['canvas', false]);
    two.s.auto = { fps: 30, area: 1280 * 720, codec: 'avc1.64002a' };
    two.sent.length = 0;
    const slow = { k: 'stats', source: 'ws', target: 60, hz: 59, turns: 31, fps: 20, decoded: 35, undecoded: 6, stalls: 0, behind: 20, dropped: 14 };
    for (let i = 0; i < 7; i++) {
      two.s.fromWorker(slow);
      await settle();
    }
    for (let i = 0; i < 8; i++) await settle();
    assert.deepEqual([two.s.display, two.s.want.direct], ['direct', true]);
    assert.deepEqual(two.s.auto, { fps: 0, area: 0 }, '自動降過的張數與大小已還原');
    const start = two.sent.filter((x) => x[0] === 'restart').at(-1);
    assert.deepEqual([start[1].w, start[1].h, start[1].fps], [1920, 1080, 60]);
    two.s.close();
  } finally {
    globalThis.requestAnimationFrame = oldRaf;
    globalThis.addEventListener = oldListen;
    globalThis.removeEventListener = oldUnlisten;
    if (oldVD === undefined) delete globalThis.VideoDecoder; else globalThis.VideoDecoder = oldVD;
    if (oldPC === undefined) delete globalThis.RTCPeerConnection; else globalThis.RTCPeerConnection = oldPC;
    if (oldMS === undefined) delete globalThis.MediaStream; else globalThis.MediaStream = oldMS;
    Object.assign(settings, kept);
    allowBlend();
    if (oldDirect === null) localStorage.removeItem('viple.direct'); else localStorage.setItem('viple.direct', oldDirect);
  }
});

await test('降級前先看網頁迴圈跟不跟得上螢幕：電視要 30 張、轉 30 圈也算畫不動，強裝置不算', () => {
  const tv = new LoopRate();
  for (let k = 0; k < 5; k++) tv.feed({ turns: 30, hz: 60, target: 30 });
  assert.equal(tv.slow(), true);
  const strong = new LoopRate();
  for (let k = 0; k < 10; k++) strong.feed({ turns: 60, hz: 60 });
  strong.feed({ turns: 20, hz: 60 }); // 一次抖動
  assert.equal(strong.slow(), false);
  const idle = new LoopRate(); // 直接播與背景的統計不算
  for (let k = 0; k < 5; k++) { idle.feed({ turns: 1, hz: 60, direct: true }); idle.feed({ turns: 1, hz: 60, hidden: true }); }
  assert.equal(idle.slow(), false);
});

console.log(`browser logic: ${done} tests passed`);
process.exit(0);
