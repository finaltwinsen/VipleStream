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
可以多帶 `fps=M`（2.1.196 起）：改成每秒送 M 張，只收這一場的張數、它的一半或四分之一（最少 24），其他的忽略；回應的 `"fps"` 是現在的張數，舊的 server 沒有這一欄。
還有 `GET /viple/browser/otp`，標頭 `X-Viple-Browser-Otp: 123456`：驗證器的 6 位數可不可以配對，一律回 200 `{"ok":true|false}`，不說原因。放標頭不放網址，debug log 才遮得掉。
還有 `GET /viple/browser/keepdirect?ip=<IPv4>`（2.1.203 起）：只給閘道，收一個 IP，必須是合法的 IPv4 而且在 `100.64.0.0/10`，符合就呼叫主機的 `tailscale_path::keep_direct(ip)` 並回 200 `{"ok":true}`，其他一律回 400、什麼都不做。它只讓主機嘗試把 Tailscale 中繼打回直連，不算「有人在用」：不呼叫 `keep_awake`／`touch_activity`，不影響閒置睡眠、場次看門狗或擁有者判定，也不碰場次狀態。log 不另外寫出位址；主機既有的 `[VIPLE-TS-PATH]` 行照舊。
閘道端（§TS-ALWAYS）：有瀏覽器連著（清單頁的 HTTP 連線或串流／遙控頁的 WebSocket 連線）而且 `direct_address()` 在 `100.64.0.0/10` 時，每 3 秒左右請主機對每個不同位址走一次 `/viple/browser/keepdirect`；同一個位址只叫一次（多條連線去重），多個位址各叫各的但最多同時 8 個。沒有這種位址時完全不排計時器、不額外醒來；連線都關掉就停。呼叫在既有的工作執行緒上跑，不擋主執行緒或影像；同一個位址上一次還沒回來就跳過那一輪，不排隊累積。第一次開始叫時閘道寫一行固定文字 `[session] asking the host to keep the Tailscale path direct`（不含位址）；舊主機回 404／405 就停止再叫。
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
| `POST /api/logout` | 撤銷自己，cookie 立刻失效 → 204；裝置檔這次刪不掉 → 500 `{"error":"storage"}`（cookie 一樣立刻失效，閘道每 5 秒再刪一次） |
| `GET /api/apps` | `[{"id":123,"title":"..."}]` |
| `GET /api/apps/<id>/art` | 封面（PNG 或 JPEG，依檔頭判斷） |
| `GET /compat.html` | 相容版頁面（§7.1） |
| `GET /api/ws` | WebSocket（要 cookie，且 `Origin` 要是 https、主機等於 `Host`；http 只在主機本機開 `http://localhost:48019`、`127.0.0.1` 或 `[::1]` 時收） |

配對碼 8 位數、10 分鐘、用過即失效。猜錯依來源計（IPv4 一個位址、IPv6 一個 /64）：同一組碼錯 5 次就不再受理那個來源、每分鐘最多 10 次；全體每分鐘 120 次。
兩者之間還有較大的範圍，只限每分鐘的次數：IPv6 的 /48 是 20 次，IPv6 的 /32 與 IPv4 的 /24 是 40 次。對端是內網位址又沒有代理標頭時（可能是路由器後面的很多人），每分鐘 60 次、猜錯不作廢。
不是「錯 5 次整組作廢」，否則任何人都能讓使用者配不了對。
6 位數由閘道轉給 server 判斷：每個來源與範圍的次數跟配對碼合算，全體另外算每分鐘 120 次，亂試 6 位數的人才不會害配對碼也用不了。
沒設定、停用、錯的、用過的、server 沒回應都是同樣的 403，而且滿 0.5 秒才回：有沒有啟用時 server 花的時間不同，不能讓人從快慢看出來。
所有 POST 要 `Origin` 相符；完全沒帶 `Origin` 時（Firefox 69 以前的同站 POST）要有 `X-Viple-Page: compat`，別的網站加不了自訂標頭。回應帶 CSP、`X-Content-Type-Options`、`Referrer-Policy: no-referrer`、`X-Frame-Options: DENY`。
錯誤：格式不對 400、配對失敗 403 `{"error":"invalid"}`、限速 429 `{"error":"rate"}`、清單拿不到 502；server 暫時不回應時 `/api/me` 仍回 200，主機名稱可能是空字串。
`Origin` 也接受等於 `X-Forwarded-Host`（反向代理常改掉 `Host`）；明文帶 `X-Forwarded-Proto: http` 時轉址到 https，因為 cookie 有 Secure。轉址與 CSP 的主機名稱也是先用 `X-Forwarded-Host`。
靜態檔的 `If-None-Match` 用弱比較：會壓縮的代理會把 ETag 改成 `W/"…"`。

靜態檔快取（2.1.200 起）：
- 啟動時把 `assetsDir` 的檔案讀進來，版本＝主機版本加所有檔內容的雜湊（16 個十六進位）。入口 HTML（`/`、`index.html`、`compat.html`、`remote.html`）每次都重新驗證（`no-cache`＋ETag），回應裡的靜態檔 `href`／`src` 帶相對路徑 `v/<版本>/…`；相容版頁面的 `compat.js` 讀 `i18n.js`、`lang/*.js` 也改帶版本。
- 模組的相對 import、worker、AudioWorklet、圖示跟著模組自己的版本路徑走；`/v/<版本>/…` 的靜態檔回 `Cache-Control: public, max-age=31536000, immutable`。`/api/...` 與配對、帳號有關的回應照舊 `no-store`（封面圖照舊 `private`），快取裡沒有 cookie、帳號或配對資料。
- `/v/<舊版本>/…`（升級前就開著的分頁要的檔）與沒帶版本的靜態檔網址轉到目前這一份（307、`no-store`，`Location` 用相對路徑，放在反向代理的子路徑後面也對）；不存在的檔才 404。入口 HTML 放在 `/v/…` 底下時轉回根目錄，頁面自己的相對 `api/...` 才不會解析錯。
- 瀏覽器不信任的憑證（主機預設的自簽憑證）：Chrome 不把這種網站的檔案寫進快取，每次再訪仍重抓全部靜態檔（區網約 0.16 秒）。信任的憑證才只剩 3 個要求（清單與入口頁）。
- CSP 與其他安全標頭照舊，沒有放寬；沒有使用 `<base>`（CSP `base-uri 'none'` 不變）。
HTTP 標頭上限 16 KB、本體 4 KB、一個要求總共 64 KB（含分塊傳輸的框架）、握手逾時 10 秒。
連線：HTTP 48 條、WebSocket 16 條；從公網直接連來的每個來源最多 16 條、每秒約 5 條新連線，IPv6 的 /48 每秒 10 條，IPv6 的 /32 與 IPv4 的 /24 每秒 20 條，全體每秒 40 條；內網與本機來的可能是反向代理（後面是很多人），只算總量與每秒 100 條。滿了就請占最多的來源裡閒置的那條離開。沒登入的連線最多留 30 秒或 20 個要求。

## 5. WebSocket 協定

文字框＝JSON 控制訊息；二進位框＝影音與輸入。多位元組欄位一律 little-endian。

### 5.1 控制（JSON，`t` 是種類）

