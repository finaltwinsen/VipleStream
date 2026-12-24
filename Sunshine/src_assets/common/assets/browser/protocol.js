// 瀏覽器串流的線路格式。內容要和 docs/specs/browser_streaming.md 第 5 節一致，
// 閘道與前端各自實作，任何一邊單獨改都會讓對方把訊息當成壞資料丟掉。

export const IN = {
  MOVE_REL: 0x10, MOVE_ABS: 0x11, BUTTON: 0x12, WHEEL: 0x13, KEY: 0x14,
  TOUCH: 0x15, PAD: 0x16, PAD_ARRIVAL: 0x17, RELEASE_ALL: 0x18,
};

export const TOUCH = { HOVER: 0, DOWN: 1, UP: 2, MOVE: 3, CANCEL: 4, CANCEL_ALL: 5 };
export const MOUSE = { LEFT: 1, MIDDLE: 2, RIGHT: 3, X1: 4, X2: 5 };
export const MOD = { SHIFT: 1, CTRL: 2, ALT: 4, META: 8 };

// 位元同 Limelight.h
export const PAD = {
  UP: 0x0001, DOWN: 0x0002, LEFT: 0x0004, RIGHT: 0x0008,
  START: 0x0010, BACK: 0x0020, LS: 0x0040, RS: 0x0080,
  LB: 0x0100, RB: 0x0200, GUIDE: 0x0400,
  A: 0x1000, B: 0x2000, X: 0x4000, Y: 0x8000,
  PADDLE1: 0x010000, PADDLE2: 0x020000, PADDLE3: 0x040000, PADDLE4: 0x080000,
  TOUCHPAD: 0x100000, MISC: 0x200000,
};

const clamp = (v, lo, hi) => (v < lo ? lo : v > hi ? hi : v);
const i16 = (v) => clamp(Math.round(v), -32768, 32767);
const u16 = (v) => clamp(Math.round(v), 0, 65535);
const u8 = (v) => clamp(Math.round(v), 0, 255);

function msg(size, type) {
  const v = new DataView(new ArrayBuffer(size));
  v.setUint8(0, type);
  return v;
}

export function packMoveRel(dx, dy) {
  const v = msg(5, IN.MOVE_REL);
  v.setInt16(1, i16(dx), true);
  v.setInt16(3, i16(dy), true);
  return v.buffer;
}

/** x、y 是 0～1，相對於畫面內容（不含黑邊） */
export function packMoveAbs(x, y) {
  const v = msg(5, IN.MOVE_ABS);
  v.setUint16(1, u16(x * 65535), true);
  v.setUint16(3, u16(y * 65535), true);
  return v.buffer;
}

export function packButton(button, down) {
  const v = msg(3, IN.BUTTON);
  v.setUint8(1, button);
  v.setUint8(2, down ? 1 : 0);
  return v.buffer;
}

export function packWheel(dy, dx) {
  const v = msg(5, IN.WHEEL);
  v.setInt16(1, i16(dy), true);
  v.setInt16(3, i16(dx), true);
  return v.buffer;
}

export function packKey(vk, down, mods) {
  const v = msg(5, IN.KEY);
  v.setUint16(1, vk, true);
  v.setUint8(3, down ? 1 : 0);
  v.setUint8(4, mods & 0x0f);
  return v.buffer;
}

export function packTouch(ev, id, x, y, pressure) {
  const v = msg(8, IN.TOUCH);
  v.setUint8(1, ev);
  v.setUint8(2, id);
  v.setUint16(3, u16(x * 65535), true);
  v.setUint16(5, u16(y * 65535), true);
  v.setUint8(7, u8(pressure * 255));
  return v.buffer;
}

/** 板機 0～1、搖桿 -1～1（Y 向上為正） */
export function packPad(pad, mask, s) {
  const v = msg(17, IN.PAD);
  v.setUint8(1, pad);
  v.setUint8(2, mask);
  v.setUint32(3, s.buttons >>> 0, true);
  v.setUint8(7, u8(s.lt * 255));
  v.setUint8(8, u8(s.rt * 255));
  v.setInt16(9, i16(s.lx * 32767), true);
  v.setInt16(11, i16(s.ly * 32767), true);
  v.setInt16(13, i16(s.rx * 32767), true);
  v.setInt16(15, i16(s.ry * 32767), true);
  return v.buffer;
}

export function packPadArrival(pad, mask, type, hasRumble) {
  const v = msg(5, IN.PAD_ARRIVAL);
  v.setUint8(1, pad);
  v.setUint8(2, mask);
  v.setUint8(3, type);
  v.setUint8(4, hasRumble ? 1 : 0);
  return v.buffer;
}

export const packReleaseAll = () => msg(1, IN.RELEASE_ALL).buffer;

export const VIDEO_HEADER = 16;
export const AUDIO_HEADER = 8;
export const MOTION_HEADER = 12;

