// 畫面上的按鍵列。車機的螢幕鍵盤沒有 Esc、方向鍵這些，而且會蓋住畫面。

import { icon, h } from './ui.js';
import { MOD } from './protocol.js';

/** 按鍵列要捲動時，按下去等這麼久、沒有滑開這麼遠才算按 */
const SCROLL_WAIT_MS = 120;
const SCROLL_SLOP = 8;

const K = { esc: 0x1b, tab: 0x09, enter: 0x0d, back: 0x08, del: 0x2e, space: 0x20, win: 0x5b, alt: 0xa4, ctrl: 0xa2, shift: 0xa0 };

const MAIN = [
  { l: 'Esc', k: K.esc }, { l: 'Tab', k: K.tab },
  { l: 'Shift', m: MOD.SHIFT, k: K.shift }, { l: 'Ctrl', m: MOD.CTRL, k: K.ctrl }, { l: 'Alt', m: MOD.ALT, k: K.alt },
  { l: 'Win', k: K.win },
  { l: 'Alt+Tab', c: [K.alt, K.tab] },
  { i: 'left', a: '←', k: 0x25 }, { i: 'up', a: '↑', k: 0x26 }, { i: 'down', a: '↓', k: 0x28 }, { i: 'right', a: '→', k: 0x27 },
  { l: 'Space', k: K.space, w: 1 }, { i: 'backspace', a: 'Backspace', k: K.back }, { l: 'Enter', k: K.enter, w: 1 },
];
const MORE = [
  ...Array.from({ length: 12 }, (_, i) => ({ l: 'F' + (i + 1), k: 0x70 + i })),
  { l: 'Home', k: 0x24 }, { l: 'End', k: 0x23 }, { l: 'PgUp', k: 0x21 }, { l: 'PgDn', k: 0x22 }, { l: 'Ins', k: 0x2d }, { l: 'Del', k: K.del },
  { l: 'Ctrl+C', c: [K.ctrl, 0x43] }, { l: 'Ctrl+V', c: [K.ctrl, 0x56] }, { l: 'Ctrl+Z', c: [K.ctrl, 0x5a] },
  { l: 'Alt+F4', c: [K.alt, 0x73] }, { l: 'Win+D', c: [K.win, 0x44] },
];
export const LETTERS = ['1234567890', 'QWERTYUIOP', 'ASDFGHJKL', 'ZXCVBNM'].map((r) =>
  [...r].map((c) => ({ l: c, k: c.charCodeAt(0) })));

