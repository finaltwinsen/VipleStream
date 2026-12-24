// VipleStream §FLAT-FRUC-SRV（2026-12-01）：server 協力補幀的 D3D11 後端——client 只做「照向量位移＋混合」。
//
// 向量由 server 在編碼前用原始畫面算好、隨影像送來（FlatMv，見 streaming/video/flatmvstore.h）。這裡沒有任何比對搜尋，
// 只有 compute warp（6 個候選 × 4 次取樣；2x 每張真幀一次、3x 兩次），Intel／AMD 內顯也跑得動；不依賴 NVIDIA 的任何 API。
//   內插（Interp）：2x 補 t=0.5 的中間幀；3x 補 t=1/3、2/3 兩張（§FRUC-SRV-3X）。
//   外推（Extrap）：2x 往前推半格；3x 往前推 1/3、2/3 兩張。2x 先顯示真幀再顯示外推幀（不多加延遲，遮蔽邊緣較差）。
// 這一張沒有可用的向量時（遺失、不連續、server 沒送）用零向量＝兩張平均（內插）／重複這一張（外推）。
#pragma once

#ifdef _WIN32

#include <d3d11.h>
#include <wrl/client.h>
#include <cstddef>
#include <cstdint>
#include <vector>
#include "ifrucbackend.h"
#include "srvwarp_layout.h"

class SrvAssistFRUC : public IFRUCBackend {
public:
    enum class Mode { Interp = 0, Extrap = 1 };

    explicit SrvAssistFRUC(Mode mode) : m_Mode(mode) {}
    ~SrvAssistFRUC() override { destroy(); }

    bool initialize(ID3D11Device* device, uint32_t width, uint32_t height) override;
    void destroy() override;
    // §REVIEW-1224 P6-8：換成另一個大小的貼圖。先全部建好才換，任何一張建不起來就維持原樣（舊的繼續用）並回 false。
    // 成功時等同 restart()：上一張畫面不在新貼圖裡，下一張當成第一張。
    bool resize(uint32_t width, uint32_t height);

    // 下一次 submitFrame 用的向量（全解析度像素，srcW×srcH 座標；呼叫端換算到 FRUC 貼圖尺寸）。
    // xy＝nullptr 表示這一張沒有可用的向量（用零向量）。
    // cellPxY < 0＝與 cellPxX 相同（離線工具 frucofflined3d11 的貼圖與向量同解析度）。
    // §REVIEW-1203 #4：串流時補幀貼圖與 server 擷取的長寬比可能不同，兩軸要分開換算。
    void setField(const float* xy, int gridW, int gridH, float cellPxX, float cellPxY = -1.0f);
    // §FRUC-VIDEO-RECT：影片在補幀貼圖上的範圍。視窗比例跟串流不同時貼圖上有黑邊，向量網格要從影片的左上角起算，
    // 取樣也不能跨到黑邊。沒呼叫過＝整張貼圖都是影片（離線工具 frucofflined3d11）。
    void setVideoRect(const SrvWarp::Rect& rect) { m_VideoRect = rect; }
    /// §FLAT-FRUC-SRV-AUTO：這一張信心不足 → 不照向量位移，直接重複上一張（內插）／這一張（外推），理由見 SrvWarp::repeatMode()。
    void setRepeat(bool repeat) { m_RepeatMode = repeat ? (int)SrvWarp::repeatMode(m_Mode == Mode::Extrap) : 0; }
    // 離線工具用：直接指定 SrvWarp::kModeRepeat*（0＝正常）
    void setRepeatMode(int mode) { m_RepeatMode = mode; }
    // §REVIEW-1224 P6-7：10-bit 串流用 10-bit 的補幀貼圖。initialize() 之前呼叫；顯示卡不支援時自動退回 8-bit。
    void setTenBit(bool on) { m_WantTenBit = on; }
    bool tenBit() const { return m_TenBit; }
    int repeatMode() const { return m_RepeatMode; }
    // §FRUC-SRV-3X：這一幀是否跑兩次 warp（t 由 FrucSrvTriple::buildWarpPlan 決定）；false 維持原本 2x 單次 t=0.5。
    // §REVIEW-1224 P6-9：第二張輸出（4K 約 33 MB）只有三倍才配，改回兩倍就放掉；所以要在 initialize() 之後呼叫。
    // 回 false＝第二張建不起來，維持兩倍。
    bool setEffectiveTriple(bool triple);
    bool effectiveTriple() const { return m_EffectiveTriple; }

    bool submitFrame(ID3D11DeviceContext* ctx, double timestamp) override;
    void skipFrame(ID3D11DeviceContext* ctx) override;
    // §FRUC-SESSION：停補一段時間後重新開始補。停補期間的畫面沒有經過這裡，手上的「上一張」是停補之前的，拿來內插會閃一張
    // 舊畫面；所以下一張當成第一張（內插那一張不補，外推本來就不看上一張）。GPU 計時也不留停補前的值。
    void restart();

