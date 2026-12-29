/**
 * @file src/vr/vr_session.cpp
 * @brief VipleStream 2.0 §VR：/launch VR 參數的嚴格解析、協商結果格式化與 VR session 共享狀態。
 *
 * 只依賴標準函式庫與 VipleVr.h（見 vr_session.h 檔頭），log 由呼叫端負責。
 */
// standard includes
#include <algorithm>
#include <charconv>
#include <cstring>
#include <format>
#include <system_error>
#include <utility>

// local includes
#include "vr_dev_session.h"
#include "vr_session.h"

namespace vr {

  namespace {
    // vrPeriodNs 的合理性範圍：VipleVr.h 沒有定義，這裡取「最高 Hz 的一半週期」到
    // 「最低 Hz 的兩倍週期」，只擋明顯錯誤的值（0、負值、單位寫錯）。
    constexpr int64_t kPeriodNsMin = 1000000000LL / (VIPLE_VR_HZ_MAX * 2);
    constexpr int64_t kPeriodNsMax = 2LL * 1000000000LL / VIPLE_VR_HZ_MIN;

    // vrEyeToHead：位置分量（mm×100）的合理範圍借用 IPD 上限（±80 mm；眼睛相對頭部中心
    // 的位移不會比這個大），四元數分量（×10000）不可超過 1，且長度要接近 1（容許 2% 的
    // 定點數捨入誤差）。
    constexpr int kEyePosMax = VIPLE_VR_IPD_MAX;
    constexpr int kQuatUnit = 10000;
    constexpr int64_t kQuatNormSqTolerance = 2000000;  // 1e8 的 2%

    // 已排定但 encoder 遲遲沒開始的 wave、或開始後遲遲沒結束的 wave，逾時就當作不存在，
    // 避免 encoder 重建之類的意外讓 LOSS 永遠被吸收。
    constexpr auto kWavePendingTimeout = std::chrono::milliseconds {1000};
    constexpr auto kWaveActiveTimeout = std::chrono::milliseconds {3000};

    // sampleId 一次倒退超過這麼多，視為 client 重新開始計數（例如 tracking 執行緒重啟），
    // 不然 server 會把之後所有樣本都當成亂序、回聲永遠停在舊樣本。
    constexpr int32_t kSampleIdResetThreshold = 1024;

    // outbox 上限：control 執行緒至少每 150 ms（VR session 4 ms）drain 一次，正常不會堆積。
    constexpr std::size_t kOutboxMax = 64;

    /// 十進位整數：可帶一個 '-'（allow_negative 時），不接受 '+'、空白與尾端垃圾
    bool parse_dec(std::string_view s, bool allow_negative, int64_t &out) {
      if (s.empty() || s[0] == '+') {
        return false;
      }
      if (s[0] == '-' && !allow_negative) {
        return false;
      }
      auto [ptr, ec] = std::from_chars(s.data(), s.data() + s.size(), out, 10);
      return ec == std::errc {} && ptr == s.data() + s.size();
    }

    /// 十六進位（可帶 0x／0X 前綴），範圍 0..0xFFFFFFFF
    bool parse_hex_u32(std::string_view s, uint32_t &out) {
      if (s.size() >= 2 && s[0] == '0' && (s[1] == 'x' || s[1] == 'X')) {
        s.remove_prefix(2);
      }
      if (s.empty()) {
        return false;
      }
      uint64_t value = 0;
      auto [ptr, ec] = std::from_chars(s.data(), s.data() + s.size(), value, 16);
      if (ec != std::errc {} || ptr != s.data() + s.size() || value > 0xFFFFFFFFULL) {
        return false;
      }
      out = (uint32_t) value;
      return true;
    }

    std::string range_error(std::string_view name, std::string_view value, int64_t lo, int64_t hi) {
      return std::format("{}={} out of range [{},{}]", name, value, lo, hi);
    }

    /// 解析單一整數欄位並檢查範圍；失敗時寫 error 回傳 false
    bool parse_int_field(std::string_view name, std::string_view value, bool allow_negative, int64_t lo, int64_t hi, int64_t &out, std::string &error) {
      if (!parse_dec(value, allow_negative, out)) {
        error = allow_negative ? std::format("{}='{}' is not a decimal integer", name, value) :
                                 std::format("{}='{}' is not a non-negative decimal integer", name, value);
        return false;
      }
      if (out < lo || out > hi) {
        error = range_error(name, value, lo, hi);
        return false;
      }
      return true;
    }

    /// 解析逗號分隔的整數清單，個數必須剛好 N
    template<std::size_t N>
    bool parse_int_list(std::string_view name, std::string_view value, int64_t lo, int64_t hi, std::array<int, N> &out, std::string &error) {
      std::size_t count = 0;
      std::size_t pos = 0;
      while (true) {
        auto comma = value.find(',', pos);
        auto item = value.substr(pos, comma == std::string_view::npos ? std::string_view::npos : comma - pos);
        if (count >= N) {
          error = std::format("{} needs exactly {} comma-separated values, got more", name, N);
          return false;
        }
        int64_t v = 0;
        if (!parse_dec(item, true, v)) {
          error = std::format("{}[{}]='{}' is not a decimal integer", name, count, item);
          return false;
        }
        if (v < lo || v > hi) {
          error = std::format("{}[{}]={} out of range [{},{}]", name, count, v, lo, hi);
          return false;
        }
        out[count++] = (int) v;
        if (comma == std::string_view::npos) {
          break;
        }
        pos = comma + 1;
      }
      if (count != N) {
        error = std::format("{} needs exactly {} comma-separated values, got {}", name, N, count);
        return false;
      }
      return true;
    }

    std::string join_ints(const int *values, std::size_t count) {
      std::string out;
      for (std::size_t i = 0; i < count; ++i) {
        if (i) {
          out += ',';
        }
        out += std::to_string(values[i]);
      }
      return out;
    }
  }  // namespace

