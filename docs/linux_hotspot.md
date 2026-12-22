# Linux 主機加入頭盔熱點（§HOTSPOT-LINUX）

Steam Frame 頭盔可以一邊連家用 Wi-Fi、一邊開 6 GHz 熱點。host 的另一張無線網卡加入這個熱點後，多連線的第二條就走這條
不經家用 AP 的專線。Windows 從 §VR-HOTSPOT-AUTO 起就會自動加入；2.0.466 起 Linux 主機也會，做法是 NetworkManager 的 D-Bus。

## 1. 硬體

- **建議：Valve 的專用無線適配器**（Realtek RTL8832CU，USB ID `28DE:2432`）。核心 7.x 的 `rtw89_8852cu` 驅動已經認得這個 ID，
  插上就是一張普通的 Wi-Fi 網卡（可以連 6 GHz）。不必另外裝驅動。
- 其他無線網卡也可以，條件是：
  - 支援熱點所在的頻段。頭盔熱點預設是 6 GHz。沒有 6 GHz 的網卡（例如 Intel AX200）、或 6 GHz 不能連這種熱點的網卡
    （例如 Intel AX210）只能連 5 GHz 的熱點——見第 2 節「用不了 6 GHz 的網卡」；
  - 閒著，或者（2.1.27 起，§HOTSPOT-BORROW）連著別的網路但 client 不走這張卡——見第 2 節「借用」。

## 2. 什麼時候會做、做了什麼

- 條件：`vr_hotspot_autoconnect`（網頁設定，預設開）＋頭盔在這一場送了熱點資訊（VR 場次，或宣告 HOTSPOT_FLAT 的平面場次）
  ＋client 不是經 Tailscale 從外面連進來。不加環境變數、不另設開關。
- 挑網卡：「閒著」的無線網卡（NetworkManager 的 `DISCONNECTED`）優先；同時有好幾張時 Valve 適配器優先。有線網卡不動。
- **借用（§HOTSPOT-BORROW，2.1.27 起，網頁設定「借用已連線的 Wi-Fi 網卡加入頭盔熱點」＝`vr_hotspot_borrow_wifi`，預設開）**：
  沒有閒著的無線網卡時，**連著別的網路的那張也拿來用**（例如原本連家用 Wi-Fi 的 wlan0），條件是：
  - 這一場 client 的路徑**不在這張卡上**：server 在 `/launch`、`/resume` 記下 client 連進來的本機位址與 client 位址，
    借用前找出「那個本機位址所在的網卡」與「路由到 client 的出口網卡」，這張卡是其中之一就**絕對不借**；
  - 那條路徑**活著**（兩張網卡都 up／running）。對不到網卡、或還沒有任何 `/launch` 紀錄時不借；
  - 這張卡目前是 `ACTIVATED`（正在連或正在斷的不搶）。
  借用時記下這張卡原本那筆連線的 **UUID** 與 `Device.Autoconnect`，並把這張卡的 autoconnect 暫停（只是 NetworkManager
  執行期的值，不寫設定檔；不然熱點連不上的空檔 NetworkManager 會自己接回家用 Wi-Fi，兩邊搶來搶去）。
  串流結束（25 秒寬限沒有新場次接手、或頭盔說熱點關了）時：離開熱點、恢復 autoconnect，**明確啟用原本那筆連線**並等它連上
  （最多 20 秒，log 記秒數）；這段時間如果使用者或 NetworkManager 已經在這張卡上接了別的，就不動。原本閒著的卡維持閒著。
  server 被 kill、當掉時：NetworkManager 因 `bind-activation` 立刻斷開並刪掉暫時連線；借用紀錄（網卡名稱、原連線 UUID、
  原本的 autoconnect，不含 SSID）寫在標記檔，**server 下一次啟動時**（system unit 的 `Restart=` 約 2 秒）照同樣規則接回原連線。
  被 kill 之後又沒有重新啟動的話，只能靠 NetworkManager（這時這張卡的 autoconnect 還是暫停的，要手動 `nmcli device connect` 或重開 server）。
