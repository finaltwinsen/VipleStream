// 觸控、滑鼠、實體鍵盤 → 線路格式。

import { RETRY_MS, ReleaseTimer, clickLocks } from './pointer-policy.js';
import {
  MOD, MOUSE, TOUCH, codeToVk, packButton, packKey, packMoveAbs, packMoveRel, packReleaseAll, packTouch, packWheel,
} from './protocol.js';

/**
 * 進全螢幕並把 Esc 留給網頁：Firefox 151 起的 keyboardLock 讓單按 Esc 交給頁面、長按才離開全螢幕。
 * 不認得這個選項的瀏覽器會忽略；選項被拒（同步丟例外或 Promise 被拒絕）時退回不帶它再試一次。
 */
export async function enterFullscreen(el) {
  try {
    await el.requestFullscreen({ navigationUI: 'hide', keyboardLock: 'browser' });
  } catch {
    await el.requestFullscreen({ navigationUI: 'hide' });
  }
}

/** 全螢幕時才拿得到 Esc、Alt+Tab、Win 這些鍵；Android 的 Chrome 也有（實測 Android 17），之後長按 Esc 才離開全螢幕 */
export const lockKeys = async () => navigator.keyboard?.lock?.();

/** 畫面內容在元素裡的實際位置：等比縮放時四周會有黑邊，座標要扣掉 */
export function contentRect(r, vw, vh, fill) {
  if (fill || !vw || !vh) return { x: r.left, y: r.top, w: r.width, h: r.height };
  const k = Math.min(r.width / vw, r.height / vh);
  const w = vw * k;
  const h = vh * k;
  return { x: r.left + (r.width - w) / 2, y: r.top + (r.height - h) / 2, w, h };
}

const wheelScale = (e) => (e.deltaMode === 1 ? 40 : e.deltaMode === 2 ? 800 : 1.2);
export const mouseButton = (e) => [MOUSE.LEFT, MOUSE.MIDDLE, MOUSE.RIGHT, MOUSE.X1, MOUSE.X2][e.button];

const BUTTON_BITS = [[MOUSE.LEFT, 1], [MOUSE.RIGHT, 2], [MOUSE.MIDDLE, 4], [MOUSE.X1, 8], [MOUSE.X2, 16]];
const ESC = 0x1b;

const clamp01 = (v) => (v < 0 ? 0 : v > 1 ? 1 : v);

/** 鎖定中改送絕對位置的條件：一般鎖定（拿不到不加速位移）、游標顯示、且有已知位置 */
export const absMoveReady = ({ locked, plain, cursor, pos }) => !!(locked && plain && cursor === 'shown' && pos);

/** 已知位置加上這次的位移（位移照畫面內容大小換算），夾在畫面邊界裡；沒有已知位置就回傳原值 */
export function absStep(pos, dx, dy, rect) {
  if (!pos || !rect?.w || !rect?.h) return pos;
  const x = Number.isFinite(dx) ? dx : 0;
  const y = Number.isFinite(dy) ? dy : 0;
  return { x: clamp01(pos.x + x / rect.w), y: clamp01(pos.y + y / rect.h) };
}

/** 觸控之後瀏覽器補送的相容滑鼠事件在這段時間內不算真的滑鼠；Firefox 沒有 sourceCapabilities，只能看觸控發生的時間 */
export const COMPAT_MOUSE_MS = 500;

/** 這個滑鼠事件是不是觸控補送的。瀏覽器有寫 sourceCapabilities 時用它，否則看最近一次觸控的時間 */
export function isCompatMouse(e, touchAt, now = performance.now()) {
  if (e?.sourceCapabilities?.firesTouchEvents) return true;
  return Number.isFinite(touchAt) && now - touchAt >= 0 && now - touchAt < COMPAT_MOUSE_MS;
}

/**
 * 實體滑鼠按鍵目前按著哪些。Firefox 在 Wayland 鎖定時，移動事件的 buttons 永遠是 0，所以鎖定時移動不判斷放開；
 * 多鍵同按時第二顆只有 mousedown／mouseup，所以這兩個是準確來源。每顆同一時刻只算一次，pointer 與 mouse 事件
 * 都經過這裡，重複的就不重複送。
 */
