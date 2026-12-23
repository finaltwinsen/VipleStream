// §AUDIO-RTP 聲音從封包到放出來：掉包、一批一批到、停住、晚到、主機停過聲音、換路、舊的閘道。用正式的 audio-pipe.js 與
// audio-worklet.js，瀏覽器的東西用假的，線路用固定種子的亂數：
//   node test_audio_playout.mjs
// 給舊版的資料夾時只印對照表：BROWSER_DIR=<assets/browser 的位置> node test_audio_playout.mjs
import assert from 'node:assert/strict';
import { pathToFileURL } from 'node:url';

const DIR = process.env.BROWSER_DIR ? pathToFileURL(process.env.BROWSER_DIR + '/').href : new URL('../../../src_assets/common/assets/browser/', import.meta.url).href;
const load = (f) => import(DIR + f);

let now = 0;
Object.defineProperty(globalThis, 'performance', { value: { now: () => now }, configurable: true });
let Ring = null;
globalThis.AudioWorkletProcessor = class { port = {}; };
globalThis.registerProcessor = (_, c) => (Ring = c);

// 右聲道的值就是「第幾個樣本」，看得出放到哪裡；補出來的一定是放過的，位置不會往前
const LONG = 64 * 48000;
const tone = (n) => {
  const l = new Float32Array(480);
  const r = new Float32Array(480);
  for (let i = 0; i < 480; i++) {
    const at = n * 480 + i;
    l[i] = 0.4 * Math.sin((2 * Math.PI * 300 * at) / 48000);
    r[i] = 0.25 + (0.5 * at) / LONG;
  }
  return [l, r];
};
let order = []; // 解碼器收到的順序
globalThis.EncodedAudioChunk = class { constructor(o) { Object.assign(this, o); } };
// 跟 Chrome 一樣：解出來的時間從第一個開始自己累計，不管送進來的中間跳了多少
globalThis.AudioDecoder = class {
  static isConfigSupported = async () => ({ supported: true });

  constructor(cb) {
    this.cb = cb;
    this.state = 'configured';
  }

  configure() {}

  close() { this.state = 'closed'; }

  decode(c) {
    this.at ??= c.timestamp;
    const n = new DataView(c.data.buffer, c.data.byteOffset).getUint32(0, true);
    order.push(n);
    const pcm = tone(n);
    this.cb.output({ numberOfFrames: 480, numberOfChannels: 2, timestamp: this.at, copyTo: (o, { planeIndex }) => o.set(pcm[planeIndex]), close() {} });
    this.at += 10000;
  }
};
await load('audio-worklet.js');
const { AudioPipe } = await load('audio-pipe.js');

/** 閘道送的一包（audio_pack.h）。clock＝false：舊的閘道，沒有時間也不夾帶 */
function packet(n, sent, { olds = [], clock = true, first = 0 }) {
  const with_ = olds.filter((o) => sent.has(n - o) && sent.get(n) - sent.get(n - o) <= 100);
  const b = new ArrayBuffer(8 + with_.length * 8 + 4);
  const v = new DataView(b);
  v.setUint8(0, 2);
  v.setUint8(1, (clock ? 1 : 0) | (with_.length << 4));
  v.setUint16(2, first + n, true);
  v.setUint32(4, clock ? sent.get(n) : n * 10, true);
  with_.forEach((o, i) => {
    v.setUint16(8 + i * 4, 4, true);
    v.setUint8(10 + i * 4, o);
    v.setUint8(11 + i * 4, sent.get(n) - sent.get(n - o));
    v.setUint32(8 + with_.length * 4 + i * 4, n - o, true);
  });
  v.setUint32(8 + with_.length * 8, n, true);
  return b;
}

/**
 * 放 secs 秒。sound(t)：主機那時候有沒有聲音，沒有就不送；arrive(t, n)：t 送出的那一包什麼時候到，null＝掉了；via(t)：走哪條路；
 * deaf(t)：音效裝置那時候停住。
 * 傳回第 skip 秒起：每分鐘斷幾次、補出來的佔多少、完全沒聲音幾毫秒、延遲（從主機到放出來）
 */
