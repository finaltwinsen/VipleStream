// 小型 DOM 工具：建立元素、圖示、對話框、提示。

import { t } from './i18n.js';

/** h('button.primary', {onclick}, '文字', 子元素…)；字串一律當純文字 */
export function h(spec, props, ...kids) {
  const [tag, ...cls] = spec.split('.');
  const el = document.createElement(tag || 'div');
  if (cls.length) el.className = cls.join(' ');
  for (const [k, v] of Object.entries(props || {})) {
    if (v === undefined || v === null || v === false) continue;
    if (k.startsWith('on')) el.addEventListener(k.slice(2), v);
    else if (k in el && k !== 'list' && !k.includes('-')) el[k] = v;
    else el.setAttribute(k, v === true ? '' : v);
  }
  el.append(...kids.flat().filter((c) => c !== null && c !== undefined && c !== false));
  return el;
}

const SVG = 'http://www.w3.org/2000/svg';
export function icon(name) {
  const s = document.createElementNS(SVG, 'svg');
  s.setAttribute('class', 'icon');
  s.setAttribute('aria-hidden', 'true');
  const u = document.createElementNS(SVG, 'use');
  u.setAttribute('href', new URL(`icons.svg#${name}`, import.meta.url).href);
  s.append(u);
  return s;
}

let toastTimer = 0;
export function toast(text, ms = 4000) {
  let el = document.querySelector('.toast');
  if (!el) {
    el = h('div.toast', { role: 'status' });
    document.body.append(el);
  }
  el.textContent = text;
  el.classList.add('show');
  clearTimeout(toastTimer);
  toastTimer = setTimeout(() => el.classList.remove('show'), ms);
}

export function clearToast() {
  document.querySelector('.toast')?.classList.remove('show');
}

export const dialogOpen = () => !!document.querySelector('dialog[open]');

/**
 * 對話框。actions：[{label, value, kind}]；傳回被選的 value，按返回鍵或點外面是 null。
 */
export function dialog({ title, body, actions, wide }) {
  return new Promise((resolve) => {
    const d = h(`dialog${wide ? '.wide' : ''}`, { 'aria-label': title });
    const done = (v) => {
      if (!d.isConnected) return;
      d.close();
      d.remove();
      resolve(v);
    };
    d.append(
      h('h2', null, title),
      typeof body === 'string' ? h('p', null, body) : body || '',
      h('div.actions', null, actions.map((a) =>
        h(`button.btn${a.kind ? '.' + a.kind : ''}`, { type: 'button', onclick: () => done(a.value) }, a.label))),
    );
    d.addEventListener('cancel', (e) => {
      e.preventDefault();
      done(null);
    });
    // §REVIEW-1223 R4 L5：點在對話框自己的留白上時，target 也是它；看位置才知道是不是外面。按下與放開都在外面才算，選字拖出去不關
    const outside = (e) => {
      const r = d.getBoundingClientRect();
      return e.target === d && (e.clientX < r.left || e.clientX > r.right || e.clientY < r.top || e.clientY > r.bottom);
    };
    let began = false;
    d.addEventListener('pointerdown', (e) => {
      began = outside(e);
    });
    d.addEventListener('click', (e) => {
      if (began && outside(e)) done(null);
    });
    document.body.append(d);
    d.showModal();
    // 預設焦點放在主要動作；車機按 Enter 或手把確認時才不會選到取消
    (d.querySelector('.actions .primary') || d.querySelector('.actions button'))?.focus();
  });
}

export const alertBox = (title, body) =>
  dialog({ title, body, actions: [{ label: t('ok'), value: true, kind: 'primary' }] });

/** 一排互斥的大按鈕 */
export function segmented(options, value, onChange, label) {
  const root = h('div.seg', { role: 'radiogroup', 'aria-label': label });
  for (const o of options) {
    const b = h('button', {
      type: 'button', role: 'radio', 'aria-checked': String(o.value === value),
      onclick: () => {
        for (const x of root.children) x.setAttribute('aria-checked', String(x === b));
        onChange(o.value);
      },
    }, o.label);
    root.append(b);
  }
  return root;
}

export function toggle(label, hint, value, onChange) {
  const b = h('button.toggle', {
    type: 'button', role: 'switch', 'aria-checked': String(value),
    onclick: () => {
      const v = b.getAttribute('aria-checked') !== 'true';
      b.setAttribute('aria-checked', String(v));
      onChange(v);
    },
  }, h('span.txt', null, h('b', null, label), hint ? h('small', null, hint) : null), h('span.knob'));
  return b;
}