  parse_result_t parse_launch_params(const query_lookup_t &lookup) {
    parse_result_t result;
    launch_params_t p;
    auto &error = result.error;

    auto fail = [&result](std::string message) {
      result.params.reset();
      result.error = std::move(message);
      return result;
    };

    // vr=1（必填，只接受 "1"）
    {
      auto v = lookup("vr");
      if (!v) {
        return fail("missing vr");
      }
      if (*v != "1") {
        return fail(std::format("vr='{}' must be 1", *v));
      }
    }

    // vrEye=WxH（必填）
    {
      auto v = lookup("vrEye");
      if (!v) {
        return fail("missing vrEye");
      }
      std::string_view eye = *v;
      auto x = eye.find('x');
      if (x == std::string_view::npos || eye.find('x', x + 1) != std::string_view::npos) {
        return fail(std::format("vrEye='{}' must be WxH", eye));
      }
      int64_t w = 0;
      int64_t h = 0;
      if (!parse_int_field("vrEye.W", eye.substr(0, x), false, VIPLE_VR_EYE_DIM_MIN, VIPLE_VR_EYE_DIM_MAX, w, error) ||
          !parse_int_field("vrEye.H", eye.substr(x + 1), false, VIPLE_VR_EYE_DIM_MIN, VIPLE_VR_EYE_DIM_MAX, h, error)) {
        return fail(error);
      }
      p.eye_width = (int) w;
      p.eye_height = (int) h;
    }

    // vrHz（必填）
    {
      auto v = lookup("vrHz");
      if (!v) {
        return fail("missing vrHz");
      }
      int64_t hz = 0;
      if (!parse_int_field("vrHz", *v, false, VIPLE_VR_HZ_MIN, VIPLE_VR_HZ_MAX, hz, error)) {
        return fail(error);
      }
      p.hz = (int) hz;
    }

    // vrPeriodNs（選填，預設 1e9/hz）
    if (auto v = lookup("vrPeriodNs")) {
      if (!parse_int_field("vrPeriodNs", *v, false, kPeriodNsMin, kPeriodNsMax, p.period_ns, error)) {
        return fail(error);
      }
    } else {
      p.period_ns = 1000000000LL / p.hz;
    }

    // vrFov（選填，預設 8×10000；元素可為負值）
    if (auto v = lookup("vrFov")) {
      if (!parse_int_list("vrFov", *v, -VIPLE_VR_FOV_TAN_MAX, VIPLE_VR_FOV_TAN_MAX, p.fov, error)) {
        return fail(error);
      }
    } else {
      p.fov.fill(10000);
    }

    // vrIpd（選填，預設 6300）
    if (auto v = lookup("vrIpd")) {
      int64_t ipd = 0;
      if (!parse_int_field("vrIpd", *v, false, 0, VIPLE_VR_IPD_MAX, ipd, error)) {
        return fail(error);
      }
      p.ipd = (int) ipd;
    }

    // vrEyeToHead（選填；預設左眼 (-ipd/2,0,0)、右眼 (+ipd/2,0,0)、單位四元數）
    if (auto v = lookup("vrEyeToHead")) {
      // 先以最寬的範圍解析（個數、語法、±10000），再逐欄檢查位置與四元數
      if (!parse_int_list("vrEyeToHead", *v, -std::max(kEyePosMax, kQuatUnit), std::max(kEyePosMax, kQuatUnit), p.eye_to_head, error)) {
        return fail(error);
      }
      for (int eye = 0; eye < 2; ++eye) {
        const int *e = &p.eye_to_head[eye * 7];
        for (int i = 0; i < 3; ++i) {
          if (e[i] < -kEyePosMax || e[i] > kEyePosMax) {
            return fail(std::format("vrEyeToHead[{}]={} out of range [{},{}] (position, mm*100)", eye * 7 + i, e[i], -kEyePosMax, kEyePosMax));
          }
        }
        int64_t norm_sq = 0;
        for (int i = 3; i < 7; ++i) {
          if (e[i] < -kQuatUnit || e[i] > kQuatUnit) {
            return fail(std::format("vrEyeToHead[{}]={} out of range [{},{}] (quaternion, x10000)", eye * 7 + i, e[i], -kQuatUnit, kQuatUnit));
          }
          norm_sq += (int64_t) e[i] * e[i];
        }
        const int64_t unit_sq = (int64_t) kQuatUnit * kQuatUnit;
        if (norm_sq < unit_sq - kQuatNormSqTolerance || norm_sq > unit_sq + kQuatNormSqTolerance) {
          return fail(std::format("vrEyeToHead {} eye quaternion is not unit length", eye == 0 ? "left" : "right"));
        }
      }
    } else {
      const int half = p.ipd / 2;
      p.eye_to_head = {-half, 0, 0, 0, 0, 0, kQuatUnit, half, 0, 0, 0, 0, 0, kQuatUnit};
    }

    // vrCaps（必填，十六進位）
    {
      auto v = lookup("vrCaps");
      if (!v) {
        return fail("missing vrCaps");
      }
      if (!parse_hex_u32(*v, p.caps)) {
        return fail(std::format("vrCaps='{}' is not a 32-bit hexadecimal value", *v));
      }
    }

    // vrCodecs（必填，十進位 bitmask）
    {
      auto v = lookup("vrCodecs");
      if (!v) {
        return fail("missing vrCodecs");
      }
      int64_t codecs = 0;
      if (!parse_int_field("vrCodecs", *v, false, 0, 0xFFFFFFFFLL, codecs, error)) {
        return fail(error);
      }
      p.codecs = (uint32_t) codecs;
    }

    // vrCtrl（選填，預設 touch）
    if (auto v = lookup("vrCtrl")) {
      if (*v != "touch" && *v != "index") {
        return fail(std::format("vrCtrl='{}' must be touch or index", *v));
      }
      p.ctrl = *v;
    }

    // vrOverscan（選填，預設 0）
    if (auto v = lookup("vrOverscan")) {
      int64_t overscan = 0;
      if (!parse_int_field("vrOverscan", *v, false, 0, VIPLE_VR_OVERSCAN_MAX, overscan, error)) {
        return fail(error);
      }
      p.overscan = (int) overscan;
    }

    // vrFovea（選填，預設 100＝關）
    if (auto v = lookup("vrFovea")) {
      int64_t fovea = 100;
      if (!parse_int_field("vrFovea", *v, false, 100, 250, fovea, error)) {
        return fail(error);
      }
      p.fovea = (int) fovea;
    }

    // vrFoveaTiles（選填）：§VR-FOVEA-TILES 的大小，1 small、2 medium、3 large（client 設定頁的小／中／大）；
    // 0＝這一場不分塊（dev）；沒帶＝照 host 設定
    if (auto v = lookup("vrFoveaTiles")) {
      int64_t tier = 0;
      if (!parse_int_field("vrFoveaTiles", *v, false, 0, 3, tier, error)) {
        return fail(error);
      }
      p.fovea_tiles_req = (int) tier;
    }

    // vrDispHz（選填）：頭盔的顯示更新率。client 只在它和 vrHz 不同時才帶（半速串流）；不帶或等於 vrHz＝相同
    if (auto v = lookup("vrDispHz")) {
      int64_t disp_hz = 0;
      if (!parse_int_field("vrDispHz", *v, false, VIPLE_VR_HZ_MIN, VIPLE_VR_HZ_MAX, disp_hz, error)) {
        return fail(error);
      }
      if (disp_hz < p.hz) {
        return fail(std::format("vrDispHz={} must not be lower than vrHz={}", disp_hz, p.hz));
      }
      p.disp_hz = disp_hz == p.hz ? 0 : (int) disp_hz;
    }

    // vrForce（選填，預設 0）
    if (auto v = lookup("vrForce")) {
      if (*v != "0" && *v != "1") {
        return fail(std::format("vrForce='{}' must be 0 or 1", *v));
      }
      p.force = (*v == "1");
    }

    // vrSrvFruc（選填，預設 0）：§VR-FRUC-SRV，client 要求 server 協力向量補幀
    if (auto v = lookup("vrSrvFruc")) {
      int64_t sf = 0;
      if (!parse_int_field("vrSrvFruc", *v, false, 0, 1, sf, error)) {
        return fail(error);
      }
      p.srv_fruc = (sf != 0);
    }

    // vrDual（選填，預設 0）：§VR-DUAL-EYE，client 解得了一幀兩張影像
    if (auto v = lookup("vrDual")) {
      int64_t d = 0;
      if (!parse_int_field("vrDual", *v, false, 0, 1, d, error)) {
        return fail(error);
      }
      p.dual = (d != 0);
    }

    // vrDualCodecs（選填，十進位 bitmask，預設 0）：§VR-DUAL-OFFER，vrCodecs 選了 AV1 的 client 另外提「HEVC 也解得了一幀兩張」。
    // 範圍跟 vrCodecs 一樣收整個 32 位元：以後的 client 多帶別的位元時這版 server 不回 400，選格式時只看認得的位元
    if (auto v = lookup("vrDualCodecs")) {
      int64_t dc = 0;
      if (!parse_int_field("vrDualCodecs", *v, false, 0, 0xFFFFFFFFLL, dc, error)) {
        return fail(error);
      }
      p.dual_codecs = (uint32_t) dc;
    }

    // vrMvHalf（選填，預設 0）：§VR-MV-HALF，client 要協力向量、但只在半速（主機分頻）的那一段
    if (auto v = lookup("vrMvHalf")) {
      int64_t mh = 0;
      if (!parse_int_field("vrMvHalf", *v, false, 0, 1, mh, error)) {
        return fail(error);
      }
      p.mv_half = (mh != 0);
    }

    // vrDualGpu（選填，預設 auto）：§VR-DUALGPU（2026-12-10），auto｜on｜off；沒帶或看不懂＝auto（不回 400）
    if (auto v = lookup("vrDualGpu")) {
      if (*v == "on") {
        p.dual_gpu = dual_gpu_req_e::on;
      } else if (*v == "off") {
        p.dual_gpu = dual_gpu_req_e::off;
      } else {
        p.dual_gpu = dual_gpu_req_e::automatic;
      }
    }

    // vrDev（選填）：§VR-DEV-NOLEARN，開發用的姿態／時序替代遮罩（vr_dev_session.h）。只是提示，看不懂也不回 400
    if (auto v = lookup("vrDev")) {
      p.dev_mask = dev_session::parse_mask(std::string_view(*v));
    }

    // §VR-PLAYAREA（選填）：vrPlayArea=<寬mm>x<深mm>
    bool play_area_ok = false;
    if (auto v = lookup("vrPlayArea")) {
      auto sep = v->find('x');
      if (sep == std::string::npos) {
        sep = v->find('X');
      }
      if (sep != std::string::npos) {
        auto w_str = std::string_view(*v).substr(0, sep);
        auto d_str = std::string_view(*v).substr(sep + 1);
        int64_t w = 0, d = 0;
        if (parse_dec(w_str, false, w) && parse_dec(d_str, false, d) &&
            w >= VIPLE_VR_PLAYAREA_MIN_MM && w <= VIPLE_VR_PLAYAREA_MAX_MM &&
            d >= VIPLE_VR_PLAYAREA_MIN_MM && d <= VIPLE_VR_PLAYAREA_MAX_MM) {
          p.play_area_w_mm = (int) w;
          p.play_area_d_mm = (int) d;
          p.has_play_area = true;
          play_area_ok = true;
        }
      }
      if (!play_area_ok) {
        p.play_area_w_mm = VIPLE_VR_PLAYAREA_DEFAULT_W_MM;
        p.play_area_d_mm = VIPLE_VR_PLAYAREA_DEFAULT_D_MM;
      }
    } else {
      p.play_area_w_mm = VIPLE_VR_PLAYAREA_DEFAULT_W_MM;
      p.play_area_d_mm = VIPLE_VR_PLAYAREA_DEFAULT_D_MM;
    }

    // §VR-PLAYAREA（選填）：vrSeated=<x_mm>,<y_mm>,<z_mm>,<yaw 毫度>
    bool seated_ok = false;
    if (auto v = lookup("vrSeated")) {
      std::array<int, 4> seated_raw {};
      std::string seated_err;
      if (parse_int_list<4>("vrSeated", *v, -100000000, 100000000, seated_raw, seated_err)) {
        const int x = seated_raw[0];
        const int y = seated_raw[1];
        const int z = seated_raw[2];
        const int yaw = seated_raw[3];
        if (x >= VIPLE_VR_SEATED_POS_MIN_MM && x <= VIPLE_VR_SEATED_POS_MAX_MM &&
            y >= VIPLE_VR_SEATED_HEIGHT_MIN_MM && y <= VIPLE_VR_SEATED_HEIGHT_MAX_MM &&
            z >= VIPLE_VR_SEATED_POS_MIN_MM && z <= VIPLE_VR_SEATED_POS_MAX_MM &&
            yaw >= VIPLE_VR_SEATED_YAW_MDEG_MIN && yaw <= VIPLE_VR_SEATED_YAW_MDEG_MAX) {
          p.seated_pos_mm = {x, y, z};
          p.seated_yaw_mdeg = yaw;
          p.has_seated = true;
          seated_ok = true;
        }
      }
      if (!seated_ok) {
        p.seated_pos_mm = {VIPLE_VR_SEATED_DEFAULT_X_MM, VIPLE_VR_SEATED_DEFAULT_Y_MM, VIPLE_VR_SEATED_DEFAULT_Z_MM};
        p.seated_yaw_mdeg = VIPLE_VR_SEATED_DEFAULT_YAW_MDEG;
      }
    } else {
      p.seated_pos_mm = {VIPLE_VR_SEATED_DEFAULT_X_MM, VIPLE_VR_SEATED_DEFAULT_Y_MM, VIPLE_VR_SEATED_DEFAULT_Z_MM};
      p.seated_yaw_mdeg = VIPLE_VR_SEATED_DEFAULT_YAW_MDEG;
    }


    result.params = std::move(p);
    result.error.clear();
    return result;
  }

