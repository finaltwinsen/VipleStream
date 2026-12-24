# Linux client 可攜 AppImage 舊發行版相容（設計與第一版建置）

2026-12-24 起草，同日更新。狀態：**設計、檢查腳本與建置腳本的固定來源版完成；已在 22.04 容器建出 AppImage，七個發行版的乾淨容器都啟動得起來；還沒在真機的舊系統串流過，也還沒有發佈、不可下載**（見 §4）。基準 commit：`d68f680b`。這個題目只改建置與檢查腳本，不動產品程式、版號檔，也不改現有 `build-appimage-native.sh` 的預設行為；新舊 client／server 的連線行為不變。

## 0. 背景與目標

目前 Linux x64 client 的 `VipleStream-Client-X.Y.Z-linux-x64.AppImage` 在 Ubuntu 26.04 容器建置，主程式與內附 Qt 的 glibc 需求是 **2.43**，因此 Ubuntu 24.04（2.39）、Ubuntu 22.04（2.35）、Debian 12（2.36）都跑不起來。server 的可攜版已把基準定在 **glibc 2.35**（`docs/linux_portable_server.md` §2、§4.1），client 沿用同一個基準，涵蓋 Ubuntu 22.04／24.04／26.04、Debian 12／13、Linux Mint 21／22、Pop!_OS 22.04／24.04、Fedora 36 以後、SteamOS 3.6+、Bazzite 等。

目標不是換掉 Qt／FFmpeg 的功能，而是讓同一份 AppImage：

- 所有內附 ELF 的 GLIBC／GLIBCXX 需求不超過 22.04 的 `glibc 2.35`／`GLIBCXX_3.4.30`；
- 顯示卡驅動、VAAPI／VDPAU 驅動、Vulkan ICD、X11/Wayland、PulseAudio 等跟主機綁定的函式庫一律用主機的；
- 其餘 Qt、FFmpeg、libplacebo、dav1d、SDL2、OpenSSL、Opus 等由 22.04 容器自建並包進 AppDir。

## 1. 相依逐項查核

下表「22.04 內建」以 Ubuntu 22.04 LTS（jammy）官方 archive 的版本系列為準；security update 會讓修訂版上移，建置腳本不鎖 apt 修訂版，只鎖自編原始碼的版本。行號皆以目前工作樹為準。

