# §VR-AV1-LOSS：「舊行為不變」的差分測試。
#
# 同一串事件餵給 sim_old（改動前的 VideoDepacketizer.c，build.sh 用 git show 取出）與 sim_new（工作樹），
# 兩份軌跡（每一個替身呼叫、送進解碼器的每一幀、每一行 log）必須逐字相同。只對沒有啟用 hold 的設定：
# VrFlags 不帶 0x20 的全部組合，另外加上帶 0x20 但沒有 RECOVERY_INTRA（hold 不會啟用）的 0x20、0x21。
# 舊版沒有 videoDepacketizerHoldForIdr，這裡不送 H 指令。
#
# 唯一的正規化：「dropFrameState #k from L<行號>」的行號是 __LINE__，兩個檔案的行號本來就不同。
# 換成「第幾個 dropFrameState() 呼叫點」（兩個檔案各自從原始碼算，數目必須相同），其餘逐字比。
#
#   python diff.py              全部（固定情境＋亂數）
#   python diff.py --seeds N    每個設定跑幾個亂數種子（預設 2）
#   python diff.py --frames N   每個亂數序列幾幀（預設 2500）
#   python diff.py --new <執行檔名> --new-src <.c>   新版那一側改用別的執行檔（變異測試用）
import os
import random
import re
import sys

from simlib import OUT, run

HERE = os.path.dirname(os.path.abspath(__file__))
NEW_SRC = os.path.join(HERE, "..", "..", "moonlight-common-c", "src", "VideoDepacketizer.c")
OLD_SRC = os.path.join(OUT, "ref", "VideoDepacketizer.c")


def call_sites(path):
    sites = {}
    with open(path, encoding="utf-8", errors="replace") as f:
        for i, line in enumerate(f, 1):
            if re.match(r"^\s*dropFrameState\(\);", line):
                sites[i] = len(sites)
    return sites


NEW_SIM = "sim_new"
SITES_NEW = call_sites(NEW_SRC)
SITES_OLD = call_sites(OLD_SRC)
LINE_RE = re.compile(r"(dropFrameState #\d+ from )L(\d+)")


def normalize(lines, sites):
    out = []
    for l in lines:
        m = LINE_RE.search(l)
        if m:
            ln = int(m.group(2))
            site = sites.get(ln, "?L%d" % ln)
            l = l[:m.start()] + m.group(1) + "site%s" % site + l[m.end():]
        out.append(l)
    return out


# ── 設定 ──
CONFIGS = []
for vr in (0x00, 0x01, 0x03, 0x07, 0x13, 0x1F, 0x20, 0x21):
    for fmt in ("av1", "hevc"):
        for rfi in (0, 1):
            CONFIGS.append((vr, fmt, rfi))


def init_line(cfg):
    vr, fmt, rfi = cfg
    return "init vr=0x%02x fmt=%s rfi=%d\n" % (vr, fmt, rfi)


# ── 固定情境（scen.py 的各種丟幀型態，拿掉 H） ──
def F(spec):
    from simlib import frames
    return frames(spec)


PATTERNS = {
    "single-loss": F("1I 2-5P 7-10P 11I 12-13P"),
    "idr-lost": F("1I 2P 4-5P 7P 8I 9P"),
    "next-is-idr": F("1I 2P 4I 5P"),
    "nfl": F("1I 2P") + "L 3 0\n" + F("4-5P 6I 7P"),
    "nfl-spec": F("1I 2P") + "L 3 1\n" + F("3P 4-5P 6I 7P"),
    "nfl-during-wait": F("1I 2P 4P") + "L 5 0\n" + F("6P 7I"),
    "before-first-idr": F("1P 3P") + "c 4 P\nL 5 0\n" + F("6I 7P"),
    "no-idr-300": F("1I 2P 4-300P 301I 302P"),
    "no-idr-300-rtt": "rtt 20\n" + F("1I 2P 4-300P 301I 302P"),
    "mixed": F("1I 2P 5-6P 8P") + "L 9 0\n" + F("10P") + "c 11 P\n" + F("12P") + "b 13 P\n" + F("14P 16I 17P"),
    "big-gap": F("1I 2P 40P 41I"),
    "need-idr": F("1I") + "need\n" + F("2P 3-4P 5I 6P"),
    "rfi": F("1I 2P 4V 5P") + "L 6 0\n" + F("7V 8P") + "c 9 P\n" + F("10V 11R 12P"),
    "stale-nfl": F("1I 2-10P") + "L 4 0\n" + F("11P 12P"),
    "time-jumps": F("1I 2P") + "t 1500\n" + F("4P") + "t 700\n" + F("5-130P") + "t 400\n" + F("131-140P 141I"),
}


