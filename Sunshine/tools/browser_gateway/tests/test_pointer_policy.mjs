// 前端鎖住滑鼠的規則（pointer-policy.js），以及 SurfaceInput 照規則做（瀏覽器用假的）。不需要瀏覽器：
//   node test_pointer_policy.mjs
import assert from 'node:assert/strict';

// ── 假的瀏覽器 ──
let now = 1000;
const timers = [];
let timerId = 0;
globalThis.setTimeout = (f, ms = 0) => {
  timers.push({ id: ++timerId, at: now + ms, f });
  return timerId;
};
globalThis.clearTimeout = (id) => {
  const i = timers.findIndex((t) => t.id === id);
  if (i >= 0) timers.splice(i, 1);
};
globalThis.requestAnimationFrame = () => 1;
globalThis.cancelAnimationFrame = () => {};
Object.defineProperty(globalThis, 'performance', { value: { now: () => now }, configurable: true });
const settle = async () => {
  for (let i = 0; i < 10; i++) await Promise.resolve();
};
const pass = async (ms) => {
  const end = now + ms;
  for (;;) {
    timers.sort((a, b) => a.at - b.at);
    if (!timers.length || timers[0].at > end) break;
    const t = timers.shift();
    now = t.at;
    t.f();
    await settle();
  }
  now = end;
};
const target = () => {
  const on = new Map();
  return {
    addEventListener: (n, f) => on.set(n, [...(on.get(n) || []), f]),
    fire: (n, e = {}) => (on.get(n) || []).forEach((f) => f({ preventDefault() {}, ...e })),
  };
};
globalThis.window = target();
globalThis.document = Object.assign(target(), { pointerLockElement: null, hasFocus: () => true });

const { HELD_MS, RETRY_MS, SHOWN_MS, ReleaseTimer, clickLocks, lockReason } = await import('../../../src_assets/common/assets/browser/pointer-policy.js');
const { SurfaceInput, MouseButtons, absMoveReady, absStep, enterFullscreen, isCompatMouse } = await import('../../../src_assets/common/assets/browser/input.js');

let count = 0;
const test = async (name, f) => {
  await f();
  count++;
  console.log('ok   ' + name);
};

function surface({ desktop = true } = {}) {
  const env = { desktop, full: false, live: true, enabled: true, refuse: false, plain: false, asked: 0, notes: [], sent: [] };
  const el = Object.assign(target(), {
    setPointerCapture() {},
    getBoundingClientRect: () => ({ left: 0, top: 0, width: 100, height: 100 }),
    requestPointerLock: async (opts) => {
      env.asked++;
      if (env.refuse) throw Object.assign(new Error(), { name: 'SecurityError' });
      if (opts?.unadjustedMovement && env.plain) throw Object.assign(new Error(), { name: 'NotSupportedError' });
      document.pointerLockElement = el;
      document.fire('pointerlockchange');
    },
  });
  document.pointerLockElement = null;
  document.exitPointerLock = () => {
    document.pointerLockElement = null;
    document.fire('pointerlockchange');
  };
  timers.length = 0;
  globalThis.document = Object.assign(target(), { pointerLockElement: null, hasFocus: () => true, exitPointerLock: document.exitPointerLock });
  globalThis.window = target();
  const input = new SurfaceInput(el, {
    send: (b) => env.sent.push(new Uint8Array(b)),
    video: () => ({ w: 100, h: 100, fill: false }),
    mode: () => 'direct',
    blocked: () => false,
    wantLock: () => lockReason({ enabled: env.enabled, live: env.live, desktop: env.desktop, full: env.full, cursor: input.cursor }),
    full: () => env.full,
    note: (s) => env.notes.push(s),
  });
  env.press = (buttons = 1) => el.fire('pointerdown', { pointerType: 'mouse', button: 0, buttons, clientX: 50, clientY: 50, pointerId: 1 });
  env.lift = () => el.fire('pointerup', { pointerType: 'mouse', button: 0, buttons: 0, clientX: 50, clientY: 50, pointerId: 1 });
  env.click = async () => {
    env.press();
    env.lift();
    await settle();
  };
  env.key = async (code, more = {}) => {
    window.fire('keydown', { code, ...more });
    window.fire('keyup', { code, ...more });
    await settle();
  };
  env.userEsc = () => document.exitPointerLock(); // 瀏覽器自己放開，頁面沒有先說
  env.el = el;
  return { input, env };
}

