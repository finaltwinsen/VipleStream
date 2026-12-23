# 瀏覽器串流（§BROWSER）設計

狀態：第一版（2026-12-23）。目標裝置是車機瀏覽器（Tesla，Chromium 155），一般桌面與手機瀏覽器同樣可用。

## 1. 為什麼要另做一套，而不是叫車機裝 client

車機只有瀏覽器，不能裝程式。已知條件（實測＝在車上量過；文獻＝同類專案的說法，沒有自己驗過）：

| 條件 | 來源 | 對設計的影響 |
|---|---|---|
| WebRTC、WebCodecs、MediaStreamTrackProcessor、AudioWorklet、OffscreenCanvas、Gamepad 都有 | 實測（API 存在） | 兩種傳輸都做得到 |
| H.264 1080p60 回報硬體解碼 | 實測（瀏覽器自報，沒有真的解過） | 預設 H.264；HEVC／AV1 由瀏覽器自己確認後才選 |
| 經 HTTPS 通道的 WebSocket 來回中位數 87 ms、單次下載 4.2 Mbps | 實測（一次） | TCP 那條只當保底，碼率要自動調 |
| STUN 拿得到 srflx/udp | 實測 | UDP 直連有機會，要試 |
| 不能連原始 IP 與區網網段，要網域＋有效憑證 | 文獻 | 一定要有「網域 → 主機」的入口 |
| `<video>` 在行進中會變黑；AudioContext 要點一下才出聲、被系統暫停後要再點 | 文獻 | 畫面一律畫在 canvas；聲音要有「點一下開聲音」的提示 |
| 約 6 Mbps 以上整個頁面可能卡住 | 文獻 | 預設上限 5 Mbps、720p60 |
| 螢幕鍵盤蓋在頁面上、不縮小 viewport；實體鍵鼠不一定能用 | 文獻 | 自己做按鍵列；手機可當遙控器 |

行進中能不能開瀏覽器由車輛與當地法規決定，本功能不處理也不繞過；介面會提醒駕駛人不要在行進中操作。

## 2. 架構

```
瀏覽器 ──HTTPS／WSS──▶（使用者自己的入口：通道、反向代理或埠轉發）──▶ viplestream-browser（閘道，TCP 埠）
       ◀═══ WebRTC（UDP，ICE 直連；不通就改走 WSS）═══▶ viplestream-browser（同一個埠號的 UDP）
                                                        │ 迴路：/launch、RTSP、影像／聲音／控制
                                                        ▼
                                                  viplestream-server（既有串流流程，不改）
```

- **閘道是獨立的子行程** `viplestream-browser[.exe]`，由 server 啟動、監看、結束。
  對外收網路資料的程式碼不放在 server 行程裡：它當掉只影響瀏覽器場次，被攻破也拿不到 server 的權限（`src/browser_sandbox.cpp`）：
  - Windows：server 是 SYSTEM，閘道用 LocalService、拿掉所有特權、完整性 medium；設定資料夾裡只有 `browser\` 給它讀、`browser\devices\` 給它寫。拿不到這個身分就不啟動，不退回 SYSTEM。server 要列出或撤銷裝置時也改用這個身分去動檔案，閘道把資料夾換成連結也騙不到 SYSTEM。
  - Linux：與 server 同一個使用者，用 Landlock 限制成只讀系統函式庫與網頁檔、讀寫 `browser/`、不能對沙箱外的行程送訊號；清掉繼承來的能力、設 `no_new_privs`；再用 seccomp 擋掉 UNIX socket（Landlock 不管連線，連得到使用者的 D-Bus 就能請 systemd 在外面執行程式）、`ptrace` 與 `io_uring`。核心沒有 Landlock 時其他幾項照做；有 Landlock 卻建不出規則就不啟動。
- 閘道對 server 來說就是一個 client（用 moonlight-common-c 走 127.0.0.1），所以選應用程式、解析度、音訊、手把、佔用判斷全部沿用。
- 沒有額外轉碼：server 編好的位元流原封不動送給瀏覽器。

被否決的做法：在 server 裡直接攔編碼佇列（少約 1～2 ms，但要在場次、佔用、協力補幀等處都加例外，而且把對外的解析程式放進最高權限的行程）；
另架第三方閘道（要多裝一套、另一個帳密、不認得我們的佔用與接管規則）。

## 3. server 端

設定（sunshine.conf）：`browser_stream`（預設 `disabled`）、`browser_cert`／`browser_pkey`（選填，直接對外時用自己的憑證；空＝用閘道自己的一組自簽憑證，存在 `browser_tls.json`；不用 server 的那一組，因為它同時是配對與 Web UI 的身分，閘道的記憶體外洩時會連累所有配對過的用戶端）、
`browser_public_url`（選填，只用來顯示）。埠：`net::map_port(30)`（預設 48019，TCP 與 UDP 同號）。

啟動閘道時把設定以一行 JSON 從 stdin 給它（不放命令列，行程列表才看不到 token）：

```json
{"port":48019,"httpPort":47989,"token":"<行程內隨機值>","stateDir":".../browser","assetsDir":".../browser",
 "certPem":"...","keyPem":"...","logLevel":2,"version":"X.Y.Z","addressFamily":"ipv4|both"}
