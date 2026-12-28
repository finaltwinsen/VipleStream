// 端到端測試的瀏覽器那一半：用 headless Chrome 打開真正的前端，配對、開始串流、送輸入，印出主控台訊息與畫面狀態。
// 用法：node page_check.mjs <chrome> <user-data-dir> <port> <配對碼> <auto|ws|rtc> [截圖檔]
// 閘道要先起好（page_harness，bindAddress 127.0.0.1）。Node 22 以上（內建 WebSocket）。
import { spawn } from 'node:child_process';
import { writeFileSync } from 'node:fs';

const [chrome, dir, port, code, transport, shot] = process.argv.slice(2);
const debugPort = Number(process.env.PAGE_DEBUG_PORT || 48790);
const sleep = (ms) => new Promise((r) => setTimeout(r, ms));
const proc = spawn(chrome, [
  '--headless=new', `--remote-debugging-port=${debugPort}`, `--user-data-dir=${dir}`, '--ignore-certificate-errors',
  '--allow-loopback-in-peer-connection', '--disable-features=WebRtcHideLocalIpsWithMdns', '--autoplay-policy=no-user-gesture-required',
  '--no-first-run', '--window-size=1280,720', 'about:blank',
], { stdio: 'ignore' });

let failed = 0;
const check = (name, ok, extra = '') => {
  if (!ok) failed++;
  console.log((ok ? 'ok   ' : 'FAIL ') + name, extra);
};

