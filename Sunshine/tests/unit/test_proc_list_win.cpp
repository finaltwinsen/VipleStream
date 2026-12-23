/**
 * @file tests/unit/test_proc_list_win.cpp
 * @brief §REVIEW-1224 P11-8：行程清單的解析與退路。
 */
#include "../tests_common.h"

#ifdef _WIN32

  #include <cstring>
  #include <src/platform/windows/proc_list_win.h>
  #include <string>
  #include <utility>
  #include <vector>

using namespace platf::proclist;

namespace {
  using procs_t = std::vector<std::pair<std::uint32_t, std::wstring>>;

  constexpr std::int32_t k_invalid_class = static_cast<std::int32_t>(0xC0000003);

  /// 照核心的排法把清單寫進 buf（名稱緊接在各筆紀錄後面、8 位元組對齊），回傳用掉的大小；放不下時只算大小
  std::size_t fill(void *buf, std::size_t cap, const layout_t &l, const procs_t &procs) {
    std::size_t need = 0;
    for (const auto &[pid, name] : procs) {
      need += (l.record + name.size() * 2 + 7) / 8 * 8;
    }
    if (need > cap) {
      return need;
    }
    auto *p = static_cast<std::byte *>(buf);
    std::memset(p, 0, need);
    for (std::size_t i = 0; i < procs.size(); ++i) {
      const auto &[pid, name] = procs[i];
      const auto len = static_cast<std::uint16_t>(name.size() * 2);
      const auto total = static_cast<std::uint32_t>((l.record + len + 7) / 8 * 8);
      const std::uint32_t next = i + 1 < procs.size() ? total : 0;
      const std::uint64_t pid64 = pid;
      std::memcpy(p, &next, 4);
      std::memcpy(p + l.pid, &pid64, 8);
      std::memcpy(p + l.name, &len, 2);
      if (len) {
        const auto at = reinterpret_cast<std::uint64_t>(p + l.record);
        std::memcpy(p + l.name + 8, &at, 8);
        std::memcpy(p + l.record, name.data(), len);
      }
      p += total;
    }
    return need;
  }

  const procs_t k_procs {{0, L""}, {4, L"System"}, {1200, L"one.exe"}, {77, L"self.exe"}, {1300, L"two.exe"}};

  /// 可以指定各類別回什麼的假系統呼叫
  struct fake_t {
    procs_t procs = k_procs;
    std::int32_t basic_status = 0;
    std::int32_t full_status = 0;
    int basic_calls = 0;
    int full_calls = 0;
    int grow = 0;  ///< 前幾次都說不夠大

    std::int32_t operator()(unsigned cls, void *buf, std::uint32_t size, std::uint32_t &got) {
      const bool basic = cls == 252;
      ++(basic ? basic_calls : full_calls);
      if (const auto s = basic ? basic_status : full_status; s != 0) {
        return s;
      }
      if (grow > 0) {
        --grow;
        got = size + 100;
        return k_length_mismatch;
      }
      const auto need = fill(buf, size, layout_of(basic ? method_e::basic : method_e::full), procs);
      got = static_cast<std::uint32_t>(need);
      return need > size ? k_length_mismatch : 0;
    }
  };

  procs_t read(const source_t::list_t &l) {
    procs_t out;
    l.for_each([&](std::uint32_t pid, std::wstring_view name) {
      out.emplace_back(pid, name);
    });
    return out;
  }
}  // namespace

TEST(ProcList, BothClassesGiveTheSameList) {
  source_t src;
  fake_t sys;
  source_t::list_t l;
  ASSERT_TRUE(src.query(sys, 77, l));
  EXPECT_EQ(l.method, method_e::basic);
  EXPECT_EQ(read(l), k_procs);

  sys.basic_status = k_invalid_class;
  ASSERT_TRUE(src.query(sys, 77, l));
  EXPECT_EQ(l.method, method_e::full);
  EXPECT_EQ(read(l), k_procs);
}

// 舊版 Windows 沒有類別 252：試過一次就記住，之後不再試
TEST(ProcList, RemembersThatAClassIsMissing) {
  source_t src;
  fake_t sys;
  sys.basic_status = k_invalid_class;
  source_t::list_t l;
  for (int i = 0; i < 3; ++i) {
    ASSERT_TRUE(src.query(sys, 77, l));
  }
  EXPECT_EQ(sys.basic_calls, 1);
  EXPECT_EQ(sys.full_calls, 3);
  EXPECT_EQ(src.preferred(), method_e::full);

  sys.full_status = k_invalid_class;
  EXPECT_FALSE(src.query(sys, 77, l));
  EXPECT_FALSE(src.query(sys, 77, l));
  EXPECT_EQ(sys.full_calls, 4);
  EXPECT_EQ(src.preferred(), method_e::toolhelp);
}

