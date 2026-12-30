// §CLIENT-CURSOR 頁面端（local-cursor.js）：沒鎖滑鼠＋FREE＋有形狀才用本機指標、
// 鎖住送 off:false 且 CSS 不動、觸控 300 ms 遲滯、decode 失敗不送、舊閘道沒訊息就什麼都不送。
// 不需要瀏覽器，DOM 用假的：
//   node test_local_cursor.mjs
import assert from 'node:assert/strict';

// ── 假的瀏覽器（照 test_pointer_policy.mjs 的作法）──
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
Object.defineProperty(globalThis, 'performance', { value: { now: () => now }, configurable: true });
const settle = async () => {
  for (let i = 0; i < 20; i++) await Promise.resolve();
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
    addEventListener: (n, f) => {
      if (!on.has(n)) on.set(n, new Set());
      on.get(n).add(f);
    },
    removeEventListener: (n, f) => on.get(n)?.delete(f),
    fire: (n, e = {}) => [...(on.get(n) || [])].forEach((f) => f(e)),
  };
};
let rect = { left: 0, top: 0, width: 960, height: 540 };
let decodeFails = false;
let decodeCount = 0;
class FakeImage {
  decode() {
    decodeCount++;
    return decodeFails ? Promise.reject(new Error('bad image')) : Promise.resolve();
  }
}
globalThis.Image = FakeImage;
globalThis.ImageData = class {
  constructor(data, w, h) {
    this.data = data;
    this.width = w;
    this.height = h;
  }
};
let imageSetOk = true;
let envFine = true;
globalThis.CSS = { supports: () => imageSetOk };
globalThis.matchMedia = (q) => ({ matches: q === '(any-pointer: fine)' && envFine });
const { LocalCursor, MIN_CSS, MAX_CSS, cursorCss, cursorCssSize, finePointer, pointerKind, base64Bytes } =
  await import('../../../src_assets/common/assets/browser/local-cursor.js');

// 假 canvas：toDataURL 編出來的字串帶著畫布大小，測試才分得出套用的是哪個尺寸
const canvasFactory = () => {
  const c = {
    width: 0,
    height: 0,
    getContext: () => ({ putImageData() {}, drawImage() {} }),
    toDataURL: () => `data:image/png;base64,${c.width}x${c.height}`,
  };
  return c;
};

function setup({ fine = true, dpr = 1, locked = false } = {}) {
  timers.length = 0;
  decodeFails = false;
  decodeCount = 0;
  now = 1000;
  rect = { left: 0, top: 0, width: 960, height: 540 };
  globalThis.document = Object.assign(target(), { pointerLockElement: null });
  globalThis.window = target();
  const el = Object.assign(target(), {
    style: {},
    getBoundingClientRect: () => rect,
  });
  const env = { sent: [], notes: [], locked, dpr };
  const lc = new LocalCursor(el, {
    send: (m) => env.sent.push(m),
    note: (s) => env.notes.push(s),
    locked: () => env.locked,
    video: () => ({ w: 1920, h: 1080, fill: false }),
    fine,
    dpr: () => env.dpr,
    makeCanvas: canvasFactory,
    now: () => now,
  });
  env.el = el;
  env.lc = lc;
  env.shapeMsg = (id = 7, w = 32, h = 32, hx = 4, hy = 2) => ({
    t: 'cshape', id, w, h, hx, hy,
    rgba: Buffer.from(new Uint8Array(w * h * 4).fill(255)).toString('base64'),
  });
  env.stateMsg = (s = 'free', id = 7, dw = 1920, dh = 1080) => ({ t: 'cstate', s, id, dw, dh });
  env.lock = (on) => {
    env.locked = on;
    document.pointerLockElement = on ? el : null;
    document.fire('pointerlockchange');
  };
  env.pointer = (type) => el.fire('pointerdown', { pointerType: type });
  return env;
}

let count = 0;
const test = async (name, f) => {
  await f();
  count++;
  console.log('ok   ' + name);
};

await test('縮到下限時熱點跟圖案用同一個比例，長寬比不變', () => {
  // 4K 主機放在 960 寬：比例 0.25，32×64 的游標長邊夾到 16
  assert.deepEqual(
    cursorCssSize({ shapeW: 32, shapeH: 64, hotX: 16, hotY: 32, contentW: 960, contentH: 540, hostW: 3840, hostH: 2160 }),
    { w: 8, h: 16, hx: 4, hy: 8 },
  );
});

await test('重新連上（creset）：要再送一次 off:true；同編號同大小的新圖案要重新套用', async () => {
  const e = setup();
  e.lc.shape(e.shapeMsg());
  e.lc.setState(e.stateMsg());
  await settle();
  assert.deepEqual(e.sent, [{ t: 'cdraw', off: true }]);
  const before = decodeCount;
  e.lc.reset();
  assert.equal(e.el.style.cursor, '');
  assert.equal(e.lc.on, false);
  e.lc.shape(e.shapeMsg());
  e.lc.setState(e.stateMsg());
  await settle();
  assert.deepEqual(e.sent, [{ t: 'cdraw', off: true }, { t: 'cdraw', off: true }]);
  assert.ok(decodeCount > before);
  assert.notEqual(e.el.style.cursor, '');
});

