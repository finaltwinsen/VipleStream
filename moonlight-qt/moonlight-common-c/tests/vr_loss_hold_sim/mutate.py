# §VR-AV1-LOSS：變異測試。每次在 VideoDepacketizer.c 的複本（放在 build/mut/<名>/）上弄壞一處，
# 編成 build/mut_<名>，再跑 scen.py、fuzz.py（hold 場次）與 diff.py（舊行為），看有沒有至少一項失敗。
# repo 的 src/ 不會被動到。
#
#   python mutate.py            全部
#   python mutate.py M1 M5      只跑指定的
import os
import shutil
import subprocess
import sys

from simlib import OUT

HERE = os.path.dirname(os.path.abspath(__file__))
SRC = os.path.normpath(os.path.join(HERE, "..", "..", "moonlight-common-c", "src", "VideoDepacketizer.c"))

# (名稱, 說明, 原字串, 換成)；原字串在檔案裡必須剛好出現一次
MUTANTS = [
    ("M1", "丟幀分支（間隔）不設 waitingForIdrFrame",
     "                    }\n                    waitingForIdrFrame = true;\n",
     "                    }\n"),
    ("M2", "notifyFrameLost 拿掉新條件（回到只看 !waitingForIdrFrame）",
     "if (!waitingForIdrFrame || (vrLossHold && idrFrameProcessed)) {",
     "if (!waitingForIdrFrame) {"),
    ("M3", "reportFrameLossToHost 拿掉 hold 分支（等 IDR 就要 IDR）",
     "if (waitingForIdrFrame && !(vrLossHold && idrFrameProcessed)) {",
     "if (waitingForIdrFrame) {"),
    ("M4", "dropFrameStateFrom 不進入停送",
     "bool holdForIdr = vrLossHold && idrFrameProcessed;",
     "bool holdForIdr = false;"),
    ("M5", "停送中又丟幀時不走 LOSS 分支",
     "(!waitingForIdrFrame || vrLossHold)) {",
     "!waitingForIdrFrame) {"),
    ("M6", "IDR 到了不結束停送（不呼叫 vrLossHoldEnd）",
     "        vrLossHoldEnd(frameIndex, frameVrResume ? \"RFI\" : \"IDR\");\n",
     "\n"),
    ("M7", "videoDepacketizerHoldForIdr 什麼都不做",
     "        dropStatePending = true;\n    }\n}\n",
     "    }\n}\n"),
    ("M8", "hold 不要求 recovery=intra",
     "vrLossHold = vrIntraRecovery && (VrFlags & VIPLE_VR_SF_LOSS_HOLD) != 0;",
     "vrLossHold = vrSession && (VrFlags & VIPLE_VR_SF_LOSS_HOLD) != 0;"),
    ("M9", "扣下的幀不計數",
     "                    vrHoldWithheld++;",
     "                    ;"),
    ("M10", "第一張 IDR 之前也進入停送",
     "bool holdForIdr = vrLossHold && idrFrameProcessed;",
     "bool holdForIdr = vrLossHold;"),
    ("M11", "第一張 IDR 之前的丟幀也報 LOSS（reportFrameLossToHost）",
     "if (waitingForIdrFrame && !(vrLossHold && idrFrameProcessed)) {",
     "if (waitingForIdrFrame && !vrLossHold) {"),
    ("M12", "第一張 IDR 之前的 notifyFrameLost 也報 LOSS",
     "if (!waitingForIdrFrame || (vrLossHold && idrFrameProcessed)) {",
     "if (!waitingForIdrFrame || vrLossHold) {"),
    ("M13", "（舊行為）間隔分支的條件改成看 vrIntraRecovery——沒有 hold 的場次也會受影響",
     "(!waitingForIdrFrame || vrLossHold)) {",
     "(!waitingForIdrFrame || vrIntraRecovery)) {"),
    ("M14", "（舊行為）reportFrameLossToHost 的條件寫反成只看 idrFrameProcessed",
     "if (waitingForIdrFrame && !(vrLossHold && idrFrameProcessed)) {",
     "if (waitingForIdrFrame && !idrFrameProcessed) {"),
    ("M15", "（舊行為）notifyFrameLost 的條件改成看 vrIntraRecovery",
     "if (!waitingForIdrFrame || (vrLossHold && idrFrameProcessed)) {",
     "if (!waitingForIdrFrame || (vrIntraRecovery && idrFrameProcessed)) {"),
    ("M16", "§VR-AV1-RFI：server 沒回 holdRfi=1 也讓型 5 的幀結束停送",
     "if (vrHoldRfi && vrHoldActive && waitingForIdrFrame && !vrHoldIdrOnly &&",
     "if (vrHoldActive && waitingForIdrFrame && !vrHoldIdrOnly &&"),
    ("M17", "§VR-AV1-RFI：解碼器出過錯也接受恢復幀",
     "if (vrHoldRfi && vrHoldActive && waitingForIdrFrame && !vrHoldIdrOnly &&",
     "if (vrHoldRfi && vrHoldActive && waitingForIdrFrame &&"),
    ("M18", "§VR-AV1-RFI：恢復幀不通知控制通道的狀態機",
     "vrFrameIsIdr || frameVrResume);",
     "vrFrameIsIdr);"),
    ("M19", "§VR-AV1-RFI：IDR 之後不解除「只認 IDR」",
     "            vrHoldIdrOnly = false;\n",
     "            ;\n"),
    ("M20", "§VR-AV1-RFI：解碼器重新來過時不要求 IDR",
     "    vrHoldIdrOnly = true;  // §VR-AV1-RFI：decoder 重新來過",
     "    // §VR-AV1-RFI：decoder 重新來過"),
    ("M21", "§VR-AV1-RFI：恢復幀的旗標沿用到下一幀",
     "        frameType = FRAME_TYPE_PFRAME;\n        frameVrResume = false;\n",
     "        frameType = FRAME_TYPE_PFRAME;\n"),
]


