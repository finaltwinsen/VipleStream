// SPDX-License-Identifier: GPL-3.0-only
// §DUAL-VERIFY（2026-12-17）：執行中核對「第二張卡畫的右眼對不對」的純邏輯（不依賴 Vulkan，單元測試直接引入）。
//
// 名詞：A＝第一張卡（平常只畫左眼）、B＝第二張卡（畫右眼）。核對時讓 A 也畫右眼，同一幀比：
//   L ＝ A 的左眼、RA ＝ A 的右眼、RB ＝ B 的右眼（頭盔看到的就是 L 與 RB）。
// 分眼正確時 RA 與 RB 完全相同。但「不一樣」不等於 B 錯：A 平常沒畫右眼，它那份可能缺東西（TAA 的歷史、自動曝光、
// 只畫過一次的右眼貼圖）。所以先等 A 追上；追不上才用 L 當裁判，看不一樣的那幾塊裡誰比較像左眼。
//
// 這個檔分四塊：縮圖比較（diff）、裁判（referee）、一次核對的狀態機（Probe）、什麼時候核對（Sched）。
// 門檻全部集中在最上面；都是先訂的保守值，實機的數字在 [VIPLE-DUAL-VERIFY] 那一行，之後照資料調。
#pragma once

#include "../common/viple_vr_ipc_proto.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <vector>
#ifdef __SSE2__
  #include <emmintrin.h>
#endif

namespace viple_dual_verify {

  using Outcome = viple_vr_ipc::VerifyOutcome;

  // ── 門檻 ────────────────────────────────────────────────────────────
  inline constexpr int kThumb = 256;  ///< 縮圖邊長
  inline constexpr int kBlock = 16;  ///< 一塊幾個縮圖像素
  inline constexpr int kGrid = kThumb / kBlock;  ///< 每邊幾塊
  inline constexpr int kBlocks = kGrid * kGrid;
  inline constexpr float kBlockDiff = 12.0f;  ///< 塊平均差（亮度、兩個色差取最大；0～255）超過就算不一樣
  inline constexpr int kBadPermille = 5;  ///< 不一樣的塊佔全部的千分比到這裡＝整張不一樣
  inline constexpr float kLumaDiff = 255.0f * 0.03f;  ///< 整張平均亮度差到這裡也算不一樣
  inline constexpr float kBlankMean = 6.0f, kBlankSpread = 3.0f;  ///< 平均亮度與各塊起伏都低於這裡＝沒有內容（全黑、載入中）
  // §DUAL-VERIFY-HARD（12-18 使用者：「只出現在右眼就是右眼算，為何要改回一張卡」）：內容不同（粒子、只畫在右眼的 HUD、少幾筆 draw）
  // 不是停分眼的理由；只有第二張卡的右眼「沒有內容」（全黑或整片單色）或「凍住」（第一張卡的右眼有東西在動、第二張卡的一塊都沒變）才是故障。
  // 凍住包含「第二張卡沒畫唯一會動的那個東西」：右眼看到靜止的世界、左眼看到動態，這不是「只有右眼才有的東西」。
  // 戴著頭盔時頭一定有微動，整張都會變；12-18 host 的模擬頭盔在 --vr-emulate 下轉頭沒有反映到畫面，只有對手在動。
  inline constexpr int kHardMinFrames = 20;  ///< 這一次核對至少比過這麼多幀，才判第二張卡空白／凍住
  inline constexpr int kHardPermille = 900;  ///< 比過的幀（凍住看的是第一張卡有動的幀）至少這個千分比都是那樣
  inline constexpr int kMovedBlocks = 2;  ///< 第一張卡的右眼和這次核對的第一幀比，至少這麼多塊變了＝有東西在動（遠處的對手只佔兩三塊；
                                          ///< 待機動作很慢，和上一幀比常常不到門檻）。
                                          ///< 不怕雜訊：正常的第二張卡畫一樣的東西，也會跟著變，「一塊都沒變」只有凍住才會發生
  inline constexpr int kMovedDelta = 3;  ///< 一塊的平均亮度變這麼多才算變了

  inline constexpr int kSameStreak = 3;  ///< 連續幾幀一樣就結束
  inline constexpr int kWindow = 30;  ///< 看差異有沒有縮小的視窗（比過的幀）
  inline constexpr float kShrink = 0.85f;  ///< 這個視窗的差異低於上個視窗的這個比例＝還在縮小
  inline constexpr int kFlatWindows = 2;  ///< 連續幾個視窗沒縮小＝停在高檔，可以判定
  inline constexpr int kMaxFrames = 240;  ///< 最多比幾幀
  inline constexpr int kArmFrames = 120;  ///< 打開之後這麼多幀還沒有一幀比得成＝這時候核對不了
  inline constexpr int kGapFrames = 120;  ///< 比到一半，連續這麼多幀比不成＝中止

  inline constexpr int kShiftMax = 72;  ///< 左右眼的水平位移最多找多遠（縮圖像素；非對稱視角＋近物視差）
  inline constexpr int kNearMax = 40;  ///< 近物的視差比同一個位置的背景最多再多這麼多（約 25 公分的距離）。左眼右緣這麼寬的範圍不拿來投票
  inline constexpr float kMatch = 10.0f;  ///< 平均差在這裡以內才算「另一眼找得到」
  inline constexpr float kMargin = 6.0f;  ///< 兩張卡的分數要差這麼多才投票
  inline constexpr int kPatchStep = 4;  ///< 左眼的小塊每隔幾個像素取一個
  inline constexpr int kPatchMax = 1000;  ///< 小塊超過這麼多就改成隔一倍（一票抵四票），裁判的時間才有上限
  inline constexpr int kVoteMin = 16;  ///< 一幀裡勝方至少幾票（左眼小塊；16 票＝一塊的面積）
  inline constexpr int kVoteRatio = 3;  ///< 勝方至少是敗方的幾倍
  inline constexpr int kVotePermille = 100;  ///< 勝方的票換算成面積，至少佔不一樣的塊這個千分比
  inline constexpr int kOrphanPercent = 200;  ///< 勝方的票至少是「左眼有、兩張卡的右眼都沒有」的這個百分比
  inline constexpr int kCleanPermille = 50;  ///< 右側沒有孤兒或反對票遮蔽的乾淨票換算面積，至少佔不一樣的塊這個千分比即可獨立成立
  inline constexpr float kGainLo = 0.80f, kGainHi = 1.25f;  ///< 整體亮度倍率在這個範圍內、差異用一條亮度曲線就對得起來：當成曝光還沒對齊，不判
  inline constexpr float kTouched = 2.0f;  ///< 亮度差到這裡的塊算「有動到」；曝光差一點是整張都動到，缺一塊東西只動到那一塊
  inline constexpr int kTouchedPermille = 250;  ///< 有動到的塊至少佔這個千分比才考慮是曝光
  inline constexpr float kDarkMean = 24.0f, kDarkLift = 4.0f;  ///< 三張裡最亮的平均亮度不到 kDarkMean：一起放大到那裡（最多 kDarkLift 倍）再比，暗場景的門檻才不會太鬆
  inline constexpr int kRefereeEvery = 4;  ///< 每幾幀不一樣的請一次裁判（裁判比較花 CPU）
  inline constexpr int kRefereeMin = 6;  ///< 判定至少要幾次裁判有結論
  inline constexpr int kRefereePermille = 750;  ///< 有結論的裡面同一邊至少佔這個千分比；有結論的也至少要佔全部的一半

