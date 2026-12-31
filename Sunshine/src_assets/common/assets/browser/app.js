// 主頁：配對 → 驗證碼（主機有啟用時）→ 應用程式清單 → 串流。

import * as api from './api.js';
import { FILTER_DEBOUNCE_MS, filterApps, filterBarVisible, isHidden, prepareApps, visibleTabs } from './app-filter.js';
import { barVisible, fullPageUrl, linuxTouch, metrics } from './car.js';
import { CODEC_LABEL, codecName } from './codecs.js';
import { homeMode, padUiAction } from './desktop-mode.js';
import { Gamepads } from './gamepad.js';
import { InputGate } from './gate.js';
import { errText, t } from './i18n.js';
import { APPLE, SurfaceInput, enterFullscreen, lockKeys } from './input.js';
import { buildKeybar, buildTextbar } from './keybar.js';
import { languageButton } from './lang-picker.js';
import { LostTime } from './link.js';
import { lockReason } from './pointer-policy.js';
import { Session, dropPrewarm, prewarm, wakeAudio } from './session.js';
import { suspendAudio } from './audio.js';
import { openSettings } from './settings-panel.js';
import { LocalCursor, finePointer } from './local-cursor.js';
import { measureHz, save, setHost, settings } from './settings.js';
import { MAX_CHARS, MAX_LINES } from './typing.js';
import { alertBox, clearToast, dialog, dialogOpen, h, icon, toast } from './ui.js';

measureHz();

const root = document.getElementById('app');
const show = (...els) => root.replaceChildren(...els);
const goRemote = new URLSearchParams(location.search).get('next') === 'remote';

let host = null; // /api/me 的結果
let loaded = ''; // 這一頁的程式是主機哪一版給的
let view = null; // 目前畫面的重畫函式，換語言時用
let stream = null;
let appPage = null; // 清單頁的過濾狀態；離開清單頁（輸入框不在畫面上）就不再作用

const brand = () => h('div.brand', null, icon('logo'), h('span', null, 'VipleStream'));

const langSwitch = () => languageButton(() => view());

// 有搜尋字時按 Esc／返回先清掉搜尋字，再按一次才讓瀏覽器離開頁面
document.addEventListener('keydown', (e) => {
  const p = appPage;
  if (!p || !p.input || !p.input.isConnected || !p.hasQuery()) return;
  if (document.querySelector('dialog[open]')) return;
  if (e.key === 'Escape' || e.key === 'Esc' || e.key === 'BrowserBack' || e.key === 'GoBack' || e.keyCode === 27) {
    e.preventDefault();
    e.stopPropagation();
    p.clearSearch();
  }
});

// ---------------------------------------------------------------- 配對與驗證碼

/** 閘道不讓用：401＝沒有配對，403＝這一次還沒輸入驗證碼。不是這兩種就回 false */
function gateView(e) {
  if (e.status === 401) codeView(false);
  else if (e.status === 403) codeView(true);
  else return false;
  return true;
}

const pairView = (message) => codeView(false, message);

/** login＝輸入驗證器的 6 位數（每次使用）；否則是主機產生的 8 位配對碼（只有第一次） */
function codeView(login, message) {
  view = () => codeView(login, message);
  const size = login ? 6 : 8;
  const goText = t(login ? 'loginGo' : 'pairGo');
  document.title = t('appTitle');
  let code = '';
  const slots = Array.from({ length: size }, () => h('i'));
  const err = h('p.error', { role: 'alert' }, message || '');
  const name = h('input', { type: 'text', maxLength: 40, value: api.guessName(), autocomplete: 'off', id: 'devname' });
  const go = h('button.btn.primary.big', { type: 'button', disabled: true, onclick: () => submit() }, goText);
  // 蓋在格子上的真正輸入欄：點格子叫得出數字鍵盤，密碼管理員也填得進來。不自動取得焦點，車機的螢幕鍵盤會蓋住下面的按鍵
  const field = h('input', {
    type: 'text', inputMode: 'numeric', autocomplete: 'one-time-code', maxLength: 16, id: 'code', 'aria-label': t(login ? 'loginTitle' : 'pairSlots'),
    oninput: () => {
      code = field.value.replace(/\D/g, '').slice(0, size);
      err.textContent = '';
      paint();
    },
    onkeydown: (e) => {
      if (e.key === 'Enter') submit();
    },
    onclick: () => field.setSelectionRange(field.value.length, field.value.length), // 看不到游標，固定接在後面打
  });
  const box = h('div.slots', null, slots.slice(0, size / 2), h('span'), slots.slice(size / 2), field);
  const complete = () => code.length === size;

  const paint = () => {
    slots.forEach((s, i) => {
      s.textContent = code[i] || '';
      s.classList.toggle('cur', i === code.length);
    });
    if (field.value !== code) field.value = code;
    go.disabled = !complete();
  };
  const put = (d) => {
    if (code.length >= size) return;
    err.textContent = '';
    code += d;
    paint();
  };
  const back = () => {
    code = code.slice(0, -1);
    paint();
  };
  const submit = async () => {
    if (!complete() || go.classList.contains('busy')) return;
    go.classList.add('busy');
    if (!login) go.textContent = t('pairWorking');
    try {
      if (login) await api.login(code);
      else await api.pair(code, name.value.trim() || api.guessName());
      document.removeEventListener('keydown', onKey);
      await boot();
      return;
    } catch (e) {
      if (login && e.status === 401) { // 輸入到一半，主機那邊取消了配對
        pairView(t('endRevoked'));
        return;
      }
      err.textContent = t(e.status === 0 || e.status >= 500 ? 'netError' : e.status === 429 ? 'pairLimited'
        : e.status === 423 ? 'loginLocked' : login ? 'loginBad' : 'pairBad');
      if (e.status && e.status < 500 && e.status !== 429) code = '';
    }
    go.classList.remove('busy');
    go.textContent = goText;
    paint();
  };
  // 有實體鍵盤時也能直接打
  const onKey = (e) => {
    if (!box.isConnected) {
      document.removeEventListener('keydown', onKey);
      return;
    }
    if (e.target === name || e.target === field) return;
    if (/^\d$/.test(e.key)) put(e.key);
    else if (e.key === 'Backspace') back();
    else if (e.key === 'Enter' && !(e.target instanceof HTMLButtonElement)) submit();
  };
  document.addEventListener('keydown', onKey);
  document.addEventListener('paste', (e) => {
    if (!box.isConnected || e.target === name || e.target === field) return;
    const d = (e.clipboardData?.getData('text') || '').replace(/\D/g, '');
    if (d.length !== size) return;
    code = d;
    paint();
  });

  const key = (label, fn, aria) => h('button.num', { type: 'button', 'aria-label': aria, onclick: fn }, label);
  const pad = h('div.keypad', null,
    [...'123456789'].map((d) => key(d, () => put(d))),
    key(t('pairClear'), () => {
      code = '';
      paint();
    }),
    key('0', () => put('0')),
    key(icon('backspace'), back, t('pairBack')));
  pad.children[9].classList.add('small');

  paint();
  show(h('main.pair', null,
    h('section.left', null,
      h('div.top', null, brand(), langSwitch()),
      h('h1', null, t(login ? 'loginTitle' : 'pairTitle')),
      h('p.lead', null, t(login ? 'loginLead' : 'pairLead')),
      login ? null : h('p.muted', null, t('pairOnce')),
      login ? null : h('label.field', { htmlFor: 'devname' }, h('span', null, t('pairName')), name)),
    h('section.right', null, box, err, pad, go)));
}