export class MouseButtons {
  constructor() {
    this.held = new Set();
    this.touchAt = -1e9; // 最近一次觸控的時間，給相容滑鼠事件判斷用
  }

  touch(now = performance.now()) {
    this.touchAt = now;
  }

  compat(e, now = performance.now()) {
    return isCompatMouse(e, this.touchAt, now);
  }

  /** 按下；已經按著就不重複送。傳回有沒有變更 */
  press(b) {
    if (!b || this.held.has(b)) return false;
    this.held.add(b);
    return true;
  }

  /** 放開；本來就沒按著就不送。傳回有沒有變更 */
  release(b) {
    return !!b && this.held.delete(b);
  }

  /**
   * 移動事件對一次按鍵：鎖定時不看 buttons（Firefox 永遠是 0）；沒鎖定時，buttons 說沒按著就是在外面放開了，
   * 補放開避免卡住。按下只認這次事件自己說的那一顆。傳回 [按鍵, 按下？] 的變更清單
   */
  move(mask, locked, nowButton) {
    if (locked) return [];
    const out = [];
    for (const [b, bit] of BUTTON_BITS) {
      if (!(mask & bit)) {
        if (this.release(b)) out.push([b, false]);
      } else if (b === nowButton && this.press(b)) out.push([b, true]);
    }
    return out;
  }

  /** 全部放開並回傳清單。只清狀態不送的時候用 reset() */
  releaseAll() {
    const out = [...this.held].map((b) => [b, false]);
    this.held.clear();
    return out;
  }

  reset() {
    this.held.clear();
  }
}

const MOVE_GAP_MS = 4; // 滑鼠與觸控板移動最密多久送一則；1000 Hz 的滑鼠也只送這麼多

/** 觸控板手勢：一指移動、點一下左鍵、點兩下按住拖曳、兩指捲動／右鍵、三指中鍵 */
export class Trackpad {
  constructor(send) {
    this.send = send;
    this.pts = new Map();
    this.dx = this.dy = this.sx = this.sy = 0;
    this.fingers = 0;
    this.travel = 0;
    this.downAt = 0;
    this.lastTap = null;
    this.dragging = false;
    this.soon = 0; // 等著送移動的計時器
    this.sentAt = -1e9; // 上一則移動送出的時間
    this.scale = 1;
    this.held = new Set();
  }

  down(id, x, y, t) {
    if (this.pts.size === 0) {
      this.fingers = 0;
      this.travel = 0;
      this.downAt = t;
      const p = this.lastTap;
      if (p && t - p.t < 280 && Math.hypot(x - p.x, y - p.y) < 60) {
        this.dragging = true;
        this.button(MOUSE.LEFT, true);
      }
      this.lastTap = null;
    }
    this.pts.set(id, { x, y });
    this.fingers = Math.max(this.fingers, this.pts.size);
  }

  move(id, x, y, t) {
    const p = this.pts.get(id);
    if (!p) return;
    const dx = x - p.x;
    const dy = y - p.y;
    p.x = x;
    p.y = y;
    this.travel += Math.hypot(dx, dy);
    if (this.travel < 6 && t - this.downAt < 200) return; // 點一下時手指的微動
    if (this.pts.size === 1 && this.fingers === 1) {
      // 慢慢移要準、快快甩要遠
      const speed = Math.hypot(dx, dy);
      const gain = 1 + Math.min(1.8, Math.max(0, speed - 3) * 0.09);
      this.dx += dx * gain * this.scale;
      this.dy += dy * gain * this.scale;
    } else if (this.pts.size >= 2) {
      // 內容跟著手指走：手指往下＝往上捲。兩指各算一次，所以除以指頭數
      this.sy += (dy * 3.2) / this.pts.size;
      this.sx -= (dx * 3.2) / this.pts.size;
    }
    if (!this.soon) this.#schedule();
  }

  up(id, x, y, t, cancelled) {
    if (!this.pts.delete(id) || this.pts.size) return;
    this.flush();
    if (this.dragging) {
      this.dragging = false;
      this.button(MOUSE.LEFT, false);
      return;
    }
    if (cancelled || this.travel > 14 || t - this.downAt > 350) return;
    const b = this.fingers === 1 ? MOUSE.LEFT : this.fingers === 2 ? MOUSE.RIGHT : MOUSE.MIDDLE;
    this.click(b);
    if (b === MOUSE.LEFT) this.lastTap = { t, x, y };
  }