| 項目 | Ubuntu 22.04 內建 | 程式實際需要的最低版本／依據 | 作法 | 授權 |
|---|---|---|---|---|
| **Qt** | **6.2.4**（qt6-base／qt6-declarative／qt6-svg；jammy 沒有 6.5+） | **6.5 以上**。`app/app.pro:1` 需要 `core quick network quickcontrols2 svg`；QML 用 `Settings`（`app/gui/SettingsView.qml:5,816`、`app/gui/VideoView.qml:5,25`）與 `Qt.styleHints`（`app/gui/AppView.qml:168`、`app/gui/DesktopLaunchSegue.qml:67,88`），這些在 Qt 6.5 才齊；另外 `app/backend/xrshell.cpp:25,28,466,492` 無條件使用 `QQuickGraphicsDevice`／`QQuickRenderTarget`（Qt 6.4 起）。QtQuick Controls Material、Layouts、Window 由對應 QML 模組提供。x64 AppImage 不帶 `CONFIG+=openxr`，所以 `app/app.pro:815-830` 的 WebEngine／libavformat 分支不啟用。 | **自己編 Qt 6.8.3 LTS**（`qtbase`、`qtshadertools`、`qtsvg`、`qtdeclarative`；動態連結並帶入 AppDir）；Qt 6.8 沒有獨立的 `qtquickcontrols2` 模組，Quick Controls 隨 `qtdeclarative` 建置；`qt6-svg-plugins` 的 `libqsvgicon.so` 由 linuxdeploy-plugin-qt 部署（`docs/building.md:552`）。 | Qt 6 這些模組為 LGPL-3.0（或 GPL-3.0／商業授權）；AppImage 動態連結，需附授權與可替換函式庫的方式。 |
| **FFmpeg** | **4.4.2**（libavcodec 58、libavutil 56、libswscale 5） | 原始碼仍保留 FFmpeg 6.1／libavcodec 60 的舊分支（`plvk.cpp:65` `>=61` 的 AV1 擴充名字分支、`plvk.cpp:38,327,363` 的 libavutil `<60.26.100` fallback、`ffmpeg.cpp:3293-3296`、`ffmpeg.cpp:3783-3786`），但 22.04 的 4.4.2 太舊，沒有本專案用的 Vulkan Video／AV1 路徑；實際出貨的 Windows client 是 **n8.1.4**（`scripts/windows/build-ffmpeg-dlls.sh:9`、`libs/windows/include/x64/libavutil/ffversion.h:4`），使用的 API 見 `plvk.cpp:1060`（`pl_map_avframe_ex`）與 `ffmpeg.cpp:2092`（`avcodec_receive_frame_flags` 的 62.28.100 分支）、`ffmpeg.cpp:3293`（`avcodec_get_supported_config` 的 61.13.100 分支）。Flatpak 用 n9.0.3（`scripts/steamframe/flatpak/io.github.finaltwinsen.VipleStream.yml:216-220`）。 | **自己編 FFmpeg n8.1.4**（commit `b591b1fc0f69af869a2462963b96ef8aeeb456b6`）；建置腳本開影片播放器與串流需要的解碼器、demuxer、parser 與 VAAPI／VDPAU／Vulkan hwaccel，關掉 GPL／nonfree 以維持 LGPL；動態函式庫包進 AppDir。 | LGPL-2.1-or-later（不加 `--enable-gpl`／`--enable-nonfree`；libdav1d 為 BSD-2）。 |
| **libplacebo** | **4.157.0**（API 157，太舊） | 程式直接使用 `pl_map_avframe_ex`（`app/streaming/video/ffmpeg-renderers/plvk.cpp:1060`）、`pl_frame_from_avframe`（`app/streaming/video/ffmpeg-renderers/plvk_common.cpp:167`）、`pl_vulkan_create_swapchain`（`plvk.cpp:515`）；唯一的版本閘門是 `plvk.cpp:512` 的 `#if PL_API_VER >= 338`（低於 338 只是不設 `disable_10bit_sdr`）。原始碼沒有寫明更低的硬下限，本專案實際測過的是 API 360（`libs/windows/include/x64/libplacebo/config.h:26`；Flatpak 釘 `v7.360.1`，manifest:243-249）。22.04 的 4.157 不具這些 API，需自編。 | **自己編 libplacebo v7.360.1**（commit `cee9b076f2c63104ccfd497fa79c39a867293ec4`），Vulkan 後端、glslang 產生 shader，包進 AppDir；子模組由該 commit 的 `git submodule update --init --recursive` 釘住，glslang 用 22.04 的 `glslang-dev`／`glslang-tools`。 | LGPL-2.1-or-later。 |
| **SDL3 與 sdl2-compat** | 22.04 **沒有 SDL3、沒有 sdl2-compat**；只有 genuine SDL2 **2.0.20** | x64 AppImage 走 genuine SDL2，不是 SDL3／sdl2-compat：`scripts/build-appimage-native.sh:6-11` 明說連結 `-lSDL2` 的真 SDL2 2.32.10，`app.pro:108` 要 `sdl2`（`main.cpp:1653` 有 SDL3 的條件編譯，但 SDL2 建置不走）；Flatpak 才是 SDL3＋sdl2-compat（manifest:96-120，`main.cpp:2314-2320` 註解）。 | **自己編 genuine SDL2 2.32.10** 並包進 AppDir；不引入 SDL3／sdl2-compat。`SDL2_ttf` 用 22.04 系統的 2.0.18（`app.pro:108`，實際上沒有直接呼叫 TTF API）。 | SDL2、SDL2_ttf 都是 zlib；SDL3、sdl2-compat 也是 zlib（本路線不新增）。 |
| **dav1d** | **0.9.2**（libdav1d.so.5） | 程式用 FFmpeg 的 `libdav1d` 做 AV1 軟解（`app/cli/decodebench.cpp:650`、`app/streaming/video/ffmpeg.cpp:1750`）；Windows 出貨 1.5.3（`docs/third_party/README.md:89`），Flatpak 釘 **1.5.4**（manifest:135-142）。22.04 的 0.9.2 太舊，配合 FFmpeg 8.1 的 AV1 路徑不建議沿用。 | **自己編 dav1d 1.5.5**（commit `54706fc6bc0cdecab7e9593974a4039cc038fca7`），動態函式庫包進 AppDir。 | BSD-2-Clause。 |
| **libva** | **2.14.0**（libva2、libva-drm2、libva-x11-2、libva-wayland2） | 2.14 足夠；`vaapi.cpp:296-320` 對舊版（<2.20）有 driver name fallback，程式叫 `vaExportSurfaceHandle`（`vaapi.cpp:1058,1221`）等 libva 2 API。 | **用系統的** `libva-dev` 標頭編譯，執行期用主機 `libva2` 與主機的 VAAPI driver（不把 driver 放進 AppImage；目前 `vaapi.cpp:375-400` 對 AppImage 帶 libva 的 driver 路徑 fallback 仍保留）。 | MIT。 |
| **libvdpau** | **1.4**（libvdpau1、libvdpau-dev） | `app.pro:141-144` 的 `libvdpau` 分支與 `vdpau.cpp:157` 的 `av_hwdevice_ctx_create(VDPAU)`；1.4 足夠。 | **用系統的**標頭與 `libvdpau1`，執行期用主機的 VDPAU 驅動（`libvdpau_nvidia` 等），不包進 AppDir。 | MIT（libvdpau 本身）；各驅動另有授權。 |
| **Vulkan** | loader／headers **1.3.204**（`libvulkan1`、`libvulkan-dev`） | 執行期 `ffmpeg.cpp:323,407`、`backend/sfenv.cpp:631` 用 `dlopen("libvulkan.so.1")`；libplacebo 要求實體裝置 API 至少 1.2（`plvk.cpp:248` 比 `PL_VK_MIN_VERSION`，Windows 標頭 `libplacebo/vulkan.h:27` 是 `VK_API_VERSION_1_2`）。FFmpeg 8.1 的 Vulkan Video／AV1 需要較新的標頭，22.04 的 1.3.204 標頭不含 `VK_KHR_video_decode_av1`；工作樹有 vendored 1.4.363 標頭（`3rdparty/pyrowave/Granite/third_party/khronos/vulkan-headers/include/vulkan/vulkan_core.h:69`）可用來編譯。 | **用系統的 Vulkan loader／ICD**；編譯 FFmpeg／libplacebo 時用工作樹的 1.4.363 標頭（建置腳本已把該 include 路徑給 FFmpeg／libplacebo）。22.04 的舊 loader／驅動可能沒有 AV1 Vulkan 解碼，會退回 VAAPI 或 dav1d 軟解；這點要在實機確認。 | Vulkan loader／headers 為 Apache-2.0；各 ICD 驅動依廠商（Mesa MIT、NVIDIA 專有）。 |
| **Wayland** | **1.20.0**（libwayland-client0、libwayland-dev、wayland-protocols 1.25） | `app.pro:180-183`、`:748-753` 的 `wayland` 分支與 `waylandvsyncsource.cpp`；現有 x64 AppImage 明確帶 `CONFIG+=disable-wayland`（`scripts/build-appimage-native.sh:95`、`docs/building.md:579`），所以出貨版本不編這一塊，Qt 走 xcb／XWayland。若日後開啟，22.04 的 1.20 足夠。 | **用系統的**（本版不啟用，AppImage 不新增 Wayland 整合）；Flatpak runtime 自己提供。 | MIT。 |
| **OpenSSL** | **3.0.2**（libssl-dev、libssl3） | 程式碼要求 1.1.0 以上（`app/backend/identitymanager.cpp:36-60`、`nvpairingmanager.cpp:118-141` 有 `OPENSSL_VERSION_NUMBER` 舊版分支；OpenSSL 3 走 `EVP_RSA_gen` 等）；`app.pro:108` 直接要 openssl。22.04 的 3.0.2 足夠。 | **用系統的** 3.0.2 標頭編譯；picoquic／picotls 靜態連結到 openssl。AppImage 可帶 22.04 的 `libssl.so.3`／`libcrypto.so.3`（所有目標發行版都有 soname 3）；檢查腳本也允許不帶而用系統的。 | Apache-2.0（OpenSSL 3.x）。 |
| **Opus** | **1.3.1**（libopus-dev、libopus0） | `app.pro:108,112` 的 `opus`；`app/streaming/audio/audio.cpp:93,267` 用 multistream decoder、`miccapture.cpp:147` 用 encoder，都是 1.x 既有 API；1.3.1 足夠。 | **用系統的** 1.3.1 開發套件；函式庫可包進 AppDir（`libopus.so.0` ABI 穩定）。 | BSD-3-Clause。 |
| **PipeWire** | **0.3.48**（libpipewire-0.3-dev 等） | **client 原始碼沒有直接使用 PipeWire**：`moonlight-qt/app` 內只有註解提到 PipeWire（`app/main.cpp:2019`、`app/streaming/audio/miccapture.h:3`），音訊走 SDL2 的 PulseAudio／ALSA 後端；22.04 的 pipewire-pulse 可從 PulseAudio 介面接上。建置腳本編 SDL2 時關掉 `SDL_PIPEWIRE`，避免新增直接相依。 | **不需要**；用系統音訊堆疊。 | MIT。 |
| **CUDA** | **11.5.1**（`nvidia-cuda-toolkit`，若安裝；ffnvcodec 標頭不列為必要） | CUDA 路徑是 **opt-in**：`app.pro:160-166` 只有在 `CONFIG+=enable-cuda` 且 pkg-config 找得到 `ffnvcodec` 才編 `HAVE_CUDA`；註解明說預設關閉、NVDEC 改走 VDPAU／Vulkan Video。目前 AppImage 沒有帶 CUDA。 | **不需要，也不自編**；不裝 nvidia-cuda-toolkit、不開 `enable-cuda`。執行期 NVIDIA 解碼走 VDPAU／Vulkan Video（驅動由主機提供）。 | NVIDIA CUDA Toolkit 是專有 EULA；`nv-codec-headers` 是 MIT（本路線不使用、不出貨）。 |

