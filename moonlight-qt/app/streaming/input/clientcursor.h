// §CLIENT-CURSOR：主機游標改由本機系統指標顯示的純邏輯（不依賴 SDL／Qt）。
//
// 為什麼：游標畫進影像時只跟串流張數走（30 張補 60 張時游標還是 30 張），而且要等
// 擷取、編碼、網路與解碼。主機送來游標的狀態與形狀（0x5516，格式見 common-c 的
// ClientCursor.h），觀看端用自己的系統指標畫，順暢度跟螢幕更新率走。
// 遊戲把游標藏起來或鎖住（狀態 HIDDEN／CAPTURED）就馬上切回相對模式。
//
// 這支檔只放可以用單元測試驗的部分（moonlight-qt/tests/client_cursor/）：
//   1. ShapeStore：形狀分段重組（段落要連續、換編號丟半成品）與 16 個的 LRU 快取。
//   2. Controller：現在該用「本機指標＋絕對座標」還是「相對」的決定，
//      並把不對稱的規則做進去（見下方）。
//   3. scaledSize()：指標跟著影像區與主機螢幕的比例縮放，熱點跟著縮。
// 真正去碰 SDL cursor、相對模式與送封包的是 input handler（只能在主執行緒），
// 它把這裡回的 Action 照順序做完（見 mouse.cpp 的 clientCursorSwitchToLocal 等）。
#pragma once

#include <cstdint>
#include <vector>

#include "ClientCursor.h"

namespace ClientCursor {

// 一張湊齊的游標形狀（BGRA、不預乘、由上往下，跟主機送的一樣）。
struct Shape {
    uint16_t shapeId = 0;
    uint16_t width = 0;
    uint16_t height = 0;
    uint16_t hotX = 0;
    uint16_t hotY = 0;
    std::vector<uint8_t> bgra;
};

// 形狀重組與快取。
//
// 一張形狀被切成一段段送（每段 ≤1024 B，依序、起點連續）。規則：
//   - 段落的起點一定要等於「已經收到的長度」才收：重複的段（起點較小）與跳號的段
//     （起點較大）都忽略，不覆寫、不錯位；半成品留著，等正確的段或下一張。
//   - 換編號就把上一張的半成品丟掉，從這一張重新數（起點不是 0 的先記住尺寸，
//     等起點 0 的段來才開始收，不拿錯位資料湊）。
//   - 同一編號的尺寸（寬高／熱點）在半張之間變了＝內容對不上，整張半成品丟掉。
//   - 起點 0 又來一次（同編號）＝主機重送，從頭收。
//   - 已經在快取裡的編號又送段落就忽略（同一編號內容不會變；主機只會在它那邊
//     判定被淘汰時整張重送，那時觀看端這邊通常也已經淘汰了）。
// 快取留最近用過的 VIPLE_CC_CACHE（16）個，LRU 規則跟標頭約定的一致：
// 形狀湊齊時是「用過」、狀態引用到它時也算「用過」，超出的淘汰最久沒用的。
class ShapeStore {
public:
    bool addChunk(const VipleCcShapeChunk& chunk)
    {
        if (chunk.shapeId == 0 || chunk.data == nullptr || chunk.length == 0 ||
            chunk.width == 0 || chunk.height == 0 ||
            chunk.width > VIPLE_CC_MAX_DIM || chunk.height > VIPLE_CC_MAX_DIM ||
            chunk.hotX >= chunk.width || chunk.hotY >= chunk.height) {
            return false;
        }
        const uint32_t total = (uint32_t)chunk.width * chunk.height * 4u;
        if (chunk.offset >= total || (uint32_t)chunk.length > total - chunk.offset) {
            return false;
        }
        if (peek(chunk.shapeId) != nullptr) {
            return false;  // 已在快取裡，內容不會變
        }

        if (!m_PendingValid || chunk.shapeId != m_PendingId) {
            beginPending(chunk);
        }
        else if (chunk.width != m_PendingWidth || chunk.height != m_PendingHeight ||
                 chunk.hotX != m_PendingHotX || chunk.hotY != m_PendingHotY) {
            // 同一編號卻換了尺寸／熱點：兩張對不起來，整張丟掉重來
            m_PendingValid = false;
            m_PendingData.clear();
            return false;
        }
        else if (chunk.offset == 0) {
            m_PendingData.clear();  // 主機從頭重送
        }

        if ((uint32_t)m_PendingData.size() != chunk.offset) {
            return false;  // 重複（較小）或跳號（較大）：不收，半成品保留
        }
        m_PendingData.insert(m_PendingData.end(), chunk.data, chunk.data + chunk.length);

        if ((uint32_t)m_PendingData.size() == total) {
            Shape done;
            done.shapeId = m_PendingId;
            done.width = m_PendingWidth;
            done.height = m_PendingHeight;
            done.hotX = m_PendingHotX;
            done.hotY = m_PendingHotY;
            done.bgra = m_PendingData;
            m_PendingValid = false;
            m_PendingData.clear();
            m_Cache.push_back(std::move(done));
            if (m_Cache.size() > kCacheMax) {
                m_Cache.erase(m_Cache.begin());  // 最久沒用的（最前面）
            }
        }
        return true;
    }