    ID3D11RenderTargetView*   getRenderRTV()     const override { return m_Img.frame[m_RenderIdx].rtv.Get(); }
    ID3D11ShaderResourceView* getLastRenderSRV() const override { return m_Img.frame[m_LastIdx].srv.Get(); }
    // §REVIEW-1224 P6-5：getRenderRTV() 剛畫好的這一張。只在 submitFrame()／skipFrame() 之前有效（之後要用 getLastRenderSRV()）
    ID3D11ShaderResourceView* getRenderSRV() const { return m_Img.frame[m_RenderIdx].srv.Get(); }
    ID3D11ShaderResourceView* getOutputSRV()     const override { return m_Img.out[0].srv.Get(); }
    // §FRUC-SRV-3X：三倍第二張補幀輸出（Interp2）。兩倍時是 nullptr
    ID3D11ShaderResourceView* getOutputSRV2()    const { return m_Img.out[1].srv.Get(); }
    ID3D11Texture2D*          getOutputTexture() const override { return m_Img.out[0].tex.Get(); }
    int  lastInterpCount() const { return m_LastInterpCount; }
    // harness 用：直接拿到這一張要畫進去的貼圖
    ID3D11Texture2D*          getRenderTexture() const { return m_Img.frame[m_RenderIdx].tex.Get(); }
    // 測試用：向量貼圖（一張有向量之後才建立）
    ID3D11Texture2D*          fieldTexture() const { return m_FieldTex.Get(); }

    bool isInitialized() const override { return m_CS != nullptr; }
    void setQualityLevel(int) override {}

    double getLastMeTimeMs()     const override { return 0.0; }
    double getLastMedianTimeMs() const override { return 0.0; }
    double getLastWarpTimeMs()   const override { return m_LastWarpMs; }

    const char* backendName() const override {
        return m_Mode == Mode::Extrap ? "Server-assisted (extrapolate)" : "Server-assisted (interpolate)";
    }

    Mode mode() const { return m_Mode; }
    bool lastHadVectors() const { return m_LastHadVectors; }

private:
    Mode m_Mode;
    ID3D11Device* m_Device = nullptr;
    uint32_t m_Width = 0, m_Height = 0;
    Microsoft::WRL::ComPtr<ID3D11ComputeShader> m_CS;
    Microsoft::WRL::ComPtr<ID3D11Buffer> m_CB;
    Microsoft::WRL::ComPtr<ID3D11SamplerState> m_Linear;

    // 跟補幀貼圖大小有關的東西都在這裡，換大小時整組換（resize）
    struct Frame {
        Microsoft::WRL::ComPtr<ID3D11Texture2D> tex;
        Microsoft::WRL::ComPtr<ID3D11RenderTargetView> rtv;
        Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> srv;
    };
    struct Output {
        Microsoft::WRL::ComPtr<ID3D11Texture2D> tex;
        Microsoft::WRL::ComPtr<ID3D11UnorderedAccessView> uav;
        Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> srv;
    };
    struct Images {
        Frame frame[2];  // 這一張／上一張，輪替
        Output out[2];   // §FRUC-SRV-3X：[1]＝三倍的第二張（t=2/3），只有三倍時才有
    };
    Images m_Img;
    int m_RenderIdx = 0;
    int m_LastIdx = 0;
    int m_FrameCount = 0;

    Microsoft::WRL::ComPtr<ID3D11Texture2D> m_FieldTex;
    Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> m_FieldSRV;
    int m_FieldW = 0, m_FieldH = 0;
    Microsoft::WRL::ComPtr<ID3D11Texture2D> m_ZeroFieldTex;  // §REVIEW-1224 P6-6：固定 1×1 零向量
    Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> m_ZeroFieldSRV;
    float m_CellPx = 16.0f;
    float m_CellPxY = 16.0f;
    bool m_WantTenBit = false;
    bool m_TenBit = false;
    std::vector<float> m_Pending;
    int m_PendingW = 0, m_PendingH = 0;
    bool m_PendingValid = false;
    bool m_LastHadVectors = false;
    int m_RepeatMode = 0;
    bool m_EffectiveTriple = false;
    int m_LastInterpCount = 0;
    SrvWarp::Rect m_VideoRect;

    static const int TS_RING = 4;
    Microsoft::WRL::ComPtr<ID3D11Query> m_TsDisjoint[TS_RING], m_TsBegin[TS_RING], m_TsEnd[TS_RING];
    bool m_TsPending[TS_RING] = {};
    int m_TsSlot = 0;
    double m_LastWarpMs = 0.0;

    // 跟 d3d11_srvfruc_warp.hlsl 的 SrvFrucCB 同順序、同位移（HLSL 的 float2／float4 不可跨 16 位元組邊界）
    struct alignas(16) CB {
        uint32_t size[2];
        uint32_t gridSize[2];
        float t;
        float sigma;
        float gridCell[2];  // §REVIEW-1203 #4：x、y 分開
        uint32_t mode;
        float gridOrigin[2];  // §FRUC-VIDEO-RECT
        uint32_t hasBars;
        float videoBounds[4];
    };
    static_assert(sizeof(CB) == 64, "SrvFrucCB layout must match d3d11_srvfruc_warp.hlsl");
    static_assert(offsetof(CB, gridOrigin) == 36 && offsetof(CB, videoBounds) == 48,
                  "SrvFrucCB layout must match d3d11_srvfruc_warp.hlsl");

    D3D11_TEXTURE2D_DESC imageDesc(uint32_t width, uint32_t height) const;
    bool createOutput(uint32_t width, uint32_t height, Output& out) const;
    bool createImages(uint32_t width, uint32_t height, bool secondOutput, Images& img) const;
    bool ensureField(int gw, int gh);
    static bool supportsTenBit(ID3D11Device* device);
};

#endif // _WIN32
