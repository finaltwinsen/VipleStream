# VipleStream on the Steam Frame — user guide

<a id="en"></a>**English** · [繁體中文](#zh-tw)

Part of the [VipleStream README](../README.md#en). Installing on the headset is in the README; building and debugging the headset client is in [`steam_frame_client.md`](steam_frame_client.md).

VipleStream opens in its own VR interface (laser pointer: trigger = click, grip = right click, B = back). There is no mode to pick: choose a host and you get one list with its games, **Desktop**, **SteamVR Home** and a **Video** tile. What you pick decides how it opens.

| You pick | What happens |
|---|---|
| A VR-only game, or **SteamVR Home** | Goes straight into VR: the host starts SteamVR and the game. Before starting, the client measures the round trip and waits if the connection is too slow for VR. If the host cannot stream VR right now, you are told why and the game is not started. |
| A game that works both flat and in VR | Asks once, **Play in VR** or **Play on virtual screen**, and remembers the answer for that game. |
| Any other game, or **Desktop** | Opens on a large virtual screen. |
| **Video** | Flat, 3D side-by-side / top-bottom, 180° and 360° videos from the headset, a URL, folders shared by a paired PC (turn off with `media_share = disabled`), or YouTube through the built-in browser's **Play in VR**. Built-in file manager: new folder, copy, move and delete on the headset and, when the PC allows it (`media_write = enabled`), in the shared folders (drives shared with `media_dirs = *` stay read-only). |

**Video controls:** A play/pause · B exit · trigger control bar · grip recentre · stick left/right ±10 s · stick up/down nearer/farther.

**Xbox controller mode (2.0.68+):** some VR games (for example Assetto Corsa, Assetto Corsa Competizione, GRIP) only read a gamepad or wheel, so VR controllers do nothing in them. When the running game's Steam store page does not list *Tracked Controller Support*, the host plugs in a virtual Xbox 360 controller and drives it from both Frame controllers (right A/B/X/Y, left d-pad, bumpers → LB/RB, triggers → LT/RT, sticks → LS/RS, right menu → Start, left view → Back). Hold **both menu buttons for 2 seconds** to switch by hand; the choice is remembered per game. Needs ViGEmBus on the host; turn it off with `vr_padmode = disabled`.

**VR shortcuts:** a Steam game that is not in Steam's VR list can still be started as VR. On the host, set `vr_shortcuts` (web UI, VR tab, or `sunshine.conf`). Entries are separated by semicolons: `<app id>[,auto|vr|xbox] [arguments]`, for example `593600,vr -pixarkvr`. `auto` uses the controller check above; `vr` always uses VR controllers; `xbox` always uses the virtual pad. Arguments are passed only for the VR launch (`steam.exe -applaunch`). The game's normal 2D launch is unchanged.

**Steering wheel (2.0.75+):** in Xbox controller mode you can steer by turning the two controllers like a wheel; the angle replaces the left stick's left/right. Turn it on in the settings, or press and hold both thumbsticks for 1.5 seconds during a stream, and pick the steering range (180° to 900°).

**Virtual keyboard and flat-screen streams (2.0.175+):** in a VR stream, hold **menu + grip on one hand for 1 second** to open a keyboard in front of you; point and pull the trigger to type on the host, and drag the white bar under it to move it. While it is open, controller buttons are not sent to the game. In a flat-screen stream on the headset the same two gestures as in VR work: both menu buttons for 2 seconds turns the controllers into an Xbox controller instead of a laser mouse, both thumbsticks for 1.5 seconds switches the steering wheel. Some racing games need their own input setting changed first (Assetto Corsa Competizione: Options → Controls → Driving control → gamepad). The **?** button in the toolbar lists every shortcut.

**VR settings (2.0.122):**
- **Sharper where you look (foveated streaming)** — Off / Small / Medium / Large. Each eye is sent as a reduced picture of the whole view plus a full-detail picture that follows your gaze (it stays straight ahead without eye tracking). Small is the default and draws the least headset power; a larger size keeps more detail away from where you look, at the cost of bandwidth, power and a little delay. Needs a 2.0.122 host.
- **Frame rate** — Automatic (half rate while the network is unstable, back to full by itself), Full, Half, or Half with synthesized in-between frames.
- **Test network** — streams a fixed clip from the host at rising resolutions, three ladders at 144 Hz (home Wi-Fi plus the adapter, adapter only, then home Wi-Fi plus the adapter again), and remembers whether to keep home Wi-Fi or use the adapter only. The host needs a test clip (`vr_netbench_clip`); none is shipped.
- **Send the headset microphone to the PC** — your voice arrives on the host's *Steam Streaming Microphone* device; select it in the game or voice chat app.
- **Recentre** — a SteamVR recentre (hold the Steam button) also re-places the VipleStream panels; in the VipleStream interface, hold the menu button for 1 second.

**Low battery (2.0.70+):** while streaming, a small battery icon appears at the top right of your view at 15 % or less (not charging), with one beep. Note that under a heavy streaming load the Frame can power off well above 15 % (see [SteamOS#3040](https://github.com/ValveSoftware/SteamOS/issues/3040)); keep a power bank at hand for long sessions.

To leave a desktop or VR stream, hold **A+X+trigger+grip**; you return to the VipleStream interface. If SteamVR opens the Steam menu over a new session, press the Steam button to close it.

---

<a id="zh-tw"></a>

# 在 Steam Frame 上使用 VipleStream

[English](#en) · **繁體中文**

[VipleStream README](../README.md#zh-tw) 的一部分。頭盔的安裝方式在 README；建置與偵錯頭盔用戶端見 [`steam_frame_client.md`](steam_frame_client.md)。

VipleStream 會開在自己的 VR 介面裡（雷射指標：扳機＝點選、握把＝右鍵、B＝返回）。不用先選模式：選好主機後只有一份清單，裡面有它的遊戲、**Desktop**、**SteamVR Home** 和一塊「**影片**」。點哪一個，就決定怎麼開。

| 你點的 | 會發生什麼 |
|---|---|
| 只能 VR 的遊戲，或 **SteamVR Home** | 直接進 VR：主機會啟動 SteamVR 和遊戲。開始前會先量往返時間，連線太慢時會先等。主機當下不能串 VR 時會顯示原因，不會啟動遊戲。 |
| 平面與 VR 都能玩的遊戲 | 問一次要「**在 VR 中遊玩**」還是「**在虛擬螢幕上遊玩**」，並記住這款遊戲的選擇。 |
| 其他遊戲，或 **Desktop** | 開在大型虛擬螢幕上。 |
| **影片** | 播放平面、3D 左右／上下、180°、360° 影片；來源可以是頭盔本機、網址、配對 PC 分享的資料夾（`media_share = disabled` 可關閉），或內建瀏覽器的「**在 VR 中遊玩**」（YouTube 等）。內建檔案管理：頭盔本機可新增資料夾、複製、移動、刪除；PC 允許時（`media_write = enabled`）分享的資料夾也可以（用 `media_dirs = *` 分享的磁碟機仍是唯讀）。 |

**影片的操作：** A 播放／暫停 · B 離開 · 扳機叫出控制列 · 握把重新置中 · 搖桿左右快轉 ±10 秒 · 搖桿上下調遠近。

**Xbox 手把模式（2.0.68 起）：** 有些 VR 遊戲（例如 Assetto Corsa、Assetto Corsa Competizione、GRIP）只讀手把或方向盤，VR 手把在裡面完全沒反應。執行中的遊戲在 Steam 商店沒有標「Tracked Controller Support」時，主機會插上一支虛擬 Xbox 360 手把，用兩支 Frame 手把操作（右手 A／B／X／Y、左手十字鍵、肩鍵→LB／RB、扳機→LT／RT、搖桿→LS／RS、右手 menu→Start、左手 view→Back）。**兩支選單鍵同時按住 2 秒**可以手動切換，每款遊戲會記住你的選擇。主機要裝 ViGEmBus；用 `vr_padmode = disabled` 可以關閉。

**VR 捷徑：** 不在 Steam VR 清單裡的 Steam 遊戲也可以當成 VR 啟動。在主機設定 `vr_shortcuts`（網頁設定的 VR 頁，或 `sunshine.conf`）。以分號分隔，每項 `<app id>[,auto|vr|xbox] [參數]`，例如 `593600,vr -pixarkvr`。`auto` 照上面的手把判斷；`vr` 一律用 VR 手把；`xbox` 一律用虛擬手把。參數只在 VR 啟動時經 `steam.exe -applaunch` 帶上，這個遊戲的一般 2D 啟動不變。

**方向盤（2.0.75 起）：** Xbox 手把模式下，可以把兩支手把像握方向盤一樣轉動來轉向，角度取代左搖桿的左右。在設定頁打開，或串流中同時按住兩支搖桿 1.5 秒切換；轉向角度可選（180°～900°）。

**虛擬鍵盤與 2D 串流（2.0.175 起）：** VR 串流中**同一手的選單鍵＋握把按住 1 秒**，面前會出現鍵盤；指著鍵扣扳機就是在主機上打字，拖鍵盤下方的白條可以移動它。鍵盤開著時控制器的按鍵不會送給遊戲。頭盔上的 2D 串流用和 VR 相同的兩個操作：兩支選單鍵 2 秒把控制器從雷射滑鼠變成 Xbox 手把，兩支搖桿 1.5 秒切換方向盤。有些賽車遊戲要先改遊戲自己的輸入設定（Assetto Corsa Competizione：選項 → 控制 → DRIVING CONTROL → 手柄）。工具列的 **?** 鍵會列出所有快捷鍵。

**VR 設定（2.0.122）：**
- **視線所在更清晰（注視點串流）**——關閉／小／中／大。每隻眼睛送兩張畫面：整個視野縮小的一張，加上跟著視線走、保留完整細節的一張（沒有眼動追蹤時固定在正前方）。預設「小」，頭盔最省電；選大一點，視線以外的地方也比較清楚，代價是流量、耗電和一點延遲。主機要 2.0.122。
- **幀率**——自動（網路不穩時降到半速，穩定後自己回來）、全速、半速、半速加補幀。
- **測試網路**——主機播放固定的片段，解析度一階一階往上，以 144 Hz 跑三輪（家用 Wi-Fi＋轉接器、只用轉接器、再一次家用 Wi-Fi＋轉接器），記住要保留家用 Wi-Fi 還是只用轉接器。主機上要放測試片段（`vr_netbench_clip`），安裝包沒有附。
- **傳送頭盔麥克風至電腦**——聲音會出現在主機的「Steam Streaming Microphone」裝置，在遊戲或語音軟體裡選它。
- **重新置中**——SteamVR 的重新置中（長按 Steam 鍵）也會重擺 VipleStream 的面板；在 VipleStream 介面裡長按選單鍵 1 秒。

**低電量（2.0.70 起）：** 串流時電量 ≤ 15% 且沒在充電，視野右上角會出現小電池圖示並嘟一聲。注意：高負載串流時 Frame 可能在電量遠高於 15% 時就斷電（見 [SteamOS#3040](https://github.com/ValveSoftware/SteamOS/issues/3040)），長時間遊玩建議準備行動電源。

要離開桌面或 VR 串流，按住 **A+X+扳機+握把**，會回到 VipleStream 介面。新場次開始時如果 SteamVR 的 Steam 選單蓋在上面，按 Steam 鍵關掉即可。
