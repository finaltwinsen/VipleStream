# 為何保留這個目錄

RIFE／NCNN 補幀已於 2026-12-21 移除（§NO-RIFE），新版 client 不再安裝、也不再下載這些檔案。

**但 `flownet.bin` 與 `flownet.param` 必須留在 repo 原位且內容不變**：已發佈的舊版 client 會從
`main` 分支的 raw 網址下載 `flownet.bin` 並驗證 SHA-256；移動或修改會讓舊版無法取得模型。
