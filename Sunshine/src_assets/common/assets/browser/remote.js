// 遙控頁：手機登入同一個網址後，當車上那個畫面的觸控板、鍵盤、手把。

import * as api from './api.js';
import { Gamepads, neutral } from './gamepad.js';
import { InputGate } from './gate.js';
import { errText, t } from './i18n.js';
import { Trackpad, Keys, enterFullscreen, isCompatMouse, lockKeys, mouseButton } from './input.js';
import { buildKeybar, buildTextbar } from './keybar.js';
import { Link, wsUrl } from './link.js';
import { MOUSE, PAD, codeToVk, packReleaseAll } from './protocol.js';
import { settings } from './settings.js';
import { h, icon, toast } from './ui.js';

const root = document.getElementById('app');

class Remote {
  constructor() {
    this.gate = new InputGate({ send: (b) => this.link.binary(b), release: () => this.releaseAll() });
    this.ended = false;
    this.tab = 'pad';
    this.wake = null;
    const send = (b) => this.gate.send(b);
    this.pad = new Trackpad(send);
    this.pad.scale = 1.6; // 手機比螢幕小很多，同樣的手指距離要走遠一點
    this.keys = new Keys(send);
    this.pads = new Gamepads({ send, swap: () => settings.padSwap });
    this.slot = -1;
    this.state = neutral();
    this.link = new Link(wsUrl(), {
      hello: () => ({ t: 'join', role: 'remote' }),
      onJson: (m) => this.onJson(m),
      onBinary: () => {},
      onState: (s) => {
        if (s.state === 'open') this.setOnline(true);
        else if (s.state === 'waiting') {
          this.setOnline(false);
          if (s.attempt >= 2) api.me().catch((e) => (e.status === 401 || e.status === 403) && location.replace('./?next=remote'));
        }
      },
    });
    this.build();
    addEventListener('keydown', (e) => this.onKey(e, true));
    addEventListener('keyup', (e) => this.onKey(e, false));
    addEventListener('blur', () => this.releaseAll());
    addEventListener('focus', () => {
      if (!this.keys.down.size && !this.pad.pts.size && !this.pad.held.size && !this.state.buttons) this.releaseAll();
    });
    document.addEventListener('fullscreenchange', () => {
      this.releaseAll(); // 離開全螢幕的那次長按 Esc 不會有放開事件
      this.paintFull();
    });
    document.addEventListener('visibilitychange', () => {
      this.releaseAll();
      if (!document.hidden) {
        this.pads.rest();
        this.lockScreen();
        this.link.retryNow();
      }
    });
    this.link.start();
    this.pads.start();
    this.lockScreen();
  }

  onJson(m) {
    if (m.t === 'rumble') this.pads.rumble(m.pad | 0, m.lo | 0, m.hi | 0);
    if (m.t !== 'end') return;
    this.setOnline(false);
    if (m.code === 'revoked') {
      location.replace('./?next=remote');
      return;
    }
    this.ended = true;
    this.unlockScreen(); // §REVIEW-1223 R4 L6：已經結束，不可以讓手機的螢幕一直亮著
    this.dot.textContent = ''; // 不會自己重試，不可以還寫「連線中」
    this.body.replaceChildren(h('div.center', null, h('p.lead', null, m.code === 'error' && m.msg !== 'no_session' ? errText(m.msg) || t('endError') : t('rNone')),
      h('button.btn.primary.big', { type: 'button', onclick: () => this.openTab(this.tab) }, t('retry')),
      h('a.btn.ghost', { href: './' }, t('rBack'))));
  }

  setOnline(on) {
    if (on !== this.gate.open) {
      this.gate.set(on);
      if (on) {
        this.pads.rest();
        this.pads.resync();
      }
    }
    this.dot.textContent = t(on ? 'rOnline' : 'rConnecting');
    this.dot.classList.toggle('on', on);
  }

  releaseAll() {
    this.pad.reset();
    this.keys.reset();
    this.keybar?.clearSticky();
    this.state = neutral();
    this.pads.invalidate();
    this.gate.send(packReleaseAll());
  }

