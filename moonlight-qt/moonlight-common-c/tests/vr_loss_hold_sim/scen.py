# §VR-AV1-LOSS：逐項情境。每個情境都有明確的斷言，印出 PASS／FAIL 與關鍵序列。說明見 README.md。
#
#   python scen.py            全部
#   python scen.py -v         另外印每個情境的整份軌跡
#   python scen.py s2 s9      只跑指定的情境
#   python scen.py --sim X    改用 build/X（變異測試用）
import sys

from simlib import (ENABLED, HOLD, HOLD_RFI, INTRA, between, count, decs, final_line, frames, hold_begin, hold_end,
                    hold_end_rfi, logs, losses, run, vrf)

VR_HOLD = ENABLED | INTRA | HOLD
VR_INTRA = ENABLED | INTRA
VR_RFI = VR_HOLD | HOLD_RFI

SIM = "sim_new"
RESULTS = []


def init(vr, fmt="av1", rfi=0):
    return "init vr=0x%02x fmt=%s rfi=%d\n" % (vr, fmt, rfi)


class Check:
    def __init__(self, name):
        self.name = name
        self.fails = []
        self.notes = []

    def eq(self, what, got, want):
        if got != want:
            self.fails.append("%s: got %r, want %r" % (what, got, want))

    def ok(self, what, cond):
        if not cond:
            self.fails.append(what)

    def note(self, s):
        self.notes.append(s)


def scenario(fn):
    RESULTS.append(fn)
    return fn


def dec_str(d):
    return " ".join("%d%s" % (n, t) for n, t in d)


# ── 1：沒有 hold 的 VR 場次，丟 1 張 ──
@scenario
def s1(c):
    t = run(init(VR_INTRA) + frames("1I 2-5P 7-10P"), SIM)
    c.eq("LOSS", losses(t), [(6, 6)])
    c.eq("DEC", decs(t), [(1, "I")] + [(n, "P") for n in (2, 3, 4, 5, 7, 8, 9, 10)])
    c.eq("hold logs", len(logs(t, "[VIPLE-VR-LOSS] hold")), 0)
    c.eq("(final) line", final_line(t), None)
    c.eq("IDRREQ", count(t, "IDRREQ"), 0)
    c.ok("init line has no 'loss hold'", "loss hold" not in logs(t, "init:")[0])
    c.note("LOSS=%s DEC=%s" % (losses(t), dec_str(decs(t))))
    return t


# ── 2：hold 場次，丟第 6 張 ──
@scenario
def s2(c):
    t = run(init(VR_HOLD) + frames("1I 2-5P 7-10P 11I 12-13P"), SIM)
    c.ok("init line says 'loss hold'", "loss hold" in logs(t, "init:")[0])
    c.eq("LOSS", losses(t), [(6, 6)])
    c.eq("DEC", decs(t), [(1, "I"), (2, "P"), (3, "P"), (4, "P"), (5, "P"), (11, "I"), (12, "P"), (13, "P")])
    c.eq("IDRREQ", count(t, "IDRREQ"), 0)
    c.ok("vrRecoveryOnFrame(11, isIdr=1)", (11, 0x01, 1) in vrf(t))
    c.eq("vrRecoveryOnFrame frames", [n for n, _, _ in vrf(t)], [1, 2, 3, 4, 5, 11, 12, 13])
    c.eq("hold begin", hold_begin(t), [7])
    c.eq("hold end", hold_end(t), [(11, 4, 7)])
    c.eq("(final)", final_line(t)[:2] + (final_line(t)[3],), (1, 4, ""))
    c.note("LOSS=%s DEC=%s end=%s final=%s" % (losses(t), dec_str(decs(t)), hold_end(t), final_line(t)))
    return t


# ── 3：停送中那張 IDR 自己丟了 ──
@scenario
def s3(c):
    t = run(init(VR_HOLD) + frames("1I 2P 4-5P 7P 8I 9P"), SIM)  # 3 掉、6（host 回的 IDR）也掉
    c.eq("LOSS", losses(t), [(3, 3), (6, 6)])
    c.eq("DEC", decs(t), [(1, "I"), (2, "P"), (8, "I"), (9, "P")])
    c.eq("IDRREQ", count(t, "IDRREQ"), 0)
    c.eq("hold begin", hold_begin(t), [4])
    c.eq("hold end", hold_end(t), [(8, 3, 4)])
    # 第二次 LOSS 是在 f 7 那一刻、停送還沒結束
    c.ok("LOSS 6 6 reported at frame 7", "LOSS 6 6" in between(t, "f 7 "))
    c.note("LOSS=%s DEC=%s end=%s" % (losses(t), dec_str(decs(t)), hold_end(t)))
    return t


