/**
 * @file tests/unit/test_qsv_rebuild_policy.cpp
 * @brief §QSV-ABR／§ABR-REBUILD／§QSV-INPLACE：編碼器碼率重建時機、就地改碼率判定、Quick Sync 直接改的條件與失敗時的走法。
 */
#include <src/qsv_rebuild_policy.h>

#include <gtest/gtest.h>

using video::qsv_rebuild::due;
using video::qsv_rebuild::encoder_rebuilds_for_bitrate;
using video::qsv_rebuild::in_place_t;
using video::qsv_rebuild::kMinAgeMs;
using video::qsv_rebuild::max_frame_bytes;
using video::qsv_rebuild::open_kbps;
using video::qsv_rebuild::vr_open_kbps;
using video::qsv_rebuild::rebuild_target_kbps;
using video::qsv_rebuild::takes_bitrate_in_place;

TEST(QsvRebuildPolicy, NothingPendingOrTooYoung) {
  EXPECT_FALSE(due(10000, 0, 60000));
  EXPECT_FALSE(due(10000, 5000, 1999));
  EXPECT_FALSE(due(10000, 30000, 1999));
}

TEST(QsvRebuildPolicy, CutAppliesAfterMinAge) {
  EXPECT_TRUE(due(17000, 8500, 2000));
  EXPECT_TRUE(due(17000, 16000, 2000));
}

TEST(QsvRebuildPolicy, SmallRampWaitsForSettle) {
  EXPECT_FALSE(due(1500, 2349, 2000));
  EXPECT_FALSE(due(1500, 2999, 9999));
  EXPECT_TRUE(due(1500, 2349, 10000));
}

TEST(QsvRebuildPolicy, BigRampAppliesAfterMinAge) {
  EXPECT_TRUE(due(1500, 3000, 2000));
  EXPECT_TRUE(due(1500, 17000, 2000));
}

// 12-16 的實例：1.5 Mbps 起、每 1.5 秒加 850 kbps 回到 17 Mbps，重建次數要在 5 次以內（原本每一步都重建，約 18 次）
TEST(QsvRebuildPolicy, RampFromFloorRebuildsFewTimes) {
  int current = 1500, target = 1500, rebuilds = 0;
  long age = 0;
  for (long t = 0; t <= 60000; t += 100) {
    if (t % 1500 == 0 && target < 17000) {
      target = target + 850 > 17000 ? 17000 : target + 850;
    }
    const int pending = (target > current + current / 10) ? target : 0;
    if (due(current, pending, age)) {
      current = pending;
      age = 0;
      ++rebuilds;
    } else {
      age += 100;
    }
  }
  EXPECT_EQ(current, 17000);
  EXPECT_LE(rebuilds, 5);
  EXPECT_GE(rebuilds, 3);
}

TEST(QsvRebuildPolicy, TakesBitrateInPlaceSupported) {
  EXPECT_TRUE(takes_bitrate_in_place("h264_nvenc"));
  EXPECT_TRUE(takes_bitrate_in_place("hevc_nvenc"));
  EXPECT_TRUE(takes_bitrate_in_place("av1_nvenc"));
  EXPECT_TRUE(takes_bitrate_in_place("libx264"));
}

TEST(QsvRebuildPolicy, TakesBitrateInPlaceNeedsRebuild) {
  EXPECT_FALSE(takes_bitrate_in_place("h264_qsv"));
  EXPECT_FALSE(takes_bitrate_in_place("hevc_qsv"));
  EXPECT_FALSE(takes_bitrate_in_place("av1_qsv"));
  EXPECT_FALSE(takes_bitrate_in_place("h264_amf"));
  EXPECT_FALSE(takes_bitrate_in_place("hevc_amf"));
  EXPECT_FALSE(takes_bitrate_in_place("av1_amf"));
  EXPECT_FALSE(takes_bitrate_in_place("h264_vaapi"));
  EXPECT_FALSE(takes_bitrate_in_place("hevc_vaapi"));
  EXPECT_FALSE(takes_bitrate_in_place("av1_vaapi"));
  EXPECT_FALSE(takes_bitrate_in_place("h264_mf"));
  EXPECT_FALSE(takes_bitrate_in_place("hevc_mf"));
  EXPECT_FALSE(takes_bitrate_in_place("av1_mf"));
  EXPECT_FALSE(takes_bitrate_in_place("h264_vulkan"));
  EXPECT_FALSE(takes_bitrate_in_place("hevc_vulkan"));
  EXPECT_FALSE(takes_bitrate_in_place("av1_vulkan"));
  EXPECT_FALSE(takes_bitrate_in_place("h264_videotoolbox"));
  EXPECT_FALSE(takes_bitrate_in_place("hevc_videotoolbox"));
  EXPECT_FALSE(takes_bitrate_in_place("av1_videotoolbox"));
  EXPECT_FALSE(takes_bitrate_in_place("libx265"));
  EXPECT_FALSE(takes_bitrate_in_place("libsvtav1"));
  EXPECT_FALSE(takes_bitrate_in_place(""));
  EXPECT_FALSE(takes_bitrate_in_place("unknown_codec"));
}