- **用不了 6 GHz 的網卡（§HOTSPOT-5G-FALLBACK，2026-12-22 起）**：頭盔的 6 GHz 熱點宣告的法規功率類型是 VLP（very low power）。Linux 核心會
  檢查網卡的頻道旗標：Intel AX210 的 6 GHz 頻道帶 `NO_6GHZ_VLP_CLIENT`，核心收得到熱點的信標、但標成不能用
  （`use_for=0`、`6GHZ_PWR_MISMATCH`），不列進掃描結果，NetworkManager 永遠看不到。Windows 的驅動不檢查這一項。
  - 熱點在 6 GHz（或頻段不明）時，挑網卡前先用 generic netlink 向 nl80211 問那個頻道的旗標（`GET_WIPHY`，不需要 root、不連結 libnl；
    `vr_linux_nl80211.h`）。頻道不存在、被法規關掉、或不可以連 VLP 熱點 → 這張不挑、不借；有別張能用就用別張。
  - 都不能用時馬上回報 `UNREACHABLE`＋旗標 `NEED_5GHZ`（0x08），不試那 40 秒。頭盔照「連不到」處理，馬上暫停熱點；
    熱點本來就在 5 GHz（頭盔的家用 Wi-Fi 在 6 GHz 時）則重送正確的頻段，server 照新的頻段重新連。
    頭盔自動把熱點換到 5 GHz 的程式寫好了但預設關著（原因見 `docs/steam_frame_client.md`）。舊版 client 忽略這個旗標，照一般的「連不到」處理。
  - 問不到、回答不完整、或核心太舊沒有這個旗標時照舊連連看。熱點實際上不是 VLP 時事先分不出來，也會改走 5 GHz。
  - 同一個熱點換了頻段或頻道（SSID 不變）時不沿用上一輪的連線。5 GHz 熱點跟著頭盔的家用 Wi-Fi 頻道走：第一次連線釘在頭盔說的頻道，
    之後重連就不釘，頭盔漫遊換頻道也找得到。頻道不明（0）時不釘。
  - 頭盔只是查詢（熱點還沒開）時，這種網卡照樣回 `READY`。
  - 借來的網卡還在連回原本的連線時（重試途中才查到要改 5 GHz、或上一場剛收場），收到新的熱點資訊會等它連好再借，最多 20 秒；
    這段時間頭盔關掉熱點或場次結束就放棄。不符合借用條件的網卡不等，照樣回 `NO_ADAPTER`。
- 建一筆**暫時**的連線設定（名稱 `VipleStream-Headset-Hotspot`）：
  - 只在 NetworkManager 的記憶體裡（`persist=volatile`），不寫 `/etc/NetworkManager/system-connections`，斷線就自動刪掉；
  - 綁在 server 的 D-Bus 連線上（`bind-activation=dbus-client`）：server 停止、被 kill、當掉，NetworkManager 都會斷開並刪除；
  - 不自動連線、只給 server 這個使用者（`connection.permissions`）、不設預設路由、不收 DNS、IPv6 不設、關掉 Wi-Fi 省電
    （`802-11-wireless.powersave` = 2）。
  - 比照 Steam 適配器的「VR 模式」：同一個熱點上次連上時記下 BSSID（只在記憶體，不進 log、不寫檔），之後的重連與下一輪鎖定它
    （目的是讓 NetworkManager 不替這筆連線設 wpa_supplicant 的 bgscan、不漫遊；依 NM 的行為推定，**還沒實機驗過**，見第 5 節）；鎖了連不上時下一次拿掉。
    第一次連線還不知道 BSSID：先掃描要 `wifi.scan` 權限，不在第 3 節的兩個動作裡，所以不做。
    頻寬（6 GHz 160 MHz）由熱點決定，用戶端沒有可設的項目（`iw dev wlanX link` 看得到實際寬度）。