await test('純函式：縮放夾在 16～128、熱點跟著縮、主機螢幕不知道時比例退回 1', () => {
  assert.deepEqual(
    cursorCssSize({ shapeW: 32, shapeH: 32, hotX: 4, hotY: 2, contentW: 960, contentH: 540, hostW: 1920, hostH: 1080 }),
    { w: 16, h: 16, hx: 2, hy: 1 }, // 比例 0.5，32→16 剛好下限
  );
  assert.deepEqual(
    cursorCssSize({ shapeW: 16, shapeH: 16, hotX: 0, hotY: 0, contentW: 192, contentH: 108, hostW: 1920, hostH: 1080 }),
    { w: 16, h: 16, hx: 0, hy: 0 }, // 比例 0.1 會變 2px，夾回 16
  );
  const big = cursorCssSize({ shapeW: 64, shapeH: 48, hotX: 63, hotY: 47, contentW: 3840, contentH: 2160, hostW: 1920, hostH: 1080 });
  assert.deepEqual(big, { w: MAX_CSS, h: 96, hx: 126, hy: 94 }); // 比例 2：寬度先到上限 128，熱點夾進範圍
  assert.equal(cursorCssSize({ shapeW: 24, shapeH: 24, hotX: 1, hotY: 1, contentW: 0, contentH: 0, hostW: 0, hostH: 0 }).w, 24);
  assert.equal(MIN_CSS, 16);
  assert.equal(pointerKind('touch'), 'touch');
  assert.equal(pointerKind('mouse'), 'precise');
  assert.equal(pointerKind('pen'), 'precise');
  assert.equal(pointerKind('keyboard'), null);
  assert.equal(finePointer((q) => ({ matches: q === '(any-pointer: fine)' })), true);
  assert.equal(finePointer(() => ({ matches: false })), false);
  assert.equal(finePointer(() => { throw new Error('no mm'); }), false);
  assert.deepEqual([...base64Bytes(Buffer.from([1, 2, 250]).toString('base64'))], [1, 2, 250]);
  assert.equal(cursorCss(['u1'], 1, 3, 4), 'url("u1") 3 4, default');
  assert.equal(cursorCss(['u1', 'u2'], 2, 3, 4), 'image-set(url("u1") 1x, url("u2") 2x) 3 4, default');
});

await test('舊閘道：沒有 cshape/cstate 就什麼都不送', async () => {
  const env = setup();
  await settle();
  assert.deepEqual(env.sent, []);
  assert.equal(env.lc.on, false);
  assert.equal(env.el.style.cursor, undefined);
});

await test('FREE＋形狀＋沒鎖：decode 完成才套用 CSS 並送 off:true', async () => {
  const env = setup();
  env.lc.shape(env.shapeMsg());
  await settle();
  assert.deepEqual(env.sent, []); // 還沒狀態（unknown）：不開
  env.lc.setState(env.stateMsg());
  await settle();
  assert.deepEqual(env.sent, [{ t: 'cdraw', off: true }]);
  assert.match(env.el.style.cursor, /^url\("data:image\/png;base64,16x16"\) 2 1, default$/); // 960/1920=0.5，32→16，熱點 (4,2)→(2,1)
  assert.deepEqual(env.notes, ['cursor local on (1)']);
  assert.equal(env.lc.on, true);
});

await test('decode 失敗不送 off:true，CSS 不動', async () => {
  const env = setup();
  decodeFails = true;
  env.lc.shape(env.shapeMsg());
  env.lc.setState(env.stateMsg());
  await settle();
  assert.deepEqual(env.sent, []);
  assert.equal(env.el.style.cursor, undefined);
  decodeFails = false;
  env.lc.refresh(); // 下次評估再試
  await settle();
  assert.deepEqual(env.sent, [{ t: 'cdraw', off: true }]);
});

await test('鎖住又放開：送 off:false、CSS 不動、放開後不用重新 decode 就再送 off:true；note 每 10 秒最多一行', async () => {
  const env = setup();
  env.lc.shape(env.shapeMsg());
  env.lc.setState(env.stateMsg());
  await settle();
  const css = env.el.style.cursor;
  const decodes = decodeCount;
  env.lock(true);
  await settle();
  assert.deepEqual(env.sent, [{ t: 'cdraw', off: true }, { t: 'cdraw', off: false }]);
  assert.equal(env.el.style.cursor, css); // CSS 不變
  env.lock(false);
  await settle();
  assert.equal(env.sent.length, 3);
  assert.deepEqual(env.sent[2], { t: 'cdraw', off: true });
  assert.equal(decodeCount, decodes); // 圖案還在，不重做
  assert.deepEqual(env.notes, ['cursor local on (1)']); // 10 秒內連續切換只記第一行，次數在下一行補上
  await pass(10000);
  env.lock(true);
  await settle();
  assert.deepEqual(env.notes, ['cursor local on (1)', 'cursor local off (4)']);
});