TEST(QsvRebuildPolicy, RebuildTargetIsClampedToTheHostLimit) {
  // 主機上限 50 Mbps、編碼器已經在 50 Mbps：client 要 150 Mbps 或 100 Mbps 都不該重建（重建出來一模一樣）
  EXPECT_EQ(rebuild_target_kbps(150000, 50000, 50000), 0);
  EXPECT_EQ(rebuild_target_kbps(100000, 50000, 50000), 0);
  // 差不到一成不動（上限之內）
  EXPECT_EQ(rebuild_target_kbps(46000, 50000, 50000), 0);
  EXPECT_EQ(rebuild_target_kbps(54000, 0, 50000), 0);
  // 調降超過一成：照目標重建
  EXPECT_EQ(rebuild_target_kbps(40000, 50000, 50000), 40000);
  // 從低處回升、目標高過上限：重建成上限，不是目標
  EXPECT_EQ(rebuild_target_kbps(150000, 50000, 20000), 50000);
  // 沒有設上限：照目標
  EXPECT_EQ(rebuild_target_kbps(150000, 0, 50000), 150000);
  // 剛好差一成要重建（跟原本的 diff * 10 < current 同一條線）
  EXPECT_EQ(rebuild_target_kbps(45000, 0, 50000), 45000);
  EXPECT_EQ(rebuild_target_kbps(45001, 0, 50000), 0);
  // 第一個編碼器的 config.bitrate 沒夾過（比上限大）時，夾過的目標只會比目前的小或相等，交給 due() 一定是「調降」
  EXPECT_TRUE(due(150000, rebuild_target_kbps(40000, 45000, 150000), kMinAgeMs));
}

TEST(QsvRebuildPolicy, ControlSideGuessMatchesTheCodecRule) {
  // 控制端在編碼器開出來之前就要知道「改碼率要不要重建」，照編碼器種類猜；要跟實際 codec 名稱的判斷一致
  for (const char *n : {"amdvce", "mediafoundation", "vaapi", "vulkan", "videotoolbox"}) {
    for (int fmt = 0; fmt <= 2; ++fmt) {
      EXPECT_TRUE(encoder_rebuilds_for_bitrate(n, fmt)) << n << ' ' << fmt;
    }
  }
  for (int fmt = 0; fmt <= 2; ++fmt) {
    EXPECT_FALSE(encoder_rebuilds_for_bitrate("nvenc", fmt)) << fmt;
  }
  // 軟體編碼：H.264 是 libx264（就地改），HEVC 是 libx265、AV1 是 libsvtav1（要重建）
  EXPECT_EQ(encoder_rebuilds_for_bitrate("software", 0), !takes_bitrate_in_place("libx264"));
  EXPECT_EQ(encoder_rebuilds_for_bitrate("software", 1), !takes_bitrate_in_place("libx265"));
  EXPECT_EQ(encoder_rebuilds_for_bitrate("software", 2), !takes_bitrate_in_place("libsvtav1"));
  EXPECT_FALSE(encoder_rebuilds_for_bitrate("", 1));
  // Quick Sync：H.264／HEVC 直接改，AV1 要重建（跟 qsv_changes_in_place() 同一條線）
  EXPECT_EQ(encoder_rebuilds_for_bitrate("quicksync", 0), !video::qsv_rebuild::qsv_changes_in_place("h264_qsv"));
  EXPECT_EQ(encoder_rebuilds_for_bitrate("quicksync", 1), !video::qsv_rebuild::qsv_changes_in_place("hevc_qsv"));
  EXPECT_EQ(encoder_rebuilds_for_bitrate("quicksync", 2), !video::qsv_rebuild::qsv_changes_in_place("av1_qsv"));
  EXPECT_TRUE(encoder_rebuilds_for_bitrate("quicksync", 2));
}

namespace {
  in_place_t opened(const char *codec, int kbps) {
    in_place_t s;
    s.on_open(codec, kbps);
    return s;
  }
}  // namespace

