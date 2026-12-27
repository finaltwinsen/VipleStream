/**
 * @file tests/unit/test_logdrop.cpp
 * @brief §LOGDROP：redact 的規則。改了遮法這裡會先失敗。
 * 上傳排程、退避與錯誤分類（logdrop_policy.h）的測試在 test_logdrop_policy.cpp，那份不需要 logdrop.cpp。
 */
#include "../tests_common.h"

#include <cstdint>
#include <string>
#include <utility>
#include <vector>

#include <src/logdrop.h>

namespace {
  std::string redacted(std::string_view text, std::vector<std::string> secrets = {}) {
    return logdrop::redact(text, secrets);
  }
}  // namespace

TEST(LogdropRedact, Ipv4PrivateAndPublic) {
  const std::pair<const char *, const char *> cases[] = {
    {"10.1.2.3", "10.1.x.x"},
    {"10.255.0.1", "10.255.x.x"},
    {"172.16.5.5", "172.16.x.x"},
    {"172.31.255.1", "172.31.x.x"},
    {"172.15.1.1", "<ip>"},
    {"172.32.1.1", "<ip>"},
    {"192.168.1.20", "192.168.x.x"},
    {"192.168.001.002", "192.168.x.x"},
    {"192.169.1.1", "<ip>"},
    {"100.64.0.1", "100.64.x.x"},
    {"100.127.255.1", "100.127.x.x"},
    {"100.63.1.1", "<ip>"},
    {"100.128.1.1", "<ip>"},
    {"169.254.10.20", "169.254.x.x"},
    {"169.253.1.1", "<ip>"},
    {"169.255.1.1", "<ip>"},
    {"1192.168.0.1", "1192.168.0.1"},
    {"127.0.0.1", "127.0.0.1"},
    {"127.1.2.3", "127.1.2.3"},
    {"127.255.255.254", "127.255.255.254"},
    {"0.0.0.0", "0.0.0.0"},
    {"0.0.0.1", "<ip>"},
    {"8.8.8.8", "<ip>"},
    {"1.2.3.4", "<ip>"},
    {"255.255.255.255", "<ip>"},
    {"256.1.2.3", "256.1.2.3"},
    {"192.168.1", "192.168.1"},
    {"192.168.1.1.5", "192.168.1.1.5"},
    {"192.168.1.1.", "192.168.1.1."},
    {".192.168.1.1", ".192.168.1.1"},
    {"x192.168.1.1y", "x192.168.x.xy"},
  };
  for (const auto &[in, expect] : cases) {
    EXPECT_EQ(redacted(in), std::string(expect)) << in;
  }
}

TEST(LogdropRedact, VersionsAndTimestampsStay) {
  const std::string line = "[2026-11-25 12:34:56.789]: Info: version 2.0.277 os 10.0.26300.1 uptime 12:34:56";
  EXPECT_EQ(redacted(line), line);
  EXPECT_EQ(redacted("2.0.277 10.1.2.3"), "2.0.277 10.1.x.x");
  EXPECT_EQ(redacted("10.0.26300.1 and 8.8.8.8"), "10.0.26300.1 and <ip>");
}