瀏覽器 → 閘道
- `{"t":"start","app":123,"w":1280,"h":720,"fps":60,"kbps":5000,"direct":15000,"auto":true,"from":0,"fromDirect":0,"motion":false,"codecs":["h264","hevc","av1"],"transport":"auto|ws|rtc","takeover":false,"role":"view"}`
  `codecs` 照偏好排、只列瀏覽器確認能解的。`auto`＝碼率自動調，`kbps` 是上限（自動時由前端照解析度算，不讓使用者設）；`direct`＝走 WebRTC（直連）時的上限，沒帶就跟 `kbps` 一樣；`from`＝上次這條線路撐得住的碼率，0 是不知道；`fromDirect`＝同上，走直連時的。
  `motion`＝要自己補幀，請主機把動態向量附在每張影像後面。
- `{"t":"join","role":"remote"}`：當遙控器，只送輸入（場次要已在進行）。
- `{"t":"stop","quit":false}`：離開；`quit` 為 true 時連應用程式一起結束。
- `{"t":"answer","sdp":"...","motionRtp":true}`、`{"t":"ice","c":"candidate...","mid":"0"}`（offer 由閘道送）。`sdp` 是空字串＝這個瀏覽器收不了，這一場不要再試。
  `motionRtp`（2.1.198 起，選填，預設 false）：這個瀏覽器已經在影像 receiver 掛好 `RTCRtpScriptTransform`，讀得到留在影像位元流尾端的向量。舊頁面不帶就照舊把向量拆到 DataChannel；新頁面在舊閘道上送這一欄也會被忽略，同時仍聽 DataChannel，兩邊都通。
- `{"t":"idr"}`：解碼壞掉或跳號，要關鍵幀。
- `{"t":"fb","via":"ws|rtc","frame":N,"at":ms,"dec":n,"drop":n,"q":n,"loss":‰,"rtt":ms,"jb":ms}`：每 250 ms 一次；`via`＝畫面目前來自哪條路，`frame` 是最後收到的影像編號，`at` 是那一幀標頭的 sendMs 原樣送回，
  `dec`／`drop` 是上次回報之後的張數。走 WebRTC 時沒有我們的標頭，不帶 `frame`／`at`。分頁在背景時、以及剛回到前景還沒解出第一張時（最多 5 秒）帶 `hid:true`，閘道不把解不出畫面當成故障。
- `{"t":"ping","id":n}` → `{"t":"pong","id":n}`：`id` 可以是負數，原樣送回（前端用負數確認文字已送達，再放行後面的按鍵）。
  回的時候文字已經排進閘道的佇列，不一定已經打完；之後的按鍵閘道會排在它後面。
- `{"t":"text","s":"..."}`：輸入文字（UTF-8，一則最多 1000 字元；更長的分成幾則依序送，還沒送完的合計最多 1 MB）。換行改送 Enter，`\r\n` 剛好切在兩則之間也只算一次。前端怎麼分段見 §7。
- `{"t":"audio","f":"adpcm"}`：這個瀏覽器解不開 Opus，聲音改送 type 4（§5.2）。只有觀看者能要，對這一條 WebSocket 有效，重新連上要再說一次。
  舊的閘道不認得、照送 Opus（算一則無效訊息），頁面約 5 秒後說沒有聲音。2.1.193 起。
- `{"t":"audio","f":"rtp"}`：走 RTP 的聲音收到了（§5.2），DataChannel 那一份不用再送。每條聲音軌收到第一包時說一次。2.1.196 起。
- `{"t":"log","e":"..."}`：頁面自己的一行紀錄，寫進主機 log 的 `[page]`（最多 240 字元，只留英數與少數標點；一次最多 40 行，之後每 2 秒一行）。
  連不上時先留著、連回來補送；沒連回來就關掉頁面的，存在瀏覽器裡，下一次開始串流時以 `earlier … s ago:` 補送（2.1.189 起）。瀏覽器自己不上傳任何東西，匿名上傳由主機依它的設定做。
  車機瀏覽器沒有開發者工具，斷線原因、頁面卡住、上一頁當掉都靠它。頁面每秒把狀態存在 `localStorage`，正常離開才清掉；下次串流時還在就回報。

閘道 → 瀏覽器
- `{"t":"stage","s":"launching|connecting|streaming"}`
- `{"t":"video","codec":"avc1.64002a","w":..,"h":..,"fps":..,"via":"ws|rtc"}`：開始前與變更時送。
- `{"t":"fps","v":30}`（2.1.196 起）：主機的張數中途變了，下一張起照新的間隔排。不換連線、不重設解碼器、不等關鍵幀。重新連上時不補送，`video` 的 `fps` 就是現在的張數。
- `{"t":"offer","sdp":"..."}`、`{"t":"ice",...}`
- `{"t":"stats","kbps":n,"rate":n,"keep":n,"fps":n,"via":"ws|rtc","rtt":n,"remotes":n}`：每秒。`keep`＝值得記到下次的碼率（現在走的那條路），0 是還不知道，不要記。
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
沒有在 `answer` 宣告 `motionRtp` 時走 DataChannel `audio`，用 RTP 時間對回畫面（`VideoFrame.metadata().rtpTimestamp`）；不重送，平常第一份在影像前送、第二份隔著影像在影像後送，第二份只在最近真的有掉包時才送（2.1.200 起）。RTP 接收報告的累計掉包增加、或瀏覽器要求補送（NACK 增加）就記住時間，之後至少 10 秒內照舊送兩份；要收到序號有前進且沒有再掉的報告、而且離上次掉包滿 10 秒，才恢復只送一份。剛開場、剛換路、或還沒有完整的接收報告時都保守送兩份。聲音也走這條通道時，通道有東西在等就不送向量，SCTP 的送出緩衝也縮到 32 KB（預設 1 MB，掉封包時聲音會排在好幾秒的向量後面）；聲音已改走 RTP 時才容許通道裡排到約一張（`bufferedAmount` < 16 KB）再送，避免短暫排隊就整張丟掉。
在 `answer` 宣告 `motionRtp` 時，閘道 `send_video` 直接送完整的位元流（H.264／HEVC 的 SEI、AV1 的 OBU_PADDING 都留在尾端），不再送 DataChannel 那一份；頁面的 worker 用影像的 `RTCRtpScriptTransform` 先把每一張編碼畫面原封不動往下送，再從尾端取出向量，用那張畫面的 RTP 時間對回解碼畫面（跟 DataChannel 同一個對應）。三種格式的解碼器本來就忽略尾端的向量單位，所以不必先剝掉；碼率、排隊、閘門與送出大小的計算都含向量，不可以讓影像碼率因此超出上限。舊閘道不認得這一欄，仍拆向量走 DataChannel，新頁面照樣聽得到。
聲音（8 位元組標頭＋一個 Opus 封包，48 kHz 雙聲道、10 ms）：`u8 type=2, u8 flags, u16 seq, u32 timeMs`
`flags` 的 bit0＝`timeMs` 是這一包從主機送到閘道的時間（2.1.196 起；以前是包數 × 10，頁面不看）。頁面靠它分辨「主機沒有聲音、本來就沒送」與「路上晚到」。
聲音，給沒有 Opus 解碼器的瀏覽器（要過 `audio` 才送）：`u8 type=4, u8 flags, u16 seq, u32 timeMs`＋左、右聲道各 `i16 預測值, u8 步距索引, u8 0`＋每個樣本一個位元組（低 4 位左、高 4 位右，IMA ADPCM）。
`seq` 與 `timeMs` 照原來的，所以補空檔、調水位、兩條路切換都一樣。每包自帶狀態，掉了前一包也解得對；10 ms 是 496 位元組、約 0.4 Mbps，一個封包放得下。