// ---------------------------------------------------------------- 清單

function errorView() {
  view = errorView;
  show(h('main.center', null, brand(), h('p.lead', null, t('netError')),
    h('button.btn.primary.big', { type: 'button', onclick: () => boot() }, t('retry')), langSwitch()));
}

/** 斷網時離開串流：不等網路就能顯示，網路回來自己回到清單。note＝還要讓使用者知道的事 */
function offlineView(note) {
  view = () => offlineView(note);
  document.title = t('appTitle');
  let trying = false;
  const go = h('button.btn.primary.big', { type: 'button', onclick: () => check(true) }, t('retry'));
  const page = h('main.center', null, brand(), h('p.lead', null, t('netError')),
    note ? h('p.muted', null, t(note)) : null, go, langSwitch());
  const check = async (asked) => {
    if (trying || !page.isConnected) return;
    trying = true;
    if (asked) {
      go.disabled = true;
      go.textContent = t('stConnecting');
    }
    const e = await api.me(4000).then(() => null, (x) => x);
    trying = false;
    if (!page.isConnected) return;
    if (!e) appsView();
    else if (!gateView(e)) {
      go.disabled = false;
      go.textContent = t('retry');
    }
  };
  const timer = setInterval(() => {
    if (page.isConnected) check(false);
    else clearInterval(timer);
  }, 5000);
  show(page);
}

function loadingView() {
  show(h('main.center', null, h('div.spinner'), h('p.muted', null, t('loading'))));
}

function poster(app) {
  const art = h('div.art', null, icon('gamepad'));
  const img = h('img', { alt: '', loading: 'lazy', decoding: 'async', draggable: false });
  img.addEventListener('load', () => art.classList.add('ok'));
  img.addEventListener('error', () => img.remove());
  img.src = api.artUrl(app.id);
  art.prepend(img);
  return h('button.poster', { type: 'button', onclick: () => launch(app) }, art, h('span.name', null, app.title));
}

/** 主機換版時早就開著的分頁還在跑舊程式：重新載入。app＝正要開的那一個，載入後接著開 */
function outdated(me, app) {
  const now = me.host?.version || '';
  loaded ||= now;
  if (!now || now === loaded || stream) return false;
  if (app) keepNext(app);
  location.reload();
  return true;
}
const NEXT = 'viple.next';
function keepNext(app) {
  try {
    sessionStorage.setItem(NEXT, String(app.id));
  } catch {
    // 不給存就讓使用者自己再點一次
  }
}

// 車機剛開頁時視窗大小還沒定，只在畫清單的當下判斷會漏掉全螢幕按鈕（2.1.232 實車回報：進桌面再退出才出現）
addEventListener('resize', () => {
  const b = document.querySelector('.carfull');
  if (b) b.hidden = !barVisible(metrics());
});

/** 桌面模式畫面上用方向鍵／手把移動焦點：在這一頁可按的元素之間照順序移 */
function moveHomeFocus(dir) {
  const els = [...root.querySelectorAll('button, a')].filter((el) => !el.disabled && !el.hidden);
  if (!els.length) return;
  const at = els.indexOf(document.activeElement);
  (els[(at + dir + els.length) % els.length] || els[0]).focus({ preventScroll: true });
}

/** 手把確認：點目前有焦點的那顆，沒有就點桌面按鈕 */
function activateHomeFocus(fallback) {
  const a = document.activeElement;
  if (a && (a.tagName === 'BUTTON' || a.tagName === 'A')) a.click();
  else fallback.click();
}

/**
 * 桌面模式畫面上的手把與方向鍵：A 確認、方向鍵／搖桿換焦點。
 * 按鈕離開畫面（開始串流、切回清單）就停；設定視窗開著時不搶它的操作。
 */
function watchDesktopHome(btn) {
  const onKey = (e) => {
    if (!btn.isConnected) {
      document.removeEventListener('keydown', onKey);
      return;
    }
    if (dialogOpen() || stream) return;
    const dir = { ArrowRight: 1, ArrowDown: 1, ArrowLeft: -1, ArrowUp: -1 }[e.key];
    if (dir) {
      e.preventDefault();
      moveHomeFocus(dir);
    }
  };
  document.addEventListener('keydown', onKey);
  if (!navigator.getGamepads) return;
  let prev = null;
  const timer = setInterval(() => {
    if (!btn.isConnected || stream) {
      clearInterval(timer);
      return;
    }
    const pad = [...(navigator.getGamepads() || [])].find((g) => g && g.connected);
    const r = padUiAction(prev, pad);
    prev = r.state;
    if (dialogOpen() || !r.action) return;
    if (r.action === 'activate') activateHomeFocus(btn);
    else moveHomeFocus(r.action === 'next' ? 1 : -1);
  }, 120);
}

