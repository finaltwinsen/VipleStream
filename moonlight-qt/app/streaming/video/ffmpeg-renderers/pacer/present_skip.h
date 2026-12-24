// §FRUC-SESSION 最小化：視窗看不到時跳過補幀與呈現的 GPU 工作（純邏輯，不依賴 Qt／SDL）。
// 單元測試在 moonlight-qt/tests/pacer_present_skip。
#pragma once

namespace PresentSkip {

enum class Change {
    None,
    Hidden,    // 進入最小化：丟掉舊的補幀上一張與送出佇列統計
    Visible,   // 還原：下一張可以重新呈現
};

class Gate {
public:
    Change observe(bool hidden)
    {
        if (hidden == m_Hidden) {
            return Change::None;
        }
        m_Hidden = hidden;
        return hidden ? Change::Hidden : Change::Visible;
    }

    bool hidden() const { return m_Hidden; }
    void reset() { m_Hidden = false; }

private:
    bool m_Hidden = false;
};

// 最小化時若渲染器會跳過 Present，Pacer 就不該把這張記成已呈現（也不該拿它算 recv→present）。
inline bool countsAsPresented(bool minimized, bool rendererSkipsWhenHidden)
{
    return !(minimized && rendererSkipsWhenHidden);
}

}  // namespace PresentSkip
