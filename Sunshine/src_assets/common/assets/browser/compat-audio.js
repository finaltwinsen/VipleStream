// 相容版頁面的聲音：ADPCM 解碼、環形緩衝、連續重取樣都在聲音執行緒做。
// 舊 Firefox 的 AudioWorklet 不能 import，這個檔自己一份、語法保守（只用 class／var／function）。
// 訊息：主執行緒傳原始聲音封包（ArrayBuffer 或 Uint8Array）；這裡定時回 { audio, target,
// underruns, gap, rate, over }，見底時另外回 { event: 'underrun', ... }。

var SR = 48000;
var MS = 48; // 每毫秒 48 個 48 kHz 的樣本
var FRAME = 480; // 一包 10 ms
var SLOTS = 256; // 約 2.56 秒
var CAP = SLOTS * FRAME;

var FADE_OUT_FRAMES = 240; // 剩 5 ms 時淡出，來不及才不會爆音
var FADE_IN_FRAMES = 240; // 恢復、開頭從 0 淡入 5 ms
var XFADE_FRAMES = 480; // 丟太多時兩段交疊 10 ms

var START_TARGET_MS = 100;
var MIN_TARGET_MS = 60;
var MAX_TARGET_MS = 250;
var TARGET_UP_MS = 20; // 每次見底多留一點
var TARGET_DOWN_MS = 5; // 長時間穩定才慢慢收回來
var STABLE_DECREASE_MS = 60000;
var HOLD_MAX_MS = 1000;
var DROP_OVER_MS = 250; // 超過目標這麼多才真的丟一段，之前先用變速追
var START_WAIT_MS = 150; // 只在短音後面沒有下一包時才不等滿目標
var SAFE_ARRIVAL_MS = 55; // 最近收到的封包離播放點至少還有這麼久才敢把目標縮小
var STATS_MS = 250;
var PAUSE_MS = 60; // 主機停過聲音：時間比包數多這麼多

var STEPS = [
  7, 8, 9, 10, 11, 12, 13, 14, 16, 17, 19, 21, 23, 25, 28, 31, 34, 37, 41, 45, 50, 55, 60, 66, 73, 80, 88, 97, 107, 118, 130, 143, 157, 173,
  190, 209, 230, 253, 279, 307, 337, 371, 408, 449, 494, 544, 598, 658, 724, 796, 876, 963, 1060, 1166, 1282, 1411, 1552, 1707, 1878, 2066,
  2272, 2499, 2749, 3024, 3327, 3660, 4026, 4428, 4871, 5358, 5894, 6484, 7132, 7845, 8630, 9493, 10442, 11487, 12635, 13899, 15289, 16818,
  18500, 20350, 22385, 24623, 27086, 29794, 32767,
];
var MOVES = [-1, -1, -1, -1, 2, 4, 6, 8];

function modSlot(n) {
  var r = n % SLOTS;
  return r < 0 ? r + SLOTS : r;
}

function adpcmChannel(body, at, shift, out, base, count) {
  var value = (body[at] | (body[at + 1] << 8)) << 16 >> 16;
  var index = body[at + 2];
  if (index > 88) index = 88;
  var i;
  for (i = 0; i < count; i++) {
    var code = (body[8 + i] >> shift) & 15;
    var step = STEPS[index];
    var delta = (step >> 3) + (code & 4 ? step : 0) + (code & 2 ? step >> 1 : 0) + (code & 1 ? step >> 2 : 0);
    value = code & 8 ? value - delta : value + delta;
    if (value < -32768) value = -32768;
    else if (value > 32767) value = 32767;
    index += MOVES[code & 7];
    if (index < 0) index = 0;
    else if (index > 88) index = 88;
    out[base + i] = value / 32768;
  }
}

class CompatAudioProcessor extends AudioWorkletProcessor {
  constructor() {
    super();
    var self = this;
    this.sr = typeof sampleRate === 'number' && sampleRate > 0 ? sampleRate : SR;
    this.l = new Float32Array(CAP);
    this.r = new Float32Array(CAP);
    this.ids = new Float64Array(SLOTS);
    this.reset();
    this.port.onmessage = function (e) {
      self.receive(e.data);
    };
  }

