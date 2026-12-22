/**
 * @file tests/unit/test_media_xcode.cpp
 * @brief §MEDIA-XCODE：影片轉檔的參數檢查、編碼器選擇、命令列與串流清單解析。
 */
#include <src/media_xcode_logic.h>

#include <gtest/gtest.h>

#include <algorithm>
#include <string>
#include <vector>

using namespace media_xcode::logic;

namespace {
  bool has_seq(const std::vector<std::string> &v, const std::vector<std::string> &seq) {
    return std::search(v.begin(), v.end(), seq.begin(), seq.end()) != v.end();
  }

  bool has(const std::vector<std::string> &v, const std::string &s) {
    return std::find(v.begin(), v.end(), s) != v.end();
  }

  const char *k_probe_mp4 =
    "Input #0, mov,mp4,m4a,3gp,3g2,mj2, from 'file:/v/a.mp4':\n"
    "  Metadata:\n"
    "    major_brand     : isom\n"
    "  Duration: 01:02:03.50, start: 0.000000, bitrate: 5012 kb/s\n"
    "  Stream #0:0[0x1](und): Video: hevc (Main 10) (hvc1 / 0x31637668), yuv420p10le(tv, bt2020nc/bt2020/smpte2084), 3840x2160, 4800 kb/s, 23.98 fps (default)\n"
    "      Metadata:\n"
    "        handler_name    : VideoHandler\n"
    "  Stream #0:1[0x2](jpn): Audio: aac (LC) (mp4a / 0x6134706D), 48000 Hz, stereo, fltp, 128 kb/s\n"
    "  Stream #0:2[0x3](eng): Audio: ac3 (ac-3 / 0x332D6361), 48000 Hz, 5.1(side), fltp, 384 kb/s (default)\n"
    "  Stream #0:3[0x4](chi): Subtitle: mov_text (tx3g / 0x67337874) (default)\n"
    "  Stream #0:4: Video: mjpeg (Baseline), yuvj420p(pc, bt470bg/unknown/unknown), 600x600, 90k tbr, 90k tbn (attached pic)\r\n"
    "At least one output file must be specified\n";

  const char *k_probe_mkv =
    "Input #0, matroska,webm, from 'file:C:\\v\\b.mkv':\n"
    "  Duration: N/A, start: 0.000000, bitrate: N/A\n"
    "  Stream #0:0: Attachment: ttf\n"
    "  Stream #0:1(eng): Subtitle: ass (ssa)\n"
    "  Stream #0:2: Video: h264 (High), yuv420p(progressive), 1920x1080, SAR 1:1 DAR 16:9, 23.98 fps (default)\n"
    "  Stream #0:3(eng): Audio: opus, 48000 Hz, stereo, fltp\n"
    "  Stream #0:4(eng): Subtitle: hdmv_pgs_subtitle (pgssub), 1920x1080\n"
    "  Stream #0:5(chi): Subtitle: subrip (srt)\n";
}  // namespace

TEST(MediaXcodeParams, Valid) {
  request_t r;
  std::string err;
  ASSERT_TRUE(parse_request("125.5", "4500", "720", "hevc", &r, &err));
  EXPECT_DOUBLE_EQ(r.start, 125.5);
  EXPECT_EQ(r.kbps, 4500);
  EXPECT_EQ(r.height, 720);
  EXPECT_EQ(r.codec, "hevc");
  ASSERT_TRUE(parse_request("", "200", "", "av1", &r, &err));
  EXPECT_DOUBLE_EQ(r.start, 0);
  EXPECT_EQ(r.height, 0);
  ASSERT_TRUE(parse_request(".5", "200000", "0", "h264", &r, &err));
  EXPECT_DOUBLE_EQ(r.start, 0.5);
}

TEST(MediaXcodeParams, Invalid) {
  request_t r;
  std::string err;
  for (const char *s : {"-1", "1e3", "nan", "inf", "1.2.3", ".", " 1", "1 ", "999999999"}) {
    EXPECT_FALSE(parse_request(s, "4000", "0", "hevc", &r, &err)) << s;
    EXPECT_EQ(err, "bad start");
  }
  for (const char *k : {"", "199", "200001", "-5", "4k", "4000.5", "0x100"}) {
    EXPECT_FALSE(parse_request("0", k, "0", "hevc", &r, &err)) << k;
    EXPECT_EQ(err, "bad kbps");
  }
  for (const char *h : {"143", "4321", "-720", "720p"}) {
    EXPECT_FALSE(parse_request("0", "4000", h, "hevc", &r, &err)) << h;
    EXPECT_EQ(err, "bad height");
  }
  for (const char *c : {"", "HEVC", "h265", "vp9", "hevc "}) {
    EXPECT_FALSE(parse_request("0", "4000", "0", c, &r, &err)) << c;
    EXPECT_EQ(err, "bad codec");
  }
}