  std::string format_launch_params(const launch_params_t &p) {
    return std::format(
      "vr=1&vrEye={}x{}&vrHz={}&vrPeriodNs={}&vrFov={}&vrIpd={}&vrEyeToHead={}&vrCaps={:x}&vrCodecs={}&vrCtrl={}&vrOverscan={}&vrForce={}{}{}{}{}{}{}{}{}{}{}{}",
      p.eye_width,
      p.eye_height,
      p.hz,
      p.period_ns,
      join_ints(p.fov.data(), p.fov.size()),
      p.ipd,
      join_ints(p.eye_to_head.data(), p.eye_to_head.size()),
      p.caps,
      p.codecs,
      p.ctrl,
      p.overscan,
      p.force ? 1 : 0,
      // §VR-FOVEA：關閉時不帶（舊 server 不認得的 key 會略過，但字串維持和以前一樣）
      p.fovea > 100 ? std::format("&vrFovea={}", p.fovea) : std::string(),
      // §VR-FOVEA-TILES：client 有指定大小時才帶（和 moonlight-qt 的 toQuery 同一個位置）
      p.fovea_tiles_req >= 0 ? std::format("&vrFoveaTiles={}", p.fovea_tiles_req) : std::string(),
      // 半速串流才帶（顯示更新率和 vrHz 不同）；其他時候字串維持和以前一樣
      p.disp_hz > 0 && p.disp_hz != p.hz ? std::format("&vrDispHz={}", p.disp_hz) : std::string(),
      // §VR-PLAYAREA：有指定遊玩區時帶上
      p.has_play_area ? std::format("&vrPlayArea={}x{}", p.play_area_w_mm, p.play_area_d_mm) : std::string(),
      // §VR-PLAYAREA：有指定坐姿零點時帶上
      p.has_seated ? std::format("&vrSeated={},{},{},{}", p.seated_pos_mm[0], p.seated_pos_mm[1], p.seated_pos_mm[2], p.seated_yaw_mdeg) : std::string(),
      p.srv_fruc ? "&vrSrvFruc=1" : "",
      p.dual ? "&vrDual=1" : "",
      // §VR-MV-HALF：有帶才多這一項（其他時候字串和以前一樣）
      p.mv_half ? "&vrMvHalf=1" : "",
      // §VR-DUAL-OFFER：有帶才多這一項（其他時候字串和以前一樣）
      p.dual_codecs != 0 ? std::format("&vrDualCodecs={}", p.dual_codecs) : std::string(),
      // §VR-DUALGPU（2026-12-10）：非預設才帶，預設（auto）字串維持和以前一樣
      p.dual_gpu != dual_gpu_req_e::automatic ? std::format("&vrDualGpu={}", dual_gpu_req_name(p.dual_gpu)) : std::string(),
      // §VR-DEV-NOLEARN：開發用的場次才帶（一般場次字串和以前一樣）
      p.dev_mask != 0 ? std::format("&vrDev={}", p.dev_mask) : std::string()
    );
  }

  const char *codec_name(codec_e codec) {
    return codec == codec_e::hevc ? "hevc" : codec == codec_e::av1 ? "av1" : codec == codec_e::pyrowave ? "pyrowave" : "h264";
  }

