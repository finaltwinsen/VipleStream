#!/usr/bin/env python3
"""§VR-HOTSPOT-CH-STABLE-1214: the hotspot channel must stay stable across updates.

The product logic lives in the update-hotspot.sh heredoc inside
moonlight-qt/scripts/steamframe/install-steamframe.sh.  This test extracts that
script verbatim, runs it with a fake HOME, journal, iw and sleep, and checks:

  - hotspot off: an old file with the same credentials/band keeps its channel
  - hotspot off: changing the credentials does not inherit the old channel
  - hotspot on: a channel that becomes readable after a short wait is recorded
  - unchanged content is not rewritten (no updated log line)

No headset, NetworkManager or real iw is used.
"""
import json
import os
import re
import shutil
import subprocess
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[3]
PRODUCT = ROOT / "moonlight-qt" / "scripts" / "steamframe" / "install-steamframe.sh"
WORK = ROOT / "temp" / "hotspot_channel_stable"
HOME_REL = Path(".var/app/io.github.finaltwinsen.VipleStream/data/viplestream/hotspot.json")
STEAM_CFG_REL = Path(".local/share/Steam/config/config.vdf")


def fail(message):
    print("FAIL: " + message, file=sys.stderr)
    raise SystemExit(1)


def posix_path(path):
    return Path(path).resolve().as_posix()


def child_path():
    entries = []
    for part in os.environ.get("PATH", "").split(os.pathsep):
        part = part.strip('"')
        if not part:
            continue
        m = re.match(r"^([A-Za-z]):[\\/](.*)$", part)
        if m:
            part = "/" + m.group(1).lower() + "/" + m.group(2).replace("\\", "/")
        else:
            part = part.replace("\\", "/")
        entries.append(part)
    return ":".join(entries)


def extract_script():
    text = PRODUCT.read_text(encoding="utf-8")
    m = re.search(
        r'cat > "\$DEST/update-hotspot\.sh" <<\'HOTSPOT_EOF\'\r?\n(.*?)\r?\nHOTSPOT_EOF\r?\n',
        text,
        re.S,
    )
    if not m:
        fail("could not find the update-hotspot.sh heredoc in " + str(PRODUCT))
    outline = m.group(1)
    if "parse_and_update()" not in outline or "channel = oc" not in outline:
        fail("update-hotspot.sh no longer contains the expected channel code")
    return outline + "\n"


def write_executable(path, body):
    path.write_text(body, encoding="utf-8", newline="\n")
    path.chmod(path.stat().st_mode | 0o111)


