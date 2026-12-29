/**
 * @file tests/unit/test_vr_params.cpp
 * @brief Test src/vr/vr_session.*（/launch VR 參數的嚴格解析、round-trip、LOSS／wave 狀態機）。
 */
#include "../tests_common.h"

#include <cstring>
#include <map>
#include <memory>
#include <string>
#include <string_view>

#include <src/vr/vr_dev_session.h>
#include <src/vr/vr_fovea_profile.h>
#include <src/vr/vr_session.h>

namespace {
  using query_map_t = std::map<std::string, std::string, std::less<>>;

  /// 把 "a=1&b=2" 拆成 map（測試用；值裡不會有 '&'）
  query_map_t split_query(std::string_view query) {
    query_map_t out;
    std::size_t pos = 0;
    while (pos <= query.size()) {
      auto amp = query.find('&', pos);
      auto item = query.substr(pos, amp == std::string_view::npos ? std::string_view::npos : amp - pos);
      if (!item.empty()) {
        auto eq = item.find('=');
        out[std::string(item.substr(0, eq))] = eq == std::string_view::npos ? std::string {} : std::string(item.substr(eq + 1));
      }
      if (amp == std::string_view::npos) {
        break;
      }
      pos = amp + 1;
    }
    return out;
  }

  vr::parse_result_t parse_map(const query_map_t &args) {
    return vr::parse_launch_params([&args](std::string_view name) -> std::optional<std::string> {
      auto it = args.find(name);
      if (it == args.end()) {
        return std::nullopt;
      }
      return it->second;
    });
  }

  /// 必填欄位齊全、其餘用預設值的最小合法參數
  query_map_t minimal_args() {
    return {
      {"vr", "1"},
      {"vrEye", "1728x1728"},
      {"vrHz", "90"},
      {"vrCodecs", "3"},
      {"vrCaps", "3"},
    };
  }

  /// 預期失敗，且錯誤訊息含有 needle
  void expect_error(const query_map_t &args, std::string_view needle) {
    auto r = parse_map(args);
    EXPECT_FALSE(r.params.has_value());
    EXPECT_NE(r.error.find(needle), std::string::npos) << "error was: " << r.error;
  }

  query_map_t with(query_map_t args, const std::string &key, const std::string &value) {
    args[key] = value;
    return args;
  }

  query_map_t without(query_map_t args, const std::string &key) {
    args.erase(key);
    return args;
  }
}  // namespace

TEST(VrParamsTest, MinimalUsesDefaults) {
  auto r = parse_map(minimal_args());
  ASSERT_TRUE(r.params.has_value()) << r.error;
  const auto &p = *r.params;
  EXPECT_EQ(p.eye_width, 1728);
  EXPECT_EQ(p.eye_height, 1728);
  EXPECT_EQ(p.hz, 90);
  EXPECT_EQ(p.period_ns, 1000000000LL / 90);
  for (int v : p.fov) {
    EXPECT_EQ(v, 10000);
  }
  EXPECT_EQ(p.ipd, 6300);
  const std::array<int, 14> eth {-3150, 0, 0, 0, 0, 0, 10000, 3150, 0, 0, 0, 0, 0, 10000};
  EXPECT_EQ(p.eye_to_head, eth);
  EXPECT_EQ(p.caps, 3u);
  EXPECT_EQ(p.codecs, 3u);
  EXPECT_EQ(p.ctrl, "touch");
  EXPECT_EQ(p.overscan, 0);
  EXPECT_FALSE(p.force);
}

TEST(VrParamsTest, DefaultEyeToHeadFollowsIpd) {
  auto r = parse_map(with(minimal_args(), "vrIpd", "6401"));
  ASSERT_TRUE(r.params.has_value()) << r.error;
  EXPECT_EQ(r.params->eye_to_head[0], -3200);
  EXPECT_EQ(r.params->eye_to_head[7], 3200);
}

TEST(VrParamsTest, RoundTrip) {
  vr::launch_params_t p;
  p.eye_width = 2016;
  p.eye_height = 2240;
  p.hz = 120;
  p.period_ns = 8333333;
  p.fov = {-9500, 8800, 10200, -10400, -8800, 9500, 10200, -10400};
  p.ipd = 6450;
  p.eye_to_head = {-3225, 10, -150, 0, 436, 0, 9999, 3225, 10, -150, 0, -436, 0, 9999};
  p.caps = 0x0B;
  p.codecs = VIPLE_VR_CODEC_HEVC | VIPLE_VR_CODEC_H264 | VIPLE_VR_CODEC_AV1;
  p.ctrl = "index";
  p.overscan = 50;
  p.force = true;

  const auto query = vr::format_launch_params(p);
  auto r = parse_map(split_query(query));
  ASSERT_TRUE(r.params.has_value()) << r.error << " query=" << query;
  EXPECT_EQ(*r.params, p);
  EXPECT_EQ(vr::format_launch_params(*r.params), query);
}

TEST(VrParamsTest, FormatMatchesClientOrder) {
  auto r = parse_map(minimal_args());
  ASSERT_TRUE(r.params.has_value());
  EXPECT_EQ(
    vr::format_launch_params(*r.params),
    "vr=1&vrEye=1728x1728&vrHz=90&vrPeriodNs=11111111"
    "&vrFov=10000,10000,10000,10000,10000,10000,10000,10000&vrIpd=6300"
    "&vrEyeToHead=-3150,0,0,0,0,0,10000,3150,0,0,0,0,0,10000"
    "&vrCaps=3&vrCodecs=3&vrCtrl=touch&vrOverscan=0&vrForce=0"
  );
}

TEST(VrParamsTest, CapsAcceptsHexWithOrWithoutPrefix) {
  auto a = parse_map(with(minimal_args(), "vrCaps", "0x1F"));
  ASSERT_TRUE(a.params.has_value()) << a.error;
  EXPECT_EQ(a.params->caps, 0x1Fu);
  auto b = parse_map(with(minimal_args(), "vrCaps", "ff"));
  ASSERT_TRUE(b.params.has_value()) << b.error;
  EXPECT_EQ(b.params->caps, 0xFFu);
}