const base = { enabled: true, live: true, desktop: true, full: false, cursor: 'unknown' };

await test('沒有訊號時跟以前一樣', () => {
  for (const cursor of ['unknown', 'shown', undefined]) {
    assert.equal(lockReason({ ...base, cursor }), '');
    assert.equal(lockReason({ ...base, cursor, full: true }), 'always');
    assert.equal(lockReason({ ...base, cursor, desktop: false }), 'always');
  }
  assert.equal(lockReason({ ...base, cursor: 'hidden' }), 'cursor');
  assert.equal(lockReason({ ...base, cursor: 'hidden', desktop: false }), 'always');
  assert.equal(lockReason({ ...base, cursor: 'hidden', enabled: false }), '');
  assert.equal(lockReason({ ...base, cursor: 'hidden', live: false }), '');
  assert.equal(clickLocks('', false), false);
  assert.equal(clickLocks('always', false), true);
  assert.equal(clickLocks('always', true), false);
  assert.equal(clickLocks('cursor', true), true);
});

await test('放開要等游標出現夠久', () => {
  const r = new ReleaseTimer();
  const on = { reason: 'cursor', full: false, held: false };
  assert.equal(r.wait(on, 0), -1);
  r.cursor('shown', 100);
  r.cursor('shown', 300); // 重複的不重算
  assert.equal(r.wait(on, 100), SHOWN_MS);
  assert.equal(r.wait(on, 100 + SHOWN_MS), 0);
  assert.equal(r.wait({ ...on, held: true }, 100 + SHOWN_MS), HELD_MS);
  assert.equal(r.wait({ ...on, full: true }, 9999), -1);
  assert.equal(r.wait({ ...on, reason: 'always' }, 9999), -1);
  assert.equal(r.wait({ ...on, reason: 'user' }, 9999), -1);
  r.cursor('unknown', 400);
  assert.equal(r.wait(on, 9999), -1);
});

await test('桌面：游標藏起來後點一下才鎖，出現後放開', async () => {
  const { input, env } = surface();
  await env.click();
  assert.equal(input.locked, false);
  input.setCursor('hidden');
  await pass(1000);
  assert.equal(input.locked, false); // 只有訊號不會自己鎖
  await env.click();
  assert.equal(input.locked, true);
  env.sent.length = 0;
  input.setCursor('shown');
  await pass(SHOWN_MS - 1);
  assert.equal(input.locked, true);
  await pass(2);
  assert.equal(input.locked, false);
  assert.equal(env.sent.length, 0); // 不可以多送一個 Esc
  await env.key('KeyW');
  assert.equal(input.locked, false);
  await env.click();
  assert.equal(input.locked, false);
});

await test('游標閃一下不放開', async () => {
  const { input, env } = surface();
  input.setCursor('hidden');
  await env.click();
  for (let i = 0; i < 5; i++) {
    input.setCursor('shown');
    await pass(SHOWN_MS - 50);
    input.setCursor('hidden');
    await pass(300);
  }
  assert.equal(input.locked, true);
  input.setCursor('unknown');
  await pass(5000);
  assert.equal(input.locked, true);
});

await test('按著滑鼠鍵時等放開才解除', async () => {
  const { input, env } = surface();
  input.setCursor('hidden');
  await env.click();
  env.press();
  input.setCursor('shown');
  await pass(SHOWN_MS + 500);
  assert.equal(input.locked, true);
  env.lift();
  await pass(HELD_MS + 1);
  assert.equal(input.locked, false);
});

await test('遊戲項目與全螢幕不受影響', async () => {
  const { input, env } = surface({ desktop: false });
  input.setCursor('shown');
  await env.click();
  assert.equal(input.locked, true);
  input.setCursor('hidden');
  input.setCursor('shown');
  await pass(5000);
  assert.equal(input.locked, true);

  const b = surface();
  b.input.setCursor('hidden');
  await b.env.click();
  b.env.full = true;
  b.input.setCursor('shown');
  await pass(5000);
  assert.equal(b.input.locked, true);
  b.env.full = false; // 離開全螢幕，游標還在
  b.input.checkRelease();
  await pass(1);
  assert.equal(b.input.locked, false);
});

