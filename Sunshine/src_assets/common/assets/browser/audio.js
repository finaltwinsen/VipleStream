// AudioContext 的生命週期。瀏覽器只准在使用者點過之後出聲，車機還會在來電、
// 切換音源時把它暫停而且不自動恢復，所以要一直盯著 state。

import { within } from './within.js';

const LOAD_MS = 5000;

// 清單頁閒置時先建好 AudioContext 並把 AudioWorklet 模組載完、註冊好；建立 AudioContext 與 addModule 第一次要幾百毫秒。
// 使用者按下遊戲時沿用這一個，context 仍在使用者點擊的手勢裡才 resume。
let warm = null;

export function prewarmAudio() {
  if (warm) return !!warm.ctx;
  if (typeof AudioContext === 'undefined' || typeof AudioWorkletNode === 'undefined') return false;
  try {
    const ctx = new AudioContext({ sampleRate: 48000, latencyHint: 'interactive' });
    if (!ctx.audioWorklet?.addModule) {
      ctx.close().catch(() => {});
      return false;
    }
    const worklet = ctx.audioWorklet.addModule(new URL('audio-worklet.js', import.meta.url));
    worklet.catch(() => {});
    warm = { ctx, worklet };
    // 使用者剛點過頁面時，新的 AudioContext 會直接開始跑，佔住喇叭（車機可能因此停掉音樂）。真的開始串流才讓它出聲
    ctx.suspend().catch(() => {});
    return true;
  } catch {
    warm = null;
    return false;
  }
}

export function resumeAudio() {
  if (warm?.ctx.state !== 'running') warm?.ctx.resume().catch(() => {});
}

/** 按了遊戲又取消：放開喇叭，車機的音樂才回得來 */
export function suspendAudio() {
  warm?.ctx.suspend().catch(() => {});
}

export function dropAudio() {
  warm?.ctx.close().catch(() => {});
  warm = null;
}

export class AudioOut {
  /** @param {(running: boolean) => void} onState */
  constructor(onState) {
    this.onState = onState;
    this.ctx = null;
    this.running = false;
    this.timer = 0;
    this.failed = false;
  }

  /** 要在使用者手勢的處理函式裡呼叫。傳回交給 worker 的那一端。 */
  async open() {
    if (typeof AudioContext === 'undefined' || typeof AudioWorkletNode === 'undefined') {
      this.failed = true;
      return null;
    }
    const kept = warm;
    warm = null;
    const ctx = kept ? kept.ctx : new AudioContext({ sampleRate: 48000, latencyHint: 'interactive' });
    this.ctx = ctx;
    this.ctx.onstatechange = () => this.#check();
    this.ctx.resume().catch(() => {});
    try {
      const load = () => ctx.audioWorklet.addModule(new URL('audio-worklet.js', import.meta.url));
      // 清單頁那次載入可能失敗（網路剛好斷、瀏覽器要先有點擊）：再載一次，不要整場沒聲音
      await within(kept ? kept.worklet.catch(load) : load(), LOAD_MS);
    } catch {
      this.failed = true;
      return null;
    }
    if (!this.ctx) return null;
    const node = new AudioWorkletNode(this.ctx, 'viple-ring', { numberOfInputs: 0, outputChannelCount: [2] });
    node.connect(this.ctx.destination);
    const ch = new MessageChannel();
    node.port.postMessage({ port: ch.port1 }, [ch.port1]);
    // 有些平台暫停時不發 statechange
    this.timer = setInterval(() => {
      if (this.ctx.state !== 'running') this.ctx.resume().catch(() => {});
      this.#check();
    }, 1000);
    return ch.port2;
  }

  #check() {
    const on = !!this.ctx && this.ctx.state === 'running';
    if (on === this.running) return;
    this.running = on;
    this.onState(on);
  }

  resume() {
    this.ctx?.resume().then(() => this.#check(), () => {});
  }

  close() {
    clearInterval(this.timer);
    const c = this.ctx;
    this.ctx = null;
    if (c) {
      c.onstatechange = null;
      c.close().catch(() => {});
    }
  }
}