  std::string format_session_element(const negotiated_t &neg) {
    return std::format(
      "proto={};packed={}x{};hz={};codec={};layout=sbs;overscan={};recovery={};irFrames={};transport=rtp;universeId={};session={};mode={}{}{}{}{}{}{}{}{}{}{}",
      VIPLE_VR_PROTO_VERSION,
      neg.packed_width(),
      neg.packed_height(),
      neg.params.hz,
      codec_name(neg.codec),
      neg.params.overscan,
      neg.recovery_intra ? "intra" : "idr",
      neg.recovery_intra ? neg.client_ir_frames() : 0,
      // M1b S1-11（K24）：pcvr 的 universeId 固定 0x5649504C（uint32）；stub 維持 0
      neg.pcvr ? 1447645260u : 0u,
      neg.guid,
      neg.pcvr ? "pcvr" : "stub",
      // §VR-MULTILINK：只在協商成立時多這一項（舊 client 不認得的 key 會略過）
      neg.multilink ? ";multilink=1" : "",
      // §VR-FOVEA：只有真的 driver 會做（stub 不合成影像）；回了這一項 client 才還原
      // §VR-FOVEA-TILES：分塊時影像沒有幾何變形，不回 fovea=（client 就不還原）
      neg.pcvr && neg.params.fovea > 100 && !neg.tiles() ? std::format(";fovea={}", neg.params.fovea) : std::string(),
      // §VR-FOVEA-INSET：分段注視點曲線的 u0（×10000）；只回給宣告懂的 client（協商時就檢查過）
      neg.pcvr && neg.params.fovea > 100 && !neg.tiles() && neg.params.fovea_inset_u0 > 0 ? std::format(";foveaInset={}", neg.params.fovea_inset_u0) : std::string(),
      // §VR-FOVEA-TILES：每塊尺寸與每眼算圖尺寸（packed＝2×每塊）；只回給宣告懂的 client
      neg.pcvr && neg.tiles() ? std::format(";foveaTiles={}x{};foveaRender={}x{}", neg.params.tile_w, neg.params.tile_h, neg.params.tile_render_w, neg.params.tile_render_h) : std::string(),
      // §VR-GAZE-FOVEA：注視點動態中心協商成功時標註
      // 11-10：加 foveaInset 時漏了一個 {}，std::format 會丟掉多的參數 → gazeFovea=1 沒送、眼動沒作用；新增項目時佔位符要一起加
      neg.gaze_fovea ? ";gazeFovea=1" : neg.gaze_uplink ? ";gazeUp=1" : "",
      neg.srv_fruc ? ";vrSrvFruc=1" : "",
      // §VR-AV1-LOSS：丟幀後停送到 IDR（舊 client 不認得這個 key，照送幀）
      neg.loss_hold ? ";lossHold=1" : "",
      // §VR-AV1-RFI：停送也可以由作廢參考的恢復幀（frameType=5）結束；只回給宣告 VIPLE_VR_CLIENT_CAP_HOLD_RFI 的 client
      neg.hold_rfi ? ";holdRfi=1" : "",
      // §VR-DUAL-EYE：一幀兩張影像（只回給帶了 vrDual=1 的 client）
      neg.dual_eye ? ";dual=1" : "",
      // §VR-MV-HALF：向量只在半速時送（只回給帶 vrMvHalf=1、沒帶 vrSrvFruc=1 的 client；前面的 vrSrvFruc=1 這時也在）
      neg.mv_half ? ";vrMvHalf=1" : ""
    );
  }

  const char *loss_action_name(loss_action_e action) {
    switch (action) {
      case loss_action_e::new_wave:
        return "wave";
      case loss_action_e::duplicate:
        return "absorbed(dup)";
      case loss_action_e::absorbed:
        return "absorbed";
      case loss_action_e::idr:
        return "idr";
    }
    return "?";
  }

  // ── session_state_t ──────────────────────────────────────────────────

  session_state_t::session_state_t(negotiated_t neg, const void *stream_session, int64_t clock_frequency):
      neg_ {std::move(neg)},
      stream_session_ {stream_session},
      clock_frequency_ {clock_frequency} {
    if (clock_frequency > 0) {
      clock_.emplace(clock_frequency);
    }
    refresh_.reset(neg_.params.hz * 10);  // §VR-RATE-HZ：從協商的更新率開始
  }

  session_state_t::arrival_stats_t session_state_t::take_arrival_stats() {
    std::lock_guard lk {pose_mtx_};
    arrival_stats_t r = arrival_win_;
    arrival_win_ = {};
    return r;
  }