export function parseVideo(buf, out) {
  // 可以傳 ArrayBuffer 或已經建好的 Uint8Array。重用呼叫端的物件，不在每張配置新的結果物件與 DataView
  const u = buf instanceof Uint8Array ? buf : new Uint8Array(buf);
  if (u.length <= VIDEO_HEADER) return null;
  const p = out || {};
  p.key = (u[1] & 1) !== 0;
  p.frame = (u[4] | (u[5] << 8) | (u[6] << 16) | (u[7] << 24)) >>> 0;
  p.ptsUs = (u[8] | (u[9] << 8) | (u[10] << 16) | (u[11] << 24)) >>> 0;
  p.sendMs = (u[12] | (u[13] << 8) | (u[14] << 16) | (u[15] << 24)) >>> 0;
  p.data = u.subarray(VIDEO_HEADER);
  return p;
}

/** WebRTC 時另外送來的動態向量；data 是主機附在影像尾端的那一段，原樣 */
export function parseMotion(buf) {
  if (buf.byteLength <= MOTION_HEADER) return null;
  const v = new DataView(buf);
  return { frame: v.getUint32(4, true), rtp: v.getUint32(8, true), data: new Uint8Array(buf, MOTION_HEADER) };
}

/** old＝同一個封包裡帶著的前幾包（只有走 RTP 時），由舊到新；ago＝比這一包早幾毫秒從主機出來 */
export function parseAudio(buf, out) {
  const u = buf instanceof Uint8Array ? buf : new Uint8Array(buf);
  if (u.length <= AUDIO_HEADER) return null;
  const flags = u[1];
  const count = flags >> 4;
  let at = AUDIO_HEADER + count * 4;
  if (at >= u.length) return null;
  const res = out || { type: 0, seq: 0, clock: undefined, old: [], data: null };
  const old = res.old;
  for (let i = 0; i < count; i++) {
    const size = u[AUDIO_HEADER + i * 4] | (u[AUDIO_HEADER + i * 4 + 1] << 8);
    if (at + size >= u.length) return null;
    const slot = count - 1 - i; // 跟原本 unshift 的順序相同
    const item = old[slot] || (old[slot] = { back: 0, ago: 0, data: null });
    item.back = u[AUDIO_HEADER + i * 4 + 2];
    item.ago = u[AUDIO_HEADER + i * 4 + 3];
    item.data = u.subarray(at, at + size);
    at += size;
  }
  old.length = count;
  res.type = u[0]; // 2＝Opus，4＝ADPCM
  res.seq = u[2] | (u[3] << 8);
  res.clock = flags & 1 ? (u[4] | (u[5] << 8) | (u[6] << 16) | (u[7] << 24)) >>> 0 : undefined; // 主機送出它的時間；舊的閘道沒有
  res.data = u.subarray(at);
  return res;
}

// 用 KeyboardEvent.code（實體位置）而不是 key：主機自己套用鍵盤配置，
// 這裡若先轉成字元，非美式配置會被轉兩次。
const CODES = {
  Backspace: 0x08, Tab: 0x09, Enter: 0x0d, NumpadEnter: 0x0d, Pause: 0x13, CapsLock: 0x14,
  Escape: 0x1b, Space: 0x20, PageUp: 0x21, PageDown: 0x22, End: 0x23, Home: 0x24,
  ArrowLeft: 0x25, ArrowUp: 0x26, ArrowRight: 0x27, ArrowDown: 0x28,
  PrintScreen: 0x2c, Insert: 0x2d, Delete: 0x2e,
  MetaLeft: 0x5b, MetaRight: 0x5c, ContextMenu: 0x5d,
  NumpadMultiply: 0x6a, NumpadAdd: 0x6b, NumpadSubtract: 0x6d, NumpadDecimal: 0x6e, NumpadDivide: 0x6f,
  NumLock: 0x90, ScrollLock: 0x91,
  ShiftLeft: 0xa0, ShiftRight: 0xa1, ControlLeft: 0xa2, ControlRight: 0xa3, AltLeft: 0xa4, AltRight: 0xa5,
  Semicolon: 0xba, Equal: 0xbb, Comma: 0xbc, Minus: 0xbd, Period: 0xbe, Slash: 0xbf, Backquote: 0xc0,
  BracketLeft: 0xdb, Backslash: 0xdc, BracketRight: 0xdd, Quote: 0xde, IntlBackslash: 0xe2,
  Convert: 0x1c, NonConvert: 0x1d, KanaMode: 0x15, Lang1: 0x15, Lang2: 0x19,
};
for (let i = 0; i < 26; i++) CODES['Key' + String.fromCharCode(65 + i)] = 0x41 + i;
for (let i = 0; i < 10; i++) {
  CODES['Digit' + i] = 0x30 + i;
  CODES['Numpad' + i] = 0x60 + i;
}
for (let i = 1; i <= 24; i++) CODES['F' + i] = 0x6f + i;

export const codeToVk = (code) => CODES[code] || 0;
