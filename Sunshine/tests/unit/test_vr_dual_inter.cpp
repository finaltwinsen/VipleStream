/**
 * @file tests/unit/test_vr_dual_inter.cpp
 * @brief §EYE-INTER：中間貼圖這一次只給哪一眼用（tools/linux_vr/dualgpu/viple_layer_inter.h）。
 *
 * 每個測試用一小段「遊戲」每幀呼叫一次，看學滿之後每個繪圖層分給哪張卡，以及猜錯時有沒有抓到。
 */
#include <gtest/gtest.h>

#ifdef _WIN32
  // 放在受測標頭之前：確認識別字不會撞到 Windows 標頭巨集
  #include <windows.h>
#endif

#include <algorithm>
#include <array>
#include <cstdint>
#include <deque>
#include <map>
#include <random>
#include <set>
#include <string>
#include <tools/linux_vr/dualgpu/viple_layer_inter.h>
#include <tools/linux_vr/dualgpu/viple_layer_inter_cs.h>
#include <tools/linux_vr/dualgpu/viple_layer_inter_spv.h>
#include <vector>

using namespace viple_dual_inter;

namespace {
  constexpr uint64_t kEyeL = 101, kEyeR = 102, kSc = 200, kWin = 300;

  struct Game {
    Tracker t {Mode::Split};
    std::vector<uint8_t> sides;  // 這一幀每個繪圖層分給誰

    static Att att(uint64_t img, bool keeps = false, bool tracked = true) { return {img, keeps, tracked, 77}; }
    static Att depth(uint64_t img, bool keeps = true, bool ro = false) { return {img, keeps, true, 77, true, ro}; }

    // 有保留內容、第一筆 draw 之前可能整張清掉的一層。draws＝0：開了又關，什麼都沒畫
    uint8_t layer(std::vector<Att> out, std::vector<uint64_t> in, int draws = 1, bool uses_depth = false, uint64_t clear = 0, bool whole = true) {
      Ctx x;
      const uint8_t s = t.begin(x, out.data(), (int) out.size(), 0, false, 1, true, true);
      if (clear) t.clear_att(x, clear, whole);
      for (int i = 0; i < draws; i++) {
        t.draw(x, uses_depth);
        for (uint64_t k : in) t.read(x, k, kByOpaque);
      }
      t.end(x, (uint32_t) draws);
      sides.push_back(s);
      return s;
    }

    uint8_t pass(std::vector<Att> out, std::vector<uint64_t> in, int eye = 0, bool desktop = false, bool may = true, bool effect = false) {
      Ctx x;
      const uint8_t s = t.begin(x, out.data(), (int) out.size(), eye, desktop, 1, may);
      for (uint64_t i : in) t.read(x, i, kByOpaque);
      if (effect) t.effect(x);
      t.end(x);
      sides.push_back(s);
      return s;
    }
    void eye(int e, uint64_t src) { pass({att(e == 1 ? kEyeL : kEyeR, true, false)}, {src}, e); }
    void copy(uint64_t src, uint64_t dst, bool whole = true) { t.copy(src, att(dst), 0, false, whole, 1); }
    bool submit() {
      t.copy(kEyeL, att(kSc, false, false), 1, false, true, 1);
      t.submit_eyes(1);
      t.copy(kEyeR, att(kSc, false, false), 2, false, true, 1);
      return t.submit_eyes(2);
    }
    template<class F>
    void run(int n, F f) {
      for (int i = 0; i < n; i++) {
        sides.clear();
        f(*this);
        submit();
      }
    }
  };

  // 陰影 → 每眼：場景（共用同一組貼圖 1、深度 2）→ 後處理 3 → 眼睛貼圖
  void bowling(Game &g) {
    g.pass({Game::att(9)}, {});
    for (int e = 1; e <= 2; e++) {
      g.pass({Game::att(1), Game::att(2)}, {9});
      g.pass({Game::att(3)}, {1, 2});
      g.eye(e, 3);
    }
  }
}  // namespace

TEST(VrDualInter, SplitsSharedIntermediatesByEye) {
  Game g;
  g.run(10, bowling);
  EXPECT_EQ(g.sides, (std::vector<uint8_t> {3, 3, 3, 3, 3, 3, 3}));  // 還在學
  g.run(80, bowling);
  // 陰影圖兩眼都要；左眼的場景與後處理只有第一張卡，右眼的只有第二張卡（眼睛貼圖那一層由別的機制分，這裡一律回 3）
  EXPECT_EQ(g.sides, (std::vector<uint8_t> {3, 1, 1, 3, 2, 2, 3}));
  EXPECT_EQ(g.t.stats().miss, 0u);
  const Summary s = g.t.summary();
  EXPECT_EQ(s.keys, 5u);
  EXPECT_EQ(s.left, 2u);
  EXPECT_EQ(s.right, 2u);
  EXPECT_EQ(s.both, 1u);
}

TEST(VrDualInter, ProbeLearnsButNeverSplits) {
  Game g;
  g.t = Tracker(Mode::Probe);
  g.run(90, bowling);
  EXPECT_EQ(g.sides, (std::vector<uint8_t> {3, 3, 3, 3, 3, 3, 3}));
  EXPECT_GT(g.t.stats().split_a, 0u);
  EXPECT_EQ(g.t.summary().left, 2u);
}

TEST(VrDualInter, OffDoesNothing) {
  Game g;
  g.t = Tracker(Mode::Off);
  g.run(90, bowling);
  EXPECT_FALSE(g.t.on());
  EXPECT_EQ(g.t.summary().keys, 0u);
}

TEST(VrDualInter, CopyChainKeepsTheEye) {
  Game g;
  auto f = [](Game &g) {
    for (int e = 1; e <= 2; e++) {
      g.pass({Game::att(1)}, {});
      g.copy(1, 4);
      g.pass({Game::att(5)}, {4});
      g.eye(e, 5);
    }
  };
  g.run(90, f);
  EXPECT_EQ(g.sides, (std::vector<uint8_t> {1, 1, 3, 2, 2, 3}));
  EXPECT_EQ(g.t.stats().miss, 0u);
}

// 沒清也沒滿版就接著畫：右眼那一層保留了左眼寫的內容，左眼那一層就兩張卡都要畫
TEST(VrDualInter, LoadOnTopOfOtherEyeStaysOnBoth) {
  Game g;
  auto f = [](Game &g) {
    for (int e = 1; e <= 2; e++) {
      g.pass({Game::att(1, true)}, {});
      g.eye(e, 1);
    }
  };
  g.run(90, f);
  EXPECT_EQ(g.sides, (std::vector<uint8_t> {3, 3, 3, 3}));
  EXPECT_GT(g.t.stats().keep_cross, 0u);
  EXPECT_EQ(g.t.stats().miss, 0u);
}

// TAA：每眼自己的歷史貼圖兩張輪流（讀上一幀、寫這一幀），有迴圈也要推得出來
TEST(VrDualInter, TemporalHistoryLoop) {
  Game g;
  int n = 0;
  auto f = [&](Game &g) {
    const int cur = n & 1, old = 1 - cur;
    n++;
    for (int e = 1; e <= 2; e++) {
      g.pass({Game::att(1)}, {});
      g.pass({Game::att(10u * e + cur)}, {1, 10u * e + old});
      g.eye(e, 10u * e + cur);
    }
  };
  g.run(200, f);
  EXPECT_EQ(g.sides, (std::vector<uint8_t> {1, 1, 3, 2, 2, 3}));
  EXPECT_EQ(g.t.stats().miss, 0u);
}

TEST(VrDualInter, UnknownReadersKeepBoth) {
  // compute、CPU 讀回、輸出不能追蹤的繪圖層、桌面視窗（只要求第一張卡）
  for (int kind = 0; kind < 4; kind++) {
    Game g;
    auto f = [&](Game &g) {
      for (int e = 1; e <= 2; e++) {
        g.pass({Game::att(1)}, {});
        g.eye(e, 1);
        Ctx none;
        if (kind == 0) g.t.read(none, 1, kByCompute);
        if (kind == 1) g.t.read(none, 1, kByCpu);
        if (kind == 2) g.pass({Game::att(50, false, false)}, {1});
      }
      if (kind == 3) g.pass({Game::att(kWin, false, false)}, {1}, 0, true);
    };
    g.run(90, f);
    const uint8_t left = kind == 3 ? 1 : 3;  // 桌面視窗讀的是最後寫的那份＝右眼的：右眼那一層兩張卡都要，左眼的不受影響
    EXPECT_EQ(g.sides[0], left) << kind;
    EXPECT_EQ(g.sides[kind == 2 ? 3 : 2], 3) << kind;
    EXPECT_EQ(g.t.stats().miss, 0u) << kind;
  }
}

TEST(VrDualInter, StorageWritesKeepBoth) {
  Game g;
  auto f = [](Game &g) {
    for (int e = 1; e <= 2; e++) {
      g.pass({Game::att(2)}, {});
      g.pass({Game::att(1)}, {2}, 0, false, true, true);
      g.eye(e, 1);
    }
  };
  g.run(90, f);
  EXPECT_EQ(g.sides, (std::vector<uint8_t> {3, 3, 3, 3, 3, 3}));
}

// 分了之後另一眼突然讀到：當場抓到、這一幀與下一幀不送、之後那個節點永遠兩張卡都畫
TEST(VrDualInter, WrongGuessIsCaughtAndHealed) {
  Game g;
  bool cross = false;
  auto f = [&](Game &g) {
    g.pass({Game::att(1)}, {});
    g.eye(1, 1);
    g.pass({Game::att(2)}, {});
    if (cross) g.pass({Game::att(kEyeR, true, false)}, {2, 1}, 2);
    else g.eye(2, 2);
  };
  g.run(60, f);
  ASSERT_EQ(g.sides, (std::vector<uint8_t> {1, 3, 2, 3}));
  EXPECT_FALSE(g.t.healing());
  cross = true;
  g.sides.clear();
  f(g);
  EXPECT_TRUE(g.t.healing());  // 猜錯的這一幀
  EXPECT_EQ(g.t.stats().miss, 1u);
  EXPECT_EQ(g.t.last_miss().img, 1u);
  EXPECT_EQ(g.t.last_miss().need, 2);
  g.submit();
  EXPECT_TRUE(g.t.healing());
  g.sides.clear();
  f(g);
  EXPECT_EQ(g.sides, (std::vector<uint8_t> {3, 3, 3, 3}));  // 補救：兩張卡都重畫
  g.submit();
  EXPECT_FALSE(g.t.healing());
  g.run(200, f);
  EXPECT_EQ(g.sides, (std::vector<uint8_t> {3, 3, 2, 3}));  // 猜錯的不再分，沒出事的照分
  EXPECT_EQ(g.t.stats().miss, 1u);
}

