// §RELAY-AUTH：經 relay 代理的 HTTP 請求簽章參數解析與一次性 nonce（relay_auth.cpp）。
// 對應 TODO C 節「經中繼開場」的 relay 代理請求：/launch、/resume 等要由配對 client 簽章，
// 不簽章或重放的請求要被擋下。只測純邏輯，不開網路、不寫檔。
// 用法：bash build.sh
#include "../../../Sunshine/src/relay_auth.h"

#include <chrono>
#include <cstdio>
#include <string>

namespace {
  int g_failed = 0;
  int g_checks = 0;
#define CHECK(cond)                                                   \
  do {                                                                \
    ++g_checks;                                                       \
    if (!(cond)) {                                                    \
      std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);     \
      ++g_failed;                                                     \
    }                                                                 \
  } while (0)

  const std::string kNonce(64, 'a');
  const std::string kCert(64, 'b');
  const std::string kSig(20, 'c');

  std::string signedPath(const std::string &target, const std::string &nonce = kNonce, const std::string &cert = kCert,
                         const std::string &sig = kSig) {
    return target + (target.find('?') == std::string::npos ? "?" : "&") + "viplerelay_nonce=" + nonce +
           "&viplerelay_cert=" + cert + "&viplerelay_sig=" + sig;
  }
}  // namespace

