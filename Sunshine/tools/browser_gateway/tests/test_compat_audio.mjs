// 相容版頁面的聲音 worklet（compat-audio.js）：模擬一小時、時鐘差 ±200 ppm、到達抖動 0～80 ms、
// 偶爾 300 ms 停頓，檢查見底只發生在停頓、停頓後恢復、輸出的相鄰樣本差不超過正弦波正常變化。
//   node test_compat_audio.mjs
import assert from 'node:assert/strict';

let Processor = null;
globalThis.AudioWorkletProcessor = class {
  constructor() {
    this.port = { postMessage() {} };
  }
};
globalThis.registerProcessor = (name, cls) => {
  if (name === 'compat-audio') Processor = cls;
};
globalThis.sampleRate = 48000;
await import(new URL('../../../src_assets/common/assets/browser/compat-audio.js', import.meta.url).href);
assert.ok(Processor, 'compat-audio.js 要註冊 compat-audio');

const STEPS = [
  7, 8, 9, 10, 11, 12, 13, 14, 16, 17, 19, 21, 23, 25, 28, 31, 34, 37, 41, 45, 50, 55, 60, 66, 73, 80, 88, 97, 107, 118, 130, 143, 157, 173,
  190, 209, 230, 253, 279, 307, 337, 371, 408, 449, 494, 544, 598, 658, 724, 796, 876, 963, 1060, 1166, 1282, 1411, 1552, 1707, 1878, 2066,
  2272, 2499, 2749, 3024, 3327, 3660, 4026, 4428, 4871, 5358, 5894, 6484, 7132, 7845, 8630, 9493, 10442, 11487, 12635, 13899, 15289, 16818,
  18500, 20350, 22385, 24623, 27086, 29794, 32767,
];
const MOVES = [-1, -1, -1, -1, 2, 4, 6, 8];

/** 跟閘道 adpcm.h 一樣的編碼器，每包自帶左右聲道的狀態 */
function makeEncoder() {
  const channels = [{ value: 0, index: 0 }, { value: 0, index: 0 }];
  const apply = (c, code) => {
    const step = STEPS[c.index];
    const delta = (step >> 3) + (code & 4 ? step : 0) + (code & 2 ? step >> 1 : 0) + (code & 1 ? step >> 2 : 0);
    c.value = Math.max(-32768, Math.min(32767, code & 8 ? c.value - delta : c.value + delta));
    c.index = Math.max(0, Math.min(88, c.index + MOVES[code & 7]));
  };
  return {
    packet(left, right) {
      const out = new Uint8Array(8 + left.length);
      for (let c = 0; c < 2; c++) {
        const ch = channels[c];
        out[c * 4] = ch.value & 255;
        out[c * 4 + 1] = (ch.value >> 8) & 255;
        out[c * 4 + 2] = ch.index;
      }
      for (let i = 0; i < left.length; i++) {
        let mixed = 0;
        for (let c = 0; c < 2; c++) {
          const target = Math.round((c === 0 ? left[i] : right[i]) * 32767);
          const ch = channels[c];
          let diff = target - ch.value;
          let step = STEPS[ch.index];
          let code = 0;
          if (diff < 0) {
            code = 8;
            diff = -diff;
          }
          for (let bit = 4; bit; bit >>= 1, step >>= 1) {
            if (diff >= step) {
              code |= bit;
              diff -= step;
            }
          }
          apply(ch, code);
          mixed |= c === 0 ? code : code << 4;
        }
        out[8 + i] = mixed;
      }
      return out;
    },
  };
}

function packet(seq, timeMs, body) {
  const buf = new Uint8Array(8 + body.length);
  const v = new DataView(buf.buffer);
  v.setUint8(0, 4);
  v.setUint8(1, 1);
  v.setUint16(2, seq & 0xffff, true);
  v.setUint32(4, timeMs >>> 0, true);
  buf.set(body, 8);
  return buf;
}

/**
 * 跑模擬。時鐘差：裝置比主機快 ppm（正數＝裝置時鐘快，一秒跑 48000*(1+ppm*1e-6) 個樣本）。
 * 停頓：每 stallEvery 秒一次，在 [開始, 開始+stallMs) 送出的包晚 stallMs 才到（舊包加上新流一起到，像 TCP 塞住後一次補送）。
 */
