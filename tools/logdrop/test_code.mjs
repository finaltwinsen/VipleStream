/**
 * 在本機用 Node 的 vm 執行 tools/logdrop/Code.gs。
 * 模擬 Apps Script 的 ContentService、PropertiesService、CacheService、DriveApp、
 * LockService、Utilities、ScriptApp。不連網、不讀金鑰、不打收件端。
 *
 * 執行：node tools/logdrop/test_code.mjs
 */
import fs from 'node:fs';
import path from 'node:path';
import vm from 'node:vm';
import zlib from 'node:zlib';
import {createHash, randomUUID} from 'node:crypto';
import {fileURLToPath} from 'node:url';

const root = path.resolve(path.dirname(fileURLToPath(import.meta.url)), '../..');
const codePath = path.join(root, 'tools', 'logdrop', 'Code.gs');
const world = {ms: Date.parse('2026-12-03T02:00:00.000Z')}; // 台北 10:00

function FakeDate(...args) {
  const real = args.length === 0 ? new Date(world.ms) : new Date(...args);
  Object.setPrototypeOf(real, FakeDate.prototype);
  return real;
}
FakeDate.prototype = Object.create(Date.prototype);
FakeDate.prototype.constructor = FakeDate;
FakeDate.now = function () {
  return world.ms;
};
FakeDate.parse = Date.parse;
FakeDate.UTC = Date.UTC;

const propStore = new Map();
const cacheStore = new Map();
const files = [];
const triggers = [];
const errors = [];
const logs = [];
let nextFileId = 1;
let forceSearchEmpty = false;
let createFileThrows = 0;
let tryLockFails = false;
let lockHeld = false;
// 觀察用計數：Properties 讀寫次數、解壓次數、在鎖裡算過的大雜湊、purge 每丟一個檔推進的時間。
const stats = {propReads: 0, propWrites: 0, ungzip: 0, digests: 0, digestInLock: 0};
let trashAdvanceMs = 0;

function pad(n) {
  return String(n).padStart(2, '0');
}

function formatDate(date, tz, pattern) {
  if (tz !== 'Asia/Taipei') {
    throw new Error('unexpected tz ' + tz);
  }
  const shifted = new Date(date.getTime() + 8 * 60 * 60 * 1000);
  const y = shifted.getUTCFullYear();
  const M = pad(shifted.getUTCMonth() + 1);
  const d = pad(shifted.getUTCDate());
  const H = pad(shifted.getUTCHours());
  const m = pad(shifted.getUTCMinutes());
  const s = pad(shifted.getUTCSeconds());
  const map = {
    yyyyMMdd: '' + y + M + d,
    yyyyMMddHH: '' + y + M + d + H,
    yyyyMMddHHmm: '' + y + M + d + H + m,
    'yyyyMMdd-HHmmss': '' + y + M + d + '-' + H + m + s,
    "yyyy-MM-dd'T'HH:mm:ssXXX": y + '-' + M + '-' + d + 'T' + H + ':' + m + ':' + s + '+08:00'
  };
  if (!map[pattern]) {
    throw new Error('unexpected pattern ' + pattern);
  }
  return map[pattern];
}

function signedDigest(text) {
  const buf = createHash('sha256').update(Buffer.from(String(text), 'utf8')).digest();
  const out = new Array(buf.length);
  for (let i = 0; i < buf.length; i++) {
    out[i] = buf[i] > 127 ? buf[i] - 256 : buf[i];
  }
  return out;
}

function makeFile(name, content, createdMs) {
  const file = {
    id: 'f' + (nextFileId++),
    name: name,
    content: content,
    created: new Date(createdMs),
    trashed: false,
    getName() { return file.name; },
    getId() { return file.id; },
    isTrashed() { return file.trashed; },
    setTrashed(v) {
      file.trashed = !!v;
      world.ms += trashAdvanceMs;
    },
    getDateCreated() { return file.created; },
    getSize() { return Buffer.byteLength(file.content, 'utf8'); },
    getBlob() {
      return {getDataAsString() { return file.content; }};
    }
  };
  return file;
}

function iter(list) {
  let i = 0;
  const snapshot = list.slice();
  return {
    hasNext() { return i < snapshot.length; },
    next() { return snapshot[i++]; }
  };
}

const folder = {
  getId() { return 'folder-1'; },
  createFile(name, content) {
    if (createFileThrows > 0) {
      createFileThrows--;
      throw new Error('drive down');
    }
    const file = makeFile(name, content, world.ms);
    files.push(file);
    return file;
  },
  searchFiles(query) {
    if (forceSearchEmpty) {
      return iter([]);
    }
    const created = /^createdDate < '([^']*)' and trashed = false$/.exec(String(query));
    if (created) {
      const cutoff = Date.parse(created[1]);
      assert(!isNaN(cutoff), 'bad createdDate ' + created[1]);
      return iter(files.filter(function (f) { return !f.trashed && f.created.getTime() < cutoff; }));
    }
    const m = /title contains '([^']*)'/.exec(String(query));
    assert(m, 'unexpected query ' + query);
    const needle = m ? m[1] : '';
    return iter(files.filter(function (f) { return f.name.indexOf(needle) !== -1; }));
  },
  getFiles() {
    return iter(files);
  }
};

const propsApi = {
  getProperty(k) {
    stats.propReads++;
    return propStore.has(k) ? propStore.get(k) : null;
  },
  getProperties() {
    stats.propReads++;
    const out = {};
    propStore.forEach(function (v, k) { out[k] = v; });
    return out;
  },
  setProperty(k, v) {
    stats.propWrites++;
    propStore.set(k, String(v));
  },
  setProperties(obj) {
    stats.propWrites++;
    const keys = Object.keys(obj);
    for (let i = 0; i < keys.length; i++) {
      propStore.set(String(keys[i]), String(obj[keys[i]]));
    }
  }
};

const cacheApi = {
  get(k) {
    const entry = cacheStore.get(k);
    if (!entry) {
      return null;
    }
    if (entry.expiresAt <= world.ms) {
      cacheStore.delete(k);
      return null;
    }
    return entry.value;
  },
  put(k, v, seconds) {
    cacheStore.set(k, {value: String(v), expiresAt: world.ms + Number(seconds) * 1000});
  },
  remove(k) {
    cacheStore.delete(k);
  }
};

const lockApi = {
  waitLock() { lockHeld = true; },
  tryLock() {
    if (tryLockFails) {
      return false;
    }
    lockHeld = true;
    return true;
  },
  releaseLock() { lockHeld = false; }
};

const Utilities = {
  formatDate: formatDate,
  computeDigest: function (_alg, text) {
    stats.digests++;
    if (lockHeld && String(text).length > 200) {
      stats.digestInLock++;
    }
    return signedDigest(text);
  },
  DigestAlgorithm: {SHA_256: 'SHA_256'},
  Charset: {UTF_8: 'UTF_8'},
  getUuid: function () { return randomUUID(); },
  base64Decode: function (s) {
    const str = String(s);
    if (str.length % 4 !== 0 || !/^[A-Za-z0-9+/]*={0,2}$/.test(str)) {
      throw new Error('bad base64');
    }
    return Buffer.from(str, 'base64');
  },
  newBlob: function (bytes, mime, name) {
    const buf = Buffer.isBuffer(bytes) ? bytes : Buffer.from(bytes);
    return {bytes: buf, mime: mime, name: name};
  },
  ungzip: function (blob) {
    stats.ungzip++;
    const data = zlib.gunzipSync(blob.bytes);
    return {getDataAsString() { return data.toString('utf8'); }};
  }
};

const ContentService = {
  MimeType: {JSON: 'application/json', TEXT: 'text/plain'},
  createTextOutput(text) {
    const out = {
      _text: String(text),
      _mime: null,
      setMimeType(mime) {
        this._mime = mime;
        return this;
      },
      getContent() { return this._text; }
    };
    return out;
  }
};

const ScriptApp = {
  getProjectTriggers() { return triggers.slice(); },
  newTrigger(name) {
    const spec = {name: name};
    const api = {
      timeBased() { return api; },
      everyDays(n) { spec.days = n; return api; },
      atHour(h) { spec.hour = h; return api; },
      inTimezone(tz) { spec.tz = tz; return api; },
      create() {
        triggers.push({
          spec: spec,
          getHandlerFunction() { return spec.name; }
        });
      }
    };
    return api;
  }
};