### 1.1 依附帶來的平台注意事項

- 22.04 預設 GCC 是 11.4，但執行期的 libstdc++ 來自 GCC 12，GLIBCXX 最高是 3.4.30（Debian 12 也是，2026-12-24 在容器查過）；建置腳本用系統 `gcc`／`g++`，不裝 gcc-14，避免把 GLIBCXX 拉到 3.4.33。Qt 也用這個編譯器自編。
- 目標基準是 x86-64 v1：腳本對自編專案帶 `-march=x86-64`，不帶 `-march=native`／`x86-64-v3`。
- `docs/building.md:572-585` 說現有 AppImage 固定帶 `disable-wayland`／`disable-libdrm`，沒有 DrmRenderer 與 KMS；本路線維持相同旗標，先確保顯示與硬體解碼在桌面（X11／XWayland）下相容，不擴大功能面。
- 目前 `build-appimage-native.sh` 會呼叫 PATH 上的 `linuxdeploy`／`linuxdeploy-plugin-qt`；`build-portable-client.sh` 下載固定 release（linuxdeploy `1-alpha-20251107-1`、plugin-qt `1-alpha-20250213-1`）並核對 sha256 後放進 PATH，不依賴原本流程的 `continuous`（`docs/third_party/README.md` 是舊記錄）。