  inline constexpr uint64_t kSec = 1000000000ull;
  inline constexpr uint64_t kStartNs = 8 * kSec;  ///< 開始有內容之後多久核對第一次
  inline constexpr uint64_t kRetryNs = 5 * kSec;  ///< 第一輪判 B 畫錯之後多久核對第二輪
  inline constexpr uint64_t kPeriodNs = 180 * kSec, kPeriodMaxNs = 600 * kSec;  ///< 定期核對的間隔
  inline constexpr uint64_t kSceneGapNs = 30 * kSec;  ///< 換場景觸發：離上一次核對至少這麼久
  inline constexpr uint64_t kReqGapNs = 10 * kSec;  ///< server 要求：離上一次核對至少這麼久（不到就排隊）
  inline constexpr uint64_t kHaltReqGapNs = 300 * kSec;  ///< 停止定期核對之後，server 要求至少隔這麼久
  inline constexpr int kWrongRounds = 2;  ///< 連續幾輪判 B 畫錯才確定
  /// 第一輪判 B 畫錯、複核那一輪卻分不出是哪張卡（差異還在，只是那幾幀的證據不夠）時再複核幾次。
  /// 2026-12-20 注入測試：第一輪 14/15 幀判 B、5 秒後複核 0/15，差異的塊數一樣（97 與 96 / 256），以前就此停止、整場不再核對
  inline constexpr int kUnsureRetries = 2;
  inline constexpr int kPassGrow = 3;  ///< 連續通過幾次就把定期間隔加倍
  inline constexpr int kSlowConverge = 20;  ///< 要這麼多幀才追得上的遊戲（TAA）：定期間隔直接拉到上限
  inline constexpr int kMaxNotPossible = 2;  ///< 連續幾次核對不了就不再自己試
  inline constexpr double kSlowRatio = 1.20;  ///< 核對期間的平均幀間隔是平常的幾倍算「感覺得到」
  inline constexpr int kSlowRounds = 2;  ///< 連續幾次感覺得到就不再做定期核對
  inline constexpr int kSceneSamples = 5;  ///< 每幀 draw 數連續幾個取樣（約 1 秒一個）穩定才算換好場景

  // ── 縮圖 ────────────────────────────────────────────────────────────
  struct Planes {
    std::vector<uint8_t> y, cb, cr;
  };

  /// 32 位元的縮圖（kThumb×kThumb、緊密排列）拆成亮度與色差。bgra＝第 0 個位元組是藍
  inline void to_planes(const uint8_t *px, bool bgra, Planes &out) {
    const size_t n = (size_t) kThumb * kThumb;
    out.y.resize(n), out.cb.resize(n), out.cr.resize(n);
    for (size_t i = 0; i < n; i++) {
      const int r = px[i * 4 + (bgra ? 2 : 0)], gr = px[i * 4 + 1], b = px[i * 4 + (bgra ? 0 : 2)];
      const int y = (54 * r + 183 * gr + 19 * b) >> 8;
      out.y[i] = (uint8_t) y;
      out.cb[i] = (uint8_t) std::clamp((b - y) / 2 + 128, 0, 255);
      out.cr[i] = (uint8_t) std::clamp((r - y) / 2 + 128, 0, 255);
    }
  }

  inline float block_mean(const std::vector<uint8_t> &p, int bx, int by) {
    uint32_t s = 0;
    for (int y = by * kBlock; y < (by + 1) * kBlock; y++)
      for (int x = bx * kBlock; x < (bx + 1) * kBlock; x++) s += p[(size_t) y * kThumb + x];
    return (float) s / (kBlock * kBlock);
  }

  inline float mean_of(const std::vector<uint8_t> &p) {
    uint64_t s = 0;
    for (uint8_t v : p) s += v;
    return p.empty() ? 0.f : (float) s / (float) p.size();
  }

  /// 沒有內容：整張幾乎全黑、而且各塊之間沒有起伏（暗場景裡有一盞燈就不算）
  /// 各塊平均亮度幾乎一樣＝整片單色（不管多亮）
  inline bool flat(const Planes &p) {
    float lo = 255.f, hi = 0.f;
    for (int by = 0; by < kGrid; by++)
      for (int bx = 0; bx < kGrid; bx++) {
        const float m = block_mean(p.y, bx, by);
        lo = std::min(lo, m), hi = std::max(hi, m);
      }
    return hi - lo < kBlankSpread;
  }

  using BlockSig = std::array<uint8_t, kBlocks>;
  /// 各塊的平均亮度（凍住的判斷：同一張卡連續兩幀比）
  inline BlockSig block_sig(const Planes &p) {
    BlockSig s {};
    for (int by = 0; by < kGrid; by++)
      for (int bx = 0; bx < kGrid; bx++) s[(size_t) by * kGrid + bx] = (uint8_t) std::lround(block_mean(p.y, bx, by));
    return s;
  }

  inline bool blank(const Planes &p) {
    float lo = 255.f, hi = 0.f;
    for (int by = 0; by < kGrid; by++)
      for (int bx = 0; bx < kGrid; bx++) {
        const float m = block_mean(p.y, bx, by);
        lo = std::min(lo, m), hi = std::max(hi, m);
      }
    return mean_of(p.y) < kBlankMean && hi - lo < kBlankSpread;
  }

  struct Diff {
    bool different = false;
    float worst = 0;  ///< 最不一樣那一塊的平均差
    int bad = 0;  ///< 不一樣的塊數
    float energy = 0;  ///< 各塊平均差的平均（看有沒有在縮小用）
    float mean_a = 0, mean_b = 0;  ///< 整張平均亮度
    std::array<bool, kBlocks> mask {};

    int permille() const { return (bad * 1000 + kBlocks - 1) / kBlocks; }
  };

