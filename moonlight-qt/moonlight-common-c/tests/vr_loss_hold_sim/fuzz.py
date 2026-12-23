# §VR-AV1-LOSS：hold 場次的亂數不變式。事件產生器同 diff.py（另外加 videoDepacketizerHoldForIdr），只跑 sim_new。
#
# 不變式（第一張 IDR 成功送進解碼器之後）：
#   I1 送進解碼器的 P 幀一定緊接在上一張送進去的幀之後（幀號連續、上一張解碼器沒回 DR_NEED_IDR），
#      而且中間沒有 H（videoDepacketizerHoldForIdr）——也就是缺參考的幀一張都不送；第一張送進去的一定是 IDR
#      帶 0x40（§VR-AV1-RFI）的場次多一種：作廢參考的恢復幀（型 V）可以跳號，因為它只參考停送之前那張；
#      但解碼器出過錯（H、DR_NEED_IDR）之後，要先等到一張 IDR
#   I2 每一張沒收齊的幀（整幀沒到、損毀、長度不合理、notifyFrameLost）都落在某一則 LOSS 的範圍裡，
#      而且在下一張送進解碼器的幀之前就報了
#   I3 LiRequestIdrFrame 只來自連續丟幀上限或解碼器的 DR_NEED_IDR（一般的丟幀不再要 IDR）
#   I4 hold begin／end 成對；(final) 行的 events＝begin 次數、withheld＝各次 end 的總和＋停送中那一輪
#   I5 送進解碼器的幀號嚴格遞增
#
#   python fuzz.py [--seeds N] [--frames N] [--sim X]
import re
import sys

import diff
from simlib import run

CONFIGS = [(vr, fmt, 0) for vr in (0x23, 0x27, 0x33, 0x3F) for fmt in ("av1", "hevc")] + [(0x63, "av1", 0), (0x67, "av1", 0)]


def gen(cfg, seed, nframes):
    s = diff.gen_random(cfg, seed, nframes).splitlines()
    # 拿掉中途重開場次（不變式以單一場次為準），隨機插入 H；最後補幾張 P 與一張 IDR，讓尾端的掉幀也被看見
    import random
    rnd = random.Random(seed * 7919 + cfg[0])
    out = []
    skip_next_init = False
    for l in s:
        if l == "x":
            skip_next_init = True
            continue
        if skip_next_init and l.startswith("init"):
            skip_next_init = False
            continue
        if rnd.random() < 0.006:
            out.append("H")
        out.append(l)
    out += ["f %d P 2" % (nframes + 1), "f %d I 2" % (nframes + 2), "f %d P 2" % (nframes + 3)]
    return diff.init_line(cfg) + "\n".join(out) + "\n"


