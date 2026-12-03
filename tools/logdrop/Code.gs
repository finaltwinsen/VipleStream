/**
 * VipleStream logdrop：測試者按「上傳給開發者」時把報告存進部署者自己的 Google 雲端硬碟。
 *
 * 部署方式見同目錄 README.md。上傳不需要金鑰（網址本身會包進 app），所以這裡用次數、
 * 單筆大小與內容雜湊擋濫用；讀取一律要 Script Properties 裡的 READ_KEY。
 *
 * Apps Script 的網頁應用程式拿不到客戶端 IP（請求經 Google 前端轉進來，e 沒有遠端位址）。
 * 不用 X-Forwarded-For（那是代理填的，也可偽造）。身分改用 install_id（沒有就共用 anon）
 * 與 source。不把 IP 寫進檔案、不要求帳號。
 *
 * 配額（reserveUpload_，全部先檢查再一起加，失敗不計次）：
 *   一般報告：全體每分鐘 MAX_PER_MINUTE（20）、每小時 MAX_PER_HOUR（60）、每天 MAX_PER_DAY（300）。
 *   每個安裝每小時 MAX_PER_INSTALL_PER_HOUR（12）、每天 MAX_PER_INSTALL_PER_DAY（20）。
 *   每個已知 source 每小時 MAX_PER_SOURCE_PER_HOUR（40）、每天 MAX_PER_SOURCE_PER_DAY（200）。
 *   不在已知清單的 source 共用一桶，每小時 6、每天 20，避免亂換 source 字串放大配額。
 *   trigger=crash 不佔用上面的一般配額。異常報告自己計：全體每分鐘同樣 20、每小時 60、每天 1000；
 *   每個安裝每小時 15、每天 40；已知 source 每小時 40、每天 400；未知 source 仍是每小時 6、每天 20。
 *   安裝計數放在單一 Script Property（每天重置，最多追蹤 80 個 id，多出來的共用溢位桶）。
 *   CacheService 最長 6 小時，不夠當每日計數，所以每日不用它。
 *   配額不足回 rate_limit／daily_limit／global_limit／install_limit／source_limit，
 *   並帶 retry:true 與 hold:"next_launch"。新上傳端把這份留在 spool，這個行程不再重試，
 *   下次啟動再送。舊上傳端不認得 hold，仍依錯誤碼不是永久性而晚點再試。
 *
 * 內容 SHA-256（去掉 `# retry:` 行，所以補送註解不會變成另一份）在 CacheService 留 6 小時。
 * 同內容重送回原來的 code、duplicate:true，不寫第二個檔，也不再扣配額。
 *
 * 永久性錯誤（同一份重送也不會成功，上傳端應丟掉）：empty、too_large、bad_install_id、
 * bad_trigger、bad_version、bad_source、bad_payload、bad_request。
 * server_error 與上面的配額錯誤都不是永久性的。
 *
 * 代碼是 10 碼（字母表 31 字元，約 49 bit，由 UUID 的 SHA-256 抽出）。op=get 仍接受 4–12 碼，
 * 舊的 6 碼檔案讀得到。有效期就是 RETENTION_DAYS（預設 60）：purgeOld 把過期檔案丟進垃圾桶，
 * 之後 get 回 not_found。不在 get 另做一層過期，避免檔案還在時讀取端失敗。
 *
 * 全域每小時達到上限時拒收並寫執行紀錄（與 Q_ALERT），不擋 ping／list／get／delete。
 * 沒有 READ_KEY 的讀取與找不到代碼會另計次數，每小時滿 100 次記一筆告警，仍照原回應，不鎖讀取。
 *
 * 協定 v1（POST，Content-Type: application/json）：
 *   {
 *     "v": 1,
 *     "source": "android-glasses" | "server-windows" | "qt-windows" | ...（[a-z0-9-]，最多 32 字）,
 *     "app_version": "2.0.399",
 *     "device": "Pixel 5 / Android 15",           // 選填，最多 200 字
 *     "install_id": "K3M9PQ7T",                   // 選填，匿名安裝 ID（[A-Z0-9]，6–16 字）
 *     "trigger": "manual" | "glasses-diag" | "session-end" | "crash" | ...（選填，[a-z0-9-]，最多 32 字）,
 *     "note": "測試者自己寫的說明",                  // 選填，最多 2000 字
 *     "encoding": "text" | "gzip-base64",
 *     "payload": "<報告本文，或 gzip 後的 base64>"
 *   }
 * 回應（POST 會先 302 到 googleusercontent.com，client 照常跟隨轉址改用 GET 取回）：
 *   {"ok": true, "code": "K7Q2MX9ABC"}
 *   {"ok": true, "code": "K7Q2MX9ABC", "duplicate": true}
 *   {"ok": false, "error": "<原因>", "retry": true, "hold": "next_launch"}
 *
 * 讀取（GET）與保存期限的行為與先前相同，見 README.md。
 * PROTOCOL 維持 1：上傳的欄位沒有變。payload 裡客戶端自己加的 `# retry:` 註解收件端不解析，只在去重時略過。
 */