function play(secs, arrive, { sound = () => true, skip = 5, twice = false, via = () => 2, deaf = () => false, ...how } = {}) {
  now = 0;
  order = [];
  const sent = new Map();
  const events = [];
  for (let t = 0, n = 0; t < secs * 1000; t += 10) {
    if (!sound(t)) continue;
    sent.set(n, t);
    const at = arrive(t, n);
    if (at !== null) {
      events.push([at, packet(n, sent, how), via(t)]);
      if (twice) events.push([at + 35, packet(n, sent, { ...how, olds: [] }), 1]);
    }
    n++;
  }
  events.sort((a, b) => a[0] - b[0]);
  const toRing = [];
  const toPipe = [];
  const ring = new Ring();
  const port = { postMessage: (m) => toPipe.push(structuredClone(m)) };
  ring.port.onmessage({ data: { port } });
  const pipe = new AudioPipe(() => {}, () => {}, () => {});
  const other = { postMessage: (m) => toRing.push(m), close() {} };
  pipe.setPort(other);
  pipe.setEnabled(true);
  const r = { breaks: 0, fake: 0, silent: 0, most: 0, late: [], heard: [], longest: 0, jump: 0 };
  let top = -1; // 放到第幾個樣本了
  let prev = -1;
  let run = 0;
  let total = 0;
  let before = 0;
  for (let q = 0; q < (secs * 48000) / 128; q++) {
    now = (q * 128) / 48;
    for (const m of toPipe.splice(0)) other.onmessage({ data: m });
    while (events.length && events[0][0] <= now) pipe.packet(...events.shift().slice(1));
    for (const m of toRing.splice(0)) port.onmessage({ data: m });
    const out = [new Float32Array(128), new Float32Array(128)];
    if (deaf(now)) continue; // 音效裝置停了一下：這段時間不會補叫
    ring.process([], [out]);
    r.most = Math.max(r.most, pipe.info.target);
    for (let i = 0; i < 128; i++) {
      if (now >= skip * 1000) r.jump = Math.max(r.jump, Math.abs(out[0][i] - before));
      before = out[0][i];
    }
    for (let i = 0; i < 128; i += 32) { // 約 0.7 ms 看一次
      const at = now + i / 48;
      const v = out[1][i];
      const pos = ((v - 0.25) / 0.5) * LONG;
      // 沒放過，而且一格一格往前走：補的那一段接縫會被抹平，數字有一小段是假的
      const real = pos > top && pos < top + 48000 && Math.abs(pos - prev - 32) < 2;
      prev = pos;
      if (real) {
        top = pos;
        r.heard[Math.floor(at)] = true;
      }
      if (at < skip * 1000) continue;
      total++;
      if (real) {
        run = 0;
        const n = Math.floor(pos / 480);
        r.late.push(at - sent.get(n) - (pos - n * 480) / 48);
      } else {
        if (!run++) r.breaks++;
        r.fake++;
        if (Math.abs(v) < 0.02) r.silent++;
        r.longest = Math.max(r.longest, (run * 32) / 48);
      }
    }
  }
  r.late.sort((a, b) => a - b);
  r.p50 = r.late[r.late.length >> 1];
  r.p95 = r.late[Math.floor(r.late.length * 0.95)];
  r.breaks = (r.breaks * 60) / (secs - skip);
  r.fake /= total;
  r.silent = (r.silent * 32) / 48;
  r.info = pipe.info;
  return r;
}

