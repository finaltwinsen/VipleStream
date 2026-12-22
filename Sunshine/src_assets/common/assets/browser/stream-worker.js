// 串流用的 worker：WebSocket、影像、聲音都在這裡，主執行緒只管介面與輸入。

import { Link } from './link.js';
import { VideoPipe } from './video.js';
import { AudioPipe } from './audio-pipe.js';

const FB_MS = 250;

let link = null;
let start = null;
let rtc = null; // 主執行緒量到的 {loss, rtt, jb}
let restartTimer = 0;
let hidden = false; // 分頁在背景
let lastDropped = 0;
let lastDecoded = 0;
const last = { at: 0, drawn: 0, decoded: 0, dropped: 0, bytes: 0 };

const post = (m, t) => self.postMessage(m, t || []);
const event = (e) => post({ k: 'event', e });

const audio = new AudioPipe(event);
const video = new VideoPipe({
  requestKey: () => link?.json({ t: 'idr' }),
  onFirst: (via) => post({ k: 'first', via }),
  onSize: (w, h) => post({ k: 'size', w, h }),
  onFatal: (codec) => post({ k: 'fatal', codec }),
  onEvent: event,
});

function openLink(url) {
  link = new Link(url, {
    hello: () => {
      video.relink();
      audio.relink();
      // 「接手」是使用者對當下那個人說的，只能用一次。留在 start 裡的話，之後每次自動重連
      // 都會不經詢問搶走後來才開始用的人。萬一這一則沒送到，下次收到 busy 再問一次就好。
      const m = start;
      if (m.takeover) start = { ...m, takeover: false };
      return m;
    },
    onJson: (m) => {
      if (m.t === 'video') video.configure(m);
      post({ k: 'msg', m });
    },
    onBinary: (b) => {
      if (b.byteLength < 1) return;
      const type = new Uint8Array(b, 0, 1)[0];
      if (type === 1) video.packet(b);
      else if (type === 2) audio.packet(b);
    },
    onState: (s) => {
      if (s.state !== 'open') rtc = null;
      post({ k: 'link', state: s.state, attempt: s.attempt });
    },
  });
  link.start();
}

setInterval(() => {
  if (!link?.open || !video.config) return;
  const c = video.count;
  const fb = {
    t: 'fb',
    dec: c.decoded - lastDecoded,
    drop: c.dropped - lastDropped,
    q: video.decoder ? video.decoder.decodeQueueSize : 0,
    loss: rtc ? rtc.loss : 0,
    rtt: Math.round(rtc && rtc.rtt ? rtc.rtt : link.rtt),
    jb: rtc ? rtc.jb : 0,
    // 讓閘道知道 WebRTC 的畫面真的出來了；RTP 收得到但解不出來時，閘道從自己那邊看不出差別
    via: video.source,
  };
  lastDecoded = c.decoded;
  lastDropped = c.dropped;
  // WebRTC 的影像沒有我們的標頭。舊值一直重送會被算成越來越長的排隊延遲，所以不帶。
  if (video.source === 'ws' && video.ack) {
    fb.frame = video.ack.frame;
    fb.at = video.ack.at;
  }
  // 分頁切到背景時瀏覽器會停止解碼，不是解不出來
  if (hidden) fb.hid = true;
  link.json(fb);
}, FB_MS);

setInterval(() => {
  const now = performance.now();
  const c = video.count;
  const s = (now - last.at) / 1000;
  const bytes = link ? link.bytes : 0;
  post({
    k: 'stats',
    fps: (c.drawn - last.drawn) / s,
    decoded: (c.decoded - last.decoded) / s,
    dropped: c.dropped - last.dropped,
    wsKbps: Math.max(0, bytes - last.bytes) * 8 / 1000 / s,
    decodeMs: video.source === 'ws' ? video.decodeMs : 0,
    accel: video.accel,
    source: video.source,
    rtt: link ? link.rtt : 0,
    audio: audio.info,
    audioLost: audio.lost,
  });
  Object.assign(last, { at: now, drawn: c.drawn, decoded: c.decoded, dropped: c.dropped, bytes });
}, 1000);

self.onmessage = (ev) => {
  const d = ev.data;
  switch (d.k) {
    case 'init':
      video.attach(d.canvas);
      if (d.audioPort) audio.setPort(d.audioPort);
      start = d.start;
      openLink(d.url);
      break;
    case 'in':
      link?.binary(d.b);
      break;
    case 'move':
      // 送不出去時還一直塞滑鼠位置，恢復後游標會慢動作重播一遍
      if (link && link.buffered < 8192) link.binary(d.b);
      break;
    case 'json':
      link?.json(d.m);
      break;
    case 'readable':
      video.readable(d.stream);
      break;
    case 'rtc':
      rtc = d.s;
      break;
    case 'audio':
      audio.packet(d.b);
      break;
    case 'audioOn':
      audio.setEnabled(d.on);
      break;
    case 'hidden':
      hidden = d.on;
      break;
    case 'retry':
      link?.retryNow();
      break;
    case 'restart': {
      // 換設定：照協定先正常離開，再用新參數開始。舊的先送完 stop 才連新的，
      // 不然閘道會看到同一個裝置同時有兩個場次。
      const url = link.url;
      link.stop({ t: 'stop', quit: false });
      start = d.start;
      clearTimeout(restartTimer);
      restartTimer = setTimeout(() => openLink(url), 400);
      break;
    }
    case 'bye':
      clearTimeout(restartTimer);
      link?.stop({ t: 'stop', quit: !!d.quit });
      video.dispose();
      audio.dispose();
      setTimeout(() => {
        post({ k: 'bye' });
        self.close();
      }, 150);
      break;
  }
};
