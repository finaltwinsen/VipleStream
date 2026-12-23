# vr_loss_hold_sim：§VR-AV1-LOSS（loss hold）的影像重組模擬器與測試

VR 串流用 AV1 時，丟一張畫面之後如果繼續把後面的幀送進頭盔的解碼器，畫面會一路壞到場次結束。§VR-AV1-LOSS 的做法：
server 在協商回應帶 `lossHold=1` → client 把 `VIPLE_VR_SF_LOSS_HOLD`（0x20）放進 `VrFlags` → 影像重組（`VideoDepacketizer.c`）
在第一張 IDR 之後只要丟幀，就照樣回報 VR 的 LOSS（不呼叫一般的 `LiRequestIdrFrame()`），並把之後收齊的幀全部扣下，
直到下一張 IDR。這個目錄守兩件事：

1. **沒帶 0x20 的場次，行為和改動前逐字相同**（差分測試）。Android／Quest client 共用同一份程式、不會帶這個旗標。
2. hold 的每一條規則都有測試，而且弄壞任何一處會有測試失敗（變異測試）。

模擬器把**真的** `VideoDepacketizer.c` 接上假的時鐘與自己組出來的 RTP 影片封包，其餘相依（控制通道、解碼器、
佇列、log）全部是替身，每一次呼叫印成一行軌跡。它是模型，不是實測：沒有 FEC 佇列（`RtpVideoQueue.c`）、沒有
`ControlStream.c` 的 LOSS 狀態機（`vrRecoveryReportLoss` 會不會真的送出、何時重送）、沒有真的解碼器。

這個目錄不在 `check_commonc_sync.ps1` 的範圍內，也不接進任何建置腳本；全部是獨立編譯，只讀 repo 的原始碼。

## 怎麼跑

需要 gcc、bash、python 3。Windows 上用 MSYS2 ucrt64：

```bash
export PATH=/c/msys64/ucrt64/bin:$PATH
bash run_tests.sh                 # 編譯＋逐項情境＋差分測試＋亂數不變式，約 30 秒
bash run_tests.sh --ref <提交>    # 差分測試的「改動前」改用那個提交（預設＝第一個加進 vrLossHold 的提交的上一個，自動找）
bash run_tests.sh --mutate        # 最後再跑變異測試，約多 3～4 分鐘
```

產物放在 `$LHSIM_BUILD`（預設是這個目錄底下的 `build/`，已列在 `.gitignore`）。最後一行印 `ALL PASS` 才算過。

個別跑：

| 指令 | 內容 |
|---|---|
| `bash build.sh` | 編 `sim_new`（工作樹的 `VideoDepacketizer.c`）與 `sim_old`（改動前的版本，`git show` 取到 `build/ref/`，標頭用目前的） |
| `python scen.py [-v] [s2 …]` | 逐項情境（13 組），每組印 PASS／FAIL 與關鍵序列；`-v` 另外印整份軌跡 |
| `python diff.py` | 舊行為的差分測試：32 種設定 × 17 串事件（544 次），兩份軌跡逐字比 |
| `python fuzz.py` | hold 場次的亂數不變式（4 種旗標組合 × AV1／HEVC × 3 個種子） |
| `python mutate.py` | 變異測試（21 個變異） |

## 各個檔案

| 檔案 | 說明 |
|---|---|
| `sim.c` | 模擬器本體與全部替身。檔頭有指令與軌跡的格式 |
| `simlib.py` | 跑模擬器、解析軌跡的共用小工具 |
| `scen.py` | 逐項情境與斷言 |
| `diff.py` | 差分測試（也提供亂數事件產生器給 `fuzz.py`） |
| `fuzz.py` | hold 場次的亂數不變式 |
| `mutate.py` | 變異測試 |
| `build.sh`、`run_tests.sh` | 編譯與一次跑完 |

## 模擬器

`sim.c` 從 stdin 讀指令，例如：

