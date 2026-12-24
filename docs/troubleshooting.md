# VipleStream — Troubleshooting

Common failure modes + the actual fix. Symptom → cause → fix.

For setup from scratch see [`setup_guide.md`](./setup_guide.md).

---

## Pairing issues

### Client says "PIN mismatch" or "Pairing timed out"

- **Cause**: Server's TLS cert generation can take 5-10 sec on first
  pair. The 4-digit PIN expires after 60 sec.
- **Fix**: Retry. If repeated failure, check server's `sunshine.log` for
  `Certificate generation failed` / `OpenSSL` errors and reinstall the
  server.

### Client can't see server in mDNS discovery

- **Cause**: Multicast traffic is blocked on Windows Firewall (default
  for "Public" network profile) or on a managed switch.
- **Fix**: Either enter the server's IP manually in the client, or set
  the network profile to "Private" via Settings → Network. Sunshine
  doesn't strictly need mDNS — only for auto-discovery.

### `Failed to authenticate certificate` on connect

- **Cause**: Server cert was regenerated (e.g., reinstall) but client
  still has the old fingerprint cached.
- **Fix**: On the client, remove the paired server entry and re-pair.

---

## Stream quality / performance

### Frame stutter / pacer drops

Symptoms: Client overlay shows non-zero `pacerDroppedFrames` or
`networkDroppedFrames`.

- **Cause A — pacerDropped > 0**: Client renderer can't keep up with
  decoded frame rate. Usually GPU contention from another app.
- **Fix A**: Close GPU-intensive background apps (browsers with
  hardware-accelerated video, OBS, streaming software). On laptops,
  ensure power plan = High Performance.

- **Cause B — networkDropped > 0**: UDP packets lost between server
  and client.
- **Fix B**: First confirm with `ping <server-ip>` showing < 1 ms RTT
  + 0% loss on LAN. If LAN ping is fine but stream still drops:
    - Try a different codec (H.264 has smallest per-frame packet count
      and is most resilient to bursty drop)
    - Bump server FEC % via `sunshine.conf` `fec_percentage = 20`
      (default 10) for lossy LANs
    - On the client side, check the log for the line `Actual receive
      buffer size: N (requested: M)`. If `actual` is much smaller than
      `requested`, the OS clamped your SO_RCVBUF. Raise via:
        - Windows: `HKLM\System\CurrentControlSet\Services\AFD\Parameters\DefaultReceiveWindow` DWORD = `8388608` (8 MB), reboot
        - Linux: `sudo sysctl -w net.core.rmem_max=33554432`

### Stream black-screens / freezes after 10-30 seconds

- **Cause**: Server-side display device manipulation (`dd_*` config) is
  trying to switch the host display to a mode it doesn't support, then
  reverting. On reverting, the stream chain reinitializes.
- **Fix**: Set `sunshine.conf` `dd_configuration_option = disabled` to
  skip display-mode switching entirely.

### Decoder reports `Test decode failed`

- **Cause**: Client-side codec is missing (FFmpeg DLL absent / wrong
  version) or the host is offering a codec the client doesn't support.
- **Fix**: Reinstall the client (the release zip bundles required
  FFmpeg DLLs). If you're a dev: check `temp/moonlight/avcodec-*.dll`
  / `swscale-*.dll` exist after `build_moonlight.cmd`.

---

## Frame interpolation

Frame interpolation uses motion vectors computed by the host. When the host
cannot provide it, the stream receives the full frame rate instead and a
notice on the picture explains why.

### Frame interpolation is off for this stream

- **Cause**: the host does not support it (official Sunshine, GeForce
  Experience, VipleStream before 2.1.27, or `flat_fruc_srv = disabled`), the
  host stopped computing vectors because it was too busy, the stream uses
  4:4:4 colour or PyroWave, the selected renderer cannot interpolate (for
  example a pure VAAPI, VDPAU, DRM or SDL renderer on Linux), or the
  interpolation resources could not be created. The client asks the host for
  every frame; it does not stay at half the frame rate.
- **Fix**: Use a current VipleStream host with `flat_fruc_srv = enabled`
  (the default), and turn off 4:4:4 colour and PyroWave to use interpolation.
  If interpolation stopped during the stream because the host was busy or
  this device was too slow, turn **Frame interpolation** off and on again to
  retry in the same session.
- **Android**: the setting is **Frame interpolation**. **Triple frame
  interpolation** sends one third of the frame rate and inserts two frames
  per real frame; below 90 FPS it falls back to 2x automatically.

### The picture keeps stuttering after interpolation stops

- **Cause**: the host or this device could not keep up, so interpolation
  stopped and the client receives the full frame rate. If this device still
  cannot keep up at the full frame rate, the client falls back to half rate
  and displays only the real frames for the rest of the session.
- **Fix**: Lower the resolution, frame rate, codec (try H.264) or bitrate,
  close other GPU-heavy apps, or update the host. Turn **Frame
  interpolation** off and on again only after the connection or host load
  has improved.

---

## Server install / service

### `viplestream-svc.exe` won't start as a service

- **Cause**: Service binary path has spaces and isn't quoted in the
  `sc create` command, OR the service account lacks permission to read
  the install directory.
- **Fix**: Use `sc create VipleStreamServer binPath= "C:\Program Files\VipleStream-Server\tools\viplestream-svc.exe" start= auto`
  (note the space after `binPath=` is required by `sc.exe`).

### Web UI returns 401 even with correct password

- **Cause**: Web UI realm ("VipleStream-Server Web UI") changed in
  v1.3.309. Browser cached old realm credentials.
- **Fix**: Clear cached HTTP credentials in browser, OR use a fresh
  incognito/private window.

