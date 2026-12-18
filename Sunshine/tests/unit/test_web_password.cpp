/**
 * @file tests/unit/test_web_password.cpp
 * @brief §WEB-PW-SCRYPT：Web UI 密碼的 scrypt 格式、舊格式相容、降版行為與驗證快取（src/web_password.h）。
 *
 * 只依賴標頭與 OpenSSL（libcrypto）。測試向量來自 RFC 7914 與另外用 Python hashlib 算出的值，不拿同一份程式自己驗自己。
 */
#include "../tests_common.h"

#include <src/web_password.h>

#include <chrono>
#include <string>
#include <vector>

using namespace std::chrono_literals;
namespace wp = web_password;

namespace {
  // 測試用的小參數，免得每個測試都跑 32 MiB 的 scrypt
  constexpr wp::scrypt_params_t k_fast {10, 8, 1};

  std::string hex(const std::vector<unsigned char> &v) {
    return wp::detail::to_hex(v.data(), v.size());
  }

  /// 舊版 server 的驗證：util::hex(SHA-256(密碼 + salt)) == 存的 password（大小寫完全一樣才算）。
  bool old_server_accepts(const std::string &password, const std::string &stored, const std::string &salt) {
    return wp::legacy_hash(password, salt) == stored;
  }
}  // namespace

TEST(WebPassword, Rfc7914Vectors) {
  // RFC 7914 §12 第一組：空密碼、空鹽、N=16、r=1、p=1、64 位元組
  std::vector<unsigned char> out(64);
  ASSERT_TRUE(wp::derive("", reinterpret_cast<const unsigned char *>(""), 0, {4, 1, 1}, out.data(), out.size()));
  EXPECT_EQ(hex(out), "77d6576238657b203b19ca42c18a0497f16b4844e3074ae8dfdffa3fede21442fcd0069ded0948f8326a753a0fc81f17e8d3e0fb2e0d3628cf35e20c38d18906");
  // 第二組："password"／"NaCl"、N=1024、r=8、p=16
  const std::string salt = "NaCl";
  ASSERT_TRUE(wp::derive("password", reinterpret_cast<const unsigned char *>(salt.data()), salt.size(), {10, 8, 16}, out.data(), out.size()));
  EXPECT_EQ(hex(out), "fdbabe1c9d3472007856e7190d01e9fe7c6ad7cbc8237830e77376634b3731622eaf30d92e22a3886ff109279d9830dac727afb94a83ee6d8360cbdfa2cc0640");
}

TEST(WebPassword, FormatIsSelfDescribing) {
  std::vector<unsigned char> salt(16);
  for (int i = 0; i < 16; ++i) {
    salt[i] = static_cast<unsigned char>(i);
  }
  // 期望值：python hashlib.scrypt(b'hunter2', salt=bytes(range(16)), n=1024, r=8, p=1, dklen=32)
  const auto s = wp::format_with_salt("hunter2", salt.data(), salt.size(), k_fast);
  EXPECT_EQ(s, "$scrypt$ln=10,r=8,p=1$000102030405060708090a0b0c0d0e0f$0d7046164e5cb63bfa849d6aaa7ebfbc3271bc0153976c91df15815eefe0c882");
  const auto parsed = wp::parse(s);
  ASSERT_TRUE(parsed);
  EXPECT_EQ(parsed->params.log2_n, 10);
  EXPECT_EQ(parsed->params.r, 8);
  EXPECT_EQ(parsed->params.p, 1);
  EXPECT_EQ(parsed->salt, salt);
  EXPECT_EQ(parsed->key.size(), 32u);
}

TEST(WebPassword, MakeHashVerifies) {
  const auto a = wp::make_hash("correct horse", k_fast);
  const auto b = wp::make_hash("correct horse", k_fast);
  ASSERT_FALSE(a.empty());
  EXPECT_NE(a, b);  // 鹽是隨機的
  EXPECT_EQ(wp::classify(a), wp::kind_e::scrypt);

  auto r = wp::verify("correct horse", a, "ignored", k_fast);
  EXPECT_TRUE(r.ok);
  EXPECT_FALSE(r.needs_upgrade);
  EXPECT_FALSE(wp::verify("correct hors", a, "", k_fast).ok);
  EXPECT_FALSE(wp::verify("", a, "", k_fast).ok);
}

TEST(WebPassword, DefaultParamsWork) {
  // 預設參數 32 MiB：沒明確給 maxmem 時 OpenSSL 會拒絕，這裡確認真的算得出來
  const auto h = wp::make_hash("pw");
  ASSERT_FALSE(h.empty());
  EXPECT_EQ(h.substr(0, 22), "$scrypt$ln=15,r=8,p=3$");
  const auto r = wp::verify("pw", h, "");
  EXPECT_TRUE(r.ok);
  EXPECT_FALSE(r.needs_upgrade);
}