/** 一條線路。loss、run：掉多少、平均一次連掉幾包；batch：幾毫秒一批；stall：每 every 毫秒停這麼久 */
function line({ delay = 30, loss = 0, run = 1, batch = 0, stall = 0, every = 5000 }) {
  let seed = 7;
  const rnd = () => (seed = (Math.imul(seed, 1103515245) + 12345) & 0x7fffffff) / 0x7fffffff;
  let bad = false;
  let last = 0;
  return (t) => {
    if (bad) bad = rnd() < 1 - 1 / run;
    if (!bad) bad = rnd() < loss / (run * (1 - loss));
    if (batch) t = Math.ceil(t / batch) * batch;
    if (stall && t % every < stall) t += stall - (t % every);
    last = Math.max(last, t + delay + rnd());
    return bad ? null : last;
  };
}

const SPARES = [3, 8, 1]; // audio_pack.h 的 offsets
const LINES = [
  ['good', {}, 1],
  ['loss 1%', { loss: 0.01 }, 2],
  ['loss 5%', { loss: 0.05 }, 3],
  ['loss 20%', { loss: 0.2 }, 3],
  ['batch 100 ms', { batch: 100 }, 1],
  ['car: 10% x3, batch 80', { loss: 0.1, run: 3, batch: 80 }, 3],
  ['bad: 20% x5, batch 100, stall 250', { loss: 0.2, run: 5, batch: 100, stall: 250, every: 6000 }, 3],
  ['stall 250 every 5 s', { stall: 250 }, 1],
];
const results = {};
for (const [name, how, spares] of LINES) {
  const r = play(60, line(how), { skip: 11, olds: process.env.BROWSER_DIR ? [] : SPARES.slice(0, spares) });
  results[name.split(/[ :]/)[0] + (how.loss && !how.run ? how.loss * 100 : '')] = r;
  console.log(`     ${name.padEnd(36)} breaks/min=${r.breaks.toFixed(0).padStart(3)} not real=${(r.fake * 100).toFixed(1).padStart(4)}% silent=${r.silent.toFixed(0).padStart(5)}ms longest=${r.longest.toFixed(0).padStart(3)}ms latency=${r.p50.toFixed(0)}/${r.p95.toFixed(0)}ms`);
}
if (process.env.BROWSER_DIR) process.exit(0);

let done = 0;
const test = (name, f) => {
  f();
  done++;
  console.log('ok   ' + name);
};

test('線路好時不多等，掉了也接得上', () => {
  const { good, loss1, loss5, loss20, batch } = results;
  assert.ok(good.p95 < 87 && good.breaks === 0 && good.info.underruns === 0, String(good.p95)); // 以前也是 86
  assert.ok(loss1.breaks < 2 && loss5.breaks < 2 && loss5.p95 < 87);
  assert.ok(loss20.fake < 0.01 && loss20.silent === 0, String(loss20.fake));
  assert.ok(batch.breaks === 0 && batch.p95 < 150, String(batch.p95));
});

test('車上的線路：掉一成多、一批一批到、偶爾停住', () => {
  const { car, bad, stall } = results;
  assert.ok(car.fake < 0.02 && car.silent < 200 && car.p95 < 210, JSON.stringify([car.fake, car.silent, car.p95]));
  assert.ok(bad.fake < 0.1 && bad.silent < 2000 && bad.p95 < 240, JSON.stringify([bad.fake, bad.silent, bad.p95]));
  assert.ok(stall.silent === 0 && stall.longest < 70, JSON.stringify([stall.silent, stall.longest]));
});

test('缺口先等補回來的那一包，解碼照順序；真的等不到才跳過', () => {
  const lost = new Set([600, 601, 602, 900]);
  const r = play(12, (t, n) => (lost.has(n) ? null : t + 30), { olds: SPARES });
  assert.deepEqual([r.breaks, r.info.lost], [0, 0]);
  assert.deepEqual(order, [...Array(order.length).keys()]);
  assert.ok(order.length > 1190);
  const gone = new Set([800, 801, 802, 803, 804, 805, 806, 807, 808, 809, 810, 811]);
  const g = play(12, (t, n) => (gone.has(n) ? null : t + 30), { olds: SPARES });
  assert.ok(g.info.lost >= 4 && g.info.lost <= 12, String(g.info.lost));
  assert.deepEqual(order, order.slice().sort((a, b) => a - b));
  assert.ok(g.longest < 110 && g.jump < 0.1, JSON.stringify([g.longest, g.jump]));
});

