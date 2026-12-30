# VipleStream 建置指南

> **鐵律：** 所有建置、所有打包、所有版號更動，都必須透過 build script：Windows 與
> Android 用 repo 根目錄的 `build_*.cmd`（本機檔，見 §0）；Linux 用已入 git 的
> `moonlight-qt/scripts/build-appimage-native.sh`、`Sunshine/scripts/linux_build.sh`（見 §7），
> Steam Frame 的 arm64 Flatpak 用 `moonlight-qt/scripts/build-steamframe.sh`（見 §8）。
> 不要直接呼叫 `qmake`、`nmake`、`make`、`gradlew`、`cmake --build`、`flatpak-builder`。

## 0. 哪些 script 在 git 裡

Windows 端的建置工具**全部不在 git 裡**，是每位開發者自己維護的本機檔（`.gitignore`
有明列）。公開 repo 裡只有子專案目錄下的 script。

| 路徑 | 在 git 裡？ | 內容 |
|---|---|---|
| `build_all.cmd`、`build_moonlight.cmd`、`build_sunshine.cmd`、`build_android.cmd` | 否 | 根目錄的建置入口 |
| `build-config.template.cmd`、`build-config.local.cmd` | 否 | 範本本身也不在 git 裡，新 clone 要自己建（內容見 §1.2） |
| `build-tools\` | 否 | `version.ps1`、`bump_version.cmd`、`propagate_version.cmd`、`build_moonlight_package.cmd`、`build_picoquic_client.cmd` 等。部分檔頭還寫著「VCS-tracked」，那是整個目錄移出 git 之前的舊說法 |
| `scripts\`（repo 根目錄） | 否 | 部署、benchmark、診斷、`wsl_*.sh` 等本機工具 |
| `moonlight-qt/scripts/`、`Sunshine/scripts/` | **是** | 子專案內的 script，包含 Linux 建置腳本（`.gitignore` 的 `/scripts/` 錨定在根目錄，不影響這兩處） |
| `moonlight-qt/app/shaders/*.fxc` | **是** | 預編譯的 D3D11 shader bytecode（原始碼 `.hlsl`；補幀用 `d3d11_srvfruc_warp.*`） |
| `moonlight-qt/app/shaders/vkfruc/*.comp` | **是** | Vulkan 補幀 compute shader 原始碼；`compile.sh` 預編進 `ffmpeg-renderers/vkfruc_shaders_spv.h` |

**公開 repo 的 clone 不附 Windows／Android 建置腳本**：`build_*.cmd`、`build-tools\`、
`build-config.template.cmd` 都不會隨 repo 發佈。目前不支援外部 Windows 建置，需要的話請向
維護者索取；沒有這些檔就無法照 §1–§6 在 Windows 上建置。新 clone 能直接使用的只有 §7、§8 的
Linux 腳本。

## 1. 第一次設定（只需做一次）

### 1.1 安裝必要工具

| 元件 | 用途 | 下載 / 驗證 |
|---|---|---|
| **Visual Studio 2022 Build Tools** | MSVC 編譯 moonlight-qt + Sunshine 某些目標 | 勾選「Desktop development with C++」|
| **Qt 6.11+ msvc2022_64** | moonlight-qt 的 Qt6 SDK | `C:\Qt\6.11.3\msvc2022_64\bin\qmake.exe` 存在 |
| **MSYS2 / UCRT64** | Sunshine 用 GCC 交叉工具鏈編譯，以及 `mingw-w64-ucrt-x86_64-clang`（具 `nvptx64`）產生 VR PTX | `C:\msys64\usr\bin\bash.exe` 與 `C:\msys64\ucrt64\bin\clang.exe` 存在 |
| **Vulkan SDK** | `1.4.341.1`（`VULKAN_SDK`）：編譯 Windows OpenXR runtime、一卡一眼 Vulkan layer（依 `vk.xml` 產生包裝）與 OpenComposite | `%VULKAN_SDK%\Include\vulkan\vulkan.h`、`%VULKAN_SDK%\Lib\vulkan-1.lib`、`%VULKAN_SDK%\Bin\glslc.exe` 存在 |
| **Git** | 建置 SteamVR／VR build id，以及首次建置 OpenComposite 時 clone 上游並套用 patch | `git --version` 可執行 |
| **7-Zip** | 打包 release zip | `C:\Program Files\7-Zip\7z.exe` 存在 |
| **Windows SDK** | `compile_d3d11_shaders.ps1` 用裡面的 `fxc.exe` 把 `.hlsl` 重編成 `.fxc`（找不到只警告，沿用 repo 裡現有的 `.fxc`，例如 `d3d11_srvfruc_warp.fxc`）。§SLIM 起已不再打包 `dxcompiler.dll` / `dxil.dll` | `C:\Program Files (x86)\Windows Kits\10\bin\<ver>\x64\fxc.exe` 存在 |
| **Android SDK + NDK** | moonlight-android | `ANDROID_HOME` 指向 SDK；NDK 在 `%ANDROID_HOME%\ndk\<ver>` |
| **JDK 17 或 21** | Gradle wrapper 需要 | Eclipse Adoptium / Microsoft OpenJDK 都可，build_android.cmd 會自動偵測 |

### 1.2 建立 `build-config.local.cmd`

這是個人機器的路徑設定檔，**gitignored**（不會被 commit）。手上有
`build-config.template.cmd` 的話直接複製；沒有（新 clone 不會有，範本也不在 git 裡）
就照下面的典型內容自己建一份。

```cmd
cd <repo>
copy build-config.template.cmd build-config.local.cmd
notepad build-config.local.cmd
```

改成符合你機器的路徑，典型內容：
```cmd
set "ROOT=%~dp0"
set "ROOT=%ROOT:~0,-1%"

set "MSYS2=C:\msys64\usr\bin\bash.exe"
set "SEVENZIP=C:\Program Files\7-Zip\7z.exe"
set "QT_DIR=C:\Qt\6.11.3\msvc2022_64"
set "WINDEPLOYQT=%QT_DIR%\bin\windeployqt.exe"
set "VCVARS=C:\Program Files (x86)\Microsoft Visual Studio\2022\BuildTools\VC\Auxiliary\Build\vcvars64.bat"
set "WINSDK_D3D=C:\Program Files (x86)\Windows Kits\10\Redist\D3D\x64"
set "DEPLOY_CLIENT=C:\Program Files\Moonlight Game Streaming"
set "DEPLOY_SERVER=C:\Program Files\VipleStream-Server"
set "VCPKG_ROOT=<vcpkg 根目錄>"
```

`VCPKG_ROOT` 要指向你自己裝的 vcpkg：`app.pro` 在 qmake 時讀它，而 `vcvars64.bat` 會把它
蓋成 Visual Studio 內建、沒有任何套件的 vcpkg，所以 `build_moonlight.cmd` 在 vcvars 之後會
重讀一次這個檔。

工作樹裡已經有 `build_*.cmd` 與 `build-tools\`（見 §0）的話，完成後就可以 build 了。以後
`git pull` 得到新版也不需重新設定（local.cmd 保留）。

## 2. 日常使用 — 建置腳本速查

> 下列 `.cmd` 都在 repo 根目錄（下文以 `<repo>\` 表示），從那裡執行。
> `build_all.cmd`、`build_moonlight.cmd`、`build_sunshine.cmd` 預設會先 bump patch；
> 加 `--no-bump` 就沿用 `version.json` 目前的版號（只做 propagate）。重建同一版、
> 或多支 script 要產出同版號的產物時，一律帶 `--no-bump`。

### 2.1 一鍵建置（Server + Client）

```cmd
build_all.cmd              :: bump patch 一次，再建 Server + Client
build_all.cmd --no-bump    :: 沿用 version.json 目前的版號
```

`build_all.cmd` 本身不編譯也不打包，只決定一次版號，然後依序呼叫單支 script：

1. 版號：預設 `version.json` patch +1 並同步到子專案；`--no-bump` 只同步
2. `build_sunshine.cmd --no-bump` → `release\VipleStream-Server-X.Y.Z-windows-x64.zip`
3. `build_moonlight.cmd --no-bump` → `release\VipleStream-Client-X.Y.Z-windows-x64.zip`
   （`--no-bump` 以外的旗標原樣轉給 `build_moonlight.cmd`）
4. （可選）本機有 WSL、而且 repo 位在 WSL 包裝腳本寫死的路徑時，順便用本機的
   `scripts\wsl_build_moonlight.sh` 建 Linux Client AppImage；這一步失敗只警告，不影響結果

任一單支 script 失敗就整個停下，不會做出半套；每支跑完都會核對版號沒有被中途改掉。

**注意：** **不會**建 Android（另外跑 `build_android.cmd`），也不會建 Linux Server `.deb`
（見 §7）。建置與打包細節一律改單支 script，不要讓 `build_all.cmd` 再長出自己的編譯步驟。

### 2.2 只建置 Moonlight-QT

```cmd
build_moonlight.cmd
build_moonlight.cmd --no-bump
```

做 version bump（或 `--no-bump` 只同步）+ MSVC 編譯 + 打包 Client zip。大約 3-8 分鐘（取決於
cache hit）。編譯產物是 `moonlight-qt\app\release\VipleStream.exe`，打包 staging 在
`temp\moonlight\`（可以直接拿來跑 `VipleStream.exe --help` smoke test）。

**MP-QUIC 預設編入**（2026-09-23 起，F18）：qmake 一律加上 `DEFINES+=VIPLE_MPQUIC`，把 MP-QUIC
多路徑傳輸編進 client（連結 picoquic／picotls），與 Linux AppImage（§7）一致。要建不含 MP-QUIC
的版本時帶 **`--no-mpquic`**；舊的 `--mpquic` 仍可接受，但已經沒有作用。`build_all.cmd` 會把這些
旗標原樣轉給本腳本。編入只代表功能可用，執行時是否走 QUIC 仍由設定頁的 MP-QUIC 選項或 CLI 決定。

**MP-QUIC 靜態庫（picoquic + picotls）**：不論有沒有帶 `--no-mpquic`，`build_moonlight.cmd`
都會在 qmake 之前呼叫 `build-tools\build_picoquic_client.cmd`，把
`Sunshine\third-party\picoquic\build\` 裡的 `picoquic-core.lib` 與
`_deps\picotls-build\picotls-*.lib` 以 **Release** 建好（快取已是 Release 時只做增量
ninja）；帶了 `--no-mpquic` 時才不連結它們。不要手動 `cmake -B build` 用預設組態去建：
2026-09-19 就是這樣建出 Debug（/MDd /Od）版，client 連結時每次噴 `LNK4098: 預設程式庫
MSVCRTD 與其他程式庫衝突`，而且 MP-QUIC 整條路徑跑的是未最佳化碼。腳本最後會用
`dumpbin /directives` 驗證沒有 MSVCRTD 參照。需要強制重新 configure 時，直接跑
`build-tools\build_picoquic_client.cmd --reconfigure`（`build_moonlight.cmd` 不會轉這個旗標）。

### 2.3 只建置 Sunshine

```cmd
build_sunshine.cmd
build_sunshine.cmd --no-bump
build_sunshine.cmd --allow-incomplete-vr   :: 開發過渡用：缺 VR 工具鏈時允許產出 -incomplete（不可發佈）
```

做 version bump（或 `--no-bump` 只同步）+ MSYS2 UCRT64 GCC 編譯（主建置完成後另以 `--target viple_vr_pkg --parallel 1` 串行建置 Windows VR runtime／layer／DXVK，避免與本體搶記憶體）+ 打包 Server zip 與 setup.exe。大約
5-12 分鐘。編譯產物是 `Sunshine\build_mingw\viplestream-server.exe`，打包 staging 在
`temp\sunshine\`。

Windows VR 加速隨附檔（`vr\`，含 `viple_openxr.dll`／`.json`、`VkLayer_viple_dualgpu.dll`、`vr_bgra_to_nv12.ptx`、OpenComposite `/MT` 版 `vrclient_x64.dll`、DXVK 3.1.1 與授權／雜湊清單）由 `Sunshine\tools\win_vr\Stage-VipleVrRuntime.ps1` 收集、剝除除錯符號與驗證，預設缺任何一件即失敗；若要產出 OpenComposite GPL-3.0 對應原始碼壓縮檔上傳至永久 tag，執行 `Sunshine\tools\win_vr\opencomposite\Export-OpenCompositeSource.ps1`。

**DXVK 有兩種來源**（§VR-DXVK-SHARE）。CMake 的預設是官方 3.1.1 預建檔；`build_sunshine.cmd` 帶 `-DVIPLE_DXVK_SELF_BUILD=ON`，所以發佈的套件（2.1.69 起）用的是自己從同一份原始碼
加 `docs/third_party/patches/dxvk.patch` 建的 `3.1.1-viple2`。差別是原生 Windows 上，同一個行程的另一個 D3D11 裝置開得了共用貼圖，
Unity 遊戲裡的影片才看得到。建置腳本是 `Sunshine\tools\win_vr\dxvk\Build-Dxvk.ps1`：

- 來源、子模組與 meson 的網址和 sha256 都在 `vr_pkg_pins.json` 的 `dxvk_viple`。meson 裝在快取目錄裡的 venv，不動系統的 Python 與 MSYS2。
- 另外需要 MSYS2 ucrt64 的 `gcc`、`ninja`、`glslang`，以及 Windows 版 Python 3.8 以上。
- 第一次約 6～8 分鐘（`-Jobs 4`），結果依輸入雜湊快取在 `build_mingw\_deps\dxvk-viple\<雜湊>\`；輸入與工具鏈相同時，
  在不同目錄建出來的 DLL 逐位元組相同。
  同一個目錄的 `debug\` 留著沒有剝除符號的 DLL，追當機時用。
- 編譯器版本算在雜湊裡，但增量建置只在腳本、pins 或 patch 變動時才會呼叫這支腳本：MSYS2 更新 GCC 後要用新的編譯器重建，
  先刪掉 `build_mingw\vr\dxvk\build.json`（或清掉 `build_mingw`）再建置。
- `d3d11.dll` 與 `dxgi.dll` 一定要同一次建出來，不可以和官方檔混用。
- 不支援跨行程的共用貼圖（例如遊戲內嵌的瀏覽器）：那種情形照舊失敗，log 訊息也和官方檔相同。
- 建完用 `bash Sunshine/tools/win_vr/dxvk/test/run_share_test.sh <DLL 目錄>` 驗證（要 NVIDIA 卡；不開視窗）。官方檔在這個測試裡每一項共用都會失敗。
- 改 patch：在解開的原始碼裡改完用 `git diff` 重產，保留檔頭的說明。行為有變時要把 patch 裡 `meson.build` 與兩個 `version.rc` 的
  `-vipleN` 加一，並同步改 pins 的 `version`（著色器快取與遊戲 log 都用這個字串分辨版本）。

打包前會檢查 SC-HID driver（`Sunshine\src\platform\windows\sc_hid_driver\`）：5 個檔案
（`.dll`／`.inf`／`.cat`／`.cer`／`Install-VipleSCHid.ps1`）缺一個、或 DLL 比原始碼舊，
就直接失敗，不會出半包。修法是在**系統管理員** PowerShell 跑同目錄的
`Build-ScHidDriver.ps1`（重建並簽章），再重跑 `build_sunshine.cmd`。
Windows server 安裝程式預設會執行這支 `Install-VipleSCHid.ps1`
（元件「Steam Controller 轉發驅動程式」，可取消勾選；失敗只寫進安裝紀錄）。用 zip 安裝的人
不用自己跑：server 第一次遇到 Steam Controller、開不到虛擬裝置時會在背景執行它。

### 2.4 只建置 Android

```cmd
build_android.cmd
```

**做的事：**
1. `version.ps1 propagate`（**不**自動 bump — 版號跟著 `version.json` 目前的值）
2. Gradle `assembleRelease` 建 APK（package `com.piinsta`，以 release keystore 簽章）
3. 複製到 `release\VipleStream-Android-X.Y.Z-android-arm.apk`，再用 `apksigner verify` 確認簽章；
   沒簽好就刪掉輸出並 `exit 1`，不會留下 unsigned APK

**release 與 debug**（2026-09-23 起）：出貨版改用 release 建置。native 以 `NDK_DEBUG=0` 編譯，
不帶 `-DLC_DEBUG`，common-c 約 340 個 `LC_ASSERT` 不會在使用者裝置上 abort；app 不可除錯。
開發時需要 `run-as`（例如 debug 配對腳本）就用 `build_android.cmd --debug`：產出
`VipleStream-Android-X.Y.Z-debug.apk`（package `com.piinsta.debug`、LC_DEBUG 開著），
不會蓋掉 release 的檔名。兩個 package 是不同的 app，可以同時安裝，配對資料各自獨立。

**Lint**：`build_android.cmd --lint` 檢查程式有沒有呼叫比最低版本（Android 8.0，API 26）更新的系統函式；報告裡不可以有 `NewApi`。

**單元測試**：`build_android.cmd --unit-test` 跑 `app/src/test` 的 JVM 單元測試（不產 APK、不需要簽章設定），
報告在 `moonlight-android\app\build\reports\tests`。和建置一樣走這支腳本，不要直接叫 `gradlew`。

**release 簽章設定**：`moonlight-android\keystore.properties`（gitignored，每台建置機自備）：
```properties
storeFile=<keystore 絕對路徑，放在 repo 外>
storePassword=<密碼>
keyAlias=viplestream
keyPassword=<密碼>
```
缺這個檔時 `build_android.cmd` 直接以 `[ERROR]` 停下。**keystore 檔與密碼一定要備份**：
遺失任何一個，之後發佈的版本就無法覆蓋升級已安裝的 `com.piinsta`，使用者只能移除重裝、重新配對。

**為什麼 Android 不 bump？** 因為 Android 通常 Server/Client 已經 bump 過了。要
新版號就先跑 `build_moonlight.cmd` 或 `build_sunshine.cmd`，再跑 `build_android.cmd`
帶上新版號。

### 2.4.1 Quest 3（Android arm64）

Quest 版是另一個 APK（`io.github.finaltwinsen.viplestream.quest`），跟手機版的
`com.piinsta` 各自獨立、可以並存；用**同一把** release keystore 簽章。建置腳本在
`moonlight-qt/scripts/quest/`（入 git），版號一樣取自 `version.json`，versionCode
照 `major*10000 + minor*1000 + patch`。

```bash
# 正式發佈用（不可 debuggable，release keystore 簽章）
bash moonlight-qt/scripts/quest/build-quest.sh --release --clean

# 開發用 debug APK
bash moonlight-qt/scripts/quest/build-quest.sh --clean
```

輸出：

- release：`release/VipleStream-Quest-X.Y.Z-android-arm64.apk`
- debug：`temp/quest_port/p0_app/out/VipleStream-Quest-debug.apk`

需求：Qt 6.10.3（`android_arm64_v8a` 與 `mingw_64`）、JDK 21、Android SDK／NDK
27.2.12479018、`temp/quest_port/deps/install/arm64-v8a` 的相依套件；細節在腳本開頭。

**picoquic 換版後要重編 Quest 的那一份**：Quest 連結的是相依套件資料夾裡預先編好的 picotls 與 picoquic，不會跟著子模組更新；
忘了重編，`picoquic_internal.h` 會報 `unknown type name`。先把 picotls 原始碼切到 picoquic 的 `CMakeLists.txt` 裡
`PICOQUIC_FETCH_PTLS_DEFAULT_TAG` 那個版本，再依序跑相依套件資料夾的 `build_picotls.sh`、`build_picoquic.sh`。

**簽章**：`--release` 在執行時讀 gitignored 的
`moonlight-android/keystore.properties`（欄位同 §2.4 的 `storeFile`／
`storePassword`／`keyAlias`／`keyPassword`），只透過 `QT_ANDROID_KEYSTORE_*`
環境變數交給 androiddeployqt，不印出內容。缺檔或欄位不齊時直接 `[ERROR]` 停下，
不會產出未簽章或 debug 簽章的 release。signing key 與手機版相同，之後才能直接
覆蓋升級 Quest 上的 release 版。

**驗證**（發佈前）：

```bash
APKSIGNER="$LOCALAPPDATA/Android/Sdk/build-tools/36.0.0/apksigner.bat"
AAPT2="$LOCALAPPDATA/Android/Sdk/build-tools/36.0.0/aapt2.exe"

"$APKSIGNER" verify --print-certs release/VipleStream-Quest-X.Y.Z-android-arm64.apk
"$AAPT2" dump badging release/VipleStream-Quest-X.Y.Z-android-arm64.apk | grep -E "package:|application-debuggable"
```

憑證的 SHA-256 摘要要跟手機版 release APK（`release/VipleStream-Android-*-
android-arm.apk`）相同；`application-debuggable` 不可以出現。**不要把 release APK
用 `install -r` 裝到已經有 debug 版的 Quest**：簽章不同會失敗，而解除安裝會清掉
配對資料，要由使用者決定什麼時候換。

### 2.5 只同步版號、不建置

```cmd
build-tools\propagate_version.cmd
```

把 `version.json` 目前的值同步到三個子專案的檔案（Sunshine CMakeLists.txt、
moonlight-qt/app/version.txt、moonlight-android/app/build.gradle）。不會 bump。

**使用時機：**
- 你手動改了 `version.json`（不建議，但有時會）
- 發現三個子專案版號 drift，想強制統一
- debug 版號相關問題時先確認同步狀態

### 2.6 Bump 版號（不建置）

```cmd
build-tools\bump_version.cmd                          :: patch + 1
pwsh build-tools\version.ps1 bump -Part minor         :: minor + 1, patch 歸 0
pwsh build-tools\version.ps1 bump -Part major         :: major + 1, minor/patch 歸 0
```

每個 build script 已經會自動呼叫 bump（`build_android.cmd` 除外；帶 `--no-bump` 時也不會）。
這個 script 一般不需要手動跑；建置前先手動 bump 再跑預設會 bump 的 script，版號會跳兩格。

### 2.7 查目前版號

```cmd
pwsh build-tools\version.ps1 get
```

### 2.8 部署

```cmd
scripts\deploy_client_now.cmd    :: 把 temp\moonlight\* 複製到 %DEPLOY_CLIENT%
pwsh scripts\deploy_server.ps1   :: 開發機本身也當 host 時：temp\sunshine\ → %DEPLOY_SERVER%，並重啟服務
```

`scripts\` 是本機目錄、不在 git 裡（§0），沒有這些檔就照同樣的步驟自己做。需要寫
`C:\Program Files\*` 的話要用 admin。路徑由 `build-config.local.cmd` 的 `DEPLOY_CLIENT` /
`DEPLOY_SERVER` 控制。Windows server 的 service 名是 `VipleStreamServer`。

要把 server 部署到**另一台** host，用 SSH 版的
`pwsh scripts\deploy_server_to_host.ps1 -RemoteHost <user>@<host>`（scp 上傳 zip → 在 host 停
service → 覆蓋 → 確認 SC-HID driver 版號 → 啟 service；預設挑 `release\` 裡最新的 Server zip，
`-Version X.Y.Z` 可指定）。腳本不驗 server 本身的版號，部署後請自己查 `viplestream-server.exe`
的 FileVersion，或 `sunshine.log` 開頭的 `version:` 那一行。

## 3. 輸出檔案位置

```
<repo>\
├── release\
│   ├── VipleStream-Server-X.Y.Z-windows-x64.zip      ← Windows Server（可直接解壓安裝）
│   ├── VipleStream-Client-X.Y.Z-windows-x64.zip      ← Windows Client
│   ├── VipleStream-Client-X.Y.Z-debug.zip            ← Client 的 PDB（當機分析用，不上 release）
│   ├── VipleStream-Android-X.Y.Z-android-arm.apk     ← Android（手機版）
│   ├── VipleStream-Quest-X.Y.Z-android-arm64.apk     ← Quest 3（2.1.12 起，見 §2.4.1）
│   ├── VipleStream-Client-X.Y.Z-linux-x64.AppImage   ← Linux Client（build_all 的 WSL 步驟，或從 Linux 機 scp 回來）
│   ├── VipleStream-Client-X.Y.Z-linux-x64.deb        ← Linux Client 安裝包（由 AppImage 再包，見 §7）
│   ├── VipleStream-Client-X.Y.Z-linux-arm64.flatpak  ← Steam Frame Client（2.0.0 起；從 Linux 機 scp 回來，見 §8）
│   ├── VipleStream-SteamFrame-X.Y.Z-linux-arm64.run  ← Steam Frame 單一檔安裝包（樹莓派建完 scp 回來，見 §8）
│   ├── VipleStream-SteamFrame-X.Y.Z-linux-arm64-install.sh ← Steam Frame 安裝腳本（scripts/make_release_extras.py 產生）
│   ├── VipleStream-Server-X.Y.Z-linux-x64.deb        ← Linux Server（從 Linux 機 scp 回來，見 §7）
│   ├── VipleStream-Server-X.Y.Z-windows-x64-setup.exe ← Windows Server 安裝程式
│   ├── VipleStream-Client-X.Y.Z-windows-x64-setup.exe ← Windows Client 安裝程式
│   └── VipleStream-Drivers-X.Y.Z-windows-x64.zip     ← Windows 驅動程式獨立包（從 Server zip 重包）
├── temp\
│   ├── sunshine\                           ← Sunshine 打包 staging
│   ├── moonlight\                          ← Moonlight 打包 staging（含 VipleStream.exe）
│   └── current_version.txt                 ← 這一趟 bump／propagate 後的版號（腳本自用）
├── Sunshine\build_mingw\                  ← Sunshine build output（viplestream-server.exe）
└── moonlight-qt\app\release\              ← Moonlight build output（VipleStream.exe）
```

`temp/` 與 `release/` 都 gitignored。`temp/moonlight/` 可以直接拿來跑
`deploy_client_now.cmd`，不用每次重打包。

### 3.1 發行檔名規則

目標形是 `VipleStream-<元件>-<版號>-<作業系統>-<架構>[-<型式>].<副檔名>`。版號是 `X.Y.Z`。比對一律整串相等、大小寫敏感；多一段字（`-evil-`、`-debug`、`-unpublished`）不是發行檔，更新程式不收。

**2.1.1 起每個 release 只產生、只上傳正規名**（下表右欄）。左欄的舊名不再出現在 `release\` 與 GitHub release。四個 Linux 檔（Client／Server 的 `.deb`、Client AppImage、arm64 `.flatpak`）本來就符合規則，沒有舊名。

| 舊名（不再產生、不上傳；前三列更早就停了，其餘從 2.1.1 起） | 正規名（上傳這個） |
|---|---|
| `VipleStream-Server-Setup-X.Y.Z.exe` | `VipleStream-Server-X.Y.Z-windows-x64-setup.exe` |
| `VipleStream-Client-Setup-X.Y.Z.exe` | `VipleStream-Client-X.Y.Z-windows-x64-setup.exe` |
| `VipleStream-Drivers-X.Y.Z-windows.zip` | `VipleStream-Drivers-X.Y.Z-windows-x64.zip` |
| `VipleStream-Server-X.Y.Z.zip` | `VipleStream-Server-X.Y.Z-windows-x64.zip` |
| `VipleStream-Client-X.Y.Z.zip` | `VipleStream-Client-X.Y.Z-windows-x64.zip` |
| `VipleStream-Android-X.Y.Z.apk` | `VipleStream-Android-X.Y.Z-android-arm.apk` |
| `VipleStream-SteamFrame-X.Y.Z.run` | `VipleStream-SteamFrame-X.Y.Z-linux-arm64.run` |
| `VipleStream-SteamFrame-Install-X.Y.Z.sh` | `VipleStream-SteamFrame-X.Y.Z-linux-arm64-install.sh` |
| — | `VipleStream-Server-X.Y.Z-linux-x64.deb` |
| — | `VipleStream-Client-X.Y.Z-linux-x64.deb` |
| — | `VipleStream-Client-X.Y.Z-linux-x64.AppImage` |
| — | `VipleStream-Client-X.Y.Z-linux-arm64.flatpak` |
| — | `VipleStream-Quest-X.Y.Z-android-arm64.apk`（2.1.12 起；Quest 3） |

不要把同一個套件用別的名字再傳一次。`-debug.zip`、`-debug.apk`、`-unpublished`、`-dev`、`-snapshot` 不上 release。

**經過（簡）：** v2.0.338 與更早的更新程式只認舊名；認得兩種名字的程式從 v2.0.339 起進 git，2.0.417 是兩種名字都上傳的過渡版。2026-12-08 使用者決定 2.1.1 起停產舊名。停在 v2.0.338 或更早、又沒裝過 2.0.417 的人不會自動跟上（桌面 client 會看到「沒有這個平台的安裝包」，Windows server 會說這個平台沒有套件，Android 自動模式與頭盔只寫 log），要手動裝一次（`docs/install.md` 已寫）。

**程式裡的舊名比對 2.1.28 起刪掉了（§RELEASE-NAMES）。** 去抓檔的是「已安裝的那一版」，而且只會抓比自己新的 release，所以刪掉之後影響的只有 2.1.28 以後的程式：

| 已安裝的版本 | 它會找的檔名 | 能不能自動更新到 2.1.1 以後的版本 |
|---|---|---|
| v2.0.338 與更早 | 只有舊名 | Windows client／server、Android、頭盔不能，要手動裝一次（從 2.1.1 停傳舊名時就這樣，跟程式裡刪不刪無關）。Linux 的 AppImage 與 `.deb` 檔名沒改過，可以 |
| v2.0.339～2.1.27（發佈過的是 2.0.417、2.1.1、2.1.27） | 先正規名，沒有才舊名 | 可以 |
| 2.1.28 起 | 只有正規名 | 可以，比它新的 release 都只有正規名 |

還認舊名的只剩一處：Windows server 的 `--self-update <本機檔案>` 從檔名讀版號（`self_update.h` 的 `parse_server_package_version`）。檔案是下指令的人自己準備的，退回 2.0.417 以前的版本時手上就是舊名的 zip。

更新程式的選法（整串相等，不看 GitHub assets 陣列的順序）：

- 桌面 client，Windows x64：只有 `VipleStream-Client-X.Y.Z-windows-x64.zip`。
- 桌面 client，Linux AppImage（以及其他不是 deb 的 x64）：只有 `VipleStream-Client-X.Y.Z-linux-x64.AppImage`。
- 桌面 client，裝在 `/opt/viplestream/` 的 deb：只有 `VipleStream-Client-X.Y.Z-linux-x64.deb`。
- 桌面 client，Linux arm64：`VipleStream-SteamFrame-X.Y.Z-linux-arm64.run`，沒有才通知 flatpak。
- Windows server：只有 `VipleStream-Server-X.Y.Z-windows-x64.zip`。
- Linux server：只有 `VipleStream-Server-X.Y.Z-linux-x64.deb`。
- Android：只有 `VipleStream-Android-X.Y.Z-android-arm.apk`。
- Quest（Qt for Android）：只有 `VipleStream-Quest-X.Y.Z-android-arm64.apk`，下載後用 GitHub API 的 digest（sha256）驗證，再交給系統安裝程式。
- 頭盔：`VipleStream-SteamFrame-X.Y.Z-linux-arm64.run`，沒有才下載 flatpak 與安裝腳本 `VipleStream-SteamFrame-X.Y.Z-linux-arm64-install.sh` 兩個檔。

產生處（2.1.1 起每一處都只產正規名，不再複製舊名）。`-debug.zip`、`-debug.apk` 不上 release，檔名維持現狀。`-unpublished` 仍只產不會被更新程式接受的名字。

1. `build_sunshine.cmd`：Server zip `VipleStream-Server-%VER%-windows-x64.zip` 與 Setup exe。`-debug.zip` 不改。
2. `build-tools/build_moonlight_package.cmd`：Client zip `VipleStream-Client-%VER%-windows-x64.zip` 與 Setup exe。`-debug.zip` 不改。`build_all.cmd` 只檢查兩個正規名 zip。
3. `build_android.cmd`：release 是 `VipleStream-Android-%VER%-android-arm.apk`。`--debug` 仍是 `-debug.apk`。
3a. `moonlight-qt/scripts/quest/build-quest.sh --release`：`release/VipleStream-Quest-%VER%-android-arm64.apk`（同一把 release keystore，2.1.12 起）。
4. `moonlight-qt/scripts/steamframe/make-frame-run.sh`：`VipleStream-SteamFrame-${version}-linux-arm64.run`（附 `.sha256`）。輸入的 flatpak 必須是 `VipleStream-Client-<版>-linux-*.flatpak`。`-unpublished` 只產 `…-unpublished.run`。
5. `moonlight-qt/scripts/build-steamframe.sh`：安裝腳本 `VipleStream-SteamFrame-$VERSION-linux-arm64-install.sh`、flatpak `VipleStream-Client-$VERSION-linux-arm64.flatpak`。unpublished 規則不變。
6. `scripts/make_release_extras.py`：只寫正規名的安裝腳本。Drivers zip 只讀 `VipleStream-Server-<版>-windows-x64.zip`，沒有就報錯停下（不再退回舊名）。
7. Server `.deb` 的 cpack 可以繼續產出沒有版號的 `VipleStream-Server.deb`。上 release 前改名的那一步繼續用 `VipleStream-Server-X.Y.Z-linux-x64.deb`。Linux 四個檔名不變。
8. `scripts/release/update_e2e.sh` 的 `pre` 必備檔檢查：2.1.12 以前看五個正規名（Server／Client zip、Android apk、`.run`、安裝腳本）；2.1.12 起再加 Quest APK（共六個），更舊的版本沒有 Quest 這一件也不會判失敗。挑檔的部分不改（本機舊的 `release\` 可能只有舊名）：它挑這一版的 Server zip、`scripts/deploy_server_to_host.ps1` 與 `scripts/deploy_server_local_elevated.ps1` 挑 Server zip，都是先正規名、沒有才舊名；它挑上一版的 Client zip 是先舊名再正規名，兩個都試，結果一樣。
9. 自我更新挑檔（client `updateassetrules.h`、server `self_update.h`、Android `ReleaseAssetNames`、頭盔 `install-steamframe.sh`）2.1.28 起只認正規名（見上面）。
10. 校驗檔 `VipleStream-X.Y.Z-SHA256SUMS.txt`（2.1.29 起，§UPDATE-SUMS）：`scripts/release/make_sha256sums.py X.Y.Z` 在全部檔案進 `release/` 之後產生，sha256sum 格式、檔名排序，跟其他檔一起上傳。
    桌面 client、server、Android 的更新程式平常從 GitHub API 拿檔案清單與 sha256；API 不能用時（未登入每個對外 IP 每小時 60 次，VPN 共用 IP 常被別人用光而回 403），
    改從 `https://github.com/finaltwinsen/VipleStream/releases/download/vX.Y.Z/` 下載這個檔（不吃 API 配額），用同一套選檔規則與 sha256 核對。版號來自同樣不吃配額的 HEAD 通道。
    2.1.28 以前的程式沒有這條備援，遇到 403 只能等配額恢復或手動安裝。

`build_*.cmd`、`build-tools/`、頂層 `scripts/` 不入 git。進 git 的是頭盔腳本、更新程式與這份文件。不要改 `docs/releases/` 裡已發佈版本的紀錄，也不要改 `release-notes.md` 的歷史段落。

## 4. 常見情境

### 情境 A：改了 Moonlight 的 C++ 程式碼，要測試

```cmd
build_moonlight.cmd
scripts\deploy_client_now.cmd
:: 到 Moonlight 跑你的測試案例
```

### 情境 B：改了 Sunshine 的 C++ 程式碼，要測試

```cmd
build_sunshine.cmd
:: 開發機本身當 host：pwsh scripts\deploy_server.ps1（停 VipleStreamServer → 覆蓋 → 啟動）
:: 另一台 host：pwsh scripts\deploy_server_to_host.ps1 -RemoteHost <user>@<host>
:: 沒有這些本機 script 時：停 VipleStreamServer 服務，把 zip 解壓到
::   C:\Program Files\VipleStream-Server\，再啟動服務
```

### 情境 C：改了 Android 程式碼，要測試

```cmd
build_android.cmd --debug
adb install -r release\VipleStream-Android-<ver>-debug.apk
```

### 情境 D：Server 跟 Client 都改了，要一起發版

```cmd
build_all.cmd
:: Android 需要同版號的話再加一步：
build_android.cmd
:: 要發 release 還得在 Linux 機建 AppImage 與 .deb（§7），五件同版號才算齊
```

### 情境 E：發現設定畫面的版號跟 release 檔名不一致

```cmd
pwsh build-tools\version.ps1 get                :: 確認 version.json 值
build-tools\propagate_version.cmd               :: 強制同步下游
build_moonlight.cmd                         :: 重 build
```

更詳細的除錯步驟見 `docs/versioning.md`。

### 情境 F：發佈前檢查（介面翻譯、VC 執行元件）

這兩項由 `bash scripts/release/update_e2e.sh pre <版號>` 一起檢查（結果檔裡的 `i18n` 與 `client-vcruntime` 兩行），
有一項 FAIL 就不可以 `gh release`。也可以單獨跑。

**介面翻譯**（2.0.417 帶著 18 句沒翻的字發佈之後加的）：

```cmd
python scripts\i18n\qstr_gap.py --gate
```

逐語系檢查三件事。**繁體中文（`zh_TW`）有缺**，或任何語系的 `.ts` 讀不出來、`.qm` 檔不見，就印 `RESULT=FAIL`、結束碼 1；
其他語系缺的句子會顯示英文原文，只印 `[WARN]`、不擋發佈：

| 欄位 | 意思 | 怎麼補 |
|---|---|---|
| `missing` | 程式裡 `qsTr()`／`tr()`／`QT_TRANSLATE_NOOP()` 的原文，在 `languages/qml_<語系>.ts` 沒有條目 | 在 `moonlight-qt\app` 跑 `"%QT_DIR%\bin\lupdate.exe" -locations absolute -disable-heuristic similartext -no-obsolete app.pro`，再補翻 |
| `unfinished` | `.ts` 的條目是 `type="unfinished"` 或譯文空白 | 補翻（`scripts/i18n/trtools.py` 的 `export`／`validate`／`import`） |
| `stale-qm` | `.ts` 已翻好，但 `.qm` 裡沒有那句譯文 | 每個 `.ts` 跑 `"%QT_DIR%\bin\lrelease.exe" -silent qml_<語系>.ts -qm qml_<語系>.qm` |

`.qm` 進 git、由 `resources.qrc` 嵌進執行檔，**建置不會自己產生**，所以補完翻譯一定要重跑 `lrelease` 再建置。
`lupdate` 不認得 `ckb`：先把 `qml_ckb.ts` 的 `language="ckb"` 暫時改成 `"ar"`，跑完改回來。
不帶 `--gate` 時只列出缺口、結束碼 0，開發中可以隨時看（預設只看 zh_TW，`--all` 看全部）。
原文比對是字面掃描（認得相鄰字串與用 `+` 接起來的字串），組出來的字串掃不到，那部分仍然靠 `lupdate`。
工具自己的測試：`python scripts\i18n\test_qstr_gap.py`。

**VC 執行元件**：Windows client 的 zip 與安裝程式自帶 `vcruntime140*.dll`、`msvcp140*.dll` 等檔，沒裝過
VC++ 可轉散發套件的 Windows 也開得起來。清單不是寫死的：`build-tools\build_moonlight_package.cmd` 的 `[pkg 4c/5]`
呼叫 `build-tools\stage_vc_runtime.ps1`，讀 staging 目錄裡每個 exe／dll 的匯入表，需要哪幾個就從
`%VCToolsRedistDir%x64\Microsoft.VC*.*\`（`vcvars64.bat` 設定）複製到 exe 旁邊；找不到來源或有檔案匯入偵錯版
執行元件時建置失敗。Universal CRT（`ucrtbase.dll`）是 Windows 10 以上內建的，不複製。

```cmd
:: 建置輸出裡應該看到 [pkg 4c/5] 與每個 staged 的檔名、版本
:: 驗證：只靠包內 DLL 啟動兩次，結束碼都要是 0
temp\moonlight\VipleStream.exe --help
temp\moonlight\VipleStream.exe --help
:: 腳本自己的測試（要在 vcvars64 環境，或用 -RedistDir 指定）
pwsh build-tools\test_stage_vc_runtime.ps1 -RealStage temp\moonlight
```

exe 旁邊的執行元件優先於 System32 的。包內的第三方 DLL 若是用比建置機更新的 MSVC 連結的，腳本會印
`[WARN] VC runtime: … newer than the bundled runtime`；看到就把建置機的 MSVC 工具組升到至少那一版。

## 5. 千萬別做的事

- ❌ 直接跑 `qmake moonlight-qt.pro && nmake` — 會漏 windeployqt、漏 shader、
  可能不會 bump 版號
- ❌ 直接跑 `gradlew assembleDebug` — 會漏版號同步，APK 檔名版號錯
- ❌ 手動修改 `moonlight-qt\app\version.txt`、`Sunshine\CMakeLists.txt`、
  `moonlight-android\app\build.gradle` 的版號 — 下次 `propagate_version`
  會被覆蓋，或造成 drift
- ❌ 把 build output（`temp\`、`release\`）提交到 git — 都已 gitignored，但
  `.fxc` shader 檔是例外（VCS-tracked）
- ❌ 用「一次性的 copy 命令」把新 shader 丟進 release zip — 改
  `build-tools\build_moonlight_package.cmd` 的 shader 清單（`[pkg 2/5]` 區段裡以
  `for %%F in (d3d11_vertex.fxc` 開頭那一行），**讓 script 記住**這個檔案，下次建置才會自動包進去
- ❌ 在 Windows 會編進的程式碼新增帶非平凡解構子的 `thread_local` 物件（例如 `std::vector`、`std::string`、`std::unique_ptr` 或 RAII guard）— MinGW（emutls＋winpthreads）在執行緒結束時會先跑 `emutls_destroy` 釋放儲存區，之後 CRT 的 TLS callback 才呼叫解構子（use-after-free 崩潰）。要每執行緒重複使用的物件改用 `util::thread_scratch<T, Tag>()`（`Sunshine/src/thread_scratch.h`），或改由執行緒函式的區域變數持有；平凡解構型別（`int`、指標、`HANDLE`、`std::array` 等）不在此限

### 5.1 鐵律（任何改動都不能破壞）

1. **Fallback 機制保留** — renderer cascade 失敗不能讓使用者 crash。
2. **D3D11 renderer 是 Windows 的穩定主線** — Vulkan 仍標實驗性，沒有明確決定前不改預設。
3. **每個階段都要有 baseline 對比** — 改動前先量好基準，改完用同一組條件比。
4. **build script 不能無聲帶舊 binary** — staging 步驟必須檢查 errorlevel，失敗就停。
5. **版號唯一來源** — `version.json` + `build-tools/version.ps1`，不手改子專案。

## 6. Script 維護

如果要新增 shader / DLL / data file 到打包清單（行號會隨改動漂移，所以下表用區段標記與清單
開頭定位；找不到就 grep `for %%F in`）：

| 要加的東西 | 改哪個 script |
|---|---|
| 新的 `.fxc` shader | `build-tools\build_moonlight_package.cmd`：`[pkg 2/5]` 區段的 `for %%F in (d3d11_vertex.fxc …)`。`.hlsl` → `.fxc` 由同一段呼叫的 `compile_d3d11_shaders.ps1` 自動重編 |
| 新的 DLL（放在 `moonlight-qt\libs\windows\lib\x64\`） | 同檔 `[pkg 1/5]` 區段的 `for %%F in (SDL2.dll …)` |
| 新的 DLL（其他來源，例如 Aftermath） | 同檔 windeployqt（`[pkg 3/5]`）之後，比照既有的 `set "XXX_DLL=…"` 加一個獨立區塊 |
| 新的 Sunshine 輸出檔 | `build_sunshine.cmd` 的 `[3/4]` 收集區段：`tools\` 下的 exe 加進 `for %%F in (viplestream-svc.exe …)`；主目錄的 exe 比照 `viple-splash.exe` 加 `if exist` 區塊；SC-HID driver 檔在 `for %%F in (VipleSCHid_Driver.dll …)` |
| VC 執行元件（`vcruntime140*.dll`、`msvcp140*.dll`、`vcomp140.dll` 等） | **不用手動加**。同檔 `[pkg 4c/5]` 的 `stage_vc_runtime.ps1` 依匯入表自動複製（§4 情境 F）。新增 DLL 的區塊要放在 `[pkg 4c/5]` **之前**，它才掃得到 |
| 新的、我們自己產出、要進 Windows 發行包的 exe／dll | 打包清單加完之後，把**檔名**加進 `build-tools\sign_artifacts.cmd` 的白名單。第三方（含 DXVK `d3d11.dll`／`dxgi.dll`、OpenComposite `vrclient_x64.dll`）、`vigembus_installer.exe`、`VipleSCHid_Driver.dll` 不要加。見 §10 |
| 升級 Windows VR 第三方隨附檔（DXVK／OpenComposite／OpenXR 標頭） | 只改 `Sunshine/tools/win_vr/vr_pkg_pins.json` 與 `docs/third_party/inventory.json`；DXVK 升版時 `dxvk` 與 `dxvk_viple` 兩段要一起改、`dxvk.patch` 要重新對過；若改 OpenComposite 上游或 patch，同步以 `Export-OpenCompositeSource.ps1` 重產對應原始碼包（`-OutFile` 的檔名加上版號，例如 `opencomposite-cff07db75c48-source-2.1.27.tar.gz`）並上傳對應 tag；舊的包對應舊版 server，保留不刪，tag 說明寫明哪個包對應哪一版 |
| 新的子專案要同步版號 | `build-tools\version.ps1` 的 `Propagate-Version` 新增 block，並更新 `docs/versioning.md` §2 的表格 |
| 新的建置目標（如 iOS） | 建立 `build_ios.cmd`，呼叫 `build-tools\version.ps1 propagate` + 實際建置 |
| Linux AppImage／`.deb` 的內容 | `moonlight-qt/scripts/build-appimage-native.sh`（linuxdeploy 參數）／`Sunshine/cmake/packaging/linux.cmake` |
| Steam Frame Flatpak 的模組、pin、finish-args | `moonlight-qt/scripts/steamframe/flatpak/`：manifest 與 `finish-args.md` 必須同步改；沙箱內的建置步驟在 `build-viplestream.sh` |

**注意：Windows 端這些 script 都不在 git 裡**（§0）。改了只存在你自己的工作樹，`git pull`
不會把新清單帶給其他開發者，PR 裡也審不到。清單有變動時，請在 commit 訊息或相關文件寫明
「哪個 script 的哪一段要加什麼」，讓其他人同步自己的本機副本。Linux 端的
`moonlight-qt/scripts/`、`Sunshine/scripts/`、`Sunshine/cmake/` 在 git 裡，改動會隨 commit 走。

## 7. Linux 建置（x64 AppImage／.deb）

Linux 的 AppImage 與 server `.deb` 要在 Ubuntu 26.04 x64 環境建。入口是兩支**已入 git** 的腳本；client `.deb` 是 AppImage 建完之後另包的，不再開一次容器建置：

| 產物 | 腳本（在 git 裡） | 輸出 | 上 release 的檔名 |
|---|---|---|---|
| Client AppImage | `moonlight-qt/scripts/build-appimage-native.sh`（在 `moonlight-qt/` 目錄執行） | `moonlight-qt/build/installer-release/VipleStream-Client-X.Y.Z-linux-x64.AppImage` | 同左 |
| Client `.deb` | `moonlight-qt/scripts/linux/build-client-deb.sh <AppImage> <X.Y.Z> <輸出目錄>` | `<輸出目錄>/VipleStream-Client-X.Y.Z-linux-x64.deb` | 同左 |
| Server `.deb` | `Sunshine/scripts/linux_build.sh`（在 `Sunshine/` 目錄執行，例如 `bash scripts/linux_build.sh --skip-cuda --skip-cleanup`；`--help` 列出全部選項） | `Sunshine/build/cpack_artifacts/VipleStream-Server.deb`（檔名沒有版號，套件內的 Version 正確） | 改名成 `VipleStream-Server-X.Y.Z-linux-x64.deb` |

**建置環境（2026-11-03 起）**：在開發者的 Arch 系桌機（CachyOS）上用 podman 跑 `ubuntu:26.04` 容器，
工具鏈與函式庫全部來自 Ubuntu 官方套件，容器內照常跑上面兩支腳本。**不要在滾動更新的發行版上原生建 release**：
glibc／函式庫 soname 會比目標發行版新、CachyOS 的套件庫是 x86-64-v3（AppImage 會把它們打包進去，舊 CPU 上
illegal instruction），`.deb` 的 Depends 也必須是 Ubuntu 的套件名。容器建置的包裝腳本是本機工具（不入 git）。
容器裡要額外注意：
- 要有 `sudo`（`linux_build.sh` 以 sudo 裝相依）與 `~/.bashrc`（腳本會 source）。
- client 需要 `qt6-svg-plugins`（linuxdeploy-plugin-qt 會部署 `libqsvgicon.so`）。
- client 需要 `librsvg2-bin`（`rsvg-convert` 把圖示 SVG 轉成 AppDir 根目錄的 `.DirIcon`；2026-11-11 起沒有它腳本會中止）。
- **不要裝 `libffmpeg-nvenc-dev`**：server 會抓到系統的 NVENC 標頭而不是預編 FFmpeg 內附的那份，版本檢查會失敗。
- 產物的 glibc 需求應為 2.43（Ubuntu 26.04），可用 `objdump -T` 核對。

**FFmpeg 預編譯包版本**：`Sunshine/cmake/dependencies/ffmpeg.cmake` 在 Linux 與 Windows 都固定使用 LizardByte/build-deps
的 `v2026.1207.15500`（FFmpeg n9.1，只有編碼器的 `-ffmpeg-encode` 套件）。它附的 NVENC 標頭是 13.1，我們的程式由
`src/nvenc/nvenc_api.h` 固定以 13.0 溝通，NVIDIA 驅動下限不變；換版時要重新核對這個檔。
解壓目錄（Linux `Sunshine/build/_deps/ffmpeg`、Windows `Sunshine/build_mingw/_deps/ffmpeg`）裡有標記檔，tag 換了 cmake 會自己
清掉重抓並核對寫在 `ffmpeg.cmake` 的 SHA256。跨大版本換版時仍建議先清整個建置目錄，確定沒有舊的目的檔。
可用 `-DVIPLE_FFMPEG_BUILD_DEPS_TAG=<tag>` 覆寫；更早、沒有 `-ffmpeg-encode` 的 release 要再加 `-DVIPLE_FFMPEG_ASSET=ffmpeg`。

**Windows client 的 FFmpeg DLL**（`moonlight-qt/libs/windows/lib/x64/` 的 avcodec-63、avutil-61、swscale-10，dav1d 靜態編在裡面）是自己從上游原始碼建的，
換版用 `moonlight-qt/scripts/windows/build-ffmpeg-dlls.sh`（MSYS2 UCRT64）。

**版號**：兩支腳本讀的是已經 propagate 進 repo 的版號檔（`moonlight-qt/app/version.txt`、
`Sunshine/CMakeLists.txt`），**不要在 Linux 機上 bump**。版號由 Windows 開發機的
`build-tools\version.ps1` 決定並 commit；Linux 機 `git pull` 到同一個 commit 再建（還沒 push
時，在開發機用 `git diff` 產 patch、scp 過去 `git apply`；要 commit SHA 完全一致時改用 `git bundle`，
arm64 Flatpak 的 release 一定要，見 §8）。建完核對產物版號和 `version.json` 一致。

**Client（`build-appimage-native.sh`）前置**：
- `qmake6`、`linuxdeploy`（含 Qt plugin）要在 `PATH` 上。
- `ncnn` 與 `stb_image_write.h` 已移除（§NO-RIFE、2.1.198）：不再需要 `NCNN_PREFIX`、`libncnn.so` 或 `libstb-dev`；`VkFrucRenderer` 的補幀 compute shader 已預編進 `vkfruc_shaders_spv.h`。
- 連結的是真正的 SDL2（不是 sdl2-compat），腳本會把它打包進 AppImage。
- 以 `DEFINES+=VIPLE_MPQUIC` 建置，所以 `Sunshine/third-party/picoquic`（submodule）要先初始化，
  而且 `Sunshine/third-party/picoquic/build/` 裡要有 picoquic／picotls 靜態庫（`app.pro` 的 `PICOQUIC_BUILD`，
  可覆寫，見下方「qmake 變數」）。
- 腳本固定帶 `CONFIG+=disable-wayland CONFIG+=disable-libdrm`，所以出貨的 AppImage 沒有 DrmRenderer，也沒有
  moonlight 自己的 Wayland 整合（見 [`rendering_paths.md`](rendering_paths.md) 的註 ❷）。
- linuxdeploy 呼叫帶 **`EXTRA_PLATFORM_PLUGINS=libqoffscreen.so`**（M2a 起，`build-appimage-native.sh` 與
  `build-appimage.sh` 都有）。經 SSH（沒有 Wayland／X11）執行 `--help`／`--version` 時，`main.cpp` 改用 offscreen QPA，
  不再落到 EGLFS 去做 KMS modeset；linuxdeploy-plugin-qt 預設只部署 `libqxcb.so`，少了這個外掛 AppImage 會找不到
  offscreen 平台而 abort。打包後確認 `usr/plugins/platforms/libqoffscreen.so` 存在。
- 有裝 `fonts-noto-cjk` 就會把 CJK 字型包進去，沒裝就用系統 fontconfig。

**Client AppImage 舊發行版容器測試**：建好 AppImage 後，用 `bash moonlight-qt/tests/portable_client/run_appimage_containers.sh [--timeout 秒] <AppImage 路徑>`
在乾淨的 Ubuntu 22.04／24.04／26.04、Debian 12／13、Fedora latest、Arch latest 容器同時驗證（七個預設映像，需 podman 或 docker；命令列最後可再指定映像）。
容器沒有 FUSE，腳本用 `--appimage-extract` 解到容器自己的暫存目錄，只安裝缺少且在白名單內的系統函式庫套件並記錄清單；再以一般使用者把 `--version`／`--help` 各跑兩次、以 `QT_QPA_PLATFORM=offscreen` 開主介面 10 秒，並檢查每個 ELF 的 ldd 沒有 `not found`、GLIBC／GLIBCXX 不超過 22.04 的 2.35／3.4.30、QML 沒有缺模組訊息。
離線邏輯（表格彙整、逾時、白名單、版號比較、套件對應）可用 `bash moonlight-qt/tests/portable_client/test_run_appimage_containers.sh` 與 `bash moonlight-qt/tests/portable_client/test_appimage_container_logic.sh` 在 Git Bash 跑（假的 podman，不需要容器）。

**Client `.deb`（`scripts/linux/build-client-deb.sh`）**：把上面的 AppImage 解開，裝到 `/opt/viplestream`，`/usr/bin/viplestream` 轉呼叫 AppRun。同一包還有 root 擁有的 `/usr/libexec/viplestream-client/self-update`，以及 `/usr/share/polkit-1/actions/app.viplestream.client.self-update.policy`（action `app.viplestream.client.self-update`，三種情境都是 `auth_admin_keep`，只允許那支 helper）。從 `/opt/viplestream/` 執行時，client 下載 `VipleStream-Client-X.Y.Z-linux-x64.deb`、核對 sha256，再以 `pkexec` 呼叫 helper。helper 再驗檔名、套件名 `viplestream-client`、架構 amd64，而且版號必須比已安裝的新。不把 polkit／pkexec 寫進 Depends（套件名隨發行版不同；機器上要已經有 pkexec）。

**Server（`linux_build.sh`）前置**：
- `third-party/inputtino`、`third-party/wlr-protocols` 兩個 submodule 沒有 vendor 進 repo，要依本 fork
  所基於的上游 Sunshine commit 鎖定的 SHA 另外 clone 到 `Sunshine/third-party/` 下（不要用 branch tip）。
- 系統沒有合用的 Boost 時，CMake 會用 FetchContent 自己建，不必手動裝。
- `.deb` 的 Depends 要維持擇一寫法 `libayatana-appindicator3-1 | libappindicator3-1`
  （`Sunshine/cmake/packaging/linux.cmake`）。兩者在 Ubuntu 26.04 互相 Conflicts，兩個都硬列會讓 apt
  判定套件無法安裝；host 的自我更新也要靠這個 `.deb` 裝得起來。
- **自我更新的 helper 與 polkit 政策（2.0.252 起）**：`Sunshine/cmake/packaging/linux.cmake` 把
  `src_assets/linux/misc/self-update-helper.sh` 裝成 `<prefix>/libexec/viplestream-server/self-update`，政策檔
  `packaging/linux/app.viplestream.server.self-update.policy.in` 產生後裝到 `<datadir>/polkit-1/actions/`
  （action `app.viplestream.server.self-update`，`exec.path` 指向 helper，一律 `auth_admin`）。helper 的路徑由
  `cmake/compile_definitions/linux.cmake` 編進 server（FreeBSD、AppImage、Flatpak 不定義，照舊用內嵌腳本）。
  prefix 不是 `/usr` 時 polkit 不認這個政策，pkexec 只會顯示預設的授權提示。建完可用 `dpkg -c` 確認兩個檔都在 `.deb` 裡。
- **metainfo 的截圖網址**：`app.viplestream.server.metainfo.xml` 原本沿用上游的截圖網址，失效後 `linux_build.sh` 的
  appstream 驗證步驟會失敗；2.0.252 起拿掉 `<screenshots>`。之後要加截圖時用自己可長期存取的網址。

**qmake 變數**（M2a 起；由建置腳本傳入，不要自己跑 qmake）。沒傳時一律用預設值，Windows 與 x64 AppImage 的行為和
以前相同：

| 變數 | 預設 | 用途／誰會傳 |
|---|---|---|
| `NCNN_PREFIX` | （已移除） | §NO-RIFE（2026-12-21）起不再使用 |
| `PICOQUIC_BUILD` | `Sunshine/third-party/picoquic/build` | `libpicoquic-core` 所在的 picoquic build 目錄（`DEFINES+=VIPLE_MPQUIC` 時才用）。Flatpak 傳沙箱內自建的目錄 |
| `PICOTLS_LIBDIR` | `$$PICOQUIC_BUILD/_deps/picotls-build` | picotls 靜態庫目錄。連結順序維持 openssl → core → minicrypto |
| `PICOQUIC_DIR` | `Sunshine/third-party/picoquic/picoquic` | picoquic 原始碼目錄，`moonlight-common-c.pro` 讀（include 路徑與 Windows 的 `wintimeofday.c`） |
| `VIPLE_DESKTOP_ID` | `viplestream` | desktop id。經 `QMAKE_SUBSTITUTES` 產生 `app/desktop_id.h`（gitignored，同 `version_string.h` 的做法），給 `setDesktopFileName` 與 SDL 的 Wayland app id。只允許單一個 `[A-Za-z0-9._-]+`，否則 `error()`。Flatpak 傳 app-id |
| `CONFIG+=openxr` | 不帶 | 連 OpenXR loader（pkg-config `openxr`）、定義 `HAVE_OPENXR`、編 `xr-probe` 的 A 段（`streaming/xr/xrprobe_instance.cpp`）。刻意 opt-in、不自動偵測，只有 `build-steamframe.sh` 帶；僅限 Linux（Windows 的 `--openxr` 留到 M3a） |
| `CONFIG+=disable-lto` | 不帶 | GCC／Clang 的 release 只拿掉 `-flto`，保留 `-O3`。只有 `build-steamframe.sh` 的 dev flavor 帶（qemu 下 LTO 連結不吃 ccache，會把增量建置拉長好幾倍） |

**其他注意事項**：
- 已入 git 的 `.sh` 受 `.gitattributes`（根目錄與 `Sunshine/` 都有 `*.sh text eol=lf`）保護，Windows 工作樹
  即使 `core.autocrlf=true`，checkout 出來也是 LF。會踩到 CRLF（`$'\r': command not found`）的是根目錄
  `scripts\` 裡不入 git 的本機 `.sh`（例如 `wsl_*.sh`），以及從 Windows 工作樹 rsync／cp 過去的其他文字檔
  （`.sh`、`.cmd` 以外的文字檔在 `autocrlf=true` 下會 checkout 成 CRLF）。在 Linux 機上直接
  `git clone`／`git pull` 就能避開。
- 長時間建置用 `nohup setsid … &` 背景跑再輪詢 log，避免 SSH 斷線把建置一起帶走。
- 產物用 scp 拉回 Windows 開發機的 `release\`，核對 sha256；測試產物不上雲，只有正式 release 才上 GitHub。
- **Linux arm64（Steam Frame client）**：見 §8。

### 7.1 Linux server 用 KMS 擷取時的部署（設定一次，換版不用再 `setcap`）

KMS 擷取要 `CAP_SYS_ADMIN`（`DRM_IOCTL` 檢查的是呼叫行程本身的權限）。開發與測試會常換二進位，做法是設定一次 system unit：

- **unit**：system unit（例如 `viplestream-server-kms.service`），`User=` 設成登入桌面的那位使用者，
  `AmbientCapabilities=CAP_SYS_ADMIN CAP_SYS_NICE`。`ExecStart` 指一支使用者可改的啟動腳本，腳本再 `exec` 一個指向
  「目前版本」的 symlink。`sunshine.conf` 設 `capture = kms`，`output_name` 填 KMS 的螢幕索引（啟動 log 會列出每個
  connector；多張顯示卡時索引和桌面環境的順序不一定相同，以 log 為準）。
- **換版**：新二進位放進依版號命名的目錄，symlink 改指它，再 `systemctl restart` 那個 unit。不用 sudo、不用 `setcap`。
  polkit 規則只允許那位使用者對這一個 unit 做 start／stop／restart。
- **確認**：啟動 log 有 `[VIPLE-CAP] drm broker started … CapPrm=0000000000200000` 與 `Screencasting with KMS`。
  2.1.197 起 `CAP_SYS_ADMIN` 只在 server 開頭 fork 出來的小行程 `viple-drm` 裡：server 每一條執行緒
  （`/proc/<pid>/task/*/status`）的 `CapPrm` 是 `0x800000`、`CapAmb` 是 0，`viple-drm` 的 `CapPrm` 是 `0x200000`。
- **不採用的做法與原因**：每次換檔 `setcap`（權限綁 inode，換檔就沒了）；user unit 的 `AmbientCapabilities`（systemd 不允許）；
  世界可執行的特權 launcher（誰執行誰就有權限）；套件管理員的 hook（測試用的二進位不是套件）；只傳 DRM fd 的 helper（權限檢查
  在呼叫行程，不夠；`viple-drm` 是連讀 framebuffer 與匯出都在小行程裡做，交回來的是 dma-buf）。

## 8. Steam Frame client（Linux arm64 Flatpak）

2.0 的 Steam Frame client 是 moonlight-qt 的原生 Linux arm64 版，以 Flatpak 打包，app-id
`io.github.finaltwinsen.VipleStream`。用已入 git 的腳本建置：2026-11-03 起 release 在 **aarch64 原生機（樹莓派 5，Ubuntu 26.04）**上建（約 10 分鐘），x64 建置機也可以，aarch64 靠 qemu-user（慢很多）：

```bash
bash moonlight-qt/scripts/build-steamframe.sh --arch aarch64 --check              # 缺什麼、怎麼裝（不會自動裝）
bash moonlight-qt/scripts/build-steamframe.sh --arch x86_64 --flavor dev --smoke  # 開發用
bash moonlight-qt/scripts/build-steamframe.sh --arch aarch64 --flavor release     # release 的第六件
```

| 產物 | 腳本（在 git 裡） | 輸出 | 上 release 的檔名 |
|---|---|---|---|
| Client Flatpak（arm64） | `moonlight-qt/scripts/build-steamframe.sh --arch aarch64 --flavor release` | `~/viple-steamframe/out/VipleStream-Client-X.Y.Z-linux-arm64.flatpak`（附 `.sha256`；`--work` 可改工作目錄） | 同左（2.0.0 起必備） |
| Steam Frame `.run` | 同腳本在 bundle 之後呼叫 `steamframe/make-frame-run.sh` | `…/VipleStream-SteamFrame-X.Y.Z-linux-arm64.run` | 同左 |
| Steam Frame 安裝腳本 | 同腳本複製 `install-steamframe.sh` | `…/VipleStream-SteamFrame-X.Y.Z-linux-arm64-install.sh` | 同左 |

- **完整說明在 [`steam_frame_client.md`](steam_frame_client.md)**：builder 前置（flatpak、flatpak-builder、
  qemu-user-binfmt、兩種 arch 的 KDE 6.11 runtime）、dev 與 release 的差異、結束碼、原始碼同步、G-BUILD 量法、
  smoke test、探測動作。
- 一律透過這支腳本，不要手動跑 `flatpak-builder`：viplestream 模組的來源（`viplestream-source.json`）由腳本產生。
  腳本也不安裝任何東西，缺什麼就印出確切指令並以 2 結束。
- 版號同 §7：不在 builder 上 bump。release flavor 要求 `version.txt` 等於 `version.json`，而且 `moonlight-qt/` 與
  picoquic 沒有未 commit 的改動；還沒 push 時用 `git bundle` 把 commit 帶到 builder，SHA 才會完全一致。
- 長建置用 `nohup setsid … & disown` 再輪詢；不要包 `systemd-inhibit`（經 SSH 會被 polkit 擋下）。
- x86_64 Flatpak 只給開發用（S1、PoC-F-pre），腳本拒絕 `--arch x86_64 --flavor release`。

## 9. 為什麼要這麼死守 script？

歷史教訓（別問為什麼這些都發生過）：
- 手動 `nmake` 過 → 版號 drift，release zip 裡是 1.2.5 但 Settings 顯示 1.2.3
- 忘了 windeployqt → exe 跑起來噴 `qt6core.dll not found`
- 新 shader 沒加到打包清單 → 使用者裝了新版但補幀靜默失效
- Android 版號沒 bump → Play Store 拒絕 upload（versionCode 重複）
- 手動改 CMakeLists.txt 版號 → 忘了同步 moonlight-qt/version.txt，兩邊對不上

Script 把這些踩過的雷都 encode 起來。走 script 就不會再踩第二次。

## 10. 程式碼簽章（預留）

Windows 發行檔目前**預設不簽**。`SIGN_MODE` 留空或根本沒有這行時，`build_sunshine.cmd` 與 client 打包只各多印 `[SIGN] skipped (SIGN_MODE not set)`，zip 與安裝程式的內容與以前相同。每個套件有兩個掛點（內層檔、外層 setup），所以完整跑完會看到這一行兩次。

設定寫在 `build-config.local.cmd`。範本的四行在 `build-config.template.cmd` 末尾。§1.2 的路徑範例沒有這四行；沒複製進去就等於不簽。要開簽時才把那四行抄進 local.cmd。私鑰、PFX、權杖 PIN、雲端簽章密碼不要寫進設定檔，也不要放進 repo。

| 變數 | 意義 |
|---|---|
| `SIGN_MODE` | 空 = 不簽。已實作的值只有 `signtool-thumb`。`signtool-cert` 與 `signpath` 只是預留名稱，填了會報錯結束，不會默默當成不簽。 |
| `SIGN_THUMBPRINT` | `signtool-thumb` 用的憑證指紋（40 個十六進位字元、不要空白）。憑證要已在「目前使用者」的個人存放區或智慧卡。不是私鑰路徑。 |
| `SIGN_TIMESTAMP_URL` | RFC 3161 時間戳。範本預設 `http://time.certum.pl`。時間戳失敗會讓該次建置失敗，不會改簽成沒有時間戳。 |
| `SIGNTOOL` | 空 = 自動找 Windows SDK 的 `x64\signtool.exe`。要指定時填完整路徑。 |

