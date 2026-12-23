// 影像：解碼與繪圖（在 worker 裡跑）。
// WSS 走 VideoDecoder、WebRTC 走 MediaStreamTrackProcessor 給的 VideoFrame，最後都進同一個 #show。

import { Blender } from './blend.js';
import { takeMotion } from './motion.js';
import { parseMotion, parseVideo } from './protocol.js';
import { VectorWatch } from './recovery.js';

const MAX_QUEUE = 3;
// TCP 停一下再一次吐出十幾張是常態，硬體幾十毫秒就消化得完；
// 只有「一直消不掉」才算積壓，否則每次小停頓都會變成等一張關鍵幀的大停頓。
const BACKLOG_MS = 150;
const HARD_QUEUE = 30;
const KEY_RETRY_MS = 1000;
const STUCK_MS = 1500;
const STUCK_CHUNKS = 8;
const RTC_FRESH_MS = 700;
const WAKE_KEY_MS = 500;
// 等著上螢幕的畫面。網路與解碼的抖動會讓兩張擠在同一格、下一格沒有：分兩格顯示就順了，不必丟掉一張。
const SPARE = 3; // 最多比目標多留幾張；一次補來十幾張時只留最新的
const CATCH_UP_DRAWS = 20; // 多出來的一直消不掉（約三分之一秒）就丟一張，延遲不可以越積越多
const WINDOW_DRAWS = 300;
const SLACK_DRAWS = 10; // 連續這麼多張都多等了一次螢幕更新以上，才提早一格
const PAUSE_MS = 150; // 畫面沒有時間戳記時：隔這麼久才來的，當作主機這段時間沒有送
const MANY_EMPTY = 12; // 每 300 張有這麼多張晚到，就多留一張（多一格延遲）
const CALM_WINDOWS = 6;
// 補幀：前幾張先量這張顯示卡要多久，太慢就不補。兩張影像之間有 33 ms，做一次；量的時候每一步都等它畫完，比平常慢
const TRIALS = 15;
const RTP_TIME_TRIES = 3; // 連續幾張 WebRTC 的畫面沒有 RTP 時間才算這個瀏覽器不給
const BLEND_MAX_MS = 15; // 30 張補成 60 時；張數更多時照比例收緊

// 解碼器出錯時依序換：硬體 → 瀏覽器自選 → 軟體
const ACCEL = ['prefer-hardware', 'no-preference', 'prefer-software'];