```
init vr=0x23 fmt=av1 rfi=0     # VrFlags＝ENABLED|RECOVERY_INTRA|LOSS_HOLD
f 1 I                          # 第 1 幀，IDR，3 個封包
f 2 P
f 4 P                          # 第 3 幀整幀沒到
L 5 0                          # notifyFrameLost(5, false)
c 6 P                          # 中間少一個封包（streamPacketIndex 對不上）
b 7 P                          # 最後酬載長度不合理（AV1）
H                              # videoDepacketizerHoldForIdr()
need                           # 下一張送進解碼器的幀回 DR_NEED_IDR
f 8 I
```

封包照 Sunshine（`AppVersionQuad`＝7.1.431、`IS_SUNSHINE()`）組：RTP 表頭＋`NV_VIDEO_PACKET`＋64 B 酬載，第一個封包帶幀標頭
（VR 場次 24 B 的 0x81、平面場次 8 B 的 0x01），byte 3 是幀型別（AV1 的 IDR 由它決定）。HEVC 的 IDR 由位元流決定
（VPS／SPS／PPS／IDR 切片）。解碼器是 direct-submit。軌跡的每一行：`DEC`（送進解碼器）、`IDRREQ`、`LOSS a b`、`RCV`、
`VRF`（`vrRecoveryOnFrame`）、`KEY`、`LOG`（Limelog）、`EV`（收到的指令）。

假時鐘每讀一次前進 1 µs（同 `vr_repair_sim`）：程式在舊路徑上多讀一次時鐘，log 裡的毫秒數就可能不同，差分測試看得到。

## 逐項情境（scen.py）

| 情境 | 內容 |
|---|---|
| s1 | 沒有 hold 的 VR 場次丟 1 張：LOSS 一次、後面照送、沒有 hold 的 log、沒有 IDR 請求 |
| s2 | hold 場次丟第 6 張：LOSS(6..6)、7～10 扣下、11（IDR）送進去且 `vrRecoveryOnFrame` 的 isIdr＝1、begin／end 各一行、扣下 4 張 |
| s3 | 停送中那張 IDR 自己丟了：再報 LOSS(6..6)、繼續停送、下一張 IDR 才恢復 |
| s4 | 丟的下一張就是 IDR：照送，begin 與 end 在同一幀、扣下 0 張 |
| s5 | `notifyFrameLost`（speculative 0／1）、猜錯了第 3 張其實到了（安靜丟掉）、停送中又收到通知 |
| s6 | 第一張 IDR 之前丟幀（含第一張 IDR 本身損毀）：照舊 `LiRequestIdrFrame`，不報 LOSS、不印 hold |
| s7 | `videoDepacketizerHoldForIdr()`：下一個幀邊界起停送；剛好遇到 IDR 不丟；停送中呼叫沿用同一輪；沒有 hold 的場次呼叫了完全沒有作用 |
| s8 | IDR 一直不來：連續丟幀上限的後備 `LiRequestIdrFrame`（第 123、243 張）、場次在停送中結束 |
| s9 | 連續丟多張、停送中又丟（間隔、通知、損毀、長度不合理）的 LOSS 序列，和沒有 hold 的場次對照 |
| s10 | HEVC 的 hold 場次（IDR 由 NAL 判斷） |
| s12 | §VR-AV1-RFI（0x40）：停送由作廢參考的恢復幀（型 V）結束、`vrRecoveryOnFrame` 當成完整的恢復點；沒帶 0x40 時照舊只認 IDR；host 退回 IDR、恢復幀自己丟了或損毀 |
| s13 | §VR-AV1-RFI：解碼器回報過錯誤（`H`）或回 DR_NEED_IDR 之後，恢復幀不算數、只認 IDR；IDR 之後恢復正常 |
| s11 | 0x20 沒有 RECOVERY_INTRA 時不啟用；長度不合理那條路；解碼器回 DR_NEED_IDR |

s7、s8、s9 斷言的是**目前觀察到的實際行為**（包括幾個不完美的地方，見下面「已知的行為」）；行為有意改動時要跟著改斷言。

