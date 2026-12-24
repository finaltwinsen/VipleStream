# §LINUX-PORTABLE 通用 Linux server 安裝包（設計）

2026-11-27 起草。狀態（2026-12-24）：P0～P2 已實作（Ubuntu 22.04 可攜建置、`install.sh`、一部分容器矩陣）。可攜版托盤改為執行期 dlopen，不再把 `SUNSHINE_TRAY` 設成 0。P3 自我更新的程式與這次指定的容器測試已做（`ubuntu:22.04` 系統模式與使用者模式、`fedora:latest`、`archlinux:latest`，以及 `ubuntu:26.04` 的舊 `.deb` → 新 `.deb`）。P4 的薄殼 `.deb` 建置腳本 `Sunshine/scripts/linux/build-portable-deb.sh`、非 root 測試，以及在各舊發行版容器實際安裝的測試腳本已做（見 §6、§8.1；四個系統全過），P4 其餘發佈整合、P5 還沒做。可攜版尚未發佈、不可下載。設計 §9 的完成條件（§8.1 全矩陣，以及 CachyOS、linux-builder 實機各升一版）還沒達到。其餘設計條文維持原樣。待辦在 `docs/TODO.md` 的「Linux 可攜安裝」。

## 1. 為什麼要做

現在的 Linux server 只有 `VipleStream-Server-X.Y.Z-linux-x64.deb`，在 Ubuntu 26.04 容器裡建：

- **glibc 太新**：連結到 glibc 2.43，Ubuntu 24.04、Debian 12、Linux Mint 22、Fedora 的舊版都跑不起來，不只 Arch 系。
- **只有 Debian 系能裝**：Depends 用的是 Ubuntu 的套件名稱與 soname（`libboost-*1.xx`、`libminiupnpc17`、`libicu74`……）。
  CachyOS、Fedora、openSUSE、SteamOS、Bazzite 都裝不了，自我更新（`dpkg`／`apt-get`）也走不通。
- **上游的 AppImage 不能當替代品**：`kmsgrab.cpp` 寫明 AppImage／Flatpak 不支援 KMS 擷取
  （AppImage 每次執行掛載的路徑都不同，`setcap` 加不上去）。沒接螢幕的 GNOME／Wayland 主機一定要用 KMS。

目標：**一份**安裝包，讓主流桌面發行版與幾個玩 Steam 效果最好的發行版都能裝，自我更新不必分發行版處理。

## 2. 支援範圍

以 glibc 2.35 為下限（見 §4.1）。

| 類別 | 發行版 | 備註 |
|---|---|---|
| 主流桌面 | Ubuntu 22.04／24.04／26.04 LTS、Linux Mint 21／22、Pop!_OS 22.04／24.04 | Debian 系，仍可另外用 `.deb` 薄殼（§6） |
| 主流桌面 | Debian 12／13 | |
| 主流桌面 | Fedora Workstation（目前兩個在維護的版本） | |
| 主流桌面 | openSUSE Tumbleweed、Arch Linux | |
| 遊戲向 | **SteamOS 3**（Steam Deck 與桌機版） | 唯讀根目錄；`/etc`、`/home`、`/var` 可寫 |
| 遊戲向 | **Bazzite**（Fedora Atomic） | 唯讀 `/usr`；`/opt`→`/var/opt` 可寫；上游 postinst 遇到 rpm-ostree 會跳過 setcap，這裡要改 |
| 遊戲向 | **CachyOS**、**Nobara** | 滾動更新／Fedora 衍生 |
| 不支援 | glibc < 2.35（Debian 11、Ubuntu 20.04、RHEL 8 系）、非 x86-64、musl（Alpine） | 安裝腳本偵測到就直接拒絕並說明原因 |

## 3. 產物與目錄結構

規劃的 asset（**尚未發佈，不可下載**）：`VipleStream-Server-X.Y.Z-linux-x64.tar.zst`（另附同名 `.sha256`；GitHub asset digest 照常驗）。

```
viplestream-server/
  bin/viplestream-server          ← 主程式（大部分相依靜態連結，見 §4.2）
  lib/                            ← 不能靜態連結、又不屬於系統的少數函式庫（目標是空的）
  share/viplestream-server/       ← assets（Web UI、shaders、udev 規則、systemd unit 範本）
  install.sh                      ← 安裝、升級、移除（§5）
  VERSION                         ← 版號與 build id
  MANIFEST.sha256                 ← 每個檔案的 sha256，安裝與自我更新都會核對
```

