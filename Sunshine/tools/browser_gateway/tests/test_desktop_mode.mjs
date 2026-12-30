// 預設桌面模式的純函式：挑哪個 app、顯示清單還是按鈕、手把邊緣觸發，以及設定存讀。
//   node test_desktop_mode.mjs
import assert from 'node:assert/strict';
import fs from 'node:fs';
import path from 'node:path';
import { fileURLToPath } from 'node:url';
import { homeMode, isDesktopApp, padNeutral, padSnapshot, padUiAction, pickDesktopApp } from '../../../src_assets/common/assets/browser/desktop-mode.js';

const here = path.dirname(fileURLToPath(import.meta.url));
const browserDir = path.join(here, '../../../src_assets/common/assets/browser');

let done = 0;
const test = async (name, f) => {
  await f();
  done++;
  console.log('ok   ' + name);
};

const manual = { id: 1, title: 'Desktop' };
const steam = { id: 2, title: 'Desktop', source: 'steam-auto' };
const game = { id: 3, title: 'Game', source: 'steam-auto' };

await test('挑 Desktop：手寫的優先，同名 Steam 遊戲只有在沒有手寫時才用', () => {
  assert.equal(pickDesktopApp([steam, manual, game]), manual);
  assert.equal(pickDesktopApp([game, steam]), steam);
  assert.equal(pickDesktopApp([manual, steam]), manual);
  // 閘道不送空字串的 source，手寫的是「沒有 source」；空白字串也當成沒有來源
  assert.equal(pickDesktopApp([steam, { id: 9, title: 'Desktop', source: '  ' }]).id, 9);
  assert.equal(pickDesktopApp([{ id: 8, title: 'Desktop', source: '' }]).id, 8);
});

await test('挑 Desktop：名稱要剛好是 Desktop，比照 desktopAppIndex', () => {
  assert.equal(isDesktopApp(manual), true);
  assert.equal(isDesktopApp({ title: 'desktop' }), false);
  assert.equal(isDesktopApp({ title: 'Desktop ' }), false);
  assert.equal(isDesktopApp({ title: '桌面' }), false);
  assert.equal(isDesktopApp({ name: 'Desktop' }), true, 'name 欄位（Qt 那邊的形狀）也認');
  assert.equal(pickDesktopApp([game]), null);
  assert.equal(pickDesktopApp([]), null);
  assert.equal(pickDesktopApp(null), null);
  assert.equal(pickDesktopApp(undefined), null);
  assert.equal(pickDesktopApp([null, undefined, {}]), null);
});

await test('挑 Desktop：隱藏的不算', () => {
  assert.equal(isDesktopApp({ id: 4, title: 'Desktop', hidden: true }), false);
  assert.equal(pickDesktopApp([{ id: 4, title: 'Desktop', hidden: true }, steam]), steam);
  assert.equal(pickDesktopApp([{ id: 4, title: 'Desktop', hidden: true }]), null);
});

await test('要顯示清單還是按鈕：設定沒開、或沒有 Desktop，就顯示清單', () => {
  assert.deepEqual(homeMode(false, [manual]), { kind: 'list', app: null });
  assert.deepEqual(homeMode(true, [game]), { kind: 'list', app: null });
  assert.deepEqual(homeMode(true, []), { kind: 'list', app: null });
  assert.deepEqual(homeMode(true, null), { kind: 'list', app: null });
  const on = homeMode(true, [game, manual]);
  assert.equal(on.kind, 'desktop');
  assert.equal(on.app, manual, '按鈕走的就是被挑中的那個 app');
});

