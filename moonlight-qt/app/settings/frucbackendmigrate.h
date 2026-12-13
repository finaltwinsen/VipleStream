// §NO-DML（2026-12-14）：設定檔裡補幀方式（frucBackend）整數的轉換規則。純邏輯、不依賴 Qt，
// 單元測試在 tests/fruc_backend_migrate/。
//
// 數值對應 StreamingPreferences::FrucBackend（設定檔存整數，數值不可位移）：
//   0 Generic、1 NVIDIA Optical Flow、2 已移除的 DirectML（保留空號）、3 NCNN、4 主機協力、5 主機協力（外推）
//
// 2 與超出範圍的值要轉成有效值：
//   - Vulkan 渲染器原本就不吃這個設定（固定走內建補幀＝Generic），轉 Generic 才不會讓那一場改走 D3D11。
//   - 其他渲染器轉成預設的主機協力（主機不支援或太慢時本來就會自動退回 Generic）。
#pragma once

namespace FrucBackendMigrate {

constexpr int kGeneric = 0;
constexpr int kNvidiaOf = 1;
constexpr int kRemovedDirectMl = 2;
constexpr int kNcnn = 3;
constexpr int kServerAssist = 4;
constexpr int kServerAssistLl = 5;

inline bool isValid(int stored)
{
    return stored == kGeneric || stored == kNvidiaOf || stored == kNcnn ||
           stored == kServerAssist || stored == kServerAssistLl;
}

// 回傳要用的值；stored 有效就原樣回傳。
inline int migrate(int stored, bool vulkanRenderer)
{
    if (isValid(stored)) {
        return stored;
    }
    return vulkanRenderer ? kGeneric : kServerAssist;
}

} // namespace FrucBackendMigrate
