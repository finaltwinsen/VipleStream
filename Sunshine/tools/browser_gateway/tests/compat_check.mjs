// 端到端測試的相容版頁面那一半：用真的 Firefox（Marionette 協定，TCP 上的「長度:JSON」訊息，不裝任何 npm 套件）打開正式前端。
// 用法：
//   node compat_check.mjs <firefox> <openh264-dir|-> <page_harness> <h264> <cert> <key> <start-port> <assets-dir>
//   node compat_check.mjs <firefox> <page_harness> <h264> <cert> <key> <start-port> <assets-dir>
// OpenH264 外掛資料夾省略（或寫 -）就跳過直連那段。H.264 檔要 1280x720、60 張，憑證與私鑰是 PEM 檔，起始埠會用到連續三個
// （閘道、假主機、Marionette）。成功回 0，任何一步失敗或逾時回非 0；結束一定關掉 Firefox、page_harness、轉送與暫存資料夾。
import { spawn, spawnSync } from 'node:child_process';
import { randomBytes, randomInt, createHash } from 'node:crypto';
import dgram from 'node:dgram';
import fs from 'node:fs';
import http from 'node:http';
import net from 'node:net';
import os from 'node:os';
import path from 'node:path';
import { pathToFileURL } from 'node:url';

const LOOPBACK = [127, 0, 0, 1].join('.');
const PAGE_HOST = 'localhost';
const VIDEO_W = 1280;
const VIDEO_H = 720;
const VIDEO_FPS = 60;
const RTC_SWITCH_MS = 5000;
const MSE_BACK_MS = 3000;
const MIN_FPS = 25;
const MIN_SPEED = 0.7;
const MAX_SPEED = 1.3;
const OVERALL_MS = 75000;
const ELEMENT_KEY = 'element-6066-11e4-a52e-4f735466cecf';
const sleep = (ms) => new Promise((resolve) => setTimeout(resolve, ms));

export const USAGE =
  'usage: node compat_check.mjs <firefox> [<openh264-dir>|<->] <page_harness> <h264> <cert> <key> <start-port> <assets-dir>';

/** 省略 OpenH264 時有兩種寫法：少一個參數，或第二個參數寫 -。解析完只做純字串檢查，不碰檔案 */
export function parseArgs(argv) {
  let rest;
  if (argv.length === 7) {
    rest = [argv[0], null, argv[1], argv[2], argv[3], argv[4], argv[5], argv[6]];
  } else if (argv.length === 8) {
    rest = argv;
  } else {
    throw new Error(USAGE);
  }
  const [firefox, openh264Text, harness, h264, cert, key, portText, assets] = rest;
  const skip = openh264Text === null || openh264Text === '' || openh264Text === '-' || /^(none|skip)$/i.test(openh264Text);
  const startPort = Number(portText);
  if (!Number.isInteger(startPort) || startPort < 1 || startPort > 65533) {
    throw new Error('start-port must be an integer from 1 to 65533');
  }
  return { firefox, openh264: skip ? null : openh264Text, harness, h264, cert, key, startPort, assets };
}

/** 這台對外的 IPv4 位址，全部都要：第一個常常是 VPN 或虛擬網卡，瀏覽器不一定連得到 */
export function externalIPv4s(interfaces) {
  return Object.values(interfaces || {})
    .flat()
    .filter((a) => a && (a.family === 'IPv4' || a.family === 4) && !a.internal && a.address)
    .map((a) => a.address);
}

/**
 * 暫存 assets 副本裡的 compat.js：閘道送來的候選改成每個 UDP 轉送各一個。
 * 要換的字串一定要在且只有一處；找不到就失敗，不可以默默略過。
 */
export function patchCompatSource(source, targets) {
  const anchor = 'function handleIce(m) {';
  const parts = source.split(anchor);
  if (parts.length !== 2) throw new Error('compat.js: handleIce not found exactly once');
  const wrapper = `function handleIce(m) {
      if (!m || !m.c) return;
      ${JSON.stringify(targets)}.forEach(function (t, i) {
        var cp = String(m.c).split(' ');
        if (cp.length < 6) return;
        cp[0] += i; cp[3] = String(cp[3] - i); cp[4] = t.address; cp[5] = String(t.port);
        handleOneIce({ c: cp.join(' '), mid: m.mid });
      });
    }
    function handleOneIce(m) {`;
  return parts[0] + wrapper + parts[1];
}

export function buildPrefs({ marionettePort, openh264Version = null, abi = 'x86_64-gcc3' }) {
  const prefs = {
    'marionette.port': marionettePort,
    'media.peerconnection.ice.loopback': true,
    'media.navigator.permission.disabled': true,
    'media.peerconnection.ice.obfuscate_host_addresses': false,
    'media.peerconnection.ice.default_address_only': false,
    'media.peerconnection.ice.no_host': false,
    'media.gmp-provider.enabled': true,
    'media.gmp-manager.updateEnabled': false,
    'dom.w3c_touch_events.enabled': 1,
    'dom.w3c_touch_events.legacy_apis.enabled': true,
    'media.autoplay.default': 0,
    'media.autoplay.blocking_policy': 0,
    'media.gmp-gmpopenh264.enabled': true,
    'media.gmp-gmpopenh264.autoupdate': false,
    'media.peerconnection.video.h264_enabled': true,
    'browser.shell.checkDefaultBrowser': false,
    'app.update.enabled': false,
    'app.update.auto': false,
    'toolkit.telemetry.enabled': false,
    'datareporting.policy.dataSubmissionEnabled': false,
  };
  if (openh264Version) {
    prefs['media.gmp-gmpopenh264.version'] = openh264Version;
    prefs['media.gmp-gmpopenh264.abi'] = abi;
    prefs['media.gmp-gmpopenh264.lastUpdate'] = Math.floor(Date.now() / 1000);
  }
  return Object.entries(prefs).map(([name, value]) => `user_pref(${JSON.stringify(name)}, ${JSON.stringify(value)});`).join('\n') + '\n';
}

function firefoxAbi() {
  const arch = process.arch === 'ia32' ? 'x86' : process.arch === 'arm64' ? 'aarch64' : 'x86_64';
  if (process.platform === 'win32') return arch + '-msvc-' + (process.arch === 'ia32' ? 'x86' : process.arch === 'arm64' ? 'aarch64' : 'x64');
  if (process.platform === 'darwin') return arch + '-apple-darwin';
  return arch + '-gcc3';
}

