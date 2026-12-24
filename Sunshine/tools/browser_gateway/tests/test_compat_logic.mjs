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

test('落後 keep + 0.25 秒才跳', () => {
  assert.equal(rules.shouldJump(0.37, 0.12), false);
  assert.equal(rules.shouldJump(0.371, 0.12), true);
  assert.equal(rules.shouldJump(0.25, 0.4), false);
});

test('十秒內跳三次以上或掉張超過兩成就降一階（60→30→20）', () => {
  const jumps = [1000, 4000, 8000];
  assert.equal(rules.fpsLowerReason(60, [1000, 4000], 8000, 0, 0), '');
  assert.equal(rules.fpsLowerReason(60, jumps, 8000, 0, 0), 'jumps');
  assert.equal(rules.fpsLowerReason(60, jumps.slice(), 18001, 0, 0), ''); // 最早那次已經超過十秒
  assert.equal(rules.fpsLowerReason(30, jumps, 8000, 0, 0), 'jumps', '30 張還可以再降到 20');
  assert.equal(rules.fpsLowerReason(20, jumps, 8000, 0, 0), '', '已經 20 張就不再降');
  assert.equal(rules.fpsLowerReason(60, [], 8000, 200, 40), '');
  assert.equal(rules.fpsLowerReason(60, [], 8000, 200, 41), 'drops');
  assert.equal(rules.fpsLowerReason(60, [], 8000, 10, 8), '', '開場只有幾張時不看比例');
  assert.equal(rules.fpsLowerReason(60, [], 8000, 0, 5), '');
  assert.equal(rules.nextFps(60), 30);
  assert.equal(rules.nextFps(30), 20);
  assert.equal(rules.nextFps(20), 0);
  assert.equal(rules.nextFps(24), 20);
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

test('畫面卡住：先要關鍵幀、至少隔兩秒、連續三次才降一階，到底不再要', () => {
  assert.equal(rules.showStalled(0, 5000), false, '沒有新包不算');
  assert.equal(rules.showStalled(1, 699), false);
  assert.equal(rules.showStalled(1, 700), true);
  assert.equal(rules.stallAction(false, 0, 10000, 0, false), '');
  assert.equal(rules.stallAction(true, 0, 1000, 0, false), '');
  assert.equal(rules.stallAction(true, 0, 2000, 0, false), 'key');
  assert.equal(rules.stallAction(true, 2, 6000, 4000, false), 'key');
  assert.equal(rules.stallAction(true, 3, 6000, 4000, false), 'slow');
  assert.equal(rules.stallAction(true, 3, 6000, 4000, true), '', '降到底不要再要關鍵幀');
});

test('跳播放位置只挑附近有關鍵幀的位置，沒有就等', () => {
  assert.equal(rules.jumpTarget([], 10, 1.5), null);
  assert.equal(rules.jumpTarget([1], 10, 1.5), null, '十秒前的關鍵幀不近');
  assert.equal(rules.jumpTarget([9], 10, 1.5), 10, '關鍵幀在目標前面一點：跳到目標');
  assert.equal(rules.jumpTarget([10.2], 10, 1.5), 10.2, '關鍵幀在目標後面：跳到關鍵幀');
  assert.equal(rules.jumpTarget([1, 9.5, 20], 10, 1.5), 10);
  assert.equal(rules.jumpTarget([8.4, 9.1], 10, 1.5), 10, '挑最近的');
});

test('keep 穩定 15 秒沒見底才慢慢降，最低 LAG_MIN', () => {
  assert.equal(rules.keepStable(0.3, 14999), 0.3);
  assert.equal(rules.keepStable(0.3, 15000), 0.25);
  assert.equal(rules.keepStable(0.17, 15000), 0.12);
  assert.equal(rules.keepStable(0.12, 30000), 0.12);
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
    for (const key of ['tapStart', 'compatNoDecoder']) {
      assert.ok(typeof text[key] === 'string' && text[key].length > 0, `${id} 缺 ${key}`);
    }
    assert.equal(rules.tapStartText(text, en), text.tapStart, `${id} 的點一下開始要讀得到`);
  }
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

console.log(`compat logic: ${done} tests passed`);
