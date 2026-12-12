# VipleStream — 安裝

[English](install.md) · **繁體中文**

[VipleStream README](../README.zh-TW.md) 的一部分。哪個檔案裝在哪台機器、各平台的一般安裝方式、被防毒軟體移走時怎麼辦，以及手動安裝。

## 元件

| 元件 | 取代 | 平台 | 下載這個 | 安裝位置 |
|---|---|---|---|---|
| **VipleStream-Server** | Sunshine | Windows x64 | `VipleStream-Server-X.Y.Z-windows-x64-setup.exe` | `C:\Program Files\VipleStream-Server\`（服務 `VipleStreamServer`） |
| | | Linux x64（Ubuntu 26.04） | `VipleStream-Server-X.Y.Z-linux-x64.deb` | `/usr/bin/viplestream-server`（systemd 使用者服務） |
| **VipleStream**（電腦版用戶端） | Moonlight-Qt | Windows x64 | `VipleStream-Client-X.Y.Z-windows-x64-setup.exe` | `C:\Program Files\VipleStream\` |
| | | Linux x64（Ubuntu 26.04 以上） | `VipleStream-Client-X.Y.Z-linux-x64.deb` | `/opt/viplestream` |
| **VipleStream Android** | Moonlight-Android | Android 9 以上 | `VipleStream-Android-X.Y.Z-android-arm.apk`（`com.piinsta`） | 側載 |
| **VipleStream for Quest** | — | Meta Quest 3／3S | `VipleStream-Quest-X.Y.Z-android-arm64.apk`（`io.github.finaltwinsen.viplestream.quest`） | 側載 |
| **VipleStream for Steam Frame** | — | Steam Frame（Linux arm64） | `VipleStream-SteamFrame-X.Y.Z-linux-arm64.run` | 個人 Flatpak |
| **viplestream-relay** | — | 任何系統，Python 3.7 以上 | `tools/viplestream-relay/relay_server.py`（只有原始碼） | 一台常開的機器 |

每一列都是[最新 release](https://github.com/finaltwinsen/VipleStream/releases/latest) 裡的**一個檔案**。release 頁面上另外還有免安裝版與拆開的元件（`.zip`、`.AppImage`、`.flatpak`、Steam Frame 安裝腳本、Windows 驅動程式）：自動更新會用到它們，想手動安裝也可以用，見[手動安裝](#manual-zh)。

2.1.1 起，每次發佈只附上表的檔名。還停在 v2.0.338 或更早的已安裝程式只會找舊的短檔名，沒辦法自動更新到這些版本：請手動安裝一次目前的版本蓋過去，之後就能照常自動更新。

通訊協定（`_nvstream._tcp` mDNS、`/serverinfo`、`/launch`、`/applist`、RTSP、用戶端憑證）與上游相同。對方是原版 Sunshine 或 Moonlight 時，VipleStream 專屬功能會自動隱藏。

## 安裝

**主機（host）**是跑遊戲的電腦；你拿來玩的每台裝置都是**用戶端（client）**。每一台各裝一個檔案。

### Windows 主機

Windows 10／11，顯示卡（NVIDIA、AMD 或 Intel）要有硬體影像編碼器。

1. 執行 `VipleStream-Server-X.Y.Z-windows-x64-setup.exe`。它會註冊服務、加防火牆規則、安裝 ViGEmBus（Xbox 手把模式要用）與 Steam Controller 轉發驅動，並詢問一次是否提供匿名 log。要轉發 Steam Controller 的話，請保持勾選 Steam Controller 轉發驅動：2.1.1 起 server 不會再自己安裝它（之後要補裝，可以再執行一次安裝程式、在安裝資料夾用系統管理員 PowerShell 執行 `.\Install-VipleSCHid.ps1`，或設定 `sc_hid_auto_install = enabled`）。
2. 開啟 `https://localhost:47990`，接受自簽憑證的警告，建立 Web UI 的帳號密碼。

選用項目：