// 不對的內容經過兩張卡都畫的繪圖層與複製，傳到另一眼時照樣抓得到
TEST(VrDualInter, StaleContentIsFollowedThroughSharedPasses) {
  Game g;
  bool cross = false;
  auto f = [&](Game &g) {
    g.pass({Game::att(1)}, {});
    g.eye(1, 1);
    if (cross) {
      g.pass({Game::att(7)}, {1}, 0, false, false);
      EXPECT_EQ(g.t.valid_of(7), 1);
      g.copy(7, 8);
      EXPECT_EQ(g.t.valid_of(8), 1);
    }
    g.eye(2, cross ? 8 : 6);
  };
  g.run(60, f);
  ASSERT_EQ(g.sides[0], 1);
  cross = true;
  f(g);
  EXPECT_EQ(g.t.stats().miss, 1u);
  EXPECT_TRUE(g.t.healing());
}

TEST(VrDualInter, LateStorageWriteIsCaught) {
  Game g;
  bool eff = false;
  auto f = [&](Game &g) {
    g.pass({Game::att(1)}, {}, 0, false, true, eff);
    g.eye(1, 1);
    g.eye(2, 5);
  };
  g.run(60, f);
  ASSERT_EQ(g.sides[0], 1);
  eff = true;
  f(g);
  EXPECT_EQ(g.t.stats().miss, 1u);
  g.submit();
  g.run(100, f);
  EXPECT_EQ(g.sides[0], 3);
  EXPECT_EQ(g.t.stats().miss, 1u);
}

TEST(VrDualInter, TooManyWrongGuessesTurnItOff) {
  Game g;
  for (uint64_t k = 0; k < kMaxMiss + 4 && !g.t.off(); k++) {
    const uint64_t a = 1000 + k * 2;
    g.run(40, [&](Game &g) {
      g.pass({Game::att(a)}, {});
      g.eye(1, a);
      g.eye(2, 5);
    });
    g.eye(2, a);  // 右眼讀了只有左眼畫的
    g.submit();
  }
  EXPECT_TRUE(g.t.off());
  EXPECT_EQ(g.t.stats().miss, kMaxMiss);
  EXPECT_TRUE(g.t.on());  // 補救那一幀還要走完
  g.submit();
  EXPECT_FALSE(g.t.on());
}

TEST(VrDualInter, DisableHealsWhatWasSplit) {
  Game g;
  g.run(90, bowling);
  g.t.disable();
  EXPECT_TRUE(g.t.healing());
  g.sides.clear();
  bowling(g);
  EXPECT_EQ(g.sides, (std::vector<uint8_t> {3, 3, 3, 3, 3, 3, 3}));
  g.submit();
  g.submit();
  EXPECT_FALSE(g.t.on());

  Game fresh;  // 還沒分過：直接停，不必補救
  fresh.run(3, bowling);
  fresh.t.disable();
  EXPECT_FALSE(fresh.t.healing());
  EXPECT_FALSE(fresh.t.on());
}

// 這一層不能只給一張卡（occlusion query 進行中、第二張卡沒在錄…）：照畫兩張，內容也算兩張都對
TEST(VrDualInter, MaySplitFalseDrawsBoth) {
  Game g;
  g.run(60, bowling);
  Ctx x;
  Att a = Game::att(9);
  g.t.begin(x, &a, 1, 0, false, 1, true);
  a = Game::att(1);
  const Att two[2] = {Game::att(1), Game::att(2)};
  EXPECT_EQ(g.t.begin(x, two, 2, 0, false, 1, false), 3);
  EXPECT_EQ(g.t.valid_of(1), 3);
}

TEST(VrDualInter, DestroyedImageForgetsItsPasses) {
  Game g;
  g.run(60, bowling);
  ASSERT_EQ(g.sides[1], 1);
  g.t.gone(1);
  g.sides.clear();
  bowling(g);  // 同一個 handle 值、可能是別的東西：重新學
  EXPECT_EQ(g.sides[1], 3);
  EXPECT_EQ(g.sides[4], 3);
  EXPECT_EQ(g.t.stats().miss, 0u);
}

TEST(VrDualInter, ClearResetsValidity) {
  Game g;
  g.run(60, bowling);
  EXPECT_EQ(g.t.valid_of(3), 2);
  g.t.cleared(3);
  EXPECT_EQ(g.t.valid_of(3), 3);
}

// 載入畫面不交幀、一直畫：節點表不會無限長大，也不會因為重學就把不對的內容當成對的
TEST(VrDualInter, EndlessFrameIsBounded) {
  Game g;
  g.run(60, bowling);
  ASSERT_EQ(g.t.valid_of(3), 2);
  for (uint32_t i = 0; i < kMaxFrameNodes * 3; i++) g.pass({Game::att(5)}, {});
  EXPECT_LE(g.t.summary().keys, kMaxKeys);
  EXPECT_EQ(g.t.valid_of(3), 2);
  g.eye(1, 3);
  EXPECT_EQ(g.t.stats().miss, 1u);
}

// LOAD，但第一筆 draw 之前用 vkCmdClearAttachments 整張清掉：右眼不需要左眼的內容。只清一部分就還是要
TEST(VrDualInter, ClearBeforeFirstDrawCutsTheCarryOver) {
  for (int whole = 0; whole < 2; whole++) {
    Game g;
    g.run(90, [&](Game &g) {
      for (int e = 1; e <= 2; e++) {
        g.layer({Game::att(1, true)}, {}, 1, false, 1, whole);
        g.eye(e, 1);
      }
    });
    EXPECT_EQ(g.sides, whole ? (std::vector<uint8_t> {1, 3, 2, 3}) : (std::vector<uint8_t> {3, 3, 3, 3})) << whole;
    EXPECT_EQ(g.t.stats().miss, 0u);
  }
}

// 畫過之後才清：已經畫上去的那些 draw 用到了舊內容
TEST(VrDualInter, ClearAfterDrawDoesNotCut) {
  Game g;
  g.run(90, [](Game &g) {
    for (int e = 1; e <= 2; e++) {
      Ctx x;
      const Att a = Game::att(1, true);
      g.sides.push_back(g.t.begin(x, &a, 1, 0, false, 1, true, true));
      g.t.draw(x, false);
      g.t.clear_att(x, 1, true);
      g.t.end(x);
      g.eye(e, 1);
    }
  });
  EXPECT_EQ(g.sides, (std::vector<uint8_t> {3, 3, 3, 3}));
}

// 後處理綁著場景的深度（LOAD）但沒開深度測試：沒讀也沒寫，左右眼不會因此串在一起
TEST(VrDualInter, BoundButUnusedDepthIsIgnored) {
  for (int uses = 0; uses < 2; uses++) {
    Game g;
    g.run(90, [&](Game &g) {
      for (int e = 1; e <= 2; e++) {
        g.layer({Game::att(1), Game::depth(2)}, {}, 3, uses);
        g.eye(e, 1);
      }
    });
    EXPECT_EQ(g.sides, uses ? (std::vector<uint8_t> {3, 3, 3, 3}) : (std::vector<uint8_t> {1, 3, 2, 3})) << uses;
  }
}

// §REVIEW-1223：DXVK 的 MSAA resolve 是一層只有開跟關的繪圖層，沒有 draw 也讀了整張來源
TEST(VrDualInter, ResolveOnlyLayerReadsTheSource) {
  Game g;
  g.run(90, [](Game &g) {
    for (int e = 1; e <= 2; e++) {
      Att src = Game::att(1, true), dst = Game::att(2);
      src.now = dst.now = true;
      g.layer({Game::att(1)}, {});  // 場景畫進多重取樣的貼圖
      g.layer({src, dst}, {}, 0);  // resolve
      g.layer({Game::att(3)}, {2});
      g.eye(e, 3);
    }
  });
  EXPECT_EQ(g.sides, (std::vector<uint8_t> {1, 1, 1, 3, 2, 2, 2, 3}));
  EXPECT_EQ(g.t.valid_of(2), 2);  // 目標跟著來源，只在畫它的那張卡是對的
  EXPECT_EQ(g.t.stats().miss, 0u);
}

// 深度在這一層開始時清掉（模板保留，所以不算整張蓋掉），draw 都沒開深度測試：清掉就是寫了，後面讀到的是這一層的結果
TEST(VrDualInter, ClearedDepthIsWrittenWithoutADraw) {
  Game g;
  g.run(90, [](Game &g) {
    Att d = Game::depth(10);
    d.now = true;
    g.layer({Game::att(1), d}, {}, 1, false);
    g.eye(1, 1);
    g.layer({Game::att(5), Game::depth(10)}, {}, 1, true);  // 兩眼共用
    g.eye(1, 5);
    g.eye(2, 5);
  });
  EXPECT_EQ(g.sides.front(), 3);
  EXPECT_EQ(g.t.stats().miss, 0u);
}

// 沒有 draw 碰到的附件：內容是誰的、在哪張卡是對的都照舊；後面真的讀到時照樣抓得到
TEST(VrDualInter, UntouchedAttachmentKeepsItsState) {
  Game g;
  g.run(60, bowling);
  ASSERT_EQ(g.t.valid_of(2), 2);
  g.layer({Game::att(50), Game::depth(2)}, {}, 1, false);
  g.layer({Game::att(3, true)}, {}, 0);
  EXPECT_EQ(g.t.valid_of(50), 3);
  EXPECT_EQ(g.t.valid_of(2), 2);
  EXPECT_EQ(g.t.valid_of(3), 2);
  EXPECT_EQ(g.t.stats().miss, 0u);
  g.eye(1, 3);
  EXPECT_EQ(g.t.stats().miss, 1u);
}

// 唯讀的深度：讀到（那張卡的深度要對），但不會變成深度的作者
TEST(VrDualInter, ReadOnlyDepthIsReadNotWritten) {
  Game g;
  g.run(90, [](Game &g) {
    g.pass({Game::att(2)}, {});  // 兩眼共用的深度
    for (int e = 1; e <= 2; e++) {
      g.layer({Game::att(1), Game::depth(2, true, true)}, {}, 1, true);
      g.eye(e, 1);
    }
  });
  EXPECT_EQ(g.sides, (std::vector<uint8_t> {3, 1, 3, 2, 3}));
  EXPECT_EQ(g.t.valid_of(2), 3);
  EXPECT_EQ(g.t.stats().miss, 0u);
}

