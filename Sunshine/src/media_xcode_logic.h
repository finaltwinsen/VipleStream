/**
 * @file src/media_xcode_logic.h
 * @brief VipleStream §MEDIA-XCODE（2026-12-18）：影片模式「連線太慢時自動降畫質」的主機端純邏輯。
 *
 * 只依賴標準函式庫，單元測試直接 include（tests/unit/test_media_xcode.cpp）：
 *   - /viple/media/stream 的參數檢查（start、kbps、height、codec）；
 *   - 編碼器候選順序（nvenc → qsv → amf → vaapi → 軟體）與探測結果的取捨；
 *   - viple-ffmpeg（或 Linux 系統的 ffmpeg）的命令列：能力探測、讀檔案資訊、轉檔；
 *   - 解析 `ffmpeg -i` 印出的串流清單（挑影像、聲音、文字字幕）；
 *   - 同一台 client 同時一條、全部最多幾條的受理規則；
 *   - Windows 命令列的引號規則、chunked 的段落表頭、log 用的路徑雜湊。
 */
#pragma once

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <vector>

namespace media_xcode::logic {

  // ── 參數 ──

  constexpr int k_min_kbps = 200;
  constexpr int k_max_kbps = 200000;
  constexpr int k_min_height = 144;
  constexpr int k_max_height = 4320;
  constexpr double k_max_start = 7.0 * 24 * 3600;  // 一週：比任何影片都長，只用來擋荒謬值

  struct request_t {
    double start = 0;  // 秒
    int kbps = 0;  // 影像碼率
    int height = 0;  // 0＝原高
    std::string codec;  // hevc、av1、h264
  };

  inline bool all_digits(const std::string &s) {
    return !s.empty() && std::all_of(s.begin(), s.end(), [](unsigned char c) {
      return c >= '0' && c <= '9';
    });
  }

  /// 非負的十進位小數（`12`、`12.5`、`.5`），不接受指數、正負號、空白
  inline bool parse_seconds(const std::string &s, double *out) {
    if (s.empty() || s.size() > 16) {
      return false;
    }
    int dots = 0;
    int digits = 0;
    for (const unsigned char c : s) {
      if (c == '.') {
        dots++;
      } else if (c >= '0' && c <= '9') {
        digits++;
      } else {
        return false;
      }
    }
    if (dots > 1 || digits == 0) {
      return false;
    }
    const double v = std::strtod(s.c_str(), nullptr);
    if (!std::isfinite(v) || v < 0 || v > k_max_start) {
      return false;
    }
    *out = v;
    return true;
  }

  inline bool parse_int(const std::string &s, int lo, int hi, int *out) {
    if (!all_digits(s) || s.size() > 9) {
      return false;
    }
    const long v = std::strtol(s.c_str(), nullptr, 10);
    if (v < lo || v > hi) {
      return false;
    }
    *out = static_cast<int>(v);
    return true;
  }

  inline bool valid_codec(const std::string &c) {
    return c == "hevc" || c == "av1" || c == "h264";
  }

  /**
   * @brief 檢查 /viple/media/stream 的參數。start、height 沒給時當 0；kbps、codec 一定要給。
   * height 不是 0 時限制在 144～4320（比原片高時轉檔器不放大，見 build_transcode_args）。
   * @return false 時 *error 是英文原因（回 400）
   */
  inline bool parse_request(const std::string &start, const std::string &kbps, const std::string &height, const std::string &codec, request_t *out, std::string *error) {
    request_t r;
    if (!start.empty() && !parse_seconds(start, &r.start)) {
      *error = "bad start";
      return false;
    }
    if (!parse_int(kbps, k_min_kbps, k_max_kbps, &r.kbps)) {
      *error = "bad kbps";
      return false;
    }
    if (!height.empty()) {
      if (!parse_int(height, 0, k_max_height, &r.height) || (r.height != 0 && r.height < k_min_height)) {
        *error = "bad height";
        return false;
      }
    }
    if (!valid_codec(codec)) {
      *error = "bad codec";
      return false;
    }
    r.codec = codec;
    *out = r;
    return true;
  }

  /// 起點超過片長時退到片尾前一點（client 拿到的還是一段可以播的串流）；片長不知道（<=0）時照原值
  inline double clamp_start(double start, double duration) {
    if (duration > 0 && start > duration - 1.0) {
      start = std::max(0.0, duration - 1.0);
    }
    return std::max(0.0, start);
  }

