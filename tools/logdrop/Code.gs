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
 * 處理順序（doPost）：欄位檢查 → 不拿鎖的全體計數檢查（已滿就拒，不解壓、不雜湊）→ 解碼
 * （gzip 先看尾端宣告的長度，解完再比字數）→ 鎖外算去重雜湊與新代碼 → reserveUpload_
 * （script lock 裡只讀寫 cache 與 property）→ 寫檔 → 把去重鍵從 pending 改成正式代碼。
 *
 * 配額（reserveUpload_，全部先檢查再一起加，失敗不計次）：
 *   一般報告：全體每分鐘 MAX_PER_MINUTE（20）、每小時 MAX_PER_HOUR（60）、每天 MAX_PER_DAY（300）。
 *   每個安裝每小時 MAX_PER_INSTALL_PER_HOUR（12）、每天 MAX_PER_INSTALL_PER_DAY（20）。
 *   每個已知 source 每小時 MAX_PER_SOURCE_PER_HOUR（40）、每天 MAX_PER_SOURCE_PER_DAY（200）。
 *   不在已知清單的 source 共用一桶，每小時 6、每天 20，避免亂換 source 字串放大配額。
 *   trigger=crash 不佔用上面的一般配額。異常報告自己計：全體每分鐘同樣 20、每小時 60、每天 1000；
 *   每個安裝每小時 15、每天 40；已知 source 每小時 40、每天 400；未知 source 仍是每小時 6、每天 20。
 *   安裝計數放在單一 Script Property（每天重置，最多追蹤 80 個 id）。多出來的共用溢位桶，
 *   溢位桶有自己較大的上限（一般每小時 40、每天 150；crash 每小時 40、每天 400），
 *   滿了回 overflow_limit，不是 install_limit。
 *   CacheService 最長 6 小時，不夠當每日計數，所以每日不用它。
 *   配額不足一律帶 retry:true。只有 install_limit（這個安裝自己的額度）另帶 hold，
 *   新上傳端看錯誤碼，把這份延到退避上限（6 小時）後再送；其他配額錯誤照一般退避。
 *   舊上傳端只看錯誤碼是不是永久性，這些都不是，所以退避重送。
 *
 * 去重：鍵是 install_id（沒有則 anon）、source、trigger、note 與本文（去掉開頭的 `# retry:` 行）
 * 的 SHA-256。不同安裝、不同 note 一律各存一檔。去重鍵分兩段：鎖裡先寫 10 分鐘的 pending，
 * 寫檔成功才改成正式代碼（留 6 小時）。命中 pending 回 busy（retry:true，不是 ok）。
 * 命中正式代碼時確認檔案還在、沒進垃圾桶，才回原來的 code 與 duplicate:true；
 * 檔案不在就當成新的一份。重複的不再扣配額。
 *
 * 永久性錯誤（同一份重送也不會成功，上傳端應丟掉）：empty、too_large、bad_install_id、
 * bad_trigger、bad_version、bad_source、bad_payload、bad_request。
 * server_error、busy 與上面的配額錯誤都不是永久性的。
 *
 * 代碼是 10 碼（字母表 31 字元，約 49 bit，由 UUID 的 SHA-256 抽出）。op=get 仍接受 4–12 碼，
 * 舊的 6 碼檔案讀得到。有效期就是 RETENTION_DAYS（預設 60）：purgeOld 把過期檔案丟進垃圾桶，
 * 之後 get 回 not_found。不在 get 另做一層過期，避免檔案還在時讀取端失敗。
 *
 * 拒收寫執行紀錄；Q_ALERT 每小時最多寫一次。不擋 ping／list／get／delete。
 * 沒有 READ_KEY 的讀取與找不到代碼用 CacheService 計次（不拿鎖、不寫 Properties），
 * 每小時滿 100 次記一筆告警，仍照原回應，不鎖讀取。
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
 *   {"ok": false, "error": "<原因>", "retry": true}
 *   {"ok": false, "error": "install_limit", "retry": true, "hold": "backoff_cap"}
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
//   那是文字，不是第二份 4 MiB。Sunshine 手動上傳只有在目前的檔小於 256 KiB 時才接上一輪
//   （上一輪最多 2 MiB），合計仍小於 4 MiB。
//   送出是 gzip 再 base64（Sunshine 是 encoding=text）。完全壓不下去的 4 MiB 大約 4.00 MiB gzip、
//   base64 後約 5.34 MiB。再留約 1 MiB 明文（診斷報告與 JSON 外殼；2000 字 note 以 \uXXXX 估算
//   < 16 KiB）約再 1.4 MiB。合計約 6.7 MiB。上限取 8 MiB，比舊的 20 MiB 小，擋把 body 灌滿的濫用。
//   Qt 在 gzip 失敗時才改送 encoding=text；一般 ASCII log 仍低於 8 MiB。整份都是會被
//   JSON 跳脫成 6 倍的字元時可能超過，那種會回 too_large（永久性，client 丟掉）。
var MAX_REQUEST_BYTES = 8 * 1024 * 1024;
// 解壓後的上限（字數，JS 字串長度）。三端讀的都是 UTF-8 位元組，字數不會多於位元組數，
// 所以實際本文最多約 4 MiB 字加上診斷報告與檔頭。遮罩會把 IP、名稱換成 <ip>、<redacted> 之類，
// 最壞是 3 字元的名稱換成 10 字元；留兩倍（8 Mi 字）當餘裕。舊值 40 Mi 字遠超過任何 client 送得出的量。
var MAX_TEXT_CHARS = 8 * 1024 * 1024;
// gzip 尾端宣告的解壓長度（位元組，單一 member 時就是實際長度、mod 2^32）超過這個值就不解壓。
// UTF-8 一個字最多 3 位元組（BMP），但 client 讀的本來就是 ≤ 4 MiB 的位元組，取 16 MiB 不會誤殺。
var MAX_GZIP_ISIZE = 16 * 1024 * 1024;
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
// 追蹤表滿了以後所有新安裝共用的溢位桶。不套單一安裝的 12／20，否則約 100 份就能擋掉當天所有新安裝。
// 仍受全體每小時 60／每天 300（crash 60／1000）約束。
var MAX_OVERFLOW_PER_HOUR = 40;
var MAX_OVERFLOW_PER_DAY = 150;
var MAX_CRASH_OVERFLOW_PER_HOUR = 40;
var MAX_CRASH_OVERFLOW_PER_DAY = 400;
var DEDUP_SECONDS = 6 * 60 * 60;             // CacheService 上限就是 6 小時
var PENDING_SECONDS = 10 * 60;               // 寫檔中的去重標記；Apps Script 單次執行上限 6 分鐘
var CANONICAL_HEAD_CHARS = 16 * 1024;        // `# retry:` 只會出現在 client 加的檔頭裡（最前面幾行）
var PROBE_ALERT_PER_HOUR = 100;
var CODE_LENGTH = 10;
var TIME_ZONE = 'Asia/Taipei';
var CODE_ALPHABET = 'ABCDEFGHJKMNPQRSTUVWXYZ23456789';  // 去掉 0/O、1/I/L，口頭傳代碼不會唸錯
var FOLDER_NAME = 'VipleStream logs';
var MAX_DELETE_CODES = 100;
var RETENTION_DAYS_DEFAULT = 60;
var PURGE_BATCH = 2000;                      // 每天最多可收 1300 份（一般 300＋crash 1000），一次要清得完
var PURGE_BUDGET_MS = 4 * 60 * 1000;         // 執行上限 6 分鐘，留 2 分鐘收尾
var CODE_PATTERN = /^[A-Z0-9]{4,12}$/;
// 三個上傳端實際送出的 source。改 client 的 source 字串時要一起改這裡，否則會掉進未知桶。
// §REVIEW-1215 SV-R085：不修——Qt 的 Android 版送 qt-android（logdrop.cpp 的 platformSource），這張表沒有，
// 目前落在未知來源共用桶。加進來會改收件端的配額行為，要重新部署 Apps Script 才生效，README 的來源清單與
// 測試也要同步；等 Quest 版列入發佈時一起做。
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

    // 全體額度已滿就不解壓、不雜湊、不拿鎖。這裡只讀，鎖裡會再檢查一次（那次才算數）。
    var early = globalLimit_(PropertiesService.getScriptProperties().getProperties(), trigger === 'crash', new Date());
    if (early) {
      return rejectLimit_(early.error, early.detail + ' install=' + (installId || 'anon') + ' source=' + source
          + ' trigger=' + (trigger || '-') + ' stage=early');
    }

    var text = decodePayload_(req.encoding, req.payload);
    if (text === TOO_LARGE_) {
      return json_({ok: false, error: 'too_large'});
    }
    if (text === null) {
      return json_({ok: false, error: 'bad_payload'});
    }
    if (text.length > MAX_TEXT_CHARS) {
      return json_({ok: false, error: 'too_large'});
    }

    var note = clip_(req.note, 2000);
    // 雜湊與新代碼都在鎖外算；鎖裡只讀寫 cache 與 property。
    var dedupKey = 'DK_' + sha256Hex_(dedupMaterial_(installId, source, trigger, note) + canonicalText_(text));
    var fresh = newCode_();
    var decision = reserveUpload_(installId, trigger, source, dedupKey, fresh, '');
    if (decision.existing) {
      if (fileAlive_(decision.fileId)) {
        return json_({ok: true, code: decision.existing, duplicate: true});
      }
      // 檔案被刪了或進了垃圾桶：當成新的一份。只在快取值還是剛剛看到的那個時才覆蓋。
      decision = reserveUpload_(installId, trigger, source, dedupKey, fresh, decision.raw);
      if (decision.existing) {
        return json_({ok: false, error: 'busy', retry: true});
      }
    }
    if (decision.pending) {
      // 同一份還在寫檔（或上一次寫到一半被終止，10 分鐘內）。不能回 ok，否則 client 會刪掉 spool。
      return json_({ok: false, error: 'busy', retry: true});
    }
    if (decision.error) {
      return rejectLimit_(decision.error, decision.detail);
    }
    reservedKey = dedupKey;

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
      '# note: ' + note.replace(/\r?\n/g, '\n#   ')
    ];
    if (invalid) {
      header.push('# invalid: ' + invalid);
    }
    header.push('');
    header = header.join('\n');
    var name = Utilities.formatDate(now, TIME_ZONE, 'yyyyMMdd-HHmmss') + '_' + source + '_' + (installId || 'anon') + '_' + code
        + (invalid ? '_invalid' : '') + '.txt';
    var file = folder_().createFile(name, header + '\n' + text, MimeType.PLAIN_TEXT);
    reservedKey = '';
    try {
      CacheService.getScriptCache().put(dedupKey, 'C:' + code + ':' + file.getId(), DEDUP_SECONDS);
    } catch (ignore) {
      // 檔案已經寫好，不能因為這裡失敗就回錯誤。pending 標記 10 分鐘後自己過期。
    }
    return json_({ok: true, code: code});
  } catch (err) {
    if (reservedKey) {
      try {
        CacheService.getScriptCache().remove(reservedKey);
      } catch (ignore) {
        // pending 清不掉時，10 分鐘內重送會回 busy（可重試），之後就當新的一份。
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
  var readKey = null;
  try {
    readKey = PropertiesService.getScriptProperties().getProperty('READ_KEY');
  } catch (err) {
    console.error(err);
    return json_({ok: false, error: 'server_error'});
  }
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

/** 去重命中時確認那個檔還在、沒進垃圾桶。找不到或讀取失敗都當成不在。 */
function fileAlive_(fileId) {
  if (!fileId) {
    return false;
  }
  try {
    return !DriveApp.getFileById(fileId).isTrashed();
  } catch (ignore) {
    return false;
  }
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

var TOO_LARGE_ = {tooLarge: true};

/** gzip 尾端 4 位元組（ISIZE，little-endian）。Apps Script 的位元組是有號的，一律 & 0xFF。 */
function gzipDeclaredSize_(bytes) {
  var n = bytes ? bytes.length : 0;
  if (n < 18) {
    return -1;
  }
  return ((bytes[n - 1] & 0xFF) * 16777216) + ((bytes[n - 2] & 0xFF) << 16) + ((bytes[n - 3] & 0xFF) << 8) + (bytes[n - 4] & 0xFF);
}

/** 回傳本文、null（壞 payload）或 TOO_LARGE_（宣告的解壓長度超過上限，沒有解壓）。 */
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
      // 單一 member 的 gzip，ISIZE 就是解壓後長度（mod 2^32）。三個 client 都寫單一 member 且長度正確
      // （Qt gzipEncode 自己補 ISIZE、Android GZIPOutputStream）。宣告超過上限就不解壓。
      // 多 member 或偽造的 ISIZE 擋不到，那種解完由呼叫端比字數，不雜湊、不拿鎖。
      // §REVIEW-1215 R085：不修——偽造 ISIZE 時 Utilities.ungzip 會不會先整份解到記憶體，要在部署的 Apps Script 上
      // 實測才知道；它沒有串流或限量解壓的介面，擋不住時最壞是這一次執行被平台中止（不影響其他請求）。
      if (gzipDeclaredSize_(bytes) > MAX_GZIP_ISIZE) {
        return TOO_LARGE_;
      }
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

/**
 * 配額拒收。全部帶 retry:true；只有這個安裝自己的額度（install_limit）帶 hold。
 * 執行紀錄每次都寫；Q_ALERT（Script Property）每小時最多寫一次，用 cache 判斷。
 */
function rejectLimit_(error, detail) {
  var line = '[VIPLE-LOGDROP] reject error=' + error;
  if (detail) {
    line += ' ' + detail;
  }
  console.error(line);
  try {
    var now = new Date();
    var cache = CacheService.getScriptCache();
    var flag = 'QA_' + Utilities.formatDate(now, TIME_ZONE, 'yyyyMMddHH');
    if (!cache.get(flag)) {
      cache.put(flag, '1', 2 * 60 * 60);
      PropertiesService.getScriptProperties().setProperty(
          'Q_ALERT', Utilities.formatDate(now, TIME_ZONE, "yyyy-MM-dd'T'HH:mm:ssXXX") + ' ' + error);
    }
  } catch (ignore) {
    // 告警寫不進去不影響回應。
  }
  var out = {ok: false, error: error, retry: true};
  if (error === 'install_limit') {
    out.hold = 'backoff_cap';
  }
  return json_(out);
}

/**
 * 去掉補送時加上的 `# retry:` 行，讓同一份報告的重送對得到同一個雜湊。
 * client 只把它插在最前面的檔頭（summary／exit／streams 之後），所以只處理開頭 CANONICAL_HEAD_CHARS
 * 以內的完整行，其餘原樣接上，不對整份 split。
 */
function canonicalText_(text) {
  var s = String(text);
  var cut = s.length;
  if (s.length > CANONICAL_HEAD_CHARS) {
    cut = s.lastIndexOf('\n', CANONICAL_HEAD_CHARS - 1) + 1;
    if (cut <= 0) {
      return s;
    }
  }
  var lines = s.substring(0, cut).split('\n');
  var out = [];
  for (var i = 0; i < lines.length; i++) {
    if (/^# retry:/.test(lines[i])) {
      continue;
    }
    out.push(lines[i]);
  }
  return out.join('\n') + s.substring(cut);
}

/** 去重鍵的前綴：同一個安裝、source、trigger、note 才可能是同一份。本文接在後面。 */
function dedupMaterial_(installId, source, trigger, note) {
  return 'logdrop-dedup-v2\n' + (installId || 'anon') + '\n' + source + '\n' + (trigger || '') + '\n'
      + String(note || '').length + ':' + String(note || '') + '\n';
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
  // §REVIEW-1215 R085：只認自有屬性。原本 source 是 constructor 這類繼承來的名稱時會被當成已知來源。
  return Object.prototype.hasOwnProperty.call(KNOWN_SOURCES_, source) && KNOWN_SOURCES_[source] ? source : '*';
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

/**
 * 回傳 null（可送）、'full'（這一列滿了）或 'overflow'（溢位桶滿了）。
 * overflow 為 null 時沿用 row 的上限（source 桶不會溢位：上限 1000 列）。
 */
function peekTracked_(state, id, dayLimit, hourLimit, maxTracked, overflow) {
  var key = id || 'anon';
  // §REVIEW-1215 R085：只認自有屬性，繼承來的名稱（constructor 等）不可當成既有的列
  var row = Object.prototype.hasOwnProperty.call(state.rows, key) ? state.rows[key] : null;
  if (!row) {
    if (bucketSize_(state.rows) >= maxTracked) {
      var ovDay = overflow ? overflow.day : dayLimit;
      var ovHour = overflow ? overflow.hour : hourLimit;
      if (state.ovD >= ovDay || state.ovH >= ovHour) {
        return overflow ? 'overflow' : 'full';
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
  var row = Object.prototype.hasOwnProperty.call(state.rows, key) ? state.rows[key] : null;  // §REVIEW-1215 R085：同 peekTracked_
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

function stampCount_(all, stampKey, countKey, stamp) {
  if (all[stampKey] !== stamp) {
    return 0;
  }
  return parseInt(all[countKey], 10) || 0;
}

function globalKeys_(crash) {
  return {
    dayKey: crash ? 'Q_CDAY' : 'Q_DAY',
    dayN: crash ? 'Q_CDAY_N' : 'Q_DAY_N',
    hourKey: crash ? 'Q_CHOUR' : 'Q_HOUR',
    hourN: crash ? 'Q_CHOUR_N' : 'Q_HOUR_N',
    minKey: crash ? 'Q_CMIN' : 'Q_MIN',
    minN: crash ? 'Q_CMIN_N' : 'Q_MIN_N',
    dayMax: crash ? MAX_CRASH_PER_DAY : MAX_PER_DAY,
    hourMax: crash ? MAX_CRASH_PER_HOUR : MAX_PER_HOUR,
    minMax: crash ? MAX_CRASH_PER_MINUTE : MAX_PER_MINUTE
  };
}

/** 全體每天／每小時／每分鐘。all 是 getProperties() 的結果。滿了回 {error, detail}，否則 null。 */
function globalLimit_(all, crash, now) {
  var k = globalKeys_(crash);
  var day = Utilities.formatDate(now, TIME_ZONE, 'yyyyMMdd');
  var hour = Utilities.formatDate(now, TIME_ZONE, 'yyyyMMddHH');
  var minute = Utilities.formatDate(now, TIME_ZONE, 'yyyyMMddHHmm');
  var dayCount = stampCount_(all, k.dayKey, k.dayN, day);
  var hourCount = stampCount_(all, k.hourKey, k.hourN, hour);
  var minCount = stampCount_(all, k.minKey, k.minN, minute);
  if (dayCount >= k.dayMax) {
    return {error: 'daily_limit', detail: 'scope=day count=' + dayCount + ' limit=' + k.dayMax};
  }
  if (hourCount >= k.hourMax) {
    return {error: 'global_limit', detail: 'scope=hour count=' + hourCount + ' limit=' + k.hourMax};
  }
  if (minCount >= k.minMax) {
    return {error: 'rate_limit', detail: 'scope=minute count=' + minCount + ' limit=' + k.minMax};
  }
  return null;
}

/**
 * 在同一把 script lock 裡做去重與配額，鎖裡只讀寫 cache 與 property（雜湊、代碼都由呼叫端先算好）。
 * staleValue：呼叫端確認過檔案已不在的快取值；快取還是這個值時當成沒有。
 * 回傳 {existing, fileId, raw}、{pending}、{error, detail} 或 {code}。
 * 成功時鎖裡就寫上 pending 標記（PENDING_SECONDS），寫檔成功後由 doPost 改成正式代碼。
 */
function reserveUpload_(installId, trigger, source, dedupKey, code, staleValue) {
  var lock = LockService.getScriptLock();
  lock.waitLock(10000);
  try {
    var cache = CacheService.getScriptCache();
    var cached = cache.get(dedupKey);
    if (cached && cached !== staleValue) {
      if (cached.indexOf('P:') === 0) {
        return {pending: true};
      }
      var m = /^C:([A-Z0-9]{4,12}):(.*)$/.exec(cached);
      if (m) {
        return {existing: m[1], fileId: m[2], raw: cached};
      }
    }

    var props = PropertiesService.getScriptProperties();
    var all = props.getProperties();
    var now = new Date();
    var day = Utilities.formatDate(now, TIME_ZONE, 'yyyyMMdd');
    var hour = Utilities.formatDate(now, TIME_ZONE, 'yyyyMMddHH');
    var minute = Utilities.formatDate(now, TIME_ZONE, 'yyyyMMddHHmm');
    var crash = trigger === 'crash';
    var k = globalKeys_(crash);
    var who = 'install=' + (installId || 'anon') + ' source=' + source + ' trigger=' + (trigger || '-');
    var global = globalLimit_(all, crash, now);
    if (global) {
      return {error: global.error, detail: global.detail + ' ' + who};
    }

    var srcProp = crash ? 'Q_CSRC' : 'Q_SRC';
    var instProp = crash ? 'Q_CINST' : 'Q_INST';
    var srcState = loadBucket_(all[srcProp], day, hour);
    var instState = loadBucket_(all[instProp], day, hour);
    var srcId = sourceKey_(source);
    var srcDayMax = srcId === '*'
        ? MAX_UNKNOWN_SOURCE_PER_DAY
        : (crash ? MAX_CRASH_PER_SOURCE_PER_DAY : MAX_PER_SOURCE_PER_DAY);
    var srcHourMax = srcId === '*'
        ? MAX_UNKNOWN_SOURCE_PER_HOUR
        : (crash ? MAX_CRASH_PER_SOURCE_PER_HOUR : MAX_PER_SOURCE_PER_HOUR);
    var instDayMax = crash ? MAX_CRASH_PER_INSTALL_PER_DAY : MAX_PER_INSTALL_PER_DAY;
    var instHourMax = crash ? MAX_CRASH_PER_INSTALL_PER_HOUR : MAX_PER_INSTALL_PER_HOUR;
    var overflow = crash
        ? {day: MAX_CRASH_OVERFLOW_PER_DAY, hour: MAX_CRASH_OVERFLOW_PER_HOUR}
        : {day: MAX_OVERFLOW_PER_DAY, hour: MAX_OVERFLOW_PER_HOUR};

    if (peekTracked_(srcState, srcId, srcDayMax, srcHourMax, 1000, null) === 'full') {
      return {error: 'source_limit', detail: 'scope=source limit=' + srcHourMax + '/' + srcDayMax + ' ' + who};
    }
    var inst = peekTracked_(instState, installId, instDayMax, instHourMax, MAX_TRACKED_INSTALLS, overflow);
    if (inst === 'full') {
      return {error: 'install_limit', detail: 'scope=install limit=' + instHourMax + '/' + instDayMax + ' ' + who};
    }
    if (inst === 'overflow') {
      return {error: 'overflow_limit', detail: 'scope=overflow limit=' + overflow.hour + '/' + overflow.day + ' ' + who};
    }

    commitTracked_(srcState, srcId, 1000);
    commitTracked_(instState, installId, MAX_TRACKED_INSTALLS);
    var updates = {};
    updates[k.dayKey] = day;
    updates[k.dayN] = String(stampCount_(all, k.dayKey, k.dayN, day) + 1);
    updates[k.hourKey] = hour;
    updates[k.hourN] = String(stampCount_(all, k.hourKey, k.hourN, hour) + 1);
    updates[k.minKey] = minute;
    updates[k.minN] = String(stampCount_(all, k.minKey, k.minN, minute) + 1);
    updates[srcProp] = JSON.stringify(srcState);
    updates[instProp] = JSON.stringify(instState);
    props.setProperties(updates);

    cache.put(dedupKey, 'P:' + code, PENDING_SECONDS);
    return {code: code};
  } finally {
    lock.releaseLock();
  }
}

/**
 * 讀取端被亂試代碼或金鑰時記一筆。用 CacheService 計次：不拿 script lock、不寫 Properties。
 * cache 的 get/put 不是原子操作，併發時會少算幾次，告警只要量級。每小時第一次到門檻才寫 Q_ALERT。
 * 任何失敗都放棄，不改變原本的回應。成功的 list／get／delete 不計。
 */
function noteProbe_(kind) {
  try {
    var cache = CacheService.getScriptCache();
    var now = new Date();
    var hour = Utilities.formatDate(now, TIME_ZONE, 'yyyyMMddHH');
    var key = 'PROBE_' + hour;
    var n = (parseInt(cache.get(key), 10) || 0) + 1;
    cache.put(key, String(n), 2 * 60 * 60);
    if (n >= PROBE_ALERT_PER_HOUR && !cache.get('PROBE_ALERTED_' + hour)) {
      cache.put('PROBE_ALERTED_' + hour, '1', 2 * 60 * 60);
      console.error('[VIPLE-LOGDROP] alert read_probe kind=' + kind + ' count=' + n + ' limit=' + PROBE_ALERT_PER_HOUR);
      PropertiesService.getScriptProperties().setProperty(
          'Q_ALERT', Utilities.formatDate(now, TIME_ZONE, "yyyy-MM-dd'T'HH:mm:ssXXX") + ' read_probe');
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
 * 先用 Drive 的 createdDate 條件只列過期的檔（查詢失敗才退回掃整個資料夾），邊掃邊丟；
 * 一次最多 PURGE_BATCH 個，執行超過 PURGE_BUDGET_MS 就收手，剩下的下次再清。回傳這次丟掉的數量。
 * 由開發者在編輯器手動執行，或由 installPurgeTrigger() 建立的每日觸發器呼叫。
 * 這就是上傳代碼的有效期：進垃圾桶之後 op=get 回 not_found。
 */
function purgeOld() {
  var startedMs = Date.now();
  var days = retentionDays_();
  var cutoff = new Date(Date.now() - days * 24 * 60 * 60 * 1000);
  var folder = folder_();
  var it = null;
  var mode = 'query';
  try {
    // Drive v2 查詢語法（DriveApp.searchFiles 用的那一套）：RFC 3339 時間。
    it = folder.searchFiles("createdDate < '" + cutoff.toISOString().replace(/\.\d{3}Z$/, 'Z') + "' and trashed = false");
    it.hasNext();
  } catch (err) {
    console.error('purgeOld: query failed, scanning folder: ' + err);
    it = folder.getFiles();
    mode = 'scan';
  }
  var n = 0;
  var stopped = '';
  while (true) {
    if (n >= PURGE_BATCH) {
      stopped = 'batch';
      break;
    }
    if (Date.now() - startedMs > PURGE_BUDGET_MS) {
      stopped = 'time';
      break;
    }
    if (!it.hasNext()) {
      break;
    }
    var f = it.next();
    if (f.isTrashed()) {
      continue;
    }
    var created = f.getDateCreated();
    if (created && created.getTime() < cutoff.getTime()) {
      f.setTrashed(true);
      n++;
    }
  }
  console.log('purgeOld: retention=' + days + 'd cutoff=' + cutoff.toISOString() + ' mode=' + mode
      + ' trashed=' + n + (stopped ? ' stopped=' + stopped + ' (rest next run)' : ''));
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