- *要在 Steam Frame 玩 VR：* 裝好 Steam 與 SteamVR，並保持有 Windows 使用者登入且未鎖定（鎖定畫面或主控台沒有使用者時 VR 會拒絕開始）。VR 串流開始時，server 會自己部署並註冊 SteamVR driver，不必手動安裝。
- *雙顯卡 VR 加速（2.1.1 起）：* 有兩張 NVIDIA 顯示卡時，VR 場次可以讓每隻眼睛各用一張卡算圖與編碼，Windows 上預設啟用，見[雙顯卡 VR 加速](dual_gpu.zh-TW.md)。不必另外安裝任何東西：server 安裝包在 `vr\` 裡附上需要的元件（VipleStream 的 OpenXR runtime `viple_openxr.dll`、雙顯卡 Vulkan layer `VkLayer_viple_dualgpu.dll`、轉色程式 `vr_bgra_to_nv12.ptx`、OpenComposite 與 DXVK），授權與聲明在 `vr\LICENSE` 與 `vr\THIRD_PARTY_NOTICES.md`。

**更新：** 預設自動更新。server 每天向 GitHub 檢查一次，有新版就在連續 10 分鐘沒有人串流時下載、用 sha256 驗證後安裝。可以在 Web UI 的 General 分頁「**自動更新**」改成關閉、只通知或自動安裝；也可以在系統匣圖示按右鍵 →「**Check for updates...**」手動檢查。

### Linux 主機

Ubuntu 26.04 x64。支援平面串流；2.1.1 起主機有 NVIDIA 顯示卡時，也能把 PC VR 串流到 Steam Frame。有兩張 NVIDIA 顯示卡時，[雙顯卡 VR 加速](dual_gpu.zh-TW.md)可以讓每隻眼睛各用一張卡算圖與編碼。

```bash
sudo apt install ./VipleStream-Server-X.Y.Z-linux-x64.deb
```

安裝時會替安裝者啟用 systemd 使用者服務，並開啟 linger；這個服務掛在圖形工作階段上，要等該使用者登入桌面才會啟動。Web UI 在 `https://localhost:47990`。沒接螢幕的 GNOME／Wayland 主機請設 `capture = kms`。

2.1.1 起，server 只在擷取畫面的執行緒保留擷取需要的額外權限；安裝包安裝時會自動設定，不必另外處理。PC VR 場次期間，server 會關掉這款遊戲的 Steam overlay（它可能讓部分遊戲一開始就凍住，戴頭盔也看不到），結束後再打開。

### 用戶端