  inline float block_absdiff(const std::vector<uint8_t> &a, const std::vector<uint8_t> &b, int bx, int by) {
    uint32_t s = 0;
    for (int y = by * kBlock; y < (by + 1) * kBlock; y++)
      for (int x = bx * kBlock; x < (bx + 1) * kBlock; x++) {
        const size_t i = (size_t) y * kThumb + x;
        s += (uint32_t) std::abs((int) a[i] - (int) b[i]);
      }
    return (float) s / (kBlock * kBlock);
  }

  inline Diff diff(const Planes &a, const Planes &b) {
    Diff d;
    float sum = 0;
    for (int by = 0; by < kGrid; by++)
      for (int bx = 0; bx < kGrid; bx++) {
        const float v = std::max({block_absdiff(a.y, b.y, bx, by), block_absdiff(a.cb, b.cb, bx, by), block_absdiff(a.cr, b.cr, bx, by)});
        sum += v;
        d.worst = std::max(d.worst, v);
        if (v > kBlockDiff) d.bad++, d.mask[(size_t) by * kGrid + bx] = true;
      }
    d.energy = sum / kBlocks;
    d.mean_a = mean_of(a.y), d.mean_b = mean_of(b.y);
    d.different = d.bad * 1000 >= kBadPermille * kBlocks || std::fabs(d.mean_a - d.mean_b) > kLumaDiff;
    return d;
  }

  /// 暗場景：三張用同一個倍率放大，門檻才跟得上（不放大的話平均亮度 6 的場景右眼全黑也只差 6，會當成一樣）
  inline void lift_dark(Planes &l, Planes &ra, Planes &rb) {
    const float m = std::max({mean_of(l.y), mean_of(ra.y), mean_of(rb.y)});
    if (m <= 0.f || m >= kDarkMean) return;
    const float k = std::min(kDarkMean / m, kDarkLift);
    for (Planes *p : {&l, &ra, &rb}) {
      for (auto &y : p->y) y = (uint8_t) std::min((int) std::lround((float) y * k), 255);
      for (auto *q : {&p->cb, &p->cr})
        for (auto &c : *q) c = (uint8_t) std::clamp((int) std::lround(((float) c - 128.f) * k + 128.f), 0, 255);
    }
  }

  // ── 裁判：不一樣的那幾塊，誰比較像左眼 ──────────────────────────────
  // 只認一種證據：「左眼的一小塊，在這張卡的右眼找得到、在另一張卡的右眼哪裡都找不到」（反過來也看：右眼不一樣的塊在左眼找不找得到）。
  // 一律在全部位移範圍裡找，不先量背景的位移：近物的位移在背景的範圍外，重複圖案（磁磚）量出來的位移是錯的，兩種都會讓判定整個反過來。
  // 兩邊都找得到（空牆、重複圖案、只是換了位置）就不算票。
  //
  // 一個陷阱是遮擋：某個近物只有 B 畫了（A 缺），它旁邊一條背景在左眼看得到、在 B 的右眼被它擋住、在 A 的右眼露出來——這條會投「B 錯」。
  // 這時左眼一定也有那個近物，所以：(1) 近物在 B 找得到：兩邊都有票，不判。(2) 近物兩眼看到的樣子差太多、在 B 也對不上：它是「左眼有、
  // 兩張卡都沒有」的孤兒，孤兒比票多就不判。(3) 近物在左眼已經出了右緣：靠右緣的票不算。
  //
  // 左眼當裁判有兩件事先天分不出來，會判成 B 錯，所以內容不同不停分眼（viple_vr_ipc::kVerifyContentActs＝false）：
  //   ・只有右眼才有的東西（單眼瞄準鏡、右眼專用 HUD）而 A 那份缺了；
  //   ・兩張卡各自模擬的粒子：左眼與 A 的右眼出自同一份模擬，一定互相像。這時左右眼確實不一致，但多半不值得停分眼。
  struct Verdict {
    int side = 0;  ///< +1＝A 的右眼明顯比較像左眼（B 畫錯）、-1＝B 的比較像（A 缺東西）、0＝分不出來
    int votes_a = 0, votes_b = 0;  ///< 左眼的小塊只在 A／只在 B 的右眼找得到（16 票＝一塊的面積）
    int back_a = 0, back_b = 0;  ///< 不一樣的塊只有 A／只有 B 那份在左眼找得到
    int orphans = 0;  ///< 左眼有、兩張卡的右眼都沒有（落在勝方投票右側遮擋範圍內的才算）
    int clean = 0;  ///< 勝方投票中右側 kNearMax 內沒有孤兒或反對票的乾淨票數
    int looked = 0;  ///< 不一樣的塊數（對齊亮度之後）
    float gain = 1.f;  ///< RB 相對 RA 的整體亮度倍率
    bool gain_only = false;  ///< 差異只是整體亮度（曝光沒對齊）：一律分不出來
  };

  namespace detail {
    inline constexpr float kFindCap = kMatch + kMargin;  ///< 差到這裡就不必再分多差
    inline constexpr float kFindGood = 2.5f;  ///< 像到這裡就算找到了

    struct Spot {
      int dx = 0, dy = 0;
    };

    inline constexpr uint32_t kSadN = kBlock * kBlock / 2;  ///< 一塊比幾個像素（隔列取）

    /// p 在 (x,y) 起的一塊，和 q 在 (x+dx,y+dy) 起的一塊差多少（每個像素取亮度與色差最大的，加總）；超過 limit 就不用算完。
    /// 找不到的小塊要把整段範圍比完，裁判的時間幾乎都在這裡
    inline uint32_t sad(const Planes &p, int x, int y, const Planes &q, Spot o, uint32_t limit) {
      uint32_t s = 0;
      for (int j = 0; j < kBlock && s < limit; j += 2) {
        const size_t a = (size_t) (y + j) * kThumb + x, b = (size_t) (y + o.dy + j) * kThumb + x + o.dx;
#ifdef __SSE2__
        static_assert(kBlock == 16);
        auto d = [&](const std::vector<uint8_t> &u, const std::vector<uint8_t> &v) {
          const __m128i m = _mm_loadu_si128((const __m128i *) (u.data() + a)), n = _mm_loadu_si128((const __m128i *) (v.data() + b));
          return _mm_or_si128(_mm_subs_epu8(m, n), _mm_subs_epu8(n, m));
        };
        const __m128i t = _mm_sad_epu8(_mm_max_epu8(d(p.y, q.y), _mm_max_epu8(d(p.cb, q.cb), d(p.cr, q.cr))), _mm_setzero_si128());
        s += (uint32_t) _mm_cvtsi128_si32(t) + (uint32_t) _mm_cvtsi128_si32(_mm_srli_si128(t, 8));
#else
        for (size_t i = 0; i < (size_t) kBlock; i++)
          s += (uint32_t) std::max({std::abs((int) p.y[a + i] - (int) q.y[b + i]), std::abs((int) p.cb[a + i] - (int) q.cb[b + i]), std::abs((int) p.cr[a + i] - (int) q.cr[b + i])});
#endif
      }
      return s;
    }

