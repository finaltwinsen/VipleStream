# Linux 主機雙顯卡 VR 加速（異色瞳驅動 ODD-EYE DRIVE，2.1.1 起）

[English](dual_gpu.md) · **繁體中文**

[VipleStream README](../README.zh-TW.md) 的一部分。

Linux 主機有兩張同型號的 NVIDIA 顯示卡時，可以讓每隻眼睛各用一張卡算圖與編碼。這種做法 NVIDIA 稱為 VR SLI、AMD 稱為 Affinity Multi-GPU；這裡由主機上的 Vulkan layer 完成，遊戲本身不必支援，但每款都要先驗證過。下表的 VR 遊戲會自動啟用，其他遊戲照舊用一張卡。用這個模式開場時，頭盔會播「異色瞳驅動」過場，不是黑畫面。場次中發現這款遊戲不適合分到兩張卡時，第一張卡會接手兩隻眼，畫面不中斷，頭盔會顯示通知；第二張卡本身出錯時，這一場會結束並顯示原因。兩種情況主機都會記下來，這款遊戲之後改用一張卡，直到你在主機網頁上清除紀錄。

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

| 遊戲 | 單卡：算圖／送出 | 雙顯卡：算圖／送出 | 是否達到 144 |
|---|---|---|---|
| Eleven Table Tennis | 99.5／66.4 fps | 135.1／127.4 fps | 否，平均 135 |
| The Thrill of the Fight | 144.0／107.6 fps | 144.0／144.0 fps | 是 |
| PowerBeatsVR | 142.2／81.8 fps | 144.0／144.0 fps | 是 |

單卡時同一張卡還要編碼兩隻眼睛，就算遊戲本身算得到 144，送出的幀數也跟不上。

測試主機（參考）：Intel Xeon E3-1230 v3（4 核 8 緒，2013 年）、32 GB 記憶體、兩張 GeForce GTX 1660 Ti 6 GB、CachyOS（Linux 7.3）、遊戲經 Proton 執行、server 2.0.492、頭盔 client 2.0.493、區域網路。
