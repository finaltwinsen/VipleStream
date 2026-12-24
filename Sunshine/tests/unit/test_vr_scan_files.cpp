/**
 * @file tests/unit/test_vr_scan_files.cpp
 * @brief §VR-SCAN-BACKGROUND：串流介面掃描與 scan_game 加速前後結果一致（假 PE／假檔案、區塊邊界、提前停止、取消）。
 */
#include <gtest/gtest.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <string>
#include <vector>

#include <src/vr/vr_scan_files.h>

namespace fs = std::filesystem;
namespace vc = vr::compat;

namespace {
  std::string read_all_old(const fs::path &p) {
    std::ifstream f(p, std::ios::binary);
    if (!f) {
      return {};
    }
    std::stringstream ss;
    ss << f.rdbuf();
    return ss.str();
  }

  /// 改動前的 scan_game 參考實作（整檔讀入、沒有提前停止、沒有串流重疊）
  vc::iface_verdict_t legacy_scan_game(const fs::path &install_dir, const fs::path &shim_binary, std::string *files) {
    constexpr int kMaxDepth = 6;
    constexpr int kMaxFiles = 32;
    constexpr size_t kFileCap = 128u << 20;
    constexpr uint64_t kTotalCap = 512ull << 20;
    constexpr int kMaxEntries = 50000;
    vc::iface_map_t shim;
    {
      std::ifstream f(shim_binary, std::ios::binary);
      if (f) {
        std::stringstream ss;
        ss << f.rdbuf();
        vc::extract_ifaces(ss.str(), shim);
      }
    }
    vc::iface_map_t game;
    if (install_dir.empty()) {
      return {"unknown", "game install folder unknown"};
    }
    std::error_code ec;
    int entries = 0;
    int read = 0;
    uint64_t total = 0;
    std::string list;
    for (fs::recursive_directory_iterator it(install_dir, fs::directory_options::skip_permission_denied, ec), end; !ec && it != end; it.increment(ec)) {
      if (++entries > kMaxEntries || read >= kMaxFiles || total >= kTotalCap) {
        break;
      }
      if (it.depth() > kMaxDepth) {
        it.disable_recursion_pending();
        continue;
      }
      std::error_code sec;
      if (!it->is_regular_file(sec) || sec || it->is_symlink(sec)) {
        continue;
      }
      std::string rel = vc::scan_path_str(it->path().lexically_relative(install_dir));
      if (rel.empty()) {
        continue;
      }
      for (auto &c : rel) {
        c = c == '\\' ? '/' : static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
      }
      if (!vc::scan_candidate(rel, it.depth())) {
        continue;
      }
      const uint64_t size = it->file_size(sec);
      if (sec || size > kFileCap || total + size > kTotalCap) {
        continue;
      }
      std::string bytes = read_all_old(it->path());
      ++read;
      total += bytes.size();
      vc::extract_ifaces(bytes, game);
      list += list.empty() ? "" : ", ";
      list += rel;
    }
    if (files) {
      *files = list.empty() ? std::string("none") : list;
    }
    return vc::compare_ifaces(game, shim);
  }

  std::string u16(std::string_view s) {
    std::string out;
    for (const char c : s) {
      out.push_back(c);
      out.push_back('\0');
    }
    return out;
  }