# ── 4：丟的下一張剛好就是 IDR ──
@scenario
def s4(c):
    t = run(init(VR_HOLD) + frames("1I 2P 4I 5P"), SIM)
    c.eq("LOSS", losses(t), [(3, 3)])
    c.eq("DEC", decs(t), [(1, "I"), (2, "P"), (4, "I"), (5, "P")])
    c.eq("IDRREQ", count(t, "IDRREQ"), 0)
    c.ok("vrRecoveryOnFrame(4, isIdr=1)", (4, 0x01, 1) in vrf(t))
    c.eq("hold begin", hold_begin(t), [4])
    c.eq("hold end", hold_end(t), [(4, 0, 4)])
    c.note("LOSS=%s DEC=%s begin=%s end=%s" % (losses(t), dec_str(decs(t)), hold_begin(t), hold_end(t)))
    return t


# ── 5：notifyFrameLost（傳輸層先通知），非 speculative 與 speculative ──
@scenario
def s5(c):
    for spec in (0, 1):
        t = run(init(VR_HOLD) + frames("1I 2P") + "L 3 %d\n" % spec + frames("4-5P 6I 7P"), SIM)
        c.eq("spec=%d LOSS" % spec, losses(t), [(3, 3)])
        c.eq("spec=%d DEC" % spec, decs(t), [(1, "I"), (2, "P"), (6, "I"), (7, "P")])
        c.eq("spec=%d IDRREQ" % spec, count(t, "IDRREQ"), 0)
        c.eq("spec=%d hold end" % spec, hold_end(t), [(6, 2, 3)])
        c.eq("spec=%d LOSS log" % spec, len(logs(t, "%sframe 3 unrecoverable" % ("(speculative) " if spec else ""))), 1)
        c.note("spec=%d LOSS=%s DEC=%s begin=%s end=%s" % (spec, losses(t), dec_str(decs(t)), hold_begin(t), hold_end(t)))
    # speculative 猜錯：第 3 張其實後來到了 → 已經跳過，丟掉（不送、不算扣下）
    t = run(init(VR_HOLD) + frames("1I 2P") + "L 3 1\n" + frames("3P 4-5P 6I 7P"), SIM)
    c.eq("late frame 3 DEC", decs(t), [(1, "I"), (2, "P"), (6, "I"), (7, "P")])
    c.eq("late frame 3 trace", between(t, "f 3 "), [])
    c.eq("late frame 3 hold end", hold_end(t), [(6, 2, 3)])
    # 停送中再收到 notifyFrameLost：再回報一次（範圍從上一張送進解碼器的下一張起算）
    t = run(init(VR_HOLD) + frames("1I 2P 4P") + "L 5 0\n" + frames("6P 7I"), SIM)
    c.eq("L during hold LOSS", losses(t), [(3, 3), (3, 5)])
    c.eq("L during hold DEC", decs(t), [(1, "I"), (2, "P"), (7, "I")])
    c.note("L during hold: LOSS=%s" % losses(t))
    return t


# ── 6：第一張 IDR 之前就丟幀（hold 場次） ──
@scenario
def s6(c):
    t = run(init(VR_HOLD) + frames("1P 3P") + "c 4 P\nL 5 0\n" + frames("6I 7P"), SIM)
    c.eq("LOSS", losses(t), [])
    c.eq("IDRREQ", count(t, "IDRREQ"), 2)  # 第 3 張（間隔之後第一張收齊的）＋第 4 張損毀
    c.eq("hold logs", len(logs(t, "[VIPLE-VR-LOSS] hold")), 0)
    c.eq("DEC", decs(t), [(6, "I"), (7, "P")])
    c.eq("(final)", final_line(t), (0, 0, 0, ""))
    c.ok("IDRREQ at frame 3", "IDRREQ" in between(t, "f 3 "))
    c.ok("IDRREQ at corrupt frame 4", "IDRREQ" in between(t, "c 4 "))
    c.ok("notifyFrameLost before the first IDR reports nothing",
         not any(l == "IDRREQ" or l.startswith("LOSS") for l in between(t, "L 5 ")))
    c.note("IDRREQ=%d LOSS=%s DEC=%s" % (count(t, "IDRREQ"), losses(t), dec_str(decs(t))))
    # 第一張 IDR 本身損毀（幀標頭已經清掉 waitingForIdrFrame、解碼器還沒處理過 IDR）：照舊要 IDR，不進入停送
    t2 = run(init(VR_HOLD) + "c 1 I 3\n" + frames("2-3P 4I 5P"), SIM)
    c.eq("corrupt first IDR LOSS", losses(t2), [])
    c.ok("corrupt first IDR -> IDRREQ", "IDRREQ" in between(t2, "c 1 "))
    c.eq("corrupt first IDR hold logs", len(logs(t2, "[VIPLE-VR-LOSS] hold")), 0)
    c.eq("corrupt first IDR DEC", decs(t2), [(4, "I"), (5, "P")])
    return t


