// 車機瀏覽器的全螢幕與網址列判斷（car.js）。對應 TODO C 節「切全螢幕佔滿、不重連」：
// 車機的網址列佔掉視窗高度時才顯示全螢幕按鈕，按下去經 YouTube 轉址把網址列藏起來；
// 判斷只認 X11 Linux 且真的有觸控的車機，一般桌面與手機不受影響。
//   node test_car.mjs
import assert from 'node:assert/strict';

Object.defineProperty(globalThis, 'navigator', {
  value: { userAgent: 'Mozilla/5.0 (X11; Linux x86_64) Chrome/140', maxTouchPoints: 5 },
  configurable: true,
});
Object.assign(globalThis, { innerWidth: 1200, innerHeight: 600, screen: { width: 1200, height: 760 } });

const { linuxTouch, barVisible, fullPageUrl, metrics } = await import('../../../src_assets/common/assets/browser/car.js');

const base = { ua: 'Mozilla/5.0 (X11; Linux x86_64) Chrome/140', touch: 5, iw: 1200, ih: 600, sw: 1200, sh: 760 };
let done = 0;
const test = async (name, f) => {
  await f();
  done++;
  console.log('ok   ' + name);
};

await test('只認 X11 Linux 且有觸控的車機', () => {
  assert.equal(linuxTouch({ ua: base.ua, touch: 5 }), true);
  assert.equal(linuxTouch({ ua: base.ua, touch: 0 }), false, '一般 Linux 桌機沒有觸控螢幕');
  assert.equal(linuxTouch({ ua: 'Mozilla/5.0 (X11; Linux aarch64)', touch: 1 }), true);
  assert.equal(linuxTouch({ ua: 'Mozilla/5.0 (Linux; Android 14) Chrome/140', touch: 5 }), false, 'Android 不是 X11');
  assert.equal(linuxTouch({ ua: 'Mozilla/5.0 (Macintosh; Intel Mac OS X)', touch: 5 }), false);
  assert.equal(linuxTouch({ ua: 'Mozilla/5.0 (Windows NT 10.0; Win64; x64)', touch: 5 }), false);
});

await test('視窗佔滿寬度、上方被網址列吃掉一截時才算 barVisible', () => {
  assert.equal(barVisible(base), true);
  // 寬度差 2% 內仍算佔滿（scrollbar 之類）
  assert.equal(barVisible({ ...base, iw: 1200 * 0.985 }), true);
  assert.equal(barVisible({ ...base, iw: 1100 }), false, '不是佔滿螢幕寬度的視窗');
  // 差 30 px 以下太少（可能只是工具列）；超過 25% 是視窗本身不大
  assert.equal(barVisible({ ...base, sh: 630 }), false);
  assert.equal(barVisible({ ...base, sh: 900 }), false);
  // 不是車機就算視窗尺寸剛好一樣
  assert.equal(barVisible({ ...base, touch: 0 }), false);
  assert.equal(barVisible({ ...base, ua: 'Mozilla/5.0 (Windows NT 10.0)' }), false);
});

await test('全螢幕轉址只帶 origin 與 pathname，不洩漏查詢字串與 #', () => {
  const loc = { origin: 'https://mobile.youtube.com', pathname: '/watch', search: '?v=secret&token=abc', hash: '#t=10' };
  assert.equal(fullPageUrl(loc),
    'https://www.youtube.com/redirect?q=' + encodeURIComponent('https://mobile.youtube.com/watch'));
  assert.ok(!fullPageUrl(loc).includes('secret'));
  assert.ok(!fullPageUrl(loc).includes('token'));
  assert.ok(!fullPageUrl(loc).includes('t%3D10'));
  const page = { origin: 'https://car.example', pathname: '/a b/中文', search: '?x=1', hash: '#y' };
  const out = fullPageUrl(page);
  assert.ok(out.startsWith('https://www.youtube.com/redirect?q='));
  assert.ok(out.endsWith(encodeURIComponent('https://car.example/a b/中文')));
});

await test('metrics 從 navigator 與視窗／螢幕讀目前尺寸', () => {
  assert.deepEqual(metrics(), { ua: 'Mozilla/5.0 (X11; Linux x86_64) Chrome/140', touch: 5, iw: 1200, ih: 600, sw: 1200, sh: 760 });
});

console.log(`car: ${done} tests passed`);
