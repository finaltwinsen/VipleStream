#!/usr/bin/env python3
# 從 app_filter_t2s.tsv 產生三端程式裡的繁體轉簡體對照（規則見 app_filter.md）。
# 對照表取自 OpenCC 的 TSCharacters.txt，Apache-2.0，https://github.com/BYVoid/OpenCC
# 用法：python3 docs/specs/generate_app_filter_t2s.py [--check]
#   沒有參數：把產生的結果寫進三端程式檔（compat.js 只換標記之間的區塊，其餘不動）。
#   --check：只比對，不寫檔；有任何一份跟表脫節就以 1 結束。
import argparse
import sys
from pathlib import Path

HERE = Path(__file__).resolve().parent
ROOT = HERE.parent.parent
TABLE = HERE / "app_filter_t2s.tsv"
QT_OUT = ROOT / "moonlight-qt/app/backend/appfilter_t2s.h"
JAVA_OUT = ROOT / "moonlight-android/app/src/main/java/com/limelight/grid/AppFilterT2s.java"
JS_OUT = ROOT / "Sunshine/src_assets/common/assets/browser/app-filter-t2s.js"
COMPAT = ROOT / "Sunshine/src_assets/common/assets/browser/compat.js"

BEGIN = "// BEGIN GENERATED app_filter_t2s"
END = "// END GENERATED app_filter_t2s"
GENERATED_NOTICE = "由 docs/specs/generate_app_filter_t2s.py 從 docs/specs/app_filter_t2s.tsv 產生，不要直接改"


def read_table():
    rows = []
    with TABLE.open(encoding="utf-8", newline="") as f:
        for raw in f:
            line = raw.rstrip("\r\n")
            if not line or line.startswith("#"):
                continue
            parts = line.split("\t")
            if len(parts) != 2 or len(parts[0]) != 1 or len(parts[1]) != 1:
                raise SystemExit(f"表格式不對（要單字 tab 單字）: {line!r}")
            rows.append((parts[0], parts[1]))
    if not rows:
        raise SystemExit("對照表是空的")
    codes = [ord(k) for k, _ in rows]
    if codes != sorted(codes) or len(set(codes)) != len(codes):
        raise SystemExit("對照表的鍵要依碼位排序而且不可重複（產生器用二分搜尋/保持輸出確定）")
    return rows


def gen_qt(rows):
    lines = [
        "#pragma once",
        "",
        f"// {GENERATED_NOTICE}。",
        "// 對照表取自 OpenCC 的 TSCharacters.txt（Apache-2.0，https://github.com/BYVoid/OpenCC）。",
        f"// 共 {len(rows)} 筆，依碼位排序。",
        "",
        "#include <QChar>",
        "",
        "#include <algorithm>",
        "",
        "namespace AppFilterT2s {",
        "",
        "struct Entry {",
        "    char16_t from;",
        "    char16_t to;",
        "};",
        "",
        "inline constexpr Entry kEntries[] = {",
    ]
    for i in range(0, len(rows), 4):
        chunk = rows[i:i + 4]
        lines.append("    " + " ".join("{%s, %s}," % (hex(ord(k)), hex(ord(v))) for k, v in chunk))
    lines += [
        "};",
        "",
        "// 表裡沒有的字原樣回傳",
        "inline QChar convert(QChar c)",
        "{",
        "    const char16_t u = c.unicode();",
        "    const Entry* const end = kEntries + (sizeof(kEntries) / sizeof(kEntries[0]));",
        "    const Entry* const it = std::lower_bound(kEntries, end, u,",
        "                                             [](const Entry& entry, char16_t value) { return entry.from < value; });",
        "    if (it != end && it->from == u) {",
        "        return QChar(it->to);",
        "    }",
        "    return c;",
        "}",
        "",
        "} // namespace AppFilterT2s",
        "",
    ]
    return "\n".join(lines)


def gen_java(rows):
    lo = ord(rows[0][0])
    hi = ord(rows[-1][0])
    lines = [
        "// " + GENERATED_NOTICE + "。",
        "// 對照表取自 OpenCC 的 TSCharacters.txt（Apache-2.0，https://github.com/BYVoid/OpenCC）。",
        f"// 共 {len(rows)} 筆。",
        "",
        "package com.limelight.grid;",
        "",
        "import java.util.HashMap;",
        "import java.util.Map;",
        "",
        "final class AppFilterT2s {",
        "    private static final Map<Character, Character> CONVERT = new HashMap<>(4096);",
        "",
        "    static {",
    ]
    for k, v in rows:
        lines.append("        CONVERT.put('\\u%04X', '\\u%04X');" % (ord(k), ord(v)))
    lines += [
        "    }",
        "",
        "    // 表裡沒有的字原樣回傳；範圍外的字跳過查表省時間",
        "    static char convert(char c) {",
        "        if (c < 0x%04X || c > 0x%04X) {" % (lo, hi),
        "            return c;",
        "        }",
        "        Character converted = CONVERT.get(c);",
        "        return converted == null ? c : converted.charValue();",
        "    }",
        "",
        "    private AppFilterT2s() {",
        "    }",
        "}",
        "",
    ]
    return "\n".join(lines)