const sandbox = {
  console: {
    log() { logs.push(Array.prototype.join.call(arguments, ' ')); },
    error() {
      const parts = [];
      for (let i = 0; i < arguments.length; i++) {
        const a = arguments[i];
        parts.push(a && a.stack ? a.stack : String(a));
      }
      errors.push(parts.join(' '));
    }
  },
  Date: FakeDate,
  Math: Math,
  JSON: JSON,
  Object: Object,
  String: String,
  Number: Number,
  Boolean: Boolean,
  Array: Array,
  RegExp: RegExp,
  Error: Error,
  parseInt: parseInt,
  parseFloat: parseFloat,
  isNaN: isNaN,
  isFinite: isFinite,
  NaN: NaN,
  Infinity: Infinity,
  ContentService: ContentService,
  PropertiesService: {getScriptProperties() { return propsApi; }},
  CacheService: {getScriptCache() { return cacheApi; }},
  DriveApp: {
    getFolderById(id) {
      if (id !== 'folder-1') {
        throw new Error('missing folder ' + id);
      }
      return folder;
    },
    createFolder() { return folder; },
    getFileById(id) {
      const f = files.find(function (x) { return x.id === id; });
      if (!f) {
        throw new Error('no file ' + id);
      }
      return f;
    }
  },
  LockService: {getScriptLock() { return lockApi; }},
  Utilities: Utilities,
  ScriptApp: ScriptApp,
  MimeType: {PLAIN_TEXT: 'text/plain'}
};

vm.createContext(sandbox);
vm.runInContext(fs.readFileSync(codePath, 'utf8'), sandbox, {filename: codePath});

const READ_KEY = 'test-read-key';
const failures = [];
let seq = 0;

function check(name, fn) {
  try {
    fn();
    console.log('PASS ' + name);
  } catch (err) {
    failures.push(name);
    console.log('FAIL ' + name);
    console.log(err && err.stack ? err.stack : String(err));
  }
}

function assert(cond, msg) {
  if (!cond) {
    throw new Error(msg || 'assertion failed');
  }
}

function reset() {
  world.ms = Date.parse('2026-12-03T02:00:00.000Z');
  propStore.clear();
  propStore.set('READ_KEY', READ_KEY);
  propStore.set('FOLDER_ID', 'folder-1');
  cacheStore.clear();
  files.length = 0;
  triggers.length = 0;
  errors.length = 0;
  logs.length = 0;
  forceSearchEmpty = false;
  createFileThrows = 0;
  tryLockFails = false;
  lockHeld = false;
  trashAdvanceMs = 0;
  for (const k of Object.keys(stats)) {
    stats[k] = 0;
  }
}

function advance(ms) {
  world.ms += ms;
}

function liveFiles() {
  return files.filter(function (f) { return !f.trashed; });
}

function postRaw(contents, length) {
  const resp = sandbox.doPost({
    postData: {
      contents: contents,
      length: length === undefined ? contents.length : length
    }
  });
  const text = resp.getContent();
  assert(resp._mime === ContentService.MimeType.JSON, 'POST mime');
  try {
    return JSON.parse(text);
  } catch (err) {
    throw new Error('POST 不是 JSON: ' + text.slice(0, 200));
  }
}

function post(fields) {
  seq += 1;
  const body = Object.assign({
    v: 1,
    source: 'qt-windows',
    app_version: '2.0.399',
    encoding: 'text',
    install_id: 'T00001',
    trigger: 'manual',
    payload: 'body-' + seq + '-' + world.ms
  }, fields || {});
  return postRaw(JSON.stringify(body));
}

function get(params) {
  const resp = sandbox.doGet({parameter: params || {}});
  const text = resp.getContent();
  let json = null;
  try {
    json = JSON.parse(text);
  } catch (ignore) {
    json = null;
  }
  return {text: text, json: json, mime: resp._mime};
}

// 配額拒收：一律 retry:true；只有 install_limit 帶 hold（新上傳端延到退避上限）。
function assertHold(r, error) {
  assert(r.ok === false, JSON.stringify(r));
  assert(r.error === error, JSON.stringify(r));
  assert(r.retry === true, JSON.stringify(r));
  if (error === 'install_limit') {
    assert(r.hold === 'backoff_cap', 'install_limit hold ' + JSON.stringify(r));
  } else {
    assert(r.hold === undefined, error + ' must not hold ' + JSON.stringify(r));
  }
  assert(errors.some(function (line) { return line.indexOf('[VIPLE-LOGDROP] reject error=' + error) === 0; }), error + ' log');
  assert(!lockHeld, 'lock leaked');
}

function assertCode(code) {
  assert(typeof code === 'string' && code.length === 10, 'code length ' + code);
  assert(code.indexOf('0') < 0 && code.indexOf('1') < 0 && /[OIL]/.test(code) === false, 'ambiguous char ' + code);
  assert(new RegExp('^[' + sandbox.CODE_ALPHABET + ']{' + sandbox.CODE_LENGTH + '}$').test(code), code);
}

function bucket(prop, id) {
  const raw = propStore.get(prop);
  assert(raw, 'missing ' + prop);
  const state = JSON.parse(raw);
  return state.rows[id] || null;
}

function burst(source, install, n) {
  const codes = [];
  for (let i = 0; i < n; i++) {
    const r = post({source: source, install_id: install, payload: source + '/' + install + '/' + world.ms + '/' + i + '/' + seq});
    assert(r.ok === true && !r.duplicate, source + ' ' + install + ' #' + i + ' ' + JSON.stringify(r));
    assertCode(r.code);
    codes.push(r.code);
  }
  return codes;
}

// 每分鐘全體 20 筆。要堆出更高的時額，每 20 筆先推進 1 分鐘，否則會先撞 rate_limit。
function burstsOf20(groups) {
  const codes = [];
  let used = 0;
  for (let g = 0; g < groups.length; g++) {
    const group = groups[g];
    const got = burst(group.source, group.install, group.n);
    for (let i = 0; i < got.length; i++) {
      codes.push(got[i]);
    }
    used += group.n;
    if (used === 20) {
      advance(60 * 1000);
      used = 0;
    } else if (used > 20) {
      throw new Error('group crossed a minute bucket');
    }
  }
  if (used !== 0) {
    throw new Error('minute bucket not full: ' + used);
  }
  return codes;
}

check('sha256 有號位元組與 node crypto 一致', function () {
  reset();
  for (const sample of ['a', '資料', 'line\n# retry: 1\n']) {
    const got = sandbox.sha256Hex_(sample);
    const expect = createHash('sha256').update(Buffer.from(sample, 'utf8')).digest('hex');
    assert(got === expect, sample + ' ' + got + ' != ' + expect);
  }
});

