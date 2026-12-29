# Configuration

@admonition{ Host authority | @htmlonly
By providing the host authority (URI + port), you can easily open each configuration option in the config UI.
<br>
<script src="configuration.js"></script>
<strong>Host authority: </strong> <input type="text" id="host-authority" value="localhost:47990">
@endhtmlonly
}

Sunshine will work with the default settings for most users. In some cases you may want to configure Sunshine further.

The default location for the configuration file is listed below. You can use another location if you
choose, by passing in the full configuration file path as the first argument when you start Sunshine.

**Example**
```bash
sunshine ~/sunshine_config.conf
```

The default location of the `apps.json` is the same as the configuration file. You can use a custom
location by modifying the configuration file.

**Default Config Directory**

| OS      | Location                                        |
|---------|-------------------------------------------------|
| Docker  | @code{}/config@endcode                          |
| FreeBSD | @code{}~/.config/sunshine@endcode               |
| Linux   | @code{}~/.config/sunshine@endcode               |
| macOS   | @code{}~/.config/sunshine@endcode               |
| Windows | @code{}%ProgramFiles%\\Sunshine\\config@endcode |

Although it is recommended to use the configuration UI, it is possible manually configure Sunshine by
editing the `conf` file in a text editor. Use the examples as reference.

## General

### locale

<table>
    <tr>
        <td>Description</td>
        <td colspan="2">
            The locale used for Sunshine's user interface.
        </td>
    </tr>
    <tr>
        <td>Default</td>
        <td colspan="2">@code{}
            en
            @endcode</td>
    </tr>
    <tr>
        <td>Example</td>
        <td colspan="2">@code{}
            locale = en
            @endcode</td>
    </tr>
    <tr>
        <td rowspan="20">Choices</td>
        <td>bg</td>
        <td>Bulgarian</td>
    </tr>
    <tr>
        <td>cs</td>
        <td>Czech</td>
    </tr>
    <tr>
        <td>de</td>
        <td>German</td>
    </tr>
    <tr>
        <td>en</td>
        <td>English</td>
    </tr>
    <tr>
        <td>en_GB</td>
        <td>English (UK)</td>
    </tr>
    <tr>
        <td>en_US</td>
        <td>English (United States)</td>
    </tr>
    <tr>
        <td>es</td>
        <td>Spanish</td>
    </tr>
    <tr>
        <td>fr</td>
        <td>French</td>
    </tr>
    <tr>
        <td>it</td>
        <td>Italian</td>
    </tr>
    <tr>
        <td>ja</td>
        <td>Japanese</td>
    </tr>
    <tr>
        <td>ko</td>
        <td>Korean</td>
    </tr>
    <tr>
        <td>pl</td>
        <td>Polish</td>
    </tr>
    <tr>
        <td>pt</td>
        <td>Portuguese</td>
    </tr>
    <tr>
        <td>pt_BR</td>
        <td>Portuguese (Brazilian)</td>
    </tr>
    <tr>
        <td>ru</td>
        <td>Russian</td>
    </tr>
    <tr>
        <td>sv</td>
        <td>Swedish</td>
    </tr>
    <tr>
        <td>tr</td>
        <td>Turkish</td>
    </tr>
    <tr>
        <td>uk</td>
        <td>Ukranian</td>
    </tr>
    <tr>
        <td>zh</td>
        <td>Chinese (Simplified)</td>
    </tr>
    <tr>
        <td>zh_TW</td>
        <td>Chinese (Traditional)</td>
    </tr>
</table>

### sunshine_name

<table>
    <tr>
        <td>Description</td>
        <td colspan="2">
            The name displayed by Moonlight.
        </td>
    </tr>
    <tr>
        <td>Default</td>
        <td colspan="2">PC hostname</td>
    </tr>
    <tr>
        <td>Example</td>
        <td colspan="2">@code{}
            sunshine_name = Sunshine
            @endcode</td>
    </tr>
</table>

### min_log_level

<table>
    <tr>
        <td>Description</td>
        <td colspan="2">
            The minimum log level printed to standard out.
        </td>
    </tr>
    <tr>
        <td>Default</td>
        <td colspan="2">@code{}
            info
            @endcode</td>
    </tr>
    <tr>
        <td>Example</td>
        <td colspan="2">@code{}
            min_log_level = info
            @endcode</td>
    </tr>
    <tr>
        <td rowspan="7">Choices</td>
        <td>verbose</td>
        <td>All logging message.
            @attention{This may negatively affect streaming performance.}</td>
    </tr>
    <tr>
        <td>debug</td>
        <td>Debug log messages and higher.
            @attention{This may negatively affect streaming performance.}</td>
    </tr>
    <tr>
        <td>info</td>
        <td>Informational log messages and higher.</td>
    </tr>
    <tr>
        <td>warning</td>
        <td>Warning log messages and higher.</td>
    </tr>
    <tr>
        <td>error</td>
        <td>Error log messages and higher.</td>
    </tr>
    <tr>
        <td>fatal</td>
        <td>Only fatal log messages.</td>
    </tr>
    <tr>
        <td>none</td>
        <td>No log messages.</td>
    </tr>
</table>

### global_prep_cmd

<table>
    <tr>
        <td>Description</td>
        <td colspan="2">
            A list of commands to be run before/after all applications.
            If any of the prep-commands fail, starting the application is aborted.
        </td>
    </tr>
    <tr>
        <td>Default</td>
        <td colspan="2">@code{}
            []
            @endcode</td>
    </tr>
    <tr>
        <td>Example</td>
        <td colspan="2">@code{}
            global_prep_cmd = [{"do":"nircmd.exe setdisplay 1280 720 32 144","elevated":true,"undo":"nircmd.exe setdisplay 2560 1440 32 144"}]
            @endcode</td>
    </tr>
</table>

### notify_pre_releases

<table>
    <tr>
        <td>Description</td>
        <td colspan="2">
            Whether to be notified of new pre-release versions of Sunshine.
        </td>
    </tr>
    <tr>
        <td>Default</td>
        <td colspan="2">@code{}
            disabled
            @endcode</td>
    </tr>
    <tr>
        <td>Example</td>
        <td colspan="2">@code{}
            notify_pre_releases = disabled
            @endcode</td>
    </tr>
</table>

### system_tray

<table>
    <tr>
        <td>Description</td>
        <td colspan="2">
            Show icon in system tray and display desktop notifications
        </td>
    </tr>
    <tr>
        <td>Default</td>
        <td colspan="2">@code{}
            enabled
            @endcode</td>
    </tr>
    <tr>
        <td>Example</td>
        <td colspan="2">@code{}
            system_tray = enabled
            @endcode</td>
    </tr>
</table>

### update_mode