# ── 7：videoDepacketizerHoldForIdr() ──
@scenario
def s7(c):
    t = run(init(VR_HOLD) + frames("1I 2P") + "H\n" + frames("3-4P 5I 6P"), SIM)
    c.eq("DEC", decs(t), [(1, "I"), (2, "P"), (5, "I"), (6, "P")])
    c.eq("LOSS", losses(t), [])  # LOSS 由 LiReportVrLoss 自己送，這裡不送
    c.eq("IDRREQ", count(t, "IDRREQ"), 0)
    c.eq("hold events", final_line(t)[0], 1)
    # 實際行為：第 3 張（H 之後第一個幀邊界）被 dropFrameState 丟掉，但 hold begin 記的是 f=4、扣下數不含第 3 張
    c.eq("hold begin (actual)", hold_begin(t), [4])
    c.eq("hold end (actual)", hold_end(t), [(5, 1, 4)])
    c.note("hold: DEC=%s begin=%s end=%s" % (dec_str(decs(t)), hold_begin(t), hold_end(t)))
    # H 正好在 IDR 之前：IDR 不被丟（dropStatePending 遇到 IDR 直接清掉），也不進入停送
    t = run(init(VR_HOLD) + frames("1I 2P") + "H\n" + frames("3I 4P"), SIM)
    c.eq("H before IDR DEC", decs(t), [(1, "I"), (2, "P"), (3, "I"), (4, "P")])
    c.eq("H before IDR hold logs", len(logs(t, "hold begin")), 0)
    # 停送中呼叫 H：沿用同一輪
    t = run(init(VR_HOLD) + frames("1I 2P 4P") + "H\n" + frames("5P 6I 7P"), SIM)
    c.eq("H during hold DEC", decs(t), [(1, "I"), (2, "P"), (6, "I"), (7, "P")])
    c.eq("H during hold begin/end", (hold_begin(t), hold_end(t)), ([4], [(6, 2, 4)]))
    # 沒有 hold 的場次：H 不做任何事（和沒呼叫的軌跡相同，除了 EV H 那一行）
    for vr in (VR_INTRA, ENABLED, 0):
        a = run(init(vr) + frames("1I 2P") + "H\n" + frames("3-4P 5I 6P"), SIM)
        b = run(init(vr) + frames("1I 2P") + frames("3-4P 5I 6P"), SIM)
        c.eq("vr=0x%02x H is a no-op" % vr, [l for l in a if l != "EV H"], b)
    return t


# ── 8：IDR 一直不來（連續丟幀上限的後備請求） ──
@scenario
def s8(c):
    for rtt in (-1, 20):
        t = run(init(VR_HOLD) + "rtt %d\n" % rtt + frames("1I 2P 4-300P 301I 302P"), SIM)
        c.eq("rtt=%d LOSS" % rtt, losses(t), [(3, 3)])
        c.eq("rtt=%d DEC" % rtt, decs(t), [(1, "I"), (2, "P"), (301, "I"), (302, "P")])
        # 扣下的每一張各算一次 dropFrameState（第 4 張起），第 120 次（第 123 張）與第 240 次（第 243 張）各要一次 IDR。
        # VR 場次 idrRetryApplies() 是 false → idrRetryRequestedRecently() 一律回 false，所以每次都真的送出。
        req_at = []
        cur = None
        for l in t:
            if l.startswith("EV f "):
                cur = int(l.split()[2])
            elif l == "IDRREQ":
                req_at.append(cur)
        c.eq("rtt=%d IDRREQ at frames" % rtt, req_at, [123, 243])
        c.eq("rtt=%d 'Reached consecutive drop limit' lines" % rtt, len(logs(t, "Reached consecutive drop limit")), 2)
        c.eq("rtt=%d hold end" % rtt, hold_end(t), [(301, 297, 4)])
        c.eq("rtt=%d §IDR-RETRY lines" % rtt, len(logs(t, "IDR-RETRY")), 0)
        c.note("rtt=%d IDRREQ at frames %s, end=%s" % (rtt, req_at, hold_end(t)))
    # 場次在停送中結束
    t = run(init(VR_HOLD) + frames("1I 2P 4-10P") + "x\n", SIM)
    c.eq("ended while holding", final_line(t)[:2] + (final_line(t)[3],), (1, 7, "(ended while holding)"))
    return t