  struct temp_dir_t {
    fs::path dir;
    temp_dir_t() {
      static int seq = 0;
      dir = fs::temp_directory_path() / ("viple_scan_files_" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()) + "_" +
                                         std::to_string(++seq));
      fs::create_directories(dir);
    }
    ~temp_dir_t() {
      std::error_code ec;
      fs::remove_all(dir, ec);
    }
  };

  void write_bytes(const fs::path &p, const std::string &bytes) {
    fs::create_directories(p.parent_path());
    std::ofstream f(p, std::ios::binary | std::ios::trunc);
    f.write(bytes.data(), static_cast<std::streamsize>(bytes.size()));
  }

  vc::iface_map_t stream_extract(const std::string &text, size_t chunk) {
    vc::iface_map_t m;
    std::string carry;
    const std::string_view view(text);
    for (size_t off = 0; off < view.size(); off += chunk) {
      vc::scan_ifaces_chunk(carry, view.substr(off, std::min(chunk, view.size() - off)), m, false);
    }
    vc::extract_ifaces_finish(carry, m);
    return m;
  }

  void expect_same_as_legacy(const fs::path &install, const fs::path &shim, vc::scan_stats_t *stats_out = nullptr) {
    std::string old_files;
    const vc::iface_verdict_t oldv = legacy_scan_game(install, shim, &old_files);
    std::string new_files;
    std::string shim_text = read_all_old(shim);
    vc::iface_map_t shim_map;
    vc::extract_ifaces(shim_text, shim_map);
    vc::scan_stats_t stats;
    const vc::iface_verdict_t newv = vc::scan_game_with_reader(install, shim_map, vc::default_scan_read_file, &new_files, &stats, nullptr);
    EXPECT_EQ(newv.verdict, oldv.verdict) << "old detail=" << oldv.detail << " new detail=" << newv.detail;
    EXPECT_EQ(newv.detail, oldv.detail);
    if (stats_out) {
      *stats_out = stats;
    }
  }
}  // namespace

TEST(VrScanFilesTest, StreamingExtractMatchesWholeExtractAcrossChunkSizes) {
  std::string text = "xxIVRSystem_022yy";
  text += "IVRCompositor_0270";  // 後面接數字：不算
  text += "IVRSystem_0223";  // 後面接數字：不算
  text += std::string(20, '\0');
  text += "FnTable:IVRInput_010";
  text += u16("IVRChaperone_004");
  text += "IVR" + std::string(60, 'A') + "_123X";  // 名稱上限邊界
  text += u16("IVRHidden_001");  // 名稱沒到 64 字
  text += "IVRSystem_022";
  text += u16("IVRCompositor_027");
  text += "IVRSystem_022";  // 檔尾沒有後看位元組

  vc::iface_map_t whole;
  vc::extract_ifaces(text, whole);
  ASSERT_EQ(whole["IVRSystem"].count(22), 1u);
  ASSERT_EQ(whole["IVRCompositor"].count(27), 1u);
  ASSERT_EQ(whole["IVRInput"].count(10), 1u);
  ASSERT_EQ(whole["IVRChaperone"].count(4), 1u);
  ASSERT_EQ(whole.count("IVRCompositor"), 1u);
  ASSERT_EQ(whole["IVRCompositor"].size(), 1u);  // 只有 027，0270 不算

  for (const size_t chunk : {size_t(1), size_t(2), size_t(3), size_t(4), size_t(5), size_t(7), size_t(13), size_t(31), size_t(64), size_t(137), size_t(511),
                             size_t(512), size_t(513), text.size() / 2, text.size()}) {
    if (chunk == 0) {
      continue;
    }
    const vc::iface_map_t got = stream_extract(text, chunk);
    EXPECT_EQ(got, whole) << "chunk=" << chunk;
  }
}

TEST(VrScanFilesTest, RandomFragmentsStreamingMatchesWholeExtract) {
  const char *pieces[] = {
    "IVRSystem_022", "IVRSystem_0223", "IVRCompositor_027\0", "xxIVRInput_010yy", "IVR", "I", "IVRSystem_", "_022", "9", "\0",
  };
  uint32_t seed = 123456789u;
  auto rnd = [&]() {
    seed = seed * 1664525u + 1013904223u;
    return seed;
  };
  for (int iter = 0; iter < 40; ++iter) {
    std::string text;
    const int n = 5 + static_cast<int>(rnd() % 30);
    for (int i = 0; i < n; ++i) {
      if (rnd() % 5 == 0) {
        text += u16(pieces[rnd() % 4]);
      } else {
        const char *p = pieces[rnd() % (sizeof(pieces) / sizeof(pieces[0]))];
        if (std::string_view(p) == "IVRCompositor_027\0") {
          text += "IVRCompositor_0273";
        } else {
          text += p;
        }
      }
    }
    vc::iface_map_t whole;
    vc::extract_ifaces(text, whole);
    for (const size_t chunk : {size_t(1), size_t(2), size_t(5), size_t(17), size_t(64)}) {
      EXPECT_EQ(stream_extract(text, chunk), whole) << "iter=" << iter << " chunk=" << chunk;
    }
  }
}