// probe 的診斷：第二眼怎麼開始、被什麼擋住；以及「多會一種判斷的話分得到多少」
TEST(VrDualInter, DiagnosticsNameTheCarryOver) {
  Game g;
  g.t = Tracker(Mode::Probe);
  g.t.enable_diag();
  uint64_t key = 0;
  auto f = [&](Game &g) {
    for (int e = 1; e <= 2; e++) {
      Ctx x;
      Att a = Game::att(1, true);
      a.layout = 7;
      g.t.begin(x, &a, 1, 0, false, 1, true, true);
      if (e == 2) key = x.key;
      g.t.note_draw(x, 3, 1, 1);
      g.t.draw(x, false);
      g.t.end(x, 5);
      g.eye(e, 1);
    }
  };
  g.run(60, f);
  const auto both = g.t.both_images();
  ASSERT_TRUE(both.count(1));
  const ImgDiag *d = g.t.diag()->find(1);
  ASSERT_NE(d, nullptr);
  EXPECT_EQ(d->w[0], 60u);
  EXPECT_EQ(d->w[1], 60u);
  EXPECT_EQ(d->keep_this, 60u);
  EXPECT_EQ(d->keep_prev, 59u);
  EXPECT_EQ(d->second.how, Touch::Pass);
  EXPECT_TRUE(d->second.keeps);
  EXPECT_EQ(d->second.layout, 7u);
  EXPECT_EQ(d->second.vtx, 3u);
  EXPECT_EQ(d->second.blend, 1);
  EXPECT_EQ(d->second.key, key);

  EXPECT_EQ(g.t.what_if(0).dboth, 10u);
  EXPECT_EQ(g.t.what_if(1).dboth, 10u);  // 還沒量
  EXPECT_EQ(g.t.what_if(2).dleft, 5u);
  EXPECT_EQ(g.t.what_if(2).dright, 5u);
  EXPECT_EQ(g.t.cover_of(key), -1);
  Ctx x;
  const Att a = Game::att(1, true);
  g.t.begin(x, &a, 1, 0, false, 1, true, true);
  EXPECT_TRUE(g.t.want_cover(x));
  EXPECT_FALSE(g.t.want_cover(x));  // 同一個節點隔幾幀才再量
  g.t.cover(x.key, 100, 100);
  g.t.cover(key, 100, 100);
  EXPECT_EQ(g.t.cover_of(key), 1000);
  EXPECT_EQ(g.t.what_if(1).dleft, 5u);
  EXPECT_EQ(g.t.what_if(1).dright, 5u);
  g.t.cover(key, 99, 100);  // 有一次沒蓋滿就不算
  EXPECT_EQ(g.t.cover_of(key), 990);
  EXPECT_EQ(g.t.what_if(1).dboth, 5u);
  g.t.next_window();
  EXPECT_EQ(g.t.what_if(0).dboth, 0u);
  g.t.gone(1);
  EXPECT_EQ(g.t.diag()->find(1), nullptr);
}

namespace {
  // 2026-12-23 在兩張相同的卡上量到的一款遊戲（Unity 內建管線經 DXVK）的樣子，照它的統計一層一層排出來：
  //   反射兩張（兩眼都取樣）→ 每眼：場景（兩組 HDR 目標隔幀輪流、整張清掉）→ 亮部 → 六級縮小模糊（每級兩張小圖、三層）→ 合成 → 眼睛貼圖，
  //   最後桌面鏡像。後處理的 14 張貼圖兩眼共用、沒有清就用滿版四邊形直接蓋上去（保留另一眼的內容）。
  struct SharedBloom {
    enum Extra { Plain, RareReader, RightReadsLeft, ComputeReadsLeft, DesktopReadsLeft };
    static constexpr uint64_t kComposite = 3, kBright = 4;
    Tracker t {Mode::Probe};
    int f = 0;
    Extra extra = Plain;
    bool full = true;  // 滿版四邊形真的蓋滿
    // 切斷：量到的結果晚 kLate 幀才回來，那時才決定那一幀送不送
    static constexpr int kLate = 2;
    struct Q {
      uint64_t frame, key, sig, got;
      bool claim;
    };
    std::deque<Q> qs;
    std::vector<bool> sent;  // 第 n 幀送了沒（從 0 起）
    std::vector<bool> taint;
    uint64_t hole = 0, odd = 0;  // 右眼這張的四邊形：真的沒蓋滿（錄製時看不出來）、頂點數變了
    void deliver(uint64_t upto) {
      for (; !qs.empty() && qs.front().frame <= upto; qs.pop_front()) {
        const Q &q = qs.front();
        if (q.claim) t.cut_result(q.key, q.got, 100);
        else t.cover(q.key, q.got, 100, q.sig);
      }
      sent.push_back(t.may_send(upto) && !taint[upto - 1]);
    }
    std::map<uint64_t, uint8_t> sides;  // 這一幀第一次畫每張貼圖的那一層分給誰（右眼的加 1000）
    int eye_now = 1;

    void layer(std::vector<Att> o, std::vector<uint64_t> in, uint32_t draws, int eye = 0, bool desktop = false) {
      Ctx x;
      const uint8_t side = t.begin(x, o.data(), (int) o.size(), eye, desktop, 1, true, true);
      sides.emplace(o[0].img + (eye_now == 2 ? 1000 : 0), side);
      const bool q = t.want_cover(x), second = eye_now == 2 && eye == 0;
      const uint64_t key = x.key, sig = !q ? 0 : second && o[0].img == odd ? 3 : 6;
      t.note_draw(x, 6, 1, 1);
      const bool claim = t.draw(x, false, sig);
      for (uint64_t i : in) t.read(x, i, kByOpaque);
      t.end(x, draws);
      const uint64_t got = full && !(second && o[0].img == hole) ? 100 : 99;
      if (q && t.mode() == Mode::Split) qs.push_back({t.frame(), key, sig, got, claim});
      else if (q) t.cover(key, got, 100);
      bad_now = bad_now || t.healing();
    }
    bool bad_now = false;
    void frame() {
      f++;
      sides.clear();
      eye_now = 1;
      const Att depth17 = Game::depth(17, false), depth19 = Game::depth(19, false), depth20 = Game::depth(20, false);
      layer({Game::att(18), depth17}, {}, 5);
      layer({Game::att(1), depth19}, {18}, 1);
      layer({Game::att(18), depth17}, {}, 5);
      layer({Game::att(2), depth20}, {18}, 1);
      const uint64_t hdr = 21 + 2 * (f & 1);
      for (int e = 1; e <= 2; e++) {
        eye_now = e;
        if (e == 2) t.cleared(hdr), t.cleared(hdr + 1);
        layer({Game::att(hdr), Game::depth(hdr + 1, false)}, {1, 2}, e == 1 ? 110 : 113);
        layer({Game::att(kBright, true)}, {hdr}, 1);
        std::vector<uint64_t> all {hdr};
        for (uint64_t from = kBright, a = 5; a <= 15; from = a, a += 2) {
          std::vector<uint64_t> in {from};
          if (extra == RightReadsLeft && e == 2 && a == 5) in.push_back(kComposite);
          layer({Game::att(a, true)}, in, 1);
          layer({Game::att(a + 1, true)}, {a}, 1);
          layer({Game::att(a, true)}, {a + 1}, 1);
          all.push_back(a);
        }
        layer({Game::att(kComposite, true)}, all, 1);
        std::vector<uint64_t> last {kComposite};
        if (e == 1) {
          Ctx none;
          if (extra == ComputeReadsLeft) t.read(none, kComposite, kByCompute);
          if (extra == DesktopReadsLeft) layer({Game::att(kWin, false, false)}, {kComposite}, 1, 0, true);
          // 每隔幾秒才出現一次的一層，輸出也隔幀輪流用兩張
          if (extra == RareReader && f % 211 < 2) layer({Game::att(40 + (f & 1))}, {kComposite}, 1), last.push_back(40 + (f & 1));
        }
        layer({Game::att(e == 1 ? kEyeL : kEyeR, true, false)}, last, 2, e);
      }
      layer({Game::att(60)}, {kEyeL}, 1);
      layer({Game::att(61 + (f & 1))}, {60}, 1);
      layer({Game::att(kWin, false, false)}, {61u + (f & 1)}, 1, 0, true);
      t.copy(kEyeL, Game::att(kSc, false, false), 1, false, true, 1);
      t.submit_eyes(1);
      t.copy(kEyeR, Game::att(kSc, false, false), 2, false, true, 1);
      taint.push_back(bad_now || t.healing());
      bad_now = false;
      const uint64_t now = t.frame();
      t.submit_eyes(2);
      if (now > kLate) deliver(now - kLate);
    }
    void run(int n) {
      for (int i = 0; i < n; i++) frame();
    }
  };
}  // namespace

// 那份統計是 known=53 both=48 left=3 learning=2、把接著畫的都切掉之後右眼整串分得開而左眼整串分不開，而且沒有記到任何原因。
// 能同時得到這些數字的只有「左眼最後一層的輸出偶爾被一個很少出現的層讀走」：它學滿 30 次之前一律當成兩眼都要，
// 每隔幾秒才出現一次就永遠學不滿，讀到的整串都被綁住。其他原因（右眼讀、compute、桌面視窗）都會留下名字，或擋的是別的東西
TEST(VrDualInter, RareReaderDoesNotHoldBackAWholeEye) {
  for (int e = SharedBloom::Plain; e <= SharedBloom::DesktopReadsLeft; e++) {
    SharedBloom g;
    g.extra = (SharedBloom::Extra) e;
    g.t.enable_diag();
    g.run(300);
    g.t.next_window();
    g.run(1700);
    SCOPED_TRACE(e);
    const Summary s = g.t.summary();
    EXPECT_EQ(s.keys, e == SharedBloom::RareReader ? 53u : 51u);
    EXPECT_EQ(s.learning, 0u);
    const WhatIf now = g.t.what_if(0), cut = g.t.what_if(1), all = g.t.what_if(2);
    EXPECT_EQ(now.dleft, 2u);  // 桌面鏡像那兩層
    EXPECT_EQ(now.dright, 0u);
    EXPECT_EQ(now.dboth, 275u);  // 5+1+5+1、110+20、113+20
    // 反射 12 筆兩眼都要；右眼整串 133 筆只給第二張卡
    EXPECT_EQ(cut.dright, 133u);
    const bool held = e == SharedBloom::RightReadsLeft || e == SharedBloom::ComputeReadsLeft;
    EXPECT_EQ(cut.dleft, held ? 2u : 132u);
    EXPECT_EQ(cut.dboth, held ? 142u : 12u);
    EXPECT_EQ(all.dleft, cut.dleft);
    // 擋住的是誰，直接說得出來
    const auto why = g.t.why(1);
    ASSERT_FALSE(why.empty());
    if (e == SharedBloom::ComputeReadsLeft) {
      EXPECT_EQ(why[0].side[1].root, kRootCompute);
      EXPECT_EQ(why[0].side[1].img, SharedBloom::kComposite);
    } else if (e == SharedBloom::RightReadsLeft) {
      EXPECT_EQ(why[0].side[0].root, kRootEyeL);
      EXPECT_EQ(why[0].side[1].root, kRootEyeR);
      EXPECT_EQ(why[0].draws, 142u);  // 左眼整串 130 筆與反射 12 筆：起點一樣
      EXPECT_EQ(g.t.diag()->find(SharedBloom::kComposite)->read_other, 1700u);
    } else {
      EXPECT_EQ(why.size(), 1u);
      EXPECT_EQ(why[0].draws, 12u);
      EXPECT_EQ(why[0].side[0].root, kRootEyeL);
      EXPECT_EQ(why[0].side[1].root, kRootEyeR);
    }
  }
}