  /// X-Viple-Start 的字串（毫秒精度，不帶多餘的 0）
  inline std::string format_seconds(double s) {
    char buf[32];
    std::snprintf(buf, sizeof(buf), "%.3f", s);
    std::string r = buf;
    while (!r.empty() && r.back() == '0') {
      r.pop_back();
    }
    if (!r.empty() && r.back() == '.') {
      r.pop_back();
    }
    return r.empty() ? "0" : r;
  }

  // ── 編碼器 ──

  enum class family_e {
    nvenc,
    qsv,
    amf,
    vaapi,
    software,
  };

  struct encoder_t {
    std::string name;  // ffmpeg 的編碼器名稱
    std::string codec;  // hevc、av1、h264
    family_e family;
  };

  inline const char *family_name(family_e f) {
    switch (f) {
      case family_e::nvenc:
        return "nvenc";
      case family_e::qsv:
        return "qsv";
      case family_e::amf:
        return "amf";
      case family_e::vaapi:
        return "vaapi";
      default:
        return "software";
    }
  }

  /**
   * @brief 某個格式的候選編碼器，照使用順序：nvenc → qsv → amf →（Linux）vaapi → 軟體。
   * 軟體：AV1 是 libsvtav1（viple-ffmpeg 內附）；H.264 是 libx264（只有 Linux 系統的 ffmpeg 會有）；HEVC 沒有軟體候選
   * （x265 太慢，不能邊轉邊播）。實際能不能用一律看探測結果。
   */
  inline std::vector<encoder_t> candidates(const std::string &codec, bool windows) {
    std::vector<encoder_t> v;
    if (!valid_codec(codec)) {
      return v;
    }
    v.push_back({codec + "_nvenc", codec, family_e::nvenc});
    v.push_back({codec + "_qsv", codec, family_e::qsv});
    v.push_back({codec + "_amf", codec, family_e::amf});
    if (!windows) {
      v.push_back({codec + "_vaapi", codec, family_e::vaapi});
    }
    if (codec == "av1") {
      v.push_back({"libsvtav1", codec, family_e::software});
    } else if (codec == "h264") {
      v.push_back({"libx264", codec, family_e::software});
    }
    return v;
  }

  /// 所有要探測的編碼器（三種格式的候選合在一起，順序同 candidates）
  inline std::vector<encoder_t> all_candidates(bool windows) {
    std::vector<encoder_t> v;
    for (const char *c : {"hevc", "av1", "h264"}) {
      const auto part = candidates(c, windows);
      v.insert(v.end(), part.begin(), part.end());
    }
    return v;
  }

  /// 探測結果：能用的編碼器名稱；VAAPI 能用時記下用哪個 render node
  struct caps_t {
    std::vector<std::string> encoders;
    std::string vaapi_device;

    bool has(const std::string &name) const {
      return std::find(encoders.begin(), encoders.end(), name) != encoders.end();
    }
  };

  /// 這個格式能用的編碼器，照使用順序（第一個失敗時依序退下一個）
  inline std::vector<encoder_t> usable(const std::string &codec, bool windows, const caps_t &caps) {
    std::vector<encoder_t> v;
    for (auto &e : candidates(codec, windows)) {
      if (caps.has(e.name)) {
        v.push_back(e);
      }
    }
    return v;
  }

  /// /viple/media/roots 的 <Transcode>：能轉的格式，固定照 hevc、av1、h264 的順序；一個都沒有時是空字串（不加元素）
  inline std::string transcode_list(bool windows, const caps_t &caps) {
    std::string r;
    for (const char *c : {"hevc", "av1", "h264"}) {
      if (!usable(c, windows, caps).empty()) {
        if (!r.empty()) {
          r += ',';
        }
        r += c;
      }
    }
    return r;
  }

  // ── 讀檔案資訊（`ffmpeg -i <檔案>` 的 stderr）──

  struct stream_t {
    int index = -1;
    char type = '?';  // v、a、s；其他是 '?'
    std::string codec;
    bool attached_pic = false;  // 封面圖（mp4 的 covr、mkv 的附圖）
    bool is_default = false;
    std::string pix_fmt;  // 影像的像素格式（yuv420p、yuv420p10le…）；看不出來是空字串
    bool reoriented = false;  // 容器帶旋轉／翻轉或裁切資訊：FFmpeg 要在主記憶體的畫面上處理
  };

