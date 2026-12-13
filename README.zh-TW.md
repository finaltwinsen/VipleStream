# VipleStream

[English](README.md) · **繁體中文**

自架的遊戲串流套件，支援 Windows、Linux、Android 與 **Steam Frame** 頭盔。以 [Sunshine](https://github.com/LizardByte/Sunshine)（主機端）與 [Moonlight](https://github.com/moonlight-stream)（用戶端）為基礎分支，加上 Steam Frame 的 PC VR 串流、不必設定連接埠轉送的外網連線、多路徑傳輸、補幀與 Steam 整合，並維持與原版 Sunshine／Moonlight 的通訊協定相容。

> **下載：** [最新版](https://github.com/finaltwinsen/VipleStream/releases/latest)。每次發佈的所有元件都是同一個版號，請一起更新。

## 多了什麼

- **Steam Frame／VR** — 從 Windows 與 Linux 主機串流 PC VR、眼動注視點串流、雙顯卡 VR 加速（每隻眼睛各用一張顯示卡）；頭盔上有完整的 VR 介面、單一遊戲清單與影片播放。
- **網路** — 不必設定連接埠轉送或 VPN 的外網連線、區域網路內多條連線同時傳、自適應碼率。
- **畫面** — 2D 串流的補幀、Android HDR、給區域網路用的 PyroWave 超低延遲編碼。
- **Steam 與主機** — 自動匯入 Steam 遊戲庫、各平台自動更新、30 種介面語言。

[完整功能清單](docs/features.zh-TW.md) · [跟 Steam 內建串流、原版 Sunshine＋Moonlight 的比較](docs/comparison.zh-TW.md)

## 快速開始

1. **安裝**：主機（跑遊戲的電腦）裝一個檔案，每台要拿來玩的裝置各裝一個：[安裝](docs/install.zh-TW.md)。
2. **配對**：用戶端會顯示 4 位數 PIN，配對一次之後選程式就能玩：[使用](docs/usage.zh-TW.md)。
3. **在 Steam Frame 上**，VipleStream 會開在自己的 VR 介面裡：[Steam Frame 使用說明](docs/steam_frame_usage.zh-TW.md)。

## 被防毒軟體移走時

Windows 版目前還沒有程式碼簽章，Microsoft Defender 有幾次在自動更新之後一段時間，把 `VipleStream.exe` 誤判成惡意程式；這時 VipleStream 會開不起來，或捷徑指到的檔案不見了。先重新安裝最新版；要從隔離區還原，一定先確認檔案的 SHA-256 跟發佈頁相符，也不要關閉防毒軟體。完整步驟：[Windows 上被防毒軟體移走時](docs/install.zh-TW.md#antivirus-zh)。

## 文件

| 文件 | 內容 |
|---|---|
| [安裝](docs/install.zh-TW.md) | 元件與檔名、Windows 與 Linux 主機、用戶端、Steam Frame 頭盔、防毒軟體誤判、手動安裝 |
| [使用](docs/usage.zh-TW.md) | 配對、串流、結束串流、從外面連回家（Tailscale 或中繼伺服器） |
| [Steam Frame 使用說明](docs/steam_frame_usage.zh-TW.md) | 各種項目點下去會怎樣、影片、Xbox 手把模式、VR 捷徑、方向盤、虛擬鍵盤、VR 設定 |
| [雙顯卡 VR 加速](docs/dual_gpu.zh-TW.md) | 有兩張 NVIDIA 顯示卡的 Windows 與 Linux 主機，每隻眼睛各用一張卡：三種模式、主機需要什麼、測過的遊戲、實測幀數 |
| [比較](docs/comparison.zh-TW.md) | VipleStream 與 Steam 內建串流、原版 Sunshine＋Moonlight 的差異 |
| [功能、架構與安全](docs/features.zh-TW.md) | 比上游多的全部功能、各部分怎麼接起來、安全上要知道的事 |
| [版本紀錄](docs/version_history.zh-TW.md) | 每次發佈一列；完整說明在 [Releases](https://github.com/finaltwinsen/VipleStream/releases) 頁面 |
| [設定指南](docs/setup_guide.md) · [疑難排解](docs/troubleshooting.md) | 詳細設定；症狀、原因與解法（英文） |
| [建置](docs/building.md) · [Steam Frame 用戶端](docs/steam_frame_client.md) · [SteamVR driver](docs/steamvr_driver.md) · [VR 架構](docs/vr_architecture.md) | 給開發者 |

## 授權

VipleStream 採用 **GPL-3.0**（[LICENSE](LICENSE)），與上游元件相同：

- [Sunshine](https://github.com/LizardByte/Sunshine) — GPL-3.0
- [Moonlight](https://github.com/moonlight-stream/moonlight-qt) — GPL-3.0
- [moonlight-common-c](https://github.com/moonlight-stream/moonlight-common-c) — GPL-3.0

server、Qt 用戶端、Android 用戶端、建置腳本、中繼伺服器與內附的 `moonlight-common-c` 都是 GPL-3.0；其他內附的第三方函式庫維持各自的授權。SteamVR driver 的手部骨架程式改寫自 Valve OpenVR SDK 範例（BSD-3-Clause）。
