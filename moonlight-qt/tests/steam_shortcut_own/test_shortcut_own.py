#!/usr/bin/env python3
"""§SHORTCUT-OWN: the installer must touch only the Steam shortcut it created.

Extracts the embedded SHORTCUT_PY program from
moonlight-qt/scripts/steamframe/install-steamframe.sh and runs it against tiny
synthetic shortcuts.vdf files.  Checks ownership records, adoption of the old
unrecorded shortcut, name collisions with a user-created shortcut, and that a
shortcut whose exe was changed is no longer considered ours.  No Steam needed.
"""
import os
import re
import shutil
import struct
import subprocess
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[3]
PRODUCT = ROOT / "moonlight-qt" / "scripts" / "steamframe" / "install-steamframe.sh"
WORK = ROOT / "temp" / "steam_shortcut_own"


def fail(message):
    print("FAIL: " + message, file=sys.stderr)
    raise SystemExit(1)


def extract():
    text = PRODUCT.read_text(encoding="utf-8")
    m = re.search(r"# >>> SHORTCUT_PY >>>\r?\n(.*?)\r?\n# <<< SHORTCUT_PY <<<", text, re.S)
    if not m:
        fail("could not find the SHORTCUT_PY markers in " + str(PRODUCT))
    code = m.group(1)
    for needle in ("if not owned:", "def norm_exe", 'mode == "list"'):
        if needle not in code:
            fail("SHORTCUT_PY no longer contains " + needle)
    return code


def make_vdf(path, entries):
    out = bytearray()

    def key(name):
        out.extend(name.encode("utf-8") + b"\0")

    def dict_start(name):
        out.append(0)
        key(name)

    def kv_str(name, value):
        out.append(1)
        key(name)
        out.extend(value.encode("utf-8") + b"\0")

    def kv_int(name, value):
        out.append(2)
        key(name)
        out.extend(struct.pack("<i", value))

    dict_start("shortcuts")
    for idx, e in enumerate(entries):
        out.append(0)
        key(str(idx))
        kv_int("appid", e["appid"])
        kv_str("AppName", e["name"])
        kv_str("Exe", e["exe"])
        out.append(8)
    out.append(8)
    out.append(8)
    path.write_bytes(bytes(out))


def run(py_file, mode, launcher, state, vdf):
    return subprocess.run(
        [sys.executable, str(py_file), mode, launcher, str(state), str(vdf)],
        capture_output=True,
        text=True,
        encoding="utf-8",
        errors="replace",
    )