    /// p 的這一塊在 q 的左右 ±kShiftMax、上下 ±3（內八的鏡片）裡最像的地方差多少，最多算到 kFindCap。
    /// at：先試這個位置（隔壁那一塊找到的地方，多半就是），回找到的位置。已經夠像（kFindGood）就不再找更像的
    inline float find(const Planes &p, int x, int y, const Planes &q, Spot &at) {
      constexpr uint32_t n = kSadN, good = (uint32_t) (kFindGood * n);
      uint32_t best = (uint32_t) (kFindCap * n);
      auto in = [&](Spot o) { return x + o.dx >= 0 && x + o.dx + kBlock <= kThumb && y + o.dy >= 0 && y + o.dy + kBlock <= kThumb; };
      const Spot hint = at;
      if (in(hint)) best = std::min(best, sad(p, x, y, q, hint, best));
      for (int dy : {0, -3, 3})
        for (int dx = -kShiftMax; dx <= kShiftMax && best > good; dx++) {
          if (!in({dx, dy})) continue;
          if (const uint32_t s = sad(p, x, y, q, {dx, dy}, best); s < best) best = s, at = {dx, dy};
        }
      return (float) best / n;
    }

    /// p 的這一塊：在 a、b 兩張裡各找一次。回 +1＝只有 a 找得到、-1＝只有 b、0＝兩邊都有、2＝兩邊都沒有；at＝找到的位置
    inline int which(const Planes &p, int x, int y, const Planes &a, const Planes &b, Spot (&hint)[2], Spot &at) {
      const float sa = find(p, x, y, a, hint[0]);
      Spot same = hint[0];
      // 大部分的小塊在兩張裡是同一個地方：先看那裡，夠像就不用整段找
      if (sa <= kMatch && (float) sad(p, x, y, b, same, UINT32_MAX) / kSadN < sa + kMargin) return 0;
      const float sb = find(p, x, y, b, hint[1]);
      if (std::min(sa, sb) > kMatch) return 2;
      if (std::fabs(sa - sb) < kMargin) return 0;
      at = hint[sb < sa];
      return sa < sb ? 1 : -1;
    }

    inline std::array<int, 3> rgb(const Planes &p, size_t i) {
      const int y = p.y[i], b = std::clamp(y + 2 * (p.cb[i] - 128), 0, 255), r = std::clamp(y + 2 * (p.cr[i] - 128), 0, 255);
      return {r, std::clamp((256 * y - 54 * r - 19 * b) / 183, 0, 255), b};
    }

    /// 兩張卡各塊的平均亮度倍率中位數：局部缺塊不會像整張平均那樣把整體曝光差拉偏或偽裝成曝光差
    inline float median_gain(const Planes &ra, const Planes &rb) {
      std::array<float, kBlocks> gs {};
      int n = 0;
      for (int by = 0; by < kGrid; by++)
        for (int bx = 0; bx < kGrid; bx++) {
          const float ma = block_mean(ra.y, bx, by), mb = block_mean(rb.y, bx, by);
          if (ma >= 8.f && mb >= 1.f) gs[(size_t) n++] = mb / ma;
        }
      if (n * 1000 < kTouchedPermille * kBlocks) return 1.f;
      std::nth_element(gs.begin(), gs.begin() + (long) (n / 2), gs.begin() + (long) n);
      return gs[(size_t) (n / 2)];
    }

    /// RA → RB 的亮度曲線（三個顏色共用、只會往上走）。曝光的倍率乘在色調曲線與 sRGB 之前，亮部與暗部的倍率不同，
    /// 單一個倍率對不齊；一條單調的曲線可以。gain 為塊中位數倍率，用來排除缺塊造成的大幅離群像素
    inline std::array<uint8_t, 256> tone_curve(const Planes &ra, const Planes &rb, float gain) {
      struct Knot {
        double x = 0, y = 0, n = 0;
      };
      // 容許線性倍率與色調曲線造成的亮暗差異，但排除與整體曝光方向相反或跳太大的缺塊像素
      const double lo_mul = gain < 1.f ? std::min(0.75, std::max(0.50, 1.0 - 1.8 * (1.0 - (double) gain))) : 1.0;
      const double hi_mul = gain > 1.f ? std::max(1.25, 1.0 + 1.8 * ((double) gain - 1.0)) : 1.0;
      std::array<Knot, 32> bin {};
      for (size_t i = 0; i < ra.y.size(); i += 2) {
        const auto a = rgb(ra, i), b = rgb(rb, i);
        bool keep = true;
        for (int c = 0; c < 3; c++) {
          const double av = (double) a[(size_t) c], bv = (double) b[(size_t) c];
          if (bv < av * lo_mul - 8.0 || bv > av * hi_mul + 8.0) {
            keep = false;
            break;
          }
        }
        if (!keep) continue;
        for (int c = 0; c < 3; c++) {
          Knot &k = bin[(size_t) a[(size_t) c] / 8];
          k.x += a[(size_t) c], k.y += b[(size_t) c], k.n++;
        }
      }
      std::vector<Knot> up;  // 相鄰的往回合併到單調為止
      for (Knot k : bin) {
        if (k.n < 16) continue;
        while (!up.empty() && up.back().y / up.back().n > k.y / k.n) k.x += up.back().x, k.y += up.back().y, k.n += up.back().n, up.pop_back();
        up.push_back(k);
      }
      std::array<uint8_t, 256> t {};
      if (up.empty()) {  // 沒有可用樣本時回傳恆等曲線，避免把整張壓黑
        for (int v = 0; v < 256; v++) t[(size_t) v] = (uint8_t) v;
        return t;
      }
      size_t at = 0;
      for (int v = 0; v < 256; v++) {
        while (at < up.size() && up[at].x / up[at].n < v) at++;
        const double x0 = at ? up[at - 1].x / up[at - 1].n : 0.0, y0 = at ? up[at - 1].y / up[at - 1].n : 0.0;
        const double x1 = at < up.size() ? up[at].x / up[at].n : 255.0, y1 = at < up.size() ? up[at].y / up[at].n : std::max(y0, 255.0);
        // 兩端外面沒有資料：照最近那一點的倍率
        double y = x1 > x0 ? y0 + (y1 - y0) * (v - x0) / (x1 - x0) : y0;
        if (at == up.size() && x0 > 0) y = y0 * v / x0;
        t[(size_t) v] = (uint8_t) std::clamp((int) std::lround(y), 0, 255);
      }
      return t;
    }

