# -*- coding: utf-8 -*-
"""install-steamframe.sh 的 Steam 捷徑範圍測試（離線；不連頭盔、不碰真的 shortcuts.vdf）。

從 install-steamframe.sh 的 SHORTCUT_PY 區塊取出嵌入的 Python，餵假的 binary VDF，
驗「只動自己建立的那一個捷徑」：
  - 使用者自己建的捷徑（指到同一個啟動器、名字不同）不算我們的、不蓋圖；
  - 名字叫 VipleStream 但不是我們建的（例如開發用捷徑）→ 不加、不改，讓安裝程式縮手；
  - 記錄檔裡還在、exe 仍是啟動器的才是我們的；舊安裝沒有記錄檔時只收養
    名字與 exe 都剛好符合的那一筆（不寫 vdf）。

用法：python scripts/steamframe/test_shortcut_scope.py
"""
import os
import shutil
import struct
import subprocess
import sys
import tempfile

HERE = os.path.dirname(os.path.abspath(__file__))
SCRIPT = os.path.join(HERE, "install-steamframe.sh")
BEGIN = "# >>> SHORTCUT_PY >>>"
END = "# <<< SHORTCUT_PY <<<"
LAUNCHER = "/home/user/.local/share/viplestream-frame/VipleStream"

passed = 0
failed = 0


def ok(name, detail=""):
    global passed
    passed += 1
    print("PASS  %s%s" % (name, (" (%s)" % detail) if detail else ""))


def bad(name, detail):
    global failed
    failed += 1
    print("FAIL  %s: %s" % (name, detail))


def extract_helper():
    with open(SCRIPT, encoding="utf-8") as f:
        lines = f.read().split("\n")
    try:
        a = lines.index(BEGIN) + 1
        b = lines.index(END)
    except ValueError:
        raise SystemExit("SHORTCUT_PY markers not found in %s" % SCRIPT)
    return "\n".join(lines[a:b])


def enc_entry(e):
    out = b""
    for k, v in e.items():
        key = k.encode() + b"\0"
        if isinstance(v, int):
            out += b"\x02" + key + struct.pack("<i", v)
        else:
            out += b"\x01" + key + v.encode() + b"\0"
    return out + b"\x08"


def write_vdf(path, shortcuts):
    out = b"\x00shortcuts\x00"
    for i, e in enumerate(shortcuts):
        out += b"\x00" + str(i).encode() + b"\0" + enc_entry(e)
    out += b"\x08" + b"\x08"
    os.makedirs(os.path.dirname(path), exist_ok=True)
    with open(path, "wb") as f:
        f.write(out)


def run(code, mode, state, vdfs):
    p = subprocess.run([sys.executable, "-c", code, mode, LAUNCHER, state] + vdfs,
                       stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True)
    return p.returncode, p.stdout.strip()


def main():
    code = extract_helper()
    root = tempfile.mkdtemp(prefix="vipleshortcut_")
    try:
        cfg = os.path.join(root, "userdata", "12345678", "config")
        vdf = os.path.join(cfg, "shortcuts.vdf")
        state = os.path.join(root, "dest", "steam-shortcuts")

        # 1) 全新：什麼都沒有
        write_vdf(vdf, [])
        rc, out = run(code, "has", state, [vdf])
        want(rc == 1, "empty: has=1", rc)
        rc, _ = run(code, "name", state, [vdf])
        want(rc == 1, "empty: name=1", rc)
        rc, out = run(code, "list", state, [vdf])
        want(rc == 0 and out == "", "empty: list empty", repr(out))

        # 2) 使用者自己建的（同啟動器、不同名字）→ 不是我們的
        write_vdf(vdf, [dict(appid=111, appname="MyStream", exe=LAUNCHER)])
        rc, out = run(code, "has", state, [vdf])
        want(rc == 1, "user shortcut: has=1", rc)
        rc, out = run(code, "list", state, [vdf])
        want(rc == 0 and out == "", "user shortcut: list empty", repr(out))

        # 3) 名字是 VipleStream 但指向別處（開發用捷徑）→ 安裝程式要縮手
        write_vdf(vdf, [dict(appid=222, appname="VipleStream", exe="/home/user/dev/VipleStream")])
        rc, _ = run(code, "has", state, [vdf])
        want(rc == 1, "dev shortcut: has=1", rc)
        rc, _ = run(code, "name", state, [vdf])
        want(rc == 0, "dev shortcut: name=0 (do not add)", rc)

        # 4) 舊安裝沒有記錄檔：名字與 exe 都符合 → 收養並記進狀態檔
        write_vdf(vdf, [dict(appid=333, appname="VipleStream", exe=LAUNCHER)])
        rc, out = run(code, "list", state, [vdf])
        want(rc == 0 and out == "%s\t333" % cfg, "adopt: list prints ours", repr(out))
        want(os.path.isfile(state), "adopt: state file written", state)

        # 5) 有記錄檔＋使用者另建的同啟動器捷徑 → 只印我們的
        write_vdf(vdf, [
            dict(appid=333, appname="VipleStream", exe=LAUNCHER),
            dict(appid=444, appname="MyStream", exe=LAUNCHER),
        ])
        rc, out = run(code, "list", state, [vdf])
        want(rc == 0 and out == "%s\t333" % cfg, "scoped: only ours in art list", repr(out))
        with open(state, encoding="utf-8") as f:
            body = f.read()
        want(body == "%s\t333\n" % cfg, "scoped: state keeps only ours", repr(body))

        # 6) 使用者把我們的捷徑改指向別處 → 不再算我們的（不改狀態檔以外任何東西）
        write_vdf(vdf, [dict(appid=333, appname="VipleStream", exe="/opt/other")])
        rc, _ = run(code, "has", state, [vdf])
        want(rc == 1, "repointed: has=1", rc)
        rc, out = run(code, "list", state, [vdf])
        want(rc == 0 and out == "", "repointed: list empty", repr(out))

        # 7) exe 帶引號（Steam 實際寫法）也要認得
        write_vdf(vdf, [dict(appid=555, appname="VipleStream", exe='"%s"' % LAUNCHER)])
        rc, out = run(code, "list", state, [vdf])
        want(rc == 0 and out == "%s\t555" % cfg, "quoted exe: adopted", repr(out))
    finally:
        shutil.rmtree(root, ignore_errors=True)

    print("\n%d passed, %d failed" % (passed, failed))
    return 1 if failed else 0


def want(cond, name, detail):
    if cond:
        ok(name, str(detail))
    else:
        bad(name, str(detail))


if __name__ == "__main__":
    sys.exit(main())