await test('手把：A 確認、方向鍵與搖桿換焦點，按住不重複觸發', () => {
  const pad = (buttons, axes = []) => ({ buttons: buttons.map((p) => ({ pressed: p })), axes });
  assert.deepEqual(padSnapshot(null), padNeutral());
  assert.deepEqual(padSnapshot(pad([false, false, false, false, false, false, false, false, false, false, false, false, false, false, false, true])), { confirm: false, next: true, prev: false });
  assert.equal(padUiAction(null, pad([true])).action, null, '第一次只記狀態');
  let r = padUiAction(padNeutral(), pad([true]));
  assert.equal(r.action, 'activate');
  r = padUiAction(r.state, pad([true]));
  assert.equal(r.action, null, '按住不重複');
  r = padUiAction(r.state, pad([false]));
  assert.equal(r.action, null);
  r = padUiAction(r.state, pad([false], [0.9, 0]));
  assert.equal(r.action, 'next', '搖桿往右');
  r = padUiAction(r.state, pad([false], [0.9, 0]));
  assert.equal(r.action, null, '搖桿按住不重複');
  r = padUiAction(r.state, pad([false], [-0.9, 0]));
  assert.equal(r.action, 'prev', '搖桿往左');
  r = padUiAction(r.state, null);
  assert.equal(r.action, null, '手把拔掉不誤觸');
  assert.deepEqual(r.state, padNeutral());
  // 十字鍵上／下也算換焦點
  assert.equal(padUiAction(padNeutral(), pad([], [0, 0.9])).action, 'next');
  assert.equal(padUiAction(padNeutral(), pad([], [0, -0.9])).action, 'prev');
});

await test('設定：desktopMode 預設關，跟其他設定存在同一個 localStorage', async () => {
  const store = new Map();
  globalThis.localStorage = {
    getItem: (k) => (store.has(k) ? store.get(k) : null),
    setItem: (k, v) => store.set(k, String(v)),
    removeItem: (k) => store.delete(k),
  };
  const S = await import('../../../src_assets/common/assets/browser/settings.js?desktop-mode-test');
  assert.equal(S.settings.desktopMode, false);
  S.save({ desktopMode: true });
  assert.equal(JSON.parse(store.get('viple.settings')).desktopMode, true);
  S.save({ desktopMode: false });
  assert.equal(JSON.parse(store.get('viple.settings')).desktopMode, false);
});

await test('字串：英文與繁中照任務的字，21 種語言都有真正的翻譯', () => {
  const parse = (src) => {
    const out = {};
    const re = /^ {2}(\w+): '((?:[^'\\]|\\.)*)',$/gm;
    let m;
    while ((m = re.exec(src))) out[m[1]] = m[2];
    return out;
  };
  const i18n = fs.readFileSync(path.join(browserDir, 'i18n.js'), 'utf8');
  const cut = i18n.indexOf('const EN = {');
  const zh = parse(i18n.slice(0, cut));
  const en = parse(i18n.slice(cut, i18n.indexOf('const NAMES = {')));
  assert.equal(en.sDesktopMode, 'Default to desktop mode');
  assert.equal(en.sDesktopModeHint, 'Shows one button that starts streaming the desktop instead of the app list.');
  assert.equal(en.streamDesktop, 'Stream the desktop');
  assert.equal(zh.sDesktopMode, '預設桌面模式');
  assert.equal(zh.sDesktopModeHint, '不列出應用程式，只顯示一個開始串流桌面的按鈕。');
  assert.equal(zh.streamDesktop, '串流桌面');
  const langDir = path.join(browserDir, 'lang');
  const ids = fs.readdirSync(langDir).filter((f) => f.endsWith('.js')).map((f) => f.slice(0, -3)).sort();
  assert.equal(ids.length, 21);
  for (const id of ids) {
    const text = parse(fs.readFileSync(path.join(langDir, id + '.js'), 'utf8'));
    for (const key of ['sDesktopMode', 'sDesktopModeHint', 'streamDesktop']) {
      assert.ok(typeof text[key] === 'string' && text[key].length > 0, `${id} 缺 ${key}`);
      assert.notEqual(text[key], en[key], `${id} 的 ${key} 不可以是英文原樣`);
    }
  }
});

console.log(`desktop mode: ${done} tests passed`);