test('後面的先到、同一包來兩次，都不影響', () => {
  const swapped = play(12, (t, n) => t + 30 + (n % 7 === 0 ? 25 : 0));
  assert.deepEqual([swapped.breaks, swapped.info.lost], [0, 0]);
  const twice = play(12, (t) => t + 30, { twice: true, olds: [3] });
  assert.equal(twice.breaks, 0);
  assert.deepEqual(order, [...Array(order.length).keys()]);
  assert.ok(order.length > 1190);
});

test('序號繞回', () => {
  const r = play(20, line({ loss: 0.05 }), { olds: SPARES, first: 65536 - 900 });
  assert.ok(r.breaks <= 4 && r.info.lost <= 1, JSON.stringify([r.breaks, r.info.lost]));
});

test('晚到馬上多留，半分鐘沒有再晚就收回來；零星一包晚到不算', () => {
  const late = (t) => (t >= 8000 && t < 8300 ? 8300 : t) + 30;
  const after = play(12, late, { skip: 9 });
  assert.ok(after.info.target === 200 && after.info.underruns <= 2 && after.breaks === 0, JSON.stringify(after.info));
  const again = play(60, late, { skip: 55 });
  assert.ok(again.info.target < 60 && again.p95 < 110, JSON.stringify([again.info.target, again.p95])); // 變速收回來，不跳
  assert.equal(again.info.trimmed, 0);
  const one = play(12, (t, n) => t + 30 + (n === 800 ? 90 : 0), { skip: 9 });
  assert.ok(one.info.target < 60, String(one.info.target));
});

test('線路突然慢很多或快很多：馬上跟上，不會整段沒有聲音', () => {
  const slower = play(12, (t) => t + (t < 6000 ? 20 : 420), { skip: 7 });
  assert.ok(slower.breaks === 0 && slower.p95 < 640, JSON.stringify([slower.breaks, slower.p95]));
  const faster = play(12, (t) => Math.max(t + (t < 6000 ? 420 : 20), t < 6000 ? 0 : 6420), { skip: 8 });
  assert.ok(faster.breaks <= 15 && faster.p95 < 290, JSON.stringify([faster.breaks, faster.p95]));
});

// 開場先走 WebSocket，排了幾百毫秒；換到直連之後，舊的那條還在路上的幾十包晚到很多，不可以拿來決定新的那條要留多少
test('換到快的路：剩下的舊封包不算，很快就回到該有的延遲', () => {
  for (const queue of [100, 300, 600]) {
    const r = play(20, (t) => t + (t < 5000 ? 20 + queue : 20), { via: (t) => (t < 5000 ? 0 : 2), skip: 12 });
    assert.ok(r.info.target < 60 && r.p95 < 100, JSON.stringify([queue, r.info.target, r.p95]));
  }
  // 建立直連時整頁會停一下，之後一次補齊
  const r = play(20, (t) => (t >= 5000 && t < 5500 ? 5500 : t) + 20, { via: (t) => (t < 5500 ? 0 : 2), skip: 7 });
  assert.ok(r.p95 < 130, String(r.p95));
});

test('音效裝置自己停一下、時鐘少走：不會每停一次就多留一點', () => {
  const r = play(60, (t) => t + 30, { deaf: (t) => t % 5000 < 50, skip: 10 });
  assert.ok(r.most < 60, String(r.most));
});

test('舊的閘道不說時間：聲音斷斷續續加上線路有點抖，不會越留越多', () => {
  let seed = 3;
  const rnd = () => (seed = (Math.imul(seed, 1103515245) + 12345) & 0x7fffffff) / 0x7fffffff;
  let last = 0;
  const r = play(60, (t) => (last = Math.max(last, t + 20 + rnd() * 20)), { clock: false, sound: (t) => t % 1537 < 400 });
  assert.ok(r.most < 60, String(r.most));
});

