// 影像：解碼與繪圖（在 worker 裡跑）。
// WSS 走 VideoDecoder、WebRTC 走 MediaStreamTrackProcessor 給的 VideoFrame，最後都進同一個 #show。

import { Blender } from './blend.js';
import { takeMotion } from './motion.js';
import { Playout, TRACK_BUFFER } from './playout.js';
import { parseMotion, parseVideo } from './protocol.js';
import { VectorWatch } from './recovery.js';

const MAX_QUEUE = 3;
// TCP 停一下再一次吐出十幾張是常態，硬體幾十毫秒就消化得完；
// 只有「一直消不掉」才算積壓，否則每次小停頓都會變成等一張關鍵幀的大停頓。
const BACKLOG_MS = 150;
// 解得跟得上、只是淺淺排著幾張：多半會自己消化。丟掉要等一張關鍵幀，每幾秒一次的話畫面就一直在糊與清楚之間跳
const SHALLOW_QUEUE = 10;
const SHALLOW_MS = 1500;
const HARD_QUEUE = 30;
const KEY_RETRY_MS = 1000;
const STUCK_MS = 1500;
const STUCK_CHUNKS = 8;
const RTC_FRESH_MS = 700;
const WAKE_KEY_MS = 500;
// 等著上螢幕的畫面。網路與解碼的抖動會讓兩張擠在同一格、下一格沒有：分兩格顯示就順了，不必丟掉一張。
// 平常要多等多久看這條線路最近晚到多少（playout.js）。上限 100 毫秒：行動網路常見的停頓（50～80 毫秒）都補得起來，
// 再長的話操作會明顯跟不上手，那種停頓寧可讓它頓一下。
const LIMIT_MS = 100;
const SPARE = 3; // 線路平穩時最多留幾張；一次補來十幾張時只留最新的
const CATCH_UP_DRAWS = 20; // 多出來的一直消不掉（約三分之一秒）就丟一張，延遲不可以越積越多
const SLACK_DRAWS = 10; // 連續這麼多張都比該顯示的時間晚了一次螢幕更新以上，才提早一格
const PAUSE_MS = 150; // 隔這麼久才來的，當作主機這段時間沒有送
// 硬體解碼器的畫面是固定幾張輪流用，被拿著不還就會整個停住（實測 H.264 拿 10 張、HEVC 拿 12 張就停，
// WebRTC 也一樣）。每個平台不一樣，所以只留 4 張，再多的先複製一份、馬上還回去。
const RAW = 4;
const COPY_BYTES = 64 << 20; // 複製出來的最多佔這麼多記憶體：1080p 是 7 張
// 補幀：前幾張先量這張顯示卡要多久，太慢就不補。兩張影像之間有 33 ms，做一次；量的時候每一步都等它畫完，比平常慢。
// 第一次不計入：著色器編譯與第一次的紋理配置都算在那一次裡，會把好的裝置判成太慢（見 blendVerdict）
const TRIALS = 15;
const EARLY_TRIALS = 5; // 計入的前 5 次中位數就超標：弱 GPU 不必等滿 15 次才停用
const PACED_MS = 60; // 頁面的節拍停這麼久就改用 worker 自己的
const RTP_TIME_TRIES = 3; // 連續幾張 WebRTC 的畫面沒有 RTP 時間才算這個瀏覽器不給
const BLEND_MAX_MS = 15; // 30 與 60 張來源都是這個；再多時最多佔一張影像的九成。只擋明顯跟不上的，邊緣的由 QualityWatch 看整場
const MAX_PENDING = 6; // 上傳慢的裝置：最多這麼多筆還沒畫完，再多就等
const PENDING_MS = 250; // 等這麼久還是沒消化（或瀏覽器不回報）就照畫
const LEAD_MIN_MS = 4; // 上傳要這麼久才先傳、晚一點排；硬體解碼的畫面約 1 ms，照舊到了就畫

// 解碼器出錯時依序換：硬體 → 瀏覽器自選 → 軟體
const ACCEL = ['prefer-hardware', 'no-preference', 'prefer-software'];

/**
 * 影像的 RTCRtpScriptTransform：每一張編碼好的畫面先原封不動往下送，再從尾端取出向量。
 * Chrome 把畫面寫進 writable 之後會把 frame.data 轉走（detach），所以 prepare 在寫入前只留一份位元流，
 * 真正的向量解析放在 onFrame，在影像已經 enqueue 之後才做。解析或回呼出錯只略過那一張的向量，畫面照送。
 * @param {{readable: ReadableStream, writable: WritableStream}} transformer
 * @param {((frame: object) => unknown) | null} prepare
 * @param {(frame: object, ready: unknown) => void} onFrame
 * @param {(e: unknown) => void} onError
 */
