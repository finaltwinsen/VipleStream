/**
 * @file tests/linux_vr/it_main.cpp
 * @brief GPU 1：viple_synth --mode single → 擷取環 → NVENC HEVC 約 10 秒，再用 ffprobe／ffmpeg 檢查。
 *
 * 不走 gtest。build.sh 用 timeout 28 包住，避免超過 30 秒的 GPU 預算。
 * 只用我們 fork 出來的 synth PID，不用 pkill。
 */
#include "src/platform/linux/nvenc_cuda.h"
#include "src/platform/linux/vr_linux_capture.h"

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <csignal>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <numeric>
#include <spawn.h>
#include <sstream>
#include <string>
#include <sys/stat.h>
#include <sys/wait.h>
#include <thread>
#include <unistd.h>
#include <vector>

extern char **environ;

namespace {

  using clock_type = std::chrono::steady_clock;

  // 外部程式路徑。命令列蓋過 CMake cache（VIPLE_SYNTH、VIPLE_XR_RUNTIME_A、VIPLE_XR_RUNTIME_B）。預設空。
#ifndef VIPLE_SYNTH_DEFAULT
  #define VIPLE_SYNTH_DEFAULT ""
#endif
#ifndef VIPLE_XR_RUNTIME_A_DEFAULT
  #define VIPLE_XR_RUNTIME_A_DEFAULT ""
#endif
#ifndef VIPLE_XR_RUNTIME_B_DEFAULT
  #define VIPLE_XR_RUNTIME_B_DEFAULT ""
#endif

  struct ExternalPaths {
    std::string synth = VIPLE_SYNTH_DEFAULT;
    std::string runtime_a = VIPLE_XR_RUNTIME_A_DEFAULT;
    std::string runtime_b = VIPLE_XR_RUNTIME_B_DEFAULT;
  };

  enum class ParseStatus { Ok, Error, Help };

  void print_how_to_set_paths() {
    std::cout
      << "指定方式（三個都要有值才會跑整合測試）：\n"
      << "  命令列：viple_vr_linux_it --synth <viple_synth> --runtime-a <viple_openxr.json> --runtime-b <viple_openxr.json>\n"
      << "  CMake cache：-DVIPLE_SYNTH=<viple_synth> -DVIPLE_XR_RUNTIME_A=<viple_openxr.json> -DVIPLE_XR_RUNTIME_B=<viple_openxr.json>\n"
      << "  build.sh 環境變數：VIPLE_SYNTH、VIPLE_XR_RUNTIME_A、VIPLE_XR_RUNTIME_B\n";
  }

  ParseStatus parse_paths(int argc, char **argv, ExternalPaths &paths) {
    for (int i = 1; i < argc; ++i) {
      const std::string arg = argv[i];
      auto take = [&](const char *flag) -> const char * {
        if (i + 1 >= argc || argv[i + 1] == nullptr || argv[i + 1][0] == '\0') {
          std::cerr << flag << " 缺少路徑\n";
          return nullptr;
        }
        return argv[++i];
      };
      if (arg == "--synth") {
        const char *value = take("--synth");
        if (value == nullptr) {
          return ParseStatus::Error;
        }
        paths.synth = value;
      } else if (arg == "--runtime-a") {
        const char *value = take("--runtime-a");
        if (value == nullptr) {
          return ParseStatus::Error;
        }
        paths.runtime_a = value;
      } else if (arg == "--runtime-b") {
        const char *value = take("--runtime-b");
        if (value == nullptr) {
          return ParseStatus::Error;
        }
        paths.runtime_b = value;
      } else if (arg == "--help" || arg == "-h") {
        print_how_to_set_paths();
        return ParseStatus::Help;
      } else {
        std::cerr << "不認得的參數：" << arg << "\n";
        print_how_to_set_paths();
        return ParseStatus::Error;
      }
    }
    return ParseStatus::Ok;
  }

