// 串流用的 worker：WebSocket、影像、聲音都在這裡，主執行緒只管介面與輸入。

import { Link } from './link.js';
import { VideoPipe, passVideoWithMotion, encodedRtpTime } from './video.js';
import { AudioPipe } from './audio-pipe.js';
import { Unread } from './playout.js';
import { sampleHz } from './hz.js';

const FB_MS = 250;

let link = null;
let start = null;
let rtc = null; // 主執行緒量到的 {loss, rtt, jb}
let restartTimer = 0;
let hidden = false; // 分頁在背景
let wake = { until: 0, decoded: 0 }; // 剛回到前景：解碼器還沒重新開始
let direct = false; // 畫面由頁面的 <video> 直接播（WebRTC 影像軌），worker 不解碼也不畫圖
let mse = false; // 直接播改走 MediaSource：WebSocket 的編碼影格轉傳頁面，不進解碼器
let directOn = false; // 這次連線的 <video> 已經出現過畫面
let directFrames = 0; // 頁面回報 <video> 顯示過的張數（累計；fb 用差額）
let directLast = 0;
let directSize = 0;
let directBytes = 0;
const directSum = { secs: 0, fps: 0, decoded: 0, dropped: 0, undecoded: 0, stalls: 0, drawMs: 0, drawMax: 0, decodeMs: 0, target: 0 };
const clearDirectSum = () => {
  Object.assign(directSum, { secs: 0, fps: 0, decoded: 0, dropped: 0, undecoded: 0, stalls: 0, drawMs: 0, drawMax: 0, decodeMs: 0, target: 0 });
};
let lastDropped = 0;
let lastDecoded = 0;
const last = { at: 0, drawn: 0, blended: 0, decoded: 0, dropped: 0, behind: 0, undecoded: 0, stalls: 0, bytes: 0 };
const REPORT_MS = 30000;
const past = { at: performance.now(), drawn: 0, decoded: 0, dropped: 0, undecoded: 0, stalls: 0, empty: 0, blended: 0, still: 0, jam: 0, unsure: 0, lost: 0, gap: 0 };
let net = { got: 0, lost: 0, waited: 0, emitted: 0 }; // 這 30 秒 WebRTC 收到與掉的封包、在瀏覽器裡等了多久
const unread = new Unread();
let pictured = false; // 這一場出過畫面了

const post = (m, t) => self.postMessage(m, t || []);

// 車機瀏覽器沒有開發者工具，頁面自己的事件要送回主機的 log 才查得到。連不上的時候先留著，連回來再補送。
const MAX_NOTES = 40;
const STALL_MS = 1500;
// 閘道每秒至少有一則統計，聲音更密：這麼久什麼都沒有就是線路停了。真的判定斷線要 8 秒，先讓人看到提示、可以離開
const QUIET_MS = 2500;
const WAKE_MS = 5000;
let quietAt = 0;
let notes = [];
let ready = false;
const note = (e) => {
  if (ready && link?.open) link.json({ t: 'log', e });
  else if (notes.length < MAX_NOTES) {
    notes.push({ e, at: performance.now() });
    keep();
  }
};
// 沒連回來就把頁面關掉的話，這幾行由主執行緒存著，下一次開始串流時補送
const keep = () => {
  const now = performance.now();
  post({ k: 'unsent', list: notes.map((n) => ({ e: n.e, at: Date.now() - (now - n.at) })) });
};
const flushNotes = () => {
  ready = true;
  const now = performance.now();
  for (const n of notes.splice(0)) link.json({ t: 'log', e: `${n.e} (${((now - n.at) / 1000).toFixed(1)} s ago)` });
  keep();
};
const event = (e) => {
  post({ k: 'event', e });
  note(e);
};

