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
    setTrashed(v) { file.trashed = !!v; },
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
    const m = /title contains '([^']*)'/.exec(String(query));
    const needle = m ? m[1] : '';
    return iter(files.filter(function (f) { return f.name.indexOf(needle) !== -1; }));
  },
  getFiles() {
    return iter(files);
  }
};

const propsApi = {
  getProperty(k) {
    return propStore.has(k) ? propStore.get(k) : null;
  },
  setProperty(k, v) {
    propStore.set(k, String(v));
  },
  setProperties(obj) {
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
  computeDigest: function (_alg, text) { return signedDigest(text); },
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
    createFolder() { return folder; }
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

function assertHold(r, error) {
  assert(r.ok === false, JSON.stringify(r));
  assert(r.error === error, JSON.stringify(r));
  assert(r.retry === true, JSON.stringify(r));
  assert(r.hold === 'next_launch', JSON.stringify(r));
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

check('同內容含 retry 行去重：回原代碼、不寫第二檔、不扣配額', function () {
  reset();
  const first = post({payload: 'line1\nline2\n', install_id: 'DUP00001', source: 'server-windows'});
  assert(first.ok === true, JSON.stringify(first));
  const again = post({payload: 'line1\n# retry: 3\nline2\n', install_id: 'DUP00002', source: 'android'});
  assert(again.ok === true && again.duplicate === true && again.code === first.code, JSON.stringify(again));
  assert(liveFiles().length === 1, 'no second file');
  assert(propStore.get('Q_DAY_N') === '1', 'quota ' + propStore.get('Q_DAY_N'));
  assert(bucket('Q_INST', 'DUP00001').d === 1, 'first install counted once');
  assert(bucket('Q_INST', 'DUP00002') === null, 'duplicate did not count the other install');
  const row = bucket('Q_SRC', 'server-windows');
  assert(row && row.d === 1, 'source counted once');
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
  const key = 'DH_' + sandbox.sha256Hex_(sandbox.canonicalText_(payload));
  assert(cacheApi.get(key) === null, 'dedup key removed');
  assert(liveFiles().length === 0, 'no file');
  const retry = post({payload: payload, install_id: 'DRV00001'});
  assert(retry.ok === true && retry.duplicate !== true, JSON.stringify(retry));
  assert(liveFiles().length === 1, 'stored on retry');
  assert(propStore.get('Q_DAY_N') === '2', 'both attempts counted');
  assert(lockHeld === false, 'lock');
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

check('超過追蹤上限的安裝進溢位桶', function () {
  reset();
  const prev = sandbox.MAX_TRACKED_INSTALLS;
  sandbox.MAX_TRACKED_INSTALLS = 2;
  try {
    assert(post({install_id: 'T80001', payload: 'tracked-a'}).ok === true);
    assert(post({install_id: 'T80002', payload: 'tracked-b'}).ok === true);
    for (let i = 0; i < 12; i++) {
      const id = 'T9' + String(i).padStart(4, '0');
      const r = post({install_id: id, payload: 'overflow-' + i});
      assert(r.ok === true, id + ' ' + JSON.stringify(r));
    }
    const state = JSON.parse(propStore.get('Q_INST'));
    assert(state.ovH === 12 && state.ovD === 12, JSON.stringify(state));
    assert(Object.keys(state.rows).length === 2, 'only two tracked');
    const blocked = post({install_id: 'T90099', payload: 'overflow-full'});
    assertHold(blocked, 'install_limit');
    const trackedAgain = post({install_id: 'T80001', payload: 'tracked-a2'});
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

check('錯誤金鑰與不存在的代碼每小時滿 100 次只告警一次', function () {
  reset();
  for (let i = 0; i < 100; i++) {
    const r = get({op: 'list', key: i % 2 === 0 ? 'wrong' : ''});
    assert(r.json.error === 'forbidden', JSON.stringify(r.json));
  }
  const probeErrors = errors.filter(function (line) { return line.indexOf('read_probe') >= 0; });
  assert(probeErrors.length === 1, probeErrors.join('\n'));
  assert(propStore.get('Q_PROBE_N') === '100', propStore.get('Q_PROBE_N'));
  assert(propStore.get('Q_ALERT').indexOf('read_probe') >= 0, propStore.get('Q_ALERT'));
  const listed = get({op: 'list', key: READ_KEY});
  assert(listed.json.ok === true && listed.json.total === 0, JSON.stringify(listed.json));
  const extra = get({op: 'get', key: READ_KEY, code: 'NOSUCH1'});
  assert(extra.json.error === 'not_found', JSON.stringify(extra.json));
  assert(errors.filter(function (line) { return line.indexOf('read_probe') >= 0; }).length === 1, 'no second alert');
  assert(propStore.get('Q_PROBE_N') === '101', propStore.get('Q_PROBE_N'));

  const before = propStore.get('Q_PROBE_N');
  tryLockFails = true;
  const skipped = get({op: 'list', key: 'wrong'});
  assert(skipped.json.error === 'forbidden', JSON.stringify(skipped.json));
  assert(propStore.get('Q_PROBE_N') === before, 'tryLock miss does not count');
  tryLockFails = false;
  assert(get({op: 'ping'}).json.ok === true, 'ping');
  assert(get({op: 'list', key: READ_KEY}).json.ok === true, 'list after lock miss');
});

check('三個上傳端把配額錯誤留到下次啟動', function () {
  const qtPolicy = fs.readFileSync(path.join(root, 'moonlight-qt', 'app', 'backend', 'logdrop_policy.h'), 'utf8');
  const sunPolicy = fs.readFileSync(path.join(root, 'Sunshine', 'src', 'logdrop_policy.h'), 'utf8');
  const javaPolicy = fs.readFileSync(path.join(root, 'moonlight-android', 'app', 'src', 'main', 'java', 'com', 'limelight', 'utils', 'LogDropPolicy.java'), 'utf8');
  const qt = fs.readFileSync(path.join(root, 'moonlight-qt', 'app', 'backend', 'logdrop.cpp'), 'utf8');
  const sun = fs.readFileSync(path.join(root, 'Sunshine', 'src', 'logdrop.cpp'), 'utf8');
  const java = fs.readFileSync(path.join(root, 'moonlight-android', 'app', 'src', 'main', 'java', 'com', 'limelight', 'utils', 'LogDrop.java'), 'utf8');
  const sunTest = fs.readFileSync(path.join(root, 'Sunshine', 'tests', 'unit', 'test_logdrop.cpp'), 'utf8');
  const holds = ['rate_limit', 'daily_limit', 'install_limit', 'source_limit', 'global_limit', 'quota'];
  for (const error of holds) {
    assert(qtPolicy.indexOf('"' + error + '"') >= 0, 'qt policy ' + error);
    assert(sunPolicy.indexOf('"' + error + '"') >= 0, 'sun policy ' + error);
    assert(javaPolicy.indexOf('"' + error + '"') >= 0, 'java policy ' + error);
  }
  assert(qtPolicy.indexOf('hold_until_restart') >= 0, 'qt hold fn');
  assert(sunPolicy.indexOf('hold_until_restart') >= 0, 'sun hold fn');
  assert(javaPolicy.indexOf('holdUntilRestart') >= 0, 'java hold fn');
  assert(qt.indexOf('spool held reason=') >= 0 && qt.indexOf('clearHoldsUnlocked') >= 0, 'qt spool');
  assert(qt.indexOf('if (meta.hold)') >= 0, 'qt skip');
  assert(sun.indexOf('spool held reason=') >= 0 && sun.indexOf('clear_holds_locked') >= 0, 'sun spool');
  assert(sun.indexOf('if (rec.hold)') >= 0, 'sun skip');
  assert(java.indexOf('spool held reason=') >= 0 && java.indexOf('clearHolds(') >= 0, 'java spool');
  assert(java.indexOf('if (meta.hold)') >= 0, 'java skip');
  assert(sunTest.indexOf('QuotaErrorsWaitForNextStart') >= 0, 'sunshine unit');
  for (const permanent of ['empty', 'too_large', 'bad_install_id', 'bad_trigger', 'bad_version', 'bad_source', 'bad_payload', 'bad_request']) {
    assert(qtPolicy.indexOf('"' + permanent + '"') >= 0, permanent);
    assert(javaPolicy.indexOf('"' + permanent + '"') >= 0, permanent);
  }
});

if (failures.length) {
  console.log(failures.length + ' failed');
  process.exit(1);
}
console.log('all passed');