  bool paths_ready(const ExternalPaths &paths) {
    return !paths.synth.empty() && !paths.runtime_a.empty() && !paths.runtime_b.empty();
  }

  // timeout(1) 只殺本行程。解構子不會跑，所以在 handler 裡用記下的 PID 收掉 synth。
  volatile sig_atomic_t synth_pid = -1;

  void on_term(int) {
    pid_t pid = static_cast<pid_t>(synth_pid);
    if (pid > 0) {
      ::kill(pid, SIGKILL);
    }
    _exit(1);
  }

  struct Child {
    pid_t pid = -1;

    ~Child() {
      stop();
    }

    void stop() {
      if (pid <= 0) {
        return;
      }
      synth_pid = -1;
      ::kill(pid, SIGTERM);
      for (int i = 0; i < 50; ++i) {
        int status = 0;
        pid_t got = ::waitpid(pid, &status, WNOHANG);
        if (got == pid || (got < 0 && errno == ECHILD)) {
          pid = -1;
          return;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
      }
      ::kill(pid, SIGKILL);
      int status = 0;
      ::waitpid(pid, &status, 0);
      pid = -1;
    }
  };

  bool write_file(const std::string &path, const std::string &body) {
    std::ofstream out(path);
    if (!out) {
      return false;
    }
    out << body;
    return static_cast<bool>(out);
  }

  std::string read_file(const std::string &path) {
    std::ifstream in(path);
    std::ostringstream buffer;
    buffer << in.rdbuf();
    return buffer.str();
  }

  struct Env {
    std::vector<std::string> store;
    std::vector<char *> ptrs;

    explicit Env(char **src) {
      for (char **it = src; it != nullptr && *it != nullptr; ++it) {
        store.emplace_back(*it);
      }
    }

    void set(const std::string &key, const std::string &value) {
      const std::string prefix = key + "=";
      for (std::string &item : store) {
        if (item.compare(0, prefix.size(), prefix) == 0) {
          item = prefix + value;
          return;
        }
      }
      store.push_back(prefix + value);
    }

    char **data() {
      ptrs.clear();
      for (std::string &item : store) {
        ptrs.push_back(item.data());
      }
      ptrs.push_back(nullptr);
      return ptrs.data();
    }
  };

