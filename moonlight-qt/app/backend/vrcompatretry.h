#pragma once

// §VR-DXVK／§VR-COMPAT-RETRY（2026-12-18）：主機回代碼 26（COMPAT_NEXT_MODE）＝這款遊戲用主機自己的 VR runtime 起不來
// （例：DXVK 開不了共用貼圖、轉換層放棄），主機已經記下來，下一次啟動會改走 SteamVR。頭盔 VR 介面開的串流子行程收到 26 時
// 在 stderr 印 kChildMarker；介面看到就不當錯誤，對同一台主機、同一款遊戲自動再開一次。
// 使用者每點一次遊戲最多自動重送一次（第二次又是 26 才顯示錯誤），不會無限重開。
// 純邏輯、不連 Qt，單元測試在 tests/vr_compat_retry。
namespace vrcompatretry {

// 子行程 → VR 介面（stderr 一整行）
constexpr const char* kChildMarker = "VIPLE-VR-COMPAT-NEXT-MODE";

// 「每次點遊戲最多一次」的閘門
class Gate
{
public:
    // 使用者自己點了遊戲（不是我們自動重送的那一次）：重新給一次機會
    void userLaunch() { m_Used = false; }
    // 子行程回報 26：還沒用過就用掉並回 true（要自動重送），用過了回 false（顯示錯誤）
    bool take()
    {
        if (m_Used) {
            return false;
        }
        m_Used = true;
        return true;
    }
    bool used() const { return m_Used; }

private:
    bool m_Used = false;
};

}  // namespace vrcompatretry
