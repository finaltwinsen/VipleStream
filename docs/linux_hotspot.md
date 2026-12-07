# Linux 主機加入頭盔熱點（§HOTSPOT-LINUX）

Steam Frame 頭盔可以一邊連家用 Wi-Fi、一邊開 6 GHz 熱點。host 的另一張無線網卡加入這個熱點後，多連線的第二條就走這條
不經家用 AP 的專線。Windows 從 §VR-HOTSPOT-AUTO 起就會自動加入；2.0.466 起 Linux 主機也會，做法是 NetworkManager 的 D-Bus。

## 1. 硬體

- **建議：Valve 的專用無線適配器**（Realtek RTL8832CU，USB ID `28DE:2432`）。核心 7.x 的 `rtw89_8852cu` 驅動已經認得這個 ID，
  插上就是一張普通的 Wi-Fi 網卡（可以連 6 GHz）。不必另外裝驅動。
- 其他無線網卡也可以，條件是：
  - 支援熱點所在的頻段。頭盔熱點預設是 6 GHz，要 Wi-Fi 6E 以上的網卡（例如 Intel AX200 **沒有** 6 GHz，連不上）；
  - 當下**沒有連著別的網路**。

## 2. 什麼時候會做、做了什麼

- 條件：`vr_hotspot_autoconnect`（網頁設定，預設開）＋頭盔在這一場送了熱點資訊（VR 場次，或宣告 HOTSPOT_FLAT 的平面場次）
  ＋client 不是經 Tailscale 從外面連進來。不加環境變數、不另設開關。
- 挑網卡：只用「閒著」的無線網卡（NetworkManager 的 `DISCONNECTED`）；同時有好幾張時 Valve 適配器優先。
  **連著別的網路的網卡（例如連家用 Wi-Fi、正在上網的那張）一律不動**，有線網卡也不動。
- 建一筆**暫時**的連線設定（名稱 `VipleStream-Headset-Hotspot`）：
  - 只在 NetworkManager 的記憶體裡（`persist=volatile`），不寫 `/etc/NetworkManager/system-connections`，斷線就自動刪掉；
  - 綁在 server 的 D-Bus 連線上（`bind-activation=dbus-client`）：server 停止、被 kill、當掉，NetworkManager 都會斷開並刪除；
  - 不自動連線、只給 server 這個使用者（`connection.permissions`）、不設預設路由、不收 DNS、IPv6 不設、關掉 Wi-Fi 省電。
- 連上並拿到位址後，多連線每秒列一次網卡（§VR-MULTILINK-HOTADD）就會看到這張，不必另外設定。
- 收場：串流結束 25 秒內沒有新的場次接手（跨場延續，跟 Windows 一樣），或頭盔說熱點關了，就斷開並刪除那筆暫時設定。
- 殘留：每一輪的 UUID 記在 server 設定目錄的 `vr_hotspot.marker`（不含 SSID、金鑰）；server 啟動時看到就把那一筆刪掉
  （只刪名稱也對得上的那一筆）。
- 加入不了就照常單路串流。狀態照 §HOTSPOT-ADAPT 回報給頭盔（`UNSUPPORTED`／`NO_ADAPTER`／`TRYING`／`JOINED`／
  `UNREACHABLE`／`FAILED`／`LEFT`／`GAVE_UP`）；`wlanReason` 放 NetworkManager 的裝置狀態原因碼，或下面自訂的值：

  | 值 | 意思 |
  |---|---|
  | `0x4E4D0001` | 系統匯流排上沒有 NetworkManager |
  | `0x4E4D0002` | polkit 不允許（見第 3 節） |
  | `0x4E4D0003` | NetworkManager 拒絕建立連線（log 有原因） |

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
server **不會**自己改 polkit 或 sudo 設定。

system unit 用的最小規則（`/etc/polkit-1/rules.d/50-viplestream-hotspot.rules`，把 `USERNAME` 換成 unit 的 `User=`）：

```js
// VipleStream：只允許 viplestream-server-kms.service（以 USERNAME 身分）加入／離開頭盔熱點用的暫時連線
polkit.addRule(function(action, subject) {
    if ((action.id == "org.freedesktop.NetworkManager.network-control" ||
         action.id == "org.freedesktop.NetworkManager.settings.modify.own") &&
        subject.user == "USERNAME" &&
        subject.system_unit == "viplestream-server-kms.service") {
        return polkit.Result.YES;
    }
});
```

- `subject.system_unit` 只在行程屬於那個 system unit 時有值，所以同一位使用者在別處跑的程式不會因此得到權限。
- `network-control` 的範圍是「啟用或斷開任何連線」，NetworkManager 沒有更細的動作可以只允許某一張網卡；server 只會動它挑中的那張閒置網卡
  與自己建的那筆設定（程式碼在 `Sunshine/src/platform/linux/vr_linux_hotspot.cpp`）。
- 檢查：`busctl call org.freedesktop.NetworkManager /org/freedesktop/NetworkManager org.freedesktop.NetworkManager GetPermissions`
  要從 server 的身分跑才準；SSH 工作階段是遠端工作階段，看到的會是 `auth`，不代表 server 的結果。

## 4. 實機驗證步驟

1. host 插上 Valve 適配器：`lsusb | grep -i 28de:2432`、`nmcli device` 看到新的 `wlan*`，狀態 `disconnected`。
2. （system unit 時）裝第 3 節的規則；不用重啟 polkit 或 server。
3. 頭盔在區網、熱點開著，開一場 VR（或平面）串流。server log 依序應有：
   `[VIPLE-VR-HOTSPOT] received ... band=6GHz` → `joining the headset hotspot on wlanX` →
   `wlanX: state=7 ... - joined the headset hotspot`；`ip -4 addr show wlanX` 有熱點網段的位址，`ip route` 的預設路由沒有變。
4. 多連線：client 與 server log 的 `[VIPLE-VR-MULTILINK]` 出現第二條（綁 `wlanX`）、兩條都有流量。
5. 串流結束約 25 秒後：`left the hotspot and removed the temporary connection`；`nmcli connection` 沒有 `VipleStream-Headset-Hotspot`。
6. 殘留：串流中 `systemctl kill` 掉 server → NetworkManager 應該立刻斷開並刪掉那筆設定（`nmcli connection` 看不到）；
   重新啟動時 log 有 `leftover marker from the previous run: the temporary connection was already gone`，marker 被清掉。
7. 原本的家用 Wi-Fi、有線連線整個過程都沒有斷過。