TEST(VrParamsTest, MissingRequiredFields) {
  expect_error(without(minimal_args(), "vr"), "missing vr");
  expect_error(without(minimal_args(), "vrEye"), "missing vrEye");
  expect_error(without(minimal_args(), "vrHz"), "missing vrHz");
  expect_error(without(minimal_args(), "vrCodecs"), "missing vrCodecs");
  expect_error(without(minimal_args(), "vrCaps"), "missing vrCaps");
}

TEST(VrParamsTest, VrMustBeOne) {
  expect_error(with(minimal_args(), "vr", "2"), "vr='2'");
  expect_error(with(minimal_args(), "vr", ""), "vr=''");
}

TEST(VrParamsTest, OutOfRange) {
  expect_error(with(minimal_args(), "vrEye", "255x1728"), "vrEye.W=255 out of range");
  expect_error(with(minimal_args(), "vrEye", "1728x4097"), "vrEye.H=4097 out of range");
  expect_error(with(minimal_args(), "vrHz", "59"), "vrHz=59 out of range");
  expect_error(with(minimal_args(), "vrHz", "145"), "vrHz=145 out of range");
  expect_error(with(minimal_args(), "vrPeriodNs", "0"), "vrPeriodNs=0 out of range");
  expect_error(with(minimal_args(), "vrIpd", "8001"), "vrIpd=8001 out of range");
  expect_error(with(minimal_args(), "vrOverscan", "201"), "vrOverscan=201 out of range");
  expect_error(with(minimal_args(), "vrFov", "10000,10000,100001,10000,10000,10000,10000,10000"), "vrFov[2]=100001 out of range");
  expect_error(with(minimal_args(), "vrFov", "10000,10000,10000,10000,10000,10000,10000,-100001"), "vrFov[7]=-100001 out of range");
  expect_error(with(minimal_args(), "vrEyeToHead", "-3150,0,0,0,0,0,10000,8001,0,0,0,0,0,10000"), "vrEyeToHead[7]=8001 out of range");
  expect_error(with(minimal_args(), "vrEyeToHead", "-3150,0,0,0,0,0,10001,3150,0,0,0,0,0,10000"), "vrEyeToHead[6]=10001 out of range");
  expect_error(with(minimal_args(), "vrEyeToHead", "-3150,0,0,0,0,0,0,3150,0,0,0,0,0,10000"), "left eye quaternion is not unit length");
  expect_error(with(minimal_args(), "vrCaps", "100000000"), "vrCaps='100000000'");
  expect_error(with(minimal_args(), "vrCodecs", "4294967296"), "vrCodecs=4294967296 out of range");
}

TEST(VrParamsTest, TrailingGarbage) {
  expect_error(with(minimal_args(), "vrHz", "90abc"), "vrHz='90abc'");
  expect_error(with(minimal_args(), "vrHz", "90 "), "vrHz='90 '");
  expect_error(with(minimal_args(), "vrHz", " 90"), "vrHz=' 90'");
  expect_error(with(minimal_args(), "vrHz", "+90"), "vrHz='+90'");
  expect_error(with(minimal_args(), "vrHz", ""), "vrHz=''");
  expect_error(with(minimal_args(), "vrEye", "1728x1728x2"), "vrEye='1728x1728x2'");
  expect_error(with(minimal_args(), "vrEye", "1728*1728"), "vrEye='1728*1728'");
  expect_error(with(minimal_args(), "vrEye", "1728x"), "vrEye.H=''");
  expect_error(with(minimal_args(), "vrCaps", "0x"), "vrCaps='0x'");
  expect_error(with(minimal_args(), "vrCaps", "3g"), "vrCaps='3g'");
  expect_error(with(minimal_args(), "vrFov", "10000,10000,10000,10000,10000,10000,10000,10000x"), "vrFov[7]='10000x'");
  expect_error(with(minimal_args(), "vrCtrl", "touchx"), "vrCtrl='touchx'");
  expect_error(with(minimal_args(), "vrForce", "01"), "vrForce='01'");
}

TEST(VrParamsTest, WrongListCount) {
  expect_error(with(minimal_args(), "vrFov", "10000,10000,10000,10000,10000,10000,10000"), "vrFov needs exactly 8 comma-separated values, got 7");
  expect_error(with(minimal_args(), "vrFov", "10000,10000,10000,10000,10000,10000,10000,10000,10000"), "vrFov needs exactly 8 comma-separated values, got more");
  expect_error(with(minimal_args(), "vrFov", "10000,10000,10000,,10000,10000,10000,10000"), "vrFov[3]=''");
  expect_error(with(minimal_args(), "vrFov", "10000,10000,10000,10000,10000,10000,10000,10000,"), "got more");
  expect_error(with(minimal_args(), "vrEyeToHead", "-3150,0,0,0,0,0,10000"), "vrEyeToHead needs exactly 14 comma-separated values, got 7");
}

TEST(VrParamsTest, NegativeValues) {
  // fov 與 eyeToHead 的元素可以是負值
  auto ok = parse_map(with(with(minimal_args(), "vrFov", "-10000,10000,10000,-10000,-10000,10000,10000,-10000"),
                           "vrEyeToHead",
                           "-3150,-10,-20,0,0,0,-10000,3150,0,0,0,0,0,10000"));
  ASSERT_TRUE(ok.params.has_value()) << ok.error;
  EXPECT_EQ(ok.params->fov[0], -10000);
  EXPECT_EQ(ok.params->eye_to_head[6], -10000);

  // 其餘欄位禁止負值
  expect_error(with(minimal_args(), "vrHz", "-90"), "vrHz='-90' is not a non-negative");
  expect_error(with(minimal_args(), "vrEye", "-1728x1728"), "vrEye.W='-1728' is not a non-negative");
  expect_error(with(minimal_args(), "vrPeriodNs", "-11111111"), "vrPeriodNs='-11111111' is not a non-negative");
  expect_error(with(minimal_args(), "vrIpd", "-6300"), "vrIpd='-6300' is not a non-negative");
  expect_error(with(minimal_args(), "vrCodecs", "-3"), "vrCodecs='-3' is not a non-negative");
  expect_error(with(minimal_args(), "vrOverscan", "-1"), "vrOverscan='-1' is not a non-negative");
  expect_error(with(minimal_args(), "vrIpd", "-0"), "vrIpd='-0' is not a non-negative");
  expect_error(with(minimal_args(), "vrCaps", "-3"), "vrCaps='-3'");
}