# 用 PATH 上的 bash 的完整路徑：Windows 的 CreateProcess 會先找 System32，裸的 "bash" 會叫到 WSL
BASH = shutil.which("bash") or "bash"


def sh(cmd):
    p = subprocess.run(cmd, cwd=HERE, stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
    return p.returncode, p.stdout.decode("utf-8", "replace")


def main(argv):
    sel = set(argv)
    src = open(SRC, encoding="utf-8", newline="").read().replace("\r\n", "\n")  # 工作樹是 CRLF，跨行的原字串照 LF 寫
    py = sys.executable
    survived = 0
    for name, desc, old, new in MUTANTS:
        if sel and name not in sel:
            continue
        n = src.count(old)
        if n != 1:
            print("%-4s ERROR: pattern found %d times (%s)" % (name, n, desc))
            survived += 1
            continue
        d = os.path.join(OUT, "mut", name)
        os.makedirs(d, exist_ok=True)
        path = os.path.join(d, "VideoDepacketizer.c")
        with open(path, "w", encoding="utf-8", newline="") as f:
            f.write(src.replace(old, new))
        rc, out = sh([BASH, "build.sh", "--one", "mut_" + name, path])
        if rc != 0:
            print("%-4s ERROR: build failed\n%s" % (name, out[-800:]))
            survived += 1
            continue
        killed = []
        rc, out = sh([py, "scen.py", "--sim", "mut_" + name])
        if rc != 0:
            killed.append("scen(" + ",".join(l.split()[0] for l in out.splitlines() if l.endswith(" FAIL")) + ")")
        rc, out = sh([py, "fuzz.py", "--seeds", "1", "--sim", "mut_" + name])
        if rc != 0:
            killed.append("fuzz")
        rc, out = sh([py, "diff.py", "--seeds", "1", "--frames", "1500", "--new", "mut_" + name, "--new-src", path])
        if rc != 0:
            killed.append("diff")
        print("%-4s %-8s %s — %s" % (name, "KILLED" if killed else "SURVIVED", desc, " ".join(killed) or "-"))
        if not killed:
            survived += 1
    print("mutate: %s" % ("ALL KILLED" if survived == 0 else "%d survived / errors" % survived))
    return 1 if survived else 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