def check(script, trace):
    fails = []
    hold_rfi = (int(script.split("vr=", 1)[1].split()[0], 16) & 0x40) != 0
    vframes = {int(l.split()[1]) for l in script.splitlines() if l.startswith("f ") and l.split()[2] == "V"}
    # 從腳本算出「沒收齊的幀」
    delivered = set()
    lost = set()
    maxn = 0
    for l in script.splitlines():
        p = l.split()
        if not p:
            continue
        if p[0] == "f":
            delivered.add(int(p[1]))
            maxn = max(maxn, int(p[1]))
        elif p[0] in ("c", "b"):
            lost.add(int(p[1]))
            maxn = max(maxn, int(p[1]))
        elif p[0] == "L":
            if int(p[1]) > maxn:  # 比已送出的都新才算掉幀（過期的通知不算）
                lost.add(int(p[1]))
                maxn = int(p[1])
    for n in range(1, maxn + 1):
        if n not in delivered:
            lost.add(n)

    idr_ok = None        # 第一張成功送進去的 IDR
    last_dec = None
    last_dec_need = False
    need_pending = False
    h_since_dec = False
    pending_loss_check = []   # (幀號) 等著被 LOSS 涵蓋
    ranges = []
    cur_ev = ""
    ev_block_logs = []
    begins = ends_withheld = 0
    open_hold = False
    for l in trace:
        if l.startswith("EV "):
            cur_ev = l[3:]
            ev_block_logs = []
            if cur_ev == "need":
                need_pending = True
            if cur_ev == "H":
                h_since_dec = True
            continue
        if l.startswith("LOG "):
            ev_block_logs.append(l)
            if "hold begin" in l:
                if open_hold:
                    fails.append("I4 hold begin while a hold is open: %s" % l)
                open_hold = True
                begins += 1
            m = re.search(r"hold end: .* (\d+) frames withheld", l)
            if m:
                if not open_hold:
                    fails.append("I4 hold end without begin: %s" % l)
                open_hold = False
                ends_withheld += int(m.group(1))
            m = re.search(r"\(final\) hold events=(\d+) withheld=(\d+)", l)
            if m:
                if int(m.group(1)) != begins:
                    fails.append("I4 final events=%s, begins=%d" % (m.group(1), begins))
                if not open_hold and int(m.group(2)) != ends_withheld:
                    fails.append("I4 final withheld=%s, sum of ends=%d" % (m.group(2), ends_withheld))
                if open_hold != ("ended while holding" in l):
                    fails.append("I4 final line open state mismatch: %s" % l)
            continue
        if l.startswith("LOSS "):
            a, b = (int(x) for x in l.split()[1:])
            ranges.append((a, b))
            continue
        if l == "IDRREQ":
            if idr_ok is not None and not any(("Reached consecutive drop limit" in x or "on behalf of DR" in x)
                                              for x in ev_block_logs):
                fails.append("I3 IDRREQ at [%s] without drop limit / DR_NEED_IDR" % cur_ev)
            continue
        if l.startswith("DEC "):
            _, n, t = l.split()
            n = int(n)
            if last_dec is not None and n <= last_dec:
                fails.append("I5 DEC %d after DEC %d" % (n, last_dec))
            if t == "P":
                if idr_ok is None:
                    if last_dec is None:
                        fails.append("I1 first DEC is a P frame (%d)" % n)
                elif (last_dec != n - 1 and not (hold_rfi and n in vframes)) or last_dec_need or h_since_dec:
                    fails.append("I1 DEC %dP without a clean reference (last DEC %s need=%d H=%d) at [%s]" % (
                        n, last_dec, last_dec_need, h_since_dec, cur_ev))
            # I2：在這張之前沒收齊的幀都要已經報過
            if idr_ok is not None:
                for m in [x for x in pending_loss_check if x < n]:
                    if not any(a <= m <= b for a, b in ranges):
                        fails.append("I2 frame %d lost but never in a LOSS range before DEC %d" % (m, n))
                pending_loss_check = [x for x in pending_loss_check if x >= n]
            last_dec_need = need_pending
            if t == "I" and not need_pending and idr_ok is None:
                idr_ok = n
                pending_loss_check = sorted(x for x in lost if x > n)
            need_pending = False
            h_since_dec = False
            last_dec = n
            if len(fails) > 20:
                break
    return fails


def main(argv):
    seeds = 3
    nframes = 2500
    sim = "sim_new"
    if "--seeds" in argv:
        seeds = int(argv[argv.index("--seeds") + 1])
    if "--frames" in argv:
        nframes = int(argv[argv.index("--frames") + 1])
    if "--sim" in argv:
        sim = argv[argv.index("--sim") + 1]
    nbad = runs = nev = 0
    tot = {"begin": 0, "withheld": 0, "LOSS": 0, "IDRREQ": 0}
    for cfg in CONFIGS:
        for s in range(1, seeds + 1):
            script = gen(cfg, s, nframes)
            t = run(script, sim)
            runs += 1
            nev += sum(1 for l in t if l.startswith("EV "))
            f = check(script, t)
            tot["begin"] += sum(1 for l in t if "hold begin" in l)
            tot["LOSS"] += sum(1 for l in t if l.startswith("LOSS "))
            tot["IDRREQ"] += sum(1 for l in t if l == "IDRREQ")
            for l in t:
                m = re.search(r"\(final\) hold events=\d+ withheld=(\d+)", l)
                if m:
                    tot["withheld"] += int(m.group(1))
            if f:
                nbad += 1
                print("FAIL vr=0x%02x fmt=%s seed=%d:" % (cfg[0], cfg[1], s))
                for x in f[:8]:
                    print("    " + x)
    print("fuzz: %d runs, %d events; hold begins=%d withheld=%d LOSS=%d IDRREQ=%d" % (
        runs, nev, tot["begin"], tot["withheld"], tot["LOSS"], tot["IDRREQ"]))
    print("fuzz: %s" % ("ALL PASS" if nbad == 0 else "%d runs FAILED" % nbad))
    return 1 if nbad else 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
