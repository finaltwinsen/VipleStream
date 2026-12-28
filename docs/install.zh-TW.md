# VipleStream — 安裝

[English](install.md) · **繁體中文**

[VipleStream README](../README.zh-TW.md) 的一部分。哪個檔案裝在哪台機器、各平台的一般安裝方式，以及手動安裝。

## 元件

| 元件 | 取代 | 平台 | 下載這個 | 安裝位置 |
|---|---|---|---|---|
| **VipleStream-Server** | Sunshine | Windows x64 | `VipleStream-Server-X.Y.Z-windows-x64-setup.exe` | `C:\Program Files\VipleStream-Server\`（服務 `VipleStreamServer`） |
| | | Linux x64（Ubuntu 26.04） | `VipleStream-Server-X.Y.Z-linux-x64.deb` | `/usr/bin/viplestream-server`（systemd 使用者服務） |
| **VipleStream**（電腦版用戶端） | Moonlight-Qt | Windows x64 | `VipleStream-Client-X.Y.Z-windows-x64-setup.exe` | `C:\Program Files\VipleStream\` |
| | | Linux x64（Ubuntu 26.04 以上） | `VipleStream-Client-X.Y.Z-linux-x64.deb` | `/opt/viplestream` |
| **VipleStream Android** | Moonlight-Android | Android 8 以上 | `VipleStream-Android-X.Y.Z-android-arm.apk`（`com.piinsta`） | 側載 |
| **VipleStream for Steam Frame** | — | Steam Frame（Linux arm64） | `VipleStream-SteamFrame-X.Y.Z-linux-arm64.run` | 個人 Flatpak |
| **viplestream-relay** | — | 任何系統，Python 3.7 以上 | `tools/viplestream-relay/relay_server.py`（只有原始碼） | 一台常開的機器 |

每一列都是[最新 release](https://github.com/finaltwinsen/VipleStream/releases/latest) 裡的**一個檔案**。release 頁面上另外還有免安裝版與拆開的元件（`.zip`、`.AppImage`、`.flatpak`、Steam Frame 安裝腳本、Windows 驅動程式，以及列出校驗碼的 `VipleStream-X.Y.Z-SHA256SUMS.txt`）：自動更新會用到它們，想手動安裝也可以用，見[手動安裝](#manual-zh)。

2.1.1 起，每次發佈只附上表的檔名。還停在 v2.0.338 或更早的已安裝程式只會找舊的短檔名，沒辦法自動更新到這些版本：請手動安裝一次目前的版本蓋過去，之後就能照常自動更新。

通訊協定（`_nvstream._tcp` mDNS、`/serverinfo`、`/launch`、`/applist`、RTSP、用戶端憑證）與上游相同。對方是原版 Sunshine 或 Moonlight 時，VipleStream 專屬功能會自動隱藏。

## 安裝

**主機（host）**是跑遊戲的電腦；你拿來玩的每台裝置都是**用戶端（client）**。每一台各裝一個檔案。

### Windows 主機

Windows 10／11，顯示卡（NVIDIA、AMD 或 Intel）要有硬體影像編碼器。

1. 執行 `VipleStream-Server-X.Y.Z-windows-x64-setup.exe`。它會註冊服務、加防火牆規則、安裝 ViGEmBus（Xbox 手把模式要用）與 Steam Controller 轉發驅動，並詢問一次是否提供匿名 log。要轉發 Steam Controller 的話，請保持勾選 Steam Controller 轉發驅動：2.1.1 起 server 不會再自己安裝它（之後要補裝，可以再執行一次安裝程式、在安裝資料夾用系統管理員 PowerShell 執行 `.\Install-VipleSCHid.ps1`，或設定 `sc_hid_auto_install = enabled`）。
2. 在主機上開啟 `https://localhost:47990`，接受自簽憑證的警告，建立 Web UI 的帳號密碼。2.1.27 起，第一組帳密只能在主機本機建立，不能從其他裝置設定。沒有螢幕的主機，在安裝資料夾用系統管理員 PowerShell 執行一次 `.\viplestream-server.exe --creds <帳號> <密碼>`，再重新啟動服務。

選用項目：