  struct probe_t {
    double duration = -1;  // 秒；不知道是 -1
    std::vector<stream_t> streams;
  };

  /// 影像行「<格式> (<profile>) (<標籤>), <像素格式>(<範圍>, …), <寬>x<高>」：括號外第一個逗號後面的那個字
  inline std::string parse_pix_fmt(const std::string &line, std::size_t from) {
    int depth = 0;
    for (std::size_t i = from; i < line.size(); i++) {
      if (line[i] == '(') {
        depth++;
      } else if (line[i] == ')') {
        depth--;
      } else if (line[i] == ',' && depth == 0) {
        const auto b = line.find_first_not_of(' ', i + 1);
        if (b == std::string::npos) {
          break;
        }
        return line.substr(b, line.find_first_of(" (,", b) - b);
      }
    }
    return {};
  }

  inline probe_t parse_probe(const std::string &text) {
    probe_t p;
    std::size_t pos = 0;
    while (pos < text.size()) {
      std::size_t eol = text.find('\n', pos);
      if (eol == std::string::npos) {
        eol = text.size();
      }
      std::string line = text.substr(pos, eol - pos);
      pos = eol + 1;
      if (!line.empty() && line.back() == '\r') {
        line.pop_back();
      }
      // 只看第一個輸入（#0）
      if (const auto d = line.find("Duration: "); d != std::string::npos && p.duration < 0) {
        int h = 0, m = 0;
        double s = 0;
        if (std::sscanf(line.c_str() + d + 10, "%d:%d:%lf", &h, &m, &s) == 3 && h >= 0 && m >= 0 && s >= 0) {
          p.duration = h * 3600.0 + m * 60.0 + s;
        }
        continue;
      }
      const auto st = line.find("Stream #0:");
      if (st == std::string::npos) {
        // 這條串流的 Side data（FFmpeg 7 以前旋轉那一行寫成 displaymatrix）
        if (!p.streams.empty() && (line.find("Display Matrix: ") != std::string::npos || line.find("displaymatrix: ") != std::string::npos || line.find("Frame Cropping: ") != std::string::npos)) {
          p.streams.back().reoriented = true;
        }
        continue;
      }
      stream_t s;
      std::size_t i = st + 10;
      std::size_t j = i;
      while (j < line.size() && line[j] >= '0' && line[j] <= '9') {
        j++;
      }
      if (j == i || j - i > 4) {
        continue;
      }
      s.index = std::stoi(line.substr(i, j - i));
      struct kind_t {
        const char *tag;
        char type;
      };
      std::size_t after = std::string::npos;
      for (const kind_t k : {kind_t {": Video: ", 'v'}, kind_t {": Audio: ", 'a'}, kind_t {": Subtitle: ", 's'}, kind_t {": Data: ", '?'}, kind_t {": Attachment: ", '?'}}) {
        if (const auto f = line.find(k.tag, j); f != std::string::npos) {
          s.type = k.type;
          after = f + std::char_traits<char>::length(k.tag);
          break;
        }
      }
      if (after == std::string::npos) {
        continue;
      }
      std::size_t e = after;
      while (e < line.size() && line[e] != ' ' && line[e] != ',') {
        e++;
      }
      s.codec = line.substr(after, e - after);
      if (s.type == 'v') {
        s.pix_fmt = parse_pix_fmt(line, e);
      }
      s.attached_pic = line.find("(attached pic)") != std::string::npos;
      s.is_default = line.find("(default)") != std::string::npos;
      p.streams.push_back(s);
    }
    return p;
  }

  /// 照抄進 Matroska 的文字字幕
  inline bool subtitle_copyable(const std::string &codec) {
    return codec == "subrip" || codec == "srt" || codec == "ass" || codec == "ssa" || codec == "webvtt";
  }

  /// Matroska 不收、但能無損改成 SubRip 的文字字幕（mp4 的 mov_text）
  inline bool subtitle_to_subrip(const std::string &codec) {
    return codec == "mov_text";
  }

  struct selection_t {
    int video = -1;
    int audio = -1;
    struct sub_t {
      int index;
      bool convert;  // true＝轉成 SubRip，false＝照抄
    };
    std::vector<sub_t> subtitles;
  };

