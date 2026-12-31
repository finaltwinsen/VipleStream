// compat.js 裡的判斷規則（不靠瀏覽器也能測）：用 vm 載入整支檔案，只叫 window.vipleCompatRules。
//   node test_compat_logic.mjs
import assert from 'node:assert/strict';
import fs from 'node:fs';
import path from 'node:path';
import vm from 'node:vm';
import { fileURLToPath } from 'node:url';

const here = path.dirname(fileURLToPath(import.meta.url));
const source = fs.readFileSync(path.join(here, '../../../src_assets/common/assets/browser/compat.js'), 'utf8');

const node = () => ({
  style: {}, className: '',
  setAttribute() {}, getAttribute() { return null; }, appendChild() {}, removeChild() {},
  querySelector() { return null; }, querySelectorAll() { return []; },
  addEventListener() {}, removeEventListener() {}, focus() {},
});
const root = node();
root.firstChild = null;
const sandbox = {
  performance: { now: () => 1000 },
  navigator: { languages: ['en'], language: 'en', userAgent: 'Firefox/98' },
  document: {
    documentElement: {},
    body: { classList: { add() {}, remove() {} } },
    getElementById: () => root,
    createElement: node,
    createTextNode: () => ({}),
    addEventListener() {}, removeEventListener() {},
  },
  XMLHttpRequest: function () {
    this.open = () => {};
    this.setRequestHeader = () => {};
    this.send = () => {};
  },
  console,
};
sandbox.window = sandbox;
vm.runInNewContext(source, sandbox, { filename: 'compat.js' });
const rules = sandbox.vipleCompatRules;
assert.ok(rules, 'vipleCompatRules 要提供純函式');
const plain = (x) => JSON.parse(JSON.stringify(x));

let done = 0;
const test = (name, f) => {
  f();
  done++;
  console.log('ok   ' + name);
};

test('offer 前先收到的 ICE 候選要留著，舊 offer 由新的取代', () => {
  const iceA = { t: 'ice', c: 'candidate:1 1 udp 1 192.0.2.1 1000 typ host', mid: '0' };
  const iceB = { t: 'ice', c: 'candidate:2 1 udp 1 198.51.100.1 1001 typ srflx', mid: '0' };
  const old = { t: 'offer', sdp: 'old' };
  const fresh = { t: 'offer', sdp: 'new' };
  let early = rules.earlySignal([], iceA);
  early = rules.earlySignal(early, old);
  early = rules.earlySignal(early, iceB);
  early = rules.earlySignal(early, fresh);
  assert.deepEqual(plain(early), [iceA, iceB, fresh]);
});

test('落後 keep + 0.25 秒才跳', () => {
  assert.equal(rules.shouldJump(0.7, 0.12), false);
  assert.equal(rules.shouldJump(0.73, 0.12), true);
  assert.equal(rules.shouldJump(0.25, 0.4), false);
});

test('第一張畫面就緒（readyState 至少 2、有影片大小）才顯示，不等 100 ms 計時器', () => {
  assert.equal(rules.firstPicture(0, 0), false);
  assert.equal(rules.firstPicture(1, 1280), false);
  assert.equal(rules.firstPicture(2, 0), false);
  assert.equal(rules.firstPicture(2, 1280), true);
  assert.equal(rules.firstPicture(4, 720), true);
});

test('跳過去要等畫面恢復才能再跳；能用放快追上就不跳', () => {
  assert.equal(rules.seekState(true, 5, 100), 'wait', '還在跳');
  assert.equal(rules.seekState(false, 0, 900), 'wait', '跳完還沒有新畫面');
  assert.equal(rules.seekState(false, 1, 900), 'done');
  assert.equal(rules.seekState(false, 0, 2000), '', '等太久就放行，不會永遠不跳');
  assert.equal(rules.shouldJump(0.6, 0.25), false);
  assert.equal(rules.shouldJump(0.9, 0.25), true, '落後太多還是要跳');
  assert.equal(rules.shouldJump(1, 0.33, 30), false, '30 張放寬到 1.2 秒');
  assert.equal(rules.shouldJump(1.6, 0.33, 30), true);
  assert.equal(rules.shouldJump(1, 0.33, 60), true);
  assert.equal(rules.seekReady(10.5, 10, 10.6, 0.6), false, '新的關鍵幀後面只有 0.1 秒：等');
  assert.equal(rules.seekReady(10.5, 10, 11.2, 0.6), true);
  assert.equal(rules.seekReady(9, 9, 9.6, 0.6), true);
  assert.equal(rules.chaseRate(0.6, 0.25, 1), 1.2);
  assert.equal(rules.chaseRate(0.4, 0.25, 1), 1.1);
  assert.equal(rules.chaseRate(0.2, 0.25, 1.2), 1, '追上就回到原速');
});

test('聲音跟著畫面的落後走，扣掉喇叭自己的延遲', () => {
  assert.equal(rules.soundHold(540, 0), 500);
  assert.equal(rules.soundHold(540, 60), 440);
  assert.equal(rules.soundHold(30, 0), 0);
  assert.equal(rules.soundHold(undefined, 0), 0);
  assert.equal(rules.soundHold(5000, 0), 1000);
});

test('有資料、播放位置卻不動：馬上要關鍵幀，後面有緩衝就跳過去', () => {
  assert.equal(rules.decoderStuck(300, 1, 0.3), false);
  assert.equal(rules.decoderStuck(400, 0.2, 0.3), false, '見底不是卡住');
  assert.equal(rules.decoderStuck(400, 0.6, 0.3), true);
  assert.equal(rules.stuckTarget([9, 10.2], 10, 10.4, 0.33), null, '後面緩衝還不夠');
  assert.equal(rules.stuckTarget([9, 10.2, 10.5], 10, 10.9, 0.33), 10.5);
  assert.equal(rules.stuckTarget([9], 10, 11, 0.33), null);
  const env = makeCompatEnv({ mse: true, touch: true });
  env.load();
  env.find('.poster')[0].click();
  const ws = env.sockets[0];
  ws.readyState = 1;
  ws.onopen();
  ws.onmessage({ data: JSON.stringify({ t: 'video', w: 1280, h: 720, fps: 30, codec: 'avc1.4d402a' }) });
  ws.onmessage({ data: makeVideoPacket(0, 0, true) });
  const player = env.sandbox.vipleCompat.player;
  const video = env.find('video')[0];
  let end = 10.5;
  Object.assign(video, { readyState: 3, videoWidth: 1280, videoHeight: 720, currentTime: 10, paused: false });
  video.buffered = { length: 1, start: () => 0, end: () => end };
  player.counts = () => ({ dec: 100, drop: 0 });
  player.started = true;
  player.keep = player.keepFloor = 0.333;
  player.keys = [8];
  player.was = 9.9;
  const asks = () => ws.sent.filter((m) => /"idr"/.test(String(m))).length;
  const step = (ms, grow) => { env.advance(ms); end += grow; const at = env.now(); player.arriveTimes = Array.from({ length: 30 }, (_, i) => at - 967 + i * 32); video.currentTime = video.currentTime; player.chase(); };
  player.chase();
  player.keyAskAt = -1e9;
  const before = asks();
  step(200, 0.1);
  assert.equal(video.currentTime, 10);
  step(200, 0.2);
  assert.ok(asks() > before, '要關鍵幀');
  player.keys.push(10.8);
  step(100, 0.1);
  assert.equal(video.currentTime, 10, '後面還不夠');
  step(300, 0.3);
  assert.equal(video.currentTime, 10.8);
});

test('4K 一開始就多留緩衝，1080p 不變', () => {
  for (const [h, keep] of [[1080, 0.333], [2160, 0.433]]) {
    const env = makeCompatEnv({ mse: true, touch: true });
    env.load();
    env.find('.poster')[0].click();
    const ws = env.sockets[0];
    ws.readyState = 1;
    ws.onopen();
    ws.onmessage({ data: JSON.stringify({ t: 'video', w: h * 16 / 9, h, fps: 30, codec: 'avc1.640033' }) });
    ws.onmessage({ data: makeVideoPacket(0, 0, true) });
    assert.equal(env.sandbox.vipleCompat.player.keepFloor, keep);
    assert.equal(env.sandbox.vipleCompat.player.keep, keep);
  }
});

test('解出來幾乎全丟掉時停一下讓解碼器超前，之後自己恢復播放且不再高倍速追', () => {
  assert.equal(rules.lateBurst(5, 5), false);
  assert.equal(rules.lateBurst(8, 8), true);
  assert.equal(rules.lateBurst(20, 5), false);
  const env = makeCompatEnv({ mse: true, touch: true });
  env.load();
  env.find('.poster')[0].click();
  const ws = env.sockets[0];
  ws.readyState = 1;
  ws.onopen();
  ws.onmessage({ data: JSON.stringify({ t: 'video', w: 1280, h: 720, fps: 30, codec: 'avc1.4d402a' }) });
  ws.onmessage({ data: makeVideoPacket(0, 0, true) });
  const player = env.sandbox.vipleCompat.player;
  const video = env.find('video')[0];
  let dec = 100, drop = 0;
  player.counts = () => ({ dec, drop });
  Object.assign(video, { readyState: 2, videoWidth: 1280, videoHeight: 720, currentTime: 10, paused: false });
  video.pause = () => { video.paused = true; };
  video.play = () => { video.paused = false; };
  video.buffered = { length: 1, start: () => 0, end: () => video.currentTime + 0.9 };
  player.started = true;
  player.keep = player.keepFloor = 0.333;
  const step = (d, x) => { dec += d; drop += x; video.currentTime += 0.1; const at = env.now(); player.arriveTimes = Array.from({ length: 30 }, (_, i) => at - 967 + i * 32); player.chase(); };
  step(0, 0);
  assert.ok(video.playbackRate > 1.05);
  step(4, 4);
  step(4, 4);
  assert.equal(video.paused, true, '全都過期：停一下');
  assert.equal(player.keepFloor, 0.433, '多留兩階');
  assert.equal(player.floorWait, 240000);
  assert.equal(rules.nextFloorWait(1200000), 1800000);
  env.advance(350);
  step(4, 0);
  assert.equal(video.paused, false, '自己恢復');
  step(4, 0);
  assert.ok(video.playbackRate <= 1.05, '之後不再高倍速追');
});

test('重開串流不把舊的掉張再算一次；緩衝期不累積；很久以前的掉張會淡掉', () => {
  const plain = (o) => JSON.parse(JSON.stringify(o));
  assert.deepEqual(plain(rules.countStep({ dec: 148, drop: 50 }, { dec: 160, drop: 50 })), { dec: 12, drop: 0 });
  assert.deepEqual(plain(rules.countStep({ dec: 148, drop: 50 }, { dec: 5, drop: 0 })), { dec: 0, drop: 0 }, '換影片從頭算');
  assert.deepEqual(plain(rules.dropWindow({ frames: 100, dropped: 50 }, { dec: 48, drop: 0 }, true)), { frames: 0, dropped: 0 });
  let w = { frames: 0, dropped: 0 };
  for (let k = 0; k < 200; k++) w = rules.dropWindow(w, { dec: 30, drop: k < 4 ? 15 : 0 }, false);
  assert.ok(w.frames <= 600 && w.dropped < 1);
  // 電視實測：同一批 50 張在 1.3 秒內讓它連降四階
  let last = { dec: 124, drop: 50 }, win = { frames: 0, dropped: 0 };
  for (const cur of [{ dec: 139, drop: 50 }, { dec: 148, drop: 50 }]) { win = rules.dropWindow(win, rules.countStep(last, cur), false); last = cur; }
  assert.equal(rules.fpsLowerReason(30, [], 0, win.frames, win.dropped), '');
});

test('緩衝加到上限還一直跳、真的掉張、或顯示追不上才降', () => {
  const jumps = [1000, 4000, 8000];
  assert.equal(rules.fpsLowerReason(60, [1000, 4000], 8000, 0, 0), '');
  assert.equal(rules.fpsLowerReason(60, jumps, 8000, 0, 0), 'jumps', '記進來的都是緩衝已經加到上限的跳轉');
  assert.equal(rules.fpsLowerReason(60, jumps.slice(), 18001, 0, 0), ''); // 最早那次已經超過十秒
  assert.equal(rules.fpsLowerReason(30, jumps, 8000, 0, 0), 'jumps');
  assert.equal(rules.fpsLowerReason(20, jumps, 8000, 0, 0), '', '已經 20 張就不再降');
  assert.equal(rules.fpsLowerReason(60, [], 8000, 200, 40), '');
  assert.equal(rules.fpsLowerReason(60, [], 8000, 200, 41), 'drops');
  assert.equal(rules.fpsLowerReason(60, [], 8000, 200, 41), 'drops', '真的掉張才降');
  assert.equal(rules.fpsLowerReason(60, [], 8000, 0, 0, { ms: 4000, recv: 240, shown: 100 }), 'slow', '顯示追不上收到的張數才降');
  assert.equal(rules.fpsLowerReason(60, [], 8000, 10, 8), '', '開場只有幾張時不看比例');
  assert.equal(rules.fpsLowerReason(60, [], 8000, 0, 5), '');
  assert.equal(rules.raiseKeep(0.12), 0.17);
  assert.equal(rules.raiseKeep(0.39), 0.4);
  assert.equal(rules.raiseKeep(0.4), 0.4, 'keep 加到上限就停');
  assert.equal(rules.nextFps(60), 30);
  assert.equal(rules.nextFps(60, 8), 30, '優先把 60 退到 30，不一開始就跳到 20');
  assert.equal(rules.nextFps(30), 0, '30 不再直接退 20，改降畫面大小');
  assert.equal(rules.nextFps(20), 0);
  assert.equal(rules.nextFps(30, 8, 480), 20, '只有 480p 才退到 20 張');
  assert.equal(rules.nextFps(24), 0);
  const gaps = (ms, n = 40) => Array.from({ length: n }, () => ms);
  assert.equal(rules.screenHz(gaps(16.67)), 60);
  assert.equal(rules.screenHz(gaps(41.7)), 24);
  assert.equal(rules.screenHz(gaps(41.7, 19)), 0, '樣本不夠不下結論');
  assert.equal(rules.screenHz([...gaps(16.67, 15), ...gaps(50, 25)]), 60, '六成畫不及的 60 Hz 電視仍是 60');
  assert.deepEqual([60, 50, 30, 24].map((hz) => rules.fpsForScreen(60, hz)), [60, 60, 30, 24]);
  assert.equal(rules.fpsForScreen(30, 60), 30, '使用者選 30 就是 30');
  assert.equal(rules.fpsForScreen(60, 0), 60, '量不到就照舊');
  assert.equal(rules.nextHeight(1080), 720);
  assert.equal(rules.nextHeight(720), 480);
  assert.equal(rules.nextHeight(480), 0);
  const list = [0, 1000, 10001];
  rules.trimJumps(list, 10002);
  assert.deepEqual(list, [1000, 10001]);
});

test('慢裝置退階：1080p60→1080p30→720p30→480p30→480p20，不產生 720p20', () => {
  let level = { h: 1080, fps: 60 };
  const seen = [JSON.stringify(level)];
  for (let i = 0; i < 8 && level; i++) {
    level = rules.lowerLevel(level.h, level.fps);
    seen.push(level ? JSON.stringify(level) : 'null');
    if (level) assert.ok(!(level.h >= 720 && level.fps === 20), `不應停在 ${level.h}p${level.fps}`);
  }
  assert.deepEqual(seen, [
    '{"h":1080,"fps":60}', '{"h":1080,"fps":30}', '{"h":720,"fps":30}',
    '{"h":480,"fps":30}', '{"h":480,"fps":20}', 'null',
  ]);
  assert.deepEqual(plain(rules.lowerLevel(720, 60)), { h: 720, fps: 30 });
  assert.deepEqual(plain(rules.lowerLevel(720, 30)), { h: 480, fps: 30 });
  assert.deepEqual(plain(rules.lowerLevel(1080, 20)), { h: 480, fps: 20 }, '舊的 1080p20 不再產生 720p20');
  assert.equal(rules.lowerLevel(480, 20), null);
  assert.equal(rules.lowerLevel(0, 60), null);
});

test('慢裝置往上試也守住 30 張、不回到 720p20', () => {
  assert.deepEqual(plain(rules.climbLevel(480, 20, 720, 60)), { h: 720, fps: 30 });
  assert.deepEqual(plain(rules.climbLevel(720, 20, 1080, 60)), { h: 1080, fps: 30 });
  assert.deepEqual(plain(rules.climbLevel(1080, 20, 1080, 60)), { h: 1080, fps: 30 });
  assert.deepEqual(plain(rules.climbLevel(1080, 30, 1080, 60)), { h: 1080, fps: 60 });
  assert.deepEqual(plain(rules.climbLevel(480, 30, 1080, 60)), { h: 720, fps: 30 });
  assert.deepEqual(plain(rules.climbLevel(480, 20, 480, 60)), { h: 480, fps: 30 });
});

test('4K 階梯：2160p30→1080p60→1080p30→720p30→480p30→480p20，舊記錄相容', () => {
  assert.equal(rules.nextHeight(2160), 1080);
  assert.equal(rules.nextHeightUp(720, 2160), 1080);
  assert.equal(rules.nextHeightUp(1080, 2160), 2160);
  let level = { h: 2160, fps: 30 };
  const seen = [JSON.stringify(level)];
  for (let i = 0; i < 7 && level; i++) {
    level = rules.lowerLevel(level.h, level.fps);
    seen.push(level ? JSON.stringify(level) : 'null');
  }
  assert.deepEqual(seen, [
    '{"h":2160,"fps":30}', '{"h":1080,"fps":60}', '{"h":1080,"fps":30}',
    '{"h":720,"fps":30}', '{"h":480,"fps":30}', '{"h":480,"fps":20}', 'null',
  ]);
  assert.deepEqual(plain(rules.lowerLevel(2160, 60)), { h: 2160, fps: 30 }, '4K 60 先壓成 30');
  assert.deepEqual(plain(rules.climbLevel(1080, 20, 2160, 60)), { h: 1080, fps: 30 }, '舊 1080p20 先守 1080p30，不直接跳 4K');
  assert.deepEqual(plain(rules.climbLevel(1080, 30, 2160, 60)), { h: 1080, fps: 60 });
  assert.deepEqual(plain(rules.climbLevel(1080, 60, 2160, 60)), { h: 2160, fps: 30 });
  assert.deepEqual(plain(rules.climbLevel(2160, 30, 2160, 60)), { h: 2160, fps: 30 });
  assert.equal(rules.capFps(2160, 60), 30);
  assert.equal(rules.capFps(1080, 60), 60);
  const now = 1700000000000;
  assert.deepEqual(plain(rules.planStart(1080, 60, 60, null, now)), { h: 1080, fps: 60 }, '預設仍是 1080p60');
  assert.deepEqual(plain(rules.planStart(2160, 60, 60, null, now)), { h: 2160, fps: 30 }, '4K 只要 30 張');
  assert.deepEqual(plain(rules.planStart(2160, 60, 60, rules.makeFit(1080, 60, now, 0), now)), { h: 1080, fps: 60 });
  assert.deepEqual(plain(rules.planStart(2160, 60, 60, rules.makeFit(1080, 60, now, 60000), now)), { h: 2160, fps: 30 }, '1080p60 穩定後下一場試 4K30');
  assert.deepEqual(plain(rules.planStart(2160, 60, 60, rules.makeFit(1080, 30, now, 60000), now)), { h: 1080, fps: 60 }, '1080p30 先升到 1080p60');
  const saved4k = rules.makeFit(2160, 30, now, 60000);
  assert.deepEqual(plain(rules.planStart(2160, 60, 60, saved4k, now)), { h: 2160, fps: 30 });
  assert.deepEqual(plain(rules.parseFit(JSON.stringify({ h: 2160, fps: 30, at: now }), now)).fps, 30);
  assert.equal(rules.parseFit(JSON.stringify({ h: 2160, fps: 60, at: now }), now).fps, 30, '舊的 2160p60 自動壓成 30');
  assert.equal(rules.parseFit(JSON.stringify({ h: 2160, fps: 30, at: now }), now).h, 2160);
  assert.deepEqual(plain(rules.planStart(1080, 60, 60, rules.makeFit(720, 20, now, 0), now)), { h: 720, fps: 20 }, '舊的 720p20 仍相容');
  assert.deepEqual(plain(rules.planStart(1080, 60, 60, rules.makeFit(1080, 20, now, 0), now)), { h: 1080, fps: 20 }, '舊的 1080p20 仍相容');
});

test('螢幕實際有 1080p 就預設 1080p，只有 720p 才預設 720p', () => {
  assert.equal(rules.compatDefaultHeight(1920, 1080, 1), 1080);
  assert.equal(rules.compatDefaultHeight(960, 540, 2), 1080, 'Android 電視用密度回報 960x540 仍是 1080p');
  assert.equal(rules.compatDefaultHeight(1280, 720, 1), 720);
  assert.equal(rules.compatDefaultHeight(960, 484, 1), 720);
  assert.equal(rules.compatDefaultHeight(2560, 1440, 1), 1080, '超過 1080p 的螢幕相容模式也只到 1080p');
  assert.equal(rules.compatDefaultHeight(0, 0, 2), 720);
  assert.equal(rules.compatDefaultHeight(1920, 1080, NaN), 1080);
});

test('第一張超過 3 秒沒出來就救援要關鍵幀，不等 20 秒', () => {
  assert.equal(rules.firstFrameRescue(false, 0, 5000, 5000), false, '沒有收到封包不算');
  assert.equal(rules.firstFrameRescue(true, 100, 5000, 5000), false, '已經有畫面不算');
  assert.equal(rules.firstFrameRescue(false, 10, 2999, 5000), false, '還沒滿 3 秒');
  assert.equal(rules.firstFrameRescue(false, 10, 3000, 1999), false, '連續要關鍵幀至少隔 2 秒');
  assert.equal(rules.firstFrameRescue(false, 10, 3000, 2000), true);
  assert.equal(rules.firstFrameRescue(false, 10, 3000, -Infinity), true);
});

test('量到的顯示張數：降階仍先守 30 張，不直跳 20', () => {
  assert.equal(rules.nextFps(60, 45), 30);
  assert.equal(rules.nextFps(60, 30), 30);
  assert.equal(rules.nextFps(60, 25), 30);
  assert.equal(rules.nextFps(60, 8), 30);
  assert.equal(rules.nextFps(30, 25), 0);
  assert.equal(rules.nextFps(30, 8), 0);
  assert.equal(rules.nextFps(24, 8), 0);
  assert.equal(rules.nextFps(20, 8), 0);
  assert.equal(rules.fpsBehind({ ms: 4000, recv: 240, shown: 192 }), false, '剛好八成不算');
  assert.equal(rules.fpsBehind({ ms: 4000, recv: 240, shown: 191 }), true);
  assert.equal(rules.fpsBehind({ ms: 3999, recv: 240, shown: 1 }), false, '時間不夠');
  assert.equal(rules.fpsBehind({ ms: 4000, recv: 59, shown: 1 }), false, '收到的張數太少');
});

test('畫面靜止、主機送得很慢：收到幾張才算分母，不會一直降', () => {
  let state = null;
  let lowers = 0;
  let recv = 0;
  let shown = 0;
  for (let i = 0; i < 80; i++) {
    if (i % 4 === 3) { recv++; shown++; } // 每秒只送一張重複幀
    const r = rules.fitStep(state, i * 250, recv, shown);
    state = r.state;
    if (r.lower) lowers++;
  }
  assert.equal(lowers, 0);
  assert.ok(state, '仍有在量');
});

test('解碼器停 3 秒不算（第一次建立 WebRTC 就會這樣）：恢復後重新開始量', () => {
  let state = null;
  let lowers = 0;
  let recv = 0;
  let shown = 0;
  for (let i = 0; i < 40; i++) {
    recv += 15;
    if (i < 4 || i >= 16) shown += 15; // 第 4～15 個 250 ms 完全沒畫出來（3 秒）
    const r = rules.fitStep(state, i * 250, recv, shown);
    state = r.state;
    if (r.lower) lowers++;
  }
  assert.equal(lowers, 0);
});

test('一開場就跟不上：持續 4 秒只顯示 8 張，先降到 30 張（不直跳 20）', () => {
  let state = null;
  let lower = null;
  let recv = 0;
  let shown = 0;
  for (let i = 0; i <= 20 && !lower; i++) {
    if (i > 0) { recv += 15; shown += 2; }
    const r = rules.fitStep(state, i * 250, recv, shown);
    state = r.state;
    if (r.lower) lower = r.lower;
  }
  assert.ok(lower, '要觸發降階');
  assert.equal(lower.recv, 240);
  assert.equal(lower.shown, 32);
  assert.equal(lower.drop, 208);
  assert.equal(lower.ms, 4000);
  assert.equal(lower.fps, 8);
  assert.equal(rules.nextFps(60, lower.fps), 30);
  assert.equal(rules.lowerLevel(1080, 60).fps, 30);
  assert.equal(rules.fpsLowerReason(60, [], 6000, 0, 0, lower), 'slow');
});

test('分頁切走再回來：計時重新算，不把背景時間當成落後', () => {
  assert.equal(rules.fitReset(true, 100), true);
  assert.equal(rules.fitReset(false, 1500), false);
  assert.equal(rules.fitReset(false, 1501), true);
  let r = rules.fitStep(null, 0, 100, 100);
  r = rules.fitStep(r.state, 250, 115, 115);
  assert.equal(r.rate, 60);
  const hidden = rules.fitStep(r.state, 500, null, null);
  assert.equal(hidden.state, null, '看不到畫面就清掉');
  assert.equal(hidden.rate, null);
  // 回來第一次只建立基準，即使絕對張數隔了很久跳一大段也不能當成掉張
  r = rules.fitStep(null, 60000, 5215, 5200);
  assert.equal(r.lower, null);
  // 接著正常顯示，只算回來後的增量
  r = rules.fitStep(r.state, 60250, 5230, 5215);
  assert.equal(r.lower, null);
  assert.equal(r.rate, 60);
});

test('直連用 getStats 的 framesDecoded／framesDropped 判斷，低張數也直接降到 20', () => {
  assert.equal(rules.rtcFitCounts(null, 0), null);
  assert.deepEqual(plain(rules.rtcFitCounts({ framesDecoded: 120, framesDropped: 3 }, 0)), { recv: 123, shown: 120, drop: 3 });
  assert.deepEqual(plain(rules.rtcFitCounts({ framesDecoded: 120, framesDropped: 3 }, 100)), { recv: 123, shown: 100, drop: 23 });
  assert.deepEqual(plain(rules.rtcFitCounts({ framesDecoded: 120 }, 0)), { recv: 120, shown: 120, drop: 0 });
  assert.deepEqual(plain(rules.rtcFitCounts({ framesDecoded: 8, framesDropped: 52 }, 0)), { recv: 60, shown: 8, drop: 52 });
  assert.deepEqual(plain(rules.rtcFitCounts({ framesDecoded: 0, framesDropped: 0 }, 0)), { recv: 0, shown: 0, drop: 0 });

  let state = null;
  let lower = null;
  for (let i = 0; i <= 6 && !lower; i++) {
    const c = rules.rtcFitCounts({ framesDecoded: (i + 1) * 8, framesDropped: (i + 1) * 52 }, 0);
    const r = rules.fitStep(state, i * 1000, c.recv, c.shown);
    state = r.state;
    if (r.lower) lower = r.lower;
  }
  assert.ok(lower, '直連也要降');
  assert.equal(lower.fps, 8);
  assert.equal(rules.nextFps(60, lower.fps), 30);
  assert.equal(rules.lowerLevel(720, 60).fps, 30);
});