var SERVICE = 'viplestream-logdrop';
var PROTOCOL = 1;
// 單筆上限的依據（client 程式裡的常數，不是猜的）：
//   Qt kLogTailBytes、Sunshine kCurrentTailBytes、Android LOGCAT_LIMIT 都是 4 MiB
//   （session-end 是 512 KiB）。note ≤ 2000 字、device ≤ 200 字。檔頭（summary／exit／
//   streams／content-version／retry）是幾行。Android 會再把診斷報告本文接在 logcat 前面，
//   那是文字，不是第二份 4 MiB。
//   送出是 gzip 再 base64。完全壓不下去的 4 MiB 大約 4.00 MiB gzip、base64 後約 5.34 MiB。
//   再留約 1 MiB 明文（診斷報告與 JSON 外殼；2000 字 note 以 \uXXXX 估算 < 16 KiB）約再
//   1.4 MiB。合計約 6.7 MiB。上限取 8 MiB，比舊的 20 MiB 小，擋把 body 灌滿的濫用。
//   Qt 在 gzip 失敗時才改送 encoding=text；一般 ASCII log 仍低於 8 MiB。整份都是會被
//   JSON 跳脫成 6 倍的字元時可能超過，那種會回 too_large（永久性，client 丟掉）。
var MAX_REQUEST_BYTES = 8 * 1024 * 1024;
var MAX_TEXT_CHARS = 40 * 1024 * 1024;       // 解壓後的上限，避免壓縮炸彈塞滿雲端硬碟
var MAX_PER_MINUTE = 20;
var MAX_PER_HOUR = 60;
var MAX_PER_DAY = 300;
var MAX_PER_INSTALL_PER_HOUR = 12;
var MAX_PER_INSTALL_PER_DAY = 20;
var MAX_PER_SOURCE_PER_HOUR = 40;
var MAX_PER_SOURCE_PER_DAY = 200;
var MAX_UNKNOWN_SOURCE_PER_HOUR = 6;
var MAX_UNKNOWN_SOURCE_PER_DAY = 20;
var MAX_CRASH_PER_MINUTE = 20;
var MAX_CRASH_PER_HOUR = 60;
var MAX_CRASH_PER_DAY = 1000;
var MAX_CRASH_PER_INSTALL_PER_HOUR = 15;
var MAX_CRASH_PER_INSTALL_PER_DAY = 40;
var MAX_CRASH_PER_SOURCE_PER_HOUR = 40;
var MAX_CRASH_PER_SOURCE_PER_DAY = 400;
var MAX_TRACKED_INSTALLS = 80;
var DEDUP_SECONDS = 6 * 60 * 60;             // CacheService 上限就是 6 小時
var PROBE_ALERT_PER_HOUR = 100;
var CODE_LENGTH = 10;
var TIME_ZONE = 'Asia/Taipei';
var CODE_ALPHABET = 'ABCDEFGHJKMNPQRSTUVWXYZ23456789';  // 去掉 0/O、1/I/L，口頭傳代碼不會唸錯
var FOLDER_NAME = 'VipleStream logs';
var MAX_DELETE_CODES = 100;
var RETENTION_DAYS_DEFAULT = 60;
var PURGE_BATCH = 200;
var CODE_PATTERN = /^[A-Z0-9]{4,12}$/;
// 三個上傳端實際送出的 source。改 client 的 source 字串時要一起改這裡，否則會掉進未知桶。
var KNOWN_SOURCES_ = {
  'qt-windows': true,
  'qt-linux': true,
  'qt-macos': true,
  'qt-steamframe': true,
  'qt-other': true,
  'server-windows': true,
  'server-linux': true,
  'android': true,
  'android-quest': true,
  'android-glasses': true
};

