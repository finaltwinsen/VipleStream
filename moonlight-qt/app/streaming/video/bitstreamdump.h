// VipleStream §SF-PROBE（M2a）— `stream --dump-bitstream <path>`：錄下 decoder 實際收到的
// bitstream，當 decode-bench 的樣本（dev-only）。
//
// 設定只存在這個模組的行程內全域變數，**絕不進 StreamingPreferences**：CLI 覆寫會在
// session 開始時被 save() 寫回 QSettings（session.cpp），下次一般啟動就會一直錄。
//
// 寫出內容：ffmpeg.cpp 組好完整 AU（含 SPS 修正）之後、送進 decoder 之前的 bytes。
//   - H.264／HEVC：Annex-B 原樣串接（.h264／.hevc）。
//   - AV1：IVF（32 B 檔頭 + 每幀 12 B 幀頭）；檔頭的幀數固定寫 0（被強制結束時無法回填，
//     decode-bench 的解析器不依賴它）。
// 每個 AU 寫完就 flush：harness 常用 Stop-Process -Force 結束 client，緩衝裡的尾端不能掉。
// 格式或解析度改變（decoder 重建）時關檔，另開 `<base>-<n>.<ext>`。
//
// log：`[VIPLE-BSDUMP] open <path> codec=<…> <W>x<H>`、每 10 秒 `progress frames=… bytes=…`、
// `closed frames=… bytes=…`。
//
// §VR-REC（2026-10-29）：另外寫兩個文字旁檔，給離線重建「頭盔實際顯示的畫面」用（頭盔上錄不到 SteamVR 的畫面）：
//   <dump 檔>.au.txt    每個 AU 一行：<AU 序號> <frameNumber> <rtpTimestamp> <bytes>（跟著 dump 檔開關、每行 flush）
//   <base>.display.txt  XR frame thread 每一格一行：<steady µs> <顯示的發布序號> <它的 rtpTimestamp（查不到 -1）>
//                       <最新的發布序號> <1＝補幀合成的那一半>。每秒 flush 一次；setPath() 會重設（close() 只 flush）
// 解碼後 frame->pts 就是 rtpTimestamp（ffmpeg.cpp），所以兩個旁檔用 rtpTimestamp 對得起來。

#pragma once

#include <QString>

#include <cstdint>

namespace BitstreamDump {

// 空字串 = 關閉。path 沒有已知副檔名時依 codec 自動補上。只在 session 開始前呼叫。
void setPath(const QString& path);

// 熱路徑用：一次 relaxed atomic load。vrFlags==0 的一般 session 在關閉時只多這一個判斷。
bool isEnabled();

// 寫一個完整 AU。videoFormat 是 Limelight.h 的 VIDEO_FORMAT_*；第一次呼叫時開檔。
// 只會在 decoder 執行緒呼叫。
void writeAccessUnit(const uint8_t* data, int length, int videoFormat, int width, int height,
                     uint32_t frameNumber, uint32_t rtpTimestamp);
// §VR-REC：XR frame thread 每一格呼叫一次（開著 dump 才呼叫）。和 writeAccessUnit 用不同的鎖，不會等 decoder 的寫檔
void logDisplay(uint64_t nowUs, uint64_t shownSeq, int64_t shownPts, uint64_t newestSeq, bool synth);

// decoder 解構時呼叫：關檔並印 closed 行。沒開檔時不做事。
void close();

} // namespace BitstreamDump