test('往上試失敗就隔久一點再試，不要每一場開頭都卡一次', () => {
  const day = 86400000;
  const now = 1700000000000;
  let tries = rules.fitFailed(null, now);
  assert.deepEqual(plain(tries), { fails: 1, retryAt: now }, '第一次可能只是網路頓一下，下一場就能試');
  const start = (at) => plain(rules.planStart(720, 60, 60, rules.makeFit(720, 20, now, 60000, tries), at));
  assert.deepEqual(start(now), { h: 720, fps: 30 });
  tries = rules.fitFailed(tries, now);
  assert.deepEqual(plain(tries), { fails: 2, retryAt: now + day });
  assert.deepEqual(start(now + day - 1), { h: 720, fps: 20 }, '還沒到時間就維持');
  assert.deepEqual(start(now + day), { h: 720, fps: 30 });
  tries = rules.fitFailed(rules.fitFailed(tries, now), now);
  assert.deepEqual(plain(tries), { fails: 3, retryAt: now + 7 * day }, '最久 7 天');
  assert.deepEqual(plain(rules.parseFit('{"h":720,"fps":20,"at":1700000000000,"climb":true}', now)),
    { h: 720, fps: 20, at: now, since: now, climb: true, fails: 0, retryAt: 0 }, '沒有這幾欄也讀得懂');
});

test('每場都玩很短也不會一直停在低的：記得這個等級從什麼時候開始', () => {
  const day = 86400000;
  const now = 1700000000000;
  const read = (rec, at) => rules.parseFit(JSON.stringify(rec), at);
  let tries = rules.fitFailed(rules.fitFailed(null, now), now); // 明天才能再試
  let rec = rules.makeFit(720, 20, now, 0, tries, null);
  for (let d = 1; d <= 6; d++) rec = rules.makeFit(720, 20, now + d * day, 5000, tries, read(rec, now + d * day)); // 每天玩 5 秒
  assert.equal(rec.since, now);
  assert.equal(rec.climb, false);
  assert.deepEqual(plain(rules.planStart(720, 60, 60, rec, now + 7 * day - 1)), { h: 720, fps: 20 });
  assert.deepEqual(plain(rules.planStart(720, 60, 60, rec, now + 7 * day)), { h: 720, fps: 30 }, '滿 7 天試一次');
  // 證明過穩定，但還沒到再試的時間：中間玩一場短的不可以把它忘掉
  const good = rules.makeFit(720, 20, now, 60000, tries, null);
  const after = rules.makeFit(720, 20, now + 1000, 0, tries, read(good, now + 1000));
  assert.equal(after.climb, true);
  assert.deepEqual(plain(rules.planStart(720, 60, 60, after, now + day)), { h: 720, fps: 30 });
  // 換了等級就重新算
  const other = rules.makeFit(720, 30, now + day, 0, tries, read(good, now + day));
  assert.equal(other.since, now + day);
  assert.equal(other.climb, false);
});

test('畫面靜止：不算穩定，恢復時也不可以把靜止的時間算成跟不上', () => {
  let state = null;
  let rate = null;
  const step = (at, recv, shown) => {
    const r = rules.fitStep(state, at, recv, shown);
    state = r.state;
    if (r.rate !== null) rate = r.rate;
    return r.lower;
  };
  for (let i = 0; i <= 8; i++) step(i * 250, i * 15, i * 15);
  assert.equal(rate, 60);
  for (let i = 9; i <= 80; i++) assert.equal(step(i * 250, 120, 120), null); // 靜止 18 秒
  assert.equal(rate, 0, '張數要歸零，外面才不會繼續累積穩定時間');
  assert.equal(step(81 * 250, 190, 130), null, '恢復時擠了一批、掉了一些');
  assert.ok(state.ms <= 2250, `${state.ms}`);
  // 直連的統計一秒（忙的裝置兩秒多）才更新一次：照樣判斷得出跟不上
  for (const every of [4, 9]) {
    state = null;
    let lower = null;
    for (let i = 0; i <= 60 && !lower; i++) {
      const n = Math.floor(i / every) * every;
      lower = step(i * 250, n * 15, n * 3);
    }
    assert.ok(lower, `every ${every}`);
  }
});

test('穩定記錄分開 via、7 天過期、穩定夠久下一場才往上一階', () => {
  const day = 86400000;
  const now = 1700000000000;
  assert.equal(rules.fitKey('ws'), 'viple.compat.fit.ws');
  assert.equal(rules.fitKey('rtc'), 'viple.compat.fit.rtc');
  assert.notEqual(rules.fitKey('ws'), rules.fitKey('rtc'));

  assert.equal(rules.makeFit(480, 20, now, 59999).climb, false, '還沒穩定夠久不往上試');
  assert.equal(rules.makeFit(480, 20, now, 60000).climb, true);
  const rec = rules.makeFit(480, 20, now, 60000);
  const raw = JSON.stringify(rec);
  assert.equal(rules.parseFit(raw, now + 7 * day - 1).fps, 20);
  assert.equal(rules.parseFit(raw, now + 7 * day), null, '滿 7 天就過期');
  assert.equal(rules.parseFit(raw, now - 1), null, '時間在未來不算');
  assert.equal(rules.parseFit('{壞掉', now), null);
  assert.equal(rules.parseFit(JSON.stringify({ h: 720, fps: 60, at: now, climb: false }), now + 8 * day), null);

  const same = rules.makeFit(480, 20, now, 0);
  assert.deepEqual(plain(rules.planStart(720, 60, 60, same, now)), { h: 480, fps: 20 }, '不穩定就從同一個等級開始');
  assert.deepEqual(plain(rules.planStart(720, 60, 60, rec, now)), { h: 720, fps: 30 }, '下一場先往上一階：還原畫面大小且守住 30 張，不回到 720p20');
  const bigger = rules.makeFit(720, 20, now, 60000);
  assert.deepEqual(plain(rules.planStart(720, 60, 60, bigger, now)), { h: 720, fps: 30 }, '再下一場才升張數');
  const maxed = rules.makeFit(720, 60, now, 60000);
  assert.deepEqual(plain(rules.planStart(720, 60, 60, maxed, now)), { h: 720, fps: 60 }, '不會超過設定');
  assert.deepEqual(plain(rules.planStart(720, 60, 60, { h: 1080, fps: 60, at: now, climb: true }, now)), { h: 720, fps: 60 }, '超過目前設定的記錄不用');
  assert.deepEqual(plain(rules.planStart(720, 60, 60, rec, now + 7 * day)), { h: 720, fps: 60 }, '過期就照設定');
  assert.deepEqual(plain(rules.planStart(1080, 60, 60, rules.makeFit(720, 20, now, 60000), now)), { h: 1080, fps: 30 }, '1080p 下一場先守 1080p30');
  const legacy = rules.makeFit(720, 20, now, 0);
  assert.deepEqual(plain(rules.planStart(1080, 60, 60, legacy, now)), { h: 720, fps: 20 }, '舊的 720p20 紀錄仍讀得懂');
  const legacyBig = rules.makeFit(1080, 20, now, 0);
  assert.deepEqual(plain(rules.planStart(1080, 60, 60, legacyBig, now)), { h: 1080, fps: 20 }, '舊的 1080p20 紀錄仍相容');
  const strong = rules.makeFit(1080, 60, now, 60000);
  assert.deepEqual(plain(rules.planStart(1080, 60, 60, strong, now)), { h: 1080, fps: 60 }, '強裝置照舊 1080p60');

  const wsOld = JSON.stringify({ h: 720, fps: 30, at: now - 1000, climb: false });
  const rtcNew = JSON.stringify({ h: 480, fps: 20, at: now, climb: false });
  assert.equal(rules.pickFit(wsOld, rtcNew, true, now).fps, 20, '兩條路分開記，用最近一場實際走的');
  assert.equal(rules.pickFit(JSON.stringify({ h: 720, fps: 30, at: now, climb: false }), JSON.stringify({ h: 480, fps: 20, at: now - 1000, climb: false }), true, now).fps, 30);
  assert.equal(rules.pickFit(wsOld, rtcNew, false, now).fps, 30, '沒有 WebRTC 不看 rtc 的記錄');
  const rtcExpired = JSON.stringify({ h: 480, fps: 20, at: now - 7 * day, climb: false });
  assert.equal(rules.pickFit(wsOld, rtcExpired, true, now).fps, 30, '過期的 rtc 記錄不算');
});

test('畫面卡住：先要關鍵幀、至少隔兩秒、連續三次才降一階，到底不再要', () => {
  assert.equal(rules.showStalled(0, 5000), false, '沒有新包不算');
  assert.equal(rules.showStalled(1, 699), false);
  assert.equal(rules.showStalled(1, 700), false, '只差幾張在解碼管線裡不算');
  assert.equal(rules.showStalled(21, 700, 30), true, '節奏正常、積壓超過管線深度才算卡住');
  assert.equal(rules.stallAction(false, 0, 10000, 0, false), '');
  assert.equal(rules.stallAction(true, 0, 1000, 0, false), '');
  assert.equal(rules.stallAction(true, 0, 2000, 0, false), 'key');
  assert.equal(rules.stallAction(true, 2, 6000, 4000, false), 'key');
  assert.equal(rules.stallAction(true, 3, 6000, 4000, false), 'slow');
  assert.equal(rules.stallAction(true, 3, 6000, 4000, true), '', '降到底不要再要關鍵幀');
});

test('靜止稀疏的收到節奏不算卡住：log 的 3 張與 38 張都不降級，密集卡死仍算', () => {
  // 第一行 log：要求 60 張，700 ms 只到 3 張（約 4.3 張/秒），不能當卡住
  assert.equal(rules.showStalled(3, 700, 60, 3, 700), false);
  assert.equal(rules.stallKind(3, 700, 60, 3, 700), '', '3 張還在管線深度內');
  // 第二行 log：重開後 11 秒到 38 張（約 3.5 張/秒），要求 30 張也要一半以上才算
  assert.equal(rules.showStalled(38, 11000, 30, 4, 1000), false, '最近一秒只有幾張');
  assert.equal(rules.stallKind(38, 11000, 30, 4, 1000), 'sparse', '稀疏最多只要關鍵幀');
  // 真的卡死：最近一段節奏正常（30 張/秒）且積壓超過管線深度
  assert.equal(rules.showStalled(21, 700, 30, 21, 700), true);
  assert.equal(rules.stallKind(21, 700, 30, 21, 700), 'stall');
  assert.equal(rules.showStalled(21, 700, 30, 10, 700), false, '一半以下不算');
  assert.equal(rules.showStalled(21, 700, 30, 11, 700), true, '剛好一半以上算');
  assert.equal(rules.showStalled(6, 700, 30, 6, 700), false, '管線深度內不算');
  assert.equal(rules.showStalled(7, 700, 30, 7, 700), false, '7 張 / 0.7 秒 = 10 張/秒，低於一半');
  assert.equal(rules.recvDense(15, 1000, 30), true);
  assert.equal(rules.recvDense(14, 1000, 30), false);
});

test('稀疏→動態：最近一段恢復正常節奏就會判卡住；動態→稀疏：舊的密集紀錄淡出後不誤判', () => {
  // 最近收到清單（與 Player.arriveTimes 相同）：0~3 秒稀疏（每 300 ms 一張），接著 4 秒密集（每 33 ms 一張）
  const times = [];
  let t = 0;
  for (let k = 0; k < 10; k++) { t += 300; times.push(t); }
  const windowSpan = (at, quiet) => Math.min(1000, quiet);
  const recent = (at, quiet) => {
    const span = windowSpan(at, quiet);
    return { n: rules.arrivalsSince(times, at, span), ms: span };
  };
  let quiet = 3000;
  let r = recent(t, quiet);
  assert.equal(rules.stallKind(38, quiet, 30, r.n, r.ms), 'sparse', '稀疏期間不降級');
  for (let k = 0; k < 60; k++) times.push(t + (k + 1) * 33);
  const afterDynamic = t + 2000;
  quiet = 5000;
  r = recent(afterDynamic, quiet);
  assert.equal(rules.showStalled(38 + 60, quiet, 30, r.n, r.ms), true, '稀疏→動態後最近節奏夠密就判卡住');
  // 反過來：密集 1 秒後轉稀疏，最近一段（從上次畫面變動起算）只剩稀疏張數
  const sparseTimes = [];
  for (let k = 0; k < 30; k++) sparseTimes.push(k * 33);
  const switchAt = 1000;
  for (let k = 0; k < 8; k++) sparseTimes.push(switchAt + (k + 1) * 140);
  const from = (at, list) => {
    const quietAt = at - 100;
    const span = Math.min(1000, quietAt);
    return { n: rules.arrivalsSince(list, at, span), ms: span };
  };
  let rr = from(switchAt + 1200, sparseTimes);
  assert.equal(rules.showStalled(7, 1200, 30, rr.n, rr.ms), false, '動態→稀疏後不可因舊的密集紀錄誤判');
  assert.equal(rules.stallKind(7, 1200, 30, rr.n, rr.ms), 'sparse');
});

test('稀疏時每張長度用實際到達間隔，時間軸不因 MAX_DUR_US 提早見底；追趕跳轉不跳過稀疏畫面', () => {
  assert.equal(rules.frameDurationUs(16667, 16), 16667, '密集照時間戳');
  assert.equal(rules.frameDurationUs(15000, 0), 15000, '同步測試或突發用時間戳');
  assert.equal(rules.frameDurationUs(140000, 140), 140000, '稀疏用實際 140 ms 間隔，不截成 100 ms');
  assert.equal(rules.frameDurationUs(5000000, 200), 200000, '5 fps 重複幀的 200 ms 要涵蓋');
  assert.equal(rules.frameDurationUs(9999999, 2000), 250000, '很久才一張也只留 250 ms，變化不必等超過 0.5 秒');
  assert.equal(rules.frameDurationUs(500, 16), 1000, '最小 1 ms');
  assert.equal(rules.frameDurationUs(200000, 100), 100000, '等於 100 ms 還算密集，照舊上限');
  const times = [1000, 1100, 1240, 1380];
  assert.equal(rules.arrivalsSince(times, 1380, 1000), 4);
  assert.equal(rules.arrivalsSince(times, 1380, 300), 3);
  assert.equal(rules.arrivalsSince(times, 1500, 300), 2);
  assert.equal(rules.arrivalsSince(times, 1500, 200), 1);
  assert.equal(rules.shouldJumpLive(1.5, 0.12, 30, 30), true, '節奏正常才追趕跳轉');
  assert.equal(rules.shouldJumpLive(1, 0.12, 14, 30), false, '稀疏時不要跳過還沒顯示的畫面');
  assert.equal(rules.shouldJumpLive(0.2, 0.12, 30, 30), false, '沒落後不跳');
});

test('跳播放位置只挑附近有關鍵幀的位置，沒有就等', () => {
  assert.equal(rules.jumpTarget([], 10, 1.5), null);
  assert.equal(rules.jumpTarget([1], 10, 1.5), null, '十秒前的關鍵幀不近');
  assert.equal(rules.jumpTarget([9], 10, 1.5), 10, '關鍵幀在目標前面一點：跳到目標');
  assert.equal(rules.jumpTarget([10.2], 10, 1.5), 10.2, '關鍵幀在目標後面：跳到關鍵幀');
  assert.equal(rules.jumpTarget([1, 9.5, 20], 10, 1.5), 10);
  assert.equal(rules.jumpTarget([8.4, 9.1], 10, 1.5), 10, '挑最近的');
});

test('keep 上下限依 fps 張數算；停過或跳過的教訓記住，兩分鐘才降一階', () => {
  assert.equal(rules.keepMin(60), 0.167);
  assert.equal(rules.keepMin(30), 0.333);
  assert.equal(rules.keepMax(60), 0.4);
  assert.equal(rules.keepMax(30), 0.6);
  assert.equal(rules.keepMin(24), 0.417);
  assert.equal(rules.raiseKeep(0.333, 30), 0.383);
  assert.equal(rules.raiseKeep(0.57, 30), 0.6);
  assert.equal(rules.keepStable(0.383, 15000, 30, 0.383), 0.383, '提高的下限不讓 keep 降回去');
  const floor = rules.raiseKeepFloor(rules.keepMin(30), 0.333, 30);
  assert.equal(floor, 0.383, '停在 0.333 過就把下限提高到多一階');
  assert.equal(rules.raiseKeepFloor(floor, 0.583, 30), 0.6);
  assert.equal(rules.relaxKeepFloor(floor, 119999, 30), 0.383, '不滿兩分鐘不降');
  assert.equal(rules.relaxKeepFloor(floor, 120000, 30), 0.333, '很久沒事才降一階');
  assert.equal(rules.relaxKeepFloor(rules.keepMin(30), 300000, 30), 0.333);
  // 目標前面有夠近的關鍵幀就跳目標，不要為了比較近而跳到後面的關鍵幀
  assert.equal(rules.jumpTarget([9.6, 10.1], 10, 1.5), 10, '前面有夠近的關鍵幀優先跳到目標');
  assert.equal(rules.jumpTarget([8.3, 10.1], 10, 1.5), 10.1, '前面沒有夠近的才用後面的');
  assert.equal(rules.jumpTarget([8.4, 10.1, 10.3], 10, 1.5), 10.1, '後面挑最近的一張');
  // 緩衝不足放慢補回、到 keep 才回原速，有遲滯；稀疏時不放慢
  assert.equal(rules.chaseRate(0.1, 0.333, 1), 0.9);
  assert.equal(rules.chaseRate(0.3, 0.333, 0.9), 0.9, '還沒補到 keep 繼續慢，不來回切');
  assert.equal(rules.chaseRate(0.333, 0.333, 0.9), 1, '補到 keep 回原速');
  assert.equal(rules.chaseRate(0.2, 0.25, 1.2), 1, '原本追上就回原速');
  assert.equal(rules.chaseRate(0.1, 0.333, 1, true), 1, '稀疏時不放慢');
  assert.equal(rules.chaseRate(0.1, 0.333, 1, 30, true), 1, '支援 (lag, keep, rate, fps, sparse)');
  assert.equal(rules.chaseRate(0.1, 0.333, 0.9, true), 1, '稀疏時解除放慢');
  assert.equal(rules.sparseLive([9000, 9500], 10000, 30), true, '兩張隔很久算稀疏');
  assert.equal(rules.sparseLive([9670, 9700, 9732], 10000, 30), false, '密集不算稀疏');
  assert.equal(rules.sparseLive([9990], 10000, 30), false, '開場樣本不夠不當稀疏');
});

test('keep 穩定 15 秒沒見底才慢慢降，最低依 fps 算（60 張約 10 張＝0.167 秒）', () => {
  assert.equal(rules.keepStable(0.3, 14999), 0.3);
  assert.equal(rules.keepStable(0.3, 15000), 0.25);
  assert.equal(rules.keepStable(0.17, 15000), 0.167);
  assert.equal(rules.keepStable(0.167, 30000), 0.167);
  assert.equal(rules.keepStable(0.6, 15000, 30), 0.55);
  assert.equal(rules.keepStable(0.333, 30000, 30), 0.333);
  assert.equal(rules.keepStable(0.45, 15000, 30, 0.4), 0.4, '記住的下限不讓 keep 降回去');
});

test('畫面張數看 mozPaintedFrames，沒有才看 getVideoPlaybackQuality', () => {
  assert.equal(rules.displayedFrames({ mozPaintedFrames: 12, getVideoPlaybackQuality: () => ({ totalVideoFrames: 99 }) }), 12);
  assert.equal(rules.displayedFrames({ getVideoPlaybackQuality: () => ({ totalVideoFrames: 99 }) }), 99);
  const quality = (total, dropped) => ({ mozPaintedFrames: 0, getVideoPlaybackQuality: () => ({ totalVideoFrames: total, droppedVideoFrames: dropped }) });
  assert.equal(rules.displayedFrames(quality(20, 0)), 20, '桌面不動時一秒只有 5 張，剛開場也不能當成卡住');
  assert.equal(rules.displayedFrames(quality(0, 0)), 0, '一張都還沒解出來');
  assert.equal(rules.displayedFrames(quality(200, 20)), 180, '一直是 0 代表這個計數沒在算');
  assert.equal(rules.displayedFrames(quality(200, 200)), 0, '解出來全丟掉還是沒有畫面');
  assert.equal(rules.displayedFrames({ mozDecodedFrames: 7 }), 7);
  assert.equal(rules.displayedFrames({}), null);
});

test('WebRTC 接上三秒沒有畫面就退回', () => {
  assert.equal(rules.rtcPictureMissing(false, 5000, 0, 0, 3000), false);
  assert.equal(rules.rtcPictureMissing(true, 2999, 0, 0, 3000), false);
  assert.equal(rules.rtcPictureMissing(true, 3000, 0, 0, 3000), true);
  assert.equal(rules.rtcPictureMissing(true, 3000, 1, 0, 3000), false);
  assert.equal(rules.rtcPictureMissing(true, 3000, null, 0, 3000), true, '量不到時看播放位置有沒有前進');
  assert.equal(rules.rtcPictureMissing(true, 3000, null, 2, 3000), false);
  // 有的裝置不算「畫到螢幕的張數」：0 不能當成沒有畫面
  assert.equal(rules.rtcPictures({ mozPaintedFrames: 0 }, {}), null);
  assert.equal(rules.rtcPictures({ mozPaintedFrames: 0 }, { framesDecoded: 90 }), 90);
  assert.equal(rules.rtcPictures({ mozPaintedFrames: 0 }, { framesDecoded: 0 }), 0, '真的一張都沒解出來');
});

test('分頁切走再回來，直連的等待時間重新算', () => {
  assert.equal(rules.rtcAway(true, 0), true);
  assert.equal(rules.rtcAway(false, 150), false);
  assert.equal(rules.rtcAway(false, 4000), true, '手機切走時計時器整個停住，回來才看得到間隔');
});

test('觸控板：一指移動、輕點左鍵、兩指輕點右鍵、拖曳與門檻', () => {
  assert.equal(rules.padClickButton(1), 1);
  assert.equal(rules.padClickButton(2), 3);
  assert.equal(rules.padClickButton(3), 2);
  assert.equal(rules.padClickButton(4), 0);
  assert.equal(rules.padClickOk(false, 14, 350), true);
  assert.equal(rules.padClickOk(false, 15, 350), false);
  assert.equal(rules.padClickOk(false, 14, 351), false);
  assert.equal(rules.padClickOk(true, 0, 10), false);
  assert.equal(rules.padSlopSkip(5.9, 199), true);
  assert.equal(rules.padSlopSkip(6, 100), false);
  assert.equal(rules.padSlopSkip(1, 200), false);
  assert.equal(rules.padDragStart({ t: 100, x: 0, y: 0 }, 30, 40, 200), true, '280ms、60px 內');
  assert.equal(rules.padDragStart({ t: 100, x: 0, y: 0 }, 30, 40, 381), false);
  assert.equal(rules.padDragStart({ t: 100, x: 0, y: 0 }, 60, 0, 200), false);
  assert.equal(rules.padDragStart(null, 0, 0, 0), false);
  assert.equal(rules.padGain(0, 0), 1);
  assert.ok(Math.abs(rules.padGain(13, 0) - 1.9) < 1e-9);
  assert.ok(Math.abs(rules.padGain(100, 0) - 2.8) < 1e-9, '加速有上限');
  assert.equal(rules.padWheelStep(7.9), 0);
  assert.equal(rules.padWheelStep(-8.2), -8);
});

test('RTCPeerConnection 能力要功能偵測，不收就退回 MSE', () => {
  const old = { RTCPeerConnection: { prototype: { setRemoteDescription() {}, createAnswer() {}, setLocalDescription() {} } }, MediaStream: function () {} };
  assert.equal(rules.rtcCanUse(old), false, '沒有 ontrack');
  const modern = { RTCPeerConnection: { prototype: { ontrack: null, setRemoteDescription() {}, createAnswer() {}, setLocalDescription() {} } }, MediaStream: function () {} };
  assert.equal(rules.rtcCanUse(modern), true);
  assert.equal(rules.rtcCanUse({ RTCPeerConnection: modern.RTCPeerConnection }), false, '沒有 MediaStream');
  assert.equal(rules.rtcCanUse(null), false);
});

test('沒有 MediaSource 但有可用的 WebRTC 就直接播，失敗要說明不能一直等', () => {
  const env = { RTCPeerConnection: { prototype: { ontrack: null, setRemoteDescription() {}, createAnswer() {}, setLocalDescription() {} } }, MediaStream: function () {} };
  const docSrc = { createElement: () => ({ srcObject: null }) };
  const docMoz = { createElement: () => ({ mozSrcObject: null }) };
  const docOld = { createElement: () => ({}) };
  assert.equal(rules.rtcVideoCanUse(env, docSrc), true);
  assert.equal(rules.rtcVideoCanUse(env, docMoz), true);
  assert.equal(rules.rtcVideoCanUse(env, docOld), false);
  assert.equal(rules.rtcVideoCanUse(null, docSrc), false);
  assert.equal(rules.rtcVideoCanUse(env, { createElement() { throw new Error('old'); } }), false);
  assert.equal(rules.playbackMode(true, false), 'mse');
  assert.equal(rules.playbackMode(true, true), 'mse', '有 MSE 維持原來先 WS 再換直連');
  assert.equal(rules.playbackMode(false, true), 'rtc', '沒有 MSE 但有 WebRTC 直接播');
  assert.equal(rules.playbackMode(false, false), '', '兩者都沒有不能播');
  assert.equal(rules.rtcFailureAction(true, true), 'ws');
  assert.equal(rules.rtcFailureAction(true, false), 'close');
  assert.equal(rules.rtcFailureAction(false, true), 'fail');
  assert.equal(rules.rtcFailureAction(false, false), 'fail', '沒有 MSE 不能退回 WebSocket 一直轉圈');
  assert.equal(rules.rtcFailText('codec'), 'err_no_common_codec');
  assert.equal(rules.rtcFailText('no_video'), 'err_no_video');
  assert.equal(rules.rtcFailText('connect'), 'err_connection_failed');
});

test('offer 要有 H.264 的影像軌才收', () => {
  const ok = 'v=0\r\nm=audio 9 UDP/TLS/RTP/SAVPF 111\r\nm=video 9 UDP/TLS/RTP/SAVPF 96\r\na=rtpmap:96 H264/90000\r\n';
  assert.equal(rules.offerHasH264(ok), true);
  assert.equal(rules.offerHasH264('m=video 9 UDP/TLS/RTP/SAVPF 98\r\na=rtpmap:98 H265/90000\r\n'), false);
  assert.equal(rules.offerHasH264('m=audio 9 UDP/TLS/RTP/SAVPF 111\r\na=rtpmap:111 opus/48000/2\r\n'), false);
  assert.equal(rules.offerHasH264(null), false);
});