    inline Planes toned(const Planes &p, const std::array<uint8_t, 256> &t) {
      std::vector<uint8_t> px(p.y.size() * 4);
      for (size_t i = 0; i < p.y.size(); i++) {
        const auto c = rgb(p, i);
        for (size_t k = 0; k < 3; k++) px[i * 4 + k] = t[(size_t) c[k]];
      }
      Planes o;
      to_planes(px.data(), false, o);
      return o;
    }
  }  // namespace detail

  inline Verdict referee(const Planes &l0, const Planes &ra0, const Planes &rb, const Diff &d0) {
    Verdict v;
    const Planes *l = &l0, *ra = &ra0;
    const Diff *d = &d0;
    Planes lt, rt;
    Diff dt;
    v.looked = d0.bad;
    if (d0.mean_a > 1.f && d0.mean_b > 1.f) v.gain = d0.mean_b / d0.mean_a;
    // 整張亮度差一點：兩張卡的自動曝光還沒走到同一點，或曝光只看得到自己那一半。左眼和 A 同一個曝光，照比一定是 A 贏，
    // 所以差得不多時不判；另外真的有東西不一樣的，先把左眼與 A 對齊到 B 的亮度再比。差很多（ACC 那種 0.54 倍）照一般的比法。
    // 用各塊倍率的中位數決定要不要對齊，避免大面積缺塊把整張平均拉偏
    const float med_gain = detail::median_gain(ra0, rb);
    if (std::fabs(med_gain - 1.f) >= 0.015f && med_gain >= kGainLo && med_gain <= kGainHi) {
      int touched = 0;
      for (int by = 0; by < kGrid; by++)
        for (int bx = 0; bx < kGrid; bx++) touched += block_absdiff(ra0.y, rb.y, bx, by) >= kTouched;
      if (touched * 1000 >= kTouchedPermille * kBlocks) {
        const auto t = detail::tone_curve(ra0, rb, med_gain);
        rt = detail::toned(ra0, t);
        dt = diff(rt, rb);
        if (dt.bad * 1000 < kBadPermille * kBlocks) return v.gain_only = true, v.looked = dt.bad, v;
        int kept = 0;
        float before = 0.f, after = 0.f;
        for (int by = 0; by < kGrid; by++)
          for (int bx = 0; bx < kGrid; bx++) {
            if (dt.mask[(size_t) by * kGrid + bx]) continue;
            kept++;
            before += block_absdiff(ra0.y, rb.y, bx, by);
            after += block_absdiff(rt.y, rb.y, bx, by);
          }
        // 小幅度曝光差（約 1.1 倍）常讓相同塊落在 kBlockDiff 以下，dt.bad 未必減半；只要沒變差且相同區域的亮度差減半就採用曲線
        const bool aligned = dt.bad <= d0.bad + 4 && kept * 1000 >= kTouchedPermille * kBlocks &&
                             before >= kTouched * (float) kept && after * 2.f <= before;
        if (dt.bad * 2 <= d0.bad || aligned) lt = detail::toned(l0, t), l = &lt, ra = &rt, d = &dt, v.looked = dt.bad;
      }
    }
    auto bad_at = [&](int x0, int x1, int y0, int y1) {  // 這個範圍（縮圖像素，含頭不含尾）碰不碰得到不一樣的塊
      for (int by = std::max(0, y0) / kBlock; by < kGrid && by * kBlock < y1; by++)
        for (int bx = std::max(0, x0) / kBlock; bx < kGrid && bx * kBlock < x1; bx++)
          if (d->mask[(size_t) by * kGrid + bx]) return true;
      return false;
    };
    // 左眼的右緣：比背景近的東西在左眼可能已經出了畫面，「找不到」不代表沒有。這裡的票不能拿來贏，但照樣算反對票
    constexpr int edge = kThumb - kBlock - kNearMax;

    // 左眼不一樣的地方附近的小塊 → 兩張卡的右眼
    struct Patch {
      int x, y;
    };
    std::vector<Patch> ps, orphan;
    int step = kPatchStep;
    for (;; step *= 2) {
      ps.clear();
      for (int y = 0; y + kBlock <= kThumb; y += step)
        for (int x = 0; x + kBlock <= kThumb; x += step)
          if (bad_at(x - kShiftMax, x + kShiftMax + kBlock, y - 3, y + kBlock + 3)) ps.push_back({x, y});
      if ((int) ps.size() <= kPatchMax) break;
    }
    const int weight = (step / kPatchStep) * (step / kPatchStep);
    std::vector<Patch> votes[2], all_votes[2];  // votes＝不在右緣的票；all_votes＝含右緣的全部票（拿來判遮擋與反對）
    int all[2] {}, back_all[2] {};
    detail::Spot hint[2], at;
    for (const Patch &p : ps) {
      const int w = detail::which(*l, p.x, p.y, *ra, rb, hint, at);
      if (w == 2) orphan.push_back(p);
      else if (w) {
        all[w < 0] += weight;
        all_votes[w < 0].push_back(p);
        if (p.x <= edge) votes[w < 0].push_back(p);
      }
    }
    v.votes_a = (int) votes[0].size() * weight, v.votes_b = (int) votes[1].size() * weight;

    // 右眼不一樣的塊 → 左眼
    detail::Spot back[2];
    for (int by = 0; by < kGrid; by++)
      for (int bx = 0; bx < kGrid; bx++) {
        if (!d->mask[(size_t) by * kGrid + bx]) continue;
        const int x = bx * kBlock, y = by * kBlock;
        const float sa = detail::find(*ra, x, y, *l, back[0]), sb = detail::find(rb, x, y, *l, back[1]);
        if (std::min(sa, sb) > kMatch || std::fabs(sa - sb) < kMargin) continue;
        back_all[sb < sa]++;
        if (x + back[sb < sa].dx <= edge) (sa < sb ? v.back_a : v.back_b)++;
      }

    for (int w = 0; w < 2; w++) {
      const int mine = w ? v.votes_b : v.votes_a, theirs = all[!w], back = w ? v.back_b : v.back_a, against = back_all[!w];
      if (mine < kVoteMin || mine < kVoteRatio * theirs || mine * 1000 < kVotePermille * 16 * v.looked) continue;
      if (back < kVoteRatio * against && mine < kVoteRatio * against * 16) continue;  // 反過來看的結論相反：要壓得過它
      // 只有落在勝方投票右側 kNearMax 內的孤兒或反對票才可能在右眼遮擋該背景；沒有這類遮蔽的乾淨票不可能是遮擋假象
      constexpr int kOccX = kNearMax + kBlock / 2;
      constexpr int kOccY = kBlock / 2;
      auto shadows = [](const Patch &q, const Patch &o) {
        return std::abs(o.y - q.y) <= kOccY && o.x > q.x && o.x <= q.x + kOccX;
      };
      int clean = 0, clean_theirs = 0;
      for (const Patch &q : votes[w]) {
        bool hit = false;
        for (const Patch &o : orphan)
          if (shadows(q, o)) { hit = true; break; }
        if (!hit)
          for (const Patch &o : all_votes[!w])
            if (shadows(q, o)) { hit = true; break; }
        if (!hit) clean += weight;
      }
      for (const Patch &q : all_votes[!w]) {
        bool hit = false;
        for (const Patch &o : orphan)
          if (shadows(q, o)) { hit = true; break; }
        if (!hit)
          for (const Patch &o : all_votes[w])
            if (shadows(q, o)) { hit = true; break; }
        if (!hit) clean_theirs += weight;
      }
      v.clean = clean;
      v.orphans = 0;
      for (const Patch &o : orphan)
        for (const Patch &q : votes[w])
          if (shadows(q, o)) {
            v.orphans += weight;
            break;
          }
      const bool clean_ok = clean >= kVoteMin && clean >= kVoteRatio * clean_theirs &&
                            clean * 1000 >= kCleanPermille * 16 * v.looked;
      if (clean_ok || mine * 100 >= kOrphanPercent * v.orphans) v.side = w ? -1 : 1;
      return v;
    }
    return v;
  }