- 連上並拿到位址後，多連線每秒列一次網卡（§VR-MULTILINK-HOTADD）就會看到這張，不必另外設定。
- 收場：串流結束 25 秒內沒有新的場次接手（跨場延續，跟 Windows 一樣），或頭盔說熱點關了，就斷開並刪除那筆暫時設定。
- 殘留：每一輪的 UUID（借用時再加一行網卡名稱、原連線 UUID、原本的 autoconnect）記在 server 設定目錄的 `vr_hotspot.marker`
  （不含 SSID、金鑰）；server 啟動時看到就把那一筆刪掉（只刪名稱也對得上的那一筆），有借用紀錄就把網卡接回原連線。
- 加入不了就照常單路串流。狀態照 §HOTSPOT-ADAPT 回報給頭盔（`UNSUPPORTED`／`NO_ADAPTER`／`TRYING`／`JOINED`／
  `UNREACHABLE`／`FAILED`／`LEFT`／`GAVE_UP`）；`wlanReason` 放 NetworkManager 的裝置狀態原因碼，或下面自訂的值：

  | 值 | 意思 |
  |---|---|
  | `0x4E4D0001` | 系統匯流排上沒有 NetworkManager |
  | `0x4E4D0002` | polkit 不允許（見第 3 節） |
  | `0x4E4D0003` | NetworkManager 拒絕建立連線（log 有原因） |
  | `0x4E4D0004` | 網卡用不了熱點的 6 GHz 頻道，沒有開始連（和旗標 `NEED_5GHZ` 一起；log 有原因） |

- 和 Windows 不同：**不重啟網卡**（`restarts` 一律 0）；40 秒內沒連上就下判定、之後每 15 秒慢速重試，直到場次結束。

## 3. 權限（polkit）

需要 NetworkManager 的兩個 polkit 動作：`org.freedesktop.NetworkManager.network-control`（啟用／斷開連線）與
`org.freedesktop.NetworkManager.settings.modify.own`（建立只屬於自己的連線設定）。NetworkManager 預設只在
**使用者的本機工作階段裡**允許（`allow_active`／`allow_inactive` = yes，`allow_any` = 要管理員認證）。

| server 怎麼跑 | polkit 判定 | 要做什麼 |
|---|---|---|
| 使用者的 systemd user unit（`app-app.viplestream.server.service`）、或從桌面直接開 | polkit 128 會把 user manager 底下的行程歸到使用者的圖形工作階段 → **允許** | 不必做任何事 |
| system unit（例如 KMS 擷取用的 `viplestream-server-kms.service`，`User=` 是桌面使用者） | 行程不屬於任何 logind 工作階段 → `allow_any` → 要管理員認證，沒有認證代理 → **拒絕** | 裝下面這條規則 |

拒絕時 server 記一次：
`[VIPLE-VR-HOTSPOT] NetworkManager does not allow this server to add and activate a connection ...`，回報 `UNSUPPORTED`，場次照常單路。
server 程式本身**不會**改 polkit 或 sudo 設定。

**.deb 會自動裝規則（2.1.27 起，使用者決定）**：套件把規則放在資源目錄（.deb 是 `/usr/share/sunshine/polkit/50-viplestream-server-hotspot.rules`），
postinst 複製到 `/etc/polkit-1/rules.d/50-viplestream-server-hotspot.rules`，移除套件（`remove`／`purge`；升級不算）時 postrm 刪掉
（只刪帶 `VIPLESTREAM-PKG-HOTSPOT` 標記的這一份，不碰使用者自己寫的規則）。範圍只限 server 的 system unit
（`viplestream-server-kms.service`、`viplestream-server.service`）與 NetworkManager 的兩個動作，不看使用者名稱：
能建立、啟動這兩個名稱的 system unit 的只有管理員。不直接把檔案裝進 `/etc`：dpkg 會把它當成 conffile，`remove` 時不會刪。
借用時暫停／恢復網卡的 autoconnect 也在 `network-control` 底下，不需要別的動作。