  reset() {
    var i;
    for (i = 0; i < SLOTS; i++) this.ids[i] = -1;
    this.haveTop = false;
    this.top = 0;
    this.topClock = undefined;
    this.shift = 0;
    this.origin = 0;
    this.readPos = 0;
    this.started = false;
    this.dry = false;
    this.underCount = 0;
    this.gapSamples = 0;
    this.overFrames = 0;
    this.lost = 0; // 補不回來的缺包（一包 10 ms）累計，給 30 秒 log 的 alost

    this.targetMs = START_TARGET_MS;
    this.holdMs = 0; // 畫面比聲音晚多少：聲音至少留這麼多，才會跟畫面對上
    this.trim = 0;
    this.ratePpm = 0;
    this.rateAcc = 0;
    this.rateN = 0;
    this.clock = 0;
    this.firstAt = -1;
    this.lastDataClock = -1;
    this.tick = 0;
    this.envGain = 0;
    this.stableMs = 0;
    this.minLevelMs = 1e9;
    this.minArrival = 1e9;
    this.xfOld = 0;
    this.xfN = 0;
    this.xfLeft = 0;
    this.startWait = Math.round(START_WAIT_MS * this.sr / 1000);
    this.statPeriod = Math.round(STATS_MS * this.sr / 1000);
  }

  receive(d) {
    if (!d) return;
    if (d.reset) {
      this.reset();
      return;
    }
    if (typeof d.hold === 'number') {
      // 變大馬上採用（用變速慢慢補），變小一次最多 5 ms（每秒 20 ms，變速追得上），才不會超過上限而丟掉一段
      this.holdMs = Math.max(0, Math.min(HOLD_MAX_MS, Math.max(d.hold, this.holdMs - 5)));
      return;
    }
    var u = null;
    if (d instanceof Uint8Array) u = d;
    else if (typeof ArrayBuffer !== 'undefined' && d instanceof ArrayBuffer) u = new Uint8Array(d);
    else if (d.buffer && typeof d.byteLength === 'number') u = new Uint8Array(d.buffer, d.byteOffset || 0, d.byteLength);
    if (!u || u.length <= 16) return;
    if (u[0] !== 4) return;
    this.pushPacket(u);
  }

  pushPacket(u) {
    var flags = u[1] || 0;
    var count = flags >> 4;
    var head = 8 + count * 4;
    if (head >= u.length) return;
    var seq = u[2] | (u[3] << 8);
    var clock = flags & 1 ? (u[4] | (u[5] << 8) | (u[6] << 16) | (u[7] << 24)) >>> 0 : undefined;
    var olds = [];
    var at = head;
    var i;
    for (i = 0; i < count; i++) {
      var h = 8 + i * 4;
      if (h + 4 > u.length) return;
      var size = u[h] | (u[h + 1] << 8);
      var back = u[h + 2];
      var ago = u[h + 3];
      if (at + size > u.length) return;
      if (size > 8) {
        olds.push({
          seq: (seq - back) & 0xffff,
          clock: clock === undefined ? undefined : (clock - ago) >>> 0,
          body: u.subarray(at, at + size),
          back: back,
        });
      }
      at += size;
    }
    var body = u.subarray(at);
    if (body.length <= 8) return;
    // 舊的由舊到新補進來，缺口才不會被跳過（DataChannel 不重傳，靠後面幾包帶著的冗餘）
    olds.sort(function (a, b) { return b.back - a.back; });
    for (i = 0; i < olds.length; i++) {
      this.pushFrame(olds[i].seq, olds[i].clock, olds[i].body);
    }
    this.pushFrame(seq, clock, body);
  }