- 資源路徑改成**執行期依執行檔位置推算**：`/proc/self/exe` → `../share/viplestream-server`。
  現在 Linux 的 `SUNSHINE_ASSETS_DIR` 在編譯時寫死成絕對路徑（AppImage 那條是相對於工作目錄的 `./usr/...`，
  兩種都不能用），所以要在 `common.cmake`／`linux.cmake` 加 `SUNSHINE_BUILD_PORTABLE`。
- 安裝位置：
  - 系統模式：`/opt/viplestream-server/<版號>/`，加上 `current` 符號連結；
  - Atomic／SteamOS：`/var/opt`，或 `~/.local/opt`（§5.2）。
  - 一版一個目錄，換版只切 `current`，失敗就切回去。

## 4. 建置

### 4.1 建置基準
- 在 CachyOS 上用 **Ubuntu 22.04 podman 容器**建（glibc 2.35）。理由：現有 `linux_build.sh`、`scripts/cachy_ctr/` 都是 apt 系，
  改動最少；22.04 涵蓋 §2 全部目標（SteamOS 3.6+ 是 glibc 2.39 以上、Debian 12 是 2.36）。
- 新版編譯器裝 `ubuntu-toolchain-r/test` 的 gcc-14，libstdc++、libgcc **靜態連結**（`-static-libstdc++ -static-libgcc`）。
- 備案：22.04 湊不齊相依的話改用 AlmaLinux 9 + gcc-toolset-14（glibc 2.34，manylinux_2_34 同一套做法），在 P0 決定。
- **x86-64 基準指令集維持 v1**（不要 `-march=x86-64-v3`），老 CPU 才跑得動。
- **乾淨容器**：Ubuntu 22.04 映像沒有 `gpg-agent`，加入 `ubuntu-toolchain-r/test` PPA 前要先裝；apt 清單要有 `libva-dev`（雲端用 `scripts/linux/build-portable.sh` 自己拉的套件，見 `48282d0f`）。
- **VR 與影片轉檔元件**（`f3d6e64f`；2.1.205）：`build-portable.sh` 另外建 `viple-ffmpeg`（`tools/media_ffmpeg`），VR runtime／雙顯卡 layer／PTX 轉換用 `clang-18`（從 apt.llvm.org 安裝，先核對金鑰指紋）、OpenXR headers（固定 commit `858912260ca616f4c23f7fb61c89228c353eb124`，OpenXR-SDK release-1.1.47）與 `third-party/build-deps` 的 Vulkan headers。`libviple_openxr.so`、`libVkLayer_viple_dualgpu.so`、`vr_bgra_to_nv12.ptx`、`viple-ffmpeg` 少任何一個就讓建置失敗，不再默默產出缺功能的包。

### 4.2 哪些靜態連結、哪些用系統的

**有 file capability 時，glibc 會忽略 RUNPATH 裡的 `$ORIGIN` 與 `LD_LIBRARY_PATH`（AT_SECURE）**。
主程式要 `setcap cap_sys_admin` 才能做 KMS 擷取，所以不能靠「`lib/` 加 `$ORIGIN`」帶函式庫，只能靜態連結。

| 處理方式 | 函式庫 |
|---|---|
| 靜態連結 | boost（filesystem、locale、log、program_options）、openssl、curl（以及它的 nghttp2、zlib）、miniupnpc、opus、libevdev、numa、libcap、FFmpeg（本來就是靜態） |
| 用系統的（dlopen 或一般動態連結，ABI 長期穩定、而且跟驅動或常駐服務綁在一起） | glibc、libdrm、libgbm、EGL／GL、libva（以及 VA 驅動）、Vulkan loader、NVIDIA 的 cuda／nvenc（FFmpeg 本來就 dlopen）、libpulse／PipeWire、libwayland-client、libX11／xcb 系列 |
| 改成 dlopen、找不到就跳過該功能 | libayatana-appindicator／libappindicator（托盤）、libnotify（通知）。現在是直接連結，少一個就整支啟動不了 |

