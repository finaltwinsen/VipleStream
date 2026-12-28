# VipleStream — Install

**English** · [繁體中文](install.zh-TW.md)

Part of the [VipleStream README](../README.md). Which file goes on which machine, the normal install for each platform, and installing by hand.

## Components

| Component | Replaces | Platform | Download this | Installed to |
|---|---|---|---|---|
| **VipleStream-Server** | Sunshine | Windows x64 | `VipleStream-Server-X.Y.Z-windows-x64-setup.exe` | `C:\Program Files\VipleStream-Server\` (service `VipleStreamServer`) |
| | | Linux x64 (Ubuntu 26.04) | `VipleStream-Server-X.Y.Z-linux-x64.deb` | `/usr/bin/viplestream-server` (systemd user service) |
| **VipleStream** (PC client) | Moonlight-Qt | Windows x64 | `VipleStream-Client-X.Y.Z-windows-x64-setup.exe` | `C:\Program Files\VipleStream\` |
| | | Linux x64 (Ubuntu 26.04 or newer) | `VipleStream-Client-X.Y.Z-linux-x64.deb` | `/opt/viplestream` |
| **VipleStream Android** | Moonlight-Android | Android 8+ | `VipleStream-Android-X.Y.Z-android-arm.apk` (`com.piinsta`) | sideload |
| **VipleStream for Steam Frame** | — | Steam Frame (Linux arm64) | `VipleStream-SteamFrame-X.Y.Z-linux-arm64.run` | per-user Flatpak |
| **viplestream-relay** | — | any, Python 3.7+ | `tools/viplestream-relay/relay_server.py` (source only) | an always-on machine |

Each row is **one file** from the [latest release](https://github.com/finaltwinsen/VipleStream/releases/latest). The release page also carries portable builds and separate parts (`.zip`, `.AppImage`, `.flatpak`, the Steam Frame install script, the Windows drivers, and `VipleStream-X.Y.Z-SHA256SUMS.txt` with the checksums); self-update uses those, and they are there if you prefer to install by hand — see [Installing by hand](#manual-en).

From 2.1.1 on, releases carry only the file names above. An install that is still on v2.0.338 or earlier looks for the older, shorter names and cannot update itself to these releases: install the current release over it once by hand, and automatic updates work again from there.

The protocol (`_nvstream._tcp` mDNS, `/serverinfo`, `/launch`, `/applist`, RTSP, client certificates) is unchanged from upstream. VipleStream-only features are hidden automatically when the other side is plain Sunshine or Moonlight.

## Install

The **host** is the PC that runs your games; every device you play on is a **client**. Install one file on each.

### Host on Windows

Windows 10/11 with an NVIDIA, AMD or Intel GPU that has a hardware video encoder.

1. Run `VipleStream-Server-X.Y.Z-windows-x64-setup.exe`. It registers the service, adds firewall rules, installs ViGEmBus (for the Xbox controller mode) and the Steam Controller passthrough driver, and asks once about anonymous logs. Keep the Steam Controller driver ticked if you will forward a Steam Controller: from 2.1.1 the server no longer installs it by itself (run the installer again, run `.\Install-VipleSCHid.ps1` from the install folder in an Administrator PowerShell, or set `sc_hid_auto_install = enabled`).
2. On the host itself, open `https://localhost:47990`, accept the self-signed certificate warning, and create the Web UI login. From 2.1.27 the first login can only be created on the host computer, not from another device. For a host without a screen, run `.\viplestream-server.exe --creds <user> <password>` once from the install folder in an Administrator PowerShell, then restart the service.

Optional extras:

- *VR on the Steam Frame:* install Steam and SteamVR, and keep a Windows user signed in and unlocked (VR refuses to start on the lock screen or when nobody is at the console). The server installs and registers its own SteamVR driver when a VR session starts.
- *Dual-GPU VR acceleration (2.1.1+):* with two NVIDIA cards, a VR session can render and encode each eye on its own card, and on Windows it is on by default; see [Dual-GPU VR acceleration](dual_gpu.md). There is nothing extra to install: the server package carries what it needs in `vr\` (VipleStream's OpenXR runtime `viple_openxr.dll`, the dual-GPU Vulkan layer `VkLayer_viple_dualgpu.dll`, the colour-conversion kernel `vr_bgra_to_nv12.ptx`, OpenComposite and DXVK), with their licenses and notices in `vr\LICENSE` and `vr\THIRD_PARTY_NOTICES.md`.

**Updating:** automatic by default. The server checks GitHub once a day and installs a new version, verified against its sha256, once nobody has streamed, watched a video or used the host's menus from a client for 10 minutes. If the installation fails, it tries again a day later. Change this under **Automatic updates** in the Web UI (General tab): off, notify only, or install automatically. You can also right-click the tray icon → **Check for updates...**. An update stops without changing anything while a VR game or SteamVR is running. After a VR session on two cards, also exit Steam before you update from 2.1.27 or earlier, or when you use the installer: Steam keeps some of the VR files open.

### Host on Linux

Ubuntu 26.04 x64. Flat streaming (with an NVIDIA GPU also in 4:4:4 colour), and from 2.1.1 PC VR to the Steam Frame when the host has an NVIDIA GPU. With two NVIDIA cards, [Dual-GPU VR acceleration](dual_gpu.md) can render and encode each eye on its own card.

```bash
sudo apt install ./VipleStream-Server-X.Y.Z-linux-x64.deb
```

The package enables a systemd user service for the installing user, and enables lingering; the unit is tied to the graphical session, so the server starts once that user is logged into a desktop session. The Web UI is at `https://localhost:47990`; from 2.1.27 the first login can only be created on the host itself, or with `viplestream-server --creds <user> <password>`, run as the user the server runs as (restart the server afterwards). On a headless GNOME/Wayland host, set `capture = kms`.