  /// 影像：第一個不是封面圖的；聲音：標成預設的，沒有就第一個；字幕：所有文字字幕（圖片字幕不帶）
  inline selection_t select_streams(const probe_t &p) {
    selection_t sel;
    int first_audio = -1;
    for (const auto &s : p.streams) {
      if (s.type == 'v' && !s.attached_pic && sel.video < 0) {
        sel.video = s.index;
      } else if (s.type == 'a') {
        if (first_audio < 0) {
          first_audio = s.index;
        }
        if (s.is_default && sel.audio < 0) {
          sel.audio = s.index;
        }
      } else if (s.type == 's') {
        if (subtitle_copyable(s.codec)) {
          sel.subtitles.push_back({s.index, false});
        } else if (subtitle_to_subrip(s.codec)) {
          sel.subtitles.push_back({s.index, true});
        }
      }
    }
    if (sel.audio < 0) {
      sel.audio = first_audio;
    }
    return sel;
  }

  // ── 解碼方式 ──

  enum class decode_e {
    nvdec_gpu,  // NVDEC，畫面留在顯示卡：要縮放時才搬回主記憶體，不縮放就直接交給 NVENC
    nvdec,  // NVDEC，每張都搬回主記憶體；顯示卡不會解的格式 FFmpeg 自己退成軟體解碼
    automatic,  // -hwaccel auto：FFmpeg 照解碼器內建的順序選；沒有能用的就是軟體解碼
    software,
  };

  /// log 用。寫的是要求的方式：nvdec 與 auto 遇到顯示卡不會解的格式時，實際是軟體解碼
  inline const char *decode_name(decode_e d) {
    switch (d) {
      case decode_e::nvdec_gpu:
        return "nvdec-gpu";
      case decode_e::nvdec:
        return "nvdec";
      case decode_e::automatic:
        return "auto";
      default:
        return "software";
    }
  }

  /**
   * @brief 畫面可以留在顯示卡的來源：NVDEC 解出來的位元深度（8＝nv12、10＝p010le）；0＝不行。
   * 留在顯示卡時 FFmpeg 不做旋轉與裁切，來源格式 NVDEC 不收時也不會自己退成軟體解碼，所以只收確定可以的組合。
   * 已知例外：影像參數集裡有左／上裁切的檔（少見），留在顯示卡時只會裁右、下兩邊，畫面左、上會多出一條；ffmpeg -i 看不出來，所以沒有排除。
   */
  inline int nvdec_gpu_depth(const stream_t &v, bool av1_ok) {
    if (v.reoriented) {
      return 0;
    }
    const bool d8 = v.pix_fmt == "yuv420p" || v.pix_fmt == "yuvj420p";
    if (v.codec == "h264" || v.codec == "mpeg2video" || v.codec == "vc1") {
      return d8 ? 8 : 0;
    }
    if (v.codec == "hevc" || v.codec == "vp9" || (v.codec == "av1" && av1_ok)) {
      return d8 ? 8 : (v.pix_fmt == "yuv420p10le" ? 10 : 0);
    }
    return 0;
  }

  /**
   * @brief §REVIEW-1224 P12-1：第一次嘗試用哪種硬體解碼（失敗時呼叫端改 software 重試）。
   * NVENC 能用＝有 NVIDIA 顯示卡，指定 NVDEC：auto 在 Windows 會先選到最舊的 DXVA2，起點前要丟掉的畫面也一張張搬回主記憶體。
   * AV1 例外：指定 cuda 時 FFmpeg 會改用沒有軟體退路的解碼器，所以只有能編 AV1 的顯示卡（一定也能解）才指定，其他照舊 auto。
   * 其他廠牌照舊 auto。
   * @param video select_streams 選到的影像；nullptr＝不知道
   */
  inline decode_e pick_decode(const encoder_t &enc, const stream_t *video, const caps_t &caps) {
    if (enc.family != family_e::nvenc || !video) {
      return decode_e::automatic;
    }
    if (nvdec_gpu_depth(*video, caps.has("av1_nvenc")) > 0) {
      return decode_e::nvdec_gpu;
    }
    return video->codec == "av1" ? decode_e::automatic : decode_e::nvdec;
  }

  // ── 命令列 ──