await test('使用者自己鎖的不自動放開，自己放開的等再點一次', async () => {
  const { input, env } = surface();
  const combo = { ctrlKey: true, altKey: true, shiftKey: true };
  input.setCursor('shown');
  await env.key('KeyZ', combo);
  assert.equal(input.locked, true);
  input.setCursor('hidden');
  input.setCursor('shown');
  await pass(5000);
  assert.equal(input.locked, true);
  await env.key('KeyZ', combo);
  assert.equal(input.locked, false);
  input.setCursor('hidden');
  await env.key('KeyW');
  await pass(5000);
  assert.equal(input.locked, false);
  await env.click();
  assert.equal(input.locked, true);

  const g = surface({ desktop: false }); // 遊戲項目：放開後點畫面不鎖回去，跟以前一樣
  await g.env.click();
  await g.env.key('KeyZ', combo);
  await g.env.click();
  assert.equal(g.input.locked, false);
});

await test('Esc 之後瀏覽器不給鎖：替使用者再試一次', async () => {
  const { input, env } = surface();
  input.setCursor('hidden');
  await env.click();
  env.userEsc();
  assert.equal(input.relock, true);
  env.refuse = true;
  env.asked = 0;
  await env.click();
  assert.equal(env.asked, 1);
  env.refuse = false;
  await pass(RETRY_MS + 1);
  assert.equal(env.asked, 2);
  assert.equal(input.locked, true);
  // 還是不給：不再一直試
  env.userEsc();
  env.refuse = true;
  env.asked = 0;
  await env.click();
  await pass(10000);
  assert.equal(env.asked, 2);
  // 等的時候游標出現了，或又按了 Esc：不試
  for (const cancel of [() => input.setCursor('shown'), () => env.key('Escape')]) {
    input.setCursor('hidden');
    env.asked = 0;
    await env.click();
    await cancel();
    await pass(10000);
    assert.equal(env.asked, 1);
  }
});

await test('Esc 放開後回到桌面打字，不可以鎖回去', async () => {
  const { input, env } = surface();
  input.setCursor('hidden');
  await env.click();
  env.userEsc();
  input.setCursor('shown');
  await pass(SHOWN_MS + 1);
  input.setCursor('hidden'); // 打字時系統把游標藏起來
  await env.key('KeyA');
  assert.equal(input.locked, false);
  // 沒有開選單、游標一直藏著：下一次按鍵就鎖回去
  await env.click();
  env.userEsc();
  await env.key('KeyW');
  assert.equal(input.locked, true);
});

await test('拆掉之後不留計時器', async () => {
  const { input, env } = surface();
  input.setCursor('hidden');
  await env.click();
  input.setCursor('shown');
  input.dispose();
  await pass(5000);
  assert.equal(input.locked, false);
  assert.equal(timers.length, 0);
});

await test('全螢幕帶 keyboardLock 讓 Esc 留給網頁，選項被拒退回不帶選項', async () => {
  const calls = [];
  const ok = { requestFullscreen: (o) => calls.push(o) };
  await enterFullscreen(ok);
  assert.deepEqual(calls, [{ navigationUI: 'hide', keyboardLock: 'browser' }]);
  const syncBad = {
    requestFullscreen(o) {
      calls.push(o);
      if (o?.keyboardLock) throw Object.assign(new Error(), { name: 'TypeError' });
    },
  };
  calls.length = 0;
  await enterFullscreen(syncBad);
  assert.deepEqual(calls, [{ navigationUI: 'hide', keyboardLock: 'browser' }, { navigationUI: 'hide' }]);
  const asyncBad = {
    requestFullscreen(o) {
      calls.push(o);
      return o?.keyboardLock ? Promise.reject(new TypeError('bad option')) : Promise.resolve();
    },
  };
  calls.length = 0;
  await enterFullscreen(asyncBad);
  assert.deepEqual(calls, [{ navigationUI: 'hide', keyboardLock: 'browser' }, { navigationUI: 'hide' }]);
});

await test('全螢幕按 Esc 只送一次，視窗模式被放開時仍補送一次', async () => {
  const escKeys = (sent) => sent.filter((b) => b[0] === 0x14 && b[1] === 0x1b && b[2] === 0 && b[3] === 1).length;
  const full = surface({ desktop: false });
  full.env.full = true;
  full.input.setCursor('shown');
  await full.env.click();
  assert.equal(full.input.locked, true);
  full.env.sent.length = 0;
  await full.env.key('Escape'); // 鎖了鍵盤時 Esc 的 keydown 會到頁面，直接送主機
  assert.equal(escKeys(full.env.sent), 1);
  full.env.userEsc(); // 瀏覽器隨後放開鎖定也不可以再補送第二次
  await pass(100);
  assert.equal(escKeys(full.env.sent), 1);
  assert.equal(full.input.relock, false);

  const win = surface();
  win.input.setCursor('hidden');
  await win.env.click();
  assert.equal(win.input.locked, true);
  win.env.sent.length = 0;
  win.env.userEsc(); // 視窗模式：Esc 被瀏覽器拿走，代使用者補送
  await pass(100);
  assert.equal(escKeys(win.env.sent), 1);
  assert.equal(win.input.relock, true);
});