/** 把使用者給的 OpenH264 外掛資料夾放進 Firefox 的設定檔目錄；回傳要寫進偏好的版本 */
function installOpenH264(profileDir, pluginDir) {
  const dest = path.join(profileDir, 'gmp-gmpopenh264');
  let source = path.resolve(pluginDir);
  if (path.basename(source) !== 'gmp-gmpopenh264') {
    const top = fs.readdirSync(source, { withFileTypes: true });
    const nested = top.find((entry) => entry.isDirectory() && entry.name === 'gmp-gmpopenh264');
    if (nested) source = path.join(source, nested.name);
  }
  const entries = fs.readdirSync(source, { withFileTypes: true });
  const dirs = entries.filter((entry) => entry.isDirectory());
  if (dirs.length > 0) {
    fs.cpSync(source, dest, { recursive: true });
    const versionDir = dirs.find((entry) => /^\d/.test(entry.name)) || dirs[0];
    return versionDir.name;
  }
  const parent = path.dirname(source);
  let version = path.basename(parent) === 'gmp-gmpopenh264' && /^\d/.test(path.basename(source)) ? path.basename(source) : null;
  if (!version) {
    for (const entry of entries) {
      const match = /(\d+\.\d+(?:\.\d+)*)/.exec(entry.name);
      if (match && entry.isFile()) {
        version = match[1];
        break;
      }
    }
  }
  version = version || '2.3.2';
  const target = path.join(dest, version);
  fs.mkdirSync(target, { recursive: true });
  for (const entry of entries) {
    if (entry.isFile()) fs.copyFileSync(path.join(source, entry.name), path.join(target, entry.name));
  }
  return version;
}

/** 收集行程的輸出成一行一筆。harness 的 [input]、[rtc]、[page] 都靠這個查 */
function collectLines(stream, lines, max = 0) {
  let buffer = '';
  stream.setEncoding('utf8');
  stream.on('data', (chunk) => {
    buffer += chunk;
    for (;;) {
      const at = buffer.indexOf('\n');
      if (at < 0) break;
      let line = buffer.slice(0, at);
      if (line.endsWith('\r')) line = line.slice(0, -1);
      lines.push(line);
      if (max && lines.length > max) lines.shift();
      buffer = buffer.slice(at + 1);
    }
  });
  stream.on('end', () => {
    if (buffer) {
      lines.push(buffer);
      if (max && lines.length > max) lines.shift();
      buffer = '';
    }
  });
}

function unwrap(value) {
  return value && typeof value === 'object' && Object.prototype.hasOwnProperty.call(value, 'value') ? value.value : value;
}

/** Marionette 連線：伺服器先送一行「長度:JSON」握手，指令是 [0, id, 名稱, 參數]，回應是 [1, id, 錯誤, 結果] */
class Marionette {
  constructor(socket) {
    this.socket = socket;
    this.buffer = Buffer.alloc(0);
    this.nextId = 0;
    this.pending = new Map();
    this.closed = false;
    socket.on('data', (chunk) => this.onData(chunk));
    socket.on('error', () => {});
    socket.on('close', () => {
      this.closed = true;
      for (const entry of this.pending.values()) {
        clearTimeout(entry.timer);
        entry.reject(new Error('Marionette connection closed'));
      }
      this.pending.clear();
    });
  }

  static async connect(port, timeoutMs, isDead = () => false) {
    const deadline = Date.now() + timeoutMs;
    let lastError = null;
    while (Date.now() < deadline) {
      if (isDead()) throw new Error('Firefox exited before Marionette was ready');
      try {
        const socket = await new Promise((resolve, reject) => {
          const s = net.createConnection({ host: LOOPBACK, port });
          const timer = setTimeout(() => {
            s.destroy();
            reject(new Error('connect timeout'));
          }, 1000);
          s.once('connect', () => {
            clearTimeout(timer);
            resolve(s);
          });
          s.once('error', (error) => {
            clearTimeout(timer);
            s.destroy();
            reject(error);
          });
        });
        return new Marionette(socket);
      } catch (error) {
        lastError = error;
        await sleep(100);
      }
    }
    throw new Error('cannot connect to Marionette' + (lastError ? ': ' + lastError.message : ''));
  }

  onData(chunk) {
    this.buffer = Buffer.concat([this.buffer, chunk]);
    for (;;) {
      const colon = this.buffer.indexOf(0x3a);
      if (colon < 0) return;
      const lengthText = this.buffer.subarray(0, colon).toString('ascii');
      const length = Number(lengthText);
      if (!Number.isInteger(length) || length < 0) {
        this.socket.destroy();
        return;
      }
      if (this.buffer.length < colon + 1 + length) return;
      const body = this.buffer.subarray(colon + 1, colon + 1 + length).toString('utf8');
      this.buffer = this.buffer.subarray(colon + 1 + length);
      let message;
      try {
        message = JSON.parse(body);
      } catch {
        continue;
      }
      if (!Array.isArray(message) || message[0] !== 1) continue; // 第一個封包是 gecko 的握手物件
      const id = message[1];
      const entry = this.pending.get(id);
      if (!entry) continue;
      this.pending.delete(id);
      clearTimeout(entry.timer);
      const error = message[2];
      if (error) {
        entry.reject(new Error(`${error.error || 'Marionette error'}: ${error.message || JSON.stringify(error)}`));
      } else {
        entry.resolve(message[3]);
      }
    }
  }

  command(name, params = {}, timeoutMs = 10000) {
    if (this.closed) return Promise.reject(new Error('Marionette connection closed'));
    const id = ++this.nextId;
    const payload = Buffer.from(JSON.stringify([0, id, name, params]), 'utf8');
    const frame = Buffer.concat([Buffer.from(String(payload.length) + ':', 'ascii'), payload]);
    return new Promise((resolve, reject) => {
      const timer = setTimeout(() => {
        this.pending.delete(id);
        reject(new Error(`Marionette command ${name} timed out`));
      }, timeoutMs);
      this.pending.set(id, { resolve, reject, timer });
      this.socket.write(frame);
    });
  }

  close() {
    this.closed = true;
    try {
      this.socket.destroy();
    } catch {
      /* 已經關了 */
    }
  }
}

/** 在頁面裡執行一段函式主體（舊 Firefox 也看得懂的語法），回傳值轉成 JSON 再解析 */
async function evaluate(marionette, body) {
  const script = `var __compatValue = (function(){${body}})(); return JSON.stringify(__compatValue === undefined ? null : __compatValue);`;
  const raw = unwrap(await marionette.command('WebDriver:ExecuteScript', { script, args: [] }, 10000));
  return typeof raw === 'string' ? JSON.parse(raw) : raw;
}

async function waitForValue(marionette, timeoutMs, body, ok, interval = 100) {
  const started = Date.now();
  let last = null;
  let lastError = null;
  while (Date.now() - started < timeoutMs) {
    try {
      last = await evaluate(marionette, body);
      lastError = null;
      if (ok(last)) return { ok: true, value: last, elapsed: Date.now() - started };
    } catch (error) {
      lastError = error;
    }
    await sleep(interval);
  }
  return { ok: false, value: last, error: lastError, elapsed: Date.now() - started };
}