const plainAudio = () => link?.json({ t: 'audio', f: 'adpcm' });
const audio = new AudioPipe(event, plainAudio, () => post({ k: 'noAudio' }));
audio.probe();
const video = new VideoPipe({
  requestKey: () => link?.json({ t: 'idr' }),
  onFirst: (via) => {
    // 這支在清單頁就先開好了：第一個 30 秒從第一張畫面算起，不然等待的時間會把張數拉低
    if (!pictured) past.at = performance.now();
    pictured = true;
    post({ k: 'first', via });
  },
  onSize: (w, h) => post({ k: 'size', w, h }),
  onCanvasLost: () => post({ k: 'canvasLost' }),
  onBlendOff: (why) => post({ k: 'blendOff', why }),
  onNoRtpTime: () => post({ k: 'noRtpTime' }),
  onFatal: (codec) => post({ k: 'fatal', codec }),
  onEvent: event,
  // 一整包（含 16 位元組標頭）直接 transfer 給頁面，不複製：頁面自己拆標頭，subarray 就是編碼資料
  onEncoded: (_f, buf, config) => {
    if (!mse) return;
    const whole = buf.byteOffset === 0 && buf.byteLength === buf.buffer.byteLength ? buf.buffer : buf.slice().buffer;
    post({ k: 'mseFrame', b: whole, config }, [whole]);
  },
});

function openLink(url) {
  link = new Link(url, {
    hello: () => {
      video.relink();
      audio.relink();
      if (direct) {
        directOn = false;
        directFrames = directLast = 0;
        directBytes = 0;
        clearDirectSum();
      }
      // 「接手」是使用者對當下那個人說的，只能用一次。留在 start 裡的話，之後每次自動重連
      // 都會不經詢問搶走後來才開始用的人。萬一這一則沒送到，下次收到 busy 再問一次就好。
      const m = start;
      if (m.takeover) start = { ...m, takeover: false };
      return m;
    },
    onJson: (m) => {
      if (m.t === 'video') video.configure(m);
      else if (m.t === 'fps') video.setFps?.(m.v); // 碼率撐不起時主機每兩張送一張，回來再恢復；不用關鍵幀
      post({ k: 'msg', m });
    },
    onBinary: (b) => {
      if (b.byteLength < 1) return;
      const u = new Uint8Array(b);
      const type = u[0];
      if (type === 1) {
        if (!direct || mse) video.packet(u);
      } else if (type === 2 || type === 4) audio.packet(b);
    },
    onState: (s) => {
      if (s.state !== 'open') {
        rtc = null;
        ready = false;
        if (direct) directOn = false;
      }
      if (s.state === 'waiting') note(`link lost ${s.why} attempt=${s.attempt}`);
      post({ k: 'link', state: s.state, attempt: s.attempt });
      if (s.state === 'open') {
        if (audio.plain) plainAudio(); // start 已經先送了
        flushNotes();
      }
    },
  });
  link.start();
}

// RTCRtpScriptTransform：聲音走 RTP 時把封包拿走；影像走 RTP 時先原樣往下送，再讀尾端的動態向量。
// 兩種用 options.k 分辨；沒有 options 的舊頁面只有聲音會用到。
let motionBad = false;
self.onrtctransform = async (e) => {
  if (e.transformer.options?.k === 'motion') {
    const prepare = (frame) => {
      if (!video.blender || !video.config) return null;
      const rtp = encodedRtpTime(frame);
      if (rtp === undefined) return null;
      // writer.write 之後 frame.data 會被轉走，先留一份原樣的位元流，畫面送出去後再解析尾端的向量
      return { rtp, data: frame.data.slice(0) };
    };
    await passVideoWithMotion(e.transformer, prepare, (_frame, ready) => {
      if (!ready) return;
      video.rtpMotion(new Uint8Array(ready.data), ready.rtp);
    }, (err) => {
      if (!motionBad) note(`motion transform skipped a frame: ${(err && (err.message || err.name)) || ''}`);
      motionBad = true;
    });
    return;
  }
  // WebRTC 的聲音走 RTP 時，封包從這裡進來。讀走就好，不寫回去：不需要瀏覽器自己解碼與播放
  const reader = e.transformer.readable.getReader();
  let told = false;
  let bad = false;
  try {
    for (;;) {
      const { value, done } = await reader.read();
      if (done) return;
      if (!told) {
        told = true;
        link?.json({ t: 'audio', f: 'rtp' }); // 收得到：閘道可以停掉 DataChannel 那一份了
      }
      try {
        audio.packet(value.data, 2);
      } catch (err) {
        // 只略過這一包：閘道已經不送另一份了，這裡停掉就整場沒有聲音
        if (!bad) note(`audio packet dropped: ${err.message}`);
        bad = true;
      }
    }
  } catch {
    // 連線關掉了
  }
};

