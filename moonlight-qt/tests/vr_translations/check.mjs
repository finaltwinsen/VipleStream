// 檢查「VR 卡住提示」與 Android `vr_launch_*` 對話框的翻譯是否齊全。
// 直接讀產品原始碼與翻譯檔，不連 Qt、不開裝置、不改任何檔案。
import fs from 'node:fs';
import path from 'node:path';
import { fileURLToPath } from 'node:url';

const here = path.dirname(fileURLToPath(import.meta.url));
const root = path.resolve(here, '../../..');
const qtApp = path.join(root, 'moonlight-qt/app');
const androidRes = path.join(root, 'moonlight-android/app/src/main/res');

let checks = 0;
let failed = 0;
function check(ok, message) {
  checks++;
  if (!ok) {
    failed++;
    console.log(`FAIL ${message}`);
  }
}

function decodeXml(s) {
  return s
    .replace(/&lt;/g, '<')
    .replace(/&gt;/g, '>')
    .replace(/&quot;/g, '"')
    .replace(/&apos;/g, "'")
    .replace(/&amp;/g, '&');
}

function normalizeText(s) {
  return s.replace(/\s+/g, ' ').trim();
}

// 從 C++ 原始碼抽出 QCoreApplication::translate("Context", "literal" ...) 與
// QT_TRANSLATE_NOOP("Context", "literal") 的 (context, source)，相鄰字串依 C++ 慣例接起來。
function extractSourceStrings(file) {
  const text = fs.readFileSync(file, 'utf8');
  const found = [];
  const needles = ['QCoreApplication::translate(', 'QT_TRANSLATE_NOOP('];
  for (const needle of needles) {
    let from = 0;
    while (true) {
      const at = text.indexOf(needle, from);
      if (at < 0) break;
      from = at + needle.length;
      let i = from;
      function skipSpace() {
        while (i < text.length && /\s/.test(text[i])) i++;
      }
      function readQuoted() {
        skipSpace();
        if (text[i] !== '"') return null;
        i++;
        let out = '';
        while (i < text.length) {
          const c = text[i++];
          if (c === '"') return out;
          if (c === '\\' && i < text.length) {
            const n = text[i++];
            out += n === 'n' ? '\n' : n === 't' ? '\t' : n;
          } else {
            out += c;
          }
        }
        return null;
      }
      const context = readQuoted();
      skipSpace();
      if (!context || text[i] !== ',') continue;
      i++;
      const parts = [];
      while (true) {
        const lit = readQuoted();
        if (lit == null) break;
        parts.push(lit);
      }
      if (parts.length) {
        found.push({ context, source: normalizeText(parts.join('')) });
      }
    }
  }
  return found;
}

function parseQtTranslation(file) {
  const text = fs.readFileSync(file, 'utf8');
  const result = new Map();
  for (const cm of text.matchAll(/<context>([\s\S]*?)<\/context>/g)) {
    const contextBody = cm[1];
    const nameMatch = contextBody.match(/<name>([\s\S]*?)<\/name>/);
    if (!nameMatch) continue;
    const context = decodeXml(nameMatch[1].trim());
    for (const mm of contextBody.matchAll(/<message>([\s\S]*?)<\/message>/g)) {
      const body = mm[1];
      const sm = body.match(/<source>([\s\S]*?)<\/source>/);
      const tm = body.match(/<translation([^>]*)>([\s\S]*?)<\/translation>/);
      if (!sm) continue;
      const key = context + '\u0000' + normalizeText(decodeXml(sm[1]));
      result.set(key, tm ? { attrs: tm[1], text: decodeXml(tm[2]).trim() } : { attrs: '', text: '' });
    }
  }
  return result;
}

function testQtTranslations() {
  const sources = [
    ...extractSourceStrings(path.join(qtApp, 'streaming/xr/xrendnotice.h')),
    ...extractSourceStrings(path.join(qtApp, 'backend/vrchildend.h')),
  ];
  const unique = new Map();
  for (const s of sources) unique.set(s.context + '\u0000' + s.source, s);
  check(unique.size >= 10, `Qt 原始碼應至少有 10 個 VR 結束／啟動字串，找到 ${unique.size}`);

  const langDir = path.join(qtApp, 'languages');
  const files = fs.readdirSync(langDir).filter((f) => /^qml_.+\.ts$/.test(f)).sort();
  check(files.length >= 20, `Qt 語系檔太少：${files.length}`);
  for (const file of files) {
    const messages = parseQtTranslation(path.join(langDir, file));
    for (const [key, item] of unique) {
      const entry = messages.get(key);
      if (!entry) {
        check(false, `${file} 缺少翻譯：${item.context} / ${item.source.slice(0, 60)}`);
        continue;
      }
      const badAttrs = /type\s*=\s*"(unfinished|vanished|obsolete)"/.test(entry.attrs);
      check(!badAttrs && entry.text.length > 0, `${file} 的翻譯未完成或空白：${item.context} / ${item.source.slice(0, 60)}`);
    }
  }
  console.log(`qt translations: ${files.length} locales x ${unique.size} source strings`);
}

function parseAndroidStrings(file) {
  const text = fs.readFileSync(file, 'utf8');
  const map = new Map();
  for (const m of text.matchAll(/<string\s+name="([^"]+)"[^>]*>([\s\S]*?)<\/string>/g)) {
    map.set(m[1], decodeXml(m[2]).replace(/\\'/g, "'").trim());
  }
  return map;
}

function testAndroidTranslations() {
  const base = parseAndroidStrings(path.join(androidRes, 'values/strings.xml'));
  const keys = [...base.keys()].filter((k) => k.startsWith('vr_launch_')).sort();
  const required = [
    'vr_launch_choice_title',
    'vr_launch_choice_message',
    'vr_launch_play_vr',
    'vr_launch_play_flat',
    'vr_launch_blocked_title',
    'vr_launch_need_display',
    'vr_launch_no_native',
    'vr_launch_host_no_pcvr',
    'vr_launch_host_relay',
    'vr_launch_host_offline',
  ];
  for (const key of required) {
    check(base.has(key) && base.get(key).length > 0, `Android 預設字串缺少 ${key}`);
  }
  const localeDirs = fs
    .readdirSync(androidRes, { withFileTypes: true })
    .filter((d) => d.isDirectory() && /^values(-|$)/.test(d.name))
    .map((d) => d.name)
    .filter((d) => fs.existsSync(path.join(androidRes, d, 'strings.xml')))
    .sort();
  let locales = 0;
  for (const dir of localeDirs) {
    if (dir === 'values') continue;
    const strings = parseAndroidStrings(path.join(androidRes, dir, 'strings.xml'));
    if (![...strings.keys()].some((k) => keys.includes(k))) continue;
    locales++;
    for (const key of keys) {
      const value = strings.get(key);
      check(typeof value === 'string' && value.length > 0, `Android ${dir} 缺少或空白：${key}`);
    }
  }
  console.log(`android translations: ${locales} locales x ${keys.length} vr_launch_* strings`);
}

testQtTranslations();
testAndroidTranslations();
if (failed === 0) {
  console.log(`vr_translations: ${checks} checks PASS`);
  process.exit(0);
}
console.log(`vr_translations: ${failed}/${checks} checks FAILED`);
process.exit(1);