TEST(MediaXcodeParams, ClampAndFormatStart) {
  EXPECT_DOUBLE_EQ(clamp_start(30, 100), 30);
  EXPECT_DOUBLE_EQ(clamp_start(150, 100), 99);
  EXPECT_DOUBLE_EQ(clamp_start(5, 0.5), 0);
  EXPECT_DOUBLE_EQ(clamp_start(5, -1), 5);  // 片長不知道
  EXPECT_EQ(format_seconds(0), "0");
  EXPECT_EQ(format_seconds(12.5), "12.5");
  EXPECT_EQ(format_seconds(3600), "3600");
  EXPECT_EQ(format_seconds(1.23456), "1.235");
}

TEST(MediaXcodeEncoders, CandidateOrder) {
  auto names = [](const std::vector<encoder_t> &v) {
    std::vector<std::string> n;
    for (auto &e : v) {
      n.push_back(e.name);
    }
    return n;
  };
  EXPECT_EQ(names(candidates("hevc", true)), (std::vector<std::string> {"hevc_nvenc", "hevc_qsv", "hevc_amf"}));
  EXPECT_EQ(names(candidates("hevc", false)), (std::vector<std::string> {"hevc_nvenc", "hevc_qsv", "hevc_amf", "hevc_vaapi"}));
  EXPECT_EQ(names(candidates("av1", true)), (std::vector<std::string> {"av1_nvenc", "av1_qsv", "av1_amf", "libsvtav1"}));
  EXPECT_EQ(names(candidates("h264", false)), (std::vector<std::string> {"h264_nvenc", "h264_qsv", "h264_amf", "h264_vaapi", "libx264"}));
  EXPECT_TRUE(candidates("vp9", false).empty());
  EXPECT_EQ(all_candidates(true).size(), 3u + 4u + 4u);
}

TEST(MediaXcodeEncoders, UsableFollowsProbe) {
  caps_t caps;
  EXPECT_EQ(transcode_list(true, caps), "");
  caps.encoders = {"libsvtav1"};
  EXPECT_EQ(transcode_list(true, caps), "av1");
  caps.encoders = {"h264_amf", "hevc_amf", "libsvtav1", "hevc_nvenc"};
  EXPECT_EQ(transcode_list(true, caps), "hevc,av1,h264");
  const auto u = usable("hevc", true, caps);
  ASSERT_EQ(u.size(), 2u);
  EXPECT_EQ(u[0].name, "hevc_nvenc");  // nvenc 優先，探測的順序不影響
  EXPECT_EQ(u[1].name, "hevc_amf");
  caps.encoders = {"hevc_vaapi"};
  EXPECT_EQ(transcode_list(true, caps), "");  // Windows 不用 VAAPI
  EXPECT_EQ(transcode_list(false, caps), "hevc");
}

TEST(MediaXcodeProbe, ParseMp4) {
  const auto p = parse_probe(k_probe_mp4);
  EXPECT_NEAR(p.duration, 3723.5, 1e-9);
  ASSERT_EQ(p.streams.size(), 5u);
  EXPECT_EQ(p.streams[0].type, 'v');
  EXPECT_EQ(p.streams[0].codec, "hevc");
  EXPECT_EQ(p.streams[3].codec, "mov_text");
  EXPECT_TRUE(p.streams[4].attached_pic);
  const auto sel = select_streams(p);
  EXPECT_EQ(sel.video, 0);
  EXPECT_EQ(sel.audio, 2);  // 標成預設的那一軌
  ASSERT_EQ(sel.subtitles.size(), 1u);
  EXPECT_EQ(sel.subtitles[0].index, 3);
  EXPECT_TRUE(sel.subtitles[0].convert);
}

TEST(MediaXcodeProbe, ParseMkv) {
  const auto p = parse_probe(k_probe_mkv);
  EXPECT_LT(p.duration, 0);
  const auto sel = select_streams(p);
  EXPECT_EQ(sel.video, 2);
  EXPECT_EQ(sel.audio, 3);  // 沒有預設：第一軌
  ASSERT_EQ(sel.subtitles.size(), 2u);  // ass 與 subrip；PGS 圖片字幕不帶
  EXPECT_EQ(sel.subtitles[0].index, 1);
  EXPECT_FALSE(sel.subtitles[0].convert);
  EXPECT_EQ(sel.subtitles[1].index, 5);
}