// §VR-FOVEA：vrFovea 選填（100＝關）；關閉時 query 與協商回應都和以前一樣，只有真的 driver 會回 fovea=
TEST(VrParamsTest, Foveation) {
  EXPECT_EQ(parse_map(minimal_args()).params->fovea, 100);
  auto r = parse_map(with(minimal_args(), "vrFovea", "150"));
  ASSERT_TRUE(r.params.has_value()) << r.error;
  EXPECT_EQ(r.params->fovea, 150);
  const auto query = vr::format_launch_params(*r.params);
  EXPECT_NE(query.find("&vrForce=0&vrFovea=150"), std::string::npos) << query;
  auto back = parse_map(split_query(query));
  ASSERT_TRUE(back.params.has_value()) << back.error;
  EXPECT_EQ(*back.params, *r.params);
  expect_error(with(minimal_args(), "vrFovea", "99"), "vrFovea=99 out of range");
  expect_error(with(minimal_args(), "vrFovea", "251"), "vrFovea=251 out of range");

  vr::negotiated_t neg;
  neg.params = *r.params;
  neg.guid = "g";
  EXPECT_EQ(vr::format_session_element(neg).find("fovea"), std::string::npos);  // stub 不合成影像
  neg.pcvr = true;
  const auto el = vr::format_session_element(neg);
  EXPECT_EQ(el.substr(el.size() - 10), ";fovea=150") << el;
  neg.params.fovea = 100;
  EXPECT_EQ(vr::format_session_element(neg).find("fovea"), std::string::npos);
}

// 11-10：加 foveaInset 時格式字串少一個 {}，std::format 默默丟掉最後的 gazeFovea=1（眼動注視點整個沒作用）。
// 所有選填項目同時成立時每一項都要在
TEST(VrParamsTest, SessionElementAllOptional) {
  vr::negotiated_t neg;
  neg.params = *parse_map(minimal_args()).params;
  neg.guid = "g";
  neg.pcvr = true;
  neg.multilink = true;
  neg.params.fovea = 187;
  neg.params.fovea_inset_u0 = 7500;
  neg.gaze_fovea = true;
  const auto el = vr::format_session_element(neg);
  EXPECT_NE(el.find(";multilink=1"), std::string::npos) << el;
  EXPECT_NE(el.find(";fovea=187"), std::string::npos) << el;
  EXPECT_NE(el.find(";foveaInset=7500"), std::string::npos) << el;
  EXPECT_EQ(el.substr(el.size() - 12), ";gazeFovea=1") << el;
}

// 沒有注視點編碼時另外要視線；兩個都成立時只回 gazeFovea（它已經包含取樣）
TEST(VrParamsTest, SessionElementGazeUplink) {
  vr::negotiated_t neg;
  neg.params = *parse_map(minimal_args()).params;
  neg.pcvr = true;
  EXPECT_EQ(vr::format_session_element(neg).find("gaze"), std::string::npos);
  neg.gaze_uplink = true;
  EXPECT_NE(vr::format_session_element(neg).find(";gazeUp=1"), std::string::npos);
  neg.gaze_fovea = true;
  EXPECT_EQ(vr::format_session_element(neg).find("gazeUp"), std::string::npos);
}

// §VR-FOVEA-TILES（2026-11-10）：每眼兩塊影像。檔位決定每塊多大（32 的倍數），算圖要比串流大得夠多才分塊
TEST(VrParamsTest, FoveaTilesSizes) {
  const int rw = vr::fovea::render_width(1152, 187, 2700);
  EXPECT_EQ(rw, 2154);
  const auto s = vr::fovea::compute_tiles(1152, 1152, rw, rw, 1);
  ASSERT_TRUE(s.on);
  EXPECT_EQ(s.tile_w, 832);
  EXPECT_EQ(s.tile_h, 832);
  EXPECT_EQ(s.render_w, 2154);
  const auto m = vr::fovea::compute_tiles(1152, 1152, rw, rw, 2);
  ASSERT_TRUE(m.on);
  EXPECT_EQ(m.tile_w, 960);
  const auto l = vr::fovea::compute_tiles(1152, 1152, rw, rw, 3);
  ASSERT_TRUE(l.on);
  EXPECT_EQ(l.tile_w, 1152);
  EXPECT_FALSE(vr::fovea::compute_tiles(1152, 1152, rw, rw, 0).on);
  EXPECT_FALSE(vr::fovea::compute_tiles(1152, 1152, rw, rw, 4).on);
  // 算圖沒有比串流大（或只大一點）：不分塊
  EXPECT_FALSE(vr::fovea::compute_tiles(1152, 1152, 1152, 1152, 1).on);
  EXPECT_FALSE(vr::fovea::compute_tiles(1152, 1152, 1400, 1400, 1).on);
  // 一塊已經佔算圖影像的八成以上：不分塊（每眼 2160、算圖上限 2700 的 large）
  EXPECT_FALSE(vr::fovea::compute_tiles(2160, 2160, 2700, 2700, 3).on);
}