function doPost(e) {
  var reservedKey = '';
  try {
    if (!e || !e.postData || !e.postData.contents) {
      return json_({ok: false, error: 'empty'});
    }
    var contents = String(e.postData.contents);
    var bytes = Number(e.postData.length);
    if (!(bytes >= 0)) {
      bytes = contents.length;
    }
    if (bytes > MAX_REQUEST_BYTES || contents.length > MAX_REQUEST_BYTES) {
      return json_({ok: false, error: 'too_large'});
    }
    var req = JSON.parse(contents);
    if (!req || typeof req !== 'object') {
      return json_({ok: false, error: 'bad_request'});
    }
    var installId = req.install_id === undefined || req.install_id === null ? '' : String(req.install_id);
    if (installId && !/^[A-Z0-9]{6,16}$/.test(installId)) {
      return json_({ok: false, error: 'bad_install_id'});
    }
    var trigger = req.trigger === undefined || req.trigger === null ? '' : String(req.trigger);
    if (trigger && !/^[a-z0-9-]{1,32}$/.test(trigger)) {
      return json_({ok: false, error: 'bad_trigger'});
    }
    if (req.v !== PROTOCOL) {
      return json_({ok: false, error: 'bad_version'});
    }
    var source = String(req.source || '');
    if (!/^[a-z0-9-]{1,32}$/.test(source)) {
      return json_({ok: false, error: 'bad_source'});
    }
    var text = decodePayload_(req.encoding, req.payload);
    if (text === null) {
      return json_({ok: false, error: 'bad_payload'});
    }
    if (text.length > MAX_TEXT_CHARS) {
      return json_({ok: false, error: 'too_large'});
    }

    var decision = reserveUpload_(installId, trigger, source, text);
    if (decision.error) {
      return rejectLimit_(decision.error, decision.detail);
    }
    if (decision.duplicate) {
      return json_({ok: true, code: decision.code, duplicate: true});
    }
    reservedKey = decision.dedupKey || '';

    var now = new Date();
    var code = decision.code;
    var invalid = invalidReason_(text, req.app_version);
    var days = retentionDays_();
    var expires = new Date(now.getTime() + days * 24 * 60 * 60 * 1000);
    var header = [
      '# VipleStream logdrop v' + PROTOCOL,
      '# code: ' + code,
      '# received: ' + Utilities.formatDate(now, TIME_ZONE, "yyyy-MM-dd'T'HH:mm:ssXXX"),
      '# expires: ' + Utilities.formatDate(expires, TIME_ZONE, "yyyy-MM-dd'T'HH:mm:ssXXX"),
      '# source: ' + source,
      '# app_version: ' + clip_(req.app_version, 64),
      '# device: ' + clip_(req.device, 200),
      '# install_id: ' + installId,
      '# trigger: ' + trigger,
      '# note: ' + clip_(req.note, 2000).replace(/\r?\n/g, '\n#   ')
    ];
    if (invalid) {
      header.push('# invalid: ' + invalid);
    }
    header.push('');
    header = header.join('\n');
    var name = Utilities.formatDate(now, TIME_ZONE, 'yyyyMMdd-HHmmss') + '_' + source + '_' + (installId || 'anon') + '_' + code
        + (invalid ? '_invalid' : '') + '.txt';
    folder_().createFile(name, header + '\n' + text, MimeType.PLAIN_TEXT);
    reservedKey = '';
    return json_({ok: true, code: code});
  } catch (err) {
    if (reservedKey) {
      try {
        CacheService.getScriptCache().remove(reservedKey);
      } catch (ignore) {
        // 去重鍵清不掉時，重送會被當成重複而回成功；檔案可能不在。執行紀錄留這次例外。
      }
    }
    // 例外字串可能含使用者資料以外的內部細節，不回給 client。
    console.error(err);
    return json_({ok: false, error: 'server_error'});
  }
}