async function appsView() {
  loadingView();
  let list;
  try {
    [host, list] = await Promise.all([api.me(), api.apps()]);
    setHost(host.host);
  } catch (e) {
    if (!gateView(e)) errorView();
    return;
  }
  if (outdated(host)) return;
  // 先把每款名稱與別名的正規化結果快取起來，打字時不對每款重做正規化（別名只供搜尋，顯示名不變）
  prepareApps(list);
  const nowSeconds = () => Math.floor(Date.now() / 1000);
  const tabKey = { all: 'filterAll', vr: 'filterVr', flat: 'filterFlat', recent: 'filterRecent', new: 'filterNew' };
  const tabLabel = (key) => t(tabKey[key] || 'filterAll');
  const visibleTotal = list.filter((a) => !isHidden(a)).length;
  // 過濾狀態放在重畫函式外面：切換語言重畫也不清掉；瀏覽器什麼都不記
  const state = {
    tab: 'all',
    query: '',
    raw: '',
    pickedId: null,
    filterShown: filterBarVisible(visibleTotal, false),
    tabs: ['all'],
  };
  if (state.filterShown) {
    const order = ['all', 'recent', 'new'];
    state.tabs = visibleTabs(list, { canVr: false, now: nowSeconds() }).filter((k) => order.includes(k));
  }
  const nodes = new Map();
  for (const app of list) {
    const node = poster(app);
    node.setAttribute('data-app-id', String(app.id));
    node.addEventListener('focus', () => {
      if (appPage && appPage.state === state) state.pickedId = app.id;
    });
    nodes.set(String(app.id), node);
  }
  let els = null;
  let timer = 0;
  let composing = false;

  const syncClear = () => {
    if (els && els.clearBtn && els.input) els.clearBtn.hidden = !els.input.value;
  };
  const computeShown = () => filterApps(list, { tab: state.tab, query: state.query, now: nowSeconds(), canVr: false });
  const renderList = (shown) => {
    if (!els) return;
    const shownKeys = new Set(shown.map((a) => String(a.id)));
    for (const [key, node] of nodes) {
      if (!shownKeys.has(key)) node.hidden = true;
    }
    const ordered = [];
    for (const app of shown) {
      const node = nodes.get(String(app.id));
      if (node) {
        node.hidden = false;
        ordered.push(node);
      }
    }
    if (els.grid) els.grid.replaceChildren(...ordered);
    if (els.empty) els.empty.hidden = !(shown.length === 0 && list.length > 0);
    if (els.count) els.count.textContent = t('filterCount', [shown.length, visibleTotal]);
    if (els.tabButtons) for (const [key, b] of els.tabButtons) b.setAttribute('aria-checked', String(key === state.tab));
    syncClear();
  };
  const commit = (reason) => {
    if (!els) return;
    const focused = document.activeElement;
    const wasSearch = focused === els.input;
    const focusedKey = focused && focused.getAttribute ? focused.getAttribute('data-app-id') : null;
    const shown = computeShown();
    let targetId = null;
    if (state.pickedId !== null && state.pickedId !== undefined && shown.some((a) => String(a.id) === String(state.pickedId))) targetId = state.pickedId;
    else if (shown.length) targetId = shown[0].id;
    // 自動停在第一款不算選過（pickedId 不動）：切回來才會回到原本那一款
    renderList(shown);
    if (reason !== 'repaint' && typeof window.scrollTo === 'function') window.scrollTo(0, 0);
    if (reason === 'search') {
      if (wasSearch && els.input) els.input.focus({ preventScroll: true });
      else if (focusedKey && shown.some((a) => String(a.id) === focusedKey)) {
        const node = nodes.get(focusedKey);
        if (node) node.focus({ preventScroll: true });
      }
      return;
    }
    if (reason === 'tab') return; // 焦點留在分頁上，才能接著換下一個
    if (reason === 'clear') {
      if (els.input) els.input.focus({ preventScroll: true });
      return;
    }
    if (wasSearch && reason === 'esc') {
      if (els.input) els.input.focus({ preventScroll: true });
      return;
    }
    const targetNode = targetId !== null && targetId !== undefined ? nodes.get(String(targetId)) : null;
    if (targetNode) targetNode.focus({ preventScroll: true });
    else if (shown.length === 0 && els.empty) {
      const b = els.empty.querySelector('button');
      if (b) b.focus({ preventScroll: true });
    }
  };
  const clearQuery = (reason) => {
    if (timer) {
      clearTimeout(timer);
      timer = 0;
    }
    state.raw = '';
    state.query = '';
    if (els && els.input) els.input.value = '';
    syncClear();
    commit(reason);
  };
  const resetFilter = () => {
    if (timer) {
      clearTimeout(timer);
      timer = 0;
    }
    state.tab = 'all';
    state.raw = '';
    state.query = '';
    if (els && els.input) els.input.value = '';
    syncClear();
    commit('showall');
  };
  const selectTab = (key) => {
    if (state.tab === key) return;
    state.tab = key;
    commit('tab');
  };
  const paint = () => {
    view = paint;
    document.title = `${host.host?.name || ''} · ${t('appTitle')}`;
    const owner = host.busy?.owner;
    // 每次重畫都重算：設定裡開關一變（不必重整），畫面就跟著變
    const desktopApp = homeMode(settings.desktopMode, list).app;
    const prevActive = document.activeElement;
    const prevSearch = !!(els && prevActive === els.input);
    const prevKey = prevActive && prevActive.getAttribute ? prevActive.getAttribute('data-app-id') : null;
    const prevTab = prevActive && prevActive.getAttribute ? prevActive.getAttribute('data-tab') : null;
    const scrollY = window.scrollY || 0;
    let tabButtons = null;
    let input = null;
    let clearBtn = null;
    let count = null;
    let filterBar = null;
    if (!desktopApp && state.filterShown && list.length) {
      tabButtons = new Map();
      const tabsEl = h('div.filter-tabs', { role: 'radiogroup' }, state.tabs.map((key) => {
        const b = h('button.filter-tab', {
          type: 'button', role: 'radio', 'aria-checked': String(key === state.tab), 'data-tab': key,
          onclick: () => selectTab(key),
        }, tabLabel(key));
        tabButtons.set(key, b);
        return b;
      }));
      input = h('input', {
        type: 'text', value: state.raw, placeholder: t('filterSearch'), 'aria-label': t('filterSearch'),
        'data-filter': 'search', autocomplete: 'off',
      });
      clearBtn = h('button.btn.ghost.filter-clear', { type: 'button', hidden: !state.raw, onclick: () => clearQuery('clear') }, t('filterClear'));
      count = h('span.filter-count', null, '');
      const schedule = () => {
        if (timer) clearTimeout(timer);
        timer = setTimeout(() => {
          timer = 0;
          if (state.query === state.raw) return;
          state.query = state.raw;
          commit('search');
        }, FILTER_DEBOUNCE_MS);
      };
      input.addEventListener('input', (e) => {
        state.raw = input.value;
        syncClear();
        if (composing || e.isComposing) return;
        schedule();
      });
      input.addEventListener('compositionstart', () => {
        composing = true;
        if (timer) {
          clearTimeout(timer);
          timer = 0;
        }
      });
      input.addEventListener('compositionend', () => {
        composing = false;
        state.raw = input.value;
        syncClear();
        if (timer) {
          clearTimeout(timer);
          timer = 0;
        }
        if (state.query === state.raw) return;
        state.query = state.raw;
        commit('search');
      });
      filterBar = h('div.filters', null,
        tabsEl,
        h('div.filter-search', null, input, clearBtn),
        count);
    }
    const grid = h('div.grid');
    let empty = null;
    if (!desktopApp && state.filterShown && list.length) {
      empty = h('div.filter-empty', { hidden: true },
        h('p', null, t('filterNoMatch')),
        h('button.btn.primary', { type: 'button', onclick: () => resetFilter() }, t('filterShowAll')));
    }
    els = { grid, empty, input, clearBtn, count, tabButtons };
    let content;
    if (!list.length) content = h('p.lead.empty', null, t('noApps'));
    // 跟點清單裡的 Desktop 走同一個 launch()；瀏覽器全螢幕與聲音要使用者按那一下，所以不自動開始
    else if (desktopApp) content = h('div.desktop-home', null,
      h('button.btn.primary.big.desktop-stream', { type: 'button', onclick: () => launch(desktopApp) }, t('streamDesktop')));
    else if (state.filterShown) content = [grid, empty];
    else content = grid;
    show(h('main.apps', null,
      h('header', null,
        h('div.who', null, icon('logo'), h('div', null, h('h1', null, host.host?.name || t('appTitle')),
          h('small', null, t('apps') + (host.host?.version ? ` · v${host.host.version}` : '')))),
        h('nav', null,
          h('button.btn.ghost.carfull', { type: 'button', hidden: !barVisible(metrics()), onclick: () => location.assign(fullPageUrl(location)) },
            icon('full'), t('tbFull')),
          h('a.btn.ghost', { href: 'remote.html' }, icon('remote'), t('remote')),
          h('button.btn.ghost', { type: 'button', onclick: async () => {
              await openSettings({ streaming: false, onLive: () => view(), onLang: () => view() });
              // 設定視窗關掉後焦點還給桌面按鈕（開著時重畫不搶視窗裡的焦點）
              root.querySelector('.desktop-stream')?.focus({ preventScroll: true });
            } },
            icon('settings'), t('settings')),
          h('button.btn.ghost', { type: 'button', onclick: askLogout }, icon('unlink'), t('logout')))),
      host.busy ? h('p.banner', null, icon('info'), owner ? t('busyBanner', { owner }) : t('busyBannerAnon')) : null,
      filterBar,
      content));
    renderList(computeShown());
    if (desktopApp) {
      const btn = root.querySelector('.desktop-stream');
      if (btn) {
        // 畫面打開時焦點就在按鈕上；設定視窗開著時不搶焦點，關掉後由上面那段還回去
        if (!dialogOpen()) btn.focus({ preventScroll: true });
        watchDesktopHome(btn);
      }
    }
    // 換語言重畫時保留焦點與捲動
    else if (prevSearch && input) input.focus({ preventScroll: true });
    else if (prevKey) {
      const node = nodes.get(prevKey);
      if (node && !node.hidden) node.focus({ preventScroll: true });
    } else if (prevTab && tabButtons && tabButtons.has(prevTab)) tabButtons.get(prevTab).focus({ preventScroll: true });
    if (scrollY && typeof window.scrollTo === 'function') window.scrollTo(0, scrollY);
  };
  appPage = {
    state,
    get input() { return els ? els.input : null; },
    hasQuery: () => state.raw.length > 0 || state.query.length > 0,
    clearSearch: () => clearQuery('esc'),
  };
  paint();
  let nextApp = null;
  try {
    const next = sessionStorage.getItem(NEXT);
    sessionStorage.removeItem(NEXT);
    nextApp = next && list.find((a) => String(a.id) === next);
  } catch {
    // 同上
  }
  if (nextApp) {
    launch(nextApp);
    return;
  }
  // 使用者在看清楚單時先準備好模組、解碼器查詢與 worker；真的按下去才開場次
  const ready = () => {
    if (!stream && !launching) prewarm();
  };
  if (typeof requestIdleCallback === 'function') requestIdleCallback(ready, { timeout: 500 });
  else setTimeout(ready, 0);
}