```
憑證與私鑰給內容不給路徑，只留 PEM 區塊；有密碼的私鑰不收。檔案換新時（每分鐘看一次）再送一行 `{"certPem","keyPem"}`，讀不到就沿用舊的、下次再試。`bindAddress` 選填，只給測試用。stdin 關閉＝server 結束，閘道跟著結束。閘道的 log 寫 stdout，一行一筆 `<level 0-5> <訊息>`，server 收進自己的 log，標籤 `[VIPLE-BROWSER]`。
閘道異常結束時 server 以 2、4、8…60 秒重啟；設定錯誤（結束碼 3）不重啟；埠被占用等過一陣子可能好的錯用 1，照退避重啟。
開不起來的情況：設了 `bind_address`（閘道要能從 loopback 找到 server）、憑證或私鑰讀不到。

server 的 HTTP 埠新增只給閘道用的身分：來源是 loopback 且帶標頭 `X-Viple-Browser: <token>`（常數時間比較）。
它可以呼叫 `/serverinfo`（完整版）、`/applist`、`/appasset`、`/launch`、`/resume`、`/cancel`，呼叫者 uuid 固定為 `viple-browser-gateway`、名稱「Browser」；
另外一個端點 `GET /viple/browser/bitrate?kbps=N`：把 uuid 是閘道的那個場次的編碼碼率改成 N（夾在 500～場次上限），回 200 `{"kbps":實際值,"max":上限}`／404。N 是編碼器自己的碼率，不含修復資料、標頭與聲音，跟 `start` 的 `kbps` 同一種算法。
場次上限＝這一場開始時編碼器的碼率（閘道啟動場次時已經把要扣掉的加回去，所以剛好是使用者要的上限），主機設了 `max_bitrate` 而且比較低時是它。
還有 `GET /viple/browser/otp`，標頭 `X-Viple-Browser-Otp: 123456`：驗證器的 6 位數可不可以配對，一律回 200 `{"ok":true|false}`，不說原因。放標頭不放網址，debug log 才遮得掉。
閘道的場次關掉 server 自己的自動碼率（迴路永遠沒有丟包），由閘道決定。

配對碼與裝置（檔案在 `<config>/browser/`）：
- `pair.json`：`{"salt":hex,"hash":hex(sha256(salt||code)),"expires":unix秒,"tries":0}`（`tries` 保留不用，猜錯的次數由閘道記在記憶體）。salt 是 16 進位寫成的原始位元組（先解開再接配對碼）。由 server 產生，明碼只顯示一次。
- `devices/<id>.json`：`{"id":16hex,"name":"...","hash":hex(sha256(token)),"created":秒,"lastSeen":秒}`。閘道在配對成功時建立；刪掉檔案＝撤銷（閘道每 5 秒核對使用中的場次）。
- 產生配對碼：Web UI「PIN」頁的「瀏覽器串流」卡片，或在主機上執行 `viplestream-server --browser-code`（要能寫設定資料夾）。

驗證器 App（2.1.192 起，預設關閉；規則在 `src/browser_otp.h`）：一次性配對碼之外的另一種配對方式，兩種可以同時用。
- TOTP（RFC 6238），SHA1、6 位、30 秒，前後各多收一格。密鑰 20 位元組，Web UI 按「設定驗證器」時產生，顯示 QR code 與 base32；使用者打對 App 目前的 6 位數才存檔啟用，10 分鐘沒確認就作廢。
  密鑰只在那一個回應裡出現，之後任何 API 都拿不到。QR code 由網頁自己畫（`web/qr.js`），不送到外面。重新產生時舊的立刻失效，不等新的確認。
- **密鑰只在 server**：閘道對外又以低權限執行，只能送 6 位數來問。檔案是 `<config>/browser_otp.json`，不在 `browser/` 底下：Windows 上建檔時就只給 SYSTEM 與 Administrators，Linux 上是 0600，而且不在 Landlock 給閘道的範圍
  （核心沒有 Landlock 時閘道與 server 是同一個使用者，擋不住被攻破的閘道讀它，跟設定資料夾的其他檔案一樣）。
  內容 `{"secret":hex,"lastStep":N,"failures":N,"locked":bool}`，少一個欄位就整份不認。
- 防重放：記住上次成功的時間格，小於等於它的都不收（設定時確認用的那一格也算），所以重啟、把時鐘往回調都不能重用。主機時間曾經超前很多、之後調回來時，要重新產生密鑰才能再用。
- 防猜：連續錯 30 次就停用（猜中的機會約萬分之一），要在 Web UI 重新啟用；成功一次歸零。用過的碼也算一次錯。一次性配對碼不受影響。
- 讀檔、判斷、寫檔在同一把鎖裡；寫檔失敗就當成不對，存不進去的錯誤次數先記在記憶體。
- Web UI 的 API（都要登入與 CSRF token）：`GET /api/browser` 多一個 `otp`（`off`｜`on`｜`locked`）；`POST /api/browser/otp/setup`、`confirm` `{"code"}`、`disable`、`reopen`。

## 4. 閘道的 HTTP 介面

同一個 TCP 埠自動分辨 TLS 與明文。明文只接受：來自 loopback，或帶 `X-Forwarded-Proto: https`（通道／反向代理）；其他一律轉址到 https。

| 路徑 | 說明 |
|---|---|
| `GET /`、`/app.js`、… | 靜態檔（assetsDir，白名單副檔名，不列目錄） |
| `POST /api/pair` `{"code":"12345678","name":"..."}` | 8 位＝配對碼，6 位＝驗證器。成功 → 204＋cookie `__Host-viple=<id>.<token>`（Secure、HttpOnly、SameSite=Strict、一年） |
| `GET /api/me` | 已登入 → `{"device":{"name"},"host":{"name","version"},"busy":null\|{"owner":"..."}}`；未登入 → 401，不透露任何主機資訊 |
| `POST /api/logout` | 撤銷自己 |
| `GET /api/apps` | `[{"id":123,"title":"..."}]` |
| `GET /api/apps/<id>/art` | 封面（PNG 或 JPEG，依檔頭判斷） |
| `GET /api/ws` | WebSocket（要 cookie，且 `Origin` 要是 https、主機等於 `Host`；http 只在主機本機開 `http://localhost:48019` 時收） |