function doGet(e) {
  var p = (e && e.parameter) || {};
  if (p.op === 'ping') {
    return json_({ok: true, service: SERVICE, v: PROTOCOL});
  }
  var readKey = PropertiesService.getScriptProperties().getProperty('READ_KEY');
  if (!readKey || p.key !== readKey) {
    noteProbe_('forbidden');
    return json_({ok: false, error: 'forbidden'});
  }
  if (p.op === 'list') {
    var n = Math.min(Math.max(parseInt(p.n, 10) || 50, 1), 500);
    var id = String(p.id || '').toUpperCase();
    if (id && !/^[A-Z0-9]{6,16}$/.test(id)) {
      return json_({ok: false, error: 'bad_install_id'});
    }
    var before = null;
    if (p.before !== undefined && p.before !== null && String(p.before) !== '') {
      before = new Date(String(p.before));
      if (isNaN(before.getTime())) {
        return json_({ok: false, error: 'bad_before'});
      }
    }
    var files = [];
    var total = 0;
    var it = id ? folder_().searchFiles("title contains '_" + id + "_'") : folder_().getFiles();
    while (it.hasNext()) {
      var f = it.next();
      // getFiles()/searchFiles() 都可能把垃圾桶裡的檔案交回來；一律跳過。
      if (f.isTrashed()) {
        continue;
      }
      var created = f.getDateCreated();
      if (before && created && created.getTime() >= before.getTime()) {
        continue;
      }
      total++;
      var fileName = f.getName();
      files.push({
        name: fileName,
        code: codeFromName_(fileName),
        size: f.getSize(),
        created: created ? created.toISOString() : '',
        invalid: /_invalid\.txt$/.test(fileName)
      });
    }
    files.sort(function (a, b) { return a.created < b.created ? 1 : -1; });
    return json_({ok: true, total: total, files: files.slice(0, n)});
  }
  if (p.op === 'get') {
    var code = String(p.code || '').toUpperCase();
    if (!CODE_PATTERN.test(code)) {
      return json_({ok: false, error: 'bad_code'});
    }
    var found = findFilesByCode_(code);
    if (found.length === 0) {
      noteProbe_('not_found');
      return json_({ok: false, error: 'not_found'});
    }
    return ContentService.createTextOutput(found[0].getBlob().getDataAsString('UTF-8'))
        .setMimeType(ContentService.MimeType.TEXT);
  }
  if (p.op === 'delete') {
    try {
      var parsed = parseDeleteCodes_(p.codes);
      if (parsed.error) {
        return json_({ok: false, error: parsed.error});
      }
      var deleted = [];
      var missing = [];
      for (var i = 0; i < parsed.codes.length; i++) {
        var c = parsed.codes[i];
        var matches = findFilesByCode_(c);
        if (matches.length === 0) {
          missing.push(c);
          continue;
        }
        for (var j = 0; j < matches.length; j++) {
          matches[j].setTrashed(true);  // 進垃圾桶，30 天內可救回；不做永久刪除。
        }
        deleted.push(c);
      }
      return json_({ok: true, deleted: deleted, missing: missing});
    } catch (err) {
      console.error(err);
      return json_({ok: false, error: 'server_error'});
    }
  }
  return json_({ok: false, error: 'bad_op'});
}

/** 從檔名尾端取 code：`..._<code>.txt` 或 `..._<code>_invalid.txt`。 */
function codeFromName_(name) {
  var m = /_([A-Z0-9]{4,12})(?:_invalid)?\.txt$/.exec(String(name));
  return m ? m[1] : '';
}

/**
 * 找出某個 code 的檔案（一般與 invalid 兩種檔名都找），跳過垃圾桶。
 * 用 codeFromName_ 再確認一次，避免 `title contains` 的子字串誤中其他檔名。
 */
function findFilesByCode_(code) {
  var out = [];
  var seen = {};
  var suffixes = ['_' + code + '.txt', '_' + code + '_invalid.txt'];
  for (var s = 0; s < suffixes.length; s++) {
    var it = folder_().searchFiles("title contains '" + suffixes[s] + "'");
    while (it.hasNext()) {
      var f = it.next();
      if (f.isTrashed() || codeFromName_(f.getName()) !== code) {
        continue;
      }
      var id = f.getId();
      if (seen[id]) {
        continue;
      }
      seen[id] = true;
      out.push(f);
    }
  }
  if (out.length === 0) {
    // Drive 的 `title contains` 是以詞為單位比對，不是子字串；有些代碼（實例 U239BF、K9Q9PY）搜不到。
    // 搜不到時改成掃整個資料夾、以檔名尾端的代碼比對（2026-11-30）。
    var all = folder_().getFiles();
    while (all.hasNext()) {
      var g = all.next();
      if (!g.isTrashed() && codeFromName_(g.getName()) === code) {
        out.push(g);
      }
    }
  }
  return out;
}