  onKey(e, down) {
    if (e.target instanceof HTMLInputElement || e.isComposing || e.keyCode === 229) return;
    this.keys.hardware(e, down);
    this.hintFull(e);
    if (codeToVk(e.code)) e.preventDefault(); // F5、Ctrl+S 這些也是要給主機的
  }

  /** 手機接實體鍵盤：沒有全螢幕時 Alt+Tab、Win 會被手機拿走，部分手機連 Esc 也是。第一次按到這些鍵時講一次 */
  hintFull(e) {
    if (this.hinted || document.fullscreenElement || !document.fullscreenEnabled || !navigator.keyboard?.lock) return;
    if (!/^(Alt|Meta|Escape)/.test(e.code)) return;
    this.hinted = true;
    toast(t('rKeysFull'), 6000);
  }

  async toggleFull() {
    try {
      if (document.fullscreenElement) {
        await document.exitFullscreen();
        return;
      }
      await enterFullscreen(document.documentElement);
      await lockKeys();
    } catch {
      // 使用者或系統拒絕
    }
  }

  paintFull() {
    const full = !!document.fullscreenElement;
    this.full.replaceChildren(icon(full ? 'fullexit' : 'full'));
    this.full.setAttribute('aria-label', t(full ? 'tbFullExit' : 'tbFull'));
  }

  async lockScreen() {
    if (this.ended || !navigator.wakeLock || (this.wake && !this.wake.released)) return;
    try {
      const w = await navigator.wakeLock.request('screen');
      if (this.ended) w.release();
      else this.wake = w;
    } catch {
      // 沒有就算了
    }
  }

  unlockScreen() {
    this.wake?.release().catch(() => {});
    this.wake = null;
  }

  build() {
    document.title = `${t('rTitle')} · ${t('appTitle')}`;
    this.dot = h('span.dot', { role: 'status' }, t('rConnecting'));
    const tab = (id, ic, label) => h('button', { type: 'button', role: 'tab', onclick: () => this.openTab(id) }, icon(ic), label);
    this.tabs = { pad: tab('pad', 'trackpad', t('rPad')), keys: tab('keys', 'keyboard', t('rKeys')), game: tab('game', 'gamepad', t('rGame')) };
    this.full = h('button.iconbtn', { type: 'button', hidden: !document.fullscreenEnabled, onclick: () => this.toggleFull() });
    this.paintFull();
    this.body = h('div.rbody');
    root.replaceChildren(h('main.rmain', null,
      h('header', null, h('a.iconbtn', { href: './', 'aria-label': t('rBack') }, icon('back')),
        h('div.tabs', { role: 'tablist' }, Object.values(this.tabs)), this.dot, this.full),
      this.body));
    this.showTab(this.tab);
  }

  /** 收到 end 之後連線不會自己重試；換分頁會蓋掉重試按鈕，所以等於按了重試 */
  openTab(id) {
    this.showTab(id);
    if (!this.ended) return;
    this.ended = false;
    this.lockScreen();
    this.setOnline(false);
    this.link.start();
  }

  showTab(id) {
    this.releaseAll();
    this.tab = id;
    for (const [k, b] of Object.entries(this.tabs)) b.setAttribute('aria-selected', String(k === id));
    if (id !== 'game' && this.slot >= 0) {
      this.pads.removeVirtual(this.slot);
      this.slot = -1;
    }
    this.keybar = null;
    if (id === 'pad') this.body.replaceChildren(...this.padTab());
    else if (id === 'keys') this.body.replaceChildren(...this.keysTab());
    else this.body.replaceChildren(this.gameTab());
  }