## 2. 三條路線比較

大小為依現有文件的估算（現有 AppImage 在 v1.4.40 約 74 MB，之後 §SLIM 拿掉 CJK 字型與未用外掛；實際大小要等 22.04 建置後量）：

| 路線 | 大小 | 顯示卡驅動相容 | 硬體解碼 | 維護成本 | 結論 |
|---|---|---|---|---|---|
| **A. 22.04 容器自編相依，AppImage 仍帶 Qt／FFmpeg／libplacebo 等** | 約 70–110 MB（與現在同級；Qt 6.8 自編約多幾 MB，glibc 不帶） | **最好**：glibc 用主機 2.35+；libva／VDPAU／Vulkan loader／GL／X11／Wayland／PipeWire 都跟主機驅動走；沒有替換 glibc 或 loader 的風險 | 與現在相同：VAAPI、VDPAU、Vulkan Video、dav1d 軟解；FFmpeg 8.1 不減功能。舊 22.04 驅動的 AV1 Vulkan 可能沒有，會退回 VAAPI／dav1d | **中高**：要自己編 Qt 6.8.3、FFmpeg 8.1.4、libplacebo 7.360.1、dav1d 1.5.5、SDL2 2.32.10（以及 picoquic／picotls）；每次 Qt／FFmpeg 安全更新要重建 AppImage；但只多一組 22.04 容器與腳本 | **建議採用**。和 server 可攜版同一 glibc 基準、對現有 AppImage 行為改動最小、驅動風險最低 |
| **B. AppImage 自帶 glibc 與 ld-linux** | 多 15–30 MB（glibc、libpthread／libdl 相容層、locale／NSS 檔） | **最差**：主機的 NVIDIA／Mesa／VAAPI／Vulkan 驅動是對主機 glibc 編的，卻要在 bundled loader／glibc 下載入；NSS、dlopen、`/etc/ld.so.cache`、AT_SECURE 與驅動的內部 glibc 假設都容易出問題；glibc CVE 要隨 AppImage 更新，不能靠發行版 | 理論上可，但驅動載入失敗時整個硬體解碼或視窗都起不來，除錯成本高 | **最高**：要維護 glibc／loader 封裝與每個驅動的相容測試；不是 AppImage 慣例 | 不建議；只有在 A 的相依真的湊不齊時才考慮 |
| **C. 只提供 Flatpak x64** | App 本身約 150–250 MB，另加 runtime／BaseApp 數 GB（已裝其他 KDE Flatpak 可共用） | 好，但依賴 Flathub 的 Mesa／NVIDIA 擴充與驅動分支對應；沙箱要 `--device=all` 才能 VAAPI／Vulkan／VDPAU | 可以（現有 arm64 Flatpak manifest 已開 VAAPI／Vulkan／VDPAU／dav1d；x64 要用 NVIDIA 擴充時需安裝對應分支） | 執行期 Qt 由 runtime 更新，長期較省；但目前 `build-steamframe.sh` 拒絕 `--arch x86_64 --flavor release`（`docs/vr_architecture.md:264`），client 更新器只有 `arm64 Flatpak`／`.run` 資產規則，x64 要另外做發佈與更新，且使用者要先有 Flatpak | 可作為未來 Steam Frame／Flatpak 使用者的選項，但**這次不選**；AppImage 使用者沒有 Flatpak 也能直接跑 |