## 差分測試（diff.py）

2026-12-23（§REVIEW-1223 U1）起，`build.sh` 會在改動前的那一份補上「丟掉組到一半的 IDR 時直接等 IDR」這個刻意的行為改變
（上游 moonlight-common-c be43885），其餘行為照舊逐字比。

同一串事件餵給 `sim_old` 與 `sim_new`，兩份軌跡必須逐字相同。設定：`VrFlags` ∈ {0x00、0x01、0x03、0x07、0x13、0x1F，
以及帶 0x20 但 hold 不會啟用的 0x20、0x21} × {AV1、HEVC} × RFI {關、開}，共 32 種。每種設定跑 15 串固定情境（`scen.py`
的各種丟幀型態，不含 `H`）與 2 串固定種子的亂數序列（各 2,500 幀：整幀掉、成串掉、損毀、長度不合理、通知
（含 speculative 猜錯與過期的通知）、DR_NEED_IDR、時鐘跳動、往返時間改變、中途重開場次；host 在掉幀後 2～8 幀給 IDR，
偶爾很久不給以觸發連續丟幀上限）。

唯一的正規化：`dropFrameState #k from L<行號>` 的行號是 `__LINE__`，兩個檔案本來就不同，換成「第幾個
`dropFrameState()` 呼叫點」（兩邊各自從原始碼算，數目必須相同）。init 那一行不必正規化：hold 沒啟用時新版多出的
`%s` 是空字串。

## 亂數不變式（fuzz.py）

hold 場次（0x23、0x27、0x33、0x3F × AV1／HEVC，另有 0x63、0x67 的 AV1＝§VR-AV1-RFI，恢復幀可以跳號）跑同一個產生器，另外隨機插入 `H`。第一張 IDR 成功送進解碼器之後：
送進去的 P 幀一定和上一張連續（缺參考的幀一張都不送）、每一張沒收齊的幀都在下一張送進去之前被某一則 LOSS 涵蓋、
`LiRequestIdrFrame` 只來自連續丟幀上限或 DR_NEED_IDR、hold begin／end 成對且 `(final)` 行的數字對得上、送進去的幀號遞增。

## 變異測試（mutate.py）

在 `build/mut/<名>/` 的複本上各弄壞一處（M1～M12 是 hold 的邏輯，M13～M15 是會改到沒有 hold 場次的錯法，M16～M21 是 §VR-AV1-RFI），
再跑 `scen.py`、`fuzz.py`、`diff.py`，每一個都要有至少一項失敗。

## 已知的行為（斷言照實際寫，不代表一定是對的）

- **`notifyFrameLost`、損毀、長度不合理在停送中回報的 LOSS 範圍從 `startFrameNumber` 起算**：停送期間沒有幀送進解碼器，
  `startFrameNumber` 停在停送前，範圍會包含已經報過的幀與扣下的幀（s9：`(3,9)`、`(3,11)`、`(3,13)`；沒有 hold 時是
  `(9,9)`、`(11,11)`、`(13,13)`）。只有間隔那條路用 `nextFrameNumber`，範圍是準的。`vrRecoveryReportLoss` 主要看 `lastLost`，
  影響應該不大，但 host 若依範圍做事要注意。
- **`videoDepacketizerHoldForIdr()` 與 DR_NEED_IDR 之後的第一張被丟掉，但不算在扣下數裡**，hold begin 記的是下一張（s7：
  丟了 3、4，log 寫 `from f=4`、`1 frames withheld`）。
- `notifyFrameLost` 開始的那一輪，`hold begin f=` 是掉的那一張本身；間隔開始的那一輪是掉幀之後第一張收到的。
- 停送中 `idrRetryPoll` 不動作（VR 場次），後備請求只有連續丟幀上限：每扣下 120 張要一次 IDR（120 fps 約 1 秒）；
  `idrRetryRequestedRecently()` 在 VR 場次一律回 false，所以不受往返時間影響（s8）。