  flush() {
    clearTimeout(this.soon);
    this.soon = 0;
    const dx = Math.trunc(this.dx);
    const dy = Math.trunc(this.dy);
    if (dx || dy) {
      this.dx -= dx;
      this.dy -= dy;
      this.send(packMoveRel(dx, dy), true);
      this.sentAt = performance.now();
    }
    // 小於半格的先存著，免得一直送碎片
    const sy = Math.abs(this.sy) >= 8 ? Math.trunc(this.sy) : 0;
    const sx = Math.abs(this.sx) >= 8 ? Math.trunc(this.sx) : 0;
    if (sy || sx) {
      this.sy -= sy;
      this.sx -= sx;
      this.send(packWheel(sy, sx));
    }
  }

  /** 實體滑鼠的位移，1:1 照送；加速由主機自己做 */
  nudge(dx, dy) {
    this.dx += dx;
    this.dy += dy;
    if (!this.soon) this.#schedule();
  }

  /** 跟滑鼠一樣：距離上一則夠久就馬上送，不然等到間隔滿，不跟螢幕更新排隊 */
  #schedule() {
    const wait = this.sentAt + MOVE_GAP_MS - performance.now();
    if (wait <= 0) this.flush();
    else this.soon = setTimeout(() => this.flush(), wait);
  }

  /** 實體滑鼠的滾輪 */
  scroll(e) {
    const k = wheelScale(e);
    this.sy -= e.deltaY * k;
    this.sx += e.deltaX * k;
    this.flush();
  }

  button(b, down) {
    if (down === this.held.has(b)) return;
    this.flush();
    if (down) this.held.add(b);
    else this.held.delete(b);
    this.send(packButton(b, down));
  }

  click(b) {
    this.button(b, true);
    // 有些遊戲每格只讀一次按鍵狀態，按下與放開黏在一起會被漏掉
    setTimeout(() => this.button(b, false), 40);
  }

  reset() {
    clearTimeout(this.soon);
    this.soon = 0;
    this.pts.clear();
    this.held.clear();
    this.dragging = false;
    this.dx = this.dy = this.sx = this.sy = 0;
    this.sentAt = -1e9;
  }
}

export const APPLE = /Mac/.test(globalThis.navigator?.userAgent ?? ''); // 含 iPad、iPhone 接實體鍵盤
const MODIFIERS = new Set([0xa0, 0xa1, 0xa2, 0xa3, 0xa4, 0xa5, 0x5b, 0x5c]);

/** 按鍵狀態：實體鍵盤與畫面上的按鍵列共用，放開時才不會互相打架 */
export class Keys {
  constructor(send) {
    this.send = send;
    this.down = new Set();
    this.sticky = 0; // 按鍵列上鎖住的修飾鍵
  }

  mods() {
    const d = this.down;
    return this.sticky
      | (d.has(0xa0) || d.has(0xa1) ? MOD.SHIFT : 0)
      | (d.has(0xa2) || d.has(0xa3) ? MOD.CTRL : 0)
      | (d.has(0xa4) || d.has(0xa5) ? MOD.ALT : 0)
      | (d.has(0x5b) || d.has(0x5c) ? MOD.META : 0);
  }

  press(vk) {
    if (!vk || this.down.has(vk)) return;
    this.down.add(vk);
    this.send(packKey(vk, true, this.mods()));
  }

  release(vk) {
    if (!this.down.delete(vk)) return;
    this.send(packKey(vk, false, this.mods()));
  }

  /** 依序按下、反序放開，例如 Alt+Tab */
  combo(vks) {
    for (const k of vks) this.press(k);
    setTimeout(() => {
      for (const k of [...vks].reverse()) this.release(k);
    }, 50);
  }