**建議：路線 A。** 腳本已補到固定來源並能核對 sha256／commit；22.04 容器已實際建置驗通（見 §4），並讓檢查腳本守住 glibc 2.35／GLIBCXX 3.4.30、缺函式庫與驅動函式庫；Flatpak x64 等有明確需求再另案處理。

## 3. 第一版建置腳本與檢查腳本

新增檔案：

| 檔案 | 用途 |
|---|---|
| `moonlight-qt/scripts/linux/build-portable-client.sh` | 在乾淨的 Ubuntu 22.04 x64 容器以 root 執行：安裝 apt 建置相依、下載固定版本原始碼並核對 sha256／完整 git commit、自編 dav1d／FFmpeg／libplacebo／SDL2／Qt 6.8.3／picoquic＋picotls、呼叫既有 `build-appimage-native.sh` 產生 AppImage、解開 AppImage 後跑檢查腳本。 |
| `moonlight-qt/scripts/linux/check-portable-client.sh` | 對 AppDir 裡所有 ELF 檢查 GLIBC／GLIBCXX 上限、NEEDED 缺的函式庫、不該帶進去的驅動／DRI／ICD 函式庫。失敗 exit 1，用法或工具問題 exit 2。 |
| `moonlight-qt/tests/portable_client/run.sh` | 用假的 `readelf` 輸出測檢查腳本；目前 17 項全過。 |