// 分塊時 packed＝2×每塊，回應帶 foveaTiles／foveaRender、不帶 fovea／foveaInset（影像沒有幾何變形）
TEST(VrParamsTest, FoveaTilesSessionElement) {
  vr::negotiated_t neg;
  neg.params = *parse_map(minimal_args()).params;
  neg.params.eye_width = 1152;
  neg.params.eye_height = 1152;
  neg.guid = "g";
  neg.pcvr = true;
  neg.params.fovea = 200;
  EXPECT_FALSE(neg.tiles());
  EXPECT_EQ(neg.packed_width(), 2304);
  EXPECT_EQ(neg.packed_height(), 1152);
  neg.params.tile_w = 832;
  neg.params.tile_h = 832;
  neg.params.tile_render_w = 2154;
  neg.params.tile_render_h = 2154;
  neg.gaze_fovea = true;
  EXPECT_TRUE(neg.tiles());
  EXPECT_EQ(neg.packed_width(), 1664);
  EXPECT_EQ(neg.packed_height(), 1664);
  const auto el = vr::format_session_element(neg);
  EXPECT_NE(el.find("packed=1664x1664;"), std::string::npos) << el;
  EXPECT_NE(el.find(";foveaTiles=832x832;foveaRender=2154x2154"), std::string::npos) << el;
  EXPECT_EQ(el.find(";fovea="), std::string::npos) << el;
  EXPECT_EQ(el.find(";foveaInset="), std::string::npos) << el;
  EXPECT_EQ(el.substr(el.size() - 12), ";gazeFovea=1") << el;
}

// vrFoveaTiles（dev）：0～3，沒帶＝-1；format 只在有帶時輸出，位置在 vrFovea 之後
TEST(VrParamsTest, FoveaTilesRequest) {
  const auto plain = parse_map(minimal_args());
  ASSERT_TRUE(plain.params.has_value()) << plain.error;
  EXPECT_EQ(plain.params->fovea_tiles_req, -1);
  EXPECT_EQ(vr::format_launch_params(*plain.params).find("vrFoveaTiles"), std::string::npos);
  const auto req = parse_map(with(with(minimal_args(), "vrFovea", "200"), "vrFoveaTiles", "2"));
  ASSERT_TRUE(req.params.has_value()) << req.error;
  EXPECT_EQ(req.params->fovea_tiles_req, 2);
  const auto q = vr::format_launch_params(*req.params);
  EXPECT_NE(q.find("&vrFovea=200&vrFoveaTiles=2"), std::string::npos) << q;
  expect_error(with(minimal_args(), "vrFoveaTiles", "4"), "vrFoveaTiles=4 out of range");
}

// §VR-PREDICT（2026-10-10）：vrDispHz 選填＝頭盔的顯示更新率。client 只在它和 vrHz 不同時才帶（§VR-HALF-RATE 半速串流）；
// 不帶或等於 vrHz＝相同，query 和以前逐字一樣
TEST(VrParamsTest, DisplayHz) {
  const auto plain = parse_map(minimal_args());
  ASSERT_TRUE(plain.params.has_value()) << plain.error;
  EXPECT_EQ(plain.params->disp_hz, 0);
  const auto plain_query = vr::format_launch_params(*plain.params);
  EXPECT_EQ(plain_query.find("vrDispHz"), std::string::npos) << plain_query;

  // 半速：頭盔 120 Hz、host 與串流 60 Hz
  const auto half_args = with(with(with(minimal_args(), "vrHz", "60"), "vrPeriodNs", "16666666"), "vrDispHz", "120");
  auto r = parse_map(half_args);
  ASSERT_TRUE(r.params.has_value()) << r.error;
  EXPECT_EQ(r.params->hz, 60);
  EXPECT_EQ(r.params->period_ns, 16666666);
  EXPECT_EQ(r.params->disp_hz, 120);
  const auto query = vr::format_launch_params(*r.params);
  EXPECT_TRUE(query.ends_with("&vrForce=0&vrDispHz=120")) << query;
  auto back = parse_map(split_query(query));
  ASSERT_TRUE(back.params.has_value()) << back.error;
  EXPECT_EQ(*back.params, *r.params);
  EXPECT_EQ(vr::format_launch_params(*back.params), query);
  // 和 vrFovea 一起帶：接在它後面
  auto both = parse_map(with(half_args, "vrFovea", "150"));
  ASSERT_TRUE(both.params.has_value()) << both.error;
  EXPECT_TRUE(vr::format_launch_params(*both.params).ends_with("&vrForce=0&vrFovea=150&vrDispHz=120"));
  // 上限收（VIPLE_VR_HZ_MAX）；下限 60 只有 vrHz 也是 60 時不會被「不可低於 vrHz」擋下，那時等於 vrHz、視同沒帶
  EXPECT_EQ(parse_map(with(with(minimal_args(), "vrHz", "72"), "vrDispHz", "144")).params->disp_hz, 144);
  EXPECT_EQ(parse_map(with(with(with(minimal_args(), "vrHz", "60"), "vrPeriodNs", "16666666"), "vrDispHz", "60")).params->disp_hz, 0);

  // 等於 vrHz：視同沒帶（minimal_args 的 vrHz 是 90）
  auto same = parse_map(with(minimal_args(), "vrDispHz", "90"));
  ASSERT_TRUE(same.params.has_value()) << same.error;
  EXPECT_EQ(same.params->disp_hz, 0);
  EXPECT_EQ(*same.params, *plain.params);
  EXPECT_EQ(vr::format_launch_params(*same.params), plain_query);

  // 範圍、比 vrHz 低、不是整數
  expect_error(with(minimal_args(), "vrDispHz", "59"), "vrDispHz=59 out of range");
  expect_error(with(minimal_args(), "vrDispHz", "145"), "vrDispHz=145 out of range");
  expect_error(with(minimal_args(), "vrDispHz", "72"), "vrDispHz=72 must not be lower than vrHz=90");
  expect_error(with(with(minimal_args(), "vrHz", "120"), "vrDispHz", "60"), "vrDispHz=60 must not be lower than vrHz=120");
  expect_error(with(minimal_args(), "vrDispHz", "-120"), "vrDispHz='-120' is not a non-negative");
  expect_error(with(minimal_args(), "vrDispHz", "120hz"), "vrDispHz='120hz'");
  expect_error(with(minimal_args(), "vrDispHz", ""), "vrDispHz=''");
}