- *要在 Steam Frame 玩 VR：* 裝好 Steam 與 SteamVR，並保持有 Windows 使用者登入且未鎖定（鎖定畫面或主控台沒有使用者時 VR 會拒絕開始）。VR 串流開始時，server 會自己部署並註冊 SteamVR driver，不必手動安裝。
- *雙顯卡 VR 加速（2.1.1 起）：* 有兩張 NVIDIA 顯示卡時，VR 場次可以讓每隻眼睛各用一張卡算圖與編碼，Windows 上預設啟用，見[雙顯卡 VR 加速](dual_gpu.zh-TW.md)。不必另外安裝任何東西：server 安裝包在 `vr\` 裡附上需要的元件（VipleStream 的 OpenXR runtime `viple_openxr.dll`、雙顯卡 Vulkan layer `VkLayer_viple_dualgpu.dll`、轉色程式 `vr_bgra_to_nv12.ptx`、OpenComposite 與 DXVK），授權與聲明在 `vr\LICENSE` 與 `vr\THIRD_PARTY_NOTICES.md`。

**更新：** 預設自動更新。server 每天向 GitHub 檢查一次，有新版就在連續 10 分鐘沒有人串流、看影片或操作主機選單時下載、用 sha256 驗證後安裝；裝不上的話隔天才會再自動試。可以在 Web UI 的 General 分頁「**自動更新**」改成關閉、只通知或自動安裝；也可以在系統匣圖示按右鍵 →「**Check for updates...**」手動檢查。VR 遊戲或 SteamVR 執行中時，更新會停下來、不改變任何東西。用兩張卡玩過 VR 之後，從 2.1.27 或更早的版本更新，或使用安裝程式時，也要先結束 Steam：它會一直開著部分 VR 檔案。

### Linux 主機

Ubuntu 26.04 x64。支援平面串流（有 NVIDIA 顯示卡時也支援 4:4:4）；2.1.1 起主機有 NVIDIA 顯示卡時，也能把 PC VR 串流到 Steam Frame。有兩張 NVIDIA 顯示卡時，[雙顯卡 VR 加速](dual_gpu.zh-TW.md)可以讓每隻眼睛各用一張卡算圖與編碼。

```bash
sudo apt install ./VipleStream-Server-X.Y.Z-linux-x64.deb
```

安裝時會替安裝者啟用 systemd 使用者服務，並開啟 linger；這個服務掛在圖形工作階段上，要等該使用者登入桌面才會啟動。Web UI 在 `https://localhost:47990`；2.1.27 起，第一組帳密只能在主機本機建立，或以執行 server 的使用者身分執行 `viplestream-server --creds <帳號> <密碼>`（之後重新啟動 server）。沒接螢幕的 GNOME／Wayland 主機請設 `capture = kms`。

2.1.197 起，server 啟動時就丟掉額外的 `CAP_SYS_ADMIN` 權限；KMS 螢幕擷取由另一個獨立的小行程（`viple-drm`）持有它，server 本身只保留 `CAP_SYS_NICE`。安裝包安裝時會自動設定，不必另外處理。PC VR 場次期間，server 會關掉這款遊戲的 Steam overlay（它可能讓部分遊戲一開始就凍住，戴頭盔也看不到），結束後再打開。

PC VR 遊戲請裝在固態硬碟上。放在傳統硬碟時，Proton 每 30 秒存一次登錄檔，幾秒後檔案系統寫日誌，遊戲偶爾會跟著停 0.2～1.3 秒。

### 忘記 Web UI 的帳號或密碼

在主機上設一組新的就好，不需要舊密碼；已配對的裝置與設定都會保留。重新啟動 server 會中斷進行中的串流。

- **Windows**：用系統管理員 PowerShell 在安裝資料夾執行 `.\viplestream-server.exe --creds <帳號> <密碼>`，再執行 `Restart-Service VipleStreamServer`。
- **Linux**：用執行 server 的使用者（不要加 `sudo`）執行 `viplestream-server --creds <帳號> <密碼>`，再執行 `systemctl --user restart app-app.viplestream.server.service`。

看到 `New credentials have been created` 才算成功。密碼會留在命令列的歷史紀錄裡，介意的話登入後到 Web UI 的密碼頁再改一次。

### 用戶端

| 裝置 | 安裝 |
|---|---|
| Windows | 執行 `VipleStream-Client-X.Y.Z-windows-x64-setup.exe`。 |
| Linux x64（Ubuntu 26.04 以上） | `sudo apt install ./VipleStream-Client-X.Y.Z-linux-x64.deb` |
| Android 8 以上 | 在裝置上開啟 `VipleStream-Android-X.Y.Z-android-arm.apk` 並允許安裝（或用 `adb install -r`）。 |
| Steam Frame | 一個檔案，見下方。 |

用戶端預設會自動更新：Windows 與 Linux（`.deb` 與 AppImage）啟動時下載、驗證並安裝新版（串流中不會；`.deb` 安裝時會要求輸入系統管理員密碼）；Android 在不計流量的網路下載好之後，請你按「**安裝**」（第一次要允許 VipleStream 安裝應用程式）。可以在設定的「**軟體更新**」修改。