### 3.1 建置腳本用法（需要在 22.04 容器裡實際跑）

```sh
# 在 repo 根目錄；容器內必須有 root、/etc/os-release 是 Ubuntu 22.04，且 Sunshine/third-party/picoquic 已初始化
# （git clone 後執行 git submodule update --init Sunshine/third-party/picoquic）
podman run --rm -it -v "$PWD":/work -w /work ubuntu:22.04 \
  bash moonlight-qt/scripts/linux/build-portable-client.sh --jobs 4 --out /work/out
```

- 選項：`--jobs N`（預設 4）、`--deps-prefix DIR`（預設 `/opt/viple-client-deps`）、`--out DIR`、`--skip-apt`、`--keep-temp`。產物在 `moonlight-qt/build/installer-release/VipleStream-Client-<版號>-linux-x64.AppImage`；`--out DIR` 會另外複製 AppImage 與 `.sha256`。
- 下載來源固定：Qt 6.8.3 四個模組 tar（`qtbase`、`qtshadertools`、`qtsvg`、`qtdeclarative`）、linuxdeploy `1-alpha-20251107-1`、linuxdeploy-plugin-qt `1-alpha-20250213-1` 與 meson 1.7.2 wheel 核對 sha256；dav1d 1.5.5、FFmpeg n8.1.4、libplacebo v7.360.1、SDL2 2.32.10、picotls 以完整 git commit 抓取（子模組一起釘住）。核對失敗就停止，不使用未驗證的檔。
- 腳本重用 `moonlight-qt/scripts/build-appimage-native.sh`，不複製一套打包邏輯；把自編 Qt 6.8.3 與 linuxdeploy 放進 `PATH`、自編函式庫放進 `PKG_CONFIG_PATH`／`LD_LIBRARY_PATH`，解開產出的 AppImage 後跑 `check-portable-client.sh`。
- 22.04 內建的 meson 太舊，腳本以固定版本 wheel 安裝 meson 1.7.2；`nasm`、`rsvg-convert` 等工具也由腳本安裝。
- 腳本結束或失敗時會印 `BUILD_PORTABLE_CLIENT_DONE rc=...`。

### 3.2 檢查腳本判準

`check-portable-client.sh [--max-glibc 2.35] [--max-glibcxx 3.4.30] <AppDir>`：

1. **ELF 掃描**：用檔頭 magic（`7f 45 4c 46`）找 AppDir 內所有 ELF（含巢狀目錄），沒有 ELF 也算失敗。
2. **GLIBC／GLIBCXX**：讀 `readelf -V` 的 **Version needs section**（不是 version definitions；版本定義區的 `GLIBC_2.99` 不算需求）。`GLIBC_x.y` 最大值不得超過 2.35，`GLIBCXX_x.y.z` 不得超過 3.4.30；`GLIBC_PRIVATE` 一律拒絕；`GLIBC_ABI_DT_RELR`（glibc 2.36 起）在預設上限下拒絕。每一檔與整體最大值都會印出來。
3. **缺的函式庫**：讀 `readelf -d` 的 NEEDED，若 soname 不在 AppDir（檔案或符號連結名稱皆算），也不在系統允許清單（glibc 家族、libstdc++／libgcc_s、GL/EGL/GLVND、libdrm/libgbm、libva/libvdpau/libvulkan、X11/xcb/xkbcommon、Wayland、PulseAudio/ALSA/PipeWire、udev/dbus/systemd/glib、fontconfig/freetype/harfbuzz/fribidi、SM/ICE、zlib、OpenSSL 3 的 `libssl.so.3`／`libcrypto.so.3`）就失敗並列出檔名。Qt、FFmpeg、libplacebo、dav1d、SDL2、Opus 等不在允許清單，漏包就會被抓到。
4. **不該帶進去的驅動**：AppDir 內檔名（含符號連結）命中 NVIDIA（`libcuda*`、`libnvidia-*`、`libGLX_nvidia*`、`libEGL_nvidia*`、`libnvrtc*`、`libnvcuvid*`、`libnvoptix*` 等）、VDPAU 驅動（`libvdpau_*.so*`）、VAAPI 驅動（`*_drv_video.so*`）、Vulkan ICD（`libvulkan_*.so*`）、Mesa DRI／EGL／GLX 驅動（`*_dri.so*`、`libEGL_mesa*`、`libGLX_mesa*`、`libGLESv2_mesa*`）就失敗。`libva.so`、`libvdpau.so`、`libvulkan.so` loader 是 API 函式庫，不列在驅動清單；是否包進 AppDir 由建置策略決定。

