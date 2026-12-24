# 第三方元件：清單、上游基底與風險摘要

查核日期：2026-12-09。這是六階段計畫的第 1、2 階段（盤點、找上游基底與本地修改）。後面的階段（分級深度審查、fuzzing、
加固旗標、把 SYSTEM 服務對外的部分拆權限、自己建預建二進位、熱路徑效能）不在這份文件裡。

> 這份文件只記錄現況、標出風險，沒有修改任何 vendored 程式碼或建置檔。

## 檔案

| 檔案 | 內容 |
|---|---|
| [`inventory.json`](inventory.json) | 機器可讀的元件清單（118 筆）。每筆有種類、路徑、上游、版本或基底 commit、授權、執行位置、tier 與理由、來源追溯、本地修改摘要、OSV 查詢條件 |
| [`patches/`](patches/) | 各 vendored 元件相對上游基底的本地修改（只含「上游有、我們改了內容」的檔案；只差換行的檔案不列）。moonlight-common-c 的修改太大，改成摘要 [`patches/moonlight-common-c.md`](patches/moonlight-common-c.md) |
| [`osv_baseline.json`](osv_baseline.json) | 第一次 OSV 查詢時已知的 HIGH／CRITICAL（204 筆），每週檢查只在出現**新的**時失敗。列在這裡不代表風險已接受 |
| [`../../tools/third_party/sbom.py`](../../tools/third_party/sbom.py) | 由 inventory 產生 CycloneDX 1.6 SBOM（確定性輸出，不掃二進位） |
| [`../../tools/third_party/osv_check.py`](../../tools/third_party/osv_check.py) | 依 inventory 查 OSV，有新的 HIGH／CRITICAL 時結束碼 1 |
| [`../../.github/workflows/third-party-osv.yml`](../../.github/workflows/third-party-osv.yml) | 每週一與手動觸發，只跑 `osv_check.py` 並寫 job summary；不開 issue、不留言、不 push。這是 repo 根目錄的第一支 workflow（`Sunshine/.github/` 是 vendored 的上游檔，GitHub 不會執行） |

## 分級的定義

- **tier 0**：解析未驗證的網路輸入、在核心模式執行、或以 SYSTEM 身分處理外部輸入。
- **tier 1**：處理已驗證的網路輸入，或解碼 server 送來的影音。
- **tier 2**：只處理本機資料，或只在建置時使用。

執行位置的縮寫：S-W＝server-win、S-L＝server-linux、C-W＝client-win、C-L＝client-linux、And＝android、HS＝頭盔（Steam Frame）、
KRN＝driver/kernel、build＝build-only。

## 數量

| | tier 0 | tier 1 | tier 2 | 合計 |
|---|---:|---:|---:|---:|
| 元件數 | 30 | 28 | 60 | 118 |

依種類：vendored 原始碼 37、系統套件（MSYS2／Ubuntu／Qt／vcpkg／Flatpak runtime）28、預建二進位 18、FetchContent 與以 commit 鎖定的下載 13、
Maven 7、隨產品出貨的外部執行檔 6、建置工具 5、建置前 clone 2、gitlink 1、npm 1（lockfile 內 223 個套件）。

同一份程式碼出現在多個位置時：moonlight-common-c 與 PyroWave 各列三筆（三份副本），enet、SIMDe、Granite、googletest、doxyconfig
各列一筆、`paths` 列出全部副本。

## 主要風險（只記錄，未修）

依「暴露程度 × 落後程度」排序。

1. **Android 的 OpenSSL 是 1.1.1q（2022-07）**（`android-openssl`，tier 0）。1.1.1 系列 2023-09 已停止公開維護，之後的安全修正
   （1.1.1r～1.1.1w 與 EOL 後的問題）都沒有。檔案與上游 moonlight-android 完全相同，上游也還沒換。
2. **Windows server 靜態連結的 OpenSSL、curl、miniupnpc**（`win-server-*`，tier 0，SYSTEM）：2026-12-25 起由
   `Sunshine/scripts/windows/build-server-libs.sh` 從固定版本的官方原始碼建置並核對 SHA256（OpenSSL 3.5.10 LTS、curl 8.24.0、
   miniupnpc 2.3.5），不再用 MSYS2 滾動更新的套件；Windows client 的 OpenSSL 也換成同一版（`moonlight-qt/scripts/windows/build-openssl-dlls.cmd`）。
   server 的 zlib 1.3.2 仍來自 MSYS2。以前的 OpenSSL 3.6.1 有 4 個 CRITICAL、27 個 HIGH，curl 8.19.0 有 10 個 CRITICAL、19 個 HIGH。
3. **三份 moonlight-common-c 的基底比上游舊 82～85 個 commit，而且本地修改很大**（約 1 萬行修改＋1 萬行新增，tier 0）。之後上游有
   RTSP 回應大小上限（`7b026e7`）、RTSP 解析器重寫、重送偵測、frame reassembly 界限、2026-11 一批競態修正。抽查四個 commit 的特徵行，
   三份副本都沒有（另一個 `dc09c9f` 的修正在 moonlight-qt 副本已經有相同寫法）；其餘沒有逐一核對是否另行移植。
   修改量讓同步成本很高。2026-12-09 已在兩份 client 副本回移 frame reassembly 界限（`bf71226`）與斷線封包的對象檢查（`41cedb8`、`e80a786`）。
   細節見 [`patches/moonlight-common-c.md`](patches/moonlight-common-c.md)。
4. **picoquic 是我們的 fork，與上游的 merge-base 在 2026-05-20，上游之後又前進 986 個 commit**；picotls 鎖在 2026-04-20，
   之後 223 個 commit（tier 0，每個產品都有）。OSV 對這兩個 repo 幾乎沒有資料，所以「查無弱點」沒有參考價值。
5. **qmdnsengine 的內容停在 2020-09**（`qt-qmdnsengine`，tier 0，解析區網上任何人都能送的 mDNS）。上游 2025-09 修了 use-after-free
   （`0bbe56e`），2026-12 已回移；另外本地加上解析器的位移與名稱長度界限（上游沒有）。上游 moonlight-qt 已經更新到 `920c097`，其餘 commit 沒有同步。