TEST(VrScanFilesTest, ChunkTailHandlesPatternEndingAtEof) {
  for (const std::string &text : {std::string("IVRSystem_022"), std::string("prefix") + u16("IVRSystem_022")}) {
    vc::iface_map_t whole;
    vc::extract_ifaces(text, whole);
    for (const size_t chunk : {size_t(1), size_t(3), size_t(7), size_t(16), size_t(64)}) {
      EXPECT_EQ(stream_extract(text, chunk), whole) << "chunk=" << chunk << " size=" << text.size();
    }
  }
}

TEST(VrScanFilesTest, ScanGameSameVerdictAndDetailAsLegacy) {
  temp_dir_t t;
  const fs::path shim = t.dir / "shim" / "vrclient_x64.dll";
  write_bytes(shim, "translation layer IVRSystem_022 IVRCompositor_027 IVRInput_010");

  // 1) ok，核心都有對到；非核心缺版本只寫 detail
  {
    const fs::path install = t.dir / "ok";
    write_bytes(install / "game.exe", std::string(100, '\0') + "IVRSystem_022" + std::string(50, '\1'));
    write_bytes(install / "UnityPlayer.dll", std::string(32, '\0') + u16("IVRCompositor_027") + std::string(32, '\0'));
    write_bytes(install / "openvr_api.dll", "IVRClientCore_003");
    write_bytes(install / "Assembly-CSharp.dll", "IVRInput_011");  // 非核心、版本不在 shim -> detail
    write_bytes(install / "readme.txt", "IVRSystem_099");  // 非候選檔
    write_bytes(install / "tiny.dll", "IVR");  // 少於最短介面字串
    expect_same_as_legacy(install, shim);
  }

  // 2) unsupported：核心版本不在轉換層
  {
    const fs::path install = t.dir / "unsupported";
    write_bytes(install / "game.exe", "IVRSystem_023");
    write_bytes(install / "UnityPlayer.dll", u16("IVRCompositor_027"));
    std::string old_files;
    const auto oldv = legacy_scan_game(install, shim, &old_files);
    EXPECT_EQ(oldv.verdict, "unsupported");
    expect_same_as_legacy(install, shim);
  }

  // 3) not_openvr
  {
    const fs::path install = t.dir / "not_openvr";
    write_bytes(install / "openvr_api.dll", "IVRClientCore_003");
    expect_same_as_legacy(install, shim);
  }

  // 4) unknown：轉換層本身沒有核心介面
  {
    const fs::path bad_shim = t.dir / "shim" / "bad.dll";
    write_bytes(bad_shim, "IVRInput_010");
    const fs::path install = t.dir / "unknown_case";
    write_bytes(install / "game.exe", "IVRSystem_022");
    expect_same_as_legacy(install, bad_shim);
  }

  // 5) 深層路徑與 UE 的 Binaries/Win64 規則
  {
    const fs::path install = t.dir / "deep";
    write_bytes(install / "MyGame" / "Binaries" / "Win64" / "MyGame-Win64-Shipping.exe", "IVRSystem_022");
    write_bytes(install / "MyGame" / "Binaries" / "Win64" / "UnityPlayer.dll", u16("IVRCompositor_027"));
    write_bytes(install / "tools" / "deep" / "helper.exe", "IVRSystem_099");  // 深度與規則不符，不算
    expect_same_as_legacy(install, shim);
  }
}