test('answer 的影像要是 active 的 H.264，不能是 inactive 的 VP8', () => {
  const good = 'v=0\r\nm=video 9 UDP/TLS/RTP/SAVPF 97\r\na=recvonly\r\na=mid:video\r\na=rtpmap:97 H264/90000\r\n';
  const bad = 'v=0\r\nm=video 0 UDP/TLS/RTP/SAVPF 120\r\na=inactive\r\na=mid:video\r\na=rtpmap:120 VP8/90000\r\n';
  const inactive = 'v=0\r\nm=video 9 UDP/TLS/RTP/SAVPF 97\r\na=inactive\r\na=rtpmap:97 H264/90000\r\n';
  assert.equal(rules.answerHasH264(good), true);
  assert.equal(rules.answerHasH264(bad), false);
  assert.equal(rules.answerHasH264(inactive), false);
  assert.equal(rules.answerHasH264(''), false);
});

test('getStats 缺欄位就不要填，有才換算平均 jitter buffer 與掉張', () => {
  assert.deepEqual(plain(rules.rtcStatFields(null)), {});
  assert.deepEqual(plain(rules.rtcStatFields({ type: 'inbound-rtp' })), {});
  assert.deepEqual(plain(rules.rtcStatFields({ framesDecoded: 15 })), { framesDecoded: 15 });
  const f = plain(rules.rtcStatFields({ framesDecoded: 120, framesDropped: 3, jitterBufferDelay: 0.25, jitterBufferEmittedCount: 100 }));
  assert.deepEqual(f, { framesDecoded: 120, framesDropped: 3, jb: 3 });
  assert.deepEqual(plain(rules.rtcStatFields({ jitterBufferDelay: 0.25, jitterBufferEmittedCount: 0 })), {});
});

test('播放位置真的前進才算有畫面', () => {
  assert.equal(rules.rtcAdvancing(null, 1), false);
  assert.equal(rules.rtcAdvancing(1, 1), false);
  assert.equal(rules.rtcAdvancing(1, 1.0005), false);
  assert.equal(rules.rtcAdvancing(1, 1.01), true);
});

test('電視與 Android 遙控器的返回鍵，Escape 與其他按鍵不算', () => {
  assert.equal(rules.isBackKey(461, ''), true, 'LG webOS');
  assert.equal(rules.isBackKey(10009, ''), true, 'Samsung Tizen');
  assert.equal(rules.isBackKey(4, ''), true, 'Android');
  assert.equal(rules.isBackKey(0, 'BrowserBack'), true);
  assert.equal(rules.isBackKey(0, 'GoBack'), true);
  assert.equal(rules.isBackKey(27, 'Escape'), false);
  assert.equal(rules.isBackKey(13, 'Enter'), false);
  assert.equal(rules.isBackKey(37, 'ArrowLeft'), false);
});

test('自動播放被擋才顯示點一下開始，AbortError 不算', () => {
  assert.equal(rules.playRefused({ name: 'NotAllowedError' }), true);
  assert.equal(rules.playRefused({ name: 'PermissionDeniedError' }), true);
  assert.equal(rules.playRefused({ name: 'SecurityError' }), true);
  assert.equal(rules.playRefused({ name: 'AbortError' }), false);
  assert.equal(rules.playRefused(null), false);
  assert.equal(rules.playRefused({}), false);
  assert.equal(rules.tapStartText({ tapStart: 'タップして開始' }, { tapStart: 'Tap to start' }), 'タップして開始');
  assert.equal(rules.tapStartText({}, { tapStart: 'Tap to start' }), 'Tap to start', '目前語言沒有就用英文');
  assert.equal(rules.tapStartText({}, {}), 'tapStart', '兩邊都沒有時退回 key，不是 undefined');
});

test('字串讀不到就退回英文，英文也沒有就退回 key', () => {
  const en = { a: 'A' };
  assert.equal(rules.pickText({ a: '甲' }, en, 'a'), '甲');
  assert.equal(rules.pickText({}, en, 'a'), 'A');
  assert.equal(rules.pickText({ a: '' }, en, 'a'), 'A');
  assert.equal(rules.pickText(null, en, 'a'), 'A');
  assert.equal(rules.pickText({}, {}, 'a'), 'a');
  assert.equal(rules.pickText(null, null, 'a'), 'a');
  assert.notEqual(rules.pickText({}, {}, 'missing'), undefined);
});

test('所有語言的 key 一致，tapStart 與 compatNoDecoder 每種語言都有', () => {
  const browserDir = path.join(here, '../../../src_assets/common/assets/browser');
  const i18n = fs.readFileSync(path.join(browserDir, 'i18n.js'), 'utf8');
  const cut = i18n.indexOf('const EN = {');
  const end = i18n.indexOf('const NAMES = {');
  const zh = rules.parseStrings(i18n.slice(0, cut));
  const en = rules.parseStrings(i18n.slice(cut, end));
  assert.deepEqual(Object.keys(zh).sort(), Object.keys(en).sort(), '繁中與英文 key 要一致');
  assert.equal(zh.tapStart, '點一下開始');
  assert.ok(zh.compatNoDecoder.length > 0);
  assert.ok(en.tapStart && en.compatNoDecoder);
  const langDir = path.join(browserDir, 'lang');
  const ids = fs
    .readdirSync(langDir)
    .filter((f) => f.endsWith('.js'))
    .map((f) => f.slice(0, -3))
    .sort();
  assert.equal(ids.length, 21);
  for (const id of ids) {
    const text = rules.parseStrings(fs.readFileSync(path.join(langDir, id + '.js'), 'utf8'));
    assert.deepEqual(Object.keys(text).sort(), Object.keys(en).sort(), `${id} 的 key 要跟英文一致`);
    for (const key of ['tapStart', 'compatNoDecoder', 'sDesktopMode', 'sDesktopModeHint', 'streamDesktop']) {
      assert.ok(typeof text[key] === 'string' && text[key].length > 0, `${id} 缺 ${key}`);
    }
    assert.equal(rules.tapStartText(text, en), text.tapStart, `${id} 的點一下開始要讀得到`);
  }
});

test('預設桌面模式純函式（相容版）：手寫 Desktop 優先、沒有 Desktop 回清單、手把邊緣觸發', () => {
  const manual = { id: 1, title: 'Desktop' };
  const steam = { id: 2, title: 'Desktop', source: 'steam-auto' };
  assert.equal(rules.pickDesktopApp([steam, manual]), manual);
  assert.equal(rules.pickDesktopApp([{ id: 3, title: 'Game' }]), null);
  assert.equal(rules.pickDesktopApp([{ id: 4, title: 'Desktop', hidden: true }]), null);
  assert.deepEqual(plain(rules.desktopHomeChoice(false, [manual])), { kind: 'list', app: null });
  assert.equal(rules.desktopHomeChoice(true, [manual]).kind, 'desktop');
  assert.equal(rules.desktopHomeChoice(true, []).kind, 'list');
  const pad = (buttons, axes = []) => ({ buttons: buttons.map((p) => ({ pressed: p })), axes });
  let r = rules.padUiAction(rules.padUiNeutral(), pad([true]));
  assert.equal(r.action, 'activate');
  assert.equal(rules.padUiAction(r.state, pad([true])).action, null, '按住不重複');
  assert.equal(rules.padUiAction(rules.padUiNeutral(), pad([], [0.9, 0])).action, 'next');
  assert.equal(rules.padUiAction(rules.padUiNeutral(), pad([], [-0.9, 0])).action, 'prev');
});

test('相容版：主機要驗證碼時每個新分頁都要輸入 6 位數，配對碼只收 8 位', () => {
  let need = true;
  let answer = 403;
  const posted = [];
  const session = new Map();
  const env = makeCompatEnv({
    mse: true,
    xhr(method, url) {
      if (method === 'POST') { posted.push(url); if (answer === 204) need = false; return { status: answer, body: '' }; }
      if (url === 'api/me') return need ? { status: 403, body: '{"error":"otp"}' } : { status: 200, body: JSON.stringify({ host: { name: 'Fake Host' }, busy: null, login: true }) };
      return undefined;
    },
  });
  env.sandbox.sessionStorage = { getItem: (k) => (session.has(k) ? session.get(k) : null), setItem: (k, v) => session.set(k, String(v)) };
  env.load();
  const box = () => env.find('.code')[0];
  const press = () => env.find('.primary')[0].onclick();
  assert.ok(env.root.textContent.includes('Enter your code'));
  box().value = '12345678'; press();
  assert.equal(posted.length, 0, '8 位不是驗證碼');
  box().value = '012 345'; press();
  assert.deepEqual(posted, ['api/login']);
  assert.ok(env.root.textContent.includes('wrong or was already used') && box().value === '');
  answer = 423; box().value = '012345'; press();
  assert.ok(env.root.textContent.includes('locked'));
  answer = 204; box().value = '012345'; press();
  assert.equal(env.find('.code').length, 0, '登入後看到清單');
  assert.ok(env.root.textContent.includes('Fake Host'));
  // 登入 cookie 還有效，但這是新開的分頁
  session.clear();
  const again = makeCompatEnv({ mse: true, xhr: (m, url) => (url === 'api/me' ? { status: 200, body: JSON.stringify({ host: { name: 'Fake Host' }, busy: null, login: true }) } : undefined) });
  again.sandbox.sessionStorage = env.sandbox.sessionStorage;
  again.load();
  assert.equal(again.find('.code').length, 1);
  // 沒有配對：8 位才送
  const fresh = makeCompatEnv({ mse: true, xhr: (m, url) => { if (m === 'POST') { posted.push(url); return { status: 403, body: '' }; } return url === 'api/me' ? { status: 401, body: '' } : undefined; } });
  fresh.load();
  posted.length = 0;
  fresh.find('.code')[0].value = '012345'; fresh.find('.primary')[0].onclick();
  assert.equal(posted.length, 0, '6 位數不能配對');
  fresh.find('.code')[0].value = '12345678'; fresh.find('.primary')[0].onclick();
  assert.deepEqual(posted, ['api/pair']);
});

test('相容版預設桌面模式：只有大按鈕、忙線橫幅與設定還在、焦點在按鈕上、遙控器 OK 就開始', () => {
  const env = makeCompatEnv({
    mse: true, touch: true,
    xhr(method, url) {
      if (url === 'api/me') return { status: 200, body: JSON.stringify({ host: { name: 'Fake Host' }, busy: { owner: 'Someone' } }) };
      if (url === 'api/apps') return { status: 200, body: JSON.stringify([{ id: 2, title: 'Desktop', source: 'steam-auto' }, { id: 1, title: 'Desktop' }, { id: 3, title: 'Game', source: 'steam-auto' }]) };
      return undefined;
    },
  });
  env.sandbox.localStorage.setItem('viple.compat', JSON.stringify({ desktopMode: true }));
  env.load();
  assert.equal(env.find('.poster').length, 0, '不列應用程式');
  assert.equal(env.find('.filters').length, 0, '不顯示分頁與搜尋列');
  const btns = env.find('.desktop-stream');
  assert.equal(btns.length, 1);
  assert.equal(btns[0].textContent, 'Stream the desktop');
  assert.ok(env.root.textContent.includes('Someone'), '別人正在用的資訊還在畫面上');
  assert.equal(env.find('.desktop-toggle')[0].getAttribute('aria-checked'), 'true');
  assert.equal(env.document.activeElement, btns[0], '畫面打開時焦點就在按鈕上');
  env.document.dispatchKey(13, 'Enter'); // 遙控器 OK
  assert.ok(env.sockets.length > 0, '跟點清單裡的 Desktop 一樣開始串流');
});

test('相容版預設桌面模式：清單裡沒有 Desktop 就照原本顯示清單', () => {
  const env = makeCompatEnv({});
  env.sandbox.localStorage.setItem('viple.compat', JSON.stringify({ desktopMode: true }));
  env.load(); // 假主機只給 Compat App 一款，沒有 Desktop
  assert.equal(env.find('.desktop-stream').length, 0);
  assert.ok(env.find('.poster').length >= 1, '照原本顯示清單');
});

test('相容版預設桌面模式：同一個設定鍵，現代頁的 viple.settings 開了這邊也開', () => {
  const env = makeCompatEnv({
    xhr(method, url) {
      if (url === 'api/apps') return { status: 200, body: JSON.stringify([{ id: 1, title: 'Desktop' }]) };
      return undefined;
    },
  });
  env.sandbox.localStorage.setItem('viple.settings', JSON.stringify({ desktopMode: true }));
  env.load();
  assert.equal(env.find('.desktop-stream').length, 1);
});

test('相容版桌面模式開關：關掉立刻回清單，兩個存的地方都更新', () => {
  const env = makeCompatEnv({
    xhr(method, url) {
      if (url === 'api/apps') return { status: 200, body: JSON.stringify([{ id: 1, title: 'Desktop' }, { id: 3, title: 'Game', source: 'steam-auto' }]) };
      return undefined;
    },
  });
  env.sandbox.localStorage.setItem('viple.compat', JSON.stringify({ desktopMode: true }));
  env.load();
  assert.equal(env.find('.desktop-stream').length, 1);
  env.find('.desktop-toggle')[0].click();
  assert.equal(env.find('.desktop-stream').length, 0, '關掉就不再顯示大按鈕');
  assert.ok(env.find('.poster').length >= 1, '立刻回到清單，不必重整');
  assert.equal(JSON.parse(env.sandbox.localStorage.getItem('viple.compat')).desktopMode, false);
  assert.equal(JSON.parse(env.sandbox.localStorage.getItem('viple.settings')).desktopMode, false);
});

test('相容版桌面模式手把：方向鍵換焦點、A 確認開始', () => {
  const mk = () => {
    const padState = { connected: true, buttons: Array.from({ length: 16 }, () => ({ pressed: false })), axes: [0, 0] };
    const env = makeCompatEnv({
      mse: true, touch: true,
      xhr(method, url) {
        if (url === 'api/apps') return { status: 200, body: JSON.stringify([{ id: 1, title: 'Desktop' }]) };
        return undefined;
      },
    });
    env.sandbox.localStorage.setItem('viple.compat', JSON.stringify({ desktopMode: true }));
    env.sandbox.navigator.getGamepads = () => [padState];
    env.load();
    return { env, padState };
  };
  const move = mk();
  const btn = move.env.find('.desktop-stream')[0];
  assert.equal(move.env.document.activeElement, btn);
  move.env.advance(150);
  move.padState.buttons[15].pressed = true; // 十字鍵右
  move.env.advance(150);
  assert.notEqual(move.env.document.activeElement, btn, '方向鍵把焦點移開');
  const confirm = mk();
  confirm.padState.buttons[0].pressed = true; // 畫面打開時 A 就按著（剛結束串流）
  confirm.env.advance(300);
  assert.equal(confirm.env.sockets.length, 0, '開頁前就按著的不算');
  confirm.padState.buttons[0].pressed = false;
  confirm.env.advance(150);
  confirm.padState.buttons[0].pressed = true; // 放開再按
  confirm.env.advance(150);
  assert.ok(confirm.env.sockets.length > 0, 'A 就開始串流桌面的那一場');
});

test('Player 稀疏檢查：log 的 3 張與 38 張不降級、稀疏→動態會救、動態→稀疏不誤判', () => {
  const env = makeCompatEnv({ mse: true, touch: true });
  env.load();
  env.find('.poster')[0].click();
  const p = env.sandbox.vipleCompat.player;
  const calls = { key: 0, slow: 0 };
  p.started = true;
  p.video.mozPaintedFrames = 0;
  p.cb = { key() { calls.key++; }, slow() { calls.slow++; }, note() {} };
  p.stallBottom = false;
  p.lastDisp = 0;
  const reset = (at, recv, arriveTimes, fps, quietMs = 700) => {
    p.config = { fps };
    p.recv = recv;
    p.recvAtDisp = 0;
    p.dispAt = at - quietMs;
    p.arriveTimes = arriveTimes;
    p.stallCheckAt = at - 100;
    p.stallKeys = 0;
    p.lastStallAt = -1e9;
    p.lastStallKeyAt = -1e9;
    p.keyAskAt = -1e9;
  };
  const dense = (at, n, ms) => Array.from({ length: n }, (_, i) => at - ms + (i * ms) / n);
  // 第一行 log：60 張要求、700 ms 到 3 張
  reset(1700, 3, [1100, 1400, 1700], 60);
  assert.equal(p.checkStall(1700), false);
  assert.equal(calls.slow, 0, '3 張不能降級');
  assert.equal(calls.key, 0, '張數還在管線深度內不用關鍵幀');
  // 第二行 log：30 張要求、11 秒只到 38 張（最近一秒約 4 張）
  reset(11000, 38, [8500, 9100, 9700, 10300, 10900], 30, 11000);
  assert.equal(p.checkStall(11000), false);
  assert.equal(calls.slow, 0, '稀疏不降級也不重開');
  assert.equal(calls.key, 1, '稀疏最多要一張關鍵幀');
  assert.equal(p.checkStall(11100), false);
  assert.equal(calls.key, 1, '要關鍵幀至少隔兩秒');
  // 稀疏→動態：最近一秒忽然有正常節奏（30 張），積壓超過管線深度就當卡住
  reset(15000, 40, dense(15000, 30, 1000), 30);
  assert.equal(p.checkStall(15000), false);
  assert.equal(calls.key, 2, '真的卡住先要關鍵幀');
  reset(15000, 40, dense(15000, 30, 1000), 30);
  p.stallKeys = 3;
  assert.equal(p.checkStall(15000), true, '節奏正常仍卡住就交給外面降階');
  assert.equal(calls.slow, 1);
  // 動態→稀疏：前兩秒裡有舊的密集到達，但最近一秒只剩稀疏節奏，不可誤判
  reset(25000, 40, [...dense(24034, 30, 1000), ...dense(24700, 4, 280)], 30, 2000);
  assert.equal(p.checkStall(25000), false);
  assert.equal(calls.slow, 1, '動態→稀疏沒有再降級');
});

test('Player 稀疏時間軸用實際到達間隔成長，不把長間隔截成 100 ms', () => {
  const env = makeCompatEnv({ mse: true, touch: true });
  env.load();
  env.find('.poster')[0].click();
  const ws = env.sockets[0];
  ws.readyState = 1;
  ws.onopen();
  ws.onmessage({ data: JSON.stringify({ t: 'video', w: 1280, h: 720, fps: 30, codec: 'avc1.4d402a' }) });
  ws.onmessage({ data: makeVideoPacket(0, 0, true) });
  const player = env.sandbox.vipleCompat.player;
  const first = player.time;
  env.advance(150);
  ws.onmessage({ data: makeVideoPacket(1, 33333, false) });
  assert.equal(player.time - first, 150000, '稀疏 150 ms 要讓這張在時間軸上撐 150 ms');
  env.advance(140);
  ws.onmessage({ data: makeVideoPacket(2, 66666, false) });
  assert.equal(player.time - first, 290000, '再一張 140 ms 依實際到達間隔接續，不被截成 100 ms');
  env.advance(16);
  ws.onmessage({ data: makeVideoPacket(3, 83333, false) });
  assert.equal(player.time - first, 290000 + 16667, '密集時仍用主機時間戳');
});

test('全螢幕與 Pointer Lock 有前綴退路，沒有 API 也不丟例外', () => {
  const calls = [];
  const doc = {
    webkitFullscreenElement: {},
    webkitExitFullscreen() { calls.push('exit'); },
  };
  assert.equal(rules.fullscreenElement(doc), doc.webkitFullscreenElement);
  assert.equal(rules.fullscreenElement({}), null);
  rules.fullscreenExit(doc);
  assert.deepEqual(calls, ['exit']);
  const oldEl = { webkitRequestFullScreen() { calls.push('request'); } };
  rules.fullscreenRequest(oldEl);
  assert.deepEqual(calls, ['exit', 'request']);
  const stdCalls = [];
  rules.fullscreenRequest({ requestFullscreen(o) { stdCalls.push(o); } });
  assert.equal(stdCalls[0]?.keyboardLock, 'browser'); // 標準版帶選項，前綴版不帶
  rules.fullscreenRequest({
    requestFullscreen(o) {
      stdCalls.push(o);
      if (o) throw new TypeError('bad option');
    },
  });
  assert.equal(stdCalls.at(-2)?.keyboardLock, 'browser');
  assert.equal(stdCalls.at(-1), undefined); // 同步被拒退回不帶選項
  assert.equal(rules.fullscreenRequest({}), null);
  assert.equal(rules.fullscreenExit({}), null);
  assert.equal(rules.fullscreenElement(null), null);
  assert.equal(rules.fullscreenRequest(null), null);
  assert.equal(rules.fullscreenExit(null), null);
  const lockDoc = { webkitPointerLockElement: 'surface' };
  assert.equal(rules.pointerLockElement(lockDoc), 'surface');
  assert.equal(rules.pointerLockElement({}), null);
  const lockEl = { webkitRequestPointerLock() { calls.push('lock'); } };
  rules.pointerLockRequest(lockEl);
  rules.pointerLockExit({ webkitExitPointerLock() { calls.push('unlock'); } });
  assert.deepEqual(calls.slice(-2), ['lock', 'unlock']);
  assert.equal(rules.pointerLockRequest({}), null);
  assert.equal(rules.pointerLockExit({}), null);
});

test('滑鼠移動第一筆馬上送，之後才用 8 ms 併送', () => {
  assert.equal(rules.moveDelay(-Infinity, 1000, 8), 0, '第一筆不等');
  assert.equal(rules.moveDelay(null, 1000, 8), 0);
  assert.equal(rules.moveDelay(NaN, 1000, 8), 0);
  assert.equal(rules.moveDelay(1000, 1000, 8), 8, '同一刻再來要等滿 8 ms');
  assert.equal(rules.moveDelay(1000, 1001.5, 8), 7);
  assert.equal(rules.moveDelay(1000, 1007, 8), 1);
  assert.equal(rules.moveDelay(1000, 1008, 8), 0, '滿 8 ms 就馬上送');
  assert.equal(rules.moveDelay(1000, 1100, 8), 0);
});

test('手把輪詢：沒有手把每秒保底、有手把才每格，不在串流或背景不排', () => {
  assert.equal(rules.padPollDelay(true, 0, true), 1000);
  assert.equal(rules.padPollDelay(true, 0, false), 0, '還沒出畫面或分頁在背景不排');
  assert.equal(rules.padPollDelay(false, 2, true), 0, '沒有 getGamepads 不排');
  assert.equal(rules.padPollDelay(true, 1, true), 16);
  assert.equal(rules.padPollDelay(true, 4, true), 16);
});

test('追趕與直連檢查只在需要時排計時器', () => {
  assert.equal(rules.chaseDelay(true), 100);
  assert.equal(rules.chaseDelay(false), 0, '直連時 MSE 追趕停掉');
  assert.equal(rules.rtcCheckDelay(true, false), 150);
  assert.equal(rules.rtcCheckDelay(false, false), 0, '沒有 PeerConnection 不檢查');
  assert.equal(rules.rtcCheckDelay(true, true), 0, '收場後不檢查');
});

test('沒有 VideoDecoder 的 iPhone Safari 會轉到相容版，有的話不轉', () => {
  const boot = fs.readFileSync(path.join(here, '../../../src_assets/common/assets/browser/boot.js'), 'utf8');
  const calls = [];
  const location = { replace: (url) => calls.push(url) };
  vm.runInNewContext(boot, { location });
  assert.deepEqual(calls, ['compat.html']);
  calls.length = 0;
  vm.runInNewContext(boot, { location, VideoDecoder: function () {} });
  assert.deepEqual(calls, [], '有 WebCodecs 的頁面留在原本的頁面');
});

test('Safari 的 SDP：CRLF、多個 H.264 profile 與 packetization-mode=1 都認得', () => {
  const offer = [
    'v=0',
    'm=audio 9 UDP/TLS/RTP/SAVPF 111',
    'a=rtpmap:111 opus/48000/2',
    'm=video 9 UDP/TLS/RTP/SAVPF 96 97 98',
    'a=rtpmap:96 H264/90000',
    'a=fmtp:96 level-asymmetry-allowed=1;packetization-mode=1;profile-level-id=64001f',
    'a=rtpmap:97 H264/90000',
    'a=fmtp:97 level-asymmetry-allowed=1;packetization-mode=1;profile-level-id=42e01f',
    'a=rtpmap:98 H264/90000',
    'a=fmtp:98 level-asymmetry-allowed=1;packetization-mode=1;profile-level-id=4d001f',
    '',
  ].join('\r\n');
  assert.equal(rules.offerHasH264(offer), true);
  const answer = [
    'v=0',
    'm=audio 9 UDP/TLS/RTP/SAVPF 111',
    'a=rtpmap:111 opus/48000/2',
    'm=video 9 UDP/TLS/RTP/SAVPF 97',
    'a=recvonly',
    'a=mid:video',
    'a=rtpmap:97 H264/90000',
    'a=fmtp:97 level-asymmetry-allowed=1;packetization-mode=1;profile-level-id=42e01f',
    '',
  ].join('\r\n');
  assert.equal(rules.answerHasH264(answer), true);
  assert.equal(rules.answerHasH264(answer.replace('a=recvonly', 'a=inactive')), false);
  assert.equal(rules.answerHasH264(answer.replace('H264/', 'VP8/')), false);
});

test('iOS 的 AudioContext 被鎖螢幕或來電打斷後可以再 resume', () => {
  assert.equal(rules.audioResumable('suspended'), true);
  assert.equal(rules.audioResumable('interrupted'), true, 'WebKit 的非標準狀態');
  assert.equal(rules.audioResumable('running'), false);
  assert.equal(rules.audioResumable('closed'), false);
  assert.equal(rules.audioResumable(undefined), false);
});

test('相容版頁面有瀏海安全區、全螢幕與雙擊縮放的設定', () => {
  const browserDir = path.join(here, '../../../src_assets/common/assets/browser');
  const html = fs.readFileSync(path.join(browserDir, 'compat.html'), 'utf8');
  const css = fs.readFileSync(path.join(browserDir, 'compat.css'), 'utf8');
  assert.match(html, /viewport-fit=cover/);
  assert.match(html, /user-scalable=no/);
  assert.match(css, /constant\(safe-area-inset-top\)/);
  assert.match(css, /env\(safe-area-inset-top\)/);
  assert.match(css, /body\.streaming \{[^}]*position: fixed/);
  assert.match(css, /overscroll-behavior: none/);
});

