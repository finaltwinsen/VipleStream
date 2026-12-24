// 手把：輪詢、對應、鏡像去重、震動。

import { PAD, packPad, packPadArrival } from './protocol.js';

const DEAD = 0.05;
const MAX_PADS = 4;
const SLOW_POLL_MS = 1000; // 沒有手把時的保底輪詢間隔（有的瀏覽器不發 gamepadconnected）

// 標準對應（W3C Standard Gamepad）的按鍵順序；6、7 是板機，另外處理
const STANDARD = [
  PAD.A, PAD.B, PAD.X, PAD.Y, PAD.LB, PAD.RB, 0, 0, PAD.BACK, PAD.START, PAD.LS, PAD.RS,
  PAD.UP, PAD.DOWN, PAD.LEFT, PAD.RIGHT, PAD.GUIDE, PAD.TOUCHPAD,
];
// Linux 上瀏覽器不認得的手把會用核心驅動的原始順序（xpad 系）
const RAW = [PAD.A, PAD.B, PAD.X, PAD.Y, PAD.LB, PAD.RB, PAD.BACK, PAD.START, PAD.GUIDE, PAD.LS, PAD.RS];

const SWAP = new Map([[PAD.A, PAD.B], [PAD.B, PAD.A], [PAD.X, PAD.Y], [PAD.Y, PAD.X]]);

/** 車機會把手把再包一層虛擬手把一起列出來；同一次按壓會出現兩份 */
export const isVirtualPad = (id) => /tesla\s+virtual\s+gamepad/i.test(id) || /vendor\s*:?\s*045[ae]\s*product\s*:?\s*02d1/i.test(id);
/** 這個虛擬手把包的是任天堂手把，而且照字母（不是照位置）對應 */
const isLabelMapped = (id) => /vendor\s*:?\s*045a\s*product\s*:?\s*02d1/i.test(id);

export function padType(id) {
  if (/057e|nintendo|switch|joy-?con/i.test(id)) return 3;
  if (/054c|sony|dualsense|dualshock|playstation/i.test(id)) return 2;
  if (/045e|xbox|xinput/i.test(id)) return 1;
  return 0;
}

export const neutral = () => ({ buttons: 0, lt: 0, rt: 0, lx: 0, ly: 0, rx: 0, ry: 0 });

const axis = (v) => (Math.abs(v) < DEAD || !Number.isFinite(v) ? 0 : Math.max(-1, Math.min(1, v)));

export function readPad(g, swap) {
  const s = neutral();
  const b = g.buttons;
  const a = g.axes;
  const raw = g.mapping !== 'standard' && a.length >= 6 && b.length <= 15;
  const map = raw ? RAW : STANDARD;
  if (isLabelMapped(g.id)) swap = !swap;
  for (let i = 0; i < b.length && i < map.length; i++) {
    if (b[i].pressed && map[i]) s.buttons |= (swap && SWAP.get(map[i])) || map[i];
  }
  if (raw) {
    // 原始順序：左搖桿、左板機、右搖桿、右板機、十字鍵。板機靜止是 -1，
    // 但在第一次按下之前會回報 0，那時不能當成按一半
    const trig = (v) => (v === 0 ? 0 : (v + 1) / 2);
    s.lt = trig(a[2]);
    s.rt = trig(a[5]);
    s.lx = axis(a[0]);
    s.ly = -axis(a[1]);
    s.rx = axis(a[3]);
    s.ry = -axis(a[4]);
    if (a.length >= 8) {
      if (a[6] < -0.5) s.buttons |= PAD.LEFT;
      if (a[6] > 0.5) s.buttons |= PAD.RIGHT;
      if (a[7] < -0.5) s.buttons |= PAD.UP;
      if (a[7] > 0.5) s.buttons |= PAD.DOWN;
    }
  } else {
    s.lt = b[6] ? b[6].value : 0;
    s.rt = b[7] ? b[7].value : 0;
    s.lx = axis(a[0] ?? 0);
    s.ly = -axis(a[1] ?? 0);
    s.rx = axis(a[2] ?? 0);
    s.ry = -axis(a[3] ?? 0);
  }
  // -0 與 0 比較時相等，但打包前先正規化，除錯時才不會看到 -0
  for (const k of ['ly', 'ry']) s[k] += 0;
  return s;
}