  /// 允許的輸入格式（demuxer 名稱）。不含會再去開別的檔案或網址的 hls、concat、dash、image2 等；
  /// 張數上限與 mov 的外部參照（enable_drefs 預設關）一起把可讀範圍限在這一個檔。
  constexpr const char *k_format_whitelist = "mov,matroska,avi,mpegts,mpeg,flv,asf,ogg";
  constexpr int k_audio_kbps = 160;
  constexpr int k_gop_frames = 120;

  inline std::vector<std::string> common_head() {
    return {"-hide_banner", "-nostdin", "-nostats", "-loglevel", "error"};
  }

  /// 能力探測：用 lavfi 的黑畫面編 5 張，結束碼 0 就算能用
  inline std::vector<std::string> probe_encoder_args(const encoder_t &e, const std::string &vaapi_device) {
    auto a = common_head();
    if (e.family == family_e::vaapi) {
      a.insert(a.end(), {"-init_hw_device", "vaapi=va:" + vaapi_device, "-filter_hw_device", "va"});
    }
    a.insert(a.end(), {"-f", "lavfi", "-i", "color=c=black:s=640x360:r=30:d=1", "-frames:v", "5"});
    if (e.family == family_e::vaapi) {
      a.insert(a.end(), {"-vf", "format=nv12,hwupload"});
    }
    a.insert(a.end(), {"-c:v", e.name, "-b:v", "2000k", "-f", "null", "-"});
    return a;
  }

  /// 讀檔案資訊：ffmpeg 沒有輸出檔時把串流清單印在 stderr 然後以 1 結束
  inline std::vector<std::string> probe_input_args(const std::string &path) {
    return {"-hide_banner", "-nostdin", "-protocol_whitelist", "file", "-format_whitelist", k_format_whitelist, "-i", "file:" + path};
  }

  struct transcode_opts_t {
    std::string path;  // UTF-8 的絕對路徑
    double start = 0;  // 已經 clamp 過
    int kbps = 0;
    int height = 0;
    encoder_t encoder;
    decode_e decode = decode_e::automatic;  // 見 pick_decode；失敗時呼叫端改 software 重試
    int source_depth = 8;  // 來源的位元深度（nvdec_gpu 才用到，見 nvdec_gpu_depth）
    std::string vaapi_device;
  };

  inline std::string kbits(int kbps) {
    return std::to_string(kbps) + "k";
  }