function simulate({ secs = 3600, ppm = 200, jitterMax = 0.08, stallEvery = 120, stallMs = 300, seed = 1, freq = 440, amp = 0.35, hold = null }) {
  const proc = new Processor();
  const stats = { audio: 0, target: 100, underruns: 0, gap: 0, rate: 0, over: 0 };
  const port = proc.port;
  port.postMessage = (m) => {
    for (const k of ['audio', 'target', 'underruns', 'gap', 'rate', 'over']) if (typeof m[k] === 'number') stats[k] = m[k];
  };
  const enc = makeEncoder();
  const deviceFactor = 1 + ppm * 1e-6;
  const stalls = [];
  if (stallEvery > 0) {
    for (let t = stallEvery; t + stallMs / 1000 <= secs; t += stallEvery) stalls.push([t, t + stallMs / 1000]);
  }
  let s = seed >>> 0;
  const rnd = () => {
    s = (Math.imul(s, 1103515245) + 12345) & 0x7fffffff;
    return s / 0x7fffffff;
  };
  const arrivals = [];
  let seq = 1000;
  const phase = 2 * Math.PI * freq / 48000;
  const count = Math.floor(secs * 100);
  for (let n = 0; n < count; n++) {
    const sent = n * 0.01;
    const left = new Float32Array(480);
    const right = new Float32Array(480);
    for (let i = 0; i < 480; i++) {
      const x = amp * Math.sin(phase * (n * 480 + i));
      left[i] = x;
      right[i] = x * 0.7;
    }
    const body = enc.packet(left, right);
    let arrive = sent + rnd() * jitterMax;
    for (const [a, b] of stalls) {
      if (sent >= a && sent < b) {
        arrive = b + (sent - a) + rnd() * 0.005;
        break;
      }
    }
    arrivals.push({ arrive, seq, timeMs: Math.round(sent * 1000), body });
    seq++;
  }
  arrivals.sort((a, b) => a.arrive - b.arrive);
  const blockFrames = 128;
  const blockReal = blockFrames / (48000 * deviceFactor);
  const outL = new Float32Array(blockFrames);
  const outR = new Float32Array(blockFrames);
  const out = [[outL, outR]];
  let nextArrival = 0;
  let prev = 0;
  let maxDiff = 0;
  let samples = 0;
  let peakSecond = new Float64Array(secs + 2);
  const underrunsAt = [];
  let real = 0;
  let prevUnder = 0;
  const blocks = Math.floor(secs / blockReal);
  for (let b = 0; b < blocks; b++) {
    real = b * blockReal;
    if (hold && b % 94 === 0) port.onmessage({ data: { hold: hold(real) } });
    while (nextArrival < arrivals.length && arrivals[nextArrival].arrive <= real) {
      const p = arrivals[nextArrival++];
      port.onmessage({ data: packet(p.seq, p.timeMs, p.body) });
    }
    proc.process([], out);
    if (proc.underCount > prevUnder) {
      underrunsAt.push(real);
      prevUnder = proc.underCount;
    }
    const sec = Math.floor(real);
    let peak = 0;
    for (let i = 0; i < blockFrames; i++) {
      const v = outL[i];
      const a = v < 0 ? -v : v;
      if (a > peak) peak = a;
      if (real > 2) {
        const d = Math.abs(v - prev);
        if (d > maxDiff) maxDiff = d;
        samples++;
      }
      prev = v;
    }
    if (peak > peakSecond[sec]) peakSecond[sec] = peak;
  }
  return {
    stats,
    stalls,
    underrunsAt,
    maxDiff,
    samples,
    peakSecond,
    maxDiffLimit: 1.6 * amp * 2 * Math.PI * freq / 48000,
  };
}

let done = 0;
const test = (name, fn) => {
  fn();
  done++;
  console.log('ok   ' + name);
};

test('一小時、+200 ppm、抖動 0～80 ms、每 120 秒停 300 ms：只在停頓時見底、之後恢復、沒有跳點', () => {
  const r = simulate({ secs: 3600, ppm: 200, jitterMax: 0.08, stallEvery: 120, stallMs: 300, seed: 3 });
  assert.equal(r.stalls.length, 29);
  assert.equal(r.stats.underruns, r.stalls.length, JSON.stringify(r.stats));
  assert.equal(r.underrunsAt.length, r.stalls.length);
  for (let i = 0; i < r.stalls.length; i++) {
    const [a, b] = r.stalls[i];
    assert.ok(r.underrunsAt[i] >= a - 0.02 && r.underrunsAt[i] <= b + 0.05, `underrun ${i} at ${r.underrunsAt[i]} not in stall ${a}..${b}`);
  }
  assert.ok(r.stats.gap > 0 && r.stats.gap < r.stalls.length * 700, `gap ${r.stats.gap}`);
  assert.ok(r.stats.over > 0, `aover ${r.stats.over}`);
  assert.ok(r.stats.target > 100 && r.stats.target <= 250, `atarget ${r.stats.target}`);
  for (const [a] of r.stalls) {
    const sec = Math.floor(a) + 1;
    assert.ok(r.peakSecond[sec] > 0.1, `no recovery after stall at ${a}: peak ${r.peakSecond[sec]}`);
  }
  assert.ok(r.maxDiff < r.maxDiffLimit, `jump ${r.maxDiff} >= ${r.maxDiffLimit}`);
});

