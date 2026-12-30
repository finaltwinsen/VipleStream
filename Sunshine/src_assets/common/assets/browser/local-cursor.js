// §CLIENT-CURSOR：用瀏覽器自己的指標顯示主機游標（影像裡不畫）。
//
// 主機（經閘道）送來游標形狀（cshape）與狀態（cstate）；頁面把形狀畫成 PNG、設去影像元素的
// CSS cursor，圖片 decode 完成才送 cdraw off:true，請主機停止在影像裡畫。跟桌面端
// （moonlight-qt 的 clientcursor.h）同一條規則，只是顯示的機制換成 CSS：
// 不鎖滑鼠、狀態 FREE、有形狀三個條件全成立才用本機指標，其餘時間影像照畫。
// 鎖住滑鼠時維持既有的行為（相對移動、影像裡的游標，送 off:false；CSS 不動）——
// 既有的「主機藏游標就自動鎖」（input.js 的 cursor 狀態）完全不受影響，這支只管 cstate/cshape。
//
// 純規則在這裡（cursorCssSize、pointerKind、遲滯），tests/test_local_cursor.mjs 用假的 DOM 測。

import { contentRect } from './input.js';

/** 觸控與滑鼠交替時，換有效指標種類要等這麼久（瀏覽器會在觸控後補送滑鼠事件，馬上切會來回抖） */
export const HYSTERESIS_MS = 300;
/** 跟協定一致：形狀最多留最近這麼多個（ClientCursor.h 的 VIPLE_CC_CACHE） */
export const CACHE_MAX = 16;
/** CSS 游標的尺寸夾在這個範圍（CSS 像素）：太大礙眼、太小看不見 */
export const MIN_CSS = 16;
export const MAX_CSS = 128;

/** 這台裝置有沒有精準指標（滑鼠／觸控板）；沒有就不協商、整場照舊（start 的 clientCursor） */
export function finePointer(match = globalThis.matchMedia) {
  try {
    return !!match?.('(any-pointer: fine)')?.matches;
  } catch {
    return false;
  }
}

/** pointerType 分成兩類：精準的（mouse、pen）與觸控；不認得的回 null（不影響判斷） */
export const pointerKind = (type) => (type === 'touch' ? 'touch' : type === 'mouse' || type === 'pen' ? 'precise' : null);

/** base64 → 位元組（cshape 的 rgba） */
export function base64Bytes(b64) {
  const s = atob(b64);
  const out = new Uint8Array(s.length);
  for (let i = 0; i < s.length; i++) out[i] = s.charCodeAt(i);
  return out;
}

const clamp = (v, lo, hi) => Math.min(hi, Math.max(lo, v));

/**
 * CSS 游標大小：形狀像素 ×（畫面內容顯示大小 ÷ 主機螢幕大小，寬高取小的比例），與桌面端 scaledSize 同一條。
 * 長邊夾在 MIN_CSS～MAX_CSS，熱點跟著縮並夾進圖案範圍。主機螢幕不知道（0）時 scale 退回 1。
 */
export function cursorCssSize({ shapeW, shapeH, hotX, hotY, contentW, contentH, hostW, hostH }) {
  const scale = contentW > 0 && contentH > 0 && hostW > 0 && hostH > 0 ? Math.min(contentW / hostW, contentH / hostH) : 1;
  // 長邊夾在範圍內，兩邊與熱點用同一個比例：各夾各的會變形，熱點也會離開箭頭尖端
  const long = Math.max(shapeW, shapeH, 1);
  const k = clamp(long * scale, MIN_CSS, MAX_CSS) / long;
  const w = Math.max(1, Math.round(shapeW * k));
  const h = Math.max(1, Math.round(shapeH * k));
  return {
    w,
    h,
    hx: clamp(Math.round((hotX || 0) * k), 0, w - 1),
    hy: clamp(Math.round((hotY || 0) * k), 0, h - 1),
  };
}

