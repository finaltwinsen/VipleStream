# VipleStream Moonlight — 補幀（frame interpolation）

平面串流的補幀只有一種：**主機協力**。主機用原始畫面算出動態向量，隨影像送給用戶端；用戶端只照向量位移與混合，不自己搜尋或估光流。任何能跑 Direct3D 11 或 Vulkan 的 GPU 都能用。

## 怎麼運作

- **主機**（Windows `Sunshine/src/platform/windows/flat_fruc_mv.cpp`；Linux `Sunshine/src/platform/linux/flat_fruc_mv_vk.cpp`）在編碼前用區塊比對算動態向量；H.264／HEVC 包成 SEI，AV1 包成 `OBU_PADDING`，接在每張影像位元流尾端。能力協商用 `/launch` 的 `flatFrucSrv`，未協商的場次不做工。
- **用戶端**解碼前由 `flatmvstore.cpp`（Android `FlatMvStore.java`）剝掉向量單位並解碼，繪製時只做位移與混合：
  - Windows Direct3D 11：`ffmpeg-renderers/srvfruc.cpp`、`d3d11_srvfruc_warp.hlsl`（預編為 `d3d11_srvfruc_warp.fxc`）。
  - Windows（選 Vulkan 渲染器）與 Linux：`ffmpeg-renderers/vkfruc.cpp`，`app/shaders/vkfruc/nv12_to_rgb.comp` 與 `srv_warp.comp` 預編進 `vkfruc_shaders_spv.h`。
  - Android：GLES `FrucRenderer.java`、`assets/shaders/fruc_srv_warp.comp`。
  - 頭盔虛擬螢幕（§FLAT-SYNTH，2026-12-27）：`XrRenderer` frontend／`XrVideo` 路徑（OpenXR＋XR video，非 Android、非 NetBench、非 `--vr-host-action`）。主機只送面板更新率的一半（144→72），頭盔沿用 VR 的影像環與時間軸挑圖，由最新一張往前推補出中間那一格；向量同樣由 `flatmvstore.cpp` 剝出解碼。只用兩倍，不看「較低延遲」與使用者存的三倍（也不改寫這兩個設定）。面板須為偶數更新率、一半至少 45 fps（因此至少 90 Hz；72 Hz 面板收完整 72 fps）、主機可切換上限為 0 或 ≥ 一半、手動幀率為 0 或 ≥ 一半，否則改收完整幀率（原因 `headset_desktop`，手動幀率太低時不提示）。4:4:4 與 PyroWave 的限制照舊；Linux 補幀只要求 8-bit 的處理不套用在頭盔（頭盔自己先轉成 8-bit sRGB 再補）。提示在頭盔上以 `XrContext::showToast` 顯示。
- 兩倍是預設：主機送設定幀率的一半，用戶端每張真實畫面補一張。三倍（選項，目標 90 FPS 以上）主機送 1/3，每張真實畫面補兩張；GPU 太慢時自動降回兩倍。**較低延遲**（`frucBackend=5`）往後推算一張，不加延遲，但遮擋邊緣可能較差。
- 主機端自動停用：向量成本超過每幀預算 40% 連續 15 秒，或超過 100% 連續 3 秒，就停止算向量並在影像帶停用旗標；主機 60／180／300 秒（嚴重時 300／900／1,800 秒）後再試。用戶端收到後這一場不再補，改收完整幀率；重試要使用者按 `Ctrl+Alt+Shift+F` 關掉再開。
- 用戶端狀態機（桌面 `streaming/frucsession.h`、Android `FrucSession.java`）：開場等向量最多 2 秒（至少 10 張或 2.5 秒）沒收到就停補；連續兩個 10 秒窗向量可用率低於六成、主機太忙、或這台裝置補幀太慢，停補並改收完整幀率；改收完整幀率後仍跟不上就維持半幀、只顯示真實畫面，不再改回去。停補後同一場不自動恢復。
- 補不了的場次一律收完整幀率，不留在半幀又沒有補：主機不支援或關掉 `flat_fruc_srv`、主機版本太舊（VipleStream 早於 2.1.27 或沒有回報版本）、主機拒絕、4:4:4、PyroWave、頭盔平面路徑的面板更新率不適合或量不到（低於 90 Hz、奇數更新率、主機上限不足、使用者手動幀率太低）或 Android 頭盔、渲染器不支援（例如純 VAAPI、VDPAU、DRM、SDL）、補幀資源建不起來。畫面會提示原因一次（主機不支援類每次啟動同一台主機一次）。

## 設定與命令列

- 桌面設定鍵 `frameInterpolation`、`frucBackend`（4 內插、5 較低延遲）、`vkfrucEnableTriple`；設定版本 4，舊值在載入時轉成主機協力。舊捷徑的引擎名稱仍接受（警告後當成主機協力）。頭盔的設定頁也顯示「補幀」（Android 頭盔仍不顯示；「較低延遲」與倍率在頭盔不顯示）；頭盔場次一律兩倍，預設碼率也以兩倍計算，不改寫存的三倍與「較低延遲」。
- Android 設定鍵 `checkbox_enable_fruc`（補幀）與 `checkbox_fruc_server_triple`（三倍補幀），預設都關。
- 主機設定 `flat_fruc_srv = enabled|disabled`（預設 enabled），細節見 `Sunshine/docs/configuration.md`。

## 量測與驗證

- 演算法、離線量測與比較表：`docs/specs/flat_fruc_server_assist.md`。
- 離線工具：`VipleStream.exe fruc-offline d3d11 <seq> <out> <backend> <adapter> [shader_dir] [cell_log2]`，backend 只收 `srv`（內插）、`srvll`（外推）、`srvconf`（低信心重複）、`blend`（前後平均）。
- 執行路徑與渲染器：`docs/rendering_paths.md`。