TEST(VrParamsTest, SessionElement) {
  vr::negotiated_t neg;
  neg.params = *parse_map(minimal_args()).params;
  neg.codec = vr::codec_e::hevc;
  neg.recovery_intra = true;
  neg.ir_frames = 8;
  neg.guid = "0000-guid";
  EXPECT_EQ(vr::format_session_element(neg),
            "proto=1;packed=3456x1728;hz=90;codec=hevc;layout=sbs;overscan=0;recovery=intra;irFrames=8;"
            "transport=rtp;universeId=0;session=0000-guid;mode=stub");
  neg.codec = vr::codec_e::h264;
  neg.recovery_intra = false;
  EXPECT_EQ(vr::format_session_element(neg),
            "proto=1;packed=3456x1728;hz=90;codec=h264;layout=sbs;overscan=0;recovery=idr;irFrames=0;"
            "transport=rtp;universeId=0;session=0000-guid;mode=stub");
  // §VR-AV1（2026-12-02）：AV1 是 videoFormat 2，session 元素寫 codec=av1
  neg.codec = vr::codec_e::av1;
  EXPECT_EQ(neg.video_format(), 2);
  EXPECT_EQ(vr::format_session_element(neg),
            "proto=1;packed=3456x1728;hz=90;codec=av1;layout=sbs;overscan=0;recovery=idr;irFrames=0;"
            "transport=rtp;universeId=0;session=0000-guid;mode=stub");
  // §VR-AV1-LOSS：這一場的恢復政策存在協商結果裡（編碼端讀它，不讀全域設定），預設是 idr_feed
  EXPECT_EQ(vr::negotiated_t {}.av1_recovery, vr::av1_recovery_e::idr_feed);
  // lossHold 預設不出現（上面每一個比對都沒有它），設了才多這一項、放在最後面
  neg.loss_hold = true;
  const auto held = vr::format_session_element(neg);
  EXPECT_NE(held.find(";lossHold=1"), std::string::npos);
  EXPECT_EQ(held.rfind(";lossHold=1"), held.size() - std::string(";lossHold=1").size());
  EXPECT_EQ(held.find("holdRfi"), std::string::npos);
  // §VR-AV1-RFI：協商成立才多 holdRfi=1，緊接在 lossHold 之後
  neg.hold_rfi = true;
  EXPECT_EQ(vr::format_session_element(neg), held + ";holdRfi=1");
  neg.hold_rfi = false;
  neg.loss_hold = false;
  EXPECT_EQ(vr::format_session_element(neg).find("lossHold"), std::string::npos);
}

TEST(VrParamsTest, DualEyeIsOptional) {
  // §VR-DUAL-EYE：沒帶 vrDual 的 client（所有已發佈的版本）：參數字串與協商回應都不可以多出這一項
  const auto plain = parse_map(minimal_args());
  ASSERT_TRUE(plain.params.has_value()) << plain.error;
  EXPECT_FALSE(plain.params->dual);
  EXPECT_EQ(vr::format_launch_params(*plain.params).find("vrDual"), std::string::npos);

  const auto asked = parse_map(with(minimal_args(), "vrDual", "1"));
  ASSERT_TRUE(asked.params.has_value()) << asked.error;
  EXPECT_TRUE(asked.params->dual);
  const auto query = vr::format_launch_params(*asked.params);
  EXPECT_NE(query.find("&vrDual=1"), std::string::npos);
  EXPECT_EQ(*parse_map(split_query(query)).params, *asked.params);
  EXPECT_FALSE(parse_map(with(minimal_args(), "vrDual", "0")).params->dual);
  expect_error(with(minimal_args(), "vrDual", "2"), "vrDual");
  expect_error(with(minimal_args(), "vrDual", ""), "vrDual");

  // client 要求了也不代表成立：只有協商結果 dual_eye 才回 dual=1
  vr::negotiated_t neg;
  neg.params = *asked.params;
  neg.codec = vr::codec_e::hevc;
  neg.guid = "0000-guid";
  const auto off = vr::format_session_element(neg);
  EXPECT_EQ(off.find("dual="), std::string::npos);
  neg.dual_eye = true;
  EXPECT_EQ(vr::format_session_element(neg), off + ";dual=1");
  EXPECT_NE(off.find("packed=3456x1728;"), std::string::npos);
  EXPECT_NE(off.find("layout=sbs;"), std::string::npos);
}

TEST(VrSessionStateTest, LossWaveStateMachine) {
  vr::negotiated_t neg;
  neg.params = *parse_map(minimal_args()).params;
  neg.recovery_intra = true;
  neg.ir_frames = 8;
  vr::session_state_t st {neg, nullptr};

  // 第一筆 → 開 wave；client 的第二份 → 吸收
  EXPECT_EQ(st.on_loss(100, 101, VIPLE_VR_LOSS_NETWORK), vr::loss_action_e::new_wave);
  EXPECT_EQ(st.on_loss(100, 101, VIPLE_VR_LOSS_NETWORK), vr::loss_action_e::duplicate);
  // wave 已排定、encoder 還沒開始：更晚的掉幀一樣在 wave 之前 → 吸收
  EXPECT_EQ(st.on_loss(100, 103, VIPLE_VR_LOSS_NETWORK), vr::loss_action_e::absorbed);

  st.on_wave_begin(110, 8, VIPLE_VR_REFRESH_LOSS);
  ASSERT_TRUE(st.active_wave().has_value());
  EXPECT_EQ(st.active_wave()->start_frame, 110u);
  // lastLost < waveStart → 吸收
  EXPECT_EQ(st.on_loss(100, 109, VIPLE_VR_LOSS_RESEND), vr::loss_action_e::absorbed);
  // wave 內的幀掉了 → 重啟 wave
  EXPECT_EQ(st.on_loss(100, 112, VIPLE_VR_LOSS_NETWORK), vr::loss_action_e::new_wave);
  st.on_wave_begin(115, 8, VIPLE_VR_REFRESH_LOSS);
  st.on_wave_end();
  EXPECT_FALSE(st.active_wave().has_value());
  // wave 結束後的新掉幀 → 新 wave
  EXPECT_EQ(st.on_loss(200, 200, VIPLE_VR_LOSS_NETWORK), vr::loss_action_e::new_wave);
  // encoder 放棄（IDR cooldown）→ 下一筆不同的 LOSS 可以再開
  st.on_wave_abort();
  EXPECT_EQ(st.on_loss(200, 201, VIPLE_VR_LOSS_NETWORK), vr::loss_action_e::new_wave);
  EXPECT_EQ(st.stats().loss_rx, 7u);
  EXPECT_EQ(st.stats().refresh_waves, 2u);
}