  // ── 一次核對 ────────────────────────────────────────────────────────
  /// 一幀的比較結果（背景執行緒算好）
  struct FrameResult {
    uint64_t probe = 0;  ///< 哪一次核對的（上一次核對晚到的結果不可以算進這一次）
    bool ok = false;  ///< 兩張卡的縮圖都拿到了
    bool blank = false;  ///< 三張都沒有內容
    bool b_empty = false;  ///< §DUAL-VERIFY-HARD：第二張卡的右眼整片單色，第一張卡的有內容
    BlockSig sig_a {}, sig_b {};  ///< 兩張卡右眼各塊的平均亮度（調亮度之前）
    Diff d;
    bool refereed = false;
    Verdict v;
  };

  /// 比一幀（三張會就地調整亮度）。n_diff＝這一次核對到現在幾幀不一樣（裁判每 kRefereeEvery 幀請一次）
  inline FrameResult compare(Planes &l, Planes &ra, Planes &rb, uint32_t &n_diff) {
    FrameResult r;
    r.ok = true;
    r.blank = blank(l) && blank(ra) && blank(rb);
    if (r.blank) return r;
    r.b_empty = flat(rb) && !flat(ra);
    r.sig_a = block_sig(ra), r.sig_b = block_sig(rb);
    lift_dark(l, ra, rb);
    r.d = diff(ra, rb);
    if (r.d.different && n_diff++ % kRefereeEvery == 0) r.refereed = true, r.v = referee(l, ra, rb, r.d);
    return r;
  }

  class Probe {
   public:
    /// watch_frozen：上一輪懷疑第二張卡凍住（第二輪確認）。第二張卡一直跟第一幀一樣時不可以提早判 Same／Converged，
    /// 要等第一張卡有東西動了才看得出來（不然場景大多不動時，前 3 幀就會判一樣而結束，凍住永遠確認不了）
    void start(bool watch_frozen = false) {
      *this = Probe {};
      watch_frozen_ = watch_frozen;
    }

    /// 遊戲交出一幀（不管比不比得成）。captured＝這一幀有擷取給頭盔（連線中斷、擷取重建時沒有）。回 true＝這一次結束了
    bool tick(bool captured = true) {
      if (done_) return true;
      frames_++;
      if (!captured) {  // 沒有擷取就沒有東西可比，不是這款遊戲的問題：不算進下面的上限，太久就先放掉、之後再做
        if (++lost_ < kGapFrames) return false;
        interrupted_ = true;
        return finish(Outcome::NotPossible);
      }
      lost_ = 0;
      gap_++;
      if (!compared_ && gap_ >= kArmFrames) return finish(Outcome::NotPossible);
      if (compared_ && gap_ >= kGapFrames) return finish(Outcome::NotPossible);
      return false;
    }

    /// 一幀比較的結果。回 true＝這一次結束了
    bool add(const FrameResult &r) {
      if (done_) return true;
      if (!r.ok || r.blank) return false;  // 沒拿到、或整張全黑：不算（都比不成時 tick() 會收掉）
      gap_ = 0;
      compared_++;
      last_ = r.d;
      if (r.b_empty) b_empty_++;
      bool stuck = false;  // 第一張卡離這次核對的第一幀已經有東西在動、第二張卡跟它的第一幀一塊都沒差
      if (has_sig_) {  // 第一張卡的右眼有東西在動：第二張卡的也該跟著動，一塊都沒變＝凍住
        int moved = 0, closer = 0;
        bool b_same = true;
        for (int k = 0; k < kBlocks; k++) {
          if (std::abs((int) r.sig_a[k] - (int) first_a_[k]) >= kMovedDelta) {
            moved++;
            // 往第二張卡那份靠近：第一張卡剛開始畫右眼、TAA 的歷史還在收斂（第二張卡在靜止場景裡本來就不變），不是凍住
            if (std::abs((int) r.sig_a[k] - (int) r.sig_b[k]) < std::abs((int) first_a_[k] - (int) r.sig_b[k])) closer++;
          }
          if (r.sig_b[k] != first_b_[k]) b_same = false;
        }
        if (moved >= kMovedBlocks && closer * 2 < moved) {
          a_moved_++;
          if (b_same) b_frozen_++, stuck = true;
        } else if (b_same && (b_frozen_ > 0 || watch_frozen_)) stuck = true;
      } else has_sig_ = true, first_a_ = r.sig_a, first_b_ = r.sig_b;
      if (hard_fault()) return finish(Outcome::SecondWrong);  // §DUAL-VERIFY-HARD：空白／凍住已經確定，不必再等裁判
      if (!r.d.different && !stuck) {  // 凍住的幀：差異小（場景大多不動）也不算「一樣」，不可以因此判 Same／Converged
        if (++same_ >= kSameStreak) return finish(ever_diff_ ? Outcome::Converged : Outcome::Same);
        // 「一樣」的幀也算進視窗：偶爾一幀不同的雜訊不可以累積成「停在高檔」
      } else {
        same_ = 0;
        ever_diff_++;
        if (r.d.worst >= worst_.worst) worst_ = r.d;
      }
      win_sum_ += r.d.energy;
      win_n_++;
      if (r.refereed) {
        ref_n_++;
        gain_ = r.v.gain;
        votes_a_ += r.v.votes_a, votes_b_ += r.v.votes_b;
        clean_ += r.v.clean;
        orphans_ += r.v.orphans;
        if (r.v.gain_only) ref_gain_++;
        else if (r.v.side > 0) ref_a_++;
        else if (r.v.side < 0) ref_b_++;
      }
      if (win_n_ >= kWindow) {
        const float m = win_sum_ / (float) win_n_;
        const bool shrinking = prev_ < 0 || m < prev_ * kShrink;
        if (shrinking) {
          flat_ = 0;
          ref_n_ = ref_a_ = ref_b_ = ref_gain_ = votes_a_ = votes_b_ = clean_ = orphans_ = 0;  // 還在追：這一段的裁判不算數，只看停在高檔之後的
        } else flat_++;
        prev_ = m;
        win_sum_ = 0, win_n_ = 0;
        if (flat_ >= kFlatWindows) return finish(judge());
      }
      if (compared_ >= kMaxFrames) return finish(flat_ > 0 ? judge() : Outcome::Unsure);  // 到上限還在縮小：還不能下結論
      return false;
    }