TEST(LogdropRedact, Ipv6) {
  EXPECT_EQ(redacted("::1"), "::1");
  EXPECT_EQ(redacted("1:2::3"), "<ipv6>");
  EXPECT_EQ(redacted("see ::1."), "see ::1.");
  EXPECT_EQ(redacted("::1%eth0"), "::1%eth0");
  EXPECT_EQ(redacted("addr=::1"), "addr=::1");
  EXPECT_EQ(redacted("fe80::1"), "<ipv6>");
  EXPECT_EQ(redacted("FE80::ABCD%eth0"), "<ipv6>");
  EXPECT_EQ(redacted("fe80::1."), "<ipv6>.");
  EXPECT_EQ(redacted("from 2001:db8::7. Next"), "from <ipv6>. Next");
  EXPECT_EQ(redacted("took 01:56:09.694 s"), "took 01:56:09.694 s");
  EXPECT_EQ(redacted("::ffff:10.1.2.3"), "<ipv6>");
  EXPECT_EQ(redacted("2001:db8::1"), "<ipv6>");
  EXPECT_EQ(redacted("2001:db8:85a3:0000:0000:8a2e:0370:7334"), "<ipv6>");
  EXPECT_EQ(redacted("::ffff:192.168.1.50"), "<ipv6>");
  EXPECT_EQ(redacted("::ffff:8.8.8.8"), "<ipv6>");
  EXPECT_EQ(redacted("::"), "<ipv6>");
  EXPECT_EQ(redacted("fade::beef"), "<ipv6>");
  // 八組全數字、沒有 ::：協定不當成 IPv6。
  EXPECT_EQ(redacted("0:0:0:0:0:0:0:1"), "0:0:0:0:0:0:0:1");
  // 前後接著字母就還在識別字裡，不能從中間切開。整段都是十六進位的 fade::beef 上面已遮。
  EXPECT_EQ(redacted("std::string"), "std::string");
  EXPECT_EQ(redacted("std::vector"), "std::vector");
  EXPECT_EQ(redacted("std::move"), "std::move");
  EXPECT_EQ(redacted("::string"), "::string");
  EXPECT_EQ(redacted("12:34:56"), "12:34:56");
}

TEST(LogdropRedact, Mac) {
  EXPECT_EQ(redacted("AA:BB:CC:DD:EE:FF"), "AA:BB:CC:xx:xx:xx");
  EXPECT_EQ(redacted("aa-bb-cc-dd-ee-ff"), "aa-bb-cc-xx-xx-xx");
  EXPECT_EQ(redacted("Ab:Cd:Ef:01:02:03"), "Ab:Cd:Ef:xx:xx:xx");
  EXPECT_EQ(redacted("12:34:56:78:90:12"), "12:34:56:xx:xx:xx");
  EXPECT_EQ(redacted("12:34:56"), "12:34:56");
  EXPECT_EQ(redacted("AA:BB:CC:DD:EE:FF:11"), "AA:BB:CC:DD:xx:xx:xx");  // 寧可多遮
  EXPECT_EQ(redacted("AA:BB-CC:DD:EE:FF"), "AA:BB-CC:DD:EE:FF");
  EXPECT_EQ(redacted("mac AA:BB:CC:DD:EE:FF."), "mac AA:BB:CC:xx:xx:xx.");
}

TEST(LogdropRedact, Email) {
  EXPECT_EQ(redacted("user@example.com"), "<email>");
  EXPECT_EQ(redacted("User.Name+tag@mail.example.co.uk"), "<email>");
  EXPECT_EQ(redacted("user@example.com."), "<email>.");
  EXPECT_EQ(redacted("(user@example.com)"), "(<email>)");
  EXPECT_EQ(redacted("a@b.c"), "a@b.c");
  EXPECT_EQ(redacted("8.8.8.8@example.com"), "<email>");
  EXPECT_EQ(redacted("8.8.8.8"), "<ip>");
}

TEST(LogdropRedact, ExtraSecrets) {
  EXPECT_EQ(redacted("Hello Alice", {"alice"}), "Hello <redacted>");
  EXPECT_EQ(redacted("aLiCe", {"Alice"}), "<redacted>");
  EXPECT_EQ(redacted("Al", {"Al"}), "Al");
  EXPECT_EQ(redacted("Bob and BOB", {"bob"}), "<redacted> and <redacted>");
  EXPECT_EQ(redacted("a.b axb", {"a.b"}), "<redacted> axb");
  EXPECT_EQ(redacted("MyPC-1", {"MyPC", "MyPC-1"}), "<redacted>");
  // 佔位字裡還有 act／red，不能再掃進去，否則會一直變長。
  EXPECT_EQ(redacted("red", {"red", "act", "dac"}), "<redacted>");
  // 位址先遮，名稱才遮。168 若先拿掉，剩下的片段就不再是 IP。
  EXPECT_EQ(redacted("192.168.1.20", {"168"}), "192.<redacted>.x.x");
  EXPECT_EQ(redacted("Hello Alice at 8.8.8.8", {"alice"}), "Hello <redacted> at <ip>");
}