  bool session_state_t::on_tracking(const VIPLE_VR_TRACKING &sample, bool via_quic, int64_t arrival_ticks, tracking_timing_t *timing) {
    if (timing) {
      *timing = {};
      timing->clock_enabled = clock_.has_value();
      timing->arrival_ticks = arrival_ticks;
    }

    if (sample.version < VIPLE_VR_TRACKING_VERSION || sample.sampleId == 0) {
      pose_bad_.fetch_add(1, std::memory_order_relaxed);
      return false;
    }

    pose_rx_.fetch_add(1, std::memory_order_relaxed);
    if (via_quic) {
      pose_via_quic_.fetch_add(1, std::memory_order_relaxed);
    }

    // §M1b S1-12：時鐘對映。亂序／重複的樣本也餵（d 仍是有效量測）。估計器的鎖與 pose 的鎖分開、
    // 不巢狀：兩條執行緒搶鎖的順序可能與到達順序相反，估計器內部會把時刻單調化。
    int64_t target_ticks = 0;
    if (clock_) {
      const auto rtt = clk::select_rtt(rtt_quic_ns_.load(std::memory_order_relaxed), rtt_enet_ms_.load(std::memory_order_relaxed));
      clk::sample_result_t res;
      {
        std::lock_guard clk_lk {clock_mtx_};
        res = clock_->on_sample(arrival_ticks, sample.sampleTimeNs, sample.predictNs, via_quic, rtt);
      }
      target_ticks = res.target_server_ticks;
      if (timing) {
        timing->clock_fed = true;
        timing->target_server_ticks = target_ticks;
        timing->clock = res;
      }
    }

    std::lock_guard lk {pose_mtx_};
    if (latest_) {
      const int32_t delta = (int32_t) (sample.sampleId - latest_->sample_id);
      if (delta <= 0 && delta > -kSampleIdResetThreshold) {
        // 倒退或重複：只計數，不覆蓋最新樣本
        pose_ooo_.fetch_add(1, std::memory_order_relaxed);
        return false;
      }
      if (delta > 1) {
        pose_gap_.fetch_add((uint64_t) (delta - 1), std::memory_order_relaxed);
      } else if (delta <= -kSampleIdResetThreshold) {
        pose_resets_.fetch_add(1, std::memory_order_relaxed);
      }
    }

    // 2026-10-05：被採用的樣本之間的到達間隔（server 收到的時刻）。> 2T 就會在 driver 觸發 stale 規則；
    // 和 driver 的 tracking 10s（arrivalMaxMs／gt2T）對照，分得出空窗是網路造成還是 server 轉送造成
    if (latest_ && clock_frequency_ > 0 && arrival_ticks > latest_->arrival_ticks) {
      const int64_t gap_us = (arrival_ticks - latest_->arrival_ticks) * 1'000'000 / clock_frequency_;
      const int64_t period_ns = neg_.params.period_ns > 0 ? neg_.params.period_ns : (neg_.params.hz > 0 ? 1'000'000'000LL / neg_.params.hz : 0);
      arrival_win_.max_us = std::max(arrival_win_.max_us, gap_us);
      if (period_ns > 0 && gap_us * 1000 > 2 * period_ns) {
        ++arrival_win_.gt2t;
      }
    }

    pose_sample_t s;
    s.sample_id = sample.sampleId;
    s.space_epoch = sample.spaceEpoch;
    s.sample_time_ns = sample.sampleTimeNs;
    s.predict_ns = sample.predictNs;
    const auto &hmd = sample.pose[VIPLE_VR_POSE_HMD];
    std::memcpy(s.pos, hmd.pos, sizeof(s.pos));
    std::memcpy(s.rot, hmd.rot, sizeof(s.rot));
    s.arrival_ticks = arrival_ticks;
    s.target_server_ticks = target_ticks;
    latest_ = s;
    last_sample_id_.store(sample.sampleId, std::memory_order_relaxed);
    return true;
  }

  void session_state_t::count_bad_tracking() {
    pose_bad_.fetch_add(1, std::memory_order_relaxed);
  }

  std::optional<pose_sample_t> session_state_t::snapshot() const {
    std::lock_guard lk {pose_mtx_};
    return latest_;
  }

  std::optional<clk::stats_t> session_state_t::clock_stats(bool with_jitter) const {
    if (!clock_) {
      return std::nullopt;
    }
    std::lock_guard lk {clock_mtx_};
    return clock_->stats(with_jitter);
  }

  void session_state_t::expire_stale_wave_locked(std::chrono::steady_clock::time_point now) {
    if (wave_phase_ == wave_phase_e::pending && now - wave_since_ > kWavePendingTimeout) {
      wave_phase_ = wave_phase_e::idle;
    } else if (wave_phase_ == wave_phase_e::active && now - wave_since_ > kWaveActiveTimeout) {
      wave_phase_ = wave_phase_e::idle;
    }
  }

  // client 的兩份 LOSS 相隔約 5 ms（VR_LOSS_TWIN_DELAY_MS）；抖動再大也遠小於這個窗
  constexpr std::chrono::milliseconds kLossTwinWindow {50};

  loss_action_e session_state_t::on_loss(uint32_t first_lost, uint32_t last_lost, uint8_t reason) {
    loss_rx_.fetch_add(1, std::memory_order_relaxed);

    std::lock_guard lk {wave_mtx_};
    const auto now = std::chrono::steady_clock::now();

    // client 一次送 2 份完全相同的 LOSS（unsequenced 互為備援，相隔約 5 ms），只在短時間窗內
    // 把第二份當重複。RESEND 一律不去重：client 每次重送的 (first, last, reason) 都相同，
    // 沒有時間窗會把第 2、3 次重送全部吞掉，client 只能等 500 ms 退回 IDR。
    if (reason != VIPLE_VR_LOSS_RESEND && have_last_loss_ &&
        last_loss_first_ == first_lost && last_loss_last_ == last_lost && last_loss_reason_ == reason &&
        now - last_loss_time_ < kLossTwinWindow) {
      return loss_action_e::duplicate;
    }
    have_last_loss_ = true;
    last_loss_first_ = first_lost;
    last_loss_last_ = last_lost;
    last_loss_reason_ = reason;
    last_loss_time_ = now;

    if (!neg_.recovery_intra) {
      return loss_action_e::idr;
    }

    expire_stale_wave_locked(now);

    if (neg_.rfi) {
      // §VR-RFI：恢復點（作廢參考那一張，或 IDR）在 D、涵蓋從 F 起的丟張時，F ≤ first 且 last < D 的回報已經處理過了——
      // 丟張到恢復點之間那幾張本來就是壞的，client 逐張回報過來不需要再恢復一次。波已經結束（只有一張）也一樣。
      if (idr_cover_valid_ && is_before32(last_lost, idr_cover_frame_)) {
        return loss_action_e::absorbed;
      }
      // §VR-AV1-RFI：解碼器自己出錯（不是網路丟幀）時，它手上的參考不能算數，client 也只認 IDR：這一次不做作廢參考
      if (neg_.hold_rfi && reason == VIPLE_VR_LOSS_DECODE_ERROR) {
        rfi_need_idr_ = true;
      }
      if (!rfi_need_idr_ && chain_valid_ && is_before32(last_lost, chain_start_) && !is_before32(first_lost, chain_first_)) {
        return loss_action_e::absorbed;
      }
      // 還沒處理的丟張裡最早的一張：作廢要從它開始。排定中又來一筆更早的也算進去
      if (!rfi_first_valid_ || is_before32(first_lost, rfi_first_)) {
        rfi_first_ = first_lost;
        rfi_first_valid_ = true;
      }
    }

    // 已排定的 wave 一定從還沒編碼的幀開始，client 能回報的掉幀都在它之前
    if (wave_phase_ == wave_phase_e::pending) {
      // 排定之後 encoder 可能還在出一般幀（沒有隨選 intra refresh、IDR 又在 cooldown 內時，wave 會停在排定狀態幾百毫秒）：
      // 這時才掉的幀不在當初的估計值之前，而 client 會丟掉 startFrame <= lastLost 的 REFRESH_START、一再重送 LOSS。
      // wave 還沒開始，它的第一幀一定晚於所有已送出的幀——lastLost + 1 仍然不晚於實際起點。
      if (!is_before32(last_lost, pending_wave_.start_frame)) {
        pending_wave_.start_frame = last_lost + 1;
      }
      return loss_action_e::absorbed;
    }
    if (wave_phase_ == wave_phase_e::active && is_before32(last_lost, wave_.start_frame)) {
      return loss_action_e::absorbed;
    }

    // 沒有 wave，或 wave 進行中卻掉了 wave 內的幀 → 開新的一波（重啟 wave）
    wave_phase_ = wave_phase_e::pending;
    wave_since_ = now;
    pending_wave_ = {next_frame_.load(std::memory_order_relaxed), (uint8_t) neg_.client_ir_frames(), VIPLE_VR_REFRESH_LOSS};
    return loss_action_e::new_wave;
  }

  void session_state_t::on_wave_begin(uint32_t start_frame, uint8_t frame_cnt, uint8_t reason) {
    refresh_waves_.fetch_add(1, std::memory_order_relaxed);

    std::lock_guard lk {wave_mtx_};
    wave_phase_ = wave_phase_e::active;
    wave_ = {start_frame, frame_cnt, reason};
    wave_since_ = std::chrono::steady_clock::now();
    if (neg_.rfi) {
      // §VR-RFI：記下這個恢復點涵蓋的範圍。IDR 涵蓋之前的全部；作廢參考的那一張涵蓋「取走的起點」之後的
      if (reason == VIPLE_VR_REFRESH_IDR) {
        note_recovery_locked(start_frame, true, 0, reason);
      } else if (rfi_taken_valid_) {
        note_recovery_locked(start_frame, false, rfi_taken_, reason);
      }
      rfi_taken_valid_ = false;
    }
  }

  void session_state_t::note_recovery_locked(uint32_t frame, bool all, uint32_t first, uint8_t reason) {
    recovery_valid_ = true;
    recovery_wave_ = {frame, 1, reason};
    if (all) {
      idr_cover_valid_ = true;
      idr_cover_frame_ = frame;
      chain_valid_ = false;  // IDR 之前的作廢範圍已經被它涵蓋
      rfi_first_valid_ = false;
      rfi_need_idr_ = false;
      return;
    }
    // 這次的起點落在上一次作廢的範圍裡（或就是上一個恢復點那張又丟了）：可用的參考其實是上一次範圍之前那張，
    // 兩段接成一段（編碼器那邊 NvencCuda::effective_first 是同一條規則）
    if (chain_valid_ && !is_before32(first, chain_first_) && !is_before32(chain_start_, first)) {
      first = chain_first_;
    }
    chain_valid_ = true;
    chain_first_ = first;
    chain_start_ = frame;
    // 取走之後、這一張編出來之前又回報的丟張：已被這個恢復點涵蓋的就不必留到下一次
    if (rfi_first_valid_ && !is_before32(rfi_first_, first)) {
      rfi_first_valid_ = false;
    }
  }

  std::optional<uint32_t> session_state_t::take_rfi_first() {
    std::lock_guard lk {wave_mtx_};
    if (!rfi_first_valid_ || rfi_need_idr_) {
      return std::nullopt;
    }
    rfi_first_valid_ = false;
    rfi_taken_valid_ = true;
    rfi_taken_ = rfi_first_;
    return rfi_first_;
  }

  void session_state_t::on_idr_encoded(uint32_t frame) {
    if (!neg_.rfi) {
      return;
    }
    std::lock_guard lk {wave_mtx_};
    note_recovery_locked(frame, true, 0, VIPLE_VR_REFRESH_IDR);
    rfi_taken_valid_ = false;
  }

  std::optional<wave_info_t> session_state_t::last_recovery() const {
    std::lock_guard lk {wave_mtx_};
    if (!recovery_valid_) {
      return std::nullopt;
    }
    return recovery_wave_;
  }

  void session_state_t::on_wave_end() {
    std::lock_guard lk {wave_mtx_};
    if (wave_phase_ == wave_phase_e::active) {
      wave_phase_ = wave_phase_e::idle;
    }
  }

  void session_state_t::on_wave_abort() {
    std::lock_guard lk {wave_mtx_};
    wave_phase_ = wave_phase_e::idle;
  }

  std::optional<wave_info_t> session_state_t::active_wave() const {
    std::lock_guard lk {wave_mtx_};
    if (wave_phase_ != wave_phase_e::active) {
      return std::nullopt;
    }
    return wave_;
  }

  std::optional<wave_info_t> session_state_t::scheduled_wave() const {
    std::lock_guard lk {wave_mtx_};
    switch (wave_phase_) {
      case wave_phase_e::active:
        return wave_;
      case wave_phase_e::pending:
        return pending_wave_;
      default:
        return std::nullopt;
    }
  }

  bool session_state_t::loss_log_gate(uint32_t &suppressed) {
    std::lock_guard lk {wave_mtx_};
    const auto now = std::chrono::steady_clock::now();
    if (loss_log_last_ != std::chrono::steady_clock::time_point {} && now - loss_log_last_ < std::chrono::seconds {1}) {
      ++loss_log_suppressed_;
      return false;
    }
    suppressed = loss_log_suppressed_;
    loss_log_suppressed_ = 0;
    loss_log_last_ = now;
    return true;
  }

  void session_state_t::count_frame(bool tagged) {
    (tagged ? frames_tagged_ : frames_fallback_).fetch_add(1, std::memory_order_relaxed);
  }

  void session_state_t::count_c2s(uint8_t subtype) {
    switch (subtype) {
      case VIPLE_VR_C2S_LATCH:
        latch_rx_.fetch_add(1, std::memory_order_relaxed);
        break;
      case VIPLE_VR_C2S_CLIENT_TIMING:
        timing_rx_.fetch_add(1, std::memory_order_relaxed);
        break;
      default:
        other_c2s_.fetch_add(1, std::memory_order_relaxed);
        break;
    }
  }

  void session_state_t::configure_latch(latch::mode_e mode, int target_pct, uint32_t host_period_ns, const latch::options_t &options) {
    std::lock_guard lk {latch_mtx_};
    latch_ctl_.configure(mode, target_pct, host_period_ns, options);
    latch_target_pct_ = target_pct;  // §VR-RATE-HZ：retune_latch_period() 用
    latch_options_ = options;
    latch_last_.mode = mode;
    // §VR-CADENCE：hold_latch() 要自己算 lockR 的模數，留一份 host 週期（可接受的範圍和控制器的 configure() 相同）
    latch_host_period_ns_ = host_period_ns >= 5'000'000 && host_period_ns <= 50'000'000 ? host_period_ns : 0;
  }

  // §VR-RATE-HZ：host 的虛擬 vsync 週期在場次中途換了（144 → 90 Hz 之類）。舊週期收的間隔、積分、相位都不能沿用：
  // 控制器整個重來，只留模式、目標與選項；上一個 session 在別的週期學到的積分也不帶
  void session_state_t::retune_latch_period(uint32_t host_period_ns) {
    std::lock_guard lk {latch_mtx_};
    latch::options_t opt = latch_options_;
    opt.have_seed = false;
    opt.seed_integral_ppm = 0;
    const auto mode = latch_last_.mode;
    latch_ctl_ = latch::controller_t {};
    latch_ctl_.configure(mode, latch_target_pct_, host_period_ns, opt);
    latch_ctl_.set_stream_div(rate_div_.load(std::memory_order_relaxed));
    latch_last_ = {};
    latch_last_.mode = mode;
    latch_coh_.reset();
    latch_coh_clean_.reset();
    latch_host_period_ns_ = host_period_ns >= 5'000'000 && host_period_ns <= 50'000'000 ? host_period_ns : 0;
  }

  bool session_state_t::latch_unsettled(int64_t now_ns) const {
    std::lock_guard lk {latch_mtx_};
    return latch_ctl_.unsettled(now_ns);
  }

  std::optional<double> session_state_t::latch_learned(int64_t now_ns) const {
    std::lock_guard lk {latch_mtx_};
    return latch_ctl_.learned(now_ns);
  }

  void session_state_t::switch_latch(latch::mode_e mode, int target_pct) {
    std::lock_guard lk {latch_mtx_};
    latch_ctl_.switch_mode(mode, target_pct);
    // §REVIEW-1215 R029：retune_latch_period() 重建控制器要用最新的目標百分比，A/B 切到 B 後不可跳回 A
    latch_target_pct_ = target_pct;
    // 10 s log 讀的是最近一次的結果：下一則 LATCH 進來之前先把模式換掉，v3 的狀態欄位回到等待
    latch_last_.mode = mode;
    latch_last_.phase = latch::kPhaseWait;
    latch_last_.gate_open = false;
    latch_coh_.reset();  // §VR-CADENCE：目標換了，相位的分佈跟著移動，lockR 重新收樣本
    latch_coh_clean_.reset();
  }

  latch::result_t session_state_t::on_latch(const VIPLE_VR_TLV_LATCH &latch, int64_t now_ns) {
    std::lock_guard lk {latch_mtx_};
    // §VR-LATCH-ONTIME：這一張沒趕上格線，它的相位就不是虛擬 vsync 的相位
    const auto host = host_frames_.classify(latch.hostFrame, now_ns);
    const auto sample = host == host_phase::phase_e::off_grid ? latch::sample_e::suspect :
                        host == host_phase::phase_e::on_grid  ? latch::sample_e::clean :
                                                                latch::sample_e::unknown;
    latch_last_ = latch_ctl_.on_latch(latch.slackUs, latch.displayPeriodNs, now_ns, latch.frameId, sample);
    // §VR-CADENCE：lockR（診斷）。在控制器之後：模數用它這一則更新過的顯示週期
    latch_coh_.on_latch(latch.slackUs, latch.frameId, latch_ctl_.modulus_us(), now_ns);
    if (sample != latch::sample_e::suspect) {
      latch_coh_clean_.on_latch(latch.slackUs, latch.frameId, latch_ctl_.modulus_us(), now_ns);
    }
    return latch_last_;
  }

  void session_state_t::note_host_frame(uint32_t frame, host_phase::phase_e phase, bool repeated, int64_t now_ns) {
    std::lock_guard lk {latch_mtx_};
    host_frames_.note(frame, phase, repeated, now_ns);
  }

  latch::result_t session_state_t::hold_latch(const VIPLE_VR_TLV_LATCH &latch, int64_t now_ns) {
    latch_held_.fetch_add(1, std::memory_order_relaxed);
    std::lock_guard lk {latch_mtx_};
    latch_last_ = latch_ctl_.on_hold(now_ns, latch.frameId);
    // §VR-CADENCE：被擋掉的樣本照樣餵給 lockR——擋著的時候樣本還有沒有眾數，就是要看的東西。
    // 模數不能直接拿控制器的：on_hold() 不看這一則的顯示週期，半速串流（host 60 Hz、顯示 120 Hz）而且從第一則起就被擋，
    // 或擋著的時候換了更新率，控制器的週期都還是舊的（沒收過 LATCH 時是預設的 11.1 ms）。所以照控制器的同一套規則
    // 用這一則的值算：顯示週期只接受 5～50 ms（否則沿用控制器的），再取它與 host 週期的較小值
    double modulus_us = latch_ctl_.modulus_us();
    if (latch.displayPeriodNs >= 5'000'000 && latch.displayPeriodNs <= 50'000'000) {
      uint32_t period_ns = latch.displayPeriodNs;
      if (latch_host_period_ns_ != 0 && latch_host_period_ns_ < period_ns) {
        period_ns = latch_host_period_ns_;
      }
      modulus_us = (double) period_ns / 1000.0;
    }
    latch_coh_.on_latch(latch.slackUs, latch.frameId, modulus_us, now_ns);
    return latch_last_;
  }

  latch::result_t session_state_t::latch_idle(int64_t now_ns) {
    std::lock_guard lk {latch_mtx_};
    auto r = latch_ctl_.on_idle(now_ns);
    if (r.update) {
      latch_last_ = r;
    }
    return r;
  }

  latch::result_t session_state_t::latch_snapshot() const {
    std::lock_guard lk {latch_mtx_};
    auto r = latch_last_;
    r.update = false;
    r.ppm = latch_ctl_.last_sent_ppm();
    // §VR-LATCH-V3：burst 與步進結果是「那一筆」才有的指令，快照不帶
    r.burst_ppm = 0;
    r.burst_us = 0;
    r.step_why = 0;
    r.eval_valid = false;
    r.intro_reset = false;
    r.period_reset = false;
    return r;
  }

  latch::coherence_t::window_t session_state_t::take_latch_coherence() {
    std::lock_guard lk {latch_mtx_};
    return latch_coh_.take_window();
  }

  latch::coherence_t::window_t session_state_t::take_latch_clean_coherence() {
    std::lock_guard lk {latch_mtx_};
    return latch_coh_clean_.take_window();
  }

  std::optional<session_state_t::refill_request_t> session_state_t::on_client_timing(const uint8_t *body, std::size_t len, int64_t now_ns) {
    VIPLE_VR_TLV_CLIENT_TIMING t {};
    std::memcpy(&t, body, std::min(len, sizeof(t)));
    bool want = false;
    {
      std::lock_guard lk {timing_mtx_};
      timing_last_ = t;
      // §VR-BUFFER-REFILL：2026-10-29 起的 client 送整個結構（44 B），才有緩衝的累計值；舊 client 送 36 B
      if (len >= sizeof(t)) {
        want = refill_watch_.on_report(t.bufLag1Total, t.bufLag0Total, now_ns);
      }
    }
    if (!want) {
      return std::nullopt;
    }
    bool accepted = false;
    {
      std::lock_guard lk {latch_mtx_};  // 兩把鎖不同時拿
      accepted = latch_ctl_.request_refill(now_ns);
    }
    if (!accepted) {
      return std::nullopt;  // 不是 v2、沒開 vr_buffer_refill、或還在上一次的盲區：下一秒再問
    }
    std::lock_guard lk {timing_mtx_};
    refill_watch_.on_requested(now_ns);
    return refill_request_t {refill_watch_.last_lag1(), refill_watch_.last_lag0(), refill_watch_.requests()};
  }

  std::optional<VIPLE_VR_TLV_CLIENT_TIMING> session_state_t::last_client_timing() const {
    std::lock_guard lk {timing_mtx_};
    return timing_last_;
  }

  bool session_state_t::queue_haptic(uint8_t device, uint32_t duration_us, float frequency_hz, float amplitude, uint64_t timestamp_ns) {
    if (device != VIPLE_VR_POSE_LEFT && device != VIPLE_VR_POSE_RIGHT) {
      return false;
    }
    VIPLE_VR_TLV_HAPTIC h {};
    h.device = device;
    h.durationUs = duration_us;
    h.frequencyHz = frequency_hz;
    h.amplitude = amplitude;
    h.eventId = haptic_event_id_.fetch_add(1, std::memory_order_relaxed) + 1;
    h.timestampNs = timestamp_ns;
    auto tlv = make_tlv(VIPLE_VR_S2C_HAPTIC, &h, sizeof(h));
    queue_s2c(tlv, false);
    haptic_tx_.fetch_add(1, std::memory_order_relaxed);

    if (neg_.haptic_redundancy) {
      const auto now = std::chrono::steady_clock::now();
      std::lock_guard lk {outbox_mtx_};
      if (delayed_haptics_.size() >= 128) {
        delayed_haptics_.erase(delayed_haptics_.begin(), delayed_haptics_.begin() + 2);
      }
      delayed_haptics_.push_back({now + std::chrono::milliseconds(8), tlv});
      delayed_haptics_.push_back({now + std::chrono::milliseconds(20), std::move(tlv)});
    }
    return true;
  }

  void session_state_t::count_c2s_truncated() {
    c2s_truncated_.fetch_add(1, std::memory_order_relaxed);
  }

  stats_snapshot_t session_state_t::stats() const {
    stats_snapshot_t s;
    s.pose_rx = pose_rx_.load(std::memory_order_relaxed);
    s.pose_bad = pose_bad_.load(std::memory_order_relaxed);
    s.pose_ooo = pose_ooo_.load(std::memory_order_relaxed);
    s.pose_gap = pose_gap_.load(std::memory_order_relaxed);
    s.pose_via_quic = pose_via_quic_.load(std::memory_order_relaxed);
    s.pose_resets = pose_resets_.load(std::memory_order_relaxed);
    s.last_sample_id = last_sample_id_.load(std::memory_order_relaxed);
    s.frames_tagged = frames_tagged_.load(std::memory_order_relaxed);
    s.frames_fallback = frames_fallback_.load(std::memory_order_relaxed);
    s.loss_rx = loss_rx_.load(std::memory_order_relaxed);
    s.refresh_waves = refresh_waves_.load(std::memory_order_relaxed);
    s.latch_rx = latch_rx_.load(std::memory_order_relaxed);
    s.timing_rx = timing_rx_.load(std::memory_order_relaxed);
    s.other_c2s = other_c2s_.load(std::memory_order_relaxed);
    s.c2s_truncated = c2s_truncated_.load(std::memory_order_relaxed);
    s.s2c_dropped = s2c_dropped_.load(std::memory_order_relaxed);
    s.latch_held = latch_held_.load(std::memory_order_relaxed);
    return s;
  }

  std::vector<uint8_t> session_state_t::make_tlv(uint8_t subtype, const void *payload, std::size_t len) {
    std::vector<uint8_t> tlv(2 + len);
    tlv[0] = subtype;
    tlv[1] = (uint8_t) len;
    if (len) {
      std::memcpy(tlv.data() + 2, payload, len);
    }
    return tlv;
  }

  void session_state_t::queue_s2c(std::vector<uint8_t> tlv, bool reliable) {
    if (tlv.empty() || tlv.size() > VIPLE_VR_MAX_CTRL_PAYLOAD) {
      s2c_dropped_.fetch_add(1, std::memory_order_relaxed);
      return;
    }
    std::lock_guard lk {outbox_mtx_};
    if (outbox_.size() >= kOutboxMax) {
      outbox_.erase(outbox_.begin());
      s2c_dropped_.fetch_add(1, std::memory_order_relaxed);
    }
    outbox_.push_back({std::move(tlv), reliable});
  }

  std::vector<uint8_t> session_state_t::refresh_start_tlv(const wave_info_t &wave) {
    VIPLE_VR_TLV_REFRESH_START rs {};
    rs.startFrame = wave.start_frame;
    rs.frameCnt = wave.frame_cnt;
    rs.reason = wave.reason;
    return make_tlv(VIPLE_VR_S2C_REFRESH_START, &rs, sizeof(rs));
  }

  void session_state_t::queue_refresh_start(const wave_info_t &wave) {
    auto tlv = refresh_start_tlv(wave);
    queue_s2c(tlv, false);
    // 第二份延到下一次 drain（下一個 control tick，≥ 一次 enet_host_service 之後）：同一輪
    // 排進去的兩份會被 ENet 打包進同一個 datagram，那個 datagram 掉了就兩份一起掉
    std::lock_guard lk {outbox_mtx_};
    // §REVIEW-1111：這一條原本沒有上限。client 連續送 RESEND 的 LOSS、而送出比收進來慢時（多連線的接收執行緒
    // 與控制執行緒不是同一條），這裡會一直長。滿了就丟掉這一份——第一份已經排進 outbox_ 了。
    if (outbox_next_.size() >= kOutboxMax) {
      return;
    }
    outbox_next_.push_back({std::move(tlv), false});
  }

  void session_state_t::queue_state(uint8_t state, uint8_t progress, uint16_t code) {
    VIPLE_VR_TLV_STATE st {};
    st.state = state;
    st.progress = progress;
    st.code = code;
    queue_s2c(make_tlv(VIPLE_VR_S2C_STATE, &st, sizeof(st)), true);
  }

  void session_state_t::queue_stats(const ::vr::hud::fields_t &hud) {
    // 所有計數欄位都是 session 開始以來的累計值（VipleVr.h：STATS 走 UNSEQUENCED，
    // 掉一筆也不會漏算，client 自行取差分）。
    // clkOffsetUs／clkOffsetJitterUs（§M1b S1-12）：offset 是兩台機器單調時鐘的原點差，遠超過
    // int32 µs 的範圍，所以取 µs 值的低 32 位（client 只能用相鄰兩筆的 int32 差）；jitter 未就緒
    // （暖機 2 s 內、時鐘對映停用）是 0xFFFFFFFF。staleCount 屬於 driver 端（之後的切片），固定 0。
    VIPLE_VR_TLV_STATS st {};
    st.poseRx = (uint32_t) pose_rx_.load(std::memory_order_relaxed);
    st.poseOutOfOrder = (uint32_t) pose_ooo_.load(std::memory_order_relaxed);
    st.poseGap = (uint32_t) pose_gap_.load(std::memory_order_relaxed);
    st.framesTagged = (uint32_t) frames_tagged_.load(std::memory_order_relaxed);
    st.framesFallback = (uint32_t) frames_fallback_.load(std::memory_order_relaxed);
    st.lossRx = (uint32_t) loss_rx_.load(std::memory_order_relaxed);
    st.refreshWaves = (uint32_t) refresh_waves_.load(std::memory_order_relaxed);
    if (const auto cs = clock_stats(true)) {
      st.clkOffsetUs = clk::tlv_offset_us(cs->offset_ns);
      st.clkOffsetJitterUs = clk::tlv_jitter_us(*cs);
    } else {
      st.clkOffsetUs = 0;
      st.clkOffsetJitterUs = 0xFFFFFFFFu;
    }
    st.staleCount = 0;
    ::vr::hud::apply(st, hud);  // §VR-HUD：0 是不知道；splitPermille 的「不知道」是 0xFFFF（fields_t 的預設值就是全部不知道）
    queue_s2c(make_tlv(VIPLE_VR_S2C_STATS, &st, sizeof(st)), false);
  }

  std::vector<s2c_msg_t> session_state_t::drain_s2c() {
    std::vector<s2c_msg_t> out;
    std::lock_guard lk {outbox_mtx_};
    const auto now = std::chrono::steady_clock::now();
    if (!delayed_haptics_.empty()) {
      auto it = delayed_haptics_.begin();
      while (it != delayed_haptics_.end()) {
        if (it->send_at <= now) {
          outbox_.push_back({std::move(it->tlv), false});
          haptic_resend_tx_.fetch_add(1, std::memory_order_relaxed);
          it = delayed_haptics_.erase(it);
        } else {
          ++it;
        }
      }
    }
    out.swap(outbox_);
    // 延後的那一份留到下一次 drain
    outbox_.swap(outbox_next_);
    return out;
  }

  // ── 全域 active／預約 ────────────────────────────────────────────────

  namespace {
    std::mutex g_active_mtx;
    std::shared_ptr<session_state_t> g_active;
    bool g_reserved = false;
    std::string g_reserved_owner;
    std::chrono::steady_clock::time_point g_reserved_until {};
  }  // namespace

  void set_active(std::shared_ptr<session_state_t> state) {
    std::lock_guard lk {g_active_mtx};
    g_active = std::move(state);
    g_reserved = false;
    g_reserved_owner.clear();
  }

  std::shared_ptr<session_state_t> active() {
    std::lock_guard lk {g_active_mtx};
    return g_active;
  }

  void clear_active_if(const session_state_t *state) {
    std::lock_guard lk {g_active_mtx};
    if (g_active && g_active.get() == state) {
      g_active.reset();
    }
  }

  bool try_reserve(const std::string &owner_uuid, std::chrono::steady_clock::duration ttl) {
    std::lock_guard lk {g_active_mtx};
    const auto now = std::chrono::steady_clock::now();
    // §REVIEW-1215 R029：在同一個鎖內檢查 active 與未過期的其他擁有者；不可無條件覆寫 g_reserved_owner
    if (g_active) {
      return false;
    }
    if (g_reserved && now < g_reserved_until && g_reserved_owner != owner_uuid) {
      return false;
    }
    g_reserved = true;
    g_reserved_owner = owner_uuid;
    g_reserved_until = now + ttl;
    return true;
  }

  void reserve(const std::string &owner_uuid, std::chrono::steady_clock::duration ttl) {
    // §REVIEW-1215 R029：不修——/launch、/resume 的預約照舊無條件寫入；改成 active 時不寫，會讓同一個 client 的舊 session
    // 收尾到新 session 建好之間沒有預約。要原子檢查的呼叫端（selftest）用 try_reserve()。
    std::lock_guard lk {g_active_mtx};
    g_reserved = true;
    g_reserved_owner = owner_uuid;
    g_reserved_until = std::chrono::steady_clock::now() + ttl;
  }

  bool clear_reservation_if(const std::string &owner_uuid) {
    std::lock_guard lk {g_active_mtx};
    // §REVIEW-1215 R029：只清自己的預約，避免收尾時清掉期間別人建立的預約
    if (!g_reserved || g_reserved_owner != owner_uuid) {
      return false;
    }
    g_reserved = false;
    g_reserved_owner.clear();
    return true;
  }

  void clear_reservation() {
    std::lock_guard lk {g_active_mtx};
    g_reserved = false;
    g_reserved_owner.clear();
  }

  bool busy_for(const std::string &caller_uuid) {
    std::lock_guard lk {g_active_mtx};
    if (g_active) {
      return caller_uuid.empty() || g_active->negotiated().owner_uuid != caller_uuid;
    }
    if (g_reserved && std::chrono::steady_clock::now() < g_reserved_until) {
      return caller_uuid.empty() || g_reserved_owner != caller_uuid;
    }
    return false;
  }
}  // namespace vr