async function askLogout() {
  const r = await dialog({
    title: t('logout'), body: t('logoutAsk'),
    actions: [{ label: t('cancel'), value: null }, { label: t('logout'), value: true, kind: 'danger' }],
  });
  if (!r) return;
  try {
    await api.logout();
  } catch (e) {
    // §REVIEW-1223 R4 L4：主機沒收到就還是配對著，不可以裝作已經取消。401＝本來就已經不算配對了
    if (e.status !== 401) {
      toast(t('netError'));
      return;
    }
  }
  dropPrewarm();
  pairView();
}

// ---------------------------------------------------------------- 串流

async function notice() {
  if (settings.noticeSeen) return true;
  const box = h('input', { type: 'checkbox', id: 'nomore' });
  const r = await dialog({
    title: t('noticeTitle'),
    body: h('div', null, h('p', null, t('noticeBody')), h('label.check', { htmlFor: 'nomore' }, box, h('i'), t('noticeDont'))),
    actions: [{ label: t('cancel'), value: null }, { label: t('noticeGo'), value: true, kind: 'primary' }],
  });
  if (r && box.checked) save({ noticeSeen: true });
  return !!r;
}

let launching = false;
let wasFull = false; // 上一場離開時是不是全螢幕（這一頁還開著的時候才記得）

/** 按 F11 進的全螢幕：畫面一樣滿，但網頁鎖不到鍵盤，Esc 會先被瀏覽器拿走 */
const browserFull = () => !document.fullscreenElement && document.fullscreenEnabled && matchMedia('(display-mode: fullscreen)').matches;

async function launch(app) {
  if (launching || stream) return;
  launching = true;
  wakeAudio(); // 還在使用者點擊的手勢裡：把清單頁先建好的 AudioContext 叫起來
  // 離開串流時會退出全螢幕；再開一場就回到原本的樣子，不然 Esc 會從這一場起被瀏覽器拿走。
  // 只能在這個手勢裡要，鎖鍵盤在 fullscreenchange 裡做
  if (wasFull && !document.fullscreenElement) enterFullscreen(document.documentElement).catch(() => {});
  const seen = await notice();
  let expired = false;
  const me = seen ? await api.me(2000).catch((e) => {
    expired = e.status === 403;
    return {};
  }) : {};
  const go = seen && !expired && !outdated(me, app);
  launching = false;
  if (!go) {
    if (wasFull && document.fullscreenElement) document.exitFullscreen().catch(() => {});
    suspendAudio();
    if (expired) { // 清單放太久沒動：輸入驗證碼之後接著開剛才點的那一個
      keepNext(app);
      codeView(true);
    }
    return;
  }
  stream = new StreamView(app, me.host?.off);
  if (document.fullscreenElement) stream.keysToHost(); // 進全螢幕的那個事件可能已經過了
  await stream.start();
}

const GIVE_UP_MS = 60000;
const TIP_READ_MS = 4000;
const combo = (k) => `Ctrl+${APPLE ? 'Option' : 'Alt'}+Shift+${k}`;
const DESKTOP = /desktop|桌面/i; // 主機預設的桌面項目，不是遊戲
/** 補幀停用的原因 → 說明 */
const BLEND_WHY = { slow: 'blendSlow', gl: 'blendGl', data: 'blendData' };

/** /api/me 的 host.off → 說明 */
const OFF_LABEL = { mouse: 'offMouse', keys: 'offKeys', pad: 'offPad' };