/** @param {import('./input.js').Keys} keys */
export function buildKeybar(keys, { letters = false, expanded = false } = {}) {
  const sticky = new Map();

  const clearSticky = () => {
    keys.sticky = 0;
    for (const [d, b] of sticky) {
      keys.release(d.k);
      b.setAttribute('aria-pressed', 'false');
    }
    sticky.clear();
  };

  const make = (d) => {
    const b = h(`button.key${d.w ? '.wide' : ''}${d.l?.length > 5 ? '.long' : ''}`, { type: 'button', 'aria-label': d.a || d.l }, d.i ? icon(d.i) : d.l);
    if (d.m) {
      // 修飾鍵點一下鎖住，按完下一個鍵自動放開；手指沒辦法同時按住兩顆
      b.setAttribute('aria-pressed', 'false');
      b.addEventListener('click', () => {
        if (sticky.has(d)) {
          sticky.delete(d);
          keys.sticky &= ~d.m;
          keys.release(d.k);
          b.setAttribute('aria-pressed', 'false');
        } else {
          sticky.set(d, b);
          keys.sticky |= d.m;
          keys.press(d.k);
          b.setAttribute('aria-pressed', 'true');
        }
      });
      return b;
    }
    if (d.c) {
      b.addEventListener('click', () => {
        keys.combo(d.c);
        setTimeout(clearSticky, 60);
      });
      return b;
    }
    let held = false;
    let wait = 0;
    let from = null;
    const down = () => {
      clearTimeout(wait);
      wait = 0;
      if (!b.isConnected) return; // 等的時候按鍵列收掉了
      held = true;
      b.classList.add('down');
      keys.press(d.k);
    };
    const up = () => {
      if (!held) return;
      held = false;
      b.classList.remove('down');
      keys.release(d.k);
      if (sticky.size) clearSticky();
    };
    b.addEventListener('pointerdown', (e) => {
      e.preventDefault();
      b.setPointerCapture(e.pointerId);
      // 可以捲動時，手指放下去可能是要捲：等一下，沒有滑開才算按
      if (e.pointerType === 'mouse' || !root.classList.contains('scrolls')) {
        down();
        return;
      }
      from = e;
      clearTimeout(wait);
      wait = setTimeout(down, SCROLL_WAIT_MS);
    });
    const dropWait = () => {
      clearTimeout(wait);
      wait = 0;
    };
    b.addEventListener('pointermove', (e) => {
      if (wait && Math.hypot(e.clientX - from.clientX, e.clientY - from.clientY) > SCROLL_SLOP) dropWait();
    });
    b.addEventListener('pointerup', () => {
      if (wait) {
        down();
        setTimeout(up, 40);
      } else up();
    });
    b.addEventListener('pointercancel', () => {
      dropWait();
      up();
    });
    b.addEventListener('contextmenu', (e) => e.preventDefault());
    return b;
  };

  const more = h('div.keys.more', { hidden: !expanded }, MORE.map(make));
  const tog = h('button.key.fn', {
    type: 'button', 'aria-expanded': String(expanded), 'aria-label': 'F1–F12',
    onclick: () => {
      more.hidden = !more.hidden;
      tog.setAttribute('aria-expanded', String(!more.hidden));
    },
  }, 'Fn');
  const root = h('div.keybar', null,
    more,
    letters ? h('div.letters', null, LETTERS.map((r) => h('div.keys', null, r.map(make)))) : null,
    h('div.keys', null, tog, MAIN.map(make)));
  // 高度跟著螢幕與展開變；聲音按鈕與把手要讓開（style.css 的 --kb）
  new ResizeObserver(() => {
    root.classList.toggle('scrolls', root.scrollHeight > root.clientHeight + 1);
    root.closest('.stream')?.style.setProperty('--kb', root.offsetHeight + 'px');
  }).observe(root);
  root.clearSticky = () => {
    for (const b of sticky.values()) b.setAttribute('aria-pressed', 'false');
    sticky.clear();
  };
  return root;
}

/**
 * 文字輸入列。放在畫面上緣：車機的螢幕鍵盤從下面蓋上來，而且頁面不會知道。
 * onSend 傳回有沒有送出去，沒有的話字留著。要跟著按 Enter 時把換行併進同一則文字（閘道會轉成 Enter 鍵），分開送的話兩則可能走不同的路而顛倒。
 */
export function buildTextbar({ t, onSend, onEnter, onClose }) {
  const input = h('input', {
    type: 'text', maxLength: 999, // 協定上限 1000 字元，留一個給換行
    placeholder: t('textHint'), autocomplete: 'off', enterKeyHint: 'send', 'aria-label': t('textHint'),
  });
  input.setAttribute('autocapitalize', 'off');
  input.setAttribute('spellcheck', 'false');
  const enter = h('button.key', { type: 'button', 'aria-label': t('textEnter'), 'aria-pressed': 'false' }, '+ Enter');
  enter.addEventListener('click', () => enter.setAttribute('aria-pressed', String(enter.getAttribute('aria-pressed') !== 'true')));
  const form = h('form.textbar', {
    onsubmit: (e) => {
      e.preventDefault();
      const s = input.value;
      if (!s) onEnter();
      else if (onSend(enter.getAttribute('aria-pressed') === 'true' ? s + '\n' : s)) input.value = '';
    },
  }, input, enter, h('button.btn.primary', { type: 'submit' }, t('textSend')),
  h('button.iconbtn', { type: 'button', 'aria-label': t('close'), onclick: onClose }, icon('close')));
  form.focusInput = () => input.focus();
  return form;
}
