// app 清單的過濾規則：純邏輯，規則見 docs/specs/app_filter.md。
// 相容版 compat.js 有一份 ES5 的同一套規則，改這裡就要一起改。

export const RECENT_MAX_AGE = 2592000; // 30 天（秒）
export const FILTER_MIN_APPS = 12; // 沒被隱藏的項目達這麼多才顯示過濾列
export const FILTER_DEBOUNCE_MS = 150;

const REMOVE_CHARS = /['\u2018\u2019`\u00B4\u2122\u00AE\u00A9\u200B-\u200D\uFEFF]/g;
const COMBINING = /[\u0300-\u036F]/g;
const PUNCT = /[\x21-\x2F\x3A-\x40\x5B-\x60\x7B-\x7E\u00A1\u00B7\u00BF\u2010-\u2027\u2030-\u205E\u3001-\u3003\u3008-\u3011\u3014-\u301F\u30FB]/g;

/** 名稱與搜尋字用同一個正規化；步驟順序固定，見規格 */
export function normalize(text) {
  let s = text === null || text === undefined ? '' : String(text);
  s = s.replace(REMOVE_CHARS, '');
  if (typeof s.normalize === 'function') s = s.normalize('NFKD');
  s = s.replace(COMBINING, '');
  s = s.toLowerCase().replace(/\u03C2/g, '\u03C3');
  s = s.replace(PUNCT, ' ');
  return s.replace(/\s+/g, ' ').replace(/^\s+|\s+$/g, '');
}

export const normalizeFilterText = normalize;

function num(value) {
  const n = typeof value === 'number' ? value : typeof value === 'string' && value.trim() !== '' ? Number(value) : 0;
  return Number.isFinite(n) ? n : 0;
}

function field(app, key, upper) {
  if (!app) return undefined;
  return app[key] !== undefined && app[key] !== null ? app[key] : app[upper];
}

function text(value) {
  return value === null || value === undefined ? '' : String(value);
}

export function isHidden(app) {
  return !!(app && app.hidden);
}

export function isRunning(app) {
  return !!(app && app.running);
}

function isVrOne(value) {
  return value === true || num(value) === 1;
}

/** VrKind 是 only／optional 就照它；沒有（或看不懂）時，IsVr=1 當 optional，其餘 flat */
export function appKind(app) {
  const kind = field(app, 'vrKind', 'VrKind');
  if (kind === 'only' || kind === 'optional') return kind;
  return isVrOne(field(app, 'isVr', 'IsVr')) ? 'optional' : 'flat';
}

function lastPlayedOf(app) {
  return num(field(app, 'lastPlayed', 'LastPlayed'));
}

function playtimeOf(app) {
  return num(field(app, 'playtime', 'Playtime'));
}

function sourceOf(app) {
  return text(field(app, 'source', 'Source'));
}

/** 清單裡至少一個項目有遊玩資料（LastPlayed 或 Playtime 大於 0） */
export function hasPlayData(app) {
  return lastPlayedOf(app) > 0 || playtimeOf(app) > 0;
}

export function isRecent(app, now) {
  const last = lastPlayedOf(app);
  return last > 0 && now - last <= RECENT_MAX_AGE;
}

export function isNew(app) {
  return sourceOf(app).trim() !== '' && lastPlayedOf(app) === 0 && playtimeOf(app) === 0;
}

function baseMatchesTab(app, tab, now) {
  if (tab === 'all' || !tab) return true;
  if (tab === 'vr') {
    const k = appKind(app);
    return k === 'only' || k === 'optional';
  }
  if (tab === 'flat') return appKind(app) === 'flat' || appKind(app) === 'optional';
  if (tab === 'recent') return isRecent(app, now);
  if (tab === 'new') return isNew(app);
  return false;
}

/** 執行中的 app 在每個分頁都看得到（但隱藏與搜尋照算） */
export function matchesTab(app, tab, now) {
  return isRunning(app) || baseMatchesTab(app, tab, now);
}

/** 搜尋字正規化後是空的等於沒有搜尋；每個詞都要找得到，順序不拘 */
export function matchesQuery(query, name) {
  const q = normalize(query);
  if (!q) return true;
  const n = normalize(name);
  const compact = n.replace(/ /g, '');
  const terms = q.split(' ');
  for (let i = 0; i < terms.length; i++) {
    const term = terms[i];
    const hay = term.length >= 4 ? compact : n;
    if (hay.indexOf(term) === -1) return false;
  }
  return true;
}

export function matchesSearch(app, query) {
  return matchesQuery(query, app ? app.title : '');
}

function argOpts(opts) {
  if (opts === undefined || opts === null) return {};
  if (typeof opts === 'boolean') return { canVr: opts };
  return opts;
}

function nowOf(opts) {
  return typeof opts.now === 'number' ? opts.now : Math.floor(Date.now() / 1000);
}

function visibleApps(apps, opts) {
  const list = [];
  for (let i = 0; i < (apps || []).length; i++) {
    if (!isHidden(apps[i])) list.push(apps[i]);
  }
  return list;
}

/** 這一頁該出現哪些分頁（固定順序：all、vr、flat、recent、new）；只算沒被隱藏的項目 */
export function visibleTabs(apps, options) {
  const opts = argOpts(options);
  const now = nowOf(opts);
  const list = visibleApps(apps, opts);
  const total = list.length;
  const count = (tab) => {
    let n = 0;
    for (let i = 0; i < list.length; i++) {
      if (baseMatchesTab(list[i], tab, now)) n++;
    }
    return n;
  };
  const out = ['all'];
  const add = (tab) => {
    const n = count(tab);
    if (n > 0 && n < total) out.push(tab);
  };
  if (opts.canVr) {
    add('vr');
    add('flat');
  }
  if (list.length) {
    let play = false;
    for (let i = 0; i < list.length; i++) {
      if (hasPlayData(list[i])) {
        play = true;
        break;
      }
    }
    if (play) {
      add('recent');
      add('new');
    }
  }
  return out;
}

export const tabsFor = visibleTabs;

/** 隱藏 → 分頁與搜尋取交集；最近玩過依時間新到舊，其他分頁維持主機順序 */
export function filterApps(apps, options) {
  const opts = argOpts(options);
  const tab = opts.tab || 'all';
  const query = opts.query || '';
  const now = nowOf(opts);
  const list = visibleApps(apps, opts);
  const out = [];
  for (let i = 0; i < list.length; i++) {
    const app = list[i];
    if (matchesTab(app, tab, now) && matchesQuery(query, app ? app.title : '')) out.push(app);
  }
  if (tab === 'recent') {
    out.sort((a, b) => {
      const d = lastPlayedOf(b) - lastPlayedOf(a);
      if (d) return d;
      return list.indexOf(a) - list.indexOf(b);
    });
  }
  return out;
}

/** 沒被隱藏的項目達 12 個才顯示過濾列；出現後頁面關掉前不收 */
export function filterBarVisible(visibleCount, alreadyShown) {
  return !!alreadyShown || visibleCount >= FILTER_MIN_APPS;
}

export function lastPlayed(app) {
  return lastPlayedOf(app);
}

export function playtime(app) {
  return playtimeOf(app);
}