TEST(VrSessionStateTest, ScheduledWaveEstimateIsStableAndNeverBehindTheLoss) {
  vr::negotiated_t neg;
  neg.params = *parse_map(minimal_args()).params;
  neg.recovery_intra = true;
  neg.ir_frames = 8;
  vr::session_state_t st {neg, nullptr};
  EXPECT_FALSE(st.scheduled_wave().has_value());

  // 排定當下 encoder 即將編第 1003 幀：這就是估計的起點
  st.set_next_frame(1003);
  EXPECT_EQ(st.on_loss(1000, 1000, VIPLE_VR_LOSS_NETWORK), vr::loss_action_e::new_wave);
  ASSERT_TRUE(st.scheduled_wave().has_value());
  EXPECT_EQ(st.scheduled_wave()->start_frame, 1003u);
  EXPECT_EQ(st.scheduled_wave()->frame_cnt, 8);
  EXPECT_EQ(st.scheduled_wave()->reason, VIPLE_VR_REFRESH_LOSS);
  // encoder 已經決定從 1003 開 wave、正在等影像：next_frame 變成 1004，被吸收的 LOSS 回的仍是 1003（不能多算一幀）
  st.set_next_frame(1004);
  EXPECT_EQ(st.on_loss(1000, 1001, VIPLE_VR_LOSS_NETWORK), vr::loss_action_e::absorbed);
  EXPECT_EQ(st.scheduled_wave()->start_frame, 1003u);
  // wave 一直沒開始（等 IDR cooldown）、encoder 繼續出幀，之後又掉了第 1006 幀：估計值推到 1007，重送也一致
  st.set_next_frame(1008);
  EXPECT_EQ(st.on_loss(1000, 1006, VIPLE_VR_LOSS_NETWORK), vr::loss_action_e::absorbed);
  EXPECT_EQ(st.scheduled_wave()->start_frame, 1007u);
  EXPECT_EQ(st.on_loss(1000, 1006, VIPLE_VR_LOSS_RESEND), vr::loss_action_e::absorbed);
  EXPECT_EQ(st.scheduled_wave()->start_frame, 1007u);
  // wave 真的開始之後回的是精確值
  st.on_wave_begin(1009, 8, VIPLE_VR_REFRESH_IDR);
  EXPECT_EQ(st.scheduled_wave()->start_frame, 1009u);
  EXPECT_EQ(st.scheduled_wave()->reason, VIPLE_VR_REFRESH_IDR);
  st.on_wave_end();
  EXPECT_FALSE(st.scheduled_wave().has_value());
}

TEST(VrSessionStateTest, LossResendIsNeverDuplicate) {
  vr::negotiated_t neg;
  neg.params = *parse_map(minimal_args()).params;
  neg.recovery_intra = true;
  neg.ir_frames = 8;
  vr::session_state_t st {neg, nullptr};

  EXPECT_EQ(st.on_loss(300, 300, VIPLE_VR_LOSS_NETWORK), vr::loss_action_e::new_wave);
  // client 的第二份（時間窗內、完全相同）→ 重複
  EXPECT_EQ(st.on_loss(300, 300, VIPLE_VR_LOSS_NETWORK), vr::loss_action_e::duplicate);
  // REFRESH_START 掉了，client 連續重送：每一次都要處理（wave 已排定 → absorbed，呼叫端據此
  // 重送 REFRESH_START），不能被當成重複吞掉
  EXPECT_EQ(st.on_loss(300, 300, VIPLE_VR_LOSS_RESEND), vr::loss_action_e::absorbed);
  EXPECT_EQ(st.on_loss(300, 300, VIPLE_VR_LOSS_RESEND), vr::loss_action_e::absorbed);
  EXPECT_EQ(st.on_loss(300, 300, VIPLE_VR_LOSS_RESEND), vr::loss_action_e::absorbed);
}

TEST(VrSessionStateTest, LossWaveWrapAround) {
  vr::negotiated_t neg;
  neg.recovery_intra = true;
  vr::session_state_t st {neg, nullptr};
  EXPECT_EQ(st.on_loss(0xFFFFFFF0u, 0xFFFFFFF1u, VIPLE_VR_LOSS_NETWORK), vr::loss_action_e::new_wave);
  st.on_wave_begin(0xFFFFFFFEu, 8, VIPLE_VR_REFRESH_LOSS);
  // 0xFFFFFFF5 在 0xFFFFFFFE 之前 → 吸收；迴繞後的 3 在 wave 之後 → 重啟
  EXPECT_EQ(st.on_loss(0xFFFFFFF0u, 0xFFFFFFF5u, VIPLE_VR_LOSS_NETWORK), vr::loss_action_e::absorbed);
  EXPECT_EQ(st.on_loss(0xFFFFFFF0u, 3u, VIPLE_VR_LOSS_NETWORK), vr::loss_action_e::new_wave);
}

// §VR-AV1-RFI：網路丟幀用作廢參考；解碼器自己回報錯誤（DECODE_ERROR）時下一個恢復點一定是 IDR
TEST(VrSessionStateTest, HoldRfiUsesAnIdrAfterADecodeError) {
  vr::negotiated_t neg;
  neg.recovery_intra = true;
  neg.ir_frames = 8;
  neg.rfi = true;
  neg.hold_rfi = true;
  vr::session_state_t st {neg, nullptr};

  // 網路丟幀：給得出作廢的起點，恢復點 105 涵蓋 100～104
  EXPECT_EQ(st.on_loss(100, 101, VIPLE_VR_LOSS_NETWORK), vr::loss_action_e::new_wave);
  auto first = st.take_rfi_first();
  ASSERT_TRUE(first.has_value());
  EXPECT_EQ(*first, 100u);
  st.on_wave_begin(105, 1, VIPLE_VR_REFRESH_LOSS);
  st.on_wave_end();
  EXPECT_EQ(st.on_loss(100, 103, VIPLE_VR_LOSS_NETWORK), vr::loss_action_e::absorbed);

  // 同一段範圍，但這次是解碼器出錯：不可以當成已經處理過，也不可以再用作廢參考
  EXPECT_EQ(st.on_loss(100, 103, VIPLE_VR_LOSS_DECODE_ERROR), vr::loss_action_e::new_wave);
  EXPECT_FALSE(st.take_rfi_first().has_value());
  // IDR 還沒出去之前（最小間隔內）又有網路丟幀：仍然要 IDR
  EXPECT_EQ(st.on_loss(100, 107, VIPLE_VR_LOSS_NETWORK), vr::loss_action_e::absorbed);
  EXPECT_FALSE(st.take_rfi_first().has_value());
  st.on_idr_encoded(110);
  st.on_wave_begin(110, 1, VIPLE_VR_REFRESH_IDR);
  st.on_wave_end();
  // IDR 之後恢復正常
  EXPECT_EQ(st.on_loss(112, 112, VIPLE_VR_LOSS_NETWORK), vr::loss_action_e::new_wave);
  first = st.take_rfi_first();
  ASSERT_TRUE(first.has_value());
  EXPECT_EQ(*first, 112u);
}