- boost.locale 改用 iconv 後端、不連 ICU（ICU 靜態連結要多帶約 30 MB 資料）。P0 先確認專案沒有用到需要 ICU 的功能。
- 新增 `scripts/linux/check-portable-deps.sh`：對產物跑 `readelf -d`，NEEDED 只要不在上表「用系統的」允許清單裡就讓建置失敗，
  另外檢查 GLIBC 符號版本的最大值 ≤ 2.35。

### 4.3 執行期要補的差異
- **CA 憑證路徑**：靜態 curl 的預設 CA 路徑是建置機的。啟動時依序找
  `/etc/ssl/certs/ca-certificates.crt`（Debian／Arch）、`/etc/pki/tls/certs/ca-bundle.crt`（Fedora）、
  `/etc/ssl/ca-bundle.pem`（openSUSE）、`/etc/ssl/cert.pem`，設進 `CURLOPT_CAINFO`。self_update 與 logdrop 共用同一個函式。
- **KMS 錯誤訊息**：`SUNSHINE_BUILD_PORTABLE` 不走「AppImage 與 Flatpak 不支援 KMS」那條。拿不到 handle 時改成提示「重新執行 `install.sh` 補 setcap」。

## 5. install.sh

用 POSIX sh 寫，不依賴 bash 以外的工具（SteamOS 預設沒有 `zstd` 以外的解壓縮工具也能用）。

### 5.1 子命令
- `install.sh [--system|--user]`（預設自動判斷）：
  1. 檢查 glibc 版本、架構、systemd；
  2. 核對 `MANIFEST.sha256`；
  3. 複製到版號目錄並切換 `current`；
  4. 建 `/usr/local/bin/viplestream-server` 符號連結，`/usr` 唯讀時改在 `~/.local/bin`；
  5. 在**實體檔案**上 `setcap cap_sys_admin,cap_sys_nice+p`；
  6. 裝 udev 規則到 `/etc/udev/rules.d/60-viplestream.rules`，裝 `/etc/modules-load.d/`（uinput、uhid），然後 reload 並 trigger；
  7. 裝 systemd 使用者 unit 到 `~/.config/systemd/user/`，再 enable，加上 `loginctl enable-linger`（跟現在 `.deb` 的 postinst 行為一樣）；
  8. 裝 desktop 檔與圖示（`~/.local/share/applications`）。
- `install.sh --uninstall [--purge]`：移除上面裝的東西；`--purge` 才刪設定（`~/.config/sunshine`）。
- `install.sh --check`：只做檢查不改任何東西，印出缺什麼。驗證矩陣與使用者回報都用它。
- 從 `.deb` 版遷移：偵測到 dpkg 裝的 `viplestream-server` 就先停服務、`apt remove`（**保留設定**），再裝可攜版。設定目錄不變。

### 5.2 不可變（immutable）系統
- 偵測方式：`/usr` 不可寫、`rpm-ostree` 存在，或 `/etc/os-release` 的 `ID=steamos`。
- 安裝位置：Bazzite 用 `/var/opt/viplestream-server`；SteamOS 用 `~/.local/opt/viplestream-server`（系統更新會清掉 `/var/opt` 以外的根目錄改動）。
- SteamOS 需要使用者先 `passwd` 設密碼才有 sudo。install.sh 偵測到沒有密碼時，印出步驟後停下，不嘗試繞過。
- SteamOS 系統更新會保留 `/etc` 的改動，但每次系統更新後仍要跑 `install.sh --check`。udev 規則或 setcap 不見時，server 啟動會發出「請重新執行 install.sh」通知。

