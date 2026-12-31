// §BROWSER-COMPAT：給沒有 WebCodecs 的瀏覽器（2017 年前後到 WebCodecs 出現以前，例如電視內建的 Firefox）。
// 影像把 H.264 包成 MP4 片段交給 <video>（MSE），聲音用閘道本來就會送的 ADPCM。協定與一般頁面相同（docs/specs/browser_streaming.md）。
//
// 這個檔只准用 2017 年的瀏覽器看得懂的語法：不可以有模組、?.、??、||=、class 私有成員、async；整個檔在一個函式裡，用 var。
// 線路格式要和 protocol.js 一致，改一邊就要改另一邊。
(function () {
  'use strict';

  var CONNECT_MS = 10000;
  var DEAD_MS = 8000;
  var PING_MS = 2000;
  var LOST_MS = 60000; // 斷線這麼久就不再重連
  var PICTURE_MS = 30000; // 主機說開始送了、卻一直沒有畫面
  var BACKOFF = [500, 1000, 2000, 4000];
  var LAG_MIN = 0.12; // 播放位置跟最新的差幾秒：先抓這麼多，放到見底就每次多留一點
  var LAG_MAX = 0.4;
  var LAG_MIN_FRAMES = 10; // 硬體解碼器會扣住約 8 張才輸出，多留 2 張給排程
  var LAG_MAX_FRAMES = 18;
  var LAG_STEP = 0.05;
  var LAG_STABLE_MS = 15000; // 穩定這麼久沒見底就慢慢把多留的還回去
  var LAG_FLOOR_MS = 120000; // 停過的 keep 下限記住這麼久，沒事才降一階
  var LAG_FLOOR_MOST_MS = 1800000; // 每出一次問題，下次要等的時間加倍，最多這麼久：縮回去再停一次比多留一點更糟
  var LAG_WIDE = 0.1; // 4K 的解碼管線比較長，一開始就多留這麼多
  var LAG_FAST = 0.13; // 比上面多出這麼多就放快一點追上
  var LAG_FASTER = 0.25; // 多出這麼多就放得更快
  var LAG_SLOW = 0.9; // 緩衝明顯不足時放慢補回來
  var LAG_SLOW_GAP = 0.08; // 比 keep 少這麼多才算明顯不足
  var JUMP_EXTRA = 0.6; // 多出這麼多才跳過去：慢的電視跳一次要停 0.5～2 秒，能用放快追上就不跳
  var JUMP_EXTRA_FRAMES = 36;
  var LATE_MIN = 6; // 至少解出這麼多張才看是不是全都過期
  var LATE_RATIO = 0.6;
  var HOLD_MS = 300; // 停這麼久讓解碼器跑到播放位置前面
  var HOLD_GAP_MS = 1500;
  var RATE_CAP_MS = 60000; // 追趕時發生過，這段時間不再放快超過 1.05
  var STUCK_MS = 350; // 有資料、播放位置卻這麼久沒動：解碼器被瀏覽器清空了，直接跳到新的關鍵幀
  var SEEK_WAIT_MS = 2000; // 跳過去之後最多等這麼久，等到畫面恢復前不再跳
  var JUMP_WINDOW_MS = 10000;
  var RTC_WAIT_FIT_MS = 10000; // WebRTC 接通到接手之間，MSE 這條最多這麼久不判斷跟不跟得上
  var JUMP_LIMIT = 3; // 這段時間裡跳這麼多次就是真的跟不上
  var FIRST_FRAME_MS = 3000; // 收到封包後第一張這麼久還不出來就救援：再要一張關鍵幀，不等 GOP 的 20 秒
  var JUMP_KEY_MS = 1500; // 跳過去時只接受這麼近的關鍵幀，太遠就等新的
  var KEY_ASK_MS = 2000; // 連續要關鍵幀至少隔這麼久
  var STALL_SHOW_MS = 700; // 有包在到、畫面卻這麼久沒換才算卡住
  var STALL_KEY_MS = 2000;
  var STALL_KEY_LIMIT = 3; // 連續要這麼多次還是卡住就降一階
  var STALL_CLEAR_MS = 5000; // 恢復這麼久才把連續次數清掉
  var STALL_RATE_RATIO = 0.5; // 最近收到的節奏至少要有要求張數的一半才算真的卡住，稀疏重複幀不算
  var STALL_RATE_MS = 1000; // 看最近最多這麼久的收到節奏
  var STALL_PIPE_FRAMES = 6; // 解碼管線合理會扣住的張數；超過才算有積壓
  var MAX_SPARSE_DUR_US = 250000; // 稀疏的一張最多涵蓋這麼久，下一個變化不必等超過 0.5 秒
  var SPARSE_ARRIVE_MS = 100; // 實際到達間隔超過這麼久就是稀疏
  var DROP_RATIO = 0.2;
  var FPS_BEHIND_MS = 4000; // 真的顯示的張數少於收到的八成累積這麼久才降，短暫抖動不算
  var FIT_WARM_MS = 8000; // 開場、重開或換路之後先不看：瀏覽器第一次建立 WebRTC 時解碼器會停兩三秒，強的裝置也一樣
  var FPS_BEHIND_MIN_RECV = 60; // 收到的張數太少不看（例如主機畫面靜止、送得很慢）
  var FIT_DAYS = 7; // 記住的穩定設定最多留這麼多天
  var FIT_DAY_MS = 86400000;
  var FIT_CLIMB_MS = 60000; // 這一場穩定這麼久，下一場開始才往上試一階
  var FIT_RETRY_DAYS = [0, 1, 7]; // 第幾次降階之後隔幾天才再往上試：第一次可能只是網路頓一下，下一場就試；再失敗才隔久
  var PROBE_SKIP_MS = 300; // 4K60 量測：影片開始播後先略過這麼久，避開開場
  var PROBE_MEASURE_MS = 1500; // 實際取樣長度
  var PROBE_LIMIT_MS = 6000; // 下載＋播放＋取樣全程上限，逾時當作不可以
  var PROBE_MIN_FPS = 55; // 留一點量測誤差；實際串流跟不上還會自己降
  var PROBE_MAX_DROP = 5;
  var PROBE_DAYS = 30;
  var PROBE_KEY = 'viple.compat.probe4k';
  var HZ_MIN_SAMPLES = 20;
  var HZ_SAMPLES = 90;
  var DROP_WINDOW_FRAMES = 600; // 掉張比例最多看這麼多張
  var DROP_MIN_FRAMES = 120; // 開場那幾張常常來不及，至少收這麼多才看比例
  var RTC_WAIT_MS = 3000; // 等第一張畫面出來再處理 offer，避免第一次建立連線卡住解碼器
  var CHASE_MS = 100; // MSE 追趕計時器；直連時不排
  var RTC_CHECK_MS = 150;
  var RTC_STATS_MS = 1000;
  var RTC_FREEZE_MS = 2000; // 直連畫面停這麼久而閘道還在送就退回 MSE
  var RTC_NO_PICTURE_MS = 3000; // 接上這麼久還沒有任何一張畫面就退回 MSE
  var RTC_ONLY_PICTURE_MS = 15000; // 沒有 MSE 可退時等久一點：從接上影像軌起算，外網的連線可能還沒通
  var RTC_ONLY_FREEZE_MS = 5000; // 沒有 MSE 時停住這麼久就重新連線
  var RTC_ONLY_GOOD_MS = 10000; // 沒有 MSE 時要連續動這麼久，才算真的接回來（重連的期限重新算）
  var FIT_STILL_MS = 2000; // 這麼久沒有新的一張就當作靜止；直連的統計一秒才更新一次，不可以更短
  var RTC_PROMOTE_TICKS = 2;
  var RTC_AWAY_MS = 1500; // 檢查隔了這麼久才跑一次＝剛才被瀏覽器暫停（切走分頁、關螢幕）
  var AUDIO_DC_STALL_MS = 500; // DataChannel 聲音這麼久沒收到就退回 WebSocket
  var AUDIO_DC_DEAD_PACKETS = 30; // 這段時間 WebSocket 送到這麼多包（0.3 秒）、DataChannel 一包都沒有＝通道壞了
  var VIDEO_DC_CONFIRM_MS = 1000; // 從關鍵幀起連續收齊這麼久才停 WebSocket 影像
  var VIDEO_DC_DEAD_MS = 1000; // 通道開著卻這麼久沒有完整幀，且 WebSocket／主機有新幀：通道壞了
  var VIDEO_DC_NO_OPEN_MS = 5000; // 通道一直沒開這麼久（給 ICE 定位的時間）：不再等
  var VIDEO_DC_REORDER_MS = 30; // UDP 亂序先等這麼久才要重送，免得每片都多要一次
  var VIDEO_DC_TAIL_MS = 60; // 一幀的尾巴這麼久沒再來、後面也沒有新幀：當成掉了
  var VIDEO_DC_PUMP_MS = 20; // 有缺片時多久檢查一次；緩衝只有約 0.2 秒，太慢就來不及補
  var VIDEO_DC_MAX_PACKET = 1150; // 一片的總長上限
  var VIDEO_DC_HEADER = 16;
  var VIDEO_DC_PAYLOAD = VIDEO_DC_MAX_PACKET - VIDEO_DC_HEADER;
  var VIDEO_DC_MAX_FRAME = 4194304; // 組包緩衝的單幀上限，壞封包不能無限放大
  var VIDEO_DC_MAX_BYTES = 8388608; // 全部組包緩衝上限，從最舊的開始丟
  var VIDEO_DC_NACK_MAX = 2048; // 一次合併重送要求最多幾片
  var VIDEO_DC_RESEND_MAX = 2; // 同一片最多要兩次
  var TICK_MS = 250;
  var FILTER_DEBOUNCE_MS = 150; // 搜尋字停這麼久才套用（輸入法組字中不套）
  var TOUCH_DOT_MS = 200;
  var PLAY_WAIT_MS = 1500; // 呼叫 play() 後還是暫停就當自動播放被擋
  var MOUSE_AFTER_TOUCH_MS = 800; // 觸控後瀏覽器補送的模擬滑鼠事件忽略這麼久
  var PAD_TAP_MS = 280;
  var PAD_TAP_DIST = 60;
  var PAD_SLOP = 6;
  var PAD_SLOP_MS = 200;
  var PAD_CLICK_TRAVEL = 14;
  var PAD_CLICK_MS = 350;
  var PAD_WHEEL_GAIN = 3.2;
  var PAD_WHEEL_MIN = 8;
  var PAD_POLL_MS = 16;
  var PAD_SLOW_POLL_MS = 1000; // 沒有手把時的保底輪詢（舊瀏覽器不發 gamepadconnected）
  var MOVE_MERGE_MS = 8; // 滑鼠移動最快這麼久送一次；第一筆馬上送
  var ICE_SERVERS = [{ urls: ['stun:stun.cloudflare.com:3478', 'stun:stun.l.google.com:19302'] }];
  var MAX_DUR_US = 100000;
  var MAX_KEYS = 240; // 關鍵幀位置只留最近的：播放位置沒在前進（自動播放被擋、分頁在背景）時每張關鍵幀都會進來，舊的跳到現場時用不到
  var MAX_BUFFER_S = 20; // 緩衝最多留這麼久：播放停住時不可以一直收下去，超過就從舊的開始丟
  var GOP_MS = 20000; // 這麼久、或收了這麼多還沒有新的關鍵幀就要一張：舊的影片只能從關鍵幀切斷
  var GOP_BYTES = 12e6;
  var now = function () { return performance.now(); };
  var raf = window.requestAnimationFrame ? function (f) { return window.requestAnimationFrame(f); } : function (f) { return setTimeout(f, 16); };
  var caf = window.cancelAnimationFrame ? function (id) { window.cancelAnimationFrame(id); } : function (id) { clearTimeout(id); };
  var clamp = function (v, lo, hi) { return v < lo ? lo : v > hi ? hi : v; };
  var appPage = null; // 清單頁的過濾狀態與節點；離開清單頁就清掉
  var probe4kAllowed = false; // 最近一次 4K60 解碼量測的結果；不知道當作不可以
  var probeRun = null; // 進行中的量測（只有一個）
  var queuedNotes = []; // 串流開始前產生的 note，開場時跟第一批一起送給閘道

  // 不依賴瀏覽器的小判斷，給單元測試直接呼叫（window.vipleCompatRules）
  /** 螢幕實際像素有 1080p 就預設要 1080p（電視可能因密度回報 960x540），只有 720p 的螢幕才預設 720p */
  function compatDefaultHeight(width, height, dpr) {
    var scale = typeof dpr === 'number' && isFinite(dpr) && dpr > 0 ? dpr : 1;
    var w = typeof width === 'number' && isFinite(width) && width > 0 ? width * scale : 0;
    var h = typeof height === 'number' && isFinite(height) && height > 0 ? height * scale : 0;
    return Math.max(w, h) >= 1920 && Math.min(w, h) >= 1080 ? 1080 : 720;
  }
  /** 落後多少才跳：至少 0.6 秒，張數低時照張數放寬（30 張 1.2 秒）。解碼器剛起步也會落後一段，用放快追上就好 */
  function shouldJump(lag, keep, fps) {
    var byFrames = typeof fps === 'number' && fps > 0 ? JUMP_EXTRA_FRAMES / fps : 0;
    return lag > keep + Math.max(JUMP_EXTRA, byFrames);
  }
  /** 跳過去之後的狀態：wait＝還沒有新畫面，不可以再跳（每跳一次解碼器都要重來）；done＝恢復了；'' ＝等太久，放行 */
  function seekState(seeking, newFrames, elapsedMs) {
    if (!seeking && newFrames > 0) return 'done';
    return elapsedMs < SEEK_WAIT_MS ? 'wait' : '';
  }
  /**
   * 資料一時沒接上時，Firefox 會把解碼器排空，之後從上一個關鍵幀重新解起，弱裝置追不上，畫面停一秒多。
   * 緩衝夠、播放位置卻不動就是這樣，不必等落後到要跳的程度
   */
  function decoderStuck(stillMs, lag, need) { return stillMs >= STUCK_MS && lag >= need; }
  /** 停住時跳去哪：播放位置之後、後面已經有 need 秒的最新關鍵幀；沒有回 null（先要一張） */
  function stuckTarget(keys, current, end, need) {
    var best = null;
    for (var i = 0; i < keys.length; i++) {
      if (keys[i] > current && end - keys[i] >= need && (best === null || keys[i] > best)) best = keys[i];
    }
    return best;
  }
  /** 關鍵幀剛到、後面還沒有緩衝時先不跳：跳過去解碼器馬上又沒東西可解，會一直停 */
  function seekReady(seek, target, end, keep) { return seek <= target || end - seek >= keep; }
  /**
   * 解出來的幾乎全被丟掉＝播放時鐘跑在解碼前面，每一張都過期。放快或照原速都救不回來（電視 4K 每秒只解得出約 34 張），
   * 要停一下讓解碼器超前
   */
  function lateBurst(decoded, dropped) { return decoded >= LATE_MIN && dropped >= decoded * LATE_RATIO; }
  /** 追趕的播放速度：緩衝明顯不足時放慢到 0.9 補回 keep，到了才回 1；落後不多用 1.1，較多用 1.2 */
  function chaseRate(lag, keep, current, sparse, sparseFlag) {
    if (typeof sparse === 'number') sparse = !!sparseFlag; // (lag, keep, current, fps, sparse)
    if (sparse) {
      if (current < 1) return 1; // 畫面稀疏不要放慢
      if (lag > keep + LAG_FASTER) return 1.2;
      return lag > keep + LAG_FAST || (lag > keep && current > 1) ? 1.1 : 1;
    }
    if (current < 1) {
      if (lag < keep) return LAG_SLOW; // 補到 keep 才回原速，避免來回切
    } else if (lag < keep - LAG_SLOW_GAP) {
      return LAG_SLOW;
    }
    if (lag > keep + LAG_FASTER) return 1.2;
    return lag > keep + LAG_FAST || (lag > keep && current > 1) ? 1.1 : 1;
  }
  /** 稀疏時不要跳過還沒顯示的畫面：最近收到的節奏至少要有要求張數的一半才允許追趕跳轉 */
  function shouldJumpLive(lag, keep, rate, fps) {
    if (!shouldJump(lag, keep, fps)) return false;
    if (typeof fps === 'number' && isFinite(fps) && fps > 0) {
      if (typeof rate !== 'number' || !isFinite(rate) || rate < fps * STALL_RATE_RATIO) return false;
    }
    return true;
  }
  /** 最近 spanMs 內收到幾張；times 是到達時刻的清單（由舊到新） */
  function arrivalsSince(times, at, spanMs) {
    if (!times || !times.length || typeof at !== 'number' || !isFinite(at)) return 0;
    var from = at - spanMs;
    var n = 0;
    for (var i = times.length - 1; i >= 0; i--) {
      var t = times[i];
      if (t > at) continue;
      if (t < from) break;
      n++;
    }
    return n;
  }
  /** 最近 windowMs 內實際到達的節奏（張／秒）；不到兩張或無法換算回 0，讓開場不被誤判稀疏 */
  function arrivalRate(times, at, windowMs) {
    if (!times || times.length < 2 || typeof at !== 'number' || !isFinite(at)) return 0;
    var span = typeof windowMs === 'number' && windowMs > 0 ? windowMs : STALL_RATE_MS;
    var from = at - span;
    var first = null;
    var last = null;
    var n = 0;
    for (var i = 0; i < times.length; i++) {
      var t = times[i];
      if (t < from || t > at) continue;
      if (first === null) first = t;
      last = t;
      n++;
    }
    if (n < 2 || !(last > first)) return 0;
    return (n - 1) * 1000 / (last - first);
  }
  /** 畫面稀疏（主機靜止、重複幀來得很慢）時不要放慢播放或跳過 */
  function sparseLive(times, at, fps, windowMs) {
    if (typeof fps !== 'number' || !isFinite(fps) || fps <= 0) return false;
    var rate = arrivalRate(times, at, windowMs);
    if (!(rate > 0)) return false;
    return rate < fps * STALL_RATE_RATIO;
  }
  /**
   * 稀疏時每張在時間軸上要撐到下一張實際到達：用前一次實際到達的間隔（上限 MAX_SPARSE_DUR_US），
   * 不要把長間隔硬截成 MAX_DUR_US 讓緩衝提早見底。密集時照舊用主機時間戳的間隔。
   */
  function frameDurationUs(gapUs, arriveMs) {
    if (typeof arriveMs === 'number' && isFinite(arriveMs) && arriveMs > SPARSE_ARRIVE_MS) {
      return Math.round(clamp(arriveMs * 1000, 1000, MAX_SPARSE_DUR_US));
    }
    var gap = typeof gapUs === 'number' && isFinite(gapUs) ? gapUs : MAX_DUR_US;
    return Math.round(clamp(gap, 1000, MAX_DUR_US));
  }
  /** 播放器的第一張畫面可以顯示了：readyState 至少 2 且知道影片大小；不必等 100 ms 的 chase 計時器 */
  function firstPicture(readyState, width) { return readyState >= 2 && width > 0; }
  function trimJumps(list, at) {
    while (list.length && at - list[0] > JUMP_WINDOW_MS) list.shift();
    return list;
  }
  function keepFps(fps) {
    return typeof fps === 'number' && isFinite(fps) && fps > 0 ? fps : 60;
  }
  function roundKeep(v) { return Math.round(v * 1000) / 1000; }
  /** keep 下限：至少 0.12 秒或約 10 張（解碼器會先扣住約 8 張） */
  function keepMin(fps) {
    return roundKeep(Math.max(LAG_MIN, LAG_MIN_FRAMES / keepFps(fps)));
  }
  /** keep 上限：至少 0.4 秒或約 18 張 */
  function keepMax(fps) {
    return roundKeep(Math.max(LAG_MAX, LAG_MAX_FRAMES / keepFps(fps)));
  }
  /** 見底時把 keep 往上加一階（最多依 fps 算的上限），多留一點給解碼管線 */
  function raiseKeep(keep, fps) {
    if (typeof keep !== 'number' || !isFinite(keep)) keep = keepMin(fps);
    return Math.min(keepMax(fps), roundKeep(keep + LAG_STEP));
  }
  /** 在某個 keep 停過：記住這個值不夠，下限提高到比它多一階，之後穩定也不可以降回去 */
  function raiseKeepFloor(floor, keep, fps) {
    var base = keepMin(fps);
    var max = keepMax(fps);
    if (typeof floor !== 'number' || !isFinite(floor) || floor < base) floor = base;
    if (floor > max) floor = max;
    var next = Math.min(max, roundKeep((typeof keep === 'number' && isFinite(keep) ? keep : base) + LAG_STEP));
    return next > floor ? next : floor;
  }
  /** 很久沒再停過，下限才慢慢降一階，最低回到依 fps 算的下限 */
  function relaxKeepFloor(floor, idleMs, fps) {
    var base = keepMin(fps);
    var max = keepMax(fps);
    if (typeof floor !== 'number' || !isFinite(floor) || floor < base) floor = base;
    if (floor > max) floor = max;
    if (!(idleMs >= LAG_FLOOR_MS)) return floor;
    var next = roundKeep(floor - LAG_STEP);
    return next < base ? base : next;
  }
  /** 又停過一次：之後要更久沒事才縮回去 */
  function nextFloorWait(wait) { return Math.min(LAG_FLOOR_MOST_MS, Math.max(LAG_FLOOR_MS, wait || 0) * 2); }
  /** 第一張遲遲不出來：有收到封包、還沒開始、從第一張封包起滿 3 秒，就再要一張關鍵幀（最多每 KEY_ASK_MS 一次） */
  function firstFrameRescue(started, recv, elapsedMs, sinceAskMs) {
    if (started || typeof recv !== 'number' || !isFinite(recv) || recv <= 0) return false;
    if (typeof elapsedMs !== 'number' || !isFinite(elapsedMs) || elapsedMs < FIRST_FRAME_MS) return false;
    if (typeof sinceAskMs === 'number' && isFinite(sinceAskMs) && sinceAskMs < KEY_ASK_MS) return false;
    return true;
  }
  /** 量到的區間（毫秒、收到幾張、顯示幾張）是不是明顯跟不上：分母一定是收到的張數，主機畫面靜止時送得慢就不算 */
  function fpsBehind(sample) {
    if (!sample || typeof sample.ms !== 'number' || typeof sample.recv !== 'number' || typeof sample.shown !== 'number') return false;
    return sample.ms >= FPS_BEHIND_MS && sample.recv >= FPS_BEHIND_MIN_RECV
      && sample.shown < sample.recv * (1 - DROP_RATIO);
  }
  /** 真的掉張（drops）、顯示追不上收到的張數（slow）、或緩衝加到上限還一直跳（jumps）才降；還能加緩衝的跳轉不會記進 jumps */
  /**
   * 兩次讀播放器累計張數之間多了幾張。換影片時累計會從頭算（比上次小）：那一次只當新的基準，不補算。
   * 重開串流時 prev 要用當下的累計，不可以歸零：影片還沒換掉，歸零會把舊的掉張再算一次
   */
  function countStep(prev, cur) {
    if (cur.dec < prev.dec || cur.drop < prev.drop) return { dec: 0, drop: 0 };
    return { dec: cur.dec - prev.dec, drop: cur.drop - prev.drop };
  }
  /** 掉張比例只看最近一段：累積太多就砍半，很久以前的掉張不會一直算進來。warm＝開場或重開的緩衝期，不累積 */
  function dropWindow(w, step, warm) {
    if (warm) return { frames: 0, dropped: 0 };
    var f = w.frames + step.dec;
    var d = w.dropped + step.drop;
    return f > DROP_WINDOW_FRAMES ? { frames: f / 2, dropped: d / 2 } : { frames: f, dropped: d };
  }
  function fpsLowerReason(fps, jumps, at, frames, dropped, sample) {
    if (fps <= 20) return '';
    trimJumps(jumps, at);
    if (jumps.length >= JUMP_LIMIT) return 'jumps';
    if (frames >= DROP_MIN_FRAMES && dropped > frames * DROP_RATIO) return 'drops';
    if (fpsBehind(sample)) return 'slow';
    return '';
  }
  /**
   * 連續取樣真的顯示幾張，累積到明顯跟不上才回報一次；沒新畫面（靜止）或短暫抖動不算，
   * 分頁切走／回來外面會傳 null 或重新開始計時。不碰瀏覽器狀態，純函式。
   */
  function fitStep(state, at, recv, shown) {
    if (typeof at !== 'number' || !isFinite(at) || typeof recv !== 'number' || !isFinite(recv)
      || typeof shown !== 'number' || !isFinite(shown) || recv < 0 || shown < 0) {
      return { state: null, lower: null, rate: null };
    }
    if (!state) {
      return { state: { at: at, recv: recv, shown: shown, ms: 0, wRecv: 0, wShown: 0 }, lower: null, rate: null };
    }
    var dt = at - state.at;
    var dr = recv - state.recv;
    var ds = shown - state.shown;
    if (!(dt > 0) || dr < 0 || ds < 0) {
      return { state: { at: at, recv: recv, shown: shown, ms: 0, wRecv: 0, wShown: 0 }, lower: null, rate: null };
    }
    if (dr === 0) {
      if (ds > 0) return { state: { at: at, recv: recv, shown: shown, ms: 0, wRecv: 0, wShown: 0 }, lower: null, rate: null };
      return { state: state, lower: null, rate: dt < FIT_STILL_MS ? null : 0 }; // 靜止的時間不算穩定
    }
    var next = { at: at, recv: recv, shown: shown, ms: state.ms, wRecv: state.wRecv, wShown: state.wShown };
    var rate = Math.round(ds * 1000 / dt);
    if (ds < dr * (1 - DROP_RATIO)) {
      next.ms += Math.min(dt, FIT_STILL_MS); // 靜止了很久才恢復，不可以整段算成跟不上
      next.wRecv += dr;
      next.wShown += ds;
    } else {
      next.ms = 0;
      next.wRecv = 0;
      next.wShown = 0;
    }
    var lower = null;
    if (next.ms >= FPS_BEHIND_MS && next.wRecv >= FPS_BEHIND_MIN_RECV && next.wShown < next.wRecv * (1 - DROP_RATIO)) {
      lower = { recv: next.wRecv, shown: next.wShown, drop: next.wRecv - next.wShown, ms: next.ms, fps: Math.round(next.wShown * 1000 / next.ms) };
      next.ms = 0;
      next.wRecv = 0;
      next.wShown = 0;
    }
    return { state: next, lower: lower, rate: rate };
  }
  /** 直連的 getStats：收到＝解出＋掉在解碼前，顯示優先用真的畫到螢幕的張數，量不到才看解出幾張 */
  function rtcFitCounts(stats, painted) {
    if (!stats || typeof stats.framesDecoded !== 'number' || !isFinite(stats.framesDecoded) || stats.framesDecoded < 0) return null;
    var dec = stats.framesDecoded;
    var dropped = typeof stats.framesDropped === 'number' && isFinite(stats.framesDropped) && stats.framesDropped > 0 ? stats.framesDropped : 0;
    var recv = dec + dropped;
    var shown = dec;
    if (recv > 0 && typeof painted === 'number' && isFinite(painted) && painted > 0) shown = Math.min(painted, recv);
    return { recv: recv, shown: shown, drop: recv - shown };
  }
  function fitReset(hidden, gapMs) { return !!hidden || (typeof gapMs === 'number' && gapMs > RTC_AWAY_MS); }
  function nextFpsUp(fps, maxFps) {
    if (fps >= maxFps) return maxFps;
    if (fps < 30) return Math.min(maxFps, 30);
    if (fps < 60) return Math.min(maxFps, 60);
    return maxFps;
  }
  function nextHeightUp(h, maxH) {
    if (h >= maxH) return maxH;
    if (h < 720) return Math.min(maxH, 720);
    if (h < 1080) return Math.min(maxH, 1080);
    if (h < 2160) return Math.min(maxH, 2160);
    return maxH;
  }
  /** 4K60 解碼量測的判定：解出至少 55 張／秒，掉張不超過 5% */
  function probe4kVerdict(fps, drop) {
    return typeof fps === 'number' && isFinite(fps) && typeof drop === 'number' && isFinite(drop)
      && fps >= PROBE_MIN_FPS && drop >= 0 && drop <= PROBE_MAX_DROP;
  }
  /** 讀 localStorage 裡的量測紀錄：none＝沒有或壞掉、residual＝量到一半死過、valid＝還有效（30 天內） */
  function probe4kStatus(raw, at) {
    if (typeof raw !== 'string' || !raw) return { state: 'none', ok: false };
    var rec;
    try { rec = JSON.parse(raw); } catch (e) { return { state: 'none', ok: false }; }
    if (!rec || typeof rec !== 'object') return { state: 'none', ok: false };
    if (rec.state === 'measuring') return { state: 'residual', ok: false };
    if (rec.state !== 'done') return { state: 'none', ok: false };
    if (typeof rec.at !== 'number' || !isFinite(rec.at)) return { state: 'none', ok: false };
    if (typeof at !== 'number' || !isFinite(at)) at = Date.now();
    var age = at - rec.at;
    if (age < 0 || age >= PROBE_DAYS * FIT_DAY_MS) return { state: 'expired', ok: false };
    return { state: 'valid', ok: rec.ok === 1 || rec.ok === true };
  }
  /** 設定量測結果；所有 capFps 與階梯都看這個（不傳第三個參數時） */
  function setProbe4kAllowed(ok) { probe4kAllowed = ok === true; }
  /** 4K 的 H.264 硬解只到 30 張；量測過可以才給 60（最多 60） */
  function capFps(h, fps, allowed) {
    if (typeof h === 'number' && h >= 2160 && typeof fps === 'number' && fps > 30) {
      var ok = arguments.length >= 3 ? allowed === true : probe4kAllowed;
      return ok ? Math.min(fps, 60) : 30;
    }
    return fps;
  }
  // 回復時先還原畫面大小，至少守住 30 張（不回到 1080p20／720p20），大小到頂才再往 60 張或螢幕上限升
  function climbLevel(h, fps, maxH, maxFps) {
    var f = Math.min(fps, maxFps);
    if (h >= 2160) {
      if (f < 30 && maxFps >= 30) f = 30;
      else if (f >= 30 && f < 60 && maxFps >= 60 && probe4kAllowed) f = 60;
      return { h: h, fps: capFps(h, f) };
    }
    if (f < 30 && maxFps >= 30) {
      f = 30;
      var first = h < maxH ? nextHeightUp(h, maxH) : h;
      if (first >= 2160 && h >= 1080) first = h;
      return { h: first, fps: capFps(first, f) };
    }
    if (f < 30 && maxFps < 30) f = Math.min(maxFps, nextFpsUp(f, maxFps));
    if (h < maxH) {
      if (h >= 1080 && maxH >= 2160 && f < 60 && maxFps >= 60) return { h: h, fps: 60 };
      var nh = nextHeightUp(h, maxH);
      return { h: nh, fps: capFps(nh, f) };
    }
    if (f < maxFps) return { h: h, fps: Math.min(maxFps, nextFpsUp(f, maxFps)) };
    return { h: h, fps: f };
  }
  function fitKey(via) { return via === 'rtc' ? 'viple.compat.fit.rtc' : 'viple.compat.fit.ws'; }
  function fitValid(rec, now) {
    if (!rec || typeof rec !== 'object') return null;
    if (typeof now !== 'number' || !isFinite(now) || typeof rec.at !== 'number' || !isFinite(rec.at)) return null;
    if (now - rec.at < 0 || now - rec.at >= FIT_DAYS * FIT_DAY_MS) return null;
    if (rec.h !== 480 && rec.h !== 720 && rec.h !== 1080 && rec.h !== 2160) return null;
    if (rec.fps !== 20 && rec.fps !== 24 && rec.fps !== 30 && rec.fps !== 60) return null;
    var fps = capFps(rec.h, rec.fps);
    var since = typeof rec.since === 'number' && isFinite(rec.since) && rec.since <= rec.at ? rec.since : rec.at;
    return { h: rec.h, fps: fps, at: rec.at, since: since, climb: rec.climb === true,
      fails: rec.fails > 0 ? Math.min(FIT_RETRY_DAYS.length, Math.floor(rec.fails)) : 0,
      retryAt: typeof rec.retryAt === 'number' && isFinite(rec.retryAt) ? rec.retryAt : 0 };
  }
  function parseFit(raw, now) {
    if (typeof raw !== 'string' || !raw) return null;
    try { return fitValid(JSON.parse(raw), now); } catch (e) { return null; }
  }
  /** ws 與 rtc 分開記；兩份都有效時用最近一場實際走的那條路 */
  function pickFit(wsRaw, rtcRaw, canRtc, now) {
    var a = parseFit(wsRaw, now);
    var b = canRtc ? parseFit(rtcRaw, now) : null;
    if (!a) return b;
    if (!b) return a;
    return b.at > a.at ? b : a;
  }
  /** prev＝上一筆記錄：等級沒變就沿用開始的時間與「可以往上試」，每場都玩很短的人才不會一直停在低的 */
  function makeFit(h, fps, at, stableMs, tries, prev) {
    fps = capFps(h, fps);
    var same = !!prev && prev.h === h && prev.fps === fps;
    return { h: h, fps: fps, at: at, since: same ? prev.since : at, climb: stableMs >= FIT_CLIMB_MS || (same && prev.climb), fails: tries ? tries.fails : 0, retryAt: tries ? tries.retryAt : 0 };
  }
  /** 又降了一次：之後要隔多久才再往上試 */
  function fitFailed(tries, now) {
    var fails = Math.min(FIT_RETRY_DAYS.length, (tries ? tries.fails : 0) + 1);
    return { fails: fails, retryAt: now + FIT_RETRY_DAYS[fails - 1] * FIT_DAY_MS };
  }
  function planStart(h, fps, hz, rec, now) {
    var maxH = h;
    var maxFps = fpsForScreen(fps, hz);
    var top = { h: maxH, fps: capFps(maxH, maxFps) };
    var r = fitValid(rec, now);
    if (!r || r.h > maxH || r.fps > maxFps) return top;
    // 同一個等級停了 7 天也往上試一次，不必等到有一場玩滿 60 秒
    if ((r.climb || now - r.since >= FIT_DAYS * FIT_DAY_MS) && now >= r.retryAt) {
      var up = climbLevel(r.h, r.fps, maxH, maxFps);
      up.fps = capFps(up.h, up.fps);
      return up;
    }
    return { h: r.h, fps: capFps(r.h, r.fps) };
  }
  /** 螢幕一秒更新幾次；樣本不夠回 0。取較快的那一群：慢的電視偶爾畫不及，間隔會變成兩三倍，不可以當成更新率低 */
  function screenHz(gaps) {
    if (gaps.length < HZ_MIN_SAMPLES) return 0;
    var d = gaps.slice().sort(function (a, b) { return a - b; });
    return Math.round(1000 / Math.max(1, d[Math.floor(d.length / 5)]));
  }
  /** 螢幕顯示不出來的張數不要跟主機要：只會白費解碼。50 Hz 的電視照舊 */
  function fpsForScreen(want, hz) {
    if (!hz || hz >= 45) return want;
    return Math.min(want, hz >= 27 ? 30 : 24);
  }
  /** 張數軸：60 先退到 30；30 只在 480p 才退到 20，1080p／720p 改降畫面大小守住 30 張 */
  function nextFps(fps, shownFps, h) {
    if (fps <= 20) return 0;
    if (fps > 30) return 30;
    if (h === 480) return 20;
    return 0;
  }
  /** 慢裝置往下退一階：2160p30→1080p60→1080p30→720p30→480p30→480p20，不產生 1080p20／720p20 */
  function lowerLevel(h, fps) {
    if (typeof h !== 'number' || typeof fps !== 'number' || !isFinite(h) || !isFinite(fps) || h <= 0 || fps <= 0) return null;
    if (fps > 30) return { h: h, fps: 30 };
    if (fps > 20) {
      if (h > 1080) return { h: 1080, fps: 60 };
      if (h > 480) {
        var nh = nextHeight(h);
        return nh ? { h: nh, fps: fps } : { h: h, fps: 20 };
      }
      return { h: h, fps: 20 };
    }
    if (h > 480) return { h: 480, fps: fps };
    return null;
  }
  function nextHeight(h) { return h > 1080 ? 1080 : h > 720 ? 720 : h > 480 ? 480 : 0; }
  function stallAction(stalled, keys, at, lastAskAt, bottom) {
    if (!stalled || bottom) return '';
    if (at - lastAskAt < STALL_KEY_MS) return '';
    return keys >= STALL_KEY_LIMIT ? 'slow' : 'key';
  }
  /** 最近一段的收到速率夠不夠密（預設用整段 pending／quiet；外面可傳最近一段的張數與長度） */
  function recvDense(count, ms, fps) {
    if (!(count > 0) || !(ms > 0)) return false;
    if (typeof fps !== 'number' || !isFinite(fps) || fps <= 0) return true;
    return count * 1000 >= fps * STALL_RATE_RATIO * ms;
  }
  /**
   * 真的卡住＝畫面這麼久沒換、未顯示張數超過管線深度，而且最近一段收到的節奏至少有要求張數的一半。
   * 主機畫面靜止時重複幀稀疏，pending／quiet 的速率很低，不算卡住。
   */
  function showStalled(pending, quietMs, fps, recentCount, recentMs) {
    if (!(pending > STALL_PIPE_FRAMES) || !(quietMs >= STALL_SHOW_MS)) return false;
    var count = typeof recentCount === 'number' && isFinite(recentCount) ? recentCount : pending;
    var ms = typeof recentMs === 'number' && isFinite(recentMs) && recentMs > 0 ? recentMs : quietMs;
    var want = typeof fps === 'number' && isFinite(fps) && fps > 0 ? fps : 30;
    return recvDense(count, ms, want);
  }
  /** '' 沒事、'sparse' 只是稀疏（最多要關鍵幀）、'stall' 真的卡住（要關鍵幀並可累積降階） */
  function stallKind(pending, quietMs, fps, recentCount, recentMs) {
    if (!(pending > 0) || !(quietMs >= STALL_SHOW_MS)) return '';
    if (showStalled(pending, quietMs, fps, recentCount, recentMs)) return 'stall';
    return pending > STALL_PIPE_FRAMES ? 'sparse' : '';
  }
  /** 跳過去的位置：目標前面有夠近的關鍵幀就跳到目標；只有後面有時才跳到後面的關鍵幀，沒有就 null（先要一張） */
  function jumpTarget(keys, target, windowMs) {
    var before = null;
    var after = null;
    for (var i = 0; i < keys.length; i++) {
      var k = keys[i];
      if (k <= target) {
        if (target - k <= windowMs && (before === null || k > before)) before = k;
      } else if (k - target <= windowMs && (after === null || k < after)) {
        after = k;
      }
    }
    if (before !== null) return target;
    return after;
  }
  function keepStable(keep, idleMs, fps, floor) {
    if (idleMs < LAG_STABLE_MS) return keep;
    var base = keepMin(fps);
    var min = typeof floor === 'number' && isFinite(floor) ? floor : base;
    if (min < base) min = base;
    if (min > keepMax(fps)) min = keepMax(fps);
    if (keep <= min) return keep;
    var next = roundKeep(keep - LAG_STEP);
    return next < min ? min : next;
  }
  /**
   * 直連解出了幾張；不知道就 null（改看播放位置）。換過去之前那個 <video> 蓋在 MSE 底下：桌面的 Firefox 照樣算
   * 「畫到螢幕的張數」，但用硬體圖層的電視不一定，所以它是 0 時不當成沒有畫面
   */
  function rtcPictures(v, stats) {
    if (stats && typeof stats.framesDecoded === 'number') return stats.framesDecoded;
    return displayedFrames(v) || null;
  }
  function rtcPictureMissing(attached, elapsedMs, painted, good, limitMs) {
    if (!attached || elapsedMs < limitMs) return false;
    if (typeof painted === 'number') return painted <= 0;
    return !(good > 0);
  }
  /** 分頁看不到或剛回來時，直連的等待時間要重新算：瀏覽器在背景不解碼，那段時間不能當成沒有畫面 */
  function rtcAway(hidden, gapMs) { return !!hidden || gapMs > RTC_AWAY_MS; }
  function padDragStart(last, x, y, t) {
    if (!last) return false;
    var dx = x - last.x;
    var dy = y - last.y;
    return t - last.t < PAD_TAP_MS && dx * dx + dy * dy < PAD_TAP_DIST * PAD_TAP_DIST;
  }
  function padClickButton(fingers) { return fingers === 1 ? 1 : fingers === 2 ? 3 : fingers === 3 ? 2 : 0; }
  function padClickOk(cancelled, travel, elapsed) { return !cancelled && travel <= PAD_CLICK_TRAVEL && elapsed <= PAD_CLICK_MS; }
  function padSlopSkip(travel, elapsed) { return travel < PAD_SLOP && elapsed < PAD_SLOP_MS; }
  function padGain(dx, dy) {
    var speed = Math.sqrt(dx * dx + dy * dy);
    return 1 + Math.min(1.8, Math.max(0, speed - 3) * 0.09);
  }
  function padWheelStep(v) { return Math.abs(v) >= PAD_WHEEL_MIN ? Math.trunc(v) : 0; }
  /** 電視／Android 遙控器的返回鍵：LG webOS 461、Samsung Tizen 10009、Android 4，以及舊瀏覽器的鍵名 */
  function isBackKey(code, key) {
    return code === 461 || code === 10009 || code === 4 || key === 'BrowserBack' || key === 'GoBack';
  }
  /** play() 被自動播放政策拒絕才顯示「點一下開始」；切換來源的 AbortError 不算 */
  function playRefused(err) {
    var name = err && err.name;
    return name === 'NotAllowedError' || name === 'PermissionDeniedError' || name === 'SecurityError';
  }
  /** 文字取自目前語言；沒有就用英文，英文也沒有就用 key，不回 undefined */
  function pickText(text, en, key) {
    var s = text && text[key];
    if (!s && en) s = en[key];
    return s || key;
  }
  /** 被鎖螢幕、切走或別的聲音打斷後要再 resume；iOS 的 WebKit 會回報非標準的 interrupted */
  function audioResumable(state) { return state === 'suspended' || state === 'interrupted'; }
  /** 自動播放被擋時顯示「點一下開始」，文字取自 i18n 的 tapStart */
  function tapStartText(text, en) {
    return pickText(text, en, 'tapStart');
  }

  // ---- app 清單的過濾規則（與 app-filter.js 同一套，規則見 docs/specs/app_filter.md） ----
  var FILTER_RECENT_MAX = 2592000; // 30 天（秒）
  var FILTER_MIN_APPS = 12;
  var FILTER_REMOVE = /['\u2018\u2019`\u00B4\u2122\u00AE\u00A9\u200B-\u200D\uFEFF]/g;
  var FILTER_COMBINING = /[\u0300-\u036F]/g;
  var FILTER_PUNCT = /[\x21-\x2F\x3A-\x40\x5B-\x60\x7B-\x7E\u00A1\u00B7\u00BF\u2010-\u2027\u2030-\u205E\u3001-\u3003\u3008-\u3011\u3014-\u301F\u30FB]/g;
  // BEGIN GENERATED app_filter_t2s（由 docs/specs/generate_app_filter_t2s.py 從 docs/specs/app_filter_t2s.tsv 產生，不要直接改）
  var FILTER_T2S = {
    '\u4E1F': '\u4E22', '\u4E26': '\u5E76', '\u4E7E': '\u5E72', '\u4E82': '\u4E71', '\u4E99': '\u4E98', '\u4E9E': '\u4E9A',
    '\u4F47': '\u4F2B', '\u4F48': '\u5E03', '\u4F54': '\u5360', '\u4F75': '\u5E76', '\u4F86': '\u6765', '\u4F96': '\u4ED1',
    '\u4FB6': '\u4FA3', '\u4FB7': '\u5C40', '\u4FC2': '\u7CFB', '\u4FE0': '\u4FA0', '\u5000': '\u4F25', '\u5006': '\u4FE9',
    '\u5009': '\u4ED3', '\u500B': '\u4E2A', '\u5011': '\u4EEC', '\u5016': '\u5E78', '\u502B': '\u4F26', '\u5049': '\u4F1F',
    '\u5074': '\u4FA7', '\u5075': '\u4FA6', '\u507D': '\u4F2A', '\u5091': '\u6770', '\u5096': '\u4F27', '\u5098': '\u4F1E',
    '\u5099': '\u5907', '\u50A2': '\u5BB6', '\u50AD': '\u4F63', '\u50AF': '\u506C', '\u50B3': '\u4F20', '\u50B5': '\u503A',
    '\u50B7': '\u4F24', '\u50BE': '\u503E', '\u50C5': '\u4EC5', '\u50D1': '\u4FA8', '\u50D5': '\u4EC6', '\u50E5': '\u4FA5',
    '\u50F1': '\u96C7', '\u50F9': '\u4EF7', '\u5100': '\u4EEA', '\u5102': '\u4FAC', '\u5104': '\u4EBF', '\u5108': '\u4FA9',
    '\u5109': '\u4FED', '\u5110': '\u50A7', '\u5114': '\u4FE6', '\u5115': '\u4FAA', '\u5118': '\u5C3D', '\u511F': '\u507F',
    '\u512A': '\u4F18', '\u5132': '\u50A8', '\u5137': '\u4FEA', '\u5138': '\u3469', '\u513B': '\u50A5', '\u513C': '\u4FE8',
    '\u5147': '\u51F6', '\u514C': '\u5151', '\u5152': '\u513F', '\u5157': '\u5156', '\u5167': '\u5185', '\u5169': '\u4E24',
    '\u518A': '\u518C', '\u5191': '\u80C4', '\u51AA': '\u5E42', '\u51CD': '\u51BB', '\u51DC': '\u51DB', '\u51F1': '\u51EF',
    '\u5225': '\u522B', '\u522A': '\u5220', '\u5247': '\u5219', '\u524B': '\u514B', '\u524E': '\u5239', '\u525B': '\u521A',
    '\u525D': '\u5265', '\u5274': '\u5240', '\u5275': '\u521B', '\u5277': '\u94F2', '\u5283': '\u5212', '\u5287': '\u5267',
    '\u5289': '\u5218', '\u528A': '\u523D', '\u528D': '\u5251', '\u5291': '\u5242', '\u52C1': '\u52B2', '\u52D5': '\u52A8',
    '\u52D9': '\u52A1', '\u52DB': '\u52CB', '\u52DD': '\u80DC', '\u52DE': '\u52B3', '\u52E2': '\u52BF', '\u52F3': '\u52CB',
    '\u52F5': '\u52B1', '\u52F8': '\u529D', '\u52FB': '\u5300', '\u532F': '\u6C47', '\u5331': '\u532E', '\u5340': '\u533A',
    '\u5354': '\u534F', '\u5379': '\u6064', '\u537B': '\u5374', '\u53AD': '\u538C', '\u53B2': '\u5389', '\u53C3': '\u53C2',
    '\u53E2': '\u4E1B', '\u5412': '\u54A4', '\u5433': '\u5434', '\u5436': '\u5450', '\u5442': '\u5415', '\u54E1': '\u5458',
    '\u5538': '\u5FF5', '\u554F': '\u95EE', '\u555E': '\u54D1', '\u555F': '\u542F', '\u559A': '\u5524', '\u55AA': '\u4E27',
    '\u55AB': '\u5403', '\u55AC': '\u4E54', '\u55AE': '\u5355', '\u55B2': '\u54DF', '\u55C6': '\u545B', '\u55C7': '\u556C',
    '\u55CE': '\u5417', '\u55DA': '\u545C', '\u55F6': '\u54D4', '\u5606': '\u53F9', '\u560D': '\u55BD', '\u5614': '\u5455',
    '\u5616': '\u5567', '\u5617': '\u5C1D', '\u5629': '\u54D7', '\u562E': '\u5520', '\u562F': '\u5578', '\u5630': '\u53FD',
    '\u5653': '\u5618', '\u5665': '\u54DD', '\u566F': '\u55F3', '\u5674': '\u55B7', '\u5678': '\u5428', '\u5679': '\u5F53',
    '\u5680': '\u549B', '\u5687': '\u5413', '\u5690': '\u5C1D', '\u5695': '\u565C', '\u56A5': '\u54BD', '\u56A8': '\u5499',
    '\u56AE': '\u5411', '\u56B4': '\u4E25', '\u56B6': '\u5624', '\u56C0': '\u556D', '\u56C1': '\u55EB', '\u56C2': '\u56A3',
    '\u56C8': '\u5453', '\u56C9': '\u5570', '\u56CC': '\u82CF', '\u56D1': '\u5631', '\u56EA': '\u56F1', '\u570B': '\u56FD',
    '\u570D': '\u56F4', '\u5712': '\u56ED', '\u5713': '\u5706', '\u5716': '\u56FE', '\u5718': '\u56E2', '\u57F7': '\u6267',
    '\u5805': '\u575A', '\u580A': '\u57A9', '\u581D': '\u57DA', '\u582F': '\u5C27', '\u5831': '\u62A5', '\u5834': '\u573A',
    '\u584A': '\u5757', '\u584B': '\u8314', '\u5852': '\u57D8', '\u5857': '\u6D82', '\u585A': '\u51A2', '\u5862': '\u575E',
    '\u5875': '\u5C18', '\u5879': '\u5811', '\u588A': '\u57AB', '\u589C': '\u5760', '\u58AE': '\u5815', '\u58B3': '\u575F',
    '\u58BE': '\u57A6', '\u58C7': '\u575B', '\u58CE': '\u57D9', '\u58D3': '\u538B', '\u58D8': '\u5792', '\u58D9': '\u5739',
    '\u58DE': '\u574F', '\u58DF': '\u5784', '\u58E2': '\u575C', '\u58E9': '\u575D', '\u58EF': '\u58EE', '\u58FA': '\u58F6',
    '\u58FD': '\u5BFF', '\u5920': '\u591F', '\u5922': '\u68A6', '\u5925': '\u4F19', '\u593E': '\u5939', '\u5950': '\u5942',
    '\u5967': '\u5965', '\u5969': '\u5941', '\u596A': '\u593A', '\u596E': '\u594B', '\u599D': '\u5986', '\u59CD': '\u59D7',
    '\u59E6': '\u5978', '\u5A1B': '\u5A31', '\u5A41': '\u5A04', '\u5A66': '\u5987', '\u5AA7': '\u5A32', '\u5ABC': '\u5AAA',
    '\u5ABD': '\u5988', '\u5AD7': '\u59AA', '\u5AF5': '\u59A9', '\u5AFB': '\u5A34', '\u5B08': '\u5A06', '\u5B0B': '\u5A75',
    '\u5B0C': '\u5A07', '\u5B24': '\u5B37', '\u5B2A': '\u5AD4', '\u5B30': '\u5A74', '\u5B38': '\u5A76', '\u5B43': '\u5A18',
    '\u5B6B': '\u5B59', '\u5B78': '\u5B66', '\u5B7F': '\u5B6A', '\u5BAE': '\u5BAB', '\u5BE2': '\u5BDD', '\u5BE6': '\u5B9E',
    '\u5BE7': '\u5B81', '\u5BE9': '\u5BA1', '\u5BEB': '\u5199', '\u5BEC': '\u5BBD', '\u5BF5': '\u5BA0', '\u5BF6': '\u5B9D',
    '\u5C07': '\u5C06', '\u5C08': '\u4E13', '\u5C0B': '\u5BFB', '\u5C0D': '\u5BF9', '\u5C0E': '\u5BFC', '\u5C37': '\u5C34',
    '\u5C46': '\u5C4A', '\u5C4D': '\u5C38', '\u5C5C': '\u5C49', '\u5C62': '\u5C61', '\u5C64': '\u5C42', '\u5C68': '\u5C66',
    '\u5C6C': '\u5C5E', '\u5CA1': '\u5188', '\u5CF4': '\u5C98', '\u5CF6': '\u5C9B', '\u5CFD': '\u5CE1', '\u5D11': '\u6606',
    '\u5D17': '\u5C97', '\u5D19': '\u4ED1', '\u5D22': '\u5CE5', '\u5D50': '\u5C9A', '\u5D84': '\u5D2D', '\u5D87': '\u5C96',
    '\u5D94': '\u5D5A', '\u5DB8': '\u5D58', '\u5DBA': '\u5CAD', '\u5DBC': '\u5C7F', '\u5DBD': '\u5CB3', '\u5DD2': '\u5CE6',
    '\u5DD4': '\u5DC5', '\u5DD6': '\u5CA9', '\u5E25': '\u5E05', '\u5E2B': '\u5E08', '\u5E33': '\u5E10', '\u5E36': '\u5E26',
    '\u5E40': '\u5E27', '\u5E43': '\u5E0F', '\u5E57': '\u5E3C', '\u5E5F': '\u5E1C', '\u5E63': '\u5E01', '\u5E6B': '\u5E2E',
    '\u5E79': '\u5E72', '\u5E7E': '\u51E0', '\u5EAB': '\u5E93', '\u5EC1': '\u5395', '\u5EC2': '\u53A2', '\u5EC4': '\u53A9',
    '\u5EC8': '\u53A6', '\u5EDA': '\u53A8', '\u5EDD': '\u53AE', '\u5EDF': '\u5E99', '\u5EE0': '\u5382', '\u5EE2': '\u5E9F',
    '\u5EE3': '\u5E7F', '\u5EEC': '\u5E90', '\u5EF3': '\u5385', '\u5F12': '\u5F11', '\u5F14': '\u540A', '\u5F35': '\u5F20',
    '\u5F37': '\u5F3A', '\u5F46': '\u522B', '\u5F48': '\u5F39', '\u5F4C': '\u5F25', '\u5F4E': '\u5F2F', '\u5F59': '\u6C47',
    '\u5F65': '\u5F66', '\u5F6B': '\u96D5', '\u5F7F': '\u4F5B', '\u5F8C': '\u540E', '\u5F91': '\u5F84', '\u5F9E': '\u4ECE',
    '\u5FA0': '\u5F95', '\u5FA9': '\u590D', '\u5FB5': '\u5F81', '\u5FB9': '\u5F7B', '\u6046': '\u6052', '\u6065': '\u803B',
    '\u6085': '\u60A6', '\u60B5': '\u6005', '\u60B6': '\u95F7', '\u60BD': '\u51C4', '\u60E1': '\u6076', '\u60F1': '\u607C',
    '\u60FB': '\u607B', '\u611B': '\u7231', '\u611C': '\u60EC', '\u6134': '\u6006', '\u6137': '\u607A', '\u613E': '\u5FFE',
    '\u6144': '\u6817', '\u614B': '\u6001', '\u614D': '\u6120', '\u6158': '\u60E8', '\u615A': '\u60ED', '\u615F': '\u6078',
    '\u6163': '\u60EF', '\u616B': '\u6002', '\u616E': '\u8651', '\u6176': '\u5E86', '\u617C': '\u621A', '\u617E': '\u6B32',
    '\u6182': '\u5FE7', '\u618A': '\u60EB', '\u6190': '\u601C', '\u6191': '\u51ED', '\u619A': '\u60EE', '\u61A4': '\u6124',
    '\u61AB': '\u60AF', '\u61AE': '\u6003', '\u61B2': '\u5BAA', '\u61B6': '\u5FC6', '\u61C7': '\u6073', '\u61C9': '\u5E94',
    '\u61CD': '\u61D4', '\u61E3': '\u61D1', '\u61F2': '\u60E9', '\u61F6': '\u61D2', '\u61F7': '\u6000', '\u61F8': '\u60AC',
    '\u61FA': '\u5FCF', '\u61FC': '\u60E7', '\u61FE': '\u6151', '\u6200': '\u604B', '\u6230': '\u6218', '\u6232': '\u620F',
    '\u6236': '\u6237', '\u62CB': '\u629B', '\u62DA': '\u62FC', '\u633E': '\u631F', '\u6368': '\u820D', '\u636B': '\u626A',
    '\u6371': '\u6328', '\u6372': '\u5377', '\u6383': '\u626B', '\u6384': '\u62A1', '\u6399': '\u6323', '\u639B': '\u6302',
    '\u63A1': '\u91C7', '\u63C0': '\u62E3', '\u63DA': '\u626C', '\u63DB': '\u6362', '\u63EE': '\u6325', '\u640D': '\u635F',
    '\u6416': '\u6447', '\u6417': '\u6363', '\u6436': '\u62A2', '\u6451': '\u63B4', '\u645F': '\u6402', '\u646F': '\u631A',
    '\u647A': '\u6298', '\u647B': '\u63BA', '\u6488': '\u635E', '\u6490': '\u6491', '\u6493': '\u6320', '\u64A5': '\u62E8',
    '\u64AB': '\u629A', '\u64B2': '\u6251', '\u64B3': '\u63FF', '\u64BB': '\u631E', '\u64BE': '\u631D', '\u64BF': '\u6361',
    '\u64C1': '\u62E5', '\u64C4': '\u63B3', '\u64C7': '\u62E9', '\u64CA': '\u51FB', '\u64CB': '\u6321', '\u64D4': '\u62C5',
    '\u64DA': '\u636E', '\u64E0': '\u6324', '\u64EC': '\u62DF', '\u64F0': '\u62E7', '\u64F1': '\u6401', '\u64F2': '\u63B7',
    '\u64F4': '\u6269', '\u64F7': '\u64B7', '\u64FA': '\u6446', '\u64FB': '\u64DE', '\u64FE': '\u6270', '\u6506': '\u64B5',
    '\u650F': '\u62E2', '\u6514': '\u62E6', '\u6519': '\u6400', '\u651C': '\u643A', '\u651D': '\u6444', '\u6523': '\u631B',
    '\u6524': '\u644A', '\u652A': '\u6405', '\u652C': '\u63FD', '\u6557': '\u8D25', '\u6558': '\u53D9', '\u6575': '\u654C',
    '\u6578': '\u6570', '\u6582': '\u655B', '\u6583': '\u6BD9', '\u6595': '\u6593', '\u65AC': '\u65A9', '\u65B7': '\u65AD',
    '\u65BC': '\u4E8E', '\u6607': '\u5347', '\u6642': '\u65F6', '\u6649': '\u664B', '\u665D': '\u663C', '\u6688': '\u6655',
    '\u6689': '\u6656', '\u6698': '\u65F8', '\u66A2': '\u7545', '\u66AB': '\u6682', '\u66C4': '\u6654', '\u66C6': '\u5386',
    '\u66C7': '\u6619', '\u66C9': '\u6653', '\u66D6': '\u66A7', '\u66E0': '\u65F7', '\u66EC': '\u6652', '\u66F8': '\u4E66',
    '\u6703': '\u4F1A', '\u6727': '\u80E7', '\u672E': '\u672F', '\u6771': '\u4E1C', '\u67B4': '\u62D0', '\u67F5': '\u6805',
    '\u687F': '\u6746', '\u6894': '\u6800', '\u689D': '\u6761', '\u689F': '\u67AD', '\u68C4': '\u5F03', '\u68D7': '\u67A3',
    '\u68DF': '\u680B', '\u68E7': '\u6808', '\u68F2': '\u6816', '\u694A': '\u6768', '\u6953': '\u67AB', '\u6968': '\u6862',
    '\u696D': '\u4E1A', '\u6975': '\u6781', '\u69A6': '\u5E72', '\u69AE': '\u8363', '\u69CB': '\u6784', '\u69CD': '\u67AA',
    '\u69D3': '\u6760', '\u69E8': '\u6901', '\u69F3': '\u6868', '\u6A01': '\u6869', '\u6A02': '\u4E50', '\u6A05': '\u679E',
    '\u6A11': '\u6881', '\u6A13': '\u697C', '\u6A19': '\u6807', '\u6A1E': '\u67A2', '\u6A23': '\u6837', '\u6A38': '\u6734',
    '\u6A39': '\u6811', '\u6A3A': '\u6866', '\u6A48': '\u6861', '\u6A4B': '\u6865', '\u6A5F': '\u673A', '\u6A62': '\u692D',
    '\u6A6B': '\u6A2A', '\u6A94': '\u6863', '\u6A9C': '\u6867', '\u6AA2': '\u68C0', '\u6AA3': '\u6A2F', '\u6AAE': '\u68BC',
    '\u6AAF': '\u53F0', '\u6AB3': '\u69DF', '\u6AB8': '\u67E0', '\u6ABB': '\u69DB', '\u6AC3': '\u67DC', '\u6AD3': '\u6A79',
    '\u6ADA': '\u6988', '\u6ADB': '\u6809', '\u6ADD': '\u691F', '\u6AE5': '\u6A71', '\u6AEC': '\u6987', '\u6AFB': '\u6A31',
    '\u6B04': '\u680F', '\u6B0A': '\u6743', '\u6B16': '\u6984', '\u6B3D': '\u94A6', '\u6B4E': '\u53F9', '\u6B50': '\u6B27',
    '\u6B5F': '\u6B24', '\u6B61': '\u6B22', '\u6B72': '\u5C81', '\u6B77': '\u5386', '\u6B78': '\u5F52', '\u6B7F': '\u6B81',
    '\u6B98': '\u6B8B', '\u6BA4': '\u6B87', '\u6BAE': '\u6B93', '\u6BAF': '\u6BA1', '\u6BB2': '\u6B7C', '\u6BBA': '\u6740',
    '\u6BBC': '\u58F3', '\u6BC0': '\u6BC1', '\u6BC6': '\u6BB4', '\u6C08': '\u6BE1', '\u6C23': '\u6C14', '\u6C2B': '\u6C22',
    '\u6C2C': '\u6C29', '\u6C33': '\u6C32', '\u6C3E': '\u6CDB', '\u6C4E': '\u6CDB', '\u6C59': '\u6C61', '\u6C7A': '\u51B3',
    '\u6C92': '\u6CA1', '\u6C96': '\u51B2', '\u6CC1': '\u51B5', '\u6D29': '\u6CC4', '\u6D36': '\u6C79', '\u6D79': '\u6D43',
    '\u6D87': '\u6CFE', '\u6DBC': '\u51C9', '\u6DD2': '\u51C4', '\u6DDA': '\u6CEA', '\u6DE8': '\u51C0', '\u6DEA': '\u6CA6',
    '\u6DF5': '\u6E0A', '\u6DFA': '\u6D45', '\u6E19': '\u6DA3', '\u6E1B': '\u51CF', '\u6E26': '\u6DA1', '\u6E2C': '\u6D4B',
    '\u6E3E': '\u6D51', '\u6E4A': '\u51D1', '\u6E67': '\u6D8C', '\u6E6F': '\u6C64', '\u6E96': '\u51C6', '\u6E9D': '\u6C9F',
    '\u6EAB': '\u6E29', '\u6EBC': '\u6E7F', '\u6EC4': '\u6CA7', '\u6EC5': '\u706D', '\u6ECC': '\u6DA4', '\u6EEC': '\u6CAA',
    '\u6EEF': '\u6EDE', '\u6EF2': '\u6E17', '\u6EF7': '\u5364', '\u6EFE': '\u6EDA', '\u6EFF': '\u6EE1', '\u6F01': '\u6E14',
    '\u6F22': '\u6C49', '\u6F23': '\u6D9F', '\u6F2C': '\u6E0D', '\u6F32': '\u6DA8', '\u6F38': '\u6E10', '\u6F3F': '\u6D46',
    '\u6F51': '\u6CFC', '\u6F54': '\u6D01', '\u6F5B': '\u6F5C', '\u6F64': '\u6DA6', '\u6F6F': '\u6D54', '\u6F70': '\u6E83',
    '\u6F80': '\u6DA9', '\u6F86': '\u6D47', '\u6F97': '\u6DA7', '\u6FA0': '\u6E11', '\u6FA4': '\u6CFD', '\u6FA6': '\u6EEA',
    '\u6FB1': '\u6DC0', '\u6FC1': '\u6D4A', '\u6FC3': '\u6D53', '\u6FD5': '\u6E7F', '\u6FD8': '\u6CDE', '\u6FDB': '\u8499',
    '\u6FDF': '\u6D4E', '\u6FE4': '\u6D9B', '\u6FEB': '\u6EE5', '\u6FF0': '\u6F4D', '\u6FF1': '\u6EE8', '\u6FFA': '\u6E85',
    '\u6FFE': '\u6EE4', '\u7006': '\u6E0E', '\u7009': '\u6CFB', '\u700B': '\u6C88', '\u700F': '\u6D4F', '\u7015': '\u6FD2',
    '\u7018': '\u6CF8', '\u701D': '\u6CA5', '\u701F': '\u6F47', '\u7028': '\u6FD1', '\u7030': '\u5F25', '\u7032': '\u6F4B',
    '\u703E': '\u6F9C', '\u7051': '\u6D12', '\u7058': '\u6EE9', '\u7063': '\u6E7E', '\u7064': '\u6EE6', '\u707D': '\u707E',
    '\u70BA': '\u4E3A', '\u70CF': '\u4E4C', '\u7121': '\u65E0', '\u7149': '\u70BC', '\u7159': '\u70DF', '\u7165': '\u7115',
    '\u7169': '\u70E6', '\u716C': '\u7080', '\u7192': '\u8367', '\u71B1': '\u70ED', '\u71BE': '\u70BD', '\u71C8': '\u706F',
    '\u71C9': '\u7096', '\u71D2': '\u70E7', '\u71D9': '\u70EB', '\u71DC': '\u7116', '\u71DF': '\u8425', '\u71E6': '\u707F',
    '\u71EC': '\u6BC1', '\u71ED': '\u70DB', '\u71F4': '\u70E9', '\u71FB': '\u718F', '\u71FC': '\u70EC', '\u71FE': '\u7118',
    '\u720D': '\u70C1', '\u7210': '\u7089', '\u721B': '\u70C2', '\u722D': '\u4E89', '\u723A': '\u7237', '\u723E': '\u5C14',
    '\u7246': '\u5899', '\u7258': '\u724D', '\u7274': '\u62B5', '\u727D': '\u7275', '\u7296': '\u8366', '\u729B': '\u7266',
    '\u72A2': '\u728A', '\u72A7': '\u727A', '\u72C0': '\u72B6', '\u72F9': '\u72ED', '\u72FD': '\u72C8', '\u7319': '\u72F0',
    '\u7336': '\u72B9', '\u7344': '\u72F1', '\u7345': '\u72EE', '\u734E': '\u5956', '\u7368': '\u72EC', '\u7370': '\u72DE',
    '\u7372': '\u83B7', '\u7375': '\u730E', '\u7377': '\u72B7', '\u7378': '\u517D', '\u737A': '\u736D', '\u737B': '\u732E',
    '\u7380': '\u7321', '\u73FE': '\u73B0', '\u743A': '\u73D0', '\u743F': '\u73F2', '\u7463': '\u7410', '\u7464': '\u7476',
    '\u7469': '\u83B9', '\u746A': '\u739B', '\u74A3': '\u7391', '\u74A6': '\u7477', '\u74B0': '\u73AF', '\u74BD': '\u73BA',
    '\u74BF': '\u7487', '\u74CA': '\u743C', '\u74CF': '\u73D1', '\u74D4': '\u748E', '\u74DA': '\u74D2', '\u750C': '\u74EF',
    '\u7515': '\u74EE', '\u7522': '\u4EA7', '\u755D': '\u4EA9', '\u7562': '\u6BD5', '\u756B': '\u753B', '\u7570': '\u5F02',
    '\u7576': '\u5F53', '\u7587': '\u7574', '\u758A': '\u53E0', '\u75D9': '\u75C9', '\u75E0': '\u9178', '\u760B': '\u75AF',
    '\u760D': '\u75A1', '\u7613': '\u75EA', '\u7621': '\u75AE', '\u7627': '\u759F', '\u763A': '\u7618', '\u7642': '\u7597',
    '\u7646': '\u75E8', '\u7652': '\u6108', '\u7658': '\u75A0', '\u765F': '\u762A', '\u7661': '\u75F4', '\u7662': '\u75D2',
    '\u7665': '\u75C7', '\u7669': '\u765E', '\u766C': '\u7663', '\u766E': '\u763E', '\u7671': '\u762B', '\u7672': '\u766B',
    '\u767C': '\u53D1', '\u769A': '\u7691', '\u76B0': '\u75B1', '\u76BA': '\u76B1', '\u76C3': '\u676F', '\u76DC': '\u76D7',
    '\u76DE': '\u76CF', '\u76E1': '\u5C3D', '\u76E3': '\u76D1', '\u76E4': '\u76D8', '\u76E7': '\u5362', '\u76EA': '\u8361',
    '\u773E': '\u4F17', '\u774F': '\u56F0', '\u775C': '\u7741', '\u775E': '\u7750', '\u779E': '\u7792', '\u77BC': '\u7751',
    '\u77C7': '\u8499', '\u77D3': '\u772C', '\u77DA': '\u77A9', '\u77EF': '\u77EB', '\u7843': '\u6731', '\u786F': '\u781A',
    '\u78A9': '\u7855', '\u78BA': '\u786E', '\u78BC': '\u7801', '\u78DA': '\u7816', '\u78E7': '\u789B', '\u78EF': '\u77F6',
    '\u790E': '\u7840', '\u7919': '\u788D', '\u7926': '\u77FF', '\u792A': '\u783A', '\u792B': '\u783E', '\u792C': '\u77FE',
    '\u7955': '\u79D8', '\u797F': '\u7984', '\u798D': '\u7978', '\u798E': '\u796F', '\u79A6': '\u5FA1', '\u79AA': '\u7985',
    '\u79AE': '\u793C', '\u79B1': '\u7977', '\u79BF': '\u79C3', '\u79C8': '\u7C7C', '\u7A05': '\u7A0E', '\u7A08': '\u79C6',
    '\u7A1C': '\u68F1', '\u7A1F': '\u7980', '\u7A2E': '\u79CD', '\u7A31': '\u79F0', '\u7A40': '\u8C37', '\u7A4C': '\u7A23',
    '\u7A4D': '\u79EF', '\u7A4E': '\u9896', '\u7A60': '\u79FE', '\u7A61': '\u7A51', '\u7A62': '\u79FD', '\u7A69': '\u7A33',
    '\u7A6B': '\u83B7', '\u7AA9': '\u7A9D', '\u7AAA': '\u6D3C', '\u7AAE': '\u7A77', '\u7AAF': '\u7A91', '\u7ABA': '\u7AA5',
    '\u7AC4': '\u7A9C', '\u7AC5': '\u7A8D', '\u7AC7': '\u7AA6', '\u7ACA': '\u7A83', '\u7AF6': '\u7ADE', '\u7B46': '\u7B14',
    '\u7B4D': '\u7B0B', '\u7B67': '\u7B15', '\u7B87': '\u4E2A', '\u7B8B': '\u7B3A', '\u7B8F': '\u7B5D', '\u7BC0': '\u8282',
    '\u7BC4': '\u8303', '\u7BC9': '\u7B51', '\u7BE0': '\u7B7F', '\u7BE4': '\u7B03', '\u7BE9': '\u7B5B', '\u7C0D': '\u7BD3',
    '\u7C11': '\u84D1', '\u7C1E': '\u7BAA', '\u7C21': '\u7B80', '\u7C23': '\u7BD1', '\u7C2B': '\u7BAB', '\u7C3D': '\u7B7E',
    '\u7C3E': '\u5E18', '\u7C43': '\u7BEE', '\u7C4C': '\u7B79', '\u7C5F': '\u7C41', '\u7C60': '\u7B3C', '\u7C64': '\u7B7E',
    '\u7C6C': '\u7BF1', '\u7C6E': '\u7BA9', '\u7C72': '\u5401', '\u7CB5': '\u7CA4', '\u7CDD': '\u7CC1', '\u7CDE': '\u7CAA',
    '\u7CE7': '\u7CAE', '\u7CF0': '\u56E2', '\u7CFE': '\u7EA0', '\u7D00': '\u7EAA', '\u7D02': '\u7EA3', '\u7D04': '\u7EA6',
    '\u7D05': '\u7EA2', '\u7D06': '\u7EA1', '\u7D07': '\u7EA5', '\u7D09': '\u7EAB', '\u7D0B': '\u7EB9', '\u7D0D': '\u7EB3',
    '\u7D10': '\u7EBD', '\u7D14': '\u7EAF', '\u7D15': '\u7EB0', '\u7D17': '\u7EB1', '\u7D19': '\u7EB8', '\u7D1A': '\u7EA7',
    '\u7D1B': '\u7EB7', '\u7D1C': '\u7EAD', '\u7D21': '\u7EBA', '\u7D2E': '\u624E', '\u7D30': '\u7EC6', '\u7D31': '\u7EC2',
    '\u7D32': '\u7EC1', '\u7D33': '\u7EC5', '\u7D39': '\u7ECD', '\u7D3C': '\u7ECB', '\u7D40': '\u7ECC', '\u7D42': '\u7EC8',
    '\u7D43': '\u5F26', '\u7D44': '\u7EC4', '\u7D46': '\u7ECA', '\u7D50': '\u7ED3', '\u7D55': '\u7EDD', '\u7D5B': '\u7EE6',
    '\u7D5E': '\u7EDE', '\u7D61': '\u7EDC', '\u7D62': '\u7EDA', '\u7D66': '\u7ED9', '\u7D68': '\u7ED2', '\u7D70': '\u7ED6',
    '\u7D71': '\u7EDF', '\u7D72': '\u4E1D', '\u7D73': '\u7EDB', '\u7D79': '\u7EE2', '\u7D81': '\u7ED1', '\u7D8F': '\u7EE5',
    '\u7D91': '\u6346', '\u7D93': '\u7ECF', '\u7D9C': '\u7EFC', '\u7D9E': '\u7F0D', '\u7DA0': '\u7EFF', '\u7DA2': '\u7EF8',
    '\u7DAC': '\u7EF6', '\u7DAD': '\u7EF4', '\u7DB0': '\u7EFE', '\u7DB1': '\u7EB2', '\u7DB2': '\u7F51', '\u7DB4': '\u7F00',
    '\u7DB5': '\u5F69', '\u7DB8': '\u7EB6', '\u7DBA': '\u7EEE', '\u7DBB': '\u7EFD', '\u7DBD': '\u7EF0', '\u7DBE': '\u7EEB',
    '\u7DBF': '\u7EF5', '\u7DC7': '\u7F01', '\u7DCA': '\u7D27', '\u7DD2': '\u7EEA', '\u7DD8': '\u7F04', '\u7DD9': '\u7F02',
    '\u7DDA': '\u7EBF', '\u7DDD': '\u7F09', '\u7DDE': '\u7F0E', '\u7DE0': '\u7F14', '\u7DE3': '\u7F18', '\u7DE8': '\u7F16',
    '\u7DE9': '\u7F13', '\u7DEC': '\u7F05', '\u7DEF': '\u7EAC', '\u7DF2': '\u7F08', '\u7DF4': '\u7EC3', '\u7DF9': '\u7F07',
    '\u7DFB': '\u81F4', '\u7E08': '\u8426', '\u7E09': '\u7F19', '\u7E0A': '\u7F22', '\u7E10': '\u7EC9', '\u7E11': '\u7F23',
    '\u7E1B': '\u7F1A', '\u7E1D': '\u7F1C', '\u7E1E': '\u7F1F', '\u7E23': '\u53BF', '\u7E2B': '\u7F1D', '\u7E2E': '\u7F29',
    '\u7E31': '\u7EB5', '\u7E32': '\u7F27', '\u7E34': '\u7EA4', '\u7E35': '\u7F26', '\u7E37': '\u7F15', '\u7E39': '\u7F25',
    '\u7E3D': '\u603B', '\u7E3E': '\u7EE9', '\u7E43': '\u7EF7', '\u7E45': '\u7F2B', '\u7E46': '\u7F2A', '\u7E52': '\u7F2F',
    '\u7E54': '\u7EC7', '\u7E55': '\u7F2E', '\u7E5A': '\u7F2D', '\u7E5E': '\u7ED5', '\u7E61': '\u7EE3', '\u7E69': '\u7EF3',
    '\u7E6A': '\u7ED8', '\u7E6B': '\u7CFB', '\u7E6D': '\u8327', '\u7E73': '\u7F34', '\u7E79': '\u7ECE', '\u7E7C': '\u7EE7',
    '\u7E7D': '\u7F24', '\u7E8C': '\u7EED', '\u7E8F': '\u7F20', '\u7E93': '\u7F28', '\u7E94': '\u624D', '\u7E96': '\u7EA4',
    '\u7E9C': '\u7F06', '\u7F3D': '\u94B5', '\u7F48': '\u575B', '\u7F4C': '\u7F42', '\u7F70': '\u7F5A', '\u7F75': '\u9A82',
    '\u7F77': '\u7F62', '\u7F85': '\u7F57', '\u7F88': '\u7F81', '\u7F8B': '\u8288', '\u7FA8': '\u7FA1', '\u7FA9': '\u4E49',
    '\u7FB6': '\u81BB', '\u7FD2': '\u4E60', '\u7FF9': '\u7FD8', '\u8056': '\u5723', '\u805E': '\u95FB', '\u806F': '\u8054',
    '\u8070': '\u806A', '\u8072': '\u58F0', '\u8073': '\u8038', '\u8076': '\u8042', '\u8077': '\u804C', '\u807D': '\u542C',
    '\u807E': '\u804B', '\u8085': '\u8083', '\u8105': '\u80C1', '\u8108': '\u8109', '\u8123': '\u5507', '\u8129': '\u4FEE',
    '\u812B': '\u8131', '\u8139': '\u80C0', '\u814E': '\u80BE', '\u8166': '\u8111', '\u816B': '\u80BF', '\u8173': '\u811A',
    '\u8178': '\u80A0', '\u819A': '\u80A4', '\u81A0': '\u80F6', '\u81A9': '\u817B', '\u81BD': '\u80C6', '\u81BE': '\u810D',
    '\u81BF': '\u8113', '\u81C9': '\u8138', '\u81CD': '\u8110', '\u81CF': '\u8191', '\u81D8': '\u814A', '\u81DA': '\u80EA',
    '\u81DF': '\u810F', '\u81E2': '\u81DC', '\u81E5': '\u5367', '\u81E8': '\u4E34', '\u81FA': '\u53F0', '\u8207': '\u4E0E',
    '\u8208': '\u5174', '\u8209': '\u4E3E', '\u820A': '\u65E7', '\u8259': '\u8231', '\u8266': '\u8230', '\u8271': '\u8270',
    '\u8277': '\u8273', '\u82BB': '\u520D', '\u82E7': '\u82CE', '\u8332': '\u5179', '\u834A': '\u8346', '\u838A': '\u5E84',
    '\u8396': '\u830E', '\u83A2': '\u835A', '\u83A7': '\u82CB', '\u83EF': '\u534E', '\u83F4': '\u5EB5', '\u83F8': '\u70DF',
    '\u8407': '\u82CC', '\u840A': '\u83B1', '\u842C': '\u4E07', '\u8435': '\u83B4', '\u8449': '\u53F6', '\u8466': '\u82C7',
    '\u8477': '\u8364', '\u8490': '\u641C', '\u849E': '\u8385', '\u84BC': '\u82CD', '\u84C0': '\u836A', '\u84C6': '\u5E2D',
    '\u84CB': '\u76D6', '\u84EE': '\u83B2', '\u8514': '\u535C', '\u8523': '\u848B', '\u8525': '\u8471', '\u852D': '\u836B',
    '\u8569': '\u8361', '\u856A': '\u829C', '\u856D': '\u8427', '\u858A': '\u84DF', '\u8591': '\u59DC', '\u8594': '\u8537',
    '\u85A6': '\u8350', '\u85A9': '\u8428', '\u85B9': '\u82D4', '\u85BA': '\u8360', '\u85CD': '\u84DD', '\u85DD': '\u827A',
    '\u85E5': '\u836F', '\u85EA': '\u85AE', '\u85F9': '\u853C', '\u85FA': '\u853A', '\u8606': '\u82A6', '\u8607': '\u82CF',
    '\u860A': '\u8574', '\u860B': '\u82F9', '\u861A': '\u85D3', '\u862D': '\u5170', '\u863F': '\u841D', '\u8655': '\u5904',
    '\u865B': '\u865A', '\u865C': '\u864F', '\u865F': '\u53F7', '\u8667': '\u4E8F', '\u86FB': '\u8715', '\u8706': '\u86AC',
    '\u8755': '\u8680', '\u8766': '\u867E', '\u8768': '\u8671', '\u8778': '\u8717', '\u879E': '\u8682', '\u87A2': '\u8424',
    '\u87BB': '\u877C', '\u87C8': '\u8748', '\u87EC': '\u8749', '\u87EF': '\u86F2', '\u87F2': '\u866B', '\u87FB': '\u8681',
    '\u8805': '\u8747', '\u880D': '\u874E', '\u8814': '\u869D', '\u881F': '\u8721', '\u8823': '\u86CE', '\u8831': '\u86CA',
    '\u8836': '\u8695', '\u883B': '\u86EE', '\u8853': '\u672F', '\u885B': '\u536B', '\u885D': '\u51B2', '\u889E': '\u886E',
    '\u88CA': '\u8885', '\u88DC': '\u8865', '\u88DD': '\u88C5', '\u88E1': '\u91CC', '\u88FD': '\u5236', '\u8907': '\u590D',
    '\u8932': '\u88E4', '\u8938': '\u891B', '\u893B': '\u4EB5', '\u8956': '\u8884', '\u8960': '\u88C6', '\u8964': '\u8934',
    '\u896A': '\u889C', '\u896C': '\u6446', '\u896F': '\u886C', '\u8972': '\u88AD', '\u898B': '\u89C1', '\u898F': '\u89C4',
    '\u8993': '\u89C5', '\u8996': '\u89C6', '\u89A6': '\u89CE', '\u89AA': '\u4EB2', '\u89AC': '\u89CA', '\u89B2': '\u89D0',
    '\u89BA': '\u89C9', '\u89BD': '\u89C8', '\u89C0': '\u89C2', '\u89F4': '\u89DE', '\u89F8': '\u89E6', '\u8A02': '\u8BA2',
    '\u8A03': '\u8BA3', '\u8A08': '\u8BA1', '\u8A0A': '\u8BAF', '\u8A0C': '\u8BA7', '\u8A0E': '\u8BA8', '\u8A10': '\u8BA6',
    '\u8A13': '\u8BAD', '\u8A15': '\u8BAA', '\u8A16': '\u8BAB', '\u8A17': '\u6258', '\u8A18': '\u8BB0', '\u8A1B': '\u8BB9',
    '\u8A1D': '\u8BB6', '\u8A1F': '\u8BBC', '\u8A22': '\u4723', '\u8A23': '\u8BC0', '\u8A25': '\u8BB7', '\u8A2A': '\u8BBF',
    '\u8A2D': '\u8BBE', '\u8A31': '\u8BB8', '\u8A34': '\u8BC9', '\u8A36': '\u8BC3', '\u8A3A': '\u8BCA', '\u8A3B': '\u6CE8',
    '\u8A3C': '\u8BC1', '\u8A41': '\u8BC2', '\u8A46': '\u8BCB', '\u8A50': '\u8BC8', '\u8A54': '\u8BCF', '\u8A55': '\u8BC4',
    '\u8A56': '\u8BD0', '\u8A5B': '\u8BC5', '\u8A5E': '\u8BCD', '\u8A60': '\u548F', '\u8A62': '\u8BE2', '\u8A63': '\u8BE3',
    '\u8A66': '\u8BD5', '\u8A69': '\u8BD7', '\u8A6B': '\u8BE7', '\u8A6C': '\u8BDF', '\u8A6D': '\u8BE1', '\u8A6E': '\u8BE0',
    '\u8A70': '\u8BD8', '\u8A71': '\u8BDD', '\u8A72': '\u8BE5', '\u8A73': '\u8BE6', '\u8A7C': '\u8BD9', '\u8A85': '\u8BDB',
    '\u8A87': '\u5938', '\u8A8C': '\u5FD7', '\u8A8D': '\u8BA4', '\u8A91': '\u8BF3', '\u8A95': '\u8BDE', '\u8A98': '\u8BF1',
    '\u8A9A': '\u8BEE', '\u8A9E': '\u8BED', '\u8AA0': '\u8BDA', '\u8AA1': '\u8BEB', '\u8AA3': '\u8BEC', '\u8AA4': '\u8BEF',
    '\u8AA5': '\u8BF0', '\u8AA6': '\u8BF5', '\u8AA8': '\u8BF2', '\u8AAA': '\u8BF4', '\u8AB0': '\u8C01', '\u8AB2': '\u8BFE',
    '\u8AB6': '\u8C07', '\u8AB9': '\u8BFD', '\u8ABC': '\u8C0A', '\u8ABF': '\u8C03', '\u8AC2': '\u8C04', '\u8AC4': '\u8C06',
    '\u8AC7': '\u8C08', '\u8AC9': '\u8BFF', '\u8ACB': '\u8BF7', '\u8ACD': '\u8BE4', '\u8AD2': '\u8C05', '\u8AD6': '\u8BBA',
    '\u8ADB': '\u8C00', '\u8ADC': '\u8C0D', '\u8AE6': '\u8C1B', '\u8AE7': '\u8C10', '\u8AEB': '\u8C0F', '\u8AED': '\u8C15',
    '\u8AEE': '\u54A8', '\u8AF1': '\u8BB3', '\u8AF3': '\u8C19', '\u8AF6': '\u8C0C', '\u8AF7': '\u8BBD', '\u8AF8': '\u8BF8',
    '\u8AFA': '\u8C1A', '\u8AFC': '\u8C16', '\u8AFE': '\u8BFA', '\u8B00': '\u8C0B', '\u8B01': '\u8C12', '\u8B02': '\u8C13',
    '\u8B04': '\u8A8A', '\u8B0A': '\u8C0E', '\u8B0E': '\u8C1C', '\u8B10': '\u8C27', '\u8B17': '\u8C24', '\u8B19': '\u8C26',
    '\u8B1B': '\u8BB2', '\u8B1D': '\u8C22', '\u8B20': '\u8C23', '\u8B28': '\u8C1F', '\u8B2B': '\u8C2A', '\u8B2C': '\u8C2C',
    '\u8B39': '\u8C28', '\u8B41': '\u54D7', '\u8B49': '\u8BC1', '\u8B4E': '\u8C32', '\u8B4F': '\u8BA5', '\u8B58': '\u8BC6',
    '\u8B59': '\u8C2F', '\u8B5A': '\u8C2D', '\u8B5C': '\u8C31', '\u8B5F': '\u566A', '\u8B6B': '\u8C35', '\u8B6F': '\u8BD1',
    '\u8B70': '\u8BAE', '\u8B74': '\u8C34', '\u8B77': '\u62A4', '\u8B7D': '\u8A89', '\u8B80': '\u8BFB', '\u8B8A': '\u53D8',
    '\u8B92': '\u8C17', '\u8B93': '\u8BA9', '\u8B96': '\u8C36', '\u8B9A': '\u8D5E', '\u8B9C': '\u8C20', '\u8C3F': '\u6EAA',
    '\u8C48': '\u5C82', '\u8C4E': '\u7AD6', '\u8C50': '\u4E30', '\u8C54': '\u8273', '\u8C6C': '\u732A', '\u8C8D': '\u72F8',
    '\u8C93': '\u732B', '\u8C9D': '\u8D1D', '\u8C9E': '\u8D1E', '\u8CA0': '\u8D1F', '\u8CA1': '\u8D22', '\u8CA2': '\u8D21',
    '\u8CA7': '\u8D2B', '\u8CA8': '\u8D27', '\u8CA9': '\u8D29', '\u8CAA': '\u8D2A', '\u8CAB': '\u8D2F', '\u8CAC': '\u8D23',
    '\u8CAF': '\u8D2E', '\u8CB2': '\u8D40', '\u8CB3': '\u8D30', '\u8CB4': '\u8D35', '\u8CB6': '\u8D2C', '\u8CB7': '\u4E70',
    '\u8CB8': '\u8D37', '\u8CBB': '\u8D39', '\u8CBC': '\u8D34', '\u8CBD': '\u8D3B', '\u8CBF': '\u8D38', '\u8CC0': '\u8D3A',
    '\u8CC1': '\u8D32', '\u8CC2': '\u8D42', '\u8CC3': '\u8D41', '\u8CC4': '\u8D3F', '\u8CC5': '\u8D45', '\u8CC7': '\u8D44',
    '\u8CC8': '\u8D3E', '\u8CCA': '\u8D3C', '\u8CD1': '\u8D48', '\u8CD2': '\u8D4A', '\u8CD3': '\u5BBE', '\u8CDC': '\u8D50',
    '\u8CDE': '\u8D4F', '\u8CE0': '\u8D54', '\u8CE1': '\u8D53', '\u8CE2': '\u8D24', '\u8CE3': '\u5356', '\u8CE4': '\u8D31',
    '\u8CE6': '\u8D4B', '\u8CEA': '\u8D28', '\u8CEC': '\u8D26', '\u8CED': '\u8D4C', '\u8CF4': '\u8D56', '\u8CFA': '\u8D5A',
    '\u8CFB': '\u8D59', '\u8CFC': '\u8D2D', '\u8CFD': '\u8D5B', '\u8D05': '\u8D58', '\u8D08': '\u8D60', '\u8D0A': '\u8D5E',
    '\u8D0D': '\u8D61', '\u8D0F': '\u8D62', '\u8D13': '\u8D43', '\u8D16': '\u8D4E', '\u8D17': '\u8D5D', '\u8D1B': '\u8D63',
    '\u8D95': '\u8D76', '\u8D99': '\u8D75', '\u8DA8': '\u8D8B', '\u8DE1': '\u8FF9', '\u8E10': '\u8DF5', '\u8E34': '\u8E0A',
    '\u8E55': '\u8DF8', '\u8E5F': '\u8FF9', '\u8E63': '\u8E52', '\u8E64': '\u8E2A', '\u8E7A': '\u8DF7', '\u8E82': '\u8DF6',
    '\u8E89': '\u8DB8', '\u8E8A': '\u8E0C', '\u8E8B': '\u8DFB', '\u8E8D': '\u8DC3', '\u8E91': '\u8E2F', '\u8E93': '\u8E2C',
    '\u8EA1': '\u8E51', '\u8EAA': '\u8E8F', '\u8EC0': '\u8EAF', '\u8ECA': '\u8F66', '\u8ECB': '\u8F67', '\u8ECC': '\u8F68',
    '\u8ECD': '\u519B', '\u8ED2': '\u8F69', '\u8ED4': '\u8F6B', '\u8EDB': '\u8F6D', '\u8EDF': '\u8F6F', '\u8EF8': '\u8F74',
    '\u8EFB': '\u8F72', '\u8EFC': '\u8F76', '\u8EFE': '\u8F7C', '\u8F03': '\u8F83', '\u8F09': '\u8F7D', '\u8F0A': '\u8F7E',
    '\u8F12': '\u8F84', '\u8F13': '\u633D', '\u8F14': '\u8F85', '\u8F15': '\u8F7B', '\u8F1B': '\u8F86', '\u8F1C': '\u8F8E',
    '\u8F1D': '\u8F89', '\u8F1E': '\u8F8B', '\u8F1F': '\u8F8D', '\u8F25': '\u8F8A', '\u8F26': '\u8F87', '\u8F29': '\u8F88',
    '\u8F2A': '\u8F6E', '\u8F2F': '\u8F91', '\u8F33': '\u8F8F', '\u8F38': '\u8F93', '\u8F3B': '\u8F90', '\u8F3E': '\u8F97',
    '\u8F3F': '\u8206', '\u8F42': '\u6BC2', '\u8F44': '\u8F96', '\u8F45': '\u8F95', '\u8F49': '\u8F6C', '\u8F4D': '\u8F99',
    '\u8F4E': '\u8F7F', '\u8F54': '\u8F9A', '\u8F5F': '\u8F70', '\u8F61': '\u8F94', '\u8FA6': '\u529E', '\u8FAD': '\u8F9E',
    '\u8FAE': '\u8FAB', '\u8FAF': '\u8FA9', '\u8FB2': '\u519C', '\u8FF4': '\u56DE', '\u9015': '\u5F84', '\u9019': '\u8FD9',
    '\u9023': '\u8FDE', '\u9031': '\u5468', '\u9032': '\u8FDB', '\u904A': '\u6E38', '\u904B': '\u8FD0', '\u904E': '\u8FC7',
    '\u9054': '\u8FBE', '\u9055': '\u8FDD', '\u9059': '\u9065', '\u905C': '\u900A', '\u905E': '\u9012', '\u9060': '\u8FDC',
    '\u9069': '\u9002', '\u9072': '\u8FDF', '\u9077': '\u8FC1', '\u9078': '\u9009', '\u907A': '\u9057', '\u907C': '\u8FBD',
    '\u9081': '\u8FC8', '\u9084': '\u8FD8', '\u9087': '\u8FE9', '\u908A': '\u8FB9', '\u908F': '\u903B', '\u9090': '\u9026',
    '\u90F5': '\u90AE', '\u9109': '\u4E61', '\u9112': '\u90B9', '\u9127': '\u9093', '\u912D': '\u90D1', '\u9130': '\u90BB',
    '\u9134': '\u90BA', '\u9148': '\u90E6', '\u9183': '\u814C', '\u919C': '\u4E11', '\u919E': '\u915D', '\u91A3': '\u7CD6',
    '\u91AB': '\u533B', '\u91AC': '\u9171', '\u91B1': '\u9166', '\u91C0': '\u917F', '\u91C1': '\u8845', '\u91C5': '\u917D',
    '\u91CB': '\u91CA', '\u91D0': '\u5398', '\u91D7': '\u948A', '\u91D8': '\u9489', '\u91D9': '\u948B', '\u91DD': '\u9488',
    '\u91E3': '\u9493', '\u91E6': '\u6263', '\u91E7': '\u948F', '\u91E9': '\u9492', '\u91F5': '\u9497', '\u9209': '\u94A0',
    '\u920D': '\u949D', '\u9210': '\u94A4', '\u9211': '\u94A3', '\u9214': '\u949E', '\u9215': '\u94AE', '\u921E': '\u94A7',
    '\u9223': '\u9499', '\u9234': '\u94C3', '\u9237': '\u94B4', '\u9238': '\u94B9', '\u9239': '\u94CD', '\u923D': '\u94B8',
    '\u923E': '\u94C0', '\u923F': '\u94BF', '\u9240': '\u94BE', '\u9245': '\u5DE8', '\u9249': '\u94C9', '\u924B': '\u94C7',
    '\u924D': '\u94CB', '\u9251': '\u94C2', '\u9257': '\u94B3', '\u925A': '\u94C6', '\u925B': '\u94C5', '\u9264': '\u94A9',
    '\u9278': '\u94F0', '\u927B': '\u94EC', '\u9280': '\u94F6', '\u9285': '\u94DC', '\u9291': '\u94E3', '\u9293': '\u94E8',
    '\u9296': '\u94E2', '\u9298': '\u94ED', '\u929C': '\u8854', '\u92A8': '\u94F5', '\u92AC': '\u94D0', '\u92B3': '\u9510',
    '\u92B7': '\u9500', '\u92BB': '\u9511', '\u92BC': '\u9509', '\u92C1': '\u94DD', '\u92C5': '\u950C', '\u92C7': '\u94A1',
    '\u92D2': '\u950B', '\u92E4': '\u9504', '\u92EA': '\u94FA', '\u92F0': '\u9502', '\u92F8': '\u952F', '\u92FC': '\u94A2',
    '\u9304': '\u5F55', '\u9310': '\u9525', '\u9315': '\u951F', '\u9318': '\u9524', '\u9319': '\u9531', '\u931A': '\u94EE',
    '\u9320': '\u952D', '\u9321': '\u951C', '\u9322': '\u94B1', '\u9326': '\u9526', '\u9328': '\u951A', '\u932B': '\u9521',
    '\u932E': '\u9522', '\u932F': '\u9519', '\u9333': '\u9530', '\u9336': '\u8868', '\u934A': '\u70BC', '\u934B': '\u9505',
    '\u934D': '\u9540', '\u9354': '\u9537', '\u935A': '\u9496', '\u935B': '\u953B', '\u9365': '\u9532', '\u936C': '\u9539',
    '\u9370': '\u953E', '\u9375': '\u952E', '\u937E': '\u949F', '\u9382': '\u9541', '\u938A': '\u9551', '\u9394': '\u9555',
    '\u9396': '\u9501', '\u9398': '\u9549', '\u939A': '\u9524', '\u93A2': '\u94A8', '\u93AC': '\u9550', '\u93AE': '\u9547',
    '\u93B0': '\u9552', '\u93B3': '\u954D', '\u93C3': '\u955E', '\u93C8': '\u94FE', '\u93CD': '\u9559', '\u93D1': '\u955D',
    '\u93D7': '\u94FF', '\u93D8': '\u9535', '\u93DC': '\u9557', '\u93DD': '\u9558', '\u93DF': '\u94F2', '\u93E1': '\u955C',
    '\u93E2': '\u9556', '\u93E4': '\u9542', '\u93E8': '\u933E', '\u93FD': '\u9508', '\u9403': '\u94D9', '\u9418': '\u949F',
    '\u942B': '\u954C', '\u942E': '\u9570', '\u9432': '\u956F', '\u9433': '\u956D', '\u9435': '\u94C1', '\u9438': '\u94CE',
    '\u943A': '\u94DB', '\u9444': '\u94F8', '\u9451': '\u9274', '\u9452': '\u9274', '\u9460': '\u94C4', '\u9463': '\u9573',
    '\u9470': '\u94A5', '\u9472': '\u9576', '\u9477': '\u954A', '\u947C': '\u9523', '\u947D': '\u94BB', '\u947E': '\u92AE',
    '\u947F': '\u51FF', '\u9577': '\u957F', '\u9580': '\u95E8', '\u9582': '\u95E9', '\u9583': '\u95EA', '\u9589': '\u95ED',
    '\u958B': '\u5F00', '\u958E': '\u95F3', '\u958F': '\u95F0', '\u9591': '\u95F2', '\u9592': '\u95F2', '\u9593': '\u95F4',
    '\u9594': '\u95F5', '\u9598': '\u95F8', '\u95A1': '\u9602', '\u95A3': '\u9601', '\u95A4': '\u5408', '\u95A5': '\u9600',
    '\u95A8': '\u95FA', '\u95A9': '\u95FD', '\u95AD': '\u95FE', '\u95B1': '\u9605', '\u95BB': '\u960E', '\u95C6': '\u677F',
    '\u95C8': '\u95F1', '\u95CA': '\u9614', '\u95CB': '\u9615', '\u95CC': '\u9611', '\u95D0': '\u9617', '\u95D4': '\u9616',
    '\u95D5': '\u9619', '\u95D6': '\u95EF', '\u95DC': '\u5173', '\u95E1': '\u9610', '\u95E2': '\u8F9F', '\u9658': '\u9649',
    '\u965D': '\u9655', '\u965E': '\u5347', '\u9663': '\u9635', '\u9670': '\u9634', '\u9673': '\u9648', '\u9678': '\u9646',
    '\u967D': '\u9633', '\u968A': '\u961F', '\u968E': '\u9636', '\u9695': '\u9668', '\u969B': '\u9645', '\u96A8': '\u968F',
    '\u96AA': '\u9669', '\u96B1': '\u9690', '\u96B4': '\u9647', '\u96B8': '\u96B6', '\u96BB': '\u53EA', '\u96CB': '\u96BD',
    '\u96D6': '\u867D', '\u96D9': '\u53CC', '\u96DB': '\u96CF', '\u96DC': '\u6742', '\u96DE': '\u9E21', '\u96E2': '\u79BB',
    '\u96E3': '\u96BE', '\u96F2': '\u4E91', '\u96FB': '\u7535', '\u9711': '\u6CBE', '\u9727': '\u96FE', '\u973D': '\u9701',
    '\u9742': '\u96F3', '\u9744': '\u972D', '\u9748': '\u7075', '\u975C': '\u9759', '\u9766': '\u817C', '\u9768': '\u9765',
    '\u978F': '\u5DE9', '\u97A6': '\u79CB', '\u97C1': '\u7F30', '\u97C3': '\u9791', '\u97C6': '\u5343', '\u97C9': '\u97AF',
    '\u97CB': '\u97E6', '\u97CC': '\u97E7', '\u97D3': '\u97E9', '\u97DC': '\u97EC', '\u97FB': '\u97F5', '\u97FF': '\u54CD',
    '\u9801': '\u9875', '\u9802': '\u9876', '\u9803': '\u9877', '\u9805': '\u9879', '\u9806': '\u987A', '\u9808': '\u987B',
    '\u980A': '\u987C', '\u980C': '\u9882', '\u9810': '\u9884', '\u9811': '\u987D', '\u9812': '\u9881', '\u9813': '\u987F',
    '\u9817': '\u9887', '\u9818': '\u9886', '\u981C': '\u988C', '\u9821': '\u9889', '\u9824': '\u9890', '\u982D': '\u5934',
    '\u9830': '\u988A', '\u9837': '\u9894', '\u9838': '\u9888', '\u9839': '\u9893', '\u983B': '\u9891', '\u9846': '\u9897',
    '\u984C': '\u9898', '\u984D': '\u989D', '\u984E': '\u989A', '\u984F': '\u989C', '\u9853': '\u989B', '\u9858': '\u613F',
    '\u985B': '\u98A0', '\u985E': '\u7C7B', '\u9865': '\u98A2', '\u9867': '\u987E', '\u986B': '\u98A4', '\u986F': '\u663E',
    '\u9870': '\u98A6', '\u9871': '\u9885', '\u98A8': '\u98CE', '\u98AF': '\u98D2', '\u98B1': '\u53F0', '\u98B3': '\u522E',
    '\u98B6': '\u98D3', '\u98BA': '\u98CF', '\u98BC': '\u98D5', '\u98C4': '\u98D8', '\u98DB': '\u98DE', '\u98E2': '\u9965',
    '\u98E9': '\u9968', '\u98EA': '\u996A', '\u98ED': '\u996C', '\u98EF': '\u996D', '\u98F2': '\u996E', '\u98F4': '\u9974',
    '\u98FC': '\u9972', '\u98FD': '\u9971', '\u98FE': '\u9970', '\u9903': '\u997A', '\u9905': '\u997C', '\u9909': '\u9977',
    '\u990A': '\u517B', '\u990C': '\u9975', '\u9912': '\u9981', '\u9913': '\u997F', '\u9918': '\u4F59', '\u991A': '\u80B4',
    '\u991B': '\u9984', '\u991E': '\u996F', '\u9921': '\u9985', '\u9928': '\u9986', '\u9935': '\u5582', '\u993E': '\u998F',
    '\u993F': '\u998A', '\u9945': '\u9992', '\u9949': '\u9991', '\u9951': '\u9965', '\u9952': '\u9976', '\u9957': '\u98E8',
    '\u995C': '\u990D', '\u995E': '\u998B', '\u99AC': '\u9A6C', '\u99AD': '\u9A6D', '\u99AE': '\u51AF', '\u99B1': '\u9A6E',
    '\u99B3': '\u9A70', '\u99B4': '\u9A6F', '\u99C1': '\u9A73', '\u99D0': '\u9A7B', '\u99D1': '\u9A7D', '\u99D2': '\u9A79',
    '\u99D5': '\u9A7E', '\u99D9': '\u9A78', '\u99DB': '\u9A76', '\u99DD': '\u9A7C', '\u99DF': '\u9A77', '\u99E2': '\u9A88',
    '\u99ED': '\u9A87', '\u99F1': '\u9A86', '\u99FF': '\u9A8F', '\u9A01': '\u9A8B', '\u9A0E': '\u9A91', '\u9A16': '\u9A9B',
    '\u9A19': '\u9A97', '\u9A2B': '\u9A9E', '\u9A30': '\u817E', '\u9A37': '\u9A9A', '\u9A3E': '\u9AA1', '\u9A40': '\u84E6',
    '\u9A43': '\u9AA0', '\u9A45': '\u9A71', '\u9A4D': '\u9A81', '\u9A55': '\u9A84', '\u9A57': '\u9A8C', '\u9A5A': '\u60CA',
    '\u9A5B': '\u9A7F', '\u9A5F': '\u9AA4', '\u9A62': '\u9A74', '\u9A65': '\u9AA5', '\u9A6A': '\u9A8A', '\u9AAF': '\u80AE',
    '\u9ACF': '\u9AC5', '\u9AD2': '\u810F', '\u9AD4': '\u4F53', '\u9AD6': '\u9ACB', '\u9AEE': '\u53D1', '\u9B06': '\u677E',
    '\u9B0D': '\u80E1', '\u9B1A': '\u987B', '\u9B22': '\u9B13', '\u9B25': '\u6597', '\u9B27': '\u95F9', '\u9B28': '\u54C4',
    '\u9B31': '\u90C1', '\u9B4E': '\u9B49', '\u9B58': '\u9B47', '\u9B5A': '\u9C7C', '\u9B6F': '\u9C81', '\u9B77': '\u9C7F',
    '\u9B91': '\u9C8D', '\u9BAA': '\u9C94', '\u9BAB': '\u9C9B', '\u9BAD': '\u9C91', '\u9BAE': '\u9C9C', '\u9BC0': '\u9CA7',
    '\u9BC9': '\u9CA4', '\u9BCA': '\u9CA8', '\u9BD6': '\u9CAD', '\u9BDB': '\u9CB7', '\u9BE7': '\u9CB3', '\u9BE8': '\u9CB8',
    '\u9BFD': '\u9CAB', '\u9C0D': '\u9CC5', '\u9C13': '\u9CC3', '\u9C25': '\u9CCF', '\u9C2D': '\u9CCD', '\u9C31': '\u9CA2',
    '\u9C3B': '\u9CD7', '\u9C3E': '\u9CD4', '\u9C49': '\u9CD6', '\u9C54': '\u9CDD', '\u9C56': '\u9CDC', '\u9C57': '\u9CDE',
    '\u9C5F': '\u9C8E', '\u9C77': '\u9CC4', '\u9C78': '\u9C88', '\u9CE5': '\u9E1F', '\u9CE9': '\u9E20', '\u9CF3': '\u51E4',
    '\u9CF4': '\u9E23', '\u9CF6': '\u9E22', '\u9D06': '\u9E29', '\u9D09': '\u9E26', '\u9D12': '\u9E30', '\u9D15': '\u9E35',
    '\u9D1B': '\u9E33', '\u9D23': '\u9E2A', '\u9D26': '\u9E2F', '\u9D28': '\u9E2D', '\u9D3B': '\u9E3F', '\u9D3F': '\u9E3D',
    '\u9D51': '\u9E43', '\u9D5D': '\u9E45', '\u9D60': '\u9E44', '\u9D61': '\u9E49', '\u9D6A': '\u9E4C', '\u9D6C': '\u9E4F',
    '\u9D72': '\u9E4A', '\u9D89': '\u9E51', '\u9DAF': '\u83BA', '\u9DB4': '\u9E64', '\u9DC2': '\u9E5E', '\u9DD3': '\u9E67',
    '\u9DD7': '\u9E25', '\u9DE5': '\u9E36', '\u9DF9': '\u9E70', '\u9DFA': '\u9E6D', '\u9E1A': '\u9E66', '\u9E1B': '\u9E73',
    '\u9E1E': '\u9E3E', '\u9E75': '\u5364', '\u9E79': '\u54B8', '\u9E7C': '\u78B1', '\u9E7D': '\u76D0', '\u9E97': '\u4E3D',
    '\u9EA5': '\u9EA6', '\u9EA9': '\u9EB8', '\u9EB4': '\u66F2', '\u9EB5': '\u9762', '\u9EBC': '\u4E48', '\u9EC3': '\u9EC4',
    '\u9ECC': '\u9EC9', '\u9EDE': '\u70B9', '\u9EE8': '\u515A', '\u9EF4': '\u9709', '\u9EF7': '\u9EE9', '\u9F15': '\u51AC',
    '\u9F34': '\u9F39', '\u9F4A': '\u9F50', '\u9F4B': '\u658B', '\u9F52': '\u9F7F', '\u9F5C': '\u9F87', '\u9F5F': '\u9F83',
    '\u9F61': '\u9F84', '\u9F63': '\u51FA', '\u9F66': '\u9F88', '\u9F67': '\u556E', '\u9F6A': '\u9F8A', '\u9F6C': '\u9F89',
    '\u9F72': '\u9F8B', '\u9F77': '\u9F8C', '\u9F8D': '\u9F99', '\u9F90': '\u5E9E', '\u9F94': '\u9F9A', '\u9F9C': '\u9F9F',
  };

  function filterT2sChar(ch) {
    var v = FILTER_T2S[ch];
    return v === undefined ? ch : v;
  }

  function filterConvertT2s(s) {
    var out = '';
    for (var i = 0; i < s.length; i++) out += filterT2sChar(s.charAt(i));
    return out;
  }
  // END GENERATED app_filter_t2s

  function normalizeFilterText(input) {
    var s = input === null || input === undefined ? '' : String(input);
    s = s.replace(FILTER_REMOVE, '');
    if (typeof s.normalize === 'function') s = s.normalize('NFKD'); // 舊瀏覽器沒有就跳過這一步
    s = s.replace(FILTER_COMBINING, '');
    s = filterConvertT2s(s);
    s = s.toLowerCase().replace(/\u03C2/g, '\u03C3');
    s = s.replace(FILTER_PUNCT, ' ');
    return s.replace(/\s+/g, ' ').replace(/^\s+|\s+$/g, '');
  }

  function filterNum(value) {
    var n = typeof value === 'number' ? value : typeof value === 'string' && value.replace(/\s/g, '') !== '' ? Number(value) : 0;
    return isFinite(n) ? n : 0;
  }

  function filterField(app, key, upper) {
    if (!app) return undefined;
    return app[key] !== undefined && app[key] !== null ? app[key] : app[upper];
  }

  function filterText(value) {
    return value === null || value === undefined ? '' : String(value);
  }

  function filterHidden(app) {
    return !!(app && app.hidden);
  }

  function filterRunning(app) {
    return !!(app && app.running);
  }

  function filterVrOne(value) {
    return value === true || filterNum(value) === 1;
  }

  function filterKind(app) {
    var kind = filterField(app, 'vrKind', 'VrKind');
    if (kind === 'only' || kind === 'optional') return kind;
    return filterVrOne(filterField(app, 'isVr', 'IsVr')) ? 'optional' : 'flat';
  }

  function filterLastPlayed(app) {
    return filterNum(filterField(app, 'lastPlayed', 'LastPlayed'));
  }

  function filterPlaytime(app) {
    return filterNum(filterField(app, 'playtime', 'Playtime'));
  }

  function filterSource(app) {
    return filterText(filterField(app, 'source', 'Source'));
  }

  function filterHasPlayData(app) {
    return filterLastPlayed(app) > 0 || filterPlaytime(app) > 0;
  }

  function filterIsRecent(app, now) {
    var last = filterLastPlayed(app);
    return last > 0 && now - last <= FILTER_RECENT_MAX;
  }

  function filterIsNew(app) {
    return filterSource(app).replace(/^\s+|\s+$/g, '') !== '' && filterLastPlayed(app) === 0 && filterPlaytime(app) === 0;
  }

  function filterBaseMatchesTab(app, tab, now) {
    if (tab === 'all' || !tab) return true;
    if (tab === 'vr') {
      var k = filterKind(app);
      return k === 'only' || k === 'optional';
    }
    if (tab === 'flat') {
      var kf = filterKind(app);
      return kf === 'flat' || kf === 'optional';
    }
    if (tab === 'recent') return filterIsRecent(app, now);
    if (tab === 'new') return filterIsNew(app);
    return false;
  }

  function filterMatchesTab(app, tab, now) {
    return filterRunning(app) || filterBaseMatchesTab(app, tab, now);
  }

  function filterMatchesQuery(query, name) {
    var q = normalizeFilterText(query);
    if (!q) return true;
    return filterMatchesNormalizedFields([normalizeFilterText(name)], q);
  }

  // 多欄位比對：查詢的每個詞要在同一個欄位全部命中才算；normalizedQuery 已正規化（ES5 版，與 app-filter.js 同一套）
  function filterMatchesNormalizedFields(fields, normalizedQuery) {
    if (!normalizedQuery) return true;
    var terms = normalizedQuery.split(' ');
    for (var f = 0; f < fields.length; f++) {
      var fieldText = fields[f];
      var compact = fieldText.replace(/ /g, '');
      var all = true;
      for (var i = 0; i < terms.length; i++) {
        var term = terms[i];
        var hay = term.length >= 4 ? compact : fieldText;
        if (hay.indexOf(term) === -1) { all = false; break; }
      }
      if (all) return true;
    }
    return false;
  }

  function filterStringAliases(aliases) {
    var out = [];
    if (!aliases || typeof aliases.length !== 'number') return out;
    for (var i = 0; i < aliases.length; i++) {
      if (typeof aliases[i] === 'string') out.push(aliases[i]);
    }
    return out;
  }

  function filterMatchesFields(query, name, aliases) {
    var q = normalizeFilterText(query);
    if (!q) return true;
    var fields = [normalizeFilterText(name)];
    var list = filterStringAliases(aliases);
    for (var i = 0; i < list.length; i++) fields.push(normalizeFilterText(list[i]));
    return filterMatchesNormalizedFields(fields, q);
  }

  // 每款的正規化結果快取：清單載入時先算好（filterPrepareApps），打字時只比對快取、不重做正規化；
  // title 或 aliases 變了才重算。沒有 WeakMap 的舊瀏覽器退回每次現算，結果相同（ES5 限定語法）
  var filterFieldsCache = typeof WeakMap === 'function' ? new WeakMap() : null;

  function filterSameAliases(a, b) {
    if (a.length !== b.length) return false;
    for (var i = 0; i < a.length; i++) {
      if (a[i] !== b[i]) return false;
    }
    return true;
  }

  function filterFieldsOf(app) {
    var title = app && app.title !== null && app.title !== undefined ? String(app.title) : '';
    var aliases = filterStringAliases(app ? app.aliases : undefined);
    var fields = [normalizeFilterText(title)];
    var i;
    if (filterFieldsCache && app && (typeof app === 'object' || typeof app === 'function')) {
      var hit = filterFieldsCache.get(app);
      if (hit && hit.title === title && filterSameAliases(hit.aliases, aliases)) return hit.fields;
      for (i = 0; i < aliases.length; i++) fields.push(normalizeFilterText(aliases[i]));
      filterFieldsCache.set(app, { title: title, aliases: aliases.slice(), fields: fields });
      return fields;
    }
    for (i = 0; i < aliases.length; i++) fields.push(normalizeFilterText(aliases[i]));
    return fields;
  }

  function filterPrepareApps(apps) {
    if (!apps) return;
    for (var i = 0; i < apps.length; i++) filterFieldsOf(apps[i]);
  }

  function filterMatchesSearch(app, query) {
    var q = normalizeFilterText(query);
    if (!q) return true;
    return filterMatchesNormalizedFields(filterFieldsOf(app || {}), q);
  }

  function filterOpts(opts) {
    if (opts === undefined || opts === null) return {};
    if (typeof opts === 'boolean') return { canVr: opts };
    return opts;
  }

  function filterNow(opts) {
    return typeof opts.now === 'number' ? opts.now : Math.floor((new Date()).getTime() / 1000);
  }

  function filterVisible(apps) {
    var list = [];
    if (!apps) return list;
    for (var i = 0; i < apps.length; i++) if (!filterHidden(apps[i])) list.push(apps[i]);
    return list;
  }

  function filterVisibleTabs(apps, options) {
    var opts = filterOpts(options);
    var now = filterNow(opts);
    var list = filterVisible(apps);
    var total = list.length;
    var out = ['all'];
    var i;
    function count(tab) {
      var n = 0;
      for (var j = 0; j < list.length; j++) if (filterBaseMatchesTab(list[j], tab, now)) n++;
      return n;
    }
    function add(tab) {
      var n = count(tab);
      if (n > 0 && n < total) out.push(tab);
    }
    if (opts.canVr) {
      add('vr');
      add('flat');
    }
    if (list.length) {
      var play = false;
      for (i = 0; i < list.length; i++) {
        if (filterHasPlayData(list[i])) {
          play = true;
          break;
        }
      }
      if (play) {
        add('recent');
        add('new');
      }
    }
    return out;
  }

  function filterApps(apps, options) {
    var opts = filterOpts(options);
    var tab = opts.tab || 'all';
    var query = opts.query || '';
    var now = filterNow(opts);
    var list = filterVisible(apps);
    var normalizedQuery = normalizeFilterText(query);
    var out = [];
    var i;
    for (i = 0; i < list.length; i++) {
      var app = list[i];
      if (filterMatchesTab(app, tab, now) && filterMatchesNormalizedFields(filterFieldsOf(app || {}), normalizedQuery)) out.push(app);
    }
    if (tab === 'recent') {
      var indexed = [];
      for (i = 0; i < out.length; i++) indexed.push({ app: out[i], at: i });
      indexed.sort(function (x, y) {
        var d = filterLastPlayed(y.app) - filterLastPlayed(x.app);
        return d !== 0 ? d : x.at - y.at;
      });
      for (i = 0; i < indexed.length; i++) out[i] = indexed[i].app;
    }
    return out;
  }

  function filterBarVisible(visibleCount, alreadyShown) {
    return !!alreadyShown || visibleCount >= FILTER_MIN_APPS;
  }

  // ---- 預設桌面模式（與 desktop-mode.js 同一套規則） ----
  function desktopAppName(app) {
    var v = filterField(app, 'title', 'Title');
    if (v === undefined || v === null) v = filterField(app, 'name', 'Name');
    return filterText(v);
  }
  /** 是不是桌面項目：名稱剛好是 Desktop，隱藏的不算 */
  function isDesktopApp(app) {
    return !!app && !filterHidden(app) && desktopAppName(app) === 'Desktop';
  }
  /** 挑桌面項目：手寫的（沒有來源）優先，同名的其他項目只有在沒有手寫時才用；沒有回 null */
  function pickDesktopApp(apps) {
    var fallback = null;
    for (var i = 0; i < (apps || []).length; i++) {
      var app = apps[i];
      if (!isDesktopApp(app)) continue;
      if (filterSource(app).replace(/^\s+|\s+$/g, '') === '') return app;
      if (!fallback) fallback = app;
    }
    return fallback;
  }
  /** 這一頁該顯示清單還是桌面按鈕：設定沒開、或清單裡沒有 Desktop，就照原本顯示清單 */
  function desktopHomeChoice(enabled, apps) {
    var app = enabled ? pickDesktopApp(apps) : null;
    return app ? { kind: 'desktop', app: app } : { kind: 'list', app: null };
  }
  function padUiNeutral() { return { confirm: false, next: false, prev: false }; }
  function padButtonPressed(pad, i) {
    var b = pad && pad.buttons ? pad.buttons[i] : undefined;
    return b === true || !!(b && b.pressed);
  }
  /** 把一支手把的快照收成確認／下一個／上一個三個布林；沒有手把就當作都沒按 */
  function padSnapshot(pad) {
    if (!pad) return padUiNeutral();
    var axes = pad.axes || [];
    var x = typeof axes[0] === 'number' && isFinite(axes[0]) ? axes[0] : 0;
    var y = typeof axes[1] === 'number' && isFinite(axes[1]) ? axes[1] : 0;
    return {
      confirm: padButtonPressed(pad, 0),
      next: padButtonPressed(pad, 15) || padButtonPressed(pad, 13) || x > 0.5 || y > 0.5,
      prev: padButtonPressed(pad, 14) || padButtonPressed(pad, 12) || x < -0.5 || y < -0.5,
    };
  }
  /** 這一次輪詢對畫面操作有沒有新動作（邊緣觸發，按住不重複）：回動作與新的狀態 */
  function padUiAction(prev, pad) {
    var state = padSnapshot(pad);
    // 還沒讀過手把：第一次只記狀態。畫面打開時 A 正按著（剛結束串流）不算新的一下
    if (!prev) return { action: null, state: state };
    var was = prev;
    var action = state.confirm && !was.confirm ? 'activate'
      : state.next && !was.next ? 'next'
        : state.prev && !was.prev ? 'prev' : null;
    return { action: action, state: state };
  }

  function fullscreenElement(doc) {
    return (doc && (doc.fullscreenElement || doc.mozFullScreenElement || doc.webkitFullscreenElement || doc.webkitCurrentFullScreenElement || doc.msFullscreenElement)) || null;
  }
  function fullscreenRequest(el) {
    if (!el) return null;
    var fn = el.requestFullscreen || el.mozRequestFullScreen || el.webkitRequestFullscreen || el.webkitRequestFullScreen || el.msRequestFullscreen;
    if (!fn) return null;
    // 標準版帶 keyboardLock 讓單按 Esc 留給網頁；舊的前綴版不帶，免得舊瀏覽器出錯。選項被拒就退回不帶選項再試
    if (fn !== el.requestFullscreen) return fn.call(el);
    try {
      var p = fn.call(el, { keyboardLock: 'browser' });
      return p && p.catch ? p.catch(function () { return fn.call(el); }) : p;
    } catch (e) {
      return fn.call(el);
    }
  }
  function fullscreenExit(doc) {
    if (!doc) return null;
    var fn = doc.exitFullscreen || doc.mozCancelFullScreen || doc.webkitExitFullscreen || doc.webkitCancelFullScreen || doc.msExitFullscreen;
    return fn ? fn.call(doc) : null;
  }
  function pointerLockElement(doc) {
    return (doc && (doc.pointerLockElement || doc.mozPointerLockElement || doc.webkitPointerLockElement)) || null;
  }
  function pointerLockRequest(el) {
    if (!el) return null;
    var fn = el.requestPointerLock || el.mozRequestPointerLock || el.webkitRequestPointerLock;
    return fn ? fn.call(el) : null;
  }
  function pointerLockExit(doc) {
    if (!doc) return null;
    var fn = doc.exitPointerLock || doc.mozExitPointerLock || doc.webkitExitPointerLock;
    return fn ? fn.call(doc) : null;
  }
  /**
   * 真的畫到螢幕上的張數；mozPaintedFrames 最準，沒有才退回 getVideoPlaybackQuality。
   * 有的電視把影片放在硬體圖層，mozPaintedFrames 一直是 0：解得出來就改看沒丟掉的張數，
   * 不然好好的畫面會被當成卡住，一路降到最低畫質
   */
  function displayedFrames(v) {
    if (!v) return null;
    var painted = typeof v.mozPaintedFrames === 'number' ? v.mozPaintedFrames : null;
    if (painted) return painted;
    if (typeof v.getVideoPlaybackQuality === 'function') {
      try {
        var q = v.getVideoPlaybackQuality();
        if (q && typeof q.totalVideoFrames === 'number') {
          var good = q.totalVideoFrames - (q.droppedVideoFrames || 0);
          if (painted === null || good > 0) return good;
        }
      } catch (e) { /* 舊瀏覽器 */ }
    }
    if (painted !== null) return painted;
    if (typeof v.mozDecodedFrames === 'number') return v.mozDecodedFrames;
    if (typeof v.webkitDecodedFrameCount === 'number') return v.webkitDecodedFrameCount;
    return null;
  }
  function rtcCanUse(env) {
    var P = env && env.RTCPeerConnection;
    if (!P || !env.MediaStream) return false;
    var proto = P.prototype;
    return !!(proto && 'ontrack' in proto && typeof proto.createAnswer === 'function'
      && typeof proto.setRemoteDescription === 'function' && typeof proto.setLocalDescription === 'function');
  }
  /** <video> 可以接 MediaStream 的屬性；舊 Safari 可能只有 webkitSrcObject，Firefox 舊版是 mozSrcObject */
  function videoStreamMode(v) {
    if (!v) return '';
    if ('srcObject' in v) return 'srcObject';
    if ('webkitSrcObject' in v) return 'webkitSrcObject';
    if ('mozSrcObject' in v) return 'mozSrcObject';
    return '';
  }
  function setVideoStream(v, stream) {
    var mode = videoStreamMode(v);
    if (!mode) return false;
    v[mode] = stream;
    return true;
  }
  function rtcVideoCanUse(env, doc) {
    if (!rtcCanUse(env)) return false;
    try {
      var v = doc.createElement('video');
      return !!v && videoStreamMode(v) !== '';
    } catch (e) { return false; }
  }
  /** 有 MSE 照舊先用 WebSocket＋MSE；沒有 MSE 才只能直接走 WebRTC，兩者都沒有不能播 */
  function playbackMode(mse, rtc) { return mse ? 'mse' : rtc ? 'rtc' : ''; }
  /** 探測結果分舊型別與放寬後新增型別：只有新增型別能用且有 WebRTC 時優先 WebRTC，其他有 MSE 先用 MSE */
  function playbackChoice(probe, rtc) {
    if (probe === 'old') return 'mse';
    if (probe === 'new') return rtc ? 'rtc' : 'mse';
    return rtc ? 'rtc' : '';
  }
  /** 直連出問題：有 MSE 才退回 WebSocket；沒有 MSE 只能結束並說明，不能一直等 */
  function rtcFailureAction(canMse, active) { return canMse ? (active ? 'ws' : 'close') : 'fail'; }
  /** 只有新增 MSE 型別且直連失敗（connect／no_video／lost），這一場還沒試過或已被證實不行時才改試 MSE 一次 */
  function directMseFallback(mseKind, canMse, mseTried, mseBroken, kind) {
    if (mseKind !== 'new' || canMse || mseTried || mseBroken) return false;
    return kind === 'connect' || kind === 'no_video' || kind === 'lost';
  }
  /** 沒有 MSE 時直連失敗要顯示的原因（沿用一般頁面的字串） */
  function rtcFailText(kind) {
    if (kind === 'codec') return 'err_no_common_codec';
    if (kind === 'no_video') return 'err_no_video';
    return 'err_connection_failed';
  }
  /** 還沒開始處理 offer 前收到的訊息：新的 offer 取代舊 offer，但先到的 ICE 候選要留下
   *  （libjuice 的 host 候選可能比 offer 早送到；丟掉就只剩 srflx） */
  function earlySignal(list, m) {
    if (m.t !== 'offer') return list.length < 64 ? list.concat([m]) : list;
    var kept = [];
    for (var i = 0; i < list.length; i++) if (list[i].t !== 'offer') kept.push(list[i]);
    kept.push(m);
    return kept;
  }
  function offerHasH264(sdp) {
    return typeof sdp === 'string' && /^m=video /m.test(sdp) && /a=rtpmap:\d+ h264\//i.test(sdp);
  }
  /** 瀏覽器產生的 answer 真的收得到 H.264（影像不是 inactive、埠不是 0、有 H.264） */
  function answerHasH264(sdp) {
    if (typeof sdp !== 'string') return false;
    var parts = sdp.split(/^m=/m);
    for (var i = 1; i < parts.length; i++) {
      var sec = 'm=' + parts[i];
      var m = /^m=video\s+(\d+)\s/.exec(sec);
      if (!m || m[1] === '0') continue;
      if (/^a=inactive\s*$/m.test(sec)) continue;
      if (/^a=rtpmap:\d+ h264\//im.test(sec)) return true;
    }
    return false;
  }
  /** 閘道重提的 offer：只有 DataChannel，沒有影像 */
  function offerDataOnly(sdp) {
    return /(^|\n)m=application /.test(String(sdp || '')) && !/(^|\n)m=video /.test(String(sdp || ''));
  }
  /** answer 沒有 H.264 時，還能不能留下只有 DataChannel 的連線（影片照舊走 WebSocket＋MSE） */
  function audioOnlyUsable(canMse, hasDataChannel) { return !!(canMse && hasDataChannel); }
  function rtcChannelCanUse(pc) {
    if (!pc) return false;
    return typeof pc.createDataChannel === 'function' || 'ondatachannel' in pc;
  }
  /** DataChannel 收到的是不是一個完整的 ADPCM 封包（含前幾包冗餘的標頭也檢查） */
  function audioPacketValid(buf) {
    var u = null;
    if (buf instanceof Uint8Array) u = buf;
    else if (buf && typeof buf.byteLength === 'number') {
      try { u = new Uint8Array(buf); } catch (e) { u = buf.buffer ? new Uint8Array(buf.buffer, buf.byteOffset || 0, buf.byteLength) : null; }
    }
    if (!u || u.length <= 16 || u[0] !== 4) return false;
    var flags = u[1] || 0;
    var count = flags >> 4;
    var at = 8 + count * 4;
    if (at >= u.length) return false;
    for (var i = 0; i < count; i++) {
      var h = 8 + i * 4;
      if (h + 4 > u.length) return false;
      at += u[h] | (u[h + 1] << 8);
      if (at >= u.length) return false;
    }
    return u.length - at > 8;
  }
  /** 通道開著卻超過 500 毫秒沒收到聲音 */
  function audioDcStalled(open, elapsedMs) {
    return !!open && typeof elapsedMs === 'number' && isFinite(elapsedMs) && elapsedMs >= AUDIO_DC_STALL_MS;
  }
  /**
   * 主機沒出聲時本來就不送封包，光看「多久沒收到」分不出通道壞了。先請閘道兩邊都送（ask）；
   * 之後只有 WebSocket 有聲音、DataChannel 沒有，才是真的壞了（dead）。
   */
  function audioDcVerdict(open, elapsedMs, only, wsPackets) {
    if (!audioDcStalled(open, elapsedMs)) return '';
    if (only) return 'ask';
    return wsPackets >= AUDIO_DC_DEAD_PACKETS ? 'dead' : '';
  }
  /** 幀號差（32 位元繞回也算得對）：a 比 b 新回正數 */
  function frameDiff32(a, b) { return (a - b) | 0; }
  /** 重送間隔看來回時間：不清楚時 100 毫秒，夾在 50～1000 */
  function videoResendInterval(rttMs) {
    if (typeof rttMs !== 'number' || !isFinite(rttMs) || rttMs <= 0) return 100;
    return clamp(Math.round(rttMs * 2), 50, 1000);
  }
  /** 相容頁設定裡的 videoDc（localStorage 的 viple.compat，預設 false；介面不加選項） */
  function videoDcSetting(kept) { return !!(kept && kept.videoDc === true); }
  /** 影像走 DataChannel 的條件：設定打開、這一場還沒有退回過、有 MSE、有資料通道 */
  function videoDcUsable(setting, dead, canMse, hasDataChannel) {
    return setting === true && !dead && audioOnlyUsable(canMse, hasDataChannel);
  }
  /**
   * DataChannel 組好的幀要不要現在交給播放器：已經看過的不要重播（drop）、下一幀正好接著的才送（deliver）、
   * 還跳著號的先留著（hold）等 WebSocket 或前一幀補上；證實走 DataChannel 後照組包順序送就好
   */
  function videoDcDeliverable(watermark, frame, confirmed) {
    if (typeof watermark !== 'number' || !isFinite(watermark)) return 'deliver';
    var diff = frameDiff32(frame, watermark);
    if (diff <= 0) return 'drop';
    if (confirmed || diff === 1) return 'deliver';
    return 'hold';
  }
  /** 一片影像 DataChannel 封包：magic、旗標、流水號、片序、幀號、總長先驗好，不對回 null */
  function parseVideoDcPacket(buf) {
    var u = null;
    if (buf instanceof Uint8Array) u = buf;
    else if (buf && typeof buf.byteLength === 'number') {
      try { u = new Uint8Array(buf); } catch (e) { u = buf.buffer ? new Uint8Array(buf.buffer, buf.byteOffset || 0, buf.byteLength) : null; }
    }
    if (!u || u.length <= VIDEO_DC_HEADER || u.length > VIDEO_DC_MAX_PACKET) return null;
    if (u[0] !== 86 || (u[1] & ~1) !== 0) return null; // 0x56 的 'V'，旗標只收 bit0
    var seq = u[2] | (u[3] << 8);
    var index = u[4] | (u[5] << 8);
    var count = u[6] | (u[7] << 8);
    var frame = (u[8] | (u[9] << 8) | (u[10] << 16) | (u[11] << 24)) >>> 0;
    var total = (u[12] | (u[13] << 8) | (u[14] << 16) | (u[15] << 24)) >>> 0;
    if (!count || count > 4096 || index >= count) return null;
    if (total <= VIDEO_DC_HEADER || total > VIDEO_DC_MAX_FRAME) return null;
    if (count !== Math.ceil(total / VIDEO_DC_PAYLOAD)) return null;
    var expect = index + 1 < count ? VIDEO_DC_PAYLOAD : total - index * VIDEO_DC_PAYLOAD;
    if (u.length - VIDEO_DC_HEADER !== expect) return null;
    return { seq: seq, index: index, count: count, frame: frame, total: total, key: (u[1] & 1) !== 0, view: u };
  }
  /**
   * 影像 DataChannel 的組包：亂序、重片直接放（照幀號加片號，流水號繞回沒影響）；
   * tick 負責要重送（合併、同一片最多兩次、間隔看 rtt）和過期丟幀（期限跟著 keep 緩衝）。
   * 組好的幀照幀號順序放出來，中間缺的先補齊或過期才往下走。
   */
  function VideoDcReassembler() {
    this.frames = {};
    this.order = [];
    this.bytes = 0;
    this.next = null;
    this.newest = null; // 收到過片的最新一幀
    this.maxBytes = VIDEO_DC_MAX_BYTES;
  }
  VideoDcReassembler.prototype.reset = function () {
    this.frames = {};
    this.order = [];
    this.bytes = 0;
    this.next = null;
    this.newest = null;
  };
  VideoDcReassembler.prototype.keyOf = function (frame) { return 'f' + (frame >>> 0); };
  VideoDcReassembler.prototype.remove = function (frame) {
    var k = this.keyOf(frame);
    var e = this.frames[k];
    if (!e) return null;
    delete this.frames[k];
    this.bytes -= e.stored || 0;
    if (this.bytes < 0) this.bytes = 0;
    for (var i = 0; i < this.order.length; i++) {
      if (this.order[i] === frame) { this.order.splice(i, 1); break; }
    }
    return e;
  };
  /** next 前面有缺號但後面已經有幀了：補一個佔位，只等過期丟掉、不知道片數所以不重送 */
  VideoDcReassembler.prototype.ensureGap = function () {
    if (this.next === null || this.frames[this.keyOf(this.next)]) return;
    var ref = null;
    for (var i = 0; i < this.order.length; i++) {
      var e = this.frames[this.keyOf(this.order[i])];
      if (e && frameDiff32(e.frame, this.next) > 0 && (ref === null || e.firstAt < ref)) ref = e.firstAt;
    }
    if (ref === null) return;
    var gap = { frame: this.next >>> 0, key: false, count: 0, total: 0, pieces: [], got: 0, stored: 0,
      firstAt: ref, tries: {}, lastTry: {}, asked: false, absent: true, complete: false, packet: null };
    this.frames[this.keyOf(gap.frame)] = gap;
    this.order.push(gap.frame);
  };
  /** WebSocket 先送到這一幀：在此之前的缺號先補佔位（之後 DataChannel 的片到了就轉成真正的幀） */
  VideoDcReassembler.prototype.expect = function (frame, at) {
    if (this.next === null) { this.next = frame >>> 0; return; }
    var guard = 0;
    var f = this.next >>> 0;
    while (frameDiff32(f, frame) < 0 && guard++ < 4096) {
      if (!this.frames[this.keyOf(f)]) {
        var gap = { frame: f, key: false, count: 0, total: 0, pieces: [], got: 0, stored: 0,
          firstAt: at, tries: {}, lastTry: {}, asked: false, absent: true, complete: false, packet: null };
        this.frames[this.keyOf(f)] = gap;
        this.order.push(f);
      }
      f = (f + 1) >>> 0;
    }
  };
  VideoDcReassembler.prototype.release = function () {
    var out = [];
    this.ensureGap();
    while (this.next !== null) {
      var e = this.frames[this.keyOf(this.next)];
      if (!e || !e.complete) break;
      out.push({ packet: e.packet, frame: e.frame, key: e.key, late: e.asked });
      this.remove(e.frame);
      this.next = (this.next + 1) >>> 0;
      this.ensureGap();
    }
    return out;
  };
  VideoDcReassembler.prototype.evict = function () {
    var dropped = [];
    var guard = 0;
    while (this.bytes > this.maxBytes && this.order.length && guard++ < 100000) {
      var victim = null;
      for (var i = 0; i < this.order.length; i++) {
        var e = this.frames[this.keyOf(this.order[i])];
        if (e && !e.complete) { victim = e; break; }
      }
      if (!victim) victim = this.frames[this.keyOf(this.order[0])];
      if (!victim) break;
      dropped.push(victim.frame);
      var wasNext = this.next !== null && victim.frame === this.next;
      this.remove(victim.frame);
      if (wasNext) this.next = (this.next + 1) >>> 0;
    }
    return dropped;
  };
  VideoDcReassembler.prototype.push = function (buf, at) {
    var empty = { released: [], dropped: [] };
    var p = parseVideoDcPacket(buf);
    if (!p) { empty.bad = true; return empty; }
    var k = this.keyOf(p.frame);
    if (this.next !== null && frameDiff32(p.frame, this.next) < 0) return empty; // 已經過期丟掉的幀，晚到的片不收
    var e = this.frames[k];
    if (e && e.absent) { // 佔位等到的第一片：轉成真正的幀，第一片時間留著算期限
      e.absent = false;
      e.total = p.total;
      e.count = p.count;
      e.key = p.key;
      e.pieces = [];
      e.got = 0;
      e.stored = 0;
    } else if (e && (e.total !== p.total || e.count !== p.count || e.key !== p.key)) return empty;
    if (!e) {
      e = { frame: p.frame, key: p.key, count: p.count, total: p.total, pieces: [], got: 0, stored: 0,
        firstAt: at, tries: {}, lastTry: {}, asked: false, absent: false, complete: false, packet: null };
      this.frames[k] = e;
      this.order.push(p.frame);
      if (this.next === null) this.next = p.frame;
    }
    if (this.newest === null || frameDiff32(p.frame, this.newest) > 0) this.newest = p.frame;
    if (e.complete || e.pieces[p.index]) return empty;
    e.lastAt = at;
    if (e.maxIndex === undefined || p.index > e.maxIndex) e.maxIndex = p.index;
    var payload = new Uint8Array(p.view.subarray(VIDEO_DC_HEADER));
    e.pieces[p.index] = payload;
    e.got++;
    e.stored += payload.length;
    this.bytes += payload.length;
    var dropped = this.evict();
    if (this.frames[k] !== e) return { released: this.release(), dropped: dropped };
    if (e.got === e.count) {
      var packet = new Uint8Array(e.total);
      for (var i = 0; i < e.count; i++) packet.set(e.pieces[i], i * VIDEO_DC_PAYLOAD);
      e.packet = packet;
      e.complete = true;
    }
    return { released: this.release(), dropped: dropped };
  };
  VideoDcReassembler.prototype.tick = function (at, keepMs, rttMs) {
    var resend = [];
    var dropped = [];
    this.ensureGap();
    var frames = this.order.slice();
    for (var n = 0; n < frames.length; n++) {
      var e = this.frames[this.keyOf(frames[n])];
      if (!e || e.complete) continue;
      var age = at - e.firstAt;
      if (typeof keepMs === 'number' && keepMs > 0 && age >= keepMs) {
        dropped.push(e.frame);
        var wasNext = this.next !== null && e.frame === this.next;
        this.remove(e.frame);
        if (wasNext) this.next = (this.next + 1) >>> 0;
        continue;
      }
      if (age < VIDEO_DC_REORDER_MS) continue;
      if (e.absent) {
        // 整幀都沒到：不知道共幾片，先要第 0 片探片數（要到才知道後面缺哪些）
        var atries = e.tries[0] || 0;
        var alast = e.lastTry[0] || 0;
        if (atries < VIDEO_DC_RESEND_MAX && (!alast || at - alast >= videoResendInterval(rttMs))) {
          e.tries[0] = atries + 1;
          e.lastTry[0] = at;
          e.asked = true;
          if (resend.length < VIDEO_DC_NACK_MAX) resend.push([e.frame, 0]);
        }
        continue;
      }
      var interval = videoResendInterval(rttMs);
      // 關鍵幀是分散送的：後面的片可能只是還沒送出，要到了反而多塞一份
      var passed = (this.newest !== null && frameDiff32(this.newest, e.frame) > 0) || at - e.lastAt >= VIDEO_DC_TAIL_MS;
      var end = passed ? e.count : e.maxIndex;
      for (var idx = 0; idx < end; idx++) {
        if (e.pieces[idx] || resend.length >= VIDEO_DC_NACK_MAX) continue;
        var tries = e.tries[idx] || 0;
        if (tries >= VIDEO_DC_RESEND_MAX) continue;
        var last = e.lastTry[idx] || 0;
        if (last && at - last < interval) continue;
        e.tries[idx] = tries + 1;
        e.lastTry[idx] = at;
        e.asked = true;
        resend.push([e.frame, idx]);
      }
    }
    dropped = dropped.concat(this.evict());
    return { resend: resend, dropped: dropped, released: this.release() };
  };
  /**
   * 影像 DataChannel 切換的證據：從關鍵幀起連續收齊（幀號不能跳），滿 1 秒才 confirm；
   * 通道開著卻滿 1 秒沒有完整幀，而且 WebSocket（或閘道 stats 的主機幀號）有在前進，才 dead。
   * 主機靜止、兩邊都沒有新幀時都不判死——跟 audioDcVerdict 同一個坑。
   */
  function VideoDcTracker() {
    this.begunAt = null;
    this.openedAt = null;
    this.completeAt = null;
    this.completeFrame = null;
    this.runStart = null;
    this.runFrame = null;
    this.runAt = null;
    this.wsFrame = null;
    this.wsAtComplete = null;
    this.hostFrame = null;
    this.hostAtComplete = null;
    this.proven = false;
    this.dead = false;
  }
  VideoDcTracker.prototype.begin = function (at) { if (this.begunAt === null) this.begunAt = at; };
  VideoDcTracker.prototype.open = function (at) { if (this.openedAt === null) this.openedAt = at; };
  VideoDcTracker.prototype.prove = function () { this.proven = true; };
  VideoDcTracker.prototype.giveUp = function () { this.dead = true; };
  VideoDcTracker.prototype.ws = function (frame) {
    if (this.wsFrame === null || frameDiff32(frame, this.wsFrame) > 0) this.wsFrame = frame >>> 0;
  };
  VideoDcTracker.prototype.host = function (frame) {
    if (this.hostFrame === null || frameDiff32(frame, this.hostFrame) > 0) this.hostFrame = frame >>> 0;
  };
  VideoDcTracker.prototype.complete = function (frame, key, at) {
    if (this.dead) return '';
    this.open(at);
    this.completeAt = at;
    this.completeFrame = frame >>> 0;
    this.wsAtComplete = this.wsFrame;
    this.hostAtComplete = this.hostFrame;
    if (key) {
      this.runStart = frame >>> 0;
      this.runFrame = frame >>> 0;
      this.runAt = at;
    } else if (this.runStart !== null && frameDiff32(frame, this.runFrame) === 1) {
      this.runFrame = frame >>> 0;
    } else {
      this.runStart = null;
      this.runFrame = null;
    }
    if (!this.proven && this.runStart !== null && at - this.runAt >= VIDEO_DC_CONFIRM_MS) return 'confirm';
    return '';
  };
  VideoDcTracker.prototype.drop = function (frame) {
    if (this.runStart !== null && frameDiff32(frame, this.runStart) >= 0) {
      this.runStart = null;
      this.runFrame = null;
    }
  };
  /** 分頁在背景回來：時間重新算，不拿離開的那段當通道壞了 */
  VideoDcTracker.prototype.pause = function (at) {
    if (this.begunAt !== null) this.begunAt = at;
    if (this.openedAt !== null) this.openedAt = at;
    if (this.completeAt !== null) this.completeAt = at;
    if (this.runStart !== null) this.runAt = at;
    this.wsAtComplete = this.wsFrame;
    this.hostAtComplete = this.hostFrame;
  };
  VideoDcTracker.prototype.close = function () {
    if (this.dead) return '';
    this.dead = true;
    return 'dead';
  };
  VideoDcTracker.prototype.check = function (at) {
    if (this.dead || this.begunAt === null) return '';
    if (this.openedAt === null) {
      return at - this.begunAt >= VIDEO_DC_NO_OPEN_MS && this.wsFrame !== null ? 'dead' : '';
    }
    var since = this.completeAt !== null ? this.completeAt : this.openedAt;
    if (at - since < VIDEO_DC_DEAD_MS) return '';
    // 證據看幀號有沒有越過最後收齊的那一幀：同一幀的另一條路先到不算（切換期兩邊都送）
    var ahead = (this.wsFrame !== null && (this.completeFrame === null || frameDiff32(this.wsFrame, this.completeFrame) > 0)) ||
      (this.hostFrame !== null && (this.completeFrame === null || frameDiff32(this.hostFrame, this.completeFrame) > 0));
    return ahead ? 'dead' : '';
  };
  function rtcStatFields(inb) {
    var out = {};
    if (!inb) return out;
    if (typeof inb.framesDecoded === 'number') out.framesDecoded = inb.framesDecoded;
    if (typeof inb.framesDropped === 'number') out.framesDropped = inb.framesDropped;
    if (typeof inb.jitterBufferDelay === 'number' && typeof inb.jitterBufferEmittedCount === 'number' && inb.jitterBufferEmittedCount > 0) {
      out.jb = Math.round(inb.jitterBufferDelay * 1000 / inb.jitterBufferEmittedCount);
    }
    return out;
  }
  function rtcAdvancing(prev, time) { return typeof prev === 'number' && time > prev + 0.001; }
  /** 滑鼠移動併送的等待毫秒：0＝現在送（第一筆或距上次已滿 waitMs），否則是還要等多久 */
  function moveDelay(lastAt, at, waitMs) {
    if (typeof lastAt !== 'number' || !isFinite(lastAt)) return 0;
    var elapsed = at - lastAt;
    if (!(elapsed < waitMs) || !isFinite(elapsed)) return 0;
    var left = waitMs - elapsed;
    if (!(left > 0)) return 0;
    return Math.min(waitMs, Math.ceil(left));
  }
  /** 手把輪詢間隔：0＝不排計時器；有 API 且正在使用時，有手把每格、沒有就每秒保底 */
  function padPollDelay(hasApi, pads, active) {
    if (!hasApi || !active) return 0;
    return pads > 0 ? PAD_POLL_MS : PAD_SLOW_POLL_MS;
  }
  /** MSE 追趕計時器間隔：暫停時回 0 */
  function chaseDelay(active) { return active ? CHASE_MS : 0; }
  /** 直連檢查計時器間隔：還有 PeerConnection 且還沒收場才排 */
  function rtcCheckDelay(hasPc, stopped) { return hasPc && !stopped ? RTC_CHECK_MS : 0; }

  // 一開頁面就量，點遊戲時多半已經有結果
  var frameGaps = [];
  (function () {
    if (!window.requestAnimationFrame) return;
    var was = 0;
    var step = function (at) {
      if (was && at > was) frameGaps.push(at - was);
      was = at;
      if (frameGaps.length < HZ_SAMPLES) raf(step);
    };
    raf(step);
  })();

  // ---- 文字：直接讀一般頁面的字串檔（每行一個 key: '…'），翻譯只有一份 ----

  var EN = {};
  var TEXT = {};
  var LANG = 'en';

  function parseStrings(src) {
    var out = {};
    var re = /^ {2}(\w+): '((?:[^'\\]|\\.)*)',$/gm;
    var m;
    while ((m = re.exec(src))) out[m[1]] = m[2].replace(/\\(.)/g, function (_, c) { return c === 'n' ? '\n' : c; });
    return out;
  }

  function t(key, vars) {
    var s = pickText(TEXT, EN, key);
    if (vars) {
      if (Object.prototype.toString.call(vars) === '[object Array]') {
        for (var i = 0; i < vars.length; i++) s = s.split('%' + (i + 1)).join(String(vars[i]));
      } else {
        for (var k in vars) s = s.split('{' + k + '}').join(String(vars[k]));
      }
    }
    return s;
  }

  function pickLang(names) {
    var saved = null;
    try { saved = localStorage.getItem('viple.lang'); } catch (e) { /* 讀不到就照瀏覽器語言 */ }
    var list = (saved ? [saved] : []).concat([].slice.call(navigator.languages || [navigator.language || 'en']));
    for (var i = 0; i < list.length; i++) {
      var l = String(list[i]).toLowerCase();
      if (/^zh/.test(l)) return /hans|-(cn|sg)\b/.test(l) ? 'zh-CN' : 'zh-TW';
      if (/^(no|nn)\b/.test(l)) return 'nb';
      for (var j = 0; j < names.length; j++) if (names[j].toLowerCase() === l) return names[j];
      for (j = 0; j < names.length; j++) if (names[j] === l.split('-')[0]) return names[j];
    }
    return 'en';
  }

  function loadText(done) {
    request('GET', 'i18n.js', null, function (status, src) {
      if (status !== 200) { done(); return; }
      var cut = src.indexOf('const EN = {');
      var end = src.indexOf('const NAMES = {');
      EN = parseStrings(src.slice(cut, end));
      var names = [];
      src.slice(end, src.indexOf('};', end)).replace(/(?:^|[\s{,])'?([a-z]{2}(?:-[A-Z]{2})?)'?: '/g, function (_, id) { names.push(id); });
      LANG = pickLang(names);
      document.documentElement.lang = LANG;
      if (LANG === 'en') { done(); return; }
      if (LANG === 'zh-TW') {
        TEXT = parseStrings(src.slice(0, cut));
        done();
        return;
      }
      request('GET', 'lang/' + LANG + '.js', null, function (st, s) {
        if (st === 200) TEXT = parseStrings(s);
        done();
      });
    });
  }

  function request(method, path, body, done) {
    var x = new XMLHttpRequest();
    x.open(method, path);
    x.timeout = 10000;
    if (method === 'POST') {
      // 舊的瀏覽器同站的 POST 不帶 Origin。別的網站加不了自訂標頭（要先過 CORS 預檢，閘道不回），閘道靠它認
      x.setRequestHeader('X-Viple-Page', 'compat');
      x.setRequestHeader('Content-Type', 'application/json');
    }
    x.onload = function () { done(x.status, x.responseText); };
    x.onerror = x.ontimeout = function () { done(0, ''); };
    x.send(body ? JSON.stringify(body) : null);
  }

  // ---- 介面 ----

  var root = document.getElementById('app');

  function h(tag, attrs, kids) {
    var parts = tag.split('.');
    var el = document.createElement(parts[0]);
    if (parts.length > 1) el.className = parts.slice(1).join(' ');
    for (var k in attrs || {}) {
      if (typeof attrs[k] === 'function') el[k] = attrs[k];
      else if (attrs[k] !== null && attrs[k] !== undefined) el.setAttribute(k, attrs[k]);
    }
    [].concat(kids === undefined || kids === null ? [] : kids).forEach(function (c) {
      if (c) el.appendChild(typeof c === 'object' ? c : document.createTextNode(c));
    });
    return el;
  }

  function show(el) {
    while (root.firstChild) root.removeChild(root.firstChild);
    root.appendChild(el);
  }

  function button(label, kind, onclick) {
    return h('button.btn' + (kind ? '.' + kind : ''), { type: 'button', onclick: onclick }, label);
  }

  function loading() {
    show(h('main.center', null, [h('div.spinner'), h('p', null, t('loading'))]));
  }

  function errorView(text, retry) {
    appPage = null;
    show(h('main.center', null, [h('p', { role: 'alert' }, text), button(t('retry'), 'primary', retry || boot)]));
  }

  var MSE_OLD_CODECS = ['avc1.4D402A', 'avc1.64002A'];
  var MSE_NEW_CODECS = ['avc1.42E02A', 'avc1.4D401F', 'avc1.42E01F', 'avc1.42E01E', 'avc1.4D4034', 'avc1.640034', 'avc1.42E034'];
  function codecsSupported(check, codecs) {
    for (var i = 0; i < codecs.length; i++) {
      var codec = codecs[i];
      var types = ['video/mp4; codecs="' + codec + '"', 'video/mp4; codecs="' + codec.toLowerCase() + '"'];
      for (var j = 0; j < types.length; j++) {
        try { if (check(types[j])) return true; } catch (e) { /* 這個寫法不支援 */ }
      }
    }
    return false;
  }
  /**
   * 用功能偵測確認 MSE 收不收 H.264。各瀏覽器對 codec 字串大小寫與 profile 的接受度不同，
   * 每種寫法都試；isTypeSupported 自己丟例外時當作不支援，不要讓清單頁整個掛掉。
   */
  function mseSupported(check) {
    if (typeof check !== 'function') return false;
    return codecsSupported(check, MSE_OLD_CODECS) || codecsSupported(check, MSE_NEW_CODECS);
  }
  /** 回 'old'（原本兩個型別之一）、'new'（只有放寬後新增的型別）或 ''（都不支援） */
  function mseProbe(check) {
    if (typeof check !== 'function') return '';
    if (codecsSupported(check, MSE_OLD_CODECS)) return 'old';
    if (codecsSupported(check, MSE_NEW_CODECS)) return 'new';
    return '';
  }
  function mseProbeWindow() {
    var MS = window.MediaSource;
    if (!MS || typeof MS.isTypeSupported !== 'function') return '';
    return mseProbe(function (type) { return MS.isTypeSupported(type); });
  }
  function mseType() {
    return mseProbeWindow() !== '';
  }
  function avcCodecType(sps, upper) {
    var hex = function (v) { return (v < 16 ? '0' : '') + v.toString(16); };
    var codec = hex(sps[1]) + hex(sps[2]) + hex(sps[3]);
    return 'video/mp4; codecs="avc1.' + (upper ? codec.toUpperCase() : codec) + '"';
  }
  /** 探測看的是常見型別；實際 SPS 的型別也要確認，大小寫都試，函式丟例外算不支援 */
  function mseSpsSupported(sps, check) {
    if (!sps || sps.length < 4 || typeof check !== 'function') return false;
    var lower = avcCodecType(sps, false);
    var upper = avcCodecType(sps, true);
    try { if (check(lower)) return true; } catch (e) { /* 不支援 */ }
    try { if (check(upper)) return true; } catch (e2) { /* 不支援 */ }
    return false;
  }

  // ---- 4K60：用短片實際解一次，決定這一台能不能給 2160p60 ----

  function probeNote(e) {
    if (queuedNotes.length < 20) queuedNotes.push(e);
  }
  function probe4kSkip(reason, cb) {
    probeNote('compat probe4k skip=' + reason);
    if (typeof cb === 'function') cb({ ok: false, skip: reason });
  }
  function probe4kLoadRaw() {
    try {
      if (typeof localStorage === 'undefined' || !localStorage || typeof localStorage.getItem !== 'function') return { ok: false, raw: null };
      return { ok: true, raw: localStorage.getItem(PROBE_KEY) };
    } catch (e) {
      return { ok: false, raw: null };
    }
  }
  function probe4kSaveRaw(raw) {
    try {
      if (typeof localStorage === 'undefined' || !localStorage || typeof localStorage.setItem !== 'function') return false;
      localStorage.setItem(PROBE_KEY, raw);
      return true;
    } catch (e) {
      return false;
    }
  }
  function probe4kClearRaw() {
    try {
      if (typeof localStorage !== 'undefined' && localStorage && typeof localStorage.removeItem === 'function') localStorage.removeItem(PROBE_KEY);
    } catch (e) { /* 清不掉就留著，下次當作上次量到一半 */ }
  }
  function probe4kSaveResult(ok, fps, drop, ms) {
    var rec = {
      state: 'done', ok: ok ? 1 : 0,
      fps: Math.round(typeof fps === 'number' && isFinite(fps) ? fps : 0),
      drop: Math.round((typeof drop === 'number' && isFinite(drop) ? drop : 100) * 10) / 10,
      ms: Math.round(typeof ms === 'number' && isFinite(ms) ? ms : 0),
      at: Date.now()
    };
    var saved = probe4kSaveRaw(JSON.stringify(rec));
    setProbe4kAllowed(!!ok && saved);
    return !!ok && saved;
  }
  function probe4kMarkFailed() {
    probe4kSaveRaw(JSON.stringify({ state: 'done', ok: 0, fps: 0, drop: 100, ms: 0, at: Date.now() }));
    setProbe4kAllowed(false);
  }
  /** 開頁時先讀上次結果（記號殘留留給 probe4k 處理，才會留下 skip 紀錄） */
  function refreshProbe4k() {
    var g = probe4kLoadRaw();
    if (!g.ok) { setProbe4kAllowed(false); return; }
    var st = probe4kStatus(g.raw, Date.now());
    setProbe4kAllowed(st.state === 'valid' && st.ok);
  }
  function mseAccepts4k60() {
    var MS = window.MediaSource;
    if (!MS || typeof MS.isTypeSupported !== 'function') return false;
    return codecsSupported(function (t) { return MS.isTypeSupported(t); }, ['avc1.640034']);
  }
  function probeQuality(v) {
    if (!v || typeof v.getVideoPlaybackQuality !== 'function') return null;
    try {
      var q = v.getVideoPlaybackQuality();
      if (!q || typeof q.totalVideoFrames !== 'number' || !isFinite(q.totalVideoFrames)) return null;
      var drop = typeof q.droppedVideoFrames === 'number' && isFinite(q.droppedVideoFrames) ? q.droppedVideoFrames : 0;
      return { total: q.totalVideoFrames, drop: drop };
    } catch (e) {
      return null;
    }
  }
  function probeCleanup(run) {
    clearTimeout(run.deadline);
    clearTimeout(run.skipTimer);
    clearTimeout(run.sampleTimer);
    run.deadline = run.skipTimer = run.sampleTimer = 0;
    if (run.xhr) {
      var x = run.xhr;
      run.xhr = null;
      x.onload = x.onerror = x.ontimeout = x.onabort = null;
      try { x.abort(); } catch (e) { /* 已經結束 */ }
    }
    var v = run.video;
    if (v) {
      if (v.removeEventListener) {
        if (run.onPlaying) { try { v.removeEventListener('playing', run.onPlaying); } catch (e2) {} }
        if (run.onVideoError) { try { v.removeEventListener('error', run.onVideoError); } catch (e3) {} }
      }
      try { v.onplaying = null; v.onerror = null; } catch (e4) {}
      try { v.pause(); } catch (e5) {}
      try { v.removeAttribute('src'); v.load(); } catch (e6) {}
      if (v.parentNode && v.parentNode.removeChild) { try { v.parentNode.removeChild(v); } catch (e7) {} }
      run.video = null;
    }
    if (run.url) {
      try { URL.revokeObjectURL(run.url); } catch (e8) {}
      run.url = null;
    }
  }
  function probeDone(run, ok, fps, drop, ms) {
    if (!run || run.done) return;
    run.done = true;
    if (probeRun === run) probeRun = null;
    var played = !!run.video;
    probeCleanup(run);
    if (!played) {
      // 短片沒抓到（網路慢或斷）不代表解不動：不記結果，下次再量
      probe4kClearRaw();
      setProbe4kAllowed(false);
      probe4kSkip('download', run.cb);
      return;
    }
    var good = probe4kSaveResult(!!ok, fps, drop, ms);
    probeNote('compat probe4k ok=' + (good ? 1 : 0) + ' fps=' + Math.round(fps || 0)
      + ' drop=' + Math.round(drop || 0) + ' ms=' + Math.round(ms || 0));
    if (run.cb) run.cb({ ok: good, fps: fps, drop: drop, ms: ms });
  }
  function probeBeginSample(run) {
    if (run.measureStarted || probeRun !== run) return;
    run.measureStarted = true;
    run.skipTimer = setTimeout(function () {
      if (probeRun !== run) return;
      var q0 = probeQuality(run.video);
      if (!q0) { probeDone(run, false, 0, 100, now() - run.startAt); return; }
      run.q0 = q0;
      run.sampleAt = now();
      run.sampleTimer = setTimeout(function () {
        if (probeRun !== run) return;
        var q1 = probeQuality(run.video);
        if (!q1) { probeDone(run, false, 0, 100, now() - run.startAt); return; }
        var frames = q1.total - run.q0.total;
        var dropped = q1.drop - run.q0.drop;
        var sampleMs = now() - run.sampleAt;
        if (!(sampleMs > 0) || !(frames > 0) || dropped < 0) {
          probeDone(run, false, 0, 100, now() - run.startAt);
          return;
        }
        var fps = frames * 1000 / sampleMs;
        var dropPct = Math.min(100, dropped * 100 / frames);
        probeDone(run, probe4kVerdict(fps, dropPct), fps, dropPct, now() - run.startAt);
      }, PROBE_MEASURE_MS);
    }, PROBE_SKIP_MS);
  }
  function probeStartVideo(run, blob) {
    try {
      probe4kSaveRaw(JSON.stringify({ state: 'measuring', at: Date.now() }));
      var v = document.createElement('video');
      run.video = v;
      v.muted = true;
      v.defaultMuted = true;
      try {
        v.setAttribute('muted', '');
        v.setAttribute('playsinline', '');
        v.setAttribute('webkit-playsinline', '');
      } catch (e0) {}
      try {
        v.style.width = '2px';
        v.style.height = '2px';
        v.style.opacity = '0.01';
        v.style.position = 'fixed';
        v.style.left = '0';
        v.style.top = '0';
        v.style.pointerEvents = 'none';
      } catch (e1) {}
      v.disableRemotePlayback = true;
      var onPlaying = function () { if (probeRun === run) probeBeginSample(run); };
      var onError = function () { if (probeRun === run) probeDone(run, false, 0, 100, now() - run.startAt); };
      run.onPlaying = onPlaying;
      run.onVideoError = onError;
      if (v.addEventListener) {
        v.addEventListener('playing', onPlaying);
        v.addEventListener('error', onError);
      }
      v.onplaying = onPlaying;
      v.onerror = onError;
      run.url = URL.createObjectURL(blob);
      var parent = document.body || document.documentElement;
      if (parent && parent.appendChild) parent.appendChild(v);
      v.src = run.url;
      var p;
      try { p = v.play(); } catch (e2) { probeDone(run, false, 0, 100, now() - run.startAt); return; }
      if (p && typeof p.then === 'function') {
        p.then(onPlaying, function () { if (probeRun === run) probeDone(run, false, 0, 100, now() - run.startAt); });
      }
    } catch (e3) {
      probeDone(run, false, 0, 100, now() - run.startAt);
    }
  }
  /**
   * 4K60 解碼量測：只在選了 2160p60、MSE 收 avc1.640034、頁面看得見、沒在串流、30 天內沒有結果時做一次。
   * 先寫「正在量」記號；量完換成結果，逾時／錯誤／localStorage 不能用都當作不可以。
   */
  function probe4k(cb) {
    if (probeRun) { probe4kSkip('busy', cb); return false; }
    if (stream) { probe4kSkip('stream', cb); return false; }
    if (document.hidden) { probe4kSkip('hidden', cb); return false; }
    if (!settings || settings.h !== 2160) { probe4kSkip('not4k', cb); return false; }
    if (settings.fps !== 60) { probe4kSkip('not60', cb); return false; }
    if (!mseAccepts4k60()) { probe4kSkip('codec', cb); return false; }
    var stored = probe4kLoadRaw();
    if (!stored.ok) { setProbe4kAllowed(false); probe4kSkip('storage', cb); return false; }
    var st = probe4kStatus(stored.raw, Date.now());
    if (st.state === 'residual') {
      probe4kMarkFailed();
      probe4kSkip('residual', cb);
      return false;
    }
    if (st.state === 'valid') {
      setProbe4kAllowed(st.ok);
      probe4kSkip('recent', cb);
      return false;
    }
    // 下載中關掉頁面不算當機：真的開始解碼才寫「正在量」
    if (!probe4kSaveRaw(JSON.stringify({ state: 'loading', at: Date.now() }))) {
      setProbe4kAllowed(false);
      probe4kSkip('storage', cb);
      return false;
    }
    setProbe4kAllowed(false);
    var run = {
      cb: typeof cb === 'function' ? cb : null, startAt: now(), deadline: 0, skipTimer: 0, sampleTimer: 0,
      xhr: null, video: null, url: null, q0: null, sampleAt: 0, done: false, measureStarted: false,
      onPlaying: null, onVideoError: null
    };
    probeRun = run;
    run.deadline = setTimeout(function () {
      if (probeRun !== run) return;
      probeDone(run, false, 0, 100, now() - run.startAt);
    }, PROBE_LIMIT_MS);
    var xhr = new XMLHttpRequest();
    run.xhr = xhr;
    try {
      xhr.open('GET', 'probe4k.mp4', true);
      xhr.responseType = 'blob';
    } catch (e4) {
      probeDone(run, false, 0, 100, now() - run.startAt);
      return false;
    }
    xhr.onload = function () {
      if (probeRun !== run) return;
      run.xhr = null;
      if (!(xhr.status >= 200 && xhr.status < 300) || !xhr.response) {
        probeDone(run, false, 0, 100, now() - run.startAt);
        return;
      }
      probeStartVideo(run, xhr.response);
    };
    xhr.onerror = xhr.ontimeout = xhr.onabort = function () {
      if (probeRun !== run) return;
      run.xhr = null;
      probeDone(run, false, 0, 100, now() - run.startAt);
    };
    try { xhr.send(); } catch (e5) {
      run.xhr = null;
      probeDone(run, false, 0, 100, now() - run.startAt);
      return false;
    }
    return true;
  }
  /** 按下程式或改掉設定：取消量測，清掉記號，讓下次清單頁可以重新量 */
  function cancelProbe4k() {
    var run = probeRun;
    if (!run) return false;
    run.done = true;
    probeRun = null;
    probeCleanup(run);
    probe4kClearRaw();
    setProbe4kAllowed(false);
    probe4kSkip('cancel', run.cb);
    return true;
  }

  function guessName() {
    var ua = navigator.userAgent;
    var os = /android/i.test(ua) ? 'Android' : /iphone|ipad/i.test(ua) ? 'iPhone' : /windows/i.test(ua) ? 'Windows'
      : /mac os/i.test(ua) ? 'Mac' : /linux|x11/i.test(ua) ? 'Linux' : 'TV';
    var br = /edge?\//i.test(ua) ? 'Edge' : /chrome\//i.test(ua) ? 'Chrome' : /firefox\//i.test(ua) ? 'Firefox' : /safari\//i.test(ua) ? 'Safari' : 'Browser';
    return br + ' · ' + os;
  }

  // 新開的分頁也要輸入一次驗證碼：跟 api.js 同一個標記，兩種頁面切來切去不用重打
  var TAB_LOGIN = 'viple.login';
  function freshTab() {
    try {
      sessionStorage.setItem(TAB_LOGIN + '.t', '1');
      return sessionStorage.getItem(TAB_LOGIN) !== '1';
    } catch (e) {
      return false;
    }
  }

  function pairView(message) { codeView(false, message); }

  // login＝驗證器的 6 位數（每次使用）；否則是主機產生的 8 位配對碼（只有第一次）
  function codeView(login, message) {
    appPage = null;
    var size = login ? 6 : 8;
    var err = h('p.error', { role: 'alert' }, message || '');
    var code = h('input.code', { type: 'tel', maxlength: '16', autocomplete: 'off', 'aria-label': t(login ? 'loginTitle' : 'pairSlots') });
    var go = button(t(login ? 'loginGo' : 'pairGo'), 'primary', function () {
      var digits = code.value.replace(/\D/g, '');
      if (digits.length !== size || go.disabled) return;
      go.disabled = true;
      err.textContent = '';
      request('POST', login ? 'api/login' : 'api/pair', login ? { code: digits } : { code: digits, name: guessName() }, function (s) {
        if (s === 204 || s === 200) {
          if (login) { try { sessionStorage.setItem(TAB_LOGIN, '1'); } catch (e) { /* 不給存就只靠閘道 */ } }
          boot();
          return;
        }
        if (login && s === 401) { pairView(t('endRevoked')); return; }
        if (login) code.value = '';
        go.disabled = false;
        err.textContent = t(!s || s >= 500 ? 'netError' : s === 429 ? 'pairLimited' : s === 423 ? 'loginLocked' : login ? 'loginBad' : 'pairBad');
      });
    });
    code.onkeydown = function (e) { if (e.keyCode === 13) go.onclick(); };
    show(h('main.center', null, [h('h1', null, t(login ? 'loginTitle' : 'pairTitle')), h('p', null, t(login ? 'loginLead' : 'pairLead')), code, go, err]));
    code.focus();
  }

  var screenDefault = (function () {
    var w = window.innerWidth || 0;
    var h = window.innerHeight || 0;
    if (window.screen) { w = window.screen.width || w; h = window.screen.height || h; }
    return compatDefaultHeight(w, h, window.devicePixelRatio);
  })();
  var settings = { h: screenDefault, fps: 60, touch: 'direct', videoDc: false, desktopMode: false };
  try {
    var kept = JSON.parse(localStorage.getItem('viple.compat')) || {};
    if (kept.h === 2160 || kept.h === 1080 || kept.h === 720) settings.h = kept.h;
    if (kept.fps === 30) settings.fps = 30;
    if (kept.touch === 'pad' || kept.touch === 'direct') settings.touch = kept.touch;
    settings.videoDc = videoDcSetting(kept); // 影像走 DataChannel 的開關：預設關，沒有介面選項
    settings.desktopMode = kept.desktopMode === true;
    // 同一個設定鍵：現代頁的 viple.settings 有這個值時以那邊為準，兩頁切來切去不用各開一次
    var modernKept = JSON.parse(localStorage.getItem('viple.settings')) || {};
    if (typeof modernKept.desktopMode === 'boolean') settings.desktopMode = modernKept.desktopMode;
  } catch (e) { /* 用預設值 */ }

  /** 相容頁的設定存兩處：自己的 viple.compat，另外把同一個 desktopMode 鍵寫回現代頁的 viple.settings */
  function saveCompatSettings() {
    try { localStorage.setItem('viple.compat', JSON.stringify(settings)); } catch (e) { /* 只在這次有效 */ }
    try {
      var modern = {};
      try { modern = JSON.parse(localStorage.getItem('viple.settings')) || {}; } catch (e2) { modern = {}; }
      modern.desktopMode = settings.desktopMode === true;
      localStorage.setItem('viple.settings', JSON.stringify(modern));
    } catch (e) { /* 現代頁那份寫不了就只留在這頁 */ }
  }

  function choice(label, key, options) {
    var box = h('div.seg', { role: 'radiogroup', 'aria-label': label });
    options.forEach(function (o) {
      var b = h('button', { type: 'button', role: 'radio', 'aria-checked': String(settings[key] === o[0]), onclick: function () {
        var changed = settings[key] !== o[0];
        settings[key] = o[0];
        [].forEach.call(box.children, function (x) { x.setAttribute('aria-checked', String(x === b)); });
        saveCompatSettings();
        // 使用者自己改畫質或張數：之前自動記住的降階不算了，下次照新的設定重來
        if (changed && (key === 'h' || key === 'fps')) {
          try {
            localStorage.removeItem(fitKey('ws'));
            localStorage.removeItem(fitKey('rtc'));
          } catch (e2) { /* 存不了就沒有記錄 */ }
          if (probeRun && !(settings.h === 2160 && settings.fps === 60)) cancelProbe4k();
          if (appPage && !stream) probe4k(function () {});
        }
      } }, o[1]);
      box.appendChild(b);
    });
    return h('label.set', null, [h('span', null, label), box]);
  }

  /** 預設桌面模式的開關；在清單頁上直接開關，畫面立刻換，沒有對話框 */
  function desktopToggle() {
    return h('button.btn.toggle.desktop-toggle', { type: 'button', role: 'switch', 'aria-checked': String(settings.desktopMode === true), onclick: function () {
      settings.desktopMode = settings.desktopMode !== true;
      saveCompatSettings();
      appsView();
    } }, [h('span', null, [h('b', null, t('sDesktopMode')), h('small', null, t('sDesktopModeHint'))])]);
  }

  function moveHomeFocusCompat(dir) {
    var els = focusables();
    if (!els.length) return;
    var at = els.indexOf(document.activeElement);
    var next = els[(at + dir + els.length) % els.length] || els[0];
    if (next && next.focus) next.focus();
  }

  /** 桌面模式畫面上的手把：A 確認、方向鍵與搖桿換焦點；按鈕離開畫面就停 */
  function watchDesktopPad(btn) {
    if (typeof navigator === 'undefined' || !navigator.getGamepads) return;
    var prev = null;
    var timer = setInterval(function () {
      if (!insideNode(btn, root) || stream) { clearInterval(timer); return; }
      var pad = null;
      try {
        var pads = navigator.getGamepads() || [];
        for (var i = 0; i < pads.length; i++) if (pads[i] && pads[i].connected) { pad = pads[i]; break; }
      } catch (e) { pad = null; }
      var r = padUiAction(prev, pad);
      prev = r.state;
      if (!r.action) return;
      if (r.action === 'activate') {
        var a = document.activeElement;
        if (a && a !== document.body && a.click) a.click();
        else btn.click();
      } else moveHomeFocusCompat(r.action === 'next' ? 1 : -1);
    }, 120);
  }

  function hasClass(el, name) {
    return !!(el && el.className && (' ' + el.className + ' ').indexOf(' ' + name + ' ') !== -1);
  }
  function insideNode(el, box) {
    while (el) {
      if (el === box) return true;
      el = el.parentNode;
    }
    return false;
  }
  function setShown(el, shown) {
    if (!el) return;
    if (shown) {
      el.hidden = false;
      if (el.removeAttribute) el.removeAttribute('hidden');
    } else {
      el.hidden = true;
      if (el.setAttribute) el.setAttribute('hidden', '');
    }
  }
  function scrollToTop() {
    if (typeof window.scrollTo === 'function') window.scrollTo(0, 0);
    else {
      if (document.documentElement) document.documentElement.scrollTop = 0;
      if (document.body) document.body.scrollTop = 0;
    }
  }
  function isHiddenEl(el) {
    while (el && el.tagName) {
      if (el.hidden === true || (el.getAttribute && el.getAttribute('hidden') !== null)) return true;
      el = el.parentNode;
    }
    return false;
  }
  function focusables() {
    var all = [].slice.call(root.querySelectorAll('button, a'));
    var out = [];
    for (var i = 0; i < all.length; i++) if (!isHiddenEl(all[i])) out.push(all[i]);
    return out;
  }

  function focusPosterNode(page, node) {
    if (!node) return;
    var key = node.getAttribute ? node.getAttribute('data-app-id') : null;
    if (key !== null && key !== undefined) page.state.selectedKey = key;
    if (node.focus) node.focus();
  }
  function focusSelectedOrFirst(page) {
    var key = page.state.selectedKey;
    var node = key !== null && key !== undefined ? page.nodes[key] : null;
    if (!node || !page.shownKeys || !page.shownKeys[key]) {
      node = page.shownNodes && page.shownNodes.length ? page.shownNodes[0] : null;
    }
    if (node) focusPosterNode(page, node);
    else if (page.emptyBtn && page.emptyBtn.focus) page.emptyBtn.focus();
  }
  function focusFilterControl(page) {
    var target = null;
    var i;
    if (page.tabButtons) {
      for (i = 0; i < page.tabButtons.length; i++) {
        if (page.tabButtons[i].key === page.state.tab) { target = page.tabButtons[i].el; break; }
      }
      if (!target && page.tabButtons.length) target = page.tabButtons[0].el;
    }
    if (!target) target = page.searchBtn;
    if (target && target.focus) target.focus();
  }
  function updatePageClear(page) {
    if (!page || !page.clearBtn) return;
    var text = page.state.raw.length > 0 || (page.input && page.input.value.length > 0);
    setShown(page.clearBtn, !!text);
  }
  function applyFilterPage(page, reason) {
    if (appPage !== page) return;
    var state = page.state;
    var shown = filterApps(page.apps, { tab: state.tab, query: state.query, now: page.now, canVr: false });
    var shownKeys = {};
    var shownNodes = [];
    var i;
    for (i = 0; i < shown.length; i++) {
      var key = String(shown[i].id);
      shownKeys[key] = true;
      if (page.nodes[key]) shownNodes.push(page.nodes[key]);
    }
    var focused = document.activeElement;
    var wasInput = focused === page.input;
    var targetKey = null;
    if (state.selectedKey !== null && state.selectedKey !== undefined && shownKeys[state.selectedKey]) targetKey = state.selectedKey;
    else if (shown.length) targetKey = String(shown[0].id);
    // 自動停在第一款不算選過（selectedKey 不動）：切回來才會回到原本那一款
    page.shownKeys = shownKeys;
    page.shownNodes = shownNodes;
    // 只搬同一批海報節點，不重抓封面
    while (page.grid.firstChild) page.grid.removeChild(page.grid.firstChild);
    for (var nk in page.nodes) {
      if (Object.prototype.hasOwnProperty.call(page.nodes, nk)) setShown(page.nodes[nk], !!shownKeys[nk]);
    }
    for (i = 0; i < shownNodes.length; i++) page.grid.appendChild(shownNodes[i]);
    setShown(page.grid, shown.length > 0);
    if (page.empty) setShown(page.empty, shown.length === 0);
    if (page.countEl) page.countEl.textContent = t('filterCount', [shown.length, page.visibleTotal]);
    if (page.tabButtons) {
      for (i = 0; i < page.tabButtons.length; i++) {
        page.tabButtons[i].el.setAttribute('aria-checked', String(page.tabButtons[i].key === state.tab));
      }
    }
    updatePageClear(page);
    if (reason !== 'initial') scrollToTop();
    if (reason === 'initial') return;
    var targetNode = targetKey !== null && targetKey !== undefined ? page.nodes[targetKey] : null;
    if (reason === 'search' || reason === 'compose') {
      if (wasInput && page.input) page.input.focus();
      else if (focused && focused.getAttribute) {
        var fk = focused.getAttribute('data-app-id');
        if (fk && shownKeys[fk] && page.nodes[fk] && focused !== document.body) page.nodes[fk].focus();
      }
    } else if (reason === 'tab') {
      return; // 焦點留在分頁上，遙控器才能接著換下一個；按下就到海報
    } else if (reason === 'clear') {
      if (page.input) page.input.focus();
    } else if (reason === 'esc' && wasInput && page.input) {
      page.input.focus();
    } else if (targetNode) {
      focusPosterNode(page, targetNode);
    } else if (shown.length === 0 && page.emptyBtn && page.emptyBtn.focus) {
      page.emptyBtn.focus();
    }
  }
  function clearFilterSearch(page, reason) {
    if (!page) return;
    if (page.queryTimer) { clearTimeout(page.queryTimer); page.queryTimer = 0; }
    page.state.raw = '';
    page.state.query = '';
    if (page.input) page.input.value = '';
    updatePageClear(page);
    applyFilterPage(page, reason || 'esc');
  }
  function resetFilterPage(page) {
    if (page.queryTimer) { clearTimeout(page.queryTimer); page.queryTimer = 0; }
    page.state.tab = 'all';
    page.state.raw = '';
    page.state.query = '';
    page.state.searchOpen = false;
    if (page.input) {
      page.input.value = '';
      setShown(page.input, false);
    }
    if (page.searchBox) setShown(page.searchBox, false);
    updatePageClear(page);
    applyFilterPage(page, 'showall');
  }
  function openFilterSearch(page) {
    page.state.searchOpen = true;
    if (page.searchBox) setShown(page.searchBox, true);
    if (page.input) {
      setShown(page.input, true);
      page.input.value = page.state.raw;
      if (page.input.focus) page.input.focus();
    }
  }
  function selectFilterTab(page, key) {
    if (page.state.tab === key) return;
    page.state.tab = key;
    applyFilterPage(page, 'tab');
  }
  function focusableBeforeFilter(page) {
    if (!page || !page.filterBar) return null;
    var all = focusables();
    var firstInside = -1;
    var i;
    for (i = 0; i < all.length; i++) {
      if (insideNode(all[i], page.filterBar)) { firstInside = i; break; }
    }
    if (firstInside <= 0) return null;
    for (i = firstInside - 1; i >= 0; i--) {
      if (!all[i].disabled) return all[i];
    }
    return null;
  }
  function isBeforeFilter(page, node) {
    if (!page || !page.filterBar || !node) return false;
    var all = focusables();
    var ia = all.indexOf(node);
    var ib = -1;
    for (var i = 0; i < all.length; i++) {
      if (insideNode(all[i], page.filterBar)) { ib = i; break; }
    }
    return ia >= 0 && ib >= 0 && ia < ib;
  }
  function isTopRowPoster(node, page) {
    if (!node || !node.getBoundingClientRect) return true;
    var r = node.getBoundingClientRect();
    var list = page.shownNodes || [];
    for (var i = 0; i < list.length; i++) {
      if (list[i] === node) continue;
      var o = list[i].getBoundingClientRect();
      if (o.top < r.top - 2) return false;
    }
    return true;
  }

  function appsView(message) {
    appPage = null;
    loading();
    request('GET', 'api/me', null, function (s, body) {
      if (s === 401) { pairView(); return; }
      if (s === 403) { codeView(true); return; }
      if (s !== 200) { errorView(t('netError')); return; }
      var me = JSON.parse(body);
      if (me.login && freshTab()) { codeView(true); return; }
      request('GET', 'api/apps', null, function (st, list) {
        if (st !== 200) { errorView(t('netError')); return; }
        // 沒有 MediaSource 但有可用的 WebRTC 也能播；兩者都沒有才顯示不支援
        var playable = playbackMode(mseType(), rtcVideoCanUse(window, document)) !== '';
        var name = (me.host && me.host.name) || t('appTitle');
        var version = (me.host && me.host.version) || '';
        document.title = name + ' · ' + t('appTitle');
        var apps = JSON.parse(list);
        // 先把每款名稱與別名的正規化結果快取起來，打字時不對每款重做正規化（別名只供搜尋，顯示名不變）
        filterPrepareApps(apps);
        var desktopApp = desktopHomeChoice(settings.desktopMode, apps).app;
        // 遙控器那一頁要 2021 年以後的瀏覽器，更舊的不列
        var modern = !!Array.prototype.at;
        var page = {
          apps: apps, nodes: {}, shownNodes: [], shownKeys: {}, tabButtons: [],
          now: Math.floor((new Date()).getTime() / 1000),
          state: { tab: 'all', query: '', raw: '', searchOpen: false, selectedKey: null, tabs: ['all'] },
          composing: false, queryTimer: 0, visibleTotal: 0, filterShown: false,
        };
        var i;
        for (i = 0; i < apps.length; i++) if (!filterHidden(apps[i])) page.visibleTotal++;
        page.filterShown = filterBarVisible(page.visibleTotal, false);
        // 瀏覽器不列純 VR 遊戲，所以只有全部、最近玩過、沒玩過
        page.state.tabs = page.filterShown ? filterVisibleTabs(apps, { canVr: false, now: page.now }) : ['all'];
        for (i = 0; !desktopApp && i < apps.length; i++) {
          (function (a) {
            var key = String(a.id);
            var img = h('img', { alt: '', src: 'api/apps/' + encodeURIComponent(a.id) + '/art' });
            img.onerror = function () { img.style.visibility = 'hidden'; };
            var node = h('button.poster', { type: 'button', onclick: function () { play(a, false); } }, [h('span.art', null, img), h('span.name', null, a.title)]);
            node.setAttribute('data-app-id', key);
            node.onfocus = function () { if (appPage === page) page.state.selectedKey = key; };
            page.nodes[key] = node;
          })(apps[i]);
        }
        var filterBar = null, tabsBox = null, searchBtn = null, searchBox = null, input = null, clearBtn = null, countEl = null;
        var emptyBox = null, emptyBtn = null;
        var tabLabelKeys = { all: 'filterAll', vr: 'filterVr', flat: 'filterFlat', recent: 'filterRecent', new: 'filterNew' };
        if (!desktopApp && apps.length > 0 && page.filterShown) {
          tabsBox = h('div.filter-tabs', { role: 'radiogroup' });
          for (i = 0; i < page.state.tabs.length; i++) {
            (function (tab) {
              var b = h('button.filter-tab', { type: 'button', role: 'radio', 'aria-checked': String(page.state.tab === tab), onclick: function () { selectFilterTab(page, tab); } }, t(tabLabelKeys[tab] || 'filterAll'));
              page.tabButtons.push({ key: tab, el: b });
              tabsBox.appendChild(b);
            })(page.state.tabs[i]);
          }
          searchBtn = h('button.btn.filter-search-open', { type: 'button', onclick: function () { openFilterSearch(page); } }, t('filterSearch'));
          input = h('input.filter-input', { type: 'text', 'data-filter': 'search', autocomplete: 'off', placeholder: t('filterSearch'), 'aria-label': t('filterSearch') });
          input.value = '';
          input.oninput = function (e) {
            page.state.raw = input.value;
            updatePageClear(page);
            if (page.composing || (e && e.isComposing)) return;
            if (page.queryTimer) clearTimeout(page.queryTimer);
            page.queryTimer = setTimeout(function () {
              page.queryTimer = 0;
              if (appPage !== page) return;
              if (page.state.query === page.state.raw) return;
              page.state.query = page.state.raw;
              applyFilterPage(page, 'search');
            }, FILTER_DEBOUNCE_MS);
          };
          input.oncompositionstart = function () {
            page.composing = true;
            if (page.queryTimer) { clearTimeout(page.queryTimer); page.queryTimer = 0; }
          };
          input.oncompositionend = function () {
            page.composing = false;
            page.state.raw = input.value;
            updatePageClear(page);
            if (page.queryTimer) { clearTimeout(page.queryTimer); page.queryTimer = 0; }
            if (appPage !== page) return;
            if (page.state.query === page.state.raw) return;
            page.state.query = page.state.raw;
            applyFilterPage(page, 'search');
          };
          clearBtn = h('button.btn.filter-clear', { type: 'button', onclick: function () { clearFilterSearch(page, 'clear'); } }, t('filterClear'));
          searchBox = h('div.filter-search', null, [input, clearBtn]);
          countEl = h('span.filter-count', null, '');
          filterBar = h('div.filters', null, [tabsBox, searchBtn, searchBox, countEl]);
          setShown(searchBox, false);
          setShown(input, false);
          setShown(clearBtn, false);
        }
        var grid = h('div.grid');
        if (!desktopApp && apps.length > 0) {
          emptyBtn = button(t('filterShowAll'), 'primary', function () { resetFilterPage(page); });
          emptyBox = h('div.filter-empty', null, [h('p', null, t('filterNoMatch')), emptyBtn]);
          setShown(emptyBox, false);
        }
        page.grid = grid;
        page.empty = emptyBox;
        page.emptyBtn = emptyBtn;
        page.countEl = countEl;
        page.input = input;
        page.clearBtn = clearBtn;
        page.searchBox = searchBox;
        page.searchBtn = searchBtn;
        page.filterBar = filterBar;
        var mainKids = [
          h('header', null, [h('div', null, [h('h1', null, name), version ? h('small', null, 'v' + version) : null]), h('nav', null, [
            modern ? h('a.btn', { href: 'remote.html' }, t('remote')) : null,
            button(t('logout'), '', function () {
              if (!window.confirm(t('logoutAsk'))) return;
              request('POST', 'api/logout', null, function (r) {
                if (r === 204 || r === 401) pairView();
                else window.alert(t('netError'));
              });
            }),
          ])]),
          message ? h('p.banner.bad', { role: 'alert' }, message) : null,
          me.busy ? h('p.banner', null, me.busy.owner ? t('busyBanner', { owner: me.busy.owner }) : t('busyBannerAnon')) : null,
          playable ? h('p.banner', null, t('compatNote')) : h('p.banner.bad', { role: 'alert' }, t('compatNoDecoder')),
          h('div.sets', null, [
            choice(t('sRes'), 'h', [[720, '720p'], [1080, '1080p'], [2160, '4K']]),
            choice(t('sFps'), 'fps', [[30, '30'], [60, '60']]),
            choice(t('sTouch'), 'touch', [['direct', t('sTouchDirect')], ['pad', t('sTouchPad')]]),
            desktopToggle(),
          ]),
        ];
        if (apps.length === 0) mainKids.push(h('p', null, t('noApps')));
        else if (desktopApp) {
          // 跟點清單裡的 Desktop 走同一個 play()；要使用者按那一下，不自動開始（全螢幕與聲音要手勢）
          mainKids.push(h('div.desktop-home', null, h('button.btn.primary.desktop-stream', { type: 'button', onclick: function () { play(desktopApp, false); } }, t('streamDesktop'))));
        }
        else {
          if (filterBar) mainKids.push(filterBar);
          mainKids.push(grid);
          if (emptyBox) mainKids.push(emptyBox);
        }
        show(h('main.apps', null, mainKids));
        if (desktopApp) {
          var deskBtn = root.querySelector('.desktop-stream');
          if (deskBtn) {
            if (deskBtn.focus) deskBtn.focus(); // 電視遙控器一開頁就在按鈕上
            watchDesktopPad(deskBtn);
          }
        } else if (apps.length > 0) {
          appPage = page;
          applyFilterPage(page, 'initial');
          var first = root.querySelector('.poster');
          if (first) focusPosterNode(page, first); // 電視只有遙控器：方向鍵與確認就能用
          probe4k(function () {});
        }
      });
    });
  }

  function boot() {
    appsView();
  }

  // 選單與串流工具列上用方向鍵、Enter、返回鍵切換焦點（電視遙控器）
  function insideTools(el, box) {
    while (el) {
      if (el === box) return true;
      el = el.parentNode;
    }
    return false;
  }
  document.addEventListener('keydown', function (e) {
    var code = e.keyCode;
    var active = document.activeElement;
    var page = !stream && appPage ? appPage : null;
    if (page) {
      var isSearchInput = !!(active && active.tagName === 'INPUT' && active.getAttribute && active.getAttribute('data-filter') === 'search');
      var hasQuery = page.state.raw.length > 0 || page.state.query.length > 0 || !!(page.input && page.input.value.length > 0);
      if ((isBackKey(code, e.key) || code === 27 || e.key === 'Escape') && hasQuery) {
        clearFilterSearch(page, 'esc');
        e.preventDefault();
        if (e.stopImmediatePropagation) e.stopImmediatePropagation();
        return;
      }
      if (isSearchInput) {
        if (code === 38) { // 上：離開輸入框到過濾列
          focusFilterControl(page);
          e.preventDefault();
          if (e.stopImmediatePropagation) e.stopImmediatePropagation();
          return;
        }
        if (code === 40) { // 下：離開輸入框回海報
          focusSelectedOrFirst(page);
          e.preventDefault();
          if (e.stopImmediatePropagation) e.stopImmediatePropagation();
          return;
        }
        return; // 左右鍵留給游標
      }
      if (page.filterBar && insideNode(active, page.filterBar) && code === 40) {
        focusSelectedOrFirst(page);
        e.preventDefault();
        if (e.stopImmediatePropagation) e.stopImmediatePropagation();
        return;
      }
      if (page.filterBar && active && hasClass(active, 'poster') && code === 38 && isTopRowPoster(active, page)) {
        focusFilterControl(page);
        e.preventDefault();
        if (e.stopImmediatePropagation) e.stopImmediatePropagation();
        return;
      }
      if (page.filterBar && code === 40 && active && active !== document.body && !hasClass(active, 'poster') && !insideNode(active, page.filterBar) && isBeforeFilter(page, active)) {
        focusFilterControl(page);
        e.preventDefault();
        if (e.stopImmediatePropagation) e.stopImmediatePropagation();
        return;
      }
    }
    if (active && active.tagName === 'INPUT') return;
    if (stream && stream.tools && insideTools(active, stream.tools)) {
      var buttons = [].slice.call(stream.tools.querySelectorAll('button'));
      var at = buttons.indexOf(active);
      if (isBackKey(code, e.key)) {
        if (stream.finish) stream.finish();
        e.preventDefault();
        if (e.stopImmediatePropagation) e.stopImmediatePropagation();
        return;
      }
      if (code === 27) {
        if (stream.leaveTools) stream.leaveTools();
        e.preventDefault();
        if (e.stopImmediatePropagation) e.stopImmediatePropagation();
        return;
      }
      if (code === 13 && active.click) {
        e.preventDefault();
        if (e.stopImmediatePropagation) e.stopImmediatePropagation();
        active.click();
        return;
      }
      if (!/^(37|38|39|40)$/.test(String(code)) || at < 0) return;
      if (code === 40) {
        if (stream.leaveTools) stream.leaveTools();
      } else if (code === 37 || code === 38) {
        buttons[(at + buttons.length - 1) % buttons.length].focus();
      } else {
        buttons[(at + 1) % buttons.length].focus();
      }
      e.preventDefault();
      if (e.stopImmediatePropagation) e.stopImmediatePropagation();
      return;
    }
    if (stream) return;
    if (code === 13 && active && (active.tagName === 'BUTTON' || active.tagName === 'A')) {
      e.preventDefault();
      if (active.click) active.click();
      return;
    }
    if (!/^(37|38|39|40)$/.test(String(code))) return;
    var list = focusables();
    var from = active && active !== document.body ? active.getBoundingClientRect() : null;
    if (!from) { if (list[0]) list[0].focus(); return; }
    var best = null;
    var score = Infinity;
    var horizontal = code === 37 || code === 39;
    var sign = code === 37 || code === 38 ? -1 : 1;
    list.forEach(function (el) {
      if (el === active) return;
      var r = el.getBoundingClientRect();
      var dx = (r.left + r.right - from.left - from.right) / 2;
      var dy = (r.top + r.bottom - from.top - from.bottom) / 2;
      var along = (horizontal ? dx : dy) * sign;
      var across = Math.abs(horizontal ? dy : dx);
      if (along < 4 || (horizontal && across > from.height / 2)) return;
      if (along + across * 2 < score) { score = along + across * 2; best = el; }
    });
    if (best) { best.focus(); e.preventDefault(); return; }
    if (page && page.filterBar && code === 38 && insideNode(active, page.filterBar)) {
      var prev = focusableBeforeFilter(page);
      if (prev) { prev.focus(); e.preventDefault(); }
    }
  });

  // ---- H.264 → MP4 片段 ----

  function concat(list) {
    var n = 0;
    var i;
    for (i = 0; i < list.length; i++) n += list[i].length;
    var out = new Uint8Array(n);
    var at = 0;
    for (i = 0; i < list.length; i++) { out.set(list[i], at); at += list[i].length; }
    return out;
  }
  function u32(v) { return [(v >>> 24) & 255, (v >>> 16) & 255, (v >>> 8) & 255, v & 255]; }
  function u16(v) { return [(v >> 8) & 255, v & 255]; }
  function zeros(n) { var a = []; while (n--) a.push(0); return a; }
  /** 內容可以是一串陣列（數字或 Uint8Array） */
  function box(type) {
    var parts = [].slice.call(arguments, 1);
    var n = 8;
    parts.forEach(function (p) { n += p.length; });
    return concat([u32(n), [type.charCodeAt(0), type.charCodeAt(1), type.charCodeAt(2), type.charCodeAt(3)]].concat(parts));
  }
  var MATRIX = u32(0x10000).concat(zeros(12), u32(0x10000), zeros(12), u32(0x40000000));
  var TIMESCALE = 1000000;

  function initSegment(sps, pps, w, height) {
    var avcC = box('avcC', [1, sps[1], sps[2], sps[3], 0xff, 0xe1], u16(sps.length), sps, [1], u16(pps.length), pps);
    var avc1 = box('avc1', zeros(6), u16(1), zeros(16), u16(w), u16(height), u32(0x480000), u32(0x480000), zeros(4), u16(1), zeros(32), u16(24), u16(0xffff), avcC);
    var stbl = box('stbl', box('stsd', zeros(4), u32(1), avc1), box('stts', zeros(8)), box('stsc', zeros(8)), box('stsz', zeros(12)), box('stco', zeros(8)));
    var minf = box('minf', box('vmhd', [0, 0, 0, 1], zeros(8)), box('dinf', box('dref', zeros(4), u32(1), box('url ', [0, 0, 0, 1]))), stbl);
    var mdia = box('mdia', box('mdhd', zeros(12), u32(TIMESCALE), zeros(4), u16(0x55c4), zeros(2)),
      box('hdlr', zeros(8), [0x76, 0x69, 0x64, 0x65], zeros(12), [0x76, 0]), minf);
    var trak = box('trak', box('tkhd', [0, 0, 0, 3], zeros(8), u32(1), zeros(4), zeros(4), zeros(8), zeros(8), MATRIX, u32(w * 65536), u32(height * 65536)), mdia);
    var moov = box('moov', box('mvhd', zeros(12), u32(TIMESCALE), zeros(4), u32(0x10000), u16(0x100), zeros(10), MATRIX, zeros(24), u32(2)), trak,
      box('mvex', box('trex', zeros(4), u32(1), u32(1), zeros(12))));
    return concat([box('ftyp', [0x69, 0x73, 0x6f, 0x35], u32(1), [0x69, 0x73, 0x6f, 0x35, 0x61, 0x76, 0x63, 0x31]), moov]);
  }

  function fragment(seq, time, dur, key, data) {
    var flags = key ? 0x02000000 : 0x01010000;
    var len = data.length;
    var out = new Uint8Array(108 + len);
    // moof（100 位元組）＋ mdat 標頭（8）＋ 資料；直接寫進最後那一個緩衝，不再經過 box／concat 的中間陣列
    put32(out, 0, 100); putTag(out, 4, 0x6d, 0x6f, 0x6f, 0x66);
    put32(out, 8, 16); putTag(out, 12, 0x6d, 0x66, 0x68, 0x64);
    put32(out, 16, 0);
    put32(out, 20, seq);
    put32(out, 24, 76); putTag(out, 28, 0x74, 0x72, 0x61, 0x66);
    put32(out, 32, 16); putTag(out, 36, 0x74, 0x66, 0x68, 0x64);
    put32(out, 40, 0x00020000);
    put32(out, 44, 1);
    put32(out, 48, 20); putTag(out, 52, 0x74, 0x66, 0x64, 0x74);
    put32(out, 56, 0x01000000);
    put32(out, 60, Math.floor(time / 4294967296));
    put32(out, 64, time >>> 0);
    put32(out, 68, 32); putTag(out, 72, 0x74, 0x72, 0x75, 0x6e);
    put32(out, 76, 0x00000701);
    put32(out, 80, 1);
    put32(out, 84, 108);
    put32(out, 88, dur);
    put32(out, 92, len);
    put32(out, 96, flags);
    put32(out, 100, len + 8); putTag(out, 104, 0x6d, 0x64, 0x61, 0x74);
    out.set(data, 108);
    return out;
  }

  /** Annex-B → {sps, pps, data}；data 是前面帶長度的 NAL，參數集與 AUD 拿掉。from＝Annex-B 從哪個位元組開始 */
  function scanNals(d, from, out, data) {
    var n = d.length;
    var start = -1;
    var i = from || 0;
    var total = 0;
    var at = 0;
    for (;;) {
      var end = -1;
      if (i + 2 < n) {
        if (d[i + 2] > 1) { i += 3; continue; }
        if (d[i] === 0 && d[i + 1] === 0 && d[i + 2] === 1) {
          if (start >= 0) end = i;
          i += 3;
          if (end < 0) { start = i; continue; }
        } else { i++; continue; }
      } else if (start >= 0) {
        end = n;
        i = n + 1;
      } else break;
      var s = start;
      var e = end;
      while (e > s && d[e - 1] === 0) e--;
      if (e > s) {
        var type = d[s] & 31;
        if (!data) {
          if (type === 7) out.sps = d.subarray(s, e);
          else if (type === 8) { if (!out.pps) out.pps = d.subarray(s, e); }
          else if (type !== 9 && type !== 12) total += 4 + e - s;
        } else if (type !== 7 && type !== 8 && type !== 9 && type !== 12) {
          var len = e - s;
          data[at++] = (len >>> 24) & 255;
          data[at++] = (len >>> 16) & 255;
          data[at++] = (len >>> 8) & 255;
          data[at++] = len & 255;
          data.set(d.subarray(s, e), at);
          at += len;
        }
      }
      if (end === n) break;
      start = i;
    }
    return total;
  }
  function split(d, from) {
    var out = { sps: null, pps: null, data: null };
    var total = scanNals(d, from, out, null);
    out.data = new Uint8Array(total);
    scanNals(d, from, out, out.data);
    return out;
  }

  function put32(out, at, v) {
    out[at] = (v >>> 24) & 255;
    out[at + 1] = (v >>> 16) & 255;
    out[at + 2] = (v >>> 8) & 255;
    out[at + 3] = v & 255;
  }
  function putTag(out, at, a, b, c, d) {
    out[at] = a;
    out[at + 1] = b;
    out[at + 2] = c;
    out[at + 3] = d;
  }

  function Player(video, cb) {
    this.video = video;
    this.cb = cb;
    this.config = null;
    this.failures = 0;
    this.fps = 60;
    this.keepFloor = keepMin(this.fps);
    this.keep = this.keepFloor;
    this.keepAt = now();
    this.floorAt = now();
    this.floorWait = LAG_FLOOR_MS;
    this.wide = false;
    this.dryAt = 0;
    this.dry = false;
    this.recv = 0; // 累計收到的影像包數，給 30 秒紀錄用
    this.stallBottom = false;
    this.lastDisp = null;
    this.dispAt = 0;
    this.recvAtDisp = 0;
    this.stallKeys = 0;
    this.lastStallAt = -1e9;
    this.lastStallKeyAt = -1e9;
    this.keyAskAt = -1e9;
    this.reset();
    var self = this;
    this.timer = 0;
    this.setChase(true);
    video.onerror = function () { self.fail('video ' + (video.error ? video.error.code : 0)); };
    // 第一張畫面就緒或開始播放時馬上檢查，不必等下一次 100 ms 的 chase；否則封面與輸入會多停最多 100 ms
    this.wake = function () { self.chase(); };
    if (video.addEventListener) {
      video.addEventListener('loadeddata', this.wake);
      video.addEventListener('playing', this.wake);
    }
  }
  /** 只有走 MSE 才需要追趕；切到 WebRTC 或關掉時不排計時器，退回 WebSocket 再恢復 */
  Player.prototype.setChase = function (on) {
    var delay = chaseDelay(on);
    if (delay) {
      if (this.timer) return;
      var self = this;
      this.timer = setInterval(function () { self.chase(); }, delay);
    } else if (this.timer) {
      clearInterval(this.timer);
      this.timer = 0;
    }
  };
  Player.prototype.reset = function () {
    this.ms = null;
    this.sb = null;
    this.queue = [];
    this.queue2 = null;
    this.mseAt = 0; // sourceopen 的時間（給開場時間線的 log）
    this.appendAt = 0; // 第一次 appendBuffer 的時間
    this.waitKey = true;
    this.started = false;
    this.time = 0;
    this.lastPts = null;
    this.lastFrameAt = 0; // 上一張實際放進時間軸的到達時刻（稀疏時算每張要撐多久）
    this.arriveTimes = []; // 最近收到的時刻（算最近一段的收到節奏）
    this.seq = 0;
    this.keys = []; // 關鍵幀在時間軸上的位置（秒）
    this.jumps = []; // 最近跳過的時間
    this.firstPacketAt = 0; // 第一張影像封包到達的時間（第一張畫面救援的起點）
    this.seekAt = 0; // 跳過去的時間；0＝沒有在等
    this.movedAt = now(); // 播放位置上次有動的時間
    this.holdAt = -1e9; // 上次為了讓解碼器超前而停下來的時間
    this.lateAt = 0;
    this.lateBase = null;
    this.seekDec = 0;
    this.rescued = false; // 已經為第一張要過新的關鍵幀，等著跳過去
    this.gopAt = now();
    this.gopBytes = 0;
    this.lastDisp = null;
    this.dispAt = now();
    this.recvAtDisp = this.recv;
    this.stallKeys = 0;
    this.lastStallAt = -1e9;
    this.lastStallKeyAt = -1e9;
    this.keyAskAt = -1e9;
    this.playAt = 0;
  };
  /** 停掉並清空 MSE，追趕計時器也停；退回 WebSocket 時由 toWs 再打開 */
  Player.prototype.unload = function () {
    var v = this.video;
    this.setChase(false);
    if (this.url) { URL.revokeObjectURL(this.url); this.url = null; }
    this.ack = null;
    this.reset();
    if (v) {
      try { v.pause(); } catch (e) { /* 還沒開始 */ }
      v.removeAttribute('src');
      try { v.load(); } catch (e) { /* 舊瀏覽器 */ }
    }
  };
  Player.prototype.close = function () {
    this.setChase(false);
    if (this.video.removeEventListener && this.wake) {
      this.video.removeEventListener('loadeddata', this.wake);
      this.video.removeEventListener('playing', this.wake);
    }
    this.video.onerror = null;
    this.unload();
  };
  Player.prototype.fail = function (why) {
    if (!this.ms) return;
    this.cb.note('compat ' + why);
    this.reset();
    // 連續失敗才算這個瀏覽器解不動；中間有放出畫面就重算
    // 一次暫時的錯誤不可以就放棄 MSE：直連打不通的網路（只有網頁通道）會變成整場結束
    if (++this.failures <= 3) { this.cb.key(); return; }
    if (this.cb.mseUnsupported && this.cb.mseUnsupported(why)) return;
    this.cb.broken();
  };
  Player.prototype.open = function (sps, pps) {
    var self = this;
    var type = avcCodecType(sps, false);
    var altType = avcCodecType(sps, true);
    var MS = window.MediaSource;
    if (MS && typeof MS.isTypeSupported === 'function' && !mseSpsSupported(sps, function (t) { return MS.isTypeSupported(t); })) {
      if (this.cb.mseUnsupported && this.cb.mseUnsupported('type')) return false;
    }
    var ms;
    try {
      ms = new MediaSource();
    } catch (e) {
      if (this.cb.mseUnsupported && this.cb.mseUnsupported('ms')) return false;
      this.cb.note('compat ms ' + (e && e.name || ''));
      this.cb.broken();
      return false;
    }
    this.reset();
    this.ms = ms;
    this.setChase(true);
    this.queue.push(initSegment(sps, pps, this.config.w, this.config.h));
    ms.addEventListener('sourceopen', function () {
      if (self.ms !== ms || self.sb) return;
      self.mseAt = now();
      try {
        self.sb = ms.addSourceBuffer(type);
      } catch (e) {
        // 有些瀏覽器只認大寫的 codec 字串；型別真的不支援才失敗
        try {
          self.sb = ms.addSourceBuffer(altType);
        } catch (e2) {
          if (self.cb.mseUnsupported && self.cb.mseUnsupported('type')) return;
          self.fail('type ' + (e2 && e2.name || e && e.name || ''));
          return;
        }
      }
      try { if ('mode' in self.sb && self.sb.mode !== 'segments') self.sb.mode = 'segments'; } catch (e3) { /* 只支援預設模式 */ }
      self.sb.addEventListener('updateend', function () { if (self.ms === ms) self.pump(); });
      self.pump();
    });
    if (this.ms !== ms) return false; // sourceopen 裡已經失敗、退回或收場：不要再掛上已經丟掉的 MediaSource
    if (this.url) URL.revokeObjectURL(this.url);
    this.url = URL.createObjectURL(ms);
    this.video.src = this.url;
    return true;
  };
  /** 目前串流的 fps 換了：依張數重算 keep 下限與上限，並把記住的下限夾回範圍 */
  Player.prototype.syncFps = function () {
    var f = this.config && this.config.fps;
    if (typeof f !== 'number' || !isFinite(f) || f <= 0) f = this.fps;
    if (f === this.fps) return;
    var oldMin = keepMin(this.fps);
    var oldKeep = this.keep;
    this.fps = f;
    var min = keepMin(f);
    var max = keepMax(f);
    if (this.keepFloor <= oldMin + 0.0005) {
      this.keepFloor = min;
      if (oldKeep <= oldMin + 0.0005) oldKeep = min;
    }
    if (this.keepFloor < min) this.keepFloor = min;
    if (this.keepFloor > max) this.keepFloor = max;
    var k = oldKeep;
    if (k < min) k = min;
    if (k < this.keepFloor) k = this.keepFloor;
    if (k > max) k = max;
    if (k !== this.keep) {
      this.keep = k;
      this.keepAt = now();
    }
  };
  Player.prototype.setConfig = function (m) {
    var c = this.config;
    this.config = m;
    if (m.h >= 2160 && !this.wide) {
      this.wide = true;
      this.syncFps();
      this.keepFloor = Math.min(keepMax(this.fps), roundKeep(this.keepFloor + LAG_WIDE));
      if (this.keep < this.keepFloor) this.keep = this.keepFloor;
    }
    this.syncFps();
    if (c && (c.w !== m.w || c.h !== m.h || c.codec !== m.codec)) this.waitKey = true;
    this.renew = !c || c.w !== m.w || c.h !== m.h || c.codec !== m.codec;
  };
  Player.prototype.packet = function (buf, view) {
    this.recv++;
    var arrivedAt = now();
    if (!this.firstPacketAt) this.firstPacketAt = arrivedAt;
    this.arriveTimes.push(arrivedAt);
    if (this.arriveTimes.length > 120) this.arriveTimes.shift();
    var u = view || new Uint8Array(buf);
    if (u.length <= 16 || !this.config) return;
    this.syncFps();
    var key = (u[1] & 1) !== 0;
    var frame = (u[4] | (u[5] << 8) | (u[6] << 16) | (u[7] << 24)) >>> 0;
    var pts = (u[8] | (u[9] << 8) | (u[10] << 16) | (u[11] << 24)) >>> 0;
    if (!this.ack) this.ack = { frame: 0, at: 0 };
    this.ack.frame = frame;
    this.ack.at = (u[12] | (u[13] << 8) | (u[14] << 16) | (u[15] << 24)) >>> 0;
    if (this.frame !== undefined && ((this.frame + 1) >>> 0) !== frame && !key && !this.waitKey) {
      this.waitKey = true;
      this.cb.key();
    }
    this.frame = frame;
    if (this.waitKey && !key) return;
    var p = split(u, 16);
    if (key && p.sps && p.pps && (!this.ms || this.renew)) {
      if (!this.open(p.sps, p.pps)) return;
      this.renew = false;
      if (!this.firstPacketAt) this.firstPacketAt = now();
    }
    if (!this.ms || !p.data.length) return;
    this.waitKey = false;
    if (key) {
      this.keys.push(this.time / 1e6);
      if (this.keys.length > MAX_KEYS) this.keys.shift();
      this.gopAt = now();
      this.gopBytes = 0;
    }
    this.gopBytes += p.data.length;
    if (now() - this.gopAt > GOP_MS || this.gopBytes > GOP_BYTES) {
      this.gopAt = now() - GOP_MS + 3000; // 沒來就 3 秒後再要
      this.gopBytes = 0;
      this.cb.key();
    }
    // 一張要放多久，得等下一張到了才知道。這裡用「跟上一張差多久」當這一張的長度：時間軸首尾相接，不必多等一張，
    // 也不會越差越多。稀疏時主機重複幀的時間戳不一定跟實際到達同步，改用實際到達間隔（前一次隔多久），
    // 並放寬到 MAX_SPARSE_DUR_US，讓這張涵蓋到下一張實際到達前，不會被 100 ms 截短而很快見底
    var gap = this.lastPts === null ? 1e6 / (this.config.fps || 60) : (pts - this.lastPts) >>> 0;
    this.lastPts = pts;
    var arriveMs = this.lastFrameAt ? Math.max(0, arrivedAt - this.lastFrameAt) : 0;
    this.lastFrameAt = arrivedAt;
    var sparse = arriveMs > SPARSE_ARRIVE_MS;
    // 播放停過一次：畫面本來就沒在動（主機那邊隔很久才送一張）不算，內容是連續的才是緩衝不夠，多留一點
    if (sparse || gap > MAX_DUR_US) this.dryAt = arrivedAt + 500; // 接回來的那一下也不算
    else if (this.dry) {
      this.keepFloor = raiseKeepFloor(this.keepFloor, this.keep, this.fps);
      this.floorAt = arrivedAt;
      var rk = Math.min(keepMax(this.fps), Math.max(raiseKeep(this.keep, this.fps), this.keepFloor));
      this.keep = rk;
      this.keepAt = arrivedAt;
    }
    this.dry = false;
    var dur = frameDurationUs(gap, arriveMs);
    this.queue.push(fragment(++this.seq, this.time, dur, key, p.data));
    this.time += dur;
    // 來不及吃：整批丟掉重來，不要越排越多
    if (this.queue.length > 240) { this.fail('queue'); return; }
    this.pump();
  };
  Player.prototype.pump = function () {
    var sb = this.sb;
    if (!sb || sb.updating || !this.ms || this.ms.readyState !== 'open') return;
    try {
      var b = this.video.buffered;
      // 主機平常整場只有開頭一張關鍵幀。切在別的地方，瀏覽器會把後面到下一張關鍵幀為止的全部清掉，畫面就停住了
      if (b.length && this.keys.length > 1 && this.video.currentTime > this.keys[1] + 1) {
        this.keys.shift();
        sb.remove(0, this.keys[0] - 0.001);
        return;
      }
      // 自動播放被擋、分頁在背景或播放停住時 currentTime 不會前進，上面的條件一直不成立：留太多就把舊的丟到播放位置附近
      if (b.length) {
        var end = b.end(b.length - 1);
        var from = b.start(0);
        if (end - from > MAX_BUFFER_S) {
          var cut = end - MAX_BUFFER_S;
          var to = 0; // 只切在關鍵幀上；沒有夠舊的關鍵幀就先不丟（GOP_MS 會去要新的）
          for (var i = 0; i < this.keys.length; i++) {
            if (this.keys[i] > cut) break;
            if (this.keys[i] > from + 0.001) to = this.keys[i];
          }
          // 關鍵幀表到上限後最舊的已被丟掉：用還留著的最近關鍵幀切，否則緩衝會無上限長大
          if (!to && this.keys.length >= MAX_KEYS) {
            for (var j = 0; j < this.keys.length; j++) {
              if (this.keys[j] >= cut && this.keys[j] <= end) { to = this.keys[j]; break; }
            }
          }
          while (this.keys.length && this.keys[0] < to) this.keys.shift();
          if (to > from + 0.001) {
            sb.remove(from, to - 0.001);
            return;
          }
        }
      }
      if (!this.queue.length) return;
      var list = this.queue;
      this.queue = this.queue2 || [];
      this.queue2 = null;
      if (!this.appendAt) this.appendAt = now();
      sb.appendBuffer(list.length === 1 ? list[0] : concat(list));
      list.length = 0;
      this.queue2 = list;
    } catch (e) {
      this.fail('append ' + e.name);
    }
  };
  Player.prototype.requestKey = function (at) {
    if (at - this.keyAskAt < KEY_ASK_MS) return false;
    this.keyAskAt = at;
    this.cb.key();
    return true;
  };
  /** 有包在到、畫面卻很久沒換：先要關鍵幀；連續幾次還是不行就交給外面降一階（附上收到／顯示張數） */
  Player.prototype.checkStall = function (at) {
    if (!this.started) return false;
    var gap = this.stallCheckAt ? at - this.stallCheckAt : 0;
    // 背景分頁或計時器被暫停：回來後重新開始算，那段時間不是卡住，之前累積的次數也不算
    if (document.hidden || gap > RTC_AWAY_MS) {
      this.lastDisp = null;
      this.stallKeys = 0;
      this.lastStallAt = -1e9;
      this.stallCheckAt = at;
      return false;
    }
    this.stallCheckAt = at;
    var d = displayedFrames(this.video);
    if (d === null) return false;
    if (this.lastDisp === null) {
      this.lastDisp = d;
      this.dispAt = at;
      this.recvAtDisp = this.recv;
    } else if (d !== this.lastDisp) {
      this.lastDisp = d;
      this.dispAt = at;
      this.recvAtDisp = this.recv;
    }
    var pending = this.recv - this.recvAtDisp;
    var quiet = at - this.dispAt;
    var span = Math.min(STALL_RATE_MS, quiet);
    var recent = span > 0 ? arrivalsSince(this.arriveTimes, at, span) : 0;
    var fps = this.config && this.config.fps ? this.config.fps : 60;
    var kind = stallKind(pending, quiet, fps, recent, span);
    if (this.seekAt && at - this.seekAt < SEEK_WAIT_MS) kind = ''; // 剛跳過去，還在等它恢復
    if (kind === 'stall') {
      this.lastStallAt = at;
      var act = stallAction(true, this.stallKeys, at, this.lastStallKeyAt, this.stallBottom);
      if (act === 'key') {
        if (this.requestKey(at)) {
          this.stallKeys++;
          this.lastStallKeyAt = at;
        }
      } else if (act === 'slow') {
        this.stallKeys = 0;
        this.cb.slow({ recv: pending, shown: 0, drop: pending, ms: quiet, fps: 0 });
        return true;
      }
    } else if (kind === 'sparse') {
      // 畫面靜止時張數稀疏不是卡住：最多要一張關鍵幀，不累積次數、不降級也不重開串流
      this.stallKeys = 0;
      this.requestKey(at);
    } else if (this.stallKeys && at - this.lastStallAt >= STALL_CLEAR_MS) {
      this.stallKeys = 0;
    }
    return false;
  };
  /** 直播：播放位置一直跟在最新的後面一點點 */
  Player.prototype.chase = function () {
    var self = this;
    var v = this.video;
    var b = v.buffered;
    var at = now();
    this.syncFps();
    // 第一張還沒出來之前落後不算：解碼器還在起步，每次跳都要重來（見 cb9ae8976）。
    // 滿 3 秒仍沒有畫面就要一張新的關鍵幀，到了就跳到那裡起播；跳一次之後再給它 3 秒。
    if (!this.started && firstFrameRescue(false, this.recv, this.firstPacketAt ? at - this.firstPacketAt : -1, at - this.keyAskAt)) {
      this.rescued = true;
      if (this.requestKey(at)) this.cb.note('compat first rescue key recv=' + this.recv + ' wait=' + Math.round(at - this.firstPacketAt));
    }
    if (!this.sb || !b.length) return;
    if (this.started && this.checkStall(at)) return;
    if (this.started && !this.dry) {
      var baseMin = keepMin(this.fps);
      var maxKeep = keepMax(this.fps);
      if (this.keepFloor < baseMin) this.keepFloor = baseMin;
      if (this.keepFloor > maxKeep) this.keepFloor = maxKeep;
      if (at - this.floorAt >= this.floorWait) {
        var nf = relaxKeepFloor(this.keepFloor, at - this.floorAt, this.fps);
        this.floorAt = at;
        if (nf !== this.keepFloor) this.keepFloor = nf;
      }
      if (this.keep < this.keepFloor) this.keep = this.keepFloor;
      if (this.keep > this.keepFloor) {
        var k = keepStable(this.keep, at - this.keepAt, this.fps, this.keepFloor);
        if (k !== this.keep) {
          this.keep = k;
          this.keepAt = at;
        }
      }
    }
    var end = b.end(b.length - 1);
    var from = b.start(b.length - 1);
    var lag = end - v.currentTime;
    // 停住了：下一張到的時候再看是不是緩衝不夠（packet）。舊的 Firefox 在見底之前就停、也不發 waiting，所以看播放位置有沒有前進
    if (this.started && v.currentTime === this.was && at - this.dryAt > 500) {
      this.dryAt = at;
      this.keepAt = at;
      this.dry = true;
    }
    if (v.currentTime !== this.was || v.paused || !this.started) this.movedAt = at;
    this.was = v.currentTime;
    var liveRate = arrivalsSince(this.arriveTimes, at, STALL_RATE_MS) * 1000 / STALL_RATE_MS;
    var liveFps = this.config && this.config.fps ? this.config.fps : 0;
    var seekWait = false;
    if (this.seekAt) {
      var got = this.counts().dec - this.seekDec;
      var st = seekState(!!v.seeking, got, at - this.seekAt);
      if (st === 'wait') seekWait = true;
      else {
        if (this.started) this.cb.note('compat jump cost=' + Math.round(at - this.seekAt) + ' lag=' + Math.round(lag * 1000));
        this.seekAt = 0;
      }
    }
    var far = !seekWait && (this.started || this.rescued) && shouldJump(lag, this.keep, this.fps)
      && (!this.started || shouldJumpLive(lag, this.keep, liveRate, liveFps));
    var need = keepMin(this.fps);
    var stuck = !far && !seekWait && !v.seeking && !document.hidden && v.currentTime >= from
      && decoderStuck(at - this.movedAt, lag, need) && !sparseLive(this.arriveTimes, at, liveFps);
    if (stuck) {
      var sk = stuckTarget(this.keys, v.currentTime, end, need);
      if (sk === null) {
        if (!(this.keys.length && this.keys[this.keys.length - 1] > v.currentTime)) this.requestKey(at);
      } else {
        this.cb.note('compat stuck ms=' + Math.round(at - this.movedAt) + ' lag=' + Math.round(lag * 1000));
        this.jumps.push(at);
        trimJumps(this.jumps, at);
        this.dryAt = this.seekAt = this.movedAt = at;
        this.seekDec = this.counts().dec;
        v.currentTime = sk;
      }
    } else if ((v.currentTime < from && !seekWait) || far) {
      var target = Math.max(from, end - this.keep);
      var seek = jumpTarget(this.keys, target, JUMP_KEY_MS / 1000);
      if (seek !== null && v.currentTime >= from && !seekReady(seek, target, end, this.keep)) {
        // 等它後面累積到 keep 再跳
      } else if (seek === null) {
        this.requestKey(at); // 附近沒有關鍵幀：先要一張，等它到了再跳
      } else {
        if (!this.started) {
          this.rescued = false;
          if (far) this.firstPacketAt = at;
        }
        if (far && this.started) {
          // 落後太多是播放跟不上，不是緩衝不夠：不加 keep（加了只會讓延遲變長），短時間一直跳才算播不動
          this.jumps.push(at);
          trimJumps(this.jumps, at);
        }
        this.dryAt = at; // 跳過去本身也會停一下，不算見底
        this.seekAt = at;
        this.seekDec = this.counts().dec;
        v.currentTime = Math.max(from, seek);
      }
    }
    else {
      var sparse = sparseLive(this.arriveTimes, at, liveFps);
      var rate = chaseRate(lag, this.keep, v.playbackRate, sparse);
      if (rate > 1.05 && this.lateAt && at - this.lateAt < RATE_CAP_MS) rate = 1.05;
      if (v.playbackRate !== rate) {
        var oldRate = v.playbackRate;
        v.playbackRate = rate;
        if (rate < 1 || oldRate < 1) this.cb.note('compat rate ' + rate + ' lag=' + Math.round(lag * 1000) + ' keep=' + Math.round(this.keep * 1000));
      }
    }
    this.lag = lag;
    if (this.started && !document.hidden) {
      var ct = this.counts();
      if (!this.lateBase || ct.dec < this.lateBase.dec || at - this.lateBase.at > 1000) this.lateBase = { dec: ct.dec, drop: ct.drop, at: at };
      else if (lateBurst(ct.dec - this.lateBase.dec, ct.drop - this.lateBase.drop) && !seekWait && at - this.holdAt > HOLD_GAP_MS) {
        this.holdAt = this.lateAt = at;
        this.lateBase = null;
        // 全都過期＝留的緩衝比解碼管線短：多留兩階，不要每隔一陣子又停一次
        this.keepFloor = raiseKeepFloor(this.keepFloor, this.keep + LAG_STEP, this.fps);
        if (this.keep < this.keepFloor) this.keep = this.keepFloor;
        this.keepAt = this.floorAt = at;
        this.floorWait = nextFloorWait(this.floorWait);
        this.cb.note('compat hold keep=' + Math.round(this.keep * 1000) + ' lag=' + Math.round(lag * 1000) + ' dec=' + ct.dec + ' drop=' + ct.drop);
        try { v.pause(); } catch (e) { /* 還沒開始播 */ }
      }
    }
    if (v.paused && at - this.holdAt < HOLD_MS) {
      this.dryAt = at; // 自己停的，不算見底
      this.playAt = 0;
    } else if (v.paused) {
      try {
        var p = v.play();
        if (p && p.catch) p.catch(function (e) {
          if (playRefused(e) && self.cb.playBlocked) self.cb.playBlocked();
        });
      } catch (e) {
        if (playRefused(e) && self.cb.playBlocked) self.cb.playBlocked();
      }
      if (document.hidden) this.playAt = 0; // 背景分頁本來就會被暫停，回來再重新算
      else if (!this.playAt) this.playAt = now();
      else if (v.paused && now() - this.playAt >= PLAY_WAIT_MS && self.cb.playBlocked) self.cb.playBlocked();
    } else {
      this.playAt = 0;
    }
    // 斷線後舊的那一段還在畫面上，等到新的關鍵幀才算有畫面
    if (!this.started && !this.waitKey && firstPicture(v.readyState, v.videoWidth)) {
      this.started = true;
      this.failures = 0;
      this.cb.first();
    }
  };
  Player.prototype.counts = function () {
    var v = this.video;
    if (v.getVideoPlaybackQuality) {
      var q = v.getVideoPlaybackQuality();
      return { dec: q.totalVideoFrames, drop: q.droppedVideoFrames };
    }
    return { dec: v.webkitDecodedFrameCount || v.mozDecodedFrames || 0, drop: v.webkitDroppedFrameCount || 0 };
  };

  // ---- 聲音：ADPCM（同 adpcm.js），四包接成一段排 AudioContext ----

  var STEPS = [
    7, 8, 9, 10, 11, 12, 13, 14, 16, 17, 19, 21, 23, 25, 28, 31, 34, 37, 41, 45, 50, 55, 60, 66, 73, 80, 88, 97, 107, 118, 130, 143, 157, 173,
    190, 209, 230, 253, 279, 307, 337, 371, 408, 449, 494, 544, 598, 658, 724, 796, 876, 963, 1060, 1166, 1282, 1411, 1552, 1707, 1878, 2066,
    2272, 2499, 2749, 3024, 3327, 3660, 4026, 4428, 4871, 5358, 5894, 6484, 7132, 7845, 8630, 9493, 10442, 11487, 12635, 13899, 15289, 16818,
    18500, 20350, 22385, 24623, 27086, 29794, 32767,
  ];
  var MOVES = [-1, -1, -1, -1, 2, 4, 6, 8];

  function adpcm(d, at, shift, out, from) {
    var value = (d[at] | (d[at + 1] << 8)) << 16 >> 16;
    var index = Math.min(88, d[at + 2]);
    for (var i = 0; i < d.length - 8; i++) {
      var code = (d[8 + i] >> shift) & 15;
      var step = STEPS[index];
      var delta = (step >> 3) + (code & 4 ? step : 0) + (code & 2 ? step >> 1 : 0) + (code & 1 ? step >> 2 : 0);
      value = clamp(code & 8 ? value - delta : value + delta, -32768, 32767);
      index = clamp(index + MOVES[code & 7], 0, 88);
      out[from + i] = value / 32768;
    }
  }

  // 有 AudioWorklet 時交給 compat-audio.js 的環形緩衝；沒有就退回四包一段排 AudioBufferSourceNode。
  // 兩種都用變速吃掉時鐘差，目標緩衝見底就加、長時間穩定才慢慢減。

  var AUDIO_RATE = 48000;
  var AUDIO_TARGET_MS = 100;
  var AUDIO_MIN_TARGET = 60;
  var AUDIO_MAX_TARGET = 250;
  var AUDIO_UP_MS = 20;
  var AUDIO_DOWN_MS = 5;
  var AUDIO_STABLE_MS = 60000;
  var AUDIO_FADE_IN_SAMPLES = 240;
  var AUDIO_NOTE_MS = 30000;

  function audioCanWorklet(ctx) {
    if (!ctx || !ctx.audioWorklet || typeof ctx.audioWorklet.addModule !== 'function') return false;
    if (window.isSecureContext === false) return false;
    return typeof window.AudioWorkletNode !== 'undefined' || typeof AudioWorkletNode !== 'undefined';
  }

  function makeAudioContext() {
    var C = window.AudioContext || window.webkitAudioContext;
    if (!C) return null;
    var ctx = null;
    // 這頁的聲音本來就要等畫面，不必要最小的輸出緩衝：弱裝置會來不及供應，每秒少播好幾 %
    try { ctx = new C({ sampleRate: 48000, latencyHint: 'playback' }); } catch (e) { ctx = null; }
    if (!ctx) {
      try { ctx = new C(); } catch (e2) { ctx = null; }
    }
    return ctx;
  }

  function Sound(note) {
    this.ctx = makeAudioContext();
    this.note = typeof note === 'function' ? note : null;
    this.wait = [];
    this.pending = [];
    this.mode = 'none';
    this.node = null;
    this.fb = null;
    this.closed = false;
    this.underLogged = 0;
    this.underAt = 0;
    this.info = { audio: 0, target: AUDIO_TARGET_MS, underruns: 0, gap: 0, rate: 0, over: 0, lost: 0 };
    if (this.ctx) {
      if (audioCanWorklet(this.ctx)) {
        this.mode = 'pending';
        var self = this;
        try {
          var p = this.ctx.audioWorklet.addModule('compat-audio.js');
          if (p && typeof p.then === 'function') {
            p.then(function () { self.startWorklet(); }, function () { self.startFallback(); });
          } else {
            this.startFallback();
          }
        } catch (e) {
          this.startFallback();
        }
      } else {
        this.startFallback();
      }
    }
    this.resume();
  }
  /** 畫面晚多少（毫秒），聲音就至少留這麼多，嘴形才對得上 */
  function soundHold(lagMs, outMs) {
    if (!(lagMs > 0)) return 0;
    return Math.max(0, Math.min(1000, Math.round(lagMs - (outMs > 0 ? outMs : 0) - 40)));
  }
  Sound.prototype.sync = function (lagMs) {
    if (!this.ctx || this.closed) return;
    var hold = soundHold(lagMs, (this.ctx.outputLatency || this.ctx.baseLatency || 0) * 1000);
    // 平滑：畫面的落後每一刻都在跳，聲音不要跟著來回變速
    this.hold = this.hold === undefined || !hold ? hold : this.hold + (hold - this.hold) * 0.2;
    if (this.mode === 'worklet' && this.node) this.node.port.postMessage({ hold: this.hold });
  };
  Sound.prototype.startWorklet = function () {
    if (this.closed || !this.ctx || this.mode !== 'pending') return;
    try {
      var Node = window.AudioWorkletNode || (typeof AudioWorkletNode !== 'undefined' ? AudioWorkletNode : null);
      var node = new Node(this.ctx, 'compat-audio', { numberOfInputs: 0, numberOfOutputs: 1, outputChannelCount: [2] });
      var self = this;
      node.port.onmessage = function (e) { self.onWorklet(e.data); };
      node.connect(this.ctx.destination);
      this.node = node;
      this.mode = 'worklet';
      if (this.hold) node.port.postMessage({ hold: this.hold });
      var q = this.pending;
      this.pending = [];
      for (var i = 0; i < q.length; i++) {
        try { node.port.postMessage(q[i]); } catch (e2) { /* 載入中斷了 */ }
      }
    } catch (e3) {
      this.startFallback();
    }
  };
  Sound.prototype.startFallback = function () {
    if (this.closed || this.mode === 'fallback' || this.mode === 'worklet') return;
    this.mode = 'fallback';
    this.fb = {
      at: 0, started: false, targetMs: AUDIO_TARGET_MS, rate: 1, ratePpm: 0,
      underruns: 0, gapMs: 0, overMs: 0, stableMs: 0, lastT0: 0, minRemain: 1e9,
      batch: [], count: 0, fadeNext: true, lastSeq: -1, lastClock: undefined, lost: 0,
    };
    var q = this.pending;
    this.pending = [];
    for (var i = 0; i < q.length; i++) this.fallbackPacket(q[i]);
  };
  Sound.prototype.onWorklet = function (m) {
    if (!m || typeof m !== 'object') return;
    var i = this.info;
    if (typeof m.audio === 'number') i.audio = m.audio;
    if (typeof m.target === 'number') i.target = m.target;
    if (typeof m.underruns === 'number') i.underruns = m.underruns;
    if (typeof m.gap === 'number') i.gap = m.gap;
    if (typeof m.rate === 'number') i.rate = m.rate;
    if (typeof m.over === 'number') i.over = m.over;
    if (typeof m.lost === 'number') i.lost = m.lost;
    if (m.event === 'underrun') this.logUnderrun(i);
  };
  Sound.prototype.logUnderrun = function (s) {
    if (!this.note) return;
    var at = now();
    if (this.underLogged && at - this.underAt < AUDIO_NOTE_MS) return;
    this.underLogged++;
    this.underAt = at;
    this.note('compat audio underrun underruns=' + s.underruns + ' audio=' + Math.round(s.audio)
      + ' atarget=' + Math.round(s.target) + ' agap=' + Math.round(s.gap)
      + ' arate=' + Math.round(s.rate) + ' aover=' + Math.round(s.over));
  };
  Sound.prototype.stats = function () {
    if (this.mode === 'fallback' && this.fb) {
      var fb = this.fb;
      var t0 = this.ctx && typeof this.ctx.currentTime === 'number' ? this.ctx.currentTime : 0;
      var level = fb.started ? (fb.at - t0) * 1000 : 0;
      if (level < 0) level = 0;
      return { audio: level, target: fb.targetMs, underruns: fb.underruns, gap: fb.gapMs, rate: fb.ratePpm, over: fb.overMs };
    }
    var i = this.info;
    return { audio: i.audio, target: i.target, underruns: i.underruns, gap: i.gap, rate: i.rate, over: i.over };
  };
  /** 補不回來的聲音缺包累計（一包 10 ms） */
  Sound.prototype.lost = function () {
    if (this.mode === 'fallback' && this.fb) return this.fb.lost || 0;
    return this.info.lost || 0;
  };
  Sound.prototype.resume = function () {
    if (this.ctx && audioResumable(this.ctx.state) && typeof this.ctx.resume === 'function') {
      try {
        var p = this.ctx.resume();
        if (p && p.catch) p.catch(function () {});
      } catch (e) { /* 舊的 AudioContext 沒有 resume */ }
    }
  };
  Sound.prototype.packet = function (buf) {
    if (!this.ctx || (this.ctx.state && this.ctx.state !== 'running') || buf.byteLength <= 16) return;
    if (this.mode === 'worklet' && this.node) {
      try { this.node.port.postMessage(new Uint8Array(buf)); } catch (e) { /* worklet 已關 */ }
      return;
    }
    var u = new Uint8Array(buf);
    if (this.mode === 'pending') {
      if (this.pending.length >= 300) this.pending.shift();
      this.pending.push(u);
      return;
    }
    if (this.mode === 'fallback' && this.fb) this.fallbackPacket(u);
  };
  Sound.prototype.fallbackPacket = function (u) {
    var fb = this.fb;
    if (!fb || !u || u.length <= 16) return;
    var flags = u[1] || 0;
    var count = flags >> 4;
    var at = 8 + count * 4;
    var i;
    for (i = 0; i < count; i++) {
      var h = 8 + i * 4;
      if (h + 2 > u.length) return;
      at += u[h] | (u[h + 1] << 8);
      if (at >= u.length) return;
    }
    var body = u.subarray(at);
    if (body.length <= 8) return;
    var seq = u[2] | (u[3] << 8);
    var clock = flags & 1 ? (u[4] | (u[5] << 8) | (u[6] << 16) | (u[7] << 24)) >>> 0 : undefined;
    if (fb.lastSeq >= 0) {
      var delta = (seq - fb.lastSeq) & 0xffff;
      if (delta === 0 || delta >= 32768) return; // 兩條都送時的重複包／舊包：照序號去重
      if (delta > 1) {
        var pause;
        if (clock !== undefined && fb.lastClock !== undefined) pause = ((clock - fb.lastClock) >>> 0) > delta * 10 + 60;
        else pause = delta > 30;
        if (!pause && delta < 100) {
          fb.batch.push({ silent: (delta - 1) * 480 });
          fb.count += delta - 1;
          fb.lost += delta - 1;
        }
      }
    }
    fb.lastSeq = seq;
    fb.lastClock = clock;
    fb.batch.push({ body: body });
    fb.count++;
    if (fb.count >= 4) this.fallbackFlush();
  };
  Sound.prototype.fallbackFlush = function () {
    var fb = this.fb;
    if (!fb || !this.ctx || !fb.batch.length) return;
    var segs = fb.batch;
    fb.batch = [];
    fb.count = 0;
    var total = 0;
    var i;
    for (i = 0; i < segs.length; i++) total += segs[i].silent ? segs[i].silent : segs[i].body.length - 8;
    if (total <= 0) return;
    var b;
    try { b = this.ctx.createBuffer(2, total, AUDIO_RATE); } catch (e) { return; }
    var l = b.getChannelData(0);
    var r = b.getChannelData(1);
    var at = 0;
    for (i = 0; i < segs.length; i++) {
      var seg = segs[i];
      if (seg.silent) {
        for (var k = 0; k < seg.silent; k++) {
          l[at + k] = 0;
          r[at + k] = 0;
        }
        at += seg.silent;
      } else {
        adpcm(seg.body, 0, 0, l, at);
        adpcm(seg.body, 4, 4, r, at);
        at += seg.body.length - 8;
      }
    }
    var t0 = this.ctx.currentTime;
    var under = false;
    if (fb.at < t0 + 0.02) {
      var start = t0 + fb.targetMs / 1000;
      if (fb.started) {
        under = true;
        fb.underruns++;
        fb.gapMs += Math.max(0, (start - fb.at) * 1000);
        fb.targetMs += AUDIO_UP_MS;
        if (fb.targetMs > AUDIO_MAX_TARGET) fb.targetMs = AUDIO_MAX_TARGET;
        fb.stableMs = 0;
        fb.minRemain = 1e9;
      } else {
        fb.started = true;
      }
      fb.at = start;
      fb.fadeNext = true;
      fb.lastT0 = t0;
    }
    if (fb.fadeNext) {
      var f = Math.min(AUDIO_FADE_IN_SAMPLES, total);
      for (i = 0; i < f; i++) {
        var g = i / f;
        l[i] *= g;
        r[i] *= g;
      }
      fb.fadeNext = false;
    }
    if (!under) {
      var dtMs = (t0 - fb.lastT0) * 1000;
      if (dtMs > 0 && dtMs < 1000) fb.stableMs += dtMs;
      fb.lastT0 = t0;
      var remainMs = (fb.at - t0) * 1000;
      if (remainMs < fb.minRemain) fb.minRemain = remainMs;
      if (fb.stableMs >= AUDIO_STABLE_MS) {
        if (fb.targetMs > AUDIO_MIN_TARGET && fb.minRemain >= fb.targetMs * 0.6) {
          fb.targetMs -= AUDIO_DOWN_MS;
          if (fb.targetMs < AUDIO_MIN_TARGET) fb.targetMs = AUDIO_MIN_TARGET;
        }
        fb.stableMs = 0;
        fb.minRemain = 1e9;
      }
    }
    var frameMs = total * 1000 / AUDIO_RATE;
    var remainNow = (fb.at - t0) * 1000;
    var errMs = remainNow + frameMs - Math.max(fb.targetMs, this.hold || 0);
    var most = errMs > 40 ? 0.02 : errMs < -40 ? 0.01 : 0.005;
    var trim = errMs * 0.0005;
    if (trim > most) trim = most;
    else if (trim < -most) trim = -most;
    var rate = 1 + trim;
    fb.rate = rate;
    fb.ratePpm = Math.round(trim * 1000000);
    var s = this.ctx.createBufferSource();
    s.buffer = b;
    s.connect(this.ctx.destination);
    var pr = s.playbackRate;
    if (pr) {
      if (typeof pr === 'object') {
        try { pr.value = rate; } catch (e2) { /* 舊的 AudioParam */ }
      } else {
        try { s.playbackRate = rate; } catch (e3) { /* 不給改 */ }
      }
    }
    if (s.start) s.start(fb.at);
    else if (s.noteOn) s.noteOn(fb.at);
    fb.at += total / (AUDIO_RATE * rate);
    if (under) this.logUnderrun(this.stats());
  };
  Sound.prototype.close = function () {
    this.closed = true;
    this.pending = [];
    this.wait = [];
    if (this.node) {
      try {
        this.node.port.onmessage = null;
        this.node.disconnect();
      } catch (e) { /* 已經關了 */ }
      this.node = null;
    }
    this.fb = null;
    this.mode = 'none';
    if (this.ctx && this.ctx.close) {
      try { this.ctx.close(); } catch (e2) { /* 已經關了 */ }
    }
    this.ctx = null;
  };

  // ---- 輸入 ----

  var CODES = {
    Backspace: 8, Tab: 9, Enter: 13, NumpadEnter: 13, Pause: 19, CapsLock: 20, Escape: 27, Space: 32, PageUp: 33, PageDown: 34, End: 35, Home: 36,
    ArrowLeft: 37, ArrowUp: 38, ArrowRight: 39, ArrowDown: 40, PrintScreen: 44, Insert: 45, Delete: 46, MetaLeft: 91, MetaRight: 92, OSLeft: 91, OSRight: 92, ContextMenu: 93,
    NumpadMultiply: 106, NumpadAdd: 107, NumpadSubtract: 109, NumpadDecimal: 110, NumpadDivide: 111, NumLock: 144, ScrollLock: 145,
    ShiftLeft: 160, ShiftRight: 161, ControlLeft: 162, ControlRight: 163, AltLeft: 164, AltRight: 165,
    Semicolon: 186, Equal: 187, Comma: 188, Minus: 189, Period: 190, Slash: 191, Backquote: 192, BracketLeft: 219, Backslash: 220, BracketRight: 221, Quote: 222, IntlBackslash: 226,
  };
  // 沒有 code 的（電視遙控器）用 keyCode；Firefox 有幾個跟 Windows 的不同
  var ODD = { 59: 186, 61: 187, 173: 189, 224: 91 };
  function keyVk(e) {
    var c = e.code || '';
    var m;
    if (CODES[c]) return CODES[c];
    if ((m = /^Key([A-Z])$/.exec(c))) return m[1].charCodeAt(0);
    if ((m = /^(Digit|Numpad)(\d)$/.exec(c))) return (m[1] === 'Digit' ? 48 : 96) + Number(m[2]);
    if ((m = /^F(\d+)$/.exec(c))) return 111 + Number(m[1]);
    return ODD[e.keyCode] || (e.keyCode > 7 && e.keyCode < 255 ? e.keyCode : 0);
  }
  function msg(size, type) {
    var v = new DataView(new ArrayBuffer(size));
    v.setUint8(0, type);
    return v;
  }

  var STANDARD = [0x1000, 0x2000, 0x4000, 0x8000, 0x100, 0x200, 0, 0, 0x20, 0x10, 0x40, 0x80, 1, 2, 4, 8, 0x400];
  var RAW = [0x1000, 0x2000, 0x4000, 0x8000, 0x100, 0x200, 0x20, 0x10, 0x400, 0x40, 0x80];

  function Input(surface, video, send, leave, hooks) {
    var self = this;
    this.surface = surface;
    this.video = video;
    this.send = send;
    this.hooks = hooks || {};
    this.live = false;
    this.closed = false;
    this.moveTimer = 0;
    this.moveNext = null;
    this.relX = 0;
    this.relY = 0;
    this.moveAt = -Infinity;
    this.padTimer = 0;
    this.padCount = 0;
    this.off = [];
    this.pads = {};
    this.touches = {};
    this.counts = { touch: 0, mouse: 0, key: 0 };
    this.lastTouchAt = -1e9;
    this.source = ''; // 實際收到的是 touch 還是 pointer 事件；兩種都送時只用先到的那種
    this.pad = {
      pts: {}, count: 0, fingers: 0, travel: 0, downAt: 0, lastTap: null, dragging: false,
      dx: 0, dy: 0, sx: 0, sy: 0, scale: 1, held: {}, clickTimers: [], raf: 0,
    };
    var on = function (el, name, fn) {
      el.addEventListener(name, fn, { passive: false });
      self.off.push(function () { el.removeEventListener(name, fn, { passive: false }); });
    };
    var flushMove = function (at) {
      if (self.moveTimer) { clearTimeout(self.moveTimer); self.moveTimer = 0; }
      var sent = false;
      if (self.moveNext) { send(self.moveNext); self.moveNext = null; sent = true; }
      if (self.relX || self.relY) {
        var v = msg(5, 0x10);
        v.setInt16(1, clamp(self.relX, -32768, 32767), true);
        v.setInt16(3, clamp(self.relY, -32768, 32767), true);
        self.relX = self.relY = 0;
        send(v.buffer);
        sent = true;
      }
      if (sent) self.moveAt = typeof at === 'number' ? at : now();
    };
    var queueMove = function () {
      if (!self.live) return;
      var at = now();
      var delay = moveDelay(self.moveAt, at, MOVE_MERGE_MS);
      if (!delay) { flushMove(at); return; }
      if (self.moveTimer) return;
      self.moveTimer = setTimeout(function () {
        self.moveTimer = 0;
        if (self.live) flushMove();
      }, delay);
    };
    var typing = function (e) { return e.target && e.target.tagName === 'INPUT'; };
    on(surface, 'mousemove', function (e) {
      if (self.mouseIgnored(e)) return;
      self.seen('mouse');
      if (!self.live) return;
      if (pointerLockElement(document) === surface) { self.relX += e.movementX; self.relY += e.movementY; }
      else self.moveNext = self.point(0x11, e.clientX, e.clientY);
      queueMove();
    });
    var press = function (e, down) {
      if (!self.live) return;
      e.preventDefault();
      surface.focus();
      flushMove();
      if (pointerLockElement(document) !== surface) send(self.point(0x11, e.clientX, e.clientY));
      var v = msg(3, 0x12);
      v.setUint8(1, e.button + 1);
      v.setUint8(2, down ? 1 : 0);
      send(v.buffer);
    };
    on(surface, 'mousedown', function (e) {
      if (self.mouseIgnored(e)) return;
      self.seen('mouse');
      press(e, true);
    });
    on(window, 'mouseup', function (e) {
      if (e.target !== surface && e.target !== self.video && pointerLockElement(document) !== surface) return;
      if (self.mouseIgnored(e)) return;
      self.seen('mouse');
      press(e, false);
    });
    on(surface, 'contextmenu', function (e) { e.preventDefault(); });
    on(surface, 'wheel', function (e) {
      if (self.mouseIgnored(e)) return;
      self.seen('mouse');
      if (!self.live) return;
      e.preventDefault();
      var unit = e.deltaMode === 1 ? 40 : e.deltaMode === 2 ? 120 : 1.2;
      var v = msg(5, 0x13);
      v.setInt16(1, clamp(Math.round(-e.deltaY * unit), -1200, 1200), true);
      v.setInt16(3, clamp(Math.round(e.deltaX * unit), -1200, 1200), true);
      send(v.buffer);
    });
    var key = function (e, down) {
      if (typing(e)) return;
      self.seen('key');
      if (down && e.ctrlKey && e.altKey && e.shiftKey && (e.code === 'KeyQ' || e.keyCode === 81)) { e.preventDefault(); leave(); return; }
      if (isBackKey(e.keyCode, e.key)) { // 電視／Android 遙控器的「返回」
        e.preventDefault(); // 不讓瀏覽器自己再退一頁，那會直接離開串流
        if (down && !e.repeat && (!self.hooks.back || !self.hooks.back())) leave();
        return;
      }
      var vk = keyVk(e);
      if (!self.live || !vk) return;
      if (e.target && e.target.tagName === 'BUTTON' && (vk === 13 || vk === 32)) return;
      e.preventDefault();
      if (down && e.repeat) return;
      var v = msg(5, 0x14);
      v.setUint16(1, vk, true);
      v.setUint8(3, down ? 1 : 0);
      v.setUint8(4, (e.shiftKey ? 1 : 0) | (e.ctrlKey ? 2 : 0) | (e.altKey ? 4 : 0) | (e.metaKey ? 8 : 0));
      send(v.buffer);
    };
    on(document, 'keydown', function (e) { key(e, true); });
    on(document, 'keyup', function (e) { key(e, false); });
    if ('ontouchstart' in window || typeof window.TouchEvent === 'function') {
      var touch = function (ev) {
        return function (e) {
          self.lastTouchAt = now();
          if (self.source === 'pointer') { e.preventDefault(); return; }
          self.source = 'touch';
          self.seen('touch');
          if (!self.live) return;
          e.preventDefault();
          var t = now();
          var list = e.changedTouches || [];
          for (var i = 0; i < list.length; i++) {
            var p = list[i];
            if (ev === 1) self.touchDown(p.identifier, p.clientX, p.clientY, t);
            else if (ev === 3) self.touchMove(p.identifier, p.clientX, p.clientY, t);
            else if (ev === 2) self.touchUp(p.identifier, p.clientX, p.clientY, t, false);
            else self.touchUp(p.identifier, p.clientX, p.clientY, t, true);
          }
        };
      };
      on(surface, 'touchstart', touch(1));
      on(surface, 'touchmove', touch(3));
      on(surface, 'touchend', touch(2));
      on(surface, 'touchcancel', touch(4));
    }
    if (window.PointerEvent) {
      var pointer = function (ev) {
        return function (e) {
          if (e.pointerType === 'mouse') return;
          self.lastTouchAt = now();
          if (self.source === 'touch') { e.preventDefault(); return; }
          self.source = 'pointer';
          self.seen('pointer');
          if (!self.live) return;
          e.preventDefault();
          var t = now();
          if (ev === 1) {
            try { surface.setPointerCapture(e.pointerId); } catch (x) { /* 不支援 */ }
            self.touchDown(e.pointerId, e.clientX, e.clientY, t);
          } else if (ev === 3) self.touchMove(e.pointerId, e.clientX, e.clientY, t);
          else if (ev === 2) self.touchUp(e.pointerId, e.clientX, e.clientY, t, false);
          else self.touchUp(e.pointerId, e.clientX, e.clientY, t, true);
        };
      };
      on(surface, 'pointerdown', pointer(1));
      on(surface, 'pointermove', pointer(3));
      on(surface, 'pointerup', pointer(2));
      on(surface, 'pointercancel', pointer(4));
    }
    var release = function () { if (self.live) self.release(); };
    var padEvent = function () { if (!self.closed && self.live) self.padWake(); };
    on(window, 'blur', release);
    on(document, 'visibilitychange', function () {
      if (document.hidden) { release(); self.padStop(); }
      else if (self.live) self.padWake();
    });
    on(window, 'gamepadconnected', padEvent);
    on(window, 'gamepaddisconnected', padEvent);
  }
  Input.prototype.padStop = function () {
    if (this.padTimer) { clearTimeout(this.padTimer); this.padTimer = 0; }
  };
  Input.prototype.padSchedule = function () {
    this.padStop();
    var delay = padPollDelay(!!navigator.getGamepads, this.padCount, !this.closed && this.live && !document.hidden);
    if (!delay) return;
    var self = this;
    this.padTimer = setTimeout(function () { self.padTimer = 0; self.padWake(); }, delay);
  };
  /** 有手把事件或回到前景時馬上輪詢一次，再照有沒有手把決定下一個間隔 */
  Input.prototype.padWake = function () {
    if (this.closed || !this.live || document.hidden) { this.padStop(); return; }
    this.padStop();
    this.poll();
    if (this.closed || !this.live) return;
    this.padSchedule();
  };
  Input.prototype.resetMove = function () {
    if (this.moveTimer) { clearTimeout(this.moveTimer); this.moveTimer = 0; }
    this.moveNext = null;
    this.relX = this.relY = 0;
    this.moveAt = -Infinity;
  };
  Input.prototype.seen = function (kind) {
    if (kind === 'touch' || kind === 'pointer') this.counts.touch++;
    else if (kind === 'mouse') this.counts.mouse++;
    else if (kind === 'key') this.counts.key++;
    if (this.hooks.onInput) this.hooks.onInput(kind, this.live ? 1 : 0);
  };
  Input.prototype.mouseIgnored = function (e) {
    if (e && e.sourceCapabilities && e.sourceCapabilities.firesTouchEvents) return true;
    return now() - this.lastTouchAt < MOUSE_AFTER_TOUCH_MS;
  };
  Input.prototype.mode = function () { return this.hooks.mode ? this.hooks.mode() : 'direct'; };
  Input.prototype.dot = function (x, y) {
    var d = document.createElement('div');
    d.className = 'tap';
    d.style.left = x + 'px';
    d.style.top = y + 'px';
    this.surface.appendChild(d);
    setTimeout(function () { if (d.parentNode) d.parentNode.removeChild(d); }, TOUCH_DOT_MS);
  };
  Input.prototype.touchDown = function (id, x, y, t) {
    if (this.mode() === 'pad') {
      this.pad.scale = this.padScale();
      this.padDown(id, x, y, t);
      return;
    }
    if (this.touches[id] !== undefined) return;
    var nid = 0;
    for (;; nid++) {
      var used = false;
      for (var k in this.touches) if (this.touches[k] === nid) used = true;
      if (!used) break;
    }
    this.touches[id] = nid;
    this.sendTouch(1, nid, x, y, 255);
    this.dot(x, y);
  };
  Input.prototype.touchMove = function (id, x, y, t) {
    if (this.mode() === 'pad') { this.padMove(id, x, y, t); return; }
    if (this.touches[id] === undefined) return;
    this.sendTouch(3, this.touches[id], x, y, 255);
  };
  Input.prototype.touchUp = function (id, x, y, t, cancelled) {
    if (this.mode() === 'pad') { this.padUp(id, x, y, t, cancelled); return; }
    var nid = this.touches[id];
    if (nid === undefined) return;
    this.sendTouch(cancelled ? 4 : 2, nid, x, y, 0);
    delete this.touches[id];
  };
  Input.prototype.sendTouch = function (ev, id, x, y, pressure) {
    var at = this.point(0x11, x, y);
    var v = msg(8, 0x15);
    v.setUint8(1, ev);
    v.setUint8(2, id);
    v.setUint32(3, new DataView(at).getUint32(1, true), true);
    v.setUint8(7, pressure);
    this.send(v.buffer);
  };
  Input.prototype.padScale = function () {
    var r = this.video.getBoundingClientRect();
    var vw = this.video.videoWidth || 16;
    var vh = this.video.videoHeight || 9;
    var s = Math.min(r.width / vw, r.height / vh);
    var cw = vw * s;
    return cw > 0 ? Math.max(1, vw / cw) : 1;
  };
  Input.prototype.padFlushLater = function () {
    var self = this;
    var p = this.pad;
    if (p.raf) return;
    p.raf = raf(function () { p.raf = 0; self.padFlush(); });
  };
  Input.prototype.padFlush = function () {
    var p = this.pad;
    if (p.raf) { caf(p.raf); p.raf = 0; }
    var dx = Math.trunc(p.dx);
    var dy = Math.trunc(p.dy);
    if (dx || dy) {
      p.dx -= dx;
      p.dy -= dy;
      var v = msg(5, 0x10);
      v.setInt16(1, clamp(dx, -32768, 32767), true);
      v.setInt16(3, clamp(dy, -32768, 32767), true);
      this.send(v.buffer);
    }
    var sy = padWheelStep(p.sy);
    var sx = padWheelStep(p.sx);
    if (sy || sx) {
      p.sy -= sy;
      p.sx -= sx;
      var w = msg(5, 0x13);
      w.setInt16(1, clamp(sy, -32768, 32767), true);
      w.setInt16(3, clamp(sx, -32768, 32767), true);
      this.send(w.buffer);
    }
  };
  Input.prototype.padButton = function (b, down) {
    var p = this.pad;
    if (!b || down === !!p.held[b]) return;
    this.padFlush();
    if (down) p.held[b] = true;
    else delete p.held[b];
    var v = msg(3, 0x12);
    v.setUint8(1, b);
    v.setUint8(2, down ? 1 : 0);
    this.send(v.buffer);
  };
  Input.prototype.padClick = function (b) {
    var self = this;
    this.padButton(b, true);
    var timer = setTimeout(function () {
      var list = self.pad.clickTimers;
      var i = list.indexOf(timer);
      if (i >= 0) list.splice(i, 1);
      if (self.live) self.padButton(b, false);
    }, 40);
    this.pad.clickTimers.push(timer);
  };
  Input.prototype.padDown = function (id, x, y, t) {
    var p = this.pad;
    if (p.pts[id]) return;
    if (p.count === 0) {
      p.fingers = 0;
      p.travel = 0;
      p.downAt = t;
      var last = p.lastTap;
      if (padDragStart(last, x, y, t)) {
        p.dragging = true;
        this.padButton(1, true);
      }
      p.lastTap = null;
    }
    p.pts[id] = { x: x, y: y };
    p.count++;
    if (p.count > p.fingers) p.fingers = p.count;
  };
  Input.prototype.padMove = function (id, x, y, t) {
    var p = this.pad;
    var pt = p.pts[id];
    if (!pt) return;
    var dx = x - pt.x;
    var dy = y - pt.y;
    pt.x = x;
    pt.y = y;
    p.travel += Math.sqrt(dx * dx + dy * dy);
    if (padSlopSkip(p.travel, t - p.downAt)) return;
    if (p.count === 1 && p.fingers === 1) {
      var gain = padGain(dx, dy);
      p.dx += dx * gain * p.scale;
      p.dy += dy * gain * p.scale;
    } else if (p.count >= 2) {
      p.sy += (dy * PAD_WHEEL_GAIN) / p.count;
      p.sx -= (dx * PAD_WHEEL_GAIN) / p.count;
    }
    this.padFlushLater();
  };
  Input.prototype.padUp = function (id, x, y, t, cancelled) {
    var p = this.pad;
    if (!p.pts[id]) return;
    delete p.pts[id];
    p.count--;
    if (p.count) return;
    this.padFlush();
    if (p.dragging) {
      p.dragging = false;
      this.padButton(1, false);
      return;
    }
    if (!padClickOk(cancelled, p.travel, t - p.downAt)) return;
    var b = padClickButton(p.fingers);
    if (!b) return;
    this.padClick(b);
    if (b === 1) p.lastTap = { t: t, x: x, y: y };
  };
  Input.prototype.padReset = function () {
    var p = this.pad;
    if (p.raf) { caf(p.raf); p.raf = 0; }
    for (var i = 0; i < p.clickTimers.length; i++) clearTimeout(p.clickTimers[i]);
    p.clickTimers = [];
    p.pts = {};
    p.count = 0;
    p.fingers = 0;
    p.travel = 0;
    p.downAt = 0;
    p.lastTap = null;
    p.dragging = false;
    p.dx = p.dy = p.sx = p.sy = 0;
    p.held = {};
  };
  /** 視窗座標 → 畫面內容裡的位置（不含黑邊） */
  Input.prototype.point = function (type, x, y) {
    var r = this.video.getBoundingClientRect();
    var vw = this.video.videoWidth || 16;
    var vh = this.video.videoHeight || 9;
    var s = Math.min(r.width / vw, r.height / vh);
    var v = msg(5, type);
    v.setUint16(1, Math.round(clamp((x - r.left - (r.width - vw * s) / 2) / (vw * s), 0, 1) * 65535), true);
    v.setUint16(3, Math.round(clamp((y - r.top - (r.height - vh * s) / 2) / (vh * s), 0, 1) * 65535), true);
    return v.buffer;
  };
  Input.prototype.release = function () {
    this.resetMove();
    this.send(msg(1, 0x18).buffer);
    this.touches = {};
    this.padReset();
    for (var k in this.pads) this.pads[k].sig = '';
  };
  Input.prototype.setLive = function (on) {
    if (this.live === on) return;
    if (!on) this.release();
    this.live = on;
    this.pads = {}; // 重新連線之後閘道那邊是空的，要重新登記
    if (on) {
      this.send(msg(1, 0x18).buffer);
      this.padWake();
    } else {
      this.padStop();
      this.padCount = 0;
    }
  };
  Input.prototype.poll = function () {
    if (!navigator.getGamepads) { this.padCount = 0; return; }
    var list = navigator.getGamepads() || [];
    var here = {};
    var mask = 0;
    var i;
    var k;
    for (i = 0; i < list.length; i++) if (list[i] && list[i].connected !== false && list[i].index < 4) here[list[i].index] = list[i];
    this.padCount = 0;
    for (k in here) this.padCount++;
    for (k in this.pads) if (here[k]) mask |= 1 << k;
    for (k in this.pads) {
      if (here[k]) continue;
      delete this.pads[k];
      var gone = msg(17, 0x16); // mask 沒有這一支＝拔掉了
      gone.setUint8(1, Number(k));
      gone.setUint8(2, mask);
      this.send(gone.buffer);
    }
    for (k in here) {
      var g = here[k];
      var raw = g.mapping !== 'standard' && g.axes.length >= 6 && g.buttons.length <= 15;
      var map = raw ? RAW : STANDARD;
      var a = g.axes;
      var bits = 0;
      for (i = 0; i < g.buttons.length && i < map.length; i++) if (g.buttons[i].pressed) bits |= map[i];
      var trig = function (x) { return x ? (x + 1) / 2 : 0; };
      if (raw && a.length >= 8) bits |= (a[6] < -0.5 ? 4 : a[6] > 0.5 ? 8 : 0) | (a[7] < -0.5 ? 1 : a[7] > 0.5 ? 2 : 0);
      var lt = raw ? trig(a[2]) : g.buttons[6] ? g.buttons[6].value : 0;
      var rt = raw ? trig(a[5]) : g.buttons[7] ? g.buttons[7].value : 0;
      var ax = [a[0], -a[1], raw ? a[3] : a[2], raw ? -a[4] : -a[3]].map(function (x) {
        return Math.abs(x) < 0.05 || x !== x ? 0 : Math.round(clamp(x, -1, 1) * 32767);
      });
      var sig = [bits, Math.round(lt * 255), Math.round(rt * 255)].concat(ax).join();
      if (!this.pads[k]) {
        if (sig === '0,0,0,0,0,0,0') continue; // 有動作才登記
        mask |= 1 << k;
        this.pads[k] = { sig: '' };
        var id = g.id;
        var hello = msg(5, 0x17);
        hello.setUint8(1, Number(k));
        hello.setUint8(2, mask);
        hello.setUint8(3, /057e|nintendo|switch/i.test(id) ? 3 : /054c|sony|dualshock|playstation/i.test(id) ? 2 : /045e|xbox|xinput/i.test(id) ? 1 : 0);
        this.send(hello.buffer);
      }
      if (this.pads[k].sig === sig) continue;
      this.pads[k].sig = sig;
      this.seen('pad');
      var v = msg(17, 0x16);
      v.setUint8(1, Number(k));
      v.setUint8(2, mask);
      v.setUint32(3, bits >>> 0, true);
      v.setUint8(7, Math.round(lt * 255));
      v.setUint8(8, Math.round(rt * 255));
      for (i = 0; i < 4; i++) v.setInt16(9 + i * 2, ax[i], true);
      this.send(v.buffer);
    }
  };
  Input.prototype.close = function () {
    this.closed = true;
    this.setLive(false);
    this.padStop();
    this.resetMove();
    this.off.forEach(function (f) { f(); });
    this.off = [];
    this.touches = {};
    this.pads = {};
  };

  // ---- 一場串流 ----

  var stream = null;

  function full() { return fullscreenElement(document); }
  function toggleFull() {
    try {
      var p = full() ? fullscreenExit(document) : fullscreenRequest(document.documentElement);
      if (p && p.catch) p.catch(function () {});
    } catch (e) { /* 這個瀏覽器不讓全螢幕 */ }
  }

  function play(app, takeover) {
    if (stream) return;
    // 量測還沒完就按程式：不等，直接以 30 張開始；先收掉量測用的解碼器再建串流
    cancelProbe4k();
    var playAt = now();
    var startAt = 0;
    var videoAt = 0;
    var keyAt = 0;
    var firstLogged = false;
    var mseKind = mseProbeWindow();
    var video = h('video', { muted: '', playsinline: '', autoplay: '' });
    video.muted = true;
    video.disableRemotePlayback = true;
    var rtcVideo = h('video.rtc', { muted: '', playsinline: '', autoplay: '' });
    rtcVideo.muted = true;
    rtcVideo.disableRemotePlayback = true;
    var canRtc = rtcCanUse(window) && videoStreamMode(rtcVideo) !== '';
    var playHow = playbackChoice(mseKind, canRtc);
    if (!playHow) { window.alert(t('compatNoDecoder')); return; }
    var canMse = playHow === 'mse';
    var mseTried = canMse; // 這一場是否已試過 MSE（直連失敗後的退回只試一次）
    var mseBroken = false; // mseUnsupported 已經證實這個瀏覽器不能用 MSE，之後不可以再退回
    var directFallback = null; // 直連失敗先保留原因，MSE 也失敗才照原本結束
    var surface = h('div.surface', { tabindex: '0' }, [video, rtcVideo]);
    var stage = h('p', null, t('stLaunching'));
    var cover = h('div.cover', { role: 'status' }, [h('div.spinner'), h('h2', null, app.title), stage, button(t('cancel'), '', function () { finish(); })]);
    var field = h('input', { type: 'text', placeholder: t('textHint'), maxlength: '1000' });
    var sendText = function () {
      if (field.value) json({ t: 'text', s: field.value });
      field.value = '';
    };
    field.onkeydown = function (e) { if (e.keyCode === 13) sendText(); };
    var textbar = h('div.textbar', null, [field, button(t('textSend'), 'primary', sendText)]);
    textbar.hidden = true;
    var touchBtn = button('', '', function () {
      var next = settings.touch === 'pad' ? 'direct' : 'pad';
      if (input) input.release();
      settings.touch = next;
      try { localStorage.setItem('viple.compat', JSON.stringify(settings)); } catch (e) { /* 只在這次有效 */ }
      paintTouch();
      surface.focus();
    });
    var paintTouch = function () {
      var pad = settings.touch === 'pad';
      touchBtn.textContent = t(pad ? 'sTouchPad' : 'sTouchDirect');
      touchBtn.setAttribute('aria-label', t('sTouch'));
      touchBtn.setAttribute('aria-pressed', String(pad));
    };
    paintTouch();
    var canFull = !!(document.documentElement.requestFullscreen || document.documentElement.mozRequestFullScreen
      || document.documentElement.webkitRequestFullscreen || document.documentElement.webkitRequestFullScreen
      || document.documentElement.msRequestFullscreen);
    var canLock = !!(surface.requestPointerLock || surface.mozRequestPointerLock || surface.webkitRequestPointerLock);
    var tapAccepted = false;
    var tapBtn = button(tapStartText(TEXT, EN), 'primary', function () { startTapped(); });
    var tapCover = h('div.cover', { role: 'dialog' }, [h('h2', null, app.title), tapBtn]);
    tapCover.hidden = true;
    var tools = h('nav.tools', null, [h('div.tools-inner', null, [
      button(t('tbLeave'), 'danger', function () { finish(); }),
      button(t('leaveQuit'), '', function () { finish('', true); }),
      button(t('tbText'), '', function () {
        textbar.hidden = !textbar.hidden;
        if (textbar.hidden) surface.focus(); else field.focus();
      }),
      touchBtn,
      canLock ? button(t('tbMouse'), '', function () {
        surface.focus();
        try {
          var p = pointerLockRequest(surface);
          if (p && p.catch) p.catch(function () {});
        } catch (e) { /* 這個瀏覽器不給鎖 */ }
      }) : null,
      canFull ? button(t('tbFull'), '', function () { toggleFull(); surface.focus(); }) : null,
    ])]);
    show(h('main.stream', null, [surface, textbar, tools, cover, tapCover]));
    document.body.classList.add('streaming');
    surface.focus();

    var ws = null;
    var ended = false;
    var attempt = 0;
    var lostAt = 0;
    var rtt = 0;
    var ping = { id: 0, at: 0, last: 0 };
    var lastRx = 0;
    var retry = 0;
    var pictureTimer = 0;
    var last = { dec: 0, drop: 0 };
    var notes = queuedNotes;
    queuedNotes = [];
    var toolsTimer = 0;
    var toolsAway = false;
    var hz = screenHz(frameGaps);
    var readFitAt = Date.now();
    var fitPick = pickFit((function () { try { return localStorage.getItem(fitKey('ws')); } catch (e) { return null; } })(),
      (function () { try { return localStorage.getItem(fitKey('rtc')); } catch (e) { return null; } })(), canRtc, readFitAt);
    var fitStart = planStart(settings.h, settings.fps, hz, fitPick, readFitAt);
    var streamFps = fitStart.fps; // 這次串流實際要的張數；自動降張數時只改這裡，不寫回設定
    var streamH = fitStart.h; // 同理，自動降成較小畫面時只改這裡
    var streamW = Math.round(streamH * 16 / 9);
    var mseFrames = 0;
    var mseDropped = 0;
    var fitTries = fitPick ? { fails: fitPick.fails, retryAt: fitPick.retryAt } : { fails: 0, retryAt: 0 };
    var fitLowered = false; // 一場裡連降幾階只算失敗一次
    var fitTopFps = fpsForScreen(capFps(settings.h, settings.fps), hz);
    var fitWarmUntil = 0;
    var fitState = null;
    var fitSeenAt = 0;
    var fitRate = null;
    var fitHealthy = false;
    var stableMs = 0;
    var stableAt = 0;
    var climbSaved = false;
    var seenPicture = false;
    var keyAsks = 0;
    var firstInput = '';
    var via = 'ws';
    var shown = video;
    var fbActive = false;
    var lastStats = null;
    var lastStatsAt = 0;
    var rtcOnGateway = false; // 閘道目前把畫面算在 WebRTC 這條上（收到 rtcoff 才清掉）
    var lastTickAt = 0;
    var busyMax = 0;
    var reportAt = now();
    var reportDisp = 0;
    var reportRecv = 0;
    var reportKeys = 0;
    var reportTouch = 0;
    var reportMouse = 0;
    var reportKey = 0;
    var sampleDisp = null;
    var sampleShown = null;
    var sampleRecv = 0;
    var sampleVia = '';
    var rtc = {
      pc: null, gen: 0, stream: null, track: null, attached: false, attachAt: 0,
      refused: !canRtc, ready: !canMse, early: [], earlyTimer: 0, pendingIce: [],
      stats: {}, statsAt: 0, decMode: '', checkAt: 0,
      good: 0, prevTime: null, progressAt: 0, activeAt: 0, lastTime: 0,
      audioOnly: false, audioCh: null, audioChOpen: false, audioAt: 0, audioGot: false,
      audioFallback: false, audioVia: 'ws', audioDcSent: false, audioWs: 0,
      videoDc: false, videoProven: false, videoCh: null, videoChOpen: false,
    };
    var videoDcDead = false; // 這一場影像已經退回 WebSocket：不再試，但聲音照走、不關連線
    var videoReassembler = new VideoDcReassembler();
    var videoTracker = new VideoDcTracker();
    var videoPending = {};
    var videoPendingOrder = [];
    var videoSeenFrame = null; // 已經交給播放器的最後一幀（兩邊共用，去重與排序看這個）
    var videoDcSeenFrame = null; // 其中最後一幀是 DataChannel 送來的：WebSocket 又送到同一幀就不要重播
    var videoKeyAsked = false; // 掉幀後已經要過一次關鍵幀，等下一個關鍵幀送到才清掉，不可每幀都要
    var videoLost = 0; // 30 秒行：過期補不齊的幀
    var videoResent = 0; // 30 秒行：要重送的片數
    var videoLate = 0; // 30 秒行：要過重送才組齊的幀
    var rtcTimer = 0;
    /** 有 PeerConnection 才排直連檢查；關掉或換路（closeRtc）就停，重連有新 offer 再開 */
    function syncRtcTimer() {
      var delay = rtcCheckDelay(!!rtc.pc, ended);
      if (delay) {
        if (!rtcTimer) rtcTimer = setInterval(rtcCheck, delay);
      } else if (rtcTimer) {
        clearInterval(rtcTimer);
        rtcTimer = 0;
      }
    }
    function resetAudioState() {
      rtc.audioOnly = false;
      rtc.audioCh = null;
      rtc.audioChOpen = false;
      rtc.audioAt = 0;
      rtc.audioGot = false;
      rtc.audioFallback = false;
      rtc.audioVia = 'ws';
      rtc.audioDcSent = false;
      rtc.audioWs = 0;
      rtc.videoDc = false;
      rtc.videoProven = false;
      rtc.videoCh = null;
      rtc.videoChOpen = false;
      videoReassembler = new VideoDcReassembler();
      videoTracker = new VideoDcTracker();
      videoDcSeenFrame = null;
      videoPending = {};
      videoPendingOrder = [];
      videoKeyAsked = false;
    }
    /** 只有 DataChannel 的聲音斷了或 500 毫秒沒收到，且 WebSocket 還活著：要求閘道改回 WebSocket；什麼時候再試由閘道退避 */
    function audioFallback(why) {
      if (!ws || ws.readyState !== 1 || rtc.audioFallback) return false;
      rtc.audioFallback = true;
      rtc.audioDcSent = false;
      rtc.audioVia = 'ws';
      json({ t: 'audio', f: 'ws' });
      note('compat audio via=ws why=' + why);
      return true;
    }
    function markAudioDc(pc, gen) {
      if (rtc.pc !== pc || gen !== rtc.gen || rtc.audioFallback) return;
      if (rtc.audioVia !== 'rtc') {
        rtc.audioVia = 'rtc';
        note('compat audio via=rtc why=dc-audio');
      }
      if (rtc.audioOnly && !rtc.audioDcSent && ws && ws.readyState === 1) {
        rtc.audioDcSent = true;
        json({ t: 'audio', f: 'dc' });
      }
    }
    function bindAudioChannel(ch, pc, gen) {
      try { ch.binaryType = 'arraybuffer'; } catch (x) { /* 舊瀏覽器 */ }
      rtc.audioCh = ch;
      rtc.audioChOpen = ch.readyState === 'open';
      if (rtc.audioChOpen) rtc.audioAt = now();
      ch.onopen = function () {
        if (rtc.pc !== pc || gen !== rtc.gen) return;
        rtc.audioChOpen = true;
        rtc.audioAt = now();
      };
      ch.onclose = function () {
        if (rtc.pc !== pc || gen !== rtc.gen) return;
        rtc.audioChOpen = false;
        if (rtc.audioOnly) {
          audioFallback('dc-closed');
          closeRtc();
        }
      };
      ch.onerror = function () {
        if (rtc.pc !== pc || gen !== rtc.gen) return;
        rtc.audioChOpen = false;
        if (rtc.audioOnly) {
          audioFallback('dc-error');
          closeRtc();
        }
      };
      ch.onmessage = function (ev) {
        if (rtc.pc !== pc || gen !== rtc.gen || !ev || !ev.data) return;
        if (!audioPacketValid(ev.data)) {
          sound.packet(ev.data);
          return;
        }
        rtc.audioAt = now();
        rtc.audioWs = 0;
        rtc.audioGot = true;
        rtc.audioChOpen = true;
        sound.packet(ev.data); // 切換期間 WebSocket 與 DataChannel 都送，worklet 照序號只放一次
        markAudioDc(pc, gen);
      };
    }

    /** 影像退回 WebSocket：只停影像 DataChannel、這一場不再試；連線與聲音那條通道都不動 */
    function videoFallback(why) {
      if (videoDcDead) return false;
      videoDcDead = true;
      videoTracker.giveUp();
      videoReassembler.reset();
      videoPending = {};
      videoPendingOrder = [];
      rtc.videoProven = false;
      json({ t: 'video', f: 'ws' });
      note('compat video via=ws why=' + why);
      return true;
    }
    function deliverVideoPacket(u, frame, key, fromDc) {
      if (videoSeenFrame === null || frameDiff32(frame, videoSeenFrame) > 0) videoSeenFrame = frame >>> 0;
      if (fromDc) videoDcSeenFrame = frame >>> 0;
      if (key) videoKeyAsked = false;
      player.packet(u.buffer, u);
    }
    function drainVideoPending() {
      while (videoSeenFrame !== null) {
        var nf = (videoSeenFrame + 1) >>> 0;
        var p = videoPending['f' + nf];
        if (!p) return;
        delete videoPending['f' + nf];
        for (var i = 0; i < videoPendingOrder.length; i++) {
          if (videoPendingOrder[i] === nf) { videoPendingOrder.splice(i, 1); break; }
        }
        deliverVideoPacket(p.data, p.frame, p.key, true);
      }
    }
    /**
     * 兩條路的影像都走這裡交給同一個 MSE 播放器：照幀號去重，不重播；
     * DataChannel 先收齊、WebSocket 還沒跟上時先留著（hold）。
     */
    function deliverVideo(u, frame, key, fromDc) {
      var mode = fromDc ? videoDcDeliverable(videoSeenFrame, frame, rtc.videoProven)
        : (videoDcSeenFrame !== null && frameDiff32(frame, videoDcSeenFrame) <= 0 ? 'drop' : 'deliver');
      if (mode === 'drop') return false;
      if (mode === 'hold') {
        var k = 'f' + (frame >>> 0);
        if (!videoPending[k]) videoPendingOrder.push(frame >>> 0);
        videoPending[k] = { data: u, frame: frame >>> 0, key: key };
        while (videoPendingOrder.length > 120) {
          var old = videoPendingOrder.shift();
          delete videoPending['f' + (old >>> 0)];
        }
        return false;
      }
      deliverVideoPacket(u, frame, key, fromDc);
      drainVideoPending();
      return true;
    }
    /** 過期補不齊：還沒有被 WebSocket 送到過才算掉幀並要一次關鍵幀；切換的連續幀也在這裡斷掉 */
    function handleVideoDcDropped(frames, at) {
      for (var i = 0; i < frames.length; i++) {
        videoTracker.drop(frames[i]);
        if (videoSeenFrame === null || frameDiff32(frames[i], videoSeenFrame) > 0) {
          videoLost++;
          if (!videoKeyAsked) {
            videoKeyAsked = true;
            askKey();
          }
        }
      }
    }
    function onVideoDcReleased(list) {
      for (var i = 0; i < list.length; i++) {
        var item = list[i];
        var verdict = videoTracker.complete(item.frame, item.key, now());
        if (verdict === 'confirm' && !rtc.videoProven) {
          rtc.videoProven = true;
          videoTracker.prove();
          json({ t: 'video', f: 'dc' });
          note('compat video via=dc why=dc-confirmed');
        }
        if (item.late) videoLate++;
        deliverVideo(item.packet, item.frame, item.key, true);
      }
    }
    var videoPumpTimer = 0;
    /** 缺片的重送與過期；還有沒收齊的就很快再看一次 */
    function pumpVideoDc() {
      clearTimeout(videoPumpTimer);
      videoPumpTimer = 0;
      if (!rtc.pc || !rtc.videoDc || videoDcDead) return;
      var at = now();
      var res = videoReassembler.tick(at, player.keep ? player.keep * 1000 : 0, rtt);
      if (res.released.length) onVideoDcReleased(res.released);
      if (res.dropped.length) handleVideoDcDropped(res.dropped, at);
      if (res.resend.length) {
        videoResent += res.resend.length;
        json({ t: 'video', f: 'nack', p: res.resend });
      }
      if (videoReassembler.order.length) videoPumpTimer = setTimeout(pumpVideoDc, VIDEO_DC_PUMP_MS);
    }
    function bindVideoChannel(ch, pc, gen) {
      try { ch.binaryType = 'arraybuffer'; } catch (x) { /* 舊瀏覽器 */ }
      rtc.videoCh = ch;
      rtc.videoChOpen = ch.readyState === 'open';
      if (rtc.videoChOpen) videoTracker.open(now());
      ch.onopen = function () {
        if (rtc.pc !== pc || gen !== rtc.gen) return;
        rtc.videoChOpen = true;
        videoTracker.open(now());
        if (rtc.videoDc && !videoDcDead) askKey(); // 要從關鍵幀開始算；主機平常很少出關鍵幀，不要就一直換不過去
      };
      ch.onclose = function () {
        if (rtc.pc !== pc || gen !== rtc.gen) return;
        rtc.videoChOpen = false;
        if (rtc.videoDc) videoFallback('dc-closed');
      };
      ch.onerror = function () {
        if (rtc.pc !== pc || gen !== rtc.gen) return;
        rtc.videoChOpen = false;
        if (rtc.videoDc) videoFallback('dc-error');
      };
      ch.onmessage = function (ev) {
        if (rtc.pc !== pc || gen !== rtc.gen || !ev || !ev.data) return;
        if (!rtc.videoDc || videoDcDead) return;
        var res = videoReassembler.push(ev.data, now());
        if (res.bad) return;
        if (res.dropped && res.dropped.length) handleVideoDcDropped(res.dropped, now());
        if (res.released && res.released.length) onVideoDcReleased(res.released);
        if (!videoPumpTimer && videoReassembler.order.length) videoPumpTimer = setTimeout(pumpVideoDc, VIDEO_DC_PUMP_MS);
      };
    }

    function setClass(el, name, on) {
      if (on) {
        if (!el.classList.contains(name)) el.classList.add(name);
      } else if (el.classList.contains(name)) {
        el.classList.remove(name);
      }
    }
    function setCover(on) {
      var display = on ? '' : 'none';
      if (cover.style.display !== display) cover.style.display = display;
    }
    function json(m) { if (ws && ws.readyState === 1) ws.send(JSON.stringify(m)); }
    function note(e) {
      if (ws && ws.readyState === 1 && attempt === 0) json({ t: 'log', e: e });
      else if (notes.length < 20) notes.push(e);
    }
    function endDirectFailure(kind, why) {
      if (kind === 'lost') { lost(why); return; } // 播到一半才斷：重新連線，連不回來才結束
      finish(t(rtcFailText(kind)));
    }
    /** 直連失敗後的 MSE 也失敗：清掉 MSE、改用原本直連失敗的原因結束，不再來回換路 */
    function mseFallbackFailed(why) {
      if (!directFallback) return false;
      var failed = directFallback;
      directFallback = null;
      mseBroken = true;
      canMse = false;
      player.packet = function () {};
      player.unload();
      note('compat mse fallback failed ' + why);
      endDirectFailure(failed.kind, failed.why);
      return true;
    }
    /** 改成 WebSocket＋MSE：沿用 toWs 通知主機恢復 WebSocket 影像，並恢復 Player.packet、追趕與關鍵幀 */
    function tryMseFallback(kind, why) {
      mseTried = true;
      canMse = true;
      player.packet = Player.prototype.packet;
      note('compat rtc fallback mse ' + kind + (why ? ' ' + why : ''));
      toWs(kind, true);
      covered(t(seenPicture ? 'reconnecting' : 'stConnecting'));
      awaitPicture();
    }
    function directFailed(kind, why) {
      if (ended) return;
      note('compat rtc fail ' + kind + (why ? ' ' + why : ''));
      if (directMseFallback(mseKind, canMse, mseTried, mseBroken, kind)) {
        directFallback = { kind: kind, why: why };
        tryMseFallback(kind, why);
        return;
      }
      endDirectFailure(kind, why);
    }
    function askKey() {
      if (!ws || ws.readyState !== 1) return;
      keyAsks++;
      json({ t: 'idr' });
    }
    function sawInput(kind, live) {
      if (firstInput) return;
      firstInput = kind;
      note('compat input first=' + kind + ' live=' + live);
    }
    function wake() {
      sound.resume();
      if (toolsAway) {
        toolsAway = false;
        setClass(tools, 'away', false);
      }
      clearTimeout(toolsTimer);
      toolsTimer = setTimeout(function () {
        if (!insideTools(document.activeElement, tools)) {
          toolsAway = true;
          setClass(tools, 'away', true);
        }
      }, 3000);
    }
    function showTools() {
      if (ended || !input || !input.live || !tapCover.hidden) return false; // 還沒出畫面或等使用者點一下：返回直接離開
      wake();
      var first = tools.querySelector('button');
      if (!first) return false;
      try { first.focus(); } catch (e) {}
      return true;
    }
    function leaveTools() {
      wake();
      try { surface.focus(); } catch (e) {}
    }
    function showBlocked() {
      if (ended || tapAccepted || !tapCover.hidden) return;
      tapCover.hidden = false;
      wake();
      try { tapBtn.focus(); } catch (e) {}
    }
    function startTapped() {
      if (ended) return;
      tapAccepted = true;
      tapCover.hidden = true;
      sound.resume();
      try {
        var p = video.play();
        if (p && p.catch) p.catch(function () {});
      } catch (e) {}
      try {
        var q = rtcVideo.play();
        if (q && q.catch) q.catch(function () {});
      } catch (e2) {}
      try { surface.focus(); } catch (e3) {}
    }
    function covered(text) {
      if (stage.textContent !== text) stage.textContent = text;
      setCover(true);
      input.setLive(false);
    }
    function awaitPicture() {
      clearTimeout(pictureTimer);
      pictureTimer = setTimeout(function () {
        if (mseFallbackFailed('no picture')) return;
        finish(t('err_no_video'));
      }, PICTURE_MS);
    }
    function sincePlay(at) { return at ? Math.round(at - playAt) : -1; }
    /** 開場時間線：按下遊戲到第一張畫面，各步相對按下的毫秒數（只寫固定字與數字） */
    function logFirst(how) {
      if (firstLogged) return;
      firstLogged = true;
      var at = now();
      note('compat first ms=' + Math.round(at - playAt) + ' start=' + sincePlay(startAt) + ' video=' + sincePlay(videoAt) + ' key=' + sincePlay(keyAt)
        + ' mse=' + sincePlay(player.mseAt) + ' append=' + sincePlay(player.appendAt) + ' via=' + how);
    }

    var sound = new Sound(note); // 要在使用者點下去的當下建立，瀏覽器才准出聲
    var player = new Player(video, {
      note: note,
      key: askKey,
      slow: function (sample) { lowerQuality('stall', sample); },
      first: function () {
        seenPicture = true;
        clearTimeout(pictureTimer);
        pictureTimer = 0;
        setCover(false);
        input.setLive(true);
        surface.focus();
        wake();
        logFirst('mse');
        startRtc();
      },
      /** MSE 實際型別不支援、addSourceBuffer 全失敗或連續解不動：直連退回的 MSE 再失敗就結束，其他有 WebRTC 改走直連 */
      mseUnsupported: function (why) {
        if (ended) return false;
        if (why === 'type' && streamH > 1080) {
          // 4K 的 H.264 SPS（level 5.1）MSE 不收：直接退回 1080p，不要當成整個 MSE 不能用而沒畫面
          player.reset();
          note('compat mse 4k unsupported type');
          if (lowerQuality('mseType', { recv: 0, shown: 0, drop: 0, ms: 0, fps: null })) return true;
        }
        mseBroken = true; // 已經證實 MSE 不行，之後不可以再退回 MSE
        if (mseFallbackFailed('unsupported ' + why)) return true;
        if (!canRtc || !canMse) return false;
        note('compat mse unsupported ' + why);
        canMse = false;
        player.packet = function () {};
        player.unload();
        if (rtc.ready && !rtc.pc) {
          // 直連在背景已經試過而且不通，閘道不會再送 offer：重新連線要一次，還是不行才結束，不可以停在沒有畫面
          rtc.refused = false;
          lost('mse unsupported');
          return true;
        }
        if (!rtc.active) { covered(t(seenPicture ? 'reconnecting' : 'stConnecting')); awaitPicture(); }
        startRtc();
        return true;
      },
      broken: function () {
        if (mseFallbackFailed('broken')) return;
        finish(t('decodeFail'));
      },
      playBlocked: function () { showBlocked(); },
    });
    syncStallBottom(); // 上一場記住的就已經是最低的時候，一開場就不要因為卡住一直要關鍵幀
    if (!canMse) { player.packet = function () {}; player.setChase(false); } // 沒有 MSE：WebSocket 影像不進 Player，不建 MediaSource、也不追趕
    var input = new Input(surface, video, function (b) { if (ws && ws.readyState === 1) ws.send(b); }, function () { finish(); }, {
      mode: function () { return settings.touch; },
      onInput: sawInput,
      back: showTools,
    });
    surface.addEventListener('mousemove', wake);
    surface.addEventListener('mousedown', wake);
    surface.addEventListener('touchstart', wake);
    surface.addEventListener('touchend', wake); // iOS 在 touchstart 被 preventDefault 時沒有 click，touchend 也要能 resume
    if (window.PointerEvent) {
      surface.addEventListener('pointerdown', function (e) { if (e.pointerType !== 'mouse') wake(); });
    }
    var onVisible = function () {
      resetFitWindow();
      stableMs = 0;
      stableAt = 0;
      climbSaved = false;
      if (!document.hidden) {
        sound.resume(); // 鎖螢幕時 WebKit 會暫停 AudioContext，解鎖回來先試著恢復
        askKey();
      }
    };
    document.addEventListener('visibilitychange', onVisible);

    // ---- WebRTC 直連：只把影像軌交給第二個 <video>；輸入留在 WebSocket，聲音走 audio DataChannel ----

    function videoCounts(v) {
      if (v.getVideoPlaybackQuality) {
        var q = v.getVideoPlaybackQuality();
        return { dec: q.totalVideoFrames || 0, drop: q.droppedVideoFrames || 0 };
      }
      return { dec: v.webkitDecodedFrameCount || v.mozDecodedFrames || 0, drop: v.webkitDroppedFrameCount || v.mozDroppedFrames || 0 };
    }
    function rtcCounts() {
      var q = videoCounts(rtcVideo);
      if (q.dec > 0 || q.drop > 0) { rtc.decMode = 'video'; return q; }
      if (rtc.decMode !== 'video' && typeof rtc.stats.framesDecoded === 'number') {
        rtc.decMode = 'stats';
        return { dec: rtc.stats.framesDecoded, drop: typeof rtc.stats.framesDropped === 'number' ? rtc.stats.framesDropped : 0 };
      }
      return q;
    }
    function currentCounts() { return via === 'rtc' ? rtcCounts() : player.counts(); }

    function eachStat(report, fn) {
      if (!report) return;
      if (typeof report.forEach === 'function') { report.forEach(function (v, k) { fn(v, k); }); return; }
      for (var k in report) if (Object.prototype.hasOwnProperty.call(report, k)) fn(report[k], k);
    }

    function pollRtcStats(pc) {
      var done = false;
      var handle = function (report) {
        if (done || rtc.pc !== pc) return;
        done = true;
        var inb = null;
        eachStat(report, function (s) {
          if (!s || s.type !== 'inbound-rtp') return;
          var kind = s.kind || s.mediaType;
          if (kind === 'video' && !s.isRemote) inb = s;
        });
        if (inb) {
          rtc.stats = rtcStatFields(inb);
          rtc.painted = displayedFrames(rtcVideo); // 跟統計同一刻量，收到與顯示才對得起來（統計一秒才一次）
        }
      };
      var legacy = function () {
        try {
          pc.getStats(null, function (r) { handle(r); }, function () {});
          return;
        } catch (e1) { /* 換另一個簽名 */ }
        try { pc.getStats(function (r) { handle(r); }); } catch (e2) { /* 不支援 */ }
      };
      try {
        var p = pc.getStats();
        if (p && typeof p.then === 'function') { p.then(handle, function () {}); return; }
        if (p && typeof p === 'object') { handle(p); return; }
      } catch (e) { /* 需要回呼版 */ }
      legacy();
    }

    function sendEmptyAnswer(why) {
      rtc.refused = true;
      json({ t: 'answer', sdp: '' });
      if (why) note('compat rtc refuse ' + why);
      if (!canMse) directFailed(why === 'no h264' ? 'codec' : 'connect', why);
    }

    function addCandidate(pc, gen, c) {
      if (rtc.pc !== pc || gen !== rtc.gen) return;
      var init = c;
      if (window.RTCIceCandidate) {
        try { init = new window.RTCIceCandidate(c); } catch (x) { init = c; }
      }
      try {
        var p = pc.addIceCandidate(init);
        if (p && p.catch) p.catch(function () {});
        else if (p === undefined && pc.addIceCandidate.length >= 2) {
          try { pc.addIceCandidate(init, function () {}, function () {}); } catch (x2) { /* 舊瀏覽器 */ }
        }
      } catch (e) {
        // 舊的實作只收 (candidate, success, failure)：改用回呼版再送一次
        try {
          var q = pc.addIceCandidate(init, function () {}, function () {});
          if (q && q.catch) q.catch(function () {});
        } catch (e2) { /* 候選不合就略過，再等其他候選 */ }
      }
    }

    function handleIce(m) {
      if (rtc.refused || !m || !m.c) return;
      var c = { candidate: m.c, sdpMid: m.mid || '0' };
      if (!rtc.pc) { if (rtc.pendingIce.length < 64) rtc.pendingIce.push(c); return; }
      if (rtc.pc.remoteDescription) addCandidate(rtc.pc, rtc.gen, c);
      else if (rtc.pendingIce.length < 64) rtc.pendingIce.push(c);
    }

    function attachRtcTrack(track, pc, gen, fallbackStream) {
      if (rtc.pc !== pc || gen !== rtc.gen) return;
      // WebRTC 的畫面要先看得到、讓瀏覽器真的解碼，兩次檢查都前進才交換；不能先 display:none 停掉
      setClass(rtcVideo, 'live', true);
      var ms;
      try {
        ms = new window.MediaStream();
        ms.addTrack(track);
      } catch (e) {
        // 舊 Safari 可能沒有 MediaStream 建構子：改用 ontrack 事件帶的 stream，再不行才退回 track
        ms = fallbackStream || track;
      }
      rtc.stream = ms;
      rtc.track = track;
      try {
        if (!videoStreamMode(rtcVideo)) throw new Error('srcObject');
        setVideoStream(rtcVideo, ms);
      } catch (e2) {
        closeRtc('srcObject');
        sendEmptyAnswer('srcObject');
        return;
      }
      rtc.attached = true;
      rtc.attachAt = now();
      rtc.good = 0;
      rtc.prevTime = null;
      rtc.statsAt = 0;
      rtc.lastTime = rtcVideo.currentTime || 0;
      rtc.progressAt = now();
      if (!canMse) { // 沒有 MSE 的那一層是空的，直連畫面要先露出來
        setClass(rtcVideo, 'front', true);
        setClass(video, 'back', true);
      }
      try {
        var playRtc = rtcVideo.play();
        if (playRtc && playRtc.catch) playRtc.catch(function (err) { if (playRefused(err) && (rtc.active || !canMse)) showBlocked(); });
      } catch (e3) { /* 還沒開始 */ }
      track.onended = function () { if (rtc.track === track) onRtcDead('track ended'); };
    }

    function handleOffer(sdp) {
      // 還沒有舊 pc 時，先收到的 ICE 候選是這個 offer 的（rtc.js 的 offer 前候選）
      var carriedIce = rtc.pc ? [] : rtc.pendingIce;
      if (rtc.active) {
        if (canMse) toWs('new offer', false);
        else closeRtc('new offer');
      } else closeRtc('new offer');
      resetAudioState();
      rtcOnGateway = false;
      if (rtc.refused) {
        json({ t: 'answer', sdp: '' });
        if (!canMse) directFailed('connect', 'refused');
        return;
      }
      if (!canRtc) { sendEmptyAnswer('no rtc'); return; }
      var dataOnly = canMse && offerDataOnly(sdp);
      if (!dataOnly && !offerHasH264(sdp)) { sendEmptyAnswer('no h264'); return; }
      var pc;
      try {
        pc = new window.RTCPeerConnection({ iceServers: ICE_SERVERS, bundlePolicy: 'max-bundle' });
      } catch (e) {
        sendEmptyAnswer('create');
        return;
      }
      rtc.pc = pc;
      syncRtcTimer();
      var gen = ++rtc.gen;
      rtc.audioOnly = dataOnly;
      rtc.pendingIce = carriedIce;
      rtc.attached = false;
      rtc.attachAt = 0;
      rtc.good = 0;
      rtc.prevTime = null;
      rtc.stats = {};
      rtc.decMode = '';
      pc.onicecandidate = function (e) {
        if (rtc.pc !== pc || gen !== rtc.gen) return;
        if (e.candidate && e.candidate.candidate) json({ t: 'ice', c: e.candidate.candidate, mid: e.candidate.sdpMid || '0' });
      };
      pc.ontrack = function (e) {
        if (rtc.pc !== pc || gen !== rtc.gen) return;
        if (rtc.audioOnly) return; // 只有 DataChannel 聲音：影像留在 WebSocket 的 MSE
        if (!e.track || e.track.kind !== 'video') return;
        attachRtcTrack(e.track, pc, gen, e.streams && e.streams.length ? e.streams[0] : null);
      };
      pc.ondatachannel = function (e) {
        if (rtc.pc !== pc || gen !== rtc.gen) return;
        var ch = e.channel;
        if (!ch) return;
        if (ch.label === 'audio') bindAudioChannel(ch, pc, gen);
        else if (ch.label === 'video') bindVideoChannel(ch, pc, gen);
      };
      var onState = function () {
        if (rtc.pc !== pc || gen !== rtc.gen) return;
        checkPcState(pc, 'state');
      };
      pc.onconnectionstatechange = onState;
      pc.oniceconnectionstatechange = onState;
      var fail = function (why) {
        if (rtc.pc !== pc || gen !== rtc.gen) return;
        note('compat rtc answer failed ' + why);
        closeRtc('answer failed');
        rtc.refused = true;
        json({ t: 'answer', sdp: '' });
        if (!canMse) directFailed(why === 'no h264 answer' ? 'codec' : 'connect', why);
      };
      var makeDesc = function (type, s) {
        if (window.RTCSessionDescription) return new window.RTCSessionDescription({ type: type, sdp: s });
        return { type: type, sdp: s };
      };
      try {
        var p = pc.setRemoteDescription(makeDesc('offer', sdp));
        if (!p || typeof p.then !== 'function') { fail('no promise'); return; }
        p.then(function () {
          if (rtc.pc !== pc || gen !== rtc.gen) return null;
          var pending = rtc.pendingIce.splice(0);
          for (var i = 0; i < pending.length; i++) addCandidate(pc, gen, pending[i]);
          return pc.createAnswer();
        }).then(function (answer) {
          if (rtc.pc !== pc || gen !== rtc.gen || !answer) return null;
          return pc.setLocalDescription(answer);
        }).then(function () {
          if (rtc.pc !== pc || gen !== rtc.gen) return;
          try {
            var local = pc.localDescription && pc.localDescription.sdp;
            if (rtc.audioOnly) {
              // 影像也走 DataChannel 是另外的開關（預設關）：只有設定打開、這一場還沒有退回過才帶 videoDc
              rtc.videoDc = videoDcUsable(settings.videoDc, videoDcDead, canMse, rtcChannelCanUse(pc));
              if (rtc.videoDc) videoTracker.begin(now());
              var ans = { t: 'answer', sdp: local, audioOnly: true };
              if (rtc.videoDc) ans.videoDc = true;
              json(ans);
              return;
            }
            if (answerHasH264(local)) {
              json({ t: 'answer', sdp: local });
              return;
            }
            // 這個瀏覽器的 WebRTC 不收 H.264：請閘道重提一個只有 DataChannel 的來送聲音，影像照舊走 WebSocket＋MSE。
            // 直接拒絕影像那一段在 Firefox 98 連不起來。舊閘道不認得 audioOnly，會當成拒絕，頁面就留在 WebSocket 的聲音。
            if (audioOnlyUsable(canMse, rtcChannelCanUse(pc))) {
              closeRtc();
              json({ t: 'answer', sdp: '', audioOnly: true });
              return;
            }
            if (canMse) note('compat audio via=ws why=no-datachannel');
            fail('no h264 answer');
          } catch (e) { fail('no local'); }
        }, function (e) { fail(e && e.name || 'error'); });
      } catch (e) {
        fail(e && e.name || 'throw');
      }
    }

    function closeRtc() {
      var pc = rtc.pc;
      var ach = rtc.audioCh;
      if (ach) {
        try {
          ach.onopen = ach.onmessage = ach.onclose = ach.onerror = null;
          ach.close();
        } catch (e) { /* 已經關了 */ }
      }
      var vch = rtc.videoCh;
      if (vch) {
        try {
          vch.onopen = vch.onmessage = vch.onclose = vch.onerror = null;
          vch.close();
        } catch (e2) { /* 已經關了 */ }
      }
      if (pc) {
        rtc.gen++;
        rtc.pc = null;
        try {
          pc.onicecandidate = pc.ontrack = pc.ondatachannel = pc.onconnectionstatechange = pc.oniceconnectionstatechange = null;
        } catch (e) { /* 舊瀏覽器 */ }
        try { pc.close(); } catch (e) { /* 已經關了 */ }
      }
      rtc.active = false;
      rtc.attached = false;
      rtc.attachAt = 0;
      resetAudioState();
      if (rtc.track) rtc.track.onended = null;
      rtc.track = null;
      rtc.stream = null;
      rtc.pendingIce = [];
      rtc.early = [];
      clearTimeout(rtc.earlyTimer);
      rtc.earlyTimer = 0;
      rtc.stats = {};
      rtc.decMode = '';
      rtc.good = 0;
      rtc.prevTime = null;
      try {
        rtcVideo.pause();
        setVideoStream(rtcVideo, null);
        rtcVideo.removeAttribute('src');
        rtcVideo.load();
      } catch (e) { /* 還沒開始 */ }
      setClass(rtcVideo, 'front', false);
      setClass(rtcVideo, 'live', false);
      setClass(video, 'back', false);
      syncRtcTimer();
    }

    function sendFeedback() {
      if (!ws || ws.readyState !== 1) return;
      if (!fbActive && !player.ack && via !== 'rtc') return;
      fbActive = true;
      var c;
      if (rtcOnGateway && via !== 'rtc') c = { dec: 0, drop: 0 }; // 閘道還以為直連在送：回報沒解出東西，讓它儘快退回來
      else c = currentCounts();
      var step = countStep(last, c);
      var dDec = step.dec;
      var dDrop = step.drop;
      if (via === 'ws' && !rtcOnGateway) {
        var win = dropWindow({ frames: mseFrames, dropped: mseDropped }, step, !fitWarmUntil || now() < fitWarmUntil);
        mseFrames = win.frames;
        mseDropped = win.dropped;
      }
      var msg = { t: 'fb', via: via };
      if (via === 'ws' && player.ack) { msg.frame = player.ack.frame; msg.at = player.ack.at; }
      msg.dec = dDec;
      msg.drop = dDrop;
      msg.q = via === 'ws' ? player.queue.length : 0;
      msg.loss = 0;
      msg.rtt = Math.round(rtt);
      msg.jb = via === 'rtc' && typeof rtc.stats.jb === 'number' ? rtc.stats.jb : 0;
      if (document.hidden) msg.hid = true;
      json(msg);
      last = c;
      checkFpsLower(now());
    }

    function resetFitWindow() {
      fitWarmUntil = 0;
      fitState = null;
      fitSeenAt = 0;
      fitRate = null;
      fitHealthy = false;
    }
    function noteLowered() {
      if (!fitLowered) fitTries = fitFailed(fitTries, Date.now());
      fitLowered = true;
      storeFit(via, false, true);
    }
    function streamBottom() { return streamFps <= 20 && !nextHeight(streamH); }
    /** fresh＝剛降下來，重新算；否則等級沒變就沿用上一筆 */
    function storeFit(viaName, climb, fresh) {
      var at = Date.now();
      var prev = null;
      if (!fresh) { try { prev = parseFit(localStorage.getItem(fitKey(viaName)), at); } catch (e) { /* 讀不到就重新算 */ } }
      var rec = makeFit(streamH, streamFps, at, climb ? FIT_CLIMB_MS : 0, fitTries, prev);
      try { localStorage.setItem(fitKey(viaName), JSON.stringify(rec)); } catch (e) { /* 不能存就每次重來 */ }
    }
    function lowerSampleText(sample, from, kind) {
      var s = sample || {};
      var recv = typeof s.recv === 'number' && isFinite(s.recv) ? Math.round(s.recv) : 0;
      var painted = typeof s.shown === 'number' && isFinite(s.shown) ? Math.round(s.shown) : 0;
      var drop = typeof s.drop === 'number' && isFinite(s.drop) ? Math.round(s.drop) : Math.max(0, recv - painted);
      var text = ' recv=' + recv + ' shown=' + painted + ' drop=' + drop;
      if (typeof s.fps === 'number' && isFinite(s.fps)) text += ' shownFps=' + Math.round(s.fps);
      return text + (kind === 'size' ? ' from=' + from + 'p' : ' from=' + from);
    }
    function fitWindowSample() {
      if (fitState && fitState.ms > 0) {
        return { recv: fitState.wRecv, shown: fitState.wShown, drop: fitState.wRecv - fitState.wShown,
          ms: fitState.ms, fps: Math.round(fitState.wShown * 1000 / fitState.ms) };
      }
      if (via === 'ws') {
        var painted = Math.max(0, mseFrames - mseDropped);
        return { recv: mseFrames, shown: painted, drop: mseDropped, ms: 0, fps: null };
      }
      return { recv: 0, shown: 0, drop: 0, ms: 0, fps: null };
    }

    function checkFpsLower(at) {
      var gap = fitSeenAt ? at - fitSeenAt : 0;
      if (fitReset(document.hidden, gap)) {
        resetFitWindow();
        stableMs = 0;
        stableAt = 0;
        climbSaved = false;
        if (document.hidden) return;
      }
      fitSeenAt = at;
      var pathOk = via === 'rtc' || (via === 'ws' && !rtcOnGateway);
      // WebRTC 已接通、還沒接手時先不降 MSE：跳轉或開場的短暫落後不算，接手後由直連那條重新量；一直沒接手就照常判斷
      if (!pathOk || (via === 'ws' && rtc.attached && !rtc.active && at - rtc.attachAt < RTC_WAIT_FIT_MS)) {
        fitState = null;
        fitHealthy = false;
        return;
      }
      var recv = null;
      var shownN = null;
      if (via === 'rtc') {
        var rc = rtcFitCounts(rtc.stats, rtc.painted);
        if (rc) { recv = rc.recv; shownN = rc.shown; }
      } else if (player.started && !player.waitKey) {
        var d = displayedFrames(shown);
        if (typeof d === 'number') { recv = player.recv; shownN = d; }
      }
      if (!fitWarmUntil && (recv !== null || (via === 'ws' && player.started))) fitWarmUntil = at + FIT_WARM_MS;
      var warming = !fitWarmUntil || at < fitWarmUntil;
      if (warming) player.jumps = [];
      if (at < fitWarmUntil) { recv = null; fitState = null; fitRate = null; }
      var step = fitStep(fitState, at, recv, shownN);
      fitState = step.state;
      if (step.rate !== null) fitRate = step.rate;
      fitHealthy = !!(recv !== null && step.state && step.state.ms === 0);
      if (step.lower) {
        stableMs = 0;
        stableAt = 0;
        climbSaved = false;
        if (!streamBottom()) lowerQuality('slow', step.lower);
        return;
      }
      if (via === 'ws' && !rtcOnGateway && !warming) {
        var why = fpsLowerReason(streamFps, player.jumps, at, mseFrames, mseDropped);
        if (why) {
          if (!streamBottom()) {
            var sample = fitWindowSample();
            stableMs = 0;
            stableAt = 0;
            climbSaved = false;
            lowerQuality(why, sample);
          }
          return;
        }
      }
      var dt = stableAt ? at - stableAt : 0;
      stableAt = at;
      // 真的以接近要求的張數在播才算穩定；畫面靜止或偶爾一次抖動不加時間，也不歸零
      if (fitHealthy && fitRate >= streamFps * 0.5 && dt > 0 && dt <= RTC_AWAY_MS) stableMs += dt;
      if (stableMs >= FIT_CLIMB_MS && !climbSaved) {
        climbSaved = true;
        if (streamH === settings.h && streamFps === fitTopFps) fitTries = { fails: 0, retryAt: 0 };
        storeFit(via, true);
      }
    }

    function restartStream() {
      if (via === 'rtc') toWs('lower', false);
      closeRtc();
      rtcOnGateway = false;
      player.waitKey = true;
      player.renew = true;
      player.started = false;
      player.frame = undefined;
      player.ack = null;
      player.jumps = [];
      player.firstPacketAt = 0;
      player.rescued = false;
      player.seekAt = 0;
      videoSeenFrame = null;
      videoDcSeenFrame = null;
      last = player.counts();
      mseFrames = 0;
      mseDropped = 0;
      resetFitWindow();
      stableMs = 0;
      stableAt = 0;
      climbSaved = false;
      if (player.config) player.config.fps = streamFps;
      player.syncFps();
      syncStallBottom();
      sendStart();
    }

    function lowerQuality(why, sample) {
      var next = lowerLevel(streamH, streamFps);
      if (!next) { syncStallBottom(); return false; }
      var oldFps = streamFps;
      var oldH = streamH;
      if (next.h === oldH && oldH >= 2160 && oldFps > 30 && next.fps <= 30) probe4kMarkFailed();
      if (next.h !== oldH) {
        streamH = next.h;
        streamW = Math.round(streamH * 16 / 9);
        streamFps = next.fps;
        note('compat size ' + next.h + 'p ' + why + lowerSampleText(sample, oldH, 'size')
          + (next.fps !== oldFps ? ' fps=' + next.fps + ' fromFps=' + oldFps : ''));
      } else if (next.fps !== oldFps) {
        streamFps = next.fps;
        note('compat fps ' + next.fps + ' ' + why + lowerSampleText(sample, oldFps, 'fps'));
      }
      stableMs = 0;
      stableAt = 0;
      climbSaved = false;
      noteLowered();
      restartStream();
      return true;
    }

    function syncStallBottom() {
      player.stallBottom = streamBottom();
    }

    function promoteRtc() {
      if (rtc.active || !rtc.attached) return;
      rtc.active = true;
      rtcOnGateway = true;
      via = 'rtc';
      shown = rtcVideo;
      input.video = rtcVideo;
      setClass(rtcVideo, 'front', true);
      setClass(video, 'back', true);
      if (stream) { stream.via = 'rtc'; stream.video = rtcVideo; }
      seenPicture = true;
      if (!canMse || (directFallback && !player.started)) { // 沒有 MSE，或由直連退回的 MSE 還沒出第一張畫面就又被直連接手
        clearTimeout(pictureTimer);
        pictureTimer = 0;
        setCover(false);
        input.setLive(true);
        surface.focus();
        wake();
      }
      rtc.lastTime = rtcVideo.currentTime || 0;
      rtc.progressAt = rtc.activeAt = now();
      player.unload();
      last = rtcCounts();
      resetFitWindow();
      stableMs = 0;
      stableAt = 0;
      climbSaved = false;
      note('compat via rtc');
      logFirst('rtc');
      sendFeedback();
    }

    function toWs(why, needKey) {
      var was = rtc.active;
      var keepGateway = !!needKey && rtcOnGateway;
      closeRtc();
      rtcOnGateway = keepGateway;
      setClass(video, 'back', false);
      via = 'ws';
      shown = video;
      input.video = video;
      if (stream) { stream.via = 'ws'; stream.video = video; }
      if (was) {
        player.unload();
        note('compat back to ws ' + why);
      }
      player.waitKey = true;
      player.renew = true;
      player.started = false;
      player.frame = undefined;
      player.ack = null;
      player.firstPacketAt = 0;
      player.rescued = false;
      player.seekAt = 0;
      videoSeenFrame = null;
      videoDcSeenFrame = null;
      last = player.counts();
      resetFitWindow();
      stableMs = 0;
      stableAt = 0;
      climbSaved = false;
      player.setChase(canMse); // 退回 MSE 要恢復追趕；直連專用（沒有 MSE）不排
      if (needKey) askKey();
      if (was && needKey) sendFeedback();
    }

    function gatewayStillSending(at) {
      return !!(ws && ws.readyState === 1 && lastStats && lastStats.via === 'rtc' && at - lastStatsAt < 3500);
    }

    function checkPcState(pc, where) {
      if (rtc.pc !== pc) return;
      var cs = pc.connectionState;
      var ics = pc.iceConnectionState;
      var bad = cs === 'failed' || cs === 'closed' ? cs : ics === 'failed' || ics === 'closed' ? ics : '';
      if (bad) onRtcDead(where + ' ' + bad);
    }

    function onRtcDead(why) {
      if (!rtc.pc) return;
      if (rtc.audioOnly) {
        if (rtc.videoDc) videoFallback('pc-failed');
        if (!rtc.audioFallback) audioFallback('pc-failed ' + why);
        closeRtc();
        return;
      }
      var act = rtcFailureAction(canMse, rtc.active);
      if (act === 'ws') toWs(why, true);
      else if (act === 'close') closeRtc();
      else directFailed(rtc.active ? 'lost' : 'connect', why);
    }

    function rtcCheck() {
      var at = now();
      var pc = rtc.pc;
      if (!pc) return;
      checkPcState(pc, 'poll');
      pc = rtc.pc;
      if (!pc) return;
      var away = rtcAway(document.hidden, rtc.checkAt ? at - rtc.checkAt : 0);
      rtc.checkAt = at;
      if (away) {
        rtc.attachAt = rtc.progressAt = rtc.audioAt = at;
        rtc.good = 0;
        rtc.prevTime = null;
        videoTracker.pause(at);
      }
      if (rtc.audioOnly && !rtc.audioFallback && !document.hidden) {
        var ach = rtc.audioCh;
        if (ach && (ach.readyState === 'closed' || ach.readyState === 'closing')) {
          audioFallback('dc-closed');
          closeRtc();
          return;
        }
        var verdict = audioDcVerdict(rtc.audioChOpen, at - rtc.audioAt, rtc.audioDcSent, rtc.audioWs);
        if (verdict === 'ask' && ws && ws.readyState === 1) {
          rtc.audioDcSent = false; // DataChannel 再收到聲音時會重新請閘道只送那一條
          rtc.audioWs = 0;
          json({ t: 'audio', f: 'both' });
        } else if (verdict === 'dead' && audioFallback('dc-timeout')) {
          closeRtc();
          return;
        }
      }
      if (rtc.audioOnly && rtc.videoDc && !videoDcDead && !document.hidden) {
        var vch = rtc.videoCh;
        if (vch && (vch.readyState === 'closed' || vch.readyState === 'closing')) {
          rtc.videoChOpen = false;
          videoFallback('dc-closed');
        } else {
          pumpVideoDc();
          if (videoTracker.check(at) === 'dead') videoFallback(videoTracker.openedAt === null ? 'no-channel' : 'dc-timeout');
        }
      }
      if (at - rtc.statsAt >= RTC_STATS_MS) {
        rtc.statsAt = at;
        pollRtcStats(pc);
      }
      if (rtc.attached && rtcVideo.paused) {
        try {
          var pr = rtcVideo.play();
          if (pr && pr.catch) pr.catch(function (err) { if ((rtc.active || !canMse) && playRefused(err)) showBlocked(); });
        } catch (e) {
          if ((rtc.active || !canMse) && playRefused(e)) showBlocked();
        }
      }
      if (!canMse && !tapCover.hidden) rtc.attachAt = at; // 在等使用者點「開始」，不算沒有畫面
      if (rtc.attached && !document.hidden) {
        if (rtcPictureMissing(true, at - rtc.attachAt, rtcPictures(rtcVideo, rtc.stats), rtc.good, canMse ? RTC_NO_PICTURE_MS : RTC_ONLY_PICTURE_MS)) {
          if (!canMse) { directFailed('no_video', 'no picture'); return; }
          if (rtc.active) { toWs('no picture', true); return; }
          rtc.refused = true;
          note('compat rtc no picture');
          closeRtc();
          return;
        }
      }
      if (rtc.attached && !rtc.active) {
        var t = rtcVideo.currentTime;
        if (!document.hidden && rtcVideo.videoWidth > 0 && rtcVideo.readyState >= 2 && rtcPictures(rtcVideo, rtc.stats) !== 0 && rtcAdvancing(rtc.prevTime, t)) rtc.good++;
        else rtc.good = 0;
        rtc.prevTime = t;
        if (rtc.good >= RTC_PROMOTE_TICKS) promoteRtc();
      } else if (rtc.active && rtc.pc) {
        var nt = rtcVideo.currentTime;
        if (Math.abs(nt - rtc.lastTime) > 0.001) {
          rtc.lastTime = nt;
          rtc.progressAt = at;
          if (lostAt && !canMse && at - rtc.activeAt >= RTC_ONLY_GOOD_MS) { attempt = 0; lostAt = 0; }
        }
        if (!document.hidden && at - rtc.progressAt >= (canMse ? RTC_FREEZE_MS : RTC_ONLY_FREEZE_MS) && gatewayStillSending(at)) {
          if (!canMse) { directFailed('lost', 'stalled'); return; }
          toWs('stalled', true);
        }
      }
    }

    function startRtc() {
      if (rtc.ready || ended) return;
      rtc.ready = true;
      clearTimeout(rtc.earlyTimer);
      rtc.earlyTimer = 0;
      var list = rtc.early.splice(0);
      for (var i = 0; i < list.length; i++) {
        if (list[i].t === 'offer') handleOffer(list[i].sdp);
        else if (list[i].t === 'ice') handleIce(list[i]);
      }
    }

    function sendStart() {
      if (!ws || ws.readyState !== 1) return;
      var w = streamW;
      var h = streamH;
      var fps = streamFps;
      var kbps = Math.round(clamp((w * h * Math.min(60, fps * 1.3) * 0.1) / 1000, 6000, 20000)); // 同 settings.js 的 autoLimit
      ws.send(JSON.stringify({ t: 'start', app: app.id, w: w, h: h, fps: fps, kbps: kbps, direct: kbps, auto: true, from: 0, fromDirect: 0, motion: false,
        codecs: ['h264'], transport: canRtc ? 'auto' : 'ws', takeover: !!takeover, role: 'view' }));
      if (!startAt) startAt = now();
      takeover = false; // 按一次只算一次，自動重連不可以搶走後來才開始用的人
      ws.send(JSON.stringify({ t: 'audio', f: 'adpcm' }));
    }

    function connect() {
      clearTimeout(retry);
      var s;
      try {
        s = new WebSocket(location.origin.replace(/^http/, 'ws') + location.pathname.replace(/[^/]*$/, '') + 'api/ws');
      } catch (e) {
        lost('refused');
        return;
      }
      ws = s;
      s.binaryType = 'arraybuffer';
      lastRx = now();
      ping.at = 0;
      s.onopen = function () {
        if (s !== ws) return;
        lastRx = now();
        sendStart();
        // 沒有 MSE 時 WebSocket 通了不代表有畫面：要等直連真的動了一陣子才重新算，否則會一直重連、永遠不結束
        if (canMse) { attempt = 0; lostAt = 0; }
        notes.splice(0).forEach(function (e) { json({ t: 'log', e: e }); });
        awaitPicture();
      };
      s.onmessage = function (e) {
        if (s !== ws) return;
        lastRx = now();
        if (typeof e.data === 'string') { message(JSON.parse(e.data)); return; }
        var u = new Uint8Array(e.data);
        var type = u.length ? u[0] : 0;
        if (type === 1) {
          if (canMse && !keyAt) keyAt = now();
          if (via === 'ws' && u.length > 16) {
            var wf = (u[4] | (u[5] << 8) | (u[6] << 16) | (u[7] << 24)) >>> 0;
            if (rtc.videoDc && !videoDcDead) {
              videoTracker.ws(wf);
              videoReassembler.expect(wf, now());
            }
            deliverVideo(u, wf, (u[1] & 1) !== 0, false);
          } else if (via === 'ws') player.packet(e.data, u);
        }
        else if (type === 4) {
          rtc.audioWs++;
          sound.packet(e.data);
        }
      };
      s.onclose = function (e) { if (s === ws) lost('closed ' + e.code); };
    }

    function lost(why) {
      drop();
      if (ended) return;
      note('compat link lost ' + why);
      lostAt = lostAt || now();
      if (now() - lostAt > LOST_MS) { finish(t('netError')); return; }
      clearTimeout(pictureTimer);
      toWs('link lost', false);
      rtc.ready = !canMse; // 沒有 MSE 就沒有第一張畫面可等，重連後收到 offer 直接建立
      rtc.early = [];
      clearTimeout(rtc.earlyTimer);
      rtc.earlyTimer = 0;
      covered(t('reconnecting'));
      retry = setTimeout(connect, BACKOFF[Math.min(attempt, BACKOFF.length - 1)]);
      attempt++;
    }

    function drop() {
      var s = ws;
      ws = null;
      if (!s) return;
      s.onopen = s.onmessage = s.onclose = null;
      try { s.close(); } catch (e) { /* 已經關了 */ }
    }

    function message(m) {
      switch (m.t) {
        case 'pong':
          if (m.id === ping.id && ping.at) { rtt = now() - ping.at; ping.at = 0; }
          break;
        case 'stage':
          if (cover.style.display !== 'none') {
            var label = t({ launching: 'stLaunching', connecting: 'stConnecting', streaming: 'stStreaming' }[m.s] || 'stConnecting');
            if (stage.textContent !== label) stage.textContent = label;
          }
          awaitPicture();
          if (player.started || rtc.active) clearTimeout(pictureTimer);
          break;
        case 'video':
          if (!videoAt) videoAt = now();
          player.setConfig(m);
          break;
        case 'fps': if (player.config) { player.config.fps = m.v; player.syncFps(); } break;
        case 'offer':
          if (!rtc.ready) {
            if (!canMse) {
              rtc.ready = true;
              handleOffer(m.sdp);
              break;
            }
            rtc.early = earlySignal(rtc.early, m);
            if (!rtc.earlyTimer) rtc.earlyTimer = setTimeout(function () { rtc.earlyTimer = 0; startRtc(); }, RTC_WAIT_MS);
          } else {
            handleOffer(m.sdp);
          }
          break;
        case 'ice':
          if (!rtc.ready) {
            rtc.early = earlySignal(rtc.early, m);
          } else {
            handleIce(m);
          }
          break;
        case 'rtcoff':
          rtcOnGateway = false;
          rtc.early = [];
          clearTimeout(rtc.earlyTimer);
          rtc.earlyTimer = 0;
          if (rtc.audioOnly) {
            if (rtc.videoDc) note('compat video via=ws why=rtcoff');
            if (!rtc.audioFallback) {
              rtc.audioVia = 'ws';
              note('compat audio via=ws why=' + (rtc.audioChOpen || rtc.audioGot ? 'rtcoff' : 'audio-only-rejected'));
            }
            closeRtc();
            break;
          }
          if (!canMse) {
            directFailed(rtc.active ? 'lost' : 'connect', 'rtcoff');
          } else if (rtc.active) toWs('rtcoff', true);
          else closeRtc();
          break;
        case 'stats':
          lastStats = m;
          lastStatsAt = now();
          if (rtc.videoDc && typeof m.vf === 'number' && isFinite(m.vf)) videoTracker.host(m.vf >>> 0);
          break;
        case 'end':
          if (m.code === 'busy') {
            ended = true;
            finish(null, false, true);
            if (window.confirm(m.owner ? t('endBusy', { owner: m.owner }) : t('endBusyAnon'))) play(app, true);
            else appsView();
          } else if (m.code === 'revoked') {
            finish(null, false, true);
            pairView(t('endRevoked'));
          } else {
            var why = m.msg && EN['err_' + m.msg] ? t('err_' + m.msg) : m.msg || '';
            finish(m.code === 'host' ? t('endHost') : m.code === 'replaced' ? t('endReplaced') : m.code === 'error' ? t('endError') + ' ' + why : '');
          }
          break;
      }
    }

    function sampleStats() {
      var d = via === 'rtc' ? rtcPictures(shown, rtc.stats) : displayedFrames(shown);
      if (d !== null) {
        if (sampleShown === shown && sampleDisp !== null && d >= sampleDisp) reportDisp += d - sampleDisp;
        sampleDisp = d;
        sampleShown = shown;
      } else {
        sampleDisp = null;
        sampleShown = shown;
      }
      var r = via === 'rtc' ? (typeof rtc.stats.framesDecoded === 'number' ? rtc.stats.framesDecoded : 0) : player.recv;
      if (sampleVia === via && r >= sampleRecv) reportRecv += r - sampleRecv;
      sampleRecv = r;
      sampleVia = via;
    }
    var tick = setInterval(function () {
      var n = now();
      if (lastTickAt && !document.hidden) {
        var stall = n - lastTickAt - TICK_MS;
        if (stall > busyMax) busyMax = stall;
      }
      lastTickAt = n;
      sampleStats();
      if (!ws) return;
      if (ws.readyState !== 1) {
        if (n - lastRx > CONNECT_MS) lost('timeout');
        return;
      }
      if (ping.at && lastRx < ping.at && n - ping.at > DEAD_MS) { lost('silent'); return; }
      if (!ping.at && n - ping.last > PING_MS) {
        ping.id = (ping.id + 1) & 0x7fffffff;
        ping.at = ping.last = n;
        json({ t: 'ping', id: ping.id });
      }
      sound.sync(via === 'rtc' ? 0 : (player.started ? player.lag : player.keep) * 1000);
      sendFeedback();
    }, TICK_MS);
    var report = setInterval(function () {
      sampleStats();
      var at = now();
      var secs = Math.max(0.001, (at - reportAt) / 1000);
      var counts = input ? input.counts : { touch: 0, mouse: 0, key: 0 };
      var line = 'compat shown=' + shown.videoWidth + 'x' + shown.videoHeight + ' frames=' + last.dec + ' dropped=' + last.drop
        + ' lag=' + Math.round((player.lag || 0) * 1000) + ' keep=' + Math.round(player.keep * 1000)
        + ' floor=' + Math.round((player.keepFloor || 0) * 1000) + ' rate=' + (player.video ? player.video.playbackRate : 1)
        + ' via=' + (via === 'rtc' ? 'rtc' : 'mse')
        + ' fps=' + Math.round(reportDisp / secs) + ' recv=' + reportRecv + ' keys=' + (keyAsks - reportKeys)
        + ' q=' + player.queue.length + ' rtt=' + Math.round(rtt)
        + ' touch=' + (counts.touch - reportTouch) + ' mouse=' + (counts.mouse - reportMouse) + ' key=' + (counts.key - reportKey)
        + ' busy=' + Math.round(busyMax);
      if (via === 'rtc') {
        if (typeof rtc.stats.jb === 'number') line += ' jb=' + rtc.stats.jb;
        if (typeof rtc.stats.framesDropped === 'number') line += ' framesDropped=' + rtc.stats.framesDropped;
      }
      if (rtc.videoProven) {
        line += ' vvia=dc vlost=' + videoLost + ' vresent=' + videoResent + ' vlate=' + videoLate;
      }
      var as = sound.stats();
      line += ' avia=' + (rtc.audioVia === 'rtc' ? 'rtc' : 'ws')
        + ' alost=' + (typeof sound.lost === 'function' ? sound.lost() : 0);
      line += ' audio=' + Math.round(as.audio) + ' atarget=' + Math.round(as.target)
        + ' underruns=' + as.underruns + ' agap=' + Math.round(as.gap)
        + ' arate=' + Math.round(as.rate) + ' aover=' + Math.round(as.over);
      note(line);
      reportAt = at;
      reportDisp = 0;
      reportRecv = 0;
      reportKeys = keyAsks;
      reportTouch = counts.touch;
      reportMouse = counts.mouse;
      reportKey = counts.key;
      busyMax = 0;
      videoLost = 0;
      videoResent = 0;
      videoLate = 0;
    }, 30000);

    /** text＝要告訴使用者的原因；quiet＝呼叫的人自己接著換畫面 */
    function finish(text, quit, quiet) {
      if (!stream) return;
      stream = null;
      ended = true;
      if (seenPicture) storeFit(via, stableMs >= FIT_CLIMB_MS);
      clearInterval(tick);
      if (rtcTimer) { clearInterval(rtcTimer); rtcTimer = 0; }
      clearInterval(report);
      clearTimeout(retry);
      clearTimeout(pictureTimer);
      clearTimeout(toolsTimer);
      clearTimeout(rtc.earlyTimer);
      document.removeEventListener('visibilitychange', onVisible);
      window.removeEventListener('popstate', onBack);
      input.close();
      json({ t: 'stop', quit: !!quit });
      drop();
      closeRtc();
      player.close();
      sound.close();
      try { pointerLockExit(document); } catch (e) { /* 沒有鎖 */ }
      if (full()) toggleFull();
      document.body.classList.remove('streaming');
      if (!quiet) appsView(text);
    }
    var onBack = function () { finish(); };
    history.pushState({ stream: true }, '');
    window.addEventListener('popstate', onBack);

    stream = { finish: finish, player: player, sound: sound, via: via, video: shown, rtc: rtc, tools: tools, leaveTools: leaveTools };
    var major = /(Firefox|Chrome|Version)\/(\d+)/.exec(navigator.userAgent) || ['', 'other', '0'];
    note('compat ' + major[1] + ' ' + major[2] + ' view=' + window.innerWidth + 'x' + window.innerHeight + ' ' + settings.h + 'p' + settings.fps + ' hz=' + hz + ' ask=' + streamFps + ' start=' + streamH + 'p' + streamFps);
    connect();
    window.vipleCompat = stream; // 只給測試看狀態
  }

  window.vipleCompatRules = {
    soundHold: soundHold, decoderStuck: decoderStuck, stuckTarget: stuckTarget, nextFloorWait: nextFloorWait, lateBurst: lateBurst, seekReady: seekReady, seekState: seekState, chaseRate: chaseRate, countStep: countStep, dropWindow: dropWindow,
    compatDefaultHeight: compatDefaultHeight,
    shouldJump: shouldJump, trimJumps: trimJumps, fpsLowerReason: fpsLowerReason, fpsBehind: fpsBehind, fitStep: fitStep, rtcFitCounts: rtcFitCounts,
    raiseKeep: raiseKeep, keepMin: keepMin, keepMax: keepMax,
    raiseKeepFloor: raiseKeepFloor, relaxKeepFloor: relaxKeepFloor, firstFrameRescue: firstFrameRescue,
    fitReset: fitReset, nextFps: nextFps, nextFpsUp: nextFpsUp, nextHeightUp: nextHeightUp, climbLevel: climbLevel, lowerLevel: lowerLevel,
    capFps: capFps, probe4kVerdict: probe4kVerdict, probe4kStatus: probe4kStatus, setProbe4kAllowed: setProbe4kAllowed,
    fitKey: fitKey, fitValid: fitValid, parseFit: parseFit, pickFit: pickFit, makeFit: makeFit, fitFailed: fitFailed, planStart: planStart,
    screenHz: screenHz, fpsForScreen: fpsForScreen, nextHeight: nextHeight,
    mseSupported: mseSupported, mseProbe: mseProbe, mseSpsSupported: mseSpsSupported,
    firstPicture: firstPicture, stallAction: stallAction, showStalled: showStalled, stallKind: stallKind, recvDense: recvDense,
    arrivalsSince: arrivalsSince, arrivalRate: arrivalRate, sparseLive: sparseLive, frameDurationUs: frameDurationUs, shouldJumpLive: shouldJumpLive,
    jumpTarget: jumpTarget, keepStable: keepStable, displayedFrames: displayedFrames,
    rtcCanUse: rtcCanUse, rtcVideoCanUse: rtcVideoCanUse, videoStreamMode: videoStreamMode, setVideoStream: setVideoStream,
    playbackMode: playbackMode, playbackChoice: playbackChoice, rtcFailureAction: rtcFailureAction, directMseFallback: directMseFallback, rtcFailText: rtcFailText,
    offerHasH264: offerHasH264, answerHasH264: answerHasH264, rtcStatFields: rtcStatFields, rtcAdvancing: rtcAdvancing,
    rtcPictureMissing: rtcPictureMissing, rtcPictures: rtcPictures, rtcAway: rtcAway,
    earlySignal: earlySignal,
    moveDelay: moveDelay, padPollDelay: padPollDelay, chaseDelay: chaseDelay, rtcCheckDelay: rtcCheckDelay,
    padDragStart: padDragStart, padClickButton: padClickButton, padClickOk: padClickOk, padSlopSkip: padSlopSkip,
    padGain: padGain, padWheelStep: padWheelStep,
    audioResumable: audioResumable, audioOnlyUsable: audioOnlyUsable, offerDataOnly: offerDataOnly, rtcChannelCanUse: rtcChannelCanUse,
    audioPacketValid: audioPacketValid, audioDcStalled: audioDcStalled, audioDcVerdict: audioDcVerdict,
    frameDiff32: frameDiff32, videoResendInterval: videoResendInterval, videoDcSetting: videoDcSetting, videoDcUsable: videoDcUsable,
    videoDcDeliverable: videoDcDeliverable, parseVideoDcPacket: parseVideoDcPacket,
    VideoDcReassembler: VideoDcReassembler, VideoDcTracker: VideoDcTracker,
    normalize: normalizeFilterText, normalizeFilterText: normalizeFilterText, appKind: filterKind,
    isHidden: filterHidden, hasPlayData: filterHasPlayData, matchesTab: filterMatchesTab, matchesQuery: filterMatchesQuery,
    matchesFields: filterMatchesFields, prepareApps: filterPrepareApps,
    matchesSearch: filterMatchesSearch, visibleTabs: filterVisibleTabs, tabsFor: filterVisibleTabs, filterApps: filterApps,
    filterBarVisible: filterBarVisible,
    isDesktopApp: isDesktopApp, pickDesktopApp: pickDesktopApp, desktopHomeChoice: desktopHomeChoice,
    padUiNeutral: padUiNeutral, padSnapshot: padSnapshot, padUiAction: padUiAction,
    isBackKey: isBackKey, playRefused: playRefused, pickText: pickText, tapStartText: tapStartText, parseStrings: parseStrings,
    fullscreenElement: fullscreenElement, fullscreenRequest: fullscreenRequest, fullscreenExit: fullscreenExit,
    pointerLockElement: pointerLockElement, pointerLockRequest: pointerLockRequest, pointerLockExit: pointerLockExit,
  };
  refreshProbe4k();
  if (window.addEventListener) window.addEventListener('pagehide', function () { cancelProbe4k(); });
  document.addEventListener('visibilitychange', function () {
    if (!document.hidden && !stream && appPage && settings.h === 2160 && settings.fps === 60) probe4k(function () {});
  });
  loading();
  loadText(boot);
})();
