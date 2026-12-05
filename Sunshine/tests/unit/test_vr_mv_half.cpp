/**
 * @file tests/unit/test_vr_mv_half.cpp
 * @brief §VR-MV-HALF 單元測試：/launch 的 vrMvHalf 解析與回覆、協商規則、每張影像交給估計器的分頻閘門。
 */
#include "../tests_common.h"

#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include <src/vr/vr_mv_half.h>
#include <src/vr/vr_session.h>

namespace {
  using args_t = std::map<std::string, std::string, std::less<>>;

  args_t base_args() {
    return {
      {"vr", "1"},
      {"vrEye", "1440x1440"},
      {"vrHz", "144"},
      {"vrCodecs", "3"},
      {"vrCaps", "3"},
    };
  }

  vr::parse_result_t parse(const args_t &args) {
    return vr::parse_launch_params([&args](std::string_view k) -> std::optional<std::string> {
      auto it = args.find(k);
      return it == args.end() ? std::nullopt : std::optional<std::string>(it->second);
    });
  }

  args_t split_q(std::string_view q) {
    args_t m;
    size_t pos = 0;
    while (pos <= q.size()) {
      auto amp = q.find('&', pos);
      auto item = q.substr(pos, amp == std::string_view::npos ? std::string_view::npos : amp - pos);
      if (!item.empty()) {
        auto eq = item.find('=');
        m[std::string(item.substr(0, eq))] = eq == std::string_view::npos ? std::string {} : std::string(item.substr(eq + 1));
      }
      if (amp == std::string_view::npos) {
        break;
      }
      pos = amp + 1;
    }
    return m;
  }

  /// 估計器裡和這個功能有關的那一點狀態（兩個平台寫法相同）：有沒有上一張參考、這一張有沒有送東西、送的是不是歸零標記。
  /// 用來檢查「交 0 就作廢參考、之後第一張只送歸零標記」這個約定在一串分頻變化下的結果
  struct est_model_t {
    bool have_prev = false;
    int estimated = 0;  ///< 真的跑了 GPU 的張數
    int sent_vectors = 0;  ///< 送出真向量的張數
    int sent_reset = 0;  ///< 送出歸零標記的張數

    void frame(int stage_div) {
      if (vr::mv_half::idle(stage_div)) {
        have_prev = false;
        return;
      }
      ++estimated;
      if (have_prev) {
        ++sent_vectors;
      } else {
        ++sent_reset;
      }
      have_prev = true;
    }
  };
}  // namespace

TEST(VrMvHalfTest, StageDivGate) {
  using vr::mv_half::idle;
  using vr::mv_half::stage_div;
  // 只在半速時要：全速（分頻 1）交 0，半速起交實際分頻
  EXPECT_EQ(stage_div(true, 1), 0);
  EXPECT_EQ(stage_div(true, 2), 2);
  EXPECT_EQ(stage_div(true, 3), 3);
  EXPECT_EQ(stage_div(true, 0), 0);
  EXPECT_EQ(stage_div(true, -1), 0);
  // 沒有這個協商的場次（手動半速並補幀、舊 client）：和原本直接傳分頻一樣，永遠不會是 0
  EXPECT_EQ(stage_div(false, 1), 1);
  EXPECT_EQ(stage_div(false, 2), 2);
  EXPECT_EQ(stage_div(false, 0), 1);
  EXPECT_EQ(stage_div(false, -3), 1);
  EXPECT_TRUE(idle(0));
  EXPECT_TRUE(idle(-1));
  EXPECT_FALSE(idle(1));
  EXPECT_FALSE(idle(2));
}