/** 轉場時隨機顯示一條操作說明；怎麼結束的機會加倍 */
function pickTip() {
  const key = (k, label) => `${combo(k)} ${t(label)}`;
  const quit = key('Q', 'hkQuit');
  const list = matchMedia('(any-pointer: fine)').matches
    ? [quit, quit, key('Z', 'hkFree'), key('S', 'hkStats'), key('X', 'hkFull'), key('V', 'hkPaste')]
    : [t('tipTools'), t('tipTools'), t('toastPad')];
  return list[Math.floor(Math.random() * list.length)];
}

class StreamView {
  constructor(app, off) {
    this.app = app;
    this.off = Array.isArray(off) ? off.filter((k) => OFF_LABEL[k]) : []; // 主機設定關掉的輸入，有畫面時提醒一次
    this.vw = 1280;
    this.vh = 720;
    this.gate = new InputGate({ send: (b, mv) => this.session.input(b, mv), release: () => this.input.releaseAll() });
    this.hadPicture = false;
    this.stopped = ''; // 沒有畫面而停下來，等使用者選；內容是要顯示哪一句
    this.stage = 'stLaunching';
    this.panel = null; // 'keys' | 'text'
    this.wake = null;
    this.leavingFull = false; // 使用者自己按按鈕離開全螢幕
    this.ended = false;
    this.lostTime = new LostTime();
    this.abort = new AbortController();
    const canvas = h('canvas', { width: 1280, height: 720 }); // 重新連線時可能換成新的，要用就拿 session.canvas
    // 直接播用的 <video>：WebRTC 影像軌直接接上來，不經畫布；pointer-events 關掉，觸控與滑鼠照舊由 surface 收
    const video = h('video', { muted: true, playsInline: true, autoplay: true, 'aria-hidden': 'true' });
    video.hidden = true;
    this.video = video;
    this.surface = h('div.surface', { tabIndex: -1 }, canvas, video);
    this.session = new Session(canvas, {
      stage: (s) => this.setStage({ launching: 'stLaunching', connecting: 'stConnecting', streaming: 'stStreaming' }[s]),
      first: () => this.setLive(true),
      link: (s, n) => this.onLink(s, n),
      quiet: (on) => this.onQuiet(on),
      audio: () => this.paintSound(),
      noAudio: () => toast(t('noAudio')),
      size: (w, hh) => {
        this.vw = w;
        this.vh = hh;
        this.localCursor?.refresh(); // §CLIENT-CURSOR：游標大小跟著畫面顯示大小走
      },
      video: () => this.pads.resync(),
      stats: (i) => this.paintStats(i),
      rumble: (p, lo, hi) => this.pads.rumble(p, lo, hi),
      cursor: (s) => this.input.setCursor(s),
      cshape: (m) => this.localCursor?.shape(m), // §CLIENT-CURSOR（localCursor 在下面建好，訊息是之後才到）
      cstate: (m) => this.localCursor?.setState(m),
      creset: () => this.localCursor?.reset(),
      fatal: (name) => {
        this.setLive(false);
        toast(t('codecFail', { codec: CODEC_LABEL[name] || name }));
      },
      smaller: () => {
        this.setLive(false);
        toast(t('codecSmall'));
      },
      renew: () => this.setLive(false),
      blendOff: (why) => {
        this.setLive(false);
        toast(`${t('blendOff')} ${t(BLEND_WHY[why])}`, 8000);
      },
      giveUp: (why) => this.onGiveUp(why),
      end: (m) => this.onEnd(m),
    }, { video });
    this.input = new SurfaceInput(this.surface, {
      send: (b, mv) => this.gate.send(b, mv),
      video: () => ({ w: this.vw, h: this.vh, fill: settings.fill }),
      mode: () => settings.touch,
      gap: () => (this.session.rtc.connected ? 4 : 8), // 經過入口時每一則都是一個 TCP 封包，疏一點
      onActivity: () => {
        this.session.audio.resume();
        this.setTools(false);
        if (browserFull()) this.enterFull(); // 換成網頁的全螢幕，畫面大小不變
        // 正在打字時點畫面，鍵盤才會收起來
        if (document.activeElement instanceof HTMLInputElement) document.activeElement.blur();
      },
      // 全螢幕時也鎖：碰到螢幕邊緣就沒有位移了。視窗裡的桌面不鎖，滑鼠要能自由進出；從桌面開的遊戲把游標藏起來時才鎖
      wantLock: () => lockReason({
        enabled: settings.lock,
        live: this.live,
        desktop: DESKTOP.test(this.app.title),
        full: !!document.fullscreenElement,
        cursor: this.input.cursor,
      }),
      full: () => !!document.fullscreenElement,
      note: (s) => this.session.note(s),
      onLock: () => this.paintHint(true),
      shortcut: (e) => {
        const run = e.ctrlKey && e.altKey && e.shiftKey && this.shortcuts[e.code];
        if (!run) return false;
        if (!e.repeat) run();
        return true;
      },
      blocked: () => dialogOpen() || document.activeElement instanceof HTMLInputElement,
    });
    // §CLIENT-CURSOR：用瀏覽器自己的指標顯示主機游標。不鎖滑鼠且主機狀態 FREE 時才開，
    // 鎖住時照舊由主機畫（input 的 cursor 狀態與自動鎖邏輯不動）。
    this.localCursor = new LocalCursor(this.surface, {
      send: (m) => this.session.json(m),
      note: (s) => this.session.note(s),
      locked: () => this.input.locked,
      video: () => ({ w: this.vw, h: this.vh, fill: settings.fill }),
      fine: finePointer(),
    });
    this.pads = new Gamepads({ send: (b) => this.gate.send(b), swap: () => settings.padSwap });
    this.input.onReset = () => {
      this.keybar?.clearSticky();
      this.pads.invalidate();
    };
  }

  get live() {
    return this.gate.open;
  }

  /** 畫面能不能操作。只有這裡會改，按住的東西才一定會放開（gate.js） */
  openInput(on) {
    if (on === this.gate.open) return;
    if (!on) this.session.dropTyping();
    this.gate.set(on);
    if (!on) return;
    this.pads.rest();
    this.pads.resync();
  }

  /** 跟桌面版用戶端同一組快速鍵（Ctrl+Alt+Shift+字母；Z 在 input.js） */
  shortcuts = {
    KeyQ: () => this.leave(false), // 跟桌面版一樣，程式留在主機上
    KeyS: () => this.toggleStats(),
    KeyX: () => document.fullscreenEnabled && this.toggleFull(),
    KeyV: () => this.paste(),
  };