def main():
    code = extract()
    if WORK.exists():
        shutil.rmtree(WORK)
    WORK.mkdir(parents=True)
    py_file = WORK / "shortcut_py.py"
    py_file.write_text(code, encoding="utf-8", newline="\n")

    def case(name):
        d = WORK / name
        d.mkdir()
        return d

    # 1. Old installer without a state file: exactly one shortcut named VipleStream pointing at our launcher is adopted.
    d = case("adopt_existing")
    launcher = str(d / "VipleStream")
    vdf = d / "shortcuts.vdf"
    state = d / "steam-shortcuts"
    make_vdf(vdf, [{"appid": 1234, "name": "VipleStream", "exe": launcher}])
    if run(py_file, "has", launcher, state, vdf).returncode != 0:
        fail("adopt_existing: has should find our adopted shortcut")
    listed = run(py_file, "list", launcher, state, vdf)
    if listed.returncode != 0:
        fail("adopt_existing: list failed: " + listed.stderr)
    cfg = os.path.dirname(str(vdf))
    if listed.stdout.strip() != "%s\t1234" % cfg:
        fail("adopt_existing: listed %r" % listed.stdout)
    if state.read_text(encoding="utf-8").strip() != "%s\t1234" % cfg:
        fail("adopt_existing: state file content %r" % state.read_text(encoding="utf-8"))

    # 2. A user-created shortcut with another name, pointing at the same launcher, is not ours.
    d = case("foreign_name_same_exe")
    launcher = str(d / "VipleStream")
    vdf = d / "shortcuts.vdf"
    state = d / "steam-shortcuts"
    make_vdf(vdf, [{"appid": 5678, "name": "My Game", "exe": launcher}])
    if run(py_file, "has", launcher, state, vdf).returncode == 0:
        fail("foreign_name_same_exe: adopted a shortcut with a different name")
    if run(py_file, "name", launcher, state, vdf).returncode == 0:
        fail("foreign_name_same_exe: name should not claim VipleStream exists")
    if state.exists():
        fail("foreign_name_same_exe: state file should not be created")

    # 3. A shortcut named VipleStream but pointing at another exe is a name collision, not ours.
    d = case("user_named_viple_other_exe")
    launcher = str(d / "VipleStream")
    vdf = d / "shortcuts.vdf"
    state = d / "steam-shortcuts"
    make_vdf(vdf, [{"appid": 4321, "name": "VipleStream", "exe": str(d / "OtherApp")}])
    if run(py_file, "has", launcher, state, vdf).returncode == 0:
        fail("user_named_viple_other_exe: claimed a user shortcut")
    if run(py_file, "name", launcher, state, vdf).returncode != 0:
        fail("user_named_viple_other_exe: name should report the existing name")
    if run(py_file, "list", launcher, state, vdf).stdout.strip():
        fail("user_named_viple_other_exe: list should be empty")

    # 4. Recorded shortcut renamed by the user: still ours as long as the exe still points at our launcher.
    d = case("recorded_renamed")
    launcher = str(d / "VipleStream")
    vdf = d / "shortcuts.vdf"
    state = d / "steam-shortcuts"
    make_vdf(vdf, [{"appid": 2468, "name": "VipleStream VR", "exe": launcher}])
    cfg = os.path.dirname(str(vdf))
    state.write_text("%s\t2468\n" % cfg, encoding="utf-8")
    if run(py_file, "has", launcher, state, vdf).returncode != 0:
        fail("recorded_renamed: recorded shortcut should stay ours")
    listed = run(py_file, "list", launcher, state, vdf)
    if listed.stdout.strip() != "%s\t2468" % cfg:
        fail("recorded_renamed: listed %r" % listed.stdout)

    # 5. Recorded shortcut whose exe was changed to another program: no longer ours, and vdf is untouched.
    d = case("recorded_exe_changed")
    launcher = str(d / "VipleStream")
    vdf = d / "shortcuts.vdf"
    state = d / "steam-shortcuts"
    make_vdf(vdf, [{"appid": 2468, "name": "VipleStream", "exe": str(d / "OtherApp")}])
    before = vdf.read_bytes()
    cfg = os.path.dirname(str(vdf))
    state.write_text("%s\t2468\n" % cfg, encoding="utf-8")
    if run(py_file, "has", launcher, state, vdf).returncode == 0:
        fail("recorded_exe_changed: still claimed after the exe changed")
    if run(py_file, "list", launcher, state, vdf).stdout.strip():
        fail("recorded_exe_changed: list should be empty after the exe changed")
    if vdf.read_bytes() != before:
        fail("recorded_exe_changed: script modified shortcuts.vdf")

    # 6. Two candidates with the right name and exe: ambiguous old shortcut is not adopted.
    d = case("two_candidates")
    launcher = str(d / "VipleStream")
    vdf = d / "shortcuts.vdf"
    state = d / "steam-shortcuts"
    make_vdf(
        vdf,
        [
            {"appid": 111, "name": "VipleStream", "exe": launcher},
            {"appid": 222, "name": "VipleStream", "exe": launcher},
        ],
    )
    if run(py_file, "has", launcher, state, vdf).returncode == 0:
        fail("two_candidates: adopted an ambiguous shortcut")

    print("PASS: 6 shortcut ownership cases")


if __name__ == "__main__":
    main()