async function clickSelector(marionette, selector) {
  try {
    const found = unwrap(await marionette.command('WebDriver:FindElement', { using: 'css selector', value: selector }, 5000));
    const id = found && found[ELEMENT_KEY];
    if (id) {
      await marionette.command('WebDriver:ElementClick', { id }, 5000);
      return;
    }
  } catch {
    /* 退回用頁面自己的 click */
  }
  const clicked = await evaluate(marionette, `var el = document.querySelector(${JSON.stringify(selector)}); if (!el) return false; el.click(); return true;`);
  if (!clicked) throw new Error(`cannot click ${selector}`);
}

async function navigate(marionette, url) {
  await marionette.command('WebDriver:Navigate', { url }, 20000);
}

/** 假的 server HTTP：/serverinfo、/applist、/appasset、launch、cancel、bitrate */
async function startFakeHost(port) {
  const png = Buffer.from(
    'iVBORw0KGgoAAAANSUhEUgAAAAEAAAABCAQAAAC1HAwCAAAAC0lEQVR42mNk+A8AAQUBAScY42YAAAAASUVORK5CYII=',
    'base64',
  );
  const sockets = new Set();
  const server = http.createServer((req, res) => {
    if (req.method !== 'GET') {
      res.writeHead(405, { Connection: 'close' });
      res.end();
      return;
    }
    const url = new URL(req.url || '/', 'http://' + PAGE_HOST);
    const send = (status, type, body) => {
      const data = Buffer.isBuffer(body) ? body : Buffer.from(body, 'utf8');
      res.writeHead(status, { 'Content-Type': type, 'Content-Length': data.length, Connection: 'close' });
      res.end(data);
    };
    const xml = (inner) => `<?xml version="1.0" encoding="utf-8"?><root status_code="200">${inner}</root>`;
    switch (url.pathname) {
      case '/serverinfo':
        send(
          200,
          'application/xml',
          xml('<hostname>Compat Test Host</hostname><appversion>2.1.200</appversion><GfeVersion>compat-check</GfeVersion><ServerCodecModeSupport>0</ServerCodecModeSupport><currentgame>0</currentgame>'),
        );
        break;
      case '/applist':
        send(
          200,
          'application/xml',
          xml('<App><AppTitle>Compat One</AppTitle><ID>1</ID></App><App><AppTitle>Compat Two</AppTitle><ID>2</ID></App>'),
        );
        break;
      case '/appasset':
        send(200, 'image/png', png);
        break;
      case '/launch':
      case '/resume':
        send(200, 'application/xml', xml('<sessionUrl0>rtsp://localhost:0</sessionUrl0><gamesession>1</gamesession>'));
        break;
      case '/cancel':
        send(200, 'application/xml', xml('<cancel>1</cancel>'));
        break;
      case '/viple/browser/bitrate': {
        const kbps = Number(url.searchParams.get('kbps')) || 0;
        const fps = Number(url.searchParams.get('fps')) || 0;
        send(200, 'application/json', JSON.stringify({ kbps, max: 50000, fps: fps || VIDEO_FPS }));
        break;
      }
      case '/viple/browser/otp/state':
        send(200, 'application/json', JSON.stringify({ state: 'off' }));
        break;
      case '/viple/browser/otp':
        send(200, 'application/json', JSON.stringify({ ok: false }));
        break;
      default:
        send(404, 'text/plain', 'not found');
    }
  });
  server.on('connection', (socket) => {
    sockets.add(socket);
    socket.on('close', () => sockets.delete(socket));
  });
  await new Promise((resolve, reject) => {
    const onError = (error) => reject(error);
    server.once('error', onError);
    server.listen(port, LOOPBACK, () => {
      server.off('error', onError);
      resolve();
    });
  });
  return {
    server,
    async close() {
      for (const socket of sockets) socket.destroy();
      await Promise.race([
        new Promise((resolve) => server.close(() => resolve())),
        sleep(1000),
      ]);
    },
  };
}

/**
 * UDP 轉送：對瀏覽器的那個綁一個外部 IPv4，對 harness 的那個綁迴路。
 * 不能共用一個 socket：綁在外部位址的 socket 在 Windows 上送不到迴路。
 */
async function startRelay(bindIp, harnessPort) {
  const bind = (address) =>
    new Promise((resolve, reject) => {
      const socket = dgram.createSocket('udp4');
      socket.once('error', reject);
      socket.bind(0, address, () => {
        socket.off('error', reject);
        socket.on('error', () => {}); // 關閉前後的送不出去不算錯
        resolve(socket);
      });
    });
  const front = await bind(bindIp);
  const back = await bind(LOOPBACK);
  let client = null;
  front.on('message', (message, info) => {
    client = info;
    back.send(message, harnessPort, LOOPBACK);
  });
  back.on('message', (message) => {
    if (client) front.send(message, client.port, client.address);
  });
  const close = () => {
    front.close();
    back.close();
  };
  return { close, address: bindIp, port: front.address().port };
}

function startHarness(args, configText) {
  const lines = [];
  const proc = spawn(args.harness, [args.h264, String(VIDEO_W), String(VIDEO_H), String(VIDEO_FPS)], {
    stdio: ['pipe', 'pipe', 'pipe'],
    windowsHide: true,
  });
  collectLines(proc.stdout, lines);
  collectLines(proc.stderr, lines);
  const state = { proc, lines, exited: false, code: null };
  proc.on('exit', (code, signal) => {
    state.exited = true;
    state.code = code === null ? signal : code;
  });
  proc.on('error', (error) => {
    state.exited = true;
    state.spawnError = error;
    lines.push('spawn error: ' + error.message);
  });
  proc.stdin.on('error', () => {});
  proc.stdin.write(configText + '\n');
  return state;
}

function startFirefox(firefoxPath, profileDir) {
  const lines = [];
  const proc = spawn(firefoxPath, ['-marionette', '-headless', '-no-remote', '-profile', profileDir, 'about:blank'], {
    stdio: ['ignore', 'pipe', 'pipe'],
    windowsHide: true,
    detached: process.platform !== 'win32',
  });
  collectLines(proc.stdout, lines, 300);
  collectLines(proc.stderr, lines, 300);
  const state = { proc, lines, exited: false };
  proc.on('exit', () => {
    state.exited = true;
  });
  proc.on('error', (error) => {
    state.exited = true;
    lines.push('spawn error: ' + error.message);
  });
  return state;
}