6. **FFmpeg 有三個來源**（2026-12-22 整理過，當初盤點時都落後或沒有來源紀錄）：Windows client 是自己從上游 n8.1.4 建的 DLL
   （`moonlight-qt/scripts/windows/build-ffmpeg-dlls.sh`）；頭盔是官方 n9.0.3 加上 cgutman fork 的補丁；server 用 LizardByte build-deps 的預建包，
   兩個平台固定同一個 tag（n8.1.2）並核對 SHA256。server 那份只編進編碼器、AMF 解碼器與 bitstream filter，n8.1.3 以後修的
   demuxer、muxer 與解碼器弱點不在裡面；上游沒有 n8.1.4 的預建包，下一版是 FFmpeg 9＋NVENC 13.1，要等 NVENC 程式碼一起升。
7. **頭盔的影片模式直接處理網際網路內容**：QtWebEngine 關掉了 sandbox（manifest 設 `QTWEBENGINE_DISABLE_SANDBOX=1`）又會載入任意網站；
   yt-dlp 解析任意網站，「更新」按鈕會下載最新版、不驗 hash；解出的網址交給 FFmpeg 的 libavformat 開啟（`mediapipeline.cpp`），
   所以頭盔的 FFmpeg、dav1d、libplacebo 都列 tier 0，FFmpeg 的 demuxer 與網路協定 CVE（HLS、TLS 等）在這裡是相關的。
   KDE runtime 只鎖分支 6.11，Chromium 版本不固定。
8. **會進入出貨產物、卻沒有鎖版或沒有 hash 的建置輸入**：linuxdeploy／plugin-qt 用 `continuous`（AppImage runtime 會跟著出貨）、
   CUDA .run 不驗 hash、server FFmpeg 不驗 hash、nlohmann/json 只驗 MD5、Gradle wrapper 沒有 `distributionSha256Sum`、Maven 相依沒有
   verification 檔、MSYS2 與 vcpkg 沒有鎖版。另外容器腳本只在第一次建容器時 `apt-get install`，之後不會升級，AppImage 內附的 Ubuntu
   函式庫可能比下表列的 Security 版本舊。
9. **ViGEmBus 1.21.442 核心驅動**（tier 0，核心模式）：上游已宣布停止維護，最新 tag 是 v1.22.0。
10. **Android 的 Maven 相依**：BouncyCastle 1.87、okhttp 4.12.0、jmdns 3.6.5（2026-12-25 查 OSV 都沒有已知弱點）；後兩個是 tier 0
    （未驗證 HTTP 與 mDNS）；jcodec 0.2.5 解析 server 的 SPS，上游很久沒有更新。

其他值得記下的：

- **web UI 的 npm**：vue-i18n 11.3.0 有 3 個 XSS 與 1 個 prototype pollution 的 HIGH，`@vue/server-renderer` 有 1 個 XSS；nanoid、postcss、
  source-map-js 的 HIGH 掛在 vue 的編譯器相依下（lockfile 不標 dev，但多半不會進打包結果）。開發相依另有 1 個 CRITICAL、25 個 HIGH。
- **h264bitstream** 上游 2018 年後實質無人維護，我們修了三處越界寫入（§REVIEW-1119），沒有回饋上游。
- **discord-rpc** 上游已封存。**ncnn 20250503**（Linux、頭盔）有 1 個 HIGH（`ParamDict::load_param` 越界寫入）；2026-12-21 已隨 RIFE／NCNN 補幀移除（§NO-RIFE）。
- 本地修過的上游 bug（沒有回饋上游）：tray 的 use-after-free、Simple-Web-Server handler 例外讓 server 結束、libdisplaydevice 還原時卡死、
  PyroWave 解碼器遇到 0 長度封包不前進、NvVideoParser 的 AV1 狀態錯誤。

## 沒有來源紀錄的預建二進位

「來源紀錄」＝能指出確切的上游版本與取得方式，並能驗證檔案就是那一份（blob 相同或有 hash）。下列沒有：

| 元件 | 檔案 | 已知資訊 |
|---|---|---|
| `win-client-ffmpeg` | `avcodec-62.dll`、`avutil-60.dll`、`swscale-9.dll` | n8.1.4；自己從上游原始碼建置（`moonlight-qt/scripts/windows/build-ffmpeg-dlls.sh`） |
| `win-client-dav1d` | `libdav1d-7.dll`（出貨的那個） | 1.5.3；同上。另一個 `dav1d.dll`（1.5.1）來自上游 prebuilts 但沒有出貨 |
| `win-client-msys2-runtime` | `libva.dll`、`libva_win32.dll`、`libiconv-2.dll`、`zlib1.dll`、`libwinpthread-1.dll` | 從 MSYS2 複製 |
| `win-client-onnxruntime` | `onnxruntime.dll` 等 | **2026-12-14 已移除**（隨 DirectML 補幀一起拿掉，inventory.json 已刪這一筆）。原為 1.24.4，看起來來自 NuGet，沒有記錄 |
| `win-client-ncnn` | `ncnn.dll` | **2026-12-21 已移除**（隨 RIFE／NCNN 補幀一起拿掉，inventory.json 已刪這一筆）。原為 `1.0.20260428`，對不到任何上游 release tag |
| `win-client-nvofa` | `NvOFFRUC.dll`、`cudart64_110.dll` | **2026-12-24 已移除**（隨一般補幀一起拿掉，inventory.json 已刪這一筆）。原為 Optical Flow SDK 5.0、CUDA 11.8.89；NVIDIA 專有 |
| `win-client-aftermath` | `GFSDK_Aftermath_Lib.x64.dll` | 2.26；目錄被 gitignore，建置機上有才會打包（2.0.520 的 client zip 裡有），release 不可重現 |
| `win-client-msvc-runtime` | `msvcp140*.dll`、`vcruntime140*.dll`、`vcomp140.dll` | 14.44.35211.0，Microsoft 簽章；repo 沒有記錄來源 |
| `server-ffmpeg-build-deps` | server 靜態連結的 FFmpeg | 上游 release 固定 tag 並核對 SHA256；兩個平台都是 n8.1.2 |
| `win-server-*`（OpenSSL、curl、miniupnpc 以外） | MSYS2 靜態庫 | 有版本（2026-12-09 在開發機觀察），沒有每個 release 的紀錄 |

有來源紀錄的預建檔：`libplacebo-360.dll`、`SDL2.dll`（sdl2-compat 2.32.62）、`SDL3.dll`、`SDL2_ttf.dll`、`opus.dll`、
`discord-rpc.dll`、`detours.lib` 都與上游 moonlight-qt-prebuilts 某個版本的 blob 相同；Android 的 OpenSSL、libopus `.a` 與上游
moonlight-android 相同；`openvr_api.dll` 有逐檔 sha256 與 Valve 簽章紀錄；ViGEmBus、xrizer、ncnn 原始碼、yt-dlp 有 SHA256。