check('正常上傳、10 碼、檔頭期限、讀取與刪除', function () {
  reset();
  const payload = 'hello log\nline two\n';
  const before = world.ms;
  const r = post({
    payload: payload,
    install_id: 'K3M9PQ7T',
    device: 'Pixel 5 / Android 15',
    note: '測試者說明',
    trigger: 'manual',
    source: 'android-glasses'
  });
  assert(r.ok === true, JSON.stringify(r));
  assertCode(r.code);
  assert(liveFiles().length === 1, 'one file');
  const file = liveFiles()[0];
  const expiresAt = before + 60 * 24 * 60 * 60 * 1000;
  const expires = sandbox.Utilities.formatDate(new sandbox.Date(expiresAt), 'Asia/Taipei', "yyyy-MM-dd'T'HH:mm:ssXXX");
  assert(file.content.indexOf('# expires: ' + expires) >= 0, file.content.split('\n').slice(0, 12).join('\n'));
  assert(file.content.indexOf('# install_id: K3M9PQ7T') >= 0, 'install header');
  assert(file.content.indexOf(payload) >= 0, 'body');
  assert(file.name.indexOf('_android-glasses_K3M9PQ7T_' + r.code + '.txt') >= 0, file.name);
  assert(/^\d{8}-\d{6}_/.test(file.name), file.name);

  const ping = get({op: 'ping'});
  assert(ping.json.ok === true && ping.json.service === 'viplestream-logdrop' && ping.json.v === 1, JSON.stringify(ping.json));

  const list = get({op: 'list', key: READ_KEY});
  assert(list.json.ok === true && list.json.total === 1, JSON.stringify(list.json));
  assert(list.json.files[0].code === r.code, JSON.stringify(list.json.files[0]));
  assert(list.json.files[0].invalid === false, 'not invalid');

  const got = get({op: 'get', key: READ_KEY, code: r.code.toLowerCase()});
  assert(got.mime === ContentService.MimeType.TEXT, 'get mime');
  assert(got.json === null && got.text.indexOf(payload) >= 0, 'get body');

  const removed = get({op: 'delete', key: READ_KEY, codes: r.code + ',' + r.code});
  assert(removed.json.ok === true, JSON.stringify(removed.json));
  assert(removed.json.deleted.length === 1 && removed.json.deleted[0] === r.code, JSON.stringify(removed.json));
  assert(removed.json.missing.length === 0, JSON.stringify(removed.json));
  const after = get({op: 'get', key: READ_KEY, code: r.code});
  assert(after.json && after.json.error === 'not_found', JSON.stringify(after.json));
  assert(lockHeld === false, 'lock');
});

check('讀取端既有錯誤碼仍在', function () {
  reset();
  assert(get({op: 'list', key: 'nope'}).json.error === 'forbidden');
  assert(get({op: 'nope', key: READ_KEY}).json.error === 'bad_op');
  assert(get({op: 'get', key: READ_KEY, code: '!!!'}).json.error === 'bad_code');
  assert(get({op: 'delete', key: READ_KEY, codes: 'bad'}).json.error === 'bad_code');
  assert(get({op: 'delete', key: READ_KEY, codes: ''}).json.error === 'bad_codes');
  assert(get({op: 'list', key: READ_KEY, id: 'abc'}).json.error === 'bad_install_id');
  assert(get({op: 'list', key: READ_KEY, before: 'not-a-date'}).json.error === 'bad_before');
  const missing = get({op: 'delete', key: READ_KEY, codes: 'ABCD23'});
  assert(missing.json.ok === true && missing.json.missing[0] === 'ABCD23' && missing.json.deleted.length === 0, JSON.stringify(missing.json));
});

check('空內容、壞欄位、壞 payload 不寫檔也不扣配額', function () {
  reset();
  assert(postRaw('').error === 'empty');
  assert(sandbox.doPost({}).getContent().indexOf('empty') >= 0);
  assert(postRaw('null').error === 'bad_request');
  assert(postRaw('123').error === 'bad_request');
  assert(postRaw('{').error === 'server_error');
  assert(post({install_id: 'short'}).error === 'bad_install_id');
  assert(post({install_id: 'bad-id!'}).error === 'bad_install_id');
  assert(post({trigger: 'Crash'}).error === 'bad_trigger');
  assert(post({v: 2}).error === 'bad_version');
  assert(post({source: 'Not Valid'}).error === 'bad_source');
  assert(post({encoding: 'gzip-base64', payload: '!!!!'}).error === 'bad_payload');
  assert(post({encoding: 'nope', payload: 'x'}).error === 'bad_payload');
  assert(post({install_id: 'no'}).retry === undefined, 'permanent has no retry');
  assert(post({install_id: 'no'}).hold === undefined, 'permanent has no hold');
  assert(liveFiles().length === 0, 'no file');
  assert(propStore.get('Q_DAY_N') == null, 'no quota');
  assert(lockHeld === false, 'lock');
});

check('超大 body 與解壓後過長回 too_large，不扣配額', function () {
  reset();
  const byLength = postRaw('{"v":1}', sandbox.MAX_REQUEST_BYTES + 1);
  assert(byLength.error === 'too_large' && byLength.retry === undefined && byLength.hold === undefined, JSON.stringify(byLength));
  const huge = 'z'.repeat(sandbox.MAX_REQUEST_BYTES + 1);
  const byContents = postRaw(huge, huge.length);
  assert(byContents.error === 'too_large', JSON.stringify(byContents));
  const prev = sandbox.MAX_TEXT_CHARS;
  sandbox.MAX_TEXT_CHARS = 20;
  try {
    const blown = post({payload: '123456789012345678901'});
    assert(blown.error === 'too_large' && blown.retry === undefined, JSON.stringify(blown));
  } finally {
    sandbox.MAX_TEXT_CHARS = prev;
  }
  assert(liveFiles().length === 0, 'no file');
  assert(propStore.get('Q_DAY_N') == null, 'quota untouched');
  assert(propStore.get('Q_ALERT') == null, 'size is not a quota alert');
});

check('gzip-base64 解得原文，含非 ASCII', function () {
  reset();
  const text = 'gzip-body-資料\n第二行\n';
  const gz = zlib.gzipSync(Buffer.from(text, 'utf8')).toString('base64');
  const r = post({encoding: 'gzip-base64', payload: gz, install_id: 'GZIP0001'});
  assert(r.ok === true, JSON.stringify(r));
  assert(liveFiles()[0].content.indexOf(text) >= 0, 'unzipped');
});

check('API 錯誤 JSON 仍收下並標 invalid', function () {
  reset();
  const r = post({payload: '{"ok":false,"error":"x"}', install_id: 'INV00001'});
  assert(r.ok === true, JSON.stringify(r));
  assert(/_invalid\.txt$/.test(liveFiles()[0].name), liveFiles()[0].name);
  const list = get({op: 'list', key: READ_KEY});
  assert(list.json.files[0].invalid === true, JSON.stringify(list.json));
  const missingVersion = post({app_version: '', payload: 'plain report', install_id: 'INV00001'});
  assert(missingVersion.ok === true, JSON.stringify(missingVersion));
  assert(liveFiles()[1].content.indexOf('# invalid: missing-app-version') >= 0, 'missing version');
});

check('同一安裝同內容含 retry 行去重：回原代碼、不寫第二檔、不扣配額', function () {
  reset();
  const first = post({payload: 'line1\nline2\n', install_id: 'DUP00001', source: 'server-windows'});
  assert(first.ok === true, JSON.stringify(first));
  const again = post({payload: 'line1\n# retry: 3 first_attempt=2026-12-03T02:00:00Z\nline2\n', install_id: 'DUP00001', source: 'server-windows'});
  assert(again.ok === true && again.duplicate === true && again.code === first.code, JSON.stringify(again));
  assert(liveFiles().length === 1, 'no second file');
  assert(propStore.get('Q_DAY_N') === '1', 'quota ' + propStore.get('Q_DAY_N'));
  assert(bucket('Q_INST', 'DUP00001').d === 1, 'install counted once');
  const row = bucket('Q_SRC', 'server-windows');
  assert(row && row.d === 1, 'source counted once');
});

check('跨安裝同內容各存一檔、各自計次', function () {
  reset();
  // 舊版 Sunshine 找不到上一份 log 時，本文是固定字串；不同安裝送出的內容完全相同。
  const body = '# exit: unclean-exit\n[VIPLE-LOGDROP] previous log unavailable\n';
  const a = post({payload: body, install_id: 'XIN00001', source: 'server-windows', trigger: 'crash'});
  const b = post({payload: body, install_id: 'XIN00002', source: 'server-windows', trigger: 'crash'});
  const anon = post({payload: body, install_id: '', source: 'server-windows', trigger: 'crash'});
  for (const r of [a, b, anon]) {
    assert(r.ok === true && r.duplicate !== true, JSON.stringify(r));
  }
  assert(a.code !== b.code && b.code !== anon.code, 'distinct codes');
  assert(liveFiles().length === 3, 'three files');
  assert(bucket('Q_CINST', 'XIN00001').d === 1 && bucket('Q_CINST', 'XIN00002').d === 1 && bucket('Q_CINST', 'anon').d === 1, 'each counted');
  // 同內容、同安裝，但 source 或 trigger 不同也各自存。
  const otherSource = post({payload: body, install_id: 'XIN00001', source: 'server-linux', trigger: 'crash'});
  const otherTrigger = post({payload: body, install_id: 'XIN00001', source: 'server-windows', trigger: 'manual'});
  assert(otherSource.ok === true && otherSource.duplicate !== true, JSON.stringify(otherSource));
  assert(otherTrigger.ok === true && otherTrigger.duplicate !== true, JSON.stringify(otherTrigger));
  assert(liveFiles().length === 5, 'five files');
  // 同一安裝、同 source、同 trigger 的重送才是重複。
  const replay = post({payload: body, install_id: 'XIN00002', source: 'server-windows', trigger: 'crash'});
  assert(replay.ok === true && replay.duplicate === true && replay.code === b.code, JSON.stringify(replay));
});