不是用 .deb 裝的 server（AppImage、可攜版、自己建的，例如 CachyOS 上的常駐 server）要自己裝規則：把
`Sunshine/src_assets/linux/misc/50-viplestream-server-hotspot.rules` 原樣複製到 `/etc/polkit-1/rules.d/`（權限 0644）。

**為什麼規則不能只寫 `subject.system_unit`（12-13 實機發現）**：polkit 只在拿得到行程的 pidfd 時才填 `system_unit`
（polkit 128 的 `polkit_backend_common_pidfd_to_systemd_unit()`，避免 pid 重用），但 NetworkManager 送給 polkit 的 subject
是 `unix-process` 的 pid＋start-time＋uid、沒有 pidfd（NetworkManager 1.58 的 `nm_auth_subject_unix_to_polkit_gvariant()`），
所以對 NetworkManager 的動作 `system_unit` 永遠是空的，只看它的規則不會命中（CachyOS 實測：規則裝了，server 仍回 `0x4E4D0002`）。
現在的規則保留 `system_unit` 判斷（之後的 NetworkManager 若帶 pidfd 就直接命中），另外用 `polkit.spawn(["/bin/cat", "/proc/<pid>/cgroup"])`
確認行程的 cgroup v2 路徑是 `/system.slice/viplestream-server(-kms).service`：

- 能在 `system.slice` 底下建立、啟動這兩個名稱的 unit 的只有管理員，同一位使用者在桌面、SSH 或 user unit 裡跑的程式不會命中。
- 已知限制：NetworkManager 查詢與 polkit 讀 `/proc` 之間 pid 被重用才會誤判，機率極低但不是零；`spawn` 會讓那次判斷多一次 fork。
- 其他寫法的取捨：`subject.user == "USERNAME"` 會放行那位使用者的所有行程（含 SSH）；`subject.isInGroup()` 查的是使用者資料庫的群組，
  不是行程的 `SupplementaryGroups=`，範圍一樣是整個使用者。兩者都比 cgroup 判斷寬。
- `network-control` 的範圍是「啟用或斷開任何連線」，NetworkManager 沒有更細的動作可以只允許某一張網卡；server 只會動它挑中的那張網卡
  （閒著的，或第 2 節條件下借來的）、自己建的那筆設定、以及結束時接回那張卡原本的連線（程式碼在 `Sunshine/src/platform/linux/vr_linux_hotspot.cpp`）。
- 檢查：`busctl call org.freedesktop.NetworkManager /org/freedesktop/NetworkManager org.freedesktop.NetworkManager GetPermissions`
  要從 server 的身分跑才準；SSH 工作階段是遠端工作階段，看到的會是 `auth`，不代表 server 的結果。

## 4. 實機驗證步驟

1. host 插上 Valve 適配器：`lsusb | grep -i 28de:2432`、`nmcli device` 看到新的 `wlan*`，狀態 `disconnected`。
   借用的情境：`wlan*` 連著家用 Wi-Fi、client 經有線連進來。
2. （system unit 時）裝第 3 節的規則；不用重啟 polkit 或 server。
3. 頭盔在區網、熱點開著，開一場 VR（或平面）串流。server log 依序應有：
   `[VIPLE-VR-HOTSPOT] received ... band=6GHz` → `joining the headset hotspot on wlanX` →
   `wlanX: state=7 ... - joined the headset hotspot`；`ip -4 addr show wlanX` 有熱點網段的位址，`ip route` 的預設路由沒有變。