await test('絕對累積小函式：照內容大小換算並夾邊界，只在一般鎖定加游標顯示時成立', () => {
  assert.deepEqual(absStep({ x: 0.5, y: 0.5 }, 20, -10, { x: 0, y: 0, w: 200, h: 100 }), { x: 0.6, y: 0.4 });
  assert.deepEqual(absStep({ x: 0.95, y: 0.05 }, 100, -100, { x: 0, y: 0, w: 200, h: 100 }), { x: 1, y: 0 });
  assert.equal(absStep(null, 10, 10, { w: 100, h: 100 }), null);
  const pos = { x: 0.5, y: 0.5 };
  assert.equal(absMoveReady({ locked: true, plain: true, cursor: 'shown', pos }), true);
  assert.equal(absMoveReady({ locked: true, plain: false, cursor: 'shown', pos }), false);
  assert.equal(absMoveReady({ locked: true, plain: true, cursor: 'hidden', pos }), false);
  assert.equal(absMoveReady({ locked: true, plain: true, cursor: 'unknown', pos }), false);
  assert.equal(absMoveReady({ locked: false, plain: true, cursor: 'shown', pos }), false);
  assert.equal(absMoveReady({ locked: true, plain: true, cursor: 'shown', pos: null }), false);
});

await test('拿不到不加速位移且游標顯示時送絕對位置：位移不重複計算 Chrome 不加速路徑不變', async () => {
  const kinds = (sent) => sent.map((b) => b[0]);
  const absAt = (sent) => sent.filter((b) => b[0] === 0x11).map((b) => [b[1] + b[2] * 256, b[3] + b[4] * 256]);
  const move = (env, dx, dy) => env.el.fire('pointerrawupdate', { pointerType: 'mouse', movementX: dx, movementY: dy, buttons: 0, button: -1 });

  // Firefox（一般鎖定）：點擊位置是起點，之後照位移累積成絕對位置
  const ff = surface({ desktop: false });
  ff.env.plain = true;
  ff.input.setCursor('shown');
  await ff.env.click();
  assert.equal(ff.input.locked, true);
  assert.equal(ff.input.plainLock, true);
  assert.deepEqual(ff.input.absPos, { x: 0.5, y: 0.5 });
  ff.env.sent.length = 0;
  move(ff.env, 10, -5);
  await pass(10);
  assert.deepEqual(kinds(ff.env.sent), [0x11]);
  assert.deepEqual(absAt(ff.env.sent), [[Math.round(0.6 * 65535), Math.round(0.45 * 65535)]]);
  move(ff.env, 1000, -1000);
  await pass(10);
  assert.deepEqual(absAt(ff.env.sent).at(-1), [65535, 0]); // 夾在邊界
  assert.equal(kinds(ff.env.sent).includes(0x10), false);

  // Chrome（拿得到不加速位移）：照舊送相對位移
  const chrome = surface({ desktop: false });
  chrome.input.setCursor('shown');
  await chrome.env.click();
  assert.equal(chrome.input.plainLock, false);
  chrome.env.sent.length = 0;
  move(chrome.env, 10, -5);
  await pass(10);
  assert.deepEqual(kinds(chrome.env.sent), [0x10]);
  const rel = new DataView(chrome.env.sent[0].buffer);
  assert.deepEqual([rel.getInt16(1, true), rel.getInt16(3, true)], [10, -5]);
});