  /**
   * 實體鍵盤的事件。macOS 的瀏覽器有兩個例外：按住 Cmd 時其他鍵不會有 keyup，CapsLock 只在打開時有 keydown、關掉時
   * 有 keyup。照一般做法送，主機上那個鍵會一直按著、連發。
   */
  hardware(e, down) {
    const vk = codeToVk(e.code);
    if (!vk) return;
    const meta = vk === 0x5b || vk === 0x5c;
    if (APPLE && vk === 0x14) {
      if (!e.repeat) this.combo([vk]);
      return;
    }
    if (APPLE && down && e.metaKey && !meta && !MODIFIERS.has(vk)) {
      if (!e.repeat) this.combo([vk]);
      return;
    }
    if (!down) {
      // 按住 Cmd 之前就按著的鍵，中途放開也沒有 keyup
      if (APPLE && meta) for (const k of [...this.down]) if (!MODIFIERS.has(k)) this.release(k);
      this.release(vk);
      return;
    }
    if (!e.repeat) this.press(vk); // 主機自己會產生連發
  }

  reset() {
    this.down.clear();
    this.sticky = 0;
  }
}

export class SurfaceInput {
  /**
   * @param {HTMLElement} el 接收觸控與滑鼠的元素
   * @param {{send: (b: ArrayBuffer, move?: boolean) => void, video: () => {w: number, h: number, fill: boolean},
   *          mode: () => string, onActivity?: () => void, blocked: () => boolean, wantLock?: () => string, full?: () => boolean,
   *          note?: (s: string) => void, onLock?: () => void, shortcut?: (e: KeyboardEvent) => boolean, gap?: () => number}} o
   *          gap：滑鼠移動最密隔幾毫秒送一則，見 #raw()
   *          onLock：鎖住、放開，或使用者用快速鍵換過
   *          wantLock：點畫面時要不要把滑鼠鎖住，見 lockReason()
   */
  constructor(el, o) {
    this.el = el;
    this.o = o;
    this.send = o.send;
    this.pad = new Trackpad(o.send);
    this.keys = new Keys(o.send);
    this.touches = new Map(); // pointerId → {id, x, y, p}
    this.moved = new Set();
    this.raf = 0;
    this.soon = 0; // 等著送滑鼠移動的計時器
    this.sentAt = -1e9; // 上一則滑鼠移動
    this.rawSeen = false; // 這一段移動已經在 pointerrawupdate 處理過
    this.mouse = null; // {clientX, clientY}
    this.mouseBtns = new MouseButtons();
    this.rel = { x: 0, y: 0 };
    this.plainLock = false; // 這次是退回的一般鎖定（拿不到 unadjustedMovement）
    this.absPos = null; // 鎖定中累積的絕對位置；一般鎖定且游標顯示時才用，送過相對位移就作廢
    this.absPending = null; // 已累積還沒送的絕對位置
    this.knownPos = null; // 未鎖定時最後送出的絕對位置，鎖定時的起點
    this.wheel = { x: 0, y: 0 };
    this.free = false; // 使用者按快速鍵放開的，點畫面不要再鎖回去
    this.unlocking = false;
    this.relock = false; // 按 Esc 被瀏覽器放開的：下一次按鍵就鎖回去，不必特地點畫面
    this.escAt = -1e9;
    this.cursor = 'unknown'; // 主機的游標：hidden、shown、unknown
    this.reason = ''; // 這次為什麼鎖：always、cursor，或 user（快速鍵、工具列）
    this.release = new ReleaseTimer();
    this.releaseTimer = 0;
    this.retryTimer = 0;
    this.abort = new AbortController();
    this.#listen();
  }