<table>
    <tr>
        <td>Description</td>
        <td colspan="2">
            VipleStream §AUTO-UPDATE: automatic update checks. The server checks GitHub 3 minutes after start and then
            once a day (a HEAD request that does not use API quota). With `install`, the update is downloaded, verified
            against the release's sha256 digest and installed once nobody has streamed for 10 minutes; the server
            restarts. A version that fails to install is not retried automatically. On Linux, that automatic install
            runs only when `sudo -n` works without a password. Otherwise the package is downloaded and checked, the
            tray item stays "Install update", and `pkexec` runs only after that item is clicked. A package already
            saved with a matching sha256 is not downloaded again. On Windows, an NSIS layout also replaces
            `tools\viplestream-svc.exe` (same `.old` rollback as the other files) and, after the new service is
            running, writes `DisplayVersion` under
            `HKLM\Software\Microsoft\Windows\CurrentVersion\Uninstall\VipleStreamServer` when the new version
            string is not empty.
            <br><br>
            Developers can point one command at a fake release without changing settings or the service background
            check. Put the flag after the command: `--check-update --update-url &lt;base&gt;` or
            `--self-update --update-url &lt;base&gt;` (no local package). `&lt;base&gt;` must be
            `http://127.0.0.1…`, `http://localhost…`, or `https://…`. The process GETs `&lt;base&gt;/releases/latest`
            and expects GitHub-like JSON: `tag_name`, `assets[].name`, `browser_download_url`, and
            `digest` of `sha256:&lt;64 hex&gt;`. The flag is not read from the environment.
        </td>
    </tr>
    <tr>
        <td>Default</td>
        <td colspan="2">@code{}
            install
            @endcode</td>
    </tr>
    <tr>
        <td rowspan="3">Choices</td>
        <td>off</td>
        <td>No automatic checks (the tray icon's "Check for updates..." still works).</td>
    </tr>
    <tr>
        <td>notify</td>
        <td>Show a notification once per new version.</td>
    </tr>
    <tr>
        <td>install</td>
        <td>Notify, then install automatically when nobody is streaming. On Linux without password-less sudo, the package is downloaded and the tray item waits for a click.</td>
    </tr>
</table>

### log_upload

<table>
    <tr>
        <td>Description</td>
        <td colspan="2">
            VipleStream §LOGDROP: whether the server may send an anonymous log to the developer when a stream ends,
            or when the previous process did not exit cleanly. The report is the recent server log, the version, and
            the operating system. IP addresses, the computer name, and the user name are hidden first. It does not
            include accounts or personal data, and it is stored in the developer's Google Drive. `ask` shows the
            question once on the home page. The choice can be changed later on the settings page or the troubleshooting
            page. Each automatic trigger waits at least 6 hours, and this process sends at most 3 automatic reports
            per day. Those limits reset when the process starts. Manual upload from the troubleshooting page is
            separate. If this build has no upload URL, nothing is sent.
        </td>
    </tr>
    <tr>
        <td>Default</td>
        <td colspan="2">@code{}
            ask
            @endcode</td>
    </tr>
    <tr>
        <td rowspan="3">Choices</td>
        <td>ask</td>
        <td>Ask on the home page. Nothing is sent automatically until the user agrees.</td>
    </tr>
    <tr>
        <td>enabled</td>
        <td>Send automatically when a stream ends and after an unclean exit.</td>
    </tr>
    <tr>
        <td>disabled</td>
        <td>Do not send automatically.</td>
    </tr>
</table>

### console_reclaim

<table>
    <tr>
        <td>Description</td>
        <td colspan="2">
            VipleStream §CONSOLE-LOGIN: when nobody is at the physical console but a Remote Desktop session was
            disconnected, `/launch` and `/resume` can attach that session back to the console with `tscon` so a normal
            stream can reach the Windows sign-in screen. The default locks the screen immediately afterwards. The
            physical monitor then shows the lock screen, not the signed-in desktop. If locking fails, the session is
            disconnected again. `unlock` leaves the signed-in desktop on the physical monitor. Use `unlock` only on a
            computer nobody can reach. `off` does not attach the session. Windows only.
        </td>
    </tr>
    <tr>
        <td>Default</td>
        <td colspan="2">@code{}
            lock
            @endcode</td>
    </tr>
    <tr>
        <td rowspan="3">Choices</td>
        <td>lock</td>
        <td>Attach the disconnected session to the console, then lock it.</td>
    </tr>
    <tr>
        <td>unlock</td>
        <td>Attach the session and leave the desktop visible on the physical monitor. Only for a computer nobody can reach.</td>
    </tr>
    <tr>
        <td>off</td>
        <td>Do not attach a disconnected session.</td>
    </tr>
</table>

## Input

### controller

<table>
    <tr>
        <td>Description</td>
        <td colspan="2">
            Whether to allow controller input from the client.
        </td>
    </tr>
    <tr>
        <td>Default</td>
        <td colspan="2">@code{}
            enabled
            @endcode</td>
    </tr>
    <tr>
        <td>Example</td>
        <td colspan="2">@code{}
            controller = enabled
            @endcode</td>
    </tr>
</table>

### gamepad

<table>
    <tr>
        <td>Description</td>
        <td colspan="2">
            The type of gamepad to emulate on the host.
        </td>
    </tr>
    <tr>
        <td>Default</td>
        <td colspan="2">@code{}
            auto
            @endcode</td>
    </tr>
    <tr>
        <td>Example</td>
        <td colspan="2">@code{}
            gamepad = auto
            @endcode</td>
    </tr>
    <tr>
        <td rowspan="6">Choices</td>
        <td>ds4</td>
        <td>DualShock 4 controller (PS4)
            @note{This option applies to Windows only.}</td>
    </tr>
    <tr>
        <td>ds5</td>
        <td>DualShock 5 controller (PS5)
            @note{This option applies to FreeBSD and Linux only.}</td>
    </tr>
    <tr>
        <td>switch</td>
        <td>Switch Pro controller
            @note{This option applies to FreeBSD and Linux only.}</td>
    </tr>
    <tr>
        <td>x360</td>
        <td>Xbox 360 controller
            @note{This option applies to Windows only.}</td>
    </tr>
    <tr>
        <td>xone</td>
        <td>Xbox One controller
            @note{This option applies to FreeBSD and Linux only.}</td>
    </tr>
</table>

### ds4_back_as_touchpad_click

<table>
    <tr>
        <td>Description</td>
        <td colspan="2">
            Allow Select/Back inputs to also trigger DS4 touchpad click. Useful for clients looking to
            emulate touchpad click on Xinput devices.
            @hint{Only applies when gamepad is set to ds4 manually. Unused in other gamepad modes.}
        </td>
    </tr>
    <tr>
        <td>Default</td>
        <td colspan="2">@code{}
            enabled
            @endcode</td>
    </tr>
    <tr>
        <td>Example</td>
        <td colspan="2">@code{}
            ds4_back_as_touchpad_click = enabled
            @endcode</td>
    </tr>
</table>

### motion_as_ds4

<table>
    <tr>
        <td>Description</td>
        <td colspan="2">
            If a client reports that a connected gamepad has motion sensor support, emulate it on the
            host as a DS4 controller.
            <br>
            <br>
            When disabled, motion sensors will not be taken into account during gamepad type selection.
            @hint{Only applies when gamepad is set to auto.}
        </td>
    </tr>
    <tr>
        <td>Default</td>
        <td colspan="2">@code{}
            enabled
            @endcode</td>
    </tr>
    <tr>
        <td>Example</td>
        <td colspan="2">@code{}
            motion_as_ds4 = enabled
            @endcode</td>
    </tr>
</table>

### touchpad_as_ds4

<table>
    <tr>
        <td>Description</td>
        <td colspan="2">
            If a client reports that a connected gamepad has a touchpad, emulate it on the host
            as a DS4 controller.
            <br>
            <br>
            When disabled, touchpad presence will not be taken into account during gamepad type selection.
            @hint{Only applies when gamepad is set to auto.}
        </td>
    </tr>
    <tr>
        <td>Default</td>
        <td colspan="2">@code{}
            enabled
            @endcode</td>
    </tr>
    <tr>
        <td>Example</td>
        <td colspan="2">@code{}
            touchpad_as_ds4 = enabled
            @endcode</td>
    </tr>
</table>

### ds5_inputtino_randomize_mac

<table>
    <tr>
        <td>Description</td>
        <td colspan="2">
            Randomize the MAC-Address for the generated virtual controller.
            @hint{Only applies on linux for gamepads created as PS5-style controllers}
        </td>
    </tr>
    <tr>
        <td>Default</td>
        <td colspan="2">@code{}
            enabled
            @endcode</td>
    </tr>
    <tr>
        <td>Example</td>
        <td colspan="2">@code{}
            ds5_inputtino_randomize_mac = enabled
            @endcode</td>
    </tr>
</table>

### back_button_timeout

<table>
    <tr>
        <td>Description</td>
        <td colspan="2">
            If the Back/Select button is held down for the specified number of milliseconds,
            a Home/Guide button press is emulated.
            @tip{If back_button_timeout < 0, then the Home/Guide button will not be emulated.}
        </td>
    </tr>
    <tr>
        <td>Default</td>
        <td colspan="2">@code{}
            -1
            @endcode</td>
    </tr>
    <tr>
        <td>Example</td>
        <td colspan="2">@code{}
            back_button_timeout = 2000
            @endcode</td>
    </tr>
</table>

### keyboard

<table>
    <tr>
        <td>Description</td>
        <td colspan="2">
            Whether to allow keyboard input from the client.
        </td>
    </tr>
    <tr>
        <td>Default</td>
        <td colspan="2">@code{}
            enabled
            @endcode</td>
    </tr>
    <tr>
        <td>Example</td>
        <td colspan="2">@code{}
            keyboard = enabled
            @endcode</td>
    </tr>
</table>

### key_repeat_delay

<table>
    <tr>
        <td>Description</td>
        <td colspan="2">
            The initial delay, in milliseconds, before repeating keys. Controls how fast keys will
            repeat themselves.
        </td>
    </tr>
    <tr>
        <td>Default</td>
        <td colspan="2">@code{}
            500
            @endcode</td>
    </tr>
    <tr>
        <td>Example</td>
        <td colspan="2">@code{}
            key_repeat_delay = 500
            @endcode</td>
    </tr>
</table>

### key_repeat_frequency

<table>
    <tr>
        <td>Description</td>
        <td colspan="2">
            How often keys repeat every second.
            @tip{This configurable option supports decimals.}
        </td>
    </tr>
    <tr>
        <td>Default</td>
        <td colspan="2">@code{}
            24.9
            @endcode</td>
    </tr>
    <tr>
        <td>Example</td>
        <td colspan="2">@code{}
            key_repeat_frequency = 24.9
            @endcode</td>
    </tr>
</table>

### always_send_scancodes

<table>
    <tr>
        <td>Description</td>
        <td colspan="2">
            Sending scancodes enhances compatibility with games and apps but may result in incorrect keyboard input
            from certain clients that aren't using a US English keyboard layout.
            <br>
            <br>
            Enable if keyboard input is not working at all in certain applications.
            <br>
            <br>
            Disable if keys on the client are generating the wrong input on the host.
            @caution{Applies to Windows only.}
        </td>
    </tr>
    <tr>
        <td>Default</td>
        <td colspan="2">@code{}
            enabled
            @endcode</td>
    </tr>
    <tr>
        <td>Example</td>
        <td colspan="2">@code{}
            always_send_scancodes = enabled
            @endcode</td>
    </tr>
</table>

### key_rightalt_to_key_win

<table>
    <tr>
        <td>Description</td>
        <td colspan="2">It may be possible that you cannot send the Windows Key from Moonlight directly. In those cases it may be useful to
            make Sunshine think the Right Alt key is the Windows key.
            </td>
    </tr>
    <tr>
        <td>Default</td>
        <td colspan="2">@code{}
            disabled
            @endcode</td>
    </tr>
    <tr>
        <td>Example</td>
        <td colspan="2">@code{}
            key_rightalt_to_key_win = enabled
            @endcode</td>
    </tr>
</table>

### mouse

<table>
    <tr>
        <td>Description</td>
        <td colspan="2">
            Whether to allow mouse input from the client.
        </td>
    </tr>
    <tr>
        <td>Default</td>
        <td colspan="2">@code{}
            enabled
            @endcode</td>
    </tr>
    <tr>
        <td>Example</td>
        <td colspan="2">@code{}
            mouse = enabled
            @endcode</td>
    </tr>
</table>

### high_resolution_scrolling

<table>
    <tr>
        <td>Description</td>
        <td colspan="2">
            When enabled, Sunshine will pass through high resolution scroll events from Moonlight clients.
            <br>
            This can be useful to disable for older applications that scroll too fast with high resolution scroll
            events.
        </td>
    </tr>
    <tr>
        <td>Default</td>
        <td colspan="2">@code{}
            enabled
            @endcode</td>
    </tr>
    <tr>
        <td>Example</td>
        <td colspan="2">@code{}
            high_resolution_scrolling = enabled
            @endcode</td>
    </tr>
</table>

### native_pen_touch

<table>
    <tr>
        <td>Description</td>
        <td colspan="2">
            When enabled, Sunshine will pass through native pen/touch events from Moonlight clients.
            <br>
            This can be useful to disable for older applications without native pen/touch support.
        </td>
    </tr>
    <tr>
        <td>Default</td>
        <td colspan="2">@code{}
            enabled
            @endcode</td>
    </tr>
    <tr>
        <td>Example</td>
        <td colspan="2">@code{}
            native_pen_touch = enabled
            @endcode</td>
    </tr>
</table>

### stream_menu

<table>
    <tr>
        <td>Description</td>
        <td colspan="2">
            While a regular (non-VR) stream is running, replace the Windows power menu with a stream menu drawn
            by the host. The stream menu appears when the remote user clicks the power icon in the Start menu or
            presses Alt+F4 on the desktop, and offers: disconnect the stream (the host and the app keep running),
            quit the app and disconnect, lock, sleep, shut down, restart, and cancel. It can be used with the
            mouse or the keyboard (arrow keys, Enter, Esc to cancel).
            <br>
            <br>
            If the Windows "Shut Down Windows" dialog still shows up during a stream, it is cancelled and the
            stream menu is shown instead. The Ctrl+Alt+Del screen is not affected.
            <br>
            <br>
            Whenever the click or key press cannot be identified with certainty, it is passed to Windows
            unchanged. Disable this option to always get the regular Windows power menu.
            @caution{Applies to Windows only. VR sessions are never affected.}
        </td>
    </tr>
    <tr>
        <td>Default</td>
        <td colspan="2">@code{}
            enabled
            @endcode</td>
    </tr>
    <tr>
        <td>Example</td>
        <td colspan="2">@code{}
            stream_menu = disabled
            @endcode</td>
    </tr>
</table>

### sc_hid_auto_install

<table>
    <tr>
        <td>Description</td>
        <td colspan="2">
            Whether the server installs the Steam Controller passthrough driver by itself when a client's Steam
            Controller is first seen during a stream and the driver is not installed on this PC.
            <br>
            <br>
            The driver is normally installed by the server installer (the component is selected by default).
            When this option is disabled and the driver is missing, the client's Steam Controller is not forwarded
            and the log says so; install the driver with the server installer, or enable this option.
            @note{This option is not available in the UI.}
            @caution{Applies to Windows only.}
        </td>
    </tr>
    <tr>
        <td>Default</td>
        <td colspan="2">@code{}
            disabled
            @endcode</td>
    </tr>
    <tr>
        <td>Example</td>
        <td colspan="2">@code{}
            sc_hid_auto_install = enabled
            @endcode</td>
    </tr>
</table>

### keybindings

<table>
    <tr>
        <td>Description</td>
        <td colspan="2">
            Sometimes it may be useful to map keybindings. Wayland won't allow clients to capture the Win Key
            for example.
            @tip{See [virtual key codes](https://docs.microsoft.com/en-us/windows/win32/inputdev/virtual-key-codes)}
            @hint{keybindings needs to have a multiple of two elements.}
            @note{This option is not available in the UI. A PR would be welcome.}
        </td>
    </tr>
    <tr>
        <td>Default</td>
        <td colspan="2">@code{}
            [
              0x10, 0xA0,
              0x11, 0xA2,
              0x12, 0xA4
            ]
            @endcode</td>
    </tr>
    <tr>
        <td>Example</td>
        <td colspan="2">@code{}
            keybindings = [
              0x10, 0xA0,
              0x11, 0xA2,
              0x12, 0xA4,
              0x4A, 0x4B
            ]
            @endcode</td>
    </tr>
</table>

## Audio/Video

### audio_sink

<table>
    <tr>
        <td>Description</td>
        <td colspan="2">
            The name of the audio sink used for audio loopback.
            @tip{To find the name of the audio sink follow these instructions.
            <br>
            <br>
            **FreeBSD/Linux + pulseaudio:**
            <br>
            @code{}
            pacmd list-sinks | grep "name:"
            @endcode
            <br>
            <br>
            **FreeBSD/Linux + pipewire:**
            <br>
            @code{}
            pactl info | grep Source
            # in some causes you'd need to use the `Sink` device, if `Source` doesn't work, so try:
            pactl info | grep Sink
            @endcode
            <br>
            <br>
            **macOS:**
            <br>
            Sunshine can only access microphones on macOS due to system limitations.
            To stream system audio use
            [Soundflower](https://github.com/mattingalls/Soundflower) or
            [BlackHole](https://github.com/ExistentialAudio/BlackHole).
            <br>
            <br>
            **Windows:**
            <br>
            Enter the following command in command prompt or PowerShell.
            @code{}
            %ProgramFiles%\Sunshine\tools\audio-info.exe
            @endcode
            If you have multiple audio devices with identical names, use the Device ID instead.
            }
            @attention{If you want to mute the host speakers, use
            [virtual_sink](#virtual_sink) instead.}
        </td>
    </tr>
    <tr>
        <td>Default</td>
        <td colspan="2">Sunshine will select the default audio device.</td>
    </tr>
    <tr>
        <td>Example (FreeBSD/Linux)</td>
        <td colspan="2">@code{}
            audio_sink = alsa_output.pci-0000_09_00.3.analog-stereo
            @endcode</td>
    </tr>
    <tr>
        <td>Example (macOS)</td>
        <td colspan="2">@code{}
            audio_sink = BlackHole 2ch
            @endcode</td>
    </tr>
    <tr>
        <td>Example (Windows)</td>
        <td colspan="2">@code{}
            audio_sink = Speakers (High Definition Audio Device)
            @endcode</td>
    </tr>
</table>

### virtual_sink

<table>
    <tr>
        <td>Description</td>
        <td colspan="2">
            The audio device that's virtual, like Steam Streaming Speakers. This allows Sunshine to stream audio,
            while muting the speakers.
            @tip{See [audio_sink](#audio_sink)!}
            @tip{These are some options for virtual sound devices.
            * Stream Streaming Speakers (Linux, macOS, Windows)
              * Steam must be installed.
              * Enable [install_steam_audio_drivers](#install_steam_audio_drivers)
                or use Steam Remote Play at least once to install the drivers.
            * [Virtual Audio Cable](https://vb-audio.com/Cable) (macOS, Windows)
            }
        </td>
    </tr>
    <tr>
        <td>Default</td>
        <td colspan="2">n/a</td>
    </tr>
    <tr>
        <td>Example</td>
        <td colspan="2">@code{}
            virtual_sink = Steam Streaming Speakers
            @endcode</td>
    </tr>
</table>

### stream_audio

<table>
    <tr>
        <td>Description</td>
        <td colspan="2">
            Whether to stream audio or not. Disabling this can be useful for streaming headless displays as second monitors.
        </td>
    </tr>
    <tr>
        <td>Default</td>
        <td colspan="2">@code{}
            enabled
            @endcode</td>
    </tr>
    <tr>
        <td>Example</td>
        <td colspan="2">@code{}
            stream_audio = disabled
            @endcode</td>
    </tr>
</table>

### install_steam_audio_drivers

<table>
    <tr>
        <td>Description</td>
        <td colspan="2">
            Installs the Steam Streaming Speakers driver (if Steam is installed) to support surround sound and muting
            host audio.
            @note{This option is only supported on Windows.}
        </td>
    </tr>
    <tr>
        <td>Default</td>
        <td colspan="2">@code{}
            enabled
            @endcode</td>
    </tr>
    <tr>
        <td>Example</td>
        <td colspan="2">@code{}
            install_steam_audio_drivers = enabled
            @endcode</td>
    </tr>
</table>

### adapter_name

<table>
    <tr>
        <td>Description</td>
        <td colspan="2">
            Select the video card you want to stream.
            @tip{To find the appropriate values follow these instructions.
            <br>
            <br>
            **FreeBSD/Linux + VA-API:**
            <br>
            Unlike with *amdvce* and *nvenc*, it doesn't matter if video encoding is done on a different GPU.
            @code{}
            ls /dev/dri/renderD*  # to find all devices capable of VAAPI
            # replace ``renderD129`` with the device from above to list the name and capabilities of the device
            vainfo --display drm --device /dev/dri/renderD129 | \
              grep -E "((VAProfileH264High|VAProfileHEVCMain|VAProfileHEVCMain10).*VAEntrypointEncSlice)|Driver version"
            @endcode
            To be supported by Sunshine, it needs to have at the very minimum:
            `VAProfileH264High   : VAEntrypointEncSlice`
            <br>
            <br>
            **Windows:**
            <br>
            Enter the following command in command prompt or PowerShell.
            @code{}
            %ProgramFiles%\Sunshine\tools\dxgi-info.exe
            @endcode
            For hybrid graphics systems, DXGI reports the outputs are connected to whichever graphics
            adapter that the application is configured to use, so it's not a reliable indicator of how the
            display is physically connected.
            }
        </td>
    </tr>
    <tr>
        <td>Default</td>
        <td colspan="2">Sunshine will select the default video card.</td>
    </tr>
    <tr>
        <td>Example (FreeBSD/Linux)</td>
        <td colspan="2">@code{}
            adapter_name = /dev/dri/renderD128
            @endcode</td>
    </tr>
    <tr>
        <td>Example (Windows)</td>
        <td colspan="2">@code{}
            adapter_name = Radeon RX 580 Series
            @endcode</td>
    </tr>
</table>

### output_name

<table>
    <tr>
        <td>Description</td>
        <td colspan="2">
            Select the display number you want to stream.
            @tip{To find the appropriate values follow these instructions.
            <br>
            <br>
            **FreeBSD/Linux:**
            <br>
            During Sunshine startup, you should see the list of detected displays:
            @code{}
            Info: Detecting displays
            Info: Detected display: DVI-D-0 (id: 0) connected: false
            Info: Detected display: HDMI-0 (id: 1) connected: true
            Info: Detected display: DP-0 (id: 2) connected: true
            Info: Detected display: DP-1 (id: 3) connected: false
            Info: Detected display: DVI-D-1 (id: 4) connected: false
            @endcode
            You need to use the id value inside the parenthesis, e.g. `1`.
            <br>
            <br>
            **macOS:**
            <br>
            During Sunshine startup, you should see the list of detected displays:
            @code{}
            Info: Detecting displays
            Info: Detected display: Monitor-0 (id: 3) connected: true
            Info: Detected display: Monitor-1 (id: 2) connected: true
            @endcode
            You need to use the id value inside the parenthesis, e.g. `3`.
            <br>
            <br>
            **Windows:**
            <br>
            During Sunshine startup, you should see the list of detected displays:
            @code{}
            Info: Currently available display devices:
            [
              {
                "device_id": "{64243705-4020-5895-b923-adc862c3457e}",
                "display_name": "",
                "friendly_name": "IDD HDR",
                "info": null
              },
              {
                "device_id": "{77f67f3e-754f-5d31-af64-ee037e18100a}",
                "display_name": "",
                "friendly_name": "SunshineHDR",
                "info": null
              },
              {
                "device_id": "{daeac860-f4db-5208-b1f5-cf59444fb768}",
                "display_name": "\\\\.\\DISPLAY1",
                "friendly_name": "ROG PG279Q",
                "info": {
                  "hdr_state": null,
                  "origin_point": {
                    "x": 0,
                    "y": 0
                  },
                  "primary": true,
                  "refresh_rate": {
                    "type": "rational",
                    "value": {
                      "denominator": 1000,
                      "numerator": 119998
                    }
                  },
                  "resolution": {
                    "height": 1440,
                    "width": 2560
                  },
                  "resolution_scale": {
                    "type": "rational",
                    "value": {
                      "denominator": 100,
                      "numerator": 100
                    }
                  }
                }
              }
            ]
            @endcode
            You need to use the `device_id` value.
            }
        </td>
    </tr>
    <tr>
        <td>Default</td>
        <td colspan="2">Sunshine will select the default display.</td>
    </tr>
    <tr>
        <td>Example (FreeBSD/Linux)</td>
        <td colspan="2">@code{}
            output_name = 0
            @endcode</td>
    </tr>
    <tr>
        <td>Example (macOS)</td>
        <td colspan="2">@code{}
            output_name = 3
            @endcode</td>
    </tr>
    <tr>
        <td>Example (Windows)</td>
        <td colspan="2">@code{}
            output_name = {daeac860-f4db-5208-b1f5-cf59444fb768}
            @endcode</td>
    </tr>
</table>

### dd_configuration_option

<table>
    <tr>
        <td>Description</td>
        <td colspan="2">
            Perform mandatory verification and additional configuration for the display device.
            @note{Applies to Windows only.}
        </td>
    </tr>
    <tr>
        <td>Default</td>
        <td colspan="2">@code{}
            disabled
            @endcode</td>
    </tr>
    <tr>
        <td>Example</td>
        <td colspan="2">@code{}
            dd_configuration_option = ensure_only_display
            @endcode</td>
    </tr>
    <tr>
        <td rowspan="5">Choices</td>
        <td>disabled</td>
        <td>Perform no additional configuration (disables all `dd_` configuration options).</td>
    </tr>
    <tr>
        <td>verify_only</td>
        <td>Verify that display is active only (this is a mandatory step without any extra steps to verify display state).</td>
    </tr>
    <tr>
        <td>ensure_active</td>
        <td>Activate the display if it's currently inactive.</td>
    </tr>
    <tr>
        <td>ensure_primary</td>
        <td>Activate the display if it's currently inactive and make it primary.</td>
    </tr>
    <tr>
        <td>ensure_only_display</td>
        <td>Activate the display if it's currently inactive and disable all others.</td>
    </tr>
</table>

### dd_resolution_option

<table>
    <tr>
        <td>Description</td>
        <td colspan="2">
            Perform additional resolution configuration for the display device.
            @note{"Optimize game settings" must be enabled in Moonlight for this option to work.}
            @note{Applies to Windows only.}
        </td>
    </tr>
    <tr>
        <td>Default</td>
        <td colspan="2">@code{}auto@endcode</td>
    </tr>
    <tr>
        <td>Example</td>
        <td colspan="2">@code{}
            dd_resolution_option = manual
            @endcode</td>
    </tr>
    <tr>
        <td rowspan="3">Choices</td>
        <td>disabled</td>
        <td>Perform no additional configuration.</td>
    </tr>
    <tr>
        <td>auto</td>
        <td>Change resolution to the requested resolution from the client.</td>
    </tr>
    <tr>
        <td>manual</td>
        <td>Change resolution to the user specified one (set via [dd_manual_resolution](#dd_manual_resolution)).</td>
    </tr>
</table>

### dd_manual_resolution

<table>
    <tr>
        <td>Description</td>
        <td colspan="2">
            Specify manual resolution to be used.
            @note{[dd_resolution_option](#dd_resolution_option) must be set to `manual`}
            @note{Applies to Windows only.}
        </td>
    </tr>
    <tr>
        <td>Default</td>
        <td colspan="2">n/a</td>
    </tr>
    <tr>
        <td>Example</td>
        <td colspan="2">@code{}
            dd_manual_resolution = 1920x1080
            @endcode</td>
    </tr>
</table>

### dd_refresh_rate_option

<table>
    <tr>
        <td>Description</td>
        <td colspan="2">
            Perform additional refresh rate configuration for the display device.
            @note{Applies to Windows only.}
        </td>
    </tr>
    <tr>
        <td>Default</td>
        <td colspan="2">@code{}auto@endcode</td>
    </tr>
    <tr>
        <td>Example</td>
        <td colspan="2">@code{}
            dd_refresh_rate_option = manual
            @endcode</td>
    </tr>
    <tr>
        <td rowspan="3">Choices</td>
        <td>disabled</td>
        <td>Perform no additional configuration.</td>
    </tr>
    <tr>
        <td>auto</td>
        <td>Change refresh rate to the requested FPS value from the client.</td>
    </tr>
    <tr>
        <td>manual</td>
        <td>Change refresh rate to the user specified one (set via [dd_manual_refresh_rate](#dd_manual_refresh_rate)).</td>
    </tr>
</table>

### dd_manual_refresh_rate

<table>
    <tr>
        <td>Description</td>
        <td colspan="2">
            Specify manual refresh rate to be used.
            @note{[dd_refresh_rate_option](#dd_refresh_rate_option) must be set to `manual`}
            @note{Applies to Windows only.}
        </td>
    </tr>
    <tr>
        <td>Default</td>
        <td colspan="2">n/a</td>
    </tr>
    <tr>
        <td>Example</td>
        <td colspan="2">@code{}
            dd_manual_resolution = 120
            dd_manual_resolution = 59.95
            @endcode</td>
    </tr>
</table>

### dd_hdr_option

<table>
    <tr>
        <td>Description</td>
        <td colspan="2">
            Perform additional HDR configuration for the display device.
            @note{Applies to Windows only.}
        </td>
    </tr>
    <tr>
        <td>Default</td>
        <td colspan="2">@code{}auto@endcode</td>
    </tr>
    <tr>
        <td>Example</td>
        <td colspan="2">@code{}
            dd_hdr_option = disabled
            @endcode</td>
    </tr>
    <tr>
        <td rowspan="2">Choices</td>
        <td>disabled</td>
        <td>Perform no additional configuration.</td>
    </tr>
    <tr>
        <td>auto</td>
        <td>Change HDR to the requested state from the client if the display supports it.</td>
    </tr>
</table>

### dd_wa_hdr_toggle_delay

<table>
    <tr>
        <td>Description</td>
        <td colspan="2">
            When using virtual display device (VDD) for streaming, it might incorrectly display HDR color. Sunshine can try to mitigate this issue, by turning HDR off and then on again.<br>
            If the value is set to 0, the workaround is disabled (default). If the value is between 0 and 3000 milliseconds, Sunshine will turn off HDR, wait for the specified amount of time and then turn HDR on again. The recommended delay time is around 500 milliseconds in most cases.<br>
            DO NOT use this workaround unless you actually have issues with HDR as it directly impacts stream start time!
            @note{This option works independently of [dd_hdr_option](#dd_hdr_option)}
            @note{Applies to Windows only.}
        </td>
    </tr>
    <tr>
        <td>Default</td>
        <td colspan="2">@code{}
            0
            @endcode</td>
    </tr>
    <tr>
        <td>Example</td>
        <td colspan="2">@code{}
            dd_wa_hdr_toggle_delay = 500
            @endcode</td>
    </tr>
</table>

### dd_config_revert_delay

<table>
    <tr>
        <td>Description</td>
        <td colspan="2">
            Additional delay in milliseconds to wait before reverting configuration when the app has been closed or the last session terminated.
            Main purpose is to provide a smoother transition when quickly switching between apps.
            @note{Applies to Windows only.}
        </td>
    </tr>
    <tr>
        <td>Default</td>
        <td colspan="2">@code{}3000@endcode</td>
    </tr>
    <tr>
        <td>Example</td>
        <td colspan="2">@code{}
            dd_config_revert_delay = 1500
            @endcode</td>
    </tr>
</table>


### dd_config_revert_on_disconnect

<table>
    <tr>
        <td>Description</td>
        <td colspan="2">
            When enabled, display configuration is reverted upon disconnect of all clients instead of app close or last session termination.
            This can be useful for returning to physical usage of the host machine without closing the active app.
            @warning{Some applications may not function properly when display configuration is changed while active.}
            @note{Applies to Windows only.}
        </td>
    </tr>
    <tr>
        <td>Default</td>
        <td colspan="2">@code{}disabled@endcode</td>
    </tr>
    <tr>
        <td>Example</td>
        <td colspan="2">@code{}
            dd_config_revert_on_disconnect = enabled
            @endcode</td>
    </tr>
</table>

### dd_mode_remapping

<table>
    <tr>
        <td>Description</td>
        <td colspan="2">
            Remap the requested resolution and FPS to another display mode.<br>
            Depending on the [dd_resolution_option](#dd_resolution_option) and
            [dd_refresh_rate_option](#dd_refresh_rate_option) values, the following mapping
            groups are available:
            <ul>
                <li>`mixed` - both options are set to `auto`.</li>
                <li>
                  `resolution_only` - only [dd_resolution_option](#dd_resolution_option) is set to `auto`.
                </li>
                <li>
                  `refresh_rate_only` - only [dd_refresh_rate_option](#dd_refresh_rate_option) is set to `auto`.
                </li>
            </ul>
            For each of those groups, a list of fields can be configured to perform remapping:
            <ul>
                <li>
                  `requested_resolution` - resolution that needs to be matched in order to use this remapping entry.
                </li>
                <li>`requested_fps` - FPS that needs to be matched in order to use this remapping entry.</li>
                <li>`final_resolution` - resolution value to be used if the entry was matched.</li>
                <li>`final_refresh_rate` - refresh rate value to be used if the entry was matched.</li>
            </ul>
            If `requested_*` field is left empty, it will match <b>everything</b>.<br>
            If `final_*` field is left empty, the original value will not be remapped and either a requested, manual
            or current value is used. However, at least one `final_*` must be set, otherwise the entry is considered
            invalid.<br>
            @note{"Optimize game settings" must be enabled on client side for ANY entry with `resolution`
            field to be considered.}
            @note{First entry to be matched in the list is the one that will be used.}
            @tip{`requested_resolution` and `final_resolution` can be omitted for `refresh_rate_only` group.}
            @tip{`requested_fps` and `final_refresh_rate` can be omitted for `resolution_only` group.}
            @note{Applies to Windows only.}
        </td>
    </tr>
    <tr>
        <td>Default</td>
        <td colspan="2">@code{}
            dd_mode_remapping = {
              "mixed": [],
              "resolution_only": [],
              "refresh_rate_only": []
            }
            @endcode
        </td>
    </tr>
    <tr>
        <td>Example</td>
        <td colspan="2">@code{}
            dd_mode_remapping = {
              "mixed": [
                {
                  "requested_fps": "60",
                  "final_refresh_rate": "119.95",
                  "requested_resolution": "1920x1080",
                  "final_resolution": "2560x1440"
                },
                {
                  "requested_fps": "60",
                  "final_refresh_rate": "120",
                  "requested_resolution": "",
                  "final_resolution": ""
                }
              ],
              "resolution_only": [
                {
                  "requested_resolution": "1920x1080",
                  "final_resolution": "2560x1440"
                }
              ],
              "refresh_rate_only": [
                {
                  "requested_fps": "60",
                  "final_refresh_rate": "119.95"
                }
              ]
            }@endcode
        </td>
    </tr>
</table>

### max_bitrate

<table>
    <tr>
        <td>Description</td>
        <td colspan="2">
            The maximum bitrate (in Kbps) that Sunshine will encode the stream at. If set to 0, it will always use the bitrate requested by Moonlight.
        </td>
    </tr>
    <tr>
        <td>Default</td>
        <td colspan="2">@code{}
            0
            @endcode</td>
    </tr>
    <tr>
        <td>Example</td>
        <td colspan="2">@code{}
            max_bitrate = 5000
            @endcode</td>
    </tr>
</table>

### minimum_fps_target

<table>
    <tr>
        <td>Description</td>
        <td colspan="2">
            The lowest effective framerate a stream can reach. Many clients expect a constant stream of video frames, so
            when capture delivers no new frame within one frame interval at this rate (static screen, or content running
            below the stream's framerate), the previous frame is encoded and sent again as a duplicate.
            @note{With the default of 0 a regular desktop stream keeps sending frames at close to the full framerate the
            client requested even when nothing on screen changes. Each duplicate is encoded, sent and decoded, and
            together they are not free: a still desktop was measured at 4 to 7 Mbps in browser sessions. Set a lower
            value to save encoder time and bandwidth on static or low-framerate content.}
            @note{Browser sessions already slow down by themselves with the default of 0: after one second without a new
            frame they send 5 duplicates per second, and return to the full framerate with the next new frame. Any
            other value here applies to browser sessions as well and turns that off.}
        </td>
    </tr>
    <tr>
        <td>Default</td>
        <td colspan="2">@code{}
            0
            @endcode</td>
    </tr>
    <tr>
        <td rowspan="3">Choices</td>
        <td>0</td>
        <td>Use the framerate requested by the client as the minimum target (the full framerate, not half of it).
            Exceptions: VR sessions use 10 FPS, and event-driven capture (the XDG portal capture on Linux) uses 1 FPS.</td>
    </tr>
    <tr>
        <td>1-1000</td>
        <td>Specify your own value; it also replaces the 10 FPS used for VR sessions. A setting of 20 is recommended if
            you stream 24 or 30 FPS content. The real minimum may differ from this value, because each duplicate frame
            is sent one encode time after the wait runs out.</td>
    </tr>
</table>

### flat_fruc_srv

<table>
    <tr>
        <td>Description</td>
        <td colspan="2">
            Frame interpolation for regular (non-VR) streams. When a client asks for it (the frame
            interpolation setting on the client), the host computes motion vectors from the original
            picture before encoding and sends them with the video (H.264, HEVC and AV1). Sessions that do not
            ask for it do no extra work. When the vector work takes more than 40% of the frame interval for
            15 seconds, the host stops for a while and the client receives every frame instead; the host
            measures again after 60 seconds, then 180 and 300 seconds. When the work takes longer than a whole
            frame interval, it stops after 3 seconds and waits 300, 900 and then 1,800 seconds. New frames
            arriving late are only logged. While a client receives every frame, the host computes nothing.
            @note{Windows uses Direct3D 11; Linux uses Vulkan compute. It is not offered with software encoding
            on Windows or with NvFBC capture on Linux; clients then receive every frame.}
        </td>
    </tr>
    <tr>
        <td>Default</td>
        <td colspan="2">@code{}
            enabled
            @endcode</td>
    </tr>
    <tr>
        <td>Example</td>
        <td colspan="2">@code{}
            flat_fruc_srv = disabled
            @endcode</td>
    </tr>
    <tr>
        <td rowspan="2">Choices</td>
        <td>disabled</td>
        <td>Never compute vectors; clients that ask for it receive every frame instead.</td>
    </tr>
    <tr>
        <td>enabled</td>
        <td>Compute vectors for sessions that ask for them.</td>
    </tr>
</table>

### flat_fruc_srv_test_delay_ms

<table>
    <tr>
        <td>Description</td>
        <td colspan="2">
            Diagnostics only: add this many milliseconds after the motion vector work of every frame to
            simulate a slow host and check that [flat_fruc_srv](#flat_fruc_srv) turns itself off and back on.
            Keep it at 0 for normal use.
        </td>
    </tr>
    <tr>
        <td>Default</td>
        <td colspan="2">@code{}
            0
            @endcode</td>
    </tr>
    <tr>
        <td>Example</td>
        <td colspan="2">@code{}
            flat_fruc_srv_test_delay_ms = 20
            @endcode</td>
    </tr>
</table>

### flat_fruc_srv_test_delay_secs

<table>
    <tr>
        <td>Description</td>
        <td colspan="2">
            Diagnostics only: how long [flat_fruc_srv_test_delay_ms](#flat_fruc_srv_test_delay_ms) applies.
            0 adds the delay for the whole session; a positive value adds it only for the first that many
            seconds, so one session shows the automatic stop and the later successful retry.
        </td>
    </tr>
    <tr>
        <td>Default</td>
        <td colspan="2">@code{}
            0
            @endcode</td>
    </tr>
    <tr>
        <td>Example</td>
        <td colspan="2">@code{}
            flat_fruc_srv_test_delay_secs = 30
            @endcode</td>
    </tr>
</table>

### flat_fruc_srv_test_suppress

<table>
    <tr>
        <td>Description</td>
        <td colspan="2">
            Diagnostics only (Linux): agree to frame interpolation but send no vectors, to check that the client
            stops interpolating and asks for every frame after 2 seconds without vectors. Windows ignores it.
        </td>
    </tr>
    <tr>
        <td>Default</td>
        <td colspan="2">@code{}
            disabled
            @endcode</td>
    </tr>
    <tr>
        <td>Example</td>
        <td colspan="2">@code{}
            flat_fruc_srv_test_suppress = enabled
            @endcode</td>
    </tr>
</table>

## Network

### dev_fps_change_fail

<table>
    <tr>
        <td>Description</td>
        <td colspan="2">
            Development only: when a client changes the frame rate to this value during a session, the host acts as
            if the encoder could not be created, so that the way back to the previous frame rate can be checked.
            `0` turns it off; the range is 0 to 1000.
        </td>
    </tr>
    <tr>
        <td>Default</td>
        <td colspan="2">@code{}
            0
            @endcode</td>
    </tr>
    <tr>
        <td>Example</td>
        <td colspan="2">@code{}
            dev_fps_change_fail = 60
            @endcode</td>
    </tr>
</table>

### upnp

<table>
    <tr>
        <td>Description</td>
        <td colspan="2">
            Sunshine will attempt to open ports for streaming over the internet.
            @note{The port mappings are refreshed every 2 minutes. While no UPnP gateway can be found on the network
            (no device answers the discovery, or the one that answers is not an internet gateway), the retry interval
            grows from 2 minutes up to 30 minutes; once a gateway has been found in this run it stays at 2 minutes.
            Restart the service to retry immediately after enabling UPnP on the router.}
        </td>
    </tr>
    <tr>
        <td>Default</td>
        <td colspan="2">@code{}
            disabled
            @endcode</td>
    </tr>
    <tr>
        <td>Example</td>
        <td colspan="2">@code{}
            upnp = enabled
            @endcode</td>
    </tr>
</table>

### address_family

<table>
    <tr>
        <td>Description</td>
        <td colspan="2">
            Set the address family that Sunshine will use.
        </td>
    </tr>
    <tr>
        <td>Default</td>
        <td colspan="2">@code{}
            ipv4
            @endcode</td>
    </tr>
    <tr>
        <td>Example</td>
        <td colspan="2">@code{}
            address_family = both
            @endcode</td>
    </tr>
    <tr>
        <td rowspan="2">Choices</td>
        <td>ipv4</td>
        <td>IPv4 only</td>
    </tr>
    <tr>
        <td>both</td>
        <td>IPv4+IPv6</td>
    </tr>
</table>

### bind_address

<table>
    <tr>
        <td>Description</td>
        <td colspan="2">
            Set the IP address to bind Sunshine to. This is useful when you have multiple network interfaces
            and want to restrict Sunshine to a specific one. If not set, Sunshine will bind to all available
            interfaces (0.0.0.0 for IPv4 or :: for IPv6).
            <br><br>
            <strong>Note:</strong> The address must be valid for the system and must match the address family
            being used. When using IPv6, you can specify an IPv6 address even with address_family set to "both".
        </td>
    </tr>
    <tr>
        <td>Default</td>
        <td colspan="2">@code{}
            (empty - bind to all interfaces)
            @endcode</td>
    </tr>
    <tr>
        <td>Example (IPv4)</td>
        <td colspan="2">@code{}
            bind_address = 192.168.1.100
            @endcode</td>
    </tr>
    <tr>
        <td>Example (IPv6)</td>
        <td colspan="2">@code{}
            bind_address = 2001:db8::1
            @endcode</td>
    </tr>
    <tr>
        <td>Example (Loopback)</td>
        <td colspan="2">@code{}
            bind_address = 127.0.0.1
            @endcode</td>
    </tr>
</table>

### browser_stream

<table>
    <tr>
        <td>Description</td>
        <td colspan="2">
            Let web browsers on other devices (a car, a TV, a tablet) stream from this computer over WebRTC, without
            installing an app. The server starts a separate gateway program, `viplestream-browser`, that serves the page
            on the base port + 30 (48019 by default, TCP and UDP) and connects to the server as a local client.
            <br>
            <br>
            Pair a browser with a one-time code from the PIN page of the web UI, or run
            `viplestream-server --browser-code`. The switch on the PIN page takes effect immediately; editing the
            config file or the configuration page needs a restart.
            @note{It cannot be used while [bind_address](#bind_address) is set, because the gateway reaches the server
            on 127.0.0.1. On Windows the gateway needs its own firewall rule; the installer and
            `scripts/add-firewall-rule.bat` add it.}
        </td>
    </tr>
    <tr>
        <td>Default</td>
        <td colspan="2">@code{}
            disabled
            @endcode</td>
    </tr>
    <tr>
        <td>Example</td>
        <td colspan="2">@code{}
            browser_stream = enabled
            @endcode</td>
    </tr>
</table>

### browser_cert

<table>
    <tr>
        <td>Description</td>
        <td colspan="2">
            PEM certificate (chain) for the browser streaming page. Must be set together with
            [browser_pkey](#browser_pkey). A relative path starts at the config folder. When empty, a built-in
            self-signed certificate is used and browsers show a warning the first time.
        </td>
    </tr>
    <tr>
        <td>Default</td>
        <td colspan="2">@code{}
            (empty)
            @endcode</td>
    </tr>
    <tr>
        <td>Example</td>
        <td colspan="2">@code{}
            browser_cert = /path/to/fullchain.pem
            @endcode</td>
    </tr>
</table>

### browser_pkey

<table>
    <tr>
        <td>Description</td>
        <td colspan="2">
            PEM private key that matches [browser_cert](#browser_cert). It must not be protected with a password.
        </td>
    </tr>
    <tr>
        <td>Default</td>
        <td colspan="2">@code{}
            (empty)
            @endcode</td>
    </tr>
    <tr>
        <td>Example</td>
        <td colspan="2">@code{}
            browser_pkey = /path/to/privkey.pem
            @endcode</td>
    </tr>
</table>

### browser_public_url

<table>
    <tr>
        <td>Description</td>
        <td colspan="2">
            Address to show on the PIN page and in the output of `--browser-code`, for example when this computer is
            reached through your own domain or a reverse proxy. For display only: it does not change how the gateway
            listens. Must start with `https://` or `http://`.
        </td>
    </tr>
    <tr>
        <td>Default</td>
        <td colspan="2">@code{}
            (empty)
            @endcode</td>
    </tr>
    <tr>
        <td>Example</td>
        <td colspan="2">@code{}
            browser_public_url = https://stream.example.com/
            @endcode</td>
    </tr>
</table>

### port

<table>
    <tr>
        <td>Description</td>
        <td colspan="2">
            Set the family of ports used by Sunshine.
            Changing this value will offset other ports as shown in config UI.
        </td>
    </tr>
    <tr>
        <td>Default</td>
        <td colspan="2">@code{}
            47989
            @endcode</td>
    </tr>
    <tr>
        <td>Range</td>
        <td colspan="2">1029-65514</td>
    </tr>
    <tr>
        <td>Example</td>
        <td colspan="2">@code{}
            port = 47989
            @endcode</td>
    </tr>
</table>

### origin_web_ui_allowed

<table>
    <tr>
        <td>Description</td>
        <td colspan="2">
            The origin of the remote endpoint address that is not denied for HTTPS Web UI.
        </td>
    </tr>
    <tr>
        <td>Default</td>
        <td colspan="2">@code{}
            lan
            @endcode</td>
    </tr>
    <tr>
        <td>Example</td>
        <td colspan="2">@code{}
            origin_web_ui_allowed = lan
            @endcode</td>
    </tr>
    <tr>
        <td rowspan="3">Choices</td>
        <td>pc</td>
        <td>Only localhost may access the web ui</td>
    </tr>
    <tr>
        <td>lan</td>
        <td>Only LAN devices may access the web ui</td>
    </tr>
    <tr>
        <td>wan</td>
        <td>Anyone may access the web ui</td>
    </tr>
</table>

### csrf_allowed_origins

<table>
    <tr>
        <td>Description</td>
        <td colspan="2">
            Comma-separated list of additional allowed origins for CSRF protection. These origins will be
            appended to the default allowed origins (localhost variants and the configured web UI port).
            Requests from allowed origins can access state-changing API endpoints without CSRF tokens.
            <br><br>
            @attention{Only add origins you trust. Each origin must be a complete URL prefix
            including protocol and host (e.g., https://example.com). Port numbers are optional.}
        </td>
    </tr>
    <tr>
        <td>Default</td>
        <td colspan="2">@code{}
            (empty - uses built-in defaults: https://localhost, https://127.0.0.1, https://[::1],
            with configured UI port variants)
            @endcode</td>
    </tr>
    <tr>
        <td>Example</td>
        <td colspan="2">@code{}
            csrf_allowed_origins = https://myapp.local,https://custom.domain.com
            @endcode</td>
    </tr>
</table>

### external_ip

<table>
    <tr>
        <td>Description</td>
        <td colspan="2">
            If no external IP address is given, Sunshine will attempt to automatically detect external ip-address.
        </td>
    </tr>
    <tr>
        <td>Default</td>
        <td colspan="2">Automatic</td>
    </tr>
    <tr>
        <td>Example</td>
        <td colspan="2">@code{}
            external_ip = 123.456.789.12
            @endcode</td>
    </tr>
</table>

### lan_encryption_mode

<table>
    <tr>
        <td>Description</td>
        <td colspan="2">
            This determines when encryption will be used when streaming over your local network.
            @warning{Encryption can reduce streaming performance, particularly on less powerful hosts and clients.}
        </td>
    </tr>
    <tr>
        <td>Default</td>
        <td colspan="2">@code{}
            0
            @endcode</td>
    </tr>
    <tr>
        <td>Example</td>
        <td colspan="2">@code{}
            lan_encryption_mode = 0
            @endcode</td>
    </tr>
    <tr>
        <td rowspan="3">Choices</td>
        <td>0</td>
        <td>encryption will not be used</td>
    </tr>
    <tr>
        <td>1</td>
        <td>encryption will be used if the client supports it</td>
    </tr>
    <tr>
        <td>2</td>
        <td>encryption is mandatory and unencrypted connections are rejected</td>
    </tr>
</table>

### wan_encryption_mode

<table>
    <tr>
        <td>Description</td>
        <td colspan="2">
            This determines when encryption will be used when streaming over the Internet.
            @warning{Encryption can reduce streaming performance, particularly on less powerful hosts and clients.}
        </td>
    </tr>
    <tr>
        <td>Default</td>
        <td colspan="2">@code{}
            1
            @endcode</td>
    </tr>
    <tr>
        <td>Example</td>
        <td colspan="2">@code{}
            wan_encryption_mode = 1
            @endcode</td>
    </tr>
    <tr>
        <td rowspan="3">Choices</td>
        <td>0</td>
        <td>encryption will not be used</td>
    </tr>
    <tr>
        <td>1</td>
        <td>encryption will be used if the client supports it</td>
    </tr>
    <tr>
        <td>2</td>
        <td>encryption is mandatory and unencrypted connections are rejected</td>
    </tr>
</table>

### ping_timeout

<table>
    <tr>
        <td>Description</td>
        <td colspan="2">
            How long to wait, in milliseconds, for data from Moonlight before shutting down the stream.
        </td>
    </tr>
    <tr>
        <td>Default</td>
        <td colspan="2">@code{}
            10000
            @endcode</td>
    </tr>
    <tr>
        <td>Example</td>
        <td colspan="2">@code{}
            ping_timeout = 10000
            @endcode</td>
    </tr>
</table>

### smooth_pacing

<table>
    <tr>
        <td>Description</td>
        <td colspan="2">
            VipleStream: spread each video frame's packets across the frame interval at the stream
            bitrate x1.25 instead of sending them in a sub-millisecond near-line-rate burst.
            This can reduce packet loss on clients or networks that drop bursts (e.g. Wi-Fi or weak
            network adapters), at the cost of a few extra milliseconds of send time for large frames.
            @note{The legacy environment variable `VIPLE_SMOOTH_PACING` is a dev-only override:
            when set (non-empty) it takes precedence over this option and a `[VIPLE-DEVENV]`
            warning is written to the log at startup. Use this option for normal configuration.}
        </td>
    </tr>
    <tr>
        <td>Default</td>
        <td colspan="2">@code{}
            disabled
            @endcode</td>
    </tr>
    <tr>
        <td>Example</td>
        <td colspan="2">@code{}
            smooth_pacing = enabled
            @endcode</td>
    </tr>
</table>

### capture_phase_lock

<table>
    <tr>
        <td>Description</td>
        <td colspan="2">
            VipleStream: keep the desktop capture cadence close to the moment each frame is presented on the host.
            The capture timer and the display run on different clocks and drift apart, so without this a frame can
            wait up to one frame interval before it is picked up, and the wait changes from session to session.
            Windows only.
        </td>
    </tr>
    <tr>
        <td>Default</td>
        <td colspan="2">@code{}
            enabled
            @endcode</td>
    </tr>
    <tr>
        <td>Example</td>
        <td colspan="2">@code{}
            capture_phase_lock = disabled
            @endcode</td>
    </tr>
</table>

### media_share

<table>
    <tr>
        <td>Description</td>
        <td colspan="2">
            VipleStream: let paired clients browse and play video files on this host (the headset's video mode).
            Only sub-folders and video files are listed. Read-only unless [media_write](#media_write) is enabled.
        </td>
    </tr>
    <tr>
        <td>Default</td>
        <td colspan="2">@code{}
            enabled
            @endcode</td>
    </tr>
    <tr>
        <td>Example</td>
        <td colspan="2">@code{}
            media_share = disabled
            @endcode</td>
    </tr>
</table>

### media_dirs

<table>
    <tr>
        <td>Description</td>
        <td colspan="2">
            VipleStream: the folders [media_share](#media_share) offers to paired clients, separated by commas.
            When this is not set, only one default folder is shared: the Public Videos folder on Windows
            (`%PUBLIC%\Videos`), `~/Videos` on Linux. A single `*` shares every local and removable drive
            (`/` on Linux).
            @note{Before 2.0.134 the default was the whole PC. Sharing anything other than the default folder
            now has to be set here, on the host.}
            @note{On Windows, list the folder itself. A folder that is, or is inside, a link to another folder
            (a junction or a symbolic link) is not shared.}
        </td>
    </tr>
    <tr>
        <td>Default</td>
        <td colspan="2">@code{}
            (not set: the default folder only)
            @endcode</td>
    </tr>
    <tr>
        <td>Example</td>
        <td colspan="2">@code{}
            media_dirs = D:\Movies,E:\Recordings
            @endcode</td>
    </tr>
</table>

### media_write

<table>
    <tr>
        <td>Description</td>
        <td colspan="2">
            VipleStream: let paired clients create folders and copy, move and delete items inside the folders
            [media_share](#media_share) offers (the file manager in the headset's video mode). Nothing is ever
            overwritten, links are not followed, and deleting is permanent (no recycle bin).
            Drives shared with `media_dirs = *` stay read-only even when this is enabled.
            @warning{Every paired device can then change or delete the shared files.}
        </td>
    </tr>
    <tr>
        <td>Default</td>
        <td colspan="2">@code{}
            disabled
            @endcode</td>
    </tr>
    <tr>
        <td>Example</td>
        <td colspan="2">@code{}
            media_write = enabled
            @endcode</td>
    </tr>
</table>

### steam_switch

<table>
    <tr>
        <td>Description</td>
        <td colspan="2">
            VipleStream: which paired devices may switch the Steam account that is signed in on the host
            (the account menu in the client's app list). Switching restarts Steam, which closes a running game.
            Whatever this is set to, while an app is running only the device that started it, or a device
            marked Admin in the Web UI, can switch; nobody else can switch during another device's VR session.
        </td>
    </tr>
    <tr>
        <td>Default</td>
        <td colspan="2">@code{}
            paired
            @endcode</td>
    </tr>
    <tr>
        <td>Example</td>
        <td colspan="2">@code{}
            steam_switch = admin
            @endcode</td>
    </tr>
    <tr>
        <td rowspan="3">Choices</td>
        <td>paired</td>
        <td>Any paired device.</td>
    </tr>
    <tr>
        <td>admin</td>
        <td>Only devices marked Admin (Web UI, Troubleshooting page). Other devices do not see the account menu.</td>
    </tr>
    <tr>
        <td>disabled</td>
        <td>Nobody. The account menu is hidden on every client.</td>
    </tr>
</table>

### vr_hotspot_borrow_wifi

<table>
    <tr>
        <td>Description</td>
        <td colspan="2">
            When a Steam Frame opens its hotspot for a VR session and this host has no idle Wi-Fi adapter, use the adapter that is
            connected to another network as the dedicated second link, as long as the client reaches this host over a different
            connection (for example wired). The adapter is reconnected to its original network when the stream ends.
            @note{Linux only.}
        </td>
    </tr>
    <tr>
        <td>Default</td>
        <td colspan="2">@code{}
            enabled
            @endcode</td>
    </tr>
    <tr>
        <td>Example</td>
        <td colspan="2">@code{}
            vr_hotspot_borrow_wifi = disabled
            @endcode</td>
    </tr>
    <tr>
        <td rowspan="2">Choices</td>
        <td>enabled</td>
        <td>Borrow a connected adapter when no idle one is available.</td>
    </tr>
    <tr>
        <td>disabled</td>
        <td>Only use idle Wi-Fi adapters.</td>
    </tr>
</table>

## VR (VipleStream 2.0)

### vr_pcvr

<table>
    <tr>
        <td>Description</td>
        <td colspan="2">
            VipleStream 2.0: whether this host accepts PCVR sessions (a VipleStream VR client launching
            with `vr=1`). When disabled, VR launches are rejected with `VR_DISABLED` and `/serverinfo`
            does not advertise the PCVR capability. Normal (non-VR) streaming is not affected by this option:
            the synthesized "SteamVR Home" app is only listed for VR clients, and the SteamVR driver is only
            deployed and registered when a VR session starts. A host without SteamVR installed never advertises
            PCVR, even when this is `enabled`.
            @note{Only supported on Windows hosts. On Linux and macOS PCVR is always unavailable regardless
            of this option.}
            @warning{`stub` is for development and protocol validation only: there is no SteamVR driver yet,
            the VR session simply captures the current desktop and echoes the client's latest head pose back
            in every frame. Do not enable it on hosts used for normal streaming.}
        </td>
    </tr>
    <tr>
        <td>Default</td>
        <td colspan="2">@code{}
            enabled
            @endcode</td>
    </tr>
    <tr>
        <td>Example</td>
        <td colspan="2">@code{}
            vr_pcvr = disabled
            @endcode</td>
    </tr>
    <tr>
        <td rowspan="3">Choices</td>
        <td>disabled</td>
        <td>Reject VR sessions. VipleStream 2.0.0 shipped with this as the default.</td>
    </tr>
    <tr>
        <td>enabled</td>
        <td>Accept VR sessions: the server deploys and registers its SteamVR driver, starts SteamVR and streams it.</td>
    </tr>
    <tr>
        <td>stub</td>
        <td>Accept VR sessions in development stub mode (desktop capture + pose echo, no SteamVR).</td>
    </tr>
</table>

### vr_linux_capture

<table>
    <tr>
        <td>Description</td>
        <td colspan="2">
            Experimental Linux PCVR capture (VXR1 ring and CUDA NVENC). Default is `disabled`, so a Linux
            server does not advertise the PCVR capability and does not list the "Linux VR Capture" app.
            Turn it on only together with `vr_pcvr = enabled`, and only when `vr_bgra_to_nv12.ptx` is
            next to the server executable. Parsed on every platform; only Linux reads it. Windows behavior
            does not change.
            @note{Linux only. Experimental. Default off.}
        </td>
    </tr>
    <tr>
        <td>Default</td>
        <td colspan="2">@code{}
            disabled
            @endcode</td>
    </tr>
    <tr>
        <td>Example</td>
        <td colspan="2">@code{}
            vr_linux_capture = enabled
            @endcode</td>
    </tr>
    <tr>
        <td rowspan="2">Choices</td>
        <td>disabled</td>
        <td>Do not advertise Linux PCVR.</td>
    </tr>
    <tr>
        <td>enabled</td>
        <td>Advertise PCVR when the PTX file sits beside the executable.</td>
    </tr>
</table>

### vr_linux_capture_socket

<table>
    <tr>
        <td>Description</td>
        <td colspan="2">
            Path of the socket the experimental Linux PCVR capture listens on. Leave it empty for the default,
            `$XDG_RUNTIME_DIR/viple-vr/capture.sock`. Set it when a second server runs on the same machine, for
            example a test server next to the installed one: two servers on the same path take the socket from
            each other. The capture side (the Vulkan layer or the compositor) must be pointed at the same path.
            Must be an absolute path that fits in a Unix socket address (107 bytes).
            @note{Linux only. Experimental.}
        </td>
    </tr>
    <tr>
        <td>Default</td>
        <td colspan="2">@code{}
            (empty)
            @endcode</td>
    </tr>
    <tr>
        <td>Example</td>
        <td colspan="2">@code{}
            vr_linux_capture_socket = /run/user/1000/viple-vr-test/capture.sock
            @endcode</td>
    </tr>
</table>

### vr_intra_refresh_frames

<table>
    <tr>
        <td>Description</td>
        <td colspan="2">
            VipleStream 2.0: length, in frames, of the intra-refresh wave the encoder starts when a VR client
            reports lost frames. Shorter waves recover faster but produce larger frames while refreshing.
            Accepted range is 2 to 60; invalid values are ignored with a warning in the log.
            @note{Applies to VR sessions only, and only when the encoder supports on-demand intra refresh
            (NVIDIA NVENC on Windows). Otherwise lost frames are recovered with an IDR frame.}
        </td>
    </tr>
    <tr>
        <td>Default</td>
        <td colspan="2">@code{}
            8
            @endcode</td>
    </tr>
    <tr>
        <td>Example</td>
        <td colspan="2">@code{}
            vr_intra_refresh_frames = 8
            @endcode</td>
    </tr>
</table>

### vr_intra_refresh_safety_ms

<table>
    <tr>
        <td>Description</td>
        <td colspan="2">
            VipleStream 2.0: interval, in milliseconds, of the periodic intra refresh used as a slow safety net
            for VR sessions, in case a lost frame is never reported. `0` disables the periodic refresh.
            Otherwise the accepted range is 500 to 10000; invalid values are ignored with a warning in the log.
            @note{Applies to VR sessions only.}
        </td>
    </tr>
    <tr>
        <td>Default</td>
        <td colspan="2">@code{}
            2000
            @endcode</td>
    </tr>
    <tr>
        <td>Example</td>
        <td colspan="2">@code{}
            vr_intra_refresh_safety_ms = 2000
            @endcode</td>
    </tr>
</table>

### vr_vsync_to_photons_us

<table>
    <tr>
        <td>Description</td>
        <td colspan="2">
            VipleStream 2.0: the headset's "seconds from vsync to photons", in microseconds, reported to SteamVR.
            SteamVR predicts the head pose a game renders with up to this point in time. A streamed frame is
            shown on the headset only after encoding, transport and decoding, so the default is adaptive: a
            session starts at one display period of the headset plus 30 ms (or a value learned in an earlier
            session), and the server then adjusts it from the pose lag the client measures. Any value from 1000
            to 200000 pins it and disables the adjustment. `0` selects the adaptive behaviour.
            @note{Applies to VR sessions only.}
        </td>
    </tr>
    <tr>
        <td>Default</td>
        <td colspan="2">@code{}
            0
            @endcode</td>
    </tr>
    <tr>
        <td>Example</td>
        <td colspan="2">@code{}
            vr_vsync_to_photons_us = 44000
            @endcode</td>
    </tr>
</table>

### vr_latch_mode

<table>
    <tr>
        <td>Description</td>
        <td colspan="2">
            VipleStream 2.0: controller that locks the server's frame pacing to the headset's display, using the
            client's LATCH reports (how early each new frame was ready before the headset latched it).
            `legacy` is the original controller. `v2` treats the reported value as a phase modulo one display
            period (a frame that misses a latch by δ is reported as one period minus δ), ignores repeated and
            out-of-range reports, stops integrating while the output is saturated, and aims at
            [vr_latch_target_pct](#vr_latch_target_pct) of the period. Its phase estimate is the circular median
            of the last 7 reports (a few frames that just missed a latch no longer pull it towards a false balance
            point). `v2` removes the periodic phase slips
            (a burst of repeated frames every 30 to 60 seconds) seen with `legacy` on Wi-Fi.
            `v3` (experimental) takes the phase as the circular median of the last few reports and steers along
            the shortest way round to the target, so reports that straddle the latch edge no longer cancel
            out. It ignores reports while frames are not arriving at the negotiated rate (start-up, loading
            screens, a frozen picture: only the learned clock difference is applied then), and keeps the clock
            difference it has learned between the two machines when the reports
            pause (the proportional part is dropped after 2 seconds, the learned part only starts to decay after
            60 seconds) and reuses it as the starting point of the next session. Its target can be set separately
            with [vr_latch_target_v3_pct](#vr_latch_target_v3_pct), and
            [vr_latch_acquire](#vr_latch_acquire) lets it move the phase in one timed step instead of drifting
            there at 200 ppm.
            @note{Applies to VR sessions only. Default `v2` since 2.0.30 (used on the headset for weeks). Servers older
            than the one that introduced `v3` treat it as an invalid value and fall back to `legacy`: set the
            option back to `v2` before downgrading.}
        </td>
    </tr>
    <tr>
        <td>Default</td>
        <td colspan="2">@code{}
            v2
            @endcode</td>
    </tr>
    <tr>
        <td>Example</td>
        <td colspan="2">@code{}
            vr_latch_mode = v2
            @endcode</td>
    </tr>
</table>

### vr_latch_target_pct

<table>
    <tr>
        <td>Description</td>
        <td colspan="2">
            VipleStream 2.0: target margin of [vr_latch_mode](#vr_latch_mode) `v2`, as a percentage of the display
            period: how long a new frame should be ready before the headset latches it. A larger margin absorbs
            more arrival jitter (fewer repeated frames) at the cost of the same amount of extra latency.
            The accepted range is 25 to 65; invalid values are ignored with a warning in the log.
            @note{Applies to VR sessions with `vr_latch_mode = v2`, and with `vr_latch_mode = v3` unless
            [vr_latch_target_v3_pct](#vr_latch_target_v3_pct) is set.}
        </td>
    </tr>
    <tr>
        <td>Default</td>
        <td colspan="2">@code{}
            55
            @endcode</td>
    </tr>
    <tr>
        <td>Example</td>
        <td colspan="2">@code{}
            vr_latch_target_pct = 50
            @endcode</td>
    </tr>
</table>

### vr_latch_target_v3_pct

<table>
    <tr>
        <td>Description</td>
        <td colspan="2">
            VipleStream 2.0: target margin of [vr_latch_mode](#vr_latch_mode) `v3`, as a percentage of the display
            period. `0` uses [vr_latch_target_pct](#vr_latch_target_pct). Otherwise the accepted range is 25 to
            65; invalid values are ignored with a warning in the log. Values above 50 leave less room on the
            other side: a frame that arrives early by more than the remaining part of the period takes the
            previous display slot, and the slot after it then repeats a frame. Look at the client's early/late
            statistics before going above 50.
            @note{Applies to VR sessions with `vr_latch_mode = v3` only.}
        </td>
    </tr>
    <tr>
        <td>Default</td>
        <td colspan="2">@code{}
            0
            @endcode</td>
    </tr>
    <tr>
        <td>Example</td>
        <td colspan="2">@code{}
            vr_latch_target_v3_pct = 55
            @endcode</td>
    </tr>
</table>

### vr_latch_ab

<table>
    <tr>
        <td>Description</td>
        <td colspan="2">
            Development only: alternate between two pacing controller settings within one VR session, so they can
            be compared under the same conditions (two sessions with the same settings differ by more than the
            effect being measured). Format: `<seconds>:<mode>:<target%>`. Every `<seconds>` (20 to 600) the
            controller switches between the configured [vr_latch_mode](#vr_latch_mode) and target, and the
            mode (`legacy`, `v2` or `v3`) and target (25 to 50, or 25 to 65 for `v3`) given here. The learned
            clock difference is kept across a switch; the phase is measured afresh (a
            [vr_latch_acquire](#vr_latch_acquire) step that is under way at that moment is not judged). A log line
            (`[VIPLE-VR-LATCH] ab -> ...`) marks each switch; ignore the first 10 seconds after it.
            @note{Leave empty outside of testing. A value that cannot be parsed is reported in the log when a VR
            session starts and is then ignored.}
        </td>
    </tr>
    <tr>
        <td>Default</td>
        <td colspan="2">@code{}
            (empty)
            @endcode</td>
    </tr>
    <tr>
        <td>Example</td>
        <td colspan="2">@code{}
            vr_latch_ab = 60:v2:50
            @endcode</td>
    </tr>
</table>

### vr_direct_kick

<table>
    <tr>
        <td>Description</td>
        <td colspan="2">
            VipleStream 2.0 (experimental): when SteamVR passes the game's image straight to the VR driver, its
            compositor can settle into a timing where every virtual vsync presents a frame the game finished one
            period earlier. That costs one extra refresh period of latency (16.7 ms at 60 Hz) and, at 60 Hz, it
            stays that way; it typically starts after the game stalled for a second or the SteamVR dashboard was
            opened and closed on the host. With this option enabled the host watches two things: where each
            present falls within the vsync period, and how old the head pose behind each captured frame is when
            that frame is presented (the late timing adds most of a refresh period to that age: about 13 ms at
            60 Hz). Once both have shown the late timing for 3 seconds, it lets the driver's present call return
            immediately for a moment (1.25 refresh periods, at least 20 and at most 40 ms). The compositor then
            runs one extra round, uses up the queued frame and goes back to waiting for the game's current
            frame. The driver's vsync schedule does not advance during that time, so the phase is unchanged
            afterwards; a few extra frames are produced each time.
            The pose age is only known while a stream is being captured and its frames can be matched to a head
            pose sent by the client; without it nothing is done. It is required because the position of the
            present alone cannot tell the late timing from SteamVR showing its own image while a game is still
            loading: on 2026-10-11 that caused three attempts in a row that changed nothing. All three happened
            while the client was away (disconnected with no head poses arriving, or with no stream being
            captured), so there was no pose age at all; in the parts of the same loading screen where head poses
            were still arriving, the pose age stayed at its normal value (2.7 to 5.2 ms were measured, against
            17.7 to 20.7 ms in the late timing at 60 Hz). The host now leaves both cases alone.
            Two seconds later the host checks the result. If nothing changed it tries again after 10, 30, 90 and
            then every 300 seconds, as long as the timing is still the late one. It stops for the rest of the
            driver connection after 20 attempts, or when the game's frames turn out to take more than 80% of the
            period (then the late timing is not clearly worse and the host leaves it alone).
            It only acts when the host's refresh period is 11 ms or longer (about 90 Hz and below, for example a
            half-rate stream at 60 Hz); at 120 Hz the late timing ends by itself. While this option is enabled,
            the driver handshake carries the development flag that makes the driver accept that pacing mode. Log
            lines starting with `[VIPLE-VR-KICK]` mark each attempt and its result; a `not kicking` line (at most
            once a minute) shows when the position of the present alone looked late for 3 seconds but the pose
            age did not confirm it, or was not available.
            Accepts `enabled`/`disabled` like the on/off options below.
            @note{Windows hosts with `vr_pcvr = enabled` only. The thresholds come from sessions recorded on
            2026-10-10 and 2026-10-11. The detection ran in live sessions on 2026-10-10 while it looked at the
            position of the present only; the pose-age condition added on 2026-10-11 has only run in unit tests
            so far. With a headset that lies still and unattended the pose age is not reliable, so the late
            timing may go undetected in such a test. The pose-age threshold (5.5 ms plus half a refresh period)
            rests on measurements at 60 Hz only, where it lies 6.1 ms above the normal range and 3.9 ms below
            the late one; at 72 and 90 Hz it is extrapolated and the margin on the late side shrinks to about
            2.4 and 1.0 ms, so the late timing may go undetected there as well (the `not kicking` line shows
            how close it was).}
        </td>
    </tr>
    <tr>
        <td>Default</td>
        <td colspan="2">@code{}
            disabled
            @endcode</td>
    </tr>
    <tr>
        <td>Example</td>
        <td colspan="2">@code{}
            vr_direct_kick = enabled
            @endcode</td>
    </tr>
</table>

### vr_dev_kick_every_s

<table>
    <tr>
        <td>Description</td>
        <td colspan="2">
            Development only: every this many seconds, let the VR driver's present call return immediately for
            [vr_dev_kick_ms](#vr_dev_kick_ms) milliseconds instead of waiting for the next virtual vsync. This is the
            experiment behind moving the SteamVR compositor from the timing where it presents a frame the game
            finished one period earlier (one extra period of latency) back to the timing where it waits for the
            game's current frame. The driver's vsync schedule does not advance during that time, so the phase is
            unchanged afterwards. While this option is set, the driver handshake carries the development flag that
            makes the driver accept that pacing mode. A log line (`[VIPLE-VR-KICK] ...`) marks each one. The
            extra frames are counted separately (`freeRun` in the `[VIPLE-VR-DRV] timing 10s` line) and do not
            disturb the Present cadence that [vr_capture_overload](#vr_capture_overload) looks at.
            It can be combined with [vr_direct_kick](#vr_direct_kick): the automatic detection ignores the half
            second after a timed step, does not count it as a success or a failure of its own, and waits at least
            5 seconds after it before making an attempt itself.
            @note{Leave at 0 outside of testing: a few extra frames are produced each time. Accepted values: 0,
            or 5 to 600.}
        </td>
    </tr>
    <tr>
        <td>Default</td>
        <td colspan="2">@code{}
            0
            @endcode</td>
    </tr>
    <tr>
        <td>Example</td>
        <td colspan="2">@code{}
            vr_dev_kick_every_s = 45
            @endcode</td>
    </tr>
</table>

### vr_dev_kick_ms

<table>
    <tr>
        <td>Description</td>
        <td colspan="2">
            Development only: how long each [vr_dev_kick_every_s](#vr_dev_kick_every_s) step lasts, in
            milliseconds (1 to 200). It has to be longer than one refresh period for the driver to see it.
        </td>
    </tr>
    <tr>
        <td>Default</td>
        <td colspan="2">@code{}
            20
            @endcode</td>
    </tr>
    <tr>
        <td>Example</td>
        <td colspan="2">@code{}
            vr_dev_kick_ms = 20
            @endcode</td>
    </tr>
</table>

### vr_dev_rawdump

<table>
    <tr>
        <td>Description</td>
        <td colspan="2">
            Development only: save raw VR frames for offline encoder comparisons. The value is
            `<startSec>:<frames>`: starting that many seconds after the first VR frame, the next `<frames>`
            frames handed over by the SteamVR driver (before encoding, 8-bit BGRA at the stream's packed size)
            are copied on the GPU and, once all are captured, written to
            `rawdump_<width>x<height>_<frames>f.bgra` in the config directory (each frame width × height × 4 bytes,
            rows without padding). Capture stops for a few seconds while the file is written. Only one dump is
            made per server process. Needs a lot of memory: 144 frames at 4608x2304 are about 6 GB.
        </td>
    </tr>
    <tr>
        <td>Default</td>
        <td colspan="2">@code{}
            (empty: off)
            @endcode</td>
    </tr>
    <tr>
        <td>Example</td>
        <td colspan="2">@code{}
            vr_dev_rawdump = 40:144
            @endcode</td>
    </tr>
</table>

### vr_latch_acquire

<table>
    <tr>
        <td>Description</td>
        <td colspan="2">
            VipleStream 2.0: let [vr_latch_mode](#vr_latch_mode) `v3` (and `v2` at session start) correct a large phase error
            in one timed step. When the measured phase is more than 15% of the period away from the target
            (after start-up, or when the host's frame pipeline suddenly takes longer, for example when a game
            starts rendering), the server changes the virtual vsync period by
            [vr_latch_acquire_ppm](#vr_latch_acquire_ppm) for exactly as long as it takes to cover the error
            (3 ms at 4000 ppm takes 0.75 seconds), then returns to the normal period and measures again; one
            follow-up step is allowed if more than 12% is left. Without it the controller can only move the
            phase by about 0.2 ms per second. No reports are used and the period is left alone while a step is
            in progress and for 250 ms after it. A round of steps that does not bring the error within 15%
            only delays the next attempt (5 seconds, doubling up to 60); at most 8 steps are made per minute.
            If frames stop arriving at the negotiated rate (or the reports stop) before a step could be
            measured, that step is not judged at all (`void` in the log) and the next measurement starts a
            new round.
            Accepts `enabled`/`disabled` like the on/off options below.
            With `vr_latch_mode = v2` (the mode that also has [vr_buffer_refill](#vr_buffer_refill)) the same
            timed step is taken when the last 5 reports agree (spread under a third of the period) and their
            median is more than 15% of the period away from the target; there is no follow-up step or backoff,
            only a 1.5 second gap after each step and the limit of 8 steps per minute. In v2 this only works at
            the start of a session: once the session is at least 30 seconds old and the smoothed error has stayed
            within 15% for 10 seconds in a row, it is switched off until the display refresh rate changes
            (logged as `opening acquire closed`). This roughly halves the repeated/skipped frames of the first
            40 seconds after a game starts rendering (headset test 2026-10-31, 144 Hz); left on for the whole
            session it kept stepping on normal arrival jitter.
            @note{Has no effect with `vr_latch_mode = legacy`. SteamVR and games see the frame period change by
            up to 0.5% during a step.}
        </td>
    </tr>
    <tr>
        <td>Default</td>
        <td colspan="2">@code{}
            enabled
            @endcode</td>
    </tr>
    <tr>
        <td>Example</td>
        <td colspan="2">@code{}
            vr_latch_acquire = enabled
            @endcode</td>
    </tr>
</table>

### vr_buffer_refill

<table>
    <tr>
        <td>Description</td>
        <td colspan="2">
            VipleStream 2.0: keep the headset's one-frame buffer (the client's `--vr-buffer-frames 1`, on by
            default) filled. When the delay along the path steps up by a few milliseconds, the buffer absorbs it
            and is left empty; getting it back needs the host to send one extra frame, which the latch controller
            cannot see a need for on its own. With this option, when the client reports that it showed the newest
            frame (an empty buffer) for at least 90% of the frames in each of 2 seconds in a row, the server
            shortens the virtual vsync period by 4500 ppm for exactly one stream frame period (1.5 seconds at
            144 Hz; at most 2 seconds), so the host produces one extra frame and the headset receives two frames
            in one refresh: the buffer is filled again without a repeated or skipped frame. Reports are ignored
            and the period is left alone while this is in progress and for 500 ms after it. Another refill waits
            at least 5 seconds, doubling up to 60 seconds while the buffer stays empty.
            Accepts `enabled`/`disabled` like the on/off options below.
            @note{Only has an effect with `vr_latch_mode = v2`, and only with clients from 2026-10-29 on (older
            clients do not report the buffer).}
        </td>
    </tr>
    <tr>
        <td>Default</td>
        <td colspan="2">@code{}
            enabled
            @endcode</td>
    </tr>
    <tr>
        <td>Example</td>
        <td colspan="2">@code{}
            vr_buffer_refill = disabled
            @endcode</td>
    </tr>
</table>

### vr_mic

<table>
    <tr>
        <td>Description</td>
        <td colspan="2">
            VipleStream §VR-MIC: send the headset microphone to the host during a PC VR session. The host writes it into
            the "Steam Streaming Microphone" virtual device that Steam installs; select
            "Microphone (Steam Streaming Microphone)" in the game or voice chat app. Only advertised when that device
            exists (Windows host with Steam installed).
        </td>
    </tr>
    <tr>
        <td>Default</td>
        <td colspan="2">@code{}
            enabled
            @endcode</td>
    </tr>
    <tr>
        <td>Example</td>
        <td colspan="2">@code{}
            vr_mic = disabled
            @endcode</td>
    </tr>
</table>

### vr_padmode

<table>
    <tr>
        <td>Description</td>
        <td colspan="2">
            VipleStream 2.0: Xbox controller mode for games that do not use VR controllers. Some VR games
            (racing games such as Assetto Corsa, Assetto Corsa Competizione and GRIP) only read a gamepad or a
            wheel, so the headset's controllers do nothing in them. When the SteamVR scene application is a Steam
            game whose store page does not list "Tracked Controller Support", the server plugs in a virtual
            Xbox 360 controller (needs ViGEmBus) and feeds it from both headset controllers: right A/B/X/Y,
            left d-pad, bumpers to LB/RB, triggers to LT/RT, sticks (and stick clicks) to LS/RS, right menu to
            Start and left view to Back. Grips and the system button are not mapped and the VR controllers keep
            working in SteamVR. Holding both menu buttons for 2 seconds switches the mode by hand and remembers the
            choice for that game. Store lookups and choices are kept in `vr_padmode.json` next to this file; when
            the store cannot be reached, or for non-Steam games, the VR controllers are used.
            Accepts `enabled`/`disabled` like the on/off options below.
        </td>
    </tr>
    <tr>
        <td>Default</td>
        <td colspan="2">@code{}
            enabled
            @endcode</td>
    </tr>
    <tr>
        <td>Example</td>
        <td colspan="2">@code{}
            vr_padmode = disabled
            @endcode</td>
    </tr>
</table>

### vr_shortcuts

<table>
    <tr>
        <td>Description</td>
        <td colspan="2">
            VipleStream §VR-SHORTCUT: treat an installed Steam game as a VR game even when it is not in
            Steam's `steamapps.vrmanifest`, and optionally pass launch arguments. Separate entries with
            semicolons. Each entry is `&lt;app id&gt;[,&lt;pad&gt;] [arguments]`. `&lt;pad&gt;` is `auto`
            (the default: the existing [vr_padmode](#vr_padmode) check), `vr` (always use VR controllers;
            do not plug in the virtual Xbox pad), `xbox` (always use the virtual Xbox pad), or `touch`
            (VR controllers, presented to SteamVR as Oculus Touch for this session; use it for games made
            VR by an injector such as UEVR, whose binding list has no Steam Frame controller, so no button
            reaches the game otherwise. SteamVR is restarted when the controller type changes).
            Examples: `593600,vr -pixarkvr` and `593600 -pixarkvr; 12345,xbox`.
            Arguments are passed only when a VR session starts the game through Steam
            (`steam.exe -applaunch &lt;id&gt; &lt;arguments&gt;`). The game's normal 2D launch
            (`steam://rungameid/&lt;id&gt;`) is unchanged. An invalid entry is skipped and a warning is
            written to the log. If the same app id appears twice, the first entry is kept.
            Set it on the host web UI (VR tab) or in `sunshine.conf`.
            @note{Only a Windows host launches PC VR games. Other platforms still accept the value.}
        </td>
    </tr>
    <tr>
        <td>Default</td>
        <td colspan="2">@code{}
            (empty)
            @endcode</td>
    </tr>
    <tr>
        <td>Example</td>
        <td colspan="2">@code{}
            vr_shortcuts = 593600,vr -pixarkvr
            @endcode</td>
    </tr>
</table>

### vr_launch_hooks

<table>
    <tr>
        <td>Description</td>
        <td colspan="2">
            VipleStream §VR-LAUNCH-HOOK: after a VR session starts a Steam game, run a command for flat
            games that only become VR once a third-party injector (for example UEVR) attaches. Separate
            entries with `;;`. Each entry is `&lt;app id&gt;|&lt;when&gt;|&lt;command line&gt;`.
            `&lt;when&gt;` is `exe:&lt;process name&gt;[+&lt;seconds&gt;]` (run as soon as that process
            exists, optionally that many seconds later; recommended) or a plain number of seconds after the
            launch command (0-600). While a session is active the host also turns off SteamVR's desktop game
            theater, and when the session ends it closes the injected game before SteamVR goes to standby
            (an injected game otherwise crashes and leaves a crash dialog on the host).
            The command is written by the host owner and is run unchanged, as the logged-in user on the host
            (the console user), the same trust level as an application command.
            Set it on the host web UI (VR tab) or in `sunshine.conf`.
            @note{Only a Windows host launches PC VR games. Other platforms accept the value and ignore it.}
        </td>
    </tr>
    <tr>
        <td>Default</td>
        <td colspan="2">@code{}
            (empty)
            @endcode</td>
    </tr>
    <tr>
        <td>Example</td>
        <td colspan="2">@code{}
            vr_launch_hooks = 1623730|exe:Palworld-Win64-Shipping.exe+8|schtasks /run /tn MyUevrInject
            @endcode</td>
    </tr>
</table>

### vr_latch_acquire_ppm

<table>
    <tr>
        <td>Description</td>
        <td colspan="2">
            VipleStream 2.0: how far a [vr_latch_acquire](#vr_latch_acquire) step changes the virtual vsync
            period, in parts per million (4000 ppm is 33 µs per frame at 120 Hz). A smaller value makes each
            step take proportionally longer. The accepted range is 1000 to 5000; invalid values are ignored with
            a warning in the log. A step lasts at most 1.5 seconds and a round is at most two steps, so one
            round moves the phase by at most 3 µs per ppm (6 ms at 2000 ppm). Below about 1300 ppm at 90 Hz
            (1650 ppm at 72 Hz) a start half a period away from the target does not fit in one round: that
            round is logged as failed even though every step moved as asked, and the rest is left to the
            normal 200 ppm tracking and, if still needed after the 5 second back-off, another round. 2000 and
            above is enough down to 60 Hz.
            @note{Only has an effect with `vr_latch_mode = v3` and `vr_latch_acquire = enabled`.}
        </td>
    </tr>
    <tr>
        <td>Default</td>
        <td colspan="2">@code{}
            4000
            @endcode</td>
    </tr>
    <tr>
        <td>Example</td>
        <td colspan="2">@code{}
            vr_latch_acquire_ppm = 2000
            @endcode</td>
    </tr>
</table>

@note{The on/off VR options ([vr_direct_kick](#vr_direct_kick) and [vr_latch_acquire](#vr_latch_acquire) above and
`vr_ctrl_pose_offset`, `vr_angvel_local`, `vr_abr_fast`, `vr_hotspot_autoconnect`, `vr_haptic_redundancy`, `vr_multilink_hotadd`, `vr_multilink_ctrl`, `vr_multilink_repair`, `vr_multilink_repair_rtt`,
`vr_capture_late` below, and `vr_head_smooth`) accept `enabled`/`disabled` (also `true`/`false`, `yes`/`no`, `on`/`off`, `1`/`0`; case does
not matter). Any other value is reported in the log as an invalid value and the option keeps its default.}

### vr_head_smooth

<table>
    <tr>
        <td>Description</td>
        <td colspan="2">
            Correct the head position and rotation for acceleration in VR sessions, both on VipleStream's own
            OpenXR runtime and on Windows SteamVR sessions. Without this, the game or SteamVR receives the newest
            tracking sample plus its linear velocity times the extrapolation length E (constant velocity, at most
            100 ms). On a local network E is about 20 ms; over a remote path it is about 89 ms and varies from
            frame to frame between 77 and 100 ms, so the missing half a E squared term makes the head position
            jitter (median 3.6 mm). When the uplink stalls for 50 to 120 ms E hits the 100 ms limit and the position
            freezes, then jumps back once the samples arrive (95th percentile 24.5 mm). Rotation also used only
            constant angular velocity, missing half alpha E squared (fast head turns: 7.6 to 4.2 degrees with the
            correction). With this option enabled the host estimates the head's linear acceleration from
            consecutive samples (using their own timestamps, before the lead is applied), smooths it with a
            30 ms time constant and caps its length at 20 m/s², and estimates the world-space angular
            acceleration with the same estimator capped at 80 rad/s²; both use
            [vr_head_accel_gain](#vr_head_accel_gain). On the VipleStream OpenXR runtime they are sent in the
            tracking shared memory; the runtime applies the quadratic position term and, when angular
            acceleration is available, rotates by qexp(omega ec + g alpha (q^2/2 + q (ec - q))) q while
            reporting the sample's omega unchanged. On SteamVR sessions the server sets the
            `VRIPC_POSE_F_HEAD_PREDICT` pose flag (0x40): the driver reports velocity v' and position x' for
            P(E) = x + v E + g a E^2 / 2 and slope v + g a E, reports world orientation
            q' = exp(-omega' (E_s - s)) Q(E_s) with Q(E) = exp(omega ec + g alpha (q^2/2 + q (ec - q))) q and
            angular velocity omega' = omega + g alpha q, pre-shifts the pose by s seconds and adds s to
            poseTimeOffset when E is above 90 ms so SteamVR's remaining extrapolation stays within about 60 ms,
            and blends sample-replacement jumps with a 0 to 20 ms time constant (zero on a local network; jumps
            over 0.30 m or a new space epoch go straight to the new sample). When disabled the acceleration fields
            and pose flag are off, so both paths extrapolate at constant velocity as before (SteamVR output is
            bit-for-bit unchanged). The setting is read when a VR session starts; changes take effect on the next
            session.
            @note{Applies to both VR paths: VipleStream's own OpenXR runtime and Windows SteamVR sessions. Accepts
            `enabled`/`disabled` like the on/off options below.}
        </td>
    </tr>
    <tr>
        <td>Default</td>
        <td colspan="2">@code{}
            enabled
            @endcode</td>
    </tr>
    <tr>
        <td>Example</td>
        <td colspan="2">@code{}
            vr_head_smooth = disabled
            @endcode</td>
    </tr>
</table>

### vr_head_accel_gain

<table>
    <tr>
        <td>Description</td>
        <td colspan="2">
            The fraction, as an integer percentage from 0 to 100, of the estimated head linear and angular
            acceleration used in the quadratic position and rotation corrections when
            [vr_head_smooth](#vr_head_smooth) is enabled, on both VipleStream's own OpenXR runtime and Windows
            SteamVR sessions. 0 uses no acceleration, 100 uses the full estimate. Values outside 0 to 100 are
            invalid and are ignored with a warning in the log, keeping the default. The setting is read when a VR
            session starts; changes take effect on the next session.
            @note{Only has an effect with `vr_head_smooth = enabled`, on both VipleStream's own OpenXR runtime
            and Windows SteamVR sessions.}
        </td>
    </tr>
    <tr>
        <td>Default</td>
        <td colspan="2">@code{}
            70
            @endcode</td>
    </tr>
    <tr>
        <td>Range</td>
        <td colspan="2">0-100</td>
    </tr>
    <tr>
        <td>Example</td>
        <td colspan="2">@code{}
            vr_head_accel_gain = 50
            @endcode</td>
    </tr>
</table>

### vr_ctrl_pose_offset

<table>
    <tr>
        <td>Description</td>
        <td colspan="2">
            VipleStream 2.0: also tell SteamVR how far ahead the client already predicted the controller poses
            (the same pose time offset the headset uses). When disabled, SteamVR treats the already-predicted
            controller pose as the current one and extrapolates it again, so the controllers run ahead of the
            head by roughly the client's prediction time.
            @note{Applies to VR sessions only.}
        </td>
    </tr>
    <tr>
        <td>Default</td>
        <td colspan="2">@code{}
            enabled
            @endcode</td>
    </tr>
    <!--
            @note{Applies to VR sessions only.}
        </td>
    </tr>
    <tr>
        <td>Default</td>
        <td colspan="2">@code{}
            disabled
            @endcode</td>
    </tr>
    <tr>
        <td>Example</td>
        <td colspan="2">@code{}
-->
    <tr>
        <td>Example</td>
        <td colspan="2">@code{}
            vr_ctrl_pose_offset = enabled
            @endcode</td>
    </tr>
</table>

### vr_angvel_local

<table>
    <tr>
        <td>Description</td>
        <td colspan="2">
            VipleStream 2.0: convert the headset and controller angular velocities to each device's own (body)
            frame before handing them to SteamVR. SteamVR extrapolates a pose as `rotation · exp(ω·t)`, i.e. it
            treats the angular velocity as body-frame, while OpenXR clients report it in the tracking (world)
            frame. When disabled, SteamVR rotates around the wrong axis whenever the device is tilted, so the
            predicted controller (paddle, racket) angle is off during fast swings.
            @note{Applies to VR sessions only.}
        </td>
    </tr>
    <tr>
        <td>Default</td>
        <td colspan="2">@code{}
            enabled
            @endcode</td>
    </tr>
    <tr>
        <td>Example</td>
        <td colspan="2">@code{}
            vr_angvel_local = enabled
            @endcode</td>
    </tr>
</table>

### vr_abr_fast

<table>
    <tr>
        <td>Description</td>
        <td colspan="2">
            VipleStream 2.0 (§VR-ABR-FAST, §ABR-ADAPT since 2.0.44): adaptive bitrate control for VR streaming.
            Congestion is detected from the queuing-delay trend (one-way delay from the headset's receive reports,
            or the round-trip time for older clients) with a threshold that adapts to the measured jitter, so
            cellular or hotspot jitter is not mistaken for congestion. Packet loss without a rising delay is treated
            as wireless loss and left to FEC/repair instead of cutting the bitrate; persistent loss on a saturated
            link still cuts. Cuts drop to the measured delivery rate when the link is saturated. Ramps up quickly
            (about +8%/s) far below the last congestion point and slowly near it; cooldowns scale with the
            base round-trip time. The upper limit is diminishing returns: the ramp stops when the encoder's average
            QP shows the picture is already saturated or when the headset's decoder is near its frame budget, and
            the bitrate is trimmed slowly when quality is far beyond saturation. The lower limit is a 2 Mbps
            technical floor. See also [vr_abr_ceiling_kbps](#vr_abr_ceiling_kbps).
            <br>
            <br>
            Quality thresholds (§VR-QP-ROOM, since 2.0.258; they do not depend on the round-trip time or on whether
            the client is on the local network): the ramp stops at an average QP of 10 while the link has room, and
            at QP 20 when the bitrate was cut for network reasons in the last 30 seconds or is close to the last
            congestion point (80% of it, never above 90% of the original point; this limit expires after
            150 seconds without congestion, doubling up to 600 seconds when congestion keeps recurring at the same
            point). Trimming starts only below QP 6. The ramp is also held while the share of resent packets is
            clearly above the usual amount for this link (3-second average at least 3 percentage points higher),
            and released after 25 seconds when that share does not follow the bitrate. A severe round-trip
            inflation is handled by this controller with its cooldown; it does not cut when the one-way delay
            towards the headset is normal (only the uplink is delayed). During automatic half rate the controller's
            limit is the configured bitrate divided by the rate divider.
            Accepts `enabled`/`disabled` (also `true`/`false`, `yes`/`no`, `on`/`off`, `1`/`0`).
            When disabled, the legacy AIMD ABR behavior is retained.
            @note{Applies to VR sessions only.}
        </td>
    </tr>
    <tr>
        <td>Default</td>
        <td colspan="2">@code{}
            enabled
            @endcode</td>
    </tr>
    <tr>
        <td>Example</td>
        <td colspan="2">@code{}
            vr_abr_fast = enabled
            @endcode</td>
    </tr>
</table>

### vr_abr_ceiling_kbps

<table>
    <tr>
        <td>Description</td>
        <td colspan="2">
            VipleStream 2.0 (§ABR-ADAPT): with [vr_abr_fast](#vr_abr_fast) enabled, the VR encoder is initialized at
            max(client bitrate, this value) so that the codec level/tier leaves room to go up (the level is locked
            for the whole session). The client's bitrate setting becomes the starting bitrate; the controller then
            moves between the 2 Mbps floor and this ceiling. `0` keeps the client's setting as the ceiling.
            @note{Applies to VR sessions only. Range 10000–400000, or 0.}
        </td>
    </tr>
    <tr>
        <td>Default</td>
        <td colspan="2">@code{}
            150000
            @endcode</td>
    </tr>
    <tr>
        <td>Example</td>
        <td colspan="2">@code{}
            vr_abr_ceiling_kbps = 100000
            @endcode</td>
    </tr>
</table>

### vr_hotspot_autoconnect

<table>
    <tr>
        <td>Description</td>
        <td colspan="2">
            VipleStream 2.0 (§VR-HOTSPOT-AUTO): Automatic connection of dedicated host Wi-Fi adapter to headset hotspot.
            When the host receives a hotspot information TLV from a VR client over the encrypted control channel,
            it inspects available Wi-Fi interfaces via the Windows Native Wi-Fi API (wlanapi), selects an interface
            that sees the target SSID and is not currently connected to any network, establishes an all-user profile
            named `VipleStream-Frame` (WPA2/WPA3-Personal), and initiates automatic connection.
            Accepts `enabled`/`disabled` (also `true`/`false`, `yes`/`no`, `on`/`off`, `1`/`0`).
            When disabled, incoming hotspot information TLVs are acknowledged but no connection is attempted.
            Also used for regular (2D) sessions whose client sends hotspot information (§HOTSPOT-FLAT).
            <br>
            <br>
            Retries (§HOTSPOT-ADAPT, since 2.0.249): if the adapter has not joined after about 22 seconds (30 when
            another program was seen connecting the adapter in an earlier session) and several connection attempts
            failed, the host decides that it cannot reach the hotspot and retries after 15, 30 and then every
            60 seconds; without that decision it retries after 5, 10, 20, 40 and then every 60 seconds. An adapter
            that never joined in the current round is not restarted (except for the one early restart 12 seconds
            after the hotspot information arrives). If the adapter is missing after a restart, the host waits for
            it to come back and reopens its Wi-Fi handle (§HOTSPOT-MISSING).
            Since 2.0.252 the host reports its joining state to clients that support it (trying, joined, cannot
            reach the hotspot, no free wireless interface, disabled, …), so the headset can switch its hotspot off
            early; with `disabled` the host reports "disabled" and the headset does not switch its hotspot on for
            this host until that record expires.
            @note{Windows hosts only; on Linux hosts, a diagnostic message is logged, the TLV is ignored and the host
            reports "unsupported" to clients that support the status report.}
        </td>
    </tr>
    <tr>
        <td>Default</td>
        <td colspan="2">@code{}
            enabled
            @endcode</td>
    </tr>
    <tr>
        <td>Example</td>
        <td colspan="2">@code{}
            vr_hotspot_autoconnect = enabled
            @endcode</td>
    </tr>
</table>

### vr_hotspot_restart_max

<table>
    <tr>
        <td>Description</td>
        <td colspan="2">
            VipleStream 2.0 (§VR-HOTSPOT-WATCHDOG): Recovery of the Wi-Fi adapter connected to the headset hotspot.
            While a session that sent hotspot information is streaming, the host watches the adapter selected by
            `vr_hotspot_autoconnect`. If it joined the hotspot in this round and then stays
            disconnected for 30 seconds, the host restarts the adapter's driver (the same as `Restart-NetAdapter`), at most
            this many times per session and at least 2 minutes apart. When the limit is reached it stops and logs that the
            adapter must be unplugged and plugged back in; repeated software resets of a USB device can leave it in a
            "Port Reset Failed" state. An unplugged adapter is never restarted. `0` disables the restarts; range 1–5.
            @note{Windows hosts only.}
        </td>
    </tr>
    <tr>
        <td>Default</td>
        <td colspan="2">@code{}
            2
            @endcode</td>
    </tr>
    <tr>
        <td>Example</td>
        <td colspan="2">@code{}
            vr_hotspot_restart_max = 2
            @endcode</td>
    </tr>
</table>

### vr_render_scale_auto

<table>
    <tr>
        <td>Description</td>
        <td colspan="2">
            VipleStream 2.0: adjust each game's recommended render scale automatically from the frame times
            measured on the host. When the game repeatedly cannot hold the stream's frame rate (late frames,
            missed virtual vsyncs, or fewer submitted frames than presents) the host lowers the scale one step
            for that game; when there is headroom again it raises it slowly, with hysteresis and a back-off
            after a failed raise. Only the game's render resolution changes: the streamed size, bitrate and
            latency stay the same, so this is tried before lowering the frame rate. Each game remembers its own
            value and uses it the next time it starts. `disabled` always uses `vr_render_scale_pct` unchanged.
            With one GPU per eye the slower GPU decides.
            @note{Applies to PC VR sessions only. The learned values live in `vr_render_scale.json` next to the
            configuration file, separately for sessions through SteamVR, on one GPU and with one GPU per eye.}
        </td>
    </tr>
    <tr>
        <td>Default</td>
        <td colspan="2">@code{}
            enabled
            @endcode</td>
    </tr>
    <tr>
        <td>Example</td>
        <td colspan="2">@code{}
            vr_render_scale_auto = disabled
            @endcode</td>
    </tr>
</table>

### vr_render_scale_pct

<table>
    <tr>
        <td>Description</td>
        <td colspan="2">
            VipleStream 2.0: size the games render at, as a percentage of the streamed per-eye size (50 to 250).
            The streamed size (requested by the client) decides how much there is to encode, send and decode,
            and therefore the latency; the render size decides how much detail the picture has. With a value
            above 100 SteamVR recommends a larger render target to the game and the driver scales the result
            down to the streamed size. Values below 100 render smaller than the stream and are scaled up by the
            compositor: softer, but cheaper for the GPU. Example: a client streaming 1152x1152 per eye with
            `188` gets games rendered at about 2160x2160. With `vr_render_scale_auto` enabled this is the
            maximum the automatic adjustment normally uses. Sessions that can use
            @ref vr_fovea_tiles "foveation tiles" may go up to 150 once measurements show the GPU has headroom
            (with one GPU per eye at 90 Hz or less they start there), unless it is set below 100.
            @note{Applies to VR sessions only. Takes effect the next time SteamVR or the game starts.}
        </td>
    </tr>
    <tr>
        <td>Default</td>
        <td colspan="2">@code{}
            100
            @endcode</td>
    </tr>
    <tr>
        <td>Example</td>
        <td colspan="2">@code{}
            vr_render_scale_pct = 188
            @endcode</td>
    </tr>
</table>

### vr_fruc_srv

<table>
    <tr>
        <td>Description</td>
        <td colspan="2">
            VipleStream 2.0: frame interpolation for VR sessions. When the headset asks for it, the host computes
            motion vectors on its GPU from each eye's picture (with the known head rotation removed) for frames
            that carry no motion vectors from the game, and sends them with the video. When the work takes
            more than 40% of the frame interval for 15 seconds the host stops for 60 seconds (then 180 and
            300 seconds after repeated failures) and the headset falls back to its own reprojection. With
            dual-GPU VR acceleration each GPU computes the vectors for the eye it encodes, and the headset
            estimates motion itself while the host is stopped. Single-GPU sessions on the
            vr_windows_runtime_path get vectors too, computed on the GPU that encodes both eyes.
            @note{Applies to VR sessions only.}
        </td>
    </tr>
    <tr>
        <td>Default</td>
        <td colspan="2">@code{}
            enabled
            @endcode</td>
    </tr>
    <tr>
        <td>Example</td>
        <td colspan="2">@code{}
            vr_fruc_srv = disabled
            @endcode</td>
    </tr>
    <tr>
        <td rowspan="3">Choices</td>
        <td>disabled</td>
        <td>Never compute vectors.</td>
    </tr>
    <tr>
        <td>enabled</td>
        <td>Compute vectors for frames without game motion vectors, for sessions that ask for them.</td>
    </tr>
    <tr>
        <td>force_image</td>
        <td>Always use vectors computed from the picture, even when the game provides its own. For comparisons and debugging.</td>
    </tr>
</table>

### vr_fruc_srv_test_delay_ms

<table>
    <tr>
        <td>Description</td>
        <td colspan="2">
            Diagnostics only: add this many milliseconds (0 to 500) to the motion vector work of every VR frame
            to simulate a slow host and check that [vr_fruc_srv](#vr_fruc_srv) turns itself off and back on.
            Keep it at 0 for normal use.
        </td>
    </tr>
    <tr>
        <td>Default</td>
        <td colspan="2">@code{}
            0
            @endcode</td>
    </tr>
    <tr>
        <td>Example</td>
        <td colspan="2">@code{}
            vr_fruc_srv_test_delay_ms = 10
            @endcode</td>
    </tr>
</table>

### vr_fruc_srv_test_delay_secs

<table>
    <tr>
        <td>Description</td>
        <td colspan="2">
            Diagnostics only: how long [vr_fruc_srv_test_delay_ms](#vr_fruc_srv_test_delay_ms) applies (0 to 600).
            0 adds the delay for the whole session; a positive value adds it only for the first that many seconds.
        </td>
    </tr>
    <tr>
        <td>Default</td>
        <td colspan="2">@code{}
            0
            @endcode</td>
    </tr>
    <tr>
        <td>Example</td>
        <td colspan="2">@code{}
            vr_fruc_srv_test_delay_secs = 30
            @endcode</td>
    </tr>
</table>

### vr_game_mv

<table>
    <tr>
        <td>Description</td>
        <td colspan="2">
            VipleStream 2.0: accept motion vectors and depth from a game plugin. With `auto` the host opens the
            local pipe that plugins connect to while a VR session is running, and sends the game's vectors to
            the headset for frame synthesis. `disabled` does not open the pipe.
        </td>
    </tr>
    <tr>
        <td>Default</td>
        <td colspan="2">@code{}
            auto
            @endcode</td>
    </tr>
    <tr>
        <td>Example</td>
        <td colspan="2">@code{}
            vr_game_mv = disabled
            @endcode</td>
    </tr>
    <tr>
        <td rowspan="2">Choices</td>
        <td>auto</td>
        <td>Open the pipe during VR sessions.</td>
    </tr>
    <tr>
        <td>disabled</td>
        <td>Do not accept game motion vectors.</td>
    </tr>
</table>

### vr_dev_haptic_every_ms

<table>
    <tr>
        <td>Description</td>
        <td colspan="2">
            Development only: send a short vibration to the headset every this many milliseconds, alternating between the
            hands, so that the delivery path can be checked in a session nobody plays. `0` turns it off; otherwise the
            range is 20 to 60000.
        </td>
    </tr>
    <tr>
        <td>Default</td>
        <td colspan="2">@code{}
            0
            @endcode</td>
    </tr>
    <tr>
        <td>Example</td>
        <td colspan="2">@code{}
            vr_dev_haptic_every_ms = 2000
            @endcode</td>
    </tr>
</table>

### vr_dev_mvdump

<table>
    <tr>
        <td>Description</td>
        <td colspan="2">
            Development only: write the game motion vectors of some VR frames to files for offline checks. The value
            is `<startSec>:<frames>` (frames 1 to 2000): starting that many seconds after the first VR frame, the
            next `<frames>` frames that carry game motion vectors are decoded in the background and written as
            `mvpair_<frame id>.json` and `mvpair_<frame id>.bin` in the config directory. Only one dump is made
            per server process.
        </td>
    </tr>
    <tr>
        <td>Default</td>
        <td colspan="2">@code{}
            (empty: off)
            @endcode</td>
    </tr>
    <tr>
        <td>Example</td>
        <td colspan="2">@code{}
            vr_dev_mvdump = 40:60
            @endcode</td>
    </tr>
</table>

### vr_render_target_max

<table>
    <tr>
        <td>Description</td>
        <td colspan="2">
            VipleStream 2.0: upper limit, in pixels per eye, for the render size that `vr_render_scale_pct`
            produces. A fixed percentage grows the render size with the streamed size (2160x2160 per eye at
            `188` would ask games for 4060x4060), which heavier games cannot hold at the headset's refresh rate.
            The render size never goes below the streamed size. The default is close to what Steam's own
            streaming renders for Steam Frame.
            @note{Applies to VR sessions only. Takes effect the next time SteamVR starts.}
        </td>
    </tr>
    <tr>
        <td>Default</td>
        <td colspan="2">@code{}
            2700
            @endcode</td>
    </tr>
    <tr>
        <td>Example</td>
        <td colspan="2">@code{}
            vr_render_target_max = 3000
            @endcode</td>
    </tr>
</table>

### vr_stale_policy

<table>
    <tr>
        <td>Description</td>
        <td colspan="2">
            VipleStream 2.0: what the SteamVR driver does when no new tracking sample arrives for more than two
            display periods (stale threshold: max(2T, 25 ms)). `blend` (the default until 2.0.186) linearly decays linear and angular velocities to zero over 40 ms without zeroing the pose time offset, holding the pose at the extrapolated end point, and smoothly interpolates (linear for position, slerp for rotation) back to new tracking samples over 40 ms upon recovery (short gaps under 2T without entering stale do not blend). `legacy` zeroes the velocities and the pose time offset, which makes the head and the
            controllers jump back and then forward again when the next sample arrives. `hold` keeps extrapolating
            from the last sample for gaps of up to 300 ms (the angular velocity fades out over 50 ms) and only
            then falls back to `legacy`.
            `coast` (the default) fixes three problems of `blend` that show on a path with gaps in the uplink (for
            example over a VPN from a remote location, where the controllers jumped around): `blend` re-timed the
            last pose to "now" when it entered stale without moving it, which pulled the head and the controllers
            back by velocity x 25-50 ms; it started to slow down after 25 ms although most gaps are shorter than
            40 ms; and on recovery it interpolated from a fixed point towards a moving one. With `coast` the pose
            keeps moving at its last velocity until the total extrapolation that is shown (SteamVR's own plus the
            gap) reaches about 80 ms - for gaps of up to 60 ms on a local network, the same as SteamVR's own
            extrapolation, so a gap is invisible for steady motion - then slows down to a stop over 40 ms; the pose
            is resent every 5 ms meanwhile; and on recovery the difference between where the pose was shown and the
            new sample is removed over 40 ms while the velocity of the new sample is used at once. The driver takes
            SteamVR's prediction time into account so that the displayed pose neither pulls back while slowing
            down nor jumps when samples return. Samples that arrive in a burst after a delay and are already more
            than 50 ms past their target time are skipped in favour of the newer ones of the same burst.
            @note{Applies to VR sessions only. `coast` was verified with unit tests and with an emulated headset
            (uplink gaps of 40 ms every 540 ms: the pose moved 5.2 mm on recovery with `blend`, 0.8 mm with `coast`);
            it has not been judged on a worn headset yet - set `blend` to compare.}
        </td>
    </tr>
    <tr>
        <td>Default</td>
        <td colspan="2">@code{}
            coast
            @endcode</td>
    </tr>
    <!--
            @note{Applies to VR sessions only.}
        </td>
    </tr>
    <tr>
        <td>Default</td>
        <td colspan="2">@code{}
            legacy
            @endcode</td>
    </tr>
    <tr>
        <td>Example</td>
        <td colspan="2">@code{}
-->
    <tr>
        <td>Example</td>
        <td colspan="2">@code{}
            vr_stale_policy = coast
            @endcode</td>
    </tr>
</table>

### vr_ctrl_extrap_ms

<table>
    <tr>
        <td>Description</td>
        <td colspan="2">
            VipleStream 2.0: the longest time SteamVR may extrapolate the controllers, in milliseconds; `auto`
            (default) is 20 ms and `unlimited` removes the limit. SteamVR has a single prediction time (the headset's vsync-to-photons time). The host
            sets it to 30-60 ms so that the head pose matches the moment the streamed picture is shown, and the
            controllers are extrapolated to the same moment: after the headset has already predicted them about
            24 ms ahead, SteamVR extends them in a straight line for another 18-25 ms on a local network (45-55 ms
            over a remote path), using the velocity of the sample, and the velocity it reports to the game is not
            extrapolated at all. A swing is a high-acceleration movement, so the game gets a position that was
            extended linearly together with an older velocity - in a game like table tennis the ball then leaves
            the paddle too fast or too slow depending on where in the swing it is hit. (The same game running on
            the headset itself only has the first 24 ms.)
            With a number, the driver moves each controller pose back along its own velocity by whatever exceeds
            the limit before reporting it, so SteamVR's extrapolation ends up no longer than the limit; the pose
            time itself is not changed. `0` gives the game exactly the pose the headset predicted, with the
            velocity of that same moment; the price is that the hands are shown later than they really are by the
            removed time (about 20 ms on a local network, about 50 ms over a remote path). A value such as `10`
            is a compromise.
            `auto` (default) does not shorten the extrapolation: the controllers are predicted all the way to the
            moment the picture is shown, so the hands are in step with the image, and the two problems of the
            straight-line extrapolation are corrected instead. The driver estimates each hand's acceleration from
            consecutive samples (using their own timestamps) and reports a velocity of `v + a*E` and a position
            of `x - a*E*E` (`E` = the smoothed extrapolation length): SteamVR's result is then the straight-line
            prediction from the sample, followed along its own slope, so the arrival jitter of the samples no
            longer shows as position noise, and the velocity given to the game is the velocity at display time,
            consistent with how the position moves. Measured over a remote path with a synthetic swing (same
            session conditions): the positions the game sees deviate from a smooth path by 0.34 / 1.06 / 2.44 mm
            (median / 90th / 99th percentile) against 1.39 / 4.36 / 9.01 mm with `unlimited`, and the reported
            velocity differs from the actual motion by 0.23 against 1.02 m/s; neither lags behind the picture
            (a fixed limit of 20 ms lagged by 31-47 ms there, which threw off the timing of hits).
            A hand that holds its trigger is the exception: it is not predicted (the limit goes to 0 over about
            0.2 s and returns 0.15 s after the release). A predicted pose is ahead of the button state by the
            extrapolation plus the uplink delay - about 80 ms over a remote path - so a toss (hand moves up,
            trigger released, hand stops) would be read after the hand has already slowed down, and the ball would
            drop. With the hand unpredicted the game reads 1.91-2.00 m/s at the release of a synthetic 2.00 m/s
            toss. Logged every 10 s as `predict=1 ctrlKeepNowUs=... ctrlBackUs=...`.
            @note{The amount is derived from the prediction time SteamVR reports for each submitted frame, so a few
            milliseconds of extrapolation remain at `0`. Verified with an emulated headset against the real
            SteamVR (the right controller trails the head by 23.1 ms at `0`, 13.1 ms at `10`, 0.0 ms at
            `unlimited`); not judged on a worn headset yet - set `unlimited` for the behaviour before 2.0.186.}
        </td>
    </tr>
    <tr>
        <td>Default</td>
        <td colspan="2">@code{}
            auto
            @endcode</td>
    </tr>
    <tr>
        <td>Range</td>
        <td colspan="2">auto, unlimited, 0-50</td>
    </tr>
    <tr>
        <td>Example</td>
        <td colspan="2">@code{}
            vr_ctrl_extrap_ms = 10
            @endcode</td>
    </tr>
</table>

### vr_multilink

<table>
    <tr>
        <td>Description</td>
        <td colspan="2">
            VipleStream 2.0: use one link per client network interface for VR sessions (for example the headset's
            home Wi-Fi and its dedicated adapter). Every link gets its own sockets and its own non-blocking send
            thread on the host, so a link that stalls no longer holds up the others. Tracking and audio are sent on
            every link; the receiver uses whichever copy arrives first.
            `auto` starts video on the link the session was opened on and only probes the other links (one batch
            of video per second); a link starts carrying video once the client has measured it to be fast enough
            (1.5 times the video bitrate, twice in a row), and a link that cannot keep up goes back to probing.
            `all` sends video on every link from the start; a link that cannot keep up is paused for video
            (2 s, doubling up to 30 s) and then simply tried again.
            `primary` sends video only on the link the session was opened on and keeps the others as standby.
            `always` (experimental) sends video on every link and never pauses one. While another link with a
            normal delivery rate is carrying video, a link's batches are dropped after a quarter of the usual
            deadline (about half a frame period) instead of queueing, so a slow link only ever carries data of
            the current frame. Not yet verified on a headset at a weak-signal position.
            Sending video on a link that is too slow costs the headset radio time and degrades the other link as
            well, which is why `auto` measures first.
            <br>
            <br>
            Regular (2D) sessions (§FLAT-ML, since 2.0.213): when the client asks for it (the host address it uses is
            on the same subnet as one of its network interfaces and it is not connected through a VPN), a 2D
            session also uses one link per interface; MP-QUIC stays off for that session. Since 2.0.251 (§FLAT-REPAIR)
            2D sessions that use these links also resend lost video packets on request when the client offers it,
            so a client with a single network interface asks for a single link as well, unless the session would
            use MP-QUIC. 2D resends wait at most two frame periods (8–25 ms), are used only while the measured
            round trip fits in that wait, are limited to 15% of the video packet rate, and are refused while the
            automatic bitrate control reports congestion with a round trip of 150 ms or more. They follow this
            option only; [vr_multilink_ctrl](#vr_multilink_ctrl) and [vr_multilink_repair](#vr_multilink_repair)
            apply to VR sessions.
            @note{Applies only when the client supports it. With `disabled` the behaviour is identical to earlier
            versions, for VR and 2D sessions alike.}
        </td>
    </tr>
    <tr>
        <td>Default</td>
        <td colspan="2">@code{}
            auto
            @endcode</td>
    </tr>
    <tr>
        <td>Example</td>
        <td colspan="2">@code{}
            vr_multilink = auto
            @endcode</td>
    </tr>
</table>

### vr_haptic_redundancy

<table>
    <tr>
        <td>Description</td>
        <td colspan="2">
            VipleStream 2.0 (§VR-HAPTIC-REDUNDANT): Haptic pulse delivery redundancy.
            When enabled, haptic vibration pulses from host VR games are transmitted with triple redundancy
            at offsets of 0 ms, 8 ms, and 20 ms. Furthermore, if multilink control is active, each pulse
            is transmitted across all active multilink connections. The client deduplicates pulses by event ID
            and drops pulses that arrive later than durationUs + 50 ms.
            Accepts `enabled`/`disabled` (also `true`/`false`, `yes`/`no`, `on`/`off`, `1`/`0`).
            When disabled, haptic pulses are transmitted only once over ENet.
            @note{Applies to VR sessions only.}
        </td>
    </tr>
    <tr>
        <td>Default</td>
        <td colspan="2">@code{}
            enabled
            @endcode</td>
    </tr>
    <tr>
        <td>Example</td>
        <td colspan="2">@code{}
            vr_haptic_redundancy = enabled
            @endcode</td>
    </tr>
</table>

### vr_multilink_hotadd

<table>
    <tr>
        <td>Description</td>
        <td colspan="2">
            VipleStream 2.0 (§VR-ML-HOTADD): Add multilink paths mid-stream.
            When enabled, a network interface that appears during a VR stream (for example the Valve wireless
            adapter plugged in after the stream started, or the host joining the headset hotspot) is added as an
            extra link, and a dead link can be rebound to a new address. Requires a client that advertises the
            capability; older clients keep the links they opened at stream start.
            Accepts `enabled`/`disabled` (also `true`/`false`, `yes`/`no`, `on`/`off`, `1`/`0`).
            @note{Applies to VR sessions only.}
        </td>
    </tr>
    <tr>
        <td>Default</td>
        <td colspan="2">@code{}
            enabled
            @endcode</td>
    </tr>
    <tr>
        <td>Example</td>
        <td colspan="2">@code{}
            vr_multilink_hotadd = enabled
            @endcode</td>
    </tr>
</table>

### vr_multilink_ctrl

<table>
    <tr>
        <td>Description</td>
        <td colspan="2">
            VipleStream 2.0: carry the time-critical VR control messages over the multi-link sockets as well, one
            copy per link, instead of only over the control connection of the address the session was opened on.
            This covers the client's frame-loss reports and display-phase feedback and the host's
            "refresh started" reply. Without it a weak link that happens to be the session address delays loss
            recovery by hundreds of milliseconds even while another link is healthy.
            @note{Only has an effect when `vr_multilink` is not `disabled` and the client supports it; older
            clients keep using the control connection.}
        </td>
    </tr>
    <tr>
        <td>Default</td>
        <td colspan="2">@code{}
            enabled
            @endcode</td>
    </tr>
    <tr>
        <td>Example</td>
        <td colspan="2">@code{}
            vr_multilink_ctrl = enabled
            @endcode</td>
    </tr>
</table>

### vr_multilink_repair

<table>
    <tr>
        <td>Description</td>
        <td colspan="2">
            VipleStream 2.0: resend lost video packets on request. The host keeps the last few frames exactly as
            they were sent; when the client cannot rebuild a frame from what arrived (more packets lost than the
            error correction covers), it reports what it has and the host resends just enough of the missing
            packets, ahead of new video, on the links that carry video. Frames that would otherwise be dropped
            (followed by a visible recovery) arrive a few milliseconds late instead.
            Resends are limited to 15% of the video packet rate; beyond that, and for frames that are already
            too old, the host tells the client not to wait and the normal loss recovery takes over.
            Packets recovered this way are not treated as packet loss by the automatic bitrate control; a large
            amount of them only stops the bitrate from rising (3% or more of the video packets; with
            [vr_abr_fast](#vr_abr_fast), a 3-second average at least 3 percentage points above the usual amount
            for this link, see there).
            @note{Requires `vr_multilink_ctrl = enabled`. Applies to VR sessions; resends in regular (2D) sessions
            follow [vr_multilink](#vr_multilink).}
        </td>
    </tr>
    <tr>
        <td>Default</td>
        <td colspan="2">@code{}
            enabled
            @endcode</td>
    </tr>
    <tr>
        <td>Example</td>
        <td colspan="2">@code{}
            vr_multilink_repair = enabled
            @endcode</td>
    </tr>
</table>

### vr_multilink_repair_rtt

<table>
    <tr>
        <td>Description</td>
        <td colspan="2">
            VipleStream 2.0: let the timing of [vr_multilink_repair](#vr_multilink_repair) follow the round trip the
            client measures on the link that carries video, instead of the frame period. Without it a resend is only
            requested while the latest round trip plus 2 ms is at most one and a half frame periods (10 ms at
            120 Hz), and later frames are held back for one to two frame periods at most - at 120 Hz over a path
            with a 10 ms round trip, most resends arrive just too late and the frame is dropped anyway.
            When enabled, and only while a single link carries video:
            the client asks for resends while the median of the last 8 round-trip samples is at most 23 ms (and
            starts again once it is back to 21 ms);
            later frames are held back for up to one resend plus one more request (about 28 ms on a 10 ms path,
            never more than 33 ms, never less than what the frame-period rules already allow);
            a request is repeated only once a resend had the time to arrive and something else has arrived since;
            frames that are missing entirely behind the one being repaired are requested together with it (up to
            3 at 90 Hz and above, 2 at 60-72 Hz, 1 for a half-rate stream at 45 or 36 fps; none at all when too
            many are missing to be resent in time);
            after a frame had to be dropped, frames that were not requested yet are not waited for until the
            recovery picture can arrive (the shortest round trip plus one frame period, counted once from that
            drop - frames dropped inside this window do not extend it);
            and the rules switch themselves off for a few seconds when resends keep arriving too late.
            On the host, requests sent under these rules are served for frames up to 100 ms old (instead of three
            frame periods).
            Frames that are repaired this way are shown late, so a repaired loss costs one to three repeated
            display refreshes instead of a visibly broken picture for about 90 ms.
            @note{Requires `vr_multilink_repair = enabled` (and with it `vr_multilink_ctrl = enabled`); when only
            this option is set, a warning is logged and it stays off. Applies only when the client supports it;
            with `disabled`, with an older client, or while two or more links carry video, the behaviour is
            identical to earlier versions. The setting applies to all VR sessions of this host, including
            single-link sessions on the local network. The default stays `disabled`: since 2.0.202 the paths
            where these rules matter most (a round trip longer than one and a half frame periods) get them
            through [vr_multilink_repair_far](#vr_multilink_repair_far), which is enabled by default and leaves
            the local network on the original rules.}
        </td>
    </tr>
    <tr>
        <td>Default</td>
        <td colspan="2">@code{}
            disabled
            @endcode</td>
    </tr>
    <tr>
        <td>Example</td>
        <td colspan="2">@code{}
            vr_multilink_repair_rtt = enabled
            @endcode</td>
    </tr>
</table>

### vr_multilink_fault

<table>
    <tr>
        <td>Description</td>
        <td colspan="2">
            Development only: periodically drop everything sent and received on a link to emulate link outages on
            a single network interface. Format: `<linkId>:<on_ms>:<off_ms>[:<phase_ms>]`, comma separated.
            Other items, in the same list:
            `r<linkId>:<mbps>` caps the video send rate of that link (a link that is too slow);
            `d<linkId>:<ms>` (1-40) sends every video batch of that link that much later, handles the control
            messages received on that link (resend requests, loss reports, display-phase feedback) that much
            later, and delays its ping replies by twice that (a link that lags behind the others by that much in
            each direction). With two links the client sends each control message on both and the host keeps the
            copy that arrives first: when that is the copy on the delayed link, the whole message is handled late
            even though the other link delivered it in time;
            `b<linkId>:<period_ms>:<packets>` drops that many consecutive video packets of first transmissions
            once per period (burst loss; resent packets are not affected);
            `c:<on_ms>:<off_ms>[:<phase_ms>]` drops the unreliable VR messages on the control connection in both
            directions during the off time (to test `vr_multilink_ctrl`).
            @note{Leave empty outside of testing. A session log line states when fault injection is active.}
        </td>
    </tr>
    <tr>
        <td>Default</td>
        <td colspan="2">@code{}
            (empty)
            @endcode</td>
    </tr>
    <tr>
        <td>Example</td>
        <td colspan="2">@code{}
            vr_multilink_fault = 1:60:40,2:40:60:40
            @endcode</td>
    </tr>
</table>

### vr_windows_runtime_path

<table>
    <tr>
        <td>Description</td>
        <td colspan="2">
            `auto` (the default) uses this path only for one GPU per eye sessions; `enabled` also uses it with one
            GPU; `disabled` never uses it. On this path PCVR sessions run without SteamVR: Steam starts the game with the VipleStream OpenXR runtime (D3D11/OpenVR games through DXVK
            and OpenComposite), the runtime hands its frames to the server over a named pipe, and the server
            encodes them with CUDA and NVENC (8-bit HEVC, or AV1 when the session negotiates AV1 and the GPU the
            game renders on has an AV1 encoder). The server switches the OpenXR active runtime, the user's
            OpenVR path registry and the DXVK files next to the game for the session and restores them afterwards
            (DXVK's own log files written next to the game during the session are removed too).
            The runtime files must be in the `vr` folder of the server installation (`viple_openxr.json`,
            `viple_openxr.dll`, `opencomposite\bin\vrclient_x64.dll`, `dxvk\d3d11.dll`, `dxvk\dxgi.dll`) and
            `vr_bgra_to_nv12.ptx` beside the server. When any condition is not met (the files are missing,
            SteamVR is running, the codec is H.264, or AV1 on a GPU that cannot encode AV1, the game uses anti-cheat or only
            Direct3D 12, ships its own `d3d11.dll` or `dxgi.dll`, or its executable cannot be found) the session uses SteamVR
            as before.
            <br><br>
            One GPU per eye: on this path the server also uses two NVIDIA graphics cards, one per eye, under the same
            rules as a Linux host (`vr_dual_gpu` and the headset's dual-GPU setting). With the headset on On, two cards
            are used for any game and any two NVIDIA cards with an HEVC encoder; with Automatic the two cards also have to
            suit each other (video memory, speed, PCIe link) and, for now, the game has to be one the host has known
            settings for. Either way the session goes back to one GPU only when the host cannot do it or detects a real
            problem (the second card fails, there is no picture, the game cannot be split), never because of frame rate or
            card temperature. Compatibility records: every PCVR launch starts with the best available mode (one GPU per
            eye, then one GPU on this path, then SteamVR) and checks it (the game connects to the runtime, frames arrive,
            the translation layer does not give up). A mode that fails is remembered for that game's Steam build; with
            Automatic it is skipped next time, with On two cards are tried again at every launch unless the game could not
            start at all with this server version. One GPU per eye that fails falls back to one GPU within the same launch,
            while this path falls back to SteamVR at the next launch. A game update tries the best mode again. The records are listed on the VR tab, where they can be cleared. The dual-GPU layer `VkLayer_viple_dualgpu.dll` must then be in
            the same `vr` folder; for the session the server registers it as a Vulkan implicit layer limited to that game
            and removes it afterwards. Each card encodes its own eye. These sessions use AV1 when both cards can
            encode it and the client can decode two AV1 streams at once (from 2.1.68), and HEVC otherwise; a client that
            picked AV1 offers HEVC as well.
            For development, `force_gpu_pair = 1` in `config\vr\dual-test.conf` of the server installation treats the
            cards as usable even when they are too different in speed.
            @note{Windows only.}
        </td>
    </tr>
    <tr>
        <td>Default</td>
        <td colspan="2">@code{}
            auto
            @endcode</td>
    </tr>
    <tr>
        <td>Example</td>
        <td colspan="2">@code{}
            vr_windows_runtime_path = enabled
            @endcode</td>
    </tr>
</table>

### vr_av1

<table>
    <tr>
        <td>Description</td>
        <td colspan="2">
            Whether VR sessions on one graphics card may use AV1. AV1 is used when the host runs Windows, the graphics
            card that encodes is an NVIDIA card with an AV1 encoder, and the client decodes AV1 in hardware; otherwise
            the session uses HEVC or H.264. Sessions that use one GPU per eye use AV1 only when both cards can encode it, a Linux host never
            offers AV1 for VR, and flat streams are not affected, whatever this is set to.
            <br><br>
            You normally do not need this option. To use HEVC for VR, choose HEVC as the video codec in the client, or
            turn off AV1 Support on the host's Advanced tab. `true`, `yes`, `on`, `1` and their opposites are accepted
            as well, as before version 2.1.28.
        </td>
    </tr>
    <tr>
        <td>Default</td>
        <td colspan="2">@code{}
            auto
            @endcode</td>
    </tr>
    <tr>
        <td>Example</td>
        <td colspan="2">@code{}
            vr_av1 = disabled
            @endcode</td>
    </tr>
    <tr>
        <td rowspan="3">Choices</td>
        <td>auto</td>
        <td>Offer AV1 to clients that stop feeding their decoder after a lost frame until the next key frame arrives
            (version 2.1.28 and later). Older clients use HEVC.</td>
    </tr>
    <tr>
        <td>enabled</td>
        <td>Offer AV1 to older clients as well. On a headset that still runs version 2.0.417 the picture can stay
            broken after a lost frame.</td>
    </tr>
    <tr>
        <td>disabled</td>
        <td>Never use AV1 for VR.</td>
    </tr>
</table>

### vr_av1_recovery

<table>
    <tr>
        <td>Description</td>
        <td colspan="2">
            A tuning option for VR sessions that use AV1 (see [vr_av1](#vr_av1)): how the session recovers after a
            frame that could not be repaired. Leave it at the default.
        </td>
    </tr>
    <tr>
        <td>Default</td>
        <td colspan="2">@code{}
            rfi_hold
            @endcode</td>
    </tr>
    <tr>
        <td>Example</td>
        <td colspan="2">@code{}
            vr_av1_recovery = idr_wait
            @endcode</td>
    </tr>
    <tr>
        <td rowspan="5">Choices</td>
        <td>rfi_hold</td>
        <td>The client feeds nothing to its decoder until the host's next frame, which no longer refers to the lost
            ones (the encoder makes it a key frame when too many were lost). A client that does not know this
            behaves as with idr_hold.</td>
    </tr>
    <tr>
        <td>idr_wait</td>
        <td>The host sends a key frame and the client feeds nothing to its decoder until that key frame arrives.
            Loss reports use the plain key frame request, not the VR loss reports.</td>
    </tr>
    <tr>
        <td>idr_feed</td>
        <td>The host sends a key frame; the client keeps feeding the frames in between to its decoder.</td>
    </tr>
    <tr>
        <td>idr_hold</td>
        <td>The host sends a key frame and tells the client to feed nothing to its decoder until it arrives, while
            keeping the VR loss reports (sent on every link, and they raise the error correction). A client that
            does not know this behaves as with idr_feed.</td>
    </tr>
    <tr>
        <td>wave</td>
        <td>The host sends an intra refresh wave, as it does for HEVC. Known to leave the picture broken on the
            headset; kept as the baseline of the comparison.</td>
    </tr>
</table>

### vr_dual_gpu

<table>
    <tr>
        <td>Description</td>
        <td colspan="2">
            Dual-GPU VR acceleration: with two NVIDIA graphics cards (Windows or Linux), each eye can be drawn and encoded on
            its own card. The headset's dual-GPU setting (Automatic, On, Off) decides; this option only lets the host turn the
            feature off. With the headset on On two cards are always used, and one card only when this host cannot do it, the
            game cannot run with two, or a real problem is detected during the session (the second card fails or there is no
            picture). Automatic works like On, but also needs two well-matched cards, and skips games that failed with two
            cards before (on Linux hosts also games that ship anti-cheat and have no known settings). Frame rate, work split and
            card temperature never switch a session to one card. See `vr_windows_runtime_path` for the Windows conditions.
        </td>
    </tr>
    <tr>
        <td>Default</td>
        <td colspan="2">@code{}
            auto
            @endcode</td>
    </tr>
    <tr>
        <td>Example</td>
        <td colspan="2">@code{}
            vr_dual_gpu = disabled
            @endcode</td>
    </tr>
    <tr>
        <td rowspan="2">Choices</td>
        <td>auto</td>
        <td>Follow the headset's setting.</td>
    </tr>
    <tr>
        <td>disabled</td>
        <td>Every VR session uses one graphics card, even when the headset chooses On.</td>
    </tr>
</table>

### vr_wait_capture_fence

<table>
    <tr>
        <td>Description</td>
        <td colspan="2">
            Linux hosts. The game's next VR frame waits (at most three refresh periods) until the capture copy of
            the frame before the previous one has finished, so a fully loaded graphics card queues fewer frames and
            the picture arrives sooner. It never waits while the graphics card has time to spare. Turn it off only
            to compare.
        </td>
    </tr>
    <tr>
        <td>Default</td>
        <td colspan="2">@code{}
            enabled
            @endcode</td>
    </tr>
    <tr>
        <td>Example</td>
        <td colspan="2">@code{}
            vr_wait_capture_fence = disabled
            @endcode</td>
    </tr>
</table>

### vr_dual_gpu_dev_fault

<table>
    <tr>
        <td>Description</td>
        <td colspan="2">
            Development only: inject a fault into a dual-GPU session to test the fallbacks, as `kind:seconds` (seconds after the
            session starts). Kinds: `degrade`, `stall`, `badeye`, `stale`, `blost`, `bhang`, `balloc`, `stopcmd`, `gpu`.
            Leave empty in normal use.
        </td>
    </tr>
    <tr>
        <td>Default</td>
        <td colspan="2">@code{}
            (empty)
            @endcode</td>
    </tr>
    <tr>
        <td>Example</td>
        <td colspan="2">@code{}
            vr_dual_gpu_dev_fault = blost:20
            @endcode</td>
    </tr>
</table>

### vr_dual_consist_min_ratio

<table>
    <tr>
        <td>Description</td>
        <td colspan="2">
            Dual-GPU sessions compare the two eyes about every two seconds. A sample counts as different when the right eye's
            average brightness divided by the left eye's is below this value or above its inverse.
        </td>
    </tr>
    <tr>
        <td>Default</td>
        <td colspan="2">@code{}
            0.85
            @endcode</td>
    </tr>
    <tr>
        <td>Example</td>
        <td colspan="2">@code{}
            vr_dual_consist_min_ratio = 0.8
            @endcode</td>
    </tr>
</table>

### vr_dual_consist_min_corr

<table>
    <tr>
        <td>Description</td>
        <td colspan="2">
            Dual-GPU two-eye check: a sample also counts as different when the correlation of the two eyes (low-passed, at the
            best horizontal shift) is below this value.
        </td>
    </tr>
    <tr>
        <td>Default</td>
        <td colspan="2">@code{}
            0.50
            @endcode</td>
    </tr>
    <tr>
        <td>Example</td>
        <td colspan="2">@code{}
            vr_dual_consist_min_corr = 0.4
            @endcode</td>
    </tr>
</table>

### vr_dual_consist_warn_after

<table>
    <tr>
        <td>Description</td>
        <td colspan="2">
            Dual-GPU two-eye check: how many different samples in a row print a warning to the log (1 to 60).
        </td>
    </tr>
    <tr>
        <td>Default</td>
        <td colspan="2">@code{}
            5
            @endcode</td>
    </tr>
    <tr>
        <td>Example</td>
        <td colspan="2">@code{}
            vr_dual_consist_warn_after = 10
            @endcode</td>
    </tr>
</table>

### vr_dual_consist_log_samples

<table>
    <tr>
        <td>Description</td>
        <td colspan="2">
            Development only: log every two-eye check sample instead of a summary every 10 seconds and the warnings.
        </td>
    </tr>
    <tr>
        <td>Default</td>
        <td colspan="2">@code{}
            disabled
            @endcode</td>
    </tr>
    <tr>
        <td>Example</td>
        <td colspan="2">@code{}
            vr_dual_consist_log_samples = enabled
            @endcode</td>
    </tr>
</table>

### vr_dual_thermal_log

<table>
    <tr>
        <td>Description</td>
        <td colspan="2">
            Troubleshooting only: during a dual-GPU VR session, read the second graphics card's temperature and
            throttling state every 10 seconds and log when it stays hot. The result is only logged and never changes
            how the session runs. Each read can delay the frame that card is drawing by about 10 ms, so leave it off
            unless you are checking for overheating.
        </td>
    </tr>
    <tr>
        <td>Default</td>
        <td colspan="2">@code{}
            disabled
            @endcode</td>
    </tr>
    <tr>
        <td>Example</td>
        <td colspan="2">@code{}
            vr_dual_thermal_log = enabled
            @endcode</td>
    </tr>
</table>

### vr_dual_eye

<table>
    <tr>
        <td>Description</td>
        <td colspan="2">
            Development only: encode the left and the right eye of a VR session as two separate pictures that travel
            in one frame, so that two graphics cards can each render and encode one eye (Linux hosts), or to test a
            client that decodes them (Windows hosts). Needs a client that asked for it and HEVC; foveation and host
            motion vectors are off in such a session.
        </td>
    </tr>
    <tr>
        <td>Default</td>
        <td colspan="2">@code{}
            disabled
            @endcode</td>
    </tr>
    <tr>
        <td>Example</td>
        <td colspan="2">@code{}
            vr_dual_eye = enabled
            @endcode</td>
    </tr>
</table>

### vr_multilink_uso

<table>
    <tr>
        <td>Description</td>
        <td colspan="2">
            VipleStream 2.0 (Windows only): hand each video batch of a link to the system in one call (UDP send
            offload) instead of one call per packet. The packets on the wire are the same. A link where the batched
            call fails while single packets work falls back to one call per packet for the rest of the session.
            A batch larger than 64 KB is split into several calls. Packets are sent one at a time anyway while fault
            injection is active and while [vr_pace_spread_pct](#vr_pace_spread_pct) spreads the frame.
            This lowers the CPU time the host spends on a high-bitrate stream.
        </td>
    </tr>
    <tr>
        <td>Default</td>
        <td colspan="2">@code{}
            enabled
            @endcode</td>
    </tr>
    <tr>
        <td>Example</td>
        <td colspan="2">@code{}
            vr_multilink_uso = disabled
            @endcode</td>
    </tr>
</table>

### vr_multilink_repair_far

<table>
    <tr>
        <td>Description</td>
        <td colspan="2">
            VipleStream 2.0: let the client ask for missing video packets again over paths where the original
            rules give up - a round trip longer than one and a half stream frame periods, in practice a remote
            path. There a single frame with too many missing packets used to cost an intra refresh: 120-190 ms of
            a damaged picture (with the two-image foveated layout the outer image is repaired half a wave before
            the gaze image, so the two do not line up meanwhile). A resend takes one round trip, 30-45 ms of a held
            picture, and the picture stays clean. The round-trip rules of
            [vr_multilink_repair_rtt](#vr_multilink_repair_rtt) are used for this (waiting up to 80 ms, median
            round trip up to 50 ms), but only on such paths: where the original rules repair (a local network),
            nothing changes. Needs [vr_multilink_repair](#vr_multilink_repair); only clients that know this
            restriction (2.0.202 and later) get it, older clients behave as before. Has no effect when
            `vr_multilink_repair_rtt` is enabled (the round-trip rules are then used everywhere).
        </td>
    </tr>
    <tr>
        <td>Default</td>
        <td colspan="2">@code{}
            enabled
            @endcode</td>
    </tr>
    <tr>
        <td>Example</td>
        <td colspan="2">@code{}
            vr_multilink_repair_far = disabled
            @endcode</td>
    </tr>
</table>

### vr_edge_hold_ms

<table>
    <tr>
        <td>Description</td>
        <td colspan="2">
            VipleStream 2.0: when a button, trigger or grip change reaches the host later than usual, let the game
            see it together with the hand pose of that same moment, for this many milliseconds, before the newest
            pose is used again. The headset sends a tracking sample (poses and buttons) every 1.7 ms. When the
            uplink stalls for a few tens of milliseconds (twice per second over a poor remote path), the samples
            of that time arrive together when it ends and only the newest one is used: the poses were bridged by
            extrapolation meanwhile, but a button cannot be extrapolated - the game learns of a released trigger
            only then, and reads the hand as it is by then. Tossing a ball shows it: the hand moves up, the trigger
            is released, the hand stops; seen 60 ms late the hand is already slow, and the ball does not rise or
            even drops. With this setting the late sample that carries the change is given to the SteamVR driver
            and samples without a further change wait; if the change continues within the same batch (an analog
            trigger going from pressed to released) each step is passed on and the wait restarts, so it ends on the
            sample where the change is complete. Changes that arrive on time are not touched. The head pose is
            part of the same sample and also updates this much later during the wait (SteamVR extrapolates it as
            usual). `0` turns it off. Each use is logged as `[VIPLE-VR-EDGE]`.
        </td>
    </tr>
    <tr>
        <td>Default</td>
        <td colspan="2">@code{}
            12
            @endcode</td>
    </tr>
    <tr>
        <td>Range</td>
        <td colspan="2">0, 4-30</td>
    </tr>
    <tr>
        <td>Example</td>
        <td colspan="2">@code{}
            vr_edge_hold_ms = 0
            @endcode</td>
    </tr>
</table>

### vr_pace_spread_pct

<table>
    <tr>
        <td>Description</td>
        <td colspan="2">
            VipleStream 2.0: spread the packets of each video frame evenly over part of the stream frame period
            instead of sending them all at once. Meant for paths that drop everything for a few milliseconds
            several times per second (measured over a VPN from a remote location): a frame sent at once often
            falls into such a gap as a whole and cannot be recovered, while a spread frame loses only a few
            packets that error correction can rebuild. Measured on such a path with the two ways of sending
            alternating within one session: at 72 fps the client lost a frame 3 times per 10 s instead of 8,
            showed runs of three or more repeated display refreshes about half as often, and the bitrate control
            held a 20-40% higher bitrate, for 7-9 ms more latency; at 144 fps 6 instead of 10 losses per 10 s
            for 3.6 ms more latency.
            `auto` (default): the host turns spreading on by itself while a single link carries the video, resends
            are not carrying the path (see below), and the client keeps reporting blocks it could not recover
            (4 or more in each of two consecutive 10-second windows); it turns it off again after two minutes
            with at most one such block per window, or when resends come into use (20 or more resend requests
            in each of two consecutive windows - a local network where resends work sees 50-190 per window, a
            remote path 1-5). While on, each frame is spread over about 6.5 ms (85% of the frame period at
            144 fps, 46% at 72 fps) - a longer spread did not help more and costs latency. Every switch is
            logged as `[VIPLE-VR-LINK] pacing auto: on|off`.
            `0`: never spread. `1`-`95`: always spread over this percentage of the frame period (for comparisons).
            Packets of one frame are never more than 1 ms apart (small frames are spread over less time), each
            frame is scheduled from the moment it is queued (a late start is caught up at once rather than
            pushed onto the next frame), and resends are not delayed. Links that are being measured, and in
            `vr_multilink = always` a link that only gets a short deadline because another link is carrying
            video, send without spreading.
            @note{Applies only to video sent over [vr_multilink](#vr_multilink) links. Do not force it on with a
            number on a local network: where resends ([vr_multilink_repair](#vr_multilink_repair)) are active, a
            gap of 3 ms in the middle of a spread frame makes the client report the packets that have not been
            sent yet as missing, and the host sends them twice. `auto` does not turn it on there, and turns it
            off within 20 seconds if resends come into use.}
        </td>
    </tr>
    <tr>
        <td>Default</td>
        <td colspan="2">@code{}
            auto
            @endcode</td>
    </tr>
    <tr>
        <td>Range</td>
        <td colspan="2">auto, 0, 1-95</td>
    </tr>
    <tr>
        <td>Example</td>
        <td colspan="2">@code{}
            vr_pace_spread_pct = 0
            @endcode</td>
    </tr>
</table>

### vr_pace_ab_s

<table>
    <tr>
        <td>Description</td>
        <td colspan="2">
            Development only: when [vr_pace_spread_pct](#vr_pace_spread_pct) is set, alternate within each VR session
            between spreading frames and sending them at once every this many seconds, starting with spreading.
            Every switch is logged as `[VIPLE-VR-LINK] pacing A/B: on|off`, right after a 10-second statistics line,
            so that each 10-second window belongs to one state. Used to compare the two on a path whose quality
            changes within minutes. 0 = no switching. Every switch moves the moment a frame is complete by most of a
            frame period and the display-phase control needs 10-20 s to follow, so use at least 120 and ignore the
            first 20 s after each switch.
        </td>
    </tr>
    <tr>
        <td>Default</td>
        <td colspan="2">@code{}
            0
            @endcode</td>
    </tr>
    <tr>
        <td>Range</td>
        <td colspan="2">0 or 10-600</td>
    </tr>
    <tr>
        <td>Example</td>
        <td colspan="2">@code{}
            vr_pace_ab_s = 30
            @endcode</td>
    </tr>
</table>

### vr_capture_late

<table>
    <tr>
        <td>Description</td>
        <td colspan="2">
            VipleStream 2.0: keep waiting for a frame whose GPU work on the host has not finished yet, instead of
            dropping it. Before a frame from the SteamVR driver is copied to the encoder, the host confirms (on
            the CPU) that the driver's GPU work for that frame has completed. This normally takes 1 to 3 ms, and
            the host gives up after a first wait of 5 ms at 120 Hz (700 ms divided by the frame rate, in whole
            milliseconds and kept within 2 to 6 ms; 6 ms at 100 Hz and below). While a game is shown directly (SteamVR
            dashboard closed), the driver's work is queued behind the game's own GPU work for that frame, so the
            wait grows with the GPU time the game needs per frame and can exceed that limit while the game
            still renders at the full display rate. With this option disabled every such frame is dropped (a
            game can lose most of its frames without itself slowing down), and after one second without a
            usable frame the connection to the driver is torn down and re-established, again and again; the
            headset only shows black.
            When enabled, the host keeps waiting for the same frame, for up to three times the recent interval
            between frames published by the driver (at least three display periods, at most
            [vr_capture_late_max_ms](#vr_capture_late_max_ms)), and uses the frame when it is ready: the stream
            slows down to the game's actual frame rate instead of stopping. The connection to the driver is
            torn down only if its GPU work makes no progress at all for 3 seconds, or if none of the frames
            it published over 5 seconds could be used; repeated teardowns are at least 5, 15 and then 30
            seconds apart until frames have been flowing normally for 10 seconds (this spacing is remembered
            for up to a minute after a session ends).
            While a large share of the frames is late (30% or more within one second, until it has stayed below
            5% for 2 seconds), the pacing controller ([vr_latch_mode](#vr_latch_mode)) and the adaptive
            [vr_vsync_to_photons_us](#vr_vsync_to_photons_us) ignore the client's measurements, which then
            reflect the host's GPU load rather than timing; the pacing controller keeps applying only the
            clock difference it has already learned.
            Sessions that use VipleStream's own OpenXR runtime (one GPU per eye, and all sessions on Linux hosts)
            do not wait for frames this way and never drop them for being late. There this option only turns on
            the pause of the measurements described above, and a frame counts as late when the GPU finishes it
            more than the first wait above later than the recent average of the session (of the slower eye with
            one GPU per eye); frames that never get their other eye count as well.
            @note{The waiting applies to SteamVR sessions on Windows hosts only. Enabled by default. With `disabled` the host
            behaves as it did before this option existed (every late frame is dropped); only the log has
            additional lines and fields.}
            @note{Known limitation: "late" means later than that first wait (5 ms at 120 Hz). A game whose
            frames are steadily a little later than that, but which still keeps up with the display rate, is
            treated like an overloaded one: pacing and prediction tracking stay paused for the whole session.
            In the one headset session measured in this state the share of repeated frames was 7.2% against 3.4%
            at normal load; roughly a third of that difference is attributable to the paused pacing, the rest to
            encoding taking longer and less regularly while the GPU is that busy, which this option does not
            change. For the pacing controller the condition can be narrowed to the case where the game no longer
            keeps up with the virtual vsync by setting [vr_capture_overload](#vr_capture_overload) `= cadence`,
            which is off by default.}
        </td>
    </tr>
    <tr>
        <td>Default</td>
        <td colspan="2">@code{}
            enabled
            @endcode</td>
    </tr>
    <tr>
        <td>Example</td>
        <td colspan="2">@code{}
            vr_capture_late = enabled
            @endcode</td>
    </tr>
</table>

### vr_capture_late_max_ms

<table>
    <tr>
        <td>Description</td>
        <td colspan="2">
            VipleStream 2.0: upper limit, in milliseconds, of how long the host waits for the GPU work of one
            frame when [vr_capture_late](#vr_capture_late) is enabled, counted from the moment the host starts
            handling the frame (which is later than the moment the driver published it if the host was still
            waiting for the previous frame). The wait budget itself is three times the recent interval between
            published frames and never less than three display periods (25 ms at 120 Hz), but it never exceeds
            this value, even where three display periods would be longer. A frame that is still not ready when the
            budget runs out is dropped. A larger value keeps very slow games (below roughly 30 frames per
            second) flowing, at the price of holding on for longer to a frame that may never complete; frames
            that old are of little use in VR anyway. The accepted range is 20 to 250; invalid values are
            ignored with a warning in the log.
            @note{Only has an effect with `vr_capture_late = enabled`.}
        </td>
    </tr>
    <tr>
        <td>Default</td>
        <td colspan="2">@code{}
            100
            @endcode</td>
    </tr>
    <tr>
        <td>Example</td>
        <td colspan="2">@code{}
            vr_capture_late_max_ms = 60
            @endcode</td>
    </tr>
</table>

### vr_capture_overload

<table>
    <tr>
        <td>Description</td>
        <td colspan="2">
            VipleStream 2.0: what makes the host stop feeding the client's timing measurements to the pacing
            controller ([vr_latch_mode](#vr_latch_mode)) while [vr_capture_late](#vr_capture_late) is enabled.
            `late` (default): as described under vr_capture_late — while 30% or more of the frames are late, both
            the pacing controller and the adaptive [vr_vsync_to_photons_us](#vr_vsync_to_photons_us) ignore the
            client's measurements.
            `cadence`: the pacing controller is paused only while the compositor's Present no longer keeps up with
            the virtual vsync (the driver reports how many vsync slots each Present spanned: four single-slot
            slips within 10 seconds, until 12 seconds have passed without one; or dense slipping, until 3 seconds
            without one), or while 30% or more of the frames had to be abandoned. A game that keeps the full
            display rate with frames that are steadily late keeps being tracked. Whenever the host cannot tell (no
            timing records from the driver, slips right after a stall within the last 12 seconds, a steady integer
            fraction of the rate that SteamVR's throttle value does not explain, implausible values, less than
            10 seconds of observation), the `late` rule applies. The adaptive vr_vsync_to_photons_us keeps
            ignoring the measurements while frames are late, and additionally while Present is slipping.
            @note{Only has an effect with `vr_capture_late = enabled`. With `late` the decisions are identical to
            earlier versions; the log has additional lines and fields that show what `cadence` would decide.}
            @note{Invalid values are ignored with a warning.}
        </td>
    </tr>
    <tr>
        <td>Default</td>
        <td colspan="2">@code{}
            late
            @endcode</td>
    </tr>
    <tr>
        <td>Example</td>
        <td colspan="2">@code{}
            vr_capture_overload = cadence
            @endcode</td>
    </tr>
</table>

### vr_gpu_priority

<table>
    <tr>
        <td>Description</td>
        <td colspan="2">
            VipleStream 2.0 (Windows): the GPU scheduling priority of the host process while it captures a PCVR
            session. `realtime` (default since 2.0.134): the session starts at realtime priority. On some NVIDIA
            GPUs that priority makes the colour conversion stop for several milliseconds every few tens of seconds;
            when the host sees that happen repeatedly, it lowers the priority to high for the session, and goes back
            to realtime if frames then take longer to leave. The next session starts from what was learned, until
            the host restarts. `high`: as in earlier versions, the priority is high for the duration of the capture,
            so that the host cannot take GPU time away from the game, and it is never changed automatically. With
            `high`, the host's own GPU work for each frame (the copy,
            the colour conversion and the encoder's preparation) is scheduled at the same level as the game: when
            the game keeps the GPU busy, that work waits behind the game's next frame and every stream frame leaves
            about one game frame later. SteamVR's compositor and vrserver already run at realtime priority.
            @note{With hardware-accelerated GPU scheduling on an NVIDIA GPU and
            [nvenc_realtime_hags](#nvenc_realtime_hags) disabled, the priority stays `high` either way, as for
            desktop streaming. The session log states the priority that is in effect.}
            @note{Invalid values are ignored with a warning.}
        </td>
    </tr>
    <tr>
        <td>Default</td>
        <td colspan="2">@code{}
            realtime
            @endcode</td>
    </tr>
    <tr>
        <td>Example</td>
        <td colspan="2">@code{}
            vr_gpu_priority = high
            @endcode</td>
    </tr>
</table>

### vr_gaze_fovea

<table>
    <tr>
        <td>Description</td>
        <td colspan="2">
            VipleStream 2.0 (Windows): enable eye-gaze driven foveated rendering. When enabled and negotiated with a
            compatible client declaring eye gaze capabilities, the host compositor dynamically steers the fovea centre
            based on client gaze samples.
            @note{Applies to VR sessions only. Requires client eye gaze tracking support.}
        </td>
    </tr>
    <tr>
        <td>Default</td>
        <td colspan="2">@code{}
            enabled
            @endcode</td>
    </tr>
    <tr>
        <td>Example</td>
        <td colspan="2">@code{}
            vr_gaze_fovea = enabled
            @endcode</td>
    </tr>
</table>

### vr_fovea_gaze_slew_dps

<table>
    <tr>
        <td>Description</td>
        <td colspan="2">
            VipleStream 2.0: maximum angular slew rate for eye-gaze foveation centre motion, in degrees per second (30-600).
            Limits how fast the foveation centre moves to prevent visual distraction and overshoot.
            @note{Applies when vr_gaze_fovea is enabled.}
        </td>
    </tr>
    <tr>
        <td>Default</td>
        <td colspan="2">@code{}
            200
            @endcode</td>
    </tr>
    <tr>
        <td>Example</td>
        <td colspan="2">@code{}
            vr_fovea_gaze_slew_dps = 200
            @endcode</td>
    </tr>
</table>

### vr_fovea_tiles

<table>
    <tr>
        <td>Description</td>
        <td colspan="2">
            VipleStream 2.0 (Windows, and Linux hosts with an NVIDIA GPU; one GPU or one GPU per eye): foveation as two images per eye instead of a
            warped image. The stream carries, for each eye, the whole view scaled down to one tile plus a same-sized
            tile cut at native detail from where the user is looking (it follows the gaze when the client tracks the
            eyes, and stays straight ahead otherwise). Each tile is a fraction of the per-eye stream size the client
            asked for: `small` (13/18, about the same pixel count as an unsplit stream), `medium` (5/6) or `large`
            (1/1, twice the pixels). Clients from 2.0.122 pick the size in their own settings (Off / Small / Medium /
            Large) and the host follows that choice; the value set here is only used for a client that does not send
            one. `disabled` turns the feature off for every client and keeps the warped foveation (Windows hosts).
            @note{Applies to VR sessions only. Used when the client supports it, asked for foveation, and the render
            size (vr_render_scale_pct) is at least 1.25 times the per-eye stream size; otherwise a session that goes
            through SteamVR falls back to the warped foveation, and one that does not (Linux hosts, and
            vr_windows_runtime_path on Windows) sends the whole picture without foveation.}
        </td>
    </tr>
    <tr>
        <td>Default</td>
        <td colspan="2">@code{}
            small
            @endcode</td>
    </tr>
    <tr>
        <td>Example</td>
        <td colspan="2">@code{}
            vr_fovea_tiles = medium
            @endcode</td>
    </tr>
</table>

### vr_fovea_periph_qp

<table>
    <tr>
        <td>Description</td>
        <td colspan="2">
            VipleStream 2.0 (NVENC; Windows and Linux hosts, with one GPU or one GPU per eye): with @ref vr_fovea_tiles "foveation tiles", how much coarser the
            whole-view tiles are quantized than the gaze tiles, as a QP difference. The whole-view tiles are scaled
            down and only show through outside the gaze tile, so they can carry far fewer bits: a larger value lowers
            the bitrate and the headset's decode time, and makes the area away from where the user looks blurrier.
            `0` encodes all tiles alike; the default, `26`, is about what Steam's built-in streaming uses. Measured at 1152 per eye, 144 Hz: `12` cut the stream from about 104 to
            74 Mbps (Small) and from 161 to 74 Mbps (Large), and the headset's decode time from 3.4 to 2.9 ms and
            from 5.5 to 3.7 ms.
        </td>
    </tr>
    <tr>
        <td>Default</td>
        <td colspan="2">@code{}
            26
            @endcode</td>
    </tr>
    <tr>
        <td>Range</td>
        <td colspan="2">0-30</td>
    </tr>
    <tr>
        <td>Example</td>
        <td colspan="2">@code{}
            vr_fovea_periph_qp = 12
            @endcode</td>
    </tr>
</table>

### vr_netbench_clip

<table>
    <tr>
        <td>Description</td>
        <td colspan="2">
            VipleStream 2.0 (Windows): the video the host plays for the headset's "Test network" button. The test
            streams this clip instead of a game, so every run carries the same picture and only the network differs;
            SteamVR is not started. The clip is a recording of both eyes side by side (width = 2 x height, for example
            4608x2304), ideally at the refresh rate you stream at, in a format Media Foundation can decode on the GPU
            (H.264 or HEVC in an MP4 file). It loops.
            @note{No clip ships with VipleStream. Without one the "VR Network Test" entry is not offered, and the
            headset reports that the test stream did not run.}
        </td>
    </tr>
    <tr>
        <td>Default</td>
        <td colspan="2">@code{}
            netbench/clip.mp4 in the config directory
            @endcode</td>
    </tr>
    <tr>
        <td>Example</td>
        <td colspan="2">@code{}
            vr_netbench_clip = D:\clips\vr_test.mp4
            @endcode</td>
    </tr>
</table>

## Config Files

### file_apps

<table>
    <tr>
        <td>Description</td>
        <td colspan="2">
            The application configuration file path. The file contains a JSON formatted list of applications that
            can be started by Moonlight.
        </td>
    </tr>
    <tr>
        <td>Default</td>
        <td colspan="2">@code{}
            apps.json
            @endcode</td>
    </tr>
    <tr>
        <td>Example</td>
        <td colspan="2">@code{}
            file_apps = apps.json
            @endcode</td>
    </tr>
</table>

### credentials_file

<table>
    <tr>
        <td>Description</td>
        <td colspan="2">
            The file where user credentials for the UI are stored.
        </td>
    </tr>
    <tr>
        <td>Default</td>
        <td colspan="2">@code{}
            sunshine_state.json
            @endcode</td>
    </tr>
    <tr>
        <td>Example</td>
        <td colspan="2">@code{}
            credentials_file = sunshine_state.json
            @endcode</td>
    </tr>
</table>

### log_path

<table>
    <tr>
        <td>Description</td>
        <td colspan="2">
            The path where the Sunshine log is stored.
        </td>
    </tr>
    <tr>
        <td>Default</td>
        <td colspan="2">@code{}
            sunshine.log
            @endcode</td>
    </tr>
    <tr>
        <td>Example</td>
        <td colspan="2">@code{}
            log_path = sunshine.log
            @endcode</td>
    </tr>
</table>

### pkey

<table>
    <tr>
        <td>Description</td>
        <td colspan="2">
            The private key used for the web UI and Moonlight client pairing. For best compatibility,
            this should be an RSA-2048 private key.
            @warning{Not all Moonlight clients support ECDSA keys or RSA key lengths other than 2048 bits.}
        </td>
    </tr>
    <tr>
        <td>Default</td>
        <td colspan="2">@code{}
            credentials/cakey.pem
            @endcode</td>
    </tr>
    <tr>
        <td>Example</td>
        <td colspan="2">@code{}
            pkey = /dir/pkey.pem
            @endcode</td>
    </tr>
</table>

### cert

<table>
    <tr>
        <td>Description</td>
        <td colspan="2">
            The certificate used for the web UI and Moonlight client pairing. For best compatibility,
            this should have an RSA-2048 public key.
            @warning{Not all Moonlight clients support ECDSA keys or RSA key lengths other than 2048 bits.}
        </td>
    </tr>
    <tr>
        <td>Default</td>
        <td colspan="2">@code{}
            credentials/cacert.pem
            @endcode</td>
    </tr>
    <tr>
        <td>Example</td>
        <td colspan="2">@code{}
            cert = /dir/cert.pem
            @endcode</td>
    </tr>
</table>

### file_state

<table>
    <tr>
        <td>Description</td>
        <td colspan="2">
            The file where current state of Sunshine is stored.
        </td>
    </tr>
    <tr>
        <td>Default</td>
        <td colspan="2">@code{}
            sunshine_state.json
            @endcode</td>
    </tr>
    <tr>
        <td>Example</td>
        <td colspan="2">@code{}
            file_state = sunshine_state.json
            @endcode</td>
    </tr>
</table>

## Advanced

### mpquic_enabled

<table>
    <tr>
        <td>Description</td>
        <td colspan="2">
            VipleStream: let clients that turn on "Enable MP-QUIC multipath transport" stream over several network
            paths at once and keep going when one of them drops. Clients that leave the option off are not affected.
            While a stream is running, the host also listens on UDP port 48010.
            @note{Enabled by default since 2.1.277. Before that it was disabled, so the client option had no effect
            until this was added to the configuration file.}
        </td>
    </tr>
    <tr>
        <td>Default</td>
        <td colspan="2">@code{}
            enabled
            @endcode</td>
    </tr>
    <tr>
        <td>Example</td>
        <td colspan="2">@code{}
            mpquic_enabled = disabled
            @endcode</td>
    </tr>
</table>

### fec_percentage

<table>
    <tr>
        <td>Description</td>
        <td colspan="2">
            Percentage of error correcting packets per data packet in each video frame.
            @warning{Higher values can correct for more network packet loss,
            but at the cost of increasing bandwidth usage.}
        </td>
    </tr>
    <tr>
        <td>Default</td>
        <td colspan="2">@code{}
            20
            @endcode</td>
    </tr>
    <tr>
        <td>Range</td>
        <td colspan="2">1-255</td>
    </tr>
    <tr>
        <td>Example</td>
        <td colspan="2">@code{}
            fec_percentage = 20
            @endcode</td>
    </tr>
</table>

### qp

<table>
    <tr>
        <td>Description</td>
        <td colspan="2">
            Quantization Parameter. Some devices don't support Constant Bit Rate. For those devices, QP is used instead.
            @warning{Higher value means more compression, but less quality.}
        </td>
    </tr>
    <tr>
        <td>Default</td>
        <td colspan="2">@code{}
            28
            @endcode</td>
    </tr>
    <tr>
        <td>Example</td>
        <td colspan="2">@code{}
            qp = 28
            @endcode</td>
    </tr>
</table>

### min_threads

<table>
    <tr>
        <td>Description</td>
        <td colspan="2">
            Minimum number of CPU threads used for encoding.
            @note{Increasing the value slightly reduces encoding efficiency, but the tradeoff is usually worth it to
            gain the use of more CPU cores for encoding. The ideal value is the lowest value that can reliably encode
            at your desired streaming settings on your hardware.}
        </td>
    </tr>
    <tr>
        <td>Default</td>
        <td colspan="2">@code{}
            2
            @endcode</td>
    </tr>
    <tr>
        <td>Example</td>
        <td colspan="2">@code{}
            min_threads = 2
            @endcode</td>
    </tr>
</table>

### hevc_mode

<table>
    <tr>
        <td>Description</td>
        <td colspan="2">
            Allows the client to request HEVC Main or HEVC Main10 video streams.
            @warning{HEVC is more CPU-intensive to encode, so enabling this may reduce performance when using software
            encoding.}
        </td>
    </tr>
    <tr>
        <td>Default</td>
        <td colspan="2">@code{}
            0
            @endcode</td>
    </tr>
    <tr>
        <td>Example</td>
        <td colspan="2">@code{}
            hevc_mode = 2
            @endcode</td>
    </tr>
    <tr>
        <td rowspan="4">Choices</td>
        <td>0</td>
        <td>advertise support for HEVC based on encoder capabilities (recommended)</td>
    </tr>
    <tr>
        <td>1</td>
        <td>do not advertise support for HEVC</td>
    </tr>
    <tr>
        <td>2</td>
        <td>advertise support for HEVC Main profile</td>
    </tr>
    <tr>
        <td>3</td>
        <td>advertise support for HEVC Main and Main10 (HDR) profiles</td>
    </tr>
</table>

### av1_mode

<table>
    <tr>
        <td>Description</td>
        <td colspan="2">
            Allows the client to request AV1 Main 8-bit or 10-bit video streams.
            @warning{AV1 is more CPU-intensive to encode, so enabling this may reduce performance when using software
            encoding.}
        </td>
    </tr>
    <tr>
        <td>Default</td>
        <td colspan="2">@code{}
            0
            @endcode</td>
    </tr>
    <tr>
        <td>Example</td>
        <td colspan="2">@code{}
            av1_mode = 2
            @endcode</td>
    </tr>
    <tr>
        <td rowspan="4">Choices</td>
        <td>0</td>
        <td>advertise support for AV1 based on encoder capabilities (recommended)</td>
    </tr>
    <tr>
        <td>1</td>
        <td>do not advertise support for AV1</td>
    </tr>
    <tr>
        <td>2</td>
        <td>advertise support for AV1 Main 8-bit profile</td>
    </tr>
    <tr>
        <td>3</td>
        <td>advertise support for AV1 Main 8-bit and 10-bit (HDR) profiles</td>
    </tr>
</table>

### capture

<table>
    <tr>
        <td>Description</td>
        <td colspan="2">
            Force specific screen capture method.
        </td>
    </tr>
    <tr>
        <td>Default</td>
        <td colspan="2">Automatic.
            Sunshine will use the first capture method available in the order of the table above.</td>
    </tr>
    <tr>
        <td>Example</td>
        <td colspan="2">@code{}
            capture = kms
            @endcode</td>
    </tr>
    <tr>
        <td rowspan="6">Choices</td>
        <td>nvfbc</td>
        <td>Use NVIDIA Frame Buffer Capture to capture direct to GPU memory. This is usually the fastest method for
            NVIDIA cards. NvFBC does not have native Wayland support and does not work with XWayland.
            @note{Applies to Linux only.}</td>
    </tr>
    <tr>
        <td>wlr</td>
        <td>Capture for wlroots based Wayland compositors via wlr-screencopy-unstable-v1. It is possible to capture
            virtual displays in e.g. Hyprland using this method.
            @note{Applies to Linux only.}</td>
    </tr>
    <tr>
        <td>kms</td>
        <td>DRM/KMS screen capture from the kernel. This requires that Sunshine has `cap_sys_admin` capability.
            @note{Applies to Linux only.}</td>
    </tr>
    <tr>
        <td>x11</td>
        <td>Uses XCB. This is the slowest and most CPU intensive so should be avoided if possible.
            @note{Applies to FreeBSD and Linux only.}</td>
    </tr>
    <tr>
        <td>ddx</td>
        <td>Use DirectX Desktop Duplication API to capture the display. This is well-supported on Windows machines.
            @note{Applies to Windows only.}</td>
    </tr>
    <tr>
        <td>wgc</td>
        <td>(beta feature) Use Windows.Graphics.Capture to capture the display.
            @note{Applies to Windows only.}
            @attention{This capture method is not compatible with the Sunshine service.}</td>
    </tr>
</table>

### linux_virtual_display

<table>
    <tr>
        <td>Description</td>
        <td colspan="2">
            VipleStream: on KDE Plasma (KWin Wayland), create a virtual display for each desktop (non-VR) stream at the
            client's resolution and refresh rate, and make it the only display while streaming: the physical displays
            are turned off and come back as they were when the stream ends (also after a crash: a marker file and a
            small watchdog restore them). Falls back to the regular capture when KWin, `kscreen-doctor` or any step is
            unavailable. Used when `capture` is unset, `kwin_virtual`, `kms` or `portal`.
            See docs/linux_virtual_display.md.
            @note{Applies to Linux only.}
        </td>
    </tr>
    <tr>
        <td>Default</td>
        <td colspan="2">@code{}auto@endcode</td>
    </tr>
    <tr>
        <td>Example</td>
        <td colspan="2">@code{}
            linux_virtual_display = disabled
            @endcode</td>
    </tr>
    <tr>
        <td rowspan="2">Choices</td>
        <td>auto</td>
        <td>Use the virtual display when the desktop supports it.</td>
    </tr>
    <tr>
        <td>disabled</td>
        <td>Always capture the physical display.</td>
    </tr>
</table>

### encoder

<table>
    <tr>
        <td>Description</td>
        <td colspan="2">
            Force a specific encoder.
        </td>
    </tr>
    <tr>
        <td>Default</td>
        <td colspan="2">Sunshine will use the first encoder that is available.</td>
    </tr>
    <tr>
        <td>Example</td>
        <td colspan="2">@code{}
            encoder = nvenc
            @endcode</td>
    </tr>
    <tr>
        <td rowspan="5">Choices</td>
        <td>nvenc</td>
        <td>For NVIDIA graphics cards</td>
    </tr>
    <tr>
        <td>quicksync</td>
        <td>For Intel graphics cards</td>
    </tr>
    <tr>
        <td>amdvce</td>
        <td>For AMD graphics cards</td>
    </tr>
    <tr>
        <td>vaapi</td>
        <td>Use VA-API (AMD, Intel)</td>
    </tr>
    <tr>
        <td>vulkan</td>
        <td>Use Vulkan encoder (AMD, Intel, NVIDIA).
            @note{Applies to Linux only.}</td>
    </tr>
    <tr>
        <td>software</td>
        <td>Encoding occurs on the CPU</td>
    </tr>
</table>

## NVIDIA NVENC Encoder

### nvenc_preset

<table>
    <tr>
        <td>Description</td>
        <td colspan="2">
            NVENC encoder performance preset.
            Higher numbers improve compression (quality at given bitrate) at the cost of increased encoding latency.
            Recommended to change only when limited by network or decoder, otherwise similar effect can be accomplished
            by increasing bitrate.
            @note{This option only applies when using NVENC [encoder](#encoder).}
            @note{VR sessions that encode through CUDA (one GPU per eye, the host's own OpenXR runtime, Linux VR) apply the
            NVENC options only when they are set here. If a GPU cannot finish a frame in time with them, it steps down to
            faster settings for the rest of the session.}
        </td>
    </tr>
    <tr>
        <td>Default</td>
        <td colspan="2">@code{}
            1
            @endcode</td>
    </tr>
    <tr>
        <td>Example</td>
        <td colspan="2">@code{}
            nvenc_preset = 1
            @endcode</td>
    </tr>
    <tr>
        <td rowspan="7">Choices</td>
        <td>1</td>
        <td>P1 (fastest)</td>
    </tr>
    <tr>
        <td>2</td>
        <td>P2</td>
    </tr>
    <tr>
        <td>3</td>
        <td>P3</td>
    </tr>
    <tr>
        <td>4</td>
        <td>P4</td>
    </tr>
    <tr>
        <td>5</td>
        <td>P5</td>
    </tr>
    <tr>
        <td>6</td>
        <td>P6</td>
    </tr>
    <tr>
        <td>7</td>
        <td>P7 (slowest)</td>
    </tr>
</table>

### nvenc_twopass

<table>
    <tr>
        <td>Description</td>
        <td colspan="2">
            Enable two-pass mode in NVENC encoder.
            This allows to detect more motion vectors, better distribute bitrate across the frame and more strictly
            adhere to bitrate limits. Disabling it is not recommended since this can lead to occasional bitrate
            overshoot and subsequent packet loss.
            @note{This option only applies when using NVENC [encoder](#encoder).}
        </td>
    </tr>
    <tr>
        <td>Default</td>
        <td colspan="2">@code{}
            quarter_res
            @endcode</td>
    </tr>
    <tr>
        <td>Example</td>
        <td colspan="2">@code{}
            nvenc_twopass = quarter_res
            @endcode</td>
    </tr>
    <tr>
        <td rowspan="3">Choices</td>
        <td>disabled</td>
        <td>One pass (fastest)</td>
    </tr>
    <tr>
        <td>quarter_res</td>
        <td>Two passes, first pass at quarter resolution (faster)</td>
    </tr>
    <tr>
        <td>full_res</td>
        <td>Two passes, first pass at full resolution (slower)</td>
    </tr>
</table>

### nvenc_spatial_aq

<table>
    <tr>
        <td>Description</td>
        <td colspan="2">
            Assign higher QP values to flat regions of the video.
            Recommended to enable when streaming at lower bitrates.
            @note{This option only applies when using NVENC [encoder](#encoder).}
            @warning{Enabling this option may reduce performance.}
        </td>
    </tr>
    <tr>
        <td>Default</td>
        <td colspan="2">@code{}
            disabled
            @endcode</td>
    </tr>
    <tr>
        <td>Example</td>
        <td colspan="2">@code{}
            nvenc_spatial_aq = disabled
            @endcode</td>
    </tr>
</table>

### abr_cut_idr

<table>
    <tr>
        <td>Description</td>
        <td colspan="2">
            VipleStream §LAT-2D: when the adaptive bitrate lowers the bitrate of a normal (non-VR) stream, reset the
            encoder and send an IDR frame. Disabled (default) lowers the bitrate smoothly like VR sessions do: sending a
            large IDR frame while the link is congested makes the congestion worse.
        </td>
    </tr>
    <tr>
        <td>Default</td>
        <td colspan="2">@code{}
            disabled
            @endcode</td>
    </tr>
    <tr>
        <td>Example</td>
        <td colspan="2">@code{}
            abr_cut_idr = enabled
            @endcode</td>
    </tr>
</table>

### nvenc_vbv_increase

<table>
    <tr>
        <td>Description</td>
        <td colspan="2">
            Single-frame VBV/HRD percentage increase.
            By default Sunshine uses single-frame VBV/HRD, which means any encoded video frame size is not expected to
            exceed requested bitrate divided by requested frame rate. Relaxing this restriction can be beneficial and
            act as low-latency variable bitrate, but may also lead to packet loss if the network doesn't have buffer
            headroom to handle bitrate spikes. Maximum accepted value is 400, which corresponds to 5x increased
            encoded video frame upper size limit.
            @note{This option only applies when using NVENC [encoder](#encoder).}
            @warning{Can lead to network packet loss.}
        </td>
    </tr>
    <tr>
        <td>Default</td>
        <td colspan="2">@code{}
            0
            @endcode</td>
    </tr>
    <tr>
        <td>Range</td>
        <td colspan="2">0-400</td>
    </tr>
    <tr>
        <td>Example</td>
        <td colspan="2">@code{}
            nvenc_vbv_increase = 0
            @endcode</td>
    </tr>
</table>

### nvenc_realtime_hags

<table>
    <tr>
        <td>Description</td>
        <td colspan="2">
            Use realtime gpu scheduling priority in NVENC when hardware accelerated gpu scheduling (HAGS) is enabled
            in Windows. Currently, NVIDIA drivers may freeze in encoder when HAGS is enabled, realtime priority is used
            and VRAM utilization is close to maximum. Disabling this option lowers the priority to high, sidestepping
            the freeze at the cost of reduced capture performance when the GPU is heavily loaded.
            @note{This option only applies when using NVENC [encoder](#encoder).}
            @note{Applies to Windows only.}
        </td>
    </tr>
    <tr>
        <td>Default</td>
        <td colspan="2">@code{}
            enabled
            @endcode</td>
    </tr>
    <tr>
        <td>Example</td>
        <td colspan="2">@code{}
            nvenc_realtime_hags = enabled
            @endcode</td>
    </tr>
</table>

### nvenc_latency_over_power

<table>
    <tr>
        <td>Description</td>
        <td colspan="2">
            Adaptive P-State algorithm which NVIDIA drivers employ doesn't work well with low latency streaming,
            so Sunshine requests high power mode explicitly.
            @note{This option only applies when using NVENC [encoder](#encoder).}
            @warning{Disabling this is not recommended since this can lead to significantly increased encoding latency.}
            @note{Applies to Windows only.}
        </td>
    </tr>
    <tr>
        <td>Default</td>
        <td colspan="2">@code{}
            enabled
            @endcode</td>
    </tr>
    <tr>
        <td>Example</td>
        <td colspan="2">@code{}
            nvenc_latency_over_power = enabled
            @endcode</td>
    </tr>
</table>

### nvenc_opengl_vulkan_on_dxgi

<table>
    <tr>
        <td>Description</td>
        <td colspan="2">
            Sunshine can't capture fullscreen OpenGL and Vulkan programs at full frame rate unless they present on
            top of DXGI. With this option enabled Sunshine changes global Vulkan/OpenGL present method to
            "Prefer layered on DXGI Swapchain". This is system-wide setting that is reverted on Sunshine program exit.
            @note{This option only applies when using NVENC [encoder](#encoder).}
            @note{Applies to Windows only.}
        </td>
    </tr>
    <tr>
        <td>Default</td>
        <td colspan="2">@code{}
            enabled
            @endcode</td>
    </tr>
    <tr>
        <td>Example</td>
        <td colspan="2">@code{}
            nvenc_opengl_vulkan_on_dxgi = enabled
            @endcode</td>
    </tr>
</table>

### nvenc_h264_cavlc

<table>
    <tr>
        <td>Description</td>
        <td colspan="2">
            Prefer CAVLC entropy coding over CABAC in H.264 when using NVENC.
            CAVLC is outdated and needs around 10% more bitrate for same quality, but provides slightly faster
            decoding when using software decoder.
            @note{This option only applies when using H.264 format with the
            NVENC [encoder](#encoder).}
        </td>
    </tr>
    <tr>
        <td>Default</td>
        <td colspan="2">@code{}
            disabled
            @endcode</td>
    </tr>
    <tr>
        <td>Example</td>
        <td colspan="2">@code{}
            nvenc_h264_cavlc = disabled
            @endcode</td>
    </tr>
</table>

### nvenc_split_encode

<table>
    <tr>
        <td>Description</td>
        <td colspan="2">
            VipleStream §NVENC-SPLIT (experimental): split-frame encoding. On GPUs with two or three NVENC engines
            (e.g. RTX 4070 Ti and above, RTX 5070 Ti and above) one frame of a single session is split into strips that
            are encoded by several engines in parallel, which can lower the encode latency of large (VR) frames. The
            output is still one standard bitstream, so clients need no change. Applies to both desktop and VR sessions.
            Only HEVC and AV1 are supported, and the NVIDIA driver must support NVENC API 13.0 or newer; otherwise the
            option is ignored and the reason is logged as `[VIPLE-NVENC-SPLIT] ... applied=none reason=...`.
            Any value other than `disabled` makes the encoder talk to the driver with SDK 13.0 structures; with
            `disabled` the encoder uses the same SDK 11.0/12.0 structures as before. If the driver rejects the
            split-frame encoder, Sunshine logs it and recreates the encoder as if the option were `disabled`.
            Measure `[VIPLE-VR-LAT10]` (enc, presentToFirstPkt) before and after enabling it.
            @note{This option only applies when using NVENC [encoder](#encoder). Applies to Windows only.}
        </td>
    </tr>
    <tr>
        <td>Default</td>
        <td colspan="2">@code{}
            disabled
            @endcode</td>
    </tr>
    <tr>
        <td>Example</td>
        <td colspan="2">@code{}
            nvenc_split_encode = two
            @endcode</td>
    </tr>
    <tr>
        <td rowspan="6">Choices</td>
        <td>disabled</td>
        <td>Do not request split-frame encoding (SDK 11.0/12.0 structures, unchanged behavior)</td>
    </tr>
    <tr>
        <td>auto</td>
        <td>NV_ENC_SPLIT_AUTO_MODE: the driver decides from preset, tuning and resolution</td>
    </tr>
    <tr>
        <td>auto_forced</td>
        <td>NV_ENC_SPLIT_AUTO_FORCED_MODE: always split, the driver picks the number of strips</td>
    </tr>
    <tr>
        <td>two</td>
        <td>NV_ENC_SPLIT_TWO_FORCED_MODE: two strips (one strip on single-engine GPUs)</td>
    </tr>
    <tr>
        <td>three</td>
        <td>NV_ENC_SPLIT_THREE_FORCED_MODE: three strips (capped at the number of engines)</td>
    </tr>
    <tr>
        <td>native_off</td>
        <td>NV_ENC_SPLIT_DISABLE_MODE: SDK 13.0 structures with split-frame explicitly off (A/B baseline
            for the API change itself)</td>
    </tr>
</table>

## Intel QuickSync Encoder

### qsv_preset

<table>
    <tr>
        <td>Description</td>
        <td colspan="2">
            The encoder preset to use.
            @note{This option only applies when using quicksync [encoder](#encoder).}
        </td>
    </tr>
    <tr>
        <td>Default</td>
        <td colspan="2">@code{}
            medium
            @endcode</td>
    </tr>
    <tr>
        <td>Example</td>
        <td colspan="2">@code{}
            qsv_preset = medium
            @endcode</td>
    </tr>
    <tr>
        <td rowspan="7">Choices</td>
        <td>veryfast</td>
        <td>fastest (lowest quality)</td>
    </tr>
    <tr>
        <td>faster</td>
        <td>faster (lower quality)</td>
    </tr>
    <tr>
        <td>fast</td>
        <td>fast (low quality)</td>
    </tr>
    <tr>
        <td>medium</td>
        <td>medium (default)</td>
    </tr>
    <tr>
        <td>slow</td>
        <td>slow (good quality)</td>
    </tr>
    <tr>
        <td>slower</td>
        <td>slower (better quality)</td>
    </tr>
    <tr>
        <td>veryslow</td>
        <td>slowest (best quality)</td>
    </tr>
</table>

### qsv_coder

<table>
    <tr>
        <td>Description</td>
        <td colspan="2">
            The entropy encoding to use.
            @note{This option only applies when using H.264 with the quicksync
            [encoder](#encoder).}
        </td>
    </tr>
    <tr>
        <td>Default</td>
        <td colspan="2">@code{}
            auto
            @endcode</td>
    </tr>
    <tr>
        <td>Example</td>
        <td colspan="2">@code{}
            qsv_coder = auto
            @endcode</td>
    </tr>
    <tr>
        <td rowspan="3">Choices</td>
        <td>auto</td>
        <td>let ffmpeg decide</td>
    </tr>
    <tr>
        <td>cabac</td>
        <td>context adaptive binary arithmetic coding - higher quality</td>
    </tr>
    <tr>
        <td>cavlc</td>
        <td>context adaptive variable-length coding - faster decode</td>
    </tr>
</table>

### qsv_slow_hevc

<table>
    <tr>
        <td>Description</td>
        <td colspan="2">
            This options enables use of HEVC on older Intel GPUs that only support low power encoding for H.264.
            @note{This option only applies when using quicksync [encoder](#encoder).}
            @caution{Streaming performance may be significantly reduced when this option is enabled.}
        </td>
    </tr>
    <tr>
        <td>Default</td>
        <td colspan="2">@code{}
            disabled
            @endcode</td>
    </tr>
    <tr>
        <td>Example</td>
        <td colspan="2">@code{}
            qsv_slow_hevc = disabled
            @endcode</td>
    </tr>
</table>

## AMD AMF Encoder

### amd_usage

<table>
    <tr>
        <td>Description</td>
        <td colspan="2">
            The encoder usage profile is used to set the base set of encoding parameters.
            @note{This option only applies when using amdvce [encoder](#encoder).}
            @note{The other AMF options that follow will override a subset of the settings applied by your usage
            profile, but there are hidden parameters set in usage profiles that cannot be overridden elsewhere.}
        </td>
    </tr>
    <tr>
        <td>Default</td>
        <td colspan="2">@code{}
            ultralowlatency
            @endcode</td>
    </tr>
    <tr>
        <td>Example</td>
        <td colspan="2">@code{}
            amd_usage = ultralowlatency
            @endcode</td>
    </tr>
    <tr>
        <td rowspan="5">Choices</td>
        <td>transcoding</td>
        <td>transcoding (slowest)</td>
    </tr>
    <tr>
        <td>webcam</td>
        <td>webcam (slow)</td>
    </tr>
    <tr>
        <td>lowlatency_high_quality</td>
        <td>low latency, high quality (fast)</td>
    </tr>
    <tr>
        <td>lowlatency</td>
        <td>low latency (faster)</td>
    </tr>
    <tr>
        <td>ultralowlatency</td>
        <td>ultra low latency (fastest)</td>
    </tr>
</table>

### amd_rc

<table>
    <tr>
        <td>Description</td>
        <td colspan="2">
            The encoder rate control.
            @note{This option only applies when using amdvce [encoder](#encoder).}
            @warning{The `vbr_latency` option generally works best, but some bitrate overshoots may still occur.
            Enabling HRD allows all bitrate based rate controls to better constrain peak bitrate, but may result in
            encoding artifacts depending on your card.}
        </td>
    </tr>
    <tr>
        <td>Default</td>
        <td colspan="2">@code{}
            vbr_latency
            @endcode</td>
    </tr>
    <tr>
        <td>Example</td>
        <td colspan="2">@code{}
            amd_rc = vbr_latency
            @endcode</td>
    </tr>
    <tr>
        <td rowspan="4">Choices</td>
        <td>cqp</td>
        <td>constant qp mode</td>
    </tr>
    <tr>
        <td>cbr</td>
        <td>constant bitrate</td>
    </tr>
    <tr>
        <td>vbr_latency</td>
        <td>variable bitrate, latency constrained</td>
    </tr>
    <tr>
        <td>vbr_peak</td>
        <td>variable bitrate, peak constrained</td>
    </tr>
</table>

### amd_enforce_hrd

<table>
    <tr>
        <td>Description</td>
        <td colspan="2">
            Enable Hypothetical Reference Decoder (HRD) enforcement to help constrain the target bitrate.
            @note{This option only applies when using amdvce [encoder](#encoder).}
            @warning{HRD is known to cause encoding artifacts or negatively affect encoding quality on certain cards.}
        </td>
    </tr>
    <tr>
        <td>Default</td>
        <td colspan="2">@code{}
            disabled
            @endcode</td>
    </tr>
    <tr>
        <td>Example</td>
        <td colspan="2">@code{}
            amd_enforce_hrd = disabled
            @endcode</td>
    </tr>
</table>

### amd_quality

<table>
    <tr>
        <td>Description</td>
        <td colspan="2">
            The quality profile controls the tradeoff between speed and quality of encoding.
            @note{This option only applies when using amdvce [encoder](#encoder).}
        </td>
    </tr>
    <tr>
        <td>Default</td>
        <td colspan="2">@code{}
            balanced
            @endcode</td>
    </tr>
    <tr>
        <td>Example</td>
        <td colspan="2">@code{}
            amd_quality = balanced
            @endcode</td>
    </tr>
    <tr>
        <td rowspan="3">Choices</td>
        <td>speed</td>
        <td>prefer speed</td>
    </tr>
    <tr>
        <td>balanced</td>
        <td>balanced</td>
    </tr>
    <tr>
        <td>quality</td>
        <td>prefer quality</td>
    </tr>
</table>

### amd_preanalysis

<table>
    <tr>
        <td>Description</td>
        <td colspan="2">
            Preanalysis can increase encoding quality at the cost of latency.
            @note{This option only applies when using amdvce [encoder](#encoder).}
        </td>
    </tr>
    <tr>
        <td>Default</td>
        <td colspan="2">@code{}
            disabled
            @endcode</td>
    </tr>
    <tr>
        <td>Example</td>
        <td colspan="2">@code{}
            amd_preanalysis = disabled
            @endcode</td>
    </tr>
</table>

### amd_vbaq

<table>
    <tr>
        <td>Description</td>
        <td colspan="2">
            Variance Based Adaptive Quantization (VBAQ) can increase subjective visual quality by prioritizing
            allocation of more bits to smooth areas compared to more textured areas.
            @note{This option only applies when using amdvce [encoder](#encoder).}
        </td>
    </tr>
    <tr>
        <td>Default</td>
        <td colspan="2">@code{}
            enabled
            @endcode</td>
    </tr>
    <tr>
        <td>Example</td>
        <td colspan="2">@code{}
            amd_vbaq = enabled
            @endcode</td>
    </tr>
</table>

### amd_coder

<table>
    <tr>
        <td>Description</td>
        <td colspan="2">
            The entropy encoding to use.
            @note{This option only applies when using H.264 with the amdvce
            [encoder](#encoder).}
        </td>
    </tr>
    <tr>
        <td>Default</td>
        <td colspan="2">@code{}
            auto
            @endcode</td>
    </tr>
    <tr>
        <td>Example</td>
        <td colspan="2">@code{}
            amd_coder = auto
            @endcode</td>
    </tr>
    <tr>
        <td rowspan="3">Choices</td>
        <td>auto</td>
        <td>let ffmpeg decide</td>
    </tr>
    <tr>
        <td>cabac</td>
        <td>context adaptive binary arithmetic coding - faster decode</td>
    </tr>
    <tr>
        <td>cavlc</td>
        <td>context adaptive variable-length coding - higher quality</td>
    </tr>
</table>

## VideoToolbox Encoder

### vt_coder

<table>
    <tr>
        <td>Description</td>
        <td colspan="2">
            The entropy encoding to use.
            @note{This option only applies when using macOS.}
        </td>
    </tr>
    <tr>
        <td>Default</td>
        <td colspan="2">@code{}
            auto
            @endcode</td>
    </tr>
    <tr>
        <td>Example</td>
        <td colspan="2">@code{}
            vt_coder = auto
            @endcode</td>
    </tr>
    <tr>
        <td rowspan="3">Choices</td>
        <td>auto</td>
        <td>let ffmpeg decide</td>
    </tr>
    <tr>
        <td>cabac</td>
        <td>context adaptive binary arithmetic coding - faster decode</td>
    </tr>
    <tr>
        <td>cavlc</td>
        <td>context adaptive variable-length coding - higher quality</td>
    </tr>
</table>

### vt_software

<table>
    <tr>
        <td>Description</td>
        <td colspan="2">
            Force Video Toolbox to use software encoding.
            @note{This option only applies when using macOS.}
        </td>
    </tr>
    <tr>
        <td>Default</td>
        <td colspan="2">@code{}
            auto
            @endcode</td>
    </tr>
    <tr>
        <td>Example</td>
        <td colspan="2">@code{}
            vt_software = auto
            @endcode</td>
    </tr>
    <tr>
        <td rowspan="4">Choices</td>
        <td>auto</td>
        <td>let ffmpeg decide</td>
    </tr>
    <tr>
        <td>disabled</td>
        <td>disable software encoding</td>
    </tr>
    <tr>
        <td>allowed</td>
        <td>allow software encoding</td>
    </tr>
    <tr>
        <td>forced</td>
        <td>force software encoding</td>
    </tr>
</table>

### vt_realtime

<table>
    <tr>
        <td>Description</td>
        <td colspan="2">
            Realtime encoding.
            @note{This option only applies when using macOS.}
            @warning{Disabling realtime encoding might result in a delayed frame encoding or frame drop.}
        </td>
    </tr>
    <tr>
        <td>Default</td>
        <td colspan="2">@code{}
            enabled
            @endcode</td>
    </tr>
    <tr>
        <td>Example</td>
        <td colspan="2">@code{}
            vt_realtime = enabled
            @endcode</td>
    </tr>
</table>

## VA-API Encoder

### vaapi_strict_rc_buffer

<table>
    <tr>
        <td>Description</td>
        <td colspan="2">
            Enabling this option can avoid dropped frames over the network during scene changes, but video quality may
            be reduced during motion.
            @note{This option only applies for H.264 and HEVC when using VA-API [encoder](#encoder) on AMD GPUs.}
        </td>
    </tr>
    <tr>
        <td>Default</td>
        <td colspan="2">@code{}
            disabled
            @endcode</td>
    </tr>
    <tr>
        <td>Example</td>
        <td colspan="2">@code{}
            vaapi_strict_rc_buffer = enabled
            @endcode</td>
    </tr>
</table>

## Vulkan Encoder

### vk_tune

<table>
    <tr>
        <td>Description</td>
        <td colspan="2">
            Encoder tuning preset. Low latency modes reduce encoding delay at the cost of quality.
            @note{This option only applies when using Vulkan [encoder](#encoder).}
        </td>
    </tr>
    <tr>
        <td>Default</td>
        <td colspan="2">@code{}
            2
            @endcode</td>
    </tr>
    <tr>
        <td>Example</td>
        <td colspan="2">@code{}
            vk_tune = 1
            @endcode</td>
    </tr>
    <tr>
        <td>Options</td>
        <td>0 (default)</td>
        <td>Let the driver decide</td>
    </tr>
    <tr>
        <td></td>
        <td>1 (hq)</td>
        <td>High Quality</td>
    </tr>
    <tr>
        <td></td>
        <td>2 (ll)</td>
        <td>Low Latency</td>
    </tr>
    <tr>
        <td></td>
        <td>3 (ull)</td>
        <td>Ultra Low Latency</td>
    </tr>
    <tr>
        <td></td>
        <td>4 (lossless)</td>
        <td>Lossless</td>
    </tr>
</table>

### vk_rc_mode

<table>
    <tr>
        <td>Description</td>
        <td colspan="2">
            Rate control mode for encoding. Auto lets the driver decide.
            @note{This option only applies when using Vulkan [encoder](#encoder).}
        </td>
    </tr>
    <tr>
        <td>Default</td>
        <td colspan="2">@code{}
            4
            @endcode</td>
    </tr>
    <tr>
        <td>Example</td>
        <td colspan="2">@code{}
            vk_rc_mode = 2
            @endcode</td>
    </tr>
    <tr>
        <td>Options</td>
        <td>0</td>
        <td>Auto (driver decides)</td>
    </tr>
    <tr>
        <td></td>
        <td>1</td>
        <td>CQP (Constant QP)</td>
    </tr>
    <tr>
        <td></td>
        <td>2</td>
        <td>CBR (Constant Bitrate)</td>
    </tr>
    <tr>
        <td></td>
        <td>4</td>
        <td>VBR (Variable Bitrate)</td>
    </tr>
</table>

## Software Encoder

### sw_preset

<table>
    <tr>
        <td>Description</td>
        <td colspan="2">
            The encoder preset to use.
            @note{This option only applies when using software [encoder](#encoder).}
            @note{From [FFmpeg](https://trac.ffmpeg.org/wiki/Encode/H.264#preset).
            <br>
            <br>
            A preset is a collection of options that will provide a certain encoding speed to compression ratio. A slower
            preset will provide better compression (compression is quality per filesize). This means that, for example, if
            you target a certain file size or constant bit rate, you will achieve better quality with a slower preset.
            Similarly, for constant quality encoding, you will simply save bitrate by choosing a slower preset.
            <br>
            <br>
            Use the slowest preset that you have patience for.}
        </td>
    </tr>
    <tr>
        <td>Default</td>
        <td colspan="2">@code{}
            superfast
            @endcode</td>
    </tr>
    <tr>
        <td>Example</td>
        <td colspan="2">@code{}
            sw_preset = superfast
            @endcode</td>
    </tr>
    <tr>
        <td rowspan="9">Choices</td>
        <td>ultrafast</td>
        <td>fastest</td>
    </tr>
    <tr>
        <td>superfast</td>
        <td></td>
    </tr>
    <tr>
        <td>veryfast</td>
        <td></td>
    </tr>
    <tr>
        <td>faster</td>
        <td></td>
    </tr>
    <tr>
        <td>fast</td>
        <td></td>
    </tr>
    <tr>
        <td>medium</td>
        <td></td>
    </tr>
    <tr>
        <td>slow</td>
        <td></td>
    </tr>
    <tr>
        <td>slower</td>
        <td></td>
    </tr>
    <tr>
        <td>veryslow</td>
        <td>slowest</td>
    </tr>
</table>

### sw_tune

<table>
    <tr>
        <td>Description</td>
        <td colspan="2">
            The tuning preset to use.
            @note{This option only applies when using software [encoder](#encoder).}
            @note{From [FFmpeg](https://trac.ffmpeg.org/wiki/Encode/H.264#preset).
            <br>
            <br>
            You can optionally use -tune to change settings based upon the specifics of your input.
            }
        </td>
    </tr>
    <tr>
        <td>Default</td>
        <td colspan="2">@code{}
            zerolatency
            @endcode</td>
    </tr>
    <tr>
        <td>Example</td>
        <td colspan="2">@code{}
            sw_tune = zerolatency
            @endcode</td>
    </tr>
    <tr>
        <td rowspan="6">Choices</td>
        <td>film</td>
        <td>use for high quality movie content; lowers deblocking</td>
    </tr>
    <tr>
        <td>animation</td>
        <td>good for cartoons; uses higher deblocking and more reference frames</td>
    </tr>
    <tr>
        <td>grain</td>
        <td>preserves the grain structure in old, grainy film material</td>
    </tr>
    <tr>
        <td>stillimage</td>
        <td>good for slideshow-like content</td>
    </tr>
    <tr>
        <td>fastdecode</td>
        <td>allows faster decoding by disabling certain filters</td>
    </tr>
    <tr>
        <td>zerolatency</td>
        <td>good for fast encoding and low-latency streaming</td>
    </tr>
</table>

<div class="section_buttons">

| Previous          |                            Next |
|:------------------|--------------------------------:|
| [Legal](legal.md) | [App Examples](app_examples.md) |

</div>

<details style="display: none;">
  <summary></summary>
  [TOC]
</details>