  padTab() {
    const zone = h('div.padzone', null, h('p', null, t('rPadHint')));
    // 接在手機上的實體滑鼠：能鎖住游標就鎖（不會撞到螢幕邊緣），不能就用位置的差
    let at = null;
    const locked = () => document.pointerLockElement === zone;
    zone.addEventListener('pointerleave', () => {
      at = null;
    });
    zone.addEventListener('wheel', (e) => {
      e.preventDefault();
      this.pad.scroll(e);
    }, { passive: false });
    // 按著一顆再按另一顆時沒有 pointerdown，只有 mousedown。觸控補送的相容滑鼠事件不算點擊：
    // Firefox 沒有 sourceCapabilities，改看最近一次觸控的時間（isCompatMouse）
    let touchAt = -1e9;
    for (const [type, down] of [['mousedown', true], ['mouseup', false]]) {
      zone.addEventListener(type, (e) => {
        e.preventDefault();
        if (isCompatMouse(e, touchAt)) return;
        const b = mouseButton(e);
        if (b) this.pad.button(b, down);
      });
    }
    zone.addEventListener('pointerdown', (e) => {
      if (e.pointerType !== 'mouse') touchAt = performance.now();
      if (e.pointerType === 'mouse') {
        zone.setPointerCapture(e.pointerId);
        zone.classList.add('used');
        if (!locked()) Promise.resolve(zone.requestPointerLock?.()).catch(() => {});
        return;
      }
      e.preventDefault();
      zone.setPointerCapture(e.pointerId);
      zone.classList.add('used');
      this.pad.down(e.pointerId, e.clientX, e.clientY, e.timeStamp);
    });
    zone.addEventListener('pointermove', (e) => {
      if (e.pointerType !== 'mouse') return;
      if (locked()) this.pad.nudge(e.movementX, e.movementY);
      else if (at) this.pad.nudge((e.clientX - at.x) * this.pad.scale, (e.clientY - at.y) * this.pad.scale);
      at = { x: e.clientX, y: e.clientY };
    });
    zone.addEventListener('pointermove', (e) => {
      if (e.pointerType !== 'mouse') touchAt = performance.now();
      this.pad.move(e.pointerId, e.clientX, e.clientY, e.timeStamp);
    });
    zone.addEventListener('pointerup', (e) => {
      if (e.pointerType !== 'mouse') touchAt = performance.now();
      this.pad.up(e.pointerId, e.clientX, e.clientY, e.timeStamp, false);
    });
    zone.addEventListener('pointercancel', (e) => {
      if (e.pointerType !== 'mouse') touchAt = performance.now();
      this.pad.up(e.pointerId, e.clientX, e.clientY, e.timeStamp, true);
    });
    zone.addEventListener('contextmenu', (e) => e.preventDefault());
    const btn = (label, b) => {
      const el = h('button.mbtn', { type: 'button' }, label);
      this.hold(el, (d) => this.pad.button(b, d));
      return el;
    };
    return [zone, h('div.mrow', null, btn(t('rLeft'), MOUSE.LEFT), btn(t('rMid'), MOUSE.MIDDLE), btn(t('rRight'), MOUSE.RIGHT))];
  }

  keysTab() {
    this.keybar = buildKeybar(this.keys, { letters: true, expanded: innerHeight > 600 });
    const bar = buildTextbar({
      t,
      onSend: (s) => {
        if (this.gate.open) this.link.json({ t: 'text', s });
        return this.gate.open;
      },
      onEnter: () => this.keys.combo([0x0d]),
      onClose: () => this.showTab('pad'),
    });
    return [bar, this.keybar];
  }

  /** 按住＝按下、離開＝放開；手指滑出按鈕也算同一次按壓 */
  hold(el, fn) {
    const id = new Set();
    const end = (e) => {
      if (!id.delete(e.pointerId) || id.size) return;
      el.classList.remove('down');
      fn(false);
    };
    el.addEventListener('pointerdown', (e) => {
      e.preventDefault();
      el.setPointerCapture(e.pointerId);
      if (id.size === 0) {
        el.classList.add('down');
        fn(true);
        navigator.vibrate?.(8);
      }
      id.add(e.pointerId);
    });
    el.addEventListener('pointerup', end);
    el.addEventListener('pointercancel', end);
    el.addEventListener('contextmenu', (e) => e.preventDefault());
  }