TEST(LogdropRedact, EmptyAndLongLine) {
  EXPECT_EQ(redacted(""), "");
  std::string ones(100000, '1');
  const auto out = redacted(ones, {"111"});
  EXPECT_EQ(out.find("111"), std::string::npos);
  EXPECT_NE(out.find("<redacted>"), std::string::npos);

  std::string messy(20000, '1');
  messy.push_back('@');
  for (int i = 0; i < 5000; ++i) {
    messy += ".a";
  }
  EXPECT_EQ(redacted(messy), messy);
}

// §REVIEW-1205 U075#1：含空白的裝置名稱原本只遮第一個詞。
TEST(LogdropRedact, OwnerNameWithSpaces) {
  EXPECT_EQ(redacted("[VIPLE-MULTI] /launch denied - server in use by owner=Living Room PC caller_uuid=<unknown>"), "[VIPLE-MULTI] /launch denied - server in use by owner=<name> caller_uuid=<unknown>");
  EXPECT_EQ(redacted("takeover_param=1 prior_owner=Living Room PC"), "takeover_param=1 prior_owner=<name>");
  EXPECT_EQ(redacted("prior_owner=Living Room PC\nnext line owner=A B\r\nlast"), "prior_owner=<name>\nnext line owner=<name>\r\nlast");
  EXPECT_EQ(redacted("releasing owner=My Pixel 5 uuid=ABCD"), "releasing owner=<name> uuid=ABCD");
  EXPECT_EQ(redacted("queued token=t owner=Kid's iPad (2) file=a.txt"), "queued token=t owner=<name> file=a.txt");
  EXPECT_EQ(redacted("owner=Pad\tadmin=1"), "owner=<name>\tadmin=1");
  EXPECT_EQ(redacted("owner=Living Room   admin=1"), "owner=<name>   admin=1");
  // 行尾的空白留在名稱外面
  EXPECT_EQ(redacted("owner=Living Room  \nx"), "owner=<name>  \nx");
  // 原本就對的情況不變
  EXPECT_EQ(redacted("owner=PC admin=1"), "owner=<name> admin=1");
  EXPECT_EQ(redacted("owner=AB"), "owner=<name>");
  EXPECT_EQ(redacted("owner= admin=1"), "owner= admin=1");
  EXPECT_EQ(redacted("owner="), "owner=");
  EXPECT_EQ(redacted("coowner=Bob Lee x=1"), "coowner=Bob Lee x=1");
  // 名稱裡的「=」前面不是識別字就不算下一個欄位
  EXPECT_EQ(redacted("owner=a = b admin=1"), "owner=<name> admin=1");
  // 名稱本身另外是祕密字時，結果裡不能留下任何一段
  const auto out = redacted("owner=Living Room PC caller_uuid=x", {"Living Room PC"});
  EXPECT_EQ(out.find("Room"), std::string::npos);
  EXPECT_EQ(out.find("PC"), std::string::npos);
}