TEST(MediaXcodeProbe, ParseGarbage) {
  const auto p = parse_probe("Stream #0:x: Video: h264\nStream #0:1 no type\nfoo: Duration: bad\n");
  EXPECT_TRUE(p.streams.empty());
  EXPECT_LT(p.duration, 0);
  const auto sel = select_streams(p);
  EXPECT_EQ(sel.video, -1);
  EXPECT_EQ(sel.audio, -1);
}

TEST(MediaXcodeArgs, NvencWithScaleSeekAndSubs) {
  transcode_opts_t o;
  o.path = "/v/a b.mp4";
  o.start = 125.5;
  o.kbps = 4000;
  o.height = 720;
  o.encoder = {"hevc_nvenc", "hevc", family_e::nvenc};
  const auto sel = select_streams(parse_probe(k_probe_mp4));
  const auto a = build_transcode_args(o, sel);
  EXPECT_TRUE(has_seq(a, {"-hwaccel", "auto"}));
  EXPECT_TRUE(has_seq(a, {"-protocol_whitelist", "file", "-format_whitelist", k_format_whitelist}));
  EXPECT_TRUE(has_seq(a, {"-ss", "125.5", "-i", "file:/v/a b.mp4"}));  // -ss 在 -i 前面
  EXPECT_TRUE(has_seq(a, {"-map", "0:0", "-map", "0:2", "-map", "0:3"}));
  EXPECT_TRUE(has_seq(a, {"-vf", "scale=w=-2:h='trunc(min(720,ih)/2)*2'"}));
  EXPECT_TRUE(has_seq(a, {"-c:v", "hevc_nvenc", "-preset", "p4"}));
  EXPECT_TRUE(has_seq(a, {"-b:v", "4000k", "-maxrate", "4000k", "-bufsize", "8000k"}));
  EXPECT_TRUE(has_seq(a, {"-c:a", "aac", "-b:a", "160k", "-ac", "2"}));
  EXPECT_TRUE(has_seq(a, {"-c:s:0", "subrip"}));
  EXPECT_TRUE(has_seq(a, {"-f", "matroska", "-live", "1"}));
  EXPECT_EQ(a.back(), "pipe:1");
  EXPECT_FALSE(has(a, "-init_hw_device"));
}

TEST(MediaXcodeArgs, NoAudioNoSeekOriginalHeight) {
  transcode_opts_t o;
  o.path = "C:\\v\\c.mkv";
  o.kbps = 3000;
  o.encoder = {"libsvtav1", "av1", family_e::software};
  o.hwaccel = false;
  probe_t p;
  const auto a = build_transcode_args(o, select_streams(p));
  EXPECT_FALSE(has(a, "-hwaccel"));
  EXPECT_FALSE(has(a, "-ss"));
  EXPECT_FALSE(has(a, "-vf"));
  EXPECT_FALSE(has(a, "-c:a"));
  EXPECT_FALSE(has(a, "-maxrate"));  // SVT-AV1 的 VBR 不收 maxrate
  EXPECT_TRUE(has_seq(a, {"-map", "0:V:0"}));
  EXPECT_TRUE(has_seq(a, {"-c:v", "libsvtav1", "-preset", "10", "-b:v", "3000k"}));
}

TEST(MediaXcodeArgs, H264ForcesEightBitAndVaapiUploads) {
  transcode_opts_t o;
  o.path = "/v/a.mp4";
  o.kbps = 2500;
  o.encoder = {"h264_qsv", "h264", family_e::qsv};
  const auto sel = select_streams(parse_probe(k_probe_mp4));
  EXPECT_TRUE(has_seq(build_transcode_args(o, sel), {"-vf", "format=pix_fmts=nv12|yuv420p"}));
  o.encoder = {"hevc_vaapi", "hevc", family_e::vaapi};
  o.vaapi_device = "/dev/dri/renderD129";
  o.height = 1080;
  const auto a = build_transcode_args(o, sel);
  EXPECT_TRUE(has_seq(a, {"-init_hw_device", "vaapi=va:/dev/dri/renderD129", "-filter_hw_device", "va"}));
  EXPECT_TRUE(has_seq(a, {"-vf", "scale=w=-2:h='trunc(min(1080,ih)/2)*2',format=nv12,hwupload"}));
  EXPECT_TRUE(has_seq(a, {"-rc_mode", "VBR"}));
}