配對碼 8 位數、10 分鐘、用過即失效。猜錯依來源計（IPv4 一個位址、IPv6 一個 /64）：同一組碼錯 5 次就不再受理那個來源、每分鐘最多 10 次；全體每分鐘 120 次。
不是「錯 5 次整組作廢」，否則任何人都能讓使用者配不了對。
6 位數由閘道轉給 server 判斷：每個來源的次數跟配對碼合算，全體另外算每分鐘 120 次，亂試 6 位數的人才不會害配對碼也用不了。
沒設定、停用、錯的、用過的、server 沒回應都是同樣的 403，而且滿 0.5 秒才回：有沒有啟用時 server 花的時間不同，不能讓人從快慢看出來。
所有 POST 要 `Origin` 相符。回應帶 CSP、`X-Content-Type-Options`、`Referrer-Policy: no-referrer`、`X-Frame-Options: DENY`。
錯誤：格式不對 400、配對失敗 403 `{"error":"invalid"}`、限速 429 `{"error":"rate"}`、清單拿不到 502；server 暫時不回應時 `/api/me` 仍回 200，主機名稱可能是空字串。
`Origin` 也接受等於 `X-Forwarded-Host`（反向代理常改掉 `Host`）；明文帶 `X-Forwarded-Proto: http` 時轉址到 https，因為 cookie 有 Secure。
HTTP 標頭上限 16 KB、本體 4 KB、握手逾時 10 秒。
連線：HTTP 48 條、WebSocket 16 條；從公網直接連來的每個來源最多 16 條、每秒約 5 條新連線，全體每秒 40 條；內網與本機來的可能是反向代理（後面是很多人），只算總量與每秒 100 條。滿了就請占最多的來源裡閒置的那條離開。沒登入的連線最多留 30 秒或 20 個要求。

## 5. WebSocket 協定

文字框＝JSON 控制訊息；二進位框＝影音與輸入。多位元組欄位一律 little-endian。

### 5.1 控制（JSON，`t` 是種類）

瀏覽器 → 閘道
- `{"t":"start","app":123,"w":1280,"h":720,"fps":60,"kbps":5000,"direct":15000,"auto":true,"from":0,"motion":false,"codecs":["h264","hevc","av1"],"transport":"auto|ws|rtc","takeover":false,"role":"view"}`
  `codecs` 照偏好排、只列瀏覽器確認能解的。`auto`＝碼率自動調，`kbps` 是上限（自動時由前端照解析度算，不讓使用者設）；`direct`＝走 WebRTC（直連）時的上限，沒帶就跟 `kbps` 一樣；`from`＝上次這條線路撐得住的碼率，0 是不知道。
  `motion`＝要自己補幀，請主機把動態向量附在每張影像後面。