check('帶不同 note 不去重，note 寫進各自的檔頭', function () {
  reset();
  const body = 'idle server log\n';
  const plain = post({payload: body, install_id: 'NOTE0001'});
  const noted = post({payload: body, install_id: 'NOTE0001', note: '第二次：畫面卡住'});
  const noted2 = post({payload: body, install_id: 'NOTE0001', note: '第三次：聲音斷'});
  for (const r of [plain, noted, noted2]) {
    assert(r.ok === true && r.duplicate !== true, JSON.stringify(r));
  }
  assert(liveFiles().length === 3, 'three files');
  assert(liveFiles()[1].content.indexOf('# note: 第二次：畫面卡住') >= 0, 'note 2 kept');
  assert(liveFiles()[2].content.indexOf('# note: 第三次：聲音斷') >= 0, 'note 3 kept');
  const sameNote = post({payload: body, install_id: 'NOTE0001', note: '第二次：畫面卡住'});
  assert(sameNote.ok === true && sameNote.duplicate === true && sameNote.code === noted.code, JSON.stringify(sameNote));
});

check('去重在配額之前：安裝額滿後重送仍成功', function () {
  reset();
  const firstPayload = 'first-body-for-dedup\n';
  const first = post({payload: firstPayload, install_id: 'FULL0001'});
  assert(first.ok === true, JSON.stringify(first));
  for (let i = 0; i < 11; i++) {
    const r = post({install_id: 'FULL0001', payload: 'fill-' + i});
    assert(r.ok === true, JSON.stringify(r));
  }
  assert(bucket('Q_INST', 'FULL0001').h === 12, 'hour full');
  const replay = post({payload: 'first-body-for-dedup\n# retry: 9\n', install_id: 'FULL0001'});
  assert(replay.ok === true && replay.duplicate === true && replay.code === first.code, JSON.stringify(replay));
  assert(liveFiles().length === 12, 'file count');
  assert(bucket('Q_INST', 'FULL0001').h === 12, 'quota unchanged');
  const blocked = post({install_id: 'FULL0001', payload: 'brand new'});
  assertHold(blocked, 'install_limit');
  assert(liveFiles().length === 12, 'rejected write');

  advance(sandbox.DEDUP_SECONDS * 1000 + 1);
  const fresh = post({payload: firstPayload, install_id: 'FULL0001'});
  assert(fresh.ok === true && fresh.duplicate !== true && fresh.code !== first.code, JSON.stringify(fresh));
  assertCode(fresh.code);
  assert(liveFiles().length === 13, 'dedup expired');
});

check('寫檔失敗清掉去重鍵，同一份可以再送', function () {
  reset();
  createFileThrows = 1;
  const payload = 'drive-fails-once';
  const failed = post({payload: payload, install_id: 'DRV00001'});
  assert(failed.error === 'server_error' && failed.ok === false, JSON.stringify(failed));
  assert(failed.retry === undefined, 'server_error is not a hold');
  assert(!Array.from(cacheStore.keys()).some(function (k) { return k.indexOf('DK_') === 0; }), 'dedup key removed');
  assert(liveFiles().length === 0, 'no file');
  const retry = post({payload: payload, install_id: 'DRV00001'});
  assert(retry.ok === true && retry.duplicate !== true, JSON.stringify(retry));
  assert(liveFiles().length === 1, 'stored on retry');
  assert(propStore.get('Q_DAY_N') === '2', 'both attempts counted');
  assert(lockHeld === false, 'lock');
});

function dedupKeyOf(fields) {
  const f = Object.assign({install_id: 'T00001', source: 'qt-windows', trigger: 'manual', note: ''}, fields);
  return 'DK_' + sandbox.sha256Hex_(sandbox.dedupMaterial_(f.install_id, f.source, f.trigger, f.note) + sandbox.canonicalText_(f.payload));
}

check('去重鍵先寫 pending、寫檔成功才改正式；命中 pending 回可重試的 busy', function () {
  reset();
  const payload = 'pending-body\n';
  const key = dedupKeyOf({payload: payload, install_id: 'PEN00001'});
  // 模擬第一個請求剛在鎖裡登記、還在寫檔（或寫到一半被終止）。
  cacheApi.put(key, 'P:ABCDEFGHJK', sandbox.PENDING_SECONDS);
  const second = post({payload: payload, install_id: 'PEN00001'});
  assert(second.ok === false && second.error === 'busy' && second.retry === true && second.hold === undefined, JSON.stringify(second));
  assert(liveFiles().length === 0, 'no file while pending');
  assert(propStore.get('Q_DAY_N') == null, 'pending hit not counted');
  // 寫到一半被終止：pending 過期後就當新的一份。
  advance(sandbox.PENDING_SECONDS * 1000 + 1);
  const later = post({payload: payload, install_id: 'PEN00001'});
  assert(later.ok === true && later.duplicate !== true, JSON.stringify(later));
  assert(liveFiles().length === 1, 'stored after pending expired');
  const stored = cacheApi.get(key);
  assert(stored === 'C:' + later.code + ':' + liveFiles()[0].id, 'official value ' + stored);
  // 鎖裡寫的是 pending：在 createFile 時看快取。
  reset();
  let seen = null;
  const origCreate = folder.createFile;
  folder.createFile = function (name, content) {
    seen = cacheApi.get(dedupKeyOf({payload: 'inflight', install_id: 'PEN00002'}));
    return origCreate.call(folder, name, content);
  };
  try {
    const r = post({payload: 'inflight', install_id: 'PEN00002'});
    assert(r.ok === true, JSON.stringify(r));
    assert(seen === 'P:' + r.code, 'pending during write ' + seen);
  } finally {
    folder.createFile = origCreate;
  }
});

check('去重命中但檔案被刪或進垃圾桶：重送會重存', function () {
  reset();
  const payload = 'deleted-then-resent\n';
  const first = post({payload: payload, install_id: 'DEL00001'});
  assert(first.ok === true, JSON.stringify(first));
  const removed = get({op: 'delete', key: READ_KEY, codes: first.code});
  assert(removed.json.ok === true && removed.json.deleted[0] === first.code, JSON.stringify(removed.json));
  const again = post({payload: payload, install_id: 'DEL00001'});
  assert(again.ok === true && again.duplicate !== true && again.code !== first.code, JSON.stringify(again));
  assert(liveFiles().length === 1, 'restored');
  assert(get({op: 'get', key: READ_KEY, code: again.code}).text.indexOf(payload) >= 0, 'readable');
  // 檔案整個不見（getFileById 丟例外）也一樣。
  files.length = 0;
  const third = post({payload: payload, install_id: 'DEL00001'});
  assert(third.ok === true && third.duplicate !== true && third.code !== again.code, JSON.stringify(third));
  assert(liveFiles().length === 1, 'stored again');
  // 檔案還在時才回 duplicate。
  const dup = post({payload: payload, install_id: 'DEL00001'});
  assert(dup.ok === true && dup.duplicate === true && dup.code === third.code, JSON.stringify(dup));
});

check('每分鐘 20、第 21 筆 rate_limit，下一分鐘恢復', function () {
  reset();
  burst('qt-windows', 'MIN00001', 12);
  burst('qt-windows', 'MIN00002', 8);
  const blocked = post({install_id: 'MIN00003', payload: 'minute-over', source: 'server-linux'});
  assertHold(blocked, 'rate_limit');
  assert(propStore.get('Q_ALERT').indexOf('rate_limit') >= 0, propStore.get('Q_ALERT'));
  assert(liveFiles().length === 20, 'rejected not stored');
  const replay = post({install_id: 'MIN00003', payload: 'minute-over', source: 'server-linux'});
  assertHold(replay, 'rate_limit');
  assert(replay.duplicate !== true, 'reject is not deduped as success');
  advance(60 * 1000);
  const ok = post({install_id: 'MIN00003', payload: 'minute-over', source: 'server-linux'});
  assert(ok.ok === true && ok.duplicate !== true, JSON.stringify(ok));
});