  pushFrame(seq, clock, body) {
    var n = body.length - 8;
    if (n <= 0) return;
    var i;
    var unwrapped;
    if (!this.haveTop) {
      unwrapped = seq;
      this.haveTop = true;
      this.origin = unwrapped;
      this.top = unwrapped;
      this.topClock = clock;
      this.shift = 0;
    } else {
      var diff = ((seq - (this.top & 0xffff)) << 16) >> 16;
      unwrapped = this.top + diff;
      if (unwrapped > this.top) {
        var gap = unwrapped - this.top;
        if (gap > 1) {
          var pause = 0;
          if (clock !== undefined && this.topClock !== undefined) {
            var dt = (clock - this.topClock) >>> 0;
            if (dt > gap * (FRAME / MS) + PAUSE_MS) pause = gap - 1;
          } else if (gap > 30) {
            pause = gap - 1;
          }
          if (pause > 0) this.shift -= pause;
        }
        this.top = unwrapped;
        this.topClock = clock;
      }
    }
    var f = unwrapped + this.shift - this.origin;
    if (f < 0) return;
    var slot = modSlot(f);
    var oldId = this.ids[slot];
    if (oldId === f) return;
    var current = Math.floor(this.readPos / FRAME);
    if (f < current - 1) return;
    if (oldId > f) return;
    var base = slot * FRAME;
    var got = n < FRAME ? n : FRAME;
    adpcmChannel(body, 0, 0, this.l, base, got);
    adpcmChannel(body, 4, 4, this.r, base, got);
    for (i = got; i < FRAME; i++) {
      this.l[base + i] = 0;
      this.r[base + i] = 0;
    }
    this.ids[slot] = f;
    if (this.started && !this.dry) {
      var margin = (f * FRAME - this.readPos) / MS;
      if (margin < this.minArrival) this.minArrival = margin;
    }
    if (this.firstAt < 0) this.firstAt = this.clock;
    this.lastDataClock = this.clock;
  }

  chainEnd(pos) {
    var f = Math.floor(pos / FRAME);
    if (f < 0) f = 0;
    var slot = modSlot(f);
    if (this.ids[slot] !== f) return -1;
    var end = (f + 1) * FRAME;
    var nf = f + 1;
    var guard = 0;
    while (guard++ < SLOTS) {
      var s = modSlot(nf);
      if (this.ids[s] !== nf) break;
      nf++;
      end = nf * FRAME;
    }
    return end;
  }

  /** 序號跳號：目前這一格沒收到、後面已經有了，下一個有效的位置（找不到回 -1） */
  nextValidAfter(pos) {
    var f = Math.floor(pos / FRAME);
    if (f < 0) f = 0;
    if (this.ids[modSlot(f)] === f) return pos;
    var nf = f + 1;
    var guard = 0;
    while (guard++ < SLOTS) {
      if (this.ids[modSlot(nf)] === nf) return nf * FRAME;
      nf++;
    }
    return -1;
  }

  skipMissing() {
    var next = this.nextValidAfter(this.readPos);
    if (next < 0) return false;
    var from = Math.floor(this.readPos / FRAME);
    var to = Math.floor(next / FRAME);
    if (to > from) this.lost += to - from;
    this.readPos = next;
    return true;
  }

  readAt(buf, pos) {
    var i = Math.floor(pos);
    if (i < 0) i = 0;
    var f = Math.floor(i / FRAME);
    if (this.ids[modSlot(f)] !== f) return 0;
    var p = i % CAP;
    if (p < 0) p += CAP;
    var q = p + 1;
    if (q >= CAP) q = 0;
    var a = buf[p];
    var b = buf[q];
    return a + (b - a) * (pos - i);
  }

  /** 平常要留的緩衝；見底後只等 targetMs 就恢復，不等滿這個，免得靜音更久 */
  goalMs() {
    return Math.max(this.targetMs, this.holdMs);
  }

  flushRate() {
    if (this.rateN > 0) {
      this.ratePpm = Math.round(this.rateAcc / this.rateN * 1000000);
      this.rateAcc = 0;
      this.rateN = 0;
    }
  }

  enterUnderrun() {
    if (this.dry) return;
    this.dry = true;
    this.underCount++;
    this.envGain = 0;
    this.xfLeft = 0;
    this.xfN = 0;
    this.stableMs = 0;
    this.minLevelMs = 1e9;
    this.minArrival = 1e9;
    this.targetMs += TARGET_UP_MS;
    if (this.targetMs > MAX_TARGET_MS) this.targetMs = MAX_TARGET_MS;
    this.flushRate();
    var s = this.statsObject();
    s.event = 'underrun';
    this.port.postMessage(s);
  }

  statsObject() {
    var end = this.chainEnd(this.readPos);
    var avail = end >= 0 ? end - this.readPos : 0;
    if (avail < 0) avail = 0;
    return {
      audio: avail / MS,
      target: this.goalMs(),
      underruns: this.underCount,
      gap: this.gapSamples * 1000 / this.sr,
      rate: this.ratePpm,
      over: this.overFrames / MS,
      lost: this.lost,
    };
  }