- `{"t":"join","role":"remote"}`：當遙控器，只送輸入（場次要已在進行）。
- `{"t":"stop","quit":false}`：離開；`quit` 為 true 時連應用程式一起結束。
- `{"t":"answer","sdp":"..."}`、`{"t":"ice","c":"candidate...","mid":"0"}`（offer 由閘道送）。`sdp` 是空字串＝這個瀏覽器收不了，這一場不要再試
- `{"t":"idr"}`：解碼壞掉或跳號，要關鍵幀。
- `{"t":"fb","via":"ws|rtc","frame":N,"at":ms,"dec":n,"drop":n,"q":n,"loss":‰,"rtt":ms,"jb":ms}`：每 250 ms 一次；`via`＝畫面目前來自哪條路，`frame` 是最後收到的影像編號，`at` 是那一幀標頭的 sendMs 原樣送回，
  `dec`／`drop` 是上次回報之後的張數。走 WebRTC 時沒有我們的標頭，不帶 `frame`／`at`。分頁在背景時、以及剛回到前景還沒解出第一張時（最多 5 秒）帶 `hid:true`，閘道不把解不出畫面當成故障。
- `{"t":"ping","id":n}` → `{"t":"pong","id":n}`：`id` 可以是負數，原樣送回（前端用負數確認文字已送達，再放行後面的按鍵）。
  回的時候文字已經排進閘道的佇列，不一定已經打完；之後的按鍵閘道會排在它後面。
- `{"t":"text","s":"..."}`：輸入文字（UTF-8，一則最多 1000 字元；更長的分成幾則依序送，還沒送完的合計最多 1 MB）。換行改送 Enter，`\r\n` 剛好切在兩則之間也只算一次。前端怎麼分段見 §7。
- `{"t":"audio","f":"adpcm"}`：這個瀏覽器解不開 Opus，聲音改送 type 4（§5.2）。只有觀看者能要，對這一條 WebSocket 有效，重新連上要再說一次。
  舊的閘道不認得、照送 Opus（算一則無效訊息），頁面約 5 秒後說沒有聲音。2.1.193 起。
- `{"t":"log","e":"..."}`：頁面自己的一行紀錄，寫進主機 log 的 `[page]`（最多 240 字元，只留英數與少數標點；一次最多 40 行，之後每 2 秒一行）。
  連不上時先留著、連回來補送；沒連回來就關掉頁面的，存在瀏覽器裡，下一次開始串流時以 `earlier … s ago:` 補送（2.1.189 起）。瀏覽器自己不上傳任何東西，匿名上傳由主機依它的設定做。
  車機瀏覽器沒有開發者工具，斷線原因、頁面卡住、上一頁當掉都靠它。頁面每秒把狀態存在 `localStorage`，正常離開才清掉；下次串流時還在就回報。

閘道 → 瀏覽器
- `{"t":"stage","s":"launching|connecting|streaming"}`
- `{"t":"video","codec":"avc1.64002a","w":..,"h":..,"fps":..,"via":"ws|rtc"}`：開始前與變更時送。
- `{"t":"offer","sdp":"..."}`、`{"t":"ice",...}`
- `{"t":"stats","kbps":n,"rate":n,"fps":n,"via":"ws|rtc","rtt":n,"remotes":n}`：每秒。
- `{"t":"rtcoff"}`：閘道收掉了 WebRTC 那條，前端跟著關，不要等瀏覽器自己發現（約半分鐘）。
- `{"t":"rumble","pad":0,"lo":0-65535,"hi":0-65535}`：線路停住時每支手把只留最新的一則。
  還沒送出的控制訊息最多 256 則，多的丟掉；`end`、`rtcoff`、`video` 不受這個限制。
- `{"t":"cursor","s":"hidden|shown|unknown"}`：主機的游標有沒有被程式藏起來（2.1.188 起，只送給觀看者）。開始看、重新連上時送一次，之後狀態改變才送；
  不帶座標，也不說是哪個程式。`unknown`＝主機是舊版，或這種擷取方式看不出來，頁面照沒有這個訊號的規則做。
- `{"t":"end","code":"quit|host|busy|error|replaced|revoked","msg":"...","owner":"..."}`；`code` 是 `error` 時 `msg` 是代碼：
  `bad_request`、`protocol`、`timeout`、`too_many`、`no_session`、`host_unreachable`、`no_common_codec`、`connection_failed`、`connection_lost`、`no_video`、`protected_content`；
  server 自己的說明文字原樣轉送。

重連與換設定：同一個裝置斷線 20 秒內再送 `start` 就接回同一場，不回 `busy`。換設定時先送 `stop`（`quit:false`）、關連線，再用新參數 `start`。`takeover` 按一次只送一次，自動重連不帶。

### 5.2 二進位：閘道 → 瀏覽器