check('每個安裝每小時 12、每天 20；crash 另計', function () {
  reset();
  burst('qt-windows', 'DAY00001', 12);
  const hourBlocked = post({install_id: 'DAY00001', payload: 'hour-over'});
  assertHold(hourBlocked, 'install_limit');
  const other = post({install_id: 'DAY00002', payload: 'other-install'});
  assert(other.ok === true, JSON.stringify(other));
  const crashNow = post({install_id: 'DAY00001', trigger: 'crash', payload: 'crash-while-hour-full'});
  assert(crashNow.ok === true, JSON.stringify(crashNow));
  assert(bucket('Q_INST', 'DAY00001').h === 12, 'normal hour stays');
  assert(bucket('Q_CINST', 'DAY00001').d === 1, 'crash bucket');

  advance(60 * 60 * 1000);
  burst('qt-windows', 'DAY00001', 8);
  assert(bucket('Q_INST', 'DAY00001').d === 20, 'day 20');
  assert(bucket('Q_INST', 'DAY00001').h === 8, 'new hour count');
  const dayBlocked = post({install_id: 'DAY00001', payload: 'day-over'});
  assertHold(dayBlocked, 'install_limit');
  assert(bucket('Q_INST', 'DAY00001').d === 20, 'rejected not counted');
  const crashLater = post({install_id: 'DAY00001', trigger: 'crash', payload: 'crash-while-day-full'});
  assert(crashLater.ok === true, JSON.stringify(crashLater));
  assert(bucket('Q_CINST', 'DAY00001').d === 2, 'crash day separate');
});

check('沒有安裝代碼的上傳共用 anon', function () {
  reset();
  const r = post({install_id: ''});
  assert(r.ok === true, JSON.stringify(r));
  assert(bucket('Q_INST', 'anon').d === 1, 'anon counted');
  assert(liveFiles()[0].name.indexOf('_anon_') >= 0, liveFiles()[0].name);
});

check('已知 source 每小時 40 後 source_limit', function () {
  reset();
  // 兩個滿分鐘：12+8，再 4+12+4。qt-windows 合計 40，全體小時仍低於 60。
  burstsOf20([
    {source: 'qt-windows', install: 'SRC00001', n: 12},
    {source: 'qt-windows', install: 'SRC00002', n: 8},
    {source: 'qt-windows', install: 'SRC00002', n: 4},
    {source: 'qt-windows', install: 'SRC00003', n: 12},
    {source: 'qt-windows', install: 'SRC00004', n: 4}
  ]);
  assert(propStore.get('Q_HOUR_N') === '40', propStore.get('Q_HOUR_N'));
  const blocked = post({source: 'qt-windows', install_id: 'SRC00005', payload: 'source-over'});
  assertHold(blocked, 'source_limit');
  assert(liveFiles().length === 40, 'not stored');
  const otherSource = post({source: 'server-windows', install_id: 'SRC00005', payload: 'other-source'});
  assert(otherSource.ok === true, JSON.stringify(otherSource));
});

check('未知 source 共用一桶，每小時 6', function () {
  reset();
  for (let i = 0; i < 6; i++) {
    const r = post({source: 'custom-device', install_id: 'UNK00001', payload: 'unk-' + i});
    assert(r.ok === true, JSON.stringify(r));
  }
  const blocked = post({source: 'another-name', install_id: 'UNK00002', payload: 'unk-over'});
  assertHold(blocked, 'source_limit');
  assert(bucket('Q_SRC', '*').h === 6, 'shared unknown bucket');
  const known = post({source: 'android', install_id: 'UNK00002', payload: 'known-still-ok'});
  assert(known.ok === true, JSON.stringify(known));
});

check('全體每小時 60 後 global_limit，讀取與 crash 不受影響', function () {
  reset();
  const codes = burstsOf20([
    {source: 'qt-windows', install: 'T20001', n: 12},
    {source: 'qt-windows', install: 'T20002', n: 8},
    {source: 'qt-windows', install: 'T20002', n: 4},
    {source: 'qt-windows', install: 'T20003', n: 12},
    {source: 'qt-windows', install: 'T20004', n: 4},
    {source: 'server-windows', install: 'T20005', n: 12},
    {source: 'server-windows', install: 'T20006', n: 8}
  ]);
  assert(codes.length === 60, 'sixty stored');
  assert(propStore.get('Q_HOUR_N') === '60', propStore.get('Q_HOUR_N'));
  const blocked = post({source: 'qt-linux', install_id: 'T20007', payload: 'global-over-secret-body'});
  assertHold(blocked, 'global_limit');
  assert(/^\d{4}-\d{2}-\d{2}T\d{2}:\d{2}:\d{2}\+08:00 global_limit$/.test(propStore.get('Q_ALERT')), propStore.get('Q_ALERT'));
  assert(errors[errors.length - 1].indexOf('global-over-secret-body') < 0, 'alert has no payload');
  assert(liveFiles().length === 60, 'reject did not store');

  const ping = get({op: 'ping'});
  assert(ping.json.ok === true, JSON.stringify(ping.json));
  const list = get({op: 'list', key: READ_KEY, n: '5'});
  assert(list.json.ok === true && list.json.total === 60 && list.json.files.length === 5, JSON.stringify({total: list.json.total, n: list.json.files.length}));
  const got = get({op: 'get', key: READ_KEY, code: codes[0]});
  assert(got.text.indexOf('T20001') >= 0, 'get during global limit');
  const removed = get({op: 'delete', key: READ_KEY, codes: codes[0]});
  assert(removed.json.ok === true && removed.json.deleted[0] === codes[0], JSON.stringify(removed.json));
  assert(get({op: 'get', key: READ_KEY, code: codes[0]}).json.error === 'not_found');
  assert(get({op: 'list', key: READ_KEY, n: '1'}).json.total === 59, 'list after delete');

  const still = post({source: 'android-quest', install_id: 'T20008', payload: 'still-blocked'});
  assertHold(still, 'global_limit');
  const crash = post({source: 'android-quest', install_id: 'T20008', trigger: 'crash', payload: 'crash-separate-quota'});
  assert(crash.ok === true, JSON.stringify(crash));
  assert(propStore.get('Q_HOUR_N') === '60', 'normal hour unchanged by crash');
  assert(propStore.get('Q_CHOUR_N') === '1', 'crash hour');
  assert(get({op: 'ping'}).json.ok === true, 'ping still ok');
});

check('全體每日上限用暫時調低的常數，讀取仍可用', function () {
  reset();
  const prevDay = sandbox.MAX_PER_DAY;
  const prevMin = sandbox.MAX_PER_MINUTE;
  sandbox.MAX_PER_DAY = 2;
  sandbox.MAX_PER_MINUTE = 100;
  try {
    assert(post({install_id: 'DLY00001', payload: 'd1'}).ok === true);
    assert(post({install_id: 'DLY00002', payload: 'd2'}).ok === true);
    const blocked = post({install_id: 'DLY00003', payload: 'd3'});
    assertHold(blocked, 'daily_limit');
    assert(get({op: 'list', key: READ_KEY}).json.total === 2, 'list during daily limit');
    assert(get({op: 'ping'}).json.ok === true);
    const crash = post({install_id: 'DLY00003', trigger: 'crash', payload: 'crash-d'});
    assert(crash.ok === true, JSON.stringify(crash));
    assert(propStore.get('Q_DAY_N') === '2', 'crash did not use normal day');
  } finally {
    sandbox.MAX_PER_DAY = prevDay;
    sandbox.MAX_PER_MINUTE = prevMin;
  }
});

