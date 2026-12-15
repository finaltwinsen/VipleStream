/**
 * @file streaming/vr/vrdualpair.h
 * @brief §VR-DUAL-EYE：兩個解碼器的輸出依 pts 配成一對，右眼掛在左眼那張 AVFrame 上一起往後傳。
 *
 * 右眼用一筆 side data 掛著：av_frame_clone／av_frame_ref 會帶著它（加參照），左眼最後一份參照放掉時右眼才放掉，
 * 所以 Pacer、XrRenderer、XrVideo 的 mailbox 都不用改。認 side data 靠它的資料位址（vrDualTag），不看內容——
 * 位元流裡的 SEI 造不出這個位址。av_frame_copy_props 會複製內容而不是加參照，那一份就不再認得（等於沒有右眼），不會懸空。
 *
 * 只用 FFmpeg 的 AVFrame，不依賴 Qt／OpenXR，可以離線測試。這個標頭不可以用 AVERROR(EAGAIN)（見 ffmpeg.cpp 檔頭的說明）。
 */
#pragma once

extern "C" {
#include <libavutil/buffer.h>
#include <libavutil/frame.h>
}

#include <algorithm>
#include <cstdint>
#include <deque>
#include <string>
#include <vector>

namespace VrDualEye {

inline uint8_t* vrDualTag()
{
    static uint8_t s_Tag = 0;
    return &s_Tag;
}

inline void freeRight(void* opaque, uint8_t*)
{
    AVFrame* right = static_cast<AVFrame*>(opaque);
    av_frame_free(&right);
}

// 把 right 掛到 left 上。不管成不成功 right 都歸這裡（失敗就放掉，left 當作沒有右眼）
// §REVIEW-1215 R071：不修——「av_frame_ref／av_frame_clone 對 side data 是加參照」依賴連結到的 FFmpeg 版本。
// 版本若改成深拷貝，後果是右眼靜默不見（不懸空、不當掉）；要確認只能在換 FFmpeg 版本時跑一次雙卡場次，看右眼有沒有畫面
inline bool attachRight(AVFrame* left, AVFrame* right)
{
    AVBufferRef* buf = av_buffer_create(vrDualTag(), 1, freeRight, right, AV_BUFFER_FLAG_READONLY);
    if (buf == nullptr) {
        av_frame_free(&right);
        return false;
    }
    if (av_frame_new_side_data_from_buf(left, AV_FRAME_DATA_SEI_UNREGISTERED, buf) == nullptr) {
        av_buffer_unref(&buf);  // 失敗時 buf 仍是我們的；這裡會連 right 一起放掉
        return false;
    }
    return true;
}

// 掛在 left 上的右眼；沒有就回 nullptr（擁有者仍是 left）
inline const AVFrame* rightOf(const AVFrame* left)
{
    if (left == nullptr) {
        return nullptr;
    }
    for (int i = 0; i < left->nb_side_data; i++) {
        const AVFrameSideData* sd = left->side_data[i];
        if (sd != nullptr && sd->type == AV_FRAME_DATA_SEI_UNREGISTERED && sd->buf != nullptr && sd->data == vrDualTag()) {
            return static_cast<const AVFrame*>(av_buffer_get_opaque(sd->buf));
        }
    }
    return nullptr;
}

// 兩隻眼並排之後的寬度（沒有右眼就是這張自己的寬度）
inline int packedWidth(const AVFrame* left) { return rightOf(left) != nullptr ? left->width * 2 : left->width; }

// 10 秒視窗的統計（只在解碼執行緒用）
struct Stats {
    uint32_t pairs = 0;
    uint32_t leftOnly = 0;     // 左眼有、右眼沒有（丟掉）
    uint32_t rightOnly = 0;
    uint32_t badTrailer = 0;   // 切不開的幀
    uint32_t realigned = 0;    // 尾巴的長度對不上、改從位元流找到的
    uint32_t errors[2] = {};   // 送出或取出失敗（左、右）
    std::vector<uint32_t> decodeUs[2];  // 送出那隻眼 → 取到它的輸出

    void clear()
    {
        std::vector<uint32_t> keep[2] = {std::move(decodeUs[0]), std::move(decodeUs[1])};
        *this = Stats();
        for (int e = 0; e < 2; e++) {
            keep[e].clear();
            decodeUs[e] = std::move(keep[e]);
        }
    }
    void add(const Stats& o)  // 整場累計（不含時間）
    {
        pairs += o.pairs;
        leftOnly += o.leftOnly;
        rightOnly += o.rightOnly;
        badTrailer += o.badTrailer;
        realigned += o.realigned;
        errors[0] += o.errors[0];
        errors[1] += o.errors[1];
    }
    uint32_t pct(int eye, double p)  // 會重排 decodeUs
    {
        std::vector<uint32_t>& v = decodeUs[eye];
        if (v.empty()) {
            return 0;
        }
        const size_t i = (std::min)(v.size() - 1, static_cast<size_t>(p * static_cast<double>(v.size() - 1) + 0.5));
        std::nth_element(v.begin(), v.begin() + static_cast<std::ptrdiff_t>(i), v.end());
        return v[i];
    }
};

// 左右眼各自排隊，pts 相同的配成一對。兩邊的 pts 都是遞增的（送進去時的幀號），所以對不上時較舊的那張不會再有伴，直接丟掉。
// 只在解碼執行緒用
class PairQueue {
public:
    // 一邊一直沒有輸出時，另一邊最多留幾張（留著就佔住解碼器的輸出緩衝區，會把它也卡住）
    static constexpr size_t kMaxWaiting = 4;

    ~PairQueue() { clear(); }

    void push(int eye, AVFrame* f, Stats* st)
    {
        m_Q[eye].push_back(f);
        if (m_Q[eye].size() > kMaxWaiting) {
            dropFront(eye, st);
        }
    }

    // 取出一對；沒有就回 false。兩張都歸呼叫端
    bool pop(AVFrame** left, AVFrame** right, Stats* st)
    {
        while (!m_Q[0].empty() && !m_Q[1].empty()) {
            const int64_t l = m_Q[0].front()->pts;
            const int64_t r = m_Q[1].front()->pts;
            if (l == r || l == AV_NOPTS_VALUE || r == AV_NOPTS_VALUE) {  // 解碼器沒帶回 pts 就照順序配
                *left = m_Q[0].front();
                *right = m_Q[1].front();
                m_Q[0].pop_front();
                m_Q[1].pop_front();
                st->pairs++;
                return true;
            }
            dropFront(l < r ? 0 : 1, st);
        }
        return false;
    }

    void clear()
    {
        for (std::deque<AVFrame*>& q : m_Q) {
            for (AVFrame* f : q) {
                av_frame_free(&f);
            }
            q.clear();
        }
    }

private:
    void dropFront(int eye, Stats* st)
    {
        AVFrame* f = m_Q[eye].front();
        m_Q[eye].pop_front();
        av_frame_free(&f);
        (eye == 0 ? st->leftOnly : st->rightOnly)++;
    }

    std::deque<AVFrame*> m_Q[2];
};

}  // namespace VrDualEye