/** 驗證 op=delete 的 codes 參數：逗號分隔、去重、最多 100 個。 */
function parseDeleteCodes_(raw) {
  var parts = String(raw || '').split(',');
  var codes = [];
  var seen = {};
  for (var i = 0; i < parts.length; i++) {
    var code = String(parts[i]).trim().toUpperCase();
    if (!code) {
      continue;
    }
    if (!CODE_PATTERN.test(code)) {
      return {error: 'bad_code'};
    }
    if (!seen[code]) {
      seen[code] = true;
      codes.push(code);
    }
  }
  if (codes.length === 0) {
    return {error: 'bad_codes'};
  }
  if (codes.length > MAX_DELETE_CODES) {
    return {error: 'too_many_codes'};
  }
  return {codes: codes};
}

function decodePayload_(encoding, payload) {
  try {
    if (typeof payload !== 'string') {
      return null;
    }
    if (encoding === 'text') {
      return payload;
    }
    if (encoding === 'gzip-base64') {
      var bytes = Utilities.base64Decode(payload);
      var blob = Utilities.newBlob(bytes, 'application/x-gzip', 'payload.gz');
      return Utilities.ungzip(blob).getDataAsString('UTF-8');
    }
    return null;
  } catch (ignore) {
    return null;
  }
}

/**
 * §LOGDROP-1127：下載端曾把 `{"ok":false,...}` 這種 API 錯誤存成 log 檔（沒有檔頭、之後無法分析）。
 * 上傳內容若明顯不是報告，就在檔頭與清單標成 invalid；使用者仍拿得到代碼，開發者不必點開才知道。
 */
