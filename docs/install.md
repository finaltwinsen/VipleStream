# VipleStream — Install

**English** · [繁體中文](install.zh-TW.md)

Part of the [VipleStream README](../README.md). Which file goes on which machine, the normal install for each platform, what to do when antivirus removes it, and installing by hand.

## Components

| Component | Replaces | Platform | Download this | Installed to |
|---|---|---|---|---|
| **VipleStream-Server** | Sunshine | Windows x64 | `VipleStream-Server-X.Y.Z-windows-x64-setup.exe` | `C:\Program Files\VipleStream-Server\` (service `VipleStreamServer`) |
| | | Linux x64 (Ubuntu 26.04) | `VipleStream-Server-X.Y.Z-linux-x64.deb` | `/usr/bin/viplestream-server` (systemd user service) |
| **VipleStream** (PC client) | Moonlight-Qt | Windows x64 | `VipleStream-Client-X.Y.Z-windows-x64-setup.exe` | `C:\Program Files\VipleStream\` |
| | | Linux x64 (Ubuntu 26.04 or newer) | `VipleStream-Client-X.Y.Z-linux-x64.deb` | `/opt/viplestream` |
| **VipleStream Android** | Moonlight-Android | Android 9+ | `VipleStream-Android-X.Y.Z-android-arm.apk` (`com.piinsta`) | sideload |
| **VipleStream for Steam Frame** | — | Steam Frame (Linux arm64) | `VipleStream-SteamFrame-X.Y.Z-linux-arm64.run` | per-user Flatpak |
| **viplestream-relay** | — | any, Python 3.7+ | `tools/viplestream-relay/relay_server.py` (source only) | an always-on machine |

Each row is **one file** from the [latest release](https://github.com/finaltwinsen/VipleStream/releases/latest). The release page also carries portable builds and separate parts (`.zip`, `.AppImage`, `.flatpak`, the Steam Frame install script, the Windows drivers); self-update uses those, and they are there if you prefer to install by hand — see [Installing by hand](#manual-en).

From 2.1.1 on, releases carry only the file names above. An install that is still on v2.0.338 or earlier looks for the older, shorter names and cannot update itself to these releases: install the current release over it once by hand, and automatic updates work again from there.

The protocol (`_nvstream._tcp` mDNS, `/serverinfo`, `/launch`, `/applist`, RTSP, client certificates) is unchanged from upstream. VipleStream-only features are hidden automatically when the other side is plain Sunshine or Moonlight.

## Install

The **host** is the PC that runs your games; every device you play on is a **client**. Install one file on each.

### Host on Windows

Windows 10/11 with an NVIDIA, AMD or Intel GPU that has a hardware video encoder.

1. Run `VipleStream-Server-X.Y.Z-windows-x64-setup.exe`. It registers the service, adds firewall rules, installs ViGEmBus (for the Xbox controller mode) and the Steam Controller passthrough driver, and asks once about anonymous logs. Clearing the Steam Controller checkbox only skips it during setup: the server still installs the driver the first time a client forwards a Steam Controller.
2. Open `https://localhost:47990`, accept the self-signed certificate warning, and create the Web UI login.

Optional extras:

- *VR on the Steam Frame:* install Steam and SteamVR, and keep a Windows user signed in and unlocked (VR refuses to start on the lock screen or when nobody is at the console). The server installs and registers its own SteamVR driver when a VR session starts.

**Updating:** automatic by default. The server checks GitHub once a day and installs a new version, verified against its sha256, once nobody has streamed for 10 minutes. Change this under **Automatic updates** in the Web UI (General tab): off, notify only, or install automatically. You can also right-click the tray icon → **Check for updates...**.

### Host on Linux

Ubuntu 26.04 x64. Flat streaming, and from 2.1.1 PC VR to the Steam Frame when the host has an NVIDIA GPU. With two NVIDIA cards of the same model, [Dual-GPU VR acceleration](dual_gpu.md) turns on for the games on its list.

```bash
sudo apt install ./VipleStream-Server-X.Y.Z-linux-x64.deb
```

