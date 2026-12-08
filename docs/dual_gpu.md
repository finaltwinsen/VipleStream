# One GPU per eye on a Linux host (ODD-EYE DRIVE, 2.0.490+)

<a id="en"></a>**English** · [繁體中文](#zh-tw)

Part of the [VipleStream README](../README.md#en).

A Linux host with two NVIDIA cards of the same model can render and encode each eye on its own card. It turns on by itself for a VR game on the list below; any other game runs on one card as before. When a session starts in this mode the headset shows the ODD-EYE DRIVE intro instead of a black screen. If the second card fails during a session, the host falls back to one card and remembers it for that game.

Host settings (`sunshine.conf`): `vr_dual_gpu = auto` (default) or `disabled`; `vr_dual_gpu_try_unlisted = enabled` also tries games that are not on the list, with the cautious settings.

| Game | Steam app | Checked how |
|---|---|---|
| Eleven Table Tennis | 488310 | Played on the headset |
| The Thrill of the Fight | 494150 | Emulated headset, both eyes compared pixel by pixel |
| PowerBeatsVR | 810500 | Smoke test |
| Toy Trains | 2494440 | Smoke test |
| Tiny Flock | 3133010 | Smoke test |
| Sword Trip | 2899670 | Smoke test |

A smoke test means five minutes on an emulated headset with both cards producing frames, no dropped frames and no GPU errors; the picture was only checked by eye. These games use cautious settings in which both cards still draw most of the scene, so the gain comes from capturing and encoding each eye on its own card.

**Measured frame rates (2026-12-08).** 2160×2160 per eye at 144 Hz, HEVC, on a real Steam Frame left unworn with a scripted head turning left and right. Each run is measured for 90 seconds, starting 100 seconds after launch. *Rendered* is what the game delivers to the VR runtime; *sent* is what the host encodes and sends to the headset.

| Game | One card: rendered / sent | One card per eye: rendered / sent | Reaches 144 |
|---|---|---|---|
| Eleven Table Tennis | 99.5 / 66.4 fps | 135.1 / 127.4 fps | No, 135 on average |
| The Thrill of the Fight | 144.0 / 107.6 fps | 144.0 / 144.0 fps | Yes |
| PowerBeatsVR | 142.2 / 81.8 fps | 144.0 / 144.0 fps | Yes |

With one card the same card also encodes both eyes, and the stream did not keep up with the game even where the game itself reached 144.

Test host, for reference: Intel Xeon E3-1230 v3 (4 cores / 8 threads, 2013), 32 GB RAM, two GeForce GTX 1660 Ti 6 GB, CachyOS (Linux 7.3), games through Proton, server 2.0.492, headset client 2.0.493 on the local network.

---

<a id="zh-tw"></a>

# Linux 主機一卡一眼（異色瞳驅動 ODD-EYE DRIVE，2.0.490 起）

[English](#en) · **繁體中文**

[VipleStream README](../README.md#zh-tw) 的一部分。

Linux 主機有兩張同型號的 NVIDIA 顯示卡時，可以讓每隻眼睛各用一張卡算圖與編碼。下表的 VR 遊戲會自動啟用，其他遊戲照舊用一張卡。用這個模式開場時，頭盔會播「異色瞳驅動」過場，不是黑畫面。場次中第二張卡出錯時，主機會退回單卡，並記住這款遊戲之後用單卡。

主機設定（`sunshine.conf`）：`vr_dual_gpu = auto`（預設）或 `disabled`；`vr_dual_gpu_try_unlisted = enabled` 會讓不在表上的遊戲也用保守設定試用。

| 遊戲 | Steam 程式編號 | 驗證方式 |
|---|---|---|
| Eleven Table Tennis | 488310 | 戴頭盔實際玩過 |
| The Thrill of the Fight | 494150 | 模擬頭盔，兩眼畫面逐像素比對 |
| PowerBeatsVR | 810500 | 冒煙測試 |
| Toy Trains | 2494440 | 冒煙測試 |
| Tiny Flock | 3133010 | 冒煙測試 |
| 劍途（Sword Trip） | 2899670 | 冒煙測試 |

冒煙測試是指：用模擬頭盔跑五分鐘，兩張卡都有出幀、沒有掉幀、沒有顯示卡錯誤，畫面只用目視檢查。這幾款用的是保守設定，兩張卡仍然各自畫大部分的場景，所以好處來自每隻眼睛在自己那張卡上擷取與編碼。

**實測幀數（2026-12-08）。** 每眼 2160×2160、144 Hz、HEVC，用真的 Steam Frame（沒有人戴，頭部由腳本左右轉動）。每場從啟動後第 100 秒起量 90 秒。「算圖」是遊戲交給 VR runtime 的幀數；「送出」是主機編碼並送到頭盔的幀數。

| 遊戲 | 單卡：算圖／送出 | 一卡一眼：算圖／送出 | 是否達到 144 |
|---|---|---|---|
| Eleven Table Tennis | 99.5／66.4 fps | 135.1／127.4 fps | 否，平均 135 |
| The Thrill of the Fight | 144.0／107.6 fps | 144.0／144.0 fps | 是 |
| PowerBeatsVR | 142.2／81.8 fps | 144.0／144.0 fps | 是 |

單卡時同一張卡還要編碼兩隻眼睛，就算遊戲本身算得到 144，送出的幀數也跟不上。

測試主機（參考）：Intel Xeon E3-1230 v3（4 核 8 緒，2013 年）、32 GB 記憶體、兩張 GeForce GTX 1660 Ti 6 GB、CachyOS（Linux 7.3）、遊戲經 Proton 執行、server 2.0.492、頭盔 client 2.0.493、區域網路。