影像（16 位元組標頭＋Annex-B／OBU 位元流）：`u8 type=1, u8 flags(bit0＝關鍵幀), u16 0, u32 frame, u32 ptsUs, u32 sendMs`
動態向量（只有走 WebRTC 且 `motion` 為 true 時；走 WebSocket 時留在位元流尾端）：`u8 type=3, u8 0, u16 0, u32 frame, u32 rtpTime`＋主機附在影像尾端的那一段原樣。
走 DataChannel `audio`，用 RTP 時間對回畫面（`VideoFrame.metadata().rtpTimestamp`）。不重送，所以送兩份，隔著影像。
跟聲音同一條通道，聲音優先：通道有東西在等就不送向量，SCTP 的送出緩衝也縮到 32 KB（預設 1 MB，掉封包時聲音會排在好幾秒的向量後面）。
聲音（8 位元組標頭＋一個 Opus 封包，48 kHz 雙聲道、10 ms）：`u8 type=2, u8 0, u16 seq, u32 ptsMs`
聲音，給沒有 Opus 解碼器的瀏覽器（要過 `audio` 才送）：`u8 type=4, u8 0, u16 seq, u32 ptsMs`＋左、右聲道各 `i16 預測值, u8 步距索引, u8 0`＋每個樣本一個位元組（低 4 位左、高 4 位右，IMA ADPCM）。
`seq` 與 `ptsMs` 照原來的，所以補空檔、調水位、兩條路切換都一樣。每包自帶狀態，掉了前一包也解得對；10 ms 是 496 位元組、約 0.4 Mbps，一個封包放得下。

WebRTC 時影像走 RTP track；聲音走 DataChannel `audio`（不重傳、不保序），格式同上；輸入走 DataChannel `input`（可靠）與 `move`（不重傳、不保序）。
滑鼠移動走 `move`，其他輸入走 `input`；點擊前會先在 `input` 送一次絕對位置。控制訊息一律走 WebSocket。
手把編號由每個連線自己從 0 算起，閘道重新對應，`rumble` 送回原本的連線。

### 5.3 二進位：瀏覽器 → 閘道（輸入）

| type | 內容 |
|---|---|
| 0x10 滑鼠相對移動 | `i16 dx, i16 dy` |
| 0x11 滑鼠絕對位置 | `u16 x, u16 y`（0～65535，相對於畫面內容，不含黑邊） |
| 0x12 滑鼠鍵 | `u8 button(1左 2中 3右 4X1 5X2), u8 down` |
| 0x13 滾輪 | `i16 dy, i16 dx`（120＝一格，正＝向上／向右） |
| 0x14 按鍵 | `u16 vk, u8 down, u8 mods(1 Shift 2 Ctrl 4 Alt 8 Meta)` |
| 0x15 觸控 | `u8 ev(0 hover 1 down 2 up 3 move 4 cancel 5 cancelAll), u8 id, u16 x, u16 y, u8 pressure` |
| 0x16 手把 | `u8 pad, u8 mask, u32 buttons, u8 lt, u8 rt, i16 lx, i16 ly, i16 rx, i16 ry`（按鍵位元同 Limelight.h；Y 向上為正） |
| 0x17 手把接上 | `u8 pad, u8 mask, u8 type(0 未知 1 Xbox 2 PS 3 Nintendo), u8 hasRumble` |
| 0x18 全部放開 | 無內容（分頁失焦、切換背景、停止與恢復輸入時） |

輸入先經過閘道自己的佇列（`input_queue.cpp`）才交給 moonlight-common-c：它那邊只有 150 筆、滿了就丟，文字一段又要先等 50 ms。
- 平常沒有東西在等，當場交出去。它滿了就留著，每 10 ms 再試。
- 文字一次一行、每行隔 80 ms 以上（長的再久一點），Enter 的按下與放開一定成對。滑鼠、觸控、手把不等文字；按鍵排在文字後面，但之前就按著的可以馬上放開。
- 主機很久不消化時：移動、滾輪、手把的軸併成一筆，其他超過 4096 筆就不收；放開與手把最後的狀態一定留著。
- 送文字的連線斷掉或場次結束時，還沒送的清掉；已經按下的 Enter 會補放開。

WebRTC 接通的前後，同一個鍵的按下與放開可能走不同的路而順序顛倒。WebRTC 上收到第一筆輸入之後 3 秒內，WebSocket 上晚到的都當成更早的：
那個鍵在 WebRTC 上已經放開、按下才到，就只點一下；其他的不理。手把與絕對位置也不讓舊的蓋掉新的。

閘道記住每個連線按住的鍵與按鈕，連線斷掉時自動放開；5 秒沒收到任何東西（頁面每 2 秒有 ping）也先放開，不等 30 秒的連線逾時。長度不對或範圍外的訊息丟掉並計數，超過 100 則就斷線。

## 6. 傳輸與碼率

- `auto`：先用 WSS 出畫面，第一張畫面出來後才做 ICE（瀏覽器第一次建立 WebRTC 連線時會查顯示卡支援的編解碼，那兩三秒解碼器動不了）。
  WebRTC 接通並送出關鍵幀後兩條同時送，前端回報畫面真的來自 WebRTC 才停掉 WSS 那條。使用者不用選。
