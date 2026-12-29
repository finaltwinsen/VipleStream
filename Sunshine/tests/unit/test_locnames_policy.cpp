/**
 * @file tests/unit/test_locnames_policy.cpp
 * @brief §LOCNAMES：/applist 別名的過濾、排序、去重純函式（src/locnames_policy.h），含惡意字串。
 */
#include "../tests_common.h"

// standard includes
#include <cstdio>
#include <string>
#include <vector>

// local imports
#include <src/locnames_policy.h>

namespace lp = locnames_policy;

namespace {
  using alias_t = lp::alias_t;

  std::vector<std::string> langs_of(const std::vector<alias_t> &in) {
    std::vector<std::string> out;
    for (const auto &a : in) {
      out.push_back(a.lang);
    }
    return out;
  }

  std::vector<std::string> names_of(const std::vector<alias_t> &in) {
    std::vector<std::string> out;
    for (const auto &a : in) {
      out.push_back(a.name);
    }
    return out;
  }
}  // namespace

TEST(LocnamesPolicy, SortsByLangAndDropsTitleDuplicates) {
  const std::vector<alias_t> in = {
    {"tchinese", "繁體名"},
    {"english", "Game"},          // 跟顯示名相同：丟掉
    {"schinese", "简体名"},
    {"japanese", "日本語名"},
    {"koreana", "繁體名"},        // 名稱跟排在前面的 tchinese 相同：丟掉（照 lang 排序後 tchinese 在 koreana 後面…見下）
  };
  const auto out = lp::sanitize_aliases("Game", in);
  // 照 lang 排序：japanese < koreana < schinese < tchinese；名稱先出現的是 koreana 的「繁體名」，tchinese 的被丟掉
  EXPECT_EQ(langs_of(out), (std::vector<std::string> {"japanese", "koreana", "schinese"}));
  EXPECT_EQ(names_of(out), (std::vector<std::string> {"日本語名", "繁體名", "简体名"}));
}

TEST(LocnamesPolicy, SameLangKeepsFirstAfterSort) {
  const std::vector<alias_t> in = {
    {"english", "Zebra"},
    {"english", "Apple"},
    {"english", "Apple"},  // 完全重複
  };
  const auto out = lp::sanitize_aliases("Game", in);
  ASSERT_EQ(out.size(), 1u);
  EXPECT_EQ(out[0].name, "Apple");  // 同 lang 照名稱排序後第一個
}

TEST(LocnamesPolicy, FiltersMaliciousAndInvalidEntries) {
  const std::vector<alias_t> in = {
    // lang 不合 [a-z][a-z0-9_]{0,31}
    {"", "x"},
    {"1english", "x"},                                // 開頭是數字
    {"_english", "x"},                                // 開頭是底線
    {"English", "x"},                                 // 大寫開頭
    {"en glish", "x"},                                // 空白
    {"eng\"lish", "x"},                               // 引號（XML 注入的形狀）
    {"eng-lish", "x"},                                // 連字號
    {"e", "一字"},                                    // 最短合法
    {std::string(32, 'a'), "最長合法"},                 // 32 個字元合法
    {std::string(33, 'a'), "太長的 lang"},              // 33 個不合法
    {"a0_9", "數字與底線"},                             // 後接數字與底線合法
    // 名稱：空、控制字元後變空、太長、不是合法 UTF-8
    {"english", ""},
    {"french", "\x01\x02\x1f\x7f"},                   // 全是控制字元，去掉後空
    {"german", std::string(257, 'a')},                // 257 位元組超過上限
    {"italian", std::string(256, 'a')},               // 256 位元組剛好合法
    {"spanish", "\xFF\xFE"},                          // 不是 UTF-8
    {"portuguese", "abc\xC0\x80"},                    // 過長編碼的 NUL
    {"russian", "\xED\xA0\x80"},                      // surrogate（U+D800 的編碼）
    {"polish", "\xF4\x90\x80\x80"},                   // 超過 U+10FFFF
    {"turkish", "\xE4\xB8"},                          // 截斷的多位元組字元
    {"dutch", "a\x80""b"},                            // 孤立的延續位元組
    // 控制字元混在中間：去掉後比對（跟顯示名相同就整筆丟）
    {"swedish", "Ga\x01me"},                          // 去掉變 Game = 顯示名
    {"norwegian", std::string("N\x00or\x1Fway\xC2\x85", sizeof("N\x00or\x1Fway\xC2\x85") - 1)},  // C0 與 C1 都去掉，剩 Norway（\0 不能靠 const char* 建字串，給明示長度）
  };
  const auto out = lp::sanitize_aliases("Game", in);
  // 通過的：a0_9、(32 個 a)、e、italian、norwegian，照 lang 排序（"a0_9" 的第二字元比 "aa…" 小，所以排在最前面）
  EXPECT_EQ(langs_of(out), (std::vector<std::string> {"a0_9", std::string(32, 'a'), "e", "italian", "norwegian"}));
  const auto names = names_of(out);
  ASSERT_EQ(names.size(), 5u);
  EXPECT_EQ(names[0], "數字與底線");
  EXPECT_EQ(names[1], "最長合法");
  EXPECT_EQ(names[2], "一字");
  EXPECT_EQ(names[3], std::string(256, 'a'));
  EXPECT_EQ(names[4], "Norway");  // \x00、\x1F 與 U+0085 的 \xC2\x85 都被去掉
}