TEST(WebPassword, LegacyMatchesOldServer) {
  // SHA-256("abc") 的位元組倒序大寫（python：hashlib.sha256(b'abc').digest()[::-1].hex().upper()）
  EXPECT_EQ(wp::legacy_hash("ab", "c"), "AD1500F261FF10B49C7A1796A36103B02322AE5DDE404141EACF018FBF1678BA");

  const std::string salt = "q8Zk2mP0aV7xYw3e";
  const auto stored = wp::legacy_hash("secret", salt);
  EXPECT_EQ(wp::classify(stored), wp::kind_e::legacy_sha256);
  auto r = wp::verify("secret", stored, salt);
  EXPECT_TRUE(r.ok);
  EXPECT_TRUE(r.needs_upgrade);  // 舊格式驗證成功 → 要升級
  r = wp::verify("Secret", stored, salt);
  EXPECT_FALSE(r.ok);
  EXPECT_FALSE(r.needs_upgrade);
  EXPECT_FALSE(wp::verify("secret", stored, "other-salt").ok);
}

TEST(WebPassword, DowngradeFailsSafely) {
  // 新版寫的檔：password 是 $scrypt$…、salt 是另一個隨機值。舊版拿 SHA-256 十六進位比，任何密碼都不符；
  // 尤其不會因為空密碼、或把雜湊字串本身當密碼而通過。
  const std::string salt = "abcdefghijklmnop";
  const auto stored = wp::make_hash("secret", k_fast);
  EXPECT_FALSE(old_server_accepts("secret", stored, salt));
  EXPECT_FALSE(old_server_accepts("", stored, salt));
  EXPECT_FALSE(old_server_accepts(stored, stored, salt));
  EXPECT_NE(stored.size(), 64u);  // 舊版的字串長度固定 64，新格式不可能撞上
}

TEST(WebPassword, UnknownFormatNeverAccepts) {
  for (const auto &stored : std::vector<std::string> {"", "secret", "$argon2id$v=19$m=65536,t=3,p=4$abc$def", "$scrypt$", "$scrypt$ln=10,r=8,p=1$zz$00", std::string(63, 'A'), std::string(64, 'G')}) {
    const auto r = wp::verify(stored, stored, "", k_fast);
    EXPECT_FALSE(r.ok) << stored;
    EXPECT_FALSE(wp::verify("", stored, "", k_fast).ok) << stored;
  }
  EXPECT_EQ(wp::classify("plaintext"), wp::kind_e::unknown);
  EXPECT_EQ(wp::classify(std::string(64, 'g')), wp::kind_e::unknown);
}

TEST(WebPassword, ParseRejectsMalformedOrHuge) {
  const std::string salt16(32, 'a');
  const std::string key32(64, 'b');
  auto mk = [&](const std::string &params) {
    return "$scrypt$" + params + "$" + salt16 + "$" + key32;
  };
  EXPECT_TRUE(wp::parse(mk("ln=10,r=8,p=1")));
  EXPECT_FALSE(wp::parse(mk("ln=21,r=8,p=1")));  // N 超過上限
  EXPECT_FALSE(wp::parse(mk("ln=20,r=32,p=1")));  // 記憶體超過上限
  EXPECT_FALSE(wp::parse(mk("ln=10,r=8,p=17")));
  EXPECT_FALSE(wp::parse(mk("ln=0,r=8,p=1")));
  EXPECT_FALSE(wp::parse(mk("ln=10,r=0,p=1")));
  EXPECT_FALSE(wp::parse(mk("r=8,ln=10,p=1")));  // 順序固定
  EXPECT_FALSE(wp::parse(mk("ln=10,r=8")));
  EXPECT_FALSE(wp::parse(mk("ln=10,r=8,p=1,x=2")));
  EXPECT_FALSE(wp::parse(mk("ln=99999999999,r=8,p=1")));
  EXPECT_FALSE(wp::parse(mk("ln=-1,r=8,p=1")));
  EXPECT_FALSE(wp::parse("$scrypt$ln=10,r=8,p=1$" + salt16));
  EXPECT_FALSE(wp::parse("$scrypt$ln=10,r=8,p=1$abc$" + key32));  // 奇數長度
  EXPECT_FALSE(wp::parse("$scrypt$ln=10,r=8,p=1$" + std::string(8, 'a') + "$" + key32));  // 鹽太短
  EXPECT_FALSE(wp::parse("$scrypt$ln=10,r=8,p=1$" + salt16 + "$" + std::string(16, 'b')));  // 金鑰太短
}