  bool spawn_synth(Child &child, Env &env, const std::string &synth, const std::string &out_dir, const std::string &log_path) {
    int log_fd = ::open(log_path.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (log_fd < 0) {
      return false;
    }
    posix_spawn_file_actions_t actions;
    posix_spawn_file_actions_init(&actions);
    posix_spawn_file_actions_adddup2(&actions, log_fd, STDOUT_FILENO);
    posix_spawn_file_actions_adddup2(&actions, log_fd, STDERR_FILENO);
    posix_spawn_file_actions_addclose(&actions, log_fd);
    const char *argv[] = {synth.c_str(), "--mode", "single", "--out", out_dir.c_str(), "--seconds", "16", "--warmup", "0", "--load", "0", nullptr};
    pid_t pid = -1;
    int rc = ::posix_spawn(&pid, synth.c_str(), &actions, nullptr, const_cast<char **>(argv), env.data());
    posix_spawn_file_actions_destroy(&actions);
    ::close(log_fd);
    if (rc != 0) {
      return false;
    }
    child.pid = pid;
    synth_pid = pid;
    std::cout << "[VIPLE-VR-LINUX] synth pid=" << pid << "\n";
    return true;
  }

  struct CmdOut {
    int code = -1;
    std::string out;
    std::string err;
  };

  CmdOut run_cmd(const std::vector<std::string> &args) {
    CmdOut result;
    int out_pipe[2] = {-1, -1};
    int err_pipe[2] = {-1, -1};
    if (::pipe(out_pipe) != 0 || ::pipe(err_pipe) != 0) {
      return result;
    }
    posix_spawn_file_actions_t actions;
    posix_spawn_file_actions_init(&actions);
    posix_spawn_file_actions_adddup2(&actions, out_pipe[1], STDOUT_FILENO);
    posix_spawn_file_actions_adddup2(&actions, err_pipe[1], STDERR_FILENO);
    posix_spawn_file_actions_addclose(&actions, out_pipe[0]);
    posix_spawn_file_actions_addclose(&actions, err_pipe[0]);
    std::vector<char *> argv;
    for (const std::string &arg : args) {
      argv.push_back(const_cast<char *>(arg.c_str()));
    }
    argv.push_back(nullptr);
    pid_t pid = -1;
    int rc = ::posix_spawnp(&pid, argv[0], &actions, nullptr, argv.data(), environ);
    posix_spawn_file_actions_destroy(&actions);
    ::close(out_pipe[1]);
    ::close(err_pipe[1]);
    if (rc != 0) {
      ::close(out_pipe[0]);
      ::close(err_pipe[0]);
      result.err = "posix_spawnp failed";
      return result;
    }
    std::thread err_reader([&]() {
      char buf[2048];
      while (true) {
        ssize_t n = ::read(err_pipe[0], buf, sizeof(buf));
        if (n <= 0) {
          break;
        }
        result.err.append(buf, static_cast<size_t>(n));
      }
    });
    char buf[4096];
    while (true) {
      ssize_t n = ::read(out_pipe[0], buf, sizeof(buf));
      if (n <= 0) {
        break;
      }
      result.out.append(buf, static_cast<size_t>(n));
    }
    err_reader.join();
    ::close(out_pipe[0]);
    ::close(err_pipe[0]);
    int status = 0;
    ::waitpid(pid, &status, 0);
    result.code = WIFEXITED(status) ? WEXITSTATUS(status) : -1;
    return result;
  }

  double percentile(std::vector<double> values, double p) {
    if (values.empty()) {
      return 0;
    }
    std::sort(values.begin(), values.end());
    size_t index = static_cast<size_t>(p * static_cast<double>(values.size() - 1) + 0.5);
    if (index >= values.size()) {
      index = values.size() - 1;
    }
    return values[index];
  }

  bool recovery_sei(const std::vector<uint8_t> &data) {
    for (size_t i = 0; i + 6 < data.size(); ++i) {
      size_t nal = 0;
      if (data[i] == 0 && data[i + 1] == 0 && data[i + 2] == 1) {
        nal = i + 3;
      } else if (data[i] == 0 && data[i + 1] == 0 && data[i + 2] == 0 && data[i + 3] == 1) {
        nal = i + 4;
      } else {
        continue;
      }
      if (nal + 3 >= data.size()) {
        continue;
      }
      int nal_type = (data[nal] >> 1) & 0x3f;
      if (nal_type != 39 && nal_type != 40) {
        continue;
      }
      size_t cursor = nal + 2;
      int payload_type = 0;
      while (cursor < data.size() && data[cursor] == 0xff) {
        payload_type += 255;
        ++cursor;
      }
      if (cursor >= data.size()) {
        continue;
      }
      payload_type += data[cursor];
      if (payload_type == 6) {
        return true;
      }
    }
    return false;
  }

  bool release_slot(platf::linux_vr::CaptureServer &server, uint32_t epoch, uint32_t slot) {
    for (int attempt = 0; attempt < 5; ++attempt) {
      if (server.release(epoch, slot)) {
        return true;
      }
      std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    return false;
  }

}  // namespace

int main(int argc, char **argv) {
  using namespace platf::linux_vr;
  ExternalPaths paths;
  const ParseStatus parsed = parse_paths(argc, argv, paths);
  if (parsed == ParseStatus::Help) {
    return 0;
  }
  if (parsed != ParseStatus::Ok) {
    return 2;
  }
  if (!paths_ready(paths)) {
    std::cout << "跳過整合測試：外部程式路徑是空的。\n";
    print_how_to_set_paths();
    return 0;
  }
#ifndef VIPLE_VR_PTX_DEFAULT
  std::cerr << "VIPLE_VR_PTX_DEFAULT 沒有定義\n";
  return 1;
#else
  const std::string ptx = VIPLE_VR_PTX_DEFAULT;
#endif
  std::cout << std::unitbuf;
  std::cerr << std::unitbuf;
  std::signal(SIGTERM, on_term);
  std::signal(SIGINT, on_term);
  if (::access(paths.synth.c_str(), X_OK) != 0) {
    std::cerr << "找不到 " << paths.synth << "\n";
    return 1;
  }

  std::string xdg = (std::filesystem::temp_directory_path() / "b6-vr-XXXXXX").string();
  if (::mkdtemp(xdg.data()) == nullptr) {
    std::cerr << "mkdtemp 失敗\n";
    return 1;
  }
  const std::string hevc_dir = (std::filesystem::temp_directory_path() / ("b6-linux-vr-it-" + std::to_string(::getpid()))).string();
  if (::mkdir(hevc_dir.c_str(), 0700) != 0 && errno != EEXIST) {
    std::cerr << "建立暫存目錄失敗\n";
    return 1;
  }
  const std::string hevc_path = hevc_dir + "/capture.hevc";
  const std::string synth_log = hevc_dir + "/synth.log";
  ::setenv("XDG_RUNTIME_DIR", xdg.c_str(), 1);

  CaptureServer server;
  CaptureServer::Options options;
  if (!server.start(options)) {
    std::cerr << "擷取環起不來：" << server.last_error() << "\n";
    return 1;
  }
  std::cout << "[VIPLE-VR-LINUX] listening " << server.socket_path() << "\n";

  std::string runtime = paths.runtime_a;
  int gpu_index = 1;
  bool gpu_flipped = false;
  bool runtime_flipped = false;
  CaptureServer::Event ring;
  bool got_ring = false;
  int cuda_ordinal = -1;
  char cuda_name[128] = {};
  Child synth;

  for (int attempt = 0; attempt < 3 && !got_ring; ++attempt) {
    const std::string conf = xdg + "/viple-vr/runtime.conf";
    std::ostringstream body;
    body << "width = 1920\nheight = 1920\nhz = 90\ngpu_index = " << gpu_index << "\n";
    if (!write_file(conf, body.str())) {
      std::cerr << "寫不到 runtime.conf\n";
      return 1;
    }
    Env env(environ);
    env.set("XDG_RUNTIME_DIR", xdg);
    env.set("XR_RUNTIME_JSON", runtime);
    env.set("DISABLE_VK_LAYER_VALVE_steam_overlay_1", "1");
    env.set("DISABLE_VK_LAYER_VALVE_steam_fossilize_1", "1");
    synth.stop();
    if (!spawn_synth(synth, env, paths.synth, hevc_dir, synth_log)) {
      std::cerr << "spawn synth 失敗\n";
      return 1;
    }
    const auto deadline = clock_type::now() + std::chrono::seconds(5);
    while (clock_type::now() < deadline) {
      CaptureServer::Event event;
      if (!server.wait_event(event, std::chrono::milliseconds(200))) {
        continue;
      }
      if (event.kind != CaptureServer::Kind::Ring) {
        close_ring_fds(event);
        continue;
      }
      std::string uuid_error;
      cuda_ordinal = NvencCuda::find_device_by_uuid(event.ring.msg.device_uuid, cuda_name, sizeof(cuda_name), &uuid_error);
      std::cout << "[VIPLE-VR-LINUX] ring " << event.ring.msg.width << "x" << event.ring.msg.height
                << " gpu_index=" << gpu_index
                << " cuda=" << cuda_ordinal
                << " name=" << cuda_name
                << " runtime=" << runtime << "\n";
      if (cuda_ordinal == 1) {
        ring = std::move(event);
        got_ring = true;
        break;
      }
      close_ring_fds(event);
      std::cout << "[VIPLE-VR-LINUX] UUID 對到 CUDA " << cuda_ordinal << "，不是 1，換 gpu_index\n";
      break;
    }
    if (got_ring) {
      break;
    }
    synth.stop();
    CaptureServer::Event junk;
    while (server.wait_event(junk, std::chrono::milliseconds(200))) {
      close_ring_fds(junk);
      if (junk.kind == CaptureServer::Kind::Disconnected) {
        break;
      }
    }
    if (cuda_ordinal >= 0 && cuda_ordinal != 1 && !gpu_flipped) {
      gpu_index = gpu_index == 1 ? 0 : 1;
      gpu_flipped = true;
      continue;
    }
    if (!runtime_flipped) {
      runtime = paths.runtime_b;
      runtime_flipped = true;
      gpu_index = 1;
      gpu_flipped = false;
      cuda_ordinal = -1;
      continue;
    }
    break;
  }

  if (!got_ring) {
    std::cerr << "6 秒內沒有對上 CUDA 1 的擷取環\n"
              << read_file(synth_log) << "\n";
    synth.stop();
    return 1;
  }

  EncoderRequest request;
  request.cuda_device = 1;
  request.width = ring.ring.msg.width;
  request.height = ring.ring.msg.height;
  request.fps = 90;
  request.bitrate_kbps = 30000;
  request.vr_intra_refresh = true;
  request.intra_refresh_cnt = 8;
  request.pixel = PixelInput::Nv12;
  request.source_bgr = ring.ring.bgr;

  NvencCuda encoder;
  if (!encoder.open(request, ptx)) {
    std::cerr << "NVENC 開不起來：" << encoder.last_error() << "\n";
    close_ring_fds(ring);
    synth.stop();
    return 1;
  }
  if (!encoder.import_ring(ring.fds, ring.ring.msg.alloc_size, ring.ring.msg.width, ring.ring.msg.height)) {
    std::cerr << "匯入擷取環失敗：" << encoder.last_error() << "\n";
    synth.stop();
    return 1;
  }

  std::vector<uint8_t> annexb;
  std::vector<double> times;
  std::vector<uint32_t> types;
  std::vector<std::vector<uint8_t>> refresh_bytes;
  int refresh_at = -1;
  bool refresh_sent = false;
  int release_fail = 0;
  uint32_t epoch = ring.ring.msg.epoch;
  std::string smi;
  auto encode_begin = clock_type::now();
  bool started = false;
  const auto wall_limit = clock_type::now() + std::chrono::seconds(13);

  while (clock_type::now() < wall_limit) {
    if (started && clock_type::now() - encode_begin >= std::chrono::seconds(10)) {
      break;
    }
    CaptureServer::Event event;
    if (!server.wait_event(event, std::chrono::milliseconds(200))) {
      continue;
    }
    if (event.kind == CaptureServer::Kind::Disconnected) {
      std::cerr << "編碼中來源斷線\n";
      break;
    }
    if (event.kind != CaptureServer::Kind::Frame) {
      close_ring_fds(event);
      continue;
    }
    if (!started) {
      encode_begin = clock_type::now();
      started = true;
    }
    const auto elapsed = clock_type::now() - encode_begin;
    ConvertResult converted = encoder.convert_slot(static_cast<int>(event.frame.slot));
    if (!converted.ok) {
      std::cerr << "轉換失敗：" << converted.error << "\n";
      break;
    }
    if (!release_slot(server, epoch, event.frame.slot)) {
      ++release_fail;
    }
    const bool idr = times.empty();
    uint32_t intra = 0;
    if (!refresh_sent && !idr && elapsed >= std::chrono::seconds(5)) {
      intra = 8;
      refresh_sent = true;
      refresh_at = static_cast<int>(times.size());
    }
    EncodedFrame encoded = encoder.encode_copied(times.size(), idr, intra);
    if (!encoded.ok || encoded.bitstream.empty()) {
      std::cerr << "編碼失敗：" << encoded.error << "\n";
      break;
    }
    if (refresh_sent && refresh_at == static_cast<int>(times.size())) {
      refresh_bytes.push_back(encoded.bitstream);
    }
    annexb.insert(annexb.end(), encoded.bitstream.begin(), encoded.bitstream.end());
    times.push_back(converted.convert_ms + encoded.process_ms);
    types.push_back(encoded.picture_type);
    if (times.size() == 30) {
      CmdOut sample = run_cmd({"nvidia-smi", "--query-gpu=index,utilization.gpu,utilization.encoder,memory.used", "--format=csv,noheader"});
      smi = sample.out;
    }
  }

  const double span_s = started ? std::chrono::duration<double>(clock_type::now() - encode_begin).count() : 0;
  std::cout << "[VIPLE-VR-LINUX] encode loop done frames=" << times.size() << " span_s=" << span_s << "\n";
  // 先把位元流寫出去。接著在 synth 還活著時關掉 CUDA，避免對方行程先死、匯入的 Vulkan 記憶體被抽走，cuCtxDestroy 卡住。
  {
    std::ofstream hevc(hevc_path, std::ios::binary);
    hevc.write(reinterpret_cast<const char *>(annexb.data()), static_cast<std::streamsize>(annexb.size()));
  }
  std::cout << "[VIPLE-VR-LINUX] wrote " << hevc_path << " bytes=" << annexb.size() << "\n";
  encoder.close();
  std::cout << "[VIPLE-VR-LINUX] encoder closed\n";
  synth.stop();
  server.stop();

  int idr_count = 0;
  int idr_at = -1;
  for (size_t i = 0; i < types.size(); ++i) {
    if (types[i] == kPicTypeIdr) {
      ++idr_count;
      if (idr_at < 0) {
        idr_at = static_cast<int>(i);
      }
    }
  }
  uint32_t refresh_type = refresh_at >= 0 && refresh_at < static_cast<int>(types.size()) ? types[static_cast<size_t>(refresh_at)] : 0;
  bool refresh_sei = false;
  for (const std::vector<uint8_t> &blob : refresh_bytes) {
    refresh_sei = refresh_sei || recovery_sei(blob);
  }

  // ffprobe／ffmpeg 放在 build.sh、GPU 行程結束之後跑，避免軟解 4K 把 30 秒的 GPU 預算吃掉。
  const double avg = times.empty() ? 0 : std::accumulate(times.begin(), times.end(), 0.0) / static_cast<double>(times.size());
  const double p99 = percentile(times, 0.99);
  const bool idr_ok = idr_count == 1 && idr_at == 0;
  const bool refresh_ok = refresh_sent && (refresh_type == kPicTypeIntraRefresh || refresh_sei);
  const bool time_ok = times.size() >= 200 && span_s >= 9.0;
  const bool pass = idr_ok && refresh_ok && time_ok && cuda_ordinal == 1;

  std::cout << "RESULT frames=" << times.size()
            << " width=" << request.width
            << " height=" << request.height
            << " idr=" << idr_count
            << " idr_at=" << idr_at
            << " intra_refresh=" << (refresh_sent ? 1 : 0)
            << " intra_type=" << refresh_type
            << " intra_sei=" << (refresh_sei ? 1 : 0)
            << " avg_ms=" << avg
            << " p99_ms=" << p99
            << " span_s=" << span_s
            << " cuda_device=" << cuda_ordinal
            << " cuda_name=" << cuda_name
            << " gpu_index=" << gpu_index
            << " release_fail=" << release_fail
            << " hevc=" << hevc_path
            << "\n";
  if (!smi.empty()) {
    std::cout << "NVIDIA_SMI " << smi;
  }
  if (!pass) {
    std::cout << "SYNTH_LOG\n"
              << read_file(synth_log) << "\n";
    return 1;
  }
  if (refresh_type != kPicTypeIntraRefresh) {
    std::cout << "NOTE intra refresh pictureType 不是 6，bitstream 有 recovery point SEI\n";
  }
  return 0;
}