## 6. 和現有 `.deb` 的關係
- 正式 `.deb`（`VipleStream-Server-X.Y.Z-linux-x64.deb`，套件名 `viplestream-server`）保留：舊版 server 的自我更新只認 `-linux-x64.deb`，拿掉會讓已安裝的人斷在舊版。
- 真的舊發行版要用的薄殼 `.deb` 由 `Sunshine/scripts/linux/build-portable-deb.sh` 從同一份可攜目錄（或它的壓縮檔）產生，內容裝到 `/opt/viplestream-server/<版號>`，做法跟 client 的 `.deb` 包 AppImage 一樣。**套件名與檔名刻意跟正式 `.deb` 不同**：套件名 `viplestream-server-portable`，檔名 `VipleStream-Server-<版號>-linux-x64-portable.deb`，控制檔寫 `Conflicts: viplestream-server`，與正式 `.deb` 互斥。正式自我更新靠固定檔名選資產（`docs/building.md` §3.1、`self_update.h` 的 `choose_linux_server_asset_name`／`parse_server_package_version`；`is_stale_server_package` 也只認三種正規後綴），這個 `-portable.deb` 不會被選成正式資產或解析成正式版號。
- 安裝、升級、移除都沿用同一份 `install.sh`，不複製第二份：`postinst` 呼叫 `install.sh --system --from-package`（只做 setcap、udev、modules-load、systemd 使用者 unit、linger 與 `current` 切換）；`prerm remove` 呼叫 `install.sh --system --uninstall`，不帶清除設定的選項，升級（`upgrade`／`deconfigure`）不呼叫，交給新版 `postinst` 切 `current`。套件不含也不覆寫使用者的設定與配對資料（`~/.config/sunshine`）；setcap、udev、服務檔的處理跟可攜版一致。從這個薄殼版執行時，執行檔位於 `/opt/viplestream-server/<版號>/`，自我更新依 §7 走可攜 `.tar.zst` 路徑，不再抓正式 `.deb`。
- Depends 只留 `libc6 (>= 2.35)` 與系統圖形、音訊函式庫（t64 過渡期用 `libasound2t64 | libasound2`、`libglib2.0-0t64 | libglib2.0-0`），已補上 `libva-x11-2`（FFmpeg 的 VAAPI X11 需要）與 `libxcb-shm0`（x11grab 執行期 `dlopen`，`2beb7400`），不列已靜態連結的 boost、curl、openssl、miniupnpc、opus、libevdev、numa、libcap 或托盤／通知套件。
- 建置腳本輸入接受可攜目錄或 `.tar.zst`（另接受 `.tar.gz`／`.tar.xz`／`.tar` 方便測試），先核對 `MANIFEST.sha256`。有 `dpkg-deb` 時用 `dpkg-deb --root-owner-group -Zgzip` 建包，沒有時用 tar＋gzip 與 ar 格式自己組；不需要 root、不連網。
- **驗證狀態**：非 root 的建包測試（`Sunshine/tests/portable/test_portable_deb.sh`）用假的可攜目錄測過建包、相依清單與維護腳本；`run_deb_containers.sh`／`test_portable_deb_container.sh`（`5c1e7a0a`）會在 Ubuntu 22.04／24.04／26.04、Debian 12 的乾淨容器以 `apt-get` 實際安裝、升級、降版、重裝、移除與清除薄殼 `.deb`，流程本身也有假 podman 測試（`test_run_deb_containers.sh`）。四個系統各 90 項全過（2026-12-24，含升級、降版、重裝、與正式套件互斥、移除後保留設定）。**還沒在真機舊發行版安裝並串流過**，容器裡沒有 systemd 與顯示卡，服務啟動與編碼都沒驗到。詳見 §8.1。
- Arch／Fedora 不另出原生套件（會多兩套建置與相依名稱）。需要時再用 nfpm 從同一個目錄產 `.rpm`、`.pkg.tar.zst`，不重新編譯。
- 上游留下的 `packaging/linux/Arch/PKGBUILD`、`copr/`、`flatpak/`、`AppImage/` 不再維護，P4 時標註或移除。

## 7. 自我更新

實作狀態（2026-11-29）：可攜安裝依執行檔所在的安裝根選 `VipleStream-Server-<版號>-linux-x64.tar.zst`，dpkg 安裝仍只選 `.deb`，兩邊不互相回退。換版步驟在 `packaging/linux/portable/layout-common.sh`，`install.sh` 與 `self-update-helper.sh` 共用；不執行套件裡的腳本。polkit 仍是 `auth_admin`。容器結果。

- 資產選擇（`self_update.cpp` 的 `asset_name()`）：執行檔位於 `/opt|/var/opt|~/.local/opt/viplestream-server/<版號>/` → 抓 `.tar.zst`；
  dpkg 裝的 → 照舊抓 `.deb`（薄殼版本之後也會走可攜路徑）。
- 流程：
  1. 下載；
  2. 用 GitHub asset digest 驗 sha256；
  3. 解到 `<安裝根>/<新版號>.partial`，核對 `MANIFEST.sha256`；
  4. 交給 root 端的 helper 完成換版。