await test('狀態離開 FREE：送 off:false 並清 CSS（沒鎖時）；回 FREE 重新 decode 再開', async () => {
  const env = setup();
  env.lc.shape(env.shapeMsg());
  env.lc.setState(env.stateMsg());
  await settle();
  env.lc.setState(env.stateMsg('hidden'));
  await settle();
  assert.deepEqual(env.sent, [{ t: 'cdraw', off: true }, { t: 'cdraw', off: false }]);
  assert.equal(env.el.style.cursor, '');
  const decodes = decodeCount;
  env.lc.setState(env.stateMsg('free'));
  await settle();
  assert.equal(env.sent.length, 3);
  assert.ok(decodeCount > decodes); // 清掉過了，要重新 decode
});

await test('觸控與滑鼠交替：300 ms 遲滯，來回抖不會切', async () => {
  const env = setup();
  env.lc.shape(env.shapeMsg());
  env.lc.setState(env.stateMsg());
  await settle();
  assert.equal(env.lc.on, true);
  env.pointer('touch');
  await pass(299);
  assert.equal(env.lc.on, true); // 還沒滿 300 ms
  await pass(1);
  assert.equal(env.lc.on, false); // 滿了切到觸控
  assert.deepEqual(env.sent.at(-1), { t: 'cdraw', off: false });
  env.pointer('mouse');
  await pass(299);
  assert.equal(env.lc.on, false);
  await pass(1);
  assert.equal(env.lc.on, true);
  // 抖動：touch → mouse → touch，候選一直被換掉，都撐不到 300 ms，不切
  env.pointer('touch');
  await pass(100);
  env.pointer('mouse');
  await pass(100);
  env.pointer('touch');
  await pass(100);
  assert.equal(env.lc.on, true);
  await pass(200); // 最後那次 touch 撐滿 300 ms 才切
  assert.equal(env.lc.on, false);
});

await test('形狀中途換掉：新圖案套用後才繼續開著，不重複送 cdraw；壞 shape 訊息略過', async () => {
  const env = setup();
  env.lc.shape(env.shapeMsg(7, 32, 32));
  env.lc.setState(env.stateMsg('free', 7));
  await settle();
  assert.equal(env.sent.length, 1);
  env.lc.shape({ t: 'cshape', id: 8, w: 0, h: 32, hx: 0, hy: 0, rgba: '' }); // 壞的：略過
  env.lc.shape({ t: 'cshape', id: 8, w: 16, h: 16, hx: 0, hy: 0, rgba: Buffer.from([1, 2]).toString('base64') }); // 長度不對：略過
  env.lc.shape(env.shapeMsg(8, 16, 16, 1, 1));
  env.lc.setState(env.stateMsg('free', 8));
  await settle();
  assert.equal(env.sent.length, 1); // 還開著，不重送
  assert.match(env.el.style.cursor, /16x16/);
});

await test('DPR 2 且支援 image-set 用兩張，否則用 1x 那張', async () => {
  let env = setup({ dpr: 2 });
  imageSetOk = true;
  env.lc.shape(env.shapeMsg());
  env.lc.setState(env.stateMsg());
  await settle();
  assert.match(env.el.style.cursor, /^image-set\(url\("data:image\/png;base64,16x16"\) 1x, url\("data:image\/png;base64,32x32"\) 2x\) 2 1, default$/);
  env = setup({ dpr: 2 });
  imageSetOk = false;
  env.lc.shape(env.shapeMsg());
  env.lc.setState(env.stateMsg());
  await settle();
  assert.match(env.el.style.cursor, /^url\("data:image\/png;base64,16x16"\) 2 1, default$/);
});

await test('裝置沒有精準指標（fine=false）永遠不開；畫面大小變了 refresh 會重新套用', async () => {
  const env = setup({ fine: false });
  env.lc.shape(env.shapeMsg());
  env.lc.setState(env.stateMsg());
  await settle();
  assert.deepEqual(env.sent, []);

  const env2 = setup();
  env2.lc.shape(env2.shapeMsg());
  env2.lc.setState(env2.stateMsg());
  await settle();
  assert.match(env2.el.style.cursor, /16x16/);
  rect = { left: 0, top: 0, width: 1920, height: 1080 }; // 顯示區變大一倍：32→32
  env2.lc.refresh();
  await settle();
  assert.match(env2.el.style.cursor, /32x32/);
  assert.equal(env2.sent.length, 1); // 還開著，不重複送
});

await test('拆掉之後不留計時器與 CSS', async () => {
  const env = setup();
  env.lc.shape(env.shapeMsg());
  env.lc.setState(env.stateMsg());
  await settle();
  env.pointer('touch');
  env.lc.dispose();
  assert.equal(env.el.style.cursor, '');
  const sent = env.sent.length;
  await pass(1000);
  assert.equal(env.sent.length, sent);
  assert.equal(timers.length, 0);
});

console.log(`${count} tests passed`);