4. 多連線：client 與 server log 的 `[VIPLE-VR-MULTILINK]` 出現第二條（綁 `wlanX`）、兩條都有流量。
5. 串流結束約 25 秒後：`left the hotspot and removed the temporary connection`；`nmcli connection` 沒有 `VipleStream-Headset-Hotspot`。
   借用時接著有 `reconnected its original connection after N s`，`nmcli device` 看到 `wlan*` 回到原本的網路。
6. 殘留：串流中 `systemctl kill` 掉 server → NetworkManager 應該立刻斷開並刪掉那筆設定（`nmcli connection` 看不到）；
   重新啟動時 log 有 `leftover marker from the previous run: the temporary connection was already gone`，marker 被清掉。
7. 原本的家用 Wi-Fi、有線連線整個過程都沒有斷過。

## 5. 實機驗證紀錄

- 2026-12-13（CachyOS、Intel AX210 `wlan0` 連家用 Wi-Fi、client 走有線 `eno1`，server 2.1.14 測試版，NetworkManager 1.58.1、polkit 128）：
  - 第一場：還沒裝規則，server 回 `UNSUPPORTED`（`0x4E4D0002`），wlan0 沒被動到。
  - 裝了只看 `subject.system_unit` 的規則後再測一場：**結果一樣**。原因見第 3 節（NetworkManager 的 subject 沒有 pidfd，`system_unit` 永遠是空的）。
  - 改裝讀 cgroup 的規則後（16:34 起）：polkit **放行**。三場都借到 wlan0（`borrowing wlan0 ... the client streams over eno1`），
    但都**加入失敗**：NetworkManager 每 25 秒報 `association took too long` 後重試，約 50 秒後回 `state=8`，串流照常單路；
    收場時 0.5～2 秒接回原本的 Wi-Fi、網卡 autoconnect 恢復；借用期間 eno1 的預設路由沒變。
  - 卡在掃描：借用期間 NetworkManager 約每 7 秒掃一次，AX210 看得到家用路由器在 5975 MHz 的 6 GHz BSS，**從來沒看到 6135 MHz（頭盔熱點）**；
    同時頭盔的熱點確實在 ch37／160 MHz、已有一個 station 連著。推測是 AX210 對 6 GHz 主要靠 2.4／5 GHz AP 的 RNR 找 BSS，
    頭盔沒有同機的 2.4／5 GHz AP 可以通報、熱點又是隱藏 SSID 且和頭盔的家用 Wi-Fi 分時，PSC 被動掃描抓不到（未證實；要確認需 root 跑 `iw scan`）。
  - 串流中 `kill -KILL` server：NetworkManager 隨即移除綁在行程上的暫時連線（wlan0 斷線、autoconnect 仍暫停），
    systemd 約 7 秒後重啟 server，開機時讀標記檔接回原本的 Wi-Fi，autoconnect 恢復。
  - 前兩場（被拒）的 client 都在約 13 秒後關掉熱點，串流照常單路；路徑判斷（本機位址與路由出口都是 `eno1`）用同樣的系統呼叫在 CachyOS 上驗過。
  - （2026-12-22 更正：不是掃不到，是核心收到信標但因功率類型不符不列出來，見下一筆。）
  - AX210 的 6 GHz 頻道在 `iw list` 全標 `no IR`（Intel 由韌體處理被動掃描；ch37 是 PSC 頻道），能不能掃到頭盔的隱藏熱點要等規則生效後再測。
- 2026-12-22（同一台 AX210）：向 nl80211 要「含不能用的」掃描結果，頭盔熱點的信標每次都在（-52 dBm），但 `use_for=0`、
  原因是 6 GHz 功率類型不符。頭盔熱點手動改開 5 GHz（ch149、80 MHz，BSSID 不變）後，AX210 用 SAE 馬上連上（-34 dBm），
  但量不出比家用 Wi-Fi 好：影像只走熱點時兩輪裡一輪乾淨、一輪約 1 秒斷續；影像兩條都送時同頻道互搶、停頓更多。