/** CSS cursor 值：有高解析度那張時用 image-set 讓瀏覽器照 DPR 選，否則就用 1x 那一張 */
export function cursorCss(urls, dpr, hx, hy) {
  const q = (u) => `url("${u}")`;
  if (urls.length > 1 && dpr > 1) {
    const r = Math.round(dpr * 100) / 100;
    return `image-set(${q(urls[0])} 1x, ${q(urls[1])} ${r}x) ${hx} ${hy}, default`;
  }
  return `${q(urls[0])} ${hx} ${hy}, default`;
}

export class LocalCursor {
  /**
   * @param {HTMLElement} el 影像元素（surface），CSS cursor 設在它上面
   * @param {object} o send: 送 JSON 給閘道；note: 頁面紀錄；locked: 是否鎖住滑鼠；
   *          video: () => {w, h, fill} 畫面大小（算內容範圍與主機螢幕的退回值）；
   *          fine: 這台裝置有精準指標（協商的前提，預設查 matchMedia）；
   *          dpr／makeCanvas／makeImage／supportsImageSet／now 只給測試注入，預設用瀏覽器的
   */
  constructor(el, o = {}) {
    this.el = el;
    this.send = o.send || (() => {});
    this.note = o.note || (() => {});
    this.lockedFn = o.locked || (() => globalThis.document?.pointerLockElement === el);
    this.videoFn = o.video || (() => ({ w: 0, h: 0, fill: false }));
    this.fine = o.fine ?? finePointer();
    this.dprFn = o.dpr || (() => globalThis.devicePixelRatio || 1);
    this.makeCanvas = o.makeCanvas || (() => document.createElement('canvas'));
    this.makeImage = o.makeImage || (() => new Image());
    this.supportsImageSetFn = o.supportsImageSet || (() => {
      try {
        return !!globalThis.CSS?.supports?.('cursor', 'image-set(url(x) 1x) 0 0, default');
      } catch {
        return false;
      }
    });
    this.nowFn = o.now || (() => performance.now());

    this.shapes = new Map(); // id → {id, w, h, hx, hy, rgba}，最近用過的在最後面（上限 CACHE_MAX）
    this.state = null; // 最新 cstate {s, id, dw, dh}
    this.effective = 'precise'; // 有效指標種類：精準或 touch；切換要先連續出現 HYSTERESIS_MS
    this.candidate = null;
    this.candidateAt = 0;
    this.pointerTimer = 0;
    this.sentOff = null; // 上次送出的 cdraw off 值（true＝本機指標開著）；null＝還沒送過（主機照畫）
    this.appliedKey = null; // CSS 已經套用同形狀同大小的識別，換了就重新 decode
    this.gen = 0; // 非同步套用期間條件變了就加一，先到的那次作廢
    this.switches = 0;
    this.lastLogAt = -1e9;
    this.disposed = false;

    this.onPointer = (e) => {
      const kind = pointerKind(e?.pointerType);
      if (kind) this.#notePointer(kind);
    };
    this.onLockChange = () => this.#evaluate();
    this.onResize = () => this.#evaluate();
    for (const t of ['pointerdown', 'pointermove', 'pointerup', 'pointercancel']) {
      el.addEventListener?.(t, this.onPointer);
    }
    globalThis.document?.addEventListener?.('pointerlockchange', this.onLockChange);
    globalThis.window?.addEventListener?.('resize', this.onResize);
  }

  /** 本機指標現在開著嗎（已送 off:true） */
  get on() {
    return this.sentOff === true;
  }