check('追蹤表滿時溢位桶用獨立較大的上限，滿了回 overflow_limit 不 hold', function () {
  reset();
  const prev = sandbox.MAX_TRACKED_INSTALLS;
  sandbox.MAX_TRACKED_INSTALLS = 2;
  try {
    assert(post({install_id: 'T80001', payload: 'tracked-a'}).ok === true);
    assert(post({install_id: 'T80002', payload: 'tracked-b'}).ok === true);
    // 單一安裝每小時 12；溢位桶要能收超過 12 份（正式上限每小時 40）。
    let sent = 2;
    for (let i = 0; i < sandbox.MAX_OVERFLOW_PER_HOUR; i++) {
      const id = 'T9' + String(i).padStart(4, '0');
      const r = post({install_id: id, payload: 'overflow-' + i, source: i % 2 ? 'qt-windows' : 'qt-linux'});
      assert(r.ok === true, id + ' ' + JSON.stringify(r));
      sent++;
      if (sent % 20 === 0) {
        advance(60 * 1000);
      }
    }
    const state = JSON.parse(propStore.get('Q_INST'));
    assert(state.ovH === sandbox.MAX_OVERFLOW_PER_HOUR && state.ovD === sandbox.MAX_OVERFLOW_PER_HOUR, JSON.stringify({ovH: state.ovH, ovD: state.ovD}));
    assert(Object.keys(state.rows).length === 2, 'only two tracked');
    assert(sandbox.MAX_OVERFLOW_PER_HOUR > sandbox.MAX_PER_INSTALL_PER_HOUR, 'overflow larger than one install');
    assert(sandbox.MAX_OVERFLOW_PER_DAY > sandbox.MAX_PER_INSTALL_PER_DAY, 'overflow day larger than one install');
    const blocked = post({install_id: 'T90099', payload: 'overflow-full', source: 'android'});
    assertHold(blocked, 'overflow_limit');
    const trackedAgain = post({install_id: 'T80001', payload: 'tracked-a2', source: 'android'});
    assert(trackedAgain.ok === true, JSON.stringify(trackedAgain));
  } finally {
    sandbox.MAX_TRACKED_INSTALLS = prev;
  }
});

check('換日後全體計數歸零', function () {
  reset();
  assert(post({payload: 'today', install_id: 'ROLL0001'}).ok === true);
  assert(propStore.get('Q_DAY') === '20261203', propStore.get('Q_DAY'));
  advance(24 * 60 * 60 * 1000);
  const next = post({payload: 'tomorrow', install_id: 'ROLL0001'});
  assert(next.ok === true, JSON.stringify(next));
  assert(propStore.get('Q_DAY') === '20261204', propStore.get('Q_DAY'));
  assert(propStore.get('Q_DAY_N') === '1', propStore.get('Q_DAY_N'));
  assert(bucket('Q_INST', 'ROLL0001').d === 1, 'install day reset');
});

check('title contains 找不到時改掃整資料夾，舊 6 碼仍可讀', function () {
  reset();
  const code = 'U239BF';
  files.push(makeFile('20261130-120000_qt-windows_T60001_' + code + '.txt', 'old-six-body\n', world.ms - 1000));
  forceSearchEmpty = true;
  const viaScan = get({op: 'get', key: READ_KEY, code: code.toLowerCase()});
  assert(viaScan.json === null && viaScan.text.indexOf('old-six-body') >= 0, viaScan.text.slice(0, 80));
  forceSearchEmpty = false;
  const viaSearch = get({op: 'get', key: READ_KEY, code: code});
  assert(viaSearch.text.indexOf('old-six-body') >= 0, 'search path');
  const list = get({op: 'list', key: READ_KEY});
  assert(list.json.total === 1 && list.json.files[0].code === code, JSON.stringify(list.json));
});

check('過期只靠 purgeOld 進垃圾桶，檔案還在時 get 成功', function () {
  reset();
  const kept = post({payload: 'still-valid', install_id: 'PUR00001'});
  assert(kept.ok === true, JSON.stringify(kept));
  files.push(makeFile(
    '20200101-000000_qt-windows_PUR00001_OLDCODE1.txt',
    'expired-body\n',
    world.ms - 61 * 24 * 60 * 60 * 1000
  ));
  const beforePurge = get({op: 'get', key: READ_KEY, code: 'OLDCODE1'});
  assert(beforePurge.text.indexOf('expired-body') >= 0, 'present file is readable');
  const n = sandbox.purgeOld();
  assert(n === 1, 'trashed ' + n);
  assert(get({op: 'get', key: READ_KEY, code: 'OLDCODE1'}).json.error === 'not_found');
  assert(get({op: 'get', key: READ_KEY, code: kept.code}).text.indexOf('still-valid') >= 0, 'recent kept');
  assert(sandbox.installPurgeTrigger() === true, 'trigger created');
  assert(sandbox.installPurgeTrigger() === false, 'trigger once');
  assert(triggers.length === 1 && triggers[0].spec.hour === 4 && triggers[0].spec.tz === 'Asia/Taipei', 'daily 04:00');
});

check('自訂保存天數寫進檔頭，purge 依這個天數', function () {
  reset();
  propStore.set('RETENTION_DAYS', '7');
  const before = world.ms;
  const r = post({payload: 'week', install_id: 'RET00001'});
  const expires = sandbox.Utilities.formatDate(
    new sandbox.Date(before + 7 * 24 * 60 * 60 * 1000),
    'Asia/Taipei',
    "yyyy-MM-dd'T'HH:mm:ssXXX"
  );
  assert(liveFiles()[0].content.indexOf('# expires: ' + expires) >= 0, 'header days');
  files.push(makeFile(
    '20261201-000000_qt-windows_RET00001_WEEKOLD1.txt',
    'eight-days\n',
    world.ms - 8 * 24 * 60 * 60 * 1000
  ));
  assert(sandbox.purgeOld() === 1, '8d file trashed at retention 7');
  assert(get({op: 'get', key: READ_KEY, code: r.code}).text.indexOf('week') >= 0, 'new file kept');
});

check('錯誤金鑰與不存在的代碼用 cache 計次：不拿鎖、不寫 Properties，每小時告警一次', function () {
  reset();
  let locks = 0;
  const origTry = lockApi.tryLock;
  const origWait = lockApi.waitLock;
  lockApi.tryLock = function () { locks++; return origTry.call(lockApi); };
  lockApi.waitLock = function () { locks++; return origWait.call(lockApi); };
  try {
    for (let i = 0; i < 99; i++) {
      const r = get({op: 'list', key: i % 2 === 0 ? 'wrong' : ''});
      assert(r.json.error === 'forbidden', JSON.stringify(r.json));
    }
    assert(stats.propWrites === 0, 'no property writes: ' + stats.propWrites);
    assert(locks === 0, 'no lock: ' + locks);
    assert(propStore.get('Q_PROBE_N') == null && propStore.get('Q_ALERT') == null, 'no probe properties');
    assert(get({op: 'list', key: 'wrong'}).json.error === 'forbidden');
    const probeErrors = errors.filter(function (line) { return line.indexOf('read_probe') >= 0; });
    assert(probeErrors.length === 1, probeErrors.join('\n'));
    assert(propStore.get('Q_ALERT').indexOf('read_probe') >= 0, propStore.get('Q_ALERT'));
    assert(stats.propWrites === 1, 'alert written once: ' + stats.propWrites);
    const listed = get({op: 'list', key: READ_KEY});
    assert(listed.json.ok === true && listed.json.total === 0, JSON.stringify(listed.json));
    for (let i = 0; i < 20; i++) {
      assert(get({op: 'get', key: READ_KEY, code: 'NOSUCH1'}).json.error === 'not_found');
    }
    assert(errors.filter(function (line) { return line.indexOf('read_probe') >= 0; }).length === 1, 'no second alert');
    assert(stats.propWrites === 1, 'no more writes: ' + stats.propWrites);
    assert(locks === 0, 'still no lock');
    // 下一小時重新計次。
    advance(60 * 60 * 1000);
    assert(get({op: 'list', key: 'wrong'}).json.error === 'forbidden');
    assert(cacheApi.get('PROBE_2026120311') === '1', String(cacheApi.get('PROBE_2026120311')));
  } finally {
    lockApi.tryLock = origTry;
    lockApi.waitLock = origWait;
  }
  assert(get({op: 'ping'}).json.ok === true, 'ping');
});

