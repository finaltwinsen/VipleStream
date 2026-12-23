# moonlight-common-c：三份副本的上游基底與本地修改摘要

查核日期 2026-12-09。上游：https://github.com/moonlight-stream/moonlight-common-c

repo 裡有三份 moonlight-common-c，都是展平後的檔案（不是 submodule）：

| 代號 | 路徑 | 上游基底 | 基底之後上游又多了 |
|---|---|---|---|
| Q（正本） | `moonlight-qt/moonlight-common-c/moonlight-common-c` | `b187204769974b9af9d2a3c3bca83ad40e4f1ac9`（2026-02-20） | 85 個 commit |
| A | `moonlight-android/app/src/main/jni/moonlight-core/moonlight-common-c` | 同 Q（`src/`、`enet/` 由 `check_commonc_sync.ps1` 把關，與 Q 相同） | 85 個 commit |
| S3 | `Sunshine/third-party/moonlight-common-c` | `7022b337a9a682f1d974aed69f6065fa57b4164f`（2026-03-28，即上游 Sunshine 當時的 gitlink） | 82 個 commit |

巢狀的兩個 submodule 也是展平的：

| 子元件 | Q、A 的基底 | S3 的基底 | 本地修改 |
|---|---|---|---|
| `enet`（https://github.com/cgutman/enet） | `78cc9b4`（2026-02-06） | `c7353c0`（2026-02-20） | `protocol.c`：unreliable fragment 的長度檢查，回移 lsalzman/enet `657eaf9` 的對應部分；`enet.h`、`peer.c`、`protocol.c`：控制連線的來源位址檢查（§ENET-SRC-CHECK，2.1.29）；Windows 的時鐘改用 `QueryPerformanceCounter`（`win32.c`）、重送逾時至少 15 ms（`protocol.c`，只有 Windows）。三份的改動相同，見 [`enet.patch`](enet.patch)。`unix.c` 只差換行 |
| `nanors/deps/simde`（https://github.com/simd-everywhere/simde-no-tests） | `595b743` | `595b743` | 沒有 |

基底的找法：把每份副本的 git tree（blob SHA）拿去和上游每一個 commit 比，取「修改＋本地新增」最少的 commit。
Q 的四個 gitlink（moonlight-common-c、qmdnsengine、h264bitstream、SDL_GameControllerDB）都正好等於上游 moonlight-qt
2026-04-06～04-08 那幾個 commit 的 gitlink；S3 比對出來的 commit 群包含上游 Sunshine 2026-03-28 的 gitlink `7022b33`。

## S3（Sunshine）

完整 patch：[`sunshine-moonlight-common-c.patch`](sunshine-moonlight-common-c.patch)（12 檔修改，+2892／−324 行；不含下面兩個新檔）。

server 只編譯 `src/RtspParser.c`、幾個標頭與 `enet/`；其餘修改過的 `.c` 檔在 server 的建置中沒有用到。

| 檔案 | +／− | 主要標記 |
|---|---|---|
| `src/RtpVideoQueue.c` | +2118／−160 | §VR-REPAIR-RTT、§K.17、§M01-B、§VR-MULTILINK-HOLD、§FRZ-RESYNC-SENTINEL、§VR-LINK-REPAIR、§FRZ-B1 |
| `src/VideoDepacketizer.c` | +296／−32 | §VR、§FRZ-WATCHDOG、§K.10、§PERF-1113、§FRZ-B2 |
| `src/InputStream.c` | +194／−55 | §REVIEW-1118、§REVIEW-1118B、§SC-HID |
| `src/ControlStream.c` | +185／−72 | §REVIEW-1118、§REVIEW-1118B、§PYROWAVE |
| `src/Limelight.h` | +153／−7 | §VR、§VR-REPAIR-RTT、§SC-HID、§ABR、§MP-ADV、§PYROWAVE |
| `src/RtspConnection.c` | +58／−6 | |
| `src/Input.h` | +33 | §SC-HID、§KBD-IME-STATE、§LAT-2D |
| `src/VideoStream.c` | +33 | §REVIEW-1118B |
| `src/RtspParser.c` | +21／−1 | §REVIEW-1103、§REVIEW-1127（解析界限） |
| `src/SdpGenerator.c` | +18／−1 | §ABR |
| `src/PlatformThreads.h`、`src/Video.h` | +3 | §PERF-1113 |