- 退回 WSS：斷線、沒有接收報告，或瀏覽器解不出來。前兩種 15、30、60、120、240、480、600 秒後再試 WebRTC；解不出來的那種這一場不再試。指定 `rtc` 時 10 秒接不通也改走 WSS。
- ICE：主機候選＋STUN（`stun.cloudflare.com:3478`、`stun.l.google.com:19302`）；UDP 只用一個埠，要做埠轉發的人只需要開一個。主機的 UPnP 開著時自動轉發這個 UDP 埠（TCP 的網頁不會），下一輪更新時生效。沒有 TURN。
  瀏覽器的區網候選是「亂數.local」：直接連進來時換成它的來源位址，不查名稱（Linux 的閘道不能開 UNIX socket，查不到只會等逾時）。
- 碼率（閘道 `rate_control.cpp`）：
  - 排隊延遲＝（現在 − `at`）− 基準；基準是最近 30 秒的最小值。走 WebRTC 時用接收報告的最高序號對回那一幀送出的時間。資料沒有前進的回報不當樣本。
  - 路徑本身變長（換基地台、換路由、轉送點換位置）不是塞車：降碼的前後延遲都停在同一個高度（約 1.6 秒內相差 25 ms 以內）、也沒有掉封包，
    就換成新的基準，並還原到降碼之前。途中衝得更高（新的路也比較窄）、或 20 秒內又發生一次時，只換基準。
    只比平常高一點、還不到降碼的，連續 8 秒都平才算。排隊的話降碼之後一定會變短，所以慢慢變窄、真的塞住的線路不會走到這裡。
    只在有新樣本時判斷；樣本停住超過 1.5 秒時，前後不連起來看。
  - 延遲平常就跳得大的線路（行動網路）：量相鄰樣本的跳動，超過 8 ms 的部分把下面的門檻往上加（最多 90 ms）、基準改用每秒裡偏低的那一筆而不是最小值。
  - 排隊延遲 >150 ms 持續 400 ms 以上、又不是正在消化，或丟包 >3%（湊滿 200 個封包或 3 秒，且至少掉 5 個）：碼率 ×0.8。
    延遲 >300 ms 且送到的明顯比送出的少：直接降到送達量的 80%（一次最多降到四成）。
  - 一直消不掉的排隊：最近一秒最好的樣本都 >45 ms，就是送得比線路快一點點，先 ×0.88；>25 ms 時不往上調。只等 150 ms 才退的話，
    上限設得比線路高時，每次試探都會先卡兩三百毫秒（12-23 車上實測每分鐘一次）。
  - 塞過之後先等 5 秒，之後每 2.5 秒往上調一步（5、8、11、14%），接近上次塞住的碼率時每步 5%，而且停久一點才再試；上次塞住的位置記 1 分鐘，
    又在同一個地方塞住就加倍，最長 8 分鐘。下限 800 kbps；在下限還塞、沒有排隊卻掉了一批封包時不記，換傳輸方式時整個忘掉：那都不是這條線路的寬度。
  - 上限有兩個：經過入口（WSS）用 `kbps`，切到 WebRTC 後換成 `direct`，退回時再換回來；目前的碼率不跳，照規則慢慢爬。
  - 走 WebRTC 時一次超過 32 KB 的影像（關鍵幀）分散送出，速度是目前碼率的四倍（20～200 Mbps）、最多拖 60 ms：一次整批送時，
    路上緩衝只有 64 KB 的轉送點會掉一百多包，畫面頓一下、碼率也被誤降。
  - 換碼率呼叫 `/viple/browser/bitrate`；server 沒有照做時 1 秒後再要求一次；要求失敗時間隔加倍，最長 30 秒。
  - WSS 的在途資料超過 400 ms：丟掉後面的影像直到下一個關鍵幀，並要求關鍵幀。聲音超過 200 ms 就丟舊的。
- 影像起始碼率＝上限的 60%；有 `from` 時是它的 85%。比 60% 高時仍從 60% 開始，看到一秒沒有排隊就 ×1.3，幾秒內走到；途中一塞就停：可能已經換了網路。前端每 10 秒記一次目前的碼率，7 天內有效。
- 自動時的上限＝每像素約 0.1 位元（1080p60 約 12 Mbps，最少 6 Mbps）。

## 7. 前端

純 HTML＋JS 模組，不經打包，放 `Sunshine/src_assets/common/assets/browser/`。