`build_moonlight.cmd` 在讀 local.cmd 之前會 `chcp 65001`（`build_sunshine.cmd` 原本就會），這樣範本裡的繁中註解複製進 local.cmd 之後不會被系統字碼頁拆開。`vcvars64.bat` 會改掉部分變數（例如 `VCPKG_ROOT`），client 建置在 vcvars 之後會重讀 local.cmd，寫在裡面的簽章設定會跟著回來。

### 簽章順序

簽完不能再 strip、再改資源、再對同一個檔重壓。順序固定是：

1. **內層 PE。** Server：`[3b/4]` 把要發行的 exe `strip --strip-debug` 之後、打 zip 之前，對 `temp\sunshine` 呼叫 `build-tools\sign_artifacts.cmd`。`-debug.zip` 裝的是剝之前的複本，不簽、也不發行。Client：`build_moonlight_package.cmd` 在 windeployqt 與第三方 DLL 都進 `temp\moonlight` 之後、`[pkg 5/5]` 打 zip 之前呼叫同一支腳本。
2. **zip。** 打進 zip 的是已經簽過的內層檔。zip 本身沒有 Authenticode。
3. **NSIS。** 用同一批已簽的暫存檔做出安裝程式。兩支安裝程式共用 `Sunshine/src_assets/windows/installer/own-files.nsh`：建置時由暫存目錄
   產生檔案清單，解除安裝只刪清單上的檔案（安裝目錄的 `viple_files.txt`，自動更新也會補）。