WebRTC 時影像走 RTP track；聲音也走 RTP（2.1.196 起，見下），不行才走 DataChannel `audio`（不重傳、不保序），格式同上；輸入走 DataChannel `input`（可靠）與 `move`（不重傳、不保序）。
聲音走 RTP（§AUDIO-RTP）：一條 `sendonly` 的 Opus 軌（PT 111），但內容是上面的格式，瀏覽器不解也不播；頁面用 `RTCRtpScriptTransform` 在 worker 裡把封包拿走，
跟 WebSocket 來的一起放。聲音軌的 `msid` 跟影像不同，不然瀏覽器會為了對嘴讓影像等聲音。
- 為什麼不用 DataChannel：SCTP 掉封包或停一下就把送出視窗縮到一兩個封包，10 ms 一包的聲音越排越晚。實測（libdatachannel＋Chrome＋本機轉發）掉 12%、一批 80 ms 時
  95% 的封包晚到 0.5 秒，掉 20% 又偶爾停住時晚 5 秒；重送逾時、壅塞控制的種類、封包壽命都調過，沒有用。RTP 沒有這一層，同樣的線路只晚到線路本身的時間。
- 每包順便帶前面的幾包（`audio_pack.h`）：`flags` 的高 4 位＝帶了幾包，標頭後面接著每包 `u16 長度, u8 往前第幾包, u8 早幾毫秒`，再來是那幾包的內容（同一個順序），
  最後才是這一包的內容。平常帶前 3 包那一個；接收報告的掉包到 2% 加帶前 8、到 5% 再加帶前 1，撐 30 秒。隔開是因為行動網路常一次連掉好幾包。
  每帶一包約 100 kbps，多帶的不超過影像碼率的四分之一（至少一包）。WebSocket 與 DataChannel 的不夾帶。
- 聲音要留多少（`audio-delay.js`）：看最近半分鐘晚到多少，55～200 ms。只算現在這條路來的封包：換到直連之後，WebSocket 上還在排隊的那些照放，但不算進去，
  不然聲音會多晚 0.1～0.15 秒、半分鐘才收回來（2.1.197 起）。線路偶爾停住時聲音會留滿 200 ms，影像不為零星的停頓多等，這時聲音最多比畫面晚約 0.2 秒：
  選的是聲音不斷，不是嘴型對得上。
- 新舊相容：接上直連的前 5 秒兩條都送，頁面照 `seq` 去重。頁面說了 `{"t":"audio","f":"rtp"}` 就停掉 DataChannel 的；5 秒內沒說（舊的頁面、瀏覽器沒有這個功能）就停掉 RTP 的。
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

輸入先經過閘道自己的佇列（`input_queue.cpp`）才交給 moonlight-common-c：它那邊只有 150 筆、滿了就丟（2.1.196 以前送文字還要先等 50 ms）。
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
- 退回 WSS：斷線、沒有接收報告，或瀏覽器解不出來。前兩種 15、30、60、120、240、480、600 秒後再試 WebRTC；解不出來的那種這一場不再試。指定 `rtc` 時沒打通（約 5 秒）、或 10 秒還沒接好，也改走 WSS。
- 打洞沒中：瀏覽器回 `answer` 之後 5 秒還沒有通就收掉（瀏覽器自己要 15 秒才放棄），前兩次隔 1 秒就用新的連線再試，之後才照上面的 15、30 秒。
  實車 8 次中 3 次，中的都不到 1 秒，前一次沒中、下一次就通；以前中間要多等 35～85 秒，現在約 7～13 秒。沒接通之前影像一直走 WSS，再試不影響畫面。
  直連撐過一分鐘之後才斷的也馬上再試；接上又斷、或通了卻沒有畫面的不會，每切換一次都要一張關鍵幀。
- ICE：主機候選＋STUN（`stun.cloudflare.com:3478`、`stun.l.google.com:19302`，主機每次只用一家，重試時換另一家）；UDP 只用一個埠，要做埠轉發的人只需要開一個。主機的 UPnP 開著時自動轉發這個 UDP 埠（TCP 的網頁不會），下一輪更新時生效。沒有 TURN。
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
    又在同一個地方塞住就加倍，最長 8 分鐘，前一半的時間停在它底下。上次塞住的地方不到這條路 10 分鐘內順順送過的一半時，停的時間按比例（平方）縮短，最少 15 秒：
    那是暫時訊號差，停在那裡的代價大。不拿上限比：直連的上限常是線路的好幾倍，穩定的線路會一直被試，排隊 p95 從 25 變成 87 ms。已經比它高出一成還順，就把它忘掉。下限 800 kbps；在下限還塞、沒有排隊卻掉了一批封包時不記，換傳輸方式時整個忘掉：那都不是這條線路的寬度。
  - 只掉封包、沒有排隊，而且 5 秒內就過去的（換基地台）：照降，掉完之後看著排隊每秒 ×1.3 走回原本的碼率，不從谷底慢慢爬。
    走回去 5 秒內又掉＝真的送太多，不再這樣做。模擬車上的線路：每 15 秒掉 0.5 秒時平均從 6.4 Mbps（一路降到底）變成 31.9 Mbps；
    2～3 Mbps 撐兩分鐘之後線路恢復，回到 10 Mbps 從超過 4 分鐘變成 58 秒。
  - 沒有「線路載得動」的證據超過 1.5 秒就不往上調。證據＝送出去的收到了，而且畫面在動（前後兩幀隔不到 150 ms）。畫面不動時一秒只送幾張，
    照時間往上爬的話，一有動作就用沒驗過的碼率送出去（模擬：14 Mbps 的線路、靜止 5 分鐘後排隊 580 ms；改了之後 25 ms）。
  - 上限有兩個：經過入口（WSS）用 `kbps`，切到 WebRTC 後換成 `direct`，退回時再換回來；目前的碼率不跳。直連記得上次撐得住多少時幾秒內走回去
    （同下面的 `from`：每一步都要先看到沒有排隊），不記得時照規則慢慢爬。
  - 直連的記憶（`direct_memory_t`）：頁面帶來的 `fromDirect` 只在閘道還沒有這個裝置的經驗時用，因為自動重連時帶的是開場那個舊數字。之後用
    離開直連那一刻的 `keep`；接上或降碼之後不到 5 秒就離開的不算。走直連時降過碼、裝置換了網路（來源位址不同）就忘掉；
    走入口時降的不算（直連接上之前、斷線退回之後），那多半是入口自己比較窄。離開超過 10 分鐘改用頁面的。
  - 走 WebRTC 時一次超過 32 KB 的影像（關鍵幀）分散送出，速度是目前碼率的四倍（20～200 Mbps）、最多拖 60 ms：一次整批送時，
    路上緩衝只有 64 KB 的轉送點會掉一百多包，畫面頓一下、碼率也被誤降。向量跟著影像走 RTP 時，整張（含尾端向量）算進同一個大小與排隊，接收報告的送達量也含向量。
  - 換碼率呼叫 `/viple/browser/bitrate`；server 沒有照做時 1 秒後再要求一次；要求失敗時間隔加倍，最長 30 秒。
  - WSS 的在途資料超過 400 ms：丟掉後面的影像直到下一個關鍵幀，並要求關鍵幀。聲音超過 200 ms 就丟舊的。
  - Windows 的系統計時器精度（`timeBeginPeriod(1)`）只在有場次時要求，場次結束一定歸還；多場重疊時用計數，只在第一場要求、最後一場還，沒有場次時不占著。
  - WSS 的聲音、控制回應與影像是同一條 TCP：Windows 主機的系統送出緩衝（原本固定 256 KB）會先被連續寫入的影像裝滿，之後的聲音、輸入回應只能排在那些影像後面。
    閘道照影像碼率與這一場最小的來回時間調整這條連線的系統送出緩衝（`ws_transport` 的 `set_video_window`、`SO_SNDBUF`；大小由 `ws_video_window_bytes` 算）：
    兩個來回的量，最少 32 KB、最多 1 MB；還不知道來回時間時用 256 KB，來回時間長的線路開場才不會卡住。
    要用最小的來回時間：塞住時量到的含排隊，拿它來算會越放越大。Windows 查不到還沒送出的位元組（沒有 `TCP_NOTSENT_LOWAT`），所以直接限制緩衝的大小。