  /**
   * @brief 轉檔的完整參數（不含執行檔本身）。輸出到 stdout 的 Matroska：影像（指定編碼器）＋AAC 雙聲道＋文字字幕。
   * -ss 放在 -i 前面（從前一個關鍵畫面開始解，丟掉起點之前的畫面），輸出時間從 0 開始、對應原片的 start 秒。
   */
  inline std::vector<std::string> build_transcode_args(const transcode_opts_t &o, const selection_t &sel) {
    auto a = common_head();
    switch (o.decode) {
      case decode_e::nvdec_gpu:
        a.insert(a.end(), {"-hwaccel", "cuda", "-hwaccel_output_format", "cuda"});
        break;
      case decode_e::nvdec:
        a.insert(a.end(), {"-hwaccel", "cuda"});
        break;
      case decode_e::automatic:
        a.insert(a.end(), {"-hwaccel", "auto"});
        break;
      case decode_e::software:
        break;
    }
    const bool vaapi = o.encoder.family == family_e::vaapi;
    if (vaapi) {
      a.insert(a.end(), {"-init_hw_device", "vaapi=va:" + o.vaapi_device, "-filter_hw_device", "va"});
    }
    a.insert(a.end(), {"-protocol_whitelist", "file", "-format_whitelist", k_format_whitelist});
    if (o.start > 0) {
      a.insert(a.end(), {"-ss", format_seconds(o.start)});
    }
    a.insert(a.end(), {"-i", "file:" + o.path});
    a.insert(a.end(), {"-map", sel.video >= 0 ? "0:" + std::to_string(sel.video) : std::string("0:V:0")});
    if (sel.audio >= 0) {
      a.insert(a.end(), {"-map", "0:" + std::to_string(sel.audio)});
    }
    for (const auto &s : sel.subtitles) {
      a.insert(a.end(), {"-map", "0:" + std::to_string(s.index)});
    }

    std::string vf;
    auto add_filter = [&vf](const std::string &f) {
      if (!vf.empty()) {
        vf += ',';
      }
      vf += f;
    };
    const bool h264_from_10bit = o.encoder.codec == "h264" && o.source_depth > 8;
    const bool on_gpu = o.decode == decode_e::nvdec_gpu && o.height <= 0 && !h264_from_10bit;  // 畫面直接從 NVDEC 交給 NVENC
    if (o.decode == decode_e::nvdec_gpu && !on_gpu) {
      // 縮放與轉 8-bit 在 CPU 做。起點前的畫面在這之前就丟掉了，不會搬回來。格式要寫死成來源的那一種，讓 FFmpeg 自己挑會失敗
      add_filter("hwdownload");
      add_filter(o.source_depth > 8 ? "format=p010le" : "format=nv12");
    }
    if (o.height > 0) {
      // 不放大：比原片高時照原高；高度取偶數（4:2:0 的要求），寬度照比例取偶數
      const auto h = std::to_string(o.height);
      add_filter("scale=w=-2:h='trunc(min(" + h + ",ih)/2)*2'");
    }
    if (vaapi) {
      add_filter("format=nv12");
      add_filter("hwupload");
    } else if (o.encoder.codec == "h264" && !on_gpu) {
      // 10-bit 的來源：H.264 的硬體編碼器只收 8-bit
      add_filter("format=pix_fmts=nv12|yuv420p");
    }
    if (!vf.empty()) {
      a.insert(a.end(), {"-vf", vf});
    }

    const auto b = kbits(o.kbps);
    const auto buf = kbits(o.kbps * 2);
    a.insert(a.end(), {"-c:v", o.encoder.name});
    switch (o.encoder.family) {
      case family_e::nvenc:
        a.insert(a.end(), {"-preset", "p4", "-tune", "hq", "-rc", "vbr", "-b:v", b, "-maxrate", b, "-bufsize", buf});
        break;
      case family_e::qsv:
        a.insert(a.end(), {"-preset", "medium", "-b:v", b, "-maxrate", b, "-bufsize", buf});
        break;
      case family_e::amf:
        a.insert(a.end(), {"-quality", "balanced", "-rc", "vbr_peak", "-b:v", b, "-maxrate", b, "-bufsize", buf});
        break;
      case family_e::vaapi:
        a.insert(a.end(), {"-rc_mode", "VBR", "-b:v", b, "-maxrate", b, "-bufsize", buf});
        break;
      case family_e::software:
        if (o.encoder.name == "libsvtav1") {
          // SVT-AV1 的 VBR 不收 maxrate（只有 capped CRF 收）；preset 10 在一般桌機 CPU 上 1080p 能即時
          a.insert(a.end(), {"-preset", "10", "-b:v", b});
        } else {
          a.insert(a.end(), {"-preset", "veryfast", "-b:v", b, "-maxrate", b, "-bufsize", buf});
        }
        break;
    }
    a.insert(a.end(), {"-g", std::to_string(k_gop_frames)});
    if (sel.audio >= 0) {
      a.insert(a.end(), {"-c:a", "aac", "-b:a", kbits(k_audio_kbps), "-ac", "2"});
    }
    for (std::size_t i = 0; i < sel.subtitles.size(); i++) {
      a.insert(a.end(), {"-c:s:" + std::to_string(i), sel.subtitles[i].convert ? "subrip" : "copy"});
    }
    // live：不回頭補寫 Cues 與片長（輸出是管線）；cluster 最長 1 秒，client 收得到就能解
    a.insert(a.end(), {"-max_muxing_queue_size", "1024", "-f", "matroska", "-live", "1", "-cluster_time_limit", "1000", "pipe:1"});
    return a;
  }

  // ── 同一個檔的探測結果 ──

  /**
   * @brief §REVIEW-1224 P12-8：同一個檔（路徑、大小、修改時間都一樣）每次跳轉不必再跑一次 `ffmpeg -i`。
   * 順便記住「這個檔硬體解碼失敗、同一個編碼器改軟體解碼就成功」：k_hw_retry_sec 之內的跳轉直接用軟體解碼，
   * 不必每次都先失敗一次。不含鎖，呼叫端自己保護。
   */
  class input_cache_t {
  public:
    static constexpr std::size_t k_max = 8;  // 記最近用的幾個檔
    static constexpr std::int64_t k_hw_retry_sec = 600;  // 失敗可能只是暫時的（顯示卡記憶體不夠），過一陣子再試