int main() {
  using namespace relay_auth;

  // 沒帶簽章參數：不是簽章要求，照一般路徑處理
  {
    const auto p = split_signed_path("/launch?appid=1");
    CHECK(!p.present && !p.well_formed);
    CHECK(split_signed_path("").present == false);
    CHECK(split_signed_path("/serverinfo").present == false);
  }

  // 帶三個參數、順序正確、在路徑尾端：拆出 target、nonce、憑證指紋與二進位簽章
  {
    const auto path = signedPath("/launch?appid=7&rikeyid=3");
    const auto p = split_signed_path(path);
    CHECK(p.present && p.well_formed);
    CHECK(p.target == "/launch?appid=7&rikeyid=3");
    CHECK(p.nonce == kNonce);
    CHECK(p.cert_fingerprint == kCert);
    CHECK(p.signature == std::string(10, '\xcc'));
    CHECK(p.target.find("viplerelay_") == std::string::npos);
    // 大寫 hex 也接受，指紋與 nonce 轉小寫比對
    std::string upperN = kNonce;
    std::string upperC = kCert;
    for (auto &c : upperN) c = 'A';
    for (auto &c : upperC) c = 'B';
    const auto q = split_signed_path(signedPath("/resume", upperN, upperC, "ABCD"));
    CHECK(q.present && q.well_formed);
    CHECK(q.nonce == kNonce && q.cert_fingerprint == kCert);
    CHECK(q.signature == std::string("\xab\xcd", 2));
  }

  // 格式不對：順序、缺少、多餘、空值、結尾 &、非 hex、長度錯、target 不是 / 開頭
  {
    const auto bad = [](const std::string &p) {
      const auto r = split_signed_path(p);
      CHECK(r.present);
      CHECK(!r.well_formed);
    };
    bad("/launch?viplerelay_cert=" + kCert + "&viplerelay_nonce=" + kNonce + "&viplerelay_sig=" + kSig);
    bad("/launch?viplerelay_nonce=" + kNonce + "&viplerelay_sig=" + kSig);
    bad("/launch?viplerelay_nonce=" + kNonce + "&viplerelay_cert=" + kCert);
    bad("/launch?viplerelay_nonce=" + kNonce + "&viplerelay_cert=" + kCert + "&viplerelay_sig=" + kSig + "&x=1");
    bad("/launch?viplerelay_nonce=" + kNonce + "&viplerelay_cert=" + kCert + "&viplerelay_sig=" + kSig + "&");
    bad("/launch?viplerelay_nonce=&viplerelay_cert=" + kCert + "&viplerelay_sig=" + kSig);
    bad("/launch?viplerelay_nonce=" + std::string(62, 'a') + "&viplerelay_cert=" + kCert + "&viplerelay_sig=" + kSig);
    bad("/launch?viplerelay_nonce=" + std::string(63, 'g') + "&viplerelay_cert=" + kCert + "&viplerelay_sig=" + kSig);
    bad("/launch?viplerelay_nonce=" + kNonce + "&viplerelay_cert=" + std::string(62, 'b') + "&viplerelay_sig=" + kSig);
    bad("/launch?viplerelay_nonce=" + kNonce + "&viplerelay_cert=" + kCert + "&viplerelay_sig=" + std::string(3, 'c'));
    bad("/launch?viplerelay_nonce=" + kNonce + "&viplerelay_cert=" + kCert + "&viplerelay_sig=" +
        std::string(kMaxSignatureBytes * 2 + 2, 'c'));
    bad("?viplerelay_nonce=" + kNonce + "&viplerelay_cert=" + kCert + "&viplerelay_sig=" + kSig);
    // 參數前面可以有一般查詢，且 target 要留著它們（client 簽的是完整路徑）
    const auto ok = split_signed_path(signedPath("/serverinfo?uniqueid=abc"));
    CHECK(ok.well_formed && ok.target == "/serverinfo?uniqueid=abc");
    // 非 / 開頭（例如完整網址）不算 well_formed
    const auto url = split_signed_path(signedPath("https://host/launch"));
    CHECK(url.present && !url.well_formed);
  }

  CHECK(message("uuid-1", "nonce-x", "/launch?appid=9") ==
        "VIPLE-RELAY-AUTH-1\nuuid-1\nnonce-x\n/launch?appid=9");

  // nonce 金鑰：格式、MAC、有效期、重放與容量
  using clock = nonce_book_t::clock;
  const auto t0 = clock::time_point(std::chrono::seconds(100000));
  {
    nonce_book_t book("0123456789abcdef0123456789abcdef");
    const auto n = book.issue(t0);
    CHECK(n.size() == 64);
    for (char c : n) CHECK((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'));
    CHECK(book.check(n, t0) == nonce_check_e::ok);
    CHECK(book.check(n, t0 + std::chrono::seconds(120)) == nonce_check_e::ok);
    CHECK(book.check(n, t0 + std::chrono::seconds(120) + std::chrono::milliseconds(1)) == nonce_check_e::expired);
    CHECK(book.check(n, t0 - std::chrono::milliseconds(1)) == nonce_check_e::expired);
    CHECK(book.consume(n, t0) == nonce_check_e::ok);
    CHECK(book.check(n, t0) == nonce_check_e::replayed);
    CHECK(book.consume(n, t0) == nonce_check_e::replayed);
    // 有效期過後舊紀錄清掉；新的 nonce 仍可用
    const auto n2 = book.issue(t0 + std::chrono::seconds(300));
    CHECK(n2 != n);
    CHECK(book.consume(n2, t0 + std::chrono::seconds(300)) == nonce_check_e::ok);

    // 錯誤金鑰／竄改／格式錯都各自分類且不能 consume
    nonce_book_t other("fedcba9876543210fedcba9876543210");
    CHECK(other.check(n2, t0 + std::chrono::seconds(300)) == nonce_check_e::bad_mac);
    std::string tampered = n2;
    tampered[10] = tampered[10] == '0' ? '1' : '0';
    CHECK(book.check(tampered, t0 + std::chrono::seconds(300)) == nonce_check_e::bad_mac);
    CHECK(book.check(std::string(63, 'a'), t0) == nonce_check_e::malformed);
    CHECK(book.check(std::string(64, 'z'), t0) == nonce_check_e::malformed);
    CHECK(book.consume(tampered, t0) == nonce_check_e::bad_mac);

    // 空金鑰：不發 nonce，任何輸入都是 bad_mac（不是 ok）
    nonce_book_t empty("");
    CHECK(empty.issue(t0).empty());
    CHECK(empty.check(n, t0) == nonce_check_e::bad_mac);
    CHECK(std::string(to_string(nonce_check_e::ok)) == "ok");
    CHECK(std::string(to_string(nonce_check_e::replayed)) == "replayed");
    CHECK(std::string(to_string(nonce_check_e::full)) == "full");
    CHECK(std::string(to_string(static_cast<nonce_check_e>(99))) == "unknown");
  }

  // 容量：有效期內最多記 kMaxUsedNonces 個；第 1025 個 check 還可以、consume 回 full
  {
    nonce_book_t book("key-for-capacity-tests-01234567");
    std::string extra;
    for (std::size_t i = 0; i < kMaxUsedNonces; ++i) {
      const auto n = book.issue(t0);
      CHECK(book.consume(n, t0) == nonce_check_e::ok);
      if (i == 0) extra = book.issue(t0);
    }
    // extra 是第 1025 個未被用過的 nonce：check 不記錄所以 ok，consume 因為已滿回 full
    CHECK(book.check(extra, t0) == nonce_check_e::ok);
    CHECK(book.consume(extra, t0) == nonce_check_e::full);
    // 舊的用過紀錄過期清掉之後就能再收新的 nonce
    const auto fresh = book.issue(t0 + std::chrono::seconds(130));
    CHECK(book.consume(fresh, t0 + std::chrono::seconds(130)) == nonce_check_e::ok);
  }

  CHECK(cert_fingerprint(nullptr).empty());

  std::printf("relay_auth: %d checks, %d failure(s)\n", g_checks, g_failed);
  return g_failed ? 1 : 0;
}
