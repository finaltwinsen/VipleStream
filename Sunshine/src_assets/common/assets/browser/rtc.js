// WebRTC 那條路。offer 由閘道送來，這裡只負責回應；接不通不算錯誤，畫面本來就先走 WSS。

import { TRACK_BUFFER } from './playout.js';

const ICE_SERVERS = [{ urls: ['stun:stun.cloudflare.com:3478', 'stun:stun.l.google.com:19302'] }];

/**
 * 從 WebRTC 的影像軌拿到一張張畫面的地方：'1'＝這個執行緒（Chrome）；'worker'＝只有 worker 裡有
 * MediaStreamTrackProcessor，要把整條軌交過去（Safari 18 起，照 W3C 規格）；'0'＝都沒有，只能走 WebSocket。
 * @param {object} env 全域物件
 * @param {{track: boolean}|null} worker worker 回報自己有什麼
 */
export const rtcMode = (env, worker) => {
  if (!env.RTCPeerConnection) return '0';
  if (env.MediaStreamTrackProcessor) return '1';
  return worker?.track ? 'worker' : '0';
};

/** 緩衝由編碼端與遊戲節奏決定就好，瀏覽器預設會為了平順多壓幾十毫秒。兩個屬性都沒有的，靠閘道在封包裡帶的 playout-delay */
export function lowLatency(receiver) {
  try {
    if ('jitterBufferTarget' in receiver) receiver.jitterBufferTarget = 0;
    else if ('playoutDelayHint' in receiver) receiver.playoutDelayHint = 0;
  } catch {
    // 不收這個值就用預設的
  }
}

/** 兩次 inbound-rtp 之間的變化。每個瀏覽器給的欄位不一樣，缺的算 0，不可以讓 NaN 進到畫面與回報 */
export function statsDelta(p, s, rtt) {
  const d = (k) => (Number.isFinite(s[k] - p[k]) ? s[k] - p[k] : 0);
  const got = d('packetsReceived');
  const lost = d('packetsLost');
  const emitted = d('jitterBufferEmittedCount');
  const decoded = d('framesDecoded');
  const secs = d('timestamp') / 1000;
  return {
    loss: got + lost > 0 ? Math.max(0, Math.round((lost * 1000) / (got + lost))) : 0,
    rtt: Math.round(rtt) || 0,
    jb: emitted > 0 ? Math.round((d('jitterBufferDelay') * 1000) / emitted) : 0,
    kbps: secs > 0 ? (d('bytesReceived') * 8) / 1000 / secs : 0,
    decodeMs: decoded > 0 ? (d('totalDecodeTime') * 1000) / decoded : 0,
    // 給每 30 秒的那行紀錄：上面的是這 250 毫秒的，只看最後一次會碰巧漏掉
    frames: s.framesDecoded || 0, // 這條連線總共解出幾張
    got,
    lost,
    waited: d('jitterBufferDelay') * 1000,
    emitted,
  };
}

export class Rtc {
  /** @param {{send: (m: object) => void, onReadable: (s: ReadableStream) => void,
   *           onTrack: (t: MediaStreamTrack, id: number) => void, onTrackEnd: () => void, onInput: () => void, onAudio: (b: ArrayBuffer) => void,
   *           onSound: (r: RTCRtpReceiver) => void, onMotion?: (r: RTCRtpReceiver) => boolean,
   *           onStats: (s: object) => void, onEvent: (e: string) => void, onStep: (s: string) => void}} cb */
  constructor(cb) {
    this.cb = cb;
    this.mode = '0'; // 見 rtcMode()，由 session.js 問過 worker 之後填
    this.track = 0; // 交給 worker 的那條軌的編號，0＝沒有
    this.tracks = 0;
    this.videoMotion = false; // 這條連線的影像 receiver 掛上向量 transform 了
    this.motionReceiver = null;
    this.broken = false; // 軌交不過去：再試也一樣
    this.refuse = false; // 這次的設定用不到 WebRTC，由 session.js 決定
    this.pc = null;
    this.input = null;
    this.move = null;
    this.timer = 0;
    this.pending = [];
    this.prev = null;
    this.kinds = { me: {}, host: {} };
  }

  /** 接不通時兩邊各有哪幾種候選，只有種類與數量、沒有位址 */
  get candidates() {
    const s = (o) => Object.entries(o).map(([k, n]) => `${k}:${n}`).join(',') || 'none';
    return `mine=${s(this.kinds.me)} host=${s(this.kinds.host)}`;
  }

