// SPDX-License-Identifier: MIT
/**
 * @file main.cpp
 * @brief §VR-ENC-OFFLOAD M1：強卡右眼 → 跨卡共享 heap → 1660 Ti NVENC 的延遲與吞吐量探測。
 *
 * 這支程式刻意不碰 Sunshine 的 server 程式，只量測搬移與編碼路徑本身：
 *   1. 強卡 D3D11 產生 2160x2160 的來源（BGRA8 或 NV12），每幀內容不同並畫上幀號；
 *   2. 複製進 4 格暫存環，再用 D3D12 COPY queue 搬到 cross-adapter shared heap；
 *   3. 弱卡開同一個 heap／fence，只取最新完成的一格，複製成 NVENC 輸入材質後編 HEVC；
 *   4. 同時在強卡編另一眼當對照組。
 */
#include "adapter_selection.h"
#include "nvenc_session.h"
#include "nv12_convert.h"
#include "probe_common.h"
#include "video_path.h"

#include <cstdio>
#include <ctime>
#include <string>
#include <vector>

namespace {

struct options {
  std::string mode = "offload";  ///< offload | strong | move
  std::string format = "nv12";  ///< bgra | nv12
  int fps = 120;
  int frames = 0;
  double seconds = 0.0;
  int warmup = 30;
  int ring = 4;
  int bitrate_kbps = 60000;
  int preset = 1;
  double max_seconds = 58.0;
  std::string out;
  std::string strong_match = "5060";
  std::string weak_match = "1660";
  bool weak_any_vendor = false;  ///< 除錯用：允許弱卡不是 NVIDIA（本機單卡驗測搬移路徑）
  int strong_index = -1;         ///< 除錯用：直接指定 DXGI index
  int weak_index = -1;
  bool list_adapters = false;
  bool help = false;
};

void print_usage() {
  std::printf(
    "enc_offload_probe — §VR-ENC-OFFLOAD M1 量測程式\n"
    "  --mode offload|strong|move   預設 offload（strong = 強卡單卡兩眼都編，move = 只量搬移）\n"
    "  --format nv12|bgra           預設 nv12\n"
    "  --fps 90|120|144             預設 120\n"
    "  --frames N                   要跑的幀數（優先於 --seconds）\n"
    "  --seconds S                  要跑幾秒（以 --fps 換算幀數）\n"
    "  --warmup N                   統計忽略前 N 幀（預設 30）\n"
    "  --ring N                     暫存環格數（預設 4）\n"
    "  --bitrate-mbps M             CBR 目標（預設 60）\n"
    "  --preset p1|p2               NVENC preset（預設 p1）\n"
    "  --out PATH                   JSON 輸出路徑\n"
    "  --strong-match STR           強卡名稱比對（預設 5060）\n"
    "  --weak-match STR             弱卡名稱比對（預設 1660）\n"
    "  --max-seconds S              硬性時間上限（預設 58）\n"
    "  --list-adapters              只列舉 DXGI 轉接器\n");
}

bool parse_args(int argc, char **argv, options &o, std::string &err) {
  auto need_value = [&](int i) -> bool {
    return i + 1 < argc;
  };
  for (int i = 1; i < argc; ++i) {
    std::string k = argv[i];
    std::string v;
    const auto eq = k.find('=');
    const bool has_eq = eq != std::string::npos;
    if (has_eq) {
      v = k.substr(eq + 1);
      k = k.substr(0, eq);
    }
    auto value = [&]() -> std::string {
      // §REVIEW-1215 SV-R088：有寫 `=` 就用它的值（空字串也算），原本 `--out=` 會把下一個參數吃掉當成值
      if (has_eq || !v.empty()) {
        return v;
      }
      if (need_value(i)) {
        return argv[++i];
      }
      return {};
    };

    if (k == "--help" || k == "-h") {
      o.help = true;
    }
    else if (k == "--list-adapters") {
      o.list_adapters = true;
    }
    else if (k == "--mode") {
      o.mode = value();
    }
    else if (k == "--format") {
      o.format = value();
    }
    else if (k == "--fps") {
      o.fps = std::atoi(value().c_str());
    }
    else if (k == "--frames") {
      o.frames = std::atoi(value().c_str());
    }
    else if (k == "--seconds") {
      o.seconds = std::atof(value().c_str());
    }
    else if (k == "--warmup") {
      o.warmup = std::atoi(value().c_str());
    }
    else if (k == "--ring") {
      o.ring = std::atoi(value().c_str());
    }
    else if (k == "--bitrate-mbps") {
      o.bitrate_kbps = std::atoi(value().c_str()) * 1000;
    }
    else if (k == "--preset") {
      std::string p = value();
      if (p.size() == 2 && (p[0] == 'p' || p[0] == 'P')) {
        o.preset = p[1] - '0';
      }
      else {
        o.preset = std::atoi(p.c_str());
      }
    }
    else if (k == "--out") {
      o.out = value();
    }
    else if (k == "--strong-match") {
      o.strong_match = value();
    }
    else if (k == "--weak-match") {
      o.weak_match = value();
    }
    else if (k == "--weak-any-vendor") {
      o.weak_any_vendor = true;
    }
    else if (k == "--strong-index") {
      o.strong_index = std::atoi(value().c_str());
    }
    else if (k == "--weak-index") {
      o.weak_index = std::atoi(value().c_str());
    }
    else if (k == "--max-seconds") {
      o.max_seconds = std::atof(value().c_str());
    }
    else {
      err = "unknown argument: " + k;
      return false;
    }
  }
  if (o.fps <= 0 || o.fps > 480) {
    err = "--fps out of range";
    return false;
  }
  if (o.mode != "offload" && o.mode != "strong" && o.mode != "move") {
    err = "--mode must be offload|strong|move";
    return false;
  }
  if (o.format != "nv12" && o.format != "bgra") {
    err = "--format must be nv12|bgra";
    return false;
  }
  if (o.ring < 2 || o.ring > 8) {
    err = "--ring must be 2..8";
    return false;
  }
  // §REVIEW-1215 R088：負的 warmup 轉成 uint64_t 會變成接近 UINT64_MAX，所有樣本都被排除且仍回報成功
  if (o.warmup < 0) {
    err = "--warmup must be >= 0";
    return false;
  }
  return true;
}

struct counters {
  uint64_t checks = 0;
  uint64_t errors = 0;
  uint64_t magic_errors = 0;
  uint64_t frame_errors = 0;
  uint64_t geometry_errors = 0;
  uint64_t pitch_errors = 0;
  uint64_t crc_errors = 0;
};

std::string stats_json(const probe::stats &s) {
  char buf[384];
  std::snprintf(buf, sizeof(buf),
                "{\"n\":%zu,\"mean\":%.4f,\"p50\":%.4f,\"p95\":%.4f,\"p99\":%.4f,\"max\":%.4f}",
                s.n, s.mean, s.p50, s.p95, s.p99, s.max);
  return buf;
}

std::string iso_time_now() {
  char buf[64];
  std::time_t t = std::time(nullptr);
  std::tm tm {};
  const std::tm *lt = std::localtime(&t);
  if (lt) {
    tm = *lt;
  }
  std::strftime(buf, sizeof(buf), "%Y-%m-%dT%H:%M:%S", &tm);
  return buf;
}

struct result_json {
  std::string mode, format, preset;
  int fps = 0, width = 0, height = 0, ring = 0, warmup = 0, bitrate_kbps = 0;
  int frames_target = 0, frames_run = 0, frames_consumed = 0;
  uint64_t dropped = 0;
  double wall_seconds = 0, achieved_fps = 0;
  bool truncated = false;
  std::string strong_name, weak_name;
  unsigned strong_vendor = 0, weak_vendor = 0;
  uint64_t strong_vram = 0, weak_vram = 0;
  uint32_t row_pitch = 0, payload_bytes = 0, slot_stride = 0;
  uint64_t heap_bytes = 0;
  counters hdr;
  probe::stats move, move_gpu, weak_fence_to_out, weak_copy, weak_enc, weak_convert, strong_enc, strong_enc_other, e2e, strong_submit;
  uint64_t dma_waits = 0, consumer_waits = 0, pace_misses = 0;
  bool nvenc_strong = false, nvenc_weak = false;
  std::string wire_format, encode_format, note;
  std::string error;
};

void write_json(const result_json &r, const std::string &path) {
  std::string j;
  char buf[512];
  j += "{\n";
  j += "  \"probe\": \"enc_offload_probe\",\n  \"schema\": 1,\n";
  j += "  \"time\": \"" + iso_time_now() + "\",\n";
  j += "  \"mode\": \"" + r.mode + "\",\n";
  j += "  \"format\": \"" + r.format + "\",\n";
  std::snprintf(buf, sizeof(buf), "  \"fps\": %d,\n  \"preset\": \"p%d\",\n  \"bitrate_kbps\": %d,\n",
                r.fps, std::atoi(r.preset.c_str()), r.bitrate_kbps);
  j += buf;
  std::snprintf(buf, sizeof(buf), "  \"width\": %d,\n  \"height\": %d,\n  \"ring\": %d,\n  \"warmup\": %d,\n",
                r.width, r.height, r.ring, r.warmup);
  j += buf;
  std::snprintf(buf, sizeof(buf), "  \"frames_target\": %d,\n  \"frames_run\": %d,\n  \"frames_consumed\": %d,\n  \"dropped\": %llu,\n",
                r.frames_target, r.frames_run, r.frames_consumed, static_cast<unsigned long long>(r.dropped));
  j += buf;
  std::snprintf(buf, sizeof(buf), "  \"wall_seconds\": %.3f,\n  \"achieved_fps\": %.2f,\n  \"truncated\": %s,\n",
                r.wall_seconds, r.achieved_fps, r.truncated ? "true" : "false");
  j += buf;
  // §REVIEW-1215 R088：名稱經 json_escape 後兩個最長可超過 512 B，改直接串接 std::string，避免 snprintf 截斷成無效 JSON
  char strong_vendor[16];
  char weak_vendor[16];
  std::snprintf(strong_vendor, sizeof(strong_vendor), "0x%04x", r.strong_vendor);
  std::snprintf(weak_vendor, sizeof(weak_vendor), "0x%04x", r.weak_vendor);
  j += "  \"adapters\": {\"strong\": {\"name\": \"" + probe::json_escape(r.strong_name) + "\", \"vendor\": \"" +
       strong_vendor + "\", \"vram_mb\": " + std::to_string(static_cast<unsigned long long>(r.strong_vram)) +
       "}, \"weak\": {\"name\": \"" + probe::json_escape(r.weak_name) + "\", \"vendor\": \"" + weak_vendor +
       "\", \"vram_mb\": " + std::to_string(static_cast<unsigned long long>(r.weak_vram)) + "}},\n";
  std::snprintf(buf, sizeof(buf),
                "  \"layout\": {\"row_pitch\": %u, \"payload_bytes\": %u, \"slot_stride\": %u, \"heap_bytes\": %llu},\n",
                r.row_pitch, r.payload_bytes, r.slot_stride, static_cast<unsigned long long>(r.heap_bytes));
  j += buf;
  std::snprintf(buf, sizeof(buf),
                "  \"header\": {\"checks\": %llu, \"errors\": %llu, \"magic_errors\": %llu, \"frame_errors\": %llu, "
                "\"geometry_errors\": %llu, \"pitch_errors\": %llu, \"crc_errors\": %llu},\n",
                static_cast<unsigned long long>(r.hdr.checks),
                static_cast<unsigned long long>(r.hdr.errors),
                static_cast<unsigned long long>(r.hdr.magic_errors),
                static_cast<unsigned long long>(r.hdr.frame_errors),
                static_cast<unsigned long long>(r.hdr.geometry_errors),
                static_cast<unsigned long long>(r.hdr.pitch_errors),
                static_cast<unsigned long long>(r.hdr.crc_errors));
  j += buf;
  j += "  \"nvenc\": {\"strong\": " + std::string(r.nvenc_strong ? "true" : "false") +
       ", \"weak\": " + std::string(r.nvenc_weak ? "true" : "false") + "},\n";
  j += "  \"wire_format\": \"" + r.wire_format + "\",\n";
  j += "  \"encode_format\": \"" + r.encode_format + "\",\n";
  j += "  \"note\": \"" + probe::json_escape(r.note) + "\",\n";
  j += "  \"move_ms_qpc\": " + stats_json(r.move) + ",\n";
  j += "  \"move_ms_gpu\": " + stats_json(r.move_gpu) + ",\n";
  j += "  \"weak_fence_to_output_ms\": " + stats_json(r.weak_fence_to_out) + ",\n";
  j += "  \"weak_copy_ms\": " + stats_json(r.weak_copy) + ",\n";
  j += "  \"weak_encode_ms\": " + stats_json(r.weak_enc) + ",\n";
  j += "  \"weak_convert_ms\": " + stats_json(r.weak_convert) + ",\n";
  j += "  \"strong_encode_ms\": " + stats_json(r.strong_enc) + ",\n";
  j += "  \"strong_encode_other_eye_ms\": " + stats_json(r.strong_enc_other) + ",\n";
  j += "  \"strong_submit_ms\": " + stats_json(r.strong_submit) + ",\n";
  j += "  \"e2e_ms\": " + stats_json(r.e2e) + ",\n";
  std::snprintf(buf, sizeof(buf),
                "  \"backpressure\": {\"dma_waits\": %llu, \"consumer_waits\": %llu, \"pace_misses\": %llu},\n",
                static_cast<unsigned long long>(r.dma_waits),
                static_cast<unsigned long long>(r.consumer_waits),
                static_cast<unsigned long long>(r.pace_misses));
  j += buf;
  if (!r.error.empty()) {
    j += "  \"error\": \"" + probe::json_escape(r.error) + "\",\n";
  }
  j += "  \"ok\": " + std::string(r.error.empty() ? "true" : "false") + "\n";
  j += "}\n";

  if (!path.empty()) {
    FILE *f = std::fopen(path.c_str(), "wb");
    if (f) {
      std::fwrite(j.data(), 1, j.size(), f);
      std::fclose(f);
    }
    else {
      std::fprintf(stderr, "[enc_probe] cannot write %s\n", path.c_str());
    }
  }
  std::fputs(j.c_str(), stdout);
  std::fflush(stdout);
}

}

