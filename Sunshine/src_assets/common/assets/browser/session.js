// 一個串流場次：worker、聲音、WebRTC 的接線與狀態。介面在 app.js。

import { needsPacing } from './hz.js';
import { AudioOut, dropAudio, prewarmAudio, resumeAudio } from './audio.js';
import { barVisible, metrics } from './car.js';
import { av1OnCpu, codecName, mseCodecs, pickCodecs, rtcCodecs } from './codecs.js';
import { wsUrl } from './link.js';
import { MsePlayer, directKindFor, mseSupported } from './mse.js';
import { parseVideo } from './protocol.js';
import { DecodeRecovery, DecodeWatch, DirectWatch, LoopRate, QualityWatch, SMALL_AREA, qualityStep } from './recovery.js';
import { Rtc, bufferEarly, directRtc, rtcMode } from './rtc.js';
import {
  HD_AREA, allowBlend, blendBlocked, blockBlend, blockCodec, codecBlocked, directLimit, directOverWs, directPreferred, entryLimit, fitSize, forgetDirect, hzReady, lastFit, lastRate, measuredHz, rememberDirect, rememberFit, rememberRate, shownFps as screenFps, settings, wantFps, streamSize, visits,
} from './settings.js';
import { Trace } from './trace.js';
import { splitText } from './typing.js';
import { finePointer } from './local-cursor.js';

/** 文字還沒確認送達時，後面的輸入最多等這麼久；再久就像當掉，寧可接受順序可能顛倒 */
const FENCE_MS = 1500;
/** 反過來，剛從 DataChannel 送出的按鍵沒有回音可以等：這段時間內要送文字就先等一下 */
const DIRECT_MS = 100;
const RTC_WAIT_MS = 3000;
const CAPS_WAIT_MS = 5000;
/** worker 載入好一定會先說一聲。這麼久都沒有就是起不來（有的瀏覽器連錯誤都不報） */
const WORKER_WAIT_MS = 10000;
/** 主機說開始送了、卻一直沒有畫面：不可以無限等 */
const PICTURE_WAIT_MS = 30000;
/** 換成直接播後一直沒有第一張畫面：退回畫布，不可以停在黑畫面或舊畫面 */
const DIRECT_FIRST_MS = 5000;
/** 能換的都換過了：WebRTC 用的是瀏覽器另一套解碼器，等它接通看看 */
const LAST_CHANCE_MS = 12000;

/** 主機上網址的 token、配對碼、輸入的文字與程式名稱都不可以進 log */
const log = (s) => console.info('[VIPLE-BROWSER] ' + s);

// 在清單頁閒置時先做的事：開好 worker（模組載入與解碼器能力回報）、查好這個螢幕大小的解碼器設定，
// 以及先建好 AudioContext 與 AudioWorklet 模組。不連 WebSocket、不開場次，也不碰主機資源。
let warmWorker = null; // { worker, caps, dead }
let warmPending = false;

export function prewarm() {
  if (warmWorker || warmPending) return;
  if (typeof Worker !== 'undefined') {
    try {
      const item = { worker: new Worker(new URL('stream-worker.js', import.meta.url), { type: 'module' }), caps: null, dead: false };
      warmWorker = item;
      warmPending = true;
      item.worker.onmessage = (e) => {
        if (e.data?.k === 'caps') {
          item.caps = e.data.caps;
          warmPending = false;
        } else if (e.data?.k === 'hz') item.hz = e.data.hz;
      };
      item.worker.onerror = () => {
        item.dead = true;
        if (warmWorker === item) {
          warmWorker = null;
          warmPending = false;
        }
        try {
          item.worker.terminate();
        } catch {
          // 已經沒了
        }
      };
    } catch {
      warmWorker = null;
      warmPending = false;
    }
  }
  const { w, h } = streamSize();
  const full = wantFps();
  const half = Math.max(30, Math.floor(full / 2));
  const fps = settings.blend && !blendBlocked(w * h, half) ? half : full;
  pickCodecs({ w, h, fps }).catch(() => {});
  // 先建 AudioContext 並註冊好 AudioWorklet；建不起來（瀏覽器不給）才先抓檔進 HTTP 快取
  if (!prewarmAudio() && typeof fetch === 'function') {
    for (const name of ['audio-worklet.js', 'audio-delay.js', 'audio-fill.js']) {
      try {
        fetch(new URL(name, import.meta.url)).catch(() => {});
      } catch {
        // 先拿不到就照原本開始時再載
      }
    }
  }
}

/** 離開清單（取消配對）時放掉先準備好的東西 */
export function dropPrewarm() {
  warmWorker?.worker.terminate();
  warmWorker = null;
  warmPending = false;
  dropAudio();
}

/** 使用者按下遊戲時（還在使用者手勢裡）把暖好的 AudioContext 叫起來 */
export function wakeAudio() {
  resumeAudio();
}