TEST(QsvInPlace, OnlyQuickSyncH264AndHevc) {
  EXPECT_TRUE(opened("h264_qsv", 17000).fits(5000, 60));
  EXPECT_TRUE(opened("hevc_qsv", 17000).fits(5000, 60));
  for (const char *n : {"av1_qsv", "hevc_amf", "hevc_nvenc", "libx264", ""}) {
    EXPECT_FALSE(opened(n, 17000).usable()) << n;
    EXPECT_FALSE(opened(n, 17000).fits(5000, 60)) << n;
  }
  EXPECT_FALSE(in_place_t {}.fits(5000, 60));  // 還沒開
  EXPECT_FALSE(opened("hevc_qsv", 17000).fits(0, 60));
  EXPECT_FALSE(opened("hevc_qsv", 17000).fits(5000, 0));
}

// 硬體上實測失敗的組合都不可以說能直接改；離失敗還遠的要說可以
TEST(QsvInPlace, MatchesWhatTheHardwareRejects) {
  EXPECT_FALSE(opened("hevc_qsv", 600).fits(30000, 60));
  EXPECT_FALSE(opened("hevc_qsv", 600).fits(38000, 60));
  EXPECT_FALSE(opened("hevc_qsv", 1000).fits(60000, 60));
  EXPECT_FALSE(opened("hevc_qsv", 1500).fits(46000, 30));
  // 跨過 16 位元的倍數
  EXPECT_FALSE(opened("hevc_qsv", 150000).fits(100000, 60));
  EXPECT_FALSE(opened("hevc_qsv", 60000).fits(70000, 60));
  EXPECT_FALSE(opened("hevc_qsv", 65535).fits(65536, 60));
  EXPECT_TRUE(opened("hevc_qsv", 100000).fits(70000, 60));  // 同一個倍數
  // 剛好在界線上：60 fps 是 15 倍、30 fps 是 7.5 倍
  EXPECT_TRUE(opened("hevc_qsv", 1500).fits(22500, 60));
  EXPECT_FALSE(opened("hevc_qsv", 1500).fits(22501, 60));
  EXPECT_TRUE(opened("hevc_qsv", 1500).fits(11250, 30));
  EXPECT_FALSE(opened("hevc_qsv", 1500).fits(11251, 30));
}

TEST(QsvInPlace, ConditionUsesTheRateTheEncoderWasOpenedWith) {
  auto s = opened("hevc_qsv", 1500);
  s.on_change(20000);
  EXPECT_EQ(s.kbps(), 20000);
  // 目前是 20,000，但緩衝仍是照 1,500 開的
  EXPECT_FALSE(s.fits(30000, 60));
  s.on_open("hevc_qsv", 30000);
  EXPECT_TRUE(s.fits(60000, 60));
}

TEST(QsvInPlace, FrameLimitFollowsTheRate) {
  EXPECT_EQ(max_frame_bytes(12000, 60), 35000);  // 25,000 的 1.4 倍
  EXPECT_EQ(max_frame_bytes(12000, 30), 70000);
  EXPECT_EQ(max_frame_bytes(12000, 0), 0);
}

TEST(QsvInPlace, FailureRebuildsAtTheNewRateAndStopsUsingThatEncoder) {
  auto s = opened("hevc_qsv", 17000);
  s.on_change(5000);
  EXPECT_EQ(s.on_failure(), 5000);
  EXPECT_FALSE(s.usable());
  EXPECT_FALSE(s.fits(6000, 60));
  EXPECT_EQ(s.on_failure(), 0);  // 同一個編碼器只算一次
  EXPECT_TRUE(s.take_rebuild());
  EXPECT_FALSE(s.take_rebuild());  // 問過就清掉：重建也失敗時，外層要照一般的失敗處理（等待、有上限）
  // 重建出來的是用新碼率開的，條件不同了，再給一次機會
  s.on_open("hevc_qsv", 5000);
  EXPECT_TRUE(s.fits(6000, 60));
  s.on_change(6000);
  EXPECT_FALSE(s.on_encoded(false));
  s.on_change(7000);
  EXPECT_EQ(s.on_failure(), 7000);
  EXPECT_EQ(s.failures(), 2);
  // 失敗兩次：這一場之後都重建
  s.on_open("hevc_qsv", 7000);
  EXPECT_FALSE(s.usable());
  EXPECT_FALSE(s.fits(6000, 60));
}