本地新增：`src/VipleVr.h`、`src/VrRepairRtt.h`（VR 協定定義，給 server 端共用）。

## Q（moonlight-qt，正本）

patch 約 700 KB，沒有存成檔案。重新產生的方法見 [`../README.md`](../README.md) 的「重新產生」一節。
27 檔修改（+9685／−493 行）、13 檔新增。

| 檔案 | +／− | 主要標記 |
|---|---|---|
| `src/ControlStream.c` | +3332／−168 | §REVIEW-1118／1119、§M01-C、§Q-REMOTE、§VR-LINK-GRACE、§Q-ENET-RECONNECT、§VR |
| `src/RtpVideoQueue.c` | +2840／−66 | §VR-REPAIR-RTT、§PERF-1113、§ABR-ADAPT、§K.17、§M01-B、§FRZ-RESYNC-SENTINEL、§VR-LINK-REPAIR |
| `src/VideoStream.c` | +1064／−9 | §VR-REPAIR-RTT、§FLAT-REPAIR、§M01-A、§FRZ-ESCALATE、§REVIEW-1119／1120 |
| `src/VideoDepacketizer.c` | +597／−47 | §VR-AV1-LOSS、§FRZ-WATCHDOG、§IDR-RETRY、§K.10 |
| `src/InputStream.c` | +524／−80 | §REVIEW-1103／1111／1118B／1119／1204、§M01-C、§LAT-2D、§Q-ENET-RECONNECT |
| `src/Connection.c` | +471／−12 | §Q-FALLBACK-CLEANUP-FIX、§HOTSPOT-FLAT、§VR-MULTILINK、§SINGLE-INST-NET、§REVIEW-1103／1119 |
| `src/RtpVideoQueue.h` | +313 | §VR-REPAIR-RTT、§ABR-ADAPT、§K.17、§FLAT-REPAIR |
| `src/AudioStream.c` | +256／−35 | §M01-A、§Q-MEDIA-UDP-FALLBACK、§AUD-OVFL-RATE、§Q-AUDIO-RING、§REVIEW-1103 |
| `src/Limelight.h` | +218／−7 | §VR、§SC-HID、§LAT-2D、§ABR、§FLAT-ML |
| `src/RtpAudioQueue.c` | +185／−27 | §M01-A、§AUD-PLC-GAP |
| `src/RtspConnection.c` | +119／−12 | §REVIEW-1103／1127、§PERF-1113 |
| `src/Platform.c` | +86／−1 | §PERF-1113、§CTRL-LOCK-ONCE、§REVIEW-1103 |
| `src/Limelight-internal.h` | +77 | §VR-API-GATE、§VR-LINK-CTRL、§M01-A／C、§REVIEW-1120／1204 |
| 其餘 14 檔 | 各新增不到 60 行 | `RecorderCallbacks.c`、`PlatformSockets.c`、`Input.h`、`PlatformCrypto.c／.h`、`RtspParser.c`（與 S3 相同）、`SdpGenerator.c`、`SimpleStun.c`、`rswrapper.c`、`CMakeLists.txt`、`Misc.c`、`FakeCallbacks.c`、`PlatformThreads.h`、`Video.h` |

本地新增（我們自己的程式碼，住在這個目錄裡）：`src/QuicTransport.c／.h`（MP-QUIC 傳輸，約 5000 行）、
`src/VrMultiLink.c／.h`（VR 多連線，約 3600 行）、`src/StreamGuards.h`、`src/PlatformNetIf.c／.h`、`src/UdpTunnel.c／.h`、
`src/HolePunch.c／.h`、`src/VipleVr.h`、`src/VrRepairRtt.h`。