  #listen() {
    const { el } = this;
    const s = this.abort.signal;
    const on = (t, n, f, opt) => t.addEventListener(n, f, { signal: s, ...opt });
    on(el, 'pointerdown', (e) => this.#down(e));
    on(el, 'pointermove', (e) => this.#move(e));
    on(el, 'pointerrawupdate', (e) => this.#raw(e)); // 有的瀏覽器沒有，也只在 HTTPS 頁面有
    on(el, 'pointerup', (e) => this.#up(e, false));
    on(el, 'pointercancel', (e) => this.#up(e, true));
    // 按住一顆再按另一顆時只有 mousedown／mouseup 會來（鎖定時移動事件的 buttons 也不能信），所以這兩個是按鍵的準確來源；
    // mouseup 在畫布外放開也要收到。觸控補送的相容滑鼠事件在 #mouseEvent 裡略過
    on(el, 'mousedown', (e) => this.#mouseEvent(e, true));
    on(el, 'mouseup', (e) => this.#mouseEvent(e, false));
    on(window, 'mouseup', (e) => this.#mouseEvent(e, false));
    on(el, 'contextmenu', (e) => e.preventDefault());
    on(el, 'wheel', (e) => this.#wheel(e), { passive: false });
    on(window, 'keydown', (e) => this.#key(e, true));
    on(window, 'keyup', (e) => this.#key(e, false));
    on(window, 'blur', () => this.releaseAll());
    // §REVIEW-1223 R4 M1：離開時那一則可能沒送到（頁面馬上被系統停住），回來再送一次。用點擊回到視窗的那一下不可以切掉
    on(window, 'focus', () => {
      if (this.idle) this.releaseAll();
    });
    on(document, 'visibilitychange', () => this.releaseAll());
    on(document, 'pointerlockchange', () => {
      this.o.onLock?.();
      if (this.locked) {
        this.mouse = null;
        this.checkRelease(); // 等瀏覽器鎖好的這段時間，游標可能已經出現
        return;
      }
      this.absPos = null; // 已累積還沒送的絕對位置留著送完，目前位置從下一次未鎖定的移動或點擊重建
      this.#releaseButtons();
      // 視窗模式下，放開鎖定的那一下 Esc 被瀏覽器拿走了；遊戲在等它開選單，替使用者補送
      if (!this.unlocking && document.hasFocus() && performance.now() - this.escAt > 300) {
        this.keys.combo([ESC]);
        this.relock = true;
        this.o.note?.(`mouse unlocked by browser full=${this.o.full?.() ? 1 : 0}`);
      }
      this.unlocking = false;
    });
  }

  /** 這裡沒有任何按住的東西 */
  get idle() {
    return !this.mouseBtns.held.size && !this.touches.size && !this.keys.down.size && !this.pad.pts.size && !this.pad.held.size;
  }

  get locked() {
    return document.pointerLockElement === this.el;
  }

  /** 要在使用者手勢裡呼叫。遊戲自己會處理加速，拿得到沒加速過的位移就用 */
  async lock(reason = 'user', again = true) {
    this.free = this.relock = false;
    clearTimeout(this.retryTimer);
    if (this.locked || !this.el.requestPointerLock) return;
    this.reason = reason;
    this.plainLock = false;
    try {
      await this.el.requestPointerLock({ unadjustedMovement: true });
    } catch (e) {
      if (e?.name !== 'NotSupportedError') { // 剛按 Esc 放開的一秒內瀏覽器不給鎖，下一次點擊再試
        if (again) this.#refused(reason);
        return;
      }
      try {
        await this.el.requestPointerLock();
        this.plainLock = true; // 只有一般鎖定：位移已被本機桌面環境加速過
      } catch {
        if (again) this.#refused(reason);
        return;
      }
    }
    // 起點用鎖定前最後送出的絕對位置（點擊鎖定時就是那一下點擊的位置）
    this.absPos = this.locked && this.plainLock && this.knownPos ? { ...this.knownPos } : null;
    if (reason === 'cursor' && this.locked) this.o.note?.('mouse locked, the host cursor is hidden');
  }

  /** 桌面裡的遊戲：剛才那一下點擊已經表示要玩了，等瀏覽器肯給的時候替他再試一次，只試一次 */
  #refused(reason) {
    if (reason !== 'cursor') return;
    this.o.note?.('mouse lock refused');
    clearTimeout(this.retryTimer);
    this.retryTimer = setTimeout(() => {
      if (!this.abort.signal.aborted && !this.free && document.hasFocus() && this.o.wantLock?.() === 'cursor') this.lock('cursor', false);
    }, RETRY_MS);
  }

  /** 主機說游標變了 */
  setCursor(state) {
    this.cursor = state === 'hidden' || state === 'shown' ? state : 'unknown';
    this.release.cursor(this.cursor, performance.now());
    this.checkRelease();
  }

  /** 因為游標藏起來才鎖的，游標出現一陣子就放開。跟這個判斷有關的東西變了就呼叫 */
  checkRelease() {
    clearTimeout(this.releaseTimer);
    // 沒鎖住時也算：按 Esc 放開後等著「下一次按鍵就鎖回去」的，回到桌面打字時不可以真的鎖
    const wait = this.release.wait({ reason: this.reason, full: !!this.o.full?.(), held: this.mouseBtns.held.size > 0 }, performance.now());
    if (wait < 0 || (!this.locked && !this.relock)) return;
    if (wait > 0) {
      this.releaseTimer = setTimeout(() => this.checkRelease(), wait);
      return;
    }
    if (this.locked) this.o.note?.('mouse released, the host cursor is back');
    this.unlock();
  }

  /** 程式要放開（畫面上出現要點的東西）；下次點畫面會再鎖回去 */
  unlock() {
    this.relock = false;
    clearTimeout(this.retryTimer);
    if (!this.locked) return;
    this.unlocking = true;
    document.exitPointerLock();
  }

  dispose() {
    this.releaseAll();
    this.abort.abort();
    this.unlock();
    clearTimeout(this.releaseTimer);
  }

  releaseAll() {
    clearTimeout(this.soon);
    this.soon = 0;
    this.touches.clear();
    this.moved.clear();
    this.mouseBtns.reset();
    this.mouse = null;
    this.rel.x = this.rel.y = 0;
    this.absPending = null;
    this.absPos = this.knownPos ? { ...this.knownPos } : null; // 還沒送的累積丟掉，位置回到最後送出的那一處
    this.pad.reset();
    this.keys.reset();
    this.onReset?.();
    this.send(packReleaseAll());
  }

  #norm(e, slack) {
    const v = this.o.video();
    const c = contentRect(this.el.getBoundingClientRect(), v.w, v.h, v.fill);
    const x = (e.clientX - c.x) / c.w;
    const y = (e.clientY - c.y) / c.h;
    // 手指很粗，離邊緣一點點仍算點在邊上；明顯點在黑邊的不送
    if (slack !== undefined) {
      const mx = slack / c.w;
      const my = slack / c.h;
      if (x < -mx || x > 1 + mx || y < -my || y > 1 + my) return null;
    }
    return { x: clamp01(x), y: clamp01(y), scale: v.w ? v.w / c.w : 1 };
  }

  #down(e) {
    // 滑鼠的不可以取消：取消之後瀏覽器連 mousedown／mouseup 都不給，同時按的第二顆就收不到。預設動作在 mousedown 取消
    if (e.pointerType !== 'mouse') e.preventDefault();
    this.o.onActivity?.();
    if (e.pointerType === 'mouse') {
      this.#reconcile(e);
      this.#press(e, mouseButton(e));
      const why = this.o.wantLock?.() || '';
      if (!this.locked && clickLocks(why, this.free)) this.lock(why);
      return;
    }
    this.mouseBtns.touch();
    try {
      this.el.setPointerCapture(e.pointerId);
    } catch {
      // 手指已經離開
    }
    const n = this.#norm(e, 24);
    if (this.o.mode() === 'pad') {
      this.pad.scale = Math.max(1, this.#norm(e).scale);
      this.pad.down(e.pointerId, e.clientX, e.clientY, e.timeStamp);
      return;
    }
    if (!n) return;
    const used = new Set([...this.touches.values()].map((t) => t.id));
    let id = 0;
    while (used.has(id)) id++;
    if (id > 9) return;
    const t = { id, x: n.x, y: n.y, p: e.pressure || 0.5 };
    this.touches.set(e.pointerId, t);
    this.send(packTouch(TOUCH.DOWN, id, t.x, t.y, t.p));
  }

  #move(e) {
    if (e.pointerType === 'mouse') {
      if (!this.rawSeen) this.follow(e);
      this.rawSeen = false;
      this.#reconcile(e);
      return;
    }
    this.mouseBtns.touch();
    if (this.pad.pts.has(e.pointerId)) {
      this.pad.move(e.pointerId, e.clientX, e.clientY, e.timeStamp);
      return;
    }
    const t = this.touches.get(e.pointerId);
    if (!t) return;
    const n = this.#norm(e);
    t.x = n.x;
    t.y = n.y;
    t.p = e.pressure || 0.5;
    this.moved.add(t);
    this.#schedule();
  }

  /** 滑鼠移到哪裡。畫面上蓋著的按鈕也會轉過來，游標經過時主機那邊才不會停住 */
  follow(e) {
    this.#track(e);
    this.#schedule();
  }

  #track(e) {
    if (this.locked) {
      // 拿不到不加速位移、游標又顯示時改累積絕對位置：送絕對位置就不會被主機再加速一次，速度等於本機桌面
      if (absMoveReady({ locked: true, plain: this.plainLock, cursor: this.cursor, pos: this.absPos })) {
        const v = this.o.video();
        const c = contentRect(this.el.getBoundingClientRect(), v.w, v.h, v.fill);
        if (c.w && c.h) {
          this.absPos = absStep(this.absPos, e.movementX, e.movementY, c);
          this.absPending = { ...this.absPos };
          return;
        }
      }
      this.rel.x += e.movementX;
      this.rel.y += e.movementY;
      // 送過相對位移之後就不知道主機游標在哪裡，等下一次沒鎖定的移動或點擊給位置。只是藏了一下、滑鼠沒動的（打字時）位置還算數
      if (e.movementX || e.movementY) this.absPos = this.knownPos = null;
    } else {
      this.mouse = { clientX: e.clientX, clientY: e.clientY }; // 送的時候才換算，這裡一秒可能來一千次
    }
  }

  /**
   * §REVIEW-1224 P10-3：pointermove 要等到下一次螢幕更新才給（60 Hz 連排隊平均晚 11 ms），這個是滑鼠一動就給。先到先送，之後一小段
   * 時間內的併成一則。同一段移動之後還會有 pointermove，那時只看按鍵。沒有這個事件、或它沒有帶位移的瀏覽器照舊用 pointermove。
   */
  #raw(e) {
    if (e.pointerType !== 'mouse' || (this.locked && !e.movementX && !e.movementY)) return;
    this.rawSeen = true;
    this.#track(e);
    this.#reconcile(e); // 鎖定時不會有變更；沒鎖定時在這裡先補放開，後面的 pointermove 對同一顆不會重複送
    const wait = this.sentAt + (this.o.gap?.() ?? MOVE_GAP_MS) - performance.now();
    if (wait <= 0) this.#flush();
    else this.soon ||= setTimeout(() => this.#flush(), wait);
  }

  #up(e, cancelled) {
    if (e.pointerType === 'mouse') {
      if (cancelled) this.#releaseButtons();
      else this.#release(e, mouseButton(e));
      return;
    }
    this.mouseBtns.touch();
    if (this.pad.pts.has(e.pointerId)) {
      this.pad.up(e.pointerId, e.clientX, e.clientY, e.timeStamp, cancelled);
      return;
    }
    const t = this.touches.get(e.pointerId);
    if (!t) return;
    this.#flush();
    this.touches.delete(e.pointerId);
    this.send(packTouch(cancelled ? TOUCH.CANCEL : TOUCH.UP, t.id, t.x, t.y, 0));
  }

  #schedule() {
    if (!this.raf) this.raf = requestAnimationFrame(() => this.#flush());
  }

  #flush() {
    cancelAnimationFrame(this.raf);
    clearTimeout(this.soon);
    this.raf = this.soon = 0;
    // 觸控的移動與放開走同一條保序的通道：晚到的移動會讓主機以為手指又按下去
    for (const t of this.moved) this.send(packTouch(TOUCH.MOVE, t.id, t.x, t.y, t.p));
    this.moved.clear();
    const dx = Math.trunc(this.rel.x);
    const dy = Math.trunc(this.rel.y);
    if (dx || dy) {
      this.rel.x -= dx;
      this.rel.y -= dy;
      this.send(packMoveRel(dx, dy), true);
      this.sentAt = performance.now();
    }
    if (this.absPending) {
      const p = this.absPending;
      this.absPending = null;
      this.send(packMoveAbs(p.x, p.y), true);
      this.sentAt = performance.now();
      this.knownPos = { ...p };
    }
    if (this.mouse) {
      const n = this.#norm(this.mouse);
      this.send(packMoveAbs(n.x, n.y), true);
      this.sentAt = performance.now();
      this.knownPos = { x: n.x, y: n.y };
    }
    this.mouse = null;
  }

  /**
   * 移動事件對一次按鍵（只在沒鎖定時算數，見 MouseButtons.move）。已經按著一顆時再按別的只會有 mousedown，
   * 所以按下的準確來源是 #mouseEvent，pointerdown／up 保留鎖定與 capture 的行為，同一顆在 MouseButtons 就擋下重複。
   */
  #reconcile(e) {
    for (const [b, down] of this.mouseBtns.move(e.buttons || 0, this.locked, mouseButton(e))) this.#sendButton(e, b, down);
  }

  #press(e, b) {
    if (!this.mouseBtns.press(b)) return false;
    this.#sendButton(e, b, true);
    return true;
  }

  #release(e, b) {
    if (!this.mouseBtns.release(b)) return false;
    this.#sendButton(e, b, false);
    this.#reconcile(e); // 沒鎖定時 buttons 說還有別顆沒按著就一併補放開；鎖定時這裡什麼都不做
    return true;
  }

  /** mousedown／mouseup：多鍵同按時每一顆都有，畫布外放開的 mouseup 在 window 上也接。觸控補送的相容事件略過 */
  #mouseEvent(e, down) {
    if (this.mouseBtns.compat(e)) return;
    if (!down) {
      this.#release(e, mouseButton(e));
      return;
    }
    e.preventDefault();
    const b = mouseButton(e);
    const was = b && this.mouseBtns.held.has(b);
    this.#reconcile(e);
    this.#press(e, b);
    if (b && !was && this.mouseBtns.held.has(b)) this.o.onActivity?.();
  }

