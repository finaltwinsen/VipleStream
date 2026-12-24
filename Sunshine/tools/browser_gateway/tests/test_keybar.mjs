// 手機直式／橫式的畫面上按鍵列（keybar.js）：可捲動時手指放下去先等，滑開就當成捲動不算按；
// 點一下才算按下，修飾鍵黏住後按完下一個鍵要放開，組合鍵一次送。DOM 用假的：
//   node test_keybar.mjs
import assert from 'node:assert/strict';

const timers = [];
let timerId = 0;
let now = 1000;
const addTimer = (f, ms) => {
  timers.push({ id: ++timerId, at: now + (ms || 0), f });
  return timerId;
};
globalThis.setTimeout = addTimer;
globalThis.clearTimeout = (id) => {
  const i = timers.findIndex((t) => t.id === id);
  if (i >= 0) timers.splice(i, 1);
};
const settle = async () => {
  for (let i = 0; i < 10; i++) await Promise.resolve();
};
const pass = async (ms) => {
  const end = now + ms;
  for (;;) {
    timers.sort((a, b) => a.at - b.at);
    if (!timers.length || timers[0].at > end) break;
    const t = timers.shift();
    now = Math.max(now, t.at);
    t.f();
    await settle();
  }
  now = end;
};

class ClassList {
  constructor(el) { this.el = el; }
  list() { return this.el.className.split(/\s+/).filter(Boolean); }
  set(a) { this.el.className = a.join(' '); }
  add(...c) { const s = new Set(this.list()); c.forEach((x) => s.add(x)); this.set([...s]); }
  remove(...c) { this.set(this.list().filter((x) => !c.includes(x))); }
  contains(c) { return this.list().includes(c); }
  toggle(c, force) {
    const on = force === undefined ? !this.contains(c) : !!force;
    if (on) this.add(c); else this.remove(c);
    return on;
  }
}
class El {
  constructor(tag) {
    this.tagName = String(tag || 'div').toUpperCase();
    this.className = '';
    this.children = [];
    this.attrs = new Map();
    this.listeners = new Map();
    this.parent = null;
    this.classList = new ClassList(this);
    this.style = { props: {}, setProperty(k, v) { this.props[k] = v; } };
    this.hidden = false;
    this.disabled = false;
    this.isConnected = true;
    this.offsetHeight = 120;
    this.clientHeight = 200;
    this.scrollHeight = 200;
  }
  append(...kids) {
    for (const k of kids.flat()) {
      if (k === null || k === undefined || k === false) continue;
      if (typeof k === 'string') {
        this.children.push(k);
      } else {
        k.parent = this;
        this.children.push(k);
      }
    }
  }
  prepend(...kids) {
    const add = [];
    for (const k of kids.flat()) {
      if (k === null || k === undefined || k === false) continue;
      if (typeof k !== 'string') k.parent = this;
      add.push(k);
    }
    this.children = [...add, ...this.children];
  }
  replaceChildren(...kids) {
    this.children = [];
    this.append(...kids);
  }
  get textContent() {
    return this.children.map((c) => (typeof c === 'string' ? c : c.textContent)).join('');
  }
  set textContent(v) {
    this.children = [String(v)];
  }
  getAttribute(k) {
    if (k === 'class') return this.className;
    return this.attrs.has(k) ? this.attrs.get(k) : null;
  }
  setAttribute(k, v) {
    if (k === 'class') this.className = String(v);
    else this.attrs.set(k, String(v));
  }
  addEventListener(n, f) {
    this.listeners.set(n, [...(this.listeners.get(n) || []), f]);
  }
  removeEventListener(n, f) {
    this.listeners.set(n, (this.listeners.get(n) || []).filter((x) => x !== f));
  }
  fire(n, e = {}) {
    const ev = { preventDefault() {}, stopPropagation() {}, ...e };
    for (const f of [...(this.listeners.get(n) || [])]) f(ev);
  }
  setPointerCapture() {}
  closest(sel) {
    const cls = sel.startsWith('.') ? sel.slice(1) : '';
    for (let p = this; p; p = p.parent) {
      if (!cls || p.classList.contains(cls)) return p;
    }
    return null;
  }
  all() {
    const out = [];
    const walk = (el) => {
      if (typeof el === 'string') return;
      out.push(el);
      for (const c of el.children) walk(c);
    };
    walk(this);
    return out;
  }
  findText(text) {
    return this.all().find((e) => typeof e !== 'string' && e.tagName === 'BUTTON' && e.textContent === text);
  }
}

const observers = [];
globalThis.ResizeObserver = class {
  constructor(cb) { this.cb = cb; }
  observe(el) {
    this.el = el;
    observers.push(this);
  }
  disconnect() {}
};
globalThis.document = {
  createElement: (tag) => new El(tag),
  createElementNS: (_, tag) => new El(tag),
  documentElement: { lang: '' },
  body: new El('body'),
};
globalThis.localStorage = { getItem: () => null, setItem() {}, removeItem() {} };
Object.defineProperty(globalThis, 'navigator', { value: { languages: ['en'], language: 'en' }, configurable: true });
globalThis.performance = { now: () => now };

const { buildKeybar } = await import('../../../src_assets/common/assets/browser/keybar.js');
const { MOD } = await import('../../../src_assets/common/assets/browser/protocol.js');

function fakeKeys() {
  const calls = [];
  return {
    calls,
    sticky: 0,
    press: (k) => calls.push(['press', k]),
    release: (k) => calls.push(['release', k]),
    combo: (c) => calls.push(['combo', [...c]]),
  };
}
const touch = (x, y) => ({ pointerType: 'touch', pointerId: 1, clientX: x, clientY: y });
const mouse = (x, y) => ({ pointerType: 'mouse', pointerId: 1, clientX: x, clientY: y });