## 授權義務（GPL 等；不是法律意見）

- **我們的三個產品本身都是 GPL-3.0**（Sunshine、moonlight-qt、moonlight-android 的上游授權）。散布二進位就要能提供完整的對應原始碼，
  GPL 定義的對應原始碼包含「控制編譯與安裝的腳本」。目前 `build_*.cmd`、`build-tools/`、Linux release 容器建置腳本都是本機檔、不在 repo，
  這是一個缺口。
- **隨產品出貨的 GPL 第三方**：moonlight-common-c（GPL-3.0，三個產品都有）、libdisplaydevice（GPL-3.0，Windows server）、
  xrizer（GPL-3.0，Linux server .deb；打包時已附 GPL 全文與 `SOURCE.txt`，做法正確）、server 的 FFmpeg（含 x264、x265，GPL-2.0-or-later，
  靜態連結）。FFmpeg 的對應原始碼要能指到確切的 build-deps release；Windows 版目前指不出來。OpenComposite（GPL-3.0）已隨 Windows server
  的 `vr\opencomposite\` 出貨，附有 GPL 全文與元件授權（`LICENSE.txt` 等）、`SOURCE.txt`（指向永久 release tag `assets-opencomposite-cff07db75c48`），
  建置腳本（`Sunshine/tools/win_vr/opencomposite/Build-OpenComposite.ps1`、`Export-OpenCompositeSource.ps1`）、`atlbase_shim/atlbase.h` 與 patch 皆已入 git；
  DXVK 3.1.1（zlib/libpng）亦隨 `vr\dxvk\` 出貨並附 `LICENSE` 與 `SOURCE.txt`，`vr\THIRD_PARTY_NOTICES.md` 彙整其子元件授權。
- **viple-ffmpeg（§MEDIA-XCODE，2026-12-18 起）**：server 隨附的影片轉檔程式，FFmpeg 9.0.3 以 LGPL-2.1-or-later 設定自己建置
  （不開 GPL／nonfree／version3，建置腳本會檢查），獨立子行程、不連結進 server；靜態連結 SVT-AV1（BSD-3-Clause-Clear＋AOM 專利授權）、
  dav1d（BSD-2）、Windows 另有 libvpl（MIT）。安裝資料夾附 `LICENSE.txt`（LGPL 全文與各相依授權）與 `SOURCE.txt`（未修改的上游
  release 網址、SHA256、configure 參數），建置腳本 `Sunshine/tools/media_ffmpeg/` 入 git，使用者可以換成自己建的 FFmpeg。
- **LGPL**：Qt（LGPL-3.0，動態連結；要讓使用者能替換、附授權與原始碼取得方式）、libplacebo、FFmpeg client DLL（LGPL 或 GPL，
  要看建置選項，目前不知道）、h264bitstream（LGPL-2.1，靜態連結進 GPL 程式沒有問題）、libiconv。
- **與 GPL 程式一起散布的專有元件**：Nsight Aftermath、NvFBC／NVAPI 標頭（MIT 風格，沒問題）。
  GPL 程式在執行期載入非系統的專有函式庫，是否相容需要另外確認，也要核對各 SDK 的再散布條款。
- **OpenSSL 1.1.1（OpenSSL／SSLeay 授權）靜態連結進 GPL-3.0 的 Android app**：這兩個授權一般認為不相容，`moonlight-android/LICENSE.txt`
  沒有 OpenSSL 例外。上游 moonlight-android 情況相同。換成 OpenSSL 3（Apache-2.0）可以同時解決風險 1。
- 打包流程裡沒找到彙整第三方授權聲明的步驟（例如 `THIRD_PARTY_NOTICES`）；OpenVR 目錄的說明檔要求 driver 套件附
  `LICENSE-OpenVR.txt` 與 `THIRD_PARTY_NOTICES.md`，要再核對 release 裡是否真的有。

## OSV 查詢結果（2026-12-09 第一次執行）

> 下表是當時的版本。2026-12-25 已換掉 `win-server-openssl`、`win-client-openssl`、`win-server-curl`、`win-server-miniupnpc`、
> `android-bouncycastle-*`，現在的版本看 `inventory.json`。

指令：`python3 tools/third_party/osv_check.py`。送出的只有公開的套件名稱與版本、上游 repo 網址、commit SHA、弱點 ID。

- 114 個元件中 95 個有可查的條件（commit、GIT tag、Maven／npm／PyPI／Ubuntu 套件），共 349 個查詢；19 個無法查（NVIDIA 專有 SDK、
  只鎖分支的 Flatpak runtime、Microsoft 執行元件、沒有版本的工具等）。
- 23 個元件有結果：CRITICAL 21、HIGH 183、MEDIUM 160、LOW 73。72 個元件查無結果，**其中大多數是 OSV 沒有收錄那個 repo**
  （moonlight-common-c、enet、qmdnsengine、Simple-Web-Server 等），不代表沒有問題。
- 有 HIGH／CRITICAL 的元件：

| 元件 | tier | CRITICAL | HIGH | 備註 |
|---|---:|---:|---:|---|
| `win-server-openssl`、`win-client-openssl`（3.6.1） | 0 | 4 | 27 | 兩筆各自計算；上游 3.6.5 已修 |
| `win-server-curl`（8.19.0） | 0 | 10 | 19 | 很多在 SMB、LDAP、SSH、cookie、HTTP/2 server push 等我們沒用到的功能 |
| `android-openssl`（1.1.1q） | 0 | 0 | 5 | GIT tag 範圍對維護分支不準：CVE-2019-1543、CVE-2020-1967 在 1.1.1q 之前就修了，CVE-2021-4044 只影響 3.0，都是誤報；EOL 之後的問題 OSV 反而收得不全 |
| `win-server-miniupnpc` | 0 | 0 | 1 | 是 miniupnpd（同一個 repo 的伺服器端）的 CVE，對 miniupnpc 是誤報 |
| `win-server-zlib`、`win-client-msys2-runtime`（zlib 1.3.2） | 0／1 | 0 | 1 | gzwrite 路徑 |
| `android-bouncycastle-prov`（1.77） | 1 | 2 | 2 | GHSA |
| `headset-ffmpeg`（n9.0 fork） | 0 | 0 | 34 | 9.0.2 以後修正；fork 的 24 個 commit 是否已含修正沒有逐一核對 |
| `win-client-ffmpeg`（n8.1）、`server-ffmpeg-build-deps`（Linux n8.1.2） | 1／2 | 0 | 13 | 8.1.3 修正；Windows server 的版本不明 |
| `sunshine-web-ui-npm` | 1 | 1 | 36 | 其中 1 個 CRITICAL、25 個 HIGH 只在開發相依 |
| `ncnn-source`（20250503） | 2 | 0 | 1 | **2026-12-21 已移除**（§NO-RIFE） |
| `ubuntu-pipewire`、`ubuntu-qt6-declarative`、`ubuntu-sdl2-ttf` | 2 | 0 | 各 1 | Ubuntu 26.04 目前版本仍受影響的項目 |

- 嚴重度：先用 OSV 記錄的 `database_specific.severity`（GHSA）或 CVSS v3 向量計算；只有 CVSS v4 向量的（FFmpeg、miniupnp、zlib 多半如此）
  用 v4 指標對應回 v3 公式估算，輸出標「approx」。
- **查詢方式的限制**：(1) 用 commit 或 GIT tag 查時，OSV 依上游 repo 的 commit 範圍判斷，對維護分支（OpenSSL 1.1.1）與一個 repo 多個產品
  （miniupnp）會誤報；(2) 只用到函式庫一部分時（桌面 client 與 server 的 FFmpeg 只用編解碼器、curl 只用 HTTPS），很多結果與我們無關，但頭盔的影片模式會用到 demuxer 與網路協定；(3) Ubuntu 的版本是
  2026-12-09 的 Security／Updates 版本，不是容器裡實際裝的版本。

## vendored 元件的上游基底

找法：把我們的 git tree（blob SHA，不讀工作樹，避免 CRLF 假差異）拿去和上游**每一個** commit 比，取「內容修改＋本地新增」最少、
其次「上游有我們沒帶」最少的 commit；有上游母專案 gitlink 的，以 gitlink 為準。Sunshine 的 16 個前 submodule 比對出來的 commit
都等於上游 Sunshine `dc2dc61d`（2026-03-28）的 gitlink（moonlight-common-c 是三個內容相同的 commit 平手，其中之一就是那個 gitlink），
建置前才 clone 的 inputtino、wlr-protocols 鎖的也是同一天的 gitlink，所以 Sunshine 的 fork 基底就是那一天。

| 元件 | 上游基底 | 結果 | 本地修改 |
|---|---|---|---|
| Simple-Web-Server | `546895a` | 2 檔修改 | [patch](patches/sunshine-simple-web-server.patch)：取 TLS handle、handler 例外不再結束 server、連線數上限、收本體的逾時與讀本體前的檢查、handler 調整單一連線逾時（影片串流） |
| TPCircularBuffer、build-deps、Vulkan-Headers、nv-codec-headers（build-deps 內）、doxyconfig、doxygen-awesome-css、glad、googletest（三份）、wayland-protocols、SDL_GameControllerDB、SIMDe、Granite（子集） | 見 inventory | 完全相同 | 無 |
| AMF（build-deps 內，子集）、flathub shared-modules | 見 inventory | 只差換行 | 無 |
| enet（三份） | 見 inventory | 4 檔修改（三份的改動相同；另 `unix.c` 只差換行） | [patch](patches/enet.patch)：unreliable fragment 的長度檢查，回移 lsalzman/enet `657eaf9` 的對應部分；控制連線的來源位址檢查（§ENET-SRC-CHECK）；Windows 的時鐘從 15.6 ms 一格改成 1 ms，並給重送逾時 15 ms 的下限（只有 Windows） |
| ViGEmClient | `8d71f67` | 1 檔修改 | [patch](patches/sunshine-vigemclient.patch)：DS4 output report 的序號先檢查範圍再當索引 |
| lz4 | v1.10.0 | 三個檔完全相同 | 無 |
| libdisplaydevice | v2026.322.2407 | 2 檔修改 | [patch](patches/sunshine-libdisplaydevice.patch) |
| moonlight-common-c（三份） | `7022b33`／`b187204` | 大量修改 | [摘要](patches/moonlight-common-c.md)、[Sunshine 份 patch](patches/sunshine-moonlight-common-c.patch) |
| nanors | `19f07b5` | 1 檔修改 | [patch](patches/sunshine-nanors.patch)：MSVC 用 `_alloca` |
| nv-codec-headers | `fe32761` | `nvEncodeAPI.h` 換成 Video Codec SDK 13.0 版 | 沒存 patch（整份是 NVIDIA 的標頭） |
| NVAPI | `9296d67` | 子集，完全相同 | 無 |
| NvFBC 標頭 | 上游 Sunshine 的副本 | 完全相同 | 無（原始出處是 NVIDIA Capture SDK，沒有公開 git） |
| OpenVR | v2.15.6 | 子集，上游檔案完全相同 | 只改 `.gitignore`（放行兩個二進位），沒存 patch |
| PyroWave（三份） | `819ba83`（與 `d7a03df`、`7fe0e26` 只差 CMakeLists.txt，取行數最少的） | 子集，2 檔修改（三份相同） | [patch](patches/pyrowave.patch) |
| tray | v2026.323.31823 | 1 檔修改 | [patch](patches/sunshine-tray.patch)：use-after-free |
| qmdnsengine | `b7a5a9f` | 8 檔修改 | [patch](patches/qt-qmdnsengine.patch)：計時器；解析器的位移與名稱長度界限；快取的過濾與筆數上限、查詢頻率上限；回移上游 `0bbe56e` |
| h264bitstream | `34f3c58` | 1 檔修改（另 5 檔只差換行） | [patch](patches/qt-h264bitstream.patch)：越界寫入 |
| NvVideoParser | vk_video_samples `71bcdee` | 目錄重排；23／32 檔相同、7 檔修改 | [patch](patches/qt-nvvideoparser.patch) |
| picoquic（gitlink） | merge-base `d9c705a` | fork 多 11 個 commit | [patch](patches/picoquic.patch) |
| flatpak-builder-tools、kde-protocols、Vulkan 標頭（libs 內） | 見 inventory | 子集，完全相同 | 無 |

**對不上單一上游基底的**：

- `moonlight-qt/libs`（上游 cgutman/moonlight-qt-prebuilts）：最接近的 commit `aba5ddf` 也有 461 檔不同。我們換掉了部分 DLL、加了
  onnxruntime、ncnn、nvofa，所以改用逐檔比對：1118 檔中 918 檔在上游某個版本出現過，其餘列在上面的「沒有來源紀錄」。
- UEVR plugin API 標頭（`Sunshine/tools/uevr_mv_plugin/third_party/uevr`）：三個檔都在上游歷史中，但分屬三個不同的 commit。
- NvVideoParser：有最接近的 commit，但目錄是重排過的子集。
- moonlight-android 母專案本身的基底：Android 的 moonlight-common-c 是從 moonlight-qt 副本同步的，不是上游 Android 的 gitlink，
  所以推不出 Android 母專案確切的基底。

## 已知缺口（這次沒有做到的）

- 實際出貨物只核對了開發機 `release/` 裡的 Windows client 2.0.520 與 server 2.0.521 zip（列檔名）。Drivers zip、安裝程式（NSIS）、
  APK、Linux AppImage／.deb、頭盔 Flatpak 的內容沒有逐檔對過。
- （2026-12-14 起不適用）Windows client 已不再帶 `onnxruntime.dll`，也不再連結 `DirectML.dll`。
- `version` 欄有些是說明文字（例如「Windows：…；Linux：…」），SBOM 的 `version` 會跟著變成一整句；之後可以拆成 `version` 與 `version_note`。
- 頭盔與 Steam Frame 安裝腳本（`install-steamframe.sh` 的自我更新）是我們自己的程式，不在這份清單；Qt、Chromium、KDE runtime
  內含的第三方沒有展開。
- 基底比對以檔案數為主、平手時比內容行數；對只差一兩個 commit、而那些 commit 剛好改到我們也改過的檔案時，仍可能差一兩個 commit。

## 重新產生

- SBOM：`python3 tools/third_party/sbom.py -o sbom.cdx.json`（可加 `--runs-on client-win` 只取某個目標）。
- OSV：`python3 tools/third_party/osv_check.py [--json out.json] [--summary-md out.md]`；確認過新的項目後用 `--update-baseline` 更新基準檔。
- 上游基底與 patch：在 repo 外（或 gitignore 的 `temp/`）用 `git clone --bare --filter=blob:none <上游>` 只取 tree；我們這邊用
  `git rev-parse HEAD:<路徑>` 取 tree，兩邊比 blob SHA。產生 patch 時讓上游 clone 讀得到我們的物件：
  `GIT_ALTERNATE_OBJECT_DIRECTORIES=<repo>/.git/objects git --git-dir <上游.git> diff --ignore-cr-at-eol <基底>^{tree} <我們的 tree> -- <修改過的檔案>`。
- inventory 以 JSON 本身為準，手動維護；改版號、換預建檔、加減相依時同一個 commit 一起更新。

## 元件總表（依 tier 排序）

| tier | id | 種類 | 版本／基底 | 執行於 | 來源 | 分級理由 |
|---|---|---|---|---|---|---|
| 0 | `android-jmdns` | maven | 3.6.5 | And | Gradle 解析 | 解析區網 mDNS 封包 |
| 0 | `android-moonlight-common-c` | vendored | src／enet 與 moonlight-qt 副本相同 @b187204 | And | blob-match | 同 qt-moonlight-common-c |
| 0 | `android-okhttp` | maven | 4.12.0 | And | Gradle 解析 | 解析主機未驗證的 HTTP 回應（/serverinfo） |
| 0 | `android-openssl` | prebuilt | 1.1.1q（2022-07-05） @29708a5 | And | blob-match 上游 moonlight-a… | 配對與 HTTPS／TLS，解析對方憑證 |
| 0 | `boost` | system | Windows：MSYS2 1.90.0-3 | S-W S-L | MSYS2／Ubuntu 套件 | Boost.Asio 承載 Simple-Web-Server 與 RTSP 的網路 I/O，… |
| 0 | `enet` | vendored | Sunshine：c7353c0 @78cc9b4 | S-W S-L C-W C-L And HS | blob-match | 控制連線的 ENet 協定解析，收未驗證的 UDP 封包 |
| 0 | `headset-dav1d` | fetch | 1.5.5 @6c7bee6 | HS | Flatpak manifest 以完整 comm… | 解碼 server 影像；影片模式也解碼網際網路上任意來源的 AV1 |
| 0 | `headset-ffmpeg` | fetch | n9.0.3＋fork 補丁 @76c070a | HS | Flatpak manifest 以完整 comm… | 影片模式（§VR-PLAYER）用 libavformat 直接開 yt-dlp 解出的網際網… |
| 0 | `headset-kde-runtime` | system | runtime-version 6.11 | HS | Flathub runtime | QtWebEngine（Chromium）載入任意網站，且 manifest 設了 QTWEB… |
| 0 | `headset-libplacebo` | fetch | v7.360.1＋libplacebo-no-map-imported-dmabuf-… | HS | Flatpak manifest 以完整 comm… | 處理解碼後的影像，影片模式的來源是網際網路上的任意影片 |
| 0 | `nlohmann-json` | fetch | v3.11.3 @9cca280 | S-W S-L | URL＋MD5 | self_update.cpp 以 SYSTEM 解析 GitHub API 的回應；也解析 … |
| 0 | `picoquic` | gitlink | fork dda8177c；與上游的 merge-base d9c705a | S-W S-L C-W C-L And HS | gitlink | QUIC 封包在交握完成前就要解析（MP-QUIC 傳輸） |
| 0 | `picotls` | fetch | bfa6787 | S-W S-L C-W C-L And HS | git commit pin | TLS 1.3 交握訊息解析（QUIC 的加密層），交握完成前處理對方輸入 |
| 0 | `qt-moonlight-common-c` | vendored | b187204 | C-W C-L HS | blob-match | client 端解析 RTSP 回應、ENet 控制封包、RTP 影音與 FEC；未加密時 U… |
| 0 | `qt-qmdnsengine` | vendored | 0.1.0-23-gb7a5a9f（2020-09-04 的內容） | C-W C-L HS | blob-match | 解析區網上任何人都能送的 mDNS 多播封包 |
| 0 | `sunshine-moonlight-common-c` | vendored | 7022b33 | S-W S-L | blob-match | server 編譯 RtspParser.c（解析任何人送來的 RTSP）與 ENet（未驗證… |
| 0 | `sunshine-simple-web-server` | vendored | 546895a（2025-09-13，fork 預設分支最新） | S-W S-L | blob-match | nvhttp（47984/47989）與 web UI（47990）的 HTTP/HTTPS … |
| 0 | `ubuntu-curl` | system | 8.18.0-1ubuntu2.8 | S-L | Ubuntu 26.04 官方套件 | 向 GitHub 查更新、下載安裝包 |
| 0 | `ubuntu-miniupnpc` | system | 2.3.3-2build1 | S-L | Ubuntu 26.04 官方套件 | 解析區網 SSDP／UPnP 回應 |
| 0 | `ubuntu-openssl` | system | 3.5.5-1ubuntu3.8 | C-L S-L | Ubuntu 26.04 官方套件 | TLS 與配對憑證解析（client 由 AppImage 內附，server 用系統的） |
| 0 | `ubuntu-qt6-base` | system | 6.10.2+dfsg-7 | C-L | Ubuntu 26.04 官方套件 | QtNetwork／XML 解析區網主機未驗證的 HTTP 回應 |
| 0 | `ubuntu-zlib` | system | 1:1.3.dfsg+really1.3.1-1ubuntu3.2 | C-L S-L | Ubuntu 26.04 官方套件 | curl／Qt 解壓外部 HTTP 回應 |
| 0 | `vigembus` | runtime | v1.21.442.0 @d2ba109 | KRN S-W | GitHub release 下載＋SHA256 | 核心模式驅動，接收來自 server（即遠端 client 輸入）的 IOCTL |
| 0 | `win-client-openssl` | prebuilt | 3.5.10 @938b2b4 | C-W | 官方原始碼自建（MSVC） | 配對與 HTTPS／TLS（含 Qt 的 TLS 後端），交握時解析對方憑證 |
| 0 | `win-client-qt` | system | 6.10.3 msvc2022_64 @7ddbc87 | C-W | Qt 官方安裝程式 | QtNetwork／XML 解析區網主機未驗證的 HTTP 回應（/serverinfo、配對… |
| 0 | `win-server-curl` | fetch | 8.24.0 | S-W | 官方原始碼自建 | 以 SYSTEM 向 GitHub 查更新、下載安裝包，解析外部 HTTP 回應 |
| 0 | `win-server-miniupnpc` | fetch | 2.3.5 @e1db7c4 | S-W | 官方原始碼自建 | 以 SYSTEM 解析區網上任何裝置回的 SSDP／UPnP XML |
| 0 | `win-server-openssl` | fetch | 3.5.10 @938b2b4 | S-W | 官方原始碼自建 | 47984／47990 的 TLS 與配對憑證解析，以 SYSTEM 處理未驗證連線 |
| 0 | `win-server-zlib` | system | 1.3.2-2 @da607da | S-W | MSYS2 套件 | curl 解壓外部 HTTP 回應（SYSTEM） |
| 0 | `yt-dlp` | runtime | 2026.12.12 @86991df | HS | GitHub release＋SHA256；使用者… | 解析網際網路上任意網站的內容（影片模式） |
| 1 | `android-bouncycastle-pkix` | maven | 1.87 | And | Gradle 解析 | 產生與解析 X.509 |
| 1 | `android-bouncycastle-prov` | maven | 1.87 | And | Gradle 解析 | 配對用的金鑰與憑證運算，解析 server 憑證 |
| 1 | `android-jcodec` | maven | 0.2.5 | And | Gradle 解析 | 解析與改寫 server 影像的 SPS |
| 1 | `android-libopus` | prebuilt | 1.5.2 @ddbe483 | And | blob-match 上游 moonlight-a… | 解碼 server 音訊 |
| 1 | `android-pyrowave` | vendored | 819ba83 | And | blob-match | 解碼 server 送來的 PyroWave 影像 |
| 1 | `granite` | vendored | 5309042 | S-W S-L C-W C-L And HS | blob-match | Vulkan 包裝與 video scaler，在 client 端處理 server 影像 |
| 1 | `inputtino` | clone | f4ce2b0 | S-L | git commit pin | 把已配對 client 的輸入轉成 uinput 裝置 |
| 1 | `libevdev` | system | Ubuntu 26.04 1.13.6+dfsg-1 | S-L | Ubuntu 套件 | 建立虛擬輸入裝置，資料來自已配對 client |
| 1 | `media-dav1d` | fetch | 1.5.3 | S-W S-L | archive＋SHA256 | 解析分享資料夾裡任意來源的影片（§MEDIA-XCODE，使用者身分子行程） |
| 1 | `media-libvpl` | fetch | v2.16.0 | S-W | archive＋SHA256 | 載入 Intel QSV runtime，與 viple-ffmpeg 同一個子行程 |
| 1 | `media-svt-av1` | fetch | v3.1.2 | S-W S-L | archive＋SHA256 | 只編碼 viple-ffmpeg 解出的畫面 |
| 1 | `media-viple-ffmpeg` | runtime | n9.0.3 | S-W S-L | release tarball＋SHA256，自建 | 解析分享資料夾裡任意來源的影片（§MEDIA-XCODE，使用者身分子行程） |
| 1 | `qt-h264bitstream` | vendored | 0.2.0-26-g34f3c58（2018-03-29） | C-W C-L HS | blob-match | 解析 server 影像串流的 H.264 SPS |
| 1 | `qt-nvvideoparser` | vendored | 71bcdee（2026-04-15） | C-W C-L | blob-match | 解析 server 送來的 H.264／H.265／AV1 位元流（Vulkan Video … |
| 1 | `qt-pyrowave` | vendored | 819ba83 | C-W C-L HS | blob-match | 解碼 server 送來的 PyroWave 影像 |
| 1 | `sunshine-libdisplaydevice` | vendored | v2026.322.2407 @fe7e6a8 | S-W | blob-match | 依已配對 client 要求的解析度／更新率改 Windows 顯示設定（SYSTEM） |
| 1 | `sunshine-vigemclient` | vendored | v1.21.222.0-40-g8d71f67 | S-W | blob-match | 把已配對 client 的手把輸入轉成對 ViGEmBus 核心驅動的 IOCTL |
| 1 | `sunshine-web-ui-npm` | npm | 直接相依：vue 3.5.31、bootstrap 5.3.8、marked 17.0… | S-W S-L | package-lock.json v3 | 打包成 web UI，在管理者瀏覽器執行（需登入）；開發相依只在建置時 |
| 1 | `ubuntu-dav1d` | system | 1.5.3-1 | C-L | Ubuntu 26.04 官方套件 | 解碼 server 的 AV1 影像 |
| 1 | `ubuntu-ffmpeg` | system | 7:8.0.1-3ubuntu2 | C-L | Ubuntu 26.04 官方套件 | 解碼 server 影像 |
| 1 | `ubuntu-libplacebo` | system | 7.360.0-3 | C-L | Ubuntu 26.04 官方套件 | 處理解碼後的 server 影像 |
| 1 | `ubuntu-libva` | system | 2.23.0-1ubuntu1 | C-L S-L | Ubuntu 26.04 官方套件 | VA-API 解碼／編碼路徑 |
| 1 | `ubuntu-opus` | system | 1.6.1-1 | C-L S-L | Ubuntu 26.04 官方套件 | client 解碼 server 音訊（server 只編碼） |
| 1 | `win-client-dav1d` | prebuilt | 出貨的 libdav1d-7.dll＝1.5.3；未出貨的 dav1d.dll＝1.5… | C-W | libdav1d-7.dll：none | 解碼 server 送來的 AV1 影像 |
| 1 | `win-client-ffmpeg` | prebuilt | n8.1.4（DLL 版本資源） @b591b1f | C-W | 自建腳本 | 解碼 server 送來的影像（含 Vulkan hwaccel） |
| 1 | `win-client-libplacebo` | prebuilt | v7.360.0 @b2ea27d | C-W | blob-match 上游 prebuilts | 處理解碼後的 server 影像（渲染、色彩、shader） |
| 1 | `win-client-msys2-runtime` | prebuilt | libva 2.23.0；libiconv 1.19；zlib 1.3.2；winpt… | C-W | none | FFmpeg 解碼路徑的相依（libva），zlib 解壓資料 |
| 1 | `win-client-opus` | prebuilt | 不明（DLL 內版本字串是「libopus unknown」） | C-W | blob-match 上游 prebuilts | 解碼 server 送來的音訊 |
| 2 | `android-gradle-wrapper` | tool | Gradle 8.7；Android Gradle Plugin 8.5.1 | build | gradle-wrapper.properties… | 建置工具 |
| 2 | `android-openxr-loader` | maven | 1.1.36 | And | Gradle 解析 | 載入頭顯的 OpenXR runtime |
| 2 | `android-shield-ext` | maven | 1.0.1 | And | Gradle 解析 | NVIDIA Shield 手把擴充（本機） |
| 2 | `cuda-linux` | tool | 12.9.1（部分發行版 13.1.1） | build S-L | NVIDIA 官網 .run 下載，沒有 hash… | 編譯 NV12 轉換的 CUDA kernel；執行期靠系統驅動 |
| 2 | `dxvk` | runtime | 3.1.1（實驗用） | S-W | 未定 | 放在遊戲 exe 旁，處理本機 D3D11 呼叫 |
| 2 | `headset-openxr-loader` | fetch | release-1.1.65 @24a1f2b | HS | Flatpak manifest 以完整 comm… | 載入本機 OpenXR runtime |
| 2 | `headset-sdl2-compat` | fetch | release-2.32.76 @64c6be8 | HS | Flatpak manifest 以完整 comm… | SDL2 API 轉 SDL3 |
| 2 | `headset-sdl2-ttf` | fetch | SDL2 分支 a883e49 | HS | Flatpak manifest 以完整 comm… | 渲染本地字串 |
| 2 | `headset-sdl3` | fetch | release-3.4.22 @4efb4a0 | HS | Flatpak manifest 以完整 comm… | 視窗與本機輸入 |
| 2 | `linuxdeploy` | tool | continuous（沒有鎖版） | build C-L | 每次從 continuous release 下載… | 建置工具；但它的 AppImage runtime 會包進出貨的 AppImage |
| 2 | `minhook` | system | 1.3.4 | S-W | MSYS2 套件 | 在 server 程序內掛 hook，不處理外部輸入 |
| 2 | `ncnn-source` | fetch | 20250503 @305837f | C-L HS | release 原始碼 zip＋SHA256 | **2026-12-21 已移除**（§NO-RIFE） |
| 2 | `nsis` | tool | 建置機 winget 安裝的版本（沒有鎖版） | build C-W S-W | winget | 安裝程式外殼（以管理員權限在使用者機器上執行，但不處理網路輸入） |
| 2 | `opencomposite` | runtime | cff07db | S-W | 本機從原始碼建置 | 載入到遊戲程序內處理本機 OpenVR 呼叫 |
| 2 | `qt-build-exes` | tool | jom 1.1.4.0；vswhere 3.1.7 | build | blob-match 上游 moonlight-qt | Windows 建置工具 |
| 2 | `qt-libs-vulkan-headers` | vendored | 約 v1.4.321 @4fcc684 | build | blob-match | 只是標頭（Windows client 編譯用） |
| 2 | `qt-sdl-gamecontrollerdb` | vendored | 16ac3e5（2025-12-11） | C-W C-L HS | blob-match | 手把對應資料檔，本機讀取 |
| 2 | `server-ffmpeg-build-deps` | prebuilt | n8.1.2 @38b8833 | S-W S-L | GitHub release＋SHA256 | 只做編碼，輸入是本機擷取的畫面；但靜態連結進 SYSTEM 程序 |
| 2 | `simde` | vendored | v0.8.4-rc1-85-g595b743 | C-W C-L And HS | blob-match | 只有 SIMD intrinsics 的可攜包裝，不解析輸入 |
| 2 | `steamlink-prebuilts` | prebuilt | 上游 prebuilts aba5ddf | build | blob-match 上游 prebuilts | Steam Link 版，我們不出 |
| 2 | `sunshine-build-deps` | vendored | v2026.221.143859 @91ac60f | build | blob-match | 只有 CMake 腳本；Linux 建置取其中的 Vulkan-Headers。FFmpeg … |
| 2 | `sunshine-build-deps-amf` | vendored | v1.5.0 @afed28d | build | blob-match | Sunshine 的 CMake 沒有引用；只是 build-deps 巢狀 submodul… |
| 2 | `sunshine-build-deps-nv-codec-headers` | vendored | n12.0.16.1-1-g22441b5 | build | blob-match | 只是標頭，Sunshine 的 CMake 沒有用這一份 |
| 2 | `sunshine-build-deps-vulkan-headers` | vendored | v1.4.344 @ad9ce12 | build | blob-match | 只是標頭（Linux server 的 Vulkan 編碼器編譯用） |
| 2 | `sunshine-doxyconfig` | vendored | v2026.321.172336 @334ad6a | build | blob-match | 只產生文件 |
| 2 | `sunshine-flatpak-builder-tools` | vendored | caca92b（2026-03-25） | build | blob-match | 上游 Sunshine 的 Flatpak 打包工具；我們的 release 不用 |
| 2 | `sunshine-flatpak-shared-modules` | vendored | 2f1fb18（2026-03-21） | build | blob-match | 上游 Sunshine 的 Flatpak 打包；我們的 release 不用 |
| 2 | `sunshine-glad` | vendored | v2.0.8 @73db193 | S-L | blob-match | 建置時產生 GL/EGL loader 編進 Linux server，不處理外部輸入 |
| 2 | `sunshine-googletest` | vendored | v1.17.0 @52eb810 | build | blob-match | 只用於單元測試 |
| 2 | `sunshine-kde-protocols` | vendored | 18afc45（檔案首次出現的 commit） | build | blob-match | XML 協定定義，建置時產生程式碼 |
| 2 | `sunshine-lz4` | vendored | v1.10.0 @ebb370c | S-W S-L | blob-match | VR 動態向量編碼（vr_mv_codec.cpp），資料來自本機遊戲端 |
| 2 | `sunshine-nanors` | vendored | 19f07b5（2024-07-11） | S-W S-L | blob-match | server 只做 FEC 編碼（輸入是自己產生的封包）；client 端的 nanors 在… |
| 2 | `sunshine-nv-codec-headers` | vendored | n12.0.16.1-3-gfe32761；nvEncodeAPI.h 換成 Vide… | build | blob-match | 只是標頭（NVENC 介面定義） |
| 2 | `sunshine-nvapi` | vendored | R590（9296d67，2026-02-24） | S-W | blob-match | 只用標頭動態呼叫驅動的設定 API，不處理外部輸入 |
| 2 | `sunshine-nvfbc` | vendored | 與上游 Sunshine 的副本相同（2023-07 起未變） @dc2dc61 | S-L | blob-match | 只是標頭（擷取 API 定義） |
| 2 | `sunshine-openvr` | vendored | v2.15.6 @0924064 | S-W | blob-match＋sha256 | SteamVR driver 只用 openvr_driver.h；DLL 只給開發工具 vr… |
| 2 | `sunshine-pyrowave` | vendored | 819ba83 | S-W S-L | blob-match | server 端只做編碼 |
| 2 | `sunshine-tpcircularbuffer` | vendored | 1.6.2-1-gcc52039 | build | blob-match | 只在 macOS 版編譯，我們不出 macOS |
| 2 | `sunshine-tray` | vendored | v2026.323.31823 @563dee4 | S-W S-L | blob-match | 本機常駐圖示選單 |
| 2 | `sunshine-uevr-api` | vendored | 三個檔分別出現在 60615d7、65f1ba6、691612b | build | blob-match | 實驗用 UEVR 外掛（tools/），不在 release 打包清單 |
| 2 | `sunshine-wayland-protocols` | vendored | 1.47 @8822301 | build | blob-match | XML 協定定義，建置時產生程式碼 |
| 2 | `ubuntu-libdrm` | system | 2.4.134-3~ubuntu0.26.04.1 | S-L | Ubuntu 26.04 官方套件 | KMS 擷取 |
| 2 | `ubuntu-pipewire` | system | 1.6.2-1ubuntu1.3 | S-L | Ubuntu 26.04 官方套件 | 本機音訊與畫面擷取 |
| 2 | `ubuntu-qt6-declarative` | system | 6.10.2+dfsg-3 | C-L | Ubuntu 26.04 官方套件 | 本機 UI |
| 2 | `ubuntu-sdl2` | system | 2.32.10+dfsg-6 | C-L | Ubuntu 26.04 官方套件 | 視窗與本機輸入 |
| 2 | `ubuntu-sdl2-ttf` | system | 2.24.0+dfsg-3 | C-L | Ubuntu 26.04 官方套件 | 渲染本地字串 |
| 2 | `ubuntu-vulkan-loader` | system | 1.4.341.0-1 | C-L S-L | Ubuntu 26.04 官方套件 | 載入本機 GPU 驅動 |
| 2 | `win-client-aftermath` | prebuilt | 2.26 | C-W | none | GPU 當機傾印，不處理外部輸入 |
| 2 | `win-client-detours` | prebuilt | 4.0.1（detver.h） @e4bfd6b | C-W | blob-match 上游 prebuilts | 靜態連結進 AntiHooking.dll，只攔本程序的 API |
| 2 | `win-client-discord-rpc` | prebuilt | v3.4.0 @e6390c8 | C-W | blob-match 上游 prebuilts | 與本機 Discord 程式走 named pipe |
| 2 | `win-client-msvc-runtime` | prebuilt | 14.44.35211.0 | C-W | Microsoft 簽章的再散布 DLL | C／C++ 執行期函式庫 |
| 2 | `win-client-ncnn` | prebuilt | 1.0.20260428 | C-W | none | **2026-12-21 已移除**（§NO-RIFE） |
| 2 | `win-client-nvofa` | prebuilt | Optical Flow SDK 5.0 | C-W | none | **2026-12-24 已移除**（一般補幀拿掉） |
| 2 | `win-client-onnxruntime` | prebuilt | 1.24.4 @2d92497 | C-W | none | **2026-12-14 已移除**（DirectML 補幀拿掉） |
| 2 | `win-client-openxr-loader` | system | openxr-loader 1.1.59；jsoncpp 1.9.6 @e5df31d | C-W | vcpkg | 載入本機 OpenXR runtime 與其 JSON 設定 |
| 2 | `win-client-sdl` | prebuilt | SDL3 3.4.2；sdl2-compat 2.32.62；SDL2_ttf 2.2… | C-W | blob-match 上游 prebuilts | 視窗、本機輸入與手把 HID；SDL2_ttf 只渲染本地字串 |
| 2 | `win-server-libvpl` | system | 2.16.0-1 @778a66d | S-W | MSYS2 套件 | QSV 編碼的 dispatcher |
| 2 | `win-server-opus` | system | 1.6.1-1 @22244de | S-W | MSYS2 套件 | 只編碼本機音訊 |
| 2 | `wlr-protocols` | clone | a741f0a | build | git commit pin | XML 協定定義 |
| 2 | `xrizer` | runtime | v0.6 @a1216c7 | S-L | GitHub release 下載＋SHA256；… | 載入到 Steam 啟動的遊戲程序內，處理本機 OpenVR 呼叫 |