test('一小時、-200 ppm、抖動 0～80 ms、每 120 秒停 300 ms：同樣只在停頓時見底且沒有跳點', () => {
  const r = simulate({ secs: 3600, ppm: -200, jitterMax: 0.08, stallEvery: 120, stallMs: 300, seed: 7 });
  assert.equal(r.stats.underruns, r.stalls.length, JSON.stringify(r.stats));
  for (let i = 0; i < r.stalls.length; i++) {
    const [a, b] = r.stalls[i];
    assert.ok(r.underrunsAt[i] >= a - 0.02 && r.underrunsAt[i] <= b + 0.05, `underrun ${i} at ${r.underrunsAt[i]} not in stall ${a}..${b}`);
  }
  assert.ok(r.stats.gap > 0 && r.stats.over > 0, JSON.stringify(r.stats));
  for (const [a] of r.stalls) {
    const sec = Math.floor(a) + 1;
    assert.ok(r.peakSecond[sec] > 0.1, `no recovery after stall at ${a}: peak ${r.peakSecond[sec]}`);
  }
  assert.ok(r.maxDiff < r.maxDiffLimit, `jump ${r.maxDiff} >= ${r.maxDiffLimit}`);
});

test('長時間穩定且抖動很小：目標緩衝慢慢縮小，仍不見底', () => {
  const r = simulate({ secs: 1200, ppm: 200, jitterMax: 0.003, stallEvery: 0, seed: 11 });
  assert.equal(r.stats.underruns, 0, JSON.stringify(r.stats));
  assert.ok(r.stats.target < 100 && r.stats.target >= 60, `atarget ${r.stats.target}`);
  assert.equal(r.stats.gap, 0);
  assert.ok(r.maxDiff < r.maxDiffLimit, `jump ${r.maxDiff} >= ${r.maxDiffLimit}`);
});

test('畫面晚 0.5 秒：聲音跟著留 0.5 秒，300 ms 的停頓聽不出來；畫面變快時也不丟聲音', () => {
  const r = simulate({ secs: 600, ppm: 200, jitterMax: 0.05, stallEvery: 100, stallMs: 300, seed: 5, hold: (t) => (t < 330 ? 500 : 150) });
  assert.equal(r.stats.underruns, r.stalls.filter(([a]) => a > 330).length, JSON.stringify(r.stats));
  assert.ok(r.maxDiff < r.maxDiffLimit, `jump ${r.maxDiff} >= ${r.maxDiffLimit}`);
  const s = simulate({ secs: 120, ppm: 0, jitterMax: 0.02, stallEvery: 0, seed: 6, hold: (t) => (t < 60 ? 500 : 120) });
  assert.equal(s.stats.underruns, 0);
  assert.equal(s.stats.over, 0, JSON.stringify(s.stats));
  assert.equal(Math.round(s.stats.target), 120);
  assert.ok(Math.abs(s.stats.audio - 120) < 40, JSON.stringify(s.stats));
});

test('序號跳號不會卡住，後面的聲音照樣放出來', () => {
  const proc = new Processor();
  const port = proc.port;
  let last = null;
  port.postMessage = (m) => { last = m; };
  const enc = makeEncoder();
  let seq = 1;
  const out = [[new Float32Array(128), new Float32Array(128)]];
  // 先送一秒的包，中間故意跳掉幾包
  let pi = 0;
  const packets = [];
  for (let n = 0; n < 200; n++) {
    if (n >= 40 && n < 43) continue;
    const left = new Float32Array(480);
    const right = new Float32Array(480);
    for (let i = 0; i < 480; i++) left[i] = right[i] = 0.3 * Math.sin(2 * Math.PI * 440 * ((n * 480 + i) / 48000));
    const body = enc.packet(left, right);
    const pkt = packet(seq++, n * 10, body);
    packets.push([n * 0.01, pkt]);
  }
  let pi2 = 0;
  let lastPeak = 0;
  for (let b = 0; b < 600; b++) {
    const t = b * 128 / 48000;
    while (pi2 < packets.length && packets[pi2][0] <= t) port.onmessage({ data: packets[pi2++][1] });
    proc.process([], out);
    let peak = 0;
    for (let i = 0; i < 128; i++) peak = Math.max(peak, Math.abs(out[0][0][i]));
    if (t > 1.5) lastPeak = Math.max(lastPeak, peak);
  }
  assert.ok(lastPeak > 0.1, `sound did not resume after sequence gap: ${lastPeak} ${JSON.stringify(last)}`);
  assert.equal(proc.underCount, 0, 'missing seq packets are not an underrun');
});