try {
  let target;
  for (let i = 0; i < 50 && !target; i++) {
    await sleep(200);
    target = await fetch(`http://127.0.0.1:${debugPort}/json`).then((r) => r.json()).then((l) => l.find((t) => t.type === 'page')).catch(() => null);
  }
  const ws = new WebSocket(target.webSocketDebuggerUrl);
  await new Promise((r) => (ws.onopen = r));
  let id = 0;
  const waiting = new Map();
  const logs = [];
  ws.onmessage = (e) => {
    const m = JSON.parse(e.data);
    if (m.id) {
      waiting.get(m.id)?.(m.result ?? m.error);
      waiting.delete(m.id);
    } else if (m.method === 'Runtime.consoleAPICalled') {
      logs.push(m.params.args.map((a) => a.value ?? a.description).join(' '));
    } else if (m.method === 'Runtime.exceptionThrown') {
      logs.push('EXCEPTION ' + (m.params.exceptionDetails.exception?.description || m.params.exceptionDetails.text));
    } else if (m.method === 'Log.entryAdded') {
      logs.push(`${m.params.entry.level} ${m.params.entry.text}`);
    } else if (m.method === 'Page.javascriptDialogOpening') {
      // 串流中離開頁面會有 beforeunload 確認；headless 沒有人按，直接接受才不會卡在最後一步
      ws.send(JSON.stringify({ id: 0, method: 'Page.handleJavaScriptDialog', params: { accept: true } }));
    }
  };
  const cdp = (method, params = {}) => new Promise((r) => {
    waiting.set(++id, r);
    ws.send(JSON.stringify({ id, method, params }));
  });
  const js = async (expression) => (await cdp('Runtime.evaluate', { expression, awaitPromise: true, returnByValue: true })).result?.value;
  const until = async (expression, ms = 8000) => {
    for (let t = 0; t < ms; t += 200) {
      if (await js(expression)) return true;
      await sleep(200);
    }
    return false;
  };
  const key = async (k, keyCode) => {
    for (const type of ['keyDown', 'keyUp']) await cdp('Input.dispatchKeyEvent', { type, key: k, code: k.length === 1 && /\d/.test(k) ? 'Digit' + k : k, windowsVirtualKeyCode: keyCode, text: type === 'keyDown' && k.length === 1 ? k : undefined });
  };

  await cdp('Runtime.enable');
  await cdp('Log.enable');
  await cdp('Page.enable');
  await cdp('Page.addScriptToEvaluateOnNewDocument', { source: `try { localStorage.setItem('viple.settings', JSON.stringify({ transport: '${transport}', noticeSeen: true })) } catch {}
    window.pcs = []; const Real = RTCPeerConnection; window.RTCPeerConnection = class extends Real { constructor(...a) { super(...a); pcs.push(this); } };
    window.__appsFetches = 0;
    const realFetch = window.fetch.bind(window);
    window.fetch = function (input, init) {
      const url = typeof input === 'string' ? input : (input && input.url) || '';
      if (/(^|\\/)api\\/apps(\\?|$)/.test(url)) {
        let big = false;
        try { big = localStorage.getItem('viple.test.big') === '1'; } catch (e) {}
        if (big) {
          window.__appsFetches++;
          const now = Math.floor(Date.now() / 1000);
          const apps = [
            { id: 101, title: 'Older', source: 'steam-auto', lastPlayed: now - 120, playtime: 5 },
            { id: 102, title: 'Newer', source: 'steam-auto', lastPlayed: now - 60, playtime: 5 },
          ];
          for (let i = 103; i <= 116; i++) apps.push({ id: i, title: 'Game ' + i, source: 'steam-auto', lastPlayed: 0, playtime: 0 });
          return Promise.resolve(new Response(JSON.stringify(apps), { status: 200, headers: { 'Content-Type': 'application/json' } }));
        }
      }
      return realFetch(input, init);
    };` });
  const url = `https://localhost:${port}/`;
  await cdp('Page.navigate', { url });
  check('pairing page', await until(`!!document.querySelector('.slots')`));
  for (const d of code) await key(d, d.charCodeAt(0));
  await key('Enter', 13);
  check('application list', await until(`document.querySelectorAll('button.poster').length === 2`));
  check('cover art', await until(`document.querySelectorAll('.art.ok').length === 2`));

  // 12 個以上才有過濾列；過濾列按鈕不是 poster，瀏覽器沒有 VR／平面分頁
  await js(`localStorage.setItem('viple.test.big', '1')`);
  await cdp('Page.reload');
  check('filter bar shows with 12 or more apps', await until(`document.querySelectorAll('button.poster').length === 16 && !!document.querySelector('.filters')`));
  check('filter buttons are not posters', (await js(`document.querySelectorAll('.filters button.poster').length`)) === 0);
  if (shot) writeFileSync(shot.replace(/(\.\w+)?$/, '_list$1'), Buffer.from((await cdp('Page.captureScreenshot', { format: 'png' })).data, 'base64'));
  check('only all, recent and not played tabs', await js(`!!document.querySelector('.filters [data-tab="recent"]') && !!document.querySelector('.filters [data-tab="new"]') && !document.querySelector('.filters [data-tab="vr"]') && !document.querySelector('.filters [data-tab="flat"]')`));
  await js(`document.querySelector('.filters [data-tab="recent"]').click()`);
  check('recent tab is newest first', await until(`document.querySelectorAll('button.poster').length === 2 && document.querySelector('button.poster .name').textContent === 'Newer'`));
  await js(`document.querySelector('.filters [data-tab="new"]').click()`);
  check('not played tab has 14 games', await until(`document.querySelectorAll('button.poster').length === 14`));
  await js(`(() => { const i = document.querySelector('.filters input'); i.focus(); i.value = 'Game 11'; i.dispatchEvent(new Event('input', { bubbles: true })); })()`);
  check('typing filters after the debounce', await until(`document.querySelectorAll('button.poster').length === 7`, 2000));
  await js(`(() => { const i = document.querySelector('.filters input'); i.value = 'zzz'; i.dispatchEvent(new Event('input', { bubbles: true })); })()`);
  check('empty result keeps focus in the search box', await until(`document.querySelectorAll('button.poster').length === 0 && !document.querySelector('.filter-empty').hidden && document.activeElement === document.querySelector('.filters input')`, 2000));
  await js(`document.querySelector('.filter-empty button').click()`);
  check('show all clears tab and search', await until(`document.querySelectorAll('button.poster').length === 16 && document.querySelector('.filters input').value === '' && document.querySelector('.filters [data-tab="all"]').getAttribute('aria-checked') === 'true'`));
  await js(`(() => { const i = document.querySelector('.filters input'); i.focus(); i.value = 'zzz'; i.dispatchEvent(new Event('input', { bubbles: true })); })()`);
  check('typing finds nothing', await until(`document.querySelectorAll('button.poster').length === 0`, 2000));
  await cdp('Input.dispatchKeyEvent', { type: 'keyDown', key: 'Escape', code: 'Escape', windowsVirtualKeyCode: 27 });
  await cdp('Input.dispatchKeyEvent', { type: 'keyUp', key: 'Escape', code: 'Escape', windowsVirtualKeyCode: 27 });
  check('Esc clears the search first', await until(`document.querySelectorAll('button.poster').length === 16 && document.querySelector('.filters input').value === ''`));
  check('tab and typing do not fetch apps again', (await js(`window.__appsFetches`)) === 1);
  await js(`localStorage.removeItem('viple.test.big')`);
  await cdp('Page.reload');
  check('filter bar hidden under 12 apps', await until(`document.querySelectorAll('button.poster').length === 2 && !document.querySelector('.filters')`));

  await js(`document.querySelector('button.poster').click()`);
  check('canvas has the video size', await until(`document.querySelector('canvas')?.width === 1280`, 10000), await js(`document.querySelector('canvas')?.width`));
  await sleep(6000);
  const box = await js(`(() => { const r = document.querySelector('canvas').getBoundingClientRect(); return [r.x + r.width / 2, r.y + r.height / 2]; })()`);
  await cdp('Input.dispatchMouseEvent', { type: 'mouseMoved', x: box[0], y: box[1] });
  await cdp('Input.dispatchMouseEvent', { type: 'mousePressed', x: box[0], y: box[1], button: 'left', clickCount: 1 });
  await cdp('Input.dispatchMouseEvent', { type: 'mouseReleased', x: box[0], y: box[1], button: 'left', clickCount: 1 });
  await cdp('Input.dispatchKeyEvent', { type: 'rawKeyDown', key: 'a', code: 'KeyA', windowsVirtualKeyCode: 65 });
  await cdp('Input.dispatchKeyEvent', { type: 'keyUp', key: 'a', code: 'KeyA', windowsVirtualKeyCode: 65 });
  await sleep(1000);
  if (shot) {
    const png = await cdp('Page.captureScreenshot', { format: 'png' });
    writeFileSync(shot, Buffer.from(png.data, 'base64'));
  }
  const drawn = `(() => { const c = document.createElement('canvas'); c.width = c.height = 64; const x = c.getContext('2d'); x.drawImage(document.querySelector('canvas'), 0, 0, 64, 64); return x.getImageData(0, 0, 64, 64).data.join(); })()`;
  const moving = async () => {
    const a = await js(drawn);
    await sleep(500);
    return a !== await js(drawn);
  };
  check('picture is moving', await moving());
  if (transport !== 'ws') {
    check('video comes over WebRTC', logs.some((l) => l.includes('video-source rtc')));
    // WebRTC 突然沒了：要自動退回 WebSocket，畫面繼續動
    await js(`pcs.at(-1).close()`);
    await sleep(6000);
    check('picture still moves after WebRTC is gone', await moving());
  }
  console.log(logs.join('\n'));
  check('no exceptions', !logs.some((l) => l.startsWith('EXCEPTION')));
  // 按住一個鍵就離開：閘道要自己放開
  await cdp('Input.dispatchKeyEvent', { type: 'rawKeyDown', key: 'b', code: 'KeyB', windowsVirtualKeyCode: 66 });
  await sleep(300);
  await Promise.race([cdp('Page.navigate', { url: 'about:blank' }), sleep(3000)]);
  await sleep(1000);
  await Promise.race([cdp('Browser.close'), sleep(1500)]);
  ws.close();
} catch (e) {
  console.error(e);
  failed++;
} finally {
  proc.kill();
}
process.exit(failed ? 1 : 0);