# ── 亂數序列 ──
def gen_random(cfg, seed, nframes):
    vr, fmt, rfi = cfg
    rnd = random.Random((seed << 16) ^ (vr << 8) ^ (rfi << 4) ^ (1 if fmt == "hevc" else 0))
    is_vr = (vr & 0x01) != 0
    lines = []
    idr_due = None
    drought_until = 0
    rfi_due = None
    skip_until = 0
    late = []  # speculative 之後真的到了的幀

    def on_loss(n):
        nonlocal idr_due, drought_until, rfi_due
        if rnd.random() < 0.03:
            drought_until = n + rnd.randint(130, 260)  # host 很久不給 IDR（測連續丟幀上限）
        if idr_due is None:
            idr_due = n + rnd.randint(2, 8)
        if rfi_due is None:
            rfi_due = n + rnd.randint(1, 3)

    for n in range(1, nframes + 1):
        t = "P"
        if n == 1:
            t = "I"
        elif idr_due is not None and n >= idr_due and n >= drought_until:
            t = "I"
            idr_due = None
        elif rnd.random() < 0.01:
            t = "I"
        elif rfi_due is not None and n >= rfi_due and n >= drought_until:
            t = "V" if not is_vr or (vr & 0x40) else "R"  # 0x40：§VR-AV1-RFI（只有 fuzz.py 會帶）
            rfi_due = None
        elif is_vr and n % 30 == 0:
            t = "R"
        k = rnd.randint(1, 5)

        if rnd.random() < 0.01:
            lines.append("t %d" % rnd.choice((5, 40, 200, 350, 700, 1300, 2500)))
        if rnd.random() < 0.004:
            lines.append("rtt %d" % rnd.choice((-1, 5, 30, 120, 600)))
        if rnd.random() < 0.0008 and n > 50:
            lines.append("x")
            lines.append(init_line(cfg).strip())

        if n < skip_until:
            continue
        r = rnd.random()
        if r < 0.05:
            on_loss(n)  # 整幀沒到
        elif r < 0.065:
            skip_until = n + rnd.randint(2, 6)
            on_loss(n)
        elif r < 0.085:
            lines.append("c %d %s %d" % (n, t, max(k, 3)))
            on_loss(n)
        elif r < 0.10 and fmt == "av1":
            lines.append("b %d %s %d" % (n, t, k))
            on_loss(n)
        elif r < 0.125:
            spec = 1 if rnd.random() < 0.5 else 0
            lines.append("L %d %d" % (n, spec))
            if spec and rnd.random() < 0.3:
                lines.append("f %d %s %d" % (n, t, k))  # 猜錯了：其實到了
            on_loss(n)
        elif r < 0.13 and n > 6:
            lines.append("L %d %d" % (n - rnd.randint(2, 6), rnd.randint(0, 1)))  # 過期的通知
            lines.append("f %d %s %d" % (n, t, k))
        elif r < 0.135:
            lines.append("need")
            lines.append("f %d %s %d" % (n, t, k))
            on_loss(n)
        else:
            lines.append("f %d %s %d" % (n, t, k))
    return "\n".join(lines) + "\n"


def compare(name, script):
    a = normalize(run(script, "sim_old"), SITES_OLD)
    b = normalize(run(script, NEW_SIM), SITES_NEW)
    nev = sum(1 for l in a if l.startswith("EV "))
    if a == b:
        return True, nev, len(a), None
    for i, (x, y) in enumerate(zip(a, b)):
        if x != y:
            ctx = "\n".join("    old| %s\n    new| %s" % (p, q) for p, q in zip(a[max(0, i - 3):i + 1], b[max(0, i - 3):i + 1]))
            return False, nev, len(a), "line %d differs:\n%s" % (i + 1, ctx)
    return False, nev, len(a), "length differs: old %d lines, new %d lines (first extra: %r)" % (
        len(a), len(b), (a[len(b)] if len(a) > len(b) else b[len(a)]))


def main(argv):
    global NEW_SIM, SITES_NEW
    if "--new" in argv:
        NEW_SIM = argv[argv.index("--new") + 1]
    if "--new-src" in argv:
        SITES_NEW = call_sites(argv[argv.index("--new-src") + 1])
    seeds = 2
    nframes = 2500
    if "--seeds" in argv:
        seeds = int(argv[argv.index("--seeds") + 1])
    if "--frames" in argv:
        nframes = int(argv[argv.index("--frames") + 1])
    if len(SITES_NEW) != len(SITES_OLD) or not SITES_NEW:
        print("diff: dropFrameState() call sites differ: old %d, new %d" % (len(SITES_OLD), len(SITES_NEW)))
        return 1
    total_ev = total_lines = runs = fails = 0
    stats = {"DEC": 0, "LOSS": 0, "IDRREQ": 0}
    for cfg in CONFIGS:
        scripts = [("pattern:" + k, init_line(cfg) + v) for k, v in PATTERNS.items()]
        scripts += [("random seed=%d" % s, init_line(cfg) + gen_random(cfg, s, nframes)) for s in range(1, seeds + 1)]
        for name, script in scripts:
            ok, nev, nl, why = compare(name, script)
            runs += 1
            total_ev += nev
            total_lines += nl
            if not ok:
                fails += 1
                if fails <= 5:
                    print("DIFF vr=0x%02x fmt=%s rfi=%d %s: %s" % (cfg + (name, why)))
            elif name.startswith("random"):
                t = run(script, NEW_SIM)
                for k in stats:
                    stats[k] += sum(1 for l in t if l.startswith(k + " ") or l == k)
    print("diff: %d configs, %d runs, %d events, %d trace lines compared; random runs had DEC=%d LOSS=%d IDRREQ=%d" % (
        len(CONFIGS), runs, total_ev, total_lines, stats["DEC"], stats["LOSS"], stats["IDRREQ"]))
    print("diff: %s" % ("ALL IDENTICAL" if fails == 0 else "%d runs DIFFER" % fails))
    return 1 if fails else 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