  async start() {
    this.build();
    history.pushState({ stream: true }, '');
    const s = { signal: this.abort.signal };
    // 瀏覽器的返回鍵＝離開串流，不是離開網站
    window.addEventListener('popstate', () => this.leave(false, true), s);
    // 視窗模式時 Alt+F4、Ctrl+W 是關掉瀏覽器，不會到主機：先問一次。車機的頁面卡住時要能直接關，不擋
    if (matchMedia('(any-pointer: fine)').matches && !linuxTouch(metrics())) {
      window.addEventListener('beforeunload', (e) => this.live && e.preventDefault(), s);
    }
    document.addEventListener('visibilitychange', () => {
      this.session.setHidden(document.hidden);
      if (document.hidden) return;
      this.pads.rest(); // 在背景時不輪詢手把，全部放開由 input.js 送
      this.lockScreen();
      this.session.retryNow();
    }, s);
    document.addEventListener('fullscreenchange', () => {
      this.paintTools();
      this.input.checkRelease();
      // 進全螢幕後版面要一下子才定下來。離開時不換：縮在視窗裡看就好，不要打斷遊戲
      if (document.fullscreenElement) this.keysToHost();
      else this.onFullLost();
      if (document.fullscreenElement) setTimeout(() => document.fullscreenElement && this.live && this.session.refit() && this.setLive(false), 500);
    }, s);
    this.lockScreen();
    this.pads.start();
    let ok = false;
    try {
      ok = await this.session.start(this.app.id, false);
    } catch (e) {
      console.error('[VIPLE-BROWSER] start failed', e && e.name);
      this.finish(t('endError'));
      return;
    }
    if (!ok) {
      // 有 WebCodecs 但沒有一種格式能用：還能播一般影片的話，相容版頁面看得到
      if (globalThis.MediaSource?.isTypeSupported('video/mp4; codecs="avc1.4D402A"')) {
        this.teardown(false, true); // 不退回上一頁，直接換掉這一頁
        location.replace('compat.html');
        return;
      }
      this.finish(t('noDecoder'));
    }
    this.paintSound();
  }

  build() {
    view = () => {
      this.keybar = null;
      this.build();
    };
    document.title = t('appTitle');
    document.body.classList.add('streaming');
    this.session.canvas.classList.toggle('fill', settings.fill);
    this.video.classList.toggle('fill', settings.fill);

    this.cover = h('div.cover', { role: 'status' });
    this.sound = h('button.sound', { type: 'button', hidden: true, onclick: () => this.session.audio.resume() },
      icon('volume'), t('tapSound'));
    this.stats = h('dl.stats', { hidden: !settings.stats });
    this.statRowEls = null;
    this.hint = h('div.hint', { hidden: true });
    this.tools = h('nav.tools', { 'aria-label': t('tbOpen') });
    this.handle = h('button.handle', { type: 'button', onclick: () => this.setTools(true) }, icon('menu'));
    this.handle.setAttribute('aria-label', t('tbOpen'));
    this.handle.addEventListener('pointermove', (e) => e.pointerType === 'mouse' && this.input.follow(e));
    this.top = h('div.dock.top');
    this.bottom = h('div.dock.bottom');
    show(h('main.stream', null, this.surface, this.stats, this.hint, this.top, this.bottom, this.handle, this.tools, this.sound, this.cover));
    this.paintTools();
    this.paintPanel();
    if (this.stopped) this.paintStopped();
    else this.setStage(this.stage);
    this.cover.hidden = this.live;
    this.paintSound();
    this.paintHint(false);
    this.surface.focus({ preventScroll: true });
  }

  // ---- 狀態 ----

  setStage(key) {
    this.stage = key;
    if (this.live || this.stopped) return;
    this.input.unlock(); // 蓋上來的提示有按鈕要點
    this.cover.hidden = false;
    // 已經有過畫面就留著最後一張當背景，不要整片變黑
    this.cover.classList.toggle('over', this.hadPicture);
    if (!this.tip) {
      this.tip = pickTip();
      this.tipAt = performance.now();
    }
    this.cover.replaceChildren(h('div.spinner'), h('h2', null, this.app.title), h('p', null, t(key)),
      h('p.tip', null, h('b', null, t('tip')), ` ${this.tip}`),
      h('button.btn', { type: 'button', onclick: () => this.leave(false) }, t('cancel')));
  }

  setLive(on) {
    this.openInput(on);
    this.stopped = '';
    if (on) {
      this.hadPicture = true;
      // 接通得快時那一條只閃一下：同一條再留幾秒
      if (this.off.length) {
        toast(t('inputOff', { list: this.off.map((k) => t(OFF_LABEL[k])).join(t('listSep')) }), 8000);
        this.off = [];
      } else if (this.tip && performance.now() - this.tipAt < TIP_READ_MS) toast(`${t('tip')} ${this.tip}`, TIP_READ_MS);
      this.tip = null; // 下次轉場換一條
      this.cover.hidden = true;
    } else this.setStage('stConnecting');
    this.paintSound();
    this.paintHint(on);
  }

  /** 線路停住但還沒判定斷線：蓋一層提示，恢復就收掉 */
  onQuiet(on) {
    if (this.ended) return;
    if (on && this.live) {
      this.openInput(false);
      this.quiet = true;
      this.input.unlock();
      this.cover.hidden = false;
      this.cover.classList.add('over');
      this.cover.replaceChildren(h('div.spinner'), h('h2', null, t('reconnecting')),
        h('div.actions', null, h('button.btn', { type: 'button', onclick: () => this.leave(false) }, t('leave'))));
    } else if (!on && this.quiet) {
      this.quiet = false;
      // 真的斷線的話提示已經換成重新連線的那一個，由它自己收
      if (this.session.linkState === 'open') this.setLive(true);
    }
  }

  /** §REVIEW-1223 R4 M4：能換的格式與解析度都試過了，還是沒有畫面 */
  onGiveUp(why) {
    if (this.ended) return;
    this.setLive(false);
    this.stopped = why;
    this.quiet = false;
    clearToast();
    this.paintStopped();
  }

  paintStopped() {
    this.cover.hidden = false;
    this.cover.classList.toggle('over', this.hadPicture);
    this.cover.replaceChildren(h('h2', null, this.app.title), h('p.lead', { role: 'alert' }, t(this.stopped)),
      h('div.actions', null,
        h('button.btn', { type: 'button', onclick: () => this.leave(false) }, t('leave')),
        h('button.btn.primary', {
          type: 'button',
          onclick: () => {
            this.setLive(false);
            this.session.again();
          },
        }, t('retry'))));
  }

  retryButton() {
    // 連線要等一陣子才有結果，先讓人看到有按到。按下去之後整塊會重畫，所以看時間、不是只改這一顆
    const left = (this.retriedAt || -1e9) + 2000 - performance.now();
    const b = h('button.btn.primary', {
      type: 'button',
      disabled: left > 0,
      onclick: () => {
        this.retriedAt = performance.now();
        b.replaceWith(this.retryButton());
        this.session.retryNow();
      },
    }, t(left > 0 ? 'stConnecting' : 'retryNow'));
    if (left > 0) setTimeout(() => b.isConnected && b.replaceWith(this.retryButton()), left + 20);
    return b;
  }