// 很少出現的層自己還沒看清楚的那段時間：說得出是它擋的、出現過幾次
TEST(VrDualInter, WhyNamesTheReaderThatIsStillUnknown) {
  Game g;
  int n = 0;
  auto f = [&](Game &g) {
    g.layer({Game::att(1)}, {}, 4);
    if (n++ == 100) g.layer({Game::att(7)}, {1});
    g.eye(1, 1);
    g.eye(2, 5);
  };
  g.run(100, f);
  EXPECT_EQ(g.sides[0], 1);
  g.run(5, f);
  ASSERT_FALSE(g.t.why(0).empty());
  g.run(10, f);
  for (const Why &w : g.t.why(0)) {
    EXPECT_EQ(w.side[1].root, kRootLearning);
    EXPECT_NE(w.side[1].times, 0u);
  }
  g.run(40, f);
  EXPECT_EQ(g.sides[0], 1);  // 那一層的輸出沒有人讀：不擋
  EXPECT_TRUE(g.t.why(0).empty());
  EXPECT_EQ(g.t.stats().miss, 0u);
}

// 載入畫面時右眼讀過左眼那張，之後再也沒有：不可以一輩子記著。忘掉之後真的又讀到，照樣當場抓到
TEST(VrDualInter, ReadsThatStoppedHappeningAreForgotten) {
  for (int direct = 0; direct < 2; direct++) {
    Game g;
    bool cross = true;
    auto f = [&](Game &g) {
      g.pass({Game::att(1)}, {});
      g.eye(1, 1);
      g.pass({Game::att(2)}, cross && !direct ? std::vector<uint64_t> {1} : std::vector<uint64_t> {});
      if (cross && direct) g.pass({Game::att(kEyeR, true, false)}, {2, 1}, 2);
      else g.eye(2, 2);
    };
    g.run(100, f);
    EXPECT_EQ(g.sides[0], 3) << direct;
    cross = false;
    g.run(300, f);
    EXPECT_EQ(g.sides[0], 3) << direct;  // 還沒過期
    g.run((int) (kPruneFrames + kResolveEvery + kLearn), f);
    EXPECT_EQ(g.sides[0], 1) << direct;
    EXPECT_EQ(g.sides[2], 2) << direct;
    EXPECT_EQ(g.t.stats().miss, 0u);
    cross = true;
    g.run(1, f);
    EXPECT_EQ(g.t.stats().miss, 1u);
    EXPECT_TRUE(g.t.healing());
  }
}

namespace {
  // 每張圖在兩張卡上各是第幾版：一眼讀到比最新版舊的，就是看到舊內容
  struct Seen {
    Game g;
    std::map<uint64_t, std::array<uint64_t, 3>> v;
    long wrong = 0, held = 0;
    bool ok = true;

    void draw(uint64_t img, std::vector<uint64_t> in = {}) {
      const uint8_t e = g.pass({Game::att(img)}, in);
      auto &a = v[img];
      a[0]++;
      for (int c = 1; c <= 2; c++) {
        bool fresh = e & c;
        for (uint64_t i : in) fresh = fresh && v[i][c] == v[i][0];
        if (fresh) a[c] = a[0];
      }
    }
    void eye(int e, std::vector<uint64_t> in) {
      g.pass({Game::att(e == 1 ? kEyeL : kEyeR, true, false)}, in, e);
      for (uint64_t i : in) ok = ok && v[i][e] == v[i][0];
    }
    void submit() {
      if (g.t.healing()) held++;
      else if (!ok) wrong++;
      ok = true;
      g.submit();
    }
  };
}  // namespace

// 右眼每 12 秒才讀一次左眼每幀都在讀的那張：讀到的那一次會猜錯、停送兩對，但不可以因為整場累計就永久停用
TEST(VrDualInter, MissesFarApartDoNotTurnItOff) {
  Seen s;
  for (uint64_t scene = 0; scene < 24; scene++) {
    const uint64_t b = 1000 + scene * 10, before = s.g.t.stats().split_a + s.g.t.stats().split_b;
    for (int f = 0; f < 2400; f++) {
      s.draw(b + 1);
      s.eye(1, {b + 1});
      s.draw(b + 2);
      s.eye(2, f < 100 || f % 1080 == 0 ? std::vector<uint64_t> {b + 2, b + 1} : std::vector<uint64_t> {b + 2});
      s.submit();
    }
    EXPECT_FALSE(s.g.t.off()) << scene;
    EXPECT_GT(s.g.t.stats().split_a + s.g.t.stats().split_b - before, 2000u) << scene;
    for (uint64_t i = 1; i <= 2; i++) s.g.t.gone(b + i);
  }
  EXPECT_EQ(s.wrong, 0);
  EXPECT_GT(s.g.t.stats().miss, kMaxMiss);  // 真的猜錯過這麼多次，才算測到「不累計」
}

// 猜錯之後只重畫兩幀。隔很久才重畫一次的貼圖不會剛好在那兩幀重畫，猜錯就一直是舊內容，所以讀過它的關係不可以忘
TEST(VrDualInter, RarelyRedrawnContentIsNeverShownOld) {
  for (int gap : {90, 450})
    for (int depth = 0; depth < 3; depth++) {  // 0：自己畫；1：讀另一張同樣很少重畫的；2：讀另一張每幀重畫的
      SCOPED_TRACE(gap * 10 + depth);
      Seen s;
      const int away = std::max(gap * 40, 3600);
      for (int f = 0; f < 450 + away + 1500; f++) {
        const bool redraw = f % gap == 0;
        if (depth == 2 || (depth == 1 && redraw)) s.draw(21);
        if (redraw) s.draw(22, depth ? std::vector<uint64_t> {21} : std::vector<uint64_t> {});
        s.eye(1, {22});
        s.eye(2, f < 450 || f >= 450 + away + gap / 3 ? std::vector<uint64_t> {22} : std::vector<uint64_t> {});
        s.submit();
      }
      EXPECT_EQ(s.wrong, 0);
    }
}

// 切斷：每一層都量滿 kCovTrust 次之後才分。左眼整串只在第一張卡、右眼整串只在第二張卡，反射兩張都要
TEST(VrDualInter, MeasuredFullCoverDrawsAreCut) {
  SharedBloom g;
  g.t = Tracker(Mode::Split, true);
  g.extra = SharedBloom::RareReader;
  g.run(kCovTrust);
  EXPECT_EQ(g.t.stats().cuts, 0u);
  g.run(120);
  const uint64_t before = g.t.stats().cuts;
  g.run(1);
  EXPECT_EQ(g.t.stats().cuts - before, 28u);  // 每眼 14 張第一次碰到的共用貼圖
  for (const auto &[img, side] : g.sides) {
    const uint64_t i = img % 1000;
    if (i == SharedBloom::kComposite || (i >= SharedBloom::kBright && i <= 16) || i >= 21) EXPECT_EQ(side, i >= 100 ? 3 : i >= 60 ? 1 : img < 1000 ? 1 : 2) << img;
    else if (img < 1000) EXPECT_EQ(side, 3) << img;
  }
  const Summary s = g.t.summary();
  EXPECT_EQ(s.cut, 28u);
  EXPECT_EQ(s.cut_learn, 0u);
  EXPECT_EQ(s.cut_never, 0u);
  g.run(500);
  EXPECT_EQ(g.t.stats().miss, 0u);
  EXPECT_EQ(g.t.stats().cut_fail, 0u);
  EXPECT_EQ(std::count(g.sent.begin(), g.sent.end(), false), 0);
  // 沒開切斷：同一款遊戲一筆都分不到
  SharedBloom n;
  n.t = Tracker(Mode::Split);
  n.run(140);
  EXPECT_EQ(n.t.stats().cuts, 0u);
  EXPECT_EQ(n.sides.at(SharedBloom::kComposite), 3);
  EXPECT_EQ(n.sides.at(1000 + SharedBloom::kComposite), 3);
}

constexpr size_t kLong = kPruneFrames + 300;  // 比「太久沒發生的讀取會忘掉」還久

// 猜錯：錄製時看起來都對，畫完才量到沒蓋滿。那一幀不送、之後已經錄好的也不送，兩張卡都重畫過才恢復；只有那一層不再切
TEST(VrDualInter, DrawThatDidNotCoverIsNeverSent) {
  SharedBloom g;
  g.t = Tracker(Mode::Split, true);
  g.run(kLong);
  EXPECT_EQ(g.sides.at(1000 + SharedBloom::kComposite), 2);
  g.hole = SharedBloom::kComposite;
  g.run(1);  // 第 kLong＋1 幀露出了舊內容
  g.hole = 0;
  g.run(60);
  EXPECT_EQ(g.t.stats().cut_fail, 1u);
  EXPECT_TRUE(g.t.cutting());
  EXPECT_EQ(g.t.summary().cut_never, 1u);
  EXPECT_EQ(g.sides.at(SharedBloom::kComposite), 3);  // 右眼那一層讀得到左眼的：左眼這一串兩張卡都畫
  EXPECT_EQ(g.sides.at(1000 + SharedBloom::kComposite), 2);
  EXPECT_EQ(g.sides.at(1009), 2);
  EXPECT_EQ(g.t.stats().miss, 0u);  // 沒有別的節點因此被記成猜錯
  EXPECT_EQ(g.t.summary().bad, 0u);
  // ＋1 露出來；結果在 ＋3 錄完時才知道，＋4、＋5 補救
  for (size_t f = kLong - 10; f < g.sent.size(); f++) EXPECT_EQ(g.sent[f - 1], f <= kLong || f > kLong + 5) << f;
}

// 連續錯太多次整場不再切；隔很久才錯一次的不累計。同一次補救裡一起錯的算一次
TEST(VrDualInter, ManyWrongCutsInARowTurnItOff) {
  for (const bool apart : {false, true}) {
    SharedBloom g;
    g.t = Tracker(Mode::Split, true);
    g.run(kLong);
    uint32_t n = 0;
    for (uint64_t img = SharedBloom::kBright; n + 1 < kMaxCutWrong; img++, n++) {
      g.hole = img;
      g.run(2);
      g.hole = 0;
      g.run(apart ? (int) kLong : 40);
      EXPECT_TRUE(g.t.cutting()) << n;
    }
    g.hole = SharedBloom::kComposite;
    g.run(1);
    g.hole = 0;
    g.run(40);
    EXPECT_EQ(g.t.cutting(), apart);
    EXPECT_EQ(g.t.stats().miss, 0u);
    EXPECT_EQ(g.t.summary().bad, 0u);
  }
}

// 隔很多幀才重畫的內容：切錯時補救的那兩幀重畫不到它，所以就算蓋它的那一層量起來都是滿的，它還是兩張卡都畫
TEST(VrDualInter, SlowContentUnderACutIsDrawnOnBoth) {
  for (const int every : {1, 2, 5}) {
    Game g;
    g.t = Tracker(Mode::Split, true);
    int n = 0;
    auto f = [&](Game &g) {
      const bool now = n++ % every == 0;
      g.pass({Game::att(7)}, {});
      if (now) g.pass({Game::att(1)}, {});
      g.eye(1, now ? 1 : 7);
      Ctx x;
      const Att a = Game::att(1, true);
      g.t.begin(x, &a, 1, 0, false, 1, true, true);
      const uint64_t key = x.key, sig = g.t.want_cover(x) ? 6 : 0;
      if (g.t.draw(x, false, sig)) g.t.cut_result(key, 100, 100);
      else if (sig) g.t.cover(key, 100, 100, sig);
      g.t.end(x, 1);
      g.eye(2, 1);
    };
    g.run(300, f);
    while (n % every != 1 % every) g.run(1, f);
    EXPECT_GT(g.t.stats().cuts, 0u);
    EXPECT_EQ(g.sides[1], every > kHealFrames ? 3 : 1) << every;
    EXPECT_EQ(g.t.stats().miss, 0u);
  }
}