# ── 9：連續丟多張、停送中又丟（各種來源） ──
@scenario
def s9(c):
    script = frames("1I 2P 5-6P 8P") + "L 9 0\n" + frames("10P") + "c 11 P\n" + frames("12P") + "b 13 P\n" + \
        frames("14P 16I 17P")
    t = run(init(VR_HOLD) + script, SIM)
    # 3–4 掉（間隔）→ LOSS 3 4；7 掉（間隔）→ LOSS 7 7；9 notifyFrameLost、11 損毀、13 長度不合理 → 範圍都從
    # startFrameNumber（上一張送進解碼器的下一張＝3）起算；15 掉（間隔）→ LOSS 15 15。停送中收齊而扣下的幀不回報。
    c.eq("LOSS", losses(t), [(3, 4), (7, 7), (3, 9), (3, 11), (3, 13), (15, 15)])
    c.eq("DEC", decs(t), [(1, "I"), (2, "P"), (16, "I"), (17, "P")])
    c.eq("IDRREQ", count(t, "IDRREQ"), 0)
    c.eq("hold begin", hold_begin(t), [5])
    c.eq("hold end", hold_end(t), [(16, 6, 5)])  # 扣下 5 6 8 10 12 14
    c.note("hold LOSS sequence=%s DEC=%s end=%s" % (losses(t), dec_str(decs(t)), hold_end(t)))
    # 同一串在沒有 hold 的 VR 場次：每次只報自己那一段
    t2 = run(init(VR_INTRA) + script, SIM)
    c.eq("no-hold LOSS", losses(t2), [(3, 4), (7, 7), (9, 9), (11, 11), (13, 13), (15, 15)])
    c.note("no-hold LOSS sequence=%s" % losses(t2))
    # 一次掉很多張：範圍一次報完
    t3 = run(init(VR_HOLD) + frames("1I 2P 40P 41I"), SIM)
    c.eq("big gap LOSS", losses(t3), [(3, 39)])
    c.eq("big gap DEC", decs(t3), [(1, "I"), (2, "P"), (41, "I")])
    return t


# ── 10：HEVC 的 hold 場次（IDR 由 NAL 判斷） ──
@scenario
def s10(c):
    t = run(init(VR_HOLD, "hevc") + frames("1I 2-5P 7-10P 11I 12-13P"), SIM)
    c.eq("LOSS", losses(t), [(6, 6)])
    c.eq("DEC", decs(t), [(1, "I"), (2, "P"), (3, "P"), (4, "P"), (5, "P"), (11, "I"), (12, "P"), (13, "P")])
    c.eq("IDRREQ", count(t, "IDRREQ"), 0)
    c.eq("hold end", hold_end(t), [(11, 4, 7)])
    c.eq("IDR NAL log", len(logs(t, "IDR NAL")), 2)  # 第 1 張與第 11 張
    t = run(init(VR_HOLD, "hevc") + frames("1I 2P 4P 5P 7P 8I 9P"), SIM)
    c.eq("IDR lost LOSS", losses(t), [(3, 3), (6, 6)])
    c.eq("IDR lost DEC", decs(t), [(1, "I"), (2, "P"), (8, "I"), (9, "P")])
    t = run(init(VR_HOLD, "hevc") + frames("1I 2P 4I 5P"), SIM)
    c.eq("next is IDR DEC", decs(t), [(1, "I"), (2, "P"), (4, "I"), (5, "P")])
    c.note("hevc DEC=%s" % dec_str(decs(t)))
    return t