| 裝置 | 安裝 |
|---|---|
| Windows | 執行 `VipleStream-Client-X.Y.Z-windows-x64-setup.exe`。 |
| Linux x64（Ubuntu 26.04 以上） | `sudo apt install ./VipleStream-Client-X.Y.Z-linux-x64.deb` |
| Android 9 以上 | 在裝置上開啟 `VipleStream-Android-X.Y.Z-android-arm.apk` 並允許安裝（或用 `adb install -r`）。 |
| Meta Quest 3／3S | 側載 `VipleStream-Quest-X.Y.Z-android-arm64.apk`，見[下方](#quest-zh)。 |
| Steam Frame | 一個檔案，見下方。 |

用戶端預設會自動更新：Windows 與 Linux（`.deb` 與 AppImage）啟動時下載、驗證並安裝新版（串流中不會；`.deb` 安裝時會要求輸入系統管理員密碼）；Android 在不計流量的網路下載好之後，請你按「**安裝**」（第一次要允許 VipleStream 安裝應用程式）。可以在設定的「**軟體更新**」修改。

用戶端請和主機一起更新。2.1.1 起，經中繼伺服器送到主機的請求要由已配對的用戶端簽章，主機才接受，所以舊版用戶端經中繼仍看得到主機，但無法開始串流。自己架中繼伺服器的話，`relay_server.py` 也要更新。

<a id="antivirus-zh"></a>
### Windows 上被防毒軟體移走時

Windows 版目前還沒有程式碼簽章。Microsoft Defender 有幾次在自動更新之後一段時間，把 `VipleStream.exe` 判成惡意程式。這些都是機器學習的判定（名稱結尾是 `!ml`，例如 `Trojan:Win32/Bearfoos.A!ml`），只針對某一版的某一個檔，而且都是誤判。常見的狀況是 VipleStream 突然開不起來，或捷徑指到的檔案不見了。遇到時：

1. **重新安裝最新版。** 從[最新 release](https://github.com/finaltwinsen/VipleStream/releases/latest) 下載 `VipleStream-Client-X.Y.Z-windows-x64-setup.exe`，直接裝在原本的位置上。判定只針對某一版，新版通常不受影響。已配對的電腦與設定存在 Windows 使用者設定檔裡，不在安裝資料夾，會保留。
2. **先確認檔案是我們發佈的**，再決定要不要放行。release 頁面上每個檔案都有 `sha256`；在 PowerShell 用 `Get-FileHash .\VipleStream-Client-X.Y.Z-windows-x64-setup.exe` 比對。只使用這個 repo 的 release 頁面提供的檔案。
3. **被移走的就是最新版時**，開啟「**Windows 安全性 → 病毒與威脅防護 → 保護歷程記錄**」，點那一筆，選「**動作 → 還原**」（檔案只是被擋下、沒有被移走時選「**允許在裝置上**」）。第 2 步比對相符才這樣做。不要關閉防毒軟體。
4. **告訴我們。** 開一個 [issue](https://github.com/finaltwinsen/VipleStream/issues)，附上偵測名稱、檔名、VipleStream 版號與 SHA-256。也可以到 <https://www.microsoft.com/wdsi/filesubmission> 向 Microsoft 回報誤判；每一筆回報都有助於讓所有人的判定解除。

其他防毒軟體也可能這樣對待新的、沒有簽章的程式；處理方式相同，改用該軟體的隔離區與誤判回報。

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

<a id="quest-zh"></a>
### Meta Quest 3／3S 頭盔（側載安裝）

Quest 版是一個獨立的 app：`VipleStream-Quest-X.Y.Z-android-arm64.apk`，套件名稱
`io.github.finaltwinsen.viplestream.quest`。它跟手機版（`com.piinsta`）的套件名稱不同，
可以並存、資料各自獨立；兩者用同一把 release keystore 簽章，之後的 Quest 新版可以直接
覆蓋升級 Quest 上的 app。

1. **開啟開發人員模式。** 在手機的 Meta Horizon app 開 **選單 → 裝置**，選你的頭盔，進
   **頭盔設定 → 開發人員模式**，打開它。頭盔要求重開就重開。
2. **用 adb 安裝。** 頭盔用 USB 接到電腦，在頭盔裡允許 **USB 偵錯**，然後：
   ```bash
   adb install -r VipleStream-Quest-X.Y.Z-android-arm64.apk
   ```
   已經配對過無線 adb 的話也可以用（`adb connect <頭盔 IP>:5555`）。
3. **或用 SideQuest 安裝。** 開 SideQuest，頭盔接 USB 並允許偵錯，把 APK 拖進 SideQuest
   視窗（或按工具列的 **Install APK**）。
4. **在頭盔裡開啟。** 頭盔的 **收藏庫** 打開搜尋／篩選，選 **未知的來源**（Unknown
   Sources），啟動 **VipleStream**。它會直接進 VR 介面，接著就能配對主機、開 PC VR，
   跟 Steam Frame 一樣。

**更新：** 有新版時 VR 介面會顯示更新提示。按 **更新** 之後，app 會從 GitHub 下載
`VipleStream-Quest-X.Y.Z-android-arm64.apk`、用 release 提供的 SHA-256 驗證，再叫出
Android 的安裝程式讓你確認。第一次要允許 VipleStream 安裝未知的應用程式。app 不會
偷偷安裝，也不會自行解除安裝舊版。

如果頭盔上現在是開發用的 **debug** 版，不要直接拿 release APK 覆蓋：簽章不同，
`adb install -r` 會失敗。要換成 release 版得先解除安裝 debug 版，配對資料也會一起
清掉；什麼時候換由你決定。

<a id="manual-zh"></a>
### 手動安裝

不能或不想用安裝程式時才需要看這一段。

<details>
<summary>用 zip 安裝 Windows 主機</summary>

1. 把 `VipleStream-Server-X.Y.Z-windows-x64.zip` 解壓縮到 `C:\Program Files\VipleStream-Server\`。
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