- 收流、解碼、繪圖在 worker：WSS → `VideoDecoder`（`optimizeForLatency`）→ OffscreenCanvas；WebRTC → `MediaStreamTrackProcessor` 的 readable 轉給 worker → 同一個繪圖函式。
  - Safari（18 起）只有 worker 裡有 `MediaStreamTrackProcessor`（W3C 規格就是這樣定）：改把整條影像軌交給 worker 在那裡開（2.1.190 起，`rtc.js` 的 `rtcMode()`）。
    `start` 之前要先等 worker 回報有沒有。交不過去、開不起來就回空的 answer，留在 WebSocket；開了卻沒有畫面時，閘道 2.5 秒後收掉那條，這段時間畫面一直是 WebSocket 的。
    交出去的軌不會跟著連線關閉而結束，要另外叫 worker 停。
  - Safari 的畫面不帶 RTP 時間（沒有 `VideoFrame.metadata()`），補幀的向量對不回去，所以補幀開著時仍走 WebSocket。
  - iPhone 只列 Constrained High 與 Constrained Baseline 兩種 H.264；閘道報的三種裡 `42e01f` 對得上，解碼器看的是位元流自己的 SPS，High 照樣解。
  - 手機把頁面放到背景時會收走解碼器、停住整個頁面、關掉連線（2.1.190 起的處理）：背景裡的解碼錯誤不算進「換一種解碼器」，回到前景才重開並馬上要關鍵幀；
    看起來還連著的連線先問一次，3 秒沒有回應就重連；被停住的時間不算進「滿 1 分鐘就離開」。
  照影像的間隔一張一張畫：擠在一起到達的分幾格顯示，最多留 3 張，三分之一秒還消不掉就丟一張；線路一直抖時多留一張（多一格延遲），穩定 30 秒後收回。
  解碼佇列超過 3 張且 150 ms 內消不掉，就丟到下一個關鍵幀。
- 輸入的開關（`gate.js`，2.1.193 起）：線路靜止、重連、換設定、結束時，先送「全部放開」才停送；恢復時再送一次才收新的。中間還按著的鍵、滑鼠鍵、手把鍵與板機不補按，
  要放開重按；搖桿照送。切到背景與回來、視窗失焦與回來也各送一次。
- 兩條路的先後：文字走 WebSocket、按鍵走 DataChannel。文字之後、以及按鍵第一次改走 DataChannel 時，用負數的 `ping` 確認前面的都處理完才放行（最多等 1.5 秒）；
  剛從 DataChannel 送出按鍵後 0.1 秒內的文字也先等一下。
- 打剪貼簿的文字（`typing.js`）：每段最多 999 個字元、20 行，依序送，照主機打字的速度留間隔，期間其他按鍵排在後面。超過 5000 個字元或 200 行就不送，直接告訴使用者。
- 聲音：`AudioDecoder` → AudioWorklet 環形緩衝（目標 60 ms、上限 200 ms，用微幅變速調水位）。AudioContext 不是 running 就顯示「點一下開啟聲音」。
  沒有 `AudioDecoder`（Safari 26 以前）、它不收 Opus 或連續失敗時，請閘道改送 ADPCM（`adpcm.js` 解），兩條路都適用（2.1.193 起）。
  不走 WebRTC 音訊軌，因為經過入口時沒有；不在前端放 Opus 解碼器，因為那要 WebAssembly，閘道則本來就能用 server 那份 libopus。
- 觸控模式：直接觸控、觸控板（相對移動、點一下左鍵、兩指右鍵／捲動）。手把、實體鍵鼠、按鍵列（Esc、Tab、Win、Alt+Tab、方向鍵、Enter…）、文字輸入框。
- 斷網：2.5 秒沒有任何資料就蓋上提示與「離開」；8 秒算斷線，自動重連；滿 1 分鐘自動離開串流。離開時不等網路，直接顯示離線頁，網路回來自動回到清單。
- 補幀（`motion.js`、`blend.js`，預設關）：跟主機要所選張數的一半（最少 30 張），WebRTC 時向量每份送兩次（那條通道不重送，掉了就補不出來），中間那張用主機算好的向量位移混合（格式見 `Sunshine/src/flat_mv_wire.h`），所以不用在這裡做比對搜尋。
  畫在 WebGL2。延遲多半張（約 17 ms）。開始時先量 15 次，一張超過 15 ms 就不補；中間掉過一張、主機沒把握、畫面沒動時也不補那一張。
  不用在「自動」裡切換：張數在開始串流時就決定，中途改要重新連線。
  畫布用過 2D 就拿不到 WebGL，所以重新連線時由頁面換一張新的畫布給 worker。
- 滑鼠鎖定（`input.js`，預設開）：不是桌面項目、或在全螢幕時，點畫面就鎖住游標、改送位移。Ctrl+Alt+Shift+Z 放開或鎖回。
  其他快速鍵跟桌面版一致（`app.js` 的 `shortcuts`，2.1.188 起）：Q 結束串流、S 狀態、X 全螢幕、V 打剪貼簿文字；左下角的提示與轉場畫面的隨機提示只在有滑鼠的裝置列鍵盤快速鍵。
  主機換版時早就開著的分頁會自己重新載入（`outdated()`，2.1.189 起）：回到清單或要開始串流時比對 `api/me` 的版本，重新載入後接著開剛才點的那一個。
  串流中關閉或重新整理頁面會先問一次（`beforeunload`），車機不擋，頁面卡住時才關得掉。
  全螢幕時鍵盤也鎖住，Esc 直接到遊戲。視窗模式下 Esc 會被瀏覽器拿去放開游標，頁面替使用者補送一次 Esc，下一次按鍵或點擊再鎖回去。
  按住一個滑鼠鍵時再按別的鍵只有 `pointermove`，所以每個事件都對一次 `buttons`。