export class VideoPipe {
  /** @param {{requestKey: () => void, onFirst: (via: string) => void, onSize: (w: number, h: number) => void, onCanvasLost: () => void,
   *           onBlendOff: (why: 'gl' | 'slow' | 'data') => void, onNoRtpTime: () => void, onFatal: (codec: string) => void, onEvent: (e: string) => void}} cb */
  constructor(cb) {
    this.cb = cb;
    this.canvas = null;
    this.ctx = null;
    this.ready = []; // {f, m, mid, c, from}：mid＝補出來的中間那張，排在同一張 f 的前面；c＝內容的時間；from＝什麼時候起可以畫
    this.blender = null;
    this.vectors = new VectorWatch();
    this.motions = new Map(); // 時間戳記 → 向量
    this.used = null; // 最近用掉的那一份；WebRTC 時每份會來兩次
    this.pushed = null; // 顯示卡裡最新的那一張
    this.trials = [];
    this.drawPending = false;
    this.depth = 0; // 平常先留幾張再顯示：0 或 1，看這條線路抖不抖
    this.filling = false;
    this.behind = 0;
    this.shownAt = -1e9;
    this.drewAt = -1e9;
    this.drew = NaN; // 上一張的內容是什麼時候的，見 #time()
    this.due = -1e9; // 上一張「該」在什麼時候上螢幕
    this.slack = { n: 0, ms: Infinity }; // 最近幾張在這裡最少等了多久
    this.tickAt = 0; // 上一格的時間；0＝中間停過，不能拿來量螢幕
    this.refresh = 1000 / 60; // 螢幕多久更新一次，量出來的
    this.content = { via: '', t: 0, ms: 0 };
    this.wasMid = false;
    this.window = { draws: 0, empty: 0, calm: 0 };
    this.config = null;
    this.decoder = null;
    this.accel = 0;
    this.accelOk = null;
    this.errors = [];
    this.needKey = true;
    this.keyAskedAt = -1e9;
    this.lastFrameNo = -1;
    this.source = 'ws';
    this.lastRtcAt = -1e9;
    this.sinceOut = 0;
    this.stuckSince = 0;
    this.backlogSince = 0;
    this.warm = false;
    this.generation = 0;
    this.first = false;
    this.reader = null;
    this.processor = null; // 影像軌在這裡開的時候才有，見 openTrack()
    this.rtcTrack = null;
    this.hidden = false;
    this.asleep = false; // 在背景時解碼器被系統收掉，等回到前景再開
    this.lostTold = false;
    this.size = 0;
    this.arrival = new Map();
    this.ack = null;
    // 累計值，由 stats() 換成每秒
    this.count = { drawn: 0, decoded: 0, dropped: 0, received: 0, empty: 0, blended: 0, lost: 0, gap: 0, unsure: 0, still: 0 };
    this.decodeMs = 0;
    this.timer = setInterval(() => this.#watch(), 250);
  }

  /** 換設定重新連線時會再叫一次，畫布是新的 */
  attach(canvas, blend) {
    this.#drop();
    this.blender?.dispose();
    this.blender = this.ctx = this.pushed = null;
    this.lostTold = false;
    this.vectors = new VectorWatch();
    this.motions.clear();
    this.used = null;
    this.trials = [];
    this.size = 0;
    this.canvas = canvas;
    if (blend) {
      this.blender = Blender.on(canvas);
      this.cb.onEvent(this.blender ? 'blend on' : 'blend off no-webgl2');
      // §REVIEW-1223 R4 M5、L1：主機只送一半的張數，補不出來就要改回全部。著色器建不起來時這張畫布也已經不能再用 2D 畫，
      // 留著會整場全黑；頁面會換一張新的重新連線
      if (!this.blender) this.cb.onBlendOff('gl');
      return;
    }
    // desynchronized 省掉一次合成器排隊；alpha 關掉才能走不透明的快速路徑
    this.ctx = canvas.getContext('2d', { alpha: false, desynchronized: true });
  }

  /** 新的連線或新的格式：下一張一定要是關鍵幀 */
  configure(v) {
    const same = this.config && this.config.codec === v.codec && this.config.w === v.w && this.config.h === v.h;
    this.config = v;
    if (v.via === 'rtc') return;
    if (this.source === 'rtc' && performance.now() - this.lastRtcAt > RTC_FRESH_MS) this.source = 'ws';
    if (!same) this.accelOk = null;
    this.#reset();
  }

  /** WebSocket 重新連上：影像編號會重來 */
  relink() {
    this.lastFrameNo = -1;
    this.ack = null;
    this.source = 'ws';
    this.needKey = true;
    this.first = false; // 要再通知一次「有畫面了」，介面才會收起重新連線的提示
  }

  dispose() {
    clearInterval(this.timer);
    this.endTrack();
    this.generation++;
    this.reader?.cancel().catch(() => {});
    this.reader = null;
    this.#closeDecoder();
    this.#drop();
    this.blender?.dispose();
  }

  /**
   * 分頁切到背景或回來。手機在背景時不給用硬體解碼器：那時出的錯不是格式解不動，不可以算進「換一種解碼器」；
   * 重建也只會再錯一次，等回到前景再開。
   */
  setHidden(on) {
    if (on === this.hidden) return;
    this.hidden = on;
    if (on) return;
    this.asleep = false;
    if (this.source === 'ws') {
      if (this.config && this.needKey) this.#wakeKey();
      return;
    }
    // WebRTC 的解碼器是瀏覽器自己的。多半會自己接著解；沒有的話它要一張關鍵幀
    const seen = this.count.decoded;
    setTimeout(() => {
      if (!this.hidden && this.source === 'rtc' && this.count.decoded === seen) this.#wakeKey();
    }, WAKE_KEY_MS);
  }

  #wakeKey() {
    this.keyAskedAt = -1e9;
    this.#askKey(performance.now());
  }