  gameTab() {
    if (this.slot < 0) this.slot = this.pads.addVirtual();
    const push = () => this.pads.sendVirtual(this.slot, this.state);
    const btn = (label, bit, cls) => {
      const el = h(`button.gbtn${cls ? '.' + cls : ''}`, { type: 'button' }, label);
      this.hold(el, (d) => {
        if (d) this.state.buttons |= bit;
        else this.state.buttons &= ~bit;
        push();
      });
      return el;
    };
    const trig = (label, k) => {
      const el = h('button.gbtn.shoulder', { type: 'button' }, label);
      this.hold(el, (d) => {
        this.state[k] = d ? 1 : 0;
        push();
      });
      return el;
    };
    return h('div.gpad', null,
      h('div.gl', null,
        h('div.gtop', null, trig('LT', 'lt'), btn('LB', PAD.LB, 'shoulder')),
        this.stick('lx', 'ly', push), this.dpad(push)),
      h('div.gmid', null, btn('L3', PAD.LS, 'tiny'), btn(icon('back2'), PAD.BACK, 'tiny'), btn(icon('logo'), PAD.GUIDE, 'guide'),
        btn(icon('menu'), PAD.START, 'tiny'), btn('R3', PAD.RS, 'tiny'), h('small', null, t('rRotate'))),
      h('div.gr', null,
        h('div.gtop', null, btn('RB', PAD.RB, 'shoulder'), trig('RT', 'rt')),
        h('div.abxy', null, btn('Y', PAD.Y, 'y'), btn('X', PAD.X, 'x'), btn('B', PAD.B, 'b'), btn('A', PAD.A, 'a')),
        this.stick('rx', 'ry', push)));
  }

  zone(cls, onMove) {
    const el = h(`div.${cls}`);
    let id = null;
    const at = (e) => {
      const r = el.getBoundingClientRect();
      return [(e.clientX - r.left - r.width / 2) / (r.width / 2), (e.clientY - r.top - r.height / 2) / (r.height / 2)];
    };
    el.addEventListener('pointerdown', (e) => {
      e.preventDefault();
      if (id !== null) return;
      id = e.pointerId;
      el.setPointerCapture(id);
      onMove(...at(e));
    });
    el.addEventListener('pointermove', (e) => e.pointerId === id && onMove(...at(e)));
    const end = (e) => {
      if (e.pointerId !== id) return;
      id = null;
      onMove(0, 0, true);
    };
    el.addEventListener('pointerup', end);
    el.addEventListener('pointercancel', end);
    return el;
  }

  stick(kx, ky, push) {
    const knob = h('i');
    const el = this.zone('stick', (x, y) => {
      // 外圈留一點餘裕，手指不必推到底就有滿格
      const m = Math.hypot(x, y) / 0.8;
      const k = m > 1 ? 1 / m / 0.8 : 1 / 0.8;
      this.state[kx] = x * k;
      this.state[ky] = -y * k + 0;
      knob.style.transform = `translate(${x * k * 50}%, ${y * k * 50}%)`;
      push();
    });
    el.append(knob);
    return el;
  }

  dpad(push) {
    const el = this.zone('dpad', (x, y, end) => {
      let b = 0;
      if (!end && Math.hypot(x, y) > 0.2) {
        // 八方向：每個方向各占 135 度，重疊的地方就是斜向
        const a = Math.atan2(-y, x);
        if (Math.cos(a) > 0.383) b |= PAD.RIGHT;
        if (Math.cos(a) < -0.383) b |= PAD.LEFT;
        if (Math.sin(a) > 0.383) b |= PAD.UP;
        if (Math.sin(a) < -0.383) b |= PAD.DOWN;
      }
      const all = PAD.UP | PAD.DOWN | PAD.LEFT | PAD.RIGHT;
      if ((this.state.buttons & all) === b) return;
      this.state.buttons = (this.state.buttons & ~all) | b;
      for (const [c, bit] of [['u', PAD.UP], ['d', PAD.DOWN], ['l', PAD.LEFT], ['r', PAD.RIGHT]]) el.classList.toggle(c, !!(b & bit));
      push();
    });
    el.append(h('i'), h('i'));
    return el;
  }
}

api.me().then(() => new Remote(), (e) => {
  if (e.status === 401 || e.status === 403) location.replace('./?next=remote');
  else {
    root.replaceChildren(h('main.center', null, h('p.lead', null, t('netError')),
      h('button.btn.primary.big', { type: 'button', onclick: () => location.reload() }, t('retry'))));
  }
});