// 猜錯的另一種：錄製當下就看得出這次不符合（頂點數變了）。只有那個節點不再切，其他照舊
TEST(VrDualInter, DrawThatNoLongerQualifiesIsReadHonestly) {
  SharedBloom g;
  g.t = Tracker(Mode::Split, true);
  g.run(kLong);
  g.odd = 9;
  g.run(1);
  EXPECT_EQ(g.t.stats().cut_broken, 1u);
  g.run(100);
  EXPECT_TRUE(g.t.cutting());
  EXPECT_EQ(g.t.stats().cut_fail, 0u);
  EXPECT_EQ(g.t.stats().cut_broken, 1u);
  EXPECT_EQ(g.t.summary().bad, 0u);
  EXPECT_EQ(g.t.summary().cut_never, 1u);
  // 右眼那一層老實算讀到左眼的：左眼那一層與它的上游兩張卡都要；右眼自己與後面照樣只要第二張卡
  EXPECT_EQ(g.sides.at(9), 3);
  EXPECT_EQ(g.sides.at(1009), 2);
  EXPECT_EQ(g.sides.at(SharedBloom::kComposite), 1);
  EXPECT_EQ(g.sides.at(1000 + SharedBloom::kComposite), 2);
  for (size_t f = kLong - 10; f < g.sent.size(); f++) EXPECT_EQ(g.sent[f - 1], f <= kLong || f > kLong + 2) << f;
}

// 切斷的層沒有真的讀，但「它用 LOAD 開始」不可以忘：補救的那兩幀它剛好沒出現，之後才出現時，寫的那一層要已經改回兩張卡都畫
TEST(VrDualInter, StoppingTheCutRemembersWhoKeepsOldContent) {
  Game g;
  g.t = Tracker(Mode::Split, true);
  int n = 0;
  auto over = [&](Game &g, uint64_t img) {
    Ctx x;
    const Att a = Game::att(img, true);
    const uint8_t s = g.t.begin(x, &a, 1, 0, false, 1, true, true);
    const uint64_t key = x.key, sig = g.t.want_cover(x) ? 6 : 0;
    if (g.t.draw(x, false, sig)) g.t.cut_result(key, 100, 100);
    else if (sig) g.t.cover(key, 100, 100, sig);
    g.t.end(x, 1);
    return s;
  };
  auto f = [&](Game &g) {
    const bool rare = n++ % 5 == 0;
    g.pass({Game::att(1)}, {});
    g.pass({Game::att(5)}, {});
    g.pass({Game::att(kEyeL, true, false)}, {1, 5}, 1);
    over(g, 5);
    if (rare) over(g, 1);
    g.eye(2, rare ? 1 : 5);
  };
  g.run((int) kLong + 2, f);
  EXPECT_EQ(g.sides[0], 1);
  EXPECT_EQ(g.sides[1], 1);
  ASSERT_EQ(n % 5, 2);
  g.run(1, f);
  g.t.cut_stop();
  EXPECT_FALSE(g.t.cutting());
  g.run(100, f);
  EXPECT_EQ(g.t.stats().miss, 0u);
  EXPECT_EQ(g.t.summary().bad, 0u);
  EXPECT_EQ(g.sides[0], 3);
  EXPECT_EQ(g.sides[1], 3);
}

// 只清一部分也是一樣：舊內容還看得到
TEST(VrDualInter, PartialClearWithdrawsTheCut) {
  Game g;
  g.t = Tracker(Mode::Split, true);
  bool part = false;
  bool healed = false;
  auto f = [&](Game &g) {
    for (int e = 1; e <= 2; e++) {
      Ctx x;
      const Att a = Game::att(1, true);
      const uint8_t s = g.t.begin(x, &a, 1, 0, false, 1, true, true);
      g.sides.push_back(s);
      if (part && e == 2) g.t.clear_att(x, 1, false);
      const uint64_t key = x.key, sig = g.t.want_cover(x) ? 6 : 0;
      if (g.t.draw(x, false, sig)) g.t.cut_result(key, 100, 100);
      else if (sig) g.t.cover(key, 100, 100, sig);
      g.t.end(x, 1);
      healed = healed || g.t.healing();
      g.eye(e, 1);
    }
  };
  g.run(100, f);
  EXPECT_EQ(g.sides[0], 1);
  EXPECT_EQ(g.sides[2], 2);
  EXPECT_FALSE(healed);
  part = true;
  g.run(1, f);
  EXPECT_TRUE(healed);
  g.run(100, f);
  EXPECT_EQ(g.sides[0], 3);  // 右眼看得到左眼留下的
  EXPECT_EQ(g.sides[2], 2);
  EXPECT_EQ(g.t.summary().bad, 0u);
}

// 還沒相信之前只要量到一次沒蓋滿，就永遠不切；量的是另一種 draw 的結果不算數
TEST(VrDualInter, NeverTrustedUnlessEveryMeasurementIsFull) {
  SharedBloom g;
  g.t = Tracker(Mode::Split, true);
  g.run(10);
  g.full = false;
  g.run(1);
  g.full = true;
  g.run(200);
  EXPECT_EQ(g.t.stats().cuts, 0u);
  EXPECT_EQ(g.t.summary().cut_never, 28u);
  EXPECT_TRUE(g.t.cutting());  // 沒有猜錯過，只是用不上

  Tracker t(Mode::Split, true);
  Ctx x;
  const Att a = Game::att(1, true);
  auto layer = [&](uint64_t sig) {
    t.begin(x, &a, 1, 0, false, 1, true, true);
    const uint64_t key = x.key;
    const bool c = t.want_cover(x) && t.draw(x, false, sig);
    t.draw(x, false);
    t.end(x);
    return std::pair {key, c};
  };
  for (int f = 0; f < 60; f++) {
    for (int e = 1; e <= 2; e++) {
      const auto [key, c] = layer(f % 20 < 15 ? 4 : 6);  // 每種都連不到 kCovTrust 次
      EXPECT_FALSE(c);
      t.cover(key, 100, 100, 6);
      Ctx eye;
      const Att out = Game::att(e == 1 ? kEyeL : kEyeR, true, false);
      t.begin(eye, &out, 1, e, false, 1, false);
      t.read(eye, 1);
    }
    t.submit_eyes(3);
  }
}

TEST(VrDualInter, CutSlotsAreReadOnlyAfterTheirSubmissionFinished) {
  CutSlots q;
  std::set<uint64_t> done;  // 做完的送出
  std::map<std::pair<bool, int>, uint64_t> res;  // 格子裡現在讀得到的值（上一次的也讀得到）
  std::vector<std::pair<uint64_t, uint64_t>> got;  // (key, 樣本數)
  auto poll = [&](uint64_t frame) {
    q.poll(frame, [&](bool, uint64_t seq) { return done.count(seq) != 0; },
      [&](bool c, int i, uint64_t *v) { return res.count({c, i}) ? (*v = res[{c, i}], true) : false; }, [&](const CutSlots::Slot &s, bool, uint64_t v) { got.push_back({s.key, v}); });
  };
  const auto a = q.take(true, 11, 1), b = q.take(false, 12, 1);
  q.measure(a, 6, 100, true);
  q.measure(b, 6, 100, false);
  res[{true, a.i}] = 100, res[{false, b.i}] = 100;  // 上一次留下來的「蓋滿」
  EXPECT_FALSE(q.pending(99));  // 還沒送
  EXPECT_TRUE(q.sent(a, 7, true));
  EXPECT_TRUE(q.sent(b, 7, true));
  EXPECT_FALSE(q.pending(6));
  EXPECT_TRUE(q.pending(7));
  poll(2);
  EXPECT_TRUE(got.empty());
  done.insert(7);
  res[{true, a.i}] = 40;
  poll(3);
  EXPECT_EQ(got, (std::vector<std::pair<uint64_t, uint64_t>> {{11, 40}, {12, 100}}));
  EXPECT_FALSE(q.pending(99));
  EXPECT_EQ(q.live(), 0u);
  // 做完了卻沒有結果：當成一個樣本都沒有
  got.clear();
  res.clear();
  const auto c = q.take(true, 13, 3);
  q.measure(c, 6, 100, true);
  EXPECT_TRUE(q.sent(c, 7, true));
  poll(4);
  EXPECT_EQ(got, (std::vector<std::pair<uint64_t, uint64_t>> {{13, 0}}));
  // 沒有送到那張卡：已經當成蓋滿的回 false，只是量的無所謂
  const auto d = q.take(true, 14, 4), e = q.take(true, 15, 4), f = q.take(true, 16, 4), h = q.take(false, 17, 4);
  q.measure(d, 6, 100, true);
  q.measure(f, 6, 100, true);
  q.measure(h, 6, 100, true);
  EXPECT_FALSE(q.sent(d, 8, false));
  EXPECT_TRUE(q.sent(e, 8, false));
  EXPECT_TRUE(q.sent(f, 8, true));
  EXPECT_TRUE(q.sent(h, 8, true));
  EXPECT_TRUE(q.lost(8, true));
  EXPECT_TRUE(q.pending(8));  // 第一張卡那一筆還在
  EXPECT_FALSE(q.lost(8, true));
  // 沒送出去的格子過一陣子收走；之後才送的核對不到
  got.clear();
  const auto g = q.take(true, 18, 5);
  q.measure(g, 6, 100, true);
  poll(5 + CutSlots::kUnsent);
  EXPECT_EQ(q.live(), 2u);
  poll(6 + CutSlots::kUnsent);
  EXPECT_EQ(q.live(), 1u);
  EXPECT_TRUE(got.empty());
  EXPECT_FALSE(q.sent(g, 9, true));
  const auto old = q.take(true, 19, 6);
  q.clear();
  EXPECT_EQ(q.live(), 0u);
  EXPECT_NE(q.take(true, 20, 6).id, old.id);
  EXPECT_FALSE(q.sent(old, 9, true));  // 清掉之前的編號對不到新的
  q.clear();
  for (int i = 0; i < CutSlots::kN; i++) EXPECT_NE(q.take(true, 1, 1).id, 0u);
  EXPECT_EQ(q.take(true, 1, 1).id, 0u);  // 滿了
  EXPECT_NE(q.take(false, 1, 1).id, 0u);
}

TEST(VrDualInter, FullViewNeedsViewportAndScissor) {
  EXPECT_TRUE(full_view(0, 0, 100, 50, 0, 0, 100, 50, 100, 50));
  EXPECT_TRUE(full_view(0, 50, 100, -50, 0, 0, 16384, 16384, 100, 50));  // 上下翻轉、scissor 開到最大
  EXPECT_TRUE(full_view(-5, -5, 110, 60, -1, -1, 101, 51, 100, 50));
  EXPECT_FALSE(full_view(0, 0, 99, 50, 0, 0, 100, 50, 100, 50));
  EXPECT_FALSE(full_view(1, 0, 100, 50, 0, 0, 200, 50, 100, 50));
  EXPECT_FALSE(full_view(0, 49, 100, -49, 0, 0, 100, 50, 100, 50));
  EXPECT_FALSE(full_view(0, 0, 100, 50, 0, 1, 100, 50, 100, 50));
  EXPECT_FALSE(full_view(0, 0, 100, 50, 0, 0, 100, 49, 100, 50));
}