TEST(VrScanFilesTest, StreamingAcrossReadChunkBoundary) {
  temp_dir_t t;
  const fs::path shim = t.dir / "shim" / "oc.dll";
  write_bytes(shim, "IVRSystem_022 IVRCompositor_027");
  const fs::path install = t.dir / "boundary";
  // 讓 ASCII 與 UTF16 字串都跨過 kScanStreamChunk 邊界
  std::string ascii = std::string(vc::kScanStreamChunk - 5, 'x') + "IVRSystem_022" + std::string(200, 'y');
  std::string utf = std::string(vc::kScanStreamChunk - 3, 'z') + u16("IVRCompositor_027") + std::string(200, 'w');
  write_bytes(install / "game.exe", ascii);
  write_bytes(install / "UnityPlayer.dll", utf);
  expect_same_as_legacy(install, shim);
}

TEST(VrScanFilesTest, InvalidVersionDigitAcrossChunkBoundaryIsRejected) {
  temp_dir_t t;
  const fs::path shim = t.dir / "shim" / "oc.dll";
  write_bytes(shim, "IVRSystem_022 IVRCompositor_027");
  const fs::path install = t.dir / "boundary_invalid";
  // "_022" 剛好結束在第一個區塊尾端，下一個區塊開頭是 '3'：整檔看是 0223（不算），串流不可誤收 022
  const std::string pat = "IVRSystem_022";
  std::string ascii(vc::kScanStreamChunk - pat.size(), 'x');
  ascii += pat;
  ascii += "3";
  ascii += std::string(100, 'y');
  // UTF16 版本：IVRCompositor_027 後面接 UTF16 的 '3'
  const std::string upat = u16("IVRCompositor_027");
  std::string utf(vc::kScanStreamChunk - upat.size(), 'z');
  utf += upat;
  utf += u16("3");
  utf += std::string(100, 'w');
  write_bytes(install / "game.exe", ascii);
  write_bytes(install / "UnityPlayer.dll", utf);
  expect_same_as_legacy(install, shim);
  // 兩者都被數字尾隨而不算：核心介面完全沒配到 -> not_openvr
  std::string old_files;
  EXPECT_EQ(legacy_scan_game(install, shim, &old_files).verdict, "not_openvr");
}

TEST(VrScanFilesTest, FileEndingAtEofMatchesLegacy) {
  temp_dir_t t;
  const fs::path shim = t.dir / "shim" / "oc.dll";
  write_bytes(shim, "IVRSystem_022 IVRCompositor_027");
  const fs::path install = t.dir / "eof";
  write_bytes(install / "game.exe", std::string(64, '\0') + "IVRSystem_022");
  write_bytes(install / "UnityPlayer.dll", std::string(64, '\0') + u16("IVRCompositor_027"));
  expect_same_as_legacy(install, shim);
}

TEST(VrScanFilesTest, StopsEarlyWhenAllShimFamiliesMatched) {
  temp_dir_t t;
  const fs::path shim = t.dir / "shim" / "oc.dll";
  write_bytes(shim, "IVRSystem_022");
  const fs::path install = t.dir / "early";
  // 第一個檔就對到轉換層唯一的介面；檔案後半段還很大，後面還有另一個候選檔（舊版會讀完）
  std::string big = "IVRSystem_022" + std::string(2u * vc::kScanStreamChunk, 'q');
  write_bytes(install / "game.exe", big);
  write_bytes(install / "UnityPlayer.dll", "IVRSystem_022");
  vc::scan_stats_t stats;
  expect_same_as_legacy(install, shim, &stats);
  EXPECT_TRUE(stats.early_stop);
  EXPECT_EQ(stats.files, 1);
  EXPECT_LE(stats.bytes, static_cast<uint64_t>(vc::kScanStreamChunk));
  EXPECT_LT(stats.bytes, static_cast<uint64_t>(big.size()));
}