// HEVC 的作廢參考（rfi 成立、hold_rfi 沒有）不受影響：解碼錯誤照舊從那一張作廢
TEST(VrSessionStateTest, HevcRfiKeepsUsingInvalidationAfterADecodeError) {
  vr::negotiated_t neg;
  neg.recovery_intra = true;
  neg.ir_frames = 8;
  neg.rfi = true;
  vr::session_state_t st {neg, nullptr};
  EXPECT_EQ(st.on_loss(100, 101, VIPLE_VR_LOSS_DECODE_ERROR), vr::loss_action_e::new_wave);
  EXPECT_TRUE(st.take_rfi_first().has_value());
}

TEST(VrSessionStateTest, RecoveryIdr) {
  vr::negotiated_t neg;
  neg.recovery_intra = false;
  vr::session_state_t st {neg, nullptr};
  EXPECT_EQ(st.on_loss(10, 11, VIPLE_VR_LOSS_NETWORK), vr::loss_action_e::idr);
  EXPECT_EQ(st.on_loss(10, 11, VIPLE_VR_LOSS_NETWORK), vr::loss_action_e::duplicate);
}

TEST(VrSessionStateTest, TrackingOrderAndGap) {
  vr::negotiated_t neg;
  vr::session_state_t st {neg, nullptr};
  EXPECT_FALSE(st.snapshot().has_value());

  VIPLE_VR_TRACKING t {};
  t.version = VIPLE_VR_TRACKING_VERSION;
  t.sampleId = 5;
  t.pose[VIPLE_VR_POSE_HMD].pos[1] = 1.5f;
  t.pose[VIPLE_VR_POSE_HMD].rot[3] = 1.0f;
  EXPECT_TRUE(st.on_tracking(t, false, 0));
  t.sampleId = 4;  // 倒退
  EXPECT_FALSE(st.on_tracking(t, false, 0));
  t.sampleId = 5;  // 重複
  EXPECT_FALSE(st.on_tracking(t, true, 0));
  t.sampleId = 9;  // 跳號 3
  EXPECT_TRUE(st.on_tracking(t, false, 0));
  t.version = 0;  // 版本不合
  t.sampleId = 10;
  EXPECT_FALSE(st.on_tracking(t, false, 0));

  auto s = st.stats();
  EXPECT_EQ(s.pose_rx, 4u);
  EXPECT_EQ(s.pose_ooo, 2u);
  EXPECT_EQ(s.pose_gap, 3u);
  EXPECT_EQ(s.pose_via_quic, 1u);
  EXPECT_EQ(s.pose_bad, 1u);
  EXPECT_EQ(s.last_sample_id, 9u);
  ASSERT_TRUE(st.snapshot().has_value());
  EXPECT_EQ(st.snapshot()->sample_id, 9u);
  EXPECT_FLOAT_EQ(st.snapshot()->pos[1], 1.5f);

  // client 重新計數（大幅倒退）→ 接受並計 resets
  t.version = VIPLE_VR_TRACKING_VERSION;
  st.on_tracking(t, false, 0);  // 10
  for (uint32_t id = 11; id < 3000; ++id) {
    t.sampleId = id;
    st.on_tracking(t, false, 0);
  }
  t.sampleId = 1;
  EXPECT_TRUE(st.on_tracking(t, false, 0));
  EXPECT_EQ(st.stats().pose_resets, 1u);
  EXPECT_EQ(st.snapshot()->sample_id, 1u);
}

