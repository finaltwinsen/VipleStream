/**
 * @file tests/unit/test_quic_audio_starve.cpp
 * @brief §DG-FAIR（picoquic 兩個 datagram 佇列輪流）與 §AUDIO-QSTARVE（音訊入隊卻送不出去的偵測）。
 */
#include "../tests_common.h"

#include <algorithm>
#include <deque>
#include <src/quic_audio_starve.h>
#include <string>
#include <third-party/picoquic/picoquic/viple_dg_sched.h>

namespace {

  // picoquic_prepare_datagram_ready（sender.c §DG-FAIR）的模型：一次呼叫最多放一個 datagram 進封包；
  // 先選的佇列放不下就試另一個。佇列元素是 datagram 的大小，flow 用 tag 區分。
  struct Dg {
    int size;
    char flow;  // 'V' 影像、'A' 音訊
  };

  struct SchedModel {
    std::deque<Dg> pathQ;
    std::deque<Dg> cnxQ;
    uint8_t turn = 0;
    bool strictPathFirst = false;  // true＝舊的 §5d 行為（per-path 佇列嚴格優先），當對照組

    // 回傳放進封包的 datagram flow；沒放就回 0
    char prepare(int space) {
      if (pathQ.empty() && cnxQ.empty()) {
        return 0;
      }
      if (strictPathFirst) {
        auto &q = pathQ.empty() ? cnxQ : pathQ;
        if (q.front().size <= space) {
          char f = q.front().flow;
          q.pop_front();
          return f;
        }
        return 0;
      }
      int cnxFirst = picoquic_viple_dg_cnx_first(!pathQ.empty(), !cnxQ.empty(), turn);
      for (int attempt = 0; attempt < 2; attempt++) {
        int useCnx = attempt == 0 ? cnxFirst : !cnxFirst;
        auto &q = useCnx ? cnxQ : pathQ;
        if (!q.empty() && q.front().size <= space) {
          char f = q.front().flow;
          q.pop_front();
          turn = picoquic_viple_dg_next_turn(useCnx);
          return f;
        }
      }
      return 0;
    }
  };

  // 影像路徑塞住：每送出一個影像就補一個（§Q-STALE 讓 per-path 佇列維持在門檻深度、永遠不空）；
  // 音訊每 audioEvery 個封包入隊一個。回傳送出的音訊數。
  int runCongested(SchedModel &m, int packets, int audioEvery, int *maxAudioWait = nullptr) {
    for (int i = 0; i < 200; i++) {
      m.pathQ.push_back({1200, 'V'});
    }
    int audioSent = 0;
    int waitSince = -1;
    int maxWait = 0;
    for (int p = 0; p < packets; p++) {
      if (p % audioEvery == 0) {
        m.cnxQ.push_back({700, 'A'});
        if (waitSince < 0) {
          waitSince = p;
        }
      }
      char f = m.prepare(1400);
      if (f == 'V') {
        m.pathQ.push_back({1200, 'V'});
      } else if (f == 'A') {
        audioSent++;
        if (waitSince >= 0) {
          maxWait = std::max(maxWait, p - waitSince);
        }
        waitSince = m.cnxQ.empty() ? -1 : p;
      }
    }
    if (maxAudioWait) {
      *maxAudioWait = maxWait;
    }
    return audioSent;
  }

}  // namespace

// ── §DG-FAIR ──────────────────────────────────────────────

TEST(DgFair, OldStrictPathPriorityStarvesAudio) {
  SchedModel m;
  m.strictPathFirst = true;
  EXPECT_EQ(runCongested(m, 10000, 10), 0);  // 根因的重現：音訊一個都送不出去
}

TEST(DgFair, AudioFlowsWhileVideoPathStaysBacklogged) {
  SchedModel m;
  int maxWait = 0;
  const int sent = runCongested(m, 10000, 10, &maxWait);
  EXPECT_EQ(sent, 1000);  // 入隊幾個就送幾個
  EXPECT_LE(maxWait, 1);  // 入隊後最多再等一個影像封包
  EXPECT_TRUE(m.cnxQ.empty());
}

TEST(DgFair, VideoKeepsMostOfThePacketsWhenAudioIsLight) {
  SchedModel m;
  int video = 0;
  for (int i = 0; i < 50; i++) {
    m.pathQ.push_back({1200, 'V'});
  }
  for (int p = 0; p < 1000; p++) {
    if (p % 10 == 0) {
      m.cnxQ.push_back({700, 'A'});
    }
    if (m.prepare(1400) == 'V') {
      video++;
      m.pathQ.push_back({1200, 'V'});
    }
  }
  EXPECT_EQ(video, 900);  // 音訊只拿走它自己那一份
}

TEST(DgFair, BothQueuesAlternateWhenBothBacklogged) {
  SchedModel m;
  for (int i = 0; i < 10; i++) {
    m.pathQ.push_back({1200, 'V'});
    m.cnxQ.push_back({700, 'A'});
  }
  std::string order;
  for (int i = 0; i < 6; i++) {
    order += m.prepare(1400);
  }
  EXPECT_EQ(order, "VAVAVA");  // 兩個佇列都有東西時輪流（初始 turn=0：per-path 先）
}

