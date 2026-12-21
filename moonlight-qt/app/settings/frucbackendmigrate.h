// §NO-DML（2026-12-14）、§NO-RIFE（2026-12-21）：設定檔裡補幀方式（frucBackend）整數的轉換規則。純邏輯、不依賴 Qt，
// 單元測試在 tests/fruc_backend_migrate/。
//
// 數值對應 StreamingPreferences::FrucBackend（設定檔存整數，數值不可位移）：
//   0 Generic、1 NVIDIA Optical Flow、2 已移除的 DirectML（保留空號）、3 已移除的 NCNN/RIFE（保留空號）、
//   4 主機協力、5 主機協力（外推）
//
// 2、3 與超出範圍的值要轉成有效值：
//   一律轉成預設的主機協力（主機不支援或太慢時本來就會自動退回 Generic）。2.1.95 起 Vulkan 渲染器在 Windows 也做
//   主機協力（§FRUC-SRV-VK-WIN），不再因為渲染器不同而轉成 Generic；vulkanRenderer 參數留著只為了呼叫端不用改。
#pragma once

namespace FrucBackendMigrate {

constexpr int kGeneric = 0;
constexpr int kNvidiaOf = 1;
constexpr int kRemovedDirectMl = 2;
constexpr int kRemovedNcnn = 3;
constexpr int kServerAssist = 4;
constexpr int kServerAssistLl = 5;

inline bool isValid(int stored)
{
    return stored == kGeneric || stored == kNvidiaOf ||
           stored == kServerAssist || stored == kServerAssistLl;
}

// 回傳要用的值；stored 有效就原樣回傳。
inline int migrate(int stored, bool vulkanRenderer)
{
    if (isValid(stored)) {
        return stored;
    }
    (void)vulkanRenderer;
    return kServerAssist;
}

} // namespace FrucBackendMigrate
