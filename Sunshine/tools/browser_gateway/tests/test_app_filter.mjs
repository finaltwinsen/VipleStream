// app 清單過濾規則：docs/specs/app_filter_cases.tsv 全部 84 筆，對新版 app-filter.js 與相容版 compat.js 各跑一次。
//   node test_app_filter.mjs
import assert from 'node:assert/strict';
import fs from 'node:fs';
import path from 'node:path';
import vm from 'node:vm';
import { fileURLToPath, pathToFileURL } from 'node:url';

const here = path.dirname(fileURLToPath(import.meta.url));
const browserDir = path.join(here, '../../../src_assets/common/assets/browser');
const tsvPath = path.join(here, '../../../../docs/specs/app_filter_cases.tsv');
const NOW = 1800000000;
const plain = (x) => JSON.parse(JSON.stringify(x));

const modern = await import(pathToFileURL(path.join(browserDir, 'app-filter.js')).href);

// 照 test_compat_logic.mjs 的方式從 compat.js 取出 window.vipleCompatRules
const compatSource = fs.readFileSync(path.join(browserDir, 'compat.js'), 'utf8');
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
  navigator: { languages: ['en'], language: 'en', userAgent: 'Firefox/57' },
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
vm.runInNewContext(compatSource, sandbox, { filename: 'compat.js' });
const compat = sandbox.vipleCompatRules;
assert.ok(compat, 'vipleCompatRules 要提供純函式');

const rows = fs.readFileSync(tsvPath, 'utf8').split(/\r?\n/)
  .filter((line) => line && !line.startsWith('#'))
  .map((line) => line.split('\t').map((cell) => (cell === '<e>' ? '' : cell)));
assert.equal(rows.length, 84, 'TSV 要有 84 筆');

const parseAgo = (ago) => (ago === '' || ago === '-' ? 0 : NOW - Number(ago));
const makeItem = (fields) => ({
  isVr: Number(fields[0] || 0),
  vrKind: fields[1],
  source: fields[2],
  lastPlayed: parseAgo(fields[3]),
  playtime: Number(fields[4] || 0),
});

let done = 0;
for (const rules of [modern, compat]) {
  const label = rules === modern ? 'app-filter' : 'compat';
  for (const cols of rows) {
    const kind = cols[0];
    if (kind === 'norm') {
      assert.equal(rules.normalize(cols[1]), cols[2], `${label} norm ${JSON.stringify(cols[1])}`);
    } else if (kind === 'match') {
      assert.equal(rules.matchesQuery(cols[1], cols[2]), cols[3] === '1', `${label} match ${JSON.stringify(cols[1])} vs ${JSON.stringify(cols[2])}`);
    } else if (kind === 'matcha') {
      const aliases = cols[3] ? cols[3].split(';') : [];
      assert.equal(rules.matchesFields(cols[1], cols[2], aliases), cols[4] === '1', `${label} matcha ${JSON.stringify(cols[1])} vs ${JSON.stringify(cols[2])} aliases=${JSON.stringify(aliases)}`);
    } else if (kind === 'tab') {
      const app = makeItem([cols[2], cols[3], cols[4], cols[5], cols[6]]);
      assert.equal(rules.matchesTab(app, cols[1], NOW), cols[7] === '1', `${label} tab ${cols[1]} ${cols.join('|')}`);
    } else if (kind === 'tabs') {
      const items = cols[2].split(';').map((item) => makeItem(item.split(',')));
      const got = rules.visibleTabs(items, { canVr: cols[1] === '1', now: NOW });
      assert.deepEqual(plain(got), cols[3] ? cols[3].split(',') : [], `${label} tabs ${cols.slice(1).join('|')}`);
    } else {
      throw new Error('unknown TSV kind: ' + kind);
    }
    if (rules === modern) done++;
  }
}