    void abort() { finish(Outcome::NotPossible); }

    bool done() const { return done_; }
    bool interrupted() const { return interrupted_; }  ///< 因為沒有擷取而中止：不是「這款遊戲核對不了」
    Outcome outcome() const { return outcome_; }
    int frames() const { return frames_; }
    int compared() const { return compared_; }
    /// 給 log：最後判定用的那一份（不一樣時是最差的那一幀）
    const Diff &shown() const { return ever_diff_ ? worst_ : last_; }
    int ref_a() const { return ref_a_; }
    int ref_b() const { return ref_b_; }
    int ref_gain() const { return ref_gain_; }
    int ref_n() const { return ref_n_; }
    int votes_a() const { return votes_a_; }
    int votes_b() const { return votes_b_; }
    int clean() const { return clean_; }
    int orphans() const { return orphans_; }
    float gain() const { return gain_; }
    int b_empty() const { return b_empty_; }
    int a_moved() const { return a_moved_; }
    int b_frozen() const { return b_frozen_; }
    /// §DUAL-VERIFY-HARD：第二張卡的右眼是不是明確故障（空白或凍住）。回原因（給 log），不是就回 nullptr
    const char *hard_fault() const {
      if (compared_ >= kHardMinFrames && b_empty_ * 1000 >= kHardPermille * compared_) return "blank";
      if (a_moved_ >= kHardMinFrames && b_frozen_ * 1000 >= kHardPermille * a_moved_) return "frozen";
      return nullptr;
    }

   private:
    Outcome judge() const {
      const int dec = ref_a_ + ref_b_;
      if (ref_gain_ * 2 > ref_n_ || dec < kRefereeMin || dec * 2 < ref_n_) return Outcome::Unsure;
      if (ref_a_ * 1000 >= kRefereePermille * dec) return Outcome::SecondWrong;
      if (ref_b_ * 1000 >= kRefereePermille * dec) return Outcome::FirstStale;
      return Outcome::Unsure;
    }
    bool finish(Outcome o) {
      // §DUAL-VERIFY-HARD：第二張卡空白或凍住時，裁判（找左眼的小塊）常分不出來（空白的那份什麼都找不到、凍住的有一半像），
      // 但這兩種本身就說明是第二張卡錯：追不上的結論一律算 SecondWrong
      if ((o == Outcome::Unsure || o == Outcome::FirstStale) && hard_fault()) o = Outcome::SecondWrong;
      if (!done_) done_ = true, outcome_ = o;
      return true;
    }

    bool done_ = false, interrupted_ = false;
    Outcome outcome_ = Outcome::Unknown;
    int frames_ = 0, compared_ = 0, gap_ = 0, lost_ = 0, same_ = 0, ever_diff_ = 0;
    float win_sum_ = 0, prev_ = -1;
    int win_n_ = 0, flat_ = 0;
    int ref_n_ = 0, ref_a_ = 0, ref_b_ = 0, ref_gain_ = 0, votes_a_ = 0, votes_b_ = 0, clean_ = 0, orphans_ = 0;
    float gain_ = 1.f;
    Diff last_, worst_;
    int b_empty_ = 0, a_moved_ = 0, b_frozen_ = 0;
    bool has_sig_ = false, watch_frozen_ = false;
    BlockSig first_a_ {}, first_b_ {};  ///< 這次核對比過的第一幀
  };

  // ── 什麼時候核對 ────────────────────────────────────────────────────
  enum class Why : uint8_t { None, Start, Scene, Periodic, Request, Retry };

  inline const char *why_name(Why w) {
    switch (w) {
      case Why::Start: return "start";
      case Why::Scene: return "scene";
      case Why::Periodic: return "periodic";
      case Why::Request: return "server";
      case Why::Retry: return "retry";
      default: return "none";
    }
  }

  /// 開發用可以縮短時間（layer 設定 VIPLE_MIRROR_VERIFY_SCHED）；正式場次一律用上面的常數
  struct Times {
    uint64_t start = kStartNs, retry = kRetryNs, period = kPeriodNs, period_max = kPeriodMaxNs, scene_gap = kSceneGapNs, req_gap = kReqGapNs, halt_req_gap = kHaltReqGapNs;
  };

  class Sched {
   public:
    Times t;

    /// 約每秒一次：現在有沒有內容（不是全黑）、每幀幾個 draw
    void watch(uint64_t now, bool is_blank, double draws) {
      if (is_blank) {
        if (content_at_) blank_n_++;
        if (blank_n_ >= 2) was_blank_ = true;  // 兩個取樣都全黑＝真的在載入／轉場，不是眨一下
        stable_ = 0;
        return;
      }
      blank_n_ = 0;
      if (!content_at_) content_at_ = now;
      // 轉頭也會讓 draw 數變（視野外的不畫），所以要差到一倍、而且穩定好幾秒才算換場景
      const bool steady = cur_draws_ > 0 && std::fabs(draws - cur_draws_) <= 0.15 * std::max(draws, cur_draws_);
      stable_ = steady ? stable_ + 1 : 1;
      if (!steady) cur_draws_ = draws;
      if (stable_ < kSceneSamples) return;
      const double lo = std::min(ref_draws_, cur_draws_), hi = std::max(ref_draws_, cur_draws_);
      if (ref_draws_ > 0 && hi - lo >= 20 && hi >= 2 * lo) scene_ = true;
      if (was_blank_) scene_ = true, was_blank_ = false;
    }

    /// server 要求核對。回 false＝這一次不做（剛停止核對不久）
    bool request(uint64_t now) {
      if (halted_ && ended_at_ && now - ended_at_ < t.halt_req_gap) return false;
      req_ = true;
      return true;
    }

