// WebRTC 那條路。offer 由閘道送來，這裡只負責回應；接不通不算錯誤，畫面本來就先走 WSS。

const ICE_SERVERS = [{ urls: ['stun:stun.cloudflare.com:3478', 'stun:stun.l.google.com:19302'] }];

export const rtcSupported = () =>
  typeof RTCPeerConnection !== 'undefined' && typeof MediaStreamTrackProcessor !== 'undefined';

export class Rtc {
  /** @param {{send: (m: object) => void, onReadable: (s: ReadableStream) => void, onAudio: (b: ArrayBuffer) => void,
   *           onStats: (s: object) => void, onEvent: (e: string) => void, onStep: (s: string) => void}} cb */
  constructor(cb) {
    this.cb = cb;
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
    if (!rtcSupported()) return;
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
      if (pc !== this.pc || e.track.kind !== 'video') return;
      try {
        // 緩衝由編碼端與遊戲節奏決定就好，瀏覽器預設會為了平順多壓幾十毫秒
        e.receiver.jitterBufferTarget = 0;
      } catch {
        // 舊版沒有這個屬性
      }
      this.cb.onStep('rtc-track');
      const { readable } = new MediaStreamTrackProcessor({ track: e.track, maxBufferSize: 1 });
      this.cb.onReadable(readable);
      this.#watch(pc, e.receiver);
    };
    pc.ondatachannel = (e) => {
      if (pc !== this.pc) return;
      const ch = e.channel;
      ch.binaryType = 'arraybuffer';
      if (ch.label === 'audio') ch.onmessage = (m) => this.cb.onAudio(m.data);
      else if (ch.label === 'input') this.input = ch;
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
      for (const c of this.pending.splice(0)) await pc.addIceCandidate(c).catch(() => {});
      const answer = await pc.createAnswer();
      await pc.setLocalDescription(answer);
      if (pc !== this.pc) return;
      this.cb.send({ t: 'answer', sdp: pc.localDescription.sdp });
      this.cb.onStep('rtc-answered');
    } catch (e) {
      if (pc === this.pc) {
        this.cb.onEvent('rtc offer-failed ' + (e && e.name));
        this.close();
      }
    }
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
      const got = inb.packetsReceived - p.packetsReceived;
      const lost = inb.packetsLost - p.packetsLost;
      const emitted = inb.jitterBufferEmittedCount - p.jitterBufferEmittedCount;
      const secs = (inb.timestamp - p.timestamp) / 1000;
      this.cb.onStats({
        loss: got + lost > 0 ? Math.max(0, Math.round((lost * 1000) / (got + lost))) : 0,
        rtt: Math.round(rtt),
        jb: emitted > 0 ? Math.round(((inb.jitterBufferDelay - p.jitterBufferDelay) * 1000) / emitted) : 0,
        kbps: secs > 0 ? ((inb.bytesReceived - p.bytesReceived) * 8) / 1000 / secs : 0,
        decodeMs: inb.framesDecoded > p.framesDecoded
          ? ((inb.totalDecodeTime - p.totalDecodeTime) * 1000) / (inb.framesDecoded - p.framesDecoded) : 0,
      });
    }, 250);
  }

  close() {
    clearInterval(this.timer);
    const pc = this.pc;
    this.pc = this.input = this.move = null;
    this.pending = [];
    if (pc) {
      pc.onicecandidate = pc.ontrack = pc.ondatachannel = pc.onconnectionstatechange = null;
      this.cb.onStep('rtc-close');
      pc.close();
      this.cb.onStep('rtc-closed');
    }
  }
}