// §REVIEW-1205 U075#1：Windows 使用者目錄名稱含空白。
TEST(LogdropRedact, UserDirWithSpaces) {
  EXPECT_EQ(redacted(R"(target=C:\Users\John Doe\Downloads\a.zip)"), R"(target=C:\Users\<user>\Downloads\a.zip)");
  // 先放進變數：gtest 會把巨集引數字串化，MSVC 把 raw string 裡的 \x 當成十六進位跳脫而編不過（C2153）
  const std::string open_in = R"(open "C:\Users\John Q Doe\AppData\x.log" failed)";
  const std::string open_out = R"(open "C:\Users\<user>\AppData\x.log" failed)";
  EXPECT_EQ(redacted(open_in), open_out);
  EXPECT_EQ(redacted("C:/Users/John Doe/x"), "C:/Users/<user>/x");
  EXPECT_EQ(redacted(R"(profile C:\Users\John Doe)"), R"(profile C:\Users\<user>)");
  EXPECT_EQ(redacted("profile C:\\Users\\John Doe\nnext"), "profile C:\\Users\\<user>\nnext");
  EXPECT_EQ(redacted(R"(dir="C:\Users\John Doe" size=3)"), R"(dir="C:\Users\<user>" size=3)");
  EXPECT_EQ(redacted(R"(dir=C:\Users\John Doe size=3)"), R"(dir=C:\Users\<user> size=3)");
  // 沒有空白的名稱照舊
  EXPECT_EQ(redacted(R"(C:\Users\john\AppData)"), R"(C:\Users\<user>\AppData)");
  EXPECT_EQ(redacted(R"(c:\users\JOHN)"), R"(c:\users\<user>)");
  EXPECT_EQ(redacted(R"(C:\Users\john size=3)"), R"(C:\Users\<user> size=3)");
  EXPECT_EQ(redacted("/home/alice/.config/x"), "/home/<user>/.config/x");
  // /home/ 的名稱不會有空白：後面的字留著
  EXPECT_EQ(redacted("/home/alice is here"), "/home/<user> is here");
  // 後面沒有名稱
  EXPECT_EQ(redacted("/home/"), "/home/");
  EXPECT_EQ(redacted("see /Users/ for details"), "see /Users/ for details");
  EXPECT_EQ(redacted(R"(C:\Users\)"), R"(C:\Users\)");
  EXPECT_EQ(redacted(R"(C:\Users\\x)"), R"(C:\Users\\x)");
  // 檔名不能用的字元結束名稱：路徑後面的錯誤說明留著
  EXPECT_EQ(redacted(R"(C:\Users\john: Permission denied)"), R"(C:\Users\<user>: Permission denied)");
  EXPECT_EQ(redacted(R"(C:\Users\John Doe: Permission denied)"), R"(C:\Users\<user>: Permission denied)");
  EXPECT_EQ(redacted(R"(cannot open C:\Users\John Doe | retry)"), R"(cannot open C:\Users\<user> | retry)");
}

// §REVIEW-1205 U075#1：名稱後面一長段空白不可以是平方時間（每個空白各往後掃一次的寫法，8 萬個空白要好幾秒）。
TEST(LogdropRedact, LongBlankRunAfterName) {
  const std::string blanks(400000, ' ');
  EXPECT_EQ(redacted("owner=Pad" + blanks + "tail\nnext"), "owner=<name>\nnext");
  EXPECT_EQ(redacted("owner=Pad" + blanks + "admin=1"), "owner=<name>" + blanks + "admin=1");
  EXPECT_EQ(redacted(R"(C:\Users\john)" + blanks + "tail\nnext"), R"(C:\Users\<user>)" "\nnext");
  EXPECT_EQ(redacted(R"(C:\Users\john)" + blanks + "\nnext"), R"(C:\Users\<user>)" + blanks + "\nnext");
}

// §REVIEW-1224 S4v-2：憑證樣子的欄位。主力是不寫進 log，這是第二道。
TEST(LogdropRedact, CredentialFields) {
  const std::pair<const char *, const char *> cases[] = {
    {R"([curl.exe -H "Authorization: Bearer abcdef0123" http://nas/on])", R"([curl.exe -H "Authorization: <redacted>" http://nas/on])"},
    {"header Bearer abcdef0123456789 end", "header Bearer <redacted> end"},
    {"net use X: --password hunter2 done", "net use X: --password <redacted> done"},
    {R"(run --password "hunter 2" done)", R"(run --password "<redacted>" done)"},
    {"DB_PASSWORD=hunter2 x=1", "DB_PASSWORD=<redacted> x=1"},
    {R"({"password": "hunter 2", "n": 1})", R"({"password": "<redacted>", "n": 1})"},
    {"api_key=k1&mode=2", "api_key=<redacted>&mode=2"},
    {"token=0123456789abcdef x", "token=<redacted> x"},
    {"[steam.exe -login someone] running", "[steam.exe -login <redacted> running"},
    {"SUCCESS ActiveUser=123456 account=some one persona=Some One", "SUCCESS ActiveUser=<redacted> account=<name> persona=<name>"},
    {" target account=someone (steam_id3=123456), current=0", " target account=<name> current=0"},
    {"state=logging_in msg=Logging in as someone\xe2\x80\xa6", "state=logging_in msg=Logging in as <name>\xe2\x80\xa6"},
    {"ActiveUser \xe2\x86\x92 '12345' (target=67890)", "ActiveUser \xe2\x86\x92 '<redacted>' (target=<redacted>)"},
    {"auto-login failed", "auto-login failed"},
    // 再遮一次結果相同
    {"password=<redacted> token=<redacted>", "password=<redacted> token=<redacted>"},
  };
  for (const auto &[in, expect] : cases) {
    EXPECT_EQ(redacted(in), expect) << in;
    EXPECT_EQ(redacted(redacted(in)), expect) << in;
  }
}

