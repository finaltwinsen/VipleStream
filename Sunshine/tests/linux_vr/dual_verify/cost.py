#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-only
"""dual_verify.sh 用：核對那幾幀和平常的幀，遊戲執行緒錄製＋送出各花多久（毫秒）。"""
import os
import re
import sys

d = sys.argv[1]
with open(os.path.join(d, "log"), encoding="utf-8", errors="replace") as fh:
    probes = [(int(a) + 1, int(a) + int(b) + 1) for a, b in re.findall(r"VERIFY\] #\d+ .*? at=(\d+) frames=(\d+)", fh.read())]
on, off = [], []
with open(os.path.join(d, "stat"), encoding="utf-8") as fh:
    for line in fh:
        t = line.split()
        if t[0] == "c" and int(t[1]) > 60:
            (on if any(a <= int(t[1]) <= b for a, b in probes) else off).append(float(t[2]))
for name, v in (("核對中", on), ("平常", off)):
    v.sort()
    print(f"     {name} {len(v)} 幀：中位數 {v[len(v) // 2]:.2f}、p95 {v[int(len(v) * 0.95)]:.2f}、最大 {v[-1]:.2f} ms" if v else f"     {name}：沒有")