namespace {
  // 組一小段 SPIR-V
  struct Spv {
    std::vector<uint32_t> w {0x07230203u, 0x00010600u, 0u, 100u, 0u};
    Spv &op(uint32_t o, std::vector<uint32_t> a) {
      w.push_back(((uint32_t) (a.size() + 1) << 16) | o);
      w.insert(w.end(), a.begin(), a.end());
      return *this;
    }
    // 常用的開頭：Shader capability、一個 storage class 為 sc 的指標型別 10 與它的變數 20（set＝set）
    static Spv var(uint32_t sc, uint32_t set) {
      Spv s;
      s.op(17, {1}).op(71, {20, 34, set}).op(32, {10, sc, 5}).op(59, {10, 20, sc});
      return s;
    }
    SpvIo io() const { return spv_io(w.data(), w.size()); }
  };
}  // namespace

TEST(VrDualInterSpv, ReadingAStorageBufferIsNotAWrite) {
  Spv s = Spv::var(12, 2);
  s.op(65, {10, 30, 20, 40}).op(61, {6, 31, 30});  // access chain、load
  const SpvIo o = s.io();
  EXPECT_TRUE(o.known);
  EXPECT_FALSE(o.writes);
  EXPECT_EQ(o.sets, 1u << 2);
  s.op(62, {30, 31});  // store
  EXPECT_TRUE(s.io().writes);
}

TEST(VrDualInterSpv, OnlyExternalMemoryCounts) {
  for (uint32_t sc : {3u, 4u, 6u, 7u}) EXPECT_FALSE(Spv::var(sc, 0).op(62, {20, 31}).io().writes) << sc;
  for (uint32_t sc : {2u, 11u, 12u, 5349u, 9999u}) EXPECT_TRUE(Spv::var(sc, 0).op(62, {20, 31}).io().writes) << sc;
  EXPECT_TRUE(Spv::var(7, 0).op(62, {99, 31}).io().writes);  // 不知道從哪來的指標：當成寫
  EXPECT_TRUE(Spv::var(12, 0).op(234, {6, 50, 20, 1, 2, 3}).io().writes);  // atomic add
  EXPECT_FALSE(Spv::var(12, 0).op(227, {6, 50, 20, 1, 2}).io().writes);  // atomic load
  EXPECT_TRUE(Spv::var(0, 0).op(99, {1, 2, 3}).io().writes);  // image write
  EXPECT_TRUE(Spv::var(12, 0).op(63, {20, 31}).io().writes);  // copy memory
}

TEST(VrDualInterSpv, FragmentOutputsAndDiscard) {
  auto frag = [](uint32_t model) {
    Spv s;
    s.op(17, {1}).op(15, {model, 1, 0x6e69616d, 0, 20, 21, 22}).op(71, {20, 30, 0}).op(71, {21, 30, 2}).op(71, {22, 30, 1});
    s.op(32, {10, 3, 5}).op(32, {11, 1, 5}).op(59, {10, 20, 3}).op(59, {10, 21, 3}).op(59, {11, 22, 1});  // 22 是輸入
    return s;
  };
  EXPECT_EQ(frag(4).io().outs, 1u << 0 | 1u << 2);
  EXPECT_EQ(frag(0).io().outs, 0u);  // vertex shader 的輸出也有 Location，不是附件
  EXPECT_FALSE(frag(4).io().kills);
  EXPECT_FALSE(frag(4).op(62, {20, 31}).io().writes);
  EXPECT_TRUE(frag(4).op(252, {}).io().kills);
  EXPECT_TRUE(frag(4).op(4416, {}).io().kills);
  EXPECT_TRUE(frag(4).op(5380, {}).io().kills);
  EXPECT_TRUE(frag(4).op(16, {1, 9}).io().kills);  // EarlyFragmentTests：query 數完才丟的看不到
  EXPECT_FALSE(frag(4).op(16, {1, 7}).io().kills);  // OriginUpperLeft
}

TEST(VrDualInterSpv, AnythingUnfamiliarIsUnknown) {
  EXPECT_FALSE(spv_io(nullptr, 0).known);
  Spv s = Spv::var(12, 0);
  EXPECT_TRUE(s.io().known);
  s.w[0] = 1;
  EXPECT_FALSE(s.io().known);
  EXPECT_FALSE(Spv::var(12, 0).op(17, {4473}).io().known);  // 沒有型別的指標
  EXPECT_FALSE(Spv::var(12, 9).io().known);  // set 9 放不下
  EXPECT_FALSE(Spv::var(12, 0).op(73, {1}).io().known);  // decoration group
  s = Spv::var(12, 0);
  s.w.push_back(5u << 16 | 62);  // 被截斷
  EXPECT_FALSE(s.io().known);
}

namespace {
  // 一筆 compute dispatch 在圖裡的樣子：outs 寫出、ins 讀進來（Tracker 開著 inter_cs 才建節點）
  uint8_t cs_node(Game &g, uint64_t pipe, std::vector<uint64_t> out, std::vector<uint64_t> in, uint8_t why = kCsOk, bool may = true, std::vector<char> keeps = {}) {
    std::vector<uint64_t> shape(out.size(), 77);
    bool kb[32] {};
    for (size_t i = 0; i < out.size() && i < 32; i++) kb[i] = i < keeps.size() && keeps[i];
    const uint8_t s = g.t.dispatch(pipe, out.data(), shape.data(), (int) out.size(), in.data(), (int) in.size(), kb, why, may);
    g.sides.push_back(s);
    return s;
  }
  // 每眼：場景寫 1 → compute 寫 2 → 眼睛貼圖讀 2
  void cs_chain(Game &g, uint8_t why = kCsOk, bool may = true, std::vector<char> keeps = {}, bool cpu = false) {
    for (int e = 1; e <= 2; e++) {
      g.pass({Game::att(1)}, {});
      cs_node(g, 555, {2}, {1}, why, may, keeps);
      if (cpu) {
        Ctx none;
        g.t.read(none, 2, kByCpu);
      }
      g.eye(e, 2);
    }
  }
}  // namespace

TEST(VrDualInterCs, ClassifyRejectsEachReason) {
  CsFacts ok;
  ok.spv_known = ok.img_write = ok.has_output = true;
  EXPECT_EQ(cs_classify(ok), kCsOk);
  struct Case {
    uint8_t why;
    void (*set)(CsFacts &);
  };
  const Case cases[] = {
      {kCsSecondary, [](CsFacts &f) { f.secondary = true; }},
      {kCsBindless, [](CsFacts &f) { f.bindless = true; }},
      {kCsUnknown, [](CsFacts &f) { f.spv_known = false; }},
      {kCsBufferWrite, [](CsFacts &f) { f.buf_write = true; }},
      {kCsTexel, [](CsFacts &f) { f.texel = true; }},
      {kCsAtomic, [](CsFacts &f) { f.atomic = true; }},
      {kCsBufferRead, [](CsFacts &f) { f.buf_read = true; }},
      {kCsIndirect, [](CsFacts &f) { f.indirect = true; }},
      {kCsCrossFrame, [](CsFacts &f) { f.cross_frame = true; }},
      {kCsCpuReadback, [](CsFacts &f) { f.cpu_readback = true; }},
      {kCsBothEyes, [](CsFacts &f) { f.both_eyes = true; }},
      {kCsNoOutput, [](CsFacts &f) { f.img_write = false; }},
      {kCsUntracked, [](CsFacts &f) { f.untracked_output = true; }},
      {kCsUntracked, [](CsFacts &f) { f.has_output = false; }},
      {kCsPartial, [](CsFacts &f) { f.partial = true; }},
  };
  for (const auto &c : cases) {
    CsFacts f = ok;
    c.set(f);
    EXPECT_EQ(cs_classify(f), c.why) << cs_why_name(c.why);
    EXPECT_STRNE(cs_why_name(c.why), "?");
  }
  // 順序定了統計歸哪一格：寫 buffer 比原子、間接比蓋不滿嚴重（前面的先算）
  CsFacts both = ok;
  both.buf_write = both.atomic = both.indirect = both.partial = true;
  EXPECT_EQ(cs_classify(both), kCsBufferWrite);
  CsFacts ind = ok;
  ind.indirect = ind.partial = true;
  EXPECT_EQ(cs_classify(ind), kCsIndirect);
}

TEST(VrDualInterCs, CoversNeedsGroupsTimesLocalAtLeastTheImage) {
  EXPECT_TRUE(cs_covers(100, 8, 800));
  EXPECT_TRUE(cs_covers(100, 8, 799));
  EXPECT_FALSE(cs_covers(99, 8, 800));
  EXPECT_FALSE(cs_covers(0, 8, 1));      // 間接 dispatch：組數不知道
  EXPECT_FALSE(cs_covers(100, 0, 1));    // LocalSize 不知道（spec constant）
  EXPECT_TRUE(cs_covers(1u << 16, 1u << 16, 0xffffffffu));  // 2^32，不可用 32 位元乘法（會溢位成 0）
}

namespace {
  struct CsSpv {
    std::vector<uint32_t> w {0x07230203u, 0x00010600u, 0u, 100u, 0u};
    CsSpv &op(uint32_t o, std::vector<uint32_t> a) {
      w.push_back(((uint32_t) (a.size() + 1) << 16) | o);
      w.insert(w.end(), a.begin(), a.end());
      return *this;
    }
    // 一個變數 20（指標型別 10、storage class sc、set）；elemType 是 pointee 型別（bufblock 時是 BufferBlock 的 struct）
    CsSpv &var(uint32_t sc, uint32_t set, uint32_t elem_type = 5, bool bufblock = false) {
      if (bufblock) op(71, {elem_type, 3});
      return op(17, {1}).op(15, {5, 1, 0x6e69616d, 0, 20}).op(71, {20, 34, set}).op(32, {10, sc, elem_type}).op(59, {10, 20, sc});
    }
    // 一張 storage image 變數 20（image 型別 70、Dim＝dim）
    CsSpv &img_var(uint32_t dim, uint32_t set) {
      return op(17, {1}).op(15, {5, 1, 0x6e69616d, 0, 20}).op(71, {20, 34, set}).op(25, {70, 60, dim, 0, 0, 0, 1, 0}).op(32, {71, 0, 70}).op(59, {71, 20, 0});
    }
    CsIo io() const { return spv_cs_io(w.data(), w.size()); }
  };
}  // namespace