From 2.1.197 the server drops the extra `CAP_SYS_ADMIN` permission at startup; KMS screen capture runs in a separate small helper process (`viple-drm`) that holds it, and the server keeps only `CAP_SYS_NICE`. The package sets this up when it installs, so there is nothing to do. During a PC VR session the server turns Steam's overlay off for the game (it can freeze some games right after they start, and it cannot be seen in the headset) and turns it back on afterwards.

Install PC VR games on an SSD. On a hard disk, Proton saves its registry every 30 seconds, the file system writes its journal a few seconds later, and the game now and then pauses for 0.2 to 1.3 seconds with it.

### Forgot the Web UI user name or password

Set a new login on the host itself; the old password is not needed, and paired devices and settings are kept. Restarting the server ends any stream in progress.

- **Windows**: in an Administrator PowerShell, run `.\viplestream-server.exe --creds <user> <password>` from the install folder, then `Restart-Service VipleStreamServer`.
- **Linux**: as the user that runs the server (without `sudo`), run `viplestream-server --creds <user> <password>`, then `systemctl --user restart app-app.viplestream.server.service`.

It worked when you see `New credentials have been created`. The password stays in the shell history; if that matters, change it again on the Web UI's password page after logging in.

### Clients

| Device | Install |
|---|---|
| Windows | Run `VipleStream-Client-X.Y.Z-windows-x64-setup.exe`. |
| Linux x64 (Ubuntu 26.04 or newer) | `sudo apt install ./VipleStream-Client-X.Y.Z-linux-x64.deb` |
| Android 8+ | Open `VipleStream-Android-X.Y.Z-android-arm.apk` on the device and allow the install (or `adb install -r`). |
| Steam Frame | One file, see below. |

Clients update themselves by default: on Windows and Linux (the `.deb` and the AppImage) they download, verify and install a new version when they start (never during a stream; the `.deb` asks for an administrator password to install it); Android downloads it on an unmetered network and asks you to tap **Install** (the first time, allow VipleStream to install apps). Change this under **App updates** in the settings.

Update the clients together with the host. From 2.1.1 a host only accepts requests that come through a relay server when they are signed by a paired client, so older clients can still see the host through a relay but cannot start a stream. If you run your own relay server, update `relay_server.py` too; from 2.1.27 it only starts with a key and TLS (see [Playing from outside](usage.md#playing-from-outside)).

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
   Over an existing copy, stop the service first, and after extracting delete `config\self_update.swap` if it is there. It is the record of an interrupted automatic update; if it stays, the next start may put the old files back.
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
5. The zip does not install the Steam Controller passthrough driver, and from 2.1.1 the server does not install it by itself either. If you will forward a Steam Controller, run `.\Install-VipleSCHid.ps1` from that folder in an Administrator PowerShell, or set `sc_hid_auto_install = enabled` so that the server installs it the first time it sees one.

</details>

<details>
<summary>Portable clients</summary>

- Windows: extract `VipleStream-Client-X.Y.Z-windows-x64.zip` anywhere and run `VipleStream.exe` (no admin rights).
- Linux x64: `chmod +x VipleStream-Client-X.Y.Z-linux-x64.AppImage` and run it.

</details>

<details>
<summary>Steam Frame from the two separate files</summary>

Put `VipleStream-Client-X.Y.Z-linux-arm64.flatpak` and `VipleStream-SteamFrame-X.Y.Z-linux-arm64-install.sh` in the same folder on the headset and run `bash VipleStream-SteamFrame-X.Y.Z-linux-arm64-install.sh` as your normal user. This is what the `.run` file does for you.

</details>