TEST(VrSessionStateTest, OutboxAndTlv) {
  vr::negotiated_t neg;
  vr::session_state_t st {neg, nullptr};
  st.queue_state(VIPLE_VR_STATE_STUB_ECHO, 100, VIPLE_VR_STATE_CODE_NONE);
  st.queue_refresh_start({1234, 8, VIPLE_VR_REFRESH_LOSS});
  st.queue_stats();
  auto msgs = st.drain_s2c();
  // REFRESH_START 的第二份延到下一次 drain（分開 datagram），這一次只有 3 則
  ASSERT_EQ(msgs.size(), 3u);
  EXPECT_TRUE(msgs[0].reliable);
  ASSERT_EQ(msgs[0].tlv.size(), 2u + sizeof(VIPLE_VR_TLV_STATE));
  EXPECT_EQ(msgs[0].tlv[0], VIPLE_VR_S2C_STATE);
  EXPECT_EQ(msgs[0].tlv[1], sizeof(VIPLE_VR_TLV_STATE));
  EXPECT_EQ(msgs[0].tlv[2], VIPLE_VR_STATE_STUB_ECHO);
  EXPECT_EQ(msgs[0].tlv[3], 100);
  EXPECT_FALSE(msgs[1].reliable);
  ASSERT_EQ(msgs[1].tlv.size(), 2u + sizeof(VIPLE_VR_TLV_REFRESH_START));
  VIPLE_VR_TLV_REFRESH_START rs;
  std::memcpy(&rs, msgs[1].tlv.data() + 2, sizeof(rs));
  EXPECT_EQ(rs.startFrame, 1234u);
  EXPECT_EQ(rs.frameCnt, 8);
  EXPECT_EQ(rs.reason, VIPLE_VR_REFRESH_LOSS);
  EXPECT_EQ(msgs[2].tlv[0], VIPLE_VR_S2C_STATS);
  EXPECT_EQ(msgs[2].tlv.size(), 2u + sizeof(VIPLE_VR_TLV_STATS));

  auto next = st.drain_s2c();
  ASSERT_EQ(next.size(), 1u);
  EXPECT_FALSE(next[0].reliable);
  EXPECT_EQ(next[0].tlv, msgs[1].tlv);
  EXPECT_TRUE(st.drain_s2c().empty());

  // §VR-DUALGPU：NOTICE 7（{code, reason}）走 reliable
  neg.dual_gpu_unavailable_reason = VIPLE_VR_DUAL_UNAVAIL_NO_SECOND_GPU;
  vr::session_state_t st2 {neg, nullptr};
  ASSERT_TRUE(st2.negotiated().dual_gpu_unavailable_reason.has_value());
  st2.queue_notice(VIPLE_VR_NOTICE_DUAL_GPU_UNAVAILABLE, *st2.negotiated().dual_gpu_unavailable_reason);
  auto nmsgs = st2.drain_s2c();
  ASSERT_EQ(nmsgs.size(), 1u);
  EXPECT_TRUE(nmsgs[0].reliable);
  ASSERT_EQ(nmsgs[0].tlv.size(), 4u);
  EXPECT_EQ(nmsgs[0].tlv[0], VIPLE_VR_S2C_NOTICE);
  EXPECT_EQ(nmsgs[0].tlv[1], 2u);
  EXPECT_EQ(nmsgs[0].tlv[2], VIPLE_VR_NOTICE_DUAL_GPU_UNAVAILABLE);
  EXPECT_EQ(nmsgs[0].tlv[3], VIPLE_VR_DUAL_UNAVAIL_NO_SECOND_GPU);
}

TEST(VrSessionStateTest, ActiveAndBusy) {
  vr::negotiated_t neg;
  neg.owner_uuid = "owner";
  auto st = std::make_shared<vr::session_state_t>(neg, nullptr);

  EXPECT_FALSE(vr::busy_for("other"));
  vr::reserve("owner", std::chrono::seconds {10});
  EXPECT_TRUE(vr::busy_for("other"));
  EXPECT_TRUE(vr::busy_for(""));
  EXPECT_FALSE(vr::busy_for("owner"));

  vr::set_active(st);
  EXPECT_EQ(vr::active(), st);
  EXPECT_TRUE(vr::busy_for("other"));
  EXPECT_FALSE(vr::busy_for("owner"));

  auto other = std::make_shared<vr::session_state_t>(neg, nullptr);
  vr::clear_active_if(other.get());  // 不是目前的 active → 不清
  EXPECT_EQ(vr::active(), st);
  vr::clear_active_if(st.get());
  EXPECT_FALSE(vr::active());
  EXPECT_FALSE(vr::busy_for("other"));

  vr::reserve("owner", std::chrono::seconds {10});
  vr::clear_reservation();
  EXPECT_FALSE(vr::busy_for("other"));
}

// §VR-DUALGPU（2026-12-10）：vrDualGpu=auto|on|off（沒帶或看不懂＝auto）
TEST(VrParamsTest, DualGpuMode) {
  EXPECT_EQ(parse_map(minimal_args()).params->dual_gpu, vr::dual_gpu_req_e::automatic);
  EXPECT_EQ(vr::format_launch_params(*parse_map(minimal_args()).params).find("vrDualGpu"), std::string::npos);

  for (const char *unknown : {"", "yes", "1", "AUTO", "true"}) {
    auto r = parse_map(with(minimal_args(), "vrDualGpu", unknown));
    ASSERT_TRUE(r.params.has_value()) << unknown << ": " << r.error;
    EXPECT_EQ(r.params->dual_gpu, vr::dual_gpu_req_e::automatic) << unknown;
  }

  for (const auto [str, expected] : {
         std::pair {"auto", vr::dual_gpu_req_e::automatic},
         std::pair {"on", vr::dual_gpu_req_e::on},
         std::pair {"off", vr::dual_gpu_req_e::off},
       }) {
    auto r = parse_map(with(minimal_args(), "vrDualGpu", str));
    ASSERT_TRUE(r.params.has_value()) << str << ": " << r.error;
    EXPECT_EQ(r.params->dual_gpu, expected) << str;
    const auto q = vr::format_launch_params(*r.params);
    auto back = parse_map(split_query(q));
    ASSERT_TRUE(back.params.has_value()) << back.error;
    EXPECT_EQ(*back.params, *r.params);
  }
}

// §VR-DEV-NOLEARN（2026-12-19）：vrDev=<遮罩>（開發用無人場次）。沒帶＝0；看不懂也不回 400；有值時 round-trip
TEST(VrParamsTest, DevSessionMask) {
  EXPECT_EQ(parse_map(minimal_args()).params->dev_mask, 0u);
  EXPECT_EQ(vr::format_launch_params(*parse_map(minimal_args()).params).find("vrDev"), std::string::npos);

  for (const char *bad : {"", "-1", "x", "4294967296"}) {
    auto r = parse_map(with(minimal_args(), "vrDev", bad));
    ASSERT_TRUE(r.params.has_value()) << bad << ": " << r.error;
    EXPECT_EQ(r.params->dev_mask, vr::dev_session::k_unparsed) << bad;
  }

  auto r = parse_map(with(minimal_args(), "vrDev", "6"));
  ASSERT_TRUE(r.params.has_value()) << r.error;
  EXPECT_EQ(r.params->dev_mask, vr::dev_session::k_synthetic_hmd | vr::dev_session::k_puppet);
  const auto q = vr::format_launch_params(*r.params);
  EXPECT_TRUE(q.ends_with("&vrDev=6")) << q;
  auto back = parse_map(split_query(q));
  ASSERT_TRUE(back.params.has_value()) << back.error;
  EXPECT_EQ(*back.params, *r.params);
}