int main(int argc, char **argv) {
  options opt;
  std::string arg_err;
  if (!parse_args(argc, argv, opt, arg_err)) {
    std::fprintf(stderr, "[enc_probe] %s\n", arg_err.c_str());
    print_usage();
    return 1;
  }
  if (opt.help) {
    print_usage();
    return 0;
  }

  result_json res;
  res.mode = opt.mode;
  res.format = opt.format;
  res.preset = std::to_string(opt.preset);
  res.fps = opt.fps;
  res.width = 2160;
  res.height = 2160;
  res.ring = opt.ring;
  res.warmup = opt.warmup;
  res.bitrate_kbps = opt.bitrate_kbps;

  try {
    const auto adapters = probe::enumerate_adapters();
    std::printf("[enc_probe] DXGI adapters:\n");
    for (const auto &a : adapters) {
      std::printf("  #%u %-48s vendor=0x%04x vram=%lluMB%s\n", a.index,
                  probe::narrow(a.desc.Description).c_str(), a.desc.VendorId,
                  static_cast<unsigned long long>(a.desc.DedicatedVideoMemory / (1024ull * 1024ull)),
                  a.excluded ? "  (excluded)" : "");
    }
    if (opt.list_adapters) {
      return 0;
    }

    const auto choice = probe::choose_adapters(adapters, opt.strong_match, opt.weak_match,
                                               opt.mode != "strong", !opt.weak_any_vendor,
                                               opt.strong_index, opt.weak_index);
    if (!choice.valid) {
      throw probe::probe_error("adapter selection failed: " + choice.error, E_FAIL);
    }

    auto adapter1 = [&](unsigned index) {
      probe::com_ptr<IDXGIFactory1> factory;
      probe::throw_if_failed(CreateDXGIFactory1(IID_PPV_ARGS(factory.put())), "CreateDXGIFactory1");
      probe::com_ptr<IDXGIAdapter1> a;
      probe::throw_if_failed(factory->EnumAdapters1(index, a.put()), "EnumAdapters1");
      return a;
    };

    auto strong_adapter = adapter1(choice.strong_index);
    auto weak_adapter = adapter1(choice.weak_index);
    auto strong = probe::create_gpu_device(strong_adapter.get(), "strong");
    res.strong_name = strong.name;
    res.strong_vendor = strong.vendor_id;
    res.strong_vram = strong.dedicated_vram_mb;
    std::printf("[enc_probe] strong = %s (vendor 0x%04x)\n", strong.name.c_str(), strong.vendor_id);

    // 幀數
    int frames = opt.frames;
    if (frames <= 0) {
      const double secs = opt.seconds > 0 ? opt.seconds : 30.0;
      frames = static_cast<int>(std::llround(secs * opt.fps));
    }
    if (frames < 1) {
      frames = 1;
    }
    res.frames_target = frames;
    res.width = 2160;
    res.height = 2160;

    const bool enc_nv12 = opt.format == "nv12";
    // 跨卡搬移一律用 BGRA8（NV12 的 D3D12 placed-footprint 搬移在本驅動不可用），
    // 要量 NV12 編碼時再於本卡轉一次。
    const uint64_t t0 = probe::qpc_now();

    probe::gpu_device weak;
    probe::source_gen src_a;
    probe::source_gen src_b;
    probe::source_gen src_nv12;
    probe::bgra_to_nv12 weak_conv;
    probe::offload_path path;
    probe::nvenc_session enc_left;
    probe::nvenc_session enc_right;
    bool has_strong_enc = false;
    bool has_weak_enc = false;

    src_a.init(strong, res.width, res.height, opt.mode == "strong" ? enc_nv12 : false);

    if (opt.mode == "strong") {
      src_b.init(strong, res.width, res.height, enc_nv12);
      probe::nvenc_session::config cfg;
      cfg.width = res.width;
      cfg.height = res.height;
      cfg.fps = opt.fps;
      cfg.bitrate_kbps = opt.bitrate_kbps;
      cfg.preset = opt.preset;
      cfg.nv12 = enc_nv12;
      enc_left.init(strong.d3d11.get(), src_a.texture(), cfg);
      enc_right.init(strong.d3d11.get(), src_b.texture(), cfg);
      has_strong_enc = true;
      res.nvenc_strong = true;
    }
    else {
      weak = probe::create_gpu_device(weak_adapter.get(), "weak");
      res.weak_name = weak.name;
      res.weak_vendor = weak.vendor_id;
      res.weak_vram = weak.dedicated_vram_mb;
      std::printf("[enc_probe] weak   = %s (vendor 0x%04x)\n", weak.name.c_str(), weak.vendor_id);

      probe::offload_path::setup s;
      s.width = res.width;
      s.height = res.height;
      s.ring = opt.ring;
      s.nv12 = false;  // 線路固定 BGRA8
      s.total_frames = frames;
      s.t0_qpc = t0;
      path.init(strong, weak, s);

      if (enc_nv12) {
        weak_conv.init(weak, res.width, res.height);
      }

      if (opt.mode == "offload") {
        if (enc_nv12) {
          src_nv12.init(strong, res.width, res.height, true);
        }
        probe::nvenc_session::config cfg;
        cfg.width = res.width;
        cfg.height = res.height;
        cfg.fps = opt.fps;
        cfg.bitrate_kbps = opt.bitrate_kbps;
        cfg.preset = opt.preset;
        cfg.nv12 = enc_nv12;
        enc_left.init(strong.d3d11.get(), enc_nv12 ? src_nv12.texture() : src_a.texture(), cfg);
        enc_right.init(weak.d3d11.get(), enc_nv12 ? weak_conv.texture() : path.nvenc_texture(), cfg);
        has_strong_enc = true;
        has_weak_enc = true;
        res.nvenc_strong = true;
        res.nvenc_weak = true;
      }
    }

    res.wire_format = opt.mode == "strong" ? "none" : "bgra8";
    res.encode_format = enc_nv12 ? "nv12" : "argb";
    res.note = opt.mode == "strong"
                 ? "both eyes encoded on the strong GPU (baseline)"
                 : "cross-adapter payload is always BGRA8: D3D12 NV12 placed-footprint copies are unavailable on this driver "
                   "(GetCopyableFootprints reports 5529200 B < 6998400 B minimum, CopyTextureRegion returns E_INVALIDARG); "
                   "NV12 encode timing is measured after an on-card BGRA->NV12 shader conversion";
    res.row_pitch = opt.mode == "strong" ? 0 : path.row_pitch();
    res.payload_bytes = opt.mode == "strong" ? 0 : static_cast<uint32_t>(path.payload_bytes());
    res.slot_stride = opt.mode == "strong" ? 0 : path.slot_stride();
    res.heap_bytes = opt.mode == "strong" ? 0 : static_cast<uint64_t>(path.slot_stride()) * static_cast<uint64_t>(opt.ring);

    // ---- 量測容器 ----
    std::vector<double> move_ms, strong_enc_ms, other_enc_ms, strong_submit_ms;
    std::vector<double> moved_frames_submit_ms;
    uint64_t pace_misses = 0;

    // 弱卡消費者的產出（只有 consumer 執行緒會寫，join 之後才讀）
    struct consumer_out {
      std::vector<double> fence_ms, copy_ms, enc_ms, e2e_ms, convert_ms;
      counters hdr;
      uint64_t dropped = 0;
      uint64_t consumed = 0;
      std::string error;
    } cons;

    std::atomic<int> frames_done {-1};
    std::atomic<bool> hard_stop {false};

    if (opt.mode != "strong") {
      path.set_abort_flag(&hard_stop);
      path.start_watchers();
    }

    const double frame_period_ms = 1000.0 / static_cast<double>(opt.fps);

    auto now_ms = [&]() {
      return probe::qpc_ms(probe::qpc_now() - t0);
    };

    auto pace_until = [&](double target_ms) {
      for (;;) {
        const double d = target_ms - now_ms();
        if (d <= 0) {
          return;
        }
        if (d > 2.0) {
          Sleep(static_cast<DWORD>(d - 1.5));
        }
        else {
          SwitchToThread();
        }
      }
    };

    // 弱卡端獨立執行緒：只取最新完成的一格、複製成 NVENC 材質、編 HEVC。
    // 這樣生產端（強卡）的節拍才不會被弱卡編碼時間串行化。
    auto consumer_body = [&]() {
      uint64_t last = 0;
      // §REVIEW-1215 R088：第一幀不一定是 newest == 1（消費執行緒可能晚於前兩幀才排到），改用旗標保證第一次送編碼必要求 IDR
      bool first_submit = true;
      std::vector<uint8_t> bitstream;
      const uint64_t deadline = probe::qpc_now() + probe::qpc_freq() * 120ull;
      try {
        for (;;) {
          if (hard_stop.load(std::memory_order_relaxed)) {
            break;
          }
          const uint64_t avail = path.completed();
          if (avail > last) {
            const uint64_t newest = avail;
            cons.dropped += newest - last - 1ull;
            last = newest;

            probe::slot_header hdr {};
            bool ok = false;
            double copy_done_ms = 0;
            path.consume(newest, hdr, ok, copy_done_ms);
            path.release(newest);
            ++cons.consumed;

            ++cons.hdr.checks;
            bool hdr_ok = ok;
            if (hdr.magic != probe::kSlotMagic) {
              ++cons.hdr.magic_errors;
              hdr_ok = false;
            }
            if (hdr.frame_index != static_cast<uint32_t>(newest - 1ull) || hdr.frame_index64 != newest - 1ull) {
              ++cons.hdr.frame_errors;
              hdr_ok = false;
            }
            if (hdr.width != static_cast<uint32_t>(res.width) || hdr.height != static_cast<uint32_t>(res.height) ||
                hdr.format != 0u) {
              ++cons.hdr.geometry_errors;
              hdr_ok = false;
            }
            if (hdr.row_pitch != res.row_pitch) {
              ++cons.hdr.pitch_errors;
              hdr_ok = false;
            }
            if (hdr.header_crc != probe::header_crc(hdr)) {
              ++cons.hdr.crc_errors;
              hdr_ok = false;
            }
            if (!hdr_ok) {
              ++cons.hdr.errors;
            }

            const double fence_ms = path.xfer_done_ms(newest);
            const bool counted = newest - 1ull >= static_cast<uint64_t>(opt.warmup);
            if (counted) {
              cons.copy_ms.push_back(copy_done_ms - fence_ms);
            }
            double convert_ms = 0;
            if (enc_nv12) {
              const double t_conv_start = now_ms();
              weak_conv.convert(path.nvenc_texture());
              convert_ms = now_ms() - t_conv_start;
            }
            if (has_weak_enc) {
              const double t_enc_start = now_ms();
              enc_right.submit(newest - 1ull, first_submit);
              first_submit = false;
              bool idr = false;
              const size_t bytes = enc_right.wait_and_lock(bitstream, idr);
              const double t_enc_done = now_ms();
              if (counted) {
                cons.convert_ms.push_back(convert_ms);
                cons.enc_ms.push_back(t_enc_done - t_enc_start);
                cons.fence_ms.push_back(t_enc_done - fence_ms);
                // §REVIEW-1215 R088：已知 stage_watch_.ms 由另一 watcher 執行緒無鎖寫入，video_path 未提供 stage 完成同步點；
                // 根因修法在範圍外的 video_path.cpp／video_path.h（跨批），這裡先濾掉 watcher 未寫入的 0.0 避免假大值
                const double stage_done = path.stage_done_ms(newest);
                if (stage_done > 0.0) {
                  cons.e2e_ms.push_back(t_enc_done - stage_done);
                }
              }
              if (bytes == 0) {
                throw probe::probe_error("weak NVENC produced an empty frame", E_FAIL);
              }
            }
            else if (counted) {
              cons.convert_ms.push_back(convert_ms);
              // §REVIEW-1215 R088：同上（跨批，根因在 video_path），濾掉尚未寫入的 0.0
              const double stage_done = path.stage_done_ms(newest);
              if (stage_done > 0.0) {
                cons.e2e_ms.push_back(now_ms() - stage_done);
              }
            }
            continue;
          }

          const int done = frames_done.load(std::memory_order_acquire);
          if (done >= 0 && last >= static_cast<uint64_t>(done)) {
            break;
          }
          if (probe::qpc_now() > deadline) {
            break;
          }
          SwitchToThread();
        }
      }
      catch (const std::exception &e) {
        cons.error = e.what();
        hard_stop.store(true);
      }
    };

    std::thread consumer_th;
    if (opt.mode != "strong") {
      consumer_th = std::thread(consumer_body);
    }

    int frames_run = 0;
    bool truncated = false;
    // §REVIEW-1215 R088：t0 在所有初始化之前，節拍／max_seconds／pace_misses 要改以迴圈起點為基準，
    // 否則初始化耗時會讓開場數十幀無節制連送；量測時間戳仍用 t0 以與 video_path 一致
    const double t_loop_start = now_ms();
    std::vector<uint8_t> bitstream;

    try {
      for (int f = 0; f < frames; ++f) {
        if (now_ms() - t_loop_start > opt.max_seconds * 1000.0) {
          truncated = true;
          break;
        }
        pace_until(t_loop_start + static_cast<double>(f) * frame_period_ms);

        const double t_src_submit = now_ms();
        src_a.render(static_cast<uint64_t>(f));
        if (opt.mode != "strong" && enc_nv12 && has_strong_enc) {
          // 左眼在強卡上編 NV12：同一份內容另外畫進 NV12 材質
          src_nv12.render(static_cast<uint64_t>(f));
        }

        if (opt.mode == "strong") {
          src_b.render(static_cast<uint64_t>(f));
          enc_left.submit(static_cast<uint64_t>(f), f == 0);
          enc_right.submit(static_cast<uint64_t>(f), f == 0);
          const double t_sub = now_ms();

          bool idr = false;
          size_t bytes = enc_left.wait_and_lock(bitstream, idr);
          const double t_l = now_ms();
          bytes = enc_right.wait_and_lock(bitstream, idr);
          const double t_r = now_ms();
          if (f >= opt.warmup) {
            strong_enc_ms.push_back(t_l - t_sub);
            other_enc_ms.push_back(t_r - t_sub);
          }
          (void) bytes;
        }
        else {
          path.ensure_slot(static_cast<uint32_t>(f));
          uint64_t submit_qpc = 0;
          path.submit(src_a, static_cast<uint32_t>(f), submit_qpc);
          const double submit_ms = probe::qpc_ms(submit_qpc - t0);
          if (f >= opt.warmup) {
            moved_frames_submit_ms.push_back(submit_ms);
            strong_submit_ms.push_back(submit_ms - t_src_submit);
          }

          if (has_strong_enc) {
            enc_left.submit(static_cast<uint64_t>(f), f == 0);
            const double t_left_submit = now_ms();
            bool idr = false;
            const size_t bytes = enc_left.wait_and_lock(bitstream, idr);
            const double t_done = now_ms();
            if (f >= opt.warmup && bytes > 0) {
              strong_enc_ms.push_back(t_done - t_left_submit);
            }
          }
        }
        ++frames_run;

        // 落後排程就記一次（不是錯誤，只說明 pacing 跟不上）
        if (now_ms() - t_loop_start > static_cast<double>(f + 1) * frame_period_ms + 2.0) {
          ++pace_misses;
        }
      }
    }
    catch (...) {
      hard_stop.store(true);
      frames_done.store(frames_run, std::memory_order_release);
      if (consumer_th.joinable()) {
        consumer_th.join();
      }
      // §REVIEW-1215 R088：生產端被 abort 中斷時，消費端記錄的原始錯誤才是有用的診斷；優先以 cons.error 拋出
      if (!cons.error.empty()) {
        throw probe::probe_error("weak consumer failed: " + cons.error, E_FAIL);
      }
      throw;
    }

    frames_done.store(frames_run, std::memory_order_release);
    if (consumer_th.joinable()) {
      consumer_th.join();
    }
    if (!cons.error.empty()) {
      throw probe::probe_error("weak consumer failed: " + cons.error, E_FAIL);
    }

    if (opt.mode != "strong") {
      // timestamp query 的 readback 在 finish() 之後就 unmap 了，先取
      res.move_gpu = probe::compute_stats(path.gpu_copy_ms());
      res.dma_waits = path.dma_waits();
      res.consumer_waits = path.consumer_waits();
      path.finish();
      // §REVIEW-1215 R088：finish() 會 join fence watcher，xfer_watch_.ms 的彙整要挪到這之後才讀，
      // 避免和仍在寫入的 watcher 並行；watcher 未及寫入的項目仍由 done_ms > sub 濾掉
      for (size_t i = 0; i < moved_frames_submit_ms.size(); ++i) {
        const double done_ms = path.xfer_done_ms(static_cast<uint64_t>(i) + 1ull + static_cast<uint64_t>(opt.warmup));
        const double sub = moved_frames_submit_ms[i];
        if (done_ms > sub) {
          move_ms.push_back(done_ms - sub);
        }
      }
    }

    res.hdr = cons.hdr;
    res.frames_run = frames_run;
    res.frames_consumed = static_cast<int>(cons.consumed);
    res.dropped = cons.dropped;
    res.truncated = truncated;
    res.pace_misses = pace_misses;
    res.wall_seconds = (now_ms() - t_loop_start) / 1000.0;
    res.achieved_fps = res.wall_seconds > 0 ? static_cast<double>(frames_run) / res.wall_seconds : 0.0;

    if (has_strong_enc) {
      enc_left.destroy();
    }
    if (has_weak_enc) {
      enc_right.destroy();
    }

    res.move = probe::compute_stats(move_ms);
    res.weak_fence_to_out = probe::compute_stats(cons.fence_ms);
    res.weak_copy = probe::compute_stats(cons.copy_ms);
    res.weak_enc = probe::compute_stats(cons.enc_ms);
    res.weak_convert = probe::compute_stats(cons.convert_ms);
    res.strong_enc = probe::compute_stats(strong_enc_ms);
    res.strong_enc_other = probe::compute_stats(other_enc_ms);
    res.e2e = probe::compute_stats(cons.e2e_ms);
    res.strong_submit = probe::compute_stats(strong_submit_ms);

    write_json(res, opt.out);

    const auto &m = res.move;
    const auto &we = res.weak_enc;
    const auto &se = res.strong_enc;
    const auto &e2 = res.e2e;
    char line[512];
    std::snprintf(line, sizeof(line),
                  "[M1] mode=%s fmt=%s fps=%d frames=%d/%d consumed=%d drop=%llu | move p50=%.2f p95=%.2f p99=%.2f | "
                  "weak_enc p50=%.2f p95=%.2f | strong_enc p50=%.2f p95=%.2f | e2e p95=%.2f | hdr_err=%llu",
                  opt.mode.c_str(), opt.format.c_str(), opt.fps, frames_run, frames,
                  res.frames_consumed, static_cast<unsigned long long>(res.dropped),
                  m.p50, m.p95, m.p99, we.p50, we.p95, se.p50, se.p95, e2.p95,
                  static_cast<unsigned long long>(res.hdr.errors));
    std::printf("%s\n", line);
    return 0;
  }
  catch (const probe::probe_error &e) {
    res.error = e.what();
    std::fprintf(stderr, "[enc_probe] ERROR: %s\n", e.what());
    write_json(res, opt.out);
    return 2;
  }
  catch (const std::exception &e) {
    res.error = e.what();
    std::fprintf(stderr, "[enc_probe] ERROR: %s\n", e.what());
    write_json(res, opt.out);
    return 3;
  }
}
