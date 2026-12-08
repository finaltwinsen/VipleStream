# VipleStream — 安裝細節

[English](install.zh-TW.md) · **繁體中文**

[VipleStream README](../README.zh-TW.md) 的一部分。一般安裝是每台機器一個檔案，寫在 README；這一頁是比較少用到的兩種情況。

<a id="antivirus-zh"></a>
## Windows 上被防毒軟體移走時

Windows 版目前還沒有程式碼簽章。Microsoft Defender 有幾次在自動更新之後一段時間，把 `VipleStream.exe` 判成惡意程式。這些都是機器學習的判定（名稱結尾是 `!ml`，例如 `Trojan:Win32/Bearfoos.A!ml`），只針對某一版的某一個檔，而且都是誤判。常見的狀況是 VipleStream 突然開不起來，或捷徑指到的檔案不見了。遇到時：

1. **重新安裝最新版。** 從[最新 release](https://github.com/finaltwinsen/VipleStream/releases/latest) 下載 `VipleStream-Client-X.Y.Z-windows-x64-setup.exe`，直接裝在原本的位置上。判定只針對某一版，新版通常不受影響。已配對的電腦與設定存在 Windows 使用者設定檔裡，不在安裝資料夾，會保留。
2. **先確認檔案是我們發佈的**，再決定要不要放行。release 頁面上每個檔案都有 `sha256`；在 PowerShell 用 `Get-FileHash .\VipleStream-Client-X.Y.Z-windows-x64-setup.exe` 比對。只使用這個 repo 的 release 頁面提供的檔案。
3. **被移走的就是最新版時**，開啟「**Windows 安全性 → 病毒與威脅防護 → 保護歷程記錄**」，點那一筆，選「**動作 → 還原**」（檔案只是被擋下、沒有被移走時選「**允許在裝置上**」）。第 2 步比對相符才這樣做。不要關閉防毒軟體。
4. **告訴我們。** 開一個 [issue](https://github.com/finaltwinsen/VipleStream/issues)，附上偵測名稱、檔名、VipleStream 版號與 SHA-256。也可以到 <https://www.microsoft.com/wdsi/filesubmission> 向 Microsoft 回報誤判；每一筆回報都有助於讓所有人的判定解除。

其他防毒軟體也可能這樣對待新的、沒有簽章的程式；處理方式相同，改用該軟體的隔離區與誤判回報。

<a id="manual-zh"></a>
## 手動安裝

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
5. Steam Controller 轉發驅動不必手動裝。server 第一次遇到 Steam Controller 時會自己安裝。想先裝好，可以在這個資料夾用系統管理員 PowerShell 執行 `.\Install-VipleSCHid.ps1`。

</details>

<details>
<summary>免安裝的用戶端</summary>

- Windows：把 `VipleStream-Client-X.Y.Z-windows-x64.zip` 解壓縮到任何資料夾，執行 `VipleStream.exe`（不需要系統管理員權限）。
- Linux x64：`chmod +x VipleStream-Client-X.Y.Z-linux-x64.AppImage` 後直接執行。

</details>

<details>
<summary>用拆開的兩個檔案安裝 Steam Frame</summary>

把 `VipleStream-Client-X.Y.Z-linux-arm64.flatpak` 和 `VipleStream-SteamFrame-X.Y.Z-linux-arm64-install.sh` 放在頭盔上的同一個資料夾，以一般使用者執行 `bash VipleStream-SteamFrame-X.Y.Z-linux-arm64-install.sh`。`.run` 做的就是這件事。同一份腳本也以 `VipleStream-SteamFrame-Install-X.Y.Z.sh` 再附一次。

</details>