check('doGet 讀 READ_KEY 失敗回 server_error JSON', function () {
  reset();
  const orig = propsApi.getProperty;
  propsApi.getProperty = function () { throw new Error('properties quota'); };
  try {
    const r = get({op: 'list', key: READ_KEY});
    assert(r.json && r.json.ok === false && r.json.error === 'server_error', r.text);
    assert(get({op: 'ping'}).json.ok === true, 'ping does not read properties');
  } finally {
    propsApi.getProperty = orig;
  }
});

check('雜湊在鎖外算；canonicalText_ 只處理開頭', function () {
  reset();
  const big = 'x'.repeat(300) + '\n' + 'log line\n'.repeat(20000);
  const r = post({payload: big, install_id: 'HSH00001'});
  assert(r.ok === true, JSON.stringify(r));
  assert(stats.digests >= 2, 'digest ran');
  assert(stats.digestInLock === 0, 'large digest inside lock: ' + stats.digestInLock);
  // 開頭的 retry 行會去掉；超過開頭範圍的同字樣行原樣保留（client 只插在最前面）。
  const head = sandbox.CANONICAL_HEAD_CHARS;
  const pre = '# summary: s\n# retry: 2 first_attempt=x\nbody\n';
  assert(sandbox.canonicalText_(pre) === '# summary: s\nbody\n', sandbox.canonicalText_(pre));
  const filler = 'a'.repeat(head) + '\n';
  const late = pre + filler + '# retry: 9\ntail\n';
  assert(sandbox.canonicalText_(late) === '# summary: s\nbody\n' + filler + '# retry: 9\ntail\n', 'late retry kept');
  // 開頭範圍內沒有換行：不動。
  const noNl = 'b'.repeat(head + 10);
  assert(sandbox.canonicalText_(noNl) === noNl, 'no newline in head');
  // 切點落在開頭範圍內最後一個換行：那一行之後的內容原樣接上。
  const edge = '# retry: 1\n' + 'c'.repeat(head) + '\nrest';
  assert(sandbox.canonicalText_(edge) === 'c'.repeat(head) + '\nrest', 'edge');
  // 不對整份 split：8 Mi 個換行也很快（舊版 40 Mi 換行在鎖裡跑了約 5 秒）。
  const lines = '\n'.repeat(sandbox.MAX_TEXT_CHARS);
  const t0 = process.hrtime.bigint();
  const out = sandbox.canonicalText_(lines);
  const ms = Number(process.hrtime.bigint() - t0) / 1e6;
  assert(out.length === lines.length, 'unchanged length');
  assert(ms < 200, 'canonicalText_ took ' + ms + ' ms');
});

function fillGlobalHour(crash) {
  const hour = sandbox.Utilities.formatDate(new sandbox.Date(world.ms), 'Asia/Taipei', 'yyyyMMddHH');
  propStore.set(crash ? 'Q_CHOUR' : 'Q_HOUR', hour);
  propStore.set(crash ? 'Q_CHOUR_N' : 'Q_HOUR_N', String(crash ? sandbox.MAX_CRASH_PER_HOUR : sandbox.MAX_PER_HOUR));
}

check('全體額度已滿：不解壓、不雜湊、不拿鎖就拒絕（含 gzip 炸彈）', function () {
  reset();
  fillGlobalHour(false);
  let waits = 0;
  const origWait = lockApi.waitLock;
  lockApi.waitLock = function () { waits++; return origWait.call(lockApi); };
  try {
    const bomb = zlib.gzipSync(Buffer.alloc(32 * 1024 * 1024, 10)).toString('base64');
    assert(bomb.length < 100 * 1024, 'bomb is small: ' + bomb.length);
    const r = post({encoding: 'gzip-base64', payload: bomb, install_id: 'BOMB0001'});
    assertHold(r, 'global_limit');
    assert(stats.ungzip === 0, 'ungzip ran ' + stats.ungzip);
    assert(stats.digests === 0, 'digest ran ' + stats.digests);
    assert(waits === 0, 'lock taken ' + waits);
    assert(errors.some(function (l) { return l.indexOf('stage=early') >= 0; }), 'early log');
    // crash 有自己的額度，不受一般額度影響。
    const crash = post({trigger: 'crash', payload: 'crash-ok', install_id: 'BOMB0001'});
    assert(crash.ok === true, JSON.stringify(crash));
  } finally {
    lockApi.waitLock = origWait;
  }
});

check('gzip 宣告長度超過上限不解壓；多 member 繞過宣告的解完比字數、不雜湊', function () {
  reset();
  const bomb = zlib.gzipSync(Buffer.alloc(sandbox.MAX_GZIP_ISIZE + 1, 10)).toString('base64');
  const r = post({encoding: 'gzip-base64', payload: bomb, install_id: 'BOMB0002'});
  assert(r.ok === false && r.error === 'too_large' && r.retry === undefined, JSON.stringify(r));
  assert(stats.ungzip === 0, 'not decompressed');
  assert(stats.digests === 0, 'not hashed');
  // 第一個 member 很大、最後一個 member 很小：尾端宣告騙過檢查，解完仍依字數拒絕。
  const big = zlib.gzipSync(Buffer.alloc(sandbox.MAX_TEXT_CHARS + 1, 65));
  const tiny = zlib.gzipSync(Buffer.from('x'));
  const multi = Buffer.concat([big, tiny]).toString('base64');
  const r2 = post({encoding: 'gzip-base64', payload: multi, install_id: 'BOMB0002'});
  assert(r2.ok === false && r2.error === 'too_large', JSON.stringify(r2));
  assert(stats.ungzip === 1, 'decompressed once');
  assert(stats.digests === 0, 'too large is not hashed');
  assert(liveFiles().length === 0 && propStore.get('Q_DAY_N') == null, 'nothing stored or counted');
  // 4 MiB 的正常 log 照收（client 的實際上限）。
  const log = Buffer.alloc(4 * 1024 * 1024, 'log line 資料\n');
  const ok = post({encoding: 'gzip-base64', payload: zlib.gzipSync(log).toString('base64'), install_id: 'BOMB0002'});
  assert(ok.ok === true, JSON.stringify(ok));
});

check('MAX_TEXT_CHARS 依 client 上限：4 MiB log 的兩倍', function () {
  assert(sandbox.MAX_TEXT_CHARS === 8 * 1024 * 1024, String(sandbox.MAX_TEXT_CHARS));
  assert(sandbox.MAX_REQUEST_BYTES === 8 * 1024 * 1024, String(sandbox.MAX_REQUEST_BYTES));
  assert(sandbox.MAX_GZIP_ISIZE >= sandbox.MAX_TEXT_CHARS, 'isize >= chars');
  const qt = fs.readFileSync(path.join(root, 'moonlight-qt', 'app', 'backend', 'logdrop.cpp'), 'utf8');
  const sun = fs.readFileSync(path.join(root, 'Sunshine', 'src', 'logdrop.cpp'), 'utf8');
  const java = fs.readFileSync(path.join(root, 'moonlight-android', 'app', 'src', 'main', 'java', 'com', 'limelight', 'utils', 'LogDrop.java'), 'utf8');
  assert(/kLogTailBytes = 4LL \* 1024LL \* 1024LL;/.test(qt), 'qt 4 MiB');
  assert(/kCurrentTailBytes = 4ull \* 1024ull \* 1024ull;/.test(sun), 'sunshine 4 MiB');
  assert(/kPreviousTailBytes = 2ull \* 1024ull \* 1024ull;/.test(sun), 'sunshine previous 2 MiB');
  assert(/kSmallCurrentBytes = 256ull \* 1024ull;/.test(sun), 'sunshine small current');
  assert(/LOGCAT_LIMIT = 4 \* 1024 \* 1024;/.test(java), 'android 4 MiB');
});