  /** 收到閘道的 cshape；格式不對就略過（不影響原來的流程）。形狀只在這裡整張換，送到一半沒有這個問題（閘道組好才送） */
  shape(m) {
    if (!m || !Number.isInteger(m.id) || m.id < 1 || m.id > 65535 ||
        !Number.isInteger(m.w) || !Number.isInteger(m.h) || m.w < 1 || m.h < 1 || m.w > 128 || m.h > 128 ||
        !Number.isInteger(m.hx) || !Number.isInteger(m.hy) || m.hx < 0 || m.hy < 0 || m.hx >= m.w || m.hy >= m.h ||
        typeof m.rgba !== 'string') {
      return;
    }
    let rgba;
    try {
      rgba = base64Bytes(m.rgba);
    } catch {
      return;
    }
    if (rgba.length !== m.w * m.h * 4) return;
    this.shapes.delete(m.id);
    this.shapes.set(m.id, { id: m.id, w: m.w, h: m.h, hx: m.hx, hy: m.hy, rgba: new Uint8ClampedArray(rgba) });
    while (this.shapes.size > CACHE_MAX) this.shapes.delete(this.shapes.keys().next().value);
    this.#evaluate();
  }

  /**
   * 閘道把這一頁接上串流了（第一次、重新連上、主機場次重開）：從頭來。
   * 閘道在斷開時已經請主機照畫，這裡還記著「不畫」就不會再送，畫面上會有兩個游標；
   * 主機場次重開後形狀編號從 1 重來，舊的圖案也不能沿用。
   */
  reset() {
    this.gen++;
    this.shapes.clear();
    this.state = null;
    this.sentOff = null;
    if (this.appliedKey && this.el.style) this.el.style.cursor = '';
    this.appliedKey = null;
  }

  /** 收到閘道的 cstate；引用到的形狀算用過一次（跟協定的快取規則相同） */
  setState(m) {
    if (!m || !['free', 'hidden', 'captured', 'unknown'].includes(m.s) ||
        !Number.isInteger(m.id) || m.id < 0 || m.id > 65535) {
      return;
    }
    const dw = Number.isInteger(m.dw) && m.dw > 0 ? m.dw : 0;
    const dh = Number.isInteger(m.dh) && m.dh > 0 ? m.dh : 0;
    this.state = { s: m.s, id: m.id, dw, dh };
    const shape = this.shapes.get(m.id);
    if (shape) {
      this.shapes.delete(m.id);
      this.shapes.set(m.id, shape);
    }
    this.#evaluate();
  }

  /** 大小或 DPR 變了（視窗重畫、全螢幕切換）：重新評估，尺寸不同會重新產生圖案 */
  refresh() {
    this.#evaluate();
  }

  dispose() {
    this.disposed = true;
    this.gen++;
    clearTimeout(this.pointerTimer);
    for (const t of ['pointerdown', 'pointermove', 'pointerup', 'pointercancel']) {
      this.el.removeEventListener?.(t, this.onPointer);
    }
    globalThis.document?.removeEventListener?.('pointerlockchange', this.onLockChange);
    globalThis.window?.removeEventListener?.('resize', this.onResize);
    if (this.appliedKey && this.el.style) {
      this.el.style.cursor = '';
      this.appliedKey = null;
    }
  }

