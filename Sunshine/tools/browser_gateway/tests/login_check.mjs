// 驗證碼登入的端到端檢查：真的閘道（正式執行檔）＋假主機＋headless Chrome 打開正式頁面，不連任何真的主機。
// 用法：node login_check.mjs <chrome> <閘道執行檔> <assets 資料夾> <憑證 PEM> <私鑰 PEM> <暫存資料夾> [起始埠]
// 起始埠會用到連續三個（閘道、假主機、Chrome 偵錯）。成功回 0。
import { spawn } from 'node:child_process';
import { createHash, randomBytes } from 'node:crypto';
import fs from 'node:fs';
import http from 'node:http';
import path from 'node:path';

const [chrome, gateway, assetsDir, cert, key, dir, first = '48950'] = process.argv.slice(2);
const port = Number(first);
const sleep = (ms) => new Promise((r) => setTimeout(r, ms));
const base = `https://localhost:${port}/`;
let failed = 0;
const check = (name, ok, extra = '') => {
  if (!ok) failed++;
  console.log((ok ? 'ok   ' : 'FAIL ') + name, ok ? '' : extra);
};

const state = { otp: 'off', right: '111111', used: new Set(), asked: 0 };
const host = http.createServer((req, res) => {
  const send = (type, body) => {
    res.writeHead(200, { 'Content-Type': type, 'Content-Length': Buffer.byteLength(body), Connection: 'close' });
    res.end(body);
  };
  const xml = (x) => send('application/xml', `<root status_code="200">${x}</root>`);
  if (req.url.startsWith('/serverinfo')) xml('<hostname>LoginHost</hostname><currentgame>0</currentgame>');
  else if (req.url.startsWith('/applist')) xml('<App><AppTitle>Desktop</AppTitle><ID>1</ID></App>');
  else if (req.url === '/viple/browser/otp/state') send('application/json', JSON.stringify({ state: state.otp }));
  else if (req.url === '/viple/browser/otp') {
    const code = req.headers['x-viple-browser-otp'];
    const ok = state.otp === 'on' && code === state.right && !state.used.has(code);
    state.asked++;
    if (ok) state.used.add(code);
    send('application/json', JSON.stringify({ ok }));
  } else {
    res.writeHead(404, { Connection: 'close' });
    res.end();
  }
});
await new Promise((r) => host.listen(port + 1, '127.0.0.1', r));

const stateDir = path.join(dir, 'state');
fs.rmSync(dir, { recursive: true, force: true });
fs.mkdirSync(stateDir, { recursive: true });
const salt = randomBytes(16);
fs.writeFileSync(path.join(stateDir, 'pair.json'), JSON.stringify({
  salt: salt.toString('hex'), hash: createHash('sha256').update(Buffer.concat([salt, Buffer.from('12345678')])).digest('hex'),
  expires: Math.floor(Date.now() / 1000) + 600, tries: 0,
}));
const log = [];
const gw = spawn(gateway, [], { stdio: ['pipe', 'pipe', 'pipe'], windowsHide: true });
gw.stdout.on('data', (d) => log.push(String(d)));
gw.stderr.on('data', (d) => log.push(String(d)));
gw.stdin.write(JSON.stringify({
  port, httpPort: port + 1, token: randomBytes(24).toString('hex'), stateDir, assetsDir: path.resolve(assetsDir),
  certPem: fs.readFileSync(cert, 'utf8'), keyPem: fs.readFileSync(key, 'utf8'), logLevel: 2, version: 'login-check',
  bindAddress: '127.0.0.1', addressFamily: 'ipv4',
}) + '\n');
const browser = spawn(chrome, ['--headless=new', `--remote-debugging-port=${port + 2}`, `--user-data-dir=${path.resolve(dir, 'profile')}`,
  '--ignore-certificate-errors', '--mute-audio', '--no-first-run', '--lang=en-US', '--window-size=1280,720', 'about:blank'], { stdio: 'ignore' });