def js_object_lines(rows, indent, per_line=6):
    out = []
    for i in range(0, len(rows), per_line):
        chunk = rows[i:i + per_line]
        out.append(indent + " ".join("'\\u%04X': '\\u%04X'," % (ord(k), ord(v)) for k, v in chunk))
    return out


def gen_js(rows):
    lines = [
        f"// {GENERATED_NOTICE}。",
        "// 對照表取自 OpenCC 的 TSCharacters.txt（Apache-2.0，https://github.com/BYVoid/OpenCC）。",
        f"// 共 {len(rows)} 筆。",
        "",
        "const T2S = {",
    ]
    lines += js_object_lines(rows, "  ")
    lines += [
        "};",
        "",
        "/** 表裡沒有的字原樣回傳 */",
        "export function convertTraditionalChar(ch) {",
        "  const v = T2S[ch];",
        "  return v === undefined ? ch : v;",
        "}",
        "",
        "export function convertTraditionalToSimplified(text) {",
        "  const s = text === null || text === undefined ? '' : String(text);",
        "  let out = '';",
        "  for (let i = 0; i < s.length; i++) out += convertTraditionalChar(s.charAt(i));",
        "  return out;",
        "}",
        "",
    ]
    return "\n".join(lines)


def compat_block_lines(rows):
    lines = ["  var FILTER_T2S = {"]
    lines += js_object_lines(rows, "    ")
    lines += [
        "  };",
        "",
        "  function filterT2sChar(ch) {",
        "    var v = FILTER_T2S[ch];",
        "    return v === undefined ? ch : v;",
        "  }",
        "",
        "  function filterConvertT2s(s) {",
        "    var out = '';",
        "    for (var i = 0; i < s.length; i++) out += filterT2sChar(s.charAt(i));",
        "    return out;",
        "  }",
    ]
    return lines


def render_compat(text, rows):
    newline = "\r\n" if "\r\n" in text else "\n"
    block = (newline.join(compat_block_lines(rows)) + newline)
    begin_at = text.find(BEGIN)
    end_at = text.find(END)
    if begin_at != -1 and end_at != -1 and begin_at < end_at:
        # 換掉標記之間的內容，標記行與區塊外的程式碼保持原樣（含換行）
        line_end = text.index(newline, begin_at) + len(newline)
        end_line_start = text.rfind(newline, 0, end_at) + len(newline)
        return text[:line_end] + block + text[end_line_start:]
    # 還沒有標記時，插在 FILTER_PUNCT 那行之後
    anchor = text.find("var FILTER_PUNCT")
    if anchor == -1:
        raise SystemExit("compat.js 找不到 FILTER_PUNCT，無法插入產生的對照")
    line_end = text.index(newline, anchor) + len(newline)
    inserted = ("  " + BEGIN + "（" + GENERATED_NOTICE + "）" + newline + block +
                "  " + END + newline)
    return text[:line_end] + inserted + text[line_end:]


def main():
    parser = argparse.ArgumentParser(description="從 app_filter_t2s.tsv 產生三端繁簡對照程式檔")
    parser.add_argument("--check", action="store_true", help="只比對不寫檔，有差異時結束碼 1")
    args = parser.parse_args()

    rows = read_table()
    outputs = [(QT_OUT, gen_qt(rows)), (JAVA_OUT, gen_java(rows)), (JS_OUT, gen_js(rows))]
    with COMPAT.open(encoding="utf-8", newline="") as f:
        compat_text = f.read()
    outputs.append((COMPAT, render_compat(compat_text, rows)))

    stale = []
    for path, content in outputs:
        current = None
        if path.exists():
            with path.open(encoding="utf-8", newline="") as f:
                current = f.read()
        if current == content:
            continue
        stale.append(path)
        if not args.check:
            with path.open("w", encoding="utf-8", newline="") as f:
                f.write(content)
    if args.check and stale:
        for path in stale:
            print(f"STALE {path.relative_to(ROOT).as_posix()}")
        print(f"fail: {len(stale)} 份產生檔跟 {TABLE.relative_to(ROOT).as_posix()} 脫節（重跑本腳本不要 --check）")
        return 1
    if args.check:
        print(f"ok: {len(outputs)} 份產生檔與 {TABLE.relative_to(ROOT).as_posix()} 同步（{len(rows)} 筆）")
    else:
        for path in stale:
            print(f"wrote {path.relative_to(ROOT).as_posix()}")
        print(f"ok: 已產生 {len(outputs)} 份（含 compat.js 區塊），對照 {len(rows)} 筆")
    return 0


if __name__ == "__main__":
    sys.exit(main())
