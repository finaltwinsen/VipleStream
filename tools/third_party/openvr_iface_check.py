#!/usr/bin/env python3
"""OpenVR interface coverage check.

Lists the OpenVR interface version strings (for example ``IVRSystem_023``)
found in an OpenVR shim build (OpenComposite's vrclient_x64.dll, or the same
file renamed to openvr_api.dll) and in a game's OpenVR-facing binaries, then
prints the game interfaces the shim lacks.

Only string scanning is done (ASCII and UTF-16LE), so the game side is an
upper bound: a version string in a binary does not prove the game requests it
at runtime, and Valve's openvr_api.dll on its own carries only the loader
interfaces (IVRClientCore_*). Pass the binaries that hold the game's OpenVR
calls as well: for a Unity game the XR plugin (Plugins/XRSDKOpenVR.dll) and,
for IL2CPP builds, il2cpp_data/Metadata/global-metadata.dat. A directory is
scanned for *.dll, *.so, *.dat and *.exe files (not recursively unless
--recursive is given).

The shim side is reliable for OpenComposite: its generated
CreateInterfaceByName() compares against one literal per supported version.

Usage:
  python tools/third_party/openvr_iface_check.py \
      --shim build/bin/vrclient_x64.dll [--shim other_build.dll] \
      --game game/Plugins/openvr_api.dll --game game/Plugins/XRSDKOpenVR.dll

Interfaces the shim implements in no version at all are listed as "absent"
and do not fail the check unless --strict is given.

Exit status: 0 when every scanned game version of the interfaces the shim
implements is covered by every shim, 1 when at least one is missing, 2 on
usage errors.
"""

import argparse
import os
import re
import sys
from collections import defaultdict

# Interface names in openvr.h all start with "IVR"; versions are 3 digits.
# The optional "FnTable:" prefix (C / C# bindings) maps to the same interface.
_ASCII_RE = re.compile(rb"(?:FnTable:)?(IVR[A-Za-z]+)_(\d{3})(?![0-9])")
_UTF16_RE = re.compile(
    rb"(?:F\x00n\x00T\x00a\x00b\x00l\x00e\x00:\x00)?"
    rb"(I\x00V\x00R\x00(?:[A-Za-z]\x00)+)_\x00((?:[0-9]\x00){3})(?![0-9]\x00)")

_SCAN_EXT = (".dll", ".so", ".dat", ".exe")


def scan_file(path):
    """Return {interface_name: set(versions)} found in one binary."""
    with open(path, "rb") as f:
        data = f.read()
    found = defaultdict(set)
    for m in _ASCII_RE.finditer(data):
        found[m.group(1).decode("ascii")].add(int(m.group(2)))
    for m in _UTF16_RE.finditer(data):
        name = m.group(1).decode("utf-16le")
        ver = m.group(2).decode("utf-16le")
        found[name].add(int(ver))
    return found


def expand(paths, recursive):
    out = []
    for p in paths:
        if os.path.isdir(p):
            if recursive:
                for root, _dirs, files in os.walk(p):
                    out += [os.path.join(root, n) for n in sorted(files)
                            if n.lower().endswith(_SCAN_EXT)]
            else:
                out += [os.path.join(p, n) for n in sorted(os.listdir(p))
                        if n.lower().endswith(_SCAN_EXT)
                        and os.path.isfile(os.path.join(p, n))]
        elif os.path.isfile(p):
            out.append(p)
        else:
            sys.exit("openvr_iface_check: not found: %s" % p)
    return out


def merge(files):
    total = defaultdict(set)
    per_file = {}
    for f in files:
        r = scan_file(f)
        per_file[f] = r
        for k, v in r.items():
            total[k] |= v
    return total, per_file


def fmt_versions(vs):
    return ",".join("%03d" % v for v in sorted(vs))


def main():
    ap = argparse.ArgumentParser(
        description="List OpenVR interface versions in a shim and a game, "
                    "and report game interfaces the shim lacks.")
    ap.add_argument("--shim", action="append", required=True,
                    help="shim DLL (repeatable; each is checked separately)")
    ap.add_argument("--game", action="append", required=True,
                    help="game binary or directory (repeatable; merged)")
    ap.add_argument("--recursive", action="store_true",
                    help="scan --game directories recursively")
    ap.add_argument("--per-file", action="store_true",
                    help="also list the interfaces found in each game file")
    ap.add_argument("--show-shim", action="store_true",
                    help="print the full interface list of each shim")
    ap.add_argument("--strict", action="store_true",
                    help="also fail on interfaces the shim implements in no "
                         "version (by default they are listed but do not fail: "
                         "binding tables such as Unity's IL2CPP metadata name "
                         "every interface of the SDK, used or not)")
    args = ap.parse_args()

    game_files = expand(args.game, args.recursive)
    if not game_files:
        ap.error("no game files to scan")
    game, game_per_file = merge(game_files)

    print("== game (%d file(s))" % len(game_files))
    for f in game_files:
        n = sum(len(v) for v in game_per_file[f].values())
        print("   %s  [%d interface versions]" % (f, n))
        if args.per_file:
            for name in sorted(game_per_file[f]):
                print("      %-24s %s" % (name, fmt_versions(game_per_file[f][name])))
    for name in sorted(game):
        print("   %-24s %s" % (name, fmt_versions(game[name])))

    any_missing = False
    for shim_path in args.shim:
        shim = scan_file(shim_path)
        print()
        print("== shim %s" % shim_path)
        if args.show_shim:
            for name in sorted(shim):
                print("   %-24s %s" % (name, fmt_versions(shim[name])))
        missing = []   # versions of an interface the shim implements
        absent = []    # interfaces the shim implements in no version at all
        for name in sorted(game):
            lack = game[name] - shim.get(name, set())
            if not lack:
                continue
            if shim.get(name):
                missing.append((name, lack, max(shim[name])))
            else:
                absent.append((name, lack))
        if not missing:
            print("   OK: every game version of the interfaces this shim implements is present")
        for name, lack, newest in missing:
            print("   MISSING %-24s %s  (shim newest %03d)" % (name, fmt_versions(lack), newest))
        for name, lack in absent:
            print("   absent  %-24s %s  (not implemented by the shim in any version)"
                  % (name, fmt_versions(lack)))
        if missing or (absent and args.strict):
            any_missing = True
    return 1 if any_missing else 0


if __name__ == "__main__":
    sys.exit(main())