TEST(WebPassword, UpgradeDecision) {
  // 較弱的參數驗證成功 → 要升級；跟預設一樣或更強 → 不升級（不會把比較新的 server 寫的強參數改弱）
  const auto weak = wp::make_hash("pw", k_fast);
  EXPECT_TRUE(wp::verify("pw", weak, "", wp::scrypt_params_t {11, 8, 1}).needs_upgrade);
  EXPECT_FALSE(wp::verify("pw", weak, "", k_fast).needs_upgrade);
  EXPECT_FALSE(wp::verify("pw", weak, "", wp::scrypt_params_t {9, 8, 1}).needs_upgrade);
  EXPECT_FALSE(wp::verify("wrong", weak, "", wp::scrypt_params_t {11, 8, 1}).needs_upgrade);
  EXPECT_TRUE(wp::weaker_than({15, 8, 1}, wp::k_default_params));
  EXPECT_FALSE(wp::weaker_than(wp::k_default_params, wp::k_default_params));
  EXPECT_FALSE(wp::weaker_than({16, 8, 3}, wp::k_default_params));
}

TEST(WebPasswordCache, HitOnlyWithSamePassword) {
  wp::verify_cache_t cache(5min, 30s, 4);
  const auto t0 = std::chrono::steady_clock::now();
  using L = wp::verify_cache_t::lookup_e;
  EXPECT_EQ(cache.lookup("admin", "pw", "admin", "H1", t0), L::miss);
  cache.store("admin", "pw", "admin", "H1", true, t0);
  EXPECT_EQ(cache.lookup("admin", "pw", "admin", "H1", t0 + 1s), L::ok);
  EXPECT_EQ(cache.lookup("admin", "pw2", "admin", "H1", t0 + 1s), L::miss);
  EXPECT_EQ(cache.lookup("admin", "", "admin", "H1", t0 + 1s), L::miss);
  EXPECT_EQ(cache.lookup("admin2", "pw", "admin", "H1", t0 + 1s), L::miss);
  // 帳號與密碼的分界不可混淆："ad"+"minpw" 不可命中 "admin"+"pw"
  EXPECT_EQ(cache.lookup("ad", "minpw", "admin", "H1", t0 + 1s), L::miss);
}

TEST(WebPasswordCache, ExpiresAndDoesNotSlide) {
  wp::verify_cache_t cache(5min, 30s, 4);
  const auto t0 = std::chrono::steady_clock::now();
  using L = wp::verify_cache_t::lookup_e;
  cache.store("admin", "pw", "admin", "H1", true, t0);
  EXPECT_EQ(cache.lookup("admin", "pw", "admin", "H1", t0 + 4min), L::ok);
  EXPECT_EQ(cache.lookup("admin", "pw", "admin", "H1", t0 + 5min), L::miss);  // 命中不延長
}

TEST(WebPasswordCache, CredentialChangeInvalidates) {
  wp::verify_cache_t cache(5min, 30s, 4);
  const auto t0 = std::chrono::steady_clock::now();
  using L = wp::verify_cache_t::lookup_e;
  cache.store("admin", "old", "admin", "H1", true, t0);
  cache.store("admin", "guess", "admin", "H1", false, t0);
  EXPECT_EQ(cache.lookup("admin", "guess", "admin", "H1", t0), L::bad);
  // 帳密換了（雜湊字串不同）：成功與失敗的紀錄都要失效
  EXPECT_EQ(cache.lookup("admin", "old", "admin", "H2", t0), L::miss);
  EXPECT_EQ(cache.lookup("admin", "guess", "admin", "H2", t0), L::miss);
  EXPECT_EQ(cache.size(), 0u);
  // 帳號換了也一樣
  cache.store("admin", "new", "admin", "H2", true, t0);
  EXPECT_EQ(cache.lookup("admin", "new", "root", "H2", t0), L::miss);
  cache.store("admin", "new", "admin", "H2", true, t0);
  cache.clear();
  EXPECT_EQ(cache.lookup("admin", "new", "admin", "H2", t0), L::miss);
}

TEST(WebPasswordCache, NegativeIsShortAndBounded) {
  wp::verify_cache_t cache(5min, 30s, 3);
  const auto t0 = std::chrono::steady_clock::now();
  using L = wp::verify_cache_t::lookup_e;
  cache.store("admin", "bad", "admin", "H1", false, t0);
  EXPECT_EQ(cache.lookup("admin", "bad", "admin", "H1", t0 + 29s), L::bad);
  EXPECT_EQ(cache.lookup("admin", "bad", "admin", "H1", t0 + 30s), L::miss);
  for (int i = 0; i < 10; ++i) {
    cache.store("admin", "x" + std::to_string(i), "admin", "H1", false, t0 + std::chrono::seconds(i));
  }
  EXPECT_LE(cache.size(), 3u);
  // 同一組重存只留一筆，結果以最新的為準
  cache.store("admin", "pw", "admin", "H1", false, t0);
  cache.store("admin", "pw", "admin", "H1", true, t0);
  EXPECT_EQ(cache.lookup("admin", "pw", "admin", "H1", t0), L::ok);
}