TEST(VrMvHalfTest, NegotiationRules) {
  using vr::mv_half::half_only;
  using vr::mv_half::wants_vectors;
  EXPECT_FALSE(wants_vectors(false, false));
  EXPECT_TRUE(wants_vectors(true, false));
  EXPECT_TRUE(wants_vectors(false, true));
  EXPECT_TRUE(wants_vectors(true, true));
  // 只帶 vrMvHalf、主機同意送向量 → 只在半速時送
  EXPECT_TRUE(half_only(false, true, true));
  // 主機不送向量（設定關掉、沒有多連線、PyroWave、一幀兩張影像…）→ 不成立
  EXPECT_FALSE(half_only(false, true, false));
  // 帶 vrSrvFruc 的 client 行為不變：每一張都送；兩個都帶時以 vrSrvFruc 為準
  EXPECT_FALSE(half_only(true, false, true));
  EXPECT_FALSE(half_only(true, true, true));
  EXPECT_FALSE(half_only(false, false, false));
}

TEST(VrMvHalfTest, LaunchParamParseAndRoundTrip) {
  auto args = base_args();
  // 沒帶：預設 false，字串裡也沒有這個 key（和以前的 client／host 一樣）
  auto none = parse(args);
  ASSERT_TRUE(none.params.has_value()) << none.error;
  EXPECT_FALSE(none.params->mv_half);
  EXPECT_FALSE(none.params->srv_fruc);
  EXPECT_EQ(vr::format_launch_params(*none.params).find("vrMvHalf"), std::string::npos);

  args["vrMvHalf"] = "1";
  auto res = parse(args);
  ASSERT_TRUE(res.params.has_value()) << res.error;
  EXPECT_TRUE(res.params->mv_half);
  EXPECT_FALSE(res.params->srv_fruc);  // 這個 key 不會順便打開「每一張都送」

  const std::string qs = vr::format_launch_params(*res.params);
  EXPECT_NE(qs.find("&vrMvHalf=1"), std::string::npos);
  EXPECT_EQ(qs.find("vrSrvFruc"), std::string::npos);
  auto res2 = parse(split_q(qs));
  ASSERT_TRUE(res2.params.has_value()) << res2.error;
  EXPECT_EQ(*res.params, *res2.params);

  args["vrMvHalf"] = "0";
  auto zero = parse(args);
  ASSERT_TRUE(zero.params.has_value()) << zero.error;
  EXPECT_FALSE(zero.params->mv_half);

  for (const char *bad : {"2", "-1", "yes", ""}) {
    args["vrMvHalf"] = bad;
    auto r = parse(args);
    EXPECT_FALSE(r.params.has_value()) << "vrMvHalf='" << bad << "' was accepted";
    EXPECT_NE(r.error.find("vrMvHalf"), std::string::npos) << r.error;
  }
}

TEST(VrMvHalfTest, UnknownLaunchKeysAreIgnored) {
  // 舊主機遇到 vrMvHalf 的情形：解析只查它認得的名字，多出來的 key 不會被讀到，也不會讓 /launch 失敗
  auto args = base_args();
  auto ref = parse(args);
  ASSERT_TRUE(ref.params.has_value()) << ref.error;
  args["vrSomeFutureKey"] = "not-a-number";
  auto res = parse(args);
  ASSERT_TRUE(res.params.has_value()) << res.error;
  EXPECT_EQ(*ref.params, *res.params);
}

TEST(VrMvHalfTest, SessionElementCarriesTheAgreement) {
  auto args = base_args();
  auto res = parse(args);
  ASSERT_TRUE(res.params.has_value()) << res.error;

  vr::negotiated_t neg;
  neg.params = *res.params;
  const std::string plain = vr::format_session_element(neg);
  EXPECT_EQ(plain.find("vrMvHalf"), std::string::npos);
  EXPECT_EQ(plain.find("vrSrvFruc"), std::string::npos);

  // 整場都送（帶 vrSrvFruc=1 的 client）：回覆和以前一樣，沒有新欄位
  neg.srv_fruc = true;
  const std::string every = vr::format_session_element(neg);
  EXPECT_EQ(every, plain + ";vrSrvFruc=1");

  // 只在半速時送：兩個欄位都在，新欄位接在最後（舊 client 不認得的 key 會略過）
  neg.mv_half = true;
  const std::string half = vr::format_session_element(neg);
  EXPECT_EQ(half, plain + ";vrSrvFruc=1;vrMvHalf=1");
}