function invalidReason_(text, appVersion) {
  var t = text === null || text === undefined ? '' : String(text);
  if (t.length === 0) {
    return 'empty';
  }
  // 有些工具會在檔頭塞 BOM；先去掉再判斷是不是 JSON。用碼點比對，避免原始碼裡出現看不見的字元。
  if (t.charCodeAt(0) === 0xFEFF) {
    t = t.substring(1);
  }
  t = t.replace(/^\s+/, '');
  if (/^\{\s*"ok"\s*:/.test(t) || /^\{\s*"error"\s*:/.test(t)) {
    return 'api-error-json';
  }
  if (t.charAt(0) === '{' && t.length < 8192) {
    try {
      var parsed = JSON.parse(t);
      if (parsed && typeof parsed === 'object' && ('ok' in parsed || 'error' in parsed)) {
        return 'api-error-json';
      }
    } catch (ignored) {
      // 不是完整 JSON 就當一般內容。
    }
  }
  // 每個 client 都會帶 app_version；沒有代表這是舊版或非預期來源，先標起來但不拒收。
  var version = appVersion === undefined || appVersion === null ? '' : String(appVersion).trim();
  if (version.length === 0) {
    return 'missing-app-version';
  }
  return '';
}

function rejectLimit_(error, detail) {
  var line = '[VIPLE-LOGDROP] reject error=' + error;
  if (detail) {
    line += ' ' + detail;
  }
  console.error(line);
  return json_({ok: false, error: error, retry: true, hold: 'next_launch'});
}

/** 去掉補送時加上的 `# retry:` 行，讓同一份報告的重送對得到同一個雜湊。 */
function canonicalText_(text) {
  var lines = String(text).split('\n');
  var out = [];
  for (var i = 0; i < lines.length; i++) {
    var line = lines[i].replace(/\r$/, '');
    if (/^# retry:/.test(line)) {
      continue;
    }
    out.push(lines[i]);
  }
  return out.join('\n');
}

function sha256Hex_(text) {
  var bytes = Utilities.computeDigest(Utilities.DigestAlgorithm.SHA_256, String(text), Utilities.Charset.UTF_8);
  var hex = '';
  for (var i = 0; i < bytes.length; i++) {
    var b = bytes[i];
    if (b < 0) {
      b += 256;
    }
    var h = b.toString(16);
    if (h.length < 2) {
      h = '0' + h;
    }
    hex += h;
  }
  return hex;
}

function sourceKey_(source) {
  return KNOWN_SOURCES_[source] ? source : '*';
}

function bucketSize_(rows) {
  var n = 0;
  if (!rows) {
    return 0;
  }
  for (var k in rows) {
    if (Object.prototype.hasOwnProperty.call(rows, k)) {
      n++;
    }
  }
  return n;
}

function loadBucket_(raw, day, hour) {
  var empty = {day: day, hour: hour, rows: {}, ovD: 0, ovH: 0};
  if (!raw) {
    return empty;
  }
  try {
    var state = JSON.parse(raw);
    if (!state || state.day !== day || !state.rows) {
      return empty;
    }
    if (state.hour !== hour) {
      state.hour = hour;
      state.ovH = 0;
      for (var id in state.rows) {
        if (Object.prototype.hasOwnProperty.call(state.rows, id) && state.rows[id]) {
          state.rows[id].h = 0;
        }
      }
    }
    if (!(state.ovD >= 0)) {
      state.ovD = 0;
    }
    if (!(state.ovH >= 0)) {
      state.ovH = 0;
    }
    return state;
  } catch (ignore) {
    return empty;
  }
}

function peekTracked_(state, id, dayLimit, hourLimit, maxTracked) {
  var key = id || 'anon';
  var row = state.rows[key];
  if (!row) {
    if (bucketSize_(state.rows) >= maxTracked) {
      if (state.ovD >= dayLimit || state.ovH >= hourLimit) {
        return 'full';
      }
    }
    return null;
  }
  if ((row.d || 0) >= dayLimit || (row.h || 0) >= hourLimit) {
    return 'full';
  }
  return null;
}

function commitTracked_(state, id, maxTracked) {
  var key = id || 'anon';
  var row = state.rows[key];
  if (!row) {
    if (bucketSize_(state.rows) >= maxTracked) {
      state.ovD += 1;
      state.ovH += 1;
      return;
    }
    row = {d: 0, h: 0};
    state.rows[key] = row;
  }
  row.d = (row.d || 0) + 1;
  row.h = (row.h || 0) + 1;
}

function stampCount_(props, stampKey, countKey, stamp) {
  if (props.getProperty(stampKey) !== stamp) {
    return 0;
  }
  return parseInt(props.getProperty(countKey), 10) || 0;
}

/**
 * 在同一把 script lock 裡做去重與配額。重複內容不扣配額。
 * 回傳 {duplicate, code}、{error, detail} 或 {code, dedupKey}。
 */
function reserveUpload_(installId, trigger, source, text) {
  var lock = LockService.getScriptLock();
  lock.waitLock(10000);
  try {
    var props = PropertiesService.getScriptProperties();
    var cache = CacheService.getScriptCache();
    var now = new Date();
    var day = Utilities.formatDate(now, TIME_ZONE, 'yyyyMMdd');
    var hour = Utilities.formatDate(now, TIME_ZONE, 'yyyyMMddHH');
    var minute = Utilities.formatDate(now, TIME_ZONE, 'yyyyMMddHHmm');
    var hash = sha256Hex_(canonicalText_(text));
    var dedupKey = 'DH_' + hash;
    var existing = cache.get(dedupKey);
    if (existing && CODE_PATTERN.test(existing)) {
      return {duplicate: true, code: existing};
    }

    var crash = trigger === 'crash';
    var dayKey = crash ? 'Q_CDAY' : 'Q_DAY';
    var dayN = crash ? 'Q_CDAY_N' : 'Q_DAY_N';
    var hourKey = crash ? 'Q_CHOUR' : 'Q_HOUR';
    var hourN = crash ? 'Q_CHOUR_N' : 'Q_HOUR_N';
    var minKey = crash ? 'Q_CMIN' : 'Q_MIN';
    var minN = crash ? 'Q_CMIN_N' : 'Q_MIN_N';
    var dayMax = crash ? MAX_CRASH_PER_DAY : MAX_PER_DAY;
    var hourMax = crash ? MAX_CRASH_PER_HOUR : MAX_PER_HOUR;
    var minMax = crash ? MAX_CRASH_PER_MINUTE : MAX_PER_MINUTE;
    var dayCount = stampCount_(props, dayKey, dayN, day);
    var hourCount = stampCount_(props, hourKey, hourN, hour);
    var minCount = stampCount_(props, minKey, minN, minute);

    var srcProp = crash ? 'Q_CSRC' : 'Q_SRC';
    var instProp = crash ? 'Q_CINST' : 'Q_INST';
    var srcState = loadBucket_(props.getProperty(srcProp), day, hour);
    var instState = loadBucket_(props.getProperty(instProp), day, hour);
    var srcId = sourceKey_(source);
    var srcDayMax = srcId === '*'
        ? MAX_UNKNOWN_SOURCE_PER_DAY
        : (crash ? MAX_CRASH_PER_SOURCE_PER_DAY : MAX_PER_SOURCE_PER_DAY);
    var srcHourMax = srcId === '*'
        ? MAX_UNKNOWN_SOURCE_PER_HOUR
        : (crash ? MAX_CRASH_PER_SOURCE_PER_HOUR : MAX_PER_SOURCE_PER_HOUR);
    var instDayMax = crash ? MAX_CRASH_PER_INSTALL_PER_DAY : MAX_PER_INSTALL_PER_DAY;
    var instHourMax = crash ? MAX_CRASH_PER_INSTALL_PER_HOUR : MAX_PER_INSTALL_PER_HOUR;

    var error = null;
    var detail = 'install=' + (installId || 'anon') + ' source=' + source + ' trigger=' + (trigger || '-');
    if (dayCount >= dayMax) {
      error = 'daily_limit';
      detail = 'scope=day count=' + dayCount + ' limit=' + dayMax + ' ' + detail;
    } else if (hourCount >= hourMax) {
      error = 'global_limit';
      detail = 'scope=hour count=' + hourCount + ' limit=' + hourMax + ' ' + detail;
    } else if (minCount >= minMax) {
      error = 'rate_limit';
      detail = 'scope=minute count=' + minCount + ' limit=' + minMax + ' ' + detail;
    } else if (peekTracked_(srcState, srcId, srcDayMax, srcHourMax, 1000) === 'full') {
      error = 'source_limit';
      detail = 'scope=source count_day_or_hour limit=' + srcHourMax + '/' + srcDayMax + ' ' + detail;
    } else if (peekTracked_(instState, installId, instDayMax, instHourMax, MAX_TRACKED_INSTALLS) === 'full') {
      error = 'install_limit';
      detail = 'scope=install limit=' + instHourMax + '/' + instDayMax + ' ' + detail;
    }
    if (error) {
      props.setProperty('Q_ALERT', Utilities.formatDate(now, TIME_ZONE, "yyyy-MM-dd'T'HH:mm:ssXXX") + ' ' + error);
      return {error: error, detail: detail};
    }

    commitTracked_(srcState, srcId, 1000);
    commitTracked_(instState, installId, MAX_TRACKED_INSTALLS);
    var globals = {};
    globals[dayKey] = day;
    globals[dayN] = String(dayCount + 1);
    globals[hourKey] = hour;
    globals[hourN] = String(hourCount + 1);
    globals[minKey] = minute;
    globals[minN] = String(minCount + 1);
    props.setProperties(globals);
    props.setProperty(srcProp, JSON.stringify(srcState));
    props.setProperty(instProp, JSON.stringify(instState));

    var code = newCode_();
    cache.put(dedupKey, code, DEDUP_SECONDS);
    return {code: code, dedupKey: dedupKey};
  } finally {
    lock.releaseLock();
  }
}

/**
 * 讀取端被亂試代碼或金鑰時記一筆。拿不到鎖或寫入失敗就放棄，不改變原本的回應。
 * 成功的 list／get／delete 不計。
 */
function noteProbe_(kind) {
  try {
    var lock = LockService.getScriptLock();
    if (!lock.tryLock(200)) {
      return;
    }
    try {
      var props = PropertiesService.getScriptProperties();
      var now = new Date();
      var hour = Utilities.formatDate(now, TIME_ZONE, 'yyyyMMddHH');
      var n = props.getProperty('Q_PROBE_H') === hour ? parseInt(props.getProperty('Q_PROBE_N'), 10) || 0 : 0;
      n += 1;
      var updates = {Q_PROBE_H: hour, Q_PROBE_N: String(n)};
      if (n === PROBE_ALERT_PER_HOUR) {
        console.error('[VIPLE-LOGDROP] alert read_probe kind=' + kind + ' count=' + n + ' limit=' + PROBE_ALERT_PER_HOUR);
        updates.Q_ALERT = Utilities.formatDate(now, TIME_ZONE, "yyyy-MM-dd'T'HH:mm:ssXXX") + ' read_probe';
      }
      props.setProperties(updates);
    } finally {
      lock.releaseLock();
    }
  } catch (ignore) {
    // 告警失敗不能影響讀取。
  }
}

function folder_() {
  var props = PropertiesService.getScriptProperties();
  var id = props.getProperty('FOLDER_ID');
  if (id) {
    return DriveApp.getFolderById(id);
  }
  var folder = DriveApp.createFolder(FOLDER_NAME);
  props.setProperty('FOLDER_ID', folder.getId());
  return folder;
}

function newCode_() {
  var material = Utilities.getUuid() + '|' + String(Date.now()) + '|' + String(Math.random());
  var alphabet = CODE_ALPHABET;
  var span = alphabet.length;
  var limit = Math.floor(256 / span) * span;
  var s = '';
  var round = 0;
  var bytes = [];
  while (s.length < CODE_LENGTH && round < 8) {
    bytes = Utilities.computeDigest(Utilities.DigestAlgorithm.SHA_256, material, Utilities.Charset.UTF_8);
    for (var i = 0; i < bytes.length && s.length < CODE_LENGTH; i++) {
      var b = bytes[i];
      if (b < 0) {
        b += 256;
      }
      if (b < limit) {
        s += alphabet.charAt(b % span);
      }
    }
    round++;
    material += '|' + s + '|' + round;
  }
  while (s.length < CODE_LENGTH) {
    s += alphabet.charAt(0);
  }
  return s;
}

function clip_(v, max) {
  var s = v === undefined || v === null ? '' : String(v);
  return s.length > max ? s.substring(0, max) : s;
}

function json_(obj) {
  return ContentService.createTextOutput(JSON.stringify(obj)).setMimeType(ContentService.MimeType.JSON);
}

function retentionDays_() {
  var days = parseInt(PropertiesService.getScriptProperties().getProperty('RETENTION_DAYS'), 10);
  if (!(days > 0)) {
    return RETENTION_DAYS_DEFAULT;
  }
  return days;
}

/**
 * 保存期限：把建立超過 RETENTION_DAYS 天（Script Property，未設＝60）的檔案丟垃圾桶。
 * 一次最多處理 PURGE_BATCH 個，避免執行逾時；回傳這次丟掉的數量。
 * 由開發者在編輯器手動執行，或由 installPurgeTrigger() 建立的每日觸發器呼叫。
 * 這就是上傳代碼的有效期：進垃圾桶之後 op=get 回 not_found。
 */
function purgeOld() {
  var days = retentionDays_();
  var cutoff = new Date(Date.now() - days * 24 * 60 * 60 * 1000);
  var candidates = [];
  var it = folder_().getFiles();
  while (it.hasNext()) {
    var f = it.next();
    if (f.isTrashed()) {
      continue;
    }
    var created = f.getDateCreated();
    if (created && created.getTime() < cutoff.getTime()) {
      candidates.push({file: f, created: created});
    }
  }
  candidates.sort(function (a, b) { return a.created.getTime() - b.created.getTime(); });
  var n = Math.min(candidates.length, PURGE_BATCH);
  for (var i = 0; i < n; i++) {
    candidates[i].file.setTrashed(true);
  }
  console.log('purgeOld: retention=' + days + 'd cutoff=' + cutoff.toISOString()
      + ' trashed=' + n + ' remaining=' + (candidates.length - n));
  return n;
}

/** 建立每天 04:00（Asia/Taipei）執行 purgeOld 的觸發器；已存在就不重複建。 */
function installPurgeTrigger() {
  var triggers = ScriptApp.getProjectTriggers();
  for (var i = 0; i < triggers.length; i++) {
    if (triggers[i].getHandlerFunction() === 'purgeOld') {
      console.log('installPurgeTrigger: already installed');
      return false;
    }
  }
  ScriptApp.newTrigger('purgeOld')
      .timeBased()
      .everyDays(1)
      .atHour(4)
      .inTimezone(TIME_ZONE)
      .create();
  console.log('installPurgeTrigger: created daily 04:00 (' + TIME_ZONE + ') trigger');
  return true;
}

/** 部署前在編輯器裡手動執行一次：建立資料夾、產生 READ_KEY，並觸發授權畫面。 */
function setup() {
  folder_();
  var props = PropertiesService.getScriptProperties();
  if (!props.getProperty('READ_KEY')) {
    props.setProperty('READ_KEY', Utilities.getUuid().replace(/-/g, ''));
  }
  console.log('FOLDER_ID=' + props.getProperty('FOLDER_ID'));
  console.log('READ_KEY=' + props.getProperty('READ_KEY'));
}