- 影像起始碼率＝上限的 60%；有 `from` 時是它的 85%。比 60% 高時仍從 60% 開始，看到一秒沒有排隊就 ×1.3，幾秒內走到；途中一塞就停：可能已經換了網路。前端每 10 秒記一次 `keep`，入口與直連分開，7 天內有效；開場與剛切到直連的前 30 秒不記。
- 畫面不動：連續 1 秒沒有新影像後主機每 200 ms 才送一張重複幀，新影像或關鍵幀一到就恢復（`still_pace.h`；主機設了 `minimum_fps_target` 時照那個設定）。
  這段期間要求關鍵幀或換碼率，主機 20 ms 左右就會處理，不會等到下一張。
- 碼率撐不起張數時每兩張送一張（2.1.196 起，`frame_rule_t`；只在碼率自動、沒開補幀的場次）：每個像素分到的位元低於 0.027（1080p60 HEVC 約 3.4 Mbps；
  H.264 ×1.5）連續 5 秒就減半，最少 30 張（60→30、120→60→30、90→45）；減半之前的張數分得到 0.045（約 5.6 Mbps）連續 10 秒才恢復，上限低於這裡時到頂就恢復。
  碼率從起點往上走、還沒塞過的時候不算（120 張時要走半分鐘）；上限本身就不到 0.027 時改看有沒有掉到上限的八成以下。
  換過之後至少維持 20 秒；開場與重新連上的前 10 秒碼率還在往上走，不算。
  - 為什麼：同樣 3 Mbps 的 1080p，三款遊戲單張的 VMAF 60 張時是 78、80、58，30 張時是 87、86、71。模擬車上弱訊號（2～3 Mbps）：一張從 37 變成 73 kbit，進去約 12 秒後減半，
    出來約 23～33 秒後恢復；換基地台與瞬間的停頓不會觸發。
  - 主機走一般 client 中途改幀率的同一條路（`mail::fps_change`），擷取節拍一起改，不是編完再丟：目標碼率不變、每張的預算與 VBV 照新的張數算，真的變兩倍。
    NVENC（Linux 的 CUDA 平面路徑也是）就地改，沒有關鍵幀。AMF、Quick Sync、VAAPI、Vulkan、軟體編碼與 Linux 走 FFmpeg 的 NVENC 要重建編碼器：
    多一張關鍵幀，畫面停在上一張一下，不會黑；這些編碼器大多連改碼率都要重建，所以 20 秒最多一次不會更糟。
  - 輸入照樣立刻送到主機，不等張數，路上的排隊也差不多。但畫面反映出來會晚一點：等下一張平均多約 8 ms，而且一張大了一倍，在這麼窄的線路上要多約 13 ms 才送完。
  - 補幀的場次不降：主機本來就只送一半，再少的話前後兩張差太遠，補出來的會破。
- 自動時的上限＝每像素約 0.1 位元（1080p60 約 12 Mbps，最少 6 Mbps）。

## 7. 前端

純 HTML＋JS 模組，不經打包，放 `Sunshine/src_assets/common/assets/browser/`。