TEST(VrMvHalfTest, BothKeysMeanEveryFrame) {
  // 兩個鍵都帶（現行 client 不會這樣送）：兩個都解析得到，往返不掉；主機以 vrSrvFruc 為準，回覆沒有 vrMvHalf
  auto args = base_args();
  args["vrSrvFruc"] = "1";
  args["vrMvHalf"] = "1";
  auto res = parse(args);
  ASSERT_TRUE(res.params.has_value()) << res.error;
  EXPECT_TRUE(res.params->srv_fruc);
  EXPECT_TRUE(res.params->mv_half);
  auto back = parse(split_q(vr::format_launch_params(*res.params)));
  ASSERT_TRUE(back.params.has_value()) << back.error;
  EXPECT_EQ(*res.params, *back.params);

  vr::negotiated_t neg;
  neg.params = *res.params;
  neg.srv_fruc = vr::mv_half::wants_vectors(res.params->srv_fruc, res.params->mv_half);
  neg.mv_half = vr::mv_half::half_only(res.params->srv_fruc, res.params->mv_half, neg.srv_fruc);
  EXPECT_FALSE(neg.mv_half);
  const std::string el = vr::format_session_element(neg);
  EXPECT_NE(el.find(";vrSrvFruc=1"), std::string::npos);
  EXPECT_EQ(el.find("vrMvHalf"), std::string::npos);
  // 這種場次全速時照舊每一張都估
  EXPECT_EQ(vr::mv_half::stage_div(neg.mv_half, 1), 1);
}

TEST(VrMvHalfTest, DivisorChangesWhileDividedKeepTheReference) {
  using vr::mv_half::stage_div;
  // 半速期間分頻再變（2 → 3 → 2）不算回到全速：參考不作廢，不會多送歸零標記；回到 1 才停
  est_model_t m;
  for (int div : {1, 1, 2, 2, 3, 3, 2, 2, 1, 1}) {
    m.frame(stage_div(true, div));
  }
  EXPECT_EQ(m.estimated, 6);
  EXPECT_EQ(m.sent_reset, 1);
  EXPECT_EQ(m.sent_vectors, 5);
  EXPECT_FALSE(m.have_prev);
}

TEST(VrMvHalfTest, FullRateEstimatesNothingAndHalfRateStartsClean) {
  using vr::mv_half::stage_div;
  // 144 Hz 全速 100 張 → 半速 50 張 → 全速 100 張 → 半速 50 張
  std::vector<int> divs;
  divs.insert(divs.end(), 100, 1);
  divs.insert(divs.end(), 50, 2);
  divs.insert(divs.end(), 100, 1);
  divs.insert(divs.end(), 50, 2);

  est_model_t half_only;
  est_model_t every;
  int reset_at_half_start = 0;
  for (size_t i = 0; i < divs.size(); ++i) {
    const int before = half_only.sent_reset;
    half_only.frame(stage_div(true, divs[i]));
    every.frame(stage_div(false, divs[i]));
    const bool half_start = divs[i] == 2 && (i == 0 || divs[i - 1] == 1);
    if (half_start) {
      // 切到半速的第一張：沒有參考（不可拿全速時期的舊影像去比），只送歸零標記
      EXPECT_EQ(half_only.sent_reset, before + 1) << "frame " << i;
      ++reset_at_half_start;
    } else {
      EXPECT_EQ(half_only.sent_reset, before) << "frame " << i;
    }
    if (divs[i] == 1) {
      EXPECT_FALSE(half_only.have_prev) << "frame " << i;  // 全速期間參考一直是作廢的
    }
  }
  EXPECT_EQ(reset_at_half_start, 2);
  // 只在半速時要：GPU 只跑半速的那 100 張，其中每一段的第一張是歸零標記
  EXPECT_EQ(half_only.estimated, 100);
  EXPECT_EQ(half_only.sent_reset, 2);
  EXPECT_EQ(half_only.sent_vectors, 98);
  // 沒有這個協商的場次不受影響：300 張每一張都估（只有整場第一張沒有參考）
  EXPECT_EQ(every.estimated, 300);
  EXPECT_EQ(every.sent_reset, 1);
  EXPECT_EQ(every.sent_vectors, 299);
}