# ── 其他：旗標只在 recovery=intra 才生效；長度不合理那條路 ──
@scenario
def s11(c):
    # 0x20 沒有 RECOVERY_INTRA（recovery=idr）或沒有 ENABLED：不啟用 hold
    for vr in (ENABLED | HOLD, HOLD):
        t = run(init(vr) + frames("1I 2-5P 7-10P 11I"), SIM)
        c.ok("vr=0x%02x init has no 'loss hold'" % vr, "loss hold" not in logs(t, "init:")[0])
        c.eq("vr=0x%02x (final)" % vr, final_line(t), None)
        c.eq("vr=0x%02x hold logs" % vr, len(logs(t, "hold begin")), 0)
    # AV1 長度不合理（reportFrameLossToHost 的第二個呼叫點）
    t = run(init(VR_HOLD) + frames("1I 2P") + "b 3 P\n" + frames("4P 5I"), SIM)
    c.eq("bad length LOSS", losses(t), [(3, 3)])
    c.eq("bad length DEC", decs(t), [(1, "I"), (2, "P"), (5, "I")])
    c.eq("bad length IDRREQ", count(t, "IDRREQ"), 0)
    c.eq("bad length begin/end", (hold_begin(t), hold_end(t)), ([4], [(5, 1, 4)]))
    # 解碼器回 DR_NEED_IDR：照舊要 IDR（requestDecoderRefresh），之後也停送到 IDR
    t = run(init(VR_HOLD) + frames("1I") + "need\n" + frames("2P 3-4P 5I 6P"), SIM)
    c.eq("DR_NEED_IDR IDRREQ", count(t, "IDRREQ"), 1)
    c.eq("DR_NEED_IDR DEC", decs(t), [(1, "I"), (2, "P"), (5, "I"), (6, "P")])
    c.eq("DR_NEED_IDR LOSS", losses(t), [])
    c.note("DR_NEED_IDR: begin=%s end=%s" % (hold_begin(t), hold_end(t)))
    return t


# ── 12：§VR-AV1-RFI（holdRfi=1）：停送由作廢參考的恢復幀（型 V）結束 ──
@scenario
def s12(c):
    base = [(1, "I"), (2, "P"), (3, "P"), (4, "P"), (5, "P")]
    t = run(init(VR_RFI) + frames("1I 2-5P 7-9P 10V 11-12P"), SIM)
    c.ok("init line says IDR or RFI", "loss hold (IDR or RFI)" in logs(t, "init:")[0])
    c.eq("LOSS", losses(t), [(6, 6)])
    c.eq("DEC", decs(t), base + [(10, "P"), (11, "P"), (12, "P")])
    c.eq("hold end by RFI", (hold_end(t), hold_end_rfi(t)), ([], [(10, 3, 7)]))
    c.eq("IDRREQ", count(t, "IDRREQ"), 0)
    # 恢復幀對控制通道的狀態機來說和 IDR 一樣是完整的恢復點；前後的 P 不是
    c.eq("vrRecoveryOnFrame recovery points", [n for n, _, r in vrf(t) if r], [1, 10])
    c.note("DEC=%s end=%s" % (dec_str(decs(t)), hold_end_rfi(t)))
    # server 沒回 holdRfi=1：型 5 的幀照舊扣下，只有 IDR 能結束
    t2 = run(init(VR_HOLD) + frames("1I 2-5P 7-9P 10V 11P 12I 13P"), SIM)
    c.eq("without 0x40 DEC", decs(t2), base + [(12, "I"), (13, "P")])
    # 0x40 沒有 LOSS_HOLD：沒有作用（和沒帶的軌跡相同）
    a = run(init(VR_INTRA | HOLD_RFI) + frames("1I 2-5P 7-9P 10V 11P"), SIM)
    b = run(init(VR_INTRA) + frames("1I 2-5P 7-9P 10V 11P"), SIM)
    strip = lambda x: [l for l in x if not l.startswith("EV init")]
    c.eq("0x40 without LOSS_HOLD is a no-op", strip(a), strip(b))
    # host 做不到作廢參考、改送 IDR
    t3 = run(init(VR_RFI) + frames("1I 2-5P 7-9P 10I 11P"), SIM)
    c.eq("IDR fallback DEC", decs(t3), base + [(10, "I"), (11, "P")])
    c.eq("IDR fallback end", (hold_end(t3), hold_end_rfi(t3)), ([(10, 3, 7)], []))
    # 恢復幀自己丟了、或收到一半損毀：再報一次 LOSS，繼續停送到下一張恢復幀
    t4 = run(init(VR_RFI) + frames("1I 2-5P 7-9P 11P 12V 13P"), SIM)
    c.eq("lost recovery frame LOSS", losses(t4), [(6, 6), (10, 10)])
    c.eq("lost recovery frame DEC", decs(t4), base + [(12, "P"), (13, "P")])
    t5 = run(init(VR_RFI) + frames("1I 2-5P 7-9P") + "c 10 V 3\n" + frames("11P 12V 13P"), SIM)
    c.eq("corrupt recovery frame DEC", decs(t5), base + [(12, "P"), (13, "P")])
    c.eq("corrupt recovery frame LOSS covers it", any(a <= 10 <= b for a, b in losses(t5)), True)
    # 丟的下一張就是恢復幀（往返很短時會發生）：直接送
    t6 = run(init(VR_RFI) + frames("1I 2P 4V 5P"), SIM)
    c.eq("next is RFI DEC", decs(t6), [(1, "I"), (2, "P"), (4, "P"), (5, "P")])
    c.eq("next is RFI end", hold_end_rfi(t6), [(4, 0, 4)])
    # 第一張 IDR 之前的型 5 不算數
    t7 = run(init(VR_RFI) + frames("1P 3V 4P 5I 6P"), SIM)
    c.eq("before the first IDR DEC", decs(t7), [(5, "I"), (6, "P")])
    return t