    // 查得到就回它，並記成最近用過（狀態引用形狀時用這個）。
    const Shape* find(uint16_t shapeId)
    {
        for (size_t i = m_Cache.size(); i-- > 0;) {
            if (m_Cache[i].shapeId == shapeId) {
                Shape hit = std::move(m_Cache[i]);
                m_Cache.erase(m_Cache.begin() + (long)i);
                m_Cache.push_back(std::move(hit));
                return &m_Cache.back();
            }
        }
        return nullptr;
    }

    const Shape* peek(uint16_t shapeId) const
    {
        for (const Shape& s : m_Cache) {
            if (s.shapeId == shapeId) {
                return &s;
            }
        }
        return nullptr;
    }

    bool hasComplete(uint16_t shapeId) const { return peek(shapeId) != nullptr; }
    size_t cachedCount() const { return m_Cache.size(); }

private:
    static constexpr size_t kCacheMax = VIPLE_CC_CACHE;

    void beginPending(const VipleCcShapeChunk& chunk)
    {
        m_PendingValid = true;
        m_PendingId = chunk.shapeId;
        m_PendingWidth = chunk.width;
        m_PendingHeight = chunk.height;
        m_PendingHotX = chunk.hotX;
        m_PendingHotY = chunk.hotY;
        m_PendingData.clear();
    }

    std::vector<Shape> m_Cache;  // 最久沒用的在最前面，最近用過的在最後面
    bool m_PendingValid = false;
    uint16_t m_PendingId = 0;
    uint16_t m_PendingWidth = 0;
    uint16_t m_PendingHeight = 0;
    uint16_t m_PendingHotX = 0;
    uint16_t m_PendingHotY = 0;
    std::vector<uint8_t> m_PendingData;
};

enum class Mode {
    Relative,       // 相對座標（現在的相對模式），游標由主機畫進影像
    LocalPointer,   // 本機系統指標顯示游標，送絕對座標，請主機不要畫
};

enum class Action {
    None,
    SwitchToLocal,
    SwitchToRelative,
    UpdateShape,  // 還在 LocalPointer，但要換顯示的形狀不一樣了，只換圖案
};

// 「現在該用哪種模式」的決定（純邏輯，呼叫端在主執行緒照 Action 做事）。
//
// 切到本機指標需要全部成立：已協商、主機狀態是 FREE、形狀齊全、滑鼠正被擷取、
// 視窗有焦點、使用者沒有親自切過模式。任一不成立就回相對；其中「由本機指標切回
// 相對」馬上切（遊戲藏起游標時不能拖），反方向「由相對切到本機指標」在按鍵按著
// 時不切（拖曳或按著右鍵轉視角時換模式會亂掉），放開後才切。
//
// 使用者本來就開「遠端桌面滑鼠模式」（絕對座標）時不一樣：模式不碰，只換不換
// 本機指標圖案與「請主機不要畫」這件事。所以按著按鍵不擋他換圖案（不碰模式）。
// 這點反映在 desiredMode() 的最後一條（userAbsolute 時不看按鍵）。
//
// 使用者按過「切換游標顯示」或「切換滑鼠模式」快捷鍵之後（disableAutomation），
// 這一場不再自動切換：呼叫端先做完還原（送 draw(false)、換回預設指標），之後
// 不管主機狀態怎麼變都不會有 Action，模式完全由使用者／既有路徑決定。
class Controller {
public:
    void setEnabled(bool enabled) { m_Enabled = enabled; }
    bool enabled() const { return m_Enabled; }

    void setUserAbsolute(bool absolute) { m_UserAbsolute = absolute; }
    bool userAbsolute() const { return m_UserAbsolute; }

    bool captured() const { return m_Captured; }
    bool focused() const { return m_Focused; }
    bool buttonHeld() const { return m_ButtonHeld; }
    bool userOverride() const { return m_UserOverride; }
    Mode mode() const { return m_Mode; }
    bool isLocal() const { return m_Mode == Mode::LocalPointer; }