用戶端請和主機一起更新。2.1.1 起，經中繼伺服器送到主機的請求要由已配對的用戶端簽章，主機才接受，所以舊版用戶端經中繼仍看得到主機，但無法開始串流。自己架中繼伺服器的話，`relay_server.py` 也要更新；2.1.27 起它一定要有金鑰與 TLS 才會啟動（見[從外面連回家](usage.zh-TW.md#從外面連回家)）。

### Steam Frame 頭盔

1. 把 `VipleStream-SteamFrame-X.Y.Z-linux-arm64.run` 放到頭盔上，在那個資料夾開終端機（桌面模式，或開啟開發者模式後用 SSH）。
2. Steam 開著的情況下，以一般使用者執行（不要 `sudo`）：
   ```bash
   bash VipleStream-SteamFrame-X.Y.Z-linux-arm64.run
   ```
   它會安裝用戶端、設定並檢查啟動器，然後把 **VipleStream** 加進 Steam 收藏庫。第一次安裝會從 Flathub 下載 KDE runtime。
3. 在頭盔裡從 Steam 收藏庫開啟 **VipleStream**。

不要只用 `flatpak install` 裝 `.flatpak`。那樣只能用虛擬螢幕：Flatpak 一定會把程式放進獨立的行程 ID 沙盒，頭盔的 SteamVR 無法跟沙盒裡的程式合作，VipleStream 就會停用 VR 與影片。安裝程式會加一個啟動器，只拿掉這一項隔離（Flatpak 其他隔離不變），並開放 SteamVR 的存取。

**更新：** 自動更新。安裝程式會設定一個背景檢查（每 6 小時），在 VipleStream 關著時下載新版、驗證後安裝。想馬上更新就用同樣方式執行新版的 `.run`。在 VipleStream 的設定裡「**軟體更新**」可以關掉。**移除：** 執行 `bash VipleStream-SteamFrame-X.Y.Z-linux-arm64.run --uninstall`，再從 Steam 收藏庫刪掉捷徑。

<a id="manual-zh"></a>
### 手動安裝

不能或不想用安裝程式時才需要看這一段。

<details>
<summary>用 zip 安裝 Windows 主機</summary>

1. 把 `VipleStream-Server-X.Y.Z-windows-x64.zip` 解壓縮到 `C:\Program Files\VipleStream-Server\`。
   蓋在既有的版本上時，先停止服務；解壓縮之後，如果有 `config\self_update.swap` 就把它刪掉。它是自動更新中斷時的記錄，留著的話下次啟動可能會把舊檔搬回來。
2. 用**系統管理員**身分開 PowerShell，註冊服務並允許通過防火牆：
   ```powershell
   cd "C:\Program Files\VipleStream-Server"
   New-Item -ItemType Directory tools -Force | Out-Null
   Copy-Item viplestream-svc.exe tools\      # 服務程式要放在下一層
   New-Service -Name VipleStreamServer -DisplayName "VipleStream Server" -StartupType Automatic `
     -BinaryPathName '"C:\Program Files\VipleStream-Server\tools\viplestream-svc.exe"'
   New-NetFirewallRule -DisplayName "VipleStream Server" -Direction Inbound -Action Allow `
     -Program "C:\Program Files\VipleStream-Server\viplestream-server.exe"
   Start-Service VipleStreamServer
   ```
3. 開啟 `https://localhost:47990`，建立 Web UI 的帳號密碼。設定存在 `config\sunshine.conf`。
4. 「Xbox 手把模式」需要在主機裝 [ViGEmBus](https://github.com/nefarius/ViGEmBus/releases)（安裝程式會幫你裝，zip 不會）。
5. zip 不會安裝 Steam Controller 轉發驅動，2.1.1 起 server 也不會自己安裝。要轉發 Steam Controller 的話，在這個資料夾用系統管理員 PowerShell 執行 `.\Install-VipleSCHid.ps1`，或設定 `sc_hid_auto_install = enabled`，讓 server 第一次遇到 Steam Controller 時自己安裝。

</details>

<details>
<summary>免安裝的用戶端</summary>

- Windows：把 `VipleStream-Client-X.Y.Z-windows-x64.zip` 解壓縮到任何資料夾，執行 `VipleStream.exe`（不需要系統管理員權限）。
- Linux x64：`chmod +x VipleStream-Client-X.Y.Z-linux-x64.AppImage` 後直接執行。

</details>

<details>
<summary>用拆開的兩個檔案安裝 Steam Frame</summary>

把 `VipleStream-Client-X.Y.Z-linux-arm64.flatpak` 和 `VipleStream-SteamFrame-X.Y.Z-linux-arm64-install.sh` 放在頭盔上的同一個資料夾，以一般使用者執行 `bash VipleStream-SteamFrame-X.Y.Z-linux-arm64-install.sh`。`.run` 做的就是這件事。

</details>