export class Session {
  /**
   * @param {HTMLCanvasElement} canvas
   * @param {object} on 事件：stage、first、link、audio、end、video、size、stats、rumble、cursor、cshape、cstate、creset、fatal、smaller、renew、blendOff、giveUp
   * @param {{video?: HTMLVideoElement}} [opts] video 有給才能把 WebRTC 影像軌直接交給 <video>（直接播）
   */
  constructor(canvas, on, opts = {}) {
    this.canvas = canvas;
    this.video = opts.video || null; // 直接播用的 <video>；沒有就一律走畫布
    this.told = 0;
    this.toldDirect = 0;
    this.on = on;
    this.exclude = [];
    this.swapped = ''; // 超過 60 張時因為解不完換掉的格式
    this.display = 'canvas'; // 這一場連線用哪一種顯示：canvas、direct
    this.shownMode = 'canvas'; // 畫面上現在真的看得到的是哪一種（切換時等新的一張出來才換，不黑畫面）
    this.boundCanvas = null; // 已經 transferControlToOffscreen 給 worker 的畫布
    this.directBroken = false; // 這次場次直接播失敗過，不再自動換回去，免得來回重連
    this.rtcDirectBroken = false; // WebRTC 直接播失敗過，這一場改試 MediaSource（只試一次）
    this.mseBroken = false; // MediaSource 直接播失敗過，這一場不再試
    this.directForgetPending = false; // WebRTC 直接播失敗時要求忘掉記住的偏好，改試 MediaSource 後若再失敗要照樣忘掉
    this.directKind = ''; // 這一場連線的直接播種類：rtc、mse，空字串＝畫布
    this.mse = null; // MsePlayer（直接播走 MediaSource 時才有）
    this.preferDirect = false; // 這一場已經決定用直接播（記住了或自動換過）
    this.canDirect = false; // 這次連線有辦法用直接播（WebRTC 或 MediaSource 與解碼格式都行）
    this.directWatch = new DirectWatch();
    this.loop = new LoopRate();
    this.directHandlers = null;
    this.directGen = 0; // 每次換新的影像軌就加一，舊的畫面回呼不算數
    this.directRvfc = 0;
    this.directTimer = 0;
    this.directSeen = 0; // <video> 已經顯示的張數（累計，給每秒統計與回報）
    this.directSent = 0;
    this.directAltCount = 0; // rVFC／動畫節拍數到的畫面；getVideoPlaybackQuality 不存在或一直不動時才拿來算
    this.directAltSeen = 0;
    this.directQ = null; // 上一次 getVideoPlaybackQuality { total, dropped, shown }
    this.directQAlive = false; // 這次的直接播，品質統計真的動過
    this.directQDead = false; // 品質統計不存在或一直不動，改用 rVFC／動畫節拍計數
    this.directQStuck = 0;
    this.directWaitTimer = 0; // 換直接播後一直沒有第一張畫面的逾時
    this.directStatAt = 0;
    this.directStatSeen = 0;
    this.directStatDecoded = null;
    this.directStatDropped = 0;
    this.directEverShown = false;
    this.directNative = false; // 這個 <video> 有 requestVideoFrameCallback（判斷第一張；品質統計不能用時才拿來計數）
    this.size = null; // 這一場照螢幕算出來的解析度
    this.entry = 0; // 經過入口時的碼率上限
    this.motion = false; // 現在的畫布是不是給補幀用的
    this.canvasLost = false; // WebGL 被系統收走過
    this.blendOff = ''; // 補幀為什麼停用：gl、slow、data；空的＝沒有停用
    this.blendHalved = false; // 補幀太慢已經降過一次張數或大小再試，不可以來回重連
    this.recovery = new DecodeRecovery();
    this.recovering = false;
    this.quality = new QualityWatch(); // 每秒的統計，連續太慢就降一階
    this.decodeWatch = new DecodeWatch(); // 解碼器自己解不完時先換格式
    this.auto = lastFit(); // 自動降的顯示張數與畫面大小、當時的格式（codec，沒有＝不知道）；不寫回設定，跟螢幕一樣時下次沿用
    this.want = null; // #params 算出來這次要的 { w, h, fps, shownFps, motion }
    this.downgrading = false;
    this.hidden = false;
    this.pictureTimer = 0;
    this.caps = null; // worker 有什麼，見 #rtcMode()
    this.gotCaps = null;
    this.workerUp = false;
    this.workerTimer = 0;
    this.app = 0;
    this.held = null; // 等前面的東西送達的輸入，見 text() 與 #direct()
    this.fence = 0;
    this.fenceTimer = 0;
    this.fenceEnd = 0;
    this.viaDirect = false; // 可靠的輸入目前走 DataChannel
    this.directAt = -1e9;
    this.noRtpTime = false; // 這個瀏覽器的 WebRTC 畫面不帶 RTP 時間
    this.noMotionRtp = false; // 上次影像 transform 沒帶出向量：這次讓閘道退回 DataChannel
    this.rtpMotion = false; // 這次的 WebRTC 影像 receiver 有掛向量 transform
    this.worker = null;
    this.rtcReady = settings.transport === 'rtc';
    this.early = []; // 第一張畫面出來前收到的 offer 與 ice
    this.earlyTimer = 0;
    this.capsTimer = 0;
    this.info = { video: null, server: {}, local: {}, rtc: null };
    this.closed = false;
    this.linkState = 'none';
    this.heardAt = 0; // worker 上一次回報
    this.trace = new Trace((e) => this.#note(e), () => {
      const l = this.info.local;
      return {
        link: this.linkState,
        via: l.source || 'none',
        rtc: this.rtc.pc?.connectionState || 'off',
        fps: Math.round(l.fps || 0),
        worker: this.heardAt ? Math.round(performance.now() - this.heardAt) : -1,
      };
    });
    this.audio = new AudioOut((running) => {
      this.worker?.postMessage({ k: 'audioOn', on: running });
      this.on.audio(running);
    });
    this.rtc = new Rtc({
      send: (m) => this.json(m),
      onReadable: (stream) => this.worker?.postMessage({ k: 'readable', stream }, [stream]),
      // 沒有 worker 就是正在離開，軌留在原地跟著連線一起關。交不出去時這裡會丟例外，由 rtc.js 處理
      onTrack: (track, id) => this.worker?.postMessage({ k: 'track', track, id }, [track]),
      onTrackEnd: () => this.worker?.postMessage({ k: 'trackEnd' }),
      onDirectTrack: (track) => this.#attachDirect(track),
      onDirectEnd: () => this.#detachDirect(),
      onDirectFailed: (why) => this.#directFail('rtc ' + why),
      onInput: () => this.#direct(),
      onAudio: (b) => this.worker?.postMessage({ k: 'audio', b }, [b]),
      onSound: (receiver) => this.#sound(receiver),
      onMotion: (receiver) => this.#motion(receiver),
      onStats: (s) => {
        this.info.rtc = s;
        this.worker?.postMessage({ k: 'rtc', s });
      },
      onStep: (s) => this.trace.mark(s),
      onEvent: (e) => {
        log(e);
        this.#note(e);
      },
    });
    this.rtc.direct = false;
    if (this.video?.addEventListener) {
      this.directHandlers = {
        loadeddata: () => this.#directReady(),
        playing: () => this.#directReady(),
        resize: () => this.#directMeta(this.video.videoWidth, this.video.videoHeight),
        error: () => this.#directFail('video error', true),
      };
      for (const [k, f] of Object.entries(this.directHandlers)) this.video.addEventListener(k, f);
    }
  }

  /**
   * §AUDIO-RTP 聲音的 RTP 封包在瀏覽器解碼之前就交給 worker，跟 WebSocket 來的一起放；瀏覽器自己那條聲音軌不播。
   * 沒有這個功能的瀏覽器不必說：閘道沒聽到 worker 說收到了，就繼續用 DataChannel
   */
  #sound(receiver) {
    if (typeof RTCRtpScriptTransform === 'undefined' || !this.worker) return;
    try {
      receiver.transform = new RTCRtpScriptTransform(this.worker, { k: 'sound' });
    } catch (e) {
      this.#note('sound transform failed ' + (e && e.name));
    }
  }

  /**
   * 影像的 receiver 掛上向量 transform；掛得上才在 answer 說自己讀得到，閘道就把向量留在位元流尾端跟 RTP 一起送。
   * 沒有 RTCRtpScriptTransform、沒要補幀或掛不上時回 false：answer 不帶欄位，閘道照舊走 DataChannel。
   */
  #motion(receiver) {
    this.rtpMotion = false;
    if (!this.motion || this.noMotionRtp || typeof RTCRtpScriptTransform === 'undefined' || !this.worker) return false;
    try {
      receiver.transform = new RTCRtpScriptTransform(this.worker, { k: 'motion' });
      this.rtpMotion = true;
      return true;
    } catch (e) {
      this.#note('motion transform failed ' + (e && e.name));
      return false;
    }
  }

  /** 也寫進主機的 log。只送固定的字與數字，錯誤訊息、網址、名稱都不送 */
  #note(e) {
    this.worker?.postMessage({ k: 'log', e });
  }

  /** 介面自己的事也記一行。同上，只給固定的字 */
  note(e) {
    log(e);
    this.#note(e);
  }

  /** 這個瀏覽器從哪裡拿得到 WebRTC 的畫面。主執行緒自己有就不必等 worker；worker 沒載入好之前本來也不能開始 */
  async #rtcMode() {
    if (rtcMode(self, { track: true }) === 'worker' && !this.caps) {
      this.caps = await new Promise((ok) => {
        this.gotCaps = ok;
        clearTimeout(this.capsTimer);
        this.capsTimer = setTimeout(() => {
          this.capsTimer = 0;
          ok({ track: false });
        }, CAPS_WAIT_MS);
      });
    }
    return (this.rtc.mode = rtcMode(self, this.caps));
  }

  /** 這台裝置之前解不動的格式（同樣或更重的負載）先不列；負載輕一點還可以再試 */
  #codecPick(w, h, fps, extra = [], hardwareOnly = false) {
    const slow = ['av1', 'hevc'].filter((c) => codecBlocked(c, w * h, fps));
    return pickCodecs({ w, h, fps, exclude: [...this.exclude, ...extra, ...slow], hardwareOnly });
  }

  async #params(takeover) {
    this.want = null;
    let { w, h } = (this.size = streamSize());
    if (this.auto.area) ({ w, h } = fitSize(w, h, this.auto.area));
    if (this.recovery.small) ({ w, h } = fitSize(w, h, SMALL_AREA));
    // 查太慢紀錄用這次真的會送的張數：auto.fps 可能已經把顯示張數降下來，用設定值會拿更高的張數去比、永遠擋住
    let shownFps = Math.min(screenFps(wantFps()), this.auto.fps || Infinity);
    const motionFps = Math.max(30, Math.floor(shownFps / 2));
    this.info.blendOff = settings.blend ? this.blendOff || blendBlocked(w * h, motionFps) : '';
    let motion = settings.blend && !this.info.blendOff;
    let fps = motion ? motionFps : shownFps;
    // 直接播要更高解析度時只用硬體解得動的格式（4K 的 H.264 也一樣）。WebRTC 能用時維持原來那條，MediaSource 只在走不通時才算意圖
    const preferNow = this.preferDirect || directPreferred();
    if (!this.directKind && directOverWs() && mseSupported(self)) this.rtcDirectBroken = true;
    const directIntent = () => !motion && !!this.video && !this.directBroken && preferNow
      && ((!!directRtc(self) && settings.transport !== 'ws' && !this.rtcDirectBroken) || (settings.transport !== 'rtc' && !this.mseBroken && mseSupported(self)));
    const pick = () => this.#codecPick(w, h, fps, [], directIntent() && w * h > HD_AREA);
    let codecs = await pick();
    if (!codecs.length && w * h > HD_AREA && !motion && fps > 60) { // 又大又快解不動：先試同樣大小的 60 張
      const was = fps;
      fps = 60;
      codecs = await pick();
      if (!codecs.length) fps = was;
      else shownFps = 60;
    }
    if (!codecs.length && w * h > HD_AREA) { // 這麼大的硬體解不動：退到 1080p
      ({ w, h } = fitSize(w, h, HD_AREA));
      codecs = await pick();
    }
    if (!codecs.length) return null;
    // 補幀太慢的舊紀錄是用這次不會再用的格式量的，就重新來過（畫不起來 gl 不放行）。用整份清單比：主機編不出第一種時實際用的是後面的
    if (settings.blend && !this.blendOff && this.info.blendOff === 'slow'
      && !blendBlocked(w * h, motionFps, codecs)) {
      this.info.blendOff = '';
      motion = true;
      fps = motionFps;
      codecs = await pick();
      if (!codecs.length) return null;
    }
    const mode = await this.mode;
    // 補幀要用 RTP 時間把向量對回畫面。瀏覽器不給的話，走 WebRTC 就只剩一半的張數又補不出來
    let rtc = (mode === '1' || (mode === 'worker' && (!motion || this.caps.rtpTime))) && !(motion && this.noRtpTime);
    if (rtc) {
      const direct = rtcCodecs(codecs);
      if (direct.length) codecs = direct; // 只剩 H.264 解不動的（例如大於 1080p）就照原本的走 WebSocket
    }
    // 直接播：WebRTC 能用的維持原來那條（影像軌直接交給 <video>）；只剩 WebSocket 時（強制 ws、
    // WebRTC 直接播已失敗、或格式只有 MediaSource 收）才用 MediaSource，格式只留 H.264／HEVC。補幀要畫布，不換
    const rtcCandidate = !motion && !!this.video && !!directRtc(self) && settings.transport !== 'ws' && !this.directBroken && !this.rtcDirectBroken && rtcCodecs(codecs).length > 0;
    const mseList = mseCodecs(codecs, self);
    const mseCandidate = !motion && !!this.video && settings.transport !== 'rtc' && !this.directBroken && !this.mseBroken && mseList.length > 0;
    const kindArgs = { motion, video: !!this.video, transport: settings.transport, rtc: rtcCandidate, mse: mseCandidate, directBroken: this.directBroken, rtcBroken: this.rtcDirectBroken, mseBroken: this.mseBroken };
    const directKind = directKindFor({ ...kindArgs, prefer: preferNow });
    let direct = !!directKind;
    if (directKind === 'rtc') {
      rtc = true;
      codecs = rtcCodecs(codecs);
    } else if (directKind === 'mse') {
      rtc = false; // 影像從 WebSocket 來，閘道就不要再試 WebRTC 那條
      codecs = mseList;
    }
    this.canDirect = !!directKindFor({ ...kindArgs, prefer: true });
    this.want = { w, h, fps, shownFps, motion, direct, directKind, codecs, rtc };
    return {
      t: 'start', app: this.app, w, h, fps, kbps: settings.auto ? entryLimit(w, h, fps, globalThis.location?.hostname) : settings.kbps, direct: settings.auto ? directLimit(w, h, fps) : settings.kbps, auto: settings.auto, from: settings.auto ? lastRate() : 0, fromDirect: settings.auto ? lastRate(true) : 0, motion, codecs,
      transport: rtc ? settings.transport : 'ws', takeover: !!takeover, role: 'view',
      // §CLIENT-CURSOR：只有精準指標的裝置才請閘道協商（閘道據此在 /launch 帶 clientCursor=1）；
      // 舊頁面／觸控裝置不帶，整場跟以前一樣。相容頁（compat.js）有自己的 start，不走這裡。
      clientCursor: finePointer(),
    };
  }

  /** 每秒一次；剛開始（剛換到直連時也是）還在摸索，不算那條線路的能力。0＝還不知道 */
  #remember(kbps, direct) {
    this.told++;
    this.toldDirect = direct ? this.toldDirect + 1 : 0;
    if (!kbps) return;
    if (!direct && this.told >= 30 && this.told % 10 === 0) rememberRate(Math.min(kbps, this.entry)); // 直連的數字不寫進入口那一份
    if (this.toldDirect >= 30 && this.toldDirect % 10 === 0) rememberRate(kbps, true);
  }

  /** 解碼器自己解不完：AV1／HEVC 還可以換格式時，先排除它用原本張數與大小重連，不必先降張數 */
  async #slowCodec(name) {
    if (this.recovering || this.closed) {
      this.downgrading = false;
      return;
    }
    this.recovering = true;
    const others = await this.#others(name);
    if (this.closed || !others.length) {
      this.recovering = false;
      this.downgrading = false;
      return;
    }
    const at = this.want || this.info.video || this.size || {};
    blockCodec(name, { w: at.w, h: at.h, fps: at.fps });
    if (!this.exclude.includes(name)) this.exclude.push(name);
    if (!this.want?.motion && this.want?.shownFps > 60) this.swapped = name;
    // 降過的張數與大小要不要還原，看當時用的是哪一種格式：還會用到的那一種早就解不完，還原只會再降一次（多重連兩次）
    if (!others.includes(this.auto.codec)) this.auto = { fps: 0, area: 0 };
    rememberFit(this.auto);
    if (this.blendOff === 'slow') {
      this.blendOff = '';
      allowBlend(); // 是解碼拖慢的，換了格式要能再試
    }
    this.note(`codec slow ${name} -> ${others[0]}`);
    this.restart().catch(() => {
      this.downgrading = false;
      this.recovering = false;
    });
  }

  /** 畫面上換成另一種顯示；新的那一種已經有畫面才叫，所以不會黑畫面 */
  #showSurface(mode) {
    this.shownMode = mode;
    if (!this.video) return;
    const canvas = this.canvas;
    if (mode === 'direct') {
      this.video.hidden = false;
      if (canvas && canvas.hidden !== undefined) canvas.hidden = true;
    } else {
      if (canvas && canvas.hidden !== undefined) canvas.hidden = false;
      this.video.hidden = true;
    }
  }

  /** 直接播的影片品質：顯示張數看 totalVideoFrames - droppedVideoFrames，不看 rVFC 次數 */
  #directQuality() {
    try {
      const q = this.video?.getVideoPlaybackQuality?.();
      if (q && Number.isFinite(q.totalVideoFrames)) {
        const total = q.totalVideoFrames;
        const dropped = Number.isFinite(q.droppedVideoFrames) ? q.droppedVideoFrames : 0;
        return { total, dropped, shown: Math.max(0, total - dropped) };
      }
    } catch {
      // 當作沒有這個統計
    }
    return null;
  }

  /** 把 <video> 顯示過的張數加進 directSeen；品質統計不存在或一直不動時才退回 rVFC 的計數 */
  #directCount() {
    const q = this.#directQuality();
    const v = this.video;
    if (!this.directQDead && q) {
      if (!this.directQ) {
        this.directQ = q;
      } else if (q.total !== this.directQ.total || q.shown !== this.directQ.shown) {
        const delta = q.total !== this.directQ.total ? Math.max(0, q.shown - this.directQ.shown) : 0;
        this.directSeen += delta;
        if (q.total !== this.directQ.total) this.directQAlive = true;
        this.directQ = q;
        this.directQStuck = 0;
      } else if (this.directFirstSent && v && v.readyState >= 2 && !v.paused && !this.hidden) {
        if (++this.directQStuck >= 4) this.directQDead = true; // 約一秒都沒動：不能靠它
      }
      if (!this.directQDead) {
        if (this.directQAlive) this.directAltSeen = this.directAltCount; // 品質統計能用時 rVFC 只拿來判斷第一張
        return;
      }
    } else {
      this.directQDead = true;
    }
    const delta = Math.max(0, this.directAltCount - this.directAltSeen);
    if (delta > 0) this.directSeen += delta;
    this.directAltSeen = this.directAltCount;
  }

  /** 直接播的 <video> 尺寸變了：跟畫布走同一條 on.size，輸入座標與黑邊才對得上 */
  #directMeta(w, h) {
    if (!(w > 0 && h > 0)) return;
    if (this.info.w === w && this.info.h === h) return;
    this.info.w = w;
    this.info.h = h;
    this.on.size(w, h);
  }

  /** WebRTC 的影像軌直接交給 <video>（srcObject），不經過 worker 的畫布 */
  #attachDirect(track) {
    const v = this.video;
    if (!v || this.closed || this.display !== 'direct') {
      try {
        track?.stop?.();
      } catch {
        // 已經停了
      }
      return;
    }
    this.#detachDirect();
    const gen = ++this.directGen;
    try {
      const ms = typeof MediaStream !== 'undefined' ? new MediaStream([track]) : null;
      if ('srcObject' in v) v.srcObject = ms || track;
      else if ('mozSrcObject' in v) v.mozSrcObject = ms || track;
    } catch (e) {
      this.note('display direct attach failed ' + ((e && e.name) || ''));
      this.#directFail('srcObject', true);
      return;
    }
    v.muted = true;
    v.playsInline = true;
    v.autoplay = true;
    try {
      const p = v.play?.();
      if (p && typeof p.catch === 'function') p.catch(() => {});
    } catch {
      // 自動播放被擋時由畫面事件接手
    }
    this.#beginDirectWatch(gen);
  }

  /** MediaSource 直接播：worker 轉傳的編碼影格在頁面這裡封裝，監看（第一張、張數、尺寸）與 WebRTC 版共用 */
  #attachMse() {
    if (!this.video || this.closed || this.display !== 'direct' || this.directKind !== 'mse') return;
    this.#detachDirect();
    const gen = this.directGen;
    this.mse = new MsePlayer(this.video, {
      onFail: (why) => { if (gen === this.directGen) this.#directFail('mse ' + why); },
      onFirst: () => this.#directReady(),
      onSize: (w, h) => this.#directMeta(w, h),
      onEvent: (e) => this.note(e),
      requestKey: () => this.worker?.postMessage({ k: 'idr' }),
    });
    this.#beginDirectWatch(gen);
  }

  /** 直接播的監看：rVFC 只判斷第一張，顯示張數看 getVideoPlaybackQuality 的差值（沒有或不動才退回計數） */
  #beginDirectWatch(gen) {
    const v = this.video;
    this.directSeen = this.directSent = 0;
    this.directAltCount = this.directAltSeen = 0;
    this.directFirstSent = false;
    this.directStatAt = 0;
    this.directStatSeen = 0;
    this.directStatDecoded = null;
    this.directStatDropped = 0;
    this.directQ = this.#directQuality();
    this.directQAlive = false;
    this.directQDead = !this.directQ;
    this.directQStuck = 0;
    this.directNative = typeof v.requestVideoFrameCallback === 'function';
    if (this.directNative) {
      const onFrame = () => {
        if (gen !== this.directGen || this.closed) return;
        this.directAltCount++;
        this.#directMeta(v.videoWidth, v.videoHeight);
        this.#directFirst(gen);
        try {
          this.directRvfc = v.requestVideoFrameCallback(onFrame);
        } catch {
          this.directRvfc = 0;
        }
      };
      try {
        this.directRvfc = v.requestVideoFrameCallback(onFrame);
      } catch {
        this.directRvfc = 0;
      }
    } else {
      // 沒有 requestVideoFrameCallback 的舊瀏覽器：照頁面的更新節拍數正在播放的畫面
      const tick = () => {
        if (gen !== this.directGen || this.closed) return;
        if (v.readyState >= 2 && !v.paused && !this.hidden) {
          this.directAltCount++;
          this.#directMeta(v.videoWidth, v.videoHeight);
          this.#directFirst(gen);
        }
        try {
          requestAnimationFrame(tick);
        } catch {
          // 沒有就用計時器統計
        }
      };
      try {
        requestAnimationFrame(tick);
      } catch {
        // 同上
      }
    }
    clearInterval(this.directTimer);
    this.directTimer = setInterval(() => this.#directTick(gen), 250);
  }

  /** 收掉舊連線的直接播監看；畫面上最後一張留著，等新的顯示方式真的有畫面再換 */
  #detachDirect() {
    this.directGen++;
    this.mse?.close();
    this.mse = null;
    if (this.directRvfc && this.video?.cancelVideoFrameCallback) {
      try {
        this.video.cancelVideoFrameCallback(this.directRvfc);
      } catch {
        // 已經沒有了
      }
    }
    this.directRvfc = 0;
    if (this.directTimer) {
      clearInterval(this.directTimer);
      this.directTimer = 0;
    }
    this.directFirstSent = false;
    this.directStatAt = 0;
  }

  #directReady() {
    if (this.closed || this.display !== 'direct' || !this.video) return;
    const v = this.video;
    if (v.videoWidth > 0 && v.readyState >= 2) {
      this.#directMeta(v.videoWidth, v.videoHeight);
      if (!this.directNative && !this.directAltCount) this.directAltCount = 1;
      this.#directFirst(this.directGen);
    }
  }

  /** 直接播出現第一張：介面收起等待畫面、輸入打開、尺寸與統計都開始算 */
  #directFirst(gen) {
    if (gen !== this.directGen || this.closed || this.display !== 'direct' || this.directFirstSent) return;
    const v = this.video;
    if (!v || !(v.videoWidth > 0)) return;
    this.directFirstSent = true;
    this.directEverShown = true;
    this.#clearDirectWait();
    rememberDirect(undefined, this.directKind === 'mse' && settings.transport !== 'ws'); // 用過就續期；七天沒用才失效
    this.#showSurface('direct');
    this.#gotPicture();
    this.#startRtc();
    this.note(`display direct first ${v.videoWidth}x${v.videoHeight}`);
    this.on.first();
  }

  #clearDirectWait() {
    if (!this.directWaitTimer) return;
    clearTimeout(this.directWaitTimer);
    this.directWaitTimer = 0;
  }

  /** 換直接播後 DIRECT_FIRST_MS 內第一張還沒出來就退回畫布，不可以停在黑畫面或舊畫面 */
  #armDirectWait() {
    this.#clearDirectWait();
    if (this.closed || this.display !== 'direct') return;
    this.directWaitTimer = setTimeout(() => {
      this.directWaitTimer = 0;
      if (this.closed || this.display !== 'direct' || this.directFirstSent) return;
      if (this.hidden) {
        this.#armDirectWait(); // 在背景沒有畫面不算
        return;
      }
      this.#directFail('no first frame');
    }, DIRECT_FIRST_MS);
  }

  /** 直接播解出的累計張數：WebRTC 看 receiver 統計，MediaSource 看已 appendBuffer 的張數 */
  #directDecodedTotal() {
    return this.directKind === 'mse' ? this.mse?.appended : this.info.rtc?.frames;
  }

  #directResetSample(now) {
    this.directStatAt = now;
    this.directStatSeen = this.directSeen;
    const frames = this.#directDecodedTotal();
    this.directStatDecoded = Number.isFinite(frames) ? frames : null;
    const q = this.#directQuality();
    this.directStatDropped = q ? q.dropped : 0;
  }

  /** 主執行緒每 250 毫秒：把 <video> 顯示的張數報給 worker，每秒算一次統計交給既有的品質看門狗 */
  #directTick(gen) {
    if (gen !== this.directGen || this.closed || this.display !== 'direct' || !this.video) return;
    const v = this.video;
    const now = performance.now();
    if (!this.directFirstSent && v.videoWidth > 0 && v.readyState >= 2) {
      if (!this.directNative && !this.directAltCount) this.directAltCount = 1;
      this.#directMeta(v.videoWidth, v.videoHeight);
      this.#directFirst(gen);
    }
    if (this.hidden) {
      const q = this.#directQuality();
      if (q) this.directQ = q;
      this.directAltSeen = this.directAltCount;
      this.#directResetSample(now);
      return;
    }
    this.#directCount();
    const delta = this.directSeen - this.directSent;
    if (delta > 0) {
      this.directSent = this.directSeen;
      this.worker?.postMessage({ k: 'directFrame', n: delta });
    }
    if (!this.directStatAt) {
      this.#directResetSample(now);
      return;
    }
    const ms = now - this.directStatAt;
    if (ms >= 1000) this.#directSample(ms);
  }

  #directSample(ms) {
    const v = this.video;
    const shown = Math.max(0, this.directSeen - this.directStatSeen);
    this.directStatSeen = this.directSeen;
    let decoded = shown;
    const frames = this.#directDecodedTotal();
    if (Number.isFinite(frames)) {
      if (this.directStatDecoded === null) this.directStatDecoded = frames;
      decoded = Math.max(0, frames - this.directStatDecoded);
      this.directStatDecoded = frames;
    }
    let dropped = 0;
    const q = this.#directQuality();
    if (q) {
      dropped = Math.max(0, q.dropped - (this.directStatDropped || 0));
      this.directStatDropped = q.dropped;
    }
    const secs = Math.max(0.001, ms / 1000);
    const fps = shown / secs;
    const target = this.want?.fps || this.info.video?.fps || 0;
    const s = {
      fps, decoded: decoded / secs, blended: false, dropped,
      // 解出來卻沒顯示的張數：跟 canvasSlow 看的「decoded 比顯示多多少」一致
      behind: Math.max(0, Math.round(decoded - shown)),
      undecoded: 0, stalls: 0, target,
      wsKbps: 0, decodeMs: this.directKind === 'mse' ? 0 : this.info.rtc?.decodeMs || 0, accel: 0, source: this.directKind === 'mse' ? 'mse' : 'rtc', direct: true, directKind: this.directKind,
      drawMs: 0, drawMax: 0, w: this.info.w || v.videoWidth || 0, h: this.info.h || v.videoHeight || 0,
    };
    this.directStatAt = performance.now();
    this.worker?.postMessage({ k: 'directStats', s, secs });
  }

  /** 現在的格式走 MediaSource 有沒有機會（還沒拿到格式時先看瀏覽器收不收常見型別） */
  #mseCandidateNow() {
    if (this.motion || !this.video || this.directBroken || this.mseBroken || settings.transport === 'rtc') return false;
    const codec = codecName(this.info.video?.codec || '');
    const list = codec && codec !== this.info.video?.codec ? [codec] : this.want?.codecs?.length ? this.want.codecs : ['h264', 'hevc'];
    return mseCodecs(list, self).length > 0;
  }

  /**
   * 直接播在這一場不行（RTC 掉、video 出錯、一直沒有第一張）：忘掉或這次改用畫布，不重新配對。
   * WebRTC 直接播失敗、MediaSource 還沒試過時先改走 MediaSource 一次（只走 WebSocket 的網路就是這種情形）；
   * MediaSource 再失敗就退回畫布，這一場兩種都不再試。
   */
  #directFail(why, forget = false) {
    this.#clearDirectWait();
    if (this.closed || this.display !== 'direct' || this.downgrading) return;
    if (this.directKind !== 'mse' && !this.rtcDirectBroken && this.#mseCandidateNow()) {
      this.rtcDirectBroken = true;
      this.directForgetPending = forget;
      this.directWatch.reset();
      this.note(`display direct fail ${why} -> mse`);
      this.downgrading = true;
      this.restart().catch(() => {
        this.downgrading = false;
      });
      return;
    }
    this.directBroken = true;
    if (this.directKind === 'mse') this.mseBroken = true;
    this.preferDirect = false;
    if (forget || this.directForgetPending || !this.directEverShown) forgetDirect();
    this.directForgetPending = false;
    this.directWatch.reset();
    this.note(`display direct fail ${why}`);
    this.downgrading = true;
    this.restart().catch(() => {
      this.downgrading = false;
    });
  }

  /** 改用 <video> 直接播並重連；記住這台裝置，已經自動降過的還原 */
  #goDirect(s, why) {
    this.preferDirect = true;
    // 畫布這段試過 WebRTC、畫面卻還是從 WebSocket 來：這條線路走不通，不要先卡幾秒等它再失敗一次
    if (this.want?.rtc && s.source === 'ws' && this.rtc.pc?.connectionState !== 'connected' && this.#mseCandidateNow()) this.rtcDirectBroken = true;
    rememberDirect();
    this.directWatch.reset();
    this.downgrading = true;
    const restored = this.auto.fps || this.auto.area;
    if (restored) {
      // 已經自動降過張數或大小：換直接播時還原再試，不必沿用畫布撐不住的降階
      this.note(`display direct restore fps=${this.auto.fps || 0} area=${this.auto.area || 0}`);
      this.auto = { fps: 0, area: 0 };
      rememberFit(this.auto);
    }
    this.note(`display direct switch why=${why} shown=${Math.round(s.fps || 0)} decoded=${Math.round(s.decoded || 0)} turns=${Math.round(s.turns || 0)} hz=${Math.round(s.hz || 0)} target=${Math.round(s.target || 0)} undecoded=${Math.round(s.undecoded || 0)} restored=${restored ? 1 : 0}`);
    this.restart().catch(() => {
      this.downgrading = false;
    });
  }

  /** 這一秒一直解不動或畫不完：降一階再連；強裝置不會觸發 */
  #quality(s) {
    if (this.closed || this.hidden || this.downgrading || this.recovering || this.linkState !== 'open' || !this.want) return;
    // 畫布連續幾秒轉不動、解碼有產出：先換直接播，趕在 QualityWatch 降張數之前；強的裝置不會觸發
    if (this.display === 'canvas' && this.canDirect && !this.want.motion) {
      if (this.directWatch.feed(s)) {
        this.#goDirect(s, 'loop');
        return;
      }
    } else this.directWatch.reset();
    this.loop.feed(s);
    // 要換格式、降張數或降大小之前先看是不是網頁自己畫不動：那樣降了也沒用，先換直接播
    const pageSlow = this.display === 'canvas' && this.canDirect && !this.want.motion && this.loop.slow();
    const codec = codecName(this.info.video?.codec || '');
    const stuck = this.decodeWatch.feed(s, codec === 'av1' && av1OnCpu());
    if (stuck) {
      if (pageSlow) {
        this.#goDirect(s, 'decode');
        return;
      }
      // 超過 60 張時換過一種還是解不完，就是張數太多，不是格式的關係：直接降到 60，不要每種都重連一次
      if ((codec === 'av1' || codec === 'hevc') && !this.exclude.includes(codec) && !(this.swapped && this.want.shownFps > 60)) {
        this.downgrading = true;
        this.#slowCodec(codec).catch(() => {
          this.downgrading = false;
          this.recovering = false;
        });
        return;
      }
    }
    // 沒有別的格式可換、又要超過 60 張：解不完時一直等關鍵幀，剩不到 30 張。馬上降到 60，不必等「畫不完」連續好幾秒
    const tooMany = stuck && !this.want.motion && this.want.shownFps > 60;
    if (!this.quality.feed(s) && !tooMany) return;
    if (pageSlow) {
      this.#goDirect(s, 'quality');
      return;
    }
    const cur = this.want;
    const step = qualityStep(cur.motion, cur.shownFps, cur.w * cur.h);
    if (!step) return;
    this.downgrading = true;
    if (step.fps) {
      this.auto.fps = step.fps;
      this.note(`quality down fps=${step.fps} was=${cur.shownFps}`);
      if (stuck && this.swapped) {
        // 慢的是張數，換掉的那種沒有問題：張數降了就可以再用（真的不行會再換一次）
        this.exclude = this.exclude.filter((c) => c !== this.swapped);
        this.swapped = '';
      }
    } else {
      this.auto.area = step.area;
      this.note(`quality down size=${step.area} was=${cur.w}x${cur.h}`);
    }
    this.auto.codec = codec;
    rememberFit(this.auto);
    this.restart().catch(() => {
      this.downgrading = false;
    });
  }

  /** 要在使用者手勢裡呼叫（聲音）。傳回 false＝這個瀏覽器不能解碼 */
  async start(app, takeover) {
    this.app = app;
    const audioPort = this.audio.open(); // 先呼叫再 await，手勢才還有效
    const worker = this.#spawn(); // 要先問它開不開得了影像軌
    await hzReady();
    const start = await this.#params(takeover);
    if (this.closed) return true;
    if (!start) {
      this.audio.close();
      this.worker = null;
      worker.terminate();
      return false;
    }
    const port = await audioPort;
    if (this.closed) return true;
    if (this.audio.failed) this.on.noAudio();
    const direct = !!this.want?.direct;
    const directKind = direct ? this.want.directKind || 'rtc' : '';
    this.display = direct ? 'direct' : 'canvas';
    this.directKind = directKind;
    this.rtc.direct = directKind === 'rtc';
    if (directKind === 'rtc') {
      if (this.rtc.mode === '0') this.rtc.mode = '1';
      this.rtcReady = true;
    }
    this.#showSurface('canvas');
    let canvas;
    if (!direct) {
      canvas = this.canvas.transferControlToOffscreen();
      this.boundCanvas = this.canvas;
    }
    this.motion = start.motion;
    this.entry = start.kbps;
    const transfer = [];
    if (canvas) transfer.push(canvas);
    if (port) transfer.push(port);
    worker.postMessage({ k: 'init', url: wsUrl(), start, canvas, direct, directKind, audioPort: port }, transfer);
    worker.postMessage({ k: 'audioOn', on: this.audio.running });
    if (directKind === 'mse') this.#attachMse();
    if (direct) this.#armDirectWait();
    log(`start ${start.w}x${start.h}@${start.fps} kbps=${start.kbps} codecs=${start.codecs} transport=${start.transport} display=${this.display}`);
    const chrome = /Chrome\/(\d+)/.exec(navigator.userAgent)?.[1] || '0';
    // 同一個問題在不同 iOS 版本結果不同（18 起 worker 才有影像軌處理器），要看得出是哪一版
    const safari = chrome === '0' && /Version\/([\d.]+).* Safari\//.exec(navigator.userAgent)?.[1];
    const m = metrics();
    this.#note(`chrome=${chrome}${safari ? ` safari=${safari}` : ''} view=${m.iw}x${m.ih} screen=${m.sw}x${m.sh} bar=${barVisible(m) ? 1 : 0} cores=${navigator.hardwareConcurrency || 0} memory=${navigator.deviceMemory || 0} visits=${visits()}`
      + ` codecs=${start.codecs.join('+')} rtc=${this.rtc.mode} display=${this.display}`);
    this.trace.begin();
    this.workerTimer = setTimeout(() => {
      if (this.workerUp || this.closed) return;
      log('worker did not start');
      this.on.end({ code: 'error', msg: '' });
    }, WORKER_WAIT_MS);
    return true;
  }

  #spawn() {
    const warm = warmWorker;
    warmWorker = null;
    warmPending = false;
    if (warm && !warm.dead) {
      const worker = (this.worker = warm.worker);
      if (warm.caps) {
        this.caps = warm.caps;
        this.workerUp = true;
      }
      this.workerHz = warm.hz || 0;
      this.#pace();
      this.mode = this.#rtcMode();
      worker.onmessage = (e) => this.fromWorker(e.data);
      worker.onerror = (e) => {
        log('worker error ' + e.message);
        this.#note('worker error');
        this.on.end({ code: 'error', msg: '' });
      };
      return worker;
    }
    const worker = (this.worker = new Worker(new URL('stream-worker.js', import.meta.url), { type: 'module' }));
    this.mode = this.#rtcMode();
    worker.onmessage = (e) => this.fromWorker(e.data);
    worker.onerror = (e) => {
      log('worker error ' + e.message);
      this.#note('worker error');
      this.on.end({ code: 'error', msg: '' });
    };
    return worker;
  }

  /** worker 一秒畫不到螢幕那麼多次的瀏覽器（Linux 的 Firefox 固定 60 次）：由這裡送節拍過去，見 VideoPipe.pace */
  #pace() {
    if (this.pacing || !needsPacing(measuredHz(), this.workerHz)) return;
    this.pacing = true;
    this.note(`page paces the picture, screen=${measuredHz()} worker=${this.workerHz}`);
    const step = (t) => {
      if (this.closed) return;
      this.worker?.postMessage({ k: 'pace', at: performance.timeOrigin + t });
      requestAnimationFrame(step);
    };
    requestAnimationFrame(step);
  }

  /** 換設定後重新連線。takeover 只有使用者剛按了「接手」才帶，不沿用上一次的 */
  async restart(takeover) {
    this.#clearDirectWait();
    const oldMotion = this.motion;
    const start = await this.#params(takeover);
    if (this.closed) return;
    this.recovering = false;
    if (!start) {
      this.downgrading = false;
      this.#giveUp(true);
      return;
    }
    const direct = !!this.want?.direct;
    const directKind = direct ? this.want.directKind || 'rtc' : '';
    clearTimeout(this.pictureTimer);
    this.rtc.close();
    if (this.display === 'direct') this.#detachDirect();
    this.display = direct ? 'direct' : 'canvas';
    this.directKind = directKind;
    this.rtc.direct = directKind === 'rtc';
    if (directKind === 'rtc') {
      if (this.rtc.mode === '0') this.rtc.mode = '1';
      this.rtcReady = true;
    } else if (directKind === 'mse') {
      this.rtcReady = false; // 影像走 WebSocket，閘道不會送 WebRTC 的畫面軌來
    }
    this.rtc.refuse = false;
    this.viaDirect = false;
    this.#release();
    this.info.video = null;
    // 畫布一旦用過 2D 就拿不到 WebGL（反過來也是），交給 worker 之後也收不回來：補幀開或關都要換一張新的。
    // 解析度變了也要重量一次這張顯示卡趕不趕得上，所以有補幀時每次都換
    let canvas;
    if (!direct) {
      if (start.motion || oldMotion) {
        const fresh = this.canvas.cloneNode();
        this.canvas.replaceWith(fresh);
        this.canvas = fresh;
        this.boundCanvas = fresh;
        canvas = fresh.transferControlToOffscreen();
      } else if (!this.boundCanvas) {
        canvas = this.canvas.transferControlToOffscreen();
        this.boundCanvas = this.canvas;
      }
    }
    this.display = direct ? 'direct' : 'canvas';
    this.motion = start.motion;
    this.entry = start.kbps;
    this.worker.postMessage({ k: 'restart', start, direct, directKind, canvas }, canvas ? [canvas] : []);
    if (directKind === 'mse') this.#attachMse();
    if (direct) this.#armDirectWait();
    this.quality.reset();
    this.decodeWatch.reset();
    this.directWatch.reset();
    this.downgrading = false;
    log(`restart ${start.w}x${start.h}@${start.fps} kbps=${start.kbps} codecs=${start.codecs} display=${this.display}`);
  }

  /** 螢幕的大小跟開場時想的不一樣（視窗搬到另一個螢幕、開場時算不準）：換成對的。傳回有沒有換 */
  refit() {
    if (!this.worker || !this.size || this.closed) return false;
    const { w, h } = streamSize();
    if (w === this.size.w && h === this.size.h) return false;
    this.#note(`refit ${this.size.w}x${this.size.h} to ${w}x${h}`);
    this.restart();
    return true;
  }

  /** 使用者按了重試，或改了設定：之前降過的解析度、停用過的補幀都重新試 */
  again() {
    this.linkState = 'none';
    this.exclude = [];
    this.swapped = '';
    this.recovery = new DecodeRecovery();
    this.blendOff = '';
    this.blendHalved = false;
    this.canvasLost = false;
    this.noMotionRtp = false;
    this.auto = { fps: 0, area: 0 };
    rememberFit(this.auto);
    this.downgrading = false;
    this.directBroken = false;
    this.rtcDirectBroken = false;
    this.mseBroken = false;
    this.quality.reset();
    this.decodeWatch.reset();
    this.directWatch.reset();
    return this.restart();
  }

  /** §REVIEW-1223 R4 M4：解碼器全部失敗。以前 H.264 會無限重來、其他格式會停在「正在連線」；現在一步一步退，最後一定有結果 */
  async #failed(name) {
    if (this.recovering || this.closed || this.waiting === 'last') return;
    this.recovering = true;
    const { w, h } = this.info.video || this.size;
    // 已經說不要的格式又失敗一次，或主機沒有剩下的那幾種：再換格式也沒有用
    const others = !this.exclude.includes(name) && (await this.#others(name)).length > 0;
    const step = this.recovery.next(others, w * h, performance.now());
    if (this.closed) return;
    this.note(`codec failed ${name} next=${step}`);
    if (step === 'wait' || step === 'stop') {
      this.recovering = false;
      if (step === 'stop' || this.linkState !== 'open') this.#giveUp();
      else {
        this.on.renew();
        this.#await(LAST_CHANCE_MS, 'last');
      }
      return;
    }
    if (step === 'codec') {
      this.exclude.push(name);
      this.on.fatal(name);
    } else {
      this.exclude = [];
      this.swapped = '';
      this.on.smaller();
    }
    this.restart();
  }

  #others(name) {
    const { w, h } = this.info.video || this.size;
    const fps = this.motion ? Math.max(30, Math.floor(wantFps() / 2)) : wantFps();
    return this.#codecPick(w, h, fps, [name], !!this.want?.direct && w * h > HD_AREA);
  }

  /** 等畫面出來；時間到還沒有就停下來，讓使用者選 */
  #await(ms, why) {
    clearTimeout(this.pictureTimer);
    this.waiting = why;
    this.pictureTimer = setTimeout(() => {
      // 分頁在背景時瀏覽器不解碼，不能算；其實已經有畫面的也不可以停
      if (document.hidden || this.info.local.fps > 0) this.#await(ms, why);
      else this.#giveUp();
    }, ms);
  }

  #gotPicture() {
    clearTimeout(this.pictureTimer);
    this.waiting = '';
  }

  #giveUp(failed) {
    if (this.closed || this.linkState === 'stopped') return;
    if (this.display === 'direct' && !this.directEverShown) {
      forgetDirect(); // 記住要用直接播卻一直沒有畫面：下次先回畫布，不要每場都黑著等
      this.directBroken = true;
      if (this.directKind === 'mse') this.mseBroken = true;
    }
    this.#gotPicture();
    this.note('gave up: no picture');
    this.rtc.close();
    this.dropTyping();
    this.linkState = 'stopped';
    this.exclude = [];
    this.swapped = '';
    this.downgrading = false;
    this.quality.reset();
    this.decodeWatch.reset();
    // 解碼器沒有出過錯就是一直沒有收到畫面。裡面會先送全部放開
    this.on.giveUp(failed || this.recovery.tried ? 'decodeFail' : 'err_no_video');
    this.#release();
    this.worker?.postMessage({ k: 'halt' });
  }

  /**
   * 補幀太慢先降一階再補，只試一次：照 qualityStep 走既有的 auto 機制（張數降得動就降張數，
   * 主機至少送 30 張降不動的那一階就降大小），多一次重新連線。降過了或沒有下一階就回 false 照常停用並記下
   */
  #slowStep() {
    if (!this.motion || this.blendOff || this.blendHalved || !this.want) return false;
    const step = qualityStep(true, this.want.shownFps, this.want.w * this.want.h);
    if (!step) return false;
    this.blendHalved = true;
    if (step.fps) {
      this.auto.fps = step.fps;
      this.note(`blend slow down fps=${step.fps} was=${this.want.shownFps}`);
    } else {
      this.auto.area = step.area;
      this.note(`blend slow down size=${step.area} was=${this.want.w}x${this.want.h}`);
    }
    this.auto.codec = codecName(this.info.video?.codec || '');
    rememberFit(this.auto);
    this.restart();
    return true;
  }

  /** 補幀補不出來：主機改送完整的張數。張數在開始串流時就決定，所以要重新連線 */
  #stopBlend(why) {
    if (!this.motion || this.blendOff) return;
    if (why === 'data' && this.rtpMotion && !this.noMotionRtp) {
      // 影像 transform 掛上了卻一直沒讀到向量：下一次不宣告，讓閘道退回 DataChannel 再試一次（還是要補幀）
      this.noMotionRtp = true;
      this.note('retry blend over DataChannel');
      this.restart();
      return;
    }
    this.note('blend stopped ' + why);
    this.blendOff = why;
    this.on.blendOff(why);
    this.restart();
  }

  fromWorker(d) {
    if (this.closed) return;
    switch (d.k) {
      case 'msg': this.#message(d.m); break;
      case 'link':
        // WebSocket 斷了，閘道那邊的 WebRTC 也跟著結束；留著只會讓畫面停在最後一張
        this.linkState = d.state;
        this.quality.reset();
        this.decodeWatch.reset();
        if (d.state === 'waiting') {
          this.#gotPicture(); // 斷線有自己的提示與期限
          this.viaDirect = false;
          this.dropTyping();
          this.rtc.close();
          if (this.display === 'direct' && this.directKind === 'mse') this.#detachDirect();
          this.early = [];
          clearTimeout(this.earlyTimer);
          this.earlyTimer = 0;
          this.#release();
        }
        this.on.link(d.state, d.attempt);
        this.trace.mark('link-' + d.state);
        break;
      case 'first':
        if (this.display !== 'direct') this.#showSurface('canvas');
        this.#gotPicture();
        this.#startRtc();
        this.on.first();
        break;
      case 'size':
        this.info.w = d.w;
        this.info.h = d.h;
        this.on.size(d.w, d.h);
        break;
      case 'stats': {
        this.info.local = d;
        this.heardAt = performance.now();
        this.on.stats(this.info);
        // WebRTC 由瀏覽器解碼，來不及解的張數只有 receiver 統計看得到；每秒取一次加進 behind，也算進 undecoded 給換格式判斷用
        const rtcBehind = this.rtc.takeBehind();
        const s = d.source === 'rtc' && !this.hidden ? { ...d, behind: Math.max(0, d.behind || 0) + rtcBehind, undecoded: (d.undecoded || 0) + rtcBehind } : d;
        this.#quality(s);
        break;
      }
      case 'fatal':
        if (this.info.video) this.#failed(codecName(d.codec)); // 沒有的話是重新連線之前的那一個說的
        break;
      case 'blendOff':
        // 太慢先降一階再補一次（#slowStep），那次不記；真的停用才記起來（連同當時的格式），不然每次開始都要白白重新連線一次。
        // 向量是主機的事（data），下次可能就有了，不記
        if (d.why === 'slow' && this.#slowStep()) break;
        if (this.motion && !this.blendOff && d.why !== 'data') blockBlend(d.why, { ...this.info.video, codec: codecName(this.info.video?.codec || '') });
        this.#stopBlend(d.why);
        break;
      case 'noRtpTime':
        this.note('rtc frames have no rtp time');
        this.noRtpTime = this.rtc.refuse = true;
        this.rtc.close();
        break;
      case 'noAudio': this.on.noAudio(); break;
      case 'canvasLost':
        this.note('canvas lost');
        // 又來一次就不補幀了，2D 的畫布瀏覽器會自己救回來
        if (this.canvasLost) {
          this.#stopBlend('gl');
          break;
        }
        this.canvasLost = true;
        this.on.renew();
        this.restart();
        break;
      case 'caps':
        this.workerUp = true;
        this.caps = d.caps;
        clearTimeout(this.capsTimer);
        this.capsTimer = 0;
        this.gotCaps?.(d.caps);
        break;
      case 'hz':
        this.workerHz = d.hz;
        this.#pace();
        break;
      case 'mseFrame': {
        if (this.display !== 'direct' || this.directKind !== 'mse' || !this.video) break;
        if (!this.mse) this.#attachMse();
        const p = parseVideo(new Uint8Array(d.b));
        if (!p || !this.mse) break;
        const c = d.config || this.info.video || {};
        this.mse.packet({
          data: p.data, key: p.key, ptsUs: p.ptsUs, frameNo: p.frame,
          codec: c.codec, w: c.w, h: c.h, fps: c.fps || this.want?.fps,
        });
        break;
      }
      case 'trackFail': this.rtc.trackFailed(d.id, d.why); break;
      case 'quiet': this.on.quiet(d.on); break;
      case 'event': log(d.e); break;
      case 'unsent': this.trace.keep(d.list); break;
    }
  }

  #message(m) {
    switch (m.t) {
      case 'stage':
        if (m.s === 'streaming') this.#await(PICTURE_WAIT_MS, 'first');
        this.on.stage(m.s);
        break;
      case 'video':
        this.info.video = m;
        this.on.video(m);
        break;
      case 'offer':
      case 'ice':
        if (this.rtcReady) this.#rtcMessage(m);
        else {
          this.early = bufferEarly(this.early, m);
          this.earlyTimer ||= setTimeout(() => this.#startRtc(), RTC_WAIT_MS);
        }
        break;
      case 'rtcoff':
        // 閘道已經收掉那條。等瀏覽器自己發現要半分鐘，這段時間兩個解碼器會同時佔著顯示卡
        this.early = [];
        clearTimeout(this.earlyTimer);
        this.earlyTimer = 0;
        if (this.rtc.pc && this.rtc.pc.connectionState !== 'connected') this.#note(`rtc not connected ${this.rtc.candidates}`);
        this.rtc.close();
        if (this.display === 'direct' && this.directKind !== 'mse') this.#directFail('rtc closed');
        break;
      case 'stats':
        this.info.server = m;
        if (settings.auto) this.#remember(m.keep ?? m.rate, m.via === 'rtc'); // 舊的閘道沒有 keep
        break;
      case 'pong':
        if (m.id === this.fence) this.#passed();
        break;
      case 'rumble': this.on.rumble(m.pad | 0, m.lo | 0, m.hi | 0); break;
      case 'cursor': this.on.cursor(m.s); break;
      case 'cshape': this.on.cshape?.(m); break; // §CLIENT-CURSOR：舊閘道沒有這兩則，頁面就一直用主機畫的游標
      case 'cstate': this.on.cstate?.(m); break;
      case 'creset': this.on.creset?.(); break;
      case 'end':
        log('end ' + m.code);
        this.#gotPicture();
        // 換過去的格式主機不會編：不是使用者的主機有問題，接著試下一步
        if (m.msg === 'no_common_codec' && this.exclude.length && this.linkState !== 'stopped') {
          this.linkState = 'ended';
          this.#failed(this.exclude.at(-1));
          break;
        }
        this.on.end(m);
        break;
    }
  }

  /**
   * 瀏覽器第一次建立 WebRTC 連線時會去問顯示卡支援哪些編解碼，這兩三秒解碼器動不了，開場就停在「等待第一個畫面」。
   * 所以先讓 WebSocket 的第一張畫面出來，再處理閘道送來的 offer；一直沒有畫面時也不無限等。
   */
  #startRtc() {
    clearTimeout(this.earlyTimer);
    this.earlyTimer = 0;
    if (this.closed || this.rtcReady || this.directKind === 'mse') return;
    this.rtcReady = true;
    for (const m of this.early.splice(0)) this.#rtcMessage(m);
  }

  #rtcMessage(m) {
    if (m.t === 'offer') this.rtc.offer(m.sdp);
    else this.rtc.ice(m);
  }

  json(m) {
    this.worker?.postMessage({ k: 'json', m });
  }

  /**
   * 輸入文字。文字走 WebSocket、按鍵走 DataChannel，兩條不保證先後：緊接著按的 Enter 會比文字先到，
   * 變成送出空白。所以文字後面跟一個 ping，收到 pong（閘道依序處理完）之前先扣住其他可靠的輸入。
   * 不改成「按鍵也暫時走 WebSocket」，因為換路的那一刻按下與放開可能顛倒，鍵就卡住了。
   * @param {string | string[]} s 分成幾則的要一次給：中間不可以插進別的
   */
  text(s) {
    if (this.held) {
      this.held.push({ s });
      return;
    }
    const left = this.directAt + DIRECT_MS - performance.now();
    if (left > 0) {
      this.#hold(left);
      this.held.push({ s });
      return;
    }
    for (const p of [s].flat()) this.json({ t: 'text', s: p });
    if (this.rtc.connected) this.#hold(0); // 都走 WebSocket 的話順序本來就對
  }

  /** §REVIEW-1223 R4 M7：剪貼簿的文字，分段依序送。傳回 false＝太長，什麼都沒送 */
  type(s) {
    const parts = splitText(s);
    if (parts?.length) this.text(parts);
    return !!parts;
  }

  /** 還沒送出去的文字不送了 */
  dropTyping() {
    if (this.held) this.held = this.held.filter((x) => x.s === undefined);
  }

  /** 先扣住可靠的輸入，直到閘道處理完前面在 WebSocket 上的東西，而且至少過了 ms */
  #hold(ms) {
    this.held = [];
    this.viaDirect = this.rtc.connected; // 放行之後不必再等一次
    this.fenceEnd = performance.now() + ms;
    this.json({ t: 'ping', id: --this.fence });
    clearTimeout(this.fenceTimer);
    this.fenceTimer = setTimeout(() => this.#release(), Math.max(ms, FENCE_MS));
  }

  #passed() {
    const left = this.fenceEnd - performance.now();
    if (left <= 0) this.#release();
    else {
      clearTimeout(this.fenceTimer);
      this.fenceTimer = setTimeout(() => this.#release(), left);
    }
  }

  /**
   * §REVIEW-1223 R4 L3：輸入改走 DataChannel 的那一刻，前面按下的還在 WebSocket 上，這時放開走直連會先到，閘道沒看過那個鍵就略過，
   * 晚到的按下便一直按著。所以換路也用同一個辦法等。
   */
  #direct() {
    if (!this.viaDirect && !this.held && this.rtc.connected) this.#hold(0);
  }

  #release() {
    clearTimeout(this.fenceTimer);
    const q = this.held;
    this.held = null;
    while (q?.length) {
      const x = q.shift();
      if (x.s === undefined) this.input(x, false);
      else this.text(x.s);
      if (this.held) {
        this.held.push(...q); // 後面的改等這一個
        return;
      }
    }
  }

  /** 輸入：WebRTC 接通就走 DataChannel，否則走 WebSocket */
  input(b, move) {
    if (!move) this.#direct();
    if (this.held && !move) {
      this.held.push(b);
      return;
    }
    if (this.rtc.send(b, move)) {
      if (!move) this.directAt = performance.now();
      return;
    }
    if (!move) this.viaDirect = false;
    this.worker?.postMessage({ k: move ? 'move' : 'in', b }, [b]);
  }

  setHidden(on) {
    this.hidden = on;
    this.mse?.setHidden(on);
    this.quality.reset();
    this.decodeWatch.reset();
    this.directWatch.reset();
    this.rtc.resetBehind();
    if (!on && this.display === 'direct' && this.video) {
      this.directStatAt = 0; // 回到前景重新量，不要把在背景的時間算進去
      try {
        const p = this.video.play?.();
        if (p && typeof p.catch === 'function') p.catch(() => {});
      } catch {
        // 沒有 play 就由既有的播放繼續
      }
    }
    this.worker?.postMessage({ k: 'hidden', on });
  }

  retryNow() {
    this.worker?.postMessage({ k: 'retry' });
  }

  close(quit) {
    if (this.closed) return;
    this.closed = true;
    this.trace.end();
    clearTimeout(this.workerTimer);
    clearTimeout(this.earlyTimer);
    clearTimeout(this.capsTimer);
    clearTimeout(this.pictureTimer);
    this.#clearDirectWait();
    this.capsTimer = 0;
    this.earlyTimer = 0;
    this.early.length = 0;
    this.dropTyping();
    this.#detachDirect();
    if (this.video) {
      if (this.video.removeEventListener && this.directHandlers) {
        for (const [k, f] of Object.entries(this.directHandlers)) this.video.removeEventListener(k, f);
      }
      this.directHandlers = null;
      try {
        this.video.pause?.();
        if ('srcObject' in this.video) this.video.srcObject = null;
        else if ('mozSrcObject' in this.video) this.video.mozSrcObject = null;
      } catch {
        // 已經收掉了
      }
      this.video.hidden = true;
    }
    this.rtc.close();
    this.#release();
    this.audio.close();
    const w = this.worker;
    this.worker = null;
    if (w) {
      w.onmessage = null;
      w.onerror = null;
      w.postMessage({ k: 'bye', quit });
      setTimeout(() => w.terminate(), 1500);
    }
  }
}