check('拒收時 Q_ALERT 每小時最多寫一次；只有 install_limit 帶 hold', function () {
  reset();
  fillGlobalHour(false);
  const writesBefore = stats.propWrites;
  for (let i = 0; i < 5; i++) {
    assertHold(post({payload: 'r' + i, install_id: 'ALR00001'}), 'global_limit');
  }
  assert(stats.propWrites - writesBefore === 1, 'alert writes ' + (stats.propWrites - writesBefore));
  assert(/ global_limit$/.test(propStore.get('Q_ALERT')), propStore.get('Q_ALERT'));
  assert(errors.filter(function (l) { return l.indexOf('reject error=global_limit') >= 0; }).length === 5, 'each reject logged');
  advance(60 * 60 * 1000);
  fillGlobalHour(false);
  assertHold(post({payload: 'next-hour', install_id: 'ALR00001'}), 'global_limit');
  assert(stats.propWrites - writesBefore === 2, 'next hour writes again');
  // install_limit 才 hold。
  reset();
  burst('qt-windows', 'ALR00002', 12);
  const inst = post({install_id: 'ALR00002', payload: 'inst-over'});
  assert(inst.error === 'install_limit' && inst.retry === true && inst.hold === 'backoff_cap', JSON.stringify(inst));
});

check('purgeOld 用 createdDate 只列過期檔，並有時間預算', function () {
  reset();
  const day = 24 * 60 * 60 * 1000;
  for (let i = 0; i < 30; i++) {
    files.push(makeFile('2026090' + (i % 9) + '-000000_qt-windows_PUR' + String(i).padStart(5, '0') + '_OLD' + String(i).padStart(5, '0') + '.txt', 'old\n', world.ms - 70 * day - i * 1000));
  }
  const fresh = post({payload: 'fresh', install_id: 'PUR00099'});
  assert(fresh.ok === true, JSON.stringify(fresh));
  let scanned = 0;
  const origGet = folder.getFiles;
  folder.getFiles = function () { scanned++; return origGet.call(folder); };
  // 每丟一個檔推進 20 秒：預算 4 分鐘，第 13 個之前就要收手。
  trashAdvanceMs = 20 * 1000;
  try {
    const n = sandbox.purgeOld();
    assert(n > 0 && n < 30, 'partial ' + n);
    assert(n <= Math.ceil(sandbox.PURGE_BUDGET_MS / trashAdvanceMs) + 1, 'budget respected ' + n);
    assert(scanned === 0, 'used query, not a folder scan');
    assert(logs.some(function (l) { return l.indexOf('stopped=time') >= 0 && l.indexOf('mode=query') >= 0; }), logs.join('\n'));
    trashAdvanceMs = 0;
    const rest = sandbox.purgeOld();
    assert(n + rest === 30, 'rest next run ' + rest);
    assert(get({op: 'get', key: READ_KEY, code: fresh.code}).text.indexOf('fresh') >= 0, 'fresh kept');
  } finally {
    folder.getFiles = origGet;
    trashAdvanceMs = 0;
  }
  // 查詢失敗就退回掃整個資料夾。
  reset();
  files.push(makeFile('20200101-000000_qt-windows_PUR00001_OLDQ0001.txt', 'old\n', world.ms - 70 * day));
  const origSearch = folder.searchFiles;
  folder.searchFiles = function (q) {
    if (String(q).indexOf('createdDate') >= 0) {
      throw new Error('unsupported query');
    }
    return origSearch.call(folder, q);
  };
  try {
    assert(sandbox.purgeOld() === 1, 'fallback scan');
    assert(logs.some(function (l) { return l.indexOf('mode=scan') >= 0; }), 'scan mode logged');
  } finally {
    folder.searchFiles = origSearch;
  }
});

check('三個上傳端只對 install_limit 延到退避上限，且只等 next_ms、不等重啟', function () {
  const qtPolicy = fs.readFileSync(path.join(root, 'moonlight-qt', 'app', 'backend', 'logdrop_policy.h'), 'utf8');
  const sunPolicy = fs.readFileSync(path.join(root, 'Sunshine', 'src', 'logdrop_policy.h'), 'utf8');
  const javaPolicy = fs.readFileSync(path.join(root, 'moonlight-android', 'app', 'src', 'main', 'java', 'com', 'limelight', 'utils', 'LogDropPolicy.java'), 'utf8');
  const qt = fs.readFileSync(path.join(root, 'moonlight-qt', 'app', 'backend', 'logdrop.cpp'), 'utf8');
  const sun = fs.readFileSync(path.join(root, 'Sunshine', 'src', 'logdrop.cpp'), 'utf8');
  const java = fs.readFileSync(path.join(root, 'moonlight-android', 'app', 'src', 'main', 'java', 'com', 'limelight', 'utils', 'LogDrop.java'), 'utf8');
  const sunTest = fs.readFileSync(path.join(root, 'Sunshine', 'tests', 'unit', 'test_logdrop_policy.cpp'), 'utf8');
  function body(src, sig) {
    const at = src.indexOf(sig);
    assert(at >= 0, 'missing ' + sig);
    const open = src.indexOf('{', at);
    const close = src.indexOf('}', open);
    return src.substring(open + 1, close).replace(/\s+/g, ' ').trim();
  }
  const cpp = 'return error == "install_limit";';
  assert(body(qtPolicy, 'inline bool hold_for_backoff_cap(') === cpp, 'qt ' + body(qtPolicy, 'inline bool hold_for_backoff_cap('));
  assert(body(sunPolicy, 'inline bool hold_for_backoff_cap(') === cpp, 'sun policy');
  assert(body(javaPolicy, 'static boolean holdForBackoffCap(') === 'return "install_limit".equals(error);', 'java policy');
  for (const src of [qtPolicy, sunPolicy, javaPolicy, qt, sun, java]) {
    assert(src.indexOf('hold_until_restart') < 0 && src.indexOf('holdUntilRestart') < 0, 'old hold fn left');
  }
  // 延後的那份照 next_ms 排程：補送掃描不能因為 hold 就跳過。
  assert(!/if \(meta\.hold\)\s*\{\s*continue;/.test(qt), 'qt skips hold');
  assert(!/if \(rec\.hold\)\s*\{\s*continue;/.test(sun), 'sun skips hold');
  assert(!/if \(meta\.hold\)\s*\{\s*continue;/.test(java), 'java skips hold');
  assert(/hold_for_backoff_cap\([^]*?meta\.nextMs = QDateTime::currentMSecsSinceEpoch\(\) \+ logdrop_policy::kBackoffCapMs;/.test(qt), 'qt waits cap');
  assert(/hold_for_backoff_cap\(result\.error\)[^]*?rec\.next_ms = wall_now_ms\(\) \+ logdrop_policy::kBackoffCapMs;/.test(sun), 'sun waits cap');
  assert(/holdForBackoffCap\(error\)[^]*?meta\.nextMs = System\.currentTimeMillis\(\) \+ LogDropPolicy\.BACKOFF_CAP_MS;/.test(java), 'java waits cap');
  assert(qt.indexOf('spool held reason=') >= 0 && qt.indexOf('clearHoldsUnlocked') >= 0, 'qt spool');
  assert(sun.indexOf('spool held reason=') >= 0 && sun.indexOf('clear_holds_locked') >= 0, 'sun spool');
  assert(java.indexOf('spool held reason=') >= 0 && java.indexOf('clearHolds(') >= 0, 'java spool');
  assert(sunTest.indexOf('OnlyInstallLimitWaitsForBackoffCap') >= 0, 'sunshine unit');
  for (const permanent of ['empty', 'too_large', 'bad_install_id', 'bad_trigger', 'bad_version', 'bad_source', 'bad_payload', 'bad_request']) {
    assert(qtPolicy.indexOf('"' + permanent + '"') >= 0, permanent);
    assert(sunPolicy.indexOf('"' + permanent + '"') >= 0, permanent);
    assert(javaPolicy.indexOf('"' + permanent + '"') >= 0, permanent);
  }
  // 收件端新增的可重試錯誤不可被上傳端當成永久性（舊版也一樣：永久性是白名單）。
  for (const retryable of ['busy', 'overflow_limit']) {
    assert(sunPolicy.indexOf('"' + retryable + '"') < 0 && qtPolicy.indexOf('"' + retryable + '"') < 0 && javaPolicy.indexOf('"' + retryable + '"') < 0, retryable);
  }
});

if (failures.length) {
  console.log(failures.length + ' failed');
  process.exit(1);
}
console.log('all passed');