function killTree(child, group = false) {
  if (!child || child.exitCode !== null || child.signalCode !== null) return;
  if (process.platform === 'win32') {
    try {
      spawnSync('taskkill', ['/pid', String(child.pid), '/T', '/F'], { stdio: 'ignore', timeout: 5000 });
    } catch {
      /* 已經結束 */
    }
    return;
  }
  if (group && child.pid) {
    try {
      process.kill(-child.pid, 'SIGKILL');
      return;
    } catch {
      /* 退回只殺這一個 */
    }
  }
  try {
    child.kill('SIGKILL');
  } catch {
    /* 已經結束 */
  }
}

function waitExit(child, timeoutMs) {
  return new Promise((resolve) => {
    if (!child || child.exitCode !== null || child.signalCode !== null) return resolve();
    const timer = setTimeout(resolve, timeoutMs);
    child.once('exit', () => {
      clearTimeout(timer);
      resolve();
    });
  });
}

function tail(lines, count) {
  return lines.slice(Math.max(0, lines.length - count)).join('\n');
}

async function waitForLog(lines, from, pattern, timeoutMs) {
  const deadline = Date.now() + timeoutMs;
  while (Date.now() < deadline) {
    for (let i = from; i < lines.length; i++) {
      const match = pattern.exec(lines[i]);
      if (match) return { ok: true, match, line: lines[i] };
    }
    await sleep(50);
  }
  return { ok: false, match: null, line: '' };
}

async function waitForLogGroups(lines, from, groups, timeoutMs) {
  const deadline = Date.now() + timeoutMs;
  let missing = groups.map((group) => group.name);
  while (Date.now() < deadline) {
    missing = groups.filter((group) => !lines.slice(from).some((line) => group.pattern.test(line))).map((group) => group.name);
    if (!missing.length) return { ok: true, missing };
    await sleep(50);
  }
  return { ok: false, missing };
}

const STREAM_STATE = `
  var c = window.vipleCompat;
  if (!c) {
    var body = document.body ? String(document.body.textContent || '') : '';
    return { page: body.slice(0, 160) };
  }
  var v = c.video;
  var p = c.player;
  var rules = window.vipleCompatRules;
  var frames = null;
  if (v && rules && rules.displayedFrames) {
    try { frames = rules.displayedFrames(v); } catch (e) { frames = null; }
  }
  if (typeof frames !== 'number' && v) {
    try {
      if (v.getVideoPlaybackQuality) {
        var q = v.getVideoPlaybackQuality();
        if (q) frames = (q.totalVideoFrames || 0) - (q.droppedVideoFrames || 0);
      }
    } catch (e2) {}
  }
  if (typeof frames !== 'number' && v) {
    if (typeof v.mozDecodedFrames === 'number') frames = v.mozDecodedFrames;
    else if (typeof v.webkitDecodedFrameCount === 'number') frames = v.webkitDecodedFrameCount;
  }
  return {
    now: performance.now(),
    via: c.via,
    started: !!(p && p.started),
    rtcActive: !!(c.rtc && c.rtc.active),
    rtcAttached: !!(c.rtc && c.rtc.attached),
    ready: v ? v.readyState : -1,
    paused: v ? v.paused : true,
    width: v ? v.videoWidth : 0,
    height: v ? v.videoHeight : 0,
    time: v ? v.currentTime : 0,
    frames: frames,
    rate: v ? v.playbackRate : 0
  };
`;

function streamDetail(state) {
  if (!state) return 'no state';
  if (state.page !== undefined) return `page=${JSON.stringify(state.page)}`;
  return `via=${state.via} ready=${state.ready} ${state.width}x${state.height} frames=${state.frames} t=${Number(state.time).toFixed(2)}`;
}

function rateSample(before, after) {
  const dt = (after.now - before.now) / 1000;
  const fps = typeof before.frames === 'number' && typeof after.frames === 'number' ? (after.frames - before.frames) / dt : NaN;
  const speed = (after.time - before.time) / dt;
  return { dt, fps, speed };
}

const TOUCH_INSTALL = `
  if (window.__compatCheckTouch) return true;
  window.__compatCheckTouch = function (type, changed, active) {
    var surface = document.querySelector('.surface');
    if (!surface) return false;
    var mk = function (p) {
      var plain = {
        identifier: p[0], target: surface, clientX: p[1], clientY: p[2], pageX: p[1], pageY: p[2],
        screenX: p[1], screenY: p[2], radiusX: 1, radiusY: 1, rotationAngle: 0, force: 1
      };
      if (typeof window.Touch === 'function') {
        try {
          return new window.Touch({
            identifier: p[0], target: surface, clientX: p[1], clientY: p[2], pageX: p[1], pageY: p[2],
            screenX: p[1], screenY: p[2], radiusX: 1, radiusY: 1, rotationAngle: 0, force: 1
          });
        } catch (e) {}
      }
      return plain;
    };
    var changedList = [];
    var activeList = [];
    var i;
    for (i = 0; i < changed.length; i++) changedList.push(mk(changed[i]));
    for (i = 0; i < active.length; i++) activeList.push(mk(active[i]));
    var ev = null;
    if (typeof window.TouchEvent === 'function') {
      try {
        ev = new window.TouchEvent(type, {
          bubbles: true, cancelable: true, touches: activeList, targetTouches: activeList, changedTouches: changedList
        });
      } catch (e) {
        ev = null;
      }
    }
    if (!ev) {
      ev = document.createEvent('Event');
      ev.initEvent(type, true, true);
      try {
        Object.defineProperty(ev, 'touches', { value: activeList, configurable: true });
        Object.defineProperty(ev, 'targetTouches', { value: activeList, configurable: true });
        Object.defineProperty(ev, 'changedTouches', { value: changedList, configurable: true });
      } catch (e) {
        ev.touches = activeList;
        ev.targetTouches = activeList;
        ev.changedTouches = changedList;
      }
    }
    surface.dispatchEvent(ev);
    return true;
  };
  return true;
`;

async function dispatchTouch(marionette, type, changed, active) {
  const ok = await evaluate(
    marionette,
    `if (!window.__compatCheckTouch) return false; return window.__compatCheckTouch(${JSON.stringify(type)}, ${JSON.stringify(changed)}, ${JSON.stringify(active)});`,
  );
  if (!ok) throw new Error('cannot dispatch synthetic TouchEvent');
}

const NO_RTC_JS = `// 測試用：在 compat.js 執行之前拿掉 WebRTC，確認頁面全程留在 MSE。
try {
  Object.defineProperty(window, 'RTCPeerConnection', { value: undefined, configurable: true, writable: true });
} catch (e) {
  window.RTCPeerConnection = undefined;
}
`;

const NO_MSE_JS = `// 測試用：在 compat.js 執行之前拿掉 MediaSource，跟舊 iPhone 一樣只剩 WebRTC 能播。
try {
  Object.defineProperty(window, 'MediaSource', { value: undefined, configurable: true, writable: true });
} catch (e) {
  window.MediaSource = undefined;
}
`;