  postStats() {
    this.flushRate();
    this.port.postMessage(this.statsObject());
  }

  process(_inputs, outputs) {
    var out = outputs[0];
    var outL = out[0];
    var outR = out.length > 1 ? out[1] : out[0];
    var n = outL.length;
    var i;
    var sr = this.sr;
    var targetFrames = this.targetMs * MS;
    var chain;
    var end;

    if (!this.started) {
      chain = this.chainEnd(0);
      var avail0 = chain > 0 ? chain : 0;
      var quiet0 = this.lastDataClock >= 0 ? this.clock - this.lastDataClock : 0;
      if (avail0 >= this.goalMs() * MS || (avail0 > 0 && quiet0 >= this.startWait)) {
        this.started = true;
        this.readPos = 0;
        this.dry = false;
        this.envGain = 0;
        this.stableMs = 0;
        this.minLevelMs = 1e9;
        this.minArrival = 1e9;
      }
    }

    if (!this.started) {
      for (i = 0; i < n; i++) {
        outL[i] = 0;
        outR[i] = 0;
      }
      this.clock += n;
      this.tick += n;
      if (this.tick >= this.statPeriod) {
        this.tick = 0;
        this.postStats();
      }
      return true;
    }

    chain = this.chainEnd(this.readPos);
    if (this.dry) {
      if (chain < 0 && this.skipMissing()) chain = this.chainEnd(this.readPos);
      var availDry = chain >= 0 ? chain - this.readPos : 0;
      if (availDry < 0) availDry = 0;
      var quietDry = this.lastDataClock >= 0 ? this.clock - this.lastDataClock : 0;
      if (availDry > 0 && (availDry >= targetFrames || quietDry >= this.startWait)) {
        this.dry = false;
        this.envGain = 0;
        this.stableMs = 0;
        this.minLevelMs = 1e9;
        this.minArrival = 1e9;
      } else {
        for (i = 0; i < n; i++) {
          outL[i] = 0;
          outR[i] = 0;
        }
        this.gapSamples += n;
        this.clock += n;
        this.tick += n;
        if (this.tick >= this.statPeriod) {
          this.tick = 0;
          this.postStats();
        }
        return true;
      }
    } else if (chain < 0 || chain <= this.readPos) {
      if (chain < 0 && this.skipMissing()) {
        this.envGain = 0;
        chain = this.chainEnd(this.readPos);
      }
      if (chain < 0 || chain <= this.readPos) {
        this.enterUnderrun();
        for (i = 0; i < n; i++) {
          outL[i] = 0;
          outR[i] = 0;
        }
        this.gapSamples += n;
        this.clock += n;
        this.tick += n;
        if (this.tick >= this.statPeriod) {
          this.tick = 0;
          this.postStats();
        }
        return true;
      }
    }

    var levelFrames = chain - this.readPos;
    if (levelFrames < 0) levelFrames = 0;
    var levelMs = levelFrames / MS;
    if (levelFrames > 0) {
      if (levelMs < this.minLevelMs) this.minLevelMs = levelMs;
      this.stableMs += n * 1000 / sr;
      if (this.stableMs >= STABLE_DECREASE_MS) {
        if (this.targetMs > MIN_TARGET_MS && this.minLevelMs >= this.targetMs * 0.5 && this.minArrival >= SAFE_ARRIVAL_MS && this.minArrival >= this.targetMs * 0.75) {
          this.targetMs -= TARGET_DOWN_MS;
          if (this.targetMs < MIN_TARGET_MS) this.targetMs = MIN_TARGET_MS;
        }
        this.stableMs = 0;
        this.minLevelMs = 1e9;
        this.minArrival = 1e9;
      }
    }

    var errMs = levelMs - this.goalMs();
    var most = errMs > 40 ? 0.02 : errMs < -40 ? 0.01 : 0.005;
    var trim = errMs * 0.0005;
    if (trim > most) trim = most;
    if (trim < -most) trim = -most;
    this.trim = trim;
    this.ratePpm = Math.round(trim * 1000000);
    this.rateAcc += trim * n;
    this.rateN += n;
    var step = (SR / sr) * (1 + trim);

    targetFrames = this.goalMs() * MS;
    if (this.xfLeft === 0 && levelFrames > targetFrames + DROP_OVER_MS * MS) {
      var drop = Math.floor(levelFrames - targetFrames - XFADE_FRAMES * step);
      if (drop > 0) {
        this.xfOld = this.readPos;
        this.readPos += drop;
        this.xfN = 0;
        this.xfLeft = XFADE_FRAMES;
        this.overFrames += drop;
      }
    }

    var pos = this.readPos;
    var idx = Math.floor(pos);
    var frac = pos - idx;
    var p = idx % CAP;
    if (p < 0) p += CAP;
    var xfActive = this.xfLeft > 0;
    var xfOld = this.xfOld;
    var xfN = this.xfN;
    var xfTotal = XFADE_FRAMES;
    var gain = this.envGain;
    i = 0;
    while (i < n) {
      if (xfActive) {
        var alpha = xfN / (xfTotal - 1);
        if (alpha < 0) alpha = 0;
        else if (alpha > 1) alpha = 1;
        var lo = this.readAt(this.l, xfOld);
        var ro = this.readAt(this.r, xfOld);
        var ln = this.readAt(this.l, pos);
        var rn = this.readAt(this.r, pos);
        var availX = chain - pos;
        var targetX = availX < FADE_OUT_FRAMES ? (availX > 0 ? availX / FADE_OUT_FRAMES : 0) : 1;
        if (targetX < gain) gain = targetX;
        else {
          gain += 1 / FADE_IN_FRAMES;
          if (gain > targetX) gain = targetX;
        }
        var envX = gain;
        outL[i] = (lo + (ln - lo) * alpha) * envX;
        outR[i] = (ro + (rn - ro) * alpha) * envX;
        xfOld += step;
        pos += step;
        idx = Math.floor(pos);
        frac = pos - idx;
        p = idx % CAP;
        if (p < 0) p += CAP;
        xfN++;
        if (xfN >= xfTotal) {
          xfActive = false;
          this.readPos = pos;
        }
        i++;
        continue;
      }
      var avail = chain - pos;
      if (avail <= 0) {
        var nextBlock = this.nextValidAfter(chain);
        if (nextBlock >= 0) {
          if (nextBlock > chain) this.lost += Math.round((nextBlock - chain) / FRAME);
          this.readPos = nextBlock;
          chain = this.chainEnd(nextBlock);
          if (chain > nextBlock) {
            pos = nextBlock;
            idx = pos;
            frac = 0;
            p = idx % CAP;
            if (p < 0) p += CAP;
            gain = 0;
            continue;
          }
        }
        this.readPos = chain;
        this.enterUnderrun();
        var rest = n - i;
        for (; i < n; i++) {
          outL[i] = 0;
          outR[i] = 0;
        }
        this.gapSamples += rest;
        idx = Math.floor(this.readPos);
        frac = this.readPos - idx;
        p = idx % CAP;
        if (p < 0) p += CAP;
        break;
      }
      var targetEnv = avail < FADE_OUT_FRAMES ? avail / FADE_OUT_FRAMES : 1;
      if (targetEnv < gain) gain = targetEnv;
      else {
        gain += 1 / FADE_IN_FRAMES;
        if (gain > targetEnv) gain = targetEnv;
      }
      var env = gain;
      var q = p + 1;
      if (q >= CAP) q = 0;
      var l0 = this.l[p];
      var r0 = this.r[p];
      var l1 = avail > 1 ? this.l[q] : l0;
      var r1 = avail > 1 ? this.r[q] : r0;
      outL[i] = (l0 + (l1 - l0) * frac) * env;
      outR[i] = (r0 + (r1 - r0) * frac) * env;
      frac += step;
      if (frac >= 1) {
        var adv = frac | 0;
        frac -= adv;
        idx += adv;
        p += adv;
        while (p >= CAP) p -= CAP;
      }
      pos = idx + frac;
      i++;
    }

    if (xfActive) {
      this.xfOld = xfOld;
      this.xfN = xfN;
      this.xfLeft = xfTotal - xfN;
      this.readPos = pos;
    } else {
      this.xfLeft = 0;
      this.xfN = 0;
      this.readPos = idx + frac;
    }
    this.envGain = gain;
    this.clock += n;
    this.tick += n;
    if (this.tick >= this.statPeriod) {
      this.tick = 0;
      this.postStats();
    }
    return true;
  }
}

registerProcessor('compat-audio', CompatAudioProcessor);