function setup({ scrolls = true } = {}) {
  timers.length = 0;
  observers.length = 0;
  const keys = fakeKeys();
  const stream = new El('main');
  stream.className = 'stream';
  const root = buildKeybar(keys, { letters: false, expanded: false });
  stream.append(root);
  root.scrollHeight = scrolls ? 400 : 200;
  root.clientHeight = 200;
  root.offsetHeight = scrolls ? 236 : 200;
  for (const o of observers) o.cb([{ target: o.el }]);
  assert.equal(root.classList.contains('scrolls'), scrolls);
  assert.equal(stream.style.props['--kb'], `${root.offsetHeight}px`);
  return { keys, root, stream, esc: root.findText('Esc'), shift: root.findText('Shift'), altTab: root.findText('Alt+Tab') };
}

let done = 0;
const test = async (name, f) => {
  await f();
  done++;
  console.log('ok   ' + name);
};

await test('一般點按：按下送 press、放開送 release', async () => {
  const { keys, esc } = setup();
  assert.ok(esc);
  esc.fire('pointerdown', mouse(10, 10));
  assert.deepEqual(keys.calls, [['press', 0x1b]]);
  esc.fire('pointerup', mouse(10, 10));
  assert.deepEqual(keys.calls, [['press', 0x1b], ['release', 0x1b]]);
});

await test('可捲動時滑開就算捲動、不誤按；點一下或按住才按', async () => {
  const { keys, esc } = setup({ scrolls: true });
  // 滑開超過門檻：取消等待，放開也不送
  esc.fire('pointerdown', touch(20, 20));
  esc.fire('pointermove', touch(20, 30)); // 10 px > 8
  await pass(200);
  esc.fire('pointerup', touch(20, 30));
  await pass(100);
  assert.deepEqual(keys.calls, []);
  // 只晃 5 px 不算滑開，時間到照樣按下
  esc.fire('pointerdown', touch(20, 20));
  esc.fire('pointermove', touch(23, 24)); // 5 px
  await pass(119);
  assert.deepEqual(keys.calls, []);
  await pass(1);
  assert.deepEqual(keys.calls, [['press', 0x1b]]);
  esc.fire('pointerup', touch(23, 24));
  assert.deepEqual(keys.calls, [['press', 0x1b], ['release', 0x1b]]);
  // 快速點一下（還沒等到 120 ms 就放開）：還是要按下再放開
  keys.calls.length = 0;
  esc.fire('pointerdown', touch(5, 5));
  await pass(30);
  esc.fire('pointerup', touch(5, 5));
  await pass(40);
  assert.deepEqual(keys.calls, [['press', 0x1b], ['release', 0x1b]]);
  // 滑鼠不受可捲動等待影響，按下馬上送
  keys.calls.length = 0;
  esc.fire('pointerdown', mouse(5, 5));
  assert.deepEqual(keys.calls, [['press', 0x1b]]);
  esc.fire('pointerup', mouse(5, 5));
  assert.deepEqual(keys.calls, [['press', 0x1b], ['release', 0x1b]]);
});

await test('不能捲動時手指按下馬上送', async () => {
  const { keys, esc } = setup({ scrolls: false });
  esc.fire('pointerdown', touch(5, 5));
  assert.deepEqual(keys.calls, [['press', 0x1b]]);
  esc.fire('pointerup', touch(5, 5));
  assert.deepEqual(keys.calls, [['press', 0x1b], ['release', 0x1b]]);
});

await test('黏住的修飾鍵送一次、按完下一個鍵自動放開，clearSticky 也清乾淨', async () => {
  const { keys, root, shift, esc } = setup({ scrolls: false });
  assert.ok(shift);
  shift.fire('click');
  assert.equal(keys.sticky & MOD.SHIFT, MOD.SHIFT);
  assert.equal(shift.getAttribute('aria-pressed'), 'true');
  assert.deepEqual(keys.calls, [['press', 0xa0]]);
  // 下一個鍵放開後，Shift 要自動 release 並把 sticky 清掉
  esc.fire('pointerdown', mouse(1, 1));
  esc.fire('pointerup', mouse(1, 1));
  assert.equal(keys.sticky & MOD.SHIFT, 0);
  assert.equal(shift.getAttribute('aria-pressed'), 'false');
  assert.deepEqual(keys.calls, [['press', 0xa0], ['press', 0x1b], ['release', 0x1b], ['release', 0xa0]]);
  // 再黏一次，改用 clearSticky 清（呼叫端像 remote.js 的 releaseAll 先 keys.reset）
  shift.fire('click');
  keys.calls.length = 0;
  keys.sticky = 0;
  root.clearSticky();
  assert.equal(keys.sticky, 0);
  assert.equal(shift.getAttribute('aria-pressed'), 'false');
  assert.deepEqual(keys.calls, []); // clearSticky 只清 UI 與黏著狀態，不重送 release
});

await test('Alt+Tab 組合鍵一次送兩個鍵，之後清掉黏著的修飾鍵', async () => {
  const { keys, shift, altTab } = setup({ scrolls: false });
  assert.ok(altTab);
  shift.fire('click');
  keys.calls.length = 0;
  altTab.fire('click');
  assert.deepEqual(keys.calls, [['combo', [0xa4, 0x09]]]);
  await pass(60);
  assert.equal(keys.sticky, 0);
  assert.equal(shift.getAttribute('aria-pressed'), 'false');
});

console.log(`keybar: ${done} tests passed`);
