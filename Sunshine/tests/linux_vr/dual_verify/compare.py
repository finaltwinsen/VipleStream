#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-only
"""dual_verify.sh 用：layer 的抽樣傾印（頭盔會看到的兩張）與單卡參考逐位元組比；occlusion query 的樣本數也要相同。"""
import glob
import os
import re
import sys

ref, run = sys.argv[1], sys.argv[2]
# 每次核對的起點與長度（layer 的 log；擷取幀序號就是 tick）：要確定抽樣的幀真的跨過核對的前後
with open(sys.argv[3], encoding="utf-8", errors="replace") as fh:
    probes = [(int(a), int(a) + int(b) + 2) for a, b in re.findall(r"VERIFY\] #\d+ .*? at=(\d+) frames=(\d+)", fh.read())]
n = bad = inside = 0
worst = 0
for f in sorted(glob.glob(os.path.join(run, "dump", "t*_[AB].raw"))):
    r = os.path.join(ref, os.path.basename(f))
    if not os.path.exists(r):
        continue
    with open(f, "rb") as x, open(r, "rb") as y:
        a, b = x.read(), y.read()
    n += 1
    tick = int(os.path.basename(f)[1:7])
    inside += any(a <= tick <= b for a, b in probes)
    if a != b:
        bad += 1
        if bad <= 3:  # 差多少只算前幾張（純 python 很慢）
            worst = max(worst, max((abs(p - q) for p, q in zip(a, b)), default=255)) if len(a) == len(b) else 255


def queries(p):
    out = {}
    with open(p, encoding="utf-8") as fh:
        for line in fh:
            t = line.split()
            if t and t[0] == "q":
                out[int(t[1])] = (int(t[2]), int(t[3]))
    return out


qr, qn = queries(os.path.join(ref, "stat")), queries(os.path.join(run, "stat"))
common = sorted(set(qr) & set(qn))
qbad = [k for k in common if qr[k] != qn[k]]
print(f"影像 {n} 張（核對中 {inside}）、不同 {bad} 張（最大差 {worst}）；query {len(common)} 幀、不同 {len(qbad)}{' 例 ' + str([(k, qr[k], qn[k]) for k in qbad[:3]]) if qbad else ''}")
sys.exit(0 if n > 40 and (inside or not probes) and not bad and not qbad else 1)