const WEAK_JS = `// 測試用：讓畫到螢幕的張數只剩一成多，模擬合成不動 4K 畫面的電視（收到與解碼照常）。
(function () {
  var P = window.HTMLVideoElement.prototype;
  var painted = Object.getOwnPropertyDescriptor(P, 'mozPaintedFrames');
  if (painted) Object.defineProperty(P, 'mozPaintedFrames', { configurable: true, get: function () { return Math.floor(painted.get.call(this) * 0.15); } });
  var quality = P.getVideoPlaybackQuality;
  P.getVideoPlaybackQuality = function () {
    var q = quality.call(this);
    return { totalVideoFrames: Math.floor(q.totalVideoFrames * 0.15), droppedVideoFrames: 0 };
  };
})();
`;

const LIST_BODY = `
  var posters = document.querySelectorAll('button.poster');
  var titles = [];
  for (var i = 0; i < posters.length; i++) titles.push(String(posters[i].textContent || ''));
  var bad = document.querySelector('.banner.bad');
  return { count: posters.length, titles: titles, bad: bad ? String(bad.textContent || '') : '' };
`;

function listOk(state) {
  return !!state && state.count === 2 && state.titles.some((title) => title.includes('Compat One')) && state.titles.some((title) => title.includes('Compat Two'));
}

let failed = 0;

class CheckFailure extends Error {}

function check(name, ok, extra = '') {
  console.log((ok ? 'ok   ' : 'FAIL ') + name + (extra ? ' ' + extra : ''));
  if (!ok) {
    failed++;
    throw new CheckFailure(name);
  }
}

async function runTouchChecks(marionette, harness) {
  await evaluate(marionette, TOUCH_INSTALL);
  const center = await evaluate(
    marionette,
    `
      var c = window.vipleCompat;
      var v = (c && c.video) || document.querySelector('.surface video');
      if (!v) return null;
      var r = v.getBoundingClientRect();
      return { x: r.left + r.width / 2, y: r.top + r.height / 2, w: r.width, h: r.height };
    `,
  );
  check('stream has a touch area', !!center && center.w > 0 && center.h > 0, center ? `${Math.round(center.w)}x${Math.round(center.h)}` : '');
  const x = Math.round(center.x);
  const y = Math.round(center.y);

  // 直接觸控：按下、移動、放開要變成 0x15 的 down／move／up 到主機
  let mark = harness.lines.length;
  await dispatchTouch(marionette, 'touchstart', [[1, x, y]], [[1, x, y]]);
  await sleep(40);
  await dispatchTouch(marionette, 'touchmove', [[1, x + 30, y + 15]], [[1, x + 30, y + 15]]);
  await sleep(40);
  await dispatchTouch(marionette, 'touchend', [[1, x + 30, y + 15]], []);
  const direct = await waitForLogGroups(
    harness.lines,
    mark,
    [
      { name: 'down', pattern: /\[input\] touch 1 \d+ / },
      { name: 'move', pattern: /\[input\] touch 3 \d+ / },
      { name: 'up', pattern: /\[input\] touch 2 \d+ / },
    ],
    1500,
  );
  check('synthetic TouchEvent direct touch reaches the host', direct.ok, direct.missing.join(','));

  // 工具列切到觸控板
  const pressed = await evaluate(
    marionette,
    `var b = document.querySelector('nav.tools button[aria-pressed]'); if (!b) return null; b.click(); return b.getAttribute('aria-pressed');`,
  );
  check('toolbar switches to trackpad mode', pressed === 'true', 'aria-pressed=' + pressed);
  await sleep(80);

  // 一指拖曳送相對移動
  mark = harness.lines.length;
  await dispatchTouch(marionette, 'touchstart', [[2, x, y]], [[2, x, y]]);
  await sleep(30);
  await dispatchTouch(marionette, 'touchmove', [[2, x + 60, y + 20]], [[2, x + 60, y + 20]]);
  await sleep(120);
  await dispatchTouch(marionette, 'touchend', [[2, x + 60, y + 20]], []);
  const rel = await waitForLog(harness.lines, mark, /\[input\] rel (-?\d+) (-?\d+)/, 1500);
  const relOk = rel.ok && (Number(rel.match[1]) !== 0 || Number(rel.match[2]) !== 0);
  check('trackpad drag sends mouse movement', relOk, rel.ok ? rel.line.trim() : '');

  // 一指輕點送左鍵按下與放開
  mark = harness.lines.length;
  await dispatchTouch(marionette, 'touchstart', [[3, x, y]], [[3, x, y]]);
  await sleep(20);
  await dispatchTouch(marionette, 'touchend', [[3, x, y]], []);
  const left = await waitForLogGroups(
    harness.lines,
    mark,
    [
      { name: 'left down', pattern: /\[input\] button 1 (true|1)/ },
      { name: 'left up', pattern: /\[input\] button 1 (false|0)/ },
    ],
    1500,
  );
  check('trackpad tap sends a left click', left.ok, left.missing.join(','));

  // 兩指輕點送右鍵。先等一下：剛輕點完 280 ms 內在原處再碰會當成「點兩下拖曳」
  await sleep(350);
  mark = harness.lines.length;
  await dispatchTouch(marionette, 'touchstart', [[4, x, y], [5, x + 40, y]], [[4, x, y], [5, x + 40, y]]);
  await sleep(20);
  await dispatchTouch(marionette, 'touchend', [[4, x, y], [5, x + 40, y]], []);
  const right = await waitForLogGroups(
    harness.lines,
    mark,
    [
      { name: 'right down', pattern: /\[input\] button 3 (true|1)/ },
      { name: 'right up', pattern: /\[input\] button 3 (false|0)/ },
    ],
    1500,
  );
  check('trackpad two-finger tap sends a right click', right.ok, right.missing.join(','));

  // 兩指拖曳送滾輪
  mark = harness.lines.length;
  await dispatchTouch(marionette, 'touchstart', [[6, x, y], [7, x + 40, y]], [[6, x, y], [7, x + 40, y]]);
  await sleep(30);
  await dispatchTouch(marionette, 'touchmove', [[6, x, y + 40], [7, x + 40, y + 40]], [[6, x, y + 40], [7, x + 40, y + 40]]);
  await sleep(120);
  await dispatchTouch(marionette, 'touchend', [[6, x, y + 40], [7, x + 40, y + 40]], []);
  const wheel = await waitForLog(harness.lines, mark, /\[input\] wheel (-?\d+) (-?\d+)/, 1500);
  const wheelOk = wheel.ok && (Number(wheel.match[1]) !== 0 || Number(wheel.match[2]) !== 0);
  check('trackpad two-finger drag scrolls', wheelOk, wheel.ok ? wheel.line.trim() : '');
}