export async function passVideoWithMotion(transformer, prepare, onFrame, onError) {
  let reader;
  let writer;
  try {
    reader = transformer.readable.getReader();
    writer = transformer.writable.getWriter();
  } catch {
    return; // 連線已經收掉
  }
  const fail = (e) => {
    try {
      onError?.(e);
    } catch {
      // 已經在關
    }
  };
  try {
    for (;;) {
      const { value, done } = await reader.read();
      if (done) break;
      let prepared = null;
      if (prepare) {
        try {
          prepared = prepare(value);
        } catch (e) {
          fail(e);
        }
      }
      let writing;
      try {
        writing = writer.write(value);
      } catch {
        break;
      }
      try {
        onFrame(value, prepared);
      } catch (e) {
        fail(e);
      }
      try {
        await writing;
      } catch {
        break;
      }
    }
  } catch {
    // 連線關掉了
  } finally {
    try {
      await writer.close?.();
    } catch {
      // 已經結束
    }
    try {
      await reader.cancel?.();
    } catch {
      // 已經結束
    }
  }
}

/** RTCRtpScriptTransform 收到的編碼畫面帶的 RTP 時間（90 kHz） */
export function encodedRtpTime(frame) {
  let meta = null;
  try {
    meta = frame?.getMetadata?.();
  } catch {
    // 瀏覽器不給就看 timestamp
  }
  const t = meta?.rtpTimestamp ?? meta?.timestamp ?? frame?.timestamp;
  return Number.isFinite(t) ? t >>> 0 : undefined;
}

/**
 * 補幀的量測結果：第一次不計入（著色器編譯與第一次配置算在裡面），計入的樣本到 EARLY_TRIALS 就看中位數太慢就提早判，
 * 否則等 TRIALS 次。不夠回 null
 * @param {Array<[number, number]>} trials [整張畫完毫秒, 上傳毫秒]
 * @param {number} fps 主機送出的張數（補幀時是顯示張數的一半）
 * @returns {{slow: boolean, ms: number, upload: number} | null}
 */
export function blendVerdict(trials, fps) {
  const limit = Math.min(BLEND_MAX_MS, 900 / fps);
  const samples = trials.slice(1);
  const median = (list) => {
    const pair = list.slice().sort((a, b) => a[0] - b[0])[list.length >> 1];
    return { ms: pair[0], upload: pair[1] };
  };
  if (samples.length === EARLY_TRIALS) {
    const m = median(samples);
    if (m.ms > 1.25 * limit) return { slow: true, ...m }; // 剛連上時大家都忙，差一點的等量完再說
  }
  if (samples.length < TRIALS) return null;
  const m = median(samples);
  return { slow: m.ms > limit, ...m };
}

/**
 * 積壓時解碼器是不是太慢。積壓夠久（BACKLOG_MS）就看這段期間實際解出幾張；
 * 一次到一大批、當下還沒有時間可量時，看上一批實際輸出的間隔，沒有量過就當不慢。
 * @param {number} elapsedMs 從開始積壓到現在
 * @param {number} decoded 這段期間解出幾張
 * @param {number} gapMs 最近解出畫面的間隔中位數（毫秒），0＝還沒量到
 * @param {number} fps 主機送的張數
 */
export function slowBacklog(elapsedMs, decoded, gapMs, fps) {
  if (!(fps > 0)) return false;
  if (elapsedMs >= BACKLOG_MS) return decoded * 1000 < 0.8 * fps * elapsedMs;
  return gapMs > 0 && gapMs > 1250 / fps;
}

