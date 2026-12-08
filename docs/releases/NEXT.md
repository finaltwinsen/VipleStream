<!--
下一版 release notes 的草稿（還沒定版號）。發佈時：
1. 把這裡的條目併進正式的雙語 notes（格式見 v2.0.417.md：英文在前、`# 繁體中文` 分隔行不可改），存成 docs/releases/vX.Y.Z.md；
2. 把這個檔清回只剩這段說明，給再下一版用。
每一條都要兩種語言對等，功能名稱照介面上的字。這個檔不是已發佈版本的紀錄，可以隨時改。
-->

## vX.Y.Z — (headline to be written)

### What's new
- **Windows client starts on a clean Windows install**: the client zip and installer now carry the Microsoft Visual C++ runtime files they need (`vcruntime140.dll`, `vcruntime140_1.dll`, `msvcp140.dll` and the others the program imports). Before, a PC that never had the "Visual C++ Redistributable" installed showed a missing-DLL error when starting VipleStream. Nothing changes if you already had it; the download grows by under 1 MB.

### Known limitations
- The Windows builds are still not code-signed, and Microsoft Defender has occasionally flagged one version's `VipleStream.exe` by mistake. What to do is now written down: [If antivirus removes VipleStream on Windows](https://github.com/finaltwinsen/VipleStream/blob/main/docs/install.md#antivirus-en).

### Upgrade
- **Android, if your app is called "VipleStream (Debug)"**: that is the debug build that the 1.x releases shipped (package `com.piinsta.debug`). Since 2.0.0 the release APK is a different app, "VipleStream" (package `com.piinsta`), signed with a different key, so installing it does **not** upgrade the old one in place and the old one will never update itself. Install `VipleStream-Android-X.Y.Z-android-arm.apk`, pair it with each PC again (pairing is stored per app and cannot be carried over), then uninstall "VipleStream (Debug)". If your app is already called "VipleStream", it updates as usual.

---

# 繁體中文

## vX.Y.Z — （主軸待寫）

### What's new
- **Windows client 在全新安裝的 Windows 上也開得起來**：client 的 zip 與安裝程式現在自帶需要的 Microsoft Visual C++ 執行元件（`vcruntime140.dll`、`vcruntime140_1.dll`、`msvcp140.dll`，以及程式匯入的其他幾個）。以前沒裝過「Visual C++ 可轉散發套件」的電腦，啟動 VipleStream 會跳出找不到 DLL 的錯誤。原本就裝過的電腦沒有差別；下載檔多不到 1 MB。

### 已知限制
- Windows 版仍然沒有程式碼簽章，Microsoft Defender 偶爾會把某一版的 `VipleStream.exe` 誤判成惡意程式。處理方式已寫成文件：[Windows 上被防毒軟體移走時](https://github.com/finaltwinsen/VipleStream/blob/main/docs/install.zh-TW.md#antivirus-zh)。

### Upgrade
- **Android：你的 App 名稱是「VipleStream (Debug)」時**：那是 1.x 版發佈的偵錯建置（套件名稱 `com.piinsta.debug`）。2.0.0 起發佈的 APK 是另一個 App「VipleStream」（套件名稱 `com.piinsta`），簽章金鑰也不同，所以安裝它**不會**原地升級舊的那一個，舊的也永遠不會自己更新。請安裝 `VipleStream-Android-X.Y.Z-android-arm.apk`，跟每一台電腦重新配對（配對資料跟著 App、帶不過去），再解除安裝「VipleStream (Debug)」。App 名稱已經是「VipleStream」的話，照常更新即可。