    const VipleCcState* state() const { return m_HaveState ? &m_State : nullptr; }
    ShapeStore& shapes() { return m_Shapes; }
    const ShapeStore& shapes() const { return m_Shapes; }

    // 目前狀態引用的形狀（湊齊才有；查到時算一次「用過」更新 LRU）。
    const Shape* currentShape()
    {
        if (!m_HaveState || m_State.shapeId == 0) {
            return nullptr;
        }
        return m_Shapes.find(m_State.shapeId);
    }

    Action onState(const VipleCcState& state)
    {
        m_State = state;
        m_HaveState = true;
        if (state.shapeId != 0) {
            (void)m_Shapes.find(state.shapeId);  // 引用到了＝用過
        }
        return reevaluate();
    }

    Action onShapeChunk(const VipleCcShapeChunk& chunk)
    {
        if (!m_Enabled) {
            return Action::None;
        }
        m_Shapes.addChunk(chunk);
        return reevaluate();
    }

    Action setCaptured(bool captured) { m_Captured = captured; return reevaluate(); }
    Action setFocused(bool focused) { m_Focused = focused; return reevaluate(); }
    Action setButtonHeld(bool held) { m_ButtonHeld = held; return reevaluate(); }

    // 使用者親自切了模式／游標顯示：停用自動切換。回傳 true 表示此刻是 LocalPointer、
    // 呼叫端要做「切回相對」的還原（只是不要再進自動模式）；此後 reevaluate 恆回 None
    // （desiredMode 看到 override 一律 Relative，而 mode 已被這裡設回 Relative）。
    bool disableAutomation()
    {
        m_UserOverride = true;
        m_ShownShapeId = 0;
        if (m_Mode == Mode::LocalPointer) {
            m_Mode = Mode::Relative;
            return true;
        }
        return false;
    }

    // 呼叫端的切換沒成功（例如建不出游標圖案）：回到相對的判斷基準，
    // 下次條件齊了還可以再試，不會卡在 LocalPointer 以為自己在顯示。
    void noteSwitchFailed()
    {
        m_Mode = Mode::Relative;
        m_ShownShapeId = 0;
    }

private:
    Mode desiredMode() const
    {
        if (!m_Enabled || m_UserOverride || !m_HaveState) {
            return Mode::Relative;
        }
        if (m_State.state != VIPLE_CC_STATE_FREE) {
            return Mode::Relative;  // UNKNOWN／HIDDEN／CAPTURED：影像照畫
        }
        if (m_State.shapeId == 0 || !m_Shapes.hasComplete(m_State.shapeId)) {
            return Mode::Relative;  // 形狀還沒齊（或主機還沒給編號）
        }
        if (!m_Captured || !m_Focused) {
            return Mode::Relative;
        }
        // 由相對切到本機指標時按鍵按著不切；由本機指標切回相對則不看按鍵（馬上切）。
        // 使用者本來就是絕對模式時沒有模式要切，按鍵不擋換圖案。
        if (m_Mode == Mode::Relative && m_ButtonHeld && !m_UserAbsolute) {
            return Mode::Relative;
        }
        return Mode::LocalPointer;
    }

    Action reevaluate()
    {
        const Mode desired = desiredMode();
        if (desired != m_Mode) {
            m_Mode = desired;
            m_ShownShapeId = (desired == Mode::LocalPointer && m_HaveState) ? m_State.shapeId : 0;
            return desired == Mode::LocalPointer ? Action::SwitchToLocal : Action::SwitchToRelative;
        }
        if (desired == Mode::LocalPointer && m_HaveState && m_State.shapeId != m_ShownShapeId) {
            m_ShownShapeId = m_State.shapeId;
            return Action::UpdateShape;
        }
        return Action::None;
    }