- 收流、解碼、繪圖在 worker：WSS → `VideoDecoder`（`optimizeForLatency`）→ OffscreenCanvas；WebRTC → `MediaStreamTrackProcessor` 的 readable 轉給 worker → 同一個繪圖函式。
  清單頁畫完、閒置時（`prewarm()`，2.1.198 起）先開好 worker 讓它的模組載完並回報能力、依這個螢幕的設定查一次 `VideoDecoder.isConfigSupported`（同一個瀏覽器與設定只查一次，快取在 `codecs.js`），
  並先建好 AudioContext、註冊 AudioWorklet 模組（`prewarmAudio()`；真的建不起來才先把模組檔抓進 HTTP 快取）。按下遊戲時直接接手這個 worker、查詢結果與 AudioContext，
  並在點擊的手勢裡先 `resumeAudio()`，不再等 worker 載入、解碼器查詢與 AudioWorklet 註冊。暖機不送任何訊息、不連 WebSocket、不開場次、也不佔用主機資源；
  如果使用者先按了遊戲才輪到閒置回呼，就不啟動第二次。使用者的手勢裡沒有建立成功時，照舊在開始串流時建立，不影響原本行為。
  - Safari（18 起）只有 worker 裡有 `MediaStreamTrackProcessor`（W3C 規格就是這樣定）：改把整條影像軌交給 worker 在那裡開（2.1.190 起，`rtc.js` 的 `rtcMode()`）。
    `start` 之前要先等 worker 回報有沒有。交不過去、開不起來就回空的 answer，留在 WebSocket；開了卻沒有畫面時，閘道 2.5 秒後收掉那條，這段時間畫面一直是 WebSocket 的。
    交出去的軌不會跟著連線關閉而結束，要另外叫 worker 停。
  - Safari 的畫面不帶 RTP 時間（沒有 `VideoFrame.metadata()`），補幀的向量對不回去，所以補幀開著時仍走 WebSocket。
  - iPhone 只列 Constrained High 與 Constrained Baseline 兩種 H.264；閘道報的三種裡 `42e01f` 對得上，解碼器看的是位元流自己的 SPS，High 照樣解。
  - 手機把頁面放到背景時會收走解碼器、停住整個頁面、關掉連線（2.1.190 起的處理）：背景裡的解碼錯誤不算進「換一種解碼器」，回到前景才重開並馬上要關鍵幀；
    看起來還連著的連線先問一次，3 秒沒有回應就重連；被停住的時間不算進「滿 1 分鐘就離開」。
  照影像的間隔一張一張畫：擠在一起到達的分幾格顯示，三分之一秒還消不掉就丟一張。
  解碼佇列超過 3 張且 150 ms 內消不掉，就丟到下一個關鍵幀。
  - 節拍（2.1.196 起）：下一張從「該畫的時間」往下排，不從實際畫的時間，容許提早半次螢幕更新（更新間隔是量出來的，log 的 `hz=`）。
    螢幕不是影像的整數倍時（90、165 Hz 放 60 張）差的那一點才不會每張累積，變成少畫、一直丟張。
    補幀時前後兩張都是真的畫面（畫面沒動、沒有中間那張）就隔一整張的時間。
  - 連續 10 張都多等了一次螢幕更新以上才提早一格，線路抖過之後延遲會還回去；每張收一點的話，螢幕剛好是整數倍時會來回跳一格。螢幕比影像慢時反正畫不完，只留最新的，不多等。
  - 晚到看畫面自己的時間（RTP 時間或 `ptsUs`；Safari 的 WebRTC 沒有，隔 150 ms 以上才來的當作主機沒有送）：主機畫面不動時本來就隔很久才送一張，
    不算晚到。過了該來的時間還沒有下一張就停下來，不再每次螢幕更新都跑，新的一張到了再叫醒。
  - 抖動緩衝（`playout.js`，2.1.196 起）：行動網路的封包常常一批一批到，每張要多等多久由量到的晚到程度決定（log 的 `target=`）。
    每張的晚到＝到達時間減內容時間，再減掉前後不到一秒裡最早的那一張（線路整個變慢時大家一起晚，那不是抖，恢復後延遲要馬上回來）。
    以 250 ms 為一段、每段取最晚的一張：10 秒裡第 9 大的，
    或最近 2 秒裡第 4 大的，取大的那個當目標。所以一直抖的線路約一秒就夠；零星頓一下（每秒不到一次）的不會讓每一張都多等。
    平穩的線路目標在 10 ms 以內，跟沒有緩衝時差不到一次螢幕更新；抖動超過一次螢幕更新，才多等一格左右換到間隔平均。
    升是馬上，降要連續 3 秒都用不到；剛換一條路、從背景回來、斷線超過 1 秒後重新量，頭 0.5 秒解碼器在暖機，不算。
    上限 100 ms：行動網路常見的停頓是 50～80 ms，留 100 ms 都補得起來；再長的話操作會明顯跟不上手，那種停頓就讓它頓一下。
    主機少畫了幾張時不會把留著的時間用掉；停了 150 ms 以上才動的第一張不等，直接顯示。
    沒有時間可看的（Safari 的 WebRTC）量不出晚到，改成最多留 100 ms 份量的張數。
  - 手上最多拿 4 張解碼器的畫面，再多的先複製到自己的畫布、馬上還回去：硬體解碼器的畫面是固定幾張輪流用，拿著不還就整個停住
    （Windows 的 Chrome 159 實測 H.264 拿 10 張、HEVC 拿 12 張就停，WebRTC 也一樣）。複製一張約 0.3 ms，
    最多佔 64 MB（1080p 7 張、4K 2 張），4K 能多等的時間因此比較短。
  - WebRTC 的影像軌讀取緩衝是 4 張（原本 1 張，一批同時解出來的來不及讀就被蓋掉）；解出來卻沒讀到的張數寫進 log 的 `missed=`。
  - 主機中途改張數時，閘道送 `{"t":"fps"}`，節拍與緩衝都改用新的張數（`VideoPipe.setFps()`）。
- 沒有畫面時（`recovery.js`，2.1.193 起）：解碼器的三種加速方式都失敗，先換別的格式，再降到 720p 把每種格式重試一次，5 分鐘內最多換 6 次；
  都不行再等 12 秒（WebRTC 用的是另一套解碼器，可能救得回來），還是沒有就停下串流，顯示原因與「離開」「重試」。主機說開始送了、30 秒都沒有畫面也一樣停下來，在背景的時間不算。
- 輸入的開關（`gate.js`，2.1.193 起）：線路靜止、重連、換設定、結束時，先送「全部放開」才停送；恢復時再送一次才收新的。中間還按著的鍵、滑鼠鍵、手把鍵與板機不補按，
  要放開重按；搖桿照送。切到背景與回來、視窗失焦與回來也各送一次。
- 兩條路的先後：文字走 WebSocket、按鍵走 DataChannel。文字之後、以及按鍵第一次改走 DataChannel 時，用負數的 `ping` 確認前面的都處理完才放行（最多等 1.5 秒）；
  剛從 DataChannel 送出按鍵後 0.1 秒內的文字也先等一下。
- 打剪貼簿的文字（`typing.js`）：每則最多 1000 個字元，依序連續送，速度由閘道控制；打完之前按鍵排在後面。超過 5000 個字元或 200 行就不送，直接告訴使用者。
- 聲音：`AudioDecoder` → AudioWorklet 環形緩衝。AudioContext 不是 running 就顯示「點一下開啟聲音」。2.1.196 起每一包照 `seq` 放回它在時間軸上的位置：
  - 留多少（`audio-delay.js`）：比最近半秒最快的那一包多等「最近 30 秒最晚的那幾包差多少＋20 ms」，最少 55、最多 200 ms（再多就跟畫面差太多）。晚到馬上加大，
    30 秒沒有再晚成那樣才收回來；零星一兩包晚到不算。水位用 0.5% 的變速調，差 40 ms 以上用 1%，差太多才跳。
  - 缺口（`audio-pipe.js`）：後面的先等著，補回來的那一包到了才依序解。Opus 前後包互相參考，照到達的順序解的話，掉 10%、一次連掉 3 包時有 15% 的聲音會壞，依序只有 0.5%。
    剩 12 ms 就要放到缺口時才放棄，跳過去解後面的。
  - 真的缺的（`audio-fill.js`）：找出前面聲音的週期接著重複，10 ms 後漸弱、60 ms 變成沒有；接回真的聲音時 4 ms 交疊。
  - 主機沒有聲音時本來就沒送（`timeMs` 隔了比包數多 60 ms 以上；舊的閘道沒有這個時間，看放完後 0.3 秒以上才有下一包）：照原來的間隔放安靜，不算斷線、不加大緩衝。
    比緩衝還短的聲音，後面沒有了就直接放完。
  沒有 `AudioDecoder`（Safari 26 以前）、它不收 Opus 或連續失敗時，請閘道改送 ADPCM（`adpcm.js` 解），兩條路都適用（2.1.193 起）。
  WebRTC 的音訊軌只拿來送，不讓瀏覽器自己播：經過入口時沒有那條軌，兩條路要用同一套緩衝才接得起來。不在前端放 Opus 解碼器，因為那要 WebAssembly，閘道則本來就能用 server 那份 libopus。