TEST(LogdropRedact, CredentialLookalikesStay) {
  // 我們自己的 log：傳輸只印前 8 碼，留著才對得起同一次傳輸；沒有值的不動
  for (const char *const text : {
         "[VIPLE-XFER] chunk done token=0a1b2c3d... segs=4 bytes=100",
         "[VIPLE-MPQUIC] token=ok password= x",
         "the bearer path, a secret, an authorization failure",
         "Authorization -- CREDENTIALS REDACTED",
         "tokens=12345678901234567890",
       }) {
    EXPECT_EQ(redacted(text), text);
  }
}

TEST(LogdropRedact, UrlCredentialsAndQuery) {
  const std::pair<const char *, const char *> cases[] = {
    {"open https://me:hunter2@example.test/a/b?key=abc&x=1 now", "open https://<redacted>@example.test/a/b?<query> now"},
    {"open 'https://example.test/hook?t=abc'", "open 'https://example.test/hook?<query>'"},
    {"wss://192.168.1.20:443/x", "wss://192.168.x.x:443/x"},
    {"https://me:pw@192.168.1.20/x?y=8.8.8.8", "https://<redacted>@192.168.x.x/x?<query>"},
    {"steam://rungameid/10", "steam://rungameid/10"},
    {"really? yes: a ? b", "really? yes: a ? b"},
    {"https://example.test/? next", "https://example.test/? next"},
    {"https://", "https://"},
  };
  for (const auto &[in, expect] : cases) {
    EXPECT_EQ(redacted(in), expect) << in;
    EXPECT_EQ(redacted(redacted(in)), expect) << in;
  }
}

TEST(LogdropRedact, CredentialScanIsBounded) {
  std::string slashes;
  for (int i = 0; i < 60000; ++i) {
    slashes += "://";
  }
  EXPECT_EQ(redacted(slashes), slashes);
  std::string tokens;
  for (int i = 0; i < 60000; ++i) {
    tokens += "token=";
  }
  EXPECT_LT(redacted(tokens).size(), tokens.size());
}

// §LOG-SHORT-NAME：短名稱只遮整詞；中文與底線相連照樣遮
TEST(LogdropRedact, ShortNameOnlyMasksWholeWords) {
  EXPECT_EQ(redacted("session=3 essio-pc essio_x", {"essio"}), "session=3 <redacted>-pc <redacted>_x");
  EXPECT_EQ(redacted("\u4f7f\u7528\u8005essio\u767b\u5165", {"essio"}), "\u4f7f\u7528\u8005<redacted>\u767b\u5165");
  EXPECT_EQ(redacted("johnny2 host", {"johnny"}), "<redacted>2 host");
}

#ifdef SUNSHINE_TESTS
TEST(LogdropSummary, VrCompatField) {
  const std::string body =
    "CLIENT CONNECTED\n"
    "[VIPLE-VR-COMPAT] outcome appid=488310 build=16754321 os=win shim=opencomposite "
    "first=dual final=runtime result=fallback checks=dual_not_splitting streamed=20 fps=- split=- gpus=2 pair=single\n";
  const std::string summary = logdrop::build_summary_for_test("", body, true);
  EXPECT_NE(summary.find("sessions=1"), std::string::npos) << summary;
  EXPECT_NE(summary.find("vrCompat=488310:runtime:fallback"), std::string::npos) << summary;
}
#endif