  onLink(state, attempt) {
    if (this.ended || state === 'closed') return;
    if (state === 'open') {
      this.lostTime.reset();
      this.lost = null;
      // 重新連上到第一個新畫面之間，留著最後一張畫面和提示
      return;
    }
    if (attempt === 0) return;
    const lost = this.lostTime.step(performance.now());
    this.quiet = false;
    if (state === 'waiting' && lost > GIVE_UP_MS) {
      // 主機那邊早就收場了。一直試只會佔著解碼器與聲音，回到離線頁等網路就好
      this.leave(false);
      return;
    }
    this.openInput(false);
    this.cover.hidden = false;
    this.cover.classList.add('over');
    // 同一塊只改次數：每次都重建的話，手指按下與放開之間按鈕被換掉，那一下就沒有作用
    if (this.lost?.isConnected) this.lost.textContent = t('reconnectTry', { n: attempt });
    else this.cover.replaceChildren(h('div.spinner'), h('h2', null, t('reconnecting')), this.lost = h('p', null, t('reconnectTry', { n: attempt })),
      h('div.actions', null,
        h('button.btn', { type: 'button', onclick: () => this.leave(false) }, t('leave')),
        this.retryButton()));
    // 握手被拒和網路不通在 WebSocket 上看起來一樣，問一次才知道是不是配對被取消了、或斷線太久要重新輸入驗證碼
    if (attempt >= 2 && state === 'waiting') {
      api.me().catch((e) => {
        if ((e.status === 401 || e.status === 403) && !this.ended) this.onEnd({ code: e.status === 401 ? 'revoked' : 'login' });
      });
    }
  }

  async onEnd(m) {
    if (this.ended) return;
    if (m.code === 'busy') {
      const owner = m.owner;
      const r = await dialog({
        title: t('endBusyTitle'), body: owner ? t('endBusy', { owner }) : t('endBusyAnon'),
        actions: [{ label: t('cancel'), value: null }, { label: t('takeover'), value: true, kind: 'primary' }],
      });
      if (this.ended) return;
      if (r) {
        this.session.restart(true);
        this.setLive(false);
      } else this.finish();
      return;
    }
    if (m.code === 'login') {
      this.teardown(false);
      codeView(true);
      return;
    }
    if (m.code === 'revoked') {
      this.teardown(false);
      pairView(t('endRevoked'));
      return;
    }
    const text = { host: t('endHost'), replaced: t('endReplaced'), error: t('endError') }[m.code];
    this.finish(text, m.code === 'error' ? errText(m.msg) : '');
  }

  /** 回到清單；有話要說就跳一個視窗 */
  async finish(text, detail) {
    this.teardown(false);
    appsView();
    if (text) await alertBox(this.app.title, detail ? h('div', null, h('p', null, text), h('p.muted', null, detail)) : text);
  }

  async leave(ask, fromHistory) {
    if (this.ended) return;
    let quit = false;
    if (ask) {
      const r = await dialog({
        title: t('leaveTitle'), body: t('leaveBody'),
        actions: [
          { label: t('cancel'), value: null },
          { label: t('leaveQuit'), value: 'quit', kind: 'danger' },
          { label: t('leaveKeep'), value: 'keep', kind: 'primary' },
        ],
      });
      if (!r || this.ended) return;
      quit = r === 'quit';
    }
    const offline = !this.stopped && (this.quiet || this.session.linkState !== 'open') && this.hadPicture;
    this.teardown(quit, fromHistory);
    // §REVIEW-1223 R4 L7：要結束程式的那一則這時送不到主機，要讓使用者知道它可能還開著
    if (offline) offlineView(quit ? 'quitMissed' : '');
    else appsView();
  }

  teardown(quit, fromHistory) {
    if (this.ended) return;
    this.pads.stop();
    this.input.dispose();
    this.localCursor?.dispose();
    this.localCursor = null;
    this.openInput(false);
    this.ended = true;
    this.abort.abort();
    this.session.close(quit);
    this.wake?.release().catch(() => {});
    this.wake = null;
    clearToast();
    document.body.classList.remove('streaming');
    document.querySelectorAll('dialog').forEach((d) => d.remove());
    wasFull = !!document.fullscreenElement;
    if (wasFull) document.exitFullscreen().catch(() => {});
    if (!fromHistory && history.state?.stream) history.back();
    stream = null;
  }

  async lockScreen() {
    if (!navigator.wakeLock || (this.wake && !this.wake.released)) return;
    try {
      const w = await navigator.wakeLock.request('screen');
      if (this.ended) w.release();
      else this.wake = w;
    } catch {
      // 沒有這個功能或電量太低，不影響串流
    }
  }

  paintSound() {
    if (!this.sound) return;
    const a = this.session.audio;
    const hidden = !this.live || a.running || a.failed;
    if (this.sound.hidden !== hidden) this.sound.hidden = hidden;
  }

  /** 左下角的快速鍵提示。剛出現或狀態變了先亮一下，再淡下去 */
  paintHint(fresh) {
    if (!this.hint) return;
    this.hint.hidden = !this.live || !settings.hint || !matchMedia('(any-pointer: fine)').matches;
    if (this.hint.hidden) return;
    const { locked, free } = this.input;
    const item = (k, label) => h('span', null, h('b', null, combo(k)), label);
    this.hint.replaceChildren(...[
      locked ? item('Z', t('hkFree')) : free ? item('Z', t('tbMouse')) : null,
      item('Q', t('hkQuit')),
    ].filter(Boolean));
    if (!fresh) return;
    this.hint.classList.add('new');
    clearTimeout(this.hintTimer);
    this.hintTimer = setTimeout(() => this.hint.classList.remove('new'), 6000);
  }

  toggleStats() {
    save({ stats: !settings.stats });
    this.stats.hidden = !settings.stats;
    this.paintTools();
  }

  async paste() {
    try {
      const s = await navigator.clipboard.readText();
      if (s && this.live && !this.session.type(s)) toast(t('pasteLong', { n: MAX_CHARS, m: MAX_LINES }), 8000);
    } catch {
      // 使用者不允許讀剪貼簿
    }
  }

  // ---- 工具列 ----

  setTools(open) {
    if (this.tools.classList.contains('open') === open) return;
    this.tools.classList.toggle('open', open);
    this.handle.hidden = open;
    if (open) this.paintTools();
  }

