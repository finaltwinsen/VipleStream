// §D3D11-OCCLUDED：D3D11 呈現視窗被完全遮住（DXGI_STATUS_OCCLUDED）的狀態判斷（純邏輯，不依賴 Qt／SDL／D3D）。
// 單元測試在 moonlight-qt/tests/d3d11_present_occlusion。
#pragma once

namespace D3D11Present {

// DXGI_STATUS_OCCLUDED 的值。它也是成功碼（SUCCEEDED 為真），不能只靠 FAILED() 判斷。
constexpr long kStatusOccluded = 0x087A0001L;

inline bool isOccludedHr(long hr)
{
    return hr == kStatusOccluded;
}

// 視窗被完全遮住時 Present 回 DXGI_STATUS_OCCLUDED。下一張開始先不畫，直到 Present(TEST) 說看得到為止；
// 最小化時不呼叫 Present(TEST)（SDL 的視窗狀態已夠用）。
class Occlusion {
public:
    // 記下一個 Present 的結果。同一張若有多張 Present、後面回了成功碼，仍維持遮蔽到下一張開頭
    // 的 TEST 確認，避免同一張內反覆切換。
    void notePresent(long hr)
    {
        if (isOccludedHr(hr)) {
            m_Occluded = true;
        }
    }

    bool needsProbe(bool minimized) const
    {
        return !minimized && m_Occluded;
    }

    void noteProbe(long hr)
    {
        m_Occluded = isOccludedHr(hr);
    }

    bool hidden(bool minimized) const
    {
        return minimized || m_Occluded;
    }

    bool occluded() const
    {
        return m_Occluded;
    }

private:
    bool m_Occluded = false;
};

}  // namespace D3D11Present
