// 配對碼與裝置檔（docs/specs/browser_streaming.md §3、§4）
#include "auth.h"
#include "check.h"
#include "log.h"
#include "util.h"

#include <filesystem>
#include <fstream>
#include <nlohmann/json.hpp>

using namespace gw;
using result_e = auth_t::pair_result_e;
namespace fs = std::filesystem;

namespace {
  void write(const fs::path &p, const std::string &s) {
    std::ofstream {p, std::ios::binary} << s;
  }

  void new_code(const fs::path &dir, const std::string &code, int64_t expires) {
    const auto salt = random_bytes(16);
    const std::string prefix {salt.begin(), salt.end()};
    write(dir / "pair.json", nlohmann::json {{"salt", to_hex(salt)}, {"hash", sha256_hex(prefix + code)}, {"expires", expires}, {"tries", 0}}.dump());
  }
}  // namespace

int main(int, char **argv) {
  log::set_level(9);
  const fs::path dir = fs::path {argv[1]} / "state";
  fs::remove_all(dir);
  auth_t a {dir};
  CHECK(fs::is_directory(dir / "devices"));

  // 沒有配對碼、格式不對
  CHECK(a.pair("12345678", "x", 1000).result == result_e::invalid);
  CHECK(a.pair("1234567", "x", 1000).result == result_e::bad_request);
  CHECK(a.pair("1234567a", "x", 1000).result == result_e::bad_request);

  // 成功、用過失效
  new_code(dir, "12345678", 2000);
  CHECK(a.pair("87654321", "x", 1001).result == result_e::invalid);
  const auto ok = a.pair("12345678", "Car", 1002);
  CHECK(ok.result == result_e::ok);
  CHECK(ok.cookie.size() == 81);
  CHECK(!fs::exists(dir / "pair.json"));
  CHECK(a.pair("12345678", "x", 1003).result == result_e::invalid);

  // 登入
  const auto d = a.authenticate(ok.cookie, 1010);
  CHECK(d && d->name == "Car" && d->id == ok.cookie.substr(0, 16));
  auto wrong = ok.cookie;
  wrong.back() = wrong.back() == '0' ? '1' : '0';
  CHECK(!a.authenticate(wrong, 1010));
  CHECK(!a.authenticate("", 1010));
  CHECK(!a.authenticate("../../../../pair." + std::string(64, 'a'), 1010));
  CHECK(!a.authenticate(std::string(16, 'a') + "." + std::string(64, 'a'), 1010));
  // 檔案裡只有雜湊
  const auto file = dir / "devices" / (d->id + ".json");
  const auto text = read_file(file, 4096).value();
  CHECK(text.find(ok.cookie.substr(17)) == std::string::npos);
  // 最後使用時間：一分鐘內不寫，之後才寫
  CHECK(nlohmann::json::parse(text)["lastSeen"] == 1002);
  CHECK(a.authenticate(ok.cookie, 1100).has_value());
  CHECK(nlohmann::json::parse(read_file(file, 4096).value())["lastSeen"] == 1100);

  // 更新時間是原地寫：檔案被改短（少了欄位）也不會留下壞掉的內容，而且檔案不在時絕不建立
  write(file, text + std::string(300, ' '));
  CHECK(a.authenticate(ok.cookie, 1160).has_value());
  CHECK(nlohmann::json::parse(read_file(file, 4096).value())["lastSeen"] == 1160);
  CHECK(!overwrite_existing(dir / "devices" / "nothing.json", "x"));
  CHECK(!fs::exists(dir / "devices" / "nothing.json"));

  // 撤銷
  CHECK(a.exists(d->id));
  fs::remove(file);
  CHECK(!a.exists(d->id));
  CHECK(!a.authenticate(ok.cookie, 1200));
  CHECK(!fs::exists(file));
  CHECK(!a.exists("../pair"));

  // 過期
  new_code(dir, "11112222", 2000);
  CHECK(a.pair("11112222", "x", 2000).result == result_e::invalid);
  CHECK(!fs::exists(dir / "pair.json"));

  // 錯 5 次：只對這個來源作廢，第 6 次就算對也不行；別人照樣配得到
  new_code(dir, "11112222", 9000);
  for (int i = 0; i < 5; ++i) {
    CHECK(a.pair("00000000", "x", 3000 + i, "bad").result == result_e::invalid);
  }
  CHECK(fs::exists(dir / "pair.json"));
  CHECK(a.pair("11112222", "x", 3006, "bad").result == result_e::invalid);
  // 每分鐘 10 次也是各算各的（這一分鐘已經 6 次）
  for (int i = 0; i < 4; ++i) {
    CHECK(a.pair("00000000", "x", 3010, "bad").result == result_e::invalid);
  }
  CHECK(a.pair("00000000", "x", 3011, "bad").result == result_e::rate_limited);
  CHECK(a.pair("11112222", "x", 3011, "good").result == result_e::ok);
  // 產生新的配對碼就重新算
  new_code(dir, "33334444", 9000);
  CHECK(a.pair("33334444", "x", 3100, "bad").result == result_e::ok);

  // 有人每 6 秒亂送一次，不影響後來產生的配對碼
  for (int i = 0; i < 100; ++i) {
    CHECK(a.pair("00000000", "x", 4000 + i * 6, "bad").result == result_e::invalid);
    if (i == 50) {
      new_code(dir, "66667777", 9000);
    }
  }
  CHECK(a.pair("66667777", "x", 4600, "good").result == result_e::ok);

  // 全體上限：認不出來源的，與換著來源猜的，加起來一分鐘 120 次
  for (int i = 0; i < 200; ++i) {
    CHECK(a.pair("00000000", "x", 5000).result == result_e::invalid);  // 沒有配對碼時不扣
  }
  new_code(dir, "88889999", 9000);
  for (int i = 0; i < 120; ++i) {
    CHECK(a.pair("00000000", "x", 5001, i % 2 ? "" : "s" + std::to_string(i)).result == result_e::invalid);
  }
  CHECK(a.pair("88889999", "x", 5002, "good").result == result_e::rate_limited);
  CHECK(a.pair("88889999", "x", 5061, "good").result == result_e::ok);

  // 換著 /64 猜：同一個 /48 一分鐘最多扣 20 次，別處的人照樣配得到；過一分鐘同一個 /48 的人也可以再試（不作廢）
  const auto at = [](int net, int i) {
    return "2001:db8:" + std::to_string(net) + ":" + std::to_string(1000 + i) + "::/64";
  };
  new_code(dir, "10101010", 9000);
  int counted = 0;
  for (int i = 0; i < 300; ++i) {
    counted += a.pair("00000000", "x", 5200, at(1, i)).result == result_e::invalid;
  }
  CHECK(counted == 20);
  CHECK(a.pair("10101010", "x", 5200, "2001:db9:1:1::/64").result == result_e::ok);
  new_code(dir, "10101010", 9000);
  CHECK(a.pair("10101010", "x", 5260, at(1, 999)).result == result_e::ok);
  // 換著 /48：寬一點，一樣用不完全體的
  new_code(dir, "10101010", 9000);
  counted = 0;
  for (int i = 0; i < 300; ++i) {
    counted += a.pair("00000000", "x", 5400, at(1000 + i, 1)).result == result_e::invalid;
  }
  CHECK(counted == 40);
  CHECK(a.pair("10101010", "x", 5400, "2001:db9:1:1::/64").result == result_e::ok);
  // 一般家庭：同一個 /64 的人打錯四次再打對
  new_code(dir, "10101010", 9000);
  for (int i = 0; i < 4; ++i) {
    CHECK(a.pair("00000000", "x", 5500, at(1, 1)).result == result_e::invalid);
  }
  CHECK(a.pair("10101010", "x", 5500, at(1, 1)).result == result_e::ok);
  // 內網對端沒有代理標頭（可能是路由器後面的所有人）：別人猜錯不會讓這組碼作廢，也用不完全體的
  new_code(dir, "10101010", 9000);
  counted = 0;
  for (int i = 0; i < 300; ++i) {
    counted += a.pair("00000000", "x", 5600, "192.168.1.1").result == result_e::invalid;
  }
  CHECK(counted == 60);
  CHECK(a.pair("10101010", "x", 5600, "192.0.2.7").result == result_e::ok);
  new_code(dir, "10101010", 9000);
  CHECK(a.pair("10101010", "x", 5660, "192.168.1.1").result == result_e::ok);
  // 6 位數一樣，而且兩種碼合算
  counted = 0;
  for (int i = 0; i < 300; ++i) {
    counted += a.admit_otp(5800, at(1, i)) == result_e::ok;
  }
  CHECK(counted == 20);
  CHECK(a.admit_otp(5800, "2001:db9:1:1::/64") == result_e::ok);
  new_code(dir, "10101010", 9000);
  CHECK(a.pair("10101010", "x", 5800, at(1, 999)).result == result_e::rate_limited);
  CHECK(a.pair("10101010", "x", 5861, at(1, 999)).result == result_e::ok);

  // 驗證器的 6 位數：這裡只管次數，對不對由 server 說
  CHECK(auth_t::is_otp("012345"));
  for (const char *bad : {"", "12345", "1234567", "12345678", "12345a", " 12345"}) {
    CHECK(!auth_t::is_otp(bad));
  }
  CHECK(a.pair("123456", "x", 6000, "otp").result == result_e::bad_request);  // 6 位永遠不會拿去跟配對碼比
  for (int i = 0; i < 10; ++i) {
    CHECK(a.admit_otp(6000 + i, "otp") == result_e::ok);
  }
  CHECK(a.admit_otp(6010, "otp") == result_e::rate_limited);
  CHECK(a.admit_otp(6010, "other") == result_e::ok);
  CHECK(a.admit_otp(6060, "otp") == result_e::ok);
  // 同一個來源換一種碼也是同一個額度
  new_code(dir, "12121212", 9000);
  for (int i = 0; i < 10; ++i) {
    CHECK(a.admit_otp(6130, "otp") == result_e::ok);
  }
  CHECK(a.pair("12121212", "x", 6131, "otp").result == result_e::rate_limited);
  // 全體的上限各算各的：有人換著來源亂試 6 位數，配對碼照樣能用
  for (int i = 0; i < 120; ++i) {
    CHECK(a.admit_otp(6200, "o" + std::to_string(i)) == result_e::ok);
  }
  CHECK(a.admit_otp(6200, "fresh") == result_e::rate_limited);
  CHECK(a.pair("12121212", "x", 6201, "good").result == result_e::ok);
  const auto by_otp = a.add_device("Phone", 6300);
  CHECK(by_otp.result == result_e::ok && a.authenticate(by_otp.cookie, 6301)->name == "Phone");

  // 撤銷。檔案刪不掉（這裡用不是空的資料夾裝成那樣）要說失敗，而且那個 cookie 馬上不能用，之後刪得掉就補刪
  const auto stuck = dir / "devices" / (by_otp.cookie.substr(0, 16) + ".json");
  const auto saved = read_file(stuck, 4096).value();
  fs::remove(stuck);
  fs::create_directories(stuck / "x");
  CHECK(!a.revoke(by_otp.cookie.substr(0, 16)));
  CHECK(!a.retry_revoked());
  fs::remove_all(stuck);
  write(stuck, saved);
  CHECK(!a.authenticate(by_otp.cookie, 6302) && !a.exists(by_otp.cookie.substr(0, 16)));
  CHECK(a.retry_revoked() && !fs::exists(stuck));
  const auto gone = a.add_device("Tablet", 6303);
  CHECK(a.revoke(gone.cookie.substr(0, 16)) && !a.authenticate(gone.cookie, 6304));
  CHECK(a.revoke(gone.cookie.substr(0, 16)) && a.revoke("../pair"));  // 已經不在了也算成功

  // 壞掉的檔案
  write(dir / "pair.json", "{");
  CHECK(a.pair("55556666", "x", 3300).result == result_e::invalid);
  write(dir / "pair.json", R"({"salt":"zz","hash":"","expires":9000,"tries":0})");
  CHECK(a.pair("55556666", "x", 3301).result == result_e::invalid);

  // 頁面回報的紀錄：網址、換行與非英數字元都不可以原樣進 log
  CHECK(clean_note("link lost closed-1006 attempt=1 (3.2 s ago)") == "link lost closed-1006 attempt=1 (3.2 s ago)");
  CHECK(clean_note("https://a.b/c\n\"x\"") == "https:??a.b?c??x?");
  CHECK(clean_note(std::string(1000, 'a')).size() == 240);

  fs::remove_all(dir);
  return report("auth");
}