- 從桌面項目開的遊戲（2.1.188 起，規則在 `pointer-policy.js`，只用在桌面項目、不是全螢幕時）：主機說游標被藏起來時，點畫面就鎖住；
  游標出現滿 0.4 秒就自動放開，閃一下不算，按著滑鼠鍵時等放開才解除。放開後要再點一次才會鎖，光是游標又藏起來不會。
  - 使用者用快速鍵或工具列鎖的不自動放開；用快速鍵放開後，再點一次畫面才鎖回去。遊戲項目與全螢幕完全不看這個訊號，遊戲選單顯示游標時照舊鎖著。
  - 按 Esc 放開後約一秒內瀏覽器不給鎖：這時點的那一下 1.3 秒後替使用者再試一次，只試一次；等的時候游標出現或又按了 Esc 就取消。
  - 主機端：server 只在瀏覽器閘道的場次每 50 ms 看一次游標（`cursor_visibility.h`、`cursor_watch.h`），「藏起來」連續 0.3 秒才算、「出現」馬上算，
    這樣使用者移動滑鼠回到桌面、正要點的那一下不會被鎖。狀態改變才用控制訊息 0x5514（`u8 version=1, u8 state(0 不知道 1 看得到 2 藏起來), u16 0`）告訴閘道；
    一般 client 收不到，舊的閘道不認得就略過，舊的 server 不會送。
  - Windows 用 `GetCursorInfo`，跟擷取方式無關；系統因為觸控收起來的不算，沒接滑鼠、從來沒有游標的主機回報不知道。
    程式換成一張全透明的游標圖來藏的，看起來仍是「看得到」。
  - Linux：KMS 擷取看游標平面，X11 擷取看游標圖是不是全透明。KWin、portal、wlroots 擷取把游標直接畫進畫面，回報不知道。
    KMS 只在同一個平面上看過游標之後才會說「藏起來」（compositor 用軟體畫游標時那個平面一直是空的）；中途才改用軟體畫的分不出來。
- 遙控頁 `remote.html`：手機登入同一個網址後當觸控板、鍵盤、手把。接在手機上的實體鍵盤、滑鼠、手把也能用（頁面要在前景、螢幕亮著）。
  滑鼠能鎖住游標就鎖，不能就用位置的差，碰到螢幕邊緣會停。
- 車機的網址列：`requestFullscreen` 藏不掉。清單頁在認出這種視窗時（Linux、有觸控、滿寬但比螢幕矮一截）多一顆「全螢幕」，
  經 `youtube.com/redirect` 轉回自己，車機會把網址列藏起來（`car.js`）。YouTube 會先問要不要離開，使用者要點過去；只帶網址，不帶查詢字串。
  頁面檔案不需要登入，之後的要求都是頁面自己發的，所以 `SameSite=Strict` 的 cookie 不受跨站轉址影響。實車尚未驗證。
- 解析度選「依螢幕比例」（`settings.js` 的 `streamSize`）：能全螢幕的裝置照整個螢幕的實際像素要，不看視窗，切全螢幕才不用重連、也沒有黑邊；
  頁面縮放用視窗內外寬度的比例扣掉。跟常見的顯示器模式差 0.6% 以內就用那個模式——差幾個像素時主機沒有這種模式，要多縮一次，畫面會糊。
  電腦最多 3440x1440 的像素數（4K 用同比例的 2560x1440），其他裝置 1080p；比 1080p 大時只用硬體解得動的格式，都不行就退到 1080p。
  進全螢幕半秒後再算一次，跟開場時不同（視窗搬到別的螢幕）才重新連線；離開全螢幕不換。
- 版面（2.1.193 起）：頁面鋪滿整個螢幕（`viewport-fit=cover`），畫面不讓開瀏海，按鈕與文字用 `env(safe-area-inset-*)` 讓開。
  按鍵列放不下就換行，最多佔六成高、再多才能捲動；能捲動時手指按下 0.12 秒內沒有滑開才算按。
- 全螢幕；狀態面板（解析度、fps、碼率、來回、走哪一條）。語言：23 種（繁中與英文在 `i18n.js`，其他在 `lang/<id>.js`、用到才載入；照瀏覽器的語言選，可在語言選單改）。

## 8. 使用者要做的事

1. 主機開啟「瀏覽器串流」，產生配對碼。
2. 準備一個 HTTPS 網址指到主機的 48019：Cloudflare Tunnel（service 填 `https://<主機>:48019`，開 No TLS Verify；或 `http://`）、反向代理，或埠轉發＋自己的憑證。
3. 想要更低延遲：把 UDP 48019 轉發到主機，或開啟主機的 UPnP（不轉發也會嘗試直連）。
4. 車上開網址、輸入配對碼，之後不用再輸入。常在新的瀏覽器配對的人可以先設定驗證器 App，就不必每次回主機產生配對碼。