- 觸控模式：直接觸控、觸控板（相對移動、點一下左鍵、兩指右鍵／捲動）。手把、實體鍵鼠、按鍵列（Esc、Tab、Win、Alt+Tab、方向鍵、Enter…）、文字輸入框。
- 斷網：2.5 秒沒有任何資料就蓋上提示與「離開」；8 秒算斷線，自動重連；滿 1 分鐘自動離開串流。離開時不等網路，直接顯示離線頁，網路回來自動回到清單。
- 補幀（`motion.js`、`blend.js`，預設關）：跟主機要所選張數的一半（最少 30 張）；舊閘道或沒有 `RTCRtpScriptTransform` 的瀏覽器在 WebRTC 時每份向量走 DataChannel，平常送一份，最近有掉包才隔著影像多送一份（那條通道不重送，掉了就補不出來）。
  有 `RTCRtpScriptTransform` 時影像 receiver 掛 transform，worker 先在讀到每張編碼畫面時原封不動 `write` 下去，再解析尾端向量；解析出錯或向量缺、截斷只略過那一張，影像照送。只在 transform 真的掛上才在 `answer` 宣告 `motionRtp`，閘道就把完整位元流跟影像一起送 RTP；transform 掛上卻連續沒有向量時先重新連線退回 DataChannel 再試一次，第二次才停用補幀。
  中間那張用主機算好的向量位移混合（格式見 `Sunshine/src/flat_mv_wire.h`），所以不用在這裡做比對搜尋。每 30 秒的 `[page]` 行尾有 `mv=rtp|dc|ws`，看得出向量走哪條。
  混合的權重看前後兩張差多少，2.1.196 起有下限，差很多的地方（閃光、切換）是兩張的平均，不會變暗；沒有動的格子直接平均。
  畫在 WebGL2。延遲多半張（約 17 ms）。開始時先量 15 次，一張超過 15 ms 就不補；中間掉過一張、主機沒把握、畫面沒動時也不補那一張。
  向量比畫面晚到、但那一張還在等著顯示時照樣補（2.1.196 起）。
  不用在「自動」裡切換：張數在開始串流時就決定，中途改要重新連線。
  補不出來時（2.1.193 起）自動重新連線、改收完整的張數，並在狀態面板寫原因：沒有 WebGL 2 或著色器建不起來、這台裝置太慢、主機連續 90 張沒有給向量。
  前兩種記在瀏覽器裡 7 天（太慢的只擋同樣大小與張數以上的），使用者重新打開補幀就再試一次。瀏覽器的 WebRTC 畫面不帶 RTP 時間時不停用補幀，改留在 WebSocket。
  畫布用過 2D 就拿不到 WebGL，所以重新連線時由頁面換一張新的畫布給 worker。
- 滑鼠移動（`input.js`，2.1.196 起）：用 `pointerrawupdate`，滑鼠一動就送，之後 4 ms 內（經過入口時 8 ms）的併成一則；`pointermove` 要等下一次螢幕更新才給，
  60 Hz 平均晚 11 ms。沒有這個事件（例如 Safari、不是 HTTPS 的頁面）或事件不帶位移時照舊用 `pointermove`。點擊前一定先把移動送完。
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

### 7.1 相容版頁面（§BROWSER-COMPAT，2.1.198 起）

`boot.js` 看到沒有 `VideoDecoder` 就轉到 `compat.html`＋`compat.js`＋`compat.css`。協定不變，只要 H.264、聲音一律要 ADPCM；有可用的 `RTCPeerConnection` 時畫面可改走 WebRTC：有 MediaSource 時接不通就留在 WebSocket＋MSE，沒有 MediaSource 時只能直接走 WebRTC，接不通就顯示原因回清單。

