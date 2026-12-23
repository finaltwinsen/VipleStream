// 觸控、滑鼠、實體鍵盤 → 線路格式。

import {
  MOD, MOUSE, TOUCH, codeToVk, packButton, packKey, packMoveAbs, packMoveRel, packReleaseAll, packTouch, packWheel,
} from './protocol.js';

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

const clamp01 = (v) => (v < 0 ? 0 : v > 1 ? 1 : v);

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
    this.raf = 0;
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
    if (!this.raf) this.raf = requestAnimationFrame(() => this.flush());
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
    cancelAnimationFrame(this.raf);
    this.raf = 0;
    const dx = Math.trunc(this.dx);
    const dy = Math.trunc(this.dy);
    if (dx || dy) {
      this.dx -= dx;
      this.dy -= dy;
      this.send(packMoveRel(dx, dy), true);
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
    if (!this.raf) this.raf = requestAnimationFrame(() => this.flush());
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
    this.pts.clear();
    this.held.clear();
    this.dragging = false;
    this.dx = this.dy = this.sx = this.sy = 0;
  }
}

const APPLE = /Mac/.test(globalThis.navigator?.userAgent ?? ''); // 含 iPad、iPhone 接實體鍵盤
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
   *          mode: () => string, onActivity?: () => void, blocked: () => boolean}} o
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
    this.mouse = null;
    this.buttons = new Set();
    this.rel = { x: 0, y: 0 };
    this.wheel = { x: 0, y: 0 };
    this.abort = new AbortController();
    this.#listen();
  }

  #listen() {
    const { el } = this;
    const s = this.abort.signal;
    const on = (t, n, f, opt) => t.addEventListener(n, f, { signal: s, ...opt });
    on(el, 'pointerdown', (e) => this.#down(e));
    on(el, 'pointermove', (e) => this.#move(e));
    on(el, 'pointerup', (e) => this.#up(e, false));
    on(el, 'pointercancel', (e) => this.#up(e, true));
    on(el, 'contextmenu', (e) => e.preventDefault());
    on(el, 'wheel', (e) => this.#wheel(e), { passive: false });
    on(window, 'keydown', (e) => this.#key(e, true));
    on(window, 'keyup', (e) => this.#key(e, false));
    on(window, 'blur', () => this.releaseAll());
    on(document, 'visibilitychange', () => {
      if (document.hidden) this.releaseAll();
    });
    on(document, 'pointerlockchange', () => {
      if (document.pointerLockElement !== el) this.#releaseButtons();
    });
  }

  dispose() {
    this.releaseAll();
    this.abort.abort();
    if (document.pointerLockElement === this.el) document.exitPointerLock();
  }

  releaseAll() {
    this.touches.clear();
    this.moved.clear();
    this.buttons.clear();
    this.mouse = null;
    this.rel.x = this.rel.y = 0;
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
    e.preventDefault();
    this.o.onActivity?.();
    if (e.pointerType === 'mouse') {
      this.#mouseButton(e, true);
      return;
    }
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
      if (document.pointerLockElement === this.el) {
        this.rel.x += e.movementX;
        this.rel.y += e.movementY;
      } else {
        this.mouse = this.#norm(e);
      }
      this.#schedule();
      return;
    }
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

  #up(e, cancelled) {
    if (e.pointerType === 'mouse') {
      if (cancelled) this.#releaseButtons();
      else this.#mouseButton(e, false);
      return;
    }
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
    this.raf = 0;
    // 觸控的移動與放開走同一條保序的通道：晚到的移動會讓主機以為手指又按下去
    for (const t of this.moved) this.send(packTouch(TOUCH.MOVE, t.id, t.x, t.y, t.p));
    this.moved.clear();
    const dx = Math.trunc(this.rel.x);
    const dy = Math.trunc(this.rel.y);
    if (dx || dy) {
      this.rel.x -= dx;
      this.rel.y -= dy;
      this.send(packMoveRel(dx, dy), true);
    }
    if (this.mouse) this.send(packMoveAbs(this.mouse.x, this.mouse.y), true);
    this.mouse = null;
  }

  #mouseButton(e, down) {
    const b = mouseButton(e);
    if (!b || down === this.buttons.has(b)) return;
    if (down) {
      this.buttons.add(b);
      try {
        this.el.setPointerCapture(e.pointerId);
      } catch {
        // 不影響按鍵本身
      }
    } else this.buttons.delete(b);
    this.#flush();
    if (document.pointerLockElement !== this.el) {
      // 位置走不保序的通道，點擊走保序的，兩者可能對調；點之前在同一條再送一次位置
      const n = this.#norm(e);
      this.send(packMoveAbs(n.x, n.y));
    }
    this.send(packButton(b, down));
  }

  #releaseButtons() {
    for (const b of this.buttons) this.send(packButton(b, false));
    this.buttons.clear();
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
    this.keys.hardware(e, down);
  }
}