await test('游標藏著或不知道時維持相對位移，hidden 變 shown 後等下一次點擊才改絕對', async () => {
  const move = (env, dx, dy) => env.el.fire('pointerrawupdate', { pointerType: 'mouse', movementX: dx, movementY: dy, buttons: 0, button: -1 });
  const kinds = (sent) => sent.map((b) => b[0]);

  const hidden = surface({ desktop: false });
  hidden.env.plain = true;
  hidden.input.setCursor('hidden');
  await hidden.env.click();
  hidden.env.sent.length = 0;
  move(hidden.env, 7, 0);
  await pass(10);
  assert.deepEqual(kinds(hidden.env.sent), [0x10]);

  const unknown = surface({ desktop: false });
  unknown.env.plain = true;
  await unknown.env.click();
  unknown.env.sent.length = 0;
  move(unknown.env, 7, 0);
  await pass(10);
  assert.deepEqual(kinds(unknown.env.sent), [0x10]);

  const flip = surface({ desktop: false });
  flip.env.plain = true;
  flip.input.setCursor('hidden');
  await flip.env.click();
  flip.env.sent.length = 0;
  move(flip.env, 10, 0);
  await pass(10);
  assert.deepEqual(kinds(flip.env.sent), [0x10]);
  flip.input.setCursor('shown'); // 主機游標出現：位置不知道，先繼續送相對位移
  flip.env.sent.length = 0;
  move(flip.env, 10, 0);
  await pass(10);
  assert.deepEqual(kinds(flip.env.sent), [0x10]);
  flip.env.userEsc();
  await flip.env.click(); // 未鎖定下的點擊重新給出已知位置（50, 50）
  assert.equal(flip.input.locked, true);
  flip.env.sent.length = 0;
  move(flip.env, 10, 0);
  await pass(10);
  assert.deepEqual(kinds(flip.env.sent), [0x11]);

  // 打字時主機把游標藏一下、滑鼠沒動：位置還算數
  flip.input.setCursor('hidden');
  flip.input.setCursor('shown');
  flip.env.sent.length = 0;
  move(flip.env, 10, 0);
  await pass(10);
  assert.deepEqual(kinds(flip.env.sent), [0x11]);

  // 按鍵之前在保序的通道再送一次位置
  flip.env.sent.length = 0;
  flip.env.el.fire('pointerdown', { pointerType: 'mouse', button: 0, buttons: 1, clientX: 50, clientY: 50, movementX: 0, movementY: 0, preventDefault() {} });
  assert.deepEqual(kinds(flip.env.sent).slice(-2), [0x11, 0x12]);

  // 送過相對位移之後，切出去再回來也不可以拿舊位置當起點
  flip.input.setCursor('hidden');
  move(flip.env, 10, 0);
  await pass(10);
  flip.input.releaseAll();
  flip.input.setCursor('shown');
  flip.env.sent.length = 0;
  move(flip.env, 10, 0);
  await pass(10);
  assert.deepEqual(kinds(flip.env.sent), [0x10]);
});

await test('MouseButtons：鎖定時 buttons=0 的移動不放開；多鍵同按只放掉的那顆；沒鎖定時補放開；同一顆不重複送', () => {
  const m = new MouseButtons();
  assert.equal(m.press(3), true); // 右鍵
  assert.equal(m.press(3), false); // 同一顆不重複
  assert.deepEqual(m.move(0, true, undefined), []); // Firefox Wayland 鎖定時 buttons 永遠 0，不可以放開
  assert.equal(m.press(1), true); // 左鍵：多鍵同按只有 mousedown
  assert.equal(m.release(1), true);
  assert.equal(m.release(1), false);
  assert.deepEqual([...m.held], [3]); // 右鍵還按著
  assert.deepEqual(m.move(0, false, undefined), [[3, false]]); // 沒鎖定時移動說沒按著＝在外面放開了，補放開
  assert.equal(m.held.size, 0);
  // 沒鎖定時的移動只認這次事件自己說的那一顆按下
  assert.deepEqual(m.move(3, false, 3), [[3, true]]);
  assert.deepEqual(m.move(3, false, 1), [[1, true]]);
  assert.deepEqual(m.releaseAll(), [[3, false], [1, false]]);
  // 觸控補送的相容滑鼠事件：沒有 sourceCapabilities 時看觸控時間
  m.touch(1000);
  assert.equal(m.compat({}, 1499), true);
  assert.equal(m.compat({}, 1500), false);
  assert.equal(m.compat({ sourceCapabilities: { firesTouchEvents: true } }, 99999), true);
  assert.equal(isCompatMouse({}, -1e9, 1000), false);
});

