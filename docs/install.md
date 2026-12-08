# VipleStream — Install details

**English** · [繁體中文](install.zh-TW.md)

Part of the [VipleStream README](../README.md). The normal install is one file per machine and is described there; this page covers the two less common cases.

<a id="antivirus-en"></a>
## If antivirus removes VipleStream on Windows

The Windows builds are not code-signed yet, and Microsoft Defender has a few times flagged `VipleStream.exe` as malware some time after a self-update. These were machine-learning verdicts (the name ends in `!ml`, for example `Trojan:Win32/Bearfoos.A!ml`) on one file of one version, and they have been false positives. The usual sign is that VipleStream no longer starts, or its shortcut points to a file that is gone. If that happens:

1. **Install the latest release again.** Download `VipleStream-Client-X.Y.Z-windows-x64-setup.exe` from the [latest release](https://github.com/finaltwinsen/VipleStream/releases/latest) and run it over the old install. A verdict applies to one version; a newer build is normally not affected. Paired PCs and settings are kept: they live in your Windows user profile, not in the install folder.
2. **Check that the file is ours** before you allow anything. The release page shows a `sha256` for every file; compare it with `Get-FileHash .\VipleStream-Client-X.Y.Z-windows-x64-setup.exe` in PowerShell. Only use files from this repository's release page.
3. **If the newest release is the one being removed**, open **Windows Security → Virus & threat protection → Protection history**, select the entry, and choose **Actions → Restore** (or **Allow on device** if the file was blocked but not removed). Do this only after step 2 matched. Do not turn antivirus off.
4. **Tell us.** Open an [issue](https://github.com/finaltwinsen/VipleStream/issues) with the detection name, the file name, the VipleStream version and the SHA-256. You can also report the file to Microsoft as incorrectly detected at <https://www.microsoft.com/wdsi/filesubmission>; each report helps the verdict get cleared for everyone.

Other antivirus products can do the same to new, unsigned programs; the same steps apply, using that product's quarantine and false-positive report.

<a id="manual-en"></a>
## Installing by hand

You only need this if you cannot or do not want to use the installers.

<details>
<summary>Windows host from the zip</summary>

1. Extract `VipleStream-Server-X.Y.Z-windows-x64.zip` to `C:\Program Files\VipleStream-Server\`.
2. In an **Administrator** PowerShell, register the service and allow it through the firewall:
   ```powershell
   cd "C:\Program Files\VipleStream-Server"
   New-Item -ItemType Directory tools -Force | Out-Null
   Copy-Item viplestream-svc.exe tools\      # the service wrapper lives one folder below
   New-Service -Name VipleStreamServer -DisplayName "VipleStream Server" -StartupType Automatic `
     -BinaryPathName '"C:\Program Files\VipleStream-Server\tools\viplestream-svc.exe"'
   New-NetFirewallRule -DisplayName "VipleStream Server" -Direction Inbound -Action Allow `
     -Program "C:\Program Files\VipleStream-Server\viplestream-server.exe"
   Start-Service VipleStreamServer
   ```
3. Open `https://localhost:47990` and create the Web UI login. Settings are stored in `config\sunshine.conf`.
4. The Xbox controller mode needs [ViGEmBus](https://github.com/nefarius/ViGEmBus/releases) on the host (the installer adds it for you; the zip does not).
5. You do not need to install the Steam Controller passthrough driver by hand. The server installs it the first time it sees a Steam Controller. To install it beforehand, run `.\Install-VipleSCHid.ps1` from that folder in an Administrator PowerShell.

</details>

<details>
<summary>Portable clients</summary>

- Windows: extract `VipleStream-Client-X.Y.Z-windows-x64.zip` anywhere and run `VipleStream.exe` (no admin rights).
- Linux x64: `chmod +x VipleStream-Client-X.Y.Z-linux-x64.AppImage` and run it.

</details>

<details>
<summary>Steam Frame from the two separate files</summary>

Put `VipleStream-Client-X.Y.Z-linux-arm64.flatpak` and `VipleStream-SteamFrame-X.Y.Z-linux-arm64-install.sh` in the same folder on the headset and run `bash VipleStream-SteamFrame-X.Y.Z-linux-arm64-install.sh` as your normal user. This is what the `.run` file does for you. The same script is also attached as `VipleStream-SteamFrame-Install-X.Y.Z.sh`.

</details>