# ── 13：§VR-AV1-RFI：解碼器自己出過錯或重新來過時，恢復幀不算數，只認 IDR ──
@scenario
def s13(c):
    # LiReportVrLoss（H）：之後的型 5 一律扣下，到 IDR 為止；IDR 之後恢復正常，下一次丟幀又可以用恢復幀
    t = run(init(VR_RFI) + frames("1I 2P") + "H\n" + frames("3-4P 5V 6P 7I 8P 10P 11V 12P"), SIM)
    c.eq("H DEC", decs(t), [(1, "I"), (2, "P"), (7, "I"), (8, "P"), (11, "P"), (12, "P")])
    c.eq("H hold end", (hold_end(t)[0][0], hold_end_rfi(t)[0][0]), (7, 11))
    # 網路丟幀的停送中，解碼器又回報錯誤
    t2 = run(init(VR_RFI) + frames("1I 2P 4P") + "H\n" + frames("5V 6P 7I 8P"), SIM)
    c.eq("H during hold DEC", decs(t2), [(1, "I"), (2, "P"), (7, "I"), (8, "P")])
    # 解碼器回 DR_NEED_IDR 之後
    t3 = run(init(VR_RFI) + frames("1I") + "need\n" + frames("2P 3P 5P 6V 7P 8I 9P 11P 12V"), SIM)
    c.eq("DR_NEED_IDR DEC", decs(t3), [(1, "I"), (2, "P"), (8, "I"), (9, "P"), (12, "P")])
    # 停送之前的那張（還沒停送時）解碼器要 IDR，接著才丟幀
    c.eq("DR_NEED_IDR IDRREQ", count(t3, "IDRREQ"), 1)
    c.note("H DEC=%s need DEC=%s" % (dec_str(decs(t)), dec_str(decs(t3))))
    return t


def main(argv):
    global SIM
    verbose = "-v" in argv
    args = [a for a in argv if a != "-v"]
    if "--sim" in args:
        i = args.index("--sim")
        SIM = args[i + 1]
        del args[i:i + 2]
    sel = set(args)
    nfail = 0
    for fn in RESULTS:
        if sel and fn.__name__ not in sel:
            continue
        c = Check(fn.__name__)
        try:
            t = fn(c)
        except Exception as e:  # noqa: BLE001
            c.fails.append("exception: %s" % e)
            t = []
        status = "PASS" if not c.fails else "FAIL"
        print("%-4s %s" % (fn.__name__, status))
        for n in c.notes:
            print("       %s" % n)
        for f in c.fails:
            print("       FAIL: %s" % f)
        if verbose and t:
            print("\n".join("         | " + l for l in t))
        if c.fails:
            nfail += 1
    print("scen: %s" % ("ALL PASS" if nfail == 0 else "%d FAILED" % nfail))
    return 1 if nfail else 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