await test('鎖定中按住的鍵不會被 buttons=0 的移動放開；多鍵同按靠 mousedown／mouseup，畫布外放開也收得到', async () => {
  const { input, env } = surface({ desktop: false });
  await env.click();
  assert.equal(input.locked, true);
  const btns = () => env.sent.filter((b) => b[0] === 0x12).map((b) => [b[1], b[2]]);
  env.sent.length = 0;
  // 右鍵：pointerdown 與 mousedown 是同一顆，只送一次
  env.el.fire('pointerdown', { pointerType: 'mouse', button: 2, buttons: 2, clientX: 50, clientY: 50, pointerId: 1 });
  env.el.fire('mousedown', { button: 2, clientX: 50, clientY: 50 });
  assert.deepEqual(btns(), [[3, 1]]);
  // 鎖定中移動（Firefox 的 buttons=0）不放開
  env.el.fire('pointermove', { pointerType: 'mouse', button: -1, buttons: 0, movementX: 5, movementY: 0, clientX: 50, clientY: 50 });
  env.el.fire('pointerrawupdate', { pointerType: 'mouse', button: -1, buttons: 0, movementX: 5, movementY: 0 });
  assert.deepEqual(btns(), [[3, 1]]);
  assert.equal(input.mouseBtns.held.has(3), true);
  // 左鍵同按：沒有 pointerdown，只有 mousedown
  env.el.fire('mousedown', { button: 0, clientX: 50, clientY: 50 });
  assert.deepEqual(btns(), [[3, 1], [1, 1]]);
  // 畫布外放開左鍵（window 上的 mouseup）：只放左鍵，右鍵還按著
  window.fire('mouseup', { button: 0, clientX: 500, clientY: 50 });
  assert.deepEqual(btns(), [[3, 1], [1, 1], [1, 0]]);
  env.el.fire('pointermove', { pointerType: 'mouse', button: -1, buttons: 0, movementX: 1, movementY: 0, clientX: 50, clientY: 50 });
  assert.equal(input.mouseBtns.held.has(3), true);
  // 右鍵在畫布外放開：window 與畫布上的 mouseup 都來也只送一次
  window.fire('mouseup', { button: 2, clientX: 500, clientY: 50 });
  env.el.fire('mouseup', { button: 2, clientX: 500, clientY: 50 });
  assert.deepEqual(btns(), [[3, 1], [1, 1], [1, 0], [3, 0]]);
  // 離開鎖定照舊全部放開
  env.el.fire('mousedown', { button: 2, clientX: 50, clientY: 50 });
  env.sent.length = 0;
  env.userEsc();
  assert.deepEqual(btns(), [[3, 0]]);
});

await test('沒鎖定時在外面放開、回來移動，buttons 說沒按著就補放開', async () => {
  const { env } = surface();
  const btns = () => env.sent.filter((b) => b[0] === 0x12).map((b) => [b[1], b[2]]);
  env.press(1);
  assert.deepEqual(btns(), [[1, 1]]);
  env.el.fire('pointermove', { pointerType: 'mouse', button: -1, buttons: 0, clientX: 50, clientY: 50 });
  assert.deepEqual(btns(), [[1, 1], [1, 0]]);
});

await test('觸控之後補送的滑鼠事件不變成點擊；過了相容時間窗的真滑鼠照常', async () => {
  const { env } = surface();
  const btns = () => env.sent.filter((b) => b[0] === 0x12).map((b) => [b[1], b[2]]);
  env.el.fire('pointerdown', { pointerType: 'touch', pointerId: 7, clientX: 50, clientY: 50, timeStamp: now });
  env.el.fire('pointerup', { pointerType: 'touch', pointerId: 7, clientX: 50, clientY: 50, timeStamp: now });
  env.sent.length = 0;
  // Firefox 沒有 sourceCapabilities 欄位
  env.el.fire('mousedown', { button: 0, clientX: 50, clientY: 50 });
  env.el.fire('mouseup', { button: 0, clientX: 50, clientY: 50 });
  assert.deepEqual(btns(), []);
  await pass(501);
  env.el.fire('mousedown', { button: 0, clientX: 50, clientY: 50 });
  assert.deepEqual(btns(), [[1, 1]]);
  // pointerup 與 mouseup 說同一顆放開，只送一次
  env.el.fire('pointerup', { pointerType: 'mouse', button: 0, buttons: 0, clientX: 50, clientY: 50, pointerId: 1 });
  env.el.fire('mouseup', { button: 0, clientX: 50, clientY: 50 });
  assert.deepEqual(btns(), [[1, 1], [1, 0]]);
});

console.log(`${count} tests passed`);
