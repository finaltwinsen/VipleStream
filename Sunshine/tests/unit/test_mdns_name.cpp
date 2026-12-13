/**
 * @file tests/unit/test_mdns_name.cpp
 * @brief §REVIEW-1213 U091#3：mDNS 實例名稱保留 UTF-8、不切碼點、整理不出名稱時兩台仍分得開。
 */
#include "../tests_common.h"

#include <src/mdns_name.h>

using net::mdns_name::instance_name;

TEST(MdnsName, AsciiBehaviourUnchanged) {
  EXPECT_EQ(instance_name("shortname-123"), "shortname-123");
  EXPECT_EQ(instance_name("space 123"), "space-123");
  EXPECT_EQ(instance_name("hostname.domain.test"), "hostname");
  EXPECT_EQ(instance_name(std::string(128, 'a')), std::string(63, 'a'));
  EXPECT_EQ(instance_name(""), "VipleStream");
}

TEST(MdnsName, ChineseNameIsKept) {
  // 以前第一個位元組就被截掉，回傳固定的 "VipleStream"
  EXPECT_EQ(instance_name("遊戲電腦"), "遊戲電腦");
  EXPECT_EQ(instance_name("客廳 PC"), "客廳-PC");
  EXPECT_EQ(instance_name("書房-ゲーム"), "書房-ゲーム");
  EXPECT_NE(instance_name("客廳電腦"), instance_name("書房電腦"));
}

TEST(MdnsName, TruncatesOnCodePointBoundary) {
  // 「電」是 3 位元組：21 個 = 63 位元組剛好；再多一個就不放半個
  std::string name;
  for (int i = 0; i < 22; ++i) {
    name += "電";
  }
  const auto out = instance_name(name);
  EXPECT_EQ(out.size(), 63u);
  std::string a = "a";
  a += name;  // 1 + 3*21 = 64 > 63，最後一個字整個不放
  const auto out2 = instance_name(a);
  EXPECT_EQ(out2.size(), 61u);
  EXPECT_EQ(out2.substr(0, 1), "a");
}

TEST(MdnsName, InvalidUtf8StopsAndFallbackIsDistinct) {
  // cp950 的「中」是 0xA4 0xA4：不是合法 UTF-8
  const std::string big5_a = "\xA4\xA4\xA4\xE5";
  const std::string big5_b = "\xB9\x71\xB8\xA3";
  const auto a = instance_name(big5_a);
  const auto b = instance_name(big5_b);
  EXPECT_EQ(a.rfind("VipleStream-", 0), 0u);
  EXPECT_EQ(b.rfind("VipleStream-", 0), 0u);
  EXPECT_NE(a, b);  // 整理不出名稱的兩台仍分得開
  EXPECT_EQ(a, instance_name(big5_a));  // 同一台每次相同
  EXPECT_EQ(instance_name("abc\xC3"), "abc");  // 尾端半個碼點
  EXPECT_EQ(instance_name("abc\xC0\x80"), "abc");  // 非最短編碼
  EXPECT_EQ(instance_name("abc\xED\xA0\x80"), "abc");  // 代理區
  EXPECT_EQ(instance_name("ab\xC2\x85zz"), "ab");  // C1 控制字元
  EXPECT_EQ(instance_name("&").rfind("VipleStream-", 0), 0u);
}