def setup_case(name, script_text, journal="", iw_delay=0, old_json=None,
               steam_ssid=None, steam_key=None):
    case = WORK / name
    if case.exists():
        shutil.rmtree(case)
    home = case / "home"
    home.mkdir(parents=True)
    hs_dir = home / HOME_REL
    hs_dir.parent.mkdir(parents=True, exist_ok=True)
    fakebin = case / "bin"
    fakebin.mkdir()

    (case / "journal").write_text(journal, encoding="utf-8")
    if iw_delay:
        (case / "iw_delay").write_text(str(iw_delay), encoding="utf-8")
    else:
        (case / "iw_absent").write_text("1", encoding="utf-8")

    if steam_ssid is not None:
        cfg = home / STEAM_CFG_REL
        cfg.parent.mkdir(parents=True)
        cfg.write_text(
            '"InstallConfigStore"\n{\n\t"Software"\n\t{\n\t\t"Valve"\n\t\t{\n'
            '\t\t\t"Steam"\n\t\t\t{\n'
            '\t\t\t\t"WifiAPPairedSSID"\t\t"%s"\n'
            '\t\t\t\t"WifiAPPairedPassword"\t\t"%s"\n'
            "\t\t\t}\n\t\t}\n\t}\n}\n" % (steam_ssid, steam_key),
            encoding="utf-8",
        )

    if old_json is not None:
        dst = home / HOME_REL
        dst.write_text(old_json, encoding="utf-8", newline="\n")

    shim = case / "pyshim"
    shim.mkdir()
    (shim / "sitecustomize.py").write_text(
        """# Windows-only shim: the headset script uses POSIX directory fds (O_DIRECTORY/O_NOFOLLOW,
# mkdir/open/replace/unlink with dir_fd). Emulate the few calls it makes so the real
# embedded Python code can run against the temporary directory on Windows.
import os

_DIR_FD = getattr(os, "O_DIRECTORY", 0x20000000)
if not hasattr(os, "O_DIRECTORY"):
    os.O_DIRECTORY = _DIR_FD
if not hasattr(os, "O_NOFOLLOW"):
    os.O_NOFOLLOW = 0
_DIRS = {}
_NEXT = 1000000
_real_open = os.open
_real_close = os.close
_real_mkdir = os.mkdir
_real_replace = os.replace
_real_unlink = os.unlink


def _resolve(path, dir_fd):
    if dir_fd is None:
        return path
    return os.path.join(_DIRS[dir_fd], path)


def _open(path, flags, mode=0o777, *, dir_fd=None):
    global _NEXT
    path = _resolve(path, dir_fd)
    if flags & _DIR_FD:
        if not os.path.isdir(path):
            raise FileNotFoundError(path)
        fd = _NEXT
        _NEXT += 1
        _DIRS[fd] = path
        return fd
    return _real_open(path, flags & ~_DIR_FD, mode)


def _close(fd):
    if fd in _DIRS:
        _DIRS.pop(fd, None)
        return
    _real_close(fd)


def _mkdir(path, mode=0o777, *, dir_fd=None):
    return _real_mkdir(_resolve(path, dir_fd))


def _replace(src, dst, *, src_dir_fd=None, dst_dir_fd=None):
    return _real_replace(_resolve(src, src_dir_fd), _resolve(dst, dst_dir_fd))


def _unlink(path, *, dir_fd=None):
    return _real_unlink(_resolve(path, dir_fd))


os.open = _open
os.close = _close
os.mkdir = _mkdir
os.replace = _replace
os.unlink = _unlink
""",
        encoding="utf-8",
        newline="\n",
    )
    real_python = sys.executable.replace("\\", "/")
    write_executable(
        fakebin / "python3",
        '#!/bin/bash\nexport PYTHONPATH="%s${PYTHONPATH:+:$PYTHONPATH}"\nexec "%s" "$@"\n'
        % (posix_path(shim), real_python),
    )
    write_executable(
        fakebin / "journalctl",
        '#!/bin/bash\n[ -f "$CASE/journal" ] && cat "$CASE/journal"\nexit 0\n',
    )
    write_executable(
        fakebin / "iw",
        """#!/bin/bash
n=0
[ -f "$CASE/iw_calls" ] && n=$(cat "$CASE/iw_calls")
n=$((n + 1))
echo "$n" > "$CASE/iw_calls"
[ -f "$CASE/iw_absent" ] && exit 1
if [ -f "$CASE/iw_delay" ]; then
  delay=$(cat "$CASE/iw_delay")
  if [ "$n" -le "$delay" ]; then
    printf 'Interface wlanap\\n\\ttype AP\\n'
    exit 0
  fi
fi
printf 'Interface wlanap\\n\\ttype AP\\n\\tchannel 37 (6135 MHz), width: 320 MHz, center1: 6135 MHz\\n'
""",
    )
    write_executable(
        fakebin / "sleep",
        '#!/bin/bash\necho x >> "$CASE/sleep_calls"\nexit 0\n',
    )

    script = case / "update-hotspot.sh"
    script.write_text(script_text, encoding="utf-8", newline="\n")

    env = dict(os.environ)
    env["HOME"] = posix_path(home)
    env["USERPROFILE"] = posix_path(home)
    env["CASE"] = posix_path(case)
    env["PYTHONUTF8"] = "1"
    env["PYTHONIOENCODING"] = "utf-8"
    env["PATH"] = posix_path(fakebin) + ":" + child_path()
    return case, home, script, env