// 繁簡對照同步：normalize(每個繁體字) 必須等於 docs/specs/app_filter_t2s.tsv 的簡體字（新版與相容版各驗一次）
{
  const t2sPath = path.join(path.dirname(tsvPath), 'app_filter_t2s.tsv');
  const t2sRows = fs.readFileSync(t2sPath, 'utf8').split(/\r?\n/)
    .filter((line) => line && !line.startsWith('#'))
    .map((line) => line.split('\t'));
  assert.equal(t2sRows.length, 1896, '對照表要有 1896 筆');
  for (const rules of [modern, compat]) {
    const label = rules === modern ? 'app-filter' : 'compat';
    let mismatches = 0;
    let first = '';
    for (const [from, to] of t2sRows) {
      if (rules.normalize(from) !== to) {
        mismatches++;
        if (!first) first = `${JSON.stringify(from)} -> ${JSON.stringify(to)} (got ${JSON.stringify(rules.normalize(from))})`;
      }
    }
    assert.equal(mismatches, 0, `${label} t2s mismatches: ${first}`);
  }
}

// 相容版也要有同一組別名與函式
assert.equal(compat.normalizeFilterText, compat.normalize);
assert.equal(compat.tabsFor, compat.visibleTabs);
assert.equal(compat.normalizeFilterText('Pokémon™'), 'pokemon');

// 隱藏、執行中、背景規則與排序
for (const rules of [modern, compat]) {
  const apps = [
    { id: 1, title: 'Old', source: 'steam', lastPlayed: NOW - 500, playtime: 10, hidden: true },
    { id: 2, title: 'Recent A', source: 'steam', lastPlayed: NOW - 100, playtime: 10 },
    { id: 3, title: 'Running', running: true, lastPlayed: 0, playtime: 5 },
    { id: 4, title: 'Recent B', source: 'steam', lastPlayed: NOW - 100, playtime: 0 },
    { id: 5, title: 'New', source: 'steam', lastPlayed: 0, playtime: 0 },
  ];
  assert.deepEqual(plain(rules.visibleTabs(apps, { canVr: false, now: NOW })), ['all', 'recent', 'new']);
  const recent = rules.filterApps(apps, { tab: 'recent', now: NOW });
  assert.deepEqual(plain(recent.map((a) => a.id)), [2, 4, 3], '最近玩過依時間新到舊，同時間維持原順序');
  const search = rules.filterApps(apps, { tab: 'new', query: 'run', now: NOW });
  assert.deepEqual(plain(search.map((a) => a.id)), [3], '執行中的 app 在每個分頁都看得到，但有搜尋字照名稱比對');
  assert.equal(rules.filterBarVisible(11, false), false);
  assert.equal(rules.filterBarVisible(12, false), true);
  assert.equal(rules.filterBarVisible(3, true), true, '出現過就不收');

  // 別名來自 /api/apps 的 aliases：只比對、不改顯示名與排序；快取會驗證 title/aliases 變了才重算
  assert.equal(typeof rules.matchesFields, 'function', '要有 matchesFields');
  assert.equal(typeof rules.prepareApps, 'function', '要有 prepareApps');
  const aliasApp = { id: 9, title: 'Portal 2', aliases: ['傳送門'] };
  rules.prepareApps([aliasApp]);
  assert.deepEqual(plain(rules.filterApps([aliasApp], { tab: 'all', query: '傳送', now: NOW }).map((a) => a.id)), [9], '簡體查詢命中繁體別名');
  assert.equal(rules.matchesSearch(aliasApp, 'portal'), true, '主名稱照舊命中');
  assert.equal(rules.matchesSearch(aliasApp, 'portal 傳送'), false, '跨欄位不湊');
  aliasApp.aliases = ['其他遊戲'];
  assert.deepEqual(plain(rules.filterApps([aliasApp], { tab: 'all', query: '傳送', now: NOW }).map((a) => a.id)), [], '別名變了快取要重算');
  aliasApp.aliases = ['傳送門'];
  rules.prepareApps([aliasApp]);
  assert.deepEqual(plain(rules.filterApps([aliasApp], { tab: 'all', query: '傳送', now: NOW }).map((a) => a.id)), [9], 'prepareApps 後重新快取');
  const noAliasApp = { id: 10, title: 'Portal 2' };
  assert.deepEqual(plain(rules.filterApps([noAliasApp], { tab: 'all', query: '傳送', now: NOW }).map((a) => a.id)), [], '沒有 aliases 的 app 照舊只比對名稱');
}

console.log(`ok   app-filter 與 compat 各跑完 ${done} 筆 TSV 案例（含 matcha 與 t2s 同步核對）`);