TEST(LocnamesPolicy, KeepsXmlSpecialCharsAsData) {
  // <、>、&、引號是合法字元，純函式不丟；跳脫由 XML 寫入器做，這裡只確認原樣保留成資料
  const std::vector<alias_t> in = {
    {"english", "</App><script>alert(1)</script>"},
    {"french", "A & B \"quoted\" 'apos'"},
  };
  const auto out = lp::sanitize_aliases("Game", in);
  ASSERT_EQ(out.size(), 2u);
  EXPECT_EQ(out[0].name, "</App><script>alert(1)</script>");
  EXPECT_EQ(out[1].name, "A & B \"quoted\" 'apos'");
}

TEST(LocnamesPolicy, CapsAt32AliasesPerApp) {
  std::vector<alias_t> in;
  for (size_t i = 0; i < 40; ++i) {
    // 反序給，確認先排序再取前 32（取 lang 最小的 32 個）
    char lang[16];
    std::snprintf(lang, sizeof(lang), "lang%02zu", 39 - i);
    in.push_back({lang, "name" + std::to_string(39 - i)});
  }
  const auto out = lp::sanitize_aliases("Game", in);
  ASSERT_EQ(out.size(), lp::kMaxAliasesPerApp);
  EXPECT_EQ(out.front().lang, "lang00");
  EXPECT_EQ(out.back().lang, "lang31");
}

TEST(LocnamesPolicy, Utf8Validation) {
  EXPECT_TRUE(lp::is_valid_utf8(""));
  EXPECT_TRUE(lp::is_valid_utf8("plain ASCII"));
  EXPECT_TRUE(lp::is_valid_utf8("中文繁體"));
  EXPECT_TRUE(lp::is_valid_utf8("\xF0\x9F\x98\x80"));  // U+1F600
  EXPECT_FALSE(lp::is_valid_utf8("\xC0\x80"));          // 過長編碼
  EXPECT_FALSE(lp::is_valid_utf8("\xC1\xBF"));          // 過長編碼
  EXPECT_FALSE(lp::is_valid_utf8("\xED\xA0\x80"));      // surrogate
  EXPECT_FALSE(lp::is_valid_utf8("\xED\xBF\xBF"));      // surrogate 上限
  EXPECT_FALSE(lp::is_valid_utf8("\xF4\x90\x80\x80"));  // 超過 U+10FFFF
  EXPECT_FALSE(lp::is_valid_utf8("\xF5\x80\x80\x80"));  // 非法開頭
  EXPECT_FALSE(lp::is_valid_utf8("\x80"));              // 孤立延續位元組
  EXPECT_FALSE(lp::is_valid_utf8("abc\xE4\xB8"));       // 截斷
  EXPECT_EQ(lp::strip_control_chars("a\tb\nc\rd"), std::optional<std::string>("abcd"));
  EXPECT_EQ(lp::strip_control_chars("\xFF"), std::optional<std::string>());
}

TEST(LocnamesPolicy, EmptyWhenNothingUsable) {
  EXPECT_TRUE(lp::sanitize_aliases("Game", {}).empty());
  const std::vector<alias_t> in = {{"english", "Game"}};
  EXPECT_TRUE(lp::sanitize_aliases("Game", in).empty());  // 只有顯示名本身
}