- 換版要 root（setcap，以及 `/opt` 的寫入權限）。沿用現有 helper（`libexec/viplestream-server/self-update`）與 polkit 政策檔，helper 多一個可攜模式：
  1. 驗 MANIFEST；
  2. 搬到版號目錄；
  3. setcap；
  4. 切 `current`；
  5. 啟動失敗就切回舊版。2.1.193 起使用者模式由 `systemd-run --user --scope` 在 server 的單元外執行，重啟後要從本機 `/serverinfo`
     讀到新版號才算成功，沒做到就切回舊版、重啟，並且不再自動裝同一版。系統安裝由 server 自己重啟，只有切換前的試跑。
- **安全限制照舊**（polkit 政策檔檔頭，2026-11-20 審查 F1／F3）：不加 sudoers NOPASSWD，也不放寬 auth_admin。
  背景自動更新沒有免密碼 sudo 時停在「待安裝」，跟現在一樣。可攜模式不執行套件裡的腳本，只搬檔案和 setcap，
  比 `.deb` 安全。之後若要做無人值守，前提是 helper 先在 root 那一側驗簽章（另立項目，不在這次範圍）。
- 使用者模式（`~/.local/opt`）搬檔案不需要 root。沒有 setcap 時 KMS 不能用，其他擷取方式（PipeWire portal、wlroots、X11）照常。
- **2026-12-05 起，root 端的 helper 只對「從執行檔一路到 `/` 每一層都是 root 擁有、別人不可寫」的執行檔做 setcap**
  （`layout-common.sh` 的 `viple_root_owned_chain`）。使用者模式的樹整棵是使用者的，他可以在檢查之後換掉執行檔，
  換上去的程式就會拿到 `CAP_SYS_ADMIN`，所以 `--portable-setcap` 對它只印原因、不設。使用者模式自我更新後要 KMS，
  重新執行新版目錄裡的 `install.sh`（由使用者自己輸入 sudo 密碼），或改用系統安裝。
  同一天起 helper 以 root 換版時：安裝根不是 root 擁有就拒絕（請那個使用者自己換版）；解出來的樹一律改成 root 擁有、別人不可寫
  （以前照壓縮檔裡建置機的 uid）；啟動探測失敗、或切換後服務重啟失敗的樹改名成 `<版號>.failed`（只留一份），同一版可以再試；
  同版重裝成功後不再留下 `.<版號>.backup.<pid>`。
- `install.sh` 以 root 執行（`sudo ./install.sh`、`--for-user`、`.deb` 的 postinst）時，家目錄裡的檔案一律以那個使用者的身分建立，
  不再由 root 寫完再 chown。舊版用 sudo 做使用者模式安裝會留下 root 擁有的 `~/.local/opt/viplestream-server`：
  新版遇到會停下並請管理員移除（`sudo ./install.sh --user --uninstall` 可以清掉）。舊版在全新的家目錄還會把上層的
  `~/.local`、`~/.local/opt` 建成 root 擁有：使用者自己 `sudo ./install.sh --user` 時會把這兩個目錄本身還給他
  （不遞迴、不跟符號連結；`--for-user` 替別人裝時不修）。
- 工具檢查不看 `--version` 的 GNU 字樣，改成實際執行 `sha256sum -c --quiet`、`mv -T`、`cp -a`、`readlink -f`
  （Ubuntu 26.04 的 `sha256sum` 是 uutils）。容器測試在 `Sunshine/tests/portable/`。

## 8. 驗證

### 8.1 容器矩陣（CachyOS 上的 podman，可以全自動）
薄殼 `.deb` 的實際容器安裝用 `Sunshine/tests/portable/run_deb_containers.sh <deb 或目錄>`：預設 Ubuntu 22.04／24.04／26.04、Debian 12，一個映像一個容器並行，各自 log／逾時；容器內由 `test_portable_deb_container.sh` 跑相依、目錄與 `current`、擁有者與權限、setcap、`--version`、ldd、升級／降版／重裝、與正式套件的 `Conflicts`、`remove`／`purge` 保留設定且清掉 udev 與 unit、缺少相依時的錯誤。腳本流程用假 podman 測（`test_run_deb_containers.sh`），實際結果：四個系統各 90 項全過（2026-12-24，含升級、降版、重裝、與正式套件互斥、移除後保留設定）。設計上的完整矩陣：
每個映像都跑：
1. `install.sh --check`；
2. `install.sh --system`，容器裡沒有 systemd，unit 只驗檔案；
3. `viplestream-server --version`；
4. 起 server（沒有擷取來源），確認 `https://localhost:47990` 回應；
5. 從上一版的可攜包自我更新到新版；
6. `--uninstall`。