// 把註解、字串、模板、regex 內容換成空白（保留換行與長度），回傳剩下的程式碼與直接抓到的 regex 問題。
function blankJs(text) {
  return text.replace(/[^\r\n]/g, ' ');
}
function countLines(src, index) {
  let line = 1;
  for (let i = 0; i < index; i++) if (src.charCodeAt(i) === 10) line++;
  return line;
}
function scanPostEs2018(src) {
  const found = [];
  let out = '';
  let i = 0;
  let prev = '';
  const n = src.length;
  const isIdStart = (c) => /[A-Za-z_$]/.test(c);
  const isId = (c) => /[A-Za-z0-9_$]/.test(c);
  const regexAfter = (tok) => !tok || /^(?:[(\[{,;:=?!&|+\-*%^~<>\/]|return|typeof|instanceof|in|of|new|delete|void|throw|case|do|else|yield|await|extends)$/.test(tok);
  const add = (at, rule) => found.push({ line: countLines(src, at), rule });
  while (i < n) {
    const c = src[i];
    if (c === '/' && src[i + 1] === '/') {
      let j = src.indexOf('\n', i);
      if (j < 0) j = n;
      out += blankJs(src.slice(i, j));
      i = j;
      continue;
    }
    if (c === '/' && src[i + 1] === '*') {
      let j = src.indexOf('*/', i + 2);
      j = j < 0 ? n : j + 2;
      out += blankJs(src.slice(i, j));
      i = j;
      continue;
    }
    if (c === '/' && regexAfter(prev) && src[i + 1] !== '=' && src[i + 1] !== '/' && src[i + 1] !== '*') {
      let j = i + 1;
      let inClass = false;
      let closed = false;
      while (j < n) {
        const d = src[j];
        if (d === '\\') { j += 2; continue; }
        if (d === '\n' || d === '\r') break;
        if (inClass) { if (d === ']') inClass = false; j++; continue; }
        if (d === '[') { inClass = true; j++; continue; }
        if (d === '/') { closed = true; break; }
        j++;
      }
      if (closed) {
        const body = src.slice(i + 1, j);
        let k = j + 1;
        while (k < n && /[A-Za-z]/.test(src[k])) k++;
        const flags = src.slice(j + 1, k);
        if (body.includes('(?<')) add(i, 'regex lookbehind 或 named capture group（ES2018）');
        if (/\\[pP]\{/.test(body)) add(i, 'regex Unicode property escape（ES2018）');
        if (/\\k</.test(body)) add(i, 'regex named backreference（ES2018）');
        if (/[dsv]/.test(flags)) add(i, 'regex 的 s／d／v flag（ES2018 以後）');
        out += blankJs(src.slice(i, k));
        prev = '#lit';
        i = k;
        continue;
      }
    }
    if (c === "'" || c === '"') {
      let j = i + 1;
      while (j < n) {
        const d = src[j];
        if (d === '\\') { j += 2; continue; }
        if (d === c) { j++; break; }
        if (d === '\n' || d === '\r') break;
        j++;
      }
      out += blankJs(src.slice(i, Math.min(j, n)));
      prev = '#lit';
      i = Math.min(j, n);
      continue;
    }
    if (c === '`') {
      let j = i + 1;
      while (j < n) {
        const d = src[j];
        if (d === '\\') { j += 2; continue; }
        if (d === '`') { j++; break; }
        if (d === '$' && src[j + 1] === '{') {
          let k = j + 2;
          let depth = 1;
          while (k < n && depth > 0) {
            const e = src[k];
            if (e === '\\') { k += 2; continue; }
            if (e === "'" || e === '"') {
              const q = e;
              k++;
              while (k < n) {
                if (src[k] === '\\') { k += 2; continue; }
                if (src[k] === q) { k++; break; }
                if (src[k] === '\n') break;
                k++;
              }
              continue;
            }
            if (e === '`') {
              k++;
              while (k < n) {
                if (src[k] === '\\') { k += 2; continue; }
                if (src[k] === '`') { k++; break; }
                k++;
              }
              continue;
            }
            if (e === '/' && src[k + 1] === '/') { const eol = src.indexOf('\n', k); k = eol < 0 ? n : eol; continue; }
            if (e === '/' && src[k + 1] === '*') { const end = src.indexOf('*/', k + 2); k = end < 0 ? n : end + 2; continue; }
            if (e === '{') depth++;
            else if (e === '}') { depth--; if (depth === 0) break; }
            k++;
          }
          const expr = src.slice(j + 2, k);
          const base = countLines(src, j + 2);
          for (const f of scanPostEs2018(expr)) found.push({ line: f.line + base - 1, rule: f.rule });
          j = k + 1;
          continue;
        }
        j++;
      }
      out += blankJs(src.slice(i, Math.min(j, n)));
      prev = '#lit';
      i = Math.min(j, n);
      continue;
    }
    if (/[0-9]/.test(c) || (c === '.' && /[0-9]/.test(src[i + 1] || ''))) {
      let j = i + 1;
      while (j < n && /[0-9A-Za-z_.]/.test(src[j])) j++;
      const num = src.slice(i, j);
      if (/_/.test(num)) add(i, '數字分隔線 _（ES2021）');
      if (/n$/.test(num)) add(i, 'BigInt 字面值 n（ES2020）');
      out += blankJs(num);
      prev = '#num';
      i = j;
      continue;
    }
    if (/\s/.test(c)) {
      out += c;
      i++;
      continue;
    }
    if (isIdStart(c)) {
      let j = i + 1;
      while (j < n && isId(src[j])) j++;
      const word = src.slice(i, j);
      out += word;
      prev = word;
      i = j;
      continue;
    }
    out += c;
    prev = c;
    i++;
  }
  const report = (re, rule) => {
    const global = new RegExp(re.source, re.flags.includes('g') ? re.flags : re.flags + 'g');
    let m;
    while ((m = global.exec(out))) found.push({ line: countLines(out, m.index), rule });
  };
  report(/\?\?/, '??／??= 空值合併或邏輯指定（ES2020／ES2021）');
  report(/[|&]{2}=/, '||=／&&= 邏輯指定（ES2021）');
  report(/\?\.(?!\d)/, '?. 可選串連（ES2020）');
  report(/\bcatch\s*\{/, 'catch 省略參數（ES2019）');
  report(/\bfor\s+await\b/, 'for await 非同步迭代（ES2018）');
  report(/\basync\s*(?:function\s*)?\*/, 'async generator（ES2018）');
  report(/\bimport\s*\(/, '動態 import()（ES2020）');
  report(/\bimport\.meta\b/, 'import.meta（ES2020）');
  report(/\bexport\s*\*\s*as\b/, 'export * as（ES2020）');
  report(/\.\.\./, '物件展開／其餘屬性 ...（ES2018；相容版以 ES5 為準）');
  report(/#[A-Za-z_$]/, '私有欄位 #（ES2022）');
  report(/\bstatic\s*\{/, 'class static block（ES2022）');
  return found;
}

function makeCompatEnv(opts = {}) {
  const browserDir = path.join(here, '../../../src_assets/common/assets/browser');
  const i18nSource = fs.readFileSync(path.join(browserDir, 'i18n.js'), 'utf8');
  const enText = rules.parseStrings(i18nSource.slice(i18nSource.indexOf('const EN = {'), i18nSource.indexOf('const NAMES = {')));
  const alerts = [];
  const sockets = [];
  const mediaSources = [];
  const sourceBuffers = [];
  const rtcPeers = [];
  const rtcCalls = [];
  let nowMs = 1000;
  const timers = new Map();
  let timerId = 1;
  const env = { alerts, sockets, mediaSources, sourceBuffers, rtcPeers, rtcCalls, xhrs: [], objectUrls: [], revokedUrls: [] };
  const addTimer = (fn, ms, kind) => {
    const id = timerId++;
    const delay = Math.max(0, Number(ms) || 0);
    timers.set(id, { id, fn, ms: delay, kind, at: nowMs + delay });
    return id;
  };
  const classListCache = new WeakMap();
  const queryAll = (rootEl, selector) => {
    const matches = (el, sel) => {
      const parts = sel.trim().split(/\s+/);
      const simple = (node, part) => {
        if (!node || node.nodeType !== 1) return false;
        let rest = part;
        const attrs = [];
        rest = rest.replace(/\[([^\]=]+)(?:="([^"]*)"|='([^']*)'|([^\]]*))?\]/g, (all, name, a, b, c) => {
          attrs.push([name, a !== undefined ? a : b !== undefined ? b : c]);
          return '';
        });
        const classes = [];
        rest = rest.replace(/\.([^.#\[]+)/g, (all, cls) => { classes.push(cls); return ''; });
        let id = '';
        rest = rest.replace(/#([^\s.#\[]+)/g, (all, v) => { id = v; return ''; });
        if (rest && node.tagName !== rest.toUpperCase()) return false;
        if (id && node.id !== id) return false;
        for (const cls of classes) if (!node.classList.contains(cls)) return false;
        for (const [name, val] of attrs) {
          if (!Object.prototype.hasOwnProperty.call(node.attributes, name)) return false;
          if (val !== undefined && node.attributes[name] !== val) return false;
        }
        return true;
      };
      if (!simple(el, parts[parts.length - 1])) return false;
      let cur = el.parentNode;
      for (let k = parts.length - 2; k >= 0; k--) {
        while (cur && !simple(cur, parts[k])) cur = cur.parentNode;
        if (!cur) return false;
        cur = cur.parentNode;
      }
      return true;
    };
    const selectors = selector.split(',').map((s) => s.trim()).filter(Boolean);
    const out = [];
    const walk = (node) => {
      for (const child of node.children || []) {
        if (selectors.some((s) => matches(child, s))) out.push(child);
        walk(child);
      }
    };
    walk(rootEl);
    return out;
  };
  const classListOf = (el) => {
    let cl = classListCache.get(el);
    if (cl) return cl;
    const list = () => (el.className ? el.className.trim().split(/\s+/).filter(Boolean) : []);
    cl = {
      add(...names) { const s = new Set(list()); names.forEach((n) => s.add(n)); el.className = Array.from(s).join(' '); },
      remove(...names) { const s = new Set(list()); names.forEach((n) => s.delete(n)); el.className = Array.from(s).join(' '); },
      contains(name) { return list().includes(name); },
      toggle(name) { if (cl.contains(name)) { cl.remove(name); return false; } cl.add(name); return true; },
    };
    classListCache.set(el, cl);
    return cl;
  };
  const makeText = (text) => ({ nodeType: 3, textContent: String(text), parentNode: null });
  const makeElement = (tag) => {
    const el = {
      nodeType: 1, id: '', tagName: String(tag).toUpperCase(), parentNode: null, children: [], childNodes: [],
      style: {}, attributes: {}, hidden: false, disabled: false, value: '', className: '', _text: null, _listeners: {},
      appendChild(child) {
        if (!child) return child;
        if (child.parentNode && child.parentNode.removeChild) child.parentNode.removeChild(child);
        child.parentNode = el;
        el.childNodes.push(child);
        if (child.nodeType === 1) el.children.push(child);
        return child;
      },
      removeChild(child) {
        const ci = el.childNodes.indexOf(child);
        if (ci >= 0) el.childNodes.splice(ci, 1);
        const ei = el.children.indexOf(child);
        if (ei >= 0) el.children.splice(ei, 1);
        child.parentNode = null;
        return child;
      },
      setAttribute(name, value) {
        el.attributes[name] = String(value);
        if (name === 'class') el.className = String(value);
        if (name === 'id') el.id = String(value);
      },
      getAttribute(name) { return Object.prototype.hasOwnProperty.call(el.attributes, name) ? el.attributes[name] : null; },
      removeAttribute(name) { delete el.attributes[name]; if (name === 'src') el.src = ''; },
      addEventListener(type, fn) { (el._listeners[type] = el._listeners[type] || []).push(fn); },
      removeEventListener(type, fn) {
        const list = el._listeners[type] || [];
        const at = list.indexOf(fn);
        if (at >= 0) list.splice(at, 1);
      },
      dispatchEvent(ev) {
        const event = ev || {};
        event.target = event.target || el;
        event.preventDefault = event.preventDefault || function () {};
        event.stopPropagation = event.stopPropagation || function () {};
        const fn = el['on' + event.type];
        if (typeof fn === 'function') fn.call(el, event);
        for (const f of (el._listeners[event.type] || []).slice()) f.call(el, event);
        return true;
      },
      focus() { env.document.activeElement = el; },
      click() { if (typeof el.onclick === 'function') el.onclick({ preventDefault() {}, stopPropagation() {}, target: el }); },
      querySelector(sel) { return queryAll(el, sel)[0] || null; },
      querySelectorAll(sel) { return queryAll(el, sel); },
      getBoundingClientRect() { return { left: 0, top: 0, right: 640, bottom: 360, width: 640, height: 360 }; },
      pause() { el.paused = true; },
      play() {
        el.paused = false;
        const p = { catch() { return p; }, then(resolve) { if (resolve) resolve(); return p; } };
        return p;
      },
      load() {},
    };
    Object.defineProperty(el, 'textContent', {
      get() {
        if (el._text !== null) return el._text;
        return el.childNodes.map((c) => c.textContent || '').join('');
      },
      set(v) { el._text = String(v); el.childNodes.length = 0; el.children.length = 0; },
    });
    Object.defineProperty(el, 'firstChild', { get() { return el.childNodes[0] || null; } });
    Object.defineProperty(el, 'classList', { get() { return classListOf(el); } });
    if (el.tagName === 'VIDEO') {
      el.muted = false; el.paused = true; el.currentTime = 0; el.playbackRate = 1;
      el.readyState = 0; el.videoWidth = 0; el.videoHeight = 0; el.error = null;
      el.buffered = { length: 0, start() { return 0; }, end() { return 0; } };
      el.disableRemotePlayback = false;
      if (opts.videoStreamProp) el[opts.videoStreamProp] = null;
      if (typeof opts.video === 'function') opts.video(el, env);
    }
    return el;
  };
  const root = makeElement('div');
  root.id = 'app';
  env.root = root;
  const document = {
    title: '', hidden: false, activeElement: null, _listeners: {},
    documentElement: makeElement('html'),
    body: makeElement('body'),
    getElementById(id) { return id === 'app' ? root : null; },
    createElement(tag) { return makeElement(tag); },
    createTextNode(text) { return makeText(text); },
    addEventListener(type, fn) { (document._listeners[type] = document._listeners[type] || []).push(fn); },
    removeEventListener(type, fn) {
      const list = document._listeners[type] || [];
      const at = list.indexOf(fn);
      if (at >= 0) list.splice(at, 1);
    },
    dispatchKey(keyCode, key) {
      const ev = {
        keyCode, key: key || '', prevented: false, stopped: false,
        preventDefault() { ev.prevented = true; },
        stopImmediatePropagation() { ev.stopped = true; },
      };
      for (const fn of (document._listeners.keydown || []).slice()) fn(ev);
      return ev;
    },
    querySelector(sel) { return queryAll(document.documentElement, sel)[0] || queryAll(document.body, sel)[0] || queryAll(root, sel)[0] || null; },
    querySelectorAll(sel) { return queryAll(document.documentElement, sel).concat(queryAll(document.body, sel), queryAll(root, sel)); },
  };
  env.document = document;
  document.activeElement = document.body;
  const sandbox = {
    console,
    performance: { now: () => nowMs },
    navigator: {
      languages: opts.languages || ['en'],
      language: (opts.languages || ['en'])[0],
      userAgent: opts.userAgent || 'Mozilla/5.0 (X11; Linux x86_64) AppleWebKit/537.36 Chrome/60.0 Safari/537.36',
    },
    document,
    localStorage: {
      _m: new Map(),
      getItem(k) { return this._m.has(k) ? this._m.get(k) : null; },
      setItem(k, v) { this._m.set(k, String(v)); },
      removeItem(k) { this._m.delete(k); },
    },
    location: { origin: 'https://example.test', pathname: '/compat.html', replace(url) { env.locationReplaced = url; } },
    history: { pushState() {} },
    alert(msg) { alerts.push(String(msg)); },
    confirm() { return true; },
    addEventListener() {}, removeEventListener() {},
    setTimeout(fn, ms) { return addTimer(fn, ms, 'timeout'); },
    clearTimeout(id) { timers.delete(id); },
    setInterval(fn, ms) { return addTimer(fn, ms, 'interval'); },
    clearInterval(id) { timers.delete(id); },
    requestAnimationFrame() { return 0; },
    cancelAnimationFrame() {},
    URL: {
      createObjectURL(blob) {
        const u = 'blob:fake-' + (env.objectUrls.length + 1);
        env.objectUrls.push(u);
        return u;
      },
      revokeObjectURL(u) { env.revokedUrls.push(u); },
    },
    XMLHttpRequest: function FakeXHR() {
      this.readyState = 0; this.status = 0; this.responseText = ''; this.response = null;
      this.responseType = ''; this.timeout = 0; this.aborted = false;
      env.xhrs.push(this);
    },
  };
  sandbox.XMLHttpRequest.prototype.open = function (method, url) { this.method = method; this.url = url; };
  sandbox.XMLHttpRequest.prototype.setRequestHeader = function (key, value) {
    this.headers = this.headers || {};
    this.headers[key] = value;
  };
  sandbox.XMLHttpRequest.prototype.abort = function () {
    this.aborted = true;
    this.readyState = 0;
    if (typeof this.onabort === 'function') this.onabort({});
  };
  sandbox.XMLHttpRequest.prototype.send = function () {
    const custom = opts.xhr && opts.xhr(this.method, this.url);
    let res;
    if (custom) res = custom;
    else if (this.method === 'GET' && this.url === 'i18n.js') res = { status: 200, body: i18nSource };
    else if (this.method === 'GET' && /^lang\/[a-zA-Z-]+\.js$/.test(this.url)) {
      try { res = { status: 200, body: fs.readFileSync(path.join(browserDir, this.url), 'utf8') }; }
      catch (e) { res = { status: 404, body: '' }; }
    } else if (this.method === 'GET' && this.url === 'api/me') {
      res = { status: 200, body: JSON.stringify({ host: { name: 'Fake Host' }, busy: null }) };
    } else if (this.method === 'GET' && this.url === 'api/apps') {
      res = { status: 200, body: JSON.stringify([{ id: 'app1', title: 'Compat App' }]) };
    } else if (this.method === 'POST' && (this.url === 'api/pair' || this.url === 'api/logout')) {
      res = { status: 204, body: '' };
    } else res = { status: 404, body: '' };
    if (res && res.pending) return;
    this.status = res.status;
    this.responseText = typeof res.body === 'string' ? res.body : '';
    this.response = Object.prototype.hasOwnProperty.call(res, 'response') ? res.response : res.body;
    this.readyState = 4;
    if (this.onload) this.onload({});
  };
  if (opts.webSocket !== false) {
    sandbox.WebSocket = function FakeWebSocket(url) {
      this.url = url; this.readyState = 0; this.binaryType = ''; this.sent = [];
      sockets.push(this);
    };
    sandbox.WebSocket.prototype.send = function (data) { this.sent.push(data); };
    sandbox.WebSocket.prototype.close = function () { this.readyState = 3; };
  }
  if (opts.touch) {
    sandbox.TouchEvent = function TouchEvent() {};
  }
  if (opts.pointer) sandbox.PointerEvent = function PointerEvent() {};
  if (opts.rtc) {
    sandbox.RTCPeerConnection = function RTCPeerConnection() { rtcPeers.push(this); };
    sandbox.RTCPeerConnection.prototype = {
      ontrack: null,
      createAnswer() { rtcCalls.push('createAnswer'); return opts.rtcAnswer ? opts.rtcAnswer(this) : undefined; },
      setRemoteDescription(s) { rtcCalls.push('setRemoteDescription'); return opts.rtcRemote ? opts.rtcRemote(this, s) : undefined; },
      setLocalDescription(s) { rtcCalls.push('setLocalDescription'); return opts.rtcLocal ? opts.rtcLocal(this, s) : undefined; },
    };
    if (opts.rtcData) {
      sandbox.RTCPeerConnection.prototype.ondatachannel = null;
      sandbox.RTCPeerConnection.prototype.createDataChannel = function (label) {
        return { label, readyState: 'connecting', close() { this.readyState = 'closed'; } };
      };
    }
    sandbox.MediaStream = function MediaStream() {};
  }
  if (opts.mse) {
    const FakeMediaSource = function FakeMediaSource() {
      this.readyState = 'closed';
      this.listeners = {};
      mediaSources.push(this);
    };
    FakeMediaSource.isTypeSupported = function (type) {
      if (opts.mseThrow) throw new Error('boom');
      if (opts.mseAccept) return !!opts.mseAccept(type);
      if (opts.mseAcceptLower) return /avc1\.[0-9a-f]{6}/.test(type) && !/avc1\.[0-9A-F]{6}/.test(type);
      return /avc1\.(4D402A|64002A|4D401F|42E01F|42E01E)/i.test(type);
    };
    FakeMediaSource.prototype.addEventListener = function (type, fn) {
      (this.listeners[type] = this.listeners[type] || []).push(fn);
      if (type === 'sourceopen') {
        this.readyState = 'open';
        fn({ type: 'sourceopen' });
      }
    };
    FakeMediaSource.prototype.addSourceBuffer = function (type) {
      this.addedTypes = this.addedTypes || [];
      this.addedTypes.push(type);
      if (opts.addFail) {
        const err = new Error('NotSupported');
        err.name = 'NotSupportedError';
        throw err;
      }
      const lower = /avc1\.[0-9a-f]{6}/.test(type) && !/avc1\.[0-9A-F]{6}/.test(type);
      if ((opts.addCodecCase === 'upper' && lower) || (opts.addCodecCase !== 'upper' && !lower)) {
        const err = new Error('NotSupported');
        err.name = 'NotSupportedError';
        throw err;
      }
      const sb = {
        mode: opts.initialSbMode || 'segments', updating: false, appended: [], listeners: {},
        addEventListener(t, f) { (this.listeners[t] = this.listeners[t] || []).push(f); },
        appendBuffer(data) { this.appended.push(data); },
        remove(a, b) { this.removed = [a, b]; },
      };
      sourceBuffers.push(sb);
      return sb;
    };
    sandbox.MediaSource = FakeMediaSource;
  }
  sandbox.window = sandbox;
  env.sandbox = sandbox;
  env.text = opts.languages && opts.languages[0] && /^zh/.test(opts.languages[0])
    ? rules.parseStrings(i18nSource.slice(0, i18nSource.indexOf('const EN = {')))
    : enText;
  env.find = (sel) => root.querySelectorAll(sel);
  env.byClass = (name) => root.querySelectorAll('.' + name);
  env.now = () => nowMs;
  env.advance = (ms) => {
    const target = nowMs + ms;
    let guard = 0;
    for (;;) {
      let next = null;
      for (const t of timers.values()) {
        if (t.at <= target && (!next || t.at < next.at || (t.at === next.at && t.id < next.id))) next = t;
      }
      if (!next) break;
      if (++guard > 200000) throw new Error('timer loop');
      nowMs = next.at;
      if (next.kind === 'interval') {
        next.at += Math.max(1, next.ms);
        next.fn();
      } else {
        timers.delete(next.id);
        next.fn();
      }
    }
    nowMs = target;
  };
  env.load = () => {
    // 模擬 Chrome 60／Safari 11 沒有 Array.prototype.at；其餘移除的 API 是沒有放進 sandbox
    vm.runInNewContext('delete Array.prototype.at;\n' + fs.readFileSync(path.join(browserDir, 'compat.js'), 'utf8'), sandbox, { filename: 'compat.js' });
  };
  return env;
}

function makeKeyPacket(sps) {
  const s = sps || [0x67, 0x4d, 0x40, 0x2a, 0xab, 0xcd];
  const annex = new Uint8Array([
    0, 0, 0, 1, ...s,
    0, 0, 0, 1, 0x68, 0xee, 0x3c, 0x80,
    0, 0, 0, 1, 0x65, 0x88, 0x84, 0x21, 0x00, 0x01,
  ]);
  const buf = new ArrayBuffer(16 + annex.length);
  const v = new DataView(buf);
  v.setUint8(0, 1);
  v.setUint8(1, 1);
  v.setUint32(4, 1, true);
  v.setUint32(8, 0, true);
  v.setUint32(12, 0, true);
  new Uint8Array(buf, 16).set(annex);
  return buf;
}

test('相容版執行的 script 沒有 ES2018 以後的語法，掃描器自己也抓得到', () => {
  const browserDir = path.join(here, '../../../src_assets/common/assets/browser');
  const compat = fs.readFileSync(path.join(browserDir, 'compat.js'), 'utf8');
  const boot = fs.readFileSync(path.join(browserDir, 'boot.js'), 'utf8');
  assert.deepEqual(scanPostEs2018(compat), []);
  assert.deepEqual(scanPostEs2018(boot), []);
  const html = fs.readFileSync(path.join(browserDir, 'compat.html'), 'utf8');
  assert.match(html, /<script src="compat\.js"><\/script>/);
  assert.doesNotMatch(html, /type\s*=\s*["']module["']/);
  for (const bad of [
    'a?.b', 'a ?? b', 'a ??= b', 'a ||= b', 'a &&= b', 'var o = {...x};', 'catch {}',
    'for await (const x of y) {}', 'async function* g() {}', 'import("x")', 'import.meta.url',
    'export * as ns from "x";', 'var r = /(?<=a)b/;', 'var r = /a/s;', 'var n = 1_000;',
    'var b = 1n;', 'class A { #x = 1; }', 'class A { static {} }', '`${a?.b}`',
  ]) {
    assert.ok(scanPostEs2018(bad).length > 0, bad);
  }
});

test('MSE 探測接受大小寫與常見 H.264 profile，isTypeSupported 丟例外也不崩', () => {
  assert.equal(rules.mseSupported(null), false);
  const seen = [];
  assert.equal(rules.mseSupported((t) => { seen.push(t); return false; }), false);
  assert.ok(seen.includes('video/mp4; codecs="avc1.4D402A"'));
  assert.ok(seen.includes('video/mp4; codecs="avc1.4d402a"'));
  assert.equal(rules.mseSupported((t) => t === 'video/mp4; codecs="avc1.4d402a"'), true);
  assert.equal(rules.mseSupported((t) => t === 'video/mp4; codecs="avc1.42e02a"'), true);
  assert.equal(rules.mseSupported(() => { throw new Error('old'); }), false);
});

test('<video> 的 MediaStream 屬性會試 srcObject、webkitSrcObject、mozSrcObject', () => {
  assert.equal(rules.videoStreamMode({ srcObject: null }), 'srcObject');
  assert.equal(rules.videoStreamMode({ webkitSrcObject: null }), 'webkitSrcObject');
  assert.equal(rules.videoStreamMode({ mozSrcObject: null }), 'mozSrcObject');
  assert.equal(rules.videoStreamMode({}), '');
  assert.equal(rules.videoStreamMode(null), '');
  const none = {};
  assert.equal(rules.setVideoStream(none, 's'), false);
  const webkit = { webkitSrcObject: null };
  assert.equal(rules.setVideoStream(webkit, 's'), true);
  assert.equal(webkit.webkitSrcObject, 's');
  const env = { RTCPeerConnection: { prototype: { ontrack: null, setRemoteDescription() {}, createAnswer() {}, setLocalDescription() {} } }, MediaStream: function () {} };
  assert.equal(rules.rtcVideoCanUse(env, { createElement: () => ({ webkitSrcObject: null }) }), true);
});

test('沒有 MediaSource／WebRTC、沒有 PointerEvent 與其他新 API 時顯示清楚的錯誤訊息', () => {
  const env = makeCompatEnv({ touch: true });
  env.load();
  const banners = env.byClass('banner');
  assert.equal(banners.length, 1);
  assert.ok(banners[0].classList.contains('bad'));
  assert.equal(banners[0].textContent, env.text.compatNoDecoder);
  assert.equal(env.find('a.btn').length, 0, '沒有 Array.prototype.at 時不顯示遙控器連結');
  const poster = env.find('.poster')[0];
  assert.ok(poster);
  poster.click();
  assert.deepEqual(env.alerts, [env.text.compatNoDecoder]);
  assert.equal(env.sandbox.vipleCompat, undefined);
});

test('只有 WebRTC（webkitSrcObject、無 PointerEvent、無 AudioContext）走直連路徑', () => {
  const env = makeCompatEnv({ rtc: true, videoStreamProp: 'webkitSrcObject', touch: true });
  env.load();
  const banners = env.byClass('banner');
  assert.equal(banners[0].textContent, env.text.compatNote);
  assert.ok(!banners[0].classList.contains('bad'));
  env.find('.poster')[0].click();
  assert.ok(env.sandbox.vipleCompat);
  assert.equal(env.sandbox.vipleCompat.via, 'ws');
  assert.ok(env.document.body.classList.contains('streaming'));
  assert.equal(env.sockets.length, 1);
  assert.equal(env.alerts.length, 0);
  assert.ok(env.sandbox.location.origin);
  const surface = env.find('.surface')[0];
  assert.ok(surface._listeners.touchstart && surface._listeners.touchstart.length > 0);
});

test('MediaSource 只認小寫 codec 時仍走 MSE，來源設定 segments 模式', () => {
  const env = makeCompatEnv({ mse: true, mseAcceptLower: true, initialSbMode: 'sequence', touch: true });
  env.load();
  const banners = env.byClass('banner');
  assert.equal(banners[0].textContent, env.text.compatNote);
  assert.ok(!banners[0].classList.contains('bad'));
  env.find('.poster')[0].click();
  const ws = env.sockets[0];
  assert.ok(ws && env.sandbox.vipleCompat);
  ws.readyState = 1;
  ws.onopen();
  const start = ws.sent.map((s) => JSON.parse(s)).find((m) => m.t === 'start');
  assert.ok(start);
  assert.equal(start.transport, 'ws');
  ws.onmessage({ data: JSON.stringify({ t: 'video', w: 1280, h: 720, fps: 30, codec: 'avc1.4d402a' }) });
  ws.onmessage({ data: makeKeyPacket() });
  assert.equal(env.mediaSources.length, 1);
  assert.equal(env.sourceBuffers.length, 1);
  assert.ok(env.mediaSources[0].addedTypes.includes('video/mp4; codecs="avc1.4d402a"'));
  assert.equal(env.sourceBuffers[0].mode, 'segments');
  assert.ok(env.sourceBuffers[0].appended.length >= 1);
});

test('addSourceBuffer 只收大寫 codec 時退回大寫字串', () => {
  const env = makeCompatEnv({ mse: true, addCodecCase: 'upper', touch: true });
  env.load();
  env.find('.poster')[0].click();
  const ws = env.sockets[0];
  ws.readyState = 1;
  ws.onopen();
  ws.onmessage({ data: JSON.stringify({ t: 'video', w: 1280, h: 720, fps: 30, codec: 'avc1.4d402a' }) });
  ws.onmessage({ data: makeKeyPacket() });
  assert.equal(env.sourceBuffers.length, 1);
  assert.deepEqual(env.mediaSources[0].addedTypes, ['video/mp4; codecs="avc1.4d402a"', 'video/mp4; codecs="avc1.4D402A"']);
  assert.ok(env.sourceBuffers[0].appended.length >= 1);
});

test('MediaSource.isTypeSupported 丟例外時不吃掉載入流程', () => {
  const env = makeCompatEnv({ mse: true, mseThrow: true, touch: true });
  env.load();
  const banner = env.byClass('banner')[0];
  assert.equal(banner.textContent, env.text.compatNoDecoder);
  assert.ok(banner.classList.contains('bad'));
});

test('MSE 探測分舊型別與放寬新增型別：只有新增型別且能 WebRTC 時優先 WebRTC', () => {
  const acceptOld = (t) => /avc1\.(4D402A|64002A)/i.test(t);
  const acceptNew = (t) => /avc1\.(42E02A|42E01F)/i.test(t);
  assert.equal(rules.mseProbe(acceptOld), 'old');
  assert.equal(rules.mseProbe(acceptNew), 'new');
  assert.equal(rules.mseProbe(() => false), '');
  assert.equal(rules.mseProbe(null), '');
  assert.equal(rules.playbackChoice('old', true), 'mse');
  assert.equal(rules.playbackChoice('old', false), 'mse');
  assert.equal(rules.playbackChoice('new', true), 'rtc');
  assert.equal(rules.playbackChoice('new', false), 'mse');
  assert.equal(rules.playbackChoice('', true), 'rtc');
  assert.equal(rules.playbackChoice('', false), '');
  const high = [0x67, 0x64, 0x00, 0x33, 0xab, 0xcd];
  const base = [0x67, 0x42, 0xe0, 0x1f, 0xab, 0xcd];
  assert.equal(rules.mseSpsSupported(high, acceptOld), false);
  assert.equal(rules.mseSpsSupported(high, () => true), true);
  assert.equal(rules.mseSpsSupported(base, acceptNew), true);
  assert.equal(rules.mseSpsSupported(high, () => { throw new Error('old'); }), false);
  assert.equal(rules.mseSpsSupported(null, () => true), false);
});

test('只有新增 MSE 型別且有 WebRTC 時優先走 WebRTC，不建立 MediaSource', () => {
  const onlyNew = (t) => /avc1\.42e01f/.test(t);
  const env = makeCompatEnv({ mse: true, mseAccept: onlyNew, rtc: true, videoStreamProp: 'srcObject', touch: true });
  env.load();
  env.find('.poster')[0].click();
  const ws = env.sockets[0];
  ws.readyState = 1;
  ws.onopen();
  const start = ws.sent.map((s) => JSON.parse(s)).find((m) => m.t === 'start');
  assert.equal(start.transport, 'auto');
  ws.onmessage({ data: JSON.stringify({ t: 'video', w: 1280, h: 720, fps: 30, codec: 'avc1.4d402a' }) });
  ws.onmessage({ data: makeKeyPacket() });
  assert.equal(env.mediaSources.length, 0, '不先走 MSE');
  assert.equal(env.sandbox.vipleCompat.rtc.ready, true);
  assert.equal(env.alerts.length, 0);
  assert.ok(env.document.body.classList.contains('streaming'));
});

test('實際 SPS 型別不支援且有 WebRTC 時立刻改走 WebRTC，不建立 MediaSource', () => {
  const oldOnly = (t) => /avc1\.4D402A/i.test(t);
  const env = makeCompatEnv({ mse: true, mseAccept: oldOnly, rtc: true, videoStreamProp: 'srcObject', touch: true });
  env.load();
  env.find('.poster')[0].click();
  const ws = env.sockets[0];
  ws.readyState = 1;
  ws.onopen();
  ws.onmessage({ data: JSON.stringify({ t: 'video', w: 1280, h: 720, fps: 30, codec: 'avc1.64002a' }) });
  ws.onmessage({ data: makeKeyPacket([0x67, 0x64, 0x00, 0x2a, 0xab, 0xcd]) });
  assert.equal(env.mediaSources.length, 0);
  assert.equal(env.sandbox.vipleCompat.rtc.ready, true, '馬上接受直連 offer');
  assert.equal(env.sandbox.vipleCompat.player.failures, 0);
  assert.equal(env.alerts.length, 0);
  assert.ok(env.document.body.classList.contains('streaming'));
  const offer = 'v=0\r\nm=video 9 UDP/TLS/RTP/SAVPF 96\r\na=rtpmap:96 H264/90000\r\n';
  ws.onmessage({ data: JSON.stringify({ t: 'offer', sdp: offer }) });
  assert.ok(env.rtcCalls.includes('setRemoteDescription'));
});

test('addSourceBuffer 都失敗且有 WebRTC 時立刻改走 WebRTC，不進解碼失敗', () => {
  const env = makeCompatEnv({ mse: true, addFail: true, rtc: true, videoStreamProp: 'srcObject', touch: true });
  env.load();
  env.find('.poster')[0].click();
  const ws = env.sockets[0];
  ws.readyState = 1;
  ws.onopen();
  ws.onmessage({ data: JSON.stringify({ t: 'video', w: 1280, h: 720, fps: 30, codec: 'avc1.4d402a' }) });
  ws.onmessage({ data: makeKeyPacket() });
  assert.equal(env.mediaSources.length, 1);
  assert.equal(env.sourceBuffers.length, 0);
  assert.equal(env.sandbox.vipleCompat.rtc.ready, true);
  assert.equal(env.sandbox.vipleCompat.player.ms, null);
  assert.equal(env.sandbox.vipleCompat.player.failures, 0);
  assert.equal(env.alerts.length, 0);
  assert.ok(env.document.body.classList.contains('streaming'));
});

test('直連先前已被拒絕、之後 MSE 才確定不能用：重新連線再要一次直連', () => {
  const env = makeCompatEnv({ mse: true, rtc: true, videoStreamProp: 'srcObject', touch: true });
  env.load();
  env.find('.poster')[0].click();
  const ws = env.sockets[0];
  ws.readyState = 1;
  ws.onopen();
  const { rtc, player } = env.sandbox.vipleCompat;
  rtc.ready = true; // MSE 已經有畫面
  ws.onmessage({ data: JSON.stringify({ t: 'offer', sdp: 'v=0\r\nm=video 9 UDP/TLS/RTP/SAVPF 96\r\na=rtpmap:96 VP8/90000\r\n' }) });
  assert.equal(rtc.refused, true, '沒有 H.264 的 offer 被拒絕');
  assert.equal(player.cb.mseUnsupported('test'), true);
  assert.equal(rtc.refused, false, '新的 offer 要收得下');
  assert.equal(ws.onmessage, null, '舊的連線已經放掉，會重新連線');
  assert.equal(env.alerts.length, 0);
});

test('addSourceBuffer 都失敗且沒有 WebRTC 時照舊報解碼失敗', () => {
  const env = makeCompatEnv({ mse: true, addFail: true, touch: true });
  env.load();
  env.find('.poster')[0].click();
  const ws = env.sockets[0];
  ws.readyState = 1;
  ws.onopen();
  ws.onmessage({ data: JSON.stringify({ t: 'video', w: 1280, h: 720, fps: 30, codec: 'avc1.4d402a' }) });
  for (let i = 0; i < 4; i++) ws.onmessage({ data: makeKeyPacket() });
  assert.equal(env.sandbox.vipleCompat.player.failures, 4);
  assert.equal(env.sandbox.vipleCompat.rtc.ready, false);
  assert.ok(!env.document.body.classList.contains('streaming'));
  assert.ok(env.byClass('banner').some((b) => b.textContent === env.text.decodeFail));
});

test('MSE 暫時出錯先照舊重試，連續第四次才改走 WebRTC', () => {
  const env = makeCompatEnv({ mse: true, rtc: true, videoStreamProp: 'srcObject', touch: true });
  env.load();
  env.find('.poster')[0].click();
  const ws = env.sockets[0];
  ws.readyState = 1;
  ws.onopen();
  ws.onmessage({ data: JSON.stringify({ t: 'video', w: 1280, h: 720, fps: 30, codec: 'avc1.4d402a' }) });
  const player = env.sandbox.vipleCompat.player;
  for (let i = 1; i <= 3; i++) {
    ws.onmessage({ data: makeKeyPacket() });
    player.fail('append test');
    assert.equal(player.failures, i);
    assert.equal(env.sandbox.vipleCompat.rtc.ready, false, '還在重試，不可以換路');
    assert.ok(env.document.body.classList.contains('streaming'));
  }
  ws.onmessage({ data: makeKeyPacket() });
  player.fail('append test');
  assert.equal(env.sandbox.vipleCompat.rtc.ready, true);
  assert.ok(env.document.body.classList.contains('streaming'));
});

test('直連失敗只有在新增 MSE 型別、還沒試過且未被證實不行時才改試 MSE 一次', () => {
  assert.equal(rules.directMseFallback('new', false, false, false, 'connect'), true);
  assert.equal(rules.directMseFallback('new', false, false, false, 'no_video'), true);
  assert.equal(rules.directMseFallback('new', false, false, false, 'lost'), true);
  assert.equal(rules.directMseFallback('new', false, false, false, 'codec'), false, '沒有共同編碼不試 MSE');
  assert.equal(rules.directMseFallback('old', false, false, false, 'connect'), false, '舊型別不變');
  assert.equal(rules.directMseFallback('', false, false, false, 'connect'), false, '沒有 MSE 不變');
  assert.equal(rules.directMseFallback('new', true, true, false, 'connect'), false, '已經走 MSE 不重複');
  assert.equal(rules.directMseFallback('new', false, true, false, 'lost'), false, '這一場只試一次');
  assert.equal(rules.directMseFallback('new', false, false, true, 'lost'), false, 'mseUnsupported 之後不再退回 MSE');
});

const testAsync = async (name, f) => {
  await f();
  done++;
  console.log('ok   ' + name);
};
const OFFER_H264 = 'v=0\r\nm=video 9 UDP/TLS/RTP/SAVPF 96\r\na=rtpmap:96 H264/90000\r\n';
const ONLY_NEW = (t) => /avc1\.42e02a/i.test(t);
const OLD_ONLY = (t) => /avc1\.4d402a/i.test(t);
const flush = async () => {
  for (let i = 0; i < 10; i++) await Promise.resolve();
};
function makeDirectEnv(extra) {
  return makeCompatEnv({
    mse: true, mseAccept: ONLY_NEW, rtc: true, videoStreamProp: 'srcObject', touch: true,
    rtcRemote: () => Promise.resolve(),
    rtcAnswer: () => Promise.resolve({ type: 'answer', sdp: OFFER_H264 }),
    rtcLocal: (pc) => { pc.localDescription = { type: 'answer', sdp: OFFER_H264 }; return Promise.resolve(); },
    ...extra,
  });
}
async function directOffer(env, ws) {
  ws.onmessage({ data: JSON.stringify({ t: 'offer', sdp: OFFER_H264 }) });
  await flush();
  const pc = env.rtcPeers[env.rtcPeers.length - 1];
  assert.ok(pc, '要建立 RTCPeerConnection');
  assert.equal(env.sandbox.vipleCompat.rtc.pc, pc);
  return pc;
}
function attachRtcVideo(env, pc) {
  pc.ontrack({ track: { kind: 'video' } });
  assert.equal(env.sandbox.vipleCompat.rtc.attached, true);
}
function pumpWithPong(env, ws, totalMs, step = 150) {
  let sentAt = 0;
  for (let left = totalMs; left > 0; left -= step) {
    env.advance(Math.min(step, left));
    for (; sentAt < ws.sent.length; sentAt++) {
      let m;
      try { m = JSON.parse(ws.sent[sentAt]); } catch (e) { continue; }
      if (m.t === 'ping' && ws.readyState === 1 && ws.onmessage) ws.onmessage({ data: JSON.stringify({ t: 'pong', id: m.id }) });
    }
  }
}
const idrCount = (ws) => ws.sent.filter((s) => { try { return JSON.parse(s).t === 'idr'; } catch (e) { return false; } }).length;

await testAsync('新增 MSE 型別：直連等不到畫面逾時就改用 MSE，恢復封包、追趕、關鍵幀與 cover', async () => {
  const env = makeDirectEnv({});
  env.load();
  env.find('.poster')[0].click();
  const ws = env.sockets[0];
  ws.readyState = 1;
  ws.onopen();
  ws.onmessage({ data: JSON.stringify({ t: 'video', w: 1280, h: 720, fps: 30, codec: 'avc1.4d402a' }) });
  const pc = await directOffer(env, ws);
  attachRtcVideo(env, pc);
  assert.equal(env.mediaSources.length, 0, '直連階段不走 MSE');
  assert.equal(idrCount(ws), 0);
  pumpWithPong(env, ws, 15100);
  assert.ok(env.document.body.classList.contains('streaming'), '改走 MSE，不可以結束');
  assert.equal(idrCount(ws), 1, '改走 MSE 要關鍵幀');
  const compat = env.sandbox.vipleCompat;
  assert.equal(compat.via, 'ws');
  assert.ok(compat.player.timer, '追趕計時器要恢復');
  const cover = env.byClass('cover')[0];
  assert.notEqual(cover.style.display, 'none', '等 MSE 第一張畫面時要顯示 cover');
  assert.equal(cover.querySelector('p').textContent, env.text.stConnecting);
  ws.onmessage({ data: makeKeyPacket([0x67, 0x42, 0xe0, 0x2a, 0xab, 0xcd]) });
  assert.equal(env.mediaSources.length, 1, 'Player.packet 要恢復並建立 MediaSource');
  assert.ok(env.sourceBuffers.length >= 1);
  assert.ok(env.sourceBuffers[0].appended.length >= 1);
  const video = env.find('video')[0];
  video.readyState = 2;
  video.videoWidth = 1280;
  video.videoHeight = 720;
  video.buffered = { length: 1, start: () => 0, end: () => 1 };
  env.advance(200);
  assert.equal(cover.style.display, 'none', 'MSE 第一張畫面出來就收起 cover');
});

test('直連失敗退回 MSE 後 MSE 也失敗：照原本直連原因結束，不再換路', () => {
  const env = makeDirectEnv({ addFail: true });
  env.load();
  env.find('.poster')[0].click();
  const ws = env.sockets[0];
  ws.readyState = 1;
  ws.onopen();
  ws.onmessage({ data: JSON.stringify({ t: 'video', w: 1280, h: 720, fps: 30, codec: 'avc1.4d402a' }) });
  ws.onmessage({ data: JSON.stringify({ t: 'rtcoff' }) });
  assert.ok(env.document.body.classList.contains('streaming'));
  assert.equal(idrCount(ws), 1);
  assert.equal(env.byClass('cover')[0].style.display, '');
  ws.onmessage({ data: makeKeyPacket([0x67, 0x42, 0xe0, 0x2a, 0xab, 0xcd]) });
  assert.equal(env.mediaSources.length, 1);
  assert.equal(env.sourceBuffers.length, 0);
  assert.ok(!env.document.body.classList.contains('streaming'), 'MSE 再失敗就結束');
  assert.ok(env.byClass('banner').some((b) => b.textContent === env.text.err_connection_failed));
  assert.equal(env.alerts.length, 0);
});

await testAsync('mseUnsupported 之後直連再失敗：直接結束，不再重試 MSE', async () => {
  const env = makeDirectEnv({ mseAccept: OLD_ONLY });
  env.load();
  env.find('.poster')[0].click();
  const ws = env.sockets[0];
  ws.readyState = 1;
  ws.onopen();
  ws.onmessage({ data: JSON.stringify({ t: 'video', w: 1280, h: 720, fps: 30, codec: 'avc1.64002a' }) });
  ws.onmessage({ data: makeKeyPacket([0x67, 0x64, 0x00, 0x2a, 0xab, 0xcd]) });
  assert.equal(env.mediaSources.length, 0, '實際 SPS 型別不支援就不建 MediaSource');
  assert.equal(env.sandbox.vipleCompat.rtc.ready, true, '已經改走直連');
  const pc = await directOffer(env, ws);
  assert.equal(idrCount(ws), 0);
  pc.connectionState = 'failed';
  env.advance(150);
  assert.equal(env.mediaSources.length, 0, '不可以再退回 MSE');
  assert.equal(idrCount(ws), 0, '沒有再要 MSE 的關鍵幀');
  assert.ok(!env.document.body.classList.contains('streaming'));
  assert.ok(env.byClass('banner').some((b) => b.textContent === env.text.err_connection_failed));
});

await testAsync('直連播到一半斷線（lost）也改用 MSE，cover 顯示重新連線並沿用 toWs', async () => {
  const env = makeDirectEnv({});
  env.load();
  env.find('.poster')[0].click();
  const ws = env.sockets[0];
  ws.readyState = 1;
  ws.onopen();
  ws.onmessage({ data: JSON.stringify({ t: 'video', w: 1280, h: 720, fps: 30, codec: 'avc1.4d402a' }) });
  const pc = await directOffer(env, ws);
  attachRtcVideo(env, pc);
  const rtcVideo = env.find('video.rtc')[0];
  rtcVideo.videoWidth = 1280;
  rtcVideo.videoHeight = 720;
  rtcVideo.readyState = 2;
  for (let i = 0; i < 3; i++) {
    rtcVideo.currentTime += 0.1;
    pumpWithPong(env, ws, 150);
  }
  assert.equal(env.sandbox.vipleCompat.via, 'rtc');
  assert.equal(env.byClass('cover')[0].style.display, 'none');
  pc.connectionState = 'failed';
  pumpWithPong(env, ws, 150);
  const compat = env.sandbox.vipleCompat;
  assert.ok(env.document.body.classList.contains('streaming'), '還有 MSE 可以退回');
  assert.equal(compat.via, 'ws');
  assert.equal(compat.rtc.pc, null);
  assert.equal(idrCount(ws), 1, '要關鍵幀');
  assert.ok(ws.sent.some((s) => { try { const m = JSON.parse(s); return m.t === 'fb' && m.via === 'ws'; } catch (e) { return false; } }), '沿用 toWs 回報閘道');
  const cover = env.byClass('cover')[0];
  assert.notEqual(cover.style.display, 'none');
  assert.equal(cover.querySelector('p').textContent, env.text.reconnecting);
  ws.onmessage({ data: makeKeyPacket([0x67, 0x42, 0xe0, 0x2a, 0xab, 0xcd]) });
  assert.equal(env.mediaSources.length, 1, 'Player.packet 已恢復');
});

test('old 型別照舊先用 MSE，沒有 MSE 時直連失敗照舊結束且不改試 MSE', () => {
  const oldEnv = makeDirectEnv({ mseAccept: OLD_ONLY });
  oldEnv.load();
  oldEnv.find('.poster')[0].click();
  const oldWs = oldEnv.sockets[0];
  oldWs.readyState = 1;
  oldWs.onopen();
  oldWs.onmessage({ data: JSON.stringify({ t: 'video', w: 1280, h: 720, fps: 30, codec: 'avc1.64002a' }) });
  oldWs.onmessage({ data: makeKeyPacket() });
  assert.equal(oldEnv.mediaSources.length, 1, 'old 型別仍走 MSE');
  assert.equal(oldEnv.sourceBuffers.length, 1);
  assert.equal(idrCount(oldWs), 0);

  const env = makeCompatEnv({ rtc: true, videoStreamProp: 'srcObject', touch: true });
  env.load();
  env.find('.poster')[0].click();
  const ws = env.sockets[0];
  ws.readyState = 1;
  ws.onopen();
  ws.onmessage({ data: JSON.stringify({ t: 'rtcoff' }) });
  assert.ok(!env.document.body.classList.contains('streaming'));
  assert.ok(env.byClass('banner').some((b) => b.textContent === env.text.err_connection_failed));
  assert.equal(idrCount(ws), 0, '沒有 MSE 不可以改試 MSE');
});

function makeVideoPacket(frame, pts, key, sps) {
  const s = sps || [0x67, 0x4d, 0x40, 0x2a, 0xab, 0xcd];
  const body = key
    ? [0, 0, 0, 1, ...s, 0, 0, 0, 1, 0x68, 0xee, 0x3c, 0x80, 0, 0, 0, 1, 0x65, 0x88, 0x84, 0x21, 0x00, 0x01]
    : [0, 0, 0, 1, 0x41, 0x88, 0x84, 0x21, 0x00, 0x01];
  const buf = new ArrayBuffer(16 + body.length);
  const v = new DataView(buf);
  v.setUint8(0, 1);
  v.setUint8(1, key ? 1 : 0);
  v.setUint32(4, frame, true);
  v.setUint32(8, pts, true);
  v.setUint32(12, 0, true);
  new Uint8Array(buf, 16).set(body);
  return buf;
}

test('播放位置不前進時，關鍵幀位置與 MSE 緩衝都有上限', () => {
  const env = makeCompatEnv({ mse: true, touch: true });
  env.load();
  env.find('.poster')[0].click();
  const ws = env.sockets[0];
  ws.readyState = 1;
  ws.onopen();
  ws.onmessage({ data: JSON.stringify({ t: 'video', w: 1280, h: 720, fps: 60, codec: 'avc1.4d402a' }) });
  ws.onmessage({ data: makeVideoPacket(0, 0, true) });
  assert.equal(env.sourceBuffers.length, 1);
  const sb = env.sourceBuffers[0];
  const video = env.find('video')[0];
  let start = 0;
  let removed = 0;
  sb.remove = (from, to) => {
    removed++;
    start = Math.max(start, to);
  };
  video.buffered = { length: 1, start: () => start, end: () => (env.sandbox.vipleCompat.player.time) / 1e6 };
  video.currentTime = 0; // 自動播放被擋或分頁在背景：播放位置不動
  const player = env.sandbox.vipleCompat.player;
  for (let i = 1; i <= 1800; i++) ws.onmessage({ data: makeVideoPacket(i, i * 16667, i % 120 === 0) });
  assert.ok(removed > 0, '緩衝超過上限要移除舊範圍');
  assert.ok(player.keys.length <= 240, `關鍵幀位置不可以一直長：${player.keys.length}`);
  assert.ok(player.time / 1e6 - start <= 21, `緩衝要有上限：${(player.time / 1e6 - start).toFixed(1)} s`);
});

test('播放位置不前進時，密集關鍵幀把位置表擠滿後緩衝仍照樣裁切', () => {
  const env = makeCompatEnv({ mse: true, touch: true });
  env.load();
  env.find('.poster')[0].click();
  const ws = env.sockets[0];
  ws.readyState = 1;
  ws.onopen();
  ws.onmessage({ data: JSON.stringify({ t: 'video', w: 1280, h: 720, fps: 60, codec: 'avc1.4d402a' }) });
  ws.onmessage({ data: makeVideoPacket(0, 0, true) });
  assert.equal(env.sourceBuffers.length, 1);
  const sb = env.sourceBuffers[0];
  const video = env.find('video')[0];
  let start = 0;
  let removed = 0;
  sb.remove = (from, to) => {
    removed++;
    start = Math.max(start, to);
  };
  video.buffered = { length: 1, start: () => start, end: () => env.sandbox.vipleCompat.player.time / 1e6 };
  video.currentTime = 0;
  const player = env.sandbox.vipleCompat.player;
  for (let i = 1; i <= 1800; i++) ws.onmessage({ data: makeVideoPacket(i, i * 16667, true) });
  assert.ok(removed > 0, '緩衝超過上限還是要移除舊範圍');
  assert.ok(player.keys.length <= 240, `關鍵幀位置不可以一直長：${player.keys.length}`);
  assert.ok(player.time / 1e6 - start <= 21, `緩衝要有上限：${(player.time / 1e6 - start).toFixed(1)} s`);
});

test('第一張 3 秒不出現：要一張關鍵幀救援，不跳播放位置、不等 GOP 的 20 秒', () => {
  const env = makeCompatEnv({ mse: true, touch: true });
  env.load();
  env.find('.poster')[0].click();
  const ws = env.sockets[0];
  ws.readyState = 1;
  ws.onopen();
  ws.onmessage({ data: JSON.stringify({ t: 'video', w: 1280, h: 720, fps: 60, codec: 'avc1.4d402a' }) });
  ws.onmessage({ data: makeVideoPacket(0, 0, true) });
  const video = env.find('video')[0];
  const player = env.sandbox.vipleCompat.player;
  video.buffered = { length: 1, start: () => 0, end: () => player.time / 1e6 };
  video.currentTime = 0;
  env.advance(2999);
  assert.equal(idrCount(ws), 0, '未滿 3 秒不要關鍵幀');
  env.advance(1);
  assert.equal(idrCount(ws), 1, '滿 3 秒要一張關鍵幀');
  assert.equal(video.currentTime, 0, '救援不跳播放位置，免得解碼器重來');
  assert.ok(ws.sent.some((s) => String(s).includes('compat first rescue key')), '要留下救援 log');
  env.advance(2000);
  assert.equal(idrCount(ws), 2, '還沒出畫面就至少隔 2 秒再要');
  video.readyState = 2;
  video.videoWidth = 1280;
  video.videoHeight = 720;
  env.advance(200);
  assert.equal(player.started, true);
  const asks = idrCount(ws);
  env.advance(4000);
  assert.equal(idrCount(ws), asks, '有畫面就不再救援');
});

test('跳轉不加 keep；跳過去還沒恢復前不再跳；真的掉張才降（60→30）', () => {
  const env = makeCompatEnv({ mse: true, touch: true });
  env.load();
  env.find('.poster')[0].click();
  const ws = env.sockets[0];
  ws.readyState = 1;
  ws.onopen();
  ws.onmessage({ data: JSON.stringify({ t: 'video', w: 1280, h: 720, fps: 60, codec: 'avc1.4d402a' }) });
  ws.onmessage({ data: makeVideoPacket(0, 0, true) });
  for (let i = 1; i <= 60; i++) ws.onmessage({ data: makeVideoPacket(i, i * 16667, false) });
  const video = env.find('video')[0];
  const player = env.sandbox.vipleCompat.player;
  let dec = 40;
  video.getVideoPlaybackQuality = () => ({ totalVideoFrames: dec, droppedVideoFrames: 0 });
  video.buffered = { length: 1, start: () => 0, end: () => player.time / 1e6 };
  video.readyState = 2;
  video.videoWidth = 1280;
  video.videoHeight = 720;
  video.currentTime = 0;
  env.advance(100);
  assert.equal(player.started, true);
  // 跳過去之後畫面還沒恢復：不可以再跳；跳轉不是緩衝不夠，keep 不變
  const keep = player.keep;
  for (let i = 0; i < 8; i++) {
    video.currentTime = 0;
    env.advance(100);
  }
  assert.ok(player.seekAt > 0 && env.now() - player.seekAt >= 600, '第一次跳過去之後一直在等，沒有再跳');
  assert.equal(player.keep, keep);
  assert.ok(!ws.sent.some((s) => /compat (fps|size) /.test(String(s))), '沒有丟張、畫面追得上就不降階');
});

test('Player 30 張：keep 下限是 0.333；停過的下限 15 秒後不降，兩分鐘才降一階', () => {
  const env = makeCompatEnv({ mse: true, touch: true });
  env.load();
  env.find('.poster')[0].click();
  const ws = env.sockets[0];
  ws.readyState = 1;
  ws.onopen();
  ws.onmessage({ data: JSON.stringify({ t: 'video', w: 1280, h: 720, fps: 30, codec: 'avc1.4d402a' }) });
  const player = env.sandbox.vipleCompat.player;
  assert.equal(player.fps, 30);
  assert.equal(player.keep, 0.333);
  assert.equal(player.keepFloor, 0.333);
  ws.onmessage({ data: makeVideoPacket(0, 0, true) });
  env.advance(33);
  player.dry = true; // 剛剛在 0.333 見底停過
  ws.onmessage({ data: makeVideoPacket(1, 33333, false) });
  assert.equal(player.keep, 0.383, '停過就把 keep 往上加一階');
  assert.equal(player.keepFloor, 0.383, '記住 0.333 會停');
  const video = env.find('video')[0];
  const at = env.now();
  video.readyState = 2;
  video.videoWidth = 1280;
  video.videoHeight = 720;
  player.started = true;
  player.dry = false;
  player.dryAt = at + 10000;
  player.was = 10;
  video.currentTime = 10;
  video.buffered = { length: 1, start: () => 0, end: () => 10.4 };
  player.keepAt = at - 20000;
  player.floorAt = at;
  player.chase();
  assert.equal(player.keep, 0.383, '穩定 15 秒也不可以降回會停的 0.333');
  player.keepAt = at - 120001;
  player.floorAt = at - 120001;
  video.currentTime = 10.1;
  video.buffered = { length: 1, start: () => 0, end: () => 10.5 };
  player.chase();
  assert.equal(player.keepFloor, 0.333, '兩分鐘沒事才降一階');
  assert.equal(player.keep, 0.333);
});

test('Player 緩衝不足放慢到 0.9 補回 keep，稀疏時不放慢，補到 keep 回 1', () => {
  const env = makeCompatEnv({ mse: true, touch: true });
  env.load();
  env.find('.poster')[0].click();
  const ws = env.sockets[0];
  ws.readyState = 1;
  ws.onopen();
  ws.onmessage({ data: JSON.stringify({ t: 'video', w: 1280, h: 720, fps: 30, codec: 'avc1.4d402a' }) });
  ws.onmessage({ data: makeVideoPacket(0, 0, true) });
  const player = env.sandbox.vipleCompat.player;
  const video = env.find('video')[0];
  const at = env.now();
  video.readyState = 2;
  video.videoWidth = 1280;
  video.videoHeight = 720;
  player.started = true;
  player.dry = false;
  player.dryAt = at;
  player.keep = 0.333;
  player.keepFloor = 0.333;
  player.keepAt = at;
  player.floorAt = at;
  video.currentTime = 10;
  video.buffered = { length: 1, start: () => 0, end: () => 10.05 };
  player.arriveTimes = [at - 900, at - 600, at - 300]; // 畫面稀疏
  player.chase();
  assert.equal(video.playbackRate, 1, '稀疏時不要放慢');
  player.arriveTimes = Array.from({ length: 30 }, (_, i) => at - 967 + i * 32); // 密集
  player.chase();
  assert.equal(video.playbackRate, 0.9, '緩衝明顯小於 keep 要放慢');
  video.currentTime = 10.02;
  video.buffered = { length: 1, start: () => 0, end: () => 10.22 };
  player.chase();
  assert.equal(video.playbackRate, 0.9, '還沒補到 keep 繼續慢');
  video.currentTime = 10.02;
  video.buffered = { length: 1, start: () => 0, end: () => 10.36 };
  player.chase();
  assert.equal(video.playbackRate, 1, '補到 keep 回原速');
});

test('Player 等新的關鍵幀後面有緩衝才跳；緩衝不足時放慢補回來', () => {
  const env = makeCompatEnv({ mse: true, touch: true });
  env.load();
  env.find('.poster')[0].click();
  const ws = env.sockets[0];
  ws.readyState = 1;
  ws.onopen();
  ws.onmessage({ data: JSON.stringify({ t: 'video', w: 1280, h: 720, fps: 30, codec: 'avc1.4d402a' }) });
  ws.onmessage({ data: makeVideoPacket(0, 0, true) });
  const player = env.sandbox.vipleCompat.player;
  const video = env.find('video')[0];
  const at = env.now();
  video.readyState = 2;
  video.videoWidth = 1280;
  video.videoHeight = 720;
  video.getVideoPlaybackQuality = () => ({ totalVideoFrames: 100, droppedVideoFrames: 0 });
  player.started = true;
  player.dry = false;
  player.dryAt = at;
  player.keep = 0.333;
  player.keepFloor = 0.333;
  player.keepAt = at;
  player.floorAt = at;
  player.was = 10;
  video.currentTime = 10;
  let end = 11.6; // 落後 1.6 秒，超過 keep+1.2
  video.buffered = { length: 1, start: () => 0, end: () => end };
  // 目標 11.267，前面的 9.4 太遠，11.5 剛到、後面只有 0.1 秒
  player.keys = [9.4, 11.5];
  player.counts = () => ({ dec: 100, drop: 0 });
  player.arriveTimes = Array.from({ length: 30 }, (_, i) => at - 967 + i * 32);
  player.chase();
  assert.equal(video.currentTime, 10, '後面還沒有緩衝：先不跳');
  end = 11.9;
  player.chase();
  assert.ok(video.currentTime >= 11.5 && end - video.currentTime >= 0.33, '累積夠了才跳，跳完還有緩衝');
  assert.equal(player.keepFloor, 0.333, '跳轉不是緩衝不夠，下限不變');
  // 緩衝只剩 0.2 秒，明顯小於 keep 0.383
  const at2 = env.now();
  video.currentTime = 11.7;
  player.was = 11.7;
  player.dryAt = at2;
  player.seekAt = 0;
  player.arriveTimes = Array.from({ length: 30 }, (_, i) => at2 - 967 + i * 32);
  player.chase();
  assert.equal(video.playbackRate, 0.9, '緩衝變少，要放慢補回');
});

test('4K 的 SPS level 5.1 MSE 不收：直接退回 1080p60，MSE 仍然可用', () => {
  const env = makeCompatEnv({ mse: true, touch: true });
  env.sandbox.localStorage.setItem('viple.compat', JSON.stringify({ h: 2160, fps: 60 }));
  env.load();
  env.find('.poster')[0].click();
  const ws = env.sockets[0];
  ws.readyState = 1;
  ws.onopen();
  const starts = () => ws.sent.map((s) => { try { return JSON.parse(s); } catch (e) { return {}; } }).filter((m) => m.t === 'start');
  assert.equal(starts().length, 1);
  assert.equal(starts()[0].w, 3840);
  assert.equal(starts()[0].h, 2160);
  assert.equal(starts()[0].fps, 30, '4K 自動壓成 30 張');
  ws.onmessage({ data: JSON.stringify({ t: 'video', w: 3840, h: 2160, fps: 30, codec: 'avc1.640033' }) });
  ws.onmessage({ data: makeKeyPacket([0x67, 0x64, 0x00, 0x33, 0xab, 0xcd]) });
  assert.equal(env.mediaSources.length, 0, '4K SPS 不支援就不建 4K MSE');
  assert.equal(starts().length, 2, '要重新送 start 降成 1080p');
  assert.equal(starts()[1].w, 1920);
  assert.equal(starts()[1].h, 1080);
  assert.equal(starts()[1].fps, 60);
  assert.ok(ws.sent.some((s) => String(s).includes('compat mse 4k unsupported type')));
  assert.ok(ws.sent.some((s) => /compat size 1080p mseType .*from=2160p/.test(String(s))));
  assert.ok(env.document.body.classList.contains('streaming'), '不可以直接結束沒畫面');
  assert.equal(env.alerts.length, 0);
  assert.equal(env.sandbox.vipleCompat.player.failures, 0);
  const fit = JSON.parse(env.sandbox.localStorage.getItem('viple.compat.fit.ws'));
  assert.equal(fit.h, 1080);
  assert.equal(fit.fps, 60);
  ws.onmessage({ data: JSON.stringify({ t: 'video', w: 1920, h: 1080, fps: 60, codec: 'avc1.4d402a' }) });
  ws.onmessage({ data: makeKeyPacket() });
  assert.equal(env.mediaSources.length, 1, '1080p 的 MSE 要能正常建立');
  assert.equal(env.sourceBuffers.length, 1);
  assert.ok(env.sourceBuffers[0].appended.length >= 1);
});

test('WebRTC 已接通還沒接手時不降 MSE；接手機會沒了且真的掉張才降', () => {
  const env = makeCompatEnv({ mse: true, touch: true });
  env.load();
  env.find('.poster')[0].click();
  const ws = env.sockets[0];
  ws.readyState = 1;
  ws.onopen();
  ws.onmessage({ data: JSON.stringify({ t: 'video', w: 1280, h: 720, fps: 60, codec: 'avc1.4d402a' }) });
  ws.onmessage({ data: makeVideoPacket(0, 0, true) });
  const video = env.find('video')[0];
  const compat = env.sandbox.vipleCompat;
  let quality = { totalVideoFrames: 200, droppedVideoFrames: 100 };
  video.getVideoPlaybackQuality = () => quality;
  compat.rtc.attached = true;
  compat.rtc.active = false;
  env.advance(250);
  assert.ok(!ws.sent.some((s) => /compat (fps|size) /.test(s)), 'RTC 已接通待接手時 MSE 不因掉張降級');
  compat.rtc.attached = false;
  video.videoWidth = 1280;
  video.readyState = 4;
  compat.player.started = true;
  const lowerings = () => ws.sent.filter((s) => /compat (fps|size) /.test(s)).length;
  const tick = () => { ws.onmessage({ data: '{"t":"x"}' }); env.advance(250); }; // 一直有訊息，不然 10 秒後當成斷線
  const play = (ms) => { for (let k = 0; k < ms / 250; k++) { quality = { totalVideoFrames: quality.totalVideoFrames + 15, droppedVideoFrames: quality.droppedVideoFrames + 6 }; tick(); } };
  play(7000);
  assert.equal(lowerings(), 0, '開場 8 秒內不判斷');
  play(5000);
  assert.equal(lowerings(), 1);
  for (let k = 0; k < 40; k++) tick(); // 累計沒有再增加：同一批掉張不可以再降一次
  assert.equal(lowerings(), 1);
  const lowered = ws.sent.map((s) => { try { return JSON.parse(s); } catch (e) { return {}; } })
    .filter((m) => m.t === 'log' && /compat fps 30 drops.*from=60/.test(m.e)).map((m) => m.e);
  assert.equal(lowered.length, 1, lowered.join(' | '));
});

await testAsync('相容版全螢幕：選項被 Promise 拒絕時退回不帶選項', async () => {
  const calls = [];
  const el = {
    requestFullscreen(o) {
      calls.push(o);
      return o ? Promise.reject(new TypeError('bad option')) : Promise.resolve('ok');
    },
  };
  assert.equal(await rules.fullscreenRequest(el), 'ok');
  assert.equal(calls[0]?.keyboardLock, 'browser');
  assert.equal(calls[1], undefined);
});

const compatFilterEnv = () => {
  const now = Math.floor(Date.now() / 1000);
  const many = [
    { id: 'a1', title: 'Recent Older', source: 'steam-auto', lastPlayed: now - 120, playtime: 5 },
    { id: 'a2', title: 'Recent Newer', source: 'steam-auto', lastPlayed: now - 60, playtime: 5 },
  ];
  for (let i = 3; i <= 16; i++) many.push({ id: 'a' + i, title: 'Game ' + i, source: 'steam-auto', lastPlayed: 0, playtime: 0 });
  const counts = { apps: 0 };
  const env = makeCompatEnv({
    mse: true, touch: true,
    xhr(method, url) {
      if (method === 'GET' && url === 'api/apps') {
        counts.apps++;
        return { status: 200, body: JSON.stringify(many) };
      }
      return undefined;
    },
  });
  env.load();
  return { env, counts };
};

test('相容版過濾列：12 個以上才出現，搜尋鈕按了才出現輸入框，組字中不套用、結束補套用一次', () => {
  const { env, counts } = compatFilterEnv();
  const empty = env.byClass('filter-empty')[0];
  assert.equal(env.byClass('filters').length, 1);
  assert.equal(env.byClass('poster').length, 16);
  assert.deepEqual(env.byClass('filter-tab').map((b) => b.textContent), [env.text.filterAll, env.text.filterRecent, env.text.filterNew]);
  assert.equal(env.document.activeElement, env.byClass('poster')[0], '開頁焦點仍在第一張海報');
  const input = env.byClass('filter-input')[0];
  assert.equal(input.hidden, true, '平常只顯示搜尋鈕');
  env.byClass('filter-search-open')[0].click();
  assert.equal(input.hidden, false);
  assert.equal(env.document.activeElement, input, '按了搜尋才出現輸入框並取得焦點');
  input.dispatchEvent({ type: 'compositionstart' });
  input.value = 'zzz';
  input.dispatchEvent({ type: 'input' });
  env.advance(500);
  assert.equal(env.byClass('poster').length, 16, '組字中不套用');
  input.dispatchEvent({ type: 'compositionend' });
  assert.equal(env.byClass('poster').length, 0, '組字結束立刻補套用一次');
  assert.equal(empty.hidden, false);
  assert.ok(empty.textContent.includes(env.text.filterNoMatch));
  assert.equal(env.document.activeElement, input, '打字中沒有結果焦點留在輸入框');
  let ev = env.document.dispatchKey(461, 'BrowserBack');
  assert.equal(ev.prevented, true);
  assert.equal(input.value, '');
  assert.equal(env.byClass('poster').length, 16);
  assert.equal(env.document.activeElement, input, '清掉搜尋字後焦點還在輸入框');
  ev = env.document.dispatchKey(461, 'BrowserBack');
  assert.equal(ev.prevented, false, '搜尋字空了就不再攔返回，第二次才離開頁面');
  input.value = 'Game 1';
  input.dispatchEvent({ type: 'input' });
  env.advance(149);
  assert.equal(env.byClass('poster').length, 16, '打字要停 150 ms 才套用');
  env.advance(1);
  assert.equal(env.byClass('poster').length, 7);
  input.value = 'zzz';
  input.dispatchEvent({ type: 'input' });
  env.advance(150);
  empty.querySelector('button').click();
  assert.equal(input.value, '');
  assert.equal(input.hidden, true);
  assert.equal(env.byClass('poster').length, 16);
  assert.equal(env.byClass('filter-tab')[0].getAttribute('aria-checked'), 'true');
  assert.equal(counts.apps, 1, '切換分頁與打字都不重新抓清單');
});

test('相容版過濾列的方向鍵：最上列海報上到過濾列、下回海報、過濾列與上方按鈕走得通，輸入框上下離開左右留給游標', () => {
  const { env } = compatFilterEnv();
  const filter = env.byClass('filters')[0];
  const inside = (el, box) => {
    while (el) {
      if (el === box) return true;
      el = el.parentNode;
    }
    return false;
  };
  const posters = () => env.byClass('poster');
  assert.equal(env.document.activeElement, posters()[0]);
  assert.ok(env.document.dispatchKey(38, 'ArrowUp').prevented);
  assert.ok(inside(env.document.activeElement, filter), '最上列海報按上要到過濾列');
  assert.ok(env.document.dispatchKey(40, 'ArrowDown').prevented);
  assert.equal(env.document.activeElement, posters()[0], '過濾列按下回海報');
  env.document.dispatchKey(38, 'ArrowUp');
  assert.ok(inside(env.document.activeElement, filter));
  assert.ok(env.document.dispatchKey(38, 'ArrowUp').prevented);
  const above = env.document.activeElement;
  assert.ok(above && !inside(above, filter) && !posters().includes(above), '過濾列按上要到上方既有按鈕');
  assert.ok(env.document.dispatchKey(40, 'ArrowDown').prevented);
  assert.ok(inside(env.document.activeElement, filter), '上方按鈕按下回過濾列');
  env.byClass('filter-search-open')[0].click();
  const input = env.byClass('filter-input')[0];
  assert.equal(env.document.activeElement, input);
  assert.equal(env.document.dispatchKey(37, 'ArrowLeft').prevented, false, '左右鍵留給游標');
  assert.equal(env.document.dispatchKey(39, 'ArrowRight').prevented, false);
  assert.equal(env.document.activeElement, input);
  assert.ok(env.document.dispatchKey(38, 'ArrowUp').prevented);
  assert.ok(inside(env.document.activeElement, filter), '輸入框按上離開');
  env.byClass('filter-search-open')[0].click();
  assert.equal(env.document.activeElement, input);
  assert.ok(env.document.dispatchKey(40, 'ArrowDown').prevented);
  assert.ok(posters().includes(env.document.activeElement), '輸入框按下回海報');
  const pick = (i) => {
    const tab = env.byClass('filter-tab')[i];
    tab.focus();
    tab.click();
    assert.equal(env.document.activeElement, tab, '換分頁後焦點留在分頁上，才能接著換下一個');
    env.document.dispatchKey(40, 'ArrowDown');
    return env.document.activeElement.textContent;
  };
  const recent = pick(1);
  assert.deepEqual(posters().map((p) => p.textContent), ['Recent Newer', 'Recent Older'], '最近玩過依時間新到舊');
  assert.equal(recent, 'Recent Older', '原本選的海報還在，按下就回到它');
  const fresh = pick(2);
  assert.equal(posters().length, 14);
  assert.equal(fresh, 'Game 3', '原本選的不在就到第一個');
  env.byClass('filter-tab')[1].focus();
  env.byClass('filter-tab')[1].click();
  assert.equal(pick(0), 'Game 3', '只是經過別的分頁（那裡沒有這一款），切回來還是原本那一款');
});

function makeAudioPacket(seq, timeMs) {
  const buf = new ArrayBuffer(8 + 8 + 16);
  const v = new DataView(buf);
  v.setUint8(0, 4);
  v.setUint8(1, 1);
  v.setUint16(2, seq & 0xffff, true);
  v.setUint32(4, timeMs >>> 0, true);
  return buf;
}

function installFakeAudio(env, opts = {}) {
  const attempts = [];
  const contexts = [];
  const sources = [];
  const urls = [];
  function FakeAudioContext(o) {
    attempts.push(o);
    if (o && opts.throwOptions) throw new Error('no options');
    this.state = 'running';
    this.destination = {};
    this.resumes = 0;
    const ctx = this;
    Object.defineProperty(this, 'currentTime', { get() { return env.now() / 1000; }, configurable: true });
    if (opts.worklet) {
      this.audioWorklet = {
        addModule(u) {
          urls.push(String(u));
          return opts.workletFail ? Promise.reject(new Error('load failed')) : Promise.resolve();
        },
      };
    }
    contexts.push(this);
  }
  FakeAudioContext.prototype.resume = function () { this.resumes++; this.state = 'running'; return Promise.resolve(); };
  FakeAudioContext.prototype.suspend = function () { this.state = 'suspended'; return Promise.resolve(); };
  FakeAudioContext.prototype.close = function () { this.state = 'closed'; return Promise.resolve(); };
  FakeAudioContext.prototype.createBuffer = function (ch, n, rate) {
    const data = [new Float32Array(n), new Float32Array(n)];
    return { length: n, sampleRate: rate, getChannelData(c) { return data[c]; } };
  };
  FakeAudioContext.prototype.createBufferSource = function () {
    const s = {
      buffer: null, playbackRate: { value: 1 }, connected: false, startedAt: 0,
      connect() { s.connected = true; },
      start(t) { s.startedAt = t; sources.push(s); },
      noteOn(t) { s.startedAt = t; sources.push(s); },
    };
    return s;
  };
  env.sandbox.AudioContext = FakeAudioContext;
  return { attempts, contexts, sources, urls };
}

function openStreamSocket(env) {
  const ws = env.sockets[env.sockets.length - 1];
  ws.readyState = 1;
  ws.send = function (data) {
    ws.sent.push(data);
    if (typeof data !== 'string') return;
    try {
      const m = JSON.parse(data);
      if (m.t === 'ping' && typeof ws.onmessage === 'function') ws.onmessage({ data: JSON.stringify({ t: 'pong', id: m.id }) });
    } catch (e) { /* 不是 JSON */ }
  };
  ws.onopen();
  return ws;
}
const sentLogs = (ws) => ws.sent.filter((s) => typeof s === 'string' && s.includes('"t":"log"')).map((s) => JSON.parse(s).e);

test('相容版聲音：沒有 AudioWorklet 時退回排程，AudioContext 先要 48000，playbackRate 微調且不整段丟掉', () => {
  const env = makeCompatEnv({ mse: true, touch: true });
  const fake = installFakeAudio(env);
  env.load();
  env.find('.poster')[0].click();
  const sound = env.sandbox.vipleCompat.sound;
  assert.equal(sound.mode, 'fallback');
  assert.equal(fake.contexts.length, 1);
  assert.deepEqual(JSON.parse(JSON.stringify(fake.attempts[0])), { sampleRate: 48000, latencyHint: 'playback' });
  for (let i = 0; i < 4; i++) {
    env.advance(10);
    sound.packet(makeAudioPacket(i, i * 10));
  }
  assert.equal(fake.sources.length, 1, '四包排一段');
  const r1 = fake.sources[0].playbackRate.value;
  assert.ok(r1 >= 0.995 && r1 <= 1.005, `first rate ${r1}`);
  for (let i = 4; i < 8; i++) {
    env.advance(10);
    sound.packet(makeAudioPacket(i, i * 10));
  }
  assert.equal(fake.sources.length, 2);
  const r2 = fake.sources[1].playbackRate.value;
  assert.ok(r2 >= 0.995 && r2 <= 1.005, `second rate ${r2}`);
  // 積了很多也不要整段丟掉：照樣排，只是放快一點
  sound.fb.at = env.now() / 1000 + 0.5;
  for (let i = 8; i < 12; i++) {
    env.advance(10);
    sound.packet(makeAudioPacket(i, i * 10));
  }
  assert.equal(fake.sources.length, 3, '積太多仍要排出去');
  const r3 = fake.sources[2].playbackRate.value;
  assert.ok(r3 > 1.005 && r3 <= 1.02, `excess rate ${r3}`);
  const st = sound.stats();
  assert.equal(st.target, 100);
  assert.equal(st.underruns, 0);
  assert.equal(st.over, 0);
  assert.ok(Number.isFinite(st.rate) && Number.isFinite(st.gap) && Number.isFinite(st.audio));
});

test('相容版聲音：AudioContext 不認得選項時退回預設，非安全內容不走 AudioWorklet', () => {
  const env = makeCompatEnv({ mse: true, touch: true });
  const fake = installFakeAudio(env, { throwOptions: true, worklet: true });
  env.sandbox.isSecureContext = false;
  env.sandbox.AudioWorkletNode = function () {};
  env.load();
  env.find('.poster')[0].click();
  const sound = env.sandbox.vipleCompat.sound;
  assert.equal(sound.mode, 'fallback');
  assert.equal(fake.attempts.length, 2);
  assert.equal(fake.attempts[0].sampleRate, 48000);
  assert.equal(fake.attempts[1], undefined);
  assert.deepEqual(fake.urls, [], '非安全內容不載入 worklet');
});

await testAsync('相容版聲音：有 AudioWorklet 時轉交封包，統計與見底紀錄寫進 log 且那行不超過 400 字元', async () => {
  const env = makeCompatEnv({ mse: true, touch: true });
  const fake = installFakeAudio(env, { worklet: true });
  const nodes = [];
  env.sandbox.AudioWorkletNode = function FakeWorkletNode(ctx, name, opts) {
    this.ctx = ctx;
    this.name = name;
    this.opts = opts;
    this.connected = false;
    this.disconnected = false;
    const node = this;
    this.port = {
      posted: [],
      onmessage: null,
      postMessage(m) { this.posted.push(m); },
    };
    nodes.push(this);
  };
  env.sandbox.AudioWorkletNode.prototype.connect = function () { this.connected = true; };
  env.sandbox.AudioWorkletNode.prototype.disconnect = function () { this.disconnected = true; };
  env.load();
  env.find('.poster')[0].click();
  const sound = env.sandbox.vipleCompat.sound;
  assert.equal(sound.mode, 'pending');
  const before = makeAudioPacket(1, 10);
  sound.packet(before);
  assert.equal(sound.pending.length, 1);
  await flush();
  assert.equal(sound.mode, 'worklet');
  assert.deepEqual(fake.urls, ['compat-audio.js']);
  assert.equal(nodes.length, 1);
  assert.equal(nodes[0].name, 'compat-audio');
  assert.equal(nodes[0].connected, true);
  assert.equal(nodes[0].port.posted.length, 1);
  assert.ok(nodes[0].port.posted[0] && nodes[0].port.posted[0].length === before.byteLength && nodes[0].port.posted[0][0] === 4);
  const ws = openStreamSocket(env);
  ws.onmessage({ data: JSON.stringify({ t: 'video', w: 1280, h: 720, fps: 30, codec: 'avc1.4d402a' }) });
  ws.onmessage({ data: makeKeyPacket() });
  const v = env.find('video')[0];
  v.readyState = 2;
  v.videoWidth = 1280;
  v.videoHeight = 720;
  v.buffered = { length: 1, start: () => 0, end: () => 1 };
  env.advance(300);
  nodes[0].port.onmessage({ data: { audio: 88, target: 120, underruns: 2, gap: 25, rate: -200, over: 10, event: 'underrun' } });
  assert.deepEqual(JSON.parse(JSON.stringify(sound.stats())), { audio: 88, target: 120, underruns: 2, gap: 25, rate: -200, over: 10 });
  let under = sentLogs(ws).filter((e) => e.startsWith('compat audio underrun '));
  assert.equal(under.length, 1);
  assert.equal(under[0], 'compat audio underrun underruns=2 audio=88 atarget=120 agap=25 arate=-200 aover=10');
  assert.ok(under[0].length <= 400);
  nodes[0].port.onmessage({ data: { audio: 70, target: 140, underruns: 3, gap: 60, rate: 100, over: 10, event: 'underrun' } });
  under = sentLogs(ws).filter((e) => e.startsWith('compat audio underrun '));
  assert.equal(under.length, 1, '30 秒內不重複記');
  env.advance(30000);
  nodes[0].port.onmessage({ data: { audio: 75, target: 140, underruns: 4, gap: 80, rate: 120, over: 10, event: 'underrun' } });
  under = sentLogs(ws).filter((e) => e.startsWith('compat audio underrun '));
  assert.equal(under.length, 2, '隔 30 秒再記');
  const shown = sentLogs(ws).filter((e) => e.startsWith('compat shown='));
  assert.ok(shown.length >= 1);
  const line = shown[shown.length - 1];
  assert.match(line, / audio=70 atarget=140 underruns=3 agap=60 arate=100 aover=10$/);
  assert.ok(line.length <= 400, `line ${line.length}: ${line}`);
  sound.close();
  assert.equal(nodes[0].disconnected, true);
});

await testAsync('相容版聲音：AudioWorklet 載入失敗退回排程，先收到的封包不丟', async () => {
  const env = makeCompatEnv({ mse: true, touch: true });
  const fake = installFakeAudio(env, { worklet: true, workletFail: true });
  env.sandbox.AudioWorkletNode = function FakeWorkletNode() { this.port = { postMessage() {} }; };
  env.load();
  env.find('.poster')[0].click();
  const sound = env.sandbox.vipleCompat.sound;
  assert.equal(sound.mode, 'pending');
  for (let i = 0; i < 4; i++) sound.packet(makeAudioPacket(i, i * 10));
  await flush();
  assert.equal(sound.mode, 'fallback');
  assert.equal(sound.pending.length, 0);
  await Promise.resolve();
  assert.equal(fake.sources.length, 1, '載入前收到的四包要排出去');
});

const PROBE_KEY = 'viple.compat.probe4k';
const probeMse = (t) => /avc1\.640034/i.test(t) || /avc1\.(4D402A|64002A|4D401F|42E01F|42E01E)/i.test(t);
function makeProbeEnv(extra = {}) {
  const probeLog = { xhr: 0 };
  const env = makeCompatEnv({
    mse: true, touch: true, mseAccept: probeMse,
    video(el, e) {
      let playAt = 0;
      const origPlay = el.play;
      el.play = function () { playAt = e.now(); return origPlay.call(el); };
      if (!extra.keepQuality) {
        el.getVideoPlaybackQuality = function () {
          const elapsed = Math.max(0, e.now() - playAt);
          const p = typeof extra.quality === 'function' ? extra.quality(elapsed) : (extra.quality || { fps: 60, drop: 0 });
          return {
            totalVideoFrames: Math.floor(elapsed * p.fps / 1000),
            droppedVideoFrames: Math.floor(elapsed * (p.drop || 0) / 1000),
          };
        };
      }
      if (typeof extra.video === 'function') extra.video(el, e);
    },
    xhr(method, url) {
      if (method === 'GET' && url === 'probe4k.mp4') {
        probeLog.xhr++;
        if (extra.probeXhr) return extra.probeXhr(probeLog);
        if (extra.pending) return { pending: true };
        if (extra.xhrStatus && extra.xhrStatus !== 200) return { status: extra.xhrStatus, body: '', response: null };
        return { status: 200, body: '', response: { fakeBlob: true } };
      }
      if (typeof extra.xhr === 'function') return extra.xhr(method, url);
      return undefined;
    },
  });
  env.probeLog = probeLog;
  return env;
}
function seedProbeSettings(env) {
  env.sandbox.localStorage.setItem('viple.compat', JSON.stringify({ h: 2160, fps: 60 }));
}
function seedProbeRecord(env, rec) {
  env.sandbox.localStorage.setItem(PROBE_KEY, JSON.stringify(rec));
}
function probeNotesFromNextStream(env) {
  env.find('.poster')[0].click();
  const ws = openStreamSocket(env);
  return sentLogs(ws);
}

test('4K60 判定門檻（>=55 張/秒且 <=5% 掉張）與紀錄狀態', () => {
  assert.equal(rules.probe4kVerdict(55, 5), true);
  assert.equal(rules.probe4kVerdict(60, 0), true);
  assert.equal(rules.probe4kVerdict(54.9, 0), false);
  assert.equal(rules.probe4kVerdict(60, 5.01), false);
  assert.equal(rules.probe4kVerdict(60, -0.1), false);
  assert.equal(rules.probe4kVerdict(NaN, 0), false);
  const now = 1700000000000;
  const day = 86400000;
  assert.deepEqual(plain(rules.probe4kStatus(null, now)), { state: 'none', ok: false });
  assert.deepEqual(plain(rules.probe4kStatus('{bad', now)), { state: 'none', ok: false });
  assert.deepEqual(plain(rules.probe4kStatus(JSON.stringify({ state: 'measuring', at: now }), now)), { state: 'residual', ok: false });
  assert.deepEqual(plain(rules.probe4kStatus(JSON.stringify({ state: 'done', ok: 1, at: now - 1000 }), now)), { state: 'valid', ok: true });
  assert.deepEqual(plain(rules.probe4kStatus(JSON.stringify({ state: 'done', ok: 0, at: now - 1000 }), now)), { state: 'valid', ok: false });
  assert.equal(rules.probe4kStatus(JSON.stringify({ state: 'done', ok: 1, at: now - 30 * day }), now).state, 'expired');
  assert.equal(rules.probe4kStatus(JSON.stringify({ state: 'done', ok: 1, at: now + 1 }), now).state, 'expired');
});

test('4K60 量測結果控制 capFps 與階梯，未量測或不可以時堅守 30 張', () => {
  rules.setProbe4kAllowed(false);
  try {
    assert.equal(rules.capFps(2160, 60), 30);
    assert.equal(rules.capFps(2160, 60, true), 60);
    assert.equal(rules.capFps(2160, 60, false), 30);
    assert.equal(rules.capFps(2160, 120, true), 60, '最多 60');
    assert.equal(rules.capFps(2160, 30), 30);
    assert.equal(rules.capFps(1080, 60), 60);
    assert.equal(rules.capFps(1080, 60, false), 60);
    assert.deepEqual(plain(rules.climbLevel(2160, 30, 2160, 60)), { h: 2160, fps: 30 });
    assert.deepEqual(plain(rules.lowerLevel(2160, 60)), { h: 2160, fps: 30 });
    assert.deepEqual(plain(rules.lowerLevel(2160, 30)), { h: 1080, fps: 60 }, '2160p30→1080p60');
    const now = 1700000000000;
    assert.deepEqual(plain(rules.planStart(2160, 60, 60, null, now)), { h: 2160, fps: 30 });
    rules.setProbe4kAllowed(true);
    assert.equal(rules.capFps(2160, 60), 60);
    assert.deepEqual(plain(rules.climbLevel(2160, 30, 2160, 60)), { h: 2160, fps: 60 });
    assert.deepEqual(plain(rules.climbLevel(2160, 30, 2160, 30)), { h: 2160, fps: 30 });
    assert.deepEqual(plain(rules.planStart(2160, 60, 60, null, now)), { h: 2160, fps: 60 });
    assert.deepEqual(plain(rules.makeFit(2160, 60, now, 0)), { h: 2160, fps: 60, at: now, since: now, climb: false, fails: 0, retryAt: 0 });
    assert.equal(rules.parseFit(JSON.stringify({ h: 2160, fps: 60, at: now }), now).fps, 60);
    assert.deepEqual(plain(rules.lowerLevel(2160, 60)), { h: 2160, fps: 30 });
    assert.deepEqual(plain(rules.lowerLevel(2160, 30)), { h: 1080, fps: 60 });
  } finally {
    rules.setProbe4kAllowed(false);
  }
  assert.equal(rules.capFps(2160, 60), 30, '測試後還原');
});

test('4K60 量測成功：略過 300ms 量 1.5 秒、移除影片與釋放 blob URL，log 留到串流開始送出', () => {
  const env = makeProbeEnv();
  seedProbeSettings(env);
  env.load();
  assert.equal(env.probeLog.xhr, 1);
  const body = env.sandbox.document.body;
  assert.equal(body.children.length, 1, '量測用 video 要掛在頁面上');
  const v = body.children[0];
  assert.equal(v.tagName, 'VIDEO');
  assert.equal(v.muted, true, '一定要 muted');
  assert.notEqual(v.getAttribute('muted'), null);
  assert.equal(v.style.width, '2px');
  assert.equal(v.style.height, '2px');
  assert.equal(v.style.opacity, '0.01');
  assert.equal(JSON.parse(env.sandbox.localStorage.getItem(PROBE_KEY)).state, 'measuring', '開始前先寫正在量的記號');
  assert.equal(env.objectUrls.length, 1);
  env.advance(1799);
  assert.equal(env.sandbox.localStorage.getItem(PROBE_KEY) && JSON.parse(env.sandbox.localStorage.getItem(PROBE_KEY)).state, 'measuring', '還沒量完');
  env.advance(1);
  assert.equal(body.children.length, 0, '量完立刻移除元素');
  assert.deepEqual(env.revokedUrls, env.objectUrls, '釋放 blob URL');
  const rec = JSON.parse(env.sandbox.localStorage.getItem(PROBE_KEY));
  assert.equal(rec.state, 'done');
  assert.equal(rec.ok, 1);
  assert.equal(rec.fps, 60);
  assert.equal(rec.drop, 0);
  assert.equal(rec.ms, 1800);
  const envRules = env.sandbox.vipleCompatRules;
  assert.equal(envRules.capFps(2160, 60), 60);
  env.find('.poster')[0].click();
  const ws = openStreamSocket(env);
  const start = ws.sent.map((s) => JSON.parse(s)).find((m) => m.t === 'start');
  assert.equal(start.w, 3840);
  assert.equal(start.h, 2160);
  assert.equal(start.fps, 60, '量測可以才給 4K60');
  const logs = sentLogs(ws);
  assert.ok(logs.includes('compat probe4k ok=1 fps=60 drop=0 ms=1800'), logs.filter((e) => e.includes('probe4k')).join(' | '));
});

test('4K60 量測太慢或掉張太多都判不可以，不給 60 張', () => {
  const slow = makeProbeEnv({ quality: { fps: 44, drop: 1 } });
  seedProbeSettings(slow);
  slow.load();
  slow.advance(1800);
  let rec = JSON.parse(slow.sandbox.localStorage.getItem(PROBE_KEY));
  assert.equal(rec.state, 'done');
  assert.equal(rec.ok, 0);
  assert.equal(rec.fps, 44);
  assert.equal(slow.sandbox.vipleCompatRules.capFps(2160, 60), 30);
  const logs = probeNotesFromNextStream(slow);
  assert.ok(logs.some((e) => /^compat probe4k ok=0 fps=44 /.test(e)), logs.filter((e) => e.includes('probe4k')).join(' | '));

  const drops = makeProbeEnv({ quality: { fps: 60, drop: 4 } });
  seedProbeSettings(drops);
  drops.load();
  drops.advance(1800);
  rec = JSON.parse(drops.sandbox.localStorage.getItem(PROBE_KEY));
  assert.equal(rec.ok, 0);
  assert.ok(rec.drop > 3, `drop ${rec.drop}`);
  assert.equal(drops.sandbox.vipleCompatRules.capFps(2160, 60), 30);
});

test('4K60 短片抓不到不記結果；量到一半死掉 30 天內不再試', () => {
  const timeout = makeProbeEnv({ pending: true });
  seedProbeSettings(timeout);
  timeout.load();
  assert.equal(JSON.parse(timeout.sandbox.localStorage.getItem(PROBE_KEY)).state, 'loading');
  timeout.advance(5999);
  assert.equal(JSON.parse(timeout.sandbox.localStorage.getItem(PROBE_KEY)).state, 'loading');
  timeout.advance(1);
  assert.equal(timeout.sandbox.localStorage.getItem(PROBE_KEY), null);
  let rec;
  let logs = probeNotesFromNextStream(timeout);
  assert.ok(logs.includes('compat probe4k skip=download'), logs.filter((e) => e.includes('probe4k')).join(' | '));

  const bad = makeProbeEnv({ xhrStatus: 404 });
  seedProbeSettings(bad);
  bad.load();
  assert.equal(bad.sandbox.localStorage.getItem(PROBE_KEY), null);
  assert.equal(bad.sandbox.vipleCompatRules.capFps(2160, 60), 30);
  logs = probeNotesFromNextStream(bad);
  assert.ok(logs.includes('compat probe4k skip=download'));

  const residual = makeProbeEnv();
  seedProbeSettings(residual);
  seedProbeRecord(residual, { state: 'measuring', at: Date.now() });
  residual.load();
  assert.equal(residual.probeLog.xhr, 0, '記號殘留＝上次死掉，不再下載');
  rec = JSON.parse(residual.sandbox.localStorage.getItem(PROBE_KEY));
  assert.equal(rec.state, 'done');
  assert.equal(rec.ok, 0);
  assert.equal(residual.sandbox.document.body.children.length, 0);
  assert.equal(residual.sandbox.vipleCompatRules.capFps(2160, 60), 30);
  logs = probeNotesFromNextStream(residual);
  assert.ok(logs.includes('compat probe4k skip=residual'), logs.filter((e) => e.includes('probe4k')).join(' | '));
});

test('4K60 結果 30 天內沿用不重抓，過期才重新量', () => {
  const day = 86400000;
  const freshOk = makeProbeEnv();
  seedProbeSettings(freshOk);
  seedProbeRecord(freshOk, { state: 'done', ok: 1, fps: 60, drop: 0, ms: 1800, at: Date.now() - 1000 });
  freshOk.load();
  assert.equal(freshOk.probeLog.xhr, 0);
  assert.equal(freshOk.sandbox.vipleCompatRules.capFps(2160, 60), 60);
  const logs = probeNotesFromNextStream(freshOk);
  assert.ok(logs.includes('compat probe4k skip=recent'));
  const ws = freshOk.sockets[0];
  const start = ws.sent.map((s) => JSON.parse(s)).find((m) => m.t === 'start');
  assert.equal(start.h, 2160);
  assert.equal(start.fps, 60);

  const freshNo = makeProbeEnv();
  seedProbeSettings(freshNo);
  seedProbeRecord(freshNo, { state: 'done', ok: 0, fps: 44, drop: 20, ms: 1800, at: Date.now() - day });
  freshNo.load();
  assert.equal(freshNo.probeLog.xhr, 0);
  assert.equal(freshNo.sandbox.vipleCompatRules.capFps(2160, 60), 30);
  freshNo.find('.poster')[0].click();
  const wsNo = openStreamSocket(freshNo);
  const startNo = wsNo.sent.map((s) => JSON.parse(s)).find((m) => m.t === 'start');
  assert.equal(startNo.h, 2160);
  assert.equal(startNo.fps, 30);

  const expired = makeProbeEnv();
  seedProbeSettings(expired);
  seedProbeRecord(expired, { state: 'done', ok: 1, fps: 60, drop: 0, ms: 1800, at: Date.now() - 31 * day });
  expired.load();
  assert.equal(expired.probeLog.xhr, 1, '過期要重新量');
  expired.advance(1800);
  const rec = JSON.parse(expired.sandbox.localStorage.getItem(PROBE_KEY));
  assert.equal(rec.state, 'done');
  assert.equal(rec.ok, 1);
  assert.ok(rec.at > Date.now() - 10000);
});

test('沒選 4K、沒選 60 或 MSE 不收 640034 就完全不量不下載；改設定才觸發', () => {
  const not4k = makeProbeEnv();
  not4k.load();
  assert.equal(not4k.probeLog.xhr, 0);
  assert.equal(not4k.sandbox.document.body.children.length, 0);
  let logs = probeNotesFromNextStream(not4k);
  assert.ok(logs.includes('compat probe4k skip=not4k'));

  const not60 = makeProbeEnv();
  not60.sandbox.localStorage.setItem('viple.compat', JSON.stringify({ h: 2160, fps: 30 }));
  not60.load();
  assert.equal(not60.probeLog.xhr, 0);
  assert.equal(not60.sandbox.document.body.children.length, 0);
  not60.find('.poster')[0].click();
  const wsNot60 = openStreamSocket(not60);
  const startNot60 = wsNot60.sent.map((s) => JSON.parse(s)).find((m) => m.t === 'start');
  assert.equal(startNot60.h, 2160);
  assert.equal(startNot60.fps, 30);
  assert.ok(sentLogs(wsNot60).includes('compat probe4k skip=not60'));

  const noCodec = makeCompatEnv({ mse: true, touch: true });
  noCodec.sandbox.localStorage.setItem('viple.compat', JSON.stringify({ h: 2160, fps: 60 }));
  noCodec.load();
  assert.ok(!noCodec.xhrs.some((x) => x.url === 'probe4k.mp4'), 'MSE 不收就別抓短片');
  assert.equal(noCodec.document.body.children.length, 0);
  assert.equal(noCodec.sandbox.vipleCompatRules.capFps(2160, 60), 30);

  const click = makeProbeEnv();
  click.load();
  assert.equal(click.probeLog.xhr, 0);
  const buttons = click.find('.seg button');
  buttons.find((b) => b.textContent === '4K').click();
  assert.equal(click.probeLog.xhr, 1, '選了 4K 且 60 張才開始量');
  assert.equal(click.sandbox.document.body.children.length, 1);
  buttons.find((b) => b.textContent === '30').click();
  assert.equal(click.sandbox.document.body.children.length, 0, '改回 30 張要取消量測');
  assert.equal(click.sandbox.localStorage.getItem(PROBE_KEY), null, '取消不要留下正在量的記號');
  assert.equal(click.probeLog.xhr, 1, '沒選 60 就不再下載');
});

test('量測中按下程式：立刻用 30 張開始、取消量測並先清掉解碼器與記號', () => {
  const env = makeProbeEnv();
  seedProbeSettings(env);
  env.load();
  env.advance(600);
  assert.equal(env.sandbox.document.body.children.length, 1);
  env.find('.poster')[0].click();
  assert.equal(env.sandbox.document.body.children.length, 0, '開始串流前要移除量測影片');
  assert.deepEqual(env.revokedUrls, env.objectUrls, '釋放量測用的 blob URL');
  assert.equal(env.sandbox.localStorage.getItem(PROBE_KEY), null, '取消不是當掉，清掉記號');
  const ws = openStreamSocket(env);
  const start = ws.sent.map((s) => JSON.parse(s)).find((m) => m.t === 'start');
  assert.equal(start.h, 2160);
  assert.equal(start.fps, 30, '沒量完不可以等，先用 30 張');
  assert.ok(sentLogs(ws).includes('compat probe4k skip=cancel'));
  env.advance(3000);
  assert.equal(env.sandbox.localStorage.getItem(PROBE_KEY), null, '取消後計時器不可以再寫結果');
  assert.ok(!sentLogs(ws).some((e) => /^compat probe4k ok=/.test(e)), '取消後不可以回報結果');

  const pending = makeProbeEnv({ pending: true });
  seedProbeSettings(pending);
  pending.load();
  const xhr = pending.xhrs.find((x) => x.url === 'probe4k.mp4');
  assert.ok(xhr);
  pending.find('.poster')[0].click();
  assert.equal(xhr.aborted, true, '下載中的 XHR 要中止');
  assert.equal(pending.sandbox.localStorage.getItem(PROBE_KEY), null);
  const ws2 = openStreamSocket(pending);
  const start2 = ws2.sent.map((s) => JSON.parse(s)).find((m) => m.t === 'start');
  assert.equal(start2.fps, 30);
});

test('localStorage 不能用就不量、當不可以', () => {
  const env = makeProbeEnv();
  seedProbeSettings(env);
  const store = env.sandbox.localStorage;
  const origGet = store.getItem.bind(store);
  store.getItem = function (k) {
    if (k === 'viple.compat') return origGet(k);
    throw new Error('denied');
  };
  store.setItem = function () { throw new Error('denied'); };
  env.load();
  assert.equal(env.probeLog.xhr, 0, '讀不到就不下載');
  assert.equal(env.sandbox.document.body.children.length, 0);
  assert.equal(env.sandbox.vipleCompatRules.capFps(2160, 60), 30);
  const logs = probeNotesFromNextStream(env);
  assert.ok(logs.includes('compat probe4k skip=storage'));

  const writeFail = makeProbeEnv();
  seedProbeSettings(writeFail);
  const store2 = writeFail.sandbox.localStorage;
  store2.setItem = function () { throw new Error('denied'); };
  writeFail.load();
  assert.equal(writeFail.probeLog.xhr, 0, '寫不了記號就不量');
  assert.equal(writeFail.sandbox.vipleCompatRules.capFps(2160, 60), 30);
});

test('實際 4K60 串流跟不上降到 2160p30：沿用 fit 記錄並把量測結果改成不可以', () => {
  const env = makeProbeEnv();
  seedProbeSettings(env);
  seedProbeRecord(env, { state: 'done', ok: 1, fps: 60, drop: 0, ms: 1800, at: Date.now() - 1000 });
  env.load();
  env.find('.poster')[0].click();
  const ws = env.sockets[0];
  ws.readyState = 1;
  ws.onopen();
  ws.onmessage({ data: JSON.stringify({ t: 'video', w: 3840, h: 2160, fps: 60, codec: 'avc1.4d402a' }) });
  ws.onmessage({ data: makeVideoPacket(0, 0, true) });
  const video = env.find('video')[0];
  const compat = env.sandbox.vipleCompat;
  let quality = { totalVideoFrames: 200, droppedVideoFrames: 0 };
  video.getVideoPlaybackQuality = () => quality;
  video.videoWidth = 3840;
  video.videoHeight = 2160;
  video.readyState = 4;
  compat.decoder = undefined;
  compat.rtc.attached = false;
  compat.player.started = true;
  const starts = () => ws.sent.map((s) => { try { return JSON.parse(s); } catch (e) { return {}; } }).filter((m) => m.t === 'start');
  assert.equal(starts()[0].h, 2160);
  assert.equal(starts()[0].fps, 60);
  const tick = () => { ws.onmessage({ data: '{"t":"x"}' }); env.advance(250); };
  const play = (ms) => {
    for (let k = 0; k < ms / 250; k++) {
      quality = { totalVideoFrames: quality.totalVideoFrames + 15, droppedVideoFrames: quality.droppedVideoFrames + 6 };
      tick();
    }
  };
  play(7000);
  play(5000);
  assert.equal(starts().length, 2, '要降一階');
  assert.equal(starts()[1].h, 2160);
  assert.equal(starts()[1].fps, 30);
  const rec = JSON.parse(env.sandbox.localStorage.getItem(PROBE_KEY));
  assert.equal(rec.state, 'done');
  assert.equal(rec.ok, 0, '量測結果改成不可以');
  assert.equal(env.sandbox.vipleCompatRules.capFps(2160, 60), 30, '之後 30 天內不給 4K60');
  const fit = JSON.parse(env.sandbox.localStorage.getItem('viple.compat.fit.ws'));
  assert.equal(fit.h, 2160);
  assert.equal(fit.fps, 30, '沿用現有 fit 記錄');
});

const OFFER_DATA = 'v=0\r\na=group:BUNDLE 0\r\nm=application 9 UDP/DTLS/SCTP webrtc-datachannel\r\na=mid:0\r\n';
test('audioOnly 協商與退回的規則', () => {
  assert.equal(rules.audioOnlyUsable(true, true), true);
  assert.equal(rules.audioOnlyUsable(false, true), false, '沒有 MSE 不能只留 DataChannel：畫面會不見');
  assert.equal(rules.audioOnlyUsable(true, false), false, '沒有資料通道不能協商 audioOnly');
  assert.equal(rules.rtcChannelCanUse({ createDataChannel() {} }), true);
  assert.equal(rules.rtcChannelCanUse({ ondatachannel: null }), true);
  assert.equal(rules.rtcChannelCanUse({}), false);
  assert.equal(rules.rtcChannelCanUse(null), false);
  assert.equal(rules.audioDcStalled(true, 499), false);
  assert.equal(rules.audioDcStalled(true, 500), true);
  assert.equal(rules.audioDcStalled(false, 5000), false);
  assert.equal(rules.audioDcStalled(true, undefined), false);
  // 主機沒出聲時兩邊都不會有封包：只問一次，不可以當成通道壞了
  assert.equal(rules.audioDcVerdict(true, 499, true, 0), '');
  assert.equal(rules.audioDcVerdict(true, 500, true, 0), 'ask');
  assert.equal(rules.audioDcVerdict(true, 60000, false, 0), '');
  assert.equal(rules.audioDcVerdict(true, 60000, false, 29), '');
  assert.equal(rules.audioDcVerdict(true, 900, false, 30), 'dead');
  assert.equal(rules.audioDcVerdict(false, 900, false, 30), '');
  assert.equal(rules.offerDataOnly(OFFER_DATA), true);
  assert.equal(rules.offerDataOnly(OFFER_H264), false);
  assert.equal(rules.offerDataOnly(''), false);
  assert.equal(rules.audioPacketValid(makeAudioPacket(7, 70)), true);
  const packed = new ArrayBuffer(8 + 4 + 24 + 24);
  const v = new DataView(packed);
  v.setUint8(0, 4);
  v.setUint8(1, 0x10 | 1);
  v.setUint16(2, 9, true);
  v.setUint16(8, 24, true);
  v.setUint8(10, 3);
  assert.equal(rules.audioPacketValid(packed), true, '帶著冗餘前包的封包');
  const bad = new Uint8Array(makeAudioPacket(1, 10));
  bad[1] = 0x10;
  new DataView(bad.buffer).setUint16(8, 2000, true);
  assert.equal(rules.audioPacketValid(bad.buffer), false, '元資料超過長度');
  const opus = new Uint8Array(makeAudioPacket(1, 10));
  opus[0] = 2;
  assert.equal(rules.audioPacketValid(opus.buffer), false);
});

function makeAudioOnlyEnv(extra = {}) {
  return makeCompatEnv({
    mse: true, rtc: true, rtcData: true, videoStreamProp: 'srcObject', touch: true,
    rtcRemote: () => Promise.resolve(),
    rtcAnswer: () => Promise.resolve({ type: 'answer', sdp: 'v=0\r\nm=video 9 UDP/TLS/RTP/SAVPF 120\r\na=inactive\r\na=rtpmap:120 VP8/90000\r\nm=application 9 UDP/DTLS/SCTP webrtc-datachannel\r\n' }),
    rtcLocal: (pc) => {
      pc.localDescription = { type: 'answer', sdp: 'v=0\r\nm=video 9 UDP/TLS/RTP/SAVPF 120\r\na=inactive\r\na=rtpmap:120 VP8/90000\r\nm=application 9 UDP/DTLS/SCTP webrtc-datachannel\r\n' };
      return Promise.resolve();
    },
    ...extra,
  });
}
function fakeAudioChannel() {
  const ch = {
    label: 'audio', readyState: 'open', binaryType: '', onopen: null, onmessage: null, onclose: null, onerror: null,
    close() { ch.readyState = 'closed'; },
  };
  return ch;
}
const sentJson = (ws) => ws.sent.filter((s) => typeof s === 'string').map((s) => { try { return JSON.parse(s); } catch (e) { return {}; } });
const openAudioOnly = async (env) => {
  const fake = installFakeAudio(env);
  env.load();
  env.find('.poster')[0].click();
  const ws = openStreamSocket(env);
  const compat = env.sandbox.vipleCompat;
  compat.player.cb.first(); // MSE 第一張畫面到了：清掉找不到畫面的計時器並開始等 offer
  assert.equal(compat.rtc.ready, true);
  ws.onmessage({ data: JSON.stringify({ t: 'offer', sdp: OFFER_H264 }) });
  await flush();
  // 影像談不成：不套用那份答覆，請閘道重提只有 DataChannel 的 offer
  const asked = sentJson(ws).filter((m) => m.t === 'answer');
  assert.equal(asked.length, 1);
  assert.equal(asked[0].sdp, '');
  assert.equal(asked[0].audioOnly, true);
  assert.equal(compat.rtc.pc, null);
  assert.equal(compat.rtc.refused, false);
  ws.onmessage({ data: JSON.stringify({ t: 'offer', sdp: OFFER_DATA }) });
  await flush();
  const pc = env.rtcPeers[env.rtcPeers.length - 1];
  assert.ok(pc);
  assert.equal(compat.rtc.pc, pc);
  return { fake, ws, compat, pc };
};

await testAsync('沒有 H.264 的 answer 帶 audioOnly 留著 DataChannel，收到聲音才停 WebSocket 聲音', async () => {
  const env = makeAudioOnlyEnv();
  const { fake, ws, compat, pc } = await openAudioOnly(env);
  assert.equal(compat.rtc.audioOnly, true);
  assert.equal(compat.via, 'ws', '影像留在 WebSocket＋MSE');
  assert.equal(env.sandbox.document.body.classList.contains('streaming'), true);
  const answers = sentJson(ws).filter((m) => m.t === 'answer');
  assert.equal(answers.length, 2);
  assert.equal(answers[1].audioOnly, true);
  assert.ok(answers[1].sdp);
  const ch = fakeAudioChannel();
  pc.ondatachannel({ channel: ch });
  assert.equal(compat.rtc.audioCh, ch);
  assert.ok(ch.onmessage && ch.onclose && ch.onopen);
  assert.ok(!sentJson(ws).some((m) => m.t === 'audio' && m.f === 'dc'), '通道開了但還沒收到聲音，不可以先停 WebSocket 聲音');
  ch.onmessage({ data: makeAudioPacket(1, 10) });
  assert.ok(sentJson(ws).some((m) => m.t === 'audio' && m.f === 'dc'), '真的收到聲音後才叫閘道停 WebSocket 聲音');
  assert.ok(sentLogs(ws).includes('compat audio via=rtc why=dc-audio'));
  assert.equal(compat.rtc.audioVia, 'rtc');
  // 兩邊同時送：重複的同序號包照樣交給 worklet，由它去重；這裡用完不會重播
  ws.onmessage({ data: makeAudioPacket(1, 10) });
  ch.onmessage({ data: makeAudioPacket(1, 10) });
  for (let n = 2; n <= 301; n++) {
    env.advance(100);
    ch.onmessage({ data: makeAudioPacket(n, n * 10) });
  }
  const shown = sentLogs(ws).filter((e) => e.startsWith('compat shown='));
  assert.ok(shown.length >= 1);
  const line = shown[shown.length - 1];
  assert.match(line, / avia=rtc alost=0 audio=/);
  assert.ok(line.length <= 400, `line ${line.length}: ${line}`);
  // 500 毫秒沒收到：可能只是主機沒出聲，先請閘道兩邊都送，連線留著
  const asks = (f) => sentJson(ws).filter((m) => m.t === 'audio' && m.f === f).length;
  env.advance(800);
  assert.equal(asks('both'), 1);
  env.advance(20000);
  assert.equal(asks('both'), 1, '主機一直安靜：只問一次，也不關通道');
  assert.equal(asks('ws'), 0);
  assert.equal(compat.rtc.pc, pc);
  // 聲音回來：再證實一次，只走 DataChannel
  const dcBefore = asks('dc');
  ch.onmessage({ data: makeAudioPacket(302, 3020) });
  assert.equal(asks('dc'), dcBefore + 1);
  // 只有 WebSocket 有聲音、DataChannel 沒有：通道真的壞了
  env.advance(800);
  assert.equal(asks('both'), 2);
  for (let n = 303; n <= 340; n++) ws.onmessage({ data: makeAudioPacket(n, n * 10) });
  env.advance(600);
  assert.ok(sentJson(ws).some((m) => m.t === 'audio' && m.f === 'ws'), '要求閘道改回 WebSocket 聲音');
  assert.ok(sentLogs(ws).includes('compat audio via=ws why=dc-timeout'));
  assert.equal(compat.rtc.pc, null);
  assert.equal(compat.via, 'ws');
  assert.ok(env.sandbox.document.body.classList.contains('streaming'));
  assert.equal(compat.rtc.audioVia, 'ws');
  assert.ok(fake.sources.length > 0);
});

await testAsync('DataChannel 關掉就退回 WebSocket；舊閘道拒絕 audioOnly 也留在 WebSocket', async () => {
  const env = makeAudioOnlyEnv();
  const { ws, compat, pc } = await openAudioOnly(env);
  const ch = fakeAudioChannel();
  pc.ondatachannel({ channel: ch });
  ch.onmessage({ data: makeAudioPacket(1, 10) });
  assert.ok(sentLogs(ws).includes('compat audio via=rtc why=dc-audio'));
  ch.readyState = 'closed';
  ch.onclose();
  assert.ok(sentJson(ws).some((m) => m.t === 'audio' && m.f === 'ws'));
  assert.ok(sentLogs(ws).includes('compat audio via=ws why=dc-closed'));
  assert.equal(compat.rtc.pc, null);
  assert.ok(env.sandbox.document.body.classList.contains('streaming'));

  const old = makeAudioOnlyEnv();
  const opened = await openAudioOnly(old);
  assert.equal(opened.compat.rtc.audioOnly, true);
  opened.ws.onmessage({ data: JSON.stringify({ t: 'rtcoff' }) });
  assert.ok(sentLogs(opened.ws).includes('compat audio via=ws why=audio-only-rejected'));
  assert.equal(opened.compat.rtc.pc, null);
  assert.equal(opened.compat.via, 'ws');
  assert.ok(old.sandbox.document.body.classList.contains('streaming'));
  // 閘道退避之後再提一次：照樣接上
  opened.ws.onmessage({ data: JSON.stringify({ t: 'offer', sdp: OFFER_DATA }) });
  await flush();
  assert.equal(opened.compat.rtc.audioOnly, true);
  assert.ok(opened.compat.rtc.pc);
});

await testAsync('answer 有 H.264 時照舊走原本直連，不帶 audioOnly', async () => {
  const env = makeCompatEnv({
    mse: true, rtc: true, rtcData: true, videoStreamProp: 'srcObject', touch: true,
    rtcRemote: () => Promise.resolve(),
    rtcAnswer: () => Promise.resolve({ type: 'answer', sdp: OFFER_H264 }),
    rtcLocal: (pc) => { pc.localDescription = { type: 'answer', sdp: OFFER_H264 }; return Promise.resolve(); },
  });
  env.load();
  env.find('.poster')[0].click();
  const ws = openStreamSocket(env);
  env.sandbox.vipleCompat.player.cb.first();
  ws.onmessage({ data: JSON.stringify({ t: 'offer', sdp: OFFER_H264 }) });
  await flush();
  const answer = sentJson(ws).find((m) => m.t === 'answer');
  assert.ok(answer && answer.sdp === OFFER_H264);
  assert.equal(answer.audioOnly, undefined);
  assert.equal(env.sandbox.vipleCompat.rtc.audioOnly, false);
});

function wsPacketBytes(frame, total, key) {
  const u = new Uint8Array(total);
  u[0] = 1;
  u[1] = key ? 1 : 0;
  new DataView(u.buffer).setUint32(4, frame >>> 0, true);
  for (let i = 16; i < total; i++) u[i] = (i * 31 + frame) & 255;
  return u;
}
function makeDcPieces(buf, seqStart = 0) {
  const src = buf instanceof Uint8Array ? buf : new Uint8Array(buf);
  const total = src.length;
  const frame = new DataView(src.buffer, src.byteOffset, src.byteLength).getUint32(4, true);
  const count = Math.ceil((total - 16) / 1134);
  const out = [];
  for (let i = 0; i < count; i++) {
    const payload = src.subarray(i * 1134, Math.min(total, (i + 1) * 1134));
    const piece = new ArrayBuffer(16 + payload.length);
    const v = new DataView(piece);
    const u = new Uint8Array(piece);
    u[0] = 86;
    u[1] = src[1] & 1;
    v.setUint16(2, (seqStart + i) & 0xffff, true);
    v.setUint16(4, i, true);
    v.setUint16(6, count, true);
    v.setUint32(8, frame, true);
    v.setUint32(12, total, true);
    u.set(payload, 16);
    out.push(piece);
  }
  return out;
}

test('影像 DataChannel 拆包規則：設定、重送間隔、幀號繞回與交付判定', () => {
  assert.equal(rules.videoDcSetting(null), false);
  assert.equal(rules.videoDcSetting({}), false);
  assert.equal(rules.videoDcSetting({ videoDc: true }), true);
  assert.equal(rules.videoDcSetting({ videoDc: 1 }), false, '只有明確的 true 才算');
  assert.equal(rules.videoDcUsable(true, false, true, true), true);
  assert.equal(rules.videoDcUsable(false, false, true, true), false, '預設不開');
  assert.equal(rules.videoDcUsable(true, true, true, true), false, '退回過就不-i再試');
  assert.equal(rules.videoDcUsable(true, false, false, true), false);
  assert.equal(rules.videoResendInterval(0), 100);
  assert.equal(rules.videoResendInterval(20), 50);
  assert.equal(rules.videoResendInterval(80), 160);
  assert.equal(rules.videoResendInterval(99999), 1000);
  assert.equal(rules.frameDiff32(0, 4294967295), 1);
  assert.equal(rules.frameDiff32(4294967295, 0), -1);
  assert.equal(rules.videoDcDeliverable(null, 7, false), 'deliver');
  assert.equal(rules.videoDcDeliverable(7, 7, false), 'drop');
  assert.equal(rules.videoDcDeliverable(7, 9, false), 'hold', '還跳著號先留著');
  assert.equal(rules.videoDcDeliverable(7, 8, false), 'deliver');
  assert.equal(rules.videoDcDeliverable(7, 9, true), 'deliver', '證實後照組包順序送');
});

test('影像 DataChannel 組包：亂序、重片、缺片重送兩次、流水號繞回', () => {
  const src = wsPacketBytes(10, 16 + 3000, true);
  const pieces = makeDcPieces(src.buffer, 65534);
  assert.equal(pieces.length, 3);
  assert.deepEqual([...new Uint8Array(pieces[0]).subarray(2, 4)], [254, 255]); // 65534
  const parsed = rules.parseVideoDcPacket(pieces[2]);
  assert.equal(parsed.seq, 0, '流水號繞回');
  assert.equal(parsed.frame, 10);
  assert.equal(parsed.key, true);
  assert.equal(parsed.count, 3);
  const r = new rules.VideoDcReassembler();
  assert.equal(r.push(pieces[2], 1000).released.length, 0, '後面先到不放');
  assert.equal(r.push(pieces[0], 1010).released.length, 0);
  assert.equal(r.push(pieces[0], 1020).released.length, 0, '重片不重複計數');
  assert.deepEqual(plain(r.tick(1025, 10000, 50).resend), [], '亂序等待內先不重送');
  const first = r.tick(1040, 10000, 50);
  assert.deepEqual(plain(first.resend), [[10, 1]], '缺片合併成一次要求');
  assert.deepEqual(plain(r.tick(1100, 10000, 50).resend), [], '間隔看 rtt，沒到時間不重送');
  assert.deepEqual(plain(r.tick(1200, 10000, 50).resend), [[10, 1]], '第二送');
  assert.deepEqual(plain(r.tick(1400, 10000, 50).resend), [], '同一片最多要兩次');
  const done = r.push(pieces[1], 1500);
  assert.equal(done.released.length, 1);
  assert.equal(done.released[0].late, true, '要過重送才組齊');
  assert.deepEqual([...done.released[0].packet], [...src]);
});

test('影像 DataChannel 組包：壞封包不建幀、過期丟幀、缺號佔位、緩衝上限', () => {
  const src = wsPacketBytes(20, 16 + 2500, false);
  const pieces = makeDcPieces(src.buffer, 7);
  const r = new rules.VideoDcReassembler();
  const badMagic = new Uint8Array(pieces[0].slice(0));
  badMagic[0] = 1;
  assert.equal(r.push(badMagic.buffer, 0).bad, true);
  assert.equal(r.push(null, 0).bad, true);
  assert.equal(r.push(new Uint8Array(10).buffer, 0).bad, true);
  assert.equal(r.order.length, 0, '壞封包不建幀也不放大');
  r.push(pieces[0], 1000);
  const t = r.tick(1400, 400, 50); // keep 緩衝到期
  assert.deepEqual(plain(t.dropped), [20]);
  assert.deepEqual(plain(t.resend), [], '過期就不重送');

  // 中間整幀都沒到（缺號佔位）：前一幀過期後要等佔位過期才放後面
  const r2 = new rules.VideoDcReassembler();
  const f32 = makeDcPieces(wsPacketBytes(32, 100, false).buffer, 10);
  r2.push(makeDcPieces(wsPacketBytes(30, 16 + 2000, false).buffer, 0)[0], 1000);
  assert.equal(r2.push(f32[0], 1010).released.length, 0);
  const t2 = r2.tick(1400, 400, 50);
  assert.deepEqual(plain(t2.dropped), [30]);
  assert.equal(t2.released.length, 0, '31 還沒過期前不跳');
  const t3 = r2.tick(1420, 400, 50);
  assert.deepEqual(plain(t3.dropped), [31]);
  assert.deepEqual(plain(t3.released.map((x) => x.frame)), [32]);

  const r3 = new rules.VideoDcReassembler();
  r3.maxBytes = 2000;
  r3.push(makeDcPieces(wsPacketBytes(40, 16 + 2000, false).buffer, 0)[0], 0);
  const ev = r3.push(makeDcPieces(wsPacketBytes(41, 16 + 2000, false).buffer, 0)[0], 10);
  assert.deepEqual(plain(ev.dropped), [40], '緩衝超過上限丟最舊的');
  assert.ok(r3.bytes <= 2000);
});

test('影像 DataChannel 切換判定：連續 1 秒、靜止不誤判、退回證據、幀號繞回', () => {
  let tr = new rules.VideoDcTracker();
  tr.begin(0);
  tr.open(0);
  assert.equal(tr.complete(100, true, 0), '');
  assert.equal(tr.complete(101, false, 500), '');
  assert.equal(tr.complete(102, false, 1100), 'confirm', '從關鍵幀起連續收齊 1 秒');
  tr.prove();
  assert.equal(tr.check(99000), '', '沒有新幀的證據就不判死');
  tr.host(999);
  assert.equal(tr.check(2110), 'dead', '證實後主機有新幀、通道卻停滿 1 秒也要退回');

  tr = new rules.VideoDcTracker();
  tr.begin(0);
  tr.open(0);
  tr.complete(200, true, 0);
  tr.complete(201, false, 100);
  tr.drop(202);
  assert.equal(tr.complete(203, false, 1200), '', '掉幀就斷連續，要等下一個關鍵幀重新算');

  tr = new rules.VideoDcTracker();
  tr.begin(0);
  tr.open(0);
  tr.complete(4294967295, true, 0);
  assert.equal(tr.complete(0, false, 1100), 'confirm', '幀號繞回也接得起來');

  tr = new rules.VideoDcTracker();
  tr.begin(0);
  tr.open(0);
  tr.ws(5);
  assert.equal(tr.check(999), '');
  assert.equal(tr.check(1000), 'dead', 'WebSocket 有新幀、DataChannel 滿 1 秒沒有完整幀');

  tr = new rules.VideoDcTracker();
  tr.begin(0);
  tr.open(0);
  assert.equal(tr.check(60000), '', '主機靜止、兩邊都沒有新幀，不判死');

  tr = new rules.VideoDcTracker();
  tr.begin(0);
  tr.open(0);
  tr.host(9);
  assert.equal(tr.check(1000), 'dead', '閘道 stats 說主機有新幀也算證據');

  tr = new rules.VideoDcTracker();
  tr.begin(0);
  tr.ws(1);
  assert.equal(tr.check(4999), '', '通道還沒開先給定位時間');
  assert.equal(tr.check(5000), 'dead');

  tr = new rules.VideoDcTracker();
  tr.begin(0);
  tr.open(0);
  tr.ws(5);
  tr.complete(50, true, 500);
  assert.equal(tr.check(1400), '', '沒越過收齊幀號的舊封包不算證據');
  tr.ws(51);
  assert.equal(tr.check(1500), 'dead');

  tr = new rules.VideoDcTracker();
  tr.begin(0);
  tr.open(0);
  assert.equal(tr.close(), 'dead');
  assert.equal(tr.close(), '');
});

test('影像補包：關鍵幀還在分散送時不去要後面的片，中間缺的才要', () => {
  const r = new rules.VideoDcReassembler();
  const pieces = makeDcPieces(makeVideoPacket(7, 1000, true, new Array(6000).fill(0x67)), 0);
  assert.ok(pieces.length >= 5);
  const plainOf = (v) => JSON.parse(JSON.stringify(v));
  r.push(pieces[0], 1000);
  r.push(pieces[2], 1040);
  assert.deepEqual(plainOf(r.tick(1050, 10000, 5).resend), [[7, 1]], '只要中間跳過的那一片');
  assert.deepEqual(plainOf(r.tick(1101, 10000, 5).resend).map((x) => x[1]), [1, 3, 4, 5].filter((x) => x < pieces.length), '很久沒再來：連尾巴一起要');
});

function fakeVideoChannel() {
  const ch = {
    label: 'video', readyState: 'open', binaryType: '', onopen: null, onmessage: null, onclose: null, onerror: null,
    close() { ch.readyState = 'closed'; },
  };
  return ch;
}
async function openVideoDcEnv(on) {
  const env = makeAudioOnlyEnv();
  const fake = installFakeAudio(env);
  if (on) env.sandbox.localStorage.setItem('viple.compat', JSON.stringify({ videoDc: true }));
  env.load();
  env.find('.poster')[0].click();
  const ws = openStreamSocket(env);
  const compat = env.sandbox.vipleCompat;
  compat.player.cb.first();
  ws.onmessage({ data: JSON.stringify({ t: 'offer', sdp: OFFER_H264 }) });
  await flush();
  ws.onmessage({ data: JSON.stringify({ t: 'offer', sdp: OFFER_DATA }) });
  await flush();
  const pc = env.rtcPeers[env.rtcPeers.length - 1];
  assert.ok(pc);
  return { env, fake, ws, compat, pc };
}
function sendWsVideoFrame(ws, frame, key) {
  ws.onmessage({ data: makeVideoPacket(frame, frame * 16667, key) });
}
function sendDcVideoFrame(vch, frame, key, seq) {
  const pieces = makeDcPieces(makeVideoPacket(frame, frame * 16667, key), seq);
  for (const p of pieces) vch.onmessage({ data: p });
  return seq + pieces.length;
}

await testAsync('設定關閉時 answer 不帶 videoDc，DataChannel 影像不進播放器', async () => {
  const { ws, compat, pc } = await openVideoDcEnv(false);
  const answers = sentJson(ws).filter((m) => m.t === 'answer');
  assert.equal(answers[1].audioOnly, true);
  assert.equal(answers[1].videoDc, undefined);
  assert.equal(compat.rtc.videoDc, false);
  const vch = fakeVideoChannel();
  pc.ondatachannel({ channel: vch });
  ws.onmessage({ data: JSON.stringify({ t: 'video', w: 1280, h: 720, fps: 30, codec: 'avc1.4d402a', via: 'ws' }) });
  sendWsVideoFrame(ws, 1, true);
  const recv = compat.player.recv;
  sendDcVideoFrame(vch, 2, false, 0);
  assert.equal(compat.player.recv, recv, '沒談成就不收 DataChannel 影像');
  assert.ok(!sentJson(ws).some((m) => m.t === 'video'));
});

await testAsync('連續收齊 1 秒才切到影像 DataChannel，切換不重播、退回不影響聲音', async () => {
  const { env, ws, compat, pc } = await openVideoDcEnv(true);
  const answers = sentJson(ws).filter((m) => m.t === 'answer');
  assert.equal(answers[1].videoDc, true);
  assert.equal(compat.rtc.videoDc, true);
  const vch = fakeVideoChannel();
  pc.ondatachannel({ channel: vch });
  assert.ok(vch.onmessage && vch.onclose);
  ws.onmessage({ data: JSON.stringify({ t: 'video', w: 1280, h: 720, fps: 30, codec: 'avc1.4d402a', via: 'ws' }) });
  let seq = 500;
  sendWsVideoFrame(ws, 1, true);
  seq = sendDcVideoFrame(vch, 1, true, seq);
  assert.ok(!sentJson(ws).some((m) => m.t === 'video' && m.f === 'dc'), '才剛收齊關鍵幀還不能切');
  // 第 2 幀的 DataChannel 片先漏掉：後面第 3 幀到了才知道缺號，頁面合併要一次重送，補到才組齊
  sendWsVideoFrame(ws, 2, false);
  sendWsVideoFrame(ws, 3, false);
  seq = sendDcVideoFrame(vch, 3, false, seq);
  env.advance(60); // 要在緩衝用完之前就去要
  const nacks = sentJson(ws).filter((m) => m.t === 'video' && m.f === 'nack');
  assert.equal(nacks.length, 1, '合併成一個訊息');
  assert.deepEqual(nacks[0].p, [[2, 0]]);
  seq = sendDcVideoFrame(vch, 2, false, seq);
  const recvF2 = compat.player.recv;
  for (let f = 4; f <= 14; f++) {
    env.advance(100);
    sendWsVideoFrame(ws, f, false);
    seq = sendDcVideoFrame(vch, f, false, seq);
  }
  assert.ok(sentJson(ws).some((m) => m.t === 'video' && m.f === 'dc'), '連續 1 秒後才說 dc');
  assert.equal(sentJson(ws).filter((m) => m.t === 'video' && m.f === 'dc').length, 1);
  assert.ok(sentLogs(ws).includes('compat video via=dc why=dc-confirmed'));
  assert.equal(compat.rtc.videoProven, true);
  assert.equal(compat.player.recv, recvF2 + 11, '切換期兩邊都送，照幀號只播一次');
  // 證實後只走 DataChannel；晚到的 WebSocket 同幀不重播
  seq = sendDcVideoFrame(vch, 15, false, seq);
  const recv15 = compat.player.recv;
  sendWsVideoFrame(ws, 15, false);
  sendWsVideoFrame(ws, 3, false);
  assert.equal(compat.player.recv, recv15, '不重播舊幀');
  // 聲音照舊：同一條連線的 audio 通道還能證實
  const ach = fakeAudioChannel();
  pc.ondatachannel({ channel: ach });
  ach.onmessage({ data: makeAudioPacket(1, 10) });
  assert.ok(sentJson(ws).some((m) => m.t === 'audio' && m.f === 'dc'));
  assert.equal(compat.rtc.pc, pc);
  // 30 秒行帶 vvia 三欄，整行不超過 400 字
  env.advance(30000);
  const shown = sentLogs(ws).filter((e) => e.startsWith('compat shown='));
  const line = shown[shown.length - 1];
  assert.match(line, / vvia=dc vlost=\d+ vresent=\d+ vlate=\d+/);
  assert.ok(line.length <= 400, `line ${line.length}: ${line}`);
});

await testAsync('WebSocket 有新幀而 DataChannel 沒有：退回 WebSocket，這一場不再試，聲音不受影響', async () => {
  const { env, ws, compat, pc } = await openVideoDcEnv(true);
  const vch = fakeVideoChannel();
  pc.ondatachannel({ channel: vch });
  ws.onmessage({ data: JSON.stringify({ t: 'video', w: 1280, h: 720, fps: 30, codec: 'avc1.4d402a', via: 'ws' }) });
  sendWsVideoFrame(ws, 1, true);
  for (let f = 2; f <= 14; f++) {
    env.advance(100);
    sendWsVideoFrame(ws, f, false);
  }
  assert.ok(sentJson(ws).some((m) => m.t === 'video' && m.f === 'ws'), '要求改回 WebSocket');
  assert.ok(sentLogs(ws).includes('compat video via=ws why=dc-timeout'));
  assert.equal(compat.rtc.pc, pc, '影像退回不關連線');
  assert.equal(compat.rtc.videoProven, false);
  const recv = compat.player.recv;
  sendDcVideoFrame(vch, 15, true, 900);
  assert.equal(compat.player.recv, recv, '退回後不再收 DataChannel 影像');
  assert.ok(!sentJson(ws).some((m) => m.t === 'video' && m.f === 'dc'), '這一場不再試');
  // 聲音還能走 audio 通道
  const ach = fakeAudioChannel();
  pc.ondatachannel({ channel: ach });
  ach.onmessage({ data: makeAudioPacket(1, 10) });
  assert.ok(sentJson(ws).some((m) => m.t === 'audio' && m.f === 'dc'));
  assert.equal(compat.rtc.pc, pc);
});

await testAsync('影像通道關掉就只退回影像：連線留著，聲音通道照常', async () => {
  const { ws, compat, pc } = await openVideoDcEnv(true);
  const vch = fakeVideoChannel();
  pc.ondatachannel({ channel: vch });
  vch.readyState = 'closed';
  vch.onclose();
  assert.ok(sentJson(ws).some((m) => m.t === 'video' && m.f === 'ws'));
  assert.ok(sentLogs(ws).includes('compat video via=ws why=dc-closed'));
  assert.equal(compat.rtc.pc, pc, '不因為影像通道關掉就收掉整條連線');
  const ach = fakeAudioChannel();
  pc.ondatachannel({ channel: ach });
  ach.onmessage({ data: makeAudioPacket(1, 10) });
  assert.ok(sentJson(ws).some((m) => m.t === 'audio' && m.f === 'dc'));
});

console.log(`compat logic: ${done} tests passed`);