TEST(QsvInPlace, NextEncoderOpensAtTheRateThisOneReached) {
  auto s = opened("hevc_qsv", 1500);
  EXPECT_EQ(s.reopen_kbps(), 0);
  s.on_change(20000);
  EXPECT_EQ(s.reopen_kbps(), 20000);  // 照 1,500 開的話，30 fps 直接改不回 20,000
  s.on_change(1000);
  EXPECT_EQ(s.reopen_kbps(), 0);  // 照原本的開，再直接降下來
  s.on_change(20000);
  s.on_failure();
  EXPECT_EQ(s.reopen_kbps(), 0);  // 失敗時的值由 on_failure() 給
  EXPECT_EQ(opened("hevc_amf", 1500).reopen_kbps(), 0);
}

TEST(QsvInPlace, FailureOfAnUntouchedEncoderIsNotOurs) {
  auto s = opened("hevc_qsv", 17000);
  EXPECT_EQ(s.on_failure(), 0);
  EXPECT_FALSE(s.take_rebuild());
  EXPECT_EQ(s.failures(), 0);
  // 改過之後又重建（別的原因）：新的編碼器沒被改過
  s.on_change(5000);
  s.on_open("hevc_qsv", 5000);
  EXPECT_EQ(s.on_failure(), 0);
}

TEST(QsvInPlace, CountsOnlyTheKeyFrameTheChangeCaused) {
  auto s = opened("hevc_qsv", 17000);
  s.on_change(5000);  // 第一張之前就改（中繼場次的開場）：第一張本來就是關鍵幀
  EXPECT_FALSE(s.on_encoded(true));
  s.on_change(24000);
  EXPECT_TRUE(s.on_encoded(true));  // 跨過 level
  EXPECT_FALSE(s.on_encoded(true));  // 之後的不是換碼率造成的
  s.on_change(12000);
  EXPECT_FALSE(s.on_encoded(false));  // 沒有多出來，或這一張是我們要的
  EXPECT_FALSE(s.on_encoded(true));
}

TEST(QsvInPlace, RelaySessionsOpenHighEnoughToClimbWithoutARebuild) {
  EXPECT_EQ(open_kbps("nvenc", 1, 1500, 150000), 150000);
  EXPECT_EQ(open_kbps("quicksync", 1, 1500, 50000), 50000);
  EXPECT_EQ(open_kbps("quicksync", 0, 1500, 50000), 50000);
  EXPECT_EQ(open_kbps("quicksync", 1, 1500, 100000), 65535);  // 超過就降不回起跑值
  EXPECT_EQ(open_kbps("quicksync", 2, 1500, 50000), 1500);  // AV1 要重建：照起跑值
  EXPECT_EQ(open_kbps("amdvce", 1, 1500, 50000), 1500);
  EXPECT_EQ(open_kbps("software", 0, 1500, 50000), 1500);
  EXPECT_EQ(open_kbps("quicksync", 1, 0, 50000), 50000);  // 不是中繼場次
  EXPECT_EQ(open_kbps("quicksync", 1, 50000, 50000), 50000);
  for (const int ceiling : {10000, 50000, 100000, 150000}) {
    for (const int fps : {30, 60, 120}) {
      const auto s = opened("hevc_qsv", open_kbps("quicksync", 1, 1500, ceiling));
      EXPECT_TRUE(s.fits(1500, fps)) << ceiling << ' ' << fps;
      EXPECT_TRUE(s.fits(std::min(ceiling, 65535), fps)) << ceiling << ' ' << fps;
    }
  }
}

