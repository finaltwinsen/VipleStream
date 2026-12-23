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
#include <cstdint>
#include <map>
#include <random>
#include <set>
#include <string>
#include <tools/linux_vr/dualgpu/viple_layer_inter.h>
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
    std::map<uint64_t, uint8_t> sides;  // 這一幀第一次畫每張貼圖的那一層分給誰（右眼的加 1000）
    int eye_now = 1;

    void layer(std::vector<Att> o, std::vector<uint64_t> in, uint32_t draws, int eye = 0, bool desktop = false) {
      Ctx x;
      const uint8_t side = t.begin(x, o.data(), (int) o.size(), eye, desktop, 1, true, true);
      sides.emplace(o[0].img + (eye_now == 2 ? 1000 : 0), side);
      const bool q = t.want_cover(x);
      const uint64_t key = x.key;
      t.note_draw(x, 6, 1, 1);
      t.draw(x, false);
      for (uint64_t i : in) t.read(x, i, kByOpaque);
      t.end(x, draws);
      if (q) t.cover(key, full ? 100 : 99, 100);
    }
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
      t.submit_eyes(2);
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

// 隨機的遊戲，畫法還會中途改變：模擬兩張卡上每張影像的內容，和「單卡會畫出來的」比。
// 任何一眼讀到不一樣的內容，這一幀一定要被標成不送；沒有被標就是漏抓
TEST(VrDualInter, RandomGamesNeverShowWrongContentSilently) {
  uint64_t splits = 0, misses = 0;
  for (uint32_t seed = 1; seed <= 60; seed++) {
    std::mt19937 rng(seed);
    auto r = [&](uint32_t n) { return rng() % n; };
    struct P {
      int eye;  // 0 中間、1／2 眼睛貼圖、3 複製、4 桌面視窗
      std::vector<uint64_t> out, in;
      bool keeps, may;
      int how = 0;  // keeps 時：0 直接接著畫、1 先整張清掉才畫、2 開了沒畫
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
    Tracker t(Mode::Split);
    std::map<uint64_t, uint64_t> img[3];  // 第一張卡、第二張卡、單卡
    for (int f = 1; f <= 600; f++) {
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
        if ((uint32_t) f % p.every) continue;
        uint8_t side = 3;
        bool written = true;
        for (uint64_t x : p.in) written = written && done.count(x) && x != p.out[0];
        if (p.keeps) written = written && done.count(p.out[0]);
        if (!written) continue;  // 讀到這一幀還沒寫過的（上一幀留下來的）：不在這個模型裡，跳過
        done.insert(p.out[0]);
        auto calc = [&](int c) {
          if (p.keeps && p.how == 2) return img[c][p.out[0]];
          uint64_t h = mix(i + 1, (uint64_t) f);
          for (uint64_t x : p.in) h = mix(h, img[c][x]);
          return p.keeps && p.how == 0 ? mix(h, img[c][p.out[0]]) : h;
        };
        if (p.eye == 3) t.copy(p.in[0], {p.out[0], p.keeps, true, 1}, 0, false, !p.keeps, 1);
        else {
          Ctx x;
          const Att a {p.out[0], p.keeps, p.eye == 0, 1};
          side = t.begin(x, &a, 1, p.eye <= 2 ? p.eye : 0, p.eye == 4, 1, p.may, f & 1);
          if ((f & 1) && p.how == 1) t.clear_att(x, p.out[0], true);
          if (p.how != 2) t.draw(x, true);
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
      ASSERT_TRUE(!wrong || flagged) << "seed " << seed << " frame " << f << dump(frame);
      t.submit_eyes(3);
    }
    misses += t.stats().miss;
  }
  EXPECT_GT(splits, 10000u);  // 真的有分到
  EXPECT_GT(misses, 0u);  // 真的有猜錯過
}