## A（Android）

`src/` 與 `enet/` 和 Q 相同，例外只有 `src/PlatformNetIf.h` 多 6 行（`lcSetNetInterfacesFromJni()`，Android 由 Java 層餵網卡清單；
`check_commonc_sync.ps1` 的白名單）。另外留著舊版的建置檔：`appveyor.yml`、`reedsolomon/rs.c／rs.h`、舊的 `CMakeLists.txt`、
`.gitmodules`、`.github/workflows/codeql.yml`。`Android.mk` 不編它們（FEC 走 `src/rswrapper.c`＋`nanors`）。

## 三份之間

- Q 對 A：見上一節。
- Q 對 S3：S3 少了所有 client 專用的新檔（QuicTransport、VrMultiLink、UdpTunnel 等），`ControlStream.c`、`VideoStream.c` 等也停在較早的版本；
  server 實際編譯的 `src/RtspParser.c` 兩邊相同。`check_commonc_sync.ps1` 的規則 (2) 只要求 server 實際編譯的檔案一致。

## 上游在基底之後的修正

S3 的基底在比檔案數時有三個 commit 平手（`7022b33`、`7b026e7`、`2600bea`），改比內容行數後 `7022b33` 差異最少（+4813／−334），所以取它。

以下是 `7022b33..master` 中與解析、記憶體安全或競態有關的 commit（節錄）。抽查結果：`7b026e7`、`bf71226`、`18922a1`、`2b45ee9`
的特徵行在三份副本都找不到；`dc09c9f` 的修正寫法在 Q 的 `src/PlatformSockets.c` 已經有（本地自行修過）。其餘沒有逐一核對。

- `7b026e7` Harden RTSP handling for malformed Session headers and oversized responses
- `5ec8397` Fix memory leak if duplicate RTSP options are inserted
- `aeba988` Rework RTSP parser to fix many spec compliance issues
- `c7dff22` Add replay detection to RTSP and control streams
- `bf71226` fix(video): bound frame reassembly and reject missing SOF
- `18922a1` Reject audio packets with no payload
- `2b45ee9` Fix PKCS7 padding for 16-byte aligned blocks
- `dc09c9f` Fix incorrect mask logic in isInSubnetV6
- `e64327c` Add a lock to fix races in the VideoDepacketizer；`a0262e7`、`541e396`、`eac4c46` 等一批競態修正（2026-11-10～12）

我們的 §REVIEW-1103／1127 已經在 `RtspParser.c` 加了界限檢查，但和上游的做法不同；要逐一比對才知道哪些已經涵蓋。

### 已回移（2026-12-09，Q 與 A；S3 不編這兩個檔，未修改）

- `41cedb8`＋`e80a786`（`src/ControlStream.c`）：斷線攔截只認定址到本端 peer 的單一 DISCONNECT（peerID、sessionID、來源位址都要相符），
  長短兩種標頭都支援；不符合的交回 ENet 處理。本地調整：peer 從 host 的 peer 表查，重連試用期間（新連線還沒發布）也認得 host 的拒絕。
  Sunshine 用短標頭的 DISCONNECT 斷線，攔下之後要等斷線事件逾時（約 1.1 秒）才處理，與上游相同。
- `bf71226`（`src/VideoDepacketizer.c`）：單幀重組大小與片段數有上限，release 建置也拒收沒有 SOF 的封包。大小上限由上游固定的 32 MiB
  改為 max(32 MiB, 4×1024×packetSize)（最高 512 MiB），涵蓋自訂的大封包；片段數上限 65536。SOF 檢查放在 assert 與 PyroWave 部分幀標記之前，
  恢復請求沿用本地的 `reportFrameLossToHost`。上游的 h4、h10 兩段與本地修改手動合併。