  #kind(side, c) {
    const k = /typ ([a-z]+)/.exec(c)?.[1];
    if (k) this.kinds[side][k] = (this.kinds[side][k] || 0) + 1;
  }

  async offer(sdp) {
    this.close();
    if (this.mode === '0' || this.broken || this.refuse) {
      this.#refuse();
      return;
    }
    this.cb.onStep('rtc-create');
    this.kinds = { me: {}, host: {} };
    for (const m of sdp.matchAll(/a=candidate[^\r\n]*/g)) this.#kind('host', m[0]);
    const pc = (this.pc = new RTCPeerConnection({ iceServers: ICE_SERVERS, bundlePolicy: 'max-bundle' }));
    pc.onicecandidate = (e) => {
      if (pc === this.pc && e.candidate && e.candidate.candidate) {
        this.#kind('me', e.candidate.candidate);
        this.cb.send({ t: 'ice', c: e.candidate.candidate, mid: e.candidate.sdpMid || '0' });
      }
    };
    pc.ontrack = (e) => {
      if (pc !== this.pc) return;
      if (e.track.kind === 'audio') this.cb.onSound?.(e.receiver);
      if (e.track.kind !== 'video') return;
      lowLatency(e.receiver);
      this.cb.onStep('rtc-track');
      // 在產 answer 之前先掛好影像的向量 transform；掛得上才在 answer 說讀得到，
      // 掛不上就不要說，閘道照舊把向量走 DataChannel。
      this.#attachMotion(e.receiver);
      if (this.mode === 'worker') {
        this.track = ++this.tracks;
        try {
          this.cb.onTrack(e.track, this.track);
        } catch (x) {
          this.trackFailed(this.track, x && x.name);
          return;
        }
      } else {
        const { readable } = new MediaStreamTrackProcessor({ track: e.track, maxBufferSize: TRACK_BUFFER });
        this.cb.onReadable(readable);
      }
      this.#watch(pc, e.receiver);
    };
    pc.ondatachannel = (e) => {
      if (pc !== this.pc) return;
      const ch = e.channel;
      ch.binaryType = 'arraybuffer';
      if (ch.label === 'audio') ch.onmessage = (m) => this.cb.onAudio(m.data);
      else if (ch.label === 'input') {
        this.input = ch;
        ch.onopen = () => this.cb.onInput();
      }
      else if (ch.label === 'move') this.move = ch;
    };
    pc.onconnectionstatechange = () => {
      if (pc !== this.pc) return;
      this.cb.onEvent('rtc ' + pc.connectionState);
      // disconnected 可能幾秒後自己好，留給 ICE；failed 才收掉，讓閘道退回 WSS
      if (pc.connectionState === 'failed' || pc.connectionState === 'closed') this.close();
    };
    try {
      this.cb.onStep('rtc-offer');
      await pc.setRemoteDescription({ type: 'offer', sdp });
      // ontrack 可能是下一個事件才到：這裡先從 receiver 清單掛好，answer 才不會漏了宣告
      this.#attachMotion(pc.getReceivers?.().find((r) => r.track?.kind === 'video'));
      for (const c of this.pending.splice(0)) await pc.addIceCandidate(c).catch(() => {});
      const answer = await pc.createAnswer();
      await pc.setLocalDescription(answer);
      if (pc !== this.pc) return;
      this.cb.send({ t: 'answer', sdp: pc.localDescription.sdp, ...(this.videoMotion ? { motionRtp: true } : {}) });
      this.cb.onStep('rtc-answered');
    } catch (e) {
      if (pc === this.pc) {
        this.cb.onEvent('rtc offer-failed ' + (e && e.name));
        this.close();
      }
    }
  }

  /** 同一個 receiver 只掛一次 transform；掛得上才回 true */
  #attachMotion(receiver) {
    if (!receiver || receiver === this.motionReceiver) return this.videoMotion;
    this.motionReceiver = receiver;
    try {
      this.videoMotion = this.cb.onMotion?.(receiver) === true;
    } catch {
      this.videoMotion = false;
    }
    return this.videoMotion;
  }

  /** 空的 answer＝這個瀏覽器不收，閘道這一場就不再試，不會每隔一陣子又連一次 */
  #refuse() {
    this.cb.send({ t: 'answer', sdp: '' });
  }

  /** worker 拿不到畫面：留在 WebSocket，畫面一直是它在出，不會中斷 */
  trackFailed(id, why) {
    if (!id || id !== this.track) return; // 已經換成別條或關掉了
    this.broken = true;
    this.cb.onEvent('rtc track-failed ' + (why || 'unknown'));
    this.#refuse();
    this.close();
  }

  ice(m) {
    this.#kind('host', m.c);
    const c = { candidate: m.c, sdpMid: m.mid ?? '0' };
    if (this.pc && this.pc.remoteDescription) this.pc.addIceCandidate(c).catch(() => {});
    else this.pending.push(c);
  }

  get connected() {
    return this.pc?.connectionState === 'connected' && this.input?.readyState === 'open';
  }

  /** 送得出去就傳回 true；不行就由呼叫端改走 WSS */
  send(buf, move) {
    if (this.pc?.connectionState !== 'connected') return false;
    const ch = move ? this.move : this.input;
    if (!ch || ch.readyState !== 'open') return false;
    if (move && ch.bufferedAmount > 8192) return true;
    ch.send(buf);
    return true;
  }

  #watch(pc, receiver) {
    clearInterval(this.timer);
    this.prev = null;
    this.timer = setInterval(async () => {
      const report = await receiver.getStats().catch(() => null);
      if (!report || pc !== this.pc) return;
      let inb = null;
      let rtt = 0;
      report.forEach((s) => {
        if (s.type === 'inbound-rtp' && s.kind === 'video') inb = s;
        if (s.type === 'candidate-pair' && s.nominated && s.currentRoundTripTime) rtt = s.currentRoundTripTime * 1000;
      });
      if (!inb) return;
      const p = this.prev;
      this.prev = inb;
      if (!p || p.id !== inb.id) return;
      this.cb.onStats(statsDelta(p, inb, rtt));
    }, 250);
  }

  close() {
    clearInterval(this.timer);
    const pc = this.pc;
    this.pc = this.input = this.move = null;
    this.videoMotion = false;
    this.motionReceiver = null;
    this.pending = [];
    if (this.track) {
      // 交出去的軌不會跟著 pc.close() 結束（WebKit 會為了 worker 那一份留著來源），要另外叫它停
      this.track = 0;
      this.cb.onTrackEnd();
    }
    if (pc) {
      pc.onicecandidate = pc.ontrack = pc.ondatachannel = pc.onconnectionstatechange = null;
      this.cb.onStep('rtc-close');
      pc.close();
      this.cb.onStep('rtc-closed');
    }
  }
}
