# §VR-AV1-LOSS 模擬器的共用小工具：跑模擬器、解析軌跡。說明見 README.md。
import os
import re
import subprocess
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
OUT = os.environ.get("LHSIM_BUILD", os.path.join(HERE, "build"))
EXE = ".exe" if sys.platform.startswith("win") or os.name == "nt" else ""

# VrFlags
ENABLED = 0x01
INTRA = 0x02
MULTILINK = 0x04
REPAIR_RTT = 0x10
HOLD = 0x20
HOLD_RFI = 0x40


def exe(name):
    return os.path.join(OUT, name + EXE)


def run(script, sim="sim_new"):
    """跑模擬器，回傳軌跡的每一行（list[str]）。模擬器回傳非 0 時丟例外。"""
    p = subprocess.run([exe(sim)], input=script.encode(), stdout=subprocess.PIPE, stderr=subprocess.PIPE)
    out = p.stdout.decode("utf-8", "replace").splitlines()
    if p.returncode != 0:
        raise RuntimeError("%s rc=%d\n%s\n%s" % (sim, p.returncode, "\n".join(out[-20:]), p.stderr.decode()))
    return out


def decs(lines):
    """送進解碼器的幀：[(幀號, 'I'|'P')]"""
    r = []
    for l in lines:
        if l.startswith("DEC "):
            _, n, t = l.split()
            r.append((int(n), t))
    return r


def losses(lines):
    return [tuple(int(x) for x in l.split()[1:]) for l in lines if l.startswith("LOSS ")]


def count(lines, prefix):
    return sum(1 for l in lines if l.startswith(prefix))


def logs(lines, needle):
    return [l[4:] for l in lines if l.startswith("LOG ") and needle in l]


def vrf(lines):
    """vrRecoveryOnFrame：[(幀號, 旗標, isIdr)]"""
    r = []
    for l in lines:
        if l.startswith("VRF "):
            _, n, f, i = l.split()
            r.append((int(n), int(f, 16), int(i)))
    return r


def events_after(lines, ev_prefix):
    """從第一個以 ev_prefix 開頭的 EV 行之後的軌跡"""
    for i, l in enumerate(lines):
        if l.startswith("EV " + ev_prefix):
            return lines[i + 1:]
    return []


def hold_begin(lines):
    return [int(m.group(1)) for l in lines for m in [re.search(r"\[VIPLE-VR-LOSS\] hold begin f=(\d+)", l)] if m]


def hold_end(lines):
    """[(IDR 幀號, 扣下幾張, 從哪一幀起)]"""
    r = []
    for l in lines:
        m = re.search(r"hold end: IDR f=(\d+) after \d+ ms, (\d+) frames withheld \(from f=(\d+)\)", l)
        if m:
            r.append((int(m.group(1)), int(m.group(2)), int(m.group(3))))
    return r


def hold_end_rfi(lines):
    """§VR-AV1-RFI：由作廢參考的恢復幀結束的停送 [(幀號, 扣下幾張, 從哪一幀起)]"""
    r = []
    for l in lines:
        m = re.search(r"hold end: RFI f=(\d+) after \d+ ms, (\d+) frames withheld \(from f=(\d+)\)", l)
        if m:
            r.append((int(m.group(1)), int(m.group(2)), int(m.group(3))))
    return r


def final_line(lines):
    m = None
    for l in lines:
        mm = re.search(r"\(final\) hold events=(\d+) withheld=(\d+) maxMs=(\d+)(.*)$", l)
        if mm:
            m = mm
    if not m:
        return None
    return int(m.group(1)), int(m.group(2)), int(m.group(3)), m.group(4).strip()


def frames(spec):
    """'1I 2-5P 7-10P 11I' → 'f 1 I\\nf 2 P\\n…'（範圍展開）"""
    out = []
    for item in spec.split():
        t = item[-1]
        r = item[:-1]
        if "-" in r:
            a, b = r.split("-")
            for n in range(int(a), int(b) + 1):
                out.append("f %d %s" % (n, t))
        else:
            out.append("f %s %s" % (r, t))
    return "\n".join(out) + "\n"


def between(lines, ev_prefix):
    """以 ev_prefix 開頭的第一個 EV 行之後、到下一個 EV 行之前的軌跡（這一個指令造成的呼叫）"""
    r = []
    on = False
    for l in lines:
        if l.startswith("EV "):
            if on:
                break
            on = l.startswith("EV " + ev_prefix)
            continue
        if on:
            r.append(l)
    return r