TEST(VrDualInterSpv, ComputeImageWriteOnlyIsClean) {
  CsSpv s = CsSpv().img_var(1, 2);  // Dim=2D
  s.op(99, {20, 21, 22});           // OpImageWrite
  const CsIo o = s.io();
  ASSERT_TRUE(o.known && o.compute);
  EXPECT_TRUE(o.img_write);
  EXPECT_FALSE(o.img_read || o.texel || o.buf_write || o.buf_read || o.atomic);
  EXPECT_EQ(o.sets, 1u << 2);

  CsSpv r = CsSpv().img_var(1, 0);
  r.op(98, {72, 31, 20, 21});  // OpImageRead
  EXPECT_TRUE(r.io().img_read);
  EXPECT_FALSE(r.io().img_write);
}

TEST(VrDualInterSpv, ComputeWritesAndReadsAreSortedByStorageClass) {
  // storage buffer（sc=12）：store 是寫、load 是讀，兩種都攔
  CsSpv w = CsSpv().var(12, 0);
  w.op(65, {10, 30, 20, 40}).op(62, {30, 31});
  EXPECT_TRUE(w.io().buf_write);
  CsSpv rd = CsSpv().var(12, 0);
  rd.op(65, {10, 30, 20, 40}).op(61, {6, 31, 30});
  EXPECT_TRUE(rd.io().buf_read);
  EXPECT_FALSE(rd.io().buf_write);
  // UBO（sc=2、Block）：讀不攔；BufferBlock（sc=2）：讀也要攔（往回推追不到 buffer 的寫者）
  CsSpv ubo = CsSpv().var(2, 1);
  ubo.op(65, {10, 30, 20, 40}).op(61, {6, 31, 30});
  EXPECT_FALSE(ubo.io().buf_read || ubo.io().buf_write);
  CsSpv bb = CsSpv().var(2, 1, 5, true);
  bb.op(65, {10, 30, 20, 40}).op(61, {6, 31, 30});
  EXPECT_TRUE(bb.io().buf_read);
  // workgroup 暫存：寫 local 不算寫到外面
  CsSpv wg = CsSpv().var(4, 0);
  wg.op(62, {20, 31});
  EXPECT_FALSE(wg.io().buf_write || wg.io().buf_read);
  // 來源不明的指標 store：當成寫
  CsSpv un = CsSpv().var(4, 0);
  un.op(62, {99, 31});
  EXPECT_TRUE(un.io().buf_write);
}

TEST(VrDualInterSpv, ComputeTexelAtomicAndUnknown) {
  CsSpv tex = CsSpv().img_var(5, 0);  // Dim=Buffer → texel buffer
  tex.op(99, {20, 21, 22});
  EXPECT_TRUE(tex.io().texel);
  EXPECT_FALSE(tex.io().img_write);

  CsSpv at = CsSpv().var(12, 0);
  at.op(234, {6, 50, 20, 1, 2, 3});  // OpAtomicIAdd
  CsSpv at2 = CsSpv().var(12, 0);
  at2.op(6035, {6, 50, 20, 1, 2, 3});  // OpAtomicFAddEXT
  EXPECT_TRUE(at.io().atomic && at2.io().atomic);

  // 不是 compute 的入口、沒有入口、看不懂的 capability、set 超過層的 8 個：都不知道
  CsSpv frag;
  frag.op(17, {1}).op(15, {4, 1, 0x6e69616d, 0});
  EXPECT_FALSE(frag.io().known);
  CsSpv none;
  none.op(17, {1});
  EXPECT_FALSE(none.io().known);
  CsSpv cap = CsSpv().var(12, 0);
  cap.op(17, {4473});  // 沒有型別的指標（spv_cap_ok 不收）
  EXPECT_FALSE(cap.io().known);
  EXPECT_FALSE(CsSpv().var(12, 9).io().known);
}

TEST(VrDualInterSpv, ComputeLocalSizeComesFromBothForms) {
  CsSpv s = CsSpv().img_var(1, 0);
  s.op(16, {1, 17, 8, 4, 1});
  EXPECT_EQ(s.io().lx, 8u);
  EXPECT_EQ(s.io().ly, 4u);
  EXPECT_EQ(s.io().lz, 1u);

  CsSpv id = CsSpv().img_var(1, 0);
  id.op(43, {9, 50, 16}).op(43, {9, 51, 1}).op(331, {1, 38, 50, 50, 51});
  EXPECT_EQ(id.io().lx, 16u);
  EXPECT_EQ(id.io().lz, 1u);
  // spec constant：值不知道，LocalSizeId 解析不到就留 0（分類會當蓋不滿退回）
  CsSpv sp = CsSpv().img_var(1, 0);
  sp.op(331, {1, 38, 50, 50, 51});
  EXPECT_EQ(sp.io().lx, 0u);
}

TEST(VrDualInterCs, ComputeNodeSplitsAndPushesDemandBack) {
  Game g;
  g.t = Tracker(Mode::Split, false, true);
  g.run(90, [](Game &sg) { cs_chain(sg); });
  EXPECT_EQ(g.sides, (std::vector<uint8_t> {1, 1, 3, 2, 2, 3}));
  EXPECT_EQ(g.t.stats().miss, 0u);
  EXPECT_GT(g.t.stats().cs_split, 0u);
  EXPECT_EQ(g.t.stats().cs_fail[kCsOk], 0u);
}

TEST(VrDualInterCs, ComputeNodeWithoutInputsStillSplits) {
  Game g;
  g.t = Tracker(Mode::Split, false, true);
  g.run(90, [](Game &sg) {
    for (int e = 1; e <= 2; e++) {
      cs_node(sg, 556, {3}, {});
      sg.eye(e, 3);
    }
  });
  EXPECT_EQ(g.sides, (std::vector<uint8_t> {1, 3, 2, 3}));
  EXPECT_EQ(g.t.stats().miss, 0u);
}

TEST(VrDualInterCs, RejectedComputeStaysOnBothAndCountsTheReason) {
  for (uint8_t why : {(uint8_t) kCsBufferWrite, (uint8_t) kCsTexel, (uint8_t) kCsAtomic, (uint8_t) kCsBufferRead, (uint8_t) kCsIndirect, (uint8_t) kCsPartial}) {
    Game g;
    g.t = Tracker(Mode::Split, false, true);
    const std::vector<char> keeps = why == kCsPartial ? std::vector<char> {1} : std::vector<char> {};
    g.run(90, [&](Game &sg) { cs_chain(sg, why, true, keeps); });
    SCOPED_TRACE(cs_why_name(why));
    EXPECT_EQ(g.sides[1], 3);
    EXPECT_EQ(g.sides[4], 3);
    EXPECT_EQ(g.t.stats().miss, 0u);
    EXPECT_GT(g.t.stats().cs_fail[why], 0u);
    EXPECT_EQ(g.t.stats().cs_split, 0u);
  }
  // 這一筆現在不能分（第二張卡沒錄到、query 進行中…）：另一種退回，原因分開記
  Game g;
  g.t = Tracker(Mode::Split, false, true);
  g.run(90, [](Game &sg) { cs_chain(sg, kCsOk, false); });
  EXPECT_EQ(g.sides[1], 3);
  EXPECT_GT(g.t.stats().cs_fail[kCsNotReady], 0u);
  EXPECT_EQ(g.t.stats().cs_split, 0u);
  EXPECT_EQ(g.t.stats().miss, 0u);
}

TEST(VrDualInterCs, CrossFrameComputeStaysOnBothButSameFrameChainingSplits) {
  {  // 讀上一幀自己寫的出去（in-place 累積）：TAA 歷史／曝光累積那種寫法
    Game g;
    g.t = Tracker(Mode::Split, false, true);
    g.run(90, [](Game &sg) {
      for (int e = 1; e <= 2; e++) {
        cs_node(sg, 557, {2}, {2});
        sg.eye(e, 2);
      }
    });
    EXPECT_EQ(g.sides[0], 3);
    EXPECT_GT(g.t.stats().cs_fail[kCsCrossFrame], 0u);
    EXPECT_EQ(g.t.stats().cs_split, 0u);
    EXPECT_EQ(g.t.stats().miss, 0u);
  }
  {  // 反例：同一幀場景剛寫好、compute 就地讀了又寫：鏈上同幀的內容，可以分
    Game g;
    g.t = Tracker(Mode::Split, false, true);
    g.run(90, [](Game &sg) {
      for (int e = 1; e <= 2; e++) {
        sg.pass({Game::att(2)}, {});
        cs_node(sg, 558, {2}, {2});
        sg.eye(e, 2);
      }
    });
    EXPECT_EQ(g.sides, (std::vector<uint8_t> {1, 1, 3, 2, 2, 3}));
    EXPECT_EQ(g.t.stats().miss, 0u);
    EXPECT_EQ(g.t.stats().cs_fail[kCsCrossFrame], 0u);
  }
}

TEST(VrDualInterCs, BothEyesDownstreamKeepsComputeOnBoth) {
  {  // 同一筆寫兩張，左眼讀一張、右眼讀另一張
    Game g;
    g.t = Tracker(Mode::Split, false, true);
    g.run(90, [](Game &sg) {
      cs_node(sg, 559, {2, 3}, {});
      sg.eye(1, 2);
      sg.eye(2, 3);
    });
    EXPECT_EQ(g.sides[0], 3);
    EXPECT_GT(g.t.stats().cs_fail[kCsBothEyes], 0u);
    EXPECT_EQ(g.t.stats().miss, 0u);
  }
  {  // 寫一張，兩眼都讀
    Game g;
    g.t = Tracker(Mode::Split, false, true);
    g.run(90, [](Game &sg) {
      cs_node(sg, 560, {2}, {});
      sg.eye(1, 2);
      sg.eye(2, 2);
    });
    EXPECT_EQ(g.sides[0], 3);
    EXPECT_EQ(g.t.stats().miss, 0u);
  }
}

TEST(VrDualInterCs, CpuReadbackKeepsComputeOnBoth) {
  Game g;
  g.t = Tracker(Mode::Split, false, true);
  g.run(90, [](Game &sg) { cs_chain(sg, kCsOk, true, {}, true); });
  EXPECT_EQ(g.sides[1], 3);
  EXPECT_EQ(g.sides[4], 3);
  EXPECT_GT(g.t.stats().cs_fail[kCsCpuReadback], 0u);
  EXPECT_EQ(g.t.stats().miss, 0u);
}

TEST(VrDualInterCs, NoNodeReasonsOnlyCountAndKeepOldBehavior) {
  // 次級、bindless、看不懂、沒有輸出、追蹤不到：inc 不建節點，照舊把讀到的記成兩眼都要（這裡模擬那條路徑）
  for (uint8_t why : {(uint8_t) kCsSecondary, (uint8_t) kCsBindless, (uint8_t) kCsUnknown, (uint8_t) kCsNoOutput, (uint8_t) kCsUntracked}) {
    Game g;
    g.t = Tracker(Mode::Split, false, true);
    g.run(90, [&](Game &sg) {
      sg.t.cs_fail(why);
      for (int e = 1; e <= 2; e++) {
        sg.pass({Game::att(1)}, {});
        Ctx none;
        sg.t.read(none, 1, kByCompute);
        sg.eye(e, 1);
      }
    });
    SCOPED_TRACE(cs_why_name(why));
    EXPECT_EQ(g.sides[0], 3);  // 被 compute 讀過的場景層：兩張卡都畫（舊行為）
    EXPECT_GT(g.t.stats().cs_fail[why], 0u);
    EXPECT_EQ(g.t.stats().miss, 0u);
  }
}