TEST(QsvInPlace, VrSessionsOpenWhereTheyCanReachTheStartWithoutARebuild) {
  constexpr int ceiling = 150000;  // vr_abr_ceiling_kbps 的預設
  // Quick Sync：從 150 Mbps 降不下來（跨過倍數），從改過的開啟值就可以；爬升到同一個倍數的頂端也不必重建
  for (const int start : {5000, 20000, 40000, 65535, 80000, 130000}) {
    for (const int fps : {72, 90, 120}) {
      for (const int fmt : {0, 1}) {
        const int open = vr_open_kbps("quicksync", fmt, start, ceiling);
        const auto s = opened(fmt == 0 ? "h264_qsv" : "hevc_qsv", open);
        EXPECT_GE(open, start);
        EXPECT_LE(open, ceiling);
        EXPECT_TRUE(s.fits(start, fps)) << start << ' ' << fps;
        EXPECT_TRUE(s.fits(open, fps)) << start << ' ' << fps;
      }
    }
  }
  EXPECT_FALSE(opened("hevc_qsv", ceiling).fits(40000, 90));  // 改之前就是這樣開的
  EXPECT_EQ(vr_open_kbps("quicksync", 1, 40000, ceiling), 65535);
  EXPECT_EQ(vr_open_kbps("quicksync", 1, 80000, ceiling), 131071);
  // 改碼率一定要重建的：照起跑值開，第一次調整（起跑值本身）就不必重建
  for (const char *name : {"amdvce", "mediafoundation"}) {
    EXPECT_EQ(vr_open_kbps(name, 1, 40000, ceiling), 40000) << name;
    EXPECT_EQ(rebuild_target_kbps(40000, 0, 40000), 0) << name;
  }
  EXPECT_EQ(vr_open_kbps("quicksync", 2, 40000, ceiling), 40000);
  // 能直接改的照舊用上限：NVENC 的 level 照開啟時的碼率定；PyroWave 不經過選到的那個編碼器
  EXPECT_EQ(vr_open_kbps("nvenc", 1, 40000, ceiling), ceiling);
  EXPECT_EQ(vr_open_kbps("software", 0, 40000, ceiling), ceiling);
  EXPECT_EQ(vr_open_kbps("vaapi", 1, 40000, ceiling), ceiling);  // Linux 的 VR 不管選到哪個都用 NVENC
  EXPECT_EQ(vr_open_kbps("vulkan", 1, 40000, ceiling), ceiling);
  EXPECT_EQ(vr_open_kbps("quicksync", 3, 40000, ceiling), ceiling);
  EXPECT_EQ(vr_open_kbps("amdvce", 3, 40000, ceiling), ceiling);
  // 沒有起跑值，或起跑值就是上限
  EXPECT_EQ(vr_open_kbps("quicksync", 1, 0, ceiling), ceiling);
  EXPECT_EQ(vr_open_kbps("amdvce", 1, ceiling, ceiling), ceiling);
}

// 編碼迴圈的簡化版：能直接改就改，不能就照 due() 重建。@return 重建幾次
namespace {
  int replay(in_place_t &s, const std::vector<int> &targets, int step_ms, double fps) {
    int pending = 0, rebuilds = 0;
    long age = 0;
    for (const int t : targets) {
      if (s.fits(t, fps)) {
        s.on_change(t);
        pending = 0;
      } else {
        pending = rebuild_target_kbps(t, 0, s.kbps());
      }
      for (int ms = 0; ms < step_ms; ms += 100, age += 100) {
        if (due(s.kbps(), pending, age)) {
          s.on_open("hevc_qsv", pending);
          pending = 0;
          age = 0;
          ++rebuilds;
        }
      }
    }
    return rebuilds;
  }
}  // namespace

TEST(QsvInPlace, AdaptiveBitrateNoLongerRebuilds) {
  // 12-16 的實例：17 Mbps 砍到 1.5，再每 1.5 秒加 850 kbps 爬回去（舊做法重建 4～5 次）
  std::vector<int> t {8500, 4250, 1500};
  for (int k = 1500; k < 17000; k += 850) {
    t.push_back(k);
  }
  t.push_back(17000);
  auto s = opened("hevc_qsv", 17000);
  EXPECT_EQ(replay(s, t, 1500, 60), 0);
  EXPECT_EQ(s.kbps(), 17000);
}

TEST(QsvInPlace, VrOpeningNeedsNoRebuild) {
  // 上限 150 Mbps、client 要 40 Mbps：照上限開要重建一次，照新的開不用；之後在 65 Mbps 以下上下調也不用
  auto before = opened("hevc_qsv", 150000);
  EXPECT_EQ(replay(before, {40000}, 5000, 90), 1);
  auto after = opened("hevc_qsv", vr_open_kbps("quicksync", 1, 40000, 150000));
  EXPECT_EQ(replay(after, {40000, 20000, 8000, 30000, 60000}, 5000, 90), 0);
  EXPECT_EQ(after.kbps(), 60000);
  EXPECT_EQ(replay(after, {90000}, 15000, 90), 1);  // 再往上才要重建，跟以前一樣
}

TEST(QsvInPlace, ClimbFromALowOpeningRebuildsAtMostTwice) {
  // 照起跑值 1,500 開、30 fps、爬到 60,000：條件用光才重建（例：先降到 1,500 重建過的場次）
  std::vector<int> t;
  for (int k = 1500; k < 60000; k += k / 5) {
    t.push_back(k);
  }
  t.push_back(60000);
  auto low = opened("hevc_qsv", 1500);
  EXPECT_LE(replay(low, t, 1000, 30), 2);
  EXPECT_EQ(low.kbps(), 60000);
  auto high = opened("hevc_qsv", open_kbps("quicksync", 1, 1500, 60000));
  high.on_change(1500);
  EXPECT_EQ(replay(high, t, 1000, 30), 0);
}