  #sendButton(e, b, down) {
    if (down && e.pointerId !== undefined) {
      try {
        this.el.setPointerCapture(e.pointerId);
      } catch {
        // 不影響按鍵本身
      }
    }
    this.#flush();
    if (!this.locked) {
      // 位置走不保序的通道，點擊走保序的，兩者可能對調；點之前在同一條再送一次位置
      const n = this.#norm(e);
      this.send(packMoveAbs(n.x, n.y));
      this.knownPos = { x: n.x, y: n.y };
    } else if (absMoveReady({ locked: true, plain: this.plainLock, cursor: this.cursor, pos: this.absPos })) {
      this.send(packMoveAbs(this.absPos.x, this.absPos.y));
    }
    this.send(packButton(b, down));
  }

  #releaseButtons() {
    for (const [b] of this.mouseBtns.releaseAll()) this.send(packButton(b, false));
  }

  #wheel(e) {
    e.preventDefault();
    const k = wheelScale(e);
    this.wheel.y -= e.deltaY * k;
    this.wheel.x += e.deltaX * k;
    const y = Math.trunc(this.wheel.y);
    const x = Math.trunc(this.wheel.x);
    if (!x && !y) return;
    this.wheel.y -= y;
    this.wheel.x -= x;
    this.send(packWheel(y, x));
  }

  #key(e, down) {
    if (down && this.o.blocked()) return;
    // 輸入法組字中的按鍵不是要給主機的
    if (e.isComposing || e.keyCode === 229) return;
    if (down && codeToVk(e.code)) e.preventDefault();
    if (e.code === 'Escape') {
      this.escAt = performance.now();
      clearTimeout(this.retryTimer);
    }
    // 跟桌面版一樣的快速鍵：放開或鎖住滑鼠
    if (down && e.code === 'KeyZ' && e.ctrlKey && e.altKey && e.shiftKey) {
      if (e.repeat) return;
      this.releaseAll();
      if (this.locked) {
        this.unlock();
        this.free = true;
      } else this.lock();
      this.o.onLock?.();
      return;
    }
    if (down && this.o.shortcut?.(e)) {
      e.preventDefault();
      this.releaseAll();
      return;
    }
    // Esc 不算使用者手勢，而且那一下多半就是要關選單
    const why = down && this.relock && e.code !== 'Escape' ? this.o.wantLock?.() : '';
    if (why) {
      this.lock(why).then(() => {
        this.relock = !this.locked && !this.free;
      });
    }
    this.keys.hardware(e, down);
  }
}