TEST(VrDualInterCs, WrongComputeGuessIsCaughtAndHealed) {
  Game g;
  g.t = Tracker(Mode::Split, false, true);
  bool cross = false;
  auto f = [&](Game &sg) {
    sg.pass({Game::att(1)}, {});
    cs_node(sg, 561, {2}, {1});
    sg.eye(1, 2);
    if (cross) sg.eye(2, 2);  // 右眼讀了只有左眼 compute 寫的內容
    else {
      sg.pass({Game::att(1)}, {});
      cs_node(sg, 561, {2}, {1});
      sg.eye(2, 2);
    }
  };
  g.run(90, f);
  ASSERT_EQ(g.sides, (std::vector<uint8_t> {1, 1, 3, 2, 2, 3}));
  cross = true;
  g.sides.clear();
  f(g);
  EXPECT_TRUE(g.t.healing());
  EXPECT_EQ(g.t.stats().miss, 1u);
  EXPECT_EQ(g.t.last_miss().img, 2u);
  EXPECT_EQ(g.t.last_miss().need, 2);
  g.submit();
  g.run(90, f);
  EXPECT_EQ(g.sides[1], 3);  // 猜錯的那個 compute 節點之後永遠兩張卡都做
  EXPECT_EQ(g.t.stats().miss, 1u);
}

TEST(VrDualInterCs, ProbeCountsWouldSplitAndOffKeepsOldBehavior) {
  {
    Game g;
    g.t = Tracker(Mode::Probe, false, true);
    g.run(90, [](Game &sg) { cs_chain(sg); });
    EXPECT_EQ(g.sides, (std::vector<uint8_t> {3, 3, 3, 3, 3, 3}));  // probe 只學不分
    EXPECT_GT(g.t.stats().cs_split, 0u);
    EXPECT_EQ(g.t.summary().left, 2u);   // 場景兩層
    EXPECT_EQ(g.t.summary().right, 2u);
  }
  {
    // 開關關著（Tracker 沒開 inter_cs）：不建節點、內容全記兩眼都要，跟舊的 read(kByCompute) 一樣
    Game g;
    g.run(90, [](Game &sg) { cs_chain(sg); });
    EXPECT_EQ(g.sides, (std::vector<uint8_t> {3, 3, 3, 3, 3, 3}));
    EXPECT_EQ(g.t.stats().cs_seen, 0u);
    EXPECT_EQ(g.t.stats().cs_split, 0u);
    EXPECT_EQ(g.t.stats().miss, 0u);
  }
}

// 隨機的遊戲，畫法還會中途改變：模擬兩張卡上每張影像的內容，和「單卡會畫出來的」比。
// 任何一眼讀到不一樣的內容，這一幀一定要被標成不送；沒有被標就是漏抓。
// 後半的種子開著量測式切斷：有些層用 LOAD 開始、第一筆蓋滿整張；偶爾那一筆其實沒蓋滿（畫完 1～3 幀後才量到），
// 或錄製當下就看得出不符合。送不送在量到結果時才決定，跟 layer 一樣
TEST(VrDualInter, RandomGamesNeverShowWrongContentSilently) {
  uint64_t splits = 0, misses = 0, shown = 0, held = 0;
  Stats cs;
  for (uint32_t seed = 1; seed <= 180; seed++) {
    std::mt19937 rng(seed);
    const bool cut = seed > 60;
    auto r = [&](uint32_t n) { return rng() % n; };
    struct P {
      int eye;  // 0 中間、1／2 眼睛貼圖、3 複製、4 桌面視窗
      std::vector<uint64_t> out, in;
      bool keeps, may;
      int how = 0;  // keeps 時：0 直接接著畫、1 先整張清掉才畫、2 開了沒畫、3 第一筆蓋滿整張
      uint32_t every = 1;  // 每幾幀才出現一次
    };
    std::vector<P> frame;
    auto make = [&] {
      frame.clear();
      std::vector<uint64_t> have;
      const bool shared = r(2);
      for (int e = 1; e <= 2; e++) {
        const uint64_t base = shared ? 10 : 10 * e;
        if (e == 2 && !shared && r(4)) have.clear();
        for (uint32_t i = 0, n = 2 + r(4); i < n; i++) {
          P p {r(5) == 0 && !have.empty() ? 3 : 0, {base + r(6)}, {}, r(8) == 0, r(12) != 0};
          for (uint32_t k = r(3); k && !have.empty(); k--) p.in.push_back(have[have.size() - 1 - r((uint32_t) std::min<size_t>(have.size(), 3))]);
          if (p.eye == 3) p.in = {have.back()};
          if (p.keeps && std::find(have.begin(), have.end(), p.out[0]) == have.end()) p.keeps = false;
          if (p.keeps && p.eye == 0) p.how = (int) r(4) % 3;
          if (cut && p.eye == 0 && r(3)) p.keeps = true, p.how = 3;
          if (p.eye == 3 && p.in[0] == p.out[0]) continue;
          if (r(10) == 0) p.every = 2 + r(60);
          have.push_back(p.out[0]);
          frame.push_back(p);
        }
        frame.push_back({e, {e == 1 ? kEyeL : kEyeR}, {have.back()}, false, true});
      }
      if (r(3) == 0) frame.push_back({4, {kWin}, {have[r((uint32_t) have.size())]}, false, true});
    };
    make();
    auto dump = [](const std::vector<P> &v) {
      std::string o;
      for (const P &p : v) {
        o += "\n  eye=" + std::to_string(p.eye) + " out=" + std::to_string(p.out[0]) + (p.keeps ? " keeps" + std::to_string(p.how) : "") + (p.may ? "" : " fixed") + (p.every > 1 ? " every" + std::to_string(p.every) : "") + " in=";
        for (uint64_t x : p.in) o += std::to_string(x) + ",";
      }
      return o;
    };
    Tracker t(Mode::Split, cut);
    struct Q {
      uint64_t frame, key, sig, got;
      bool claim;
    };
    std::deque<Q> qs;
    struct F {
      uint64_t frame;
      bool wrong, flagged;
      int due;
    };
    std::deque<F> fs;  // 錄好了、還沒決定送不送
    std::map<uint64_t, uint64_t> img[3];  // 第一張卡、第二張卡、單卡
    int now = 0;
    auto settle = [&](bool all) {
      while (!fs.empty() && (all || fs.front().due <= now)) {
        const F o = fs.front();
        fs.pop_front();
        for (; !qs.empty() && qs.front().frame <= o.frame; qs.pop_front()) {
          const Q &q = qs.front();
          if (q.claim) t.cut_result(q.key, q.got, 100);
          else t.cover(q.key, q.got, 100, q.sig);
        }
        const bool send = !o.flagged && t.may_send(o.frame);
        (send ? shown : held)++;
        ASSERT_TRUE(!(send && o.wrong)) << "seed " << seed << " frame " << o.frame << " decided at " << now << dump(frame);
      }
    };
    for (int f = 1; f <= 600; f++) {
      now = f;
      const int slip = cut && r(30) == 0 ? (int) r((uint32_t) frame.size()) : -1;  // 這一幀這一層沒蓋滿
      const bool seen = r(2);  // 錄製當下就看得出來
      if (r(60) == 0) {  // 換場景（整個重來）或只動一小處
        if (r(3) == 0) make();
        else {
          P &p = frame[r((uint32_t) frame.size())];
          const P &q = frame[r((uint32_t) frame.size())];
          if (p.eye != 3 && q.eye == 0) p.in.push_back(q.out[0]);
        }
      }
      bool wrong = false, flagged = t.healing();
      std::set<uint64_t> done;
      for (size_t i = 0; i < frame.size(); i++) {
        const P &p = frame[i];
        if (r(6) == 0) {  // 送出的執行緒隨時會插進來
          settle(false);
          if (HasFatalFailure()) return;
        }
        if ((uint32_t) f % p.every) continue;
        uint8_t side = 3;
        const bool open = slip == (int) i;
        bool written = true;
        for (uint64_t x : p.in) written = written && done.count(x) && x != p.out[0];
        if (p.keeps && p.how != 3) written = written && done.count(p.out[0]);
        if (!written) continue;  // 讀到這一幀還沒寫過的（上一幀留下來的）：不在這個模型裡，跳過
        done.insert(p.out[0]);
        auto calc = [&](int c) {
          if (p.keeps && p.how == 2) return img[c][p.out[0]];
          uint64_t h = mix(i + 1, (uint64_t) f);
          for (uint64_t x : p.in) h = mix(h, img[c][x]);
          return p.keeps && (p.how == 0 || (p.how == 3 && open)) ? mix(h, img[c][p.out[0]]) : h;
        };
        if (p.eye == 3) t.copy(p.in[0], {p.out[0], p.keeps, true, 1}, 0, false, !p.keeps, 1);
        else {
          Ctx x;
          const Att a {p.out[0], p.keeps, p.eye == 0, 1};
          const bool defer = cut || (f & 1);
          side = t.begin(x, &a, 1, p.eye <= 2 ? p.eye : 0, p.eye == 4, 1, p.may, defer);
          if (defer && p.how == 1) t.clear_att(x, p.out[0], true);
          const uint64_t key = x.key, sig = cut && t.want_cover(x) && p.how == 3 && !(open && seen) ? 6 : 0;
          const bool claim = p.how != 2 && t.draw(x, true, sig);
          if (sig) qs.push_back({t.frame(), key, sig, open ? 99u : 100u, claim});
          for (uint64_t k : p.in)
            if (p.how != 2) t.read(x, k, kByOpaque);
          t.end(x);
        }
        splits += side != 3;
        const uint64_t v[3] = {calc(0), calc(1), calc(2)};
        for (int c = 0; c < 3; c++)
          if (c == 2 || (side & (1 << c))) img[c][p.out[0]] = v[c];
        if (p.eye == 1 || p.eye == 4) wrong = wrong || v[0] != v[2];
        if (p.eye == 2) wrong = wrong || v[1] != v[2];
        flagged = flagged || t.healing();
      }
      fs.push_back({t.frame(), wrong, flagged, f + (cut ? 1 + (int) r(3) : 0)});
      t.submit_eyes(3);
      settle(false);
      if (HasFatalFailure()) return;
    }
    settle(true);
    if (HasFatalFailure()) return;
    misses += t.stats().miss;
    const Stats &x = t.stats();
    cs.cuts += x.cuts, cs.cut_ok += x.cut_ok, cs.cut_fail += x.cut_fail, cs.cut_broken += x.cut_broken;
  }
  EXPECT_GT(splits, 10000u);  // 真的有分到
  EXPECT_GT(misses, 0u);  // 真的有猜錯過
  EXPECT_GT(cs.cuts, 10000u);
  EXPECT_EQ(cs.cuts, cs.cut_ok + cs.cut_fail);  // 每一次都核對過
  EXPECT_GT(cs.cut_fail, 60u);  // 錯過之後其他層照切
  EXPECT_GT(cs.cut_broken, 20u);
  EXPECT_GT(shown, held * 10);
}