The package enables a systemd user service for the installing user, and enables lingering; the unit is tied to the graphical session, so the server starts once that user is logged into a desktop session. The Web UI is at `https://localhost:47990`. On a headless GNOME/Wayland host, set `capture = kms`.

### Clients

| Device | Install |
|---|---|
| Windows | Run `VipleStream-Client-X.Y.Z-windows-x64-setup.exe`. |
| Linux x64 (Ubuntu 26.04 or newer) | `sudo apt install ./VipleStream-Client-X.Y.Z-linux-x64.deb` |
| Android 9+ | Open `VipleStream-Android-X.Y.Z-android-arm.apk` on the device and allow the install (or `adb install -r`). |
| Steam Frame | One file, see below. |

Clients update themselves by default: on Windows and Linux (the `.deb` and the AppImage) they download, verify and install a new version when they start (never during a stream; the `.deb` asks for an administrator password to install it); Android downloads it on an unmetered network and asks you to tap **Install** (the first time, allow VipleStream to install apps). Change this under **App updates** in the settings.

<a id="antivirus-en"></a>
### If antivirus removes VipleStream on Windows

The Windows builds are not code-signed yet, and Microsoft Defender has a few times flagged `VipleStream.exe` as malware some time after a self-update. These were machine-learning verdicts (the name ends in `!ml`, for example `Trojan:Win32/Bearfoos.A!ml`) on one file of one version, and they have been false positives. The usual sign is that VipleStream no longer starts, or its shortcut points to a file that is gone. If that happens:

1. **Install the latest release again.** Download `VipleStream-Client-X.Y.Z-windows-x64-setup.exe` from the [latest release](https://github.com/finaltwinsen/VipleStream/releases/latest) and run it over the old install. A verdict applies to one version; a newer build is normally not affected. Paired PCs and settings are kept: they live in your Windows user profile, not in the install folder.
2. **Check that the file is ours** before you allow anything. The release page shows a `sha256` for every file; compare it with `Get-FileHash .\VipleStream-Client-X.Y.Z-windows-x64-setup.exe` in PowerShell. Only use files from this repository's release page.
3. **If the newest release is the one being removed**, open **Windows Security → Virus & threat protection → Protection history**, select the entry, and choose **Actions → Restore** (or **Allow on device** if the file was blocked but not removed). Do this only after step 2 matched. Do not turn antivirus off.
4. **Tell us.** Open an [issue](https://github.com/finaltwinsen/VipleStream/issues) with the detection name, the file name, the VipleStream version and the SHA-256. You can also report the file to Microsoft as incorrectly detected at <https://www.microsoft.com/wdsi/filesubmission>; each report helps the verdict get cleared for everyone.

Other antivirus products can do the same to new, unsigned programs; the same steps apply, using that product's quarantine and false-positive report.

### Steam Frame headset

1. Copy `VipleStream-SteamFrame-X.Y.Z-linux-arm64.run` to the headset and open a terminal in that folder (desktop mode, or SSH with Developer Mode on).
2. Run it as your normal user (no `sudo`), with Steam running:
   ```bash
   bash VipleStream-SteamFrame-X.Y.Z-linux-arm64.run
   ```
   It installs the client, sets up and checks the launcher, and adds **VipleStream** to your Steam library. The first install also downloads the KDE runtime from Flathub.
3. Launch **VipleStream** from your Steam library inside the headset.

Do not install the `.flatpak` with `flatpak install` alone. That only gives you the virtual screen: Flatpak always runs apps in their own process-ID sandbox, and the headset's SteamVR cannot work with an app inside one, so VipleStream turns VR and Video off. The installer adds a launcher that drops only that one isolation (the rest of the Flatpak sandbox stays) and gives access to SteamVR.

**Updating:** automatic. The installer sets up a background check (every 6 hours) that downloads the new release, verifies it, and installs it while VipleStream is closed. To update right away, run the new release's `.run` file the same way. Choose **App updates** in VipleStream's settings to turn this off. **Removing:** `bash VipleStream-SteamFrame-X.Y.Z-linux-arm64.run --uninstall`, then delete the shortcut from your Steam library.

<a id="manual-en"></a>
### Installing by hand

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