4. **外層 setup。** `makensis` 成功後，再對 setup exe 呼叫一次簽章腳本。Server 檔名是 `VipleStream-Server-<版號>-windows-x64-setup.exe`，client 是 `VipleStream-Client-<版號>-windows-x64-setup.exe`。

zip 裡的 exe 也要簽。使用者從 zip 解出來執行時，檔案仍帶著 Mark of the Web，SmartScreen 檢查的是那個 exe，不是 zip。安裝程式執行後，Defender 與 Smart App Control 還會看解出來的 exe，所以內層與外層都要簽。

白名單只含我們自己的檔名（`VipleStream.exe`、`AntiHooking.dll`、`viplestream-server.exe`、`viplestream-svc.exe`、`dxgi-info.exe`、`audio-info.exe`、`viple-splash.exe`、`viple-fs-picker.exe`、`driver_viplestream.dll`、`viple_openxr.dll`、`VkLayer_viple_dualgpu.dll`，以及上面兩個 setup）。`vigembus_installer.exe` 維持上游簽章，不重簽。`VipleSCHid_Driver.dll` 與 `.cat` 仍由 `Build-ScHidDriver.ps1` 自簽，不進這份白名單。OpenComposite（`vrclient_x64.dll`）、DXVK（`d3d11.dll`／`dxgi.dll`）、Qt、FFmpeg、SDL 與其餘第三方 DLL 也不簽。

`signtool` 的參數是 `sign /fd SHA256 /sha1 <指紋> /tr <時間戳 URL> /td SHA256`。不帶 `/sm`。

### 要啟用時

作者先取得一張公開信任的程式碼簽章憑證，裝進目前使用者的憑證存放區，把 `SIGN_MODE` 設成 `signtool-thumb` 並填上指紋，再跑原本的 `build_sunshine.cmd` / `build_moonlight.cmd`。憑證怎麼選見 `temp/agents/1130/H_codesign_report.md` 的選項（SignPath Foundation、Azure Artifact Signing、Certum 這類傳統碼簽章）。這份建置文件不記錄個人身分，也不代替作者做決定。