// §REVIEW-1224 P10：主機無聲時根本不送，不可以當成線路斷
for (const [name, how] of [['', {}], ['（舊的閘道不說時間）', { clock: false }]]) {
  test('主機沒出聲不算斷線，緩衝不變大' + name, () => {
    for (const [on, every] of [[1000, 5000], [20000, 30000]]) {
      const r = play(120, (t) => t + 30, { ...how, sound: (t) => t % every < on });
      assert.deepEqual([r.info.underruns, r.most < 60, r.p95 < 90], [0, true, true], JSON.stringify([on, every, r.info, r.most, r.p95]));
    }
  });

  test('比緩衝還短的提示音也馬上放完' + name, () => {
    for (const ms of [20, 50, 100]) {
      const { heard, jump } = play(31, (t) => t + 30, { ...how, skip: 0, sound: (t) => t % 3000 < ms });
      for (let at = 0; at < 30000; at += 3000) {
        const n = heard.slice(at, at + 250).filter(Boolean).length;
        assert.ok(n > ms - 6 && n < ms + 6, `${ms} ms at ${at}: ${n}`);
      }
      assert.ok(jump < 0.4, String(jump));
    }
  });
}

test('停過聲音、線路又會掉的時候，兩種分得開', () => {
  const r = play(60, line({ loss: 0.05, batch: 80 }), { olds: SPARES, sound: (t) => t % 4000 < 2000 });
  assert.ok(r.info.lost < 10 && r.info.target < 190, JSON.stringify(r.info));
});

const { Fill } = await load('audio-fill.js');
test('補的那一段：接得上、同一個音高、60 ms 內變成沒有', () => {
  const f = new Fill();
  const wave = (i) => 0.5 * Math.sin((2 * Math.PI * 220 * i) / 48000) + 0.2 * Math.sin((2 * Math.PI * 660 * i) / 48000);
  for (let i = 0; i < 6000; i++) f.played(wave(i), -wave(i));
  f.start();
  let prev = wave(5999);
  for (let i = 0; i < 3000; i++) {
    f.next();
    if (i < 480) assert.ok(Math.abs(f.outL - wave(6000 + i)) < 0.06 && Math.abs(f.outL + f.outR) < 1e-6, `${i}: ${f.outL} ${wave(6000 + i)}`);
    assert.ok(Math.abs(f.outL - prev) < 0.04, `${i}`);
    prev = f.outL;
    if (i >= 2880) assert.equal(Math.abs(f.outL), 0);
    f.played(f.outL, f.outR);
  }
  const silence = new Fill();
  silence.start();
  silence.next();
  assert.equal(silence.outL, 0);
});

const { parseAudio } = await load('protocol.js');
test('封包格式：舊的照樣讀，長度不對的不收', () => {
  const sent = new Map([...Array(20).keys()].map((n) => [n, 500 + n * 10]));
  const old = parseAudio(packet(9, sent, { clock: false, first: 7 }));
  assert.deepEqual([old.type, old.seq, old.clock, old.old.length, old.data.length], [2, 16, undefined, 0, 4]);
  const p = parseAudio(packet(9, sent, { olds: SPARES }));
  assert.deepEqual([p.seq, p.clock, p.data[0]], [9, 590, 9]);
  assert.deepEqual(p.old.map((o) => [o.back, o.ago, o.data[0]]).sort(), [[1, 10, 8], [3, 30, 6], [8, 80, 1]]);
  const whole = packet(9, sent, { olds: SPARES });
  for (let n = 0; n < whole.byteLength - 4; n++) assert.equal(parseAudio(whole.slice(0, n)), null, String(n));
});

console.log(`audio playout: ${done} tests passed`);