    bool m_Enabled = false;
    bool m_UserAbsolute = false;
    bool m_Captured = false;
    bool m_Focused = false;
    bool m_ButtonHeld = false;
    bool m_UserOverride = false;
    bool m_HaveState = false;
    Mode m_Mode = Mode::Relative;
    uint16_t m_ShownShapeId = 0;
    VipleCcState m_State{};
    ShapeStore m_Shapes;
};

struct ScaledShape {
    int width = 0;
    int height = 0;
    int hotX = 0;
    int hotY = 0;
    bool scaled = false;
};

// 指標縮放：指標大小＝形狀像素 × 影像區寬 ÷ 主機螢幕寬（寬高取小的比例），
// 結果夾在 8～256，熱點跟著縮、夾在圖案範圍內。比例接近 1（±10% 內）就不縮，
// 避免把 1:1 的圖案附近取樣弄模糊。用整數算（比例 = num/den，取小的那一對）。
inline ScaledShape scaledSize(int shapeW, int shapeH, int hotX, int hotY,
                              int dstW, int dstH, int hostW, int hostH)
{
    ScaledShape out{shapeW, shapeH, hotX, hotY, false};
    if (shapeW <= 0 || shapeH <= 0 || dstW <= 0 || dstH <= 0 || hostW <= 0 || hostH <= 0) {
        return out;
    }
    int64_t num;
    int64_t den;
    if ((int64_t)dstW * hostH <= (int64_t)dstH * hostW) {
        num = dstW;
        den = hostW;
    }
    else {
        num = dstH;
        den = hostH;
    }
    if (num * 10 >= den * 9 && num * 10 <= den * 11) {
        return out;  // ±10% 內不縮
    }
    auto scaleDim = [&](int v) {
        int64_t r = ((int64_t)v * num + den / 2) / den;
        if (r < 8) r = 8;
        if (r > 256) r = 256;
        return (int)r;
    };
    auto scaleHot = [&](int v, int dim) {
        int64_t r = ((int64_t)v * num + den / 2) / den;
        if (r < 0) r = 0;
        if (r > dim - 1) r = dim - 1;
        return (int)r;
    };
    out.width = scaleDim(shapeW);
    out.height = scaleDim(shapeH);
    out.hotX = scaleHot(hotX, out.width);
    out.hotY = scaleHot(hotY, out.height);
    out.scaled = true;
    return out;
}

// 縮放成 BGRA（不預乘）。每個輸出像素取 4x4 個子點、各自雙線性，用 alpha 加權平均：
// 縮小時一像素寬的邊線不會時有時無，放大時不會變成鋸齒方塊。最多 256x256，只在形狀或影像區改變時做。
inline std::vector<uint8_t> resample(const Shape& shape, int dstW, int dstH)
{
    if (dstW <= 0 || dstH <= 0 || shape.bgra.size() < (size_t)shape.width * shape.height * 4) {
        return {};
    }
    if (dstW == shape.width && dstH == shape.height) {
        return shape.bgra;
    }
    std::vector<uint8_t> out((size_t)dstW * dstH * 4);
    const auto at = [&](int x, int y) -> const uint8_t* {
        x = x < 0 ? 0 : x >= shape.width ? shape.width - 1 : x;
        y = y < 0 ? 0 : y >= shape.height ? shape.height - 1 : y;
        return shape.bgra.data() + ((size_t)y * shape.width + x) * 4;
    };
    for (int y = 0; y < dstH; y++) {
        for (int x = 0; x < dstW; x++) {
            float sum[4] = {};  // B、G、R 已乘 alpha；最後一個是 alpha
            for (int s = 0; s < 16; s++) {
                const float fx = (x + (s % 4 + 0.5f) / 4) * shape.width / dstW - 0.5f;
                const float fy = (y + (s / 4 + 0.5f) / 4) * shape.height / dstH - 0.5f;
                const int ix = (int)(fx + 1) - 1;  // fx ≥ -0.5，這樣就是向下取整
                const int iy = (int)(fy + 1) - 1;
                const float tx = fx - ix;
                const float ty = fy - iy;
                for (int c = 0; c < 4; c++) {
                    const uint8_t* p = at(ix + (c & 1), iy + (c >> 1));
                    const float w = ((c & 1) ? tx : 1 - tx) * ((c >> 1) ? ty : 1 - ty) * p[3];
                    sum[0] += w * p[0];
                    sum[1] += w * p[1];
                    sum[2] += w * p[2];
                    sum[3] += w;
                }
            }
            uint8_t* o = out.data() + ((size_t)y * dstW + x) * 4;
            if (sum[3] > 0) {
                for (int c = 0; c < 3; c++) {
                    o[c] = (uint8_t)(sum[c] / sum[3] + 0.5f);
                }
                o[3] = (uint8_t)(sum[3] / 16 + 0.5f);
            }
        }
    }
    return out;
}

// 主機狀態的位置（串流畫面內的比例 0..65535）→ 影像區內的像素座標（夾在區內）。
inline void fractionToRegion(uint16_t fx, uint16_t fy, int dstX, int dstY, int dstW, int dstH,
                             int& outX, int& outY)
{
    int64_t x = dstW > 0 ? (int64_t)fx * dstW / 65535 : 0;
    int64_t y = dstH > 0 ? (int64_t)fy * dstH / 65535 : 0;
    if (x < 0) x = 0;
    if (y < 0) y = 0;
    if (dstW > 0 && x > dstW) x = dstW;
    if (dstH > 0 && y > dstH) y = dstH;
    outX = dstX + (int)x;
    outY = dstY + (int)y;
}

}  // namespace ClientCursor