  /** 最近一次 pointerType 的種類（含遲滯）：連續出現滿 HYSTERESIS_MS 才換有效種類 */
  #notePointer(kind) {
    if (this.disposed) return;
    const now = this.nowFn();
    if (kind === this.effective) {
      this.candidate = null;
      clearTimeout(this.pointerTimer);
      this.pointerTimer = 0;
      return;
    }
    if (kind !== this.candidate) {
      this.candidate = kind;
      this.candidateAt = now;
    }
    clearTimeout(this.pointerTimer);
    const wait = Math.max(0, HYSTERESIS_MS - (now - this.candidateAt));
    this.pointerTimer = setTimeout(() => {
      this.pointerTimer = 0;
      if (this.candidate && this.nowFn() - this.candidateAt >= HYSTERESIS_MS) {
        this.effective = this.candidate;
        this.candidate = null;
        this.#evaluate();
      }
    }, wait);
  }

  /** 全部條件：有協商（精準指標裝置）、狀態 FREE、形狀齊全、沒鎖滑鼠、有效指標不是觸控 */
  #wantLocal() {
    return !this.disposed && this.fine && this.state?.s === 'free' && this.state.id > 0 &&
      this.shapes.has(this.state.id) && !this.lockedFn() && this.effective === 'precise';
  }

  #evaluate() {
    if (this.#wantLocal()) void this.#apply();
    else this.#off();
  }

  #off() {
    this.gen++; // 先到的非同步套用作廢
    if (this.sentOff === true) this.#sendDraw(false);
    // 鎖住時 CSS 不動（維持原本的行為，鎖定中瀏覽器也看不到指標）；沒鎖就清掉，免得本機與主機各畫一個
    if (!this.lockedFn() && this.appliedKey && this.el.style) {
      this.el.style.cursor = '';
      this.appliedKey = null;
    }
  }

  async #apply() {
    const shape = this.shapes.get(this.state.id);
    if (!shape) return;
    const size = this.#cssSize(shape);
    const key = [shape.id, size.w, size.h, size.hx, size.hy].join(':');
    if (this.appliedKey === key) {
      this.#sendDraw(true); // 圖案還在（例如鎖住又放開）：不用重新 decode，直接告訴主機不要畫
      return;
    }
    const gen = ++this.gen;
    let built;
    try {
      built = this.#buildCss(shape, size);
    } catch {
      return; // 建不出圖案就留著主機畫的，下次條件再評估時再試
    }
    try {
      for (const url of built.urls) await this.#decode(url);
    } catch {
      return; // decode 失敗：不套用、也不送 off:true
    }
    if (gen !== this.gen || this.disposed || !this.#wantLocal()) return;
    if (!this.el.style) return;
    this.el.style.cursor = built.css;
    this.appliedKey = key;
    this.#sendDraw(true);
  }

  #buildCss(shape, size) {
    const pngAt = (w, h) => {
      const src = this.makeCanvas();
      src.width = shape.w;
      src.height = shape.h;
      src.getContext('2d').putImageData(new ImageData(shape.rgba, shape.w, shape.h), 0, 0);
      const dst = this.makeCanvas();
      dst.width = w;
      dst.height = h;
      dst.getContext('2d').drawImage(src, 0, 0, w, h);
      return dst.toDataURL('image/png');
    };
    const dpr = this.dprFn() || 1;
    const urls = [pngAt(size.w, size.h)];
    if (dpr > 1 && this.supportsImageSetFn()) {
      urls.push(pngAt(Math.max(size.w, Math.round(size.w * dpr)), Math.max(size.h, Math.round(size.h * dpr))));
    }
    return { urls, css: cursorCss(urls, dpr, size.hx, size.hy) };
  }

  async #decode(url) {
    const img = this.makeImage();
    img.src = url;
    if (typeof img.decode === 'function') {
      await img.decode();
      return;
    }
    await new Promise((ok, bad) => {
      img.onload = ok;
      img.onerror = bad;
    });
  }

  #cssSize(shape) {
    const v = this.videoFn();
    let rect = { left: 0, top: 0, width: 0, height: 0 };
    try {
      rect = this.el.getBoundingClientRect?.() || rect;
    } catch {
      // 量不到就用形狀原大小（scale 退回 1）
    }
    const content = contentRect(rect, v.w, v.h, v.fill);
    return cursorCssSize({
      shapeW: shape.w, shapeH: shape.h, hotX: shape.hx, hotY: shape.hy,
      contentW: content.w, contentH: content.h,
      hostW: this.state.dw || v.w || 0, hostH: this.state.dh || v.h || 0,
    });
  }

  /** local=true 是本機指標開著，對應線上的 off:true（影像裡不要畫） */
  #sendDraw(local) {
    const off = local;
    if (this.sentOff === off) return;
    this.sentOff = off;
    this.switches++;
    const now = this.nowFn();
    if (this.switches === 1 || now - this.lastLogAt >= 10000) {
      this.lastLogAt = now;
      this.note(`cursor local ${local ? 'on' : 'off'} (${this.switches})`);
    }
    this.send({ t: 'cdraw', off });
  }
}