- 語法限 2017 年的瀏覽器：沒有模組、`?.`、`??`、`||=`、async；整支是 ES5（`var`／`function`，沒有箭頭函式、`const`、模板字串、解構、預設參數），CSS 不用 `gap` 用在 flex、`min()`／`clamp()`、`aspect-ratio`、`inset`、`env()`、`:focus-visible`。線路格式在 `compat.js` 自己寫一份，改 `protocol.js` 時要一起改。文字直接用 XHR 讀 `i18n.js` 與 `lang/*.js`，所以那些檔要維持一行一個 `key: '…',`。
- 舊 API：不用 `fetch`，也不用 `Promise` 建構子；`AudioContext` 用 `window.AudioContext || window.webkitAudioContext`，ADPCM 自己解所以不呼叫 `decodeAudioData`，`resume` 不存在或狀態不明時略過，播放用 `start`、沒有才退回 `noteOn`；`localStorage` 每次存取都在 `try/catch` 裡。全螢幕與 Pointer Lock 依序試無前綴、`moz`、`webkit`（含 `webkitRequestFullScreen`、`webkitCancelFullScreen`、`webkitPointerLockElement`），都沒有就不顯示該工具列按鈕，結束時也不會呼叫不存在的退出函式；`requestFullscreen` 同步丟例外會被吞掉。`TouchEvent`／`ontouchstart` 與 `PointerEvent` 都先功能偵測，兩種都聽但只用先收到的那一種。
- 遙控器：清單頁用方向鍵移動焦點、Enter 按下（`keyCode 13` 直接觸發 focused 的按鈕或連結）；串流中方向鍵照舊送主機，已有畫面時按返回鍵（LG webOS `461`、Samsung Tizen `10009`、Android `4`，或 `key` 是 `BrowserBack`／`GoBack`）會叫出工具列並把焦點放在第一顆按鈕，工具列內左右鍵移動、上鍵上一個、下鍵或 Esc 收起回畫面、Enter 觸發按鈕、返回鍵離開串流；連線中或重連中按返回直接離開。工具列有焦點時不會自動淡出。
- 自動播放被擋：`play()` 被 `NotAllowedError`／`PermissionDeniedError`／`SecurityError` 拒絕，或呼叫後 1.5 秒影片仍暫停，就顯示「點一下開始」按鈕（`zh-TW`／`zh-CN` 之外的語言用英文）並讓它取得焦點；按下後先 `sound.resume()` 再 `play` 兩個 `<video>`，不會停在黑畫面。`AbortError` 不算。
- 沒有 `MediaSource` 或不支援 H.264 MSE（例如 iPhone Safari 11～13）：清單頁橫幅與按下程式時的提示依功能偵測決定；有可用的 `RTCPeerConnection`（`ontrack`、`createAnswer`、`setRemoteDescription`、`setLocalDescription`、`MediaStream`、`<video>` 的 `srcObject`／`mozSrcObject`）時只顯示相容模式說明，按下程式直接走 WebRTC，不建 MediaSource、不開 MSE 解碼器；兩者都沒有才沿用 `compatNoDecoder`，不開場也不一直轉圈。沒有 MediaSource 時閘道在 `auto` 且直連還沒生效前照常送 WebSocket 影像，頁面不把那些包交給 MSE Player，收到 `offer` 就立刻建立連線（不等 3 秒）；第二個 `<video>` 有畫面就換到前面、停掉封面並開始回報 `via:rtc`。直連失敗沿用一般頁面的字串說明原因（`err_no_common_codec`／`err_connection_failed`／`err_connection_lost`／`err_no_video`），收掉串流回清單，不留在轉圈畫面。
- 傳輸：功能偵測要有 `RTCPeerConnection` 的 `ontrack`、`createAnswer`、`setRemoteDescription`、`setLocalDescription`、`MediaStream` 與 `<video>` 的 `srcObject`／`mozSrcObject`；有才在 `start` 送 `transport:'auto'`，沒有就送 `'ws'` 留在 MSE。有 MediaSource 時，`auto` 先等 WebSocket 的第一張 MSE 畫面出來才處理閘道的 `offer`／`ice`（之前先存著，最多等 3 秒；第一次建立 WebRTC 連線時瀏覽器要查顯示卡的編解碼，解碼器會卡兩三秒，提早連線會讓第一張 MSE 畫面變慢），回 `answer`／`ice`。沒有 MediaSource 時沒有第一張 MSE 畫面可等，`offer`／`ice` 一到就立刻處理（重連後也一樣），同時間 WebSocket 影像不進 Player、不建 MediaSource，直接等 WebRTC 影像軌。影像軌直接放進第二個 `<video>` 的 `srcObject`（muted、playsinline、autoplay），不經過 MediaStreamTrackProcessor。沒有 `RTCRtpScriptTransform` 就不做 RTP 聲音轉換，不送 `{"t":"audio","f":"rtp"}`；聲音一直走 `audio` DataChannel 的同一個 ADPCM `Sound`，向量不送（`motion:false`）。輸入留在 WebSocket：閘道接受 WebSocket 輸入，只有在收過 DataChannel 輸入之後才把晚到的 WebSocket 輸入當舊的，所以整場走 WebSocket 沒有換路順序問題。`offer` 沒有 H.264、瀏覽器產生的 answer 影像不是 active 的 H.264、或 answer 流程失敗，就回空的 `answer`，這一場不再試。`getStats` 的 Promise、同步 report 與舊的 callback 簽名都處理；`addIceCandidate` 先送 `RTCIceCandidate`／init，同步丟例外再改用 `(candidate, success, failure)`；`ontrack` 不存在就不算可用（留在 MSE）。不掛 `onaddstream`：Firefox 兩個事件都會發，會重接一次畫面。
- 換到直連：第二個 `<video>` 有畫出至少一張（有 `mozPaintedFrames`／`getVideoPlaybackQuality` 就看張數大於 0，量不到才看播放位置），且 `videoWidth > 0`、`currentTime` 連續兩次 150 ms 檢查都前進，才把它換到前面；有 MSE 時並停掉、清空 MSE 的 `<video>`（MSE 的錄影與時間軸都丟掉），沒有 MSE 時隱藏封面、讓輸入生效（第二個 `<video>` 在影像軌接上就先露出來才看得到畫面）。換過去之前與接不通時，有 MSE 的一直用 WebSocket＋MSE，不中斷畫面；沒有 MSE 的沒有畫面可顯示，失敗就照下一條說明原因回清單。`offer` 沒有 H.264、瀏覽器產生的 answer 影像不是 active 的 H.264、或 answer 流程失敗，就回空的 `answer`，這一場不再試。`fb` 的 `via` 只有換過去之後才寫 `rtc`，讓閘道在 2.5 秒 probe 逾時前收到；走 rtc 不帶 `frame`／`at`，`dec`／`drop` 看第二個 `<video>` 的播放品質，沒有就用 `getStats` 的 `framesDecoded`／`framesDropped`。每 30 秒的 `[page] compat` 紀錄有 `via=rtc|mse`、`fps=`（這 30 秒真的畫到螢幕的平均每秒張數）、`recv=`（收到的影像包數；rtc 用 `framesDecoded` 增量）、`keys=`（這 30 秒要了幾次關鍵幀）、`q=`（還沒交給瀏覽器的張數）、`rtt=`（往返毫秒）、`touch=`／`mouse=`／`key=`（這 30 秒的輸入事件次數）與 `busy=`（250 ms 計時器兩次間隔超出 250 ms 的最大毫秒數）；走 rtc 時另有 `getStats` 的 jitter buffer 平均（`jb=`，毫秒）與 `framesDropped=` 才印，舊瀏覽器缺欄位就不印。
- 退回 MSE（有 MediaSource 時）：`connectionState`／`iceConnectionState` 變成 `failed`／`closed`、影像軌結束、收到 `rtcoff`、畫面停住 2 秒以上而閘道還在送（最近 3.5 秒的 `stats.via` 是 `rtc`），或接上（track 已附加）3 秒內沒有畫出任何一張（用同上張數判斷，量不到就看播放位置；還沒換過去時直接關掉 pc 並標記不再試，MSE 畫面不中斷），就關掉直連、把顯示換回 MSE 的 `<video>`、重新要關鍵幀並重建 MediaSource。閘道還以為直連在用的那段時間 `fb` 回報 `dec:0`，讓它儘快退回 WebSocket。`getBoundingClientRect`／`videoWidth` 用到目前 `<video>` 的地方（輸入座標、統計）都跟著換；`window.vipleCompat` 有 `via`（`'ws'`／`'rtc'`）與目前的 `video`，另有 `rtc` 給測試關 pc。
- 沒有 MediaSource 的直連失敗：沒有 MSE 可退回。**一開始就接不起來**（`offer`／answer 沒有 H.264、連線失敗、接上影像軌 15 秒還沒有畫面）就收掉串流回清單並說明原因（`err_no_common_codec`／`err_connection_failed`／`err_no_video`）；等使用者點「開始」的時間不算。**播到一半才斷**（連線失敗、`rtcoff`、停住 5 秒而閘道還在送）就重新連線，連不回來才結束。`compat_check.mjs` 用拿掉 `MediaSource` 的頁面驗播放與斷線重連；真的 iPhone 還沒驗過。
- 影像：Annex-B 包成一張一段的 MP4 交給 MSE。每張的長度用「跟上一張差多久」，時間軸首尾相接，不必多等一張。
- 開頁時用 `requestAnimationFrame` 量螢幕更新率（取較快的那群間隔）：低於 45 Hz 最多要 30 張，低於 27 Hz 最多 24 張；量不到就照設定。開場的 `[page] compat` 有 `hz=`、`ask=` 與 `start=<畫面高度>p<張數>`（考量記錄後實際要的等級）。
- 開場時間線：第一張畫面出來時主機 log 有一行 `[page] compat first ms= start= video= key= mse= append= via=`，都是從按下遊戲算起的毫秒數，`-1` 是這條路沒有那一步。開場最先到的關鍵幀不再丟掉：閘道在 `starting` 期間從關鍵幀開始最多留 8 張（`early_frames.h`），場次一開始就照順序送；留得住就不另外要關鍵幀。
- 沒有操作時少醒來：滑鼠移動第一筆馬上送、8 ms 內的才合併；沒有手把時每秒看一次，有 `gamepadconnected` 就馬上看；走直連時停掉 MSE 的追趕，沒有 `RTCPeerConnection` 時不排直連檢查。
- iPhone：版面讓開瀏海與底部橫條（`constant()`／`env()` 兩種寫法），串流中固定整頁不讓它回彈；`AudioContext` 被鎖螢幕或來電打斷（非標準的 `interrupted`）回來時再 `resume()`。都還沒在真的 iPhone 上驗過。
- 播放位置跟在最新的後面 `keep`（初始 0.12 秒）：停住一次（見底）就多留 0.05 秒，最多 0.4；穩定 15 秒沒見底就每次降 0.05 秒，最低 0.12。最新影像比播放位置多出 `keep + 0.25` 秒以上就跳過去，但只跳到目標前後 1.5 秒內有關鍵幀的位置（目標或關鍵幀本身），附近沒有就送 `idr` 等新的關鍵幀到了再跳，不要讓解碼器從很舊的關鍵幀重解；落後太多時放快到 1.1 倍。明顯跟不上時要用**量到的每秒真的顯示幾張**直接選下一階，不再一階一階試（只改這次串流、不寫回設定）：每個回報（250 ms）拿真的顯示到螢幕的累積張數（`mozPaintedFrames`，沒有才用 `getVideoPlaybackQuality` 的總張數減掉掉的張數）和收到的張數比，分母一定是收到的張數（MSE 用 `player.recv`；直連用 `getStats` 的 `framesDecoded`＋`framesDropped` 當收到，優先用真的畫到螢幕的張數，量不到才看 `framesDecoded`），所以主機畫面靜止、一秒只送一兩張時不會被當成跟不上；開場、重開或換路後的前 8 秒不看（第一次建立 WebRTC 時解碼器會停兩三秒，強的裝置也一樣），之後累積 4 秒以上顯示少於收到的八成且至少收到 60 張才算；直連的收到與顯示在同一次 `getStats` 到達時一起量，中間有恢復或抖動未滿 1.5 秒就重新量，分頁在背景或計時器被暫停（間隔超過 1.5 秒）回來只重建基準、不算掉張，每次降階也重新量。要降時用這段量到的每秒顯示張數挑吃得下的階：60 張只顯示 8 張就直接降到 20 張，量到 30 張以上才挑 30，其餘 20；已經 20 張就接著把畫面降成較小尺寸（1080→720→480，同樣只改這次串流），降到底就不再降也不再因卡住要求關鍵幀。原本 10 秒內真的跳了 3 次以上、或掉張超過 20% 的判斷照留，有量到顯示張數時也一樣直接選階。場次中沒有前端改張數的協定，所以在同一條 WebSocket 重新送 `start`（降階時若走直連先退回 WebSocket＋MSE 再重送）；每次降階的 `[page]` log 是 `compat fps <新張數> <原因> recv=<收到張數> shown=<顯示張數> drop=<掉了幾張> shownFps=<量到的每秒顯示張數> from=<原張數>` 或 `compat size <新高度>p <原因> … from=<原高度>p`。
- 穩定設定記錄：這一場沒有再降階、也沒有明顯跟不上地連續顯示滿 60 秒，就把目前的張數與畫面大小記到 `localStorage`（key 分開走 WebSocket 的 `viple.compat.fit.ws` 與走直連的 `viple.compat.fit.rtc`，內容 `{h,fps,at,climb,fails,retryAt}`；所有存取都在 `try/catch`，不能存就當沒有記錄；超過 7 天、時間在未來、內容不合或超過目前清單頁設定與螢幕更新率上限就忽略）。下一場開場直接從記錄的等級開始（降階時也立刻記下新的等級、`climb:false`，離開時一定再依實際穩定時間寫一次；還沒看過畫面就取消的不寫）。記錄的 `climb` 為 true（上一場穩定滿 60 秒）、而且過了 `retryAt` 才在**下一場開始時**往上一階（同一台裝置第一次降階後下一場就能再試，第二次隔 1 天，第三次起隔 7 天，免得弱的裝置每場開頭都卡一次；在設定的最高等級穩定 60 秒就歸零。畫面靜止的時間不算穩定）：先還原畫面大小（480→720→1080），大小到頂才升張數（20→30→60），不超過目前設定；場次中途不升，因為重開會中斷畫面。兩份記錄都在時用 `at` 最近的那一場實際走的 via，沒有 WebRTC 能力就不看 rtc 的記錄。使用者在清單頁把畫質或張數改成別的值，就把兩份記錄都清掉。
- 清掉播過的影片只能切在關鍵幀：`SourceBuffer.remove()` 會一路清到下一張關鍵幀，而主機平常整場只有開頭一張，切錯就整段清光、畫面凍住。所以記住關鍵幀的位置，20 秒或 12 MB 沒有新的就送 `idr` 要一張。MSE 卡住另有偵測：有封包在到，但 `mozPaintedFrames`（沒有才用 `getVideoPlaybackQuality().totalVideoFrames`）超過 0.7 秒沒有增加，就送 `idr`（兩次至少隔 2 秒；畫面靜止時主機沒有送新張，不算）；連續要 3 次仍然卡住就照上面的規則直接降階（跟直連一樣回報收到的張數、顯示 0 張、掉了收到那麼多張，張數直接選到 20；分頁在背景或計時器被暫停超過 1.5 秒回來清掉卡住次數重新算），降到底後不再一直要。
- 觸控方式：清單頁設定列有「觸控方式」（直接觸控／觸控板，預設直接，存 `viple.compat`），串流工具列也有一顆可切換；切換模式、離開、失焦或分頁隱藏時送 `0x18` 放開全部，按住的觸控板按鍵、手勢與手指都清掉。直接觸控送 `0x15`，手指按下的位置顯示 `pointer-events: none` 的小圓點約 200 ms。觸控板比照 `input.js` 的 Trackpad：一指拖送 `0x10`（1～2.8 倍加速、依畫面縮放）、輕點左鍵（按下與放開隔 40 ms）、兩指輕點右鍵、兩指拖送 `0x13`（每指 3.2、門檻 8）、點一下後 280 ms 且 60 px 內再按住就拖曳左鍵；微動與點擊門檻（6 px／200 ms、14 px／350 ms）同 `input.js`。同一個瀏覽器若同時有 touch 與 pointer 事件，兩種都聽但整場只用先收到的那一種，不會重複送；觸控後 800 ms 內或 `sourceCapabilities.firesTouchEvents` 的模擬滑鼠事件不再送。沒有 touch 事件（例如沒有 `ontouchstart`）的瀏覽器仍可用 pointer 事件。手指碰到畫面（`touchstart`／非滑鼠 `pointerdown`）叫醒工具列 3 秒。第一次收到任何輸入時記 `compat input first=<touch|mouse|pointer|key|pad> live=<0|1>`。
- 實測（Windows、測試閘道）：沒有 WebRTC（或刪掉 `RTCPeerConnection`）時 Firefox 98 與 128 播 720p60 每秒約 60 張、跟得上即時；WebRTC 的 H.264 需要瀏覽器有 H.264 解碼器（Firefox 要 OpenH264），沒有的話 answer 會是 inactive VP8，頁面回空的 answer 留在 MSE。Firefox 57 能看能操作，但掉張很多，還沒調好。

## 8. 使用者要做的事

1. 主機開啟「瀏覽器串流」，產生配對碼。
2. 準備一個 HTTPS 網址指到主機的 48019：Cloudflare Tunnel（service 填 `https://<主機>:48019`，開 No TLS Verify；或 `http://`）、反向代理，或埠轉發＋自己的憑證。
3. 想要更低延遲：把 UDP 48019 轉發到主機，或開啟主機的 UPnP（不轉發也會嘗試直連）。
4. 車上開網址、輸入配對碼，之後不用再輸入。常在新的瀏覽器配對的人可以先設定驗證器 App，就不必每次回主機產生配對碼。
