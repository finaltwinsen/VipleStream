// VipleStream 2.0 §VR-PLAYER-AHB — Quest 影片播放器走 AImageReader surface 時的純邏輯：
// 緩衝數預算、釋放與取得影像的時間戳配對、世代（serial）判定。
// 只用標準函式庫（不依賴 Android／FFmpeg），單元測試見 moonlight-qt/tests/player_ahb。
//
// 配對為什麼不能照時間戳對：releaseOutputBuffer 送進 surface 的影像，AImageReader 給的時間戳是
// 進佇列的時刻，不是這張畫面的 pts。所以這裡改用「一進一出」的 FIFO 配對：解碼執行緒是唯一釋放
// MediaCodec 緩衝、也唯一取得 AImage 的執行緒，釋放順序就是影像進佇列的順序，FIFO 第一個等待中
// 的一筆就是下一張影像的主人。逾時放棄的那張在 FIFO 裡留一筆「已放棄」標記，它晚到時照樣被
// 取出丟掉，不會讓後面的張錯位；seek 之後（序號變大）才到的舊世代影像也一樣丟掉。

#pragma once

#include <cstddef>
#include <cstdint>
#include <deque>
#include <optional>

namespace playerahb {

// ── 緩衝數預算 ──
// 同時活著的 AImage 有四個去處，maxImages 必須比它們的總和多至少一個，MediaCodec 才有緩衝可以寫：
//   幀佇列 m_Frames（kMaxFrames）＋解碼執行緒手上正在等進佇列的那張（1）
//   ＋XrVideo mailbox 裡等著畫的那張（1）＋影像 render thread 正在畫的那張（1）。
// 最後那個「多出來的 1」是生產者用的：解碼執行緒 release 緩衝的當下，MediaCodec 需要一個空的
// BufferQueue 緩衝才能把畫面寫進去，之後同一條執行緒才去把它取出來。
inline int maxImagesForQueue(int frameQueue)
{
    return frameQueue + 4;
}

// 還能不能再放一張進 surface（aliveImages ＝ 已取得但還沒刪掉的 AImage 數）
inline bool producerHasSlot(int aliveImages, int maxImages)
{
    return aliveImages < maxImages;
}

// ── 等待影像的上限 ──
// 第一個世代的第一張可以久一點（解碼器剛起來、表面剛建立時影像晚到幾百 ms 是常態）；之後每張都
// 有上限，逾時就丟掉這一張（標記放棄），不讓解碼執行緒無限等下去。呼叫端在自己的執行緒等，
// 不會卡住 UI；但無限等會讓 close() 的 join 等不到，所以上限一定要有（abort／換序號也會叫醒）。
constexpr int kFirstWaitMs = 1000;
constexpr int kWaitMs = 250;
// 連續逾時幾次就整條退回系統記憶體路徑（不再逐張丟）。影像逾時是本機解碼器／表面的問題，
// 不是網路抖動，給幾次機會之後換路是對的；這個數字跟解碼錯誤的 kMaxDecodeErrRun 同量級。
constexpr int kMaxTimeoutRun = 10;

inline int waitMsFor(bool firstInGeneration)
{
    return firstInGeneration ? kFirstWaitMs : kWaitMs;
}

// 逾時之後是否整條退回：第一張都拿不到就直接退（surface 那條路大概是開不對）；已經成功過的話，
// 要連續逾時夠多次才退，單張逾時只是丟一張。
inline bool shouldFallBack(int consecutiveTimeouts, bool gotFirstEver)
{
    return !gotFirstEver || consecutiveTimeouts >= kMaxTimeoutRun;
}

// ── 色彩空間閘門 ──
// AHB 那條的 YCbCr→RGB 由 Vulkan sampler 用 AHardwareBuffer 的建議模型／範圍轉，走的是驅動給的
// 那一組，不是 AVFrame 上的色彩中繼資料；系統記憶體那條則照 AVFrame 的中繼資料轉（再經
// fixupMappedFrame 只承認 MPEG limited）。中繼資料是 BT.709／BT.601／未標示時，兩條路的結果一致
// （這也是幾乎所有 SDR 影片的情況），所以只在這一圈開 AHB；BT.2020、RGB、ICTCP 等就留在系統
// 記憶體路徑，畫面跟以前一樣。數值是 libavutil/pixfmt.h 的 AVCOL_SPC_*，這裡直接比數字，
// 讓這份標頭不依賴 FFmpeg。
constexpr int kSpcRgb = 0;
constexpr int kSpcBt709 = 1;
constexpr int kSpcUnspecified = 2;
constexpr int kSpcBt470Bg = 4;
constexpr int kSpcSmpte170M = 5;  // BT.601（NTSC）

inline bool ahbColorOk(int colorSpace)
{
    return colorSpace == kSpcUnspecified || colorSpace == kSpcBt709 || colorSpace == kSpcBt470Bg ||
           colorSpace == kSpcSmpte170M;
}

// ── 配對 ──
constexpr int64_t kNoPts = INT64_MIN;  // AV_NOPTS_VALUE 的同義寫法（不依賴 FFmpeg 標頭）

struct Expectation {
    uint64_t id = 0;          // release 時給的流水號（同一張要對回來用；時間戳相同也分得清）
    int serial = 0;           // 釋放當下的世代序號；seek 之後變大，舊的就是過期的
    int64_t pts = kNoPts;
    int64_t bestEffort = kNoPts;
    int64_t duration = 0;
    int width = 0;            // 來源幀的尺寸（之後可能被 AImage 裁切矩形換掉）
    int height = 0;
    int colorRange = 0;       // AVCOL_RANGE_* 的數字
    int colorSpace = 0;       // AVCOL_SPC_* 的數字
    int colorPrimaries = 0;
    int colorTrc = 0;
    int sampleAspectNum = 1;
    int sampleAspectDen = 1;
    bool keyFrame = false;
    bool dropped = false;     // 等影像逾時、放棄了這一張；它晚到時要丟掉
};

// acquire() 取出的那一筆要怎麼處理
enum class AcquireAction {
    Deliver,          // 是目前世代、沒放棄過的那張：把影像配上它交出去
    DiscardDropped,   // 是已經放棄的那張（逾時後晚到）：刪掉影像
    DiscardStale,     // 是舊世代的（seek 已過）：刪掉影像，不可以再顯示
};

inline AcquireAction classify(const Expectation& e, int currentSerial)
{
    if (e.dropped) {
        return AcquireAction::DiscardDropped;
    }
    if (e.serial != currentSerial) {
        return AcquireAction::DiscardStale;
    }
    return AcquireAction::Deliver;
}

// FIFO 配對器：解碼執行緒專用（單一執行緒呼叫，不加鎖）。release 依序進隊、acquire 依序出隊，
// 所以「同一張」靠順序對，不靠時間戳。
class Pairing {
public:
    // 記下一張剛釋放進 surface 的畫面，回傳它的流水號（之後 drop／比對用）
    uint64_t release(const Expectation& e)
    {
        Expectation copy = e;
        copy.id = ++m_NextId;
        copy.dropped = false;
        m_Q.push_back(copy);
        return copy.id;
    }

    // 逾時放棄：把那一筆標起來留在隊裡（它的影像晚到時會被 acquire 取出丟掉，後面的才不會錯位）
    void drop(uint64_t id)
    {
        for (Expectation& e : m_Q) {
            if (e.id == id) {
                e.dropped = true;
                return;
            }
        }
    }

    // 取下一張影像的主人（隊首）。隊是空的回 nullopt：影像比預期多（例如 surface 上有更早的殘留），
    // 呼叫端把這張影像刪掉就好，不可以憑空配一張給它。
    std::optional<Expectation> acquire()
    {
        if (m_Q.empty()) {
            return std::nullopt;
        }
        Expectation front = m_Q.front();
        m_Q.pop_front();
        return front;
    }

    void reset()
    {
        m_Q.clear();
    }

    std::size_t pending() const
    {
        return m_Q.size();
    }
    bool empty() const
    {
        return m_Q.empty();
    }

private:
    std::deque<Expectation> m_Q;
    uint64_t m_NextId = 0;
};

}  // namespace playerahb
