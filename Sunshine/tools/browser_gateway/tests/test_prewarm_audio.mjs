// 清單頁先暖好的聲音與 worker 在取消開場、取消配對時要放掉（audio.js、session.js）。
// 對應 TODO C 節「瀏覽器再訪與點遊戲」：按了遊戲又在提示裡取消，聲音不可以一直佔著喇叭；
// 取消配對後先準備好的 worker 與 AudioContext 都要收掉。瀏覽器的對象全部用假的：
//   node test_prewarm_audio.mjs
import assert from 'node:assert/strict';

const settle = async () => {
  for (let i = 0; i < 20; i++) await Promise.resolve();
};

// ── 假的瀏覽器 ──
const contexts = [];
class FakeAudioContext {
  constructor(opts) {
    this.opts = opts;
    this.state = 'running'; // 有些瀏覽器在建構當下就開始跑；prewarmAudio 要自己 suspend
    this.resumes = 0;
    this.suspends = 0;
    this.closes = 0;
    this.onstatechange = null;
    this.destination = {};
    this.audioWorklet = {
      addModule: (url) => {
        this.modules = (this.modules || []).concat(String(url));
        return Promise.resolve();
      },
    };
    contexts.push(this);
  }
  suspend() {
    this.suspends++;
    this.state = 'suspended';
    return Promise.resolve();
  }
  resume() {
    this.resumes++;
    this.state = 'running';
    return Promise.resolve();
  }
  close() {
    this.closes++;
    this.state = 'closed';
    return Promise.resolve();
  }
}
globalThis.AudioContext = FakeAudioContext;
globalThis.AudioWorkletNode = class {};
globalThis.performance = { now: () => 1000 };
globalThis.setTimeout = () => 1;
globalThis.clearTimeout = () => {};
globalThis.setInterval = () => 1;
globalThis.clearInterval = () => {};
globalThis.requestAnimationFrame = () => 1;
globalThis.cancelAnimationFrame = () => {};
const noopTarget = () => ({ addEventListener() {}, removeEventListener() {} });
globalThis.self = globalThis;
globalThis.window = noopTarget();
globalThis.document = Object.assign(noopTarget(), { hidden: false });
globalThis.addEventListener = () => {};
globalThis.removeEventListener = () => {};
globalThis.location = new URL('https://host.example/');
globalThis.localStorage = {
  m: new Map(),
  getItem(k) { return this.m.get(k) ?? null; },
  setItem(k, v) { this.m.set(k, v); },
  removeItem(k) { this.m.delete(k); },
};
globalThis.matchMedia = () => ({ matches: true });
Object.defineProperty(globalThis, 'navigator', { value: { userAgent: 'Chrome/140', maxTouchPoints: 0 }, configurable: true });
Object.assign(globalThis, { innerWidth: 1280, innerHeight: 720, outerWidth: 1280, outerHeight: 800, devicePixelRatio: 1, screen: { width: 1280, height: 720 } });

const workers = [];
globalThis.Worker = class {
  constructor(url) {
    this.url = String(url);
    this.posted = [];
    this.terminated = 0;
    workers.push(this);
    setTimeout(() => this.onmessage?.({ data: { k: 'caps', caps: { track: true, rtpTime: true } } }), 0);
  }
  postMessage(m) {
    this.posted.push(m);
  }
  terminate() {
    this.terminated++;
  }
};
globalThis.fetch = () => Promise.resolve();
globalThis.VideoDecoder = class {
  static isConfigSupported = () => Promise.resolve({ supported: true });
};

const load = (f) => import(`../../../src_assets/common/assets/browser/${f}`);
const audio = await load('audio.js');
const session = await load('session.js');
const { settings } = await load('settings.js');

let done = 0;
const test = async (name, f) => {
  await f();
  done++;
  console.log('ok   ' + name);
};

await test('prewarmAudio 先打開再暫停，不會一直佔住喇叭', async () => {
  contexts.length = 0;
  assert.equal(audio.prewarmAudio(), true);
  assert.equal(contexts.length, 1);
  const ctx = contexts[0];
  assert.equal(ctx.suspends, 1, '清單頁建好後要 suspend，車機的音樂才不會被停掉');
  assert.equal(ctx.state, 'suspended');
  assert.ok(ctx.modules && ctx.modules.length === 1 && ctx.modules[0].endsWith('audio-worklet.js'));
  // 再叫一次沿用同一個 context，不重新建立也不再多 suspend
  assert.equal(audio.prewarmAudio(), true);
  assert.equal(contexts.length, 1);
  assert.equal(ctx.suspends, 1);
  // 按下遊戲（還在點擊手勢裡）才 resume；取消時 suspend 回去，但不要關掉才能再開
  audio.resumeAudio();
  await settle();
  assert.equal(ctx.state, 'running');
  audio.suspendAudio();
  await settle();
  assert.equal(ctx.state, 'suspended');
  assert.equal(ctx.closes, 0);
  audio.resumeAudio();
  await settle();
  assert.equal(ctx.state, 'running');
  audio.dropAudio();
  await settle();
  assert.equal(ctx.state, 'closed');
  assert.equal(ctx.closes, 1);
});

await test('dropPrewarm 收掉先準備好的 worker 與聲音，之後還能重新暖機', async () => {
  workers.length = 0;
  contexts.length = 0;
  Object.assign(settings, { res: '720', fps: 60, blend: false, saver: false });
  session.prewarm();
  await settle();
  assert.equal(workers.length, 1);
  assert.equal(contexts.length, 1);
  assert.equal(contexts[0].state, 'suspended', '清單頁的音訊要先 suspend');
  assert.equal(contexts[0].closes, 0);

  session.wakeAudio();
  await settle();
  assert.equal(contexts[0].state, 'running', '按下遊戲要叫起來');
  // 取消開場（app.js 的 launch 失敗分支）：suspendAudio 而不是留著跑
  audio.suspendAudio();
  await settle();
  assert.equal(contexts[0].state, 'suspended');
  // 取消配對：worker 終止、AudioContext 關掉
  session.dropPrewarm();
  await settle();
  assert.equal(workers[0].terminated, 1);
  assert.equal(contexts[0].closes, 1);
  assert.equal(contexts[0].state, 'closed');
  // 重複呼叫不會再動已放掉的東西
  session.dropPrewarm();
  await settle();
  assert.equal(workers[0].terminated, 1);
  assert.equal(contexts[0].closes, 1);

  // 之後再回清單頁，重新暖機要能開新的 worker 與聲音
  session.prewarm();
  await settle();
  assert.equal(workers.length, 2);
  assert.equal(contexts.length, 2);
  assert.equal(contexts[1].state, 'suspended');
  session.dropPrewarm();
  await settle();
  assert.equal(workers[1].terminated, 1);
  assert.equal(contexts[1].closes, 1);
});

await test('瀏覽器沒有 AudioWorklet 時 prewarmAudio 建不起來就不留 context', async () => {
  contexts.length = 0;
  const saved = globalThis.AudioContext;
  globalThis.AudioContext = class {
    constructor() {
      this.closed = 0;
      this.audioWorklet = null;
      contexts.push(this);
    }
    close() {
      this.closed++;
      return Promise.resolve();
    }
  };
  try {
    assert.equal(audio.prewarmAudio(), false);
    assert.equal(contexts.length, 1);
    assert.equal(contexts[0].closed, 1);
  } finally {
    globalThis.AudioContext = saved;
  }
});

console.log(`prewarm audio: ${done} tests passed`);