async function runChecks(args, tempDir, state) {
  const { profileDir, stateDir, assetsDir, hostPort, harnessPort, marionettePort } = state;
  const started = Date.now();
  let timeoutTimer = null;
  const timeoutPromise = new Promise((_, reject) => {
    timeoutTimer = setTimeout(() => reject(new Error('overall time limit exceeded')), OVERALL_MS);
  });
  let harness = null;
  let firefox = null;
  let marionette = null;
  const relays = [];
  let host = null;
  try {
    await Promise.race([
      (async () => {
        fs.cpSync(args.assets, assetsDir, { recursive: true });
    for (const required of ['index.html', 'compat.html', 'compat.js']) {
      if (!fs.existsSync(path.join(assetsDir, required))) {
        throw new Error(`assets dir is missing ${required}`);
      }
    }

    if (args.openh264) {
      for (const address of externalIPv4s(os.networkInterfaces())) relays.push(await startRelay(address, harnessPort));
      if (!relays.length) throw new Error('no non-internal IPv4 interface for the UDP relay');
      const compatPath = path.join(assetsDir, 'compat.js');
      const source = fs.readFileSync(compatPath, 'utf8');
      fs.writeFileSync(compatPath, patchCompatSource(source, relays.map(({ address, port }) => ({ address, port }))));
    }

    // 多一支拿掉 RTCPeerConnection 的頁面，讓 compat.js 在執行前就看不到 WebRTC
    fs.writeFileSync(path.join(assetsDir, 'no-rtc.js'), NO_RTC_JS);
    const compatHtmlPath = path.join(assetsDir, 'compat.html');
    const compatHtml = fs.readFileSync(compatHtmlPath, 'utf8');
    const scriptTag = '<script src="compat.js"></script>';
    if (!compatHtml.includes(scriptTag)) throw new Error('compat.html: compat.js script tag not found');
    fs.writeFileSync(
      path.join(assetsDir, 'compat-nortc.html'),
      compatHtml.replace(scriptTag, '<script src="no-rtc.js"></script>\n  ' + scriptTag),
    );
    fs.writeFileSync(path.join(assetsDir, 'no-mse.js'), NO_MSE_JS);
    fs.writeFileSync(
      path.join(assetsDir, 'compat-nomse.html'),
      compatHtml.replace(scriptTag, '<script src="no-mse.js"></script>\n  ' + scriptTag),
    );

    fs.writeFileSync(path.join(assetsDir, 'weak.js'), WEAK_JS);
    fs.writeFileSync(
      path.join(assetsDir, 'compat-weak.html'),
      compatHtml.replace(scriptTag, '<script src="weak.js"></script>\n  ' + scriptTag),
    );

    const salt = randomBytes(16);
    const code = String(randomInt(0, 100000000)).padStart(8, '0');
    const hash = createHash('sha256').update(Buffer.concat([salt, Buffer.from(code, 'ascii')])).digest('hex');
    fs.writeFileSync(
      path.join(stateDir, 'pair.json'),
      JSON.stringify({ salt: salt.toString('hex'), hash, expires: Math.floor(Date.now() / 1000) + 600, tries: 0 }),
    );

    host = await startFakeHost(hostPort);
    const config = {
      port: harnessPort,
      httpPort: hostPort,
      token: randomBytes(24).toString('hex'),
      stateDir,
      assetsDir,
      certPem: fs.readFileSync(args.cert, 'utf8'),
      keyPem: fs.readFileSync(args.key, 'utf8'),
      logLevel: 2,
      version: 'compat-check',
      bindAddress: LOOPBACK,
      addressFamily: 'ipv4',
    };
    harness = startHarness(args, JSON.stringify(config));
    const harnessDeadline = Date.now() + 10000;
    let listening = false;
    while (Date.now() < harnessDeadline) {
      if (harness.exited) throw new Error('page_harness exited early:\n' + tail(harness.lines, 20));
      if (harness.lines.some((line) => line.includes('[http] listening on port'))) {
        listening = true;
        break;
      }
      await sleep(50);
    }
    if (!listening) throw new Error('page_harness did not start listening:\n' + tail(harness.lines, 20));

    let openh264Version = null;
    if (args.openh264) openh264Version = installOpenH264(profileDir, args.openh264);
    fs.writeFileSync(
      path.join(profileDir, 'user.js'),
      buildPrefs({ marionettePort, openh264Version, abi: firefoxAbi() }),
    );
    firefox = startFirefox(args.firefox, profileDir);
    marionette = await Marionette.connect(marionettePort, 15000, () => firefox.exited);
    await marionette.command(
      'WebDriver:NewSession',
      { capabilities: { alwaysMatch: { acceptInsecureCerts: true } }, acceptInsecureCerts: true }, // 舊的 Firefox 只看外層那個
      15000,
    );
    try {
      await marionette.command('WebDriver:SetTimeouts', { implicit: 0, pageLoad: 15000, script: 10000 }, 3000);
    } catch {
      /* 舊版沒有這個指令就用預設值 */
    }

    const baseUrl = `https://${PAGE_HOST}:${harnessPort}`;
    await navigate(marionette, `${baseUrl}/compat.html`);

    const pairPage = await waitForValue(
      marionette,
      8000,
      `return !!(document.querySelector('input.code') && document.querySelector('button.primary'));`,
      (ok) => ok === true,
    );
    check('pairing page shown', pairPage.ok, pairPage.ok ? '' : `state=${JSON.stringify(pairPage.value)}`);

    const entered = await evaluate(
      marionette,
      `
        var input = document.querySelector('input.code');
        var button = document.querySelector('button.primary');
        if (!input || !button) return false;
        input.value = ${JSON.stringify(code)};
        button.click();
        return true;
      `,
    );
    check('pairing code submitted', entered === true);

    const list = await waitForValue(marionette, 8000, LIST_BODY, listOk);
    check('application list shown', list.ok, list.ok ? '' : streamDetail(list.value) + ' ' + JSON.stringify(list.value));

    if (args.openh264) {
      await clickSelector(marionette, 'button.poster');
      const first = await waitForValue(
        marionette,
        12000,
        STREAM_STATE,
        (s) => !!s && s.started && s.ready >= 2 && s.width > 0 && !s.paused && s.via === 'ws',
      );
      check('first MSE picture', first.ok, first.ok ? streamDetail(first.value) : streamDetail(first.value));

      const sw = await waitForValue(
        marionette,
        RTC_SWITCH_MS,
        STREAM_STATE,
        (s) => !!s && s.via === 'rtc' && s.rtcActive && s.ready >= 2 && s.width > 0 && !s.paused && typeof s.frames === 'number' && s.frames > 0,
        50,
      );
      check('switches to WebRTC within 5 s', sw.ok && sw.elapsed <= RTC_SWITCH_MS, sw.ok ? streamDetail(sw.value) + ` elapsed=${sw.elapsed}ms` : streamDetail(sw.value));

      const rtcLog = await waitForLog(harness.lines, 0, /\[rtc\] video now goes over WebRTC/, 2000);
      check('gateway confirms WebRTC', rtcLog.ok, rtcLog.ok ? '' : 'missing [rtc] log');

      await sleep(500);
      const before = await evaluate(marionette, STREAM_STATE);
      await sleep(2000);
      const after = await evaluate(marionette, STREAM_STATE);
      const rtcRate = rateSample(before, after);
      check(
        'WebRTC frames and playback speed normal',
        after.via === 'rtc' &&
          after.width > 0 &&
          Number.isFinite(rtcRate.fps) &&
          rtcRate.fps >= MIN_FPS &&
          Number.isFinite(rtcRate.speed) &&
          rtcRate.speed >= MIN_SPEED &&
          rtcRate.speed <= MAX_SPEED,
        `fps=${Number.isFinite(rtcRate.fps) ? rtcRate.fps.toFixed(1) : 'n/a'} speed=${Number.isFinite(rtcRate.speed) ? rtcRate.speed.toFixed(2) : 'n/a'}`,
      );

      // 穩定播放時影片上面不可以疊別的東西：工具列淡出後要真的不見，沒在用的 <video> 不參與合成
      await sleep(1500);
      const layers = await evaluate(marionette, `
        return [].slice.call(document.querySelectorAll('.surface video, .tools, .cover, .textbar, .tap')).filter(function (e) {
          var s = window.getComputedStyle(e);
          return s.display !== 'none' && s.visibility !== 'hidden';
        }).map(function (e) { return e.className || e.tagName; });`);
      check('only one video is composited while playing', layers.length === 1 && /rtc/.test(layers[0]), JSON.stringify(layers));

      // 切到別的分頁再回來：背景那段時間不能當成直連沒有畫面
      const page = await marionette.command('WebDriver:GetWindowHandle', {}, 3000);
      const tab = await marionette.command('WebDriver:NewWindow', { type: 'tab', focus: true }, 5000);
      await marionette.command('WebDriver:SwitchToWindow', { handle: tab.handle, name: tab.handle, focus: true }, 5000);
      await sleep(3500);
      await marionette.command('WebDriver:CloseWindow', {}, 5000);
      const handle = page?.value ?? page;
      await marionette.command('WebDriver:SwitchToWindow', { handle, name: handle, focus: true }, 5000);
      await evaluate(marionette, TOUCH_INSTALL);
      const hiddenSeen = harness.lines.length;
      await sleep(1500);
      const returned = await evaluate(marionette, STREAM_STATE);
      check('still on WebRTC after 3.5 s in another tab', returned.via === 'rtc' && !returned.paused, `${streamDetail(returned)} ${harness.lines.slice(hiddenSeen).filter((l) => l.includes('compat')).join(' ')}`);

      const closed = await evaluate(
        marionette,
        `var c = window.vipleCompat; if (!c || !c.rtc || !c.rtc.pc) return false; c.rtc.pc.close(); return true;`,
      );
      check('WebRTC peer connection closed', closed === true);
      const closeAt = Date.now();
      let base = null;
      let last = null;
      let backOk = false;
      while (Date.now() - closeAt <= MSE_BACK_MS) {
        last = await evaluate(marionette, STREAM_STATE);
        if (last && last.via === 'ws' && !last.rtcActive && last.started && last.ready >= 2 && last.width > 0 && !last.paused) {
          if (!base) {
            base = last;
          } else if (Date.now() - closeAt >= 300 && last.time > base.time + 0.05 && (base.frames === null || last.frames === null || last.frames > base.frames)) {
            backOk = true;
            break;
          }
        } else {
          base = null;
        }
        await sleep(50);
      }
      const backElapsed = Date.now() - closeAt;
      check('back to MSE within 3 s and moving', backOk && backElapsed <= MSE_BACK_MS, `elapsed=${backElapsed}ms ${streamDetail(last)}`);

      const stopMark = harness.lines.length;
      await evaluate(marionette, `var c = window.vipleCompat; if (!c || !c.finish) return false; c.finish(); return true;`);
      await waitForLog(harness.lines, stopMark, /\[session\] ended/, 5000);
      await sleep(100);
    } else {
      console.log('skip direct WebRTC (no OpenH264 plugin)');
    }

    await navigate(marionette, `${baseUrl}/compat-nortc.html`);
    const list2 = await waitForValue(marionette, 8000, LIST_BODY, listOk);
    check('application list shown without RTCPeerConnection', list2.ok, list2.ok ? '' : JSON.stringify(list2.value));
    const noRtc = await evaluate(marionette, `return typeof window.RTCPeerConnection === 'undefined';`);
    check('RTCPeerConnection is absent', noRtc === true);

    const noRtcMark = harness.lines.length;
    await clickSelector(marionette, 'button.poster');
    const firstMse = await waitForValue(
      marionette,
      12000,
      STREAM_STATE,
      (s) => !!s && s.started && s.ready >= 2 && s.width > 0 && !s.paused && s.via === 'ws' && !s.rtcActive,
    );
    check('first MSE picture without RTCPeerConnection', firstMse.ok, firstMse.ok ? streamDetail(firstMse.value) : streamDetail(firstMse.value));

    await sleep(800);
    const mseBefore = await evaluate(marionette, STREAM_STATE);
    let stayedWs = mseBefore && mseBefore.via === 'ws' && !mseBefore.rtcActive;
    let mseAfter = mseBefore;
    for (let i = 0; i < 10; i++) {
      await sleep(250);
      mseAfter = await evaluate(marionette, STREAM_STATE);
      if (!mseAfter || mseAfter.via !== 'ws' || mseAfter.rtcActive) stayedWs = false;
    }
    const mseRate = rateSample(mseBefore, mseAfter);
    check('stays on MSE throughout without RTCPeerConnection', !!stayedWs && mseAfter.via === 'ws' && !mseAfter.rtcActive, `via=${mseAfter.via} rtcActive=${mseAfter.rtcActive}`);
    check(
      'MSE frames and playback speed normal',
      mseAfter.width > 0 &&
        !mseAfter.paused &&
        Number.isFinite(mseRate.fps) &&
        mseRate.fps >= MIN_FPS &&
        Number.isFinite(mseRate.speed) &&
        mseRate.speed >= MIN_SPEED &&
        mseRate.speed <= MAX_SPEED,
      `fps=${Number.isFinite(mseRate.fps) ? mseRate.fps.toFixed(1) : 'n/a'} speed=${Number.isFinite(mseRate.speed) ? mseRate.speed.toFixed(2) : 'n/a'}`,
    );
    const rtcLines = harness.lines.slice(noRtcMark).filter((line) => line.includes('[rtc]'));
    check('no WebRTC attempt without RTCPeerConnection', rtcLines.length === 0, rtcLines[0] || '');

    await runTouchChecks(marionette, harness);

    // 沒有 MediaSource（舊 iPhone）：只走 WebRTC，中途斷線要自己接回來
    await navigate(marionette, `${baseUrl}/compat-nomse.html`);
    const list3 = await waitForValue(marionette, 8000, LIST_BODY, listOk);
    check('application list shown without MediaSource', list3.ok && !list3.value.bad, JSON.stringify(list3.value));
    await clickSelector(marionette, 'button.poster');
    const direct = (s) => !!s && s.width > 0 && !s.paused && s.via === 'rtc' && s.rtcActive;
    const firstDirect = await waitForValue(marionette, 12000, STREAM_STATE, direct);
    check('picture over WebRTC without MediaSource', firstDirect.ok, streamDetail(firstDirect.value));
    const directBefore = await evaluate(marionette, STREAM_STATE);
    await sleep(2000);
    const directRate = rateSample(directBefore, await evaluate(marionette, STREAM_STATE));
    check('frames normal without MediaSource', directRate.fps >= MIN_FPS, `fps=${Number(directRate.fps).toFixed(1)}`);
    const cutAt = Date.now();
    await evaluate(marionette, 'window.vipleCompat.rtc.pc.close(); return true;');
    await sleep(400);
    const again = await waitForValue(marionette, 10000, STREAM_STATE, direct);
    const fitText = `return String(localStorage.getItem('viple.compat.fit.rtc'));`;
    const kept = await evaluate(marionette, fitText);
    check('a device that keeps up is not stepped down', !/"fps":(20|30)/.test(kept), kept);
    check('reconnects without MediaSource', again.ok, `elapsed=${Date.now() - cutAt}ms ${streamDetail(again.value)}`);

    // 畫得出來的張數遠少於收到的：先降到 30 張（優先守 30 張，不直跳 20），下一場直接從記住的等級開始
    await navigate(marionette, `${baseUrl}/compat-weak.html`);
    await waitForValue(marionette, 8000, LIST_BODY, listOk);
    const weakMark = harness.lines.length;
    await clickSelector(marionette, 'button.poster');
    const weakLines = (re) => harness.lines.slice(weakMark).filter((line) => re.test(line));
    const weakBy = Date.now() + 20000;
    while (Date.now() < weakBy && !weakLines(/compat fps /).length) await sleep(250);
    const lowered = weakLines(/compat fps /);
    check('steps down to 30 fps first', lowered.length === 1 && /compat fps 30 slow/.test(lowered[0]), lowered.join(' | '));
    await sleep(500);
    const saved = await evaluate(marionette, fitText);
    check('remembers the level that fits', /"fps":30/.test(saved) && /"fails":1/.test(saved), saved);
    await navigate(marionette, `${baseUrl}/compat-weak.html`);
    await waitForValue(marionette, 8000, LIST_BODY, listOk);
    await clickSelector(marionette, 'button.poster');
    const startBy = Date.now() + 5000;
    while (Date.now() < startBy && weakLines(/ start=\d+p/).length < 2) await sleep(250);
    const starts = weakLines(/ start=\d+p/).map((line) => (/ start=(\S+)/.exec(line) || [])[1]);
    check('next session starts at the remembered level', starts.length === 2 && /p60$/.test(starts[0]) && /p30$/.test(starts[1]), starts.join(' '));

        console.log(`compat check finished in ${Math.round((Date.now() - started) / 1000)} s`);
      })(),
      timeoutPromise,
    ]);
  } catch (error) {
    // 失敗時把閘道最後的紀錄印出來，不然只知道哪一步沒過
    for (const line of (harness?.lines ?? []).filter((l) => /\[(rtc|page|session|input)\]/.test(l)).slice(-25)) console.log('  gateway: ' + line);
    throw error;
  } finally {
    clearTimeout(timeoutTimer);
    try {
      marionette?.close();
    } catch {
      /* 已經關了 */
    }
    if (firefox) {
      killTree(firefox.proc, process.platform !== 'win32');
      await waitExit(firefox.proc, 1500);
    }
    if (harness) {
      try {
        harness.proc.stdin.end();
      } catch {
        /* 已經關了 */
      }
      killTree(harness.proc);
      await waitExit(harness.proc, 1500);
    }
    for (const relay of relays) {
      try {
        relay.close();
      } catch {
        /* 已經關了 */
      }
    }
    if (host) await host.close();
    try {
      fs.rmSync(tempDir, { recursive: true, force: true, maxRetries: 10, retryDelay: 100 });
    } catch {
      /* 暫存資料夾刪不掉時不留失敗以外的東西；下次 temp 會清 */
    }
  }
}