  paintTools() {
    const pad = settings.touch === 'pad';
    const full = !!document.fullscreenElement;
    const btn = (ic, label, fn, on) => {
      const b = h('button', { type: 'button', onclick: fn }, icon(ic), h('span', null, label));
      if (on !== undefined) b.setAttribute('aria-pressed', String(on));
      return b;
    };
    this.tools.replaceChildren(...[
      btn('leave', t('tbLeave'), () => this.leave(!this.stopped)), // 停下來之後已經沒有連線，問了也結束不了程式
      btn('keyboard', t('tbKeys'), () => this.togglePanel('keys'), this.panel === 'keys'),
      btn('text', t('tbText'), () => this.togglePanel('text'), this.panel === 'text'),
      btn(pad ? 'trackpad' : 'touch', pad ? t('tbPad') : t('tbTouch'), () => {
        this.input.releaseAll();
        save({ touch: pad ? 'direct' : 'pad' });
        toast(t(pad ? 'toastTouch' : 'toastPad'), 5000);
        this.paintTools();
      }),
      matchMedia('(any-pointer: fine)').matches && this.surface.requestPointerLock
        ? btn('mouse', t('tbMouse'), () => {
          this.setTools(false);
          this.input.lock();
        }) : null,
      document.fullscreenEnabled
        ? btn(full ? 'fullexit' : 'full', full ? t('tbFullExit') : t('tbFull'), () => this.toggleFull()) : null,
      btn('stats', t('tbStats'), () => this.toggleStats(), settings.stats),
      btn('settings', t('tbSettings'), () => this.openSettings()),
      btn('close', t('tbClose'), () => this.setTools(false)),
    ].filter(Boolean));
  }

  async toggleFull() {
    try {
      if (document.fullscreenElement) {
        this.leavingFull = true;
        await document.exitFullscreen();
        return;
      }
    } catch {
      this.leavingFull = false;
      return;
    }
    await this.enterFull();
  }

  /** 要在使用者手勢裡呼叫；鎖鍵盤等 fullscreenchange */
  async enterFull() {
    try {
      await enterFullscreen(document.documentElement);
    } catch (e) {
      this.session.note(`full failed ${(e && e.name) || ''}`); // 使用者或系統拒絕
    }
  }

  /** 每次進全螢幕都要重新鎖：不管是按鈕、快速鍵還是上一場帶過來的 */
  async keysToHost() {
    let r = 'none';
    try {
      if (navigator.keyboard?.lock) {
        await lockKeys();
        r = 'ok';
      }
    } catch (e) {
      r = (e && e.name) || 'failed';
    }
    this.session.note(`full on keys=${r}`);
  }

  /** 離開全螢幕。不是從我們的按鈕離開的（長按 Esc、瀏覽器自己的操作），要說一聲：之後 Esc 會先被瀏覽器拿走 */
  onFullLost() {
    const ours = this.leavingFull;
    this.leavingFull = false;
    this.session.note(`full off by=${ours ? 'page' : 'browser'}`);
    if (!ours && this.live && matchMedia('(any-pointer: fine)').matches) toast(t('fullLost', { key: combo('X') }), 8000);
  }

  async openSettings() {
    this.setTools(false);
    this.input.unlock();
    this.input.releaseAll();
    const again = await openSettings({
      streaming: true,
      onLive: () => {
        this.session.canvas.classList.toggle('fill', settings.fill);
        this.video.classList.toggle('fill', settings.fill);
        this.input.releaseAll();
        this.paintHint(false);
      },
      onLang: () => this.build(),
    });
    if (again && !this.ended) {
      this.setLive(false);
      this.session.again();
    }
  }

  togglePanel(p) {
    this.panel = this.panel === p ? null : p;
    this.setTools(false);
    this.paintPanel();
    if (this.panel === 'text') this.textbar.focusInput();
    else this.surface.focus({ preventScroll: true });
  }

  paintPanel() {
    if (this.panel !== 'keys' && this.keybar) {
      this.input.keys.sticky = 0;
      this.input.releaseAll();
      this.keybar = null;
    }
    if (this.panel === 'keys' && !this.keybar) this.keybar = buildKeybar(this.input.keys);
    this.bottom.replaceChildren(...(this.keybar ? [this.keybar] : []));
    this.textbar = this.panel === 'text' ? buildTextbar({
      t,
      onSend: (s) => {
        // §REVIEW-1223 R4 L2：沒有接通時送不出去，字要留著
        if (this.live) this.session.text(s);
        return this.live;
      },
      onEnter: () => this.input.keys.combo([0x0d]),
      onClose: () => this.togglePanel('text'),
    }) : null;
    this.top.replaceChildren(...(this.textbar ? [this.textbar] : []));
  }

  paintStats(i) {
    if (!settings.stats || this.stats.hidden) return;
    const s = i.server;
    const l = i.local;
    const rtc = l.source === 'rtc';
    const kbps = rtc && i.rtc ? i.rtc.kbps : l.wsKbps;
    const rtt = Math.round((rtc && i.rtc?.rtt) || l.rtt || s.rtt || 0);
    const codec = i.video ? codecName(i.video.codec) : '';
    const dec = rtc && i.rtc ? i.rtc.decodeMs : l.decodeMs;
    const rows = [
      [t('stVideo'), `${i.w || '–'}×${i.h || '–'} · ${Math.round(l.fps)} ${t('perSec')} · ${CODEC_LABEL[codec] || '–'}${l.blended ? ` · ${t('sBlend')}` : ''}`],
      ...(i.blendOff ? [[t('sBlend'), `${t('blendNo')} · ${t(BLEND_WHY[i.blendOff])}`]] : []),
      [t('stRate'), `${(kbps / 1000).toFixed(1)} Mbps`],
      [t('stRtt'), `${rtt} ms`],
      [t('stPath'), t(rtc ? 'pathRtc' : 'pathWs')],
      [t('stDecode'), `${dec.toFixed(1)} ms · ${t('stDrop')} ${l.dropped}`],
      [t('stAudio'), this.session.audio.running ? `${Math.round(l.audio.level)} ms` : '–'],
    ];
    let cells = this.statRowEls;
    if (!cells || cells.length !== rows.length) {
      cells = this.statRowEls = rows.map(([k, v]) => {
        const dt = h('dt', null, k);
        const dd = h('dd', null, v);
        return [dt, dd];
      });
      this.stats.replaceChildren(...cells.flat());
      return;
    }
    for (let r = 0; r < rows.length; r++) {
      const [k, v] = rows[r];
      const [dt, dd] = cells[r];
      if (dt.textContent !== k) dt.textContent = k;
      if (dd.textContent !== v) dd.textContent = v;
    }
  }
}

// ---------------------------------------------------------------- 啟動

async function boot() {
  loadingView();
  try {
    host = await api.me();
    setHost(host.host);
    outdated(host); // 記下版本
  } catch (e) {
    if (!gateView(e)) errorView();
    return;
  }
  // 只認這一個固定字串，不接受任意網址
  if (goRemote) location.replace('remote.html');
  else await appsView();
}

view = boot;
boot();
