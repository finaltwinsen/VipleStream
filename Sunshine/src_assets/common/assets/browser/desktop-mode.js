// 「預設桌面模式」要顯示清單還是按鈕、要挑哪一個 app：純邏輯，沒有 DOM。
// 相容版 compat.js 有一份 ES5 的同一套規則，改這裡就要一起改。

function appName(app) {
  if (!app) return '';
  if (app.title !== undefined && app.title !== null) return String(app.title);
  if (app.name !== undefined && app.name !== null) return String(app.name);
  return '';
}

function appSource(app) {
  if (!app) return '';
  const v = app.source !== undefined && app.source !== null ? app.source : app.Source;
  return v === undefined || v === null ? '' : String(v);
}

/** 是不是桌面項目：名稱剛好是 Desktop（比照 moonlight-qt 的 desktopAppIndex），隱藏的不算 */
export function isDesktopApp(app) {
  return !!app && !app.hidden && appName(app) === 'Desktop';
}

/**
 * 挑桌面項目：手寫的（沒有來源，apps.json 那種）優先，同名的其他項目只有在沒有手寫時才用。
 * 沒有回 null。
 */
export function pickDesktopApp(apps) {
  let fallback = null;
  for (const app of apps || []) {
    if (!isDesktopApp(app)) continue;
    if (appSource(app).trim() === '') return app;
    if (!fallback) fallback = app;
  }
  return fallback;
}

export const pickDesktop = pickDesktopApp;

/** 這一頁該顯示「清單」還是「桌面按鈕」：設定沒開、或清單裡沒有 Desktop，就照原本顯示清單 */
export function homeMode(enabled, apps) {
  const app = enabled ? pickDesktopApp(apps) : null;
  return app ? { kind: 'desktop', app } : { kind: 'list', app: null };
}

export const desktopHome = homeMode;

/** 手把在這一格的狀態：確認（A／十字）、下一個、上一個（方向鍵或左搖桿） */
export function padNeutral() {
  return { confirm: false, next: false, prev: false };
}

function padPressed(pad, i) {
  const b = pad && pad.buttons ? pad.buttons[i] : undefined;
  return b === true || !!(b && b.pressed);
}

/** 把一支手把的快照收成「確認／下一個／上一個」三個布林；沒有手把就當作都沒按 */
export function padSnapshot(pad) {
  if (!pad) return padNeutral();
  const axes = pad.axes || [];
  const x = Number(axes[0]) || 0;
  const y = Number(axes[1]) || 0;
  return {
    confirm: padPressed(pad, 0),
    next: padPressed(pad, 15) || padPressed(pad, 13) || x > 0.5 || y > 0.5,
    prev: padPressed(pad, 14) || padPressed(pad, 12) || x < -0.5 || y < -0.5,
  };
}

/**
 * 這一次輪詢對畫面操作有沒有新動作（邊緣觸發，按住不重複）：回動作與新的狀態。
 * @returns {{action: 'activate' | 'next' | 'prev' | null, state: ReturnType<typeof padSnapshot>}}
 */
export function padUiAction(prev, pad) {
  const state = padSnapshot(pad);
  const was = prev || padNeutral();
  const action = state.confirm && !was.confirm ? 'activate'
    : state.next && !was.next ? 'next'
      : state.prev && !was.prev ? 'prev' : null;
  return { action, state };
}