TEST(VrScanFilesTest, CancelStopsScan) {
  temp_dir_t t;
  const fs::path shim = t.dir / "shim" / "oc.dll";
  write_bytes(shim, "IVRSystem_022");
  const fs::path install = t.dir / "cancel";
  write_bytes(install / "game.exe", std::string(1024, 'a') + "IVRSystem_022");
  std::atomic<bool> cancel {true};
  std::string files;
  vc::scan_stats_t stats;
  const auto v = vc::scan_game_with_reader(install, {{"IVRSystem", {22}}}, vc::default_scan_read_file, &files, &stats, &cancel);
  EXPECT_TRUE(stats.cancelled);
  EXPECT_EQ(stats.files, 0);
  EXPECT_EQ(v.verdict, "unknown");
}

TEST(VrScanFilesTest, StreamScanChunksFeedsChunksAndPartialTail) {
  const std::string data = "0123456789abcdef";
  for (const size_t chunk : {size_t(1), size_t(3), size_t(4), size_t(8), size_t(15), size_t(16), size_t(64)}) {
    size_t pos = 0;
    std::vector<std::string> fed;
    const bool ok = vc::stream_scan_chunks(data.size(), chunk, [&](char *buf, size_t want) -> long long {
      const size_t n = std::min(want, data.size() - pos);
      if (n > 0) {
        std::memcpy(buf, data.data() + pos, n);
        pos += n;
      }
      return static_cast<long long>(n);
    }, [&](std::string_view v) {
      fed.emplace_back(v);
      return true;
    }, nullptr);
    EXPECT_TRUE(ok) << "chunk=" << chunk;
    std::string joined;
    for (const auto &c : fed) {
      EXPECT_LE(c.size(), chunk);
      joined += c;
    }
    EXPECT_EQ(joined, data);
    EXPECT_EQ(pos, data.size());
  }
}

TEST(VrScanFilesTest, StreamScanChunksChecksCancelBeforeEachReadAndFeed) {
  // 預先取消：連讀都不讀
  {
    std::atomic<bool> cancel {true};
    int reads = 0;
    int feeds = 0;
    const bool ok = vc::stream_scan_chunks(100, 10, [&](char *, size_t want) -> long long {
      ++reads;
      return static_cast<long long>(want);
    }, [&](std::string_view) {
      ++feeds;
      return true;
    }, &cancel);
    EXPECT_FALSE(ok);
    EXPECT_EQ(reads, 0);
    EXPECT_EQ(feeds, 0);
  }
  // 讀第一塊途中設取消：這塊不餵、不再讀
  {
    std::atomic<bool> cancel {false};
    int reads = 0;
    int feeds = 0;
    const bool ok = vc::stream_scan_chunks(100, 10, [&](char *, size_t want) -> long long {
      ++reads;
      cancel.store(true);
      return static_cast<long long>(std::min<size_t>(want, 4));
    }, [&](std::string_view) {
      ++feeds;
      return true;
    }, &cancel);
    EXPECT_FALSE(ok);
    EXPECT_EQ(reads, 1);
    EXPECT_EQ(feeds, 0);
  }
  // 餵完第一塊後取消：不再讀第二塊
  {
    std::atomic<bool> cancel {false};
    int reads = 0;
    int feeds = 0;
    const bool ok = vc::stream_scan_chunks(100, 10, [&](char *, size_t want) -> long long {
      ++reads;
      return static_cast<long long>(want);
    }, [&](std::string_view) {
      ++feeds;
      cancel.store(true);
      return true;
    }, &cancel);
    EXPECT_FALSE(ok);
    EXPECT_EQ(reads, 1);
    EXPECT_EQ(feeds, 1);
  }
  // 剛讀滿一塊時才被取消：這一塊也不餵
  {
    std::atomic<bool> cancel {false};
    int reads = 0;
    int feeds = 0;
    const bool ok = vc::stream_scan_chunks(100, 10, [&](char *, size_t want) -> long long {
      ++reads;
      cancel.store(true);
      return static_cast<long long>(want);
    }, [&](std::string_view) {
      ++feeds;
      return true;
    }, &cancel);
    EXPECT_FALSE(ok);
    EXPECT_EQ(reads, 1);
    EXPECT_EQ(feeds, 0);
  }
}

