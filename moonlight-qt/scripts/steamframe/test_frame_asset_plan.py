#!/usr/bin/env python3
"""頭盔安裝腳本裡那段選檔 Python 的測試。

直接執行 install-steamframe.sh 裡、含正規名候選的那一段（不是另外寫一份規則）。
舊名、正規名、兩者都有（順序無關）、多餘字尾被拒。
"""
import json
import pathlib
import subprocess
import sys

ROOT = pathlib.Path(__file__).resolve().parent
SCRIPT = ROOT / "install-steamframe.sh"
VER = "2.0.400"
RUN_NEW = f"VipleStream-SteamFrame-{VER}-linux-arm64.run"
RUN_OLD = f"VipleStream-SteamFrame-{VER}.run"
INSTALL_NEW = f"VipleStream-SteamFrame-{VER}-linux-arm64-install.sh"
INSTALL_OLD = f"VipleStream-SteamFrame-Install-{VER}.sh"
FLATPAK = f"VipleStream-Client-{VER}-linux-arm64.flatpak"
EVIL = [
    f"VipleStream-SteamFrame-{VER}-linux-arm64-evil.run",
    f"VipleStream-SteamFrame-{VER}-linux-arm64-debug.run",
    f"VipleStream-SteamFrame-{VER}-evil.run",
    f"VipleStream-SteamFrame-{VER}.run.bak",
    f"VipleStream-SteamFrame-{VER}-linux-arm64.RUN",
    f"VipleStream-SteamFrame-{VER}-unpublished.run",
    f"VipleStream-SteamFrame-2.0.399-linux-arm64.run",
    f"VipleStream-SteamFrame-{VER}-linux-arm64-install-evil.sh",
    f"VipleStream-SteamFrame-Install-{VER}-evil.sh",
    f"VipleStream-SteamFrame-Install-{VER}.sh.bak",
]


def load_planner() -> str:
    text = SCRIPT.read_text(encoding="utf-8")
    key = 'for cand in ("VipleStream-SteamFrame-%s-linux-arm64.run"'
    idx = text.index(key)
    start = text.rindex("import json, sys\n", 0, idx)
    end = text.index('\n\' "$loc")', idx)
    return text[start:end]


PLANNER = load_planner()
CHECKS = 0
FAILURES = 0


def check(name: str, ok: bool) -> None:
    global CHECKS, FAILURES
    CHECKS += 1
    if not ok:
        FAILURES += 1
        print(f"FAIL {name}")


def plan(names):
    assets = []
    for name in names:
        assets.append({
            "name": name,
            "digest": "sha256:" + ("ab" * 32),
            "browser_download_url": "https://example.invalid/" + name,
        })
    proc = subprocess.run(
        [sys.executable, "-c", PLANNER, VER],
        input=json.dumps({"assets": assets}),
        text=True,
        capture_output=True,
        check=False,
    )
    if proc.returncode != 0:
        raise SystemExit(f"planner exited {proc.returncode}: {proc.stderr}")
    rows = []
    for line in proc.stdout.splitlines():
        parts = line.split()
        if len(parts) >= 2:
            rows.append((parts[0], parts[1]))
    return rows


def main() -> int:
    check("only old run", plan([RUN_OLD, FLATPAK, INSTALL_OLD]) == [("run", RUN_OLD)])
    check("only canonical run", plan([RUN_NEW]) == [("run", RUN_NEW)])
    check("both old first", plan([RUN_OLD, RUN_NEW, INSTALL_NEW]) == [("run", RUN_NEW)])
    check("both canonical first", plan([RUN_NEW, RUN_OLD]) == [("run", RUN_NEW)])
    check("evil run rejected", plan(EVIL + [FLATPAK]) == [("bundle", FLATPAK)])
    check(
        "install both, no run",
        plan([FLATPAK, INSTALL_OLD, INSTALL_NEW]) == [("bundle", FLATPAK), ("installer", INSTALL_NEW)],
    )
    check(
        "install old only",
        plan([FLATPAK, INSTALL_OLD]) == [("bundle", FLATPAK), ("installer", INSTALL_OLD)],
    )
    check(
        "install canonical only",
        plan([FLATPAK, INSTALL_NEW]) == [("bundle", FLATPAK), ("installer", INSTALL_NEW)],
    )
    check(
        "evil install rejected",
        plan(EVIL + [FLATPAK, INSTALL_OLD + ".txt"]) == [("bundle", FLATPAK)],
    )
    if FAILURES:
        print(f"FAIL {FAILURES}/{CHECKS}")
        return 1
    print(f"PASS {CHECKS}")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
