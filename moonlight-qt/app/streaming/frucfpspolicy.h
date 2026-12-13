#pragma once

// §FRUC-FPS-FLOOR（2026-12-13）：主動補幀要 host 送幾 fps。
// 原本固定「畫面 fps ÷ 2（或 ÷ 3）」，下限只擋 3 倍。設定 30 fps 加補幀時會向 host 要 15 fps：從 15 fps
// 內插，每張真實畫面間隔 67 ms，延遲與破綻都明顯。12-12 匿名 log（9DFNSK72）的「1080p@15、平均 27 fps」
// 推論是這條路徑（digest 的 @N 是向 host 要的 fps；平均 27 可能是補幀初始化失敗後 d3d11va 用
// LiRequestFpsChange 改回原 fps）——只有摘要、沒有原始 log，證據中低。
//
// 新規則：
//   - 3 倍：host fps < 30 就退回 2 倍（原本的規則）。
//   - 2 倍：host fps < 30、而且螢幕刷新率至少是畫面 fps 的兩倍 → host 送完整的畫面 fps，補幀照樣把它
//     加倍顯示（renderer 每張真實畫面配一張內插，不看畫面 fps；螢幕跟得上才這樣做）。
//   - 螢幕跟不上（或刷新率不明）就維持 ÷ 2，行為和原本一樣。
// 純邏輯，不依賴 Qt／SDL，單元測試在 moonlight-qt/tests/client_policies_1213。

namespace FrucFpsPolicy {

constexpr int kMinServerFps = 30;

enum class Reason {
    DefaultDual = 0,        // 2 倍
    TripleRequested,        // 3 倍（使用者開了）
    TripleFloor,            // 要 3 倍但 host fps < 30，退回 2 倍
    DualFloorFullRate,      // 2 倍會 < 30，螢幕跟得上：host 送完整畫面 fps，補幀加倍顯示
    DualFloorDisplayLimited // 2 倍會 < 30，但螢幕跟不上：維持 ÷ 2
};

struct Plan {
    int serverFps = 0;      // 要 host 送的 fps
    int ratio = 2;          // 畫面 fps ÷ ratio＝serverFps（DualFloorFullRate 時是 1）
    Reason reason = Reason::DefaultDual;
};

inline const char* reasonText(Reason r)
{
    switch (r) {
    case Reason::DefaultDual: return "default dual";
    case Reason::TripleRequested: return "user override (env/pref)";
    case Reason::TripleFloor: return "ratio floor (server fps < 30)";
    case Reason::DualFloorFullRate: return "fps floor: half would be < 30 fps, display is fast enough - host sends full fps, interpolation doubles it";
    case Reason::DualFloorDisplayLimited: return "fps floor not applied: display refresh is below 2x the stream fps";
    }
    return "?";
}

// uiFps：畫面 fps（偏好或自動模式的結果）；displayHz：主螢幕刷新率（0＝不知道）
inline Plan activePlan(int uiFps, int displayHz, bool tripleWanted)
{
    Plan p;
    if (uiFps <= 0) {
        p.serverFps = uiFps;
        p.ratio = 1;
        return p;
    }
    int ratio = 2;
    Reason reason = Reason::DefaultDual;
    if (tripleWanted) {
        ratio = 3;
        reason = Reason::TripleRequested;
        if (uiFps / 3 < kMinServerFps) {
            ratio = 2;
            reason = Reason::TripleFloor;
        }
    }
    if (ratio == 2 && uiFps / 2 < kMinServerFps) {
        if (displayHz > 0 && displayHz >= uiFps * 2) {
            p.serverFps = uiFps;
            p.ratio = 1;
            p.reason = Reason::DualFloorFullRate;
            return p;
        }
        reason = Reason::DualFloorDisplayLimited;
    }
    p.serverFps = uiFps / ratio;
    p.ratio = ratio;
    p.reason = reason;
    return p;
}

} // namespace FrucFpsPolicy