    struct key_t {
      std::string path;
      std::uint64_t size = 0;
      std::int64_t mtime = 0;
      bool operator==(const key_t &) const = default;
    };

    /// 沒有記錄（或拿不到修改時間）時回 false；*skip_hw＝這個檔現在不要用硬體解碼
    bool get(const key_t &key, std::int64_t now_sec, probe_t *out, bool *skip_hw) {
      const auto it = find(key);
      if (it == items_.end()) {
        return false;
      }
      std::rotate(it, it + 1, items_.end());  // 最近用的放最後
      *out = items_.back().probe;
      *skip_hw = now_sec < items_.back().no_hw_until;
      return true;
    }

    void put(const key_t &key, const probe_t &probe) {
      if (key.mtime == 0) {
        return;  // 沒有修改時間就分不出檔案有沒有換過
      }
      drop(key);
      if (items_.size() >= k_max) {
        items_.erase(items_.begin());
      }
      items_.push_back({key, probe, 0});
    }

    void hw_failed(const key_t &key, std::int64_t now_sec) {
      if (const auto it = find(key); it != items_.end()) {
        it->no_hw_until = now_sec + k_hw_retry_sec;
      }
    }

    void drop(const key_t &key) {
      if (const auto it = find(key); it != items_.end()) {
        items_.erase(it);
      }
    }

  private:
    struct item_t {
      key_t key;
      probe_t probe;
      std::int64_t no_hw_until = 0;
    };

    std::vector<item_t>::iterator find(const key_t &key) {
      return std::find_if(items_.begin(), items_.end(), [&](const item_t &i) {
        return i.key == key;
      });
    }

    std::vector<item_t> items_;
  };

  // ── 受理規則 ──

  enum class admit_e {
    start,  // 直接開
    replace,  // 同一台 client 已經有一條：結束舊的再開
    busy,  // 別的 client 已經用滿名額（409）
  };

  /// active：目前每一條的 client uuid。同一台換掉舊的；不同台的總數到 max 就忙碌
  inline admit_e admit(const std::vector<std::string> &active, const std::string &uuid, int max) {
    if (std::find(active.begin(), active.end(), uuid) != active.end()) {
      return admit_e::replace;
    }
    return static_cast<int>(active.size()) >= max ? admit_e::busy : admit_e::start;
  }

  // ── 雜項 ──

  /**
   * @brief Windows 命令列的一個參數加上引號（CommandLineToArgvW／MSVCRT 的規則）：
   * 沒有空白、tab、引號時原樣；否則包雙引號，引號前的反斜線加倍並跳脫引號，結尾的反斜線加倍。
   */
  inline std::string quote_windows_arg(const std::string &arg) {
    if (!arg.empty() && arg.find_first_of(" \t\n\v\"") == std::string::npos) {
      return arg;
    }
    std::string r = "\"";
    std::size_t backslashes = 0;
    for (const char c : arg) {
      if (c == '\\') {
        backslashes++;
        continue;
      }
      if (c == '"') {
        r.append(backslashes * 2 + 1, '\\');
      } else {
        r.append(backslashes, '\\');
      }
      backslashes = 0;
      r += c;
    }
    r.append(backslashes * 2, '\\');
    r += '"';
    return r;
  }

  inline std::string windows_cmdline(const std::string &exe, const std::vector<std::string> &args) {
    std::string r = quote_windows_arg(exe);
    for (const auto &a : args) {
      r += ' ';
      r += quote_windows_arg(a);
    }
    return r;
  }

  /// chunked 傳輸的一段表頭（十六進位長度＋CRLF）
  inline std::string chunk_header(std::size_t n) {
    char buf[24];
    std::snprintf(buf, sizeof(buf), "%zx\r\n", n);
    return buf;
  }

  /// log 用的路徑代號（FNV-1a 64 的前 12 個十六進位字）：同一個檔每次一樣，但看不出路徑
  inline std::string path_tag(const std::string &path) {
    std::uint64_t h = 1469598103934665603ull;
    for (const unsigned char c : path) {
      h ^= c;
      h *= 1099511628211ull;
    }
    char buf[20];
    std::snprintf(buf, sizeof(buf), "%016llx", static_cast<unsigned long long>(h));
    return std::string(buf, 12);
  }

}  // namespace media_xcode::logic
