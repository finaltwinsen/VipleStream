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

test('十秒內跳三次以上或掉張超過兩成就降到 30', () => {
  const jumps = [1000, 4000, 8000];
  assert.equal(rules.fpsLowerReason(60, [1000, 4000], 8000, 0, 0), '');
  assert.equal(rules.fpsLowerReason(60, jumps, 8000, 0, 0), 'jumps');
  assert.equal(rules.fpsLowerReason(60, jumps.slice(), 18001, 0, 0), ''); // 最早那次已經超過十秒
  assert.equal(rules.fpsLowerReason(30, jumps, 8000, 0, 0), '', '已經 30 張就不再降');
  assert.equal(rules.fpsLowerReason(60, [], 8000, 100, 20), '');
  assert.equal(rules.fpsLowerReason(60, [], 8000, 100, 21), 'drops');
  assert.equal(rules.fpsLowerReason(60, [], 8000, 0, 5), '');
  const list = [0, 1000, 10001];
  rules.trimJumps(list, 10002);
  assert.deepEqual(list, [1000, 10001]);
});

test('RTCPeerConnection 能力要功能偵測，不收就退回 MSE', () => {
  const old = { RTCPeerConnection: { prototype: { setRemoteDescription() {}, createAnswer() {}, setLocalDescription() {} } }, MediaStream: function () {} };
  assert.equal(rules.rtcCanUse(old), false, '沒有 ontrack');
  const modern = { RTCPeerConnection: { prototype: { ontrack: null, setRemoteDescription() {}, createAnswer() {}, setLocalDescription() {} } }, MediaStream: function () {} };
  assert.equal(rules.rtcCanUse(modern), true);
  assert.equal(rules.rtcCanUse({ RTCPeerConnection: modern.RTCPeerConnection }), false, '沒有 MediaStream');
  assert.equal(rules.rtcCanUse(null), false);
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

console.log(`compat logic: ${done} tests passed`);