TEST(DgFair, EmptyPathQueueBehavesAsBefore) {
  // 單一路徑與 client：per-path 佇列永遠是空的 → 只用連線層佇列，和改之前一樣
  for (uint8_t turn : {0, 1}) {
    EXPECT_EQ(picoquic_viple_dg_cnx_first(0, 1, turn), 1);
    EXPECT_EQ(picoquic_viple_dg_cnx_first(0, 0, turn), 1);
  }
  SchedModel m;
  m.cnxQ.push_back({1200, 'V'});
  m.cnxQ.push_back({700, 'A'});
  EXPECT_EQ(m.prepare(1400), 'V');
  EXPECT_EQ(m.prepare(1400), 'A');
  EXPECT_EQ(m.prepare(1400), 0);
}

TEST(DgFair, OnlyPathQueueUsesPathQueue) {
  EXPECT_EQ(picoquic_viple_dg_cnx_first(1, 0, 1), 0);
  EXPECT_EQ(picoquic_viple_dg_cnx_first(1, 1, 1), 1);
  EXPECT_EQ(picoquic_viple_dg_cnx_first(1, 1, 0), 0);
  EXPECT_EQ(picoquic_viple_dg_next_turn(0), 1);
  EXPECT_EQ(picoquic_viple_dg_next_turn(1), 0);
}

TEST(DgFair, HeadThatDoesNotFitNoLongerBlocksTheOtherQueue) {
  SchedModel m;
  m.pathQ.push_back({1300, 'V'});  // 這個封包剩的空間放不下
  m.cnxQ.push_back({700, 'A'});
  EXPECT_EQ(m.prepare(1000), 'A');
  EXPECT_EQ(m.pathQ.size(), 1u);
  EXPECT_EQ(m.prepare(1400), 'V');
}

// ── §AUDIO-QSTARVE ──────────────────────────────────────────────

using quic_server::AudioStarveDetector;
using quic_server::AudioStarveVerdict;

namespace {
  constexpr uint64_t S = 1000000;  // 1 秒（µs）
}

TEST(AudioQStarve, HealthyFlowNeverReports) {
  AudioStarveDetector d;
  uint64_t queued = 0;
  for (uint64_t t = 0; t <= 60 * S; t += S) {
    queued += 200;
    auto v = d.sample(t, queued, 0, 5);  // 佇列深度穩定 ⇒ 入隊的都送出去了
    EXPECT_EQ(v.kind, AudioStarveVerdict::NONE) << t;
  }
}

TEST(AudioQStarve, QueuedButNeverLeavingReportsAfterFiveSecondsThenRateLimits) {
  AudioStarveDetector d;
  uint64_t queued = 0, trimmed = 0;
  d.sample(0, queued, trimmed, 75);
  int reports = 0;
  uint64_t firstAt = 0;
  for (uint64_t t = S; t <= 70 * S; t += S) {
    queued += 200;
    trimmed += 200;  // §AUD-Q-TRIM 把新進的全淘汰掉，佇列停在 75
    auto v = d.sample(t, queued, trimmed, 75);
    if (v.kind == AudioStarveVerdict::STARVING) {
      if (reports++ == 0) {
        firstAt = t;
        EXPECT_EQ(v.trimmedSince, v.queuedSince);
        EXPECT_EQ(v.inQueue, 75u);
      }
    }
  }
  EXPECT_EQ(firstAt, 5 * S);
  EXPECT_EQ(reports, 3);  // 5 s、35 s、65 s
  EXPECT_TRUE(d.starving());
}

TEST(AudioQStarve, RecoveryIsReportedOnce) {
  AudioStarveDetector d;
  uint64_t queued = 0, trimmed = 0;
  d.sample(0, 0, 0, 75);
  for (uint64_t t = S; t <= 6 * S; t += S) {
    queued += 200;
    trimmed += 200;
    d.sample(t, queued, trimmed, 75);
  }
  ASSERT_TRUE(d.starving());
  queued += 200;
  auto v = d.sample(7 * S, queued, trimmed, 10);  // 佇列從 75 掉到 10：送出了 265 個
  EXPECT_EQ(v.kind, AudioStarveVerdict::RECOVERED);
  EXPECT_EQ(v.stalledUs, 7 * S);
  EXPECT_FALSE(d.starving());
  queued += 200;
  EXPECT_EQ(d.sample(8 * S, queued, trimmed, 10).kind, AudioStarveVerdict::NONE);
}

TEST(AudioQStarve, NoAudioAtAllIsNotStarvation) {
  AudioStarveDetector d;
  for (uint64_t t = 0; t <= 30 * S; t += S) {
    EXPECT_EQ(d.sample(t, 1000, 0, 0).kind, AudioStarveVerdict::NONE);  // 沒有新音訊、佇列是空的
  }
  // 安靜很久之後音訊開始：第一秒就送出去，不會誤報
  EXPECT_EQ(d.sample(31 * S, 1200, 0, 3).kind, AudioStarveVerdict::NONE);
  EXPECT_FALSE(d.starving());
}

TEST(AudioQStarve, TrickleBelowMinimumIsIgnored) {
  AudioStarveDetector d;
  uint64_t queued = 0;
  d.sample(0, 0, 0, 0);
  for (uint64_t t = S; t <= 20 * S; t += S) {
    queued += 2;  // 每秒只入隊 2 個且沒送出（佇列慢慢變深）——太少，不判定
    EXPECT_EQ(d.sample(t, queued, 0, queued).kind, AudioStarveVerdict::NONE);
  }
}

TEST(AudioQStarve, SamplingIntervalIsOneSecond) {
  AudioStarveDetector d;
  EXPECT_TRUE(d.due(0));
  d.sample(0, 0, 0, 0);
  EXPECT_FALSE(d.due(S - 1));
  EXPECT_TRUE(d.due(S));
}