    /// 現在要不要開始一次核對
    Why poll(uint64_t now) const {
      if (!content_at_) return Why::None;  // 全黑的載入畫面比不出東西
      const uint64_t since = ended_at_ ? now - ended_at_ : UINT64_MAX;
      if (retry_at_) return now >= retry_at_ ? Why::Retry : Why::None;  // 第二輪排好了：其他觸發都等它
      if (req_ && since >= t.req_gap) return Why::Request;
      if (redo_ != Why::None) return since >= t.req_gap ? redo_ : Why::None;  // 上一次被擷取中斷打斷的：補做
      if (halted_) return Why::None;
      if (!ended_at_) return now - content_at_ >= t.start ? Why::Start : Why::None;
      if (scene_ && since >= scene_gap()) return Why::Scene;
      if (!periodic_off_ && since >= period()) return Why::Periodic;
      return Why::None;
    }

    void begun(Why w) {
      why_ = w;
      scene_ = false;
      retry_at_ = 0;
      redo_ = Why::None;
      req_ = false;  // 不管因為什麼開始，結果都會回報，排著的要求跟著算滿足
    }

    /// 一次核對結束。slow＝核對期間的平均幀間隔 ÷ 平常（≤ 0＝沒量到）。
    /// interrupted＝被擷取中斷打斷（Probe::interrupted）：不算一次，恢復之後補做。回 true＝確定 B 畫錯（連續 kWrongRounds 輪）
    bool ended(uint64_t now, Outcome o, int compared, double slow, bool interrupted = false) {
      ended_at_ = now ? now : 1;
      n_++;
      if (interrupted) {
        if (!halted_) redo_ = why_;
        return false;
      }
      ref_draws_ = cur_draws_;
      if (slow > 0) {
        slow_rounds_ = slow >= kSlowRatio ? slow_rounds_ + 1 : 0;
        if (slow_rounds_ >= kSlowRounds) periodic_off_ = true;
      }
      const int wrong_before = wrong_;
      if (o != Outcome::SecondWrong) wrong_ = 0;  // 中間夾了別的結論就重算
      if (o == Outcome::Same || o == Outcome::Converged || (o == Outcome::SecondWrong && wrong_before == 0)) unsure_retries_ = 0;
      if (o != Outcome::NotPossible) cannot_ = 0;
      switch (o) {
        case Outcome::Same:
        case Outcome::Converged:
          passes_++;
          if (o == Outcome::Converged && compared >= kSlowConverge) slow_converge_ = true;
          if (why_ == Why::Scene) scene_gap_mul_ = std::min(scene_gap_mul_ * 2, 8);  // draw 數常常大變的遊戲：越通過越少做
          break;
        case Outcome::SecondWrong:
          passes_ = 0;
          if (++wrong_ >= kWrongRounds) {
            halted_ = true;  // 已經確定：再做也只是多花時間
            return true;
          }
          retry_at_ = now + t.retry;
          break;
        case Outcome::NotPossible:
          if (++cannot_ >= kMaxNotPossible) halted_ = true;
          break;
        default:  // FirstStale、Unsure：每次都會跑滿延長階段，不再自己做
          passes_ = 0;
          // 複核的那一輪分不出來：不是「兩張卡一樣」，第一輪的結論還在，隔一下再複核（最多 kUnsureRetries 次）。
          // 要確定仍然得再有一輪明確判 B 畫錯；中間出現一樣的就照舊從頭算
          if (o == Outcome::Unsure && why_ == Why::Retry && wrong_before > 0 && unsure_retries_ < kUnsureRetries) {
            wrong_ = wrong_before;
            unsure_retries_++;
            retry_at_ = now + t.retry;
            break;
          }
          // 開場那一次例外，下一次照常再做一次：剛進遊戲時自動曝光、串流貼圖還在變，整場只憑那一刻就放棄太早
          if (why_ != Why::Start || second_look_) halted_ = true;
          second_look_ = true;
          break;
      }
      return false;
    }

    uint64_t period() const {
      if (slow_converge_) return t.period_max;
      uint64_t p = t.period;
      for (int i = kPassGrow; i <= passes_ && p < t.period_max; i += kPassGrow) p *= 2;
      return std::min(p, t.period_max);
    }
    /// 換場景觸發的間隔：越通過越長（黑畫面也不重設，常常淡出淡入的遊戲才不會每一次都做）；
    /// 量到會頓、或要很多幀才追得上的遊戲，最密也只到定期核對的間隔
    uint64_t scene_gap() const {
      const uint64_t g = t.scene_gap * (uint64_t) scene_gap_mul_;
      return slow_converge_ || periodic_off_ ? std::max(g, t.period) : g;
    }
    bool retrying() const { return retry_at_ != 0; }
    bool halted() const { return halted_; }
    bool periodic_off() const { return periodic_off_; }
    int count() const { return n_; }

   private:
    uint64_t content_at_ = 0, ended_at_ = 0, retry_at_ = 0;
    bool req_ = false, scene_ = false, was_blank_ = false, halted_ = false, periodic_off_ = false, slow_converge_ = false, second_look_ = false;
    int blank_n_ = 0, stable_ = 0, passes_ = 0, wrong_ = 0, cannot_ = 0, slow_rounds_ = 0, scene_gap_mul_ = 1, n_ = 0, unsure_retries_ = 0;
    double cur_draws_ = 0, ref_draws_ = 0;
    Why why_ = Why::None, redo_ = Why::None;
  };

  // ── 核對多花多少時間 ────────────────────────────────────────────────
  /// 幀間隔：平常的中位數，以及一次核對期間的總和
  class Pace {
   public:
    void frame(uint64_t now, bool probing) {
      const uint64_t dt = last_ && now > last_ ? now - last_ : 0;
      last_ = now;
      if (!dt) return;
      if (!probing) {
        base_[(size_t) (n_++ % base_.size())] = dt;
        return;
      }
      sum_ += dt;
      cnt_++;
      worst_ = std::max(worst_, dt);
    }
    void start() {
      sum_ = worst_ = 0, cnt_ = 0;
      const size_t k = std::min(n_, base_.size());
      std::array<uint64_t, 64> v = base_;
      med_ = 0;
      if (k >= 8) {
        std::nth_element(v.begin(), v.begin() + (long) (k / 2), v.begin() + (long) k);
        med_ = v[k / 2];
      }
    }
    double ratio() const { return med_ && cnt_ ? (double) sum_ / (double) cnt_ / (double) med_ : 0.0; }
    double extra_ms() const { return med_ ? ((double) sum_ - (double) med_ * cnt_) / 1e6 : 0.0; }
    double base_ms() const { return (double) med_ / 1e6; }
    double worst_ms() const { return (double) worst_ / 1e6; }

   private:
    std::array<uint64_t, 64> base_ {};
    size_t n_ = 0;
    uint64_t last_ = 0, med_ = 0, sum_ = 0, worst_ = 0;
    int cnt_ = 0;
  };

}  // namespace viple_dual_verify