TEST(MediaXcodeArgs, ProbeCommands) {
  const auto e = probe_encoder_args({"av1_vaapi", "av1", family_e::vaapi}, "/dev/dri/renderD128");
  EXPECT_TRUE(has_seq(e, {"-vf", "format=nv12,hwupload", "-c:v", "av1_vaapi"}));
  EXPECT_EQ(e.back(), "-");
  const auto n = probe_encoder_args({"hevc_nvenc", "hevc", family_e::nvenc}, "");
  EXPECT_FALSE(has(n, "-vf"));
  const auto i = probe_input_args("/x/-y.mkv");
  EXPECT_EQ(i.back(), "file:/x/-y.mkv");  // 檔名以 - 開頭也不會被當成選項
}

TEST(MediaXcodeArgs, OnlyFileProtocolAndNoPlaylistDemuxers) {
  // 外部轉檔器只能讀這一個檔；協定只開 file，格式不放會再去開別的檔案或網址的播放清單／容器
  const std::string wl = k_format_whitelist;
  EXPECT_NE(wl, "");
  for (const char *banned : {"concat", "hls", "dash", "image2", "m3u8", "rtsp", "http", "https", "tcp", "udp"}) {
    EXPECT_EQ(wl.find(banned), std::string::npos) << banned;
  }
  const auto i = probe_input_args("/proc/self/fd/3");
  EXPECT_TRUE(has_seq(i, {"-protocol_whitelist", "file"}));
  EXPECT_TRUE(has_seq(i, {"-format_whitelist", k_format_whitelist}));
  EXPECT_EQ(i.back(), "file:/proc/self/fd/3");

  transcode_opts_t o;
  o.path = "/proc/self/fd/3";
  o.kbps = 3000;
  o.encoder = {"libsvtav1", "av1", family_e::software};
  const auto a = build_transcode_args(o, select_streams(probe_t {}));
  EXPECT_TRUE(has_seq(a, {"-protocol_whitelist", "file", "-format_whitelist", k_format_whitelist, "-i", "file:/proc/self/fd/3"}));
  EXPECT_FALSE(has(a, "/v/secret name.mp4"));
}

TEST(MediaXcodeAdmit, OnePerClientAndLimit) {
  EXPECT_EQ(admit({}, "a", 2), admit_e::start);
  EXPECT_EQ(admit({"a"}, "a", 2), admit_e::replace);
  EXPECT_EQ(admit({"a"}, "b", 2), admit_e::start);
  EXPECT_EQ(admit({"a", "b"}, "c", 2), admit_e::busy);
  EXPECT_EQ(admit({"a", "b"}, "b", 2), admit_e::replace);
}

TEST(MediaXcodeMisc, WindowsQuoting) {
  EXPECT_EQ(quote_windows_arg("abc"), "abc");
  EXPECT_EQ(quote_windows_arg(""), "\"\"");
  EXPECT_EQ(quote_windows_arg("a b"), "\"a b\"");
  EXPECT_EQ(quote_windows_arg("file:C:\\My Videos\\"), "\"file:C:\\My Videos\\\\\"");
  EXPECT_EQ(quote_windows_arg("say \"hi\""), "\"say \\\"hi\\\"\"");
  EXPECT_EQ(quote_windows_arg("a\\\"b c"), "\"a\\\\\\\"b c\"");
  EXPECT_EQ(quote_windows_arg("C:\\no\\space"), "C:\\no\\space");  // 沒空白時反斜線不動
  EXPECT_EQ(windows_cmdline("C:\\P F\\x.exe", {"-i", "a b"}), "\"C:\\P F\\x.exe\" -i \"a b\"");
}

TEST(MediaXcodeMisc, ChunkHeaderAndPathTag) {
  EXPECT_EQ(chunk_header(0), "0\r\n");
  EXPECT_EQ(chunk_header(255), "ff\r\n");
  EXPECT_EQ(chunk_header(262144), "40000\r\n");
  EXPECT_EQ(path_tag("/v/a.mp4").size(), 12u);
  EXPECT_EQ(path_tag("/v/a.mp4"), path_tag("/v/a.mp4"));
  EXPECT_NE(path_tag("/v/a.mp4"), path_tag("/v/b.mp4"));
}