### 3.3 檢查腳本測試

```sh
bash -n moonlight-qt/scripts/linux/build-portable-client.sh
bash -n moonlight-qt/scripts/linux/check-portable-client.sh
bash -n moonlight-qt/tests/portable_client/run.sh
bash moonlight-qt/tests/portable_client/run.sh
```

`run.sh` 在暫存目錄產生假的 ELF fixture（檔頭 `\177ELF`）與假的 `readelf`，依 `-V`／`-d` 回傳 `.V`／`.d` 檔，涵蓋：正常 2.35／3.4.30 與版本定義區干擾、GLIBC 太新、GLIBC_ABI_DT_RELR、GLIBCXX 太新、GLIBC_PRIVATE、缺函式庫、八種驅動／DRI／ICD 檔名、API 函式庫正常、沒有 ELF、`--max-glibc` 覆寫；正常結尾印 `portable_client checker tests: 17 passed, 0 failed`。

## 4. 尚未完成與驗證缺口（不可編造的部分）

1. **實際建置與實機**：2026-12-24 在 22.04 容器建成，包內 131 個 ELF 都在 glibc 2.35／GLIBCXX 3.4.30 以內。`run_appimage_containers.sh` 在 Ubuntu 22.04／24.04／26.04、Debian 12／13、Fedora、Arch 各 702 項全過（每個都跑 `--version`、`--help`，主介面離屏開滿 10 秒）。
   第一版建 Qt 時關掉 DBus，少了中文輸入法（ibus）與系統檔案對話框；已改成執行時載入，重建後確認兩個外掛都在包裡，也沒有把 libdbus、libsystemd、libgcrypt 包進去。
   在 CachyOS（NVIDIA）的虛擬桌面實際串流過：1080p 每秒 60 張、沒有掉幀。**還沒驗**：真機的舊系統上實際串流（硬體解碼、聲音、手把、Wayland 桌面）。
2. **picoquic 子模組**：乾淨容器裡要先初始化 `Sunshine/third-party/picoquic`（目前 gitlink `5eaf7a3d9bc2768bdf1de5e270a08251114a318f`）；腳本只檢查目錄存在，不會替你初始化子模組。picotls 以固定 commit 下載後供 picoquic 建置使用，配合 `app.pro` 的 `PICOTLS_INCDIR` 預設值。
3. **下載來源固定方式**：Qt 6.8.3、linuxdeploy／plugin-qt、meson 1.7.2 用官方 sha256；其餘原始碼用完整 git commit（dav1d 1.5.5 `54706fc6bc0cdecab7e9593974a4039cc038fca7`、FFmpeg n8.1.4 `b591b1fc0f69af869a2462963b96ef8aeeb456b6`、libplacebo v7.360.1 `cee9b076f2c63104ccfd497fa79c39a867293ec4`、SDL2 2.32.10 `5d249570393f7a37e037abf22cd6012a4cc56a71`、picotls `bfa67875982afc4c24f21e146cef4747fa189c2f`）。若上游刪掉 commit 或 release 資產，要更新腳本再驗。
4. **尚未發佈**：這個可攜 AppImage 還沒有發佈、不可下載；目前的發佈流程與 `build-appimage-native.sh` 預設行為不變。
5. **未改動**：`moonlight-qt/scripts/build-appimage-native.sh`、產品程式、版號檔與 `docs/TODO.md` 都沒有改；這次只改建置／檢查腳本、測試與本文件。