async function main() {
  let args;
  let tempDir = null;
  try {
    args = parseArgs(process.argv.slice(2));
    for (const [label, target, kind] of [
      ['firefox', args.firefox, 'file'],
      ['page_harness', args.harness, 'file'],
      ['h264', args.h264, 'file'],
      ['cert', args.cert, 'file'],
      ['key', args.key, 'file'],
      ['assets', args.assets, 'dir'],
      ...(args.openh264 ? [['openh264', args.openh264, 'dir']] : []),
    ]) {
      let stat = null;
      try {
        stat = fs.statSync(target);
      } catch {
        stat = null;
      }
      if (!stat || (kind === 'file' ? !stat.isFile() : !stat.isDirectory())) {
        throw new Error(`bad ${label} path`);
      }
    }
    tempDir = fs.mkdtempSync(path.join(os.tmpdir(), 'viple-compat-check-'));
    const profileDir = path.join(tempDir, 'firefox');
    const stateDir = path.join(tempDir, 'state');
    const assetsDir = path.join(tempDir, 'assets');
    fs.mkdirSync(profileDir, { recursive: true });
    fs.mkdirSync(stateDir, { recursive: true });
    const harnessPort = args.startPort;
    const hostPort = args.startPort + 1;
    const marionettePort = args.startPort + 2;
    await runChecks(args, tempDir, { profileDir, stateDir, assetsDir, harnessPort, hostPort, marionettePort });
  } catch (error) {
    if (!(error instanceof CheckFailure)) {
      failed++;
      console.log('FAIL ' + (error && error.message ? error.message : String(error)));
    }
    if (tempDir) {
      try {
        fs.rmSync(tempDir, { recursive: true, force: true, maxRetries: 10, retryDelay: 100 });
      } catch {
        /* 已經清了 */
      }
    }
  }
  process.exit(failed ? 1 : 0);
}

const isMain = process.argv[1] && import.meta.url === pathToFileURL(path.resolve(process.argv[1])).href;
if (isMain) {
  main();
}
