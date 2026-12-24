// 頁面痕跡與斷線期間還沒送出的紀錄（trace.js）。對應 TODO C 節「主機換版後網頁自己重新
// 載入、斷線期間的紀錄補送」：頁面被關掉或當掉時，上一頁的狀態與還沒送到的紀錄下一次
// 要補送給主機。不需要瀏覽器：
//   node test_trace.mjs
import assert from 'node:assert/strict';

let now = 100000;
Date.now = () => now;
let perf = 0;
globalThis.performance = { now: () => perf };

const intervals = new Map();
let nextTimer = 0;
globalThis.setInterval = (f, ms) => {
  const id = ++nextTimer;
  intervals.set(id, { f, ms });
  return id;
};
globalThis.clearInterval = (id) => intervals.delete(id);

const events = new Map();
globalThis.addEventListener = (n, f) => events.set(n, [...(events.get(n) || []), f]);
globalThis.removeEventListener = (n, f) => events.set(n, (events.get(n) || []).filter((x) => x !== f));
const fire = (n, e = {}) => (events.get(n) || []).forEach((f) => f(e));
globalThis.document = { hidden: false };

const store = new Map();
let failStorage = false;
globalThis.localStorage = {
  getItem(k) {
    return store.has(k) ? store.get(k) : null;
  },
  setItem(k, v) {
    if (failStorage) throw new Error('quota');
    store.set(k, String(v));
  },
  removeItem(k) {
    if (failStorage) throw new Error('denied');
    store.delete(k);
  },
};

const { Trace } = await import('../../../src_assets/common/assets/browser/trace.js');

let done = 0;
const test = async (name, f) => {
  intervals.clear();
  events.clear();
  document.hidden = false;
  await f();
  done++;
  console.log('ok   ' + name);
};

await test('keep 暫存還沒送到的紀錄，空清單就清掉', () => {
  const notes = [];
  const t = new Trace((e) => notes.push(e), () => ({}));
  t.keep([{ e: 'first', at: 90000 }]);
  assert.deepEqual(JSON.parse(store.get('viple.unsent')), [{ e: 'first', at: 90000 }]);
  t.keep([]);
  assert.equal(store.has('viple.unsent'), false);
});

await test('下一次開始串流時補送上次沒送到的紀錄，不會包兩層 earlier', () => {
  now = 100000;
  store.clear();
  store.set('viple.unsent', JSON.stringify([
    { e: 'old one', at: 70000 },
    { e: 'older two', at: 80000 },
    { e: 'earlier 5 s ago: already wrapped', at: 90000 },
  ]));
  const notes = [];
  const t = new Trace((e) => notes.push(e), () => ({}));
  intervals.clear();
  t.begin();
  assert.deepEqual(notes, [
    'earlier 30 s ago: old one',
    'earlier 20 s ago: older two',
    'earlier 5 s ago: already wrapped',
  ]);
  assert.equal(store.has('viple.unsent'), false, '送過就清掉，不能一直重送');
  // 只留最後 20 筆，避免越積越長
  notes.length = 0;
  const many = Array.from({ length: 25 }, (_, i) => ({ e: `n${i}`, at: now - i * 1000 }));
  t.keep(many);
  t.begin();
  assert.equal(notes.length, 20);
  assert.equal(notes[0], 'earlier 5 s ago: n5'); // 倒數 20 筆的第一筆（at 較新）
  assert.equal(notes[19], 'earlier 24 s ago: n24');
  t.end();
  assert.equal(store.has('viple.unsent'), false);
});

await test('上一次頁面當掉或關掉：下一次要報出當時的狀態，正常結束則清掉', () => {
  store.clear();
  now = 100000;
  perf = 1000;
  store.set('viple.trace', JSON.stringify({ at: 95000, up: 12000, closed: false, hidden: false, step: 'rtc-start', fps: 30 }));
  const notes = [];
  const t = new Trace((e) => notes.push(e), () => ({ fps: 60 }));
  t.begin();
  assert.equal(notes.length, 1);
  assert.equal(notes[0], 'previous page disappeared while streaming: 5 s ago, ran 12 s, hidden=false step=rtc-start fps=30');
  assert.equal(store.has('viple.trace'), false, '讀過就清掉，下一次不再重複報告');
  t.end();

  store.clear();
  store.set('viple.trace', JSON.stringify({ at: 96000, up: 7000, closed: true, hidden: true, step: 'link-open' }));
  notes.length = 0;
  t.begin();
  assert.equal(notes[0], 'previous page was closed while streaming: 4 s ago, ran 7 s, hidden=true step=link-open');
  t.end();

  store.clear();
  store.set('viple.trace', 'not json');
  notes.length = 0;
  t.begin();
  assert.deepEqual(notes, []);
  t.end();
});

await test('每秒記下狀態；mark 立刻寫入步驟；正常 end 後 mark 不再寫回', () => {
  store.clear();
  now = 100000;
  perf = 500;
  document.hidden = false;
  let state = { fps: 60 };
  const notes = [];
  const t = new Trace((e) => notes.push(e), () => state);
  t.begin();
  assert.equal(intervals.size, 1);
  const timer = intervals.keys().next().value;
  t.mark('init');
  assert.equal(JSON.parse(store.get('viple.trace')).step, 'init');
  state = { fps: 30 };
  perf = 1500;
  intervals.get(timer).f();
  const saved = JSON.parse(store.get('viple.trace'));
  assert.equal(saved.step, 'init');
  assert.equal(saved.fps, 30);
  assert.equal(saved.closed, false);
  assert.equal(saved.at, now);
  assert.equal(saved.up, 0);
  // 主執行緒停頓太久要記一行（上一次 hidden=false）
  perf = 3500;
  intervals.get(timer).f();
  assert.deepEqual(notes, ['page stalled 2000 ms']);
  // 分頁在背景時計時器被拉長不算停頓
  document.hidden = true;
  perf = 9000;
  intervals.get(timer).f();
  assert.equal(notes.length, 1);
  documents_hidden_reset: {
    document.hidden = false;
  }
  perf = 10000;
  intervals.get(timer).f(); // 上一次 hidden=true，這次回來還不算停頓
  assert.equal(notes.length, 1);
  perf = 12000;
  intervals.get(timer).f();
  assert.equal(notes[notes.length - 1], 'page stalled 2000 ms');

  t.end();
  assert.equal(intervals.size, 0);
  assert.equal(store.has('viple.trace'), false);
  t.mark('late');
  assert.equal(store.has('viple.trace'), false, '正常結束之後不可以再寫回痕跡');
});

await test('pagehide 標成 closed；localStorage 壞掉也不丟例外', () => {
  store.clear();
  now = 200000;
  perf = 100;
  document.hidden = false;
  const t = new Trace(() => {}, () => ({ step: 'x' }));
  t.begin();
  assert.equal(events.get('pagehide')?.length, 1);
  perf = 2500;
  fire('pagehide');
  assert.equal(JSON.parse(store.get('viple.trace')).closed, true);
  t.end();
  assert.equal(events.get('pagehide')?.length, 0);

  failStorage = true;
  try {
    const safe = new Trace(() => {}, () => ({}));
    safe.keep([{ e: 'x', at: 1 }]);
    safe.begin();
    safe.mark('y');
    safe.end();
    assert.equal(failStorage, true);
  } finally {
    failStorage = false;
  }
});

console.log(`trace: ${done} tests passed`);