  /** 還沒畫的全部不要 */
  #drop() {
    for (const e of this.ready.splice(0)) if (!e.mid) e.f.close();
  }

  /** WebRTC 時向量走另一條，比畫面早到 */
  motion(buf) {
    const p = this.blender && parseMotion(buf);
    if (!p || !this.config) return;
    const m = takeMotion(p.data, this.config.codec);
    if (m && (this.used === null || ((p.rtp - this.used) | 0) > 0)) this.#keep(p.rtp, m, p.frame);
  }

  #keep(key, m, n) {
    if (this.motions.size > 60) this.motions.clear();
    m.n = n;
    this.motions.set(key, m);
  }

  // ---- WSS ----

  packet(buf) {
    const p = parseVideo(buf);
    if (!p || !this.config) return;
    const now = performance.now();
    this.ack = { frame: p.frame, at: p.sendMs };
    this.count.received++;

    // 切換期間兩條路會同時有影像；WebRTC 還在出畫面就以它為準，免得兩邊的畫面交錯跳動
    if (this.source === 'rtc') {
      if (now - this.lastRtcAt < RTC_FRESH_MS) return;
      this.source = 'ws';
      this.needKey = true;
      this.cb.onEvent('video-source ws');
    }

    if (this.asleep) {
      this.needKey = true;
      return;
    }

    const gap = this.lastFrameNo >= 0 && p.frame !== ((this.lastFrameNo + 1) >>> 0);
    this.lastFrameNo = p.frame;
    if (gap && !p.key) this.needKey = true;

    if (!p.key && this.needKey) {
      this.count.dropped++;
      this.#askKey(now);
      return;
    }

    const dec = this.#ensureDecoder();
    if (!dec) return;
    if (this.blender) {
      const m = takeMotion(p.data, this.config.codec);
      if (m) {
        this.#keep(p.ptsUs, m, p.frame);
        p.data = p.data.subarray(0, m.end);
      }
    }

    const queued = dec.decodeQueueSize;
    if (queued <= MAX_QUEUE) this.backlogSince = 0;
    else if (!this.backlogSince) this.backlogSince = now;
    // 剛建立的硬體解碼器要一兩百毫秒暖機，這段期間的排隊不算積壓
    const stuck = this.warm && queued > MAX_QUEUE && now - this.backlogSince > BACKLOG_MS;
    if ((stuck || queued > HARD_QUEUE) && !p.key) {
      this.count.dropped++;
      this.needKey = true;
      this.backlogSince = 0;
      this.cb.onEvent('video-backlog');
      this.#askKey(now);
      return;
    }

    if (p.key) this.needKey = false;
    // 從「累積到這麼多張還沒吐」起算，不看上次輸出的時間：串流停頓後一次補來十幾張時，
    // 上次輸出必然是很久以前，那樣算會把好好的解碼器當成卡住而重建
    if (++this.sinceOut === STUCK_CHUNKS) this.stuckSince = now;
    if (this.arrival.size > 120) this.arrival.clear();
    this.arrival.set(p.ptsUs, now);
    try {
      dec.decode(new EncodedVideoChunk({ type: p.key ? 'key' : 'delta', timestamp: p.ptsUs, data: p.data }));
    } catch (e) {
      this.#failed(dec, e);
    }
  }

  #ensureDecoder() {
    if (this.decoder && this.decoder.state === 'configured') return this.decoder;
    this.#closeDecoder();
    const d = new VideoDecoder({
      output: (f) => {
        if (d !== this.decoder) {
          f.close();
          return;
        }
        const now = performance.now();
        const t = this.arrival.get(f.timestamp);
        if (t !== undefined) {
          this.arrival.delete(f.timestamp);
          this.decodeMs += ((now - t) - this.decodeMs) * 0.1;
        }
        this.warm = true;
        this.accelOk = this.accel;
        this.count.decoded++;
        this.sinceOut = 0;
        this.#show(f, 'ws');
      },
      error: (e) => this.#failed(d, e),
    });
    this.decoder = d;
    this.warm = false;
    this.sinceOut = 0;
    try {
      d.configure({
        codec: this.config.codec,
        codedWidth: this.config.w || undefined,
        codedHeight: this.config.h || undefined,
        optimizeForLatency: true,
        hardwareAcceleration: ACCEL[this.accel],
      });
    } catch (e) {
      this.#failed(d, e);
      return null;
    }
    return d;
  }

  #failed(d, e) {
    if (d !== this.decoder) return;
    const now = performance.now();
    this.#closeDecoder();
    this.needKey = true;
    if (this.hidden) {
      this.asleep = true;
      this.cb.onEvent(`video-decoder-error ${e && e.name} accel=${this.accel} hidden`);
      return;
    }
    this.errors = this.errors.filter((t) => now - t < 10000);
    this.errors.push(now);
    const unsupported = e && e.name === 'NotSupportedError';
    this.cb.onEvent(`video-decoder-error ${e && e.name} accel=${this.accel} count=${this.errors.length}`);
    // 從沒解出過畫面就馬上換下一種；解出過的，多半是資料壞掉，換了也沒用，要連續出錯才換
    if (unsupported || this.accelOk !== this.accel || this.errors.length >= 4) {
      this.errors = [];
      if (this.accel < ACCEL.length - 1) {
        this.accel++;
      } else {
        this.accel = 0;
        this.accelOk = null;
        this.first = false; // 之後又解得出來的話要再通知一次，介面才會收起提示
        this.cb.onFatal(this.config.codec);
      }
    }
    this.#askKey(now);
  }

  #closeDecoder() {
    const d = this.decoder;
    this.decoder = null;
    this.arrival.clear();
    this.backlogSince = 0;
    if (d && d.state !== 'closed') {
      try {
        d.close();
      } catch {
        // 出錯的解碼器有可能自己先關掉
      }
    }
  }

  #reset() {
    this.#closeDecoder();
    this.needKey = true;
    this.lastFrameNo = -1;
    this.sinceOut = 0;
  }

  #askKey(now) {
    if (now - this.keyAskedAt < KEY_RETRY_MS) return;
    this.keyAskedAt = now;
    this.cb.requestKey();
  }

  #watch() {
    if (this.source !== 'ws' || !this.decoder) return;
    const now = performance.now();
    // 有些硬體解碼器壞掉時不報錯、只是不再吐畫面
    if (this.sinceOut >= STUCK_CHUNKS && now - this.stuckSince > STUCK_MS) {
      this.#failed(this.decoder, { name: 'Stalled' });
    }
  }

  // ---- WebRTC ----

  /**
   * 整條影像軌交到這裡來開（Safari 只有 worker 有 MediaStreamTrackProcessor）。之後跟主執行緒給 readable 的走同一條路，
   * 所以真的讀到第一張之前，畫面一直是 WebSocket 那條的。傳回失敗的原因，成功是 null
   */
  openTrack(track) {
    this.endTrack();
    try {
      // 處理器要自己留著，不然被回收之後就不再有畫面
      this.processor = new MediaStreamTrackProcessor({ track, maxBufferSize: 1 });
      this.rtcTrack = track;
      this.readable(this.processor.readable);
      return null;
    } catch (e) {
      this.processor = this.rtcTrack = null;
      track?.stop();
      return (e && e.name) || 'unknown';
    }
  }

  endTrack() {
    if (!this.rtcTrack) return;
    this.generation++;
    this.reader?.cancel().catch(() => {});
    this.reader = null;
    this.rtcTrack.stop();
    this.rtcTrack = this.processor = null;
    this.lastRtcAt = -1e9; // WebSocket 的下一張就能接手
  }

  async readable(stream) {
    const gen = ++this.generation;
    this.reader?.cancel().catch(() => {});
    const reader = (this.reader = stream.getReader());
    let untimed = 0;
    try {
      for (;;) {
        const { value, done } = await reader.read();
        if (done) break;
        if (gen !== this.generation) {
          value.close();
          break;
        }
        // §REVIEW-1223 R4 M5：Chrome 146 以前畫面不帶 RTP 時間，向量全部對不回去。還沒切過來就知道，畫面不會中斷
        if (this.blender && untimed < RTP_TIME_TRIES && this.source !== 'rtc' && value.metadata?.().rtpTimestamp === undefined) {
          value.close();
          if (++untimed < RTP_TIME_TRIES) continue;
          this.cb.onNoRtpTime();
          reader.cancel().catch(() => {});
          break;
        }
        if (this.source !== 'rtc') {
          this.source = 'rtc';
          this.#closeDecoder();
          this.needKey = true;
          this.cb.onEvent('video-source rtc');
        }
        this.lastRtcAt = performance.now();
        this.count.decoded++;
        this.#show(value, 'rtc');
      }
    } catch {
      // 連線關掉時讀取會被拒絕；WSS 那條會接手
    }
    if (gen === this.generation) this.lastRtcAt = -1e9;
  }

  // ---- 繪圖 ----

  /**
   * 這張的內容是什麼時候的（毫秒，只拿來相減）。主機畫面不動時本來就隔比較久才送一張，看時間戳記才分得出是不是晚到。
   * 換了一條路、重新開始計時的，當作照平常的間隔；沒有時間可看的（Safari 的 WebRTC）也是，除非隔很久。
   * @param {number | undefined} t WebRTC 是 90 kHz 的 RTP 時間，WebSocket 是微秒，都只有 32 位元、會繞回，所以用整數相減
   * @param {number} waited 離上一張到達多久
   */
  #time(via, t, waited) {
    const p = this.content;
    let d = 0;
    if (t === undefined) d = waited > PAUSE_MS ? waited : 0;
    else if (via === p.via) d = ((t - p.t) | 0) / (via === 'rtc' ? 90 : 1000);
    this.content = { via, t, ms: p.ms + (d > 0 ? d : this.full) };
    return this.content.ms;
  }

  #show(frame, via) {
    const now = performance.now();
    const key = via === 'rtc' ? frame.metadata?.().rtpTimestamp : frame.timestamp;
    const c = this.#time(via, key, now - this.shownAt);
    this.shownAt = now;
    let from = now;
    let m = null;
    if (this.blender) {
      m = this.motions.get(key) || null;
      this.motions.delete(key);
      if (via === 'rtc') this.used = key;
      frame.tick = via === 'rtc' ? key / 90000 : key / 1e6;
      // 沒補的原因分開記：向量沒到、主機沒把握、畫面沒動
      if (!m) this.count.lost++;
      else if (m.reset || m.unsure || m.off) this.count.unsure++;
      else if (!m.field) this.count.still++;
      else {
        this.ready.push({ f: frame, m, mid: true, c: c - this.full / 2, from });
        from += this.full / 2;
      }
      if (this.vectors.feed(m)) {
        this.cb.onEvent('blend off no-vectors');
        this.cb.onBlendOff('data');
      }
    }
    this.ready.push({ f: frame, m, mid: false, c, from });
    while (this.ready.length > this.depth + (this.blender ? SPARE * 2 : SPARE)) this.#skip();
    if (!this.first) {
      this.first = true;
      this.cb.onFirst(via);
    }
    this.#schedule();
  }

  #skip() {
    const e = this.ready.shift();
    if (e.mid) return;
    e.f.close();
    this.count.dropped++;
  }

  #schedule() {
    if (this.drawPending) return;
    this.drawPending = true;
    // 對齊螢幕更新才畫：照到達時間畫會讓間隔在一格與兩格之間跳，看起來就是頓
    if (self.requestAnimationFrame) self.requestAnimationFrame((t) => this.#tick(t));
    else setTimeout(() => this.#tick(), 0);
  }

  /** 影像每張隔多久 */
  get full() {
    return 1000 / (this.config?.fps || 60);
  }

  /**
   * 每次螢幕更新。
   * §REVIEW-1224 P10-1：下一張從「該畫的時間」往下排，不從實際畫的時間。螢幕不是影像的整數倍時（90、165 Hz），差的那一點
   * 才不會每張都累積，變成少畫、一直丟張。P10-5：前後兩張都是真的畫面（沒有中間那張）就隔一整張的時間，不會擠在一起。
   */
  #tick(at = performance.now()) {
    this.drawPending = false;
    // 時間戳記和 performance.now() 起點不同的瀏覽器，或卡了很久才輪到：照現在的時間算
    if (!(Math.abs(performance.now() - at) < 100)) at = performance.now();
    // 連著兩格的間隔取平均；漏掉一格或晚叫一次不可以讓它跳走
    if (this.tickAt) this.refresh += (Math.min(Math.max(at - this.tickAt, 0.7 * this.refresh), 1.4 * this.refresh) - this.refresh) * 0.05;
    this.tickAt = at;
    const { full, refresh } = this;
    const short = this.blender ? full / 2 : full;
    // §REVIEW-1224 P10 漏掉的 2：螢幕比影像慢，佇列會一直是滿的，等於多等三張。反正畫不完，只留最新的
    const newest = refresh > 1.1 * full ? 1 : 2; // 補幀時一張影像是兩格：慢不到一整張就還補得出來
    while (refresh > 1.1 * short && this.ready.length > this.depth + newest) this.#skip();
    const next = this.ready[0];
    // 一直落後時照補幀的間隔趕上來
    const whole = next && !next.mid && !this.wasMid && this.behind < CATCH_UP_DRAWS;
    const gap = whole ? full : short;
    // 螢幕更新得比影像快：還沒到下一張的時間就先不動。有多出來的在等時可以早一點，把晚到造成的延遲收回來
    if (at < this.due + gap - Math.min(0.5 * refresh, 0.5 * gap) && !(this.behind && at >= this.drewAt + 0.75 * gap)) {
      this.#schedule();
      return;
    }
    // 要多留一張時，等到有下一張，或等滿一張的時間：主機畫面不動時下一張可能很久以後才來
    if (this.filling && next && (this.ready.length > this.depth || at - next.from >= full - 0.5 * refresh)) this.filling = false;
    if (this.filling || !next) {
      this.filling = this.depth > 0;
      this.behind = 0;
      // §REVIEW-1224 P10-2：過了該來的時間還沒有下一張，就停下來等 #show 叫醒，畫面不動時不必每格都跑
      if (next || at - this.drewAt < 1.5 * full) this.#schedule();
      else this.tickAt = 0;
      return;
    }
    // 上一次螢幕更新時就該有、卻還沒到，才是晚到。主機本來就隔比較久才有這一張的不算，多留一張也沒有用
    const late = Math.min(at - refresh, next.from) - this.drewAt > Math.max(gap, next.c - this.drew) + 0.5 * gap;
    if (late) this.count.empty++;
    this.drewAt = at;
    this.drew = next.c;
    // 晚到造成的延遲（扣掉故意多留的那一張）要還回去。看最近幾張裡等最少的那張，而且一次收一格：每張收一點的話，
    // 螢幕剛好是影像的整數倍時會一直來回跳一格
    const s = this.slack;
    s.ms = Math.min(s.ms, at - next.from - this.depth * full);
    let back = 0;
    if (++s.n >= SLACK_DRAWS) {
      back = s.ms > refresh ? refresh : 0;
      s.n = 0;
      s.ms = Infinity;
    }
    this.due = at - this.due < gap + 0.6 * refresh ? this.due + gap - back : at;
    this.wasMid = next.mid;
    this.#draw();
    this.behind = this.ready.length > this.depth ? this.behind + 1 : 0;
    // 補幀時丟補出來的那張就好：丟真的那張，下一張也會補不出來
    if (this.behind >= CATCH_UP_DRAWS && (!this.blender || this.ready[0]?.mid)) {
      this.behind = 0;
      if (this.blender) this.wasMid = true; // 丟掉的那張已經佔掉中間那一格
      this.#skip();
    }
    this.#adapt(late);
    this.#schedule();
  }

  #adapt(empty) {
    const w = this.window;
    if (empty) w.empty++;
    if (++w.draws < WINDOW_DRAWS) return;
    // 來源本身就比較慢時（影片 24 張），多留一張也沒有用
    const many = w.empty >= MANY_EMPTY && w.empty < WINDOW_DRAWS / 4;
    if (many) {
      this.depth = 1;
      w.calm = 0;
    } else if (this.depth && ++w.calm >= CALM_WINDOWS) {
      this.depth = 0;
      w.calm = 0;
    }
    w.draws = w.empty = 0;
  }

  #draw() {
    const e = this.ready.shift();
    if (!e) return;
    if (this.blender) {
      this.#blend(e);
      return;
    }
    const { f } = e;
    if (this.ctx) {
      const w = f.displayWidth;
      const h = f.displayHeight;
      if (this.canvas.width !== w || this.canvas.height !== h) {
        // 縮放交給 CSS（object-fit），畫布維持影像原尺寸，這裡就不必知道版面
        this.canvas.width = w;
        this.canvas.height = h;
      }
      if (this.size !== w * 65536 + h) {
        this.size = w * 65536 + h;
        this.cb.onSize(w, h);
      }
      this.ctx.drawImage(f, 0, 0);
      this.count.drawn++;
    }
    f.close();
  }

  #blend({ f, m, mid }) {
    const b = this.blender;
    if (b.lost) {
      // 手機把頁面放到背景時可能收走 WebGL，之後怎麼畫都是黑的：要換一張新的畫布
      if (!mid) f.close();
      if (!this.lostTold) {
        this.lostTold = true;
        this.cb.onCanvasLost();
      }
      return;
    }
    const began = performance.now();
    let took = 0;
    if (this.pushed?.f !== f) {
      b.push(f);
      if (mid && this.trials) {
        b.finish();
        took = performance.now() - began;
      }
      // 向量說的是「上一張編碼的畫面」：中間掉過一張就對不上
      // 上一張的向量沒收到就不知道它的編號，改看時間差是不是只隔一張
      const p = this.pushed;
      const gap = p ? f.tick - p.tick : 0;
      const near = gap > 0 && gap * this.config.fps < 1.5;
      this.pushed = { f, n: m?.n, tick: f.tick, next: !!p && !!m && (p.n === undefined ? near : p.n + 1 === m.n) };
      if (this.size !== b.w * 65536 + b.h) {
        this.size = b.w * 65536 + b.h;
        this.cb.onSize(b.w, b.h);
      }
    }
    if (mid) {
      if (!this.pushed.next || !b.between(m)) {
        this.count.gap++;
        return;
      }
      this.count.drawn++;
      this.count.blended++;
      if (this.trials) this.#judge(b, began, took);
      return;
    }
    b.current();
    this.count.drawn++;
    f.close();
  }

  /** 前幾次等顯示卡真的畫完，看趕不趕得上 */
  #judge(b, began, upload) {
    b.finish();
    this.trials.push([performance.now() - began, upload]);
    if (this.trials.length < TRIALS) return;
    const [ms, up] = this.trials.sort((x, y) => x[0] - y[0])[TRIALS >> 1];
    this.trials = null;
    const slow = ms > Math.min(BLEND_MAX_MS, 600 / this.config.fps);
    if (slow) b.between = () => false;
    this.cb.onEvent(`blend ${slow ? 'off too-slow' : 'ok'} ${ms.toFixed(1)} ms upload ${up.toFixed(1)} ms ${b.w}x${b.h}`);
    if (slow) this.cb.onBlendOff('slow'); // §REVIEW-1223 R4 M5：不說的話整場停在一半的張數
  }
}