const signature = (s) => [s.buttons, s.lt, s.rt, s.lx, s.ly, s.rx, s.ry].map((v) => Math.round(v * 200)).join();
const REST = signature(neutral());

export class Gamepads {
  /** @param {{send: (b: ArrayBuffer) => void, swap: () => boolean, onCount?: (n: number) => void}} o */
  constructor(o) {
    this.o = o;
    this.slots = new Array(MAX_PADS).fill(null);
    this.pending = new Map(); // 還沒分到編號的虛擬手把 → 已經看到幾次輸入
    this.mirrors = new Set();
    this.raf = 0;
    this.timer = 0;
    this.abort = null;
    this.connected = 0;
    this.running = false;
  }

  start() {
    if (this.running || !navigator.getGamepads) return;
    this.running = true;
    this.abort = new AbortController();
    const on = (n, f) => window.addEventListener(n, f, { signal: this.abort.signal });
    on('gamepadconnected', () => this.#wake());
    on('gamepaddisconnected', () => this.#wake());
    // 在背景時輪詢直接跳過：回到前景馬上看一次，不等慢速輪詢（背景的計時器還會被瀏覽器拉長）
    document.addEventListener('visibilitychange', () => document.hidden || this.#wake(), { signal: this.abort.signal });
    this.#wake();
  }

  stop() {
    this.running = false;
    cancelAnimationFrame(this.raf);
    clearTimeout(this.timer);
    this.raf = this.timer = 0;
    this.abort?.abort();
    this.abort = null;
    this.connected = 0;
    for (let i = 0; i < MAX_PADS; i++) if (this.slots[i]) this.#remove(i);
  }

  /** 有手把接上或拔掉時馬上輪詢一次，照現在有沒有手把決定快慢 */
  #wake() {
    if (!this.running) return;
    cancelAnimationFrame(this.raf);
    clearTimeout(this.timer);
    this.raf = this.timer = 0;
    this.#step();
  }

  #step() {
    if (!this.running) return;
    this.raf = this.timer = 0;
    this.poll();
    if (!this.running) return;
    // 有實體手把或虛擬手把時照舊每格；沒有的話靠事件叫醒，再加很慢的保底輪詢
    if (this.connected || this.slots.some(Boolean)) this.raf = requestAnimationFrame(() => this.#step());
    else this.timer = setTimeout(() => this.#step(), SLOW_POLL_MS);
  }

  get mask() {
    return this.slots.reduce((m, s, i) => (s ? m | (1 << i) : m), 0);
  }

  /** 重新連線或換通道之後，閘道那邊是空的，要重新登記 */
  resync() {
    this.slots.forEach((s, i) => {
      if (!s) return;
      this.o.send(packPadArrival(i, this.mask, s.type, s.rumble));
      s.sig = '';
    });
  }

  /** §REVIEW-1223 R4 M1：輸入停過之後恢復：現在還按著的先不算，放開再按才送。搖桿照送，它本來就是一直在動的 */
  rest() {
    for (const s of this.slots) if (s && !s.virtual) s.rest = true;
  }

  /** 還沒放開過的鍵與板機從這一次的狀態拿掉 */
  #mute(s, st) {
    if (s.rest) {
      s.rest = false;
      s.muted = { buttons: st.buttons, lt: st.lt > DEAD, rt: st.rt > DEAD };
    }
    const m = s.muted;
    if (!m) return st;
    m.buttons &= st.buttons;
    m.lt &&= st.lt > DEAD;
    m.rt &&= st.rt > DEAD;
    if (!m.buttons && !m.lt && !m.rt) {
      s.muted = null;
      return st;
    }
    return { ...st, buttons: st.buttons & ~m.buttons, lt: m.lt ? 0 : st.lt, rt: m.rt ? 0 : st.rt };
  }

  /** 送出全部放開之後，下一次輪詢要重送目前狀態 */
  invalidate() {
    for (const s of this.slots) if (s) s.sig = s.virtual ? s.sig : '';
  }

  poll() {
    if (document.hidden) return;
    const all = [...navigator.getGamepads()].filter((g) => g && g.connected);
    this.connected = all.length;
    const seen = new Set(all.map((g) => g.index));
    for (let i = 0; i < MAX_PADS; i++) {
      const s = this.slots[i];
      if (s && !s.virtual && !seen.has(s.index)) this.#remove(i);
    }
    for (const k of this.mirrors) if (!seen.has(k)) this.mirrors.delete(k);

    const now = all.map((g) => {
      const st = readPad(g, this.o.swap());
      return { g, st, sig: signature(st), virt: isVirtualPad(g.id) };
    });
    // 真的手把先處理，鏡像才認得出來
    now.sort((a, b) => a.virt - b.virt);
    for (const p of now) {
      const { g, st, sig } = p;
      if (this.mirrors.has(g.index)) continue;
      let slot = this.slots.findIndex((s) => s && !s.virtual && s.index === g.index);
      if (slot < 0) {
        // 有動作才分配編號，免得列出來但沒人用的手把佔掉第一位
        if (sig === REST) continue;
        if (p.virt) {
          const twin = now.some((q) => !q.virt && q.st.buttons === st.buttons && q.sig !== REST);
          if (twin) {
            this.mirrors.add(g.index);
            continue;
          }
          // 鏡像有時比本尊早一拍出現，等幾拍再認定它是獨立的手把
          const n = (this.pending.get(g.index) || 0) + 1;
          this.pending.set(g.index, n);
          if (n < 4) continue;
        }
        slot = this.#add({ index: g.index, type: padType(g.id), rumble: !!g.vibrationActuator });
        if (slot < 0) continue;
      }
      const s = this.slots[slot];
      const out = this.#mute(s, st);
      const sent = out === st ? sig : signature(out);
      if (s.sig === sent) continue;
      s.sig = sent;
      this.o.send(packPad(slot, this.mask, out));
    }
  }

  #add(s) {
    const i = this.slots.indexOf(null);
    if (i < 0) return -1;
    this.slots[i] = { sig: '', virtual: false, ...s };
    this.pending.delete(s.index);
    this.o.send(packPadArrival(i, this.mask, s.type, s.rumble));
    this.o.onCount?.(this.count);
    return i;
  }

  #remove(i) {
    this.slots[i] = null;
    // 遮罩少一位＝拔掉
    this.o.send(packPad(i, this.mask, neutral()));
    this.o.onCount?.(this.count);
  }

  get count() {
    return this.slots.filter(Boolean).length;
  }

  // ---- 畫面上的虛擬手把（遙控頁） ----

  addVirtual() {
    return this.#add({ index: -1, virtual: true, type: 1, rumble: !!navigator.vibrate });
  }

  removeVirtual(slot) {
    if (this.slots[slot]?.virtual) this.#remove(slot);
  }

  sendVirtual(slot, st) {
    if (this.slots[slot]?.virtual) this.o.send(packPad(slot, this.mask, st));
  }

  rumble(slot, lo, hi) {
    const s = this.slots[slot];
    if (!s) return;
    if (s.virtual) {
      navigator.vibrate?.(lo || hi ? Math.min(200, 40 + ((lo + hi) >> 9)) : 0);
      return;
    }
    const act = navigator.getGamepads()[s.index]?.vibrationActuator;
    if (!act) return;
    if (!lo && !hi) {
      act.reset?.().catch(() => {});
      return;
    }
    // 主機只在強度改變時通知，不會說多久；給上限 5 秒，沒收到停止也不會一直震
    act.playEffect?.('dual-rumble', {
      duration: 5000, startDelay: 0, strongMagnitude: lo / 65535, weakMagnitude: hi / 65535,
    }).catch(() => {});
  }
}