export class VideoPipe {
  /** @param {{requestKey: () => void, onFirst: (via: string) => void, onSize: (w: number, h: number) => void, onCanvasLost: () => void,
   *           onBlendOff: (why: 'gl' | 'slow' | 'data') => void, onNoRtpTime: () => void, onFatal: (codec: string) => void, onEvent: (e: string) => void,
   *           onEncoded?: (f: object, buf: Uint8Array, config: object | null) => void}} cb */
  constructor(cb) {
    this.cb = cb;
    this.canvas = null;
    this.ctx = null;
    this.ready = []; // {f, m, key, mid, c, from, p}：mid＝補出來的中間那張，排在同一張 f 的前面；c＝內容的時間；from＝什麼時候起可以畫；p 見 #entries()
    this.blender = null;
    this.vectors = new VectorWatch();
    this.motions = new Map(); // 時間戳記 → 向量
    this.used = null; // 最近用掉的那一份；WebRTC 時每份會來兩次
    this.pushed = null; // 顯示卡裡最新的那一張
    this.trials = [];
    this.lead = 0; // 上傳慢的裝置：畫面到了之後先傳這麼久（毫秒）才排
    this.jamAt = 0; // 從什麼時候開始等前面的畫完
    this.passed = null; // 這一場已經確認補得動的負載與上傳時間：重新連線的那一秒大家都忙，再量一次會誤判
    this.drawPending = false;
    this.play = new Playout(); // 平常要多等多久
    this.spare = []; // 複製用的畫布，輪流用
    this.fps = 60; // 主機現在送的張數，中途會變
    this.behind = 0;
    this.shownAt = -1e9;
    this.drewAt = -1e9;
    this.drew = NaN; // 上一張的內容是什麼時候的，見 #time()
    this.due = -1e9; // 上一張「該」在什麼時候上螢幕
    this.lag = 0; // 下一張預計在內容的時間之後多久上螢幕
    this.slack = { n: 0, ms: Infinity }; // 最近幾張最少晚了多久
    this.tickAt = 0; // 上一格的時間；0＝中間停過，不能拿來量螢幕
    this.refresh = 1000 / 60; // 螢幕多久更新一次，量出來的
    this.content = { via: '', t: 0, ms: 0 };
    this.wasMid = false;
    this.config = null;
    this.decoder = null;
    this.accel = 0;
    this.accelOk = null;
    this.errors = [];
    this.needKey = true;
    this.keyAskedAt = -1e9;
    this.lastFrameNo = -1;
    this.source = 'ws';
    this.motionVia = 'ws'; // 向量現在走哪條：ws、rtp（影像 transform）或 dc（DataChannel）
    this.lastRtcAt = -1e9;
    this.sinceOut = 0;
    this.stuckSince = 0;
    this.backlogSince = 0;
    this.backlogFrom = 0; // 開始積著時已經解出幾張
    this.slowDecode = false; // 現在等關鍵幀是因為解不完
    this.decodeAt = -1e9; // 上一張解出來的時間
    this.gaps = []; // 最近幾次解出畫面的間隔（毫秒），看上一批實際解得多快
    this.warm = false;
    this.generation = 0;
    this.first = false;
    this.reader = null;
    this.processor = null; // 影像軌在這裡開的時候才有，見 openTrack()
    this.rtcTrack = null;
    this.hidden = false;
    this.asleep = false; // 在背景時解碼器被系統收掉，等回到前景再開
    this.wakeTimer = 0;
    this.lostTold = false;
    this.size = 0;
    this.arrival = new Map();
    this.ack = null;
    this.pkt = { key: false, frame: 0, ptsUs: 0, sendMs: 0, data: null };
    this.chunkInit = { type: 'delta', timestamp: 0, data: null };
    this.rafPending = false; // 已經向瀏覽器要了下一次螢幕更新
    this.pacedAt = -1e9; // 上一次由頁面送來的節拍（見 pace()）
    this.tapEncoded = false; // 只走 WebSocket 直接播：編碼影格從 packet() 接出去給頁面的 MediaSource，不在這裡解碼
    this.onTick = (t) => {
      this.rafPending = false;
      if (!this.drawPending) return;
      if (performance.now() - this.pacedAt < PACED_MS) this.#nextFrame();
      else this.#tick(t);
    };
    // 累計值，由 stats() 換成每秒
    this.count = { drawn: 0, decoded: 0, read: 0, dropped: 0, received: 0, behind: 0, undecoded: 0, stalls: 0, empty: 0, blended: 0, lost: 0, gap: 0, unsure: 0, still: 0, jam: 0 };
    // 這個執行緒每張花多久、每秒轉幾圈：解得出來卻顯示不完時，分得出是畫得慢還是沒輪到
    this.work = { ms: 0, longest: 0, turns: 0 };
    this.ticks = 0; // 這一秒畫面迴圈轉了幾圈（每秒統計用，跟 30 秒的 work.turns 分開算）
    this.draw = { ms: 0, max: 0, count: 0 }; // 這一秒每次畫圖花的時間，給自動改用直接播判斷
    this.decodeMs = 0;
    this.timer = setInterval(() => this.#watch(), 250);
  }

  /** 換設定重新連線時會再叫一次，畫布是新的 */
  attach(canvas, blend) {
    this.tapEncoded = false; // 直接播失敗退回畫布：影格要回來這裡解碼，不然會一直黑畫面
    this.#drop();
    this.ticks = 0;
    this.blender?.dispose();
    this.blender = this.ctx = this.pushed = null;
    this.lostTold = false;
    this.vectors = new VectorWatch();
    this.motions.clear();
    this.motionVia = 'ws';
    this.used = null;
    this.trials = [];
    this.lead = 0; // 上傳慢的裝置：畫面到了之後先傳這麼久（毫秒）才排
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
    this.setFps(v.fps);
    if (v.via === 'rtc') return;
    if (this.source === 'rtc' && performance.now() - this.lastRtcAt > RTC_FRESH_MS) this.source = 'ws';
    if (!same) this.accelOk = null;
    this.#reset();
  }

  /** 主機中途改了張數 */
  setFps(fps) {
    this.fps = fps > 0 ? fps : 60;
  }

  /** WebSocket 重新連上：影像編號會重來 */
  relink() {
    this.play.reset();
    this.lastFrameNo = -1;
    this.ack = null;
    this.source = 'ws';
    this.motionVia = 'ws';
    this.needKey = true;
    this.first = false; // 要再通知一次「有畫面了」，介面才會收起重新連線的提示
  }

  dispose() {
    clearInterval(this.timer);
    clearTimeout(this.wakeTimer);
    this.wakeTimer = 0;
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
    this.play.reset();
    if (on) return;
    this.asleep = false;
    if (this.source === 'ws') {
      if (this.config && this.needKey) this.#wakeKey();
      return;
    }
    // WebRTC 的解碼器是瀏覽器自己的。多半會自己接著解；沒有的話它要一張關鍵幀
    const seen = this.count.decoded;
    clearTimeout(this.wakeTimer);
    this.wakeTimer = setTimeout(() => {
      this.wakeTimer = 0;
      if (!this.hidden && this.source === 'rtc' && this.count.decoded === seen) this.#wakeKey();
    }, WAKE_KEY_MS);
  }

  #wakeKey() {
    this.keyAskedAt = -1e9;
    this.#askKey(performance.now());
  }