let ticked = performance.now();
let wasHidden = false;
setInterval(() => {
  const now = performance.now();
  if (now - ticked > STALL_MS && !hidden && !wasHidden) note(`worker stalled ${Math.round(now - ticked)} ms`);
  ticked = now;
  wasHidden = hidden;
  const quiet = !!link?.open && !hidden && (video.first || directOn) && now - link.lastRx > QUIET_MS && now - video.shownAt > QUIET_MS;
  if (quiet !== !!quietAt) {
    if (quiet) quietAt = link.lastRx;
    else {
      if (link?.open) note(`no data for ${Math.round(link.lastRx - quietAt)} ms`);
      quietAt = 0;
    }
    post({ k: 'quiet', on: quiet });
  }
  if (!link?.open || !video.config) return;
  const c = video.count;
  let fb;
  if (direct) {
    fb = {
      t: 'fb',
      dec: directFrames - directLast,
      drop: 0,
      q: 0,
      loss: rtc ? rtc.loss : 0,
      rtt: Math.round(rtc && rtc.rtt ? rtc.rtt : link.rtt),
      jb: 0,
      via: mse ? (directOn ? 'mse' : 'ws') : directOn ? 'rtc' : 'ws',
    };
    directLast = directFrames;
  } else {
    fb = {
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
    // WebRTC 的影像沒有我們的標頭。舊值一直重送會被算成越來越長的排隊延遲，所以不帶。
    if (video.source === 'ws' && video.ack) {
      fb.frame = video.ack.frame;
      fb.at = video.ack.at;
    }
  }
  lastDecoded = c.decoded;
  lastDropped = c.dropped;
  // 分頁切到背景時瀏覽器會停止解碼，不是解不出來。剛回來時也一樣：手機要等下一張關鍵幀才接得起來，
  // 這時說沒有解出東西的話，閘道會當成這個瀏覽器解不了，整場不再用 WebRTC
  if (hidden || (performance.now() < wake.until && c.decoded === wake.decoded)) fb.hid = true;
  link.json(fb);
}, FB_MS);

setInterval(() => {
  if (!link) return; // 清單頁先開好的，還沒有場次
  const now = performance.now();
  const c = video.count;
  const s = (now - last.at) / 1000;
  const bytes = link ? link.bytes : 0;
  const draw = video.takeDraw();
  const turns = video.takeTurns();
  const hz = video.refresh > 0 ? 1000 / video.refresh : 0;
  if (!direct) {
    post({
      k: 'stats',
      fps: (c.drawn - last.drawn) / s,
      decoded: (c.decoded - last.decoded) / s,
      blended: c.blended > last.blended,
      dropped: c.dropped - last.dropped,
      behind: c.behind - last.behind,
      undecoded: c.undecoded - last.undecoded,
      stalls: c.stalls - last.stalls,
      target: video.fps,
      wsKbps: Math.max(0, bytes - last.bytes) * 8 / 1000 / s,
      decodeMs: video.source === 'ws' ? video.decodeMs : 0,
      accel: video.accel,
      source: video.source,
      rtt: link ? link.rtt : 0,
      audio: audio.info,
      audioLost: audio.info.lost,
      drawMs: draw.ms,
      drawMax: draw.max,
      turns,
      hz,
    });
  }
  if (now - past.at >= REPORT_MS) {
    const secs = (now - past.at) / 1000;
    const work = video.takeWork();
    if (direct) {
      if (link?.open && (directOn || video.config) && !hidden && directSum.secs > 0) {
        const ds = directSum.secs;
        const avg = (k) => directSum[k] / ds;
        // 閘道只留前 400 個字（util.cpp 的 clean_note）；直接播沒有 worker 畫圖，畫一張的時間記 0
        note(`display=direct${mse ? ' direct=mse' : ''} shown=${avg('fps').toFixed(1)}fps decoded=${avg('decoded').toFixed(1)} missed=0 empty=0 dropped=${Math.round(directSum.dropped)} undecoded=${Math.round(directSum.undecoded)} stalls=${Math.round(directSum.stalls)} target=${Math.round(avg('target'))} late=0 hz=${Math.round(1000 / video.refresh)} via=${mse ? 'mse' : 'rtc'} mv=none`
          + ` loss=${net.lost > 0 ? Math.round((net.lost * 1000) / (net.got + net.lost)) : 0} jb=${net.emitted ? Math.round(net.waited / net.emitted) : 0} rtt=${Math.round(rtc?.rtt || link.rtt)} decode=${avg('decodeMs').toFixed(1)} turns=0 work=${avg('drawMs').toFixed(1)}+${Math.round(directSum.drawMax)} size=${Math.floor(directSize / 65536)}x${directSize % 65536}`
          + ` audio=${Math.round(audio.info.level)} atarget=${Math.round(audio.info.target)} underruns=${audio.info.underruns} alost=${audio.info.lost}`);
      }
      clearDirectSum();
    } else if (link?.open && video.config && !hidden) {
      // 閘道只留前 400 個字（util.cpp 的 clean_note）
      note(`shown=${((c.drawn - past.drawn) / secs).toFixed(1)}fps decoded=${((c.decoded - past.decoded + unread.count) / secs).toFixed(1)} missed=${unread.count}${video.blender ? ` blended=${c.blended - past.blended} still=${c.still - past.still} jam=${c.jam - past.jam} unsure=${c.unsure - past.unsure} lost=${c.lost - past.lost} gap=${c.gap - past.gap}` : ''} empty=${c.empty - past.empty} dropped=${c.dropped - past.dropped} undecoded=${c.undecoded - past.undecoded} stalls=${c.stalls - past.stalls} target=${Math.round(video.play.target)} late=${Math.round(video.play.late)} hz=${Math.round(1000 / video.refresh)} via=${video.source} mv=${video.motionVia}`
        + ` loss=${net.lost > 0 ? Math.round((net.lost * 1000) / (net.got + net.lost)) : 0} jb=${net.emitted ? Math.round(net.waited / net.emitted) : 0} rtt=${Math.round((video.source === 'rtc' && rtc?.rtt) || link.rtt)} decode=${(video.source === 'ws' ? video.decodeMs : rtc?.decodeMs || 0).toFixed(1)} turns=${Math.round(work.turns / secs)} work=${(work.ms / Math.max(c.drawn - past.drawn, 1)).toFixed(1)}+${Math.round(work.longest)} size=${Math.floor(video.size / 65536)}x${video.size % 65536}`
        + ` audio=${Math.round(audio.info.level)} atarget=${Math.round(audio.info.target)} underruns=${audio.info.underruns} alost=${audio.info.lost}`);
    }
    unread.count = 0;
    net = { got: 0, lost: 0, waited: 0, emitted: 0 };
    Object.assign(past, { at: now, drawn: c.drawn, decoded: c.decoded, dropped: c.dropped, undecoded: c.undecoded, stalls: c.stalls, empty: c.empty, blended: c.blended, still: c.still, jam: c.jam, unsure: c.unsure, lost: c.lost, gap: c.gap });
  }
  Object.assign(last, { at: now, drawn: c.drawn, blended: c.blended, decoded: c.decoded, dropped: c.dropped, behind: c.behind, undecoded: c.undecoded, stalls: c.stalls, bytes });
}, 1000);

self.onmessage = (ev) => {
  const d = ev.data;
  switch (d.k) {
    case 'init':
      direct = !!d.direct;
      mse = d.directKind === 'mse';
      directOn = false;
      directFrames = directLast = 0;
      directSize = directBytes = 0;
      clearDirectSum();
      if (direct) { video.enterDirect(); video.tapEncoded = mse; }
      else video.attach(d.canvas, !!d.start.motion);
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
    case 'log':
      note(d.e);
      break;
    case 'readable':
      unread.reset();
      video.readable(d.stream);
      break;
    case 'track': {
      unread.reset();
      const why = video.openTrack(d.track);
      if (why) post({ k: 'trackFail', id: d.id, why });
      break;
    }
    case 'trackEnd':
      video.endTrack();
      break;
    case 'rtc':
      rtc = d.s;
      for (const k of Object.keys(net)) net[k] += rtc[k];
      if (!direct && video.source === 'rtc') unread.add(rtc.frames, video.count.read);
      break;
    case 'audio':
      // WebRTC 的這條通道也帶補幀用的向量
      if (new Uint8Array(d.b, 0, 1)[0] === 3) video.motion(d.b);
      else audio.packet(d.b, 1);
      break;
    case 'audioOn':
      audio.setEnabled(d.on);
      break;
    case 'hidden':
      if (hidden && !d.on) wake = { until: performance.now() + WAKE_MS, decoded: video.count.decoded };
      hidden = d.on;
      if (!direct || mse) video.setHidden(d.on);
      break;
    case 'pace':
      video.pace(d.at - performance.timeOrigin);
      break;
    case 'retry':
      link?.retryNow();
      break;
    case 'idr':
      link?.json({ t: 'idr' });
      break;
    case 'restart': {
      // 換設定：照協定先正常離開，再用新參數開始。舊的先送完 stop 才連新的，
      // 不然閘道會看到同一個裝置同時有兩個場次。
      const url = link.url;
      link.stop({ t: 'stop', quit: false });
      direct = !!d.direct;
      mse = d.directKind === 'mse';
      directOn = false;
      directFrames = directLast = 0;
      directSize = directBytes = 0;
      clearDirectSum();
      lastDecoded = video.count.decoded;
      lastDropped = video.count.dropped;
      if (direct) { video.enterDirect(); video.tapEncoded = mse; }
      else if (d.canvas) video.attach(d.canvas, !!d.start.motion);
      start = d.start;
      clearTimeout(restartTimer);
      restartTimer = setTimeout(() => openLink(url), 400);
      break;
    }
    case 'halt':
      // 解不出畫面而停下來：頁面留著讓使用者選重試（之後走 restart）或離開
      clearTimeout(restartTimer);
      link?.stop({ t: 'stop', quit: false });
      break;
    case 'directFrame': {
      const n = d.n > 0 ? d.n : 0;
      if (!direct) break;
      directFrames += n;
      if (n > 0) {
        if (!directOn) {
          directOn = true;
          if (!pictured) {
            past.at = performance.now();
            pictured = true;
          }
        }
        // MediaSource 時不能叫 directFrame：它會把來源標成 rtc，後面的 WebSocket 影格就被當成舊路丟掉
        if (mse) video.shownAt = performance.now();
        else video.directFrame();
      }
      break;
    }
    case 'directStats': {
      if (!direct) break;
      const ds = d.s || {};
      const secs = d.secs > 0 ? d.secs : 1;
      directSize = ((ds.w || 0) << 16) + (ds.h || 0);
      directSum.secs += secs;
      for (const k of ['fps', 'decoded', 'decodeMs', 'target', 'drawMs']) directSum[k] += (ds[k] || 0) * secs;
      for (const k of ['dropped', 'undecoded', 'stalls']) directSum[k] += ds[k] || 0;
      if ((ds.drawMax || 0) > directSum.drawMax) directSum.drawMax = ds.drawMax || 0;
      const dbytes = link ? link.bytes : 0;
      const wsKbps = Math.max(0, dbytes - directBytes) * 8 / 1000 / secs;
      directBytes = dbytes;
      post({
        k: 'stats',
        fps: ds.fps || 0,
        decoded: ds.decoded || 0,
        blended: false,
        dropped: ds.dropped || 0,
        behind: ds.behind || 0,
        undecoded: ds.undecoded || 0,
        stalls: ds.stalls || 0,
        target: ds.target || 0,
        wsKbps,
        decodeMs: ds.decodeMs || 0,
        accel: 0,
        source: ds.source === 'mse' ? 'mse' : 'rtc',
        direct: true,
        rtt: link ? link.rtt : 0,
        audio: audio.info,
        audioLost: audio.info.lost,
      });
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

// 這裡一秒能畫幾次。比頁面少很多的話，頁面會改送節拍過來（見 VideoPipe.pace）
if (self.requestAnimationFrame) sampleHz((hz) => post({ k: 'hz', hz }));

// 主執行緒要先知道這裡開不開得了影像軌，才決定要不要跟閘道說能走 WebRTC。
// rtpTime＝畫面帶不帶 RTP 時間；沒有的話（Safari）補幀用的向量對不回畫面
post({
  k: 'caps',
  caps: {
    track: typeof MediaStreamTrackProcessor !== 'undefined',
    rtpTime: typeof VideoFrame !== 'undefined' && 'metadata' in VideoFrame.prototype,
  },
});
