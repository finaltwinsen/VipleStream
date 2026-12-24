// AudioContext 的生命週期。瀏覽器只准在使用者點過之後出聲，車機還會在來電、
// 切換音源時把它暫停而且不自動恢復，所以要一直盯著 state。

import { within } from './within.js';

const LOAD_MS = 5000;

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
    this.ctx = new AudioContext({ sampleRate: 48000, latencyHint: 'interactive' });
    this.ctx.onstatechange = () => this.#check();
    this.ctx.resume().catch(() => {});
    try {
      await within(this.ctx.audioWorklet.addModule(new URL('audio-worklet.js', import.meta.url)), LOAD_MS);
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