| 映像 | 代表 |
|---|---|
| `ubuntu:22.04`、`ubuntu:24.04`、`ubuntu:26.04` | Ubuntu LTS、Pop!_OS（同基底） |
| `linuxmintd/mint22-amd64` | Linux Mint |
| `debian:12`、`debian:13` | Debian |
| `fedora:<目前兩版>` | Fedora、Nobara（同基底） |
| `opensuse/tumbleweed` | openSUSE |
| `archlinux:latest`、CachyOS 官方映像 | Arch、CachyOS |
| `ghcr.io/ublue-os/bazzite`（當一般容器跑，只驗函式庫與 glibc） | Bazzite |
| `debian:11` | **預期失敗**：確認 `--check` 正確拒絕 |

SteamOS 沒有官方容器映像，容器只能拿 Arch 當替身；真正的驗證在 §8.2。

### 8.2 實機（擷取、編碼、輸入、開機自動啟動）
| 機器 | 系統 | 驗什麼 |
|---|---|---|
| CachyOS 桌機 | CachyOS（NVIDIA） | NVENC、KMS／KDE Wayland 擷取、輸入、開機自動啟動、從現有原生版遷移 |
| linux-builder 筆電 | Ubuntu 26.04 GNOME（AMD Vega） | VAAPI、沒接螢幕時的 KMS、從 `.deb` 版遷移到可攜版 |
| （待安排）Steam Deck 或裝 SteamOS／Bazzite 的實機 | SteamOS 3、Bazzite | 唯讀系統的安裝位置、系統更新後 udev／setcap 是否還在、Game Mode（gamescope）下的擷取 |

- 每台都要用 client 實際串流 REMNANT（遵循「串流驗測要確認真的連上」）：看 host 的 CLIENT CONNECTED，以及 client 的影像紀錄。
- SteamOS／Bazzite 的實機目前沒有。P5 前要跟使用者確認：要不要在 linux-builder 另外開機進其中一個系統，或改用 VM（VM 的 GPU 擷取不具代表性，只能驗安裝）。

### 8.3 自動更新閘門
`scripts/release/update_e2e.sh` 的 `test_linux_server` 從單一 Ubuntu 26.04 容器改成跑 §8.1 的矩陣：
- pre：用本機的新可攜包；
- post：走 GitHub。
- 另外保留一項「舊 `.deb` 版 → 新 `.deb` 薄殼」，確認已安裝的使用者能升上來。

## 9. 分期

| 期 | 內容 | 完成條件 |
|---|---|---|
| P0 探路 | 22.04 容器建得出來；列出靜態連結做不到的函式庫；決定 22.04 或 AlmaLinux 9 | `check-portable-deps.sh` 在一個手動建出的產物上通過 |
| P1 建置 | `SUNSHINE_BUILD_PORTABLE`、執行期資源路徑、托盤／通知改 dlopen、CA 路徑、`scripts/cachy_ctr/` 加 `build portable` | 產物在 §8.1 全部映像上 `--version` 與 Web UI 都通過 |
| P2 安裝 | `install.sh`（系統、使用者、不可變系統、移除、`--check`、從 `.deb` 遷移） | §8.1 安裝與移除全部通過；CachyOS 實機能串流 |
| P3 自我更新 | `asset_name()` 分流、helper 可攜模式、失敗回滾 | §8.1 自我更新全部通過；CachyOS、linux-builder 實機各升一版 |
| P4 發佈整合 | `.deb` 改薄殼；release 必備 asset 表、`docs/building.md`、README 安裝段落；`update_e2e.sh` 改矩陣 | 一次完整 release 演練（不發佈）＋閘門 PASS |
| P5 遊戲向實機 | SteamOS／Bazzite 實機驗證 | §8.2 第三列通過 |

## 10. 相關但不在這次範圍
- **Linux client 有同樣的 glibc 問題**：AppImage 也是在 Ubuntu 26.04 建的。P0 確定基準之後，client 改到同一個容器基準是獨立的項目。
- 無人值守的 root 端簽章驗證（§7）。
- arm64 Linux server。