// 緩衝區不夠大就照回報的大小再要一次，之後直接用學到的大小
TEST(ProcList, GrowsTheBufferAndKeepsTheSize) {
  source_t src;
  fake_t sys;
  for (std::uint32_t i = 0; i < 4000; ++i) {
    sys.procs.emplace_back(2000 + i, L"filler-process.exe");
  }
  source_t::list_t l;
  ASSERT_TRUE(src.query(sys, 77, l));
  EXPECT_EQ(sys.basic_calls, 2);
  EXPECT_EQ(read(l).size(), sys.procs.size());
  source_t::list_t again;
  ASSERT_TRUE(src.query(sys, 77, again));
  EXPECT_EQ(sys.basic_calls, 3);
}

// 一直說不夠大（行程數暴增）：這一次改用下一個類別，但不當成永久不能用
TEST(ProcList, LengthMismatchIsNotRemembered) {
  source_t src;
  fake_t sys;
  sys.grow = 5;
  source_t::list_t l;
  ASSERT_TRUE(src.query(sys, 77, l));
  EXPECT_EQ(l.method, method_e::full);
  EXPECT_EQ(src.preferred(), method_e::basic);
  ASSERT_TRUE(src.query(sys, 77, l));
  EXPECT_EQ(l.method, method_e::basic);
}

TEST(ProcList, ShortageOfResourcesIsNotRemembered) {
  source_t src;
  fake_t sys;
  sys.basic_status = static_cast<std::int32_t>(0xC000009A);
  source_t::list_t l;
  ASSERT_TRUE(src.query(sys, 77, l));
  EXPECT_EQ(l.method, method_e::full);
  EXPECT_EQ(src.preferred(), method_e::basic);
  sys.basic_status = 0;
  ASSERT_TRUE(src.query(sys, 77, l));
  EXPECT_EQ(l.method, method_e::basic);
}

// 清單裡找不到自己＝排法和預期的不同，不可以拿來判斷別的行程在不在
TEST(ProcList, AListWithoutOurselvesIsRejected) {
  source_t src;
  fake_t sys;
  source_t::list_t l;
  EXPECT_FALSE(src.query(sys, 999999, l));
  EXPECT_EQ(src.preferred(), method_e::toolhelp);
}

TEST(ProcList, BrokenRecordsAreRejected) {
  for (const auto m : {method_e::basic, method_e::full}) {
    const auto lay = layout_of(m);
    std::vector<std::uint64_t> buf(4096);
    auto *bytes = reinterpret_cast<std::byte *>(buf.data());
    const auto size = fill(bytes, buf.size() * 8, lay, k_procs);
    const auto good = buf;
    const auto count = [&](std::size_t n) {
      int seen = 0;
      const bool ok = walk(bytes, n, lay, [&](std::uint32_t, std::wstring_view) {
        ++seen;
      });
      return std::pair {ok, seen};
    };
    EXPECT_EQ(count(size), (std::pair {true, 5}));

    // 空的、連一筆都放不下、最後一筆被截掉
    EXPECT_FALSE(count(0).first);
    EXPECT_FALSE(count(lay.record - 1).first);
    EXPECT_FALSE(count(size - 8).first);

    // 下一筆的位移：超出範圍、沒對齊、小於一筆
    for (const std::uint32_t bad : {0xFFFFFFF8u, static_cast<std::uint32_t>(lay.record + 1), 8u}) {
      std::memcpy(bytes, &bad, 4);
      EXPECT_FALSE(count(size).first) << bad;
      buf = good;
      bytes = reinterpret_cast<std::byte *>(buf.data());
      fill(bytes, buf.size() * 8, lay, k_procs);
    }

    // 名稱：指標在緩衝區前面、後面、尾巴超出、長度是奇數
    auto *second = bytes + detail::load<std::uint32_t>(bytes);
    const auto base = reinterpret_cast<std::uint64_t>(bytes);
    for (const std::uint64_t bad : {std::uint64_t {0}, base - 2, base + size, base + size - 2}) {
      const auto keep = detail::load<std::uint64_t>(second + lay.name + 8);
      std::memcpy(second + lay.name + 8, &bad, 8);
      EXPECT_FALSE(count(size).first);
      std::memcpy(second + lay.name + 8, &keep, 8);
    }
    const std::uint16_t odd = 5;
    std::memcpy(second + lay.name, &odd, 2);
    EXPECT_FALSE(count(size).first);
  }
}

#endif