  /** 還沒畫的全部不要 */
  #drop() {
    for (const e of this.ready.splice(0)) if (!e.mid) {
      this.blender?.release?.(e.f);
      e.f.close();
    }
    this.#free();
    this.play.reset();
  }

  /** WebRTC 時向量走另一條，比畫面早到 */
  motion(buf) {
    const p = this.blender && parseMotion(buf);
    if (!p || !this.config) return;
    const m = takeMotion(p.data, this.config.codec);
    if (!m) return;
    this.motionVia = 'dc';
    this.#apply(p.rtp, m, p.frame);
  }

  /** 影像的 RTCRtpScriptTransform 讀到的向量：data 是整張編碼畫面，畫面本身已經先原樣送過去了 */
  rtpMotion(data, rtp) {
    if (!this.blender || !this.config || !Number.isFinite(rtp)) return false;
    const m = takeMotion(data, this.config.codec);
    if (!m) return false;
    this.motionVia = 'rtp';
    this.#apply(rtp >>> 0, m, undefined);
    return true;
  }

  /** 向量可能比畫面早到，也可能晚到；用 RTP 時間對回那一張。n 沒有時由前後 RTP 時間差判斷是否相鄰 */
  #apply(key, m, n) {
    // 線路一抖向量就可能比畫面晚到，那一張還在等著顯示的話照樣補得出來
    const i = this.ready.findIndex((e) => !e.mid && !e.m && e.key === key);
    if (i >= 0) {
      const e = this.ready[i];
      if (n !== undefined) m.n = n;
      else delete m.n;
      this.vectors.feed(m);
      const add = [];
      this.#entries(e.f, m, e.key, e.c, e.from, e.p !== undefined, add);
      this.ready.splice(i, 1, ...add);
    } else if (this.used === null || ((key - this.used) | 0) > 0) this.#keep(key, m, n);
  }

  #keep(key, m, n) {
    if (this.motions.size > 60) this.motions.clear();
    if (n !== undefined) m.n = n;
    else delete m.n;
    this.motions.set(key, m);
  }

  // ---- WSS ----

  packet(buf) {
    const p = parseVideo(buf, this.pkt);
    if (!p || !this.config) return;
    const now = performance.now();
    if (!this.ack) this.ack = { frame: 0, at: 0 };
    this.ack.frame = p.frame;
    this.ack.at = p.sendMs;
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
    if (gap && !p.key) {
      this.needKey = true;
      this.slowDecode = false; // 又掉了包：接下來等關鍵幀是線路的關係
    }

    if (!p.key && this.needKey) {
      this.count.dropped++;
      if (this.slowDecode) this.#undecoded(); // 因為解不完才在等關鍵幀，這些也是來不及解的
      this.#askKey(now);
      return;
    }

    // MediaSource 直接播（只有 WebSocket 時才開）：worker 與直接實例都從這裡拿同一張編碼影格，
    // 不經過 VideoDecoder。data 是 buf 的 subarray，下一包進來就換掉了，呼叫端要馬上用（轉傳整包）；
    // 補幀開著時不會開（session.js 決定），所以不用在這裡切掉尾端的向量。
    if (this.tapEncoded) {
      if (p.key) this.needKey = this.slowDecode = false;
      this.cb.onEncoded?.({ key: p.key, frame: p.frame, ptsUs: p.ptsUs, sendMs: p.sendMs, data: p.data }, buf instanceof Uint8Array ? buf : new Uint8Array(buf), this.config && { ...this.config });
      return;
    }

    const dec = this.#ensureDecoder();
    if (!dec) return;
    if (this.blender) {
      const m = takeMotion(p.data, this.config.codec);
      if (m) {
        this.motionVia = 'ws';
        this.#keep(p.ptsUs, m, p.frame);
        p.data = p.data.subarray(0, m.end);
      }
    }

    const queued = dec.decodeQueueSize;
    if (queued <= MAX_QUEUE) this.backlogSince = 0;
    else if (!this.backlogSince) {
      this.backlogSince = now;
      this.backlogFrom = this.count.decoded;
    }
    // 剛建立的硬體解碼器要一兩百毫秒暖機，這段期間的排隊不算積壓
    let stuck = this.warm && queued > MAX_QUEUE && now - this.backlogSince > BACKLOG_MS;
    if (stuck && queued <= SHALLOW_QUEUE && now - this.backlogSince < SHALLOW_MS) {
      stuck = slowBacklog(now - this.backlogSince, this.count.decoded - this.backlogFrom, this.#gapMs(), this.fps);
    }
    if ((stuck || queued > HARD_QUEUE) && !p.key) {
      // 線路頓一下再一次補來一大批也會積著超過 HARD_QUEUE。積壓期間解出的速度跟得上，
      // 或上一批實際解出的間隔很短，就不是裝置太慢
      this.slowDecode = this.warm && slowBacklog(now - this.backlogSince, this.count.decoded - this.backlogFrom, this.#gapMs(), this.fps);
      const why = `q=${queued} ${Math.round(now - this.backlogSince)} ms out=${this.count.decoded - this.backlogFrom} held=${this.ready.length}`;
      this.count.dropped++;
      if (this.slowDecode) {
        this.#undecoded();
        this.count.stalls++;
      }
      this.needKey = true;
      this.backlogSince = 0;
      this.cb.onEvent('video-backlog ' + why);
      this.#askKey(now);
      return;
    }

    if (p.key) this.needKey = this.slowDecode = false;
    // 從「累積到這麼多張還沒吐」起算，不看上次輸出的時間：串流停頓後一次補來十幾張時，
    // 上次輸出必然是很久以前，那樣算會把好好的解碼器當成卡住而重建
    if (++this.sinceOut === STUCK_CHUNKS) this.stuckSince = now;
    if (this.arrival.size > 120) this.arrival.clear();
    this.arrival.set(p.ptsUs, now);
    const chunk = this.chunkInit;
    chunk.type = p.key ? 'key' : 'delta';
    chunk.timestamp = p.ptsUs;
    chunk.data = p.data;
    try {
      dec.decode(new EncodedVideoChunk(chunk));
    } catch (e) {
      this.#failed(dec, e);
    }
  }

  /** 到了卻來不及解的。跟來不及畫的分開記：這種換一種格式就可能好 */
  #undecoded() {
    this.count.behind++;
    this.count.undecoded++;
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
        const queued = d.decodeQueueSize;
        if (queued > 0) {
          if (this.decodeAt > -1e8) {
            const gap = now - this.decodeAt;
            if (gap > 0 && gap < 250) {
              this.gaps.push(gap);
              if (this.gaps.length > 8) this.gaps.shift();
            }
          }
          // 後面還有排著的才量下一張的間隔：沒東西可解時，間隔是主機送得少，不是解得慢
          this.decodeAt = now;
        } else {
          // 佇列排空、這次積壓結束：舊的間隔不留給下一次積壓用
          this.gaps.length = 0;
          this.decodeAt = -1e9;
        }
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

  /** 最近幾次解出畫面的間隔中位數；還沒有資料回 0 */
  #gapMs() {
    if (!this.gaps.length) return 0;
    const sorted = this.gaps.slice().sort((a, b) => a - b);
    return sorted[sorted.length >> 1];
  }

  #closeDecoder() {
    const d = this.decoder;
    this.decoder = null;
    this.arrival.clear();
    this.backlogSince = 0;
    this.decodeAt = -1e9;
    this.gaps = [];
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
      this.processor = new MediaStreamTrackProcessor({ track, maxBufferSize: TRACK_BUFFER });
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
    this.count.read = 0; // 跟這一條軌解出來的張數比，就知道有幾張沒讀到
    try {
      for (;;) {
        const { value, done } = await reader.read();
        if (done) break;
        if (gen !== this.generation) {
          value.close();
          break;
        }
        this.count.read++;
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
        this.#worked(this.lastRtcAt);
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
    let d = this.full;
    if (t === undefined) d = waited > PAUSE_MS ? waited : d;
    else if (via === p.via) {
      const by = ((t - p.t) | 0) / (via === 'rtc' ? 90 : 1000);
      // 時間重新開始，或斷過一陣子：之前量的對不上了
      if (Math.abs(by - waited) < 1000) d = by;
      else this.play.reset();
    }
    if (via !== p.via) this.play.reset();
    p.via = via;
    p.t = t;
    p.ms += d;
    return p.ms;
  }

  /** 每張佔的記憶體不可以沒有上限，所以大的畫面能留的張數比較少 */
  #room(frame) {
    return RAW + Math.floor(COPY_BYTES / (frame.displayWidth * frame.displayHeight * 4));
  }

  #show(frame, via) {
    const now = performance.now();
    const rt = via === 'rtc' ? frame.metadata?.()?.rtpTimestamp : undefined;
    const key = via === 'rtc' ? (rt === undefined ? undefined : rt >>> 0) : frame.timestamp;
    const c = this.#time(via, key, now - this.shownAt);
    const { full } = this;
    this.shownAt = now;
    const timed = key !== undefined;
    const room = this.#room(frame);
    if (timed) this.play.arrive(now - c, now, Math.min(LIMIT_MS, (room - 1) * full));
    if (this.play.target < (RAW - 2) * full) this.#free(); // 線路變好，用不到了
    // 沒有時間可看的（Safari 的 WebRTC）量不出晚到多少，只能照張數
    // 補幀時一張真的畫面會因為中間那張有沒有補，早或晚半張
    const keep = 1 + Math.max((SPARE - 1) * full, timed ? this.play.target + this.refresh + (this.blender ? full / 2 : 0) : LIMIT_MS);
    // 每張都掃一次手上的清單：filter／closure 會在每張配置新的陣列
    let reals = 0;
    for (let i = 0; i < this.ready.length; i++) if (!this.ready[i].mid) reals++;
    while (this.ready.length && ((timed ? c - this.ready[0].p : reals * full) > keep || reals >= room)) {
      if (this.#skip()) reals--;
    }
    if (reals >= RAW) {
      let uncopied = 0;
      for (let i = 0; i < this.ready.length; i++) if (!this.ready[i].mid && !this.ready[i].f.copy) uncopied++;
      if (uncopied >= RAW) frame = this.#copy(frame);
    }
    let m = null;
    if (this.blender) {
      m = this.motions.get(key) || null;
      this.motions.delete(key);
      if (via === 'rtc') this.used = key;
      frame.tick = via === 'rtc' ? key / 90000 : key / 1e6;
      if (this.vectors.feed(m)) {
        this.cb.onEvent('blend off no-vectors');
        this.cb.onBlendOff('data');
      }
    }
    // 處理器解出來的畫面在解碼輸出時就先啟動拷貝，畫的時候多半已經拷好；拷不到時 push 會退回 texImage2D。
    // 在 #copy 之後才叫：那條已經換成自己的畫布、不需要拷，原始畫面在那裡就已經關掉了
    if (this.blender) this.blender.prepare?.(frame);
    if (this.lead) frame.usable = now + this.lead;
    this.#entries(frame, m, key, c, now, timed, this.ready);
    this.#stage();
    if (!this.first) {
      this.first = true;
      this.cb.onFirst(via);
    }
    this.#schedule();
  }

  /** 傳得慢的裝置：輪到下一張影像時先傳。手上這張還有一格沒畫就先不傳，免得擋住它 */
  #stage() {
    const f = this.lead && this.ready[0]?.f;
    if (f && f !== this.pushed?.f && !this.blender?.lost) this.blender?.stage(f);
  }

  /**
   * 這一張要排進去的：能補的話前面多一張中間的。p＝照內容該在什麼時候顯示，真的那張排在中間那張後面半張。
   * out＝要放進去的地方（平常直接放進 this.ready，不另外配一個陣列）
   */
  #entries(f, m, key, c, from, timed, out) {
    const half = this.full / 2;
    const at = timed ? c : undefined;
    // 沒補的原因分開記：主機沒把握、畫面沒動；向量沒到的畫的時候才知道
    if (m && (m.reset || m.unsure || m.off)) this.count.unsure++;
    else if (m && !m.field) this.count.still++;
    else if (m) {
      out.push(
        { f, m, key, mid: true, c: c - half, from, p: at },
        { f, m, key, mid: false, c, from: from + half, p: timed ? c + half : undefined },
      );
      return;
    }
    out.push({ f, m, key, mid: false, c, from, p: at });
  }

  /** 複製到自己的畫布，原本的馬上還給解碼器。做不到就照舊拿著 */
  #copy(frame) {
    const w = frame.displayWidth;
    const h = frame.displayHeight;
    const c = this.spare.pop() || {};
    c.canvas ||= new OffscreenCanvas(w, h);
    c.ctx ||= c.canvas.getContext('2d', { alpha: false });
    if (!c.ctx) return frame;
    if (c.canvas.width !== w || c.canvas.height !== h) {
      c.canvas.width = w;
      c.canvas.height = h;
    }
    c.ctx.drawImage(frame, 0, 0);
    frame.close();
    return { copy: c.canvas, displayWidth: w, displayHeight: h, close: () => this.spare.push(c) };
  }

  /** 複製用的畫布不留著：把大小設成 0 記憶體才會馬上還，不必等回收 */
  #free() {
    for (const c of this.spare.splice(0)) c.canvas.width = 0;
  }

  #skip() {
    const e = this.ready.shift();
    if (e.mid) return false;
    this.blender?.release?.(e.f);
    e.f.close();
    this.count.dropped++;
    // 到了卻來不及畫。螢幕更新得夠快時，擠在一起是因為線路一次送來一批，不算裝置太慢
    if (this.refresh > 1.1 * this.full) this.count.behind++;
    return true;
  }

  #schedule() {
    if (this.drawPending) return;
    this.drawPending = true;
    this.#nextFrame();
  }

  #nextFrame() {
    if (this.rafPending) return;
    this.rafPending = true;
    // 對齊螢幕更新才畫：照到達時間畫會讓間隔在一格與兩格之間跳，看起來就是頓
    if (self.requestAnimationFrame) self.requestAnimationFrame(this.onTick);
    else setTimeout(this.onTick, 0);
  }

  /**
   * 頁面那邊的螢幕更新。有的瀏覽器（Linux 的 Firefox）worker 的 requestAnimationFrame 不管螢幕多快都只有 60 次，
   * 120 張就有一半畫不出來；頁面自己的是對的，所以由頁面送過來。頁面忙到停了 PACED_MS 就退回 worker 自己的。
   * @param {number} at 這個執行緒的 performance.now() 時間
   */
  pace(at) {
    this.pacedAt = performance.now();
    if (this.drawPending) this.#tick(at);
  }

  /** 影像每張隔多久 */
  get full() {
    return 1000 / this.fps;
  }

  /** 比該顯示的時間晚了多久；還沒到是負的 */
  #over(e, at) {
    return at - (e.p === undefined ? e.from : e.p + this.play.play);
  }

  /**
   * 每次螢幕更新。
   * §REVIEW-1224 P10-1：下一張從「該畫的時間」往下排，不從實際畫的時間。螢幕不是影像的整數倍時（90、165 Hz），差的那一點
   * 才不會每張都累積，變成少畫、一直丟張。P10-5：前後兩張都是真的畫面（沒有中間那張）就隔一整張的時間，不會擠在一起。
   */
  #tick(at = performance.now()) {
    this.drawPending = false;
    this.work.turns++;
    this.ticks++;
    // 時間戳記和 performance.now() 起點不同的瀏覽器，或卡了很久才輪到：照現在的時間算
    if (!(Math.abs(performance.now() - at) < 100)) at = performance.now();
    // 連著兩格的間隔取平均；漏掉一格或晚叫一次不可以讓它跳走
    if (this.tickAt) this.refresh += (Math.min(Math.max(at - this.tickAt, 0.7 * this.refresh), 1.4 * this.refresh) - this.refresh) * 0.05;
    this.tickAt = at;
    const { full, refresh } = this;
    const short = this.blender ? full / 2 : full;
    // §REVIEW-1224 P10 漏掉的 2：螢幕比影像慢，佇列會一直是滿的，等於多等三張。反正畫不完，下一張也該顯示了就跳過這一張
    const newest = refresh > 1.1 * full ? 1 : 2; // 補幀時一張影像是兩格：慢不到一整張就還補得出來
    // 在多等的時候挑離該顯示的時間最近的那一張，不是最新的。以上一張晚多少為準，才不會在兩張之間來回跳
    const calm = !(this.play.target > 0.5 * refresh);
    const kept = this.lag - this.play.play;
    const aim = Math.min(Math.max(kept, -0.5 * refresh), 0.5 * refresh);
    const nearer = () => this.#over(this.ready[0], at) + this.#over(this.ready[1], at) > 2 * aim;
    while (refresh > 1.1 * short && (calm ? this.ready.length > newest : this.ready.length > 1 && nearer())) this.#skip();
    const next = this.ready[0];
    // 一直落後時照補幀的間隔趕上來
    const whole = next && !next.mid && !this.wasMid && this.behind < CATCH_UP_DRAWS;
    const gap = whole ? full : short;
    // 螢幕更新得比影像快：還沒到下一張的時間就先不動。有多出來的在等時可以早一點，把晚到造成的延遲收回來
    if (at < this.due + gap - Math.min(0.5 * refresh, 0.5 * gap) && !(this.behind && at >= this.drewAt + 0.75 * gap)) {
      this.#schedule();
      return;
    }
    if (!next) {
      this.behind = 0;
      // §REVIEW-1224 P10-2：過了該來的時間還沒有下一張，就停下來等 #show 叫醒，畫面不動時不必每格都跑
      if (at - this.drewAt < 1.5 * full) this.#schedule();
      else this.tickAt = 0;
      return;
    }
    if (this.lead && next.f !== this.pushed?.f && at < next.f.usable - 0.5 * refresh) {
      this.#schedule();
      return;
    }
    if (this.lead && this.blender?.pending() >= MAX_PENDING) {
      this.jamAt ||= at;
      if (at - this.jamAt < PENDING_MS) {
        this.count.jam++;
        this.#schedule();
        return;
      }
    }
    this.jamAt = 0;
    // 還沒到該顯示的時間：主機少畫了幾張時，不可以把留著應付晚到的時間用掉。停了一陣子才動的第一張不等，操作才會馬上看到
    const over = this.#over(next, at);
    if (!calm && next.c - this.drew < PAUSE_MS && over < Math.min(kept, refresh) - 0.5 * refresh) {
      this.#schedule();
      return;
    }
    // 上一次螢幕更新時就該有、卻還沒到，才是晚到。主機本來就隔比較久才有這一張的不算，多等也沒有用
    const late = Math.min(at - refresh, next.from) - this.drewAt > Math.max(gap, next.c - this.drew) + 0.5 * gap;
    if (late) this.count.empty++;
    this.drewAt = at;
    this.drew = next.c;
    // 晚到造成的延遲（扣掉故意多等的）要還回去。看最近幾張裡最不晚的那張，而且一次收一格：每張收一點的話，
    // 螢幕剛好是影像的整數倍時會一直來回跳一格
    const s = this.slack;
    s.ms = Math.min(s.ms, over);
    let back = 0;
    if (++s.n >= SLACK_DRAWS) {
      back = s.ms > refresh ? refresh : 0;
      s.n = 0;
      s.ms = Infinity;
    }
    this.lag = at - next.p - back;
    this.due = at - this.due < gap + 0.6 * refresh ? this.due + gap - back : at;
    this.wasMid = next.mid;
    const began = performance.now();
    this.#draw();
    this.#worked(began);
    if (this.lead) this.blender?.mark();
    // 不可以再加餘裕：剛好晚一格多一點的會一直留著那一格
    this.behind = over > Math.max(refresh, short) ? this.behind + 1 : 0;
    // 補幀時丟補出來的那張就好：丟真的那張，下一張也會補不出來
    if (this.behind >= CATCH_UP_DRAWS && this.ready.length && (!this.blender || this.ready[0].mid)) {
      this.behind = 0;
      if (this.blender) this.wasMid = true; // 丟掉的那張已經佔掉中間那一格
      this.lag -= short;
      this.#skip();
    }
    this.#stage();
    this.#schedule();
  }

  #worked(since) {
    const ms = performance.now() - since;
    this.work.ms += ms;
    if (ms > this.work.longest) this.work.longest = ms;
    this.draw.ms += ms;
    if (ms > this.draw.max) this.draw.max = ms;
    this.draw.count++;
  }

  /** 上次問到現在的，問完重新算 */
  takeWork() {
    const w = this.work;
    this.work = { ms: 0, longest: 0, turns: 0 };
    return w;
  }

  /** 這一秒的畫圖時間：平均與最長一次（毫秒）；還沒畫過回 0 */
  takeDraw() {
    const d = this.draw;
    this.draw = { ms: 0, max: 0, count: 0 };
    return { ms: d.count ? d.ms / d.count : 0, max: d.max };
  }

  /** 上一次問到現在，畫面迴圈轉了幾圈；每秒統計用 */
  takeTurns() {
    const n = this.ticks;
    this.ticks = 0;
    return n;
  }

  /** 改用頁面的 <video> 直接播：不再從 worker 解碼或畫圖，畫布上最後一張留著當切換前的畫面 */
  enterDirect() {
    this.tapEncoded = false;
    this.generation++;
    this.reader?.cancel().catch(() => {});
    this.reader = null;
    this.endTrack();
    this.#drop();
    this.#closeDecoder();
    this.needKey = true;
    this.first = false;
    this.source = 'ws';
    this.motionVia = 'ws';
    this.vectors = new VectorWatch();
    this.motions.clear();
    this.used = null;
    this.trials = [];
    this.lead = 0;
    this.size = 0;
    this.ticks = 0;
    this.draw = { ms: 0, max: 0, count: 0 };
    this.passed = null;
  }

  /** 直接播的 <video> 顯示了一張：worker 不畫，只記下時間給靜止與回報判斷 */
  directFrame() {
    this.shownAt = performance.now();
    this.first = true;
    this.source = 'rtc';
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
      this.ctx.drawImage(f.copy || f, 0, 0);
      this.count.drawn++;
    }
    f.close();
  }

  #blend({ f, m, mid }) {
    const b = this.blender;
    if (b.lost) {
      // 手機把頁面放到背景時可能收走 WebGL，之後怎麼畫都是黑的：要換一張新的畫布
      if (!mid) {
        b.release?.(f);
        f.close();
      }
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
      const near = gap > 0 && gap * this.fps < 1.5;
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
    if (!m) this.count.lost++;
    b.current();
    this.count.drawn++;
    f.close();
  }

  /** 前幾次等顯示卡真的畫完，看趕不趕得上；第一次不計入（編譯與配置），計入的前 5 次明顯太慢就提早停 */
  #judge(b, began, upload) {
    const load = b.w * b.h * this.fps;
    if (this.passed && load <= this.passed.load) {
      this.trials = null;
      this.lead = this.passed.lead;
      this.cb.onEvent('blend ok before');
      return;
    }
    b.finish();
    this.trials.push([performance.now() - began, upload]);
    const v = blendVerdict(this.trials, this.fps);
    if (!v) return;
    this.trials = null;
    if (v.slow) b.between = () => false;
    else {
      if (v.upload >= LEAD_MIN_MS) this.lead = v.upload;
      this.passed = { load, lead: this.lead };
    }
    this.cb.onEvent(`blend ${v.slow ? 'off too-slow' : 'ok'} ${v.ms.toFixed(1)} ms upload ${v.upload.toFixed(1)} ms ${b.w}x${b.h} planes=${b.planar}`);
    if (v.slow) this.cb.onBlendOff('slow'); // §REVIEW-1223 R4 M5：不說的話整場停在一半的張數
  }
}