def run_script(case, home, script, env):
    bash = shutil.which("bash") or "bash"
    proc = subprocess.run(
        [bash, posix_path(script)],
        cwd=str(case),
        env=env,
        capture_output=True,
        text=True,
        encoding="utf-8",
        errors="replace",
    )
    if proc.returncode != 0:
        fail("update-hotspot.sh exited %d: %s%s" % (proc.returncode, proc.stdout, proc.stderr))
    out = home / HOME_REL
    raw = out.read_text(encoding="utf-8") if out.exists() else None
    return proc, raw, (json.loads(raw) if raw else None)


def main():
    script_text = extract_script()
    if WORK.exists():
        shutil.rmtree(WORK)
    WORK.mkdir(parents=True)

    old_reuse = json.dumps(
        {
            "version": 1,
            "ssid": "TestNet",
            "key": "password123",
            "band": "6GHz",
            "channel": 37,
            "auth_type": 1,
            "hidden": False,
            "source": "old",
        },
        indent=2,
    ) + "\n"

    # 1. Hotspot off: same credentials keep the previous channel instead of writing 0.
    case, home, script, env = setup_case(
        "off_reuse",
        script_text,
        old_json=old_reuse,
        steam_ssid="TestNet",
        steam_key="password123",
    )
    proc, raw1, data = run_script(case, home, script, env)
    if data is None:
        fail("off_reuse: hotspot.json was not written")
    if data.get("channel") != 37:
        fail("off_reuse: expected old channel 37, got %r (stderr=%s)" % (data.get("channel"), proc.stderr))
    if data.get("band") != "6GHz" or data.get("auth_type") != 2 or data.get("hidden") is not True:
        fail("off_reuse: unexpected fields: %r" % data)
    if data.get("source") != "steam-config" or data.get("ssid") != "TestNet" or data.get("key") != "password123":
        fail("off_reuse: unexpected credentials/source: %r" % data)

    # 2. Hotspot off: new credentials must not inherit the old channel.
    case, home, script, env = setup_case(
        "off_new_creds",
        script_text,
        old_json=old_reuse,
        steam_ssid="OtherNet",
        steam_key="newpassword456",
    )
    _, _, data = run_script(case, home, script, env)
    if data is None or data.get("channel") != 0:
        fail("off_new_creds: expected channel 0 for new credentials, got %r" % (data and data.get("channel")))
    if data.get("ssid") != "OtherNet" or data.get("key") != "newpassword456":
        fail("off_new_creds: wrong credentials: %r" % data)

    # 3. Hotspot on: channel appears only after a few iw polls; script waits and stores it.
    journal = "[2026-12-14 20:00:00] [create\tTestNet\tpassword123\thbs6\twlan0\t--hidden\n"
    case, home, script, env = setup_case(
        "on_wait_channel", script_text, journal=journal, iw_delay=4
    )
    proc, _, data = run_script(case, home, script, env)
    if data is None:
        fail("on_wait_channel: hotspot.json was not written")
    if data.get("channel") != 37:
        fail("on_wait_channel: expected channel 37 after waiting, got %r (stderr=%s)" % (data.get("channel"), proc.stderr))
    if data.get("band") != "6GHz" or data.get("auth_type") != 2 or data.get("hidden") is not True:
        fail("on_wait_channel: unexpected fields: %r" % data)
    sleeps = (case / "sleep_calls").read_text(encoding="utf-8").count("x") if (case / "sleep_calls").exists() else 0
    if sleeps != 2:
        fail("on_wait_channel: expected 2 one-second waits (failed polls 1-2 then success), got %d" % sleeps)

    # 4. Running again with the same result must not rewrite the file (no updated log line).
    case, home, script, env = setup_case(
        "unchanged",
        script_text,
        old_json=raw1,
        steam_ssid="TestNet",
        steam_key="password123",
    )
    proc, raw2, data = run_script(case, home, script, env)
    if raw2 != raw1:
        fail("unchanged: content changed when it was already up to date")
    if "updated" in proc.stderr:
        fail("unchanged: unchanged file was rewritten (stderr=%s)" % proc.stderr)

    print("PASS: 4 hotspot channel cases")


if __name__ == "__main__":
    main()