TEST(VrScanFilesTest, StreamScanChunksStopsOnFeedFalseReadErrorAndShortEof) {
  // feed 回 false：提早停止，但讀取本身成功
  {
    int reads = 0;
    int feeds = 0;
    const bool ok = vc::stream_scan_chunks(10, 4, [&](char *, size_t want) -> long long {
      ++reads;
      return static_cast<long long>(want);
    }, [&](std::string_view) {
      ++feeds;
      return false;
    }, nullptr);
    EXPECT_TRUE(ok);
    EXPECT_EQ(reads, 1);
    EXPECT_EQ(feeds, 1);
  }
  // 讀取錯誤：不算成功，也不餵不完整的塊
  {
    int feeds = 0;
    const bool ok = vc::stream_scan_chunks(10, 4, [&](char *, size_t) -> long long {
      return -1;
    }, [&](std::string_view) {
      ++feeds;
      return true;
    }, nullptr);
    EXPECT_FALSE(ok);
    EXPECT_EQ(feeds, 0);
  }
  // 檔案中途變短（不到快照大小就 EOF）：已讀到的部分照餵，回成功
  {
    const std::string data = "abcd";
    size_t pos = 0;
    std::string joined;
    const bool ok = vc::stream_scan_chunks(10, 4, [&](char *buf, size_t want) -> long long {
      if (pos >= data.size()) {
        return 0;
      }
      const size_t n = std::min(want, data.size() - pos);
      std::memcpy(buf, data.data() + pos, n);
      pos += n;
      return static_cast<long long>(n);
    }, [&](std::string_view v) {
      joined.append(v);
      return true;
    }, nullptr);
    EXPECT_TRUE(ok);
    EXPECT_EQ(joined, data);
  }
}

TEST(VrScanFilesTest, StreamChunkReaderMatchesLegacyVerdictAndDetail) {
  temp_dir_t t;
  const fs::path shim = t.dir / "shim" / "oc.dll";
  write_bytes(shim, "IVRSystem_022 IVRCompositor_027 IVRInput_010");
  const fs::path install = t.dir / "stream";
  write_bytes(install / "game.exe", std::string(100, '\0') + "IVRSystem_022" + std::string(120000, '\1') + "IVRInput_011");
  write_bytes(install / "UnityPlayer.dll", std::string(32, '\0') + u16("IVRCompositor_027") + std::string(32, '\0'));

  std::string shim_text = read_all_old(shim);
  vc::iface_map_t shim_map;
  vc::extract_ifaces(shim_text, shim_map);

  const auto stream_read = [](const fs::path &p, uint64_t cap, const vc::scan_feed_fn &feed, const std::atomic<bool> *cancel) {
    std::error_code ec;
    if (!fs::is_regular_file(fs::symlink_status(p, ec)) || ec) {
      return false;
    }
    std::ifstream f(p, std::ios::binary);
    if (!f) {
      return false;
    }
    const auto sz = fs::file_size(p, ec);
    if (ec || sz > cap) {
      return false;
    }
    return vc::stream_scan_chunks(sz, 7, [&](char *buf, size_t want) -> long long {
      f.read(buf, static_cast<std::streamsize>(want));
      return static_cast<long long>(f.gcount());
    }, feed, cancel);
  };

  std::string old_files;
  const vc::iface_verdict_t oldv = legacy_scan_game(install, shim, &old_files);
  std::string new_files;
  vc::scan_stats_t stats;
  const vc::iface_verdict_t newv = vc::scan_game_with_reader(install, shim_map, stream_read, &new_files, &stats, nullptr);
  EXPECT_EQ(newv.verdict, oldv.verdict);
  EXPECT_EQ(newv.detail, oldv.detail);
}