/** 閘道 audio_pack_t 格式：flags>>4＝帶幾包舊的，每包 4 位元組{u16 大小,u8 往回第幾包,u8 早幾毫秒}，再接舊包本體與這一包 */
function packedPacket(seq, timeMs, body, olds) {
  const list = olds || [];
  let total = 8 + list.length * 4 + body.length;
  for (const o of list) total += o.body.length;
  const buf = new Uint8Array(total);
  const v = new DataView(buf.buffer);
  v.setUint8(0, 4);
  v.setUint8(1, 1 | (list.length << 4));
  v.setUint16(2, seq & 0xffff, true);
  v.setUint32(4, timeMs >>> 0, true);
  let at = 8 + list.length * 4;
  list.forEach((o, i) => {
    v.setUint16(8 + i * 4, o.body.length, true);
    v.setUint8(8 + i * 4 + 2, o.back);
    v.setUint8(8 + i * 4 + 3, o.ago);
  });
  for (const o of list) {
    buf.set(o.body, at);
    at += o.body.length;
  }
  buf.set(body, at);
  return buf;
}

function renderPackets(packets) {
  const proc = new Processor();
  const port = proc.port;
  port.postMessage = () => {};
  const out = [[new Float32Array(128), new Float32Array(128)]];
  let next = 0;
  let prev = 0;
  let maxDiff = 0;
  let peak = 0;
  const blocks = Math.ceil(packets[packets.length - 1][0] * 48000 / 128) + 20;
  for (let b = 0; b < blocks; b++) {
    const t = (b * 128) / 48000;
    while (next < packets.length && packets[next][0] <= t) port.onmessage({ data: packets[next++][1] });
    proc.process([], out);
    for (let i = 0; i < 128; i++) {
      const x = out[0][0][i];
      if (t > 0.5) {
        const d = Math.abs(x - prev);
        if (d > maxDiff) maxDiff = d;
      }
      if (Math.abs(x) > peak) peak = Math.abs(x);
      prev = x;
    }
  }
  return { proc, maxDiff, peak };
}

function sinePackets(count) {
  const enc = makeEncoder();
  const list = [];
  for (let n = 0; n < count; n++) {
    const left = new Float32Array(480);
    const right = new Float32Array(480);
    for (let i = 0; i < 480; i++) {
      const x = 0.3 * Math.sin(2 * Math.PI * 440 * ((n * 480 + i) / 48000));
      left[i] = x;
      right[i] = x * 0.7;
    }
    list.push({ seq: 1000 + n, at: n * 0.01, body: enc.packet(left, right) });
  }
  return list;
}

test('DataChannel 掉一包（10 ms）：後面的封包帶著就會補回來，不會記成 lost', () => {
  const src = sinePackets(300);
  const dropped = 120;
  const sent = src.filter((_, n) => n !== dropped);
  const packets = sent.map((p) => {
    const n = p.seq - 1000;
    const olds = [];
    if (n >= dropped + 3) {
      // 第 dropped+3 包往回 3 包正好是掉的那一包（audio_pack_t 的 offsets 第一個）
      const old = src[n - 3];
      olds.push({ back: 3, ago: 30, body: old.body });
    }
    return [p.at, packedPacket(p.seq, n * 10, p.body, olds)];
  });
  const r = renderPackets(packets);
  assert.equal(r.proc.lost, 0, '冗餘補回來的包不算 lost');
  assert.equal(r.proc.underCount, 0, '缺口接得上，沒有見底');
  assert.ok(r.peak > 0.1, '聲音有放出來');
  assert.ok(r.maxDiff < 1.6 * 0.3 * 2 * Math.PI * 440 / 48000, `jump ${r.maxDiff}`);
});

test('沒有冗餘可補的缺包：worklet 平滑接過、不爆音，lost 累計', () => {
  const src = sinePackets(300);
  const packets = src.filter((_, n) => n !== 120).map((p) => [p.at, packedPacket(p.seq, (p.seq - 1000) * 10, p.body, [])]);
  const r = renderPackets(packets);
  assert.equal(r.proc.lost, 1, '真的缺的一包記進 alost');
  assert.ok(r.peak > 0.1, '後面照樣放出來');
  assert.ok(r.maxDiff < 1.6 * 0.3 * 2 * Math.PI * 440 / 48000, `jump ${r.maxDiff}`);
});

test('同一包從兩條路重複送到：照序號只放一次', () => {
  const src = sinePackets(80);
  const packets = [];
  for (const p of src) {
    const n = p.seq - 1000;
    const buf = packedPacket(p.seq, n * 10, p.body, []);
    packets.push([p.at, buf]);
    if (n % 5 === 0) packets.push([p.at + 0.001, buf]);
  }
  const r = renderPackets(packets);
  assert.equal(r.proc.lost, 0);
  assert.equal(r.proc.underCount, 0);
  assert.ok(r.peak > 0.1);
});

console.log(`compat audio: ${done} tests passed`);