async function openTab(url) {
  const t = await fetch(`http://127.0.0.1:${port + 2}/json/new?about:blank`, { method: 'PUT' }).then((r) => r.json());
  const ws = new WebSocket(t.webSocketDebuggerUrl);
  await new Promise((r) => (ws.onopen = r));
  let id = 0;
  const waiting = new Map();
  ws.onmessage = (e) => {
    const m = JSON.parse(e.data);
    if (m.id) waiting.get(m.id)?.(m.result ?? m.error);
  };
  const cdp = (method, params = {}) => new Promise((r) => {
    waiting.set(++id, r);
    ws.send(JSON.stringify({ id, method, params }));
  });
  const js = async (expression) => (await cdp('Runtime.evaluate', { expression, awaitPromise: true, returnByValue: true })).result?.value;
  const tab = {
    cdp, js, id: t.id,
    async until(expression, ms = 8000) {
      for (let n = 0; n < ms; n += 100) {
        if (await js(expression)) return true;
        await sleep(100);
      }
      return false;
    },
    async type(text) {
      for (const c of text) await cdp('Input.dispatchKeyEvent', { type: 'keyDown', key: c, text: c }).then(() => cdp('Input.dispatchKeyEvent', { type: 'keyUp', key: c }));
      await cdp('Input.dispatchKeyEvent', { type: 'keyDown', key: 'Enter' });
      await cdp('Input.dispatchKeyEvent', { type: 'keyUp', key: 'Enter' });
    },
    text: () => js('document.body.innerText'),
    async shot(name) {
      const r = await cdp('Page.captureScreenshot');
      fs.writeFileSync(path.join(dir, name + '.png'), Buffer.from(r.data, 'base64'));
    },
    close: () => fetch(`http://127.0.0.1:${port + 2}/json/close/${t.id}`),
  };
  await cdp('Page.navigate', { url });
  return tab;
}
const slots = (n) => `document.querySelectorAll('.slots i').length === ${n}`;
const LIST = `document.body.innerText.includes('LoginHost')`;
const status = (tab, url) => tab.js(`fetch(${JSON.stringify(url)}).then(r => r.status)`);
const wsOpens = (tab) => tab.js(`new Promise(r => { const w = new WebSocket('wss://localhost:${port}/api/ws'); w.onopen = () => { w.close(); r(true); }; w.onerror = () => r(false); })`);

try {
  for (let i = 0; i < 50; i++) {
    if (await fetch(`http://127.0.0.1:${port + 2}/json`).then(() => true, () => false) && log.join('').includes('listening on port')) break;
    await sleep(200);
  }
  const a = await openTab(base);
  check('first visit asks for the pairing code', await a.until(slots(8)));
  await a.type('111111');
  check('six digits are not sent for pairing', (await a.js(slots(8))) && state.asked === 0);
  await a.cdp('Page.reload');
  await a.until(slots(8));
  await a.type('12345678');
  check('without an authenticator the list opens after pairing', await a.until(LIST), await a.text());

  state.otp = 'on';
  await sleep(2100);
  await a.cdp('Page.reload');
  check('a paired browser is asked for the code', await a.until(slots(6)), await a.text());
  check('nothing about the host is shown', !(await a.js(LIST)));
  await a.shot('login');
  check('requests are refused', (await status(a, 'api/me')) === 403 && (await status(a, 'api/apps')) === 403);
  check('the stream connection is refused', !(await wsOpens(a)));
  await a.type('999999');
  check('a wrong code is explained', await a.until(`document.querySelector('.error').textContent.includes('wrong or was already used')`), await a.text());
  await a.type('111111');
  check('the right code opens the list', await a.until(LIST), await a.text());
  check('the stream connection is accepted', await wsOpens(a));
  await a.cdp('Page.reload');
  await sleep(500);
  check('reloading does not ask again', await a.until(LIST), await a.text());
  await a.cdp('Page.navigate', { url: base + 'remote.html' });
  await sleep(1500);
  check('the remote page does not ask again', (await a.js('location.pathname')) === '/remote.html', await a.js('location.href'));

  const b = await openTab(base);
  check('a new tab asks again', await b.until(slots(6)), await b.text());
  await b.type('111111');
  check('a used code is refused', await b.until(`document.querySelector('.error').textContent.length > 0`) && await b.js(slots(6)));
  state.right = '222222';
  await b.type('222222');
  check('the next code works', await b.until(LIST), await b.text());
  const c = await openTab(base + 'compat.html');
  check('the compatibility page asks in a new tab', await c.until(`!!document.querySelector('input.code') && document.body.innerText.includes('6-digit')`), await c.text());
  await c.shot('compat');
  const d = await openTab(base + 'remote.html');
  check('the remote page in a new tab asks', await d.until(slots(6)), await d.text());
  state.right = '333333';
  await d.type('333333');
  check('and returns to the remote page', await d.until(`location.pathname === '/remote.html'`), await d.js('location.href'));

  state.otp = 'locked';
  const e = await openTab(base);
  await e.until(slots(6));
  await sleep(2100);
  await e.type('444444');
  check('a locked host is explained', await e.until(`document.querySelector('.error').textContent.includes('locked')`), await e.text());
  state.otp = 'off';
  await sleep(2100);
  await e.cdp('Page.reload');
  check('turned off: opens straight away', await e.until(LIST), await e.text());
  const text = log.join('');
  check('codes never reach the log', !/111111|222222|333333|12345678/.test(text));
} finally {
  browser.kill();
  gw.kill();
  host.close();
  host.closeAllConnections();
}
console.log(failed ? `${failed} failed` : 'login_check: all passed');
process.exit(failed ? 1 : 0);