### Service starts but `sunshine.log` is empty

- **Cause**: Service is running as `LocalSystem` and the config dir is
  ACL-restricted to a different user.
- **Fix**: `icacls "C:\Program Files\VipleStream-Server\config" /grant
  "NT AUTHORITY\SYSTEM":(OI)(CI)F`. Restart the service.

---

## Audio

### No audio in stream

- **Cause**: Sunshine captures from the system default audio device. If
  the host is headless / has no sound device, capture returns silence.
- **Fix**: Either install a virtual audio loopback driver (VB-CABLE,
  Voicemeeter Banana), or set `sunshine.conf` `audio_sink = ` to a
  specific device name.

### Audio crackling / popping during stream

- **Cause**: Client-side audio buffer underflow. Common when client CPU
  is pinned by the decode thread.
- **Fix**: In client Settings → Audio, switch from "Stereo" to "5.1" if
  your output device supports it (forces a different SDL audio path with
  bigger buffers). Or raise audio buffer ms (Advanced settings).

---

## Client hangs at startup with no window / process lingers after closing (unresponsive HID device)

- **Symptom**: `VipleStream.exe` starts but no window ever appears and Windows logs an
  "Application Hang"; or after closing, `VipleStream.exe` stays in Task Manager, cannot be killed,
  and the next launch is refused as "already running".
- **Cause**: a HID device stopped answering USB control transfers (seen 2026-09-19 with the Steam
  Controller Puck, USB `28DE:1304`, after an SC-HID passthrough session). Windows still reports the
  device OK, but `HidD_GetProductString` on its interfaces never returns. SDL's gamepad enumeration
  calls that for every HID device on the main thread, so the app froze before its window existed.
  A thread blocked inside that kernel call cannot be cancelled from user mode; at exit Windows waits
  for it, so the process lingers until the device is reset.
- **What the client does now (§HID-PROBE)**: a pre-flight probe (`[VIPLE-HID]` lines in the client
  log) queries every HID interface with a 1 s timeout on worker threads. A device that does not answer
  disables gamepad detection, gamepad UI navigation, in-stream gamepads and Steam Controller
  passthrough, and a dialog names it. Keyboard / mouse / touch streaming keeps working. The probe
  re-runs before each stream and when returning to the UI, so **replugging the device is enough —
  no restart required**. The single-instance mutex is now released on normal exit, so a lingering
  process no longer blocks the next launch.
- **Fix**: unplug and replug the device (or, as admin, `pnputil /restart-device "USB\VID_28DE&PID_1304\<serial>"`).
  A lingering process disappears by itself once the device is reset.
- **If the Steam Controller wedges mid-stream (§SC-THREAD-OWNER)**: every hidapi call of the passthrough
  runs on its own `SC-HID` thread; feature requests from the host are queued to it, never executed on the
  connection thread. When a stream ends, `stop()` waits up to 1 s for that thread; if the device stopped
  answering, the log shows `[VIPLE-HID] [SC-HID] stop(): read thread did not exit within 1000 ms - stuck in
  HidD_SetFeature ...; thread + N HID handle(s) abandoned` and the session still closes normally (the UI comes
  back). The next stream start re-probes the device; replug it first. The abandoned thread only goes away with
  the device reset, so the process may linger after exit exactly like the startup case above.
- **Steam Controller and SDL**: while passthrough is prepared for a stream, the client puts the gen-2 Steam
  Controller family (`0x28DE/0x1302..0x1305`) on SDL's ignore list for that session
  (`[SC-HID] passthrough prepared - SDL gamepad path disabled ...`), so SDL's built-in Steam driver never
  opens the same vendor interface. Outside a stream, or when the interface cannot be opened (Linux without
  the udev rule), the controller stays an ordinary SDL gamepad.
- **Log lines**: `[VIPLE-HID] probe (startup) OK: N HID interface(s) responded in X ms ...` = healthy;
  `[VIPLE-HID] UNRESPONSIVE Steam Controller Puck vid=28DE pid=1304 stuck_at=HidD_GetProductString ...` = the case above.
  The probe is deliberately stricter than SDL (it queries all HID interfaces, SDL only controller-like
  ones), so a wedged ordinary keyboard/mouse also triggers it.
- **Diagnosing without VipleStream**: PnP status is not a reliable signal; a per-interface
  `HidD_GetProductString` with a timeout (cfgmgr32 `CM_Get_Device_Interface_ListW` + background thread)
  shows which device hangs. `cdb -pv -p <pid> ... ~*kb` on the hung process shows the main thread in
  `hid!HidD_GetProductString` under `SDL_InitSubSystem`.

---

## Logs

| Log | Default path |
|---|---|
| Server (Sunshine) | `C:\Program Files\VipleStream-Server\config\sunshine.log` — the current run. A new file starts on every server start and when it reaches 32 MB: the previous run is `sunshine.log.1`, the one before `sunshine.log.2`; runs shorter than 64 KB are appended to `sunshine.log.0`. In service mode `viplestream-svc.log` no longer repeats every line. |
| Windows client | `%TEMP%\VipleStream-*.log` (one per session, latest by mtime) |
| Android client | Available via `adb logcat -d`, filter on `com.piinsta` or `VIPLE-` tags |

For server-side packet flow tracing, the [VIPLE-NVENC-RATE] /
[VIPLE-BCAST-RATE] log lines show end-to-end fps + Mbps every 5 sec.
For client-side network reception stats, look for [VIPLE-NET] — emits
once per second with `received / decoded / networkDropped / total`.

If filing a bug, paste the relevant log slice (10-30 sec window around
the issue) — full logs can be 100 MB+ and aren't useful unless trimmed.
