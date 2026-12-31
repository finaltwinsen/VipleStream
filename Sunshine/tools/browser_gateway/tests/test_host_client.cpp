// server 回應的解析，以及對一個假 server 真的打 HTTP（127.0.0.1）
#include "check.h"
#include "codec_info.h"
#include "host_client.h"
#include "log.h"

#include <boost/asio.hpp>
#include <thread>

using namespace gw;
using boost::asio::ip::tcp;

namespace {
  std::string xml(const std::string &attributes, const std::string &body) {
    return R"(<?xml version="1.0" encoding="utf-8"?><root )" + attributes + ">" + body + "</root>";
  }

  const std::string ok_status = R"(status_code="200")";

  /// 依序回應；記下收到的要求
  struct fake_server_t {
    boost::asio::io_context io;
    tcp::acceptor acceptor {io, tcp::endpoint {boost::asio::ip::address_v4::loopback(), 0}};
    std::vector<std::string> replies;
    std::vector<std::string> requests;
    std::thread thread;

    explicit fake_server_t(std::vector<std::string> r):
        replies {std::move(r)} {
      thread = std::thread {[this] {
        for (const auto &body : replies) {
          tcp::socket s {io};
          acceptor.accept(s);
          std::string req;
          boost::system::error_code ec;
          boost::asio::read_until(s, boost::asio::dynamic_buffer(req), "\r\n\r\n", ec);
          requests.push_back(req);
          if (!body.empty()) {
            boost::asio::write(s, boost::asio::buffer("HTTP/1.1 200 OK\r\nContent-Length: " + std::to_string(body.size()) + "\r\n\r\n" + body), ec);
          }
        }
      }};
    }
  };
}  // namespace

int main() {
  log::set_level(9);
  const auto info_xml = xml(ok_status, "<hostname>PC</hostname><appversion>7.1.431.-1</appversion><GfeVersion>3.23.0.74</GfeVersion><ServerCodecModeSupport>65793</ServerCodecModeSupport><currentgame>5</currentgame><SessionOwnerUuid>u</SessionOwnerUuid><SessionOwnerName>A &amp; B</SessionOwnerName><SessionOwnedByCaller>0</SessionOwnedByCaller>");
  const auto info = parse_server_info(info_xml);
  CHECK(info && info->hostname == "PC" && info->codec_mode_support == 0x10101 && info->current_app == 5 && info->has_owner && !info->owned && info->owner_name == "A & B");
  CHECK(info && info->display_w == 0 && !info->soft_encoder);
  const auto screen = parse_server_info(xml(ok_status, "<hostname>PC</hostname><DisplayMode><Width>1920</Width><Height>1080</Height><RefreshRate>30</RefreshRate></DisplayMode><DisplayMode><Width>1920</Width><Height>1080</Height><RefreshRate>60</RefreshRate></DisplayMode><SoftwareEncoder>1</SoftwareEncoder>"));
  CHECK(screen && screen->display_w == 1920 && screen->display_h == 1080 && screen->display_hz == 60 && screen->soft_encoder);
  const auto normal = parse_server_info(xml(ok_status, "<hostname>PC</hostname><VipleStreamInput>1</VipleStreamInput>"));
  CHECK(normal && !normal->keys_off && !normal->mouse_off && !normal->pad_off);
  const auto muted = parse_server_info(xml(ok_status, "<hostname>PC</hostname><VipleStreamInput>13</VipleStreamInput>"));
  CHECK(muted && !muted->keys_off && muted->mouse_off && muted->pad_off);
  CHECK(!parse_server_info(""));
  CHECK(!parse_server_info("<root"));
  CHECK(!parse_server_info(xml(R"(status_code="401")", "")));
  CHECK(!parse_server_info("<html/>"));

  const auto apps = parse_app_list(xml(ok_status, "<App><AppTitle>Desktop</AppTitle><ID>1</ID><Source>steam-auto</Source><LastPlayed>1800000000</LastPlayed><Playtime>90</Playtime><AliasName lang=\"schinese\">简体名</AliasName><AliasName lang=\"tchinese\">繁體名</AliasName></App><App><AppTitle></AppTitle><ID>2</ID></App><App><AppTitle>X</AppTitle><ID>bad</ID></App><App><AppTitle>桌面</AppTitle><ID>7</ID><Source>steam-auto</Source><LastPlayed>bad</LastPlayed><Playtime>-5</Playtime><AliasName lang=\"english\">Desk &amp; Top &lt;1&gt;</AliasName><AliasName lang=\"japanese\"></AliasName></App><App><AppTitle>手動</AppTitle><ID>8</ID><Source></Source><LastPlayed>0</LastPlayed><Playtime>12</Playtime></App>"));
  CHECK(apps && apps->size() == 3 && (*apps)[0].id == 1 && (*apps)[0].title == "Desktop");
  CHECK(apps && (*apps)[0].source == "steam-auto" && (*apps)[0].last_played == 1800000000 && (*apps)[0].playtime == 90);
  CHECK(apps && (*apps)[1].id == 7 && (*apps)[1].title == "桌面" && (*apps)[1].source == "steam-auto");
  CHECK(apps && (*apps)[1].last_played == 0 && (*apps)[1].playtime == 0);  // 壞值與負數當 0
  CHECK(apps && (*apps)[2].id == 8 && (*apps)[2].title == "手動" && (*apps)[2].source.empty());
  CHECK(apps && (*apps)[2].last_played == 0 && (*apps)[2].playtime == 12);
  // §LOCNAMES：別名照主機給的順序收（lang 不留），XML 跳脫字元還原，空的略過，沒有別名就是空清單
  CHECK((apps && (*apps)[0].aliases == std::vector<std::string> {"简体名", "繁體名"}));
  CHECK((apps && (*apps)[1].aliases == std::vector<std::string> {"Desk & Top <1>"}));
  CHECK(apps && (*apps)[2].aliases.empty());
  {  // 異常回應給了超過 32 個：只收前 32 個（跟主機的單款上限對齊）
    std::string many_body = "<App><AppTitle>Many</AppTitle><ID>9</ID>";
    for (int i = 0; i < 40; ++i) {
      many_body += "<AliasName lang=\"english\">n" + std::to_string(i) + "</AliasName>";
    }
    many_body += "</App>";
    const auto many = parse_app_list(xml(ok_status, many_body));
    CHECK(many && many->size() == 1 && (*many)[0].aliases.size() == 32 && (*many)[0].aliases.front() == "n0" && (*many)[0].aliases.back() == "n31");
  }

  auto r = parse_launch({200, xml(ok_status, "<sessionUrl0>rtsp://127.0.0.1:48010</sessionUrl0><gamesession>1</gamesession>")});
  CHECK(r.ok && !r.busy && r.session_url == "rtsp://127.0.0.1:48010");
  CHECK(parse_launch({200, xml(ok_status, "<resume>1</resume>")}).ok);
  // §CLIENT-CURSOR：主機回 <VipleStreamClientCursor>1 才算協商成；沒元素（舊主機）與 0 都是沒成
  CHECK(parse_launch({200, xml(ok_status, "<gamesession>1</gamesession><VipleStreamClientCursor>1</VipleStreamClientCursor>")}).client_cursor);
  CHECK(!parse_launch({200, xml(ok_status, "<gamesession>1</gamesession><VipleStreamClientCursor>0</VipleStreamClientCursor>")}).client_cursor);
  CHECK(!parse_launch({200, xml(ok_status, "<gamesession>1</gamesession>")}).client_cursor);
  r = parse_launch({200, xml(R"(status_code="503" status_message="busy")", "<BusyByDevice>TV</BusyByDevice><OwnerUuid>u</OwnerUuid>")});
  CHECK(!r.ok && r.busy && r.owner == "TV");
  r = parse_launch({200, xml(R"(status_code="503" status_message="No running app to resume")", "<resume>0</resume>")});
  CHECK(!r.ok && !r.busy && r.status == 503);
  r = parse_launch({0, ""});
  CHECK(!r.ok && r.status == 0 && !r.message.empty());

  launch_params_t p;
  p.app = 9;
  p.width = 1280;
  p.height = 720;
  p.fps = 60;
  p.takeover = true;
  p.ri_key.fill(0xAB);
  p.ri_key_id = -5;
  p.surround_audio_info = 196610;
  p.extra_query = "&corever=1";
  CHECK(launch_target("launch", p).find("flatFrucSrv") == std::string::npos);
  CHECK(launch_target("launch", p).find("clientCursor") == std::string::npos);  // 頁面沒要就不帶，整場照舊
  {
    auto q = p;
    q.client_cursor = true;
    CHECK(launch_target("launch", q).find("&clientCursor=1") != std::string::npos);
    CHECK(launch_target("resume", q).find("&clientCursor=1") != std::string::npos);  // resume 也要帶
  }
  {
    auto q = p;
    q.motion_codec = 1;
    CHECK(launch_target("launch", q).find("&flatFrucSrv=1&flatFrucSrvCodec=1") != std::string::npos);
  }
  const auto target = launch_target("launch", p);
  CHECK(target.starts_with("/launch?"));
  for (const char *part : {"&appid=9&", "&mode=1280x720x60&", "&rikey=abababababababababababababababab&", "&rikeyid=-5&", "&surroundAudioInfo=196610&", "&takeover=1", "&corever=1"}) {
    CHECK(target.find(part) != std::string::npos);
  }

  {
    fake_server_t s {{info_xml, "\x89PNG\r\n\x1a\nrest", "<html>not a picture</html>", ""}};
    const host_client_t c {s.acceptor.local_endpoint().port(), "secret-token"};
    CHECK(c.server_info().has_value());
    CHECK(c.app_art(3).has_value());
    CHECK(!c.app_art(3));  // 不是 PNG 就不轉出去
    CHECK(!c.app_list());  // 沒回應就關掉
    s.thread.join();
    CHECK(s.requests.size() == 4);
    CHECK(s.requests[0].starts_with("GET /serverinfo?"));
    CHECK(s.requests[0].find("X-Viple-Browser: secret-token\r\n") != std::string::npos);
    CHECK(s.requests[1].starts_with("GET /appasset?") && s.requests[1].find("appid=3") != std::string::npos);
    CHECK(s.requests[3].starts_with("GET /applist?") && s.requests[3].find("&locnames=1") != std::string::npos);  // §LOCNAMES：抓清單時帶參數
    s.acceptor.close();
    CHECK(!c.server_info());  // 連不上
    CHECK(c.set_bitrate(5000, 0).status == 0);
  }

  // 驗證器：只有明確的可以才算，碼放標頭不放網址
  CHECK(parse_otp({200, R"({"ok":true})"}));
  for (const char *body : {R"({"ok":false})", R"({"ok":"true"})", R"({"ok":1})", "{}", "[true]", "true", ""}) {
    CHECK(!parse_otp({200, body}));
  }
  {
    fake_server_t s {{R"({"kbps":3000,"max":9000,"fps":30})", R"({"kbps":3000,"max":9000})"}};
    const host_client_t c {s.acceptor.local_endpoint().port(), "secret-token"};
    CHECK(c.set_bitrate(3000, 30).fps == 30);
    CHECK(c.set_bitrate(3000, 0).fps == 0);
    s.thread.join();
    CHECK(s.requests[0].starts_with("GET /viple/browser/bitrate?kbps=3000&fps=30 HTTP/1.1\r\n"));
    CHECK(s.requests[1].starts_with("GET /viple/browser/bitrate?kbps=3000 HTTP/1.1\r\n"));
  }
  CHECK(!parse_otp({404, R"({"ok":true})"}));
  CHECK(!parse_otp({0, ""}));
  {
    fake_server_t s {{R"({"ok":true})", R"({"ok":false})", ""}};
    const host_client_t c {s.acceptor.local_endpoint().port(), "secret-token"};
    CHECK(c.verify_otp("012345"));
    CHECK(!c.verify_otp("012345"));
    CHECK(!c.verify_otp("012345"));  // 沒回應就關掉
    s.thread.join();
    CHECK(s.requests[0].starts_with("GET /viple/browser/otp HTTP/1.1\r\n"));
    CHECK(s.requests[0].find("X-Viple-Browser: secret-token\r\n") != std::string::npos);
    CHECK(s.requests[0].find("X-Viple-Browser-Otp: 012345\r\n") != std::string::npos);
    s.acceptor.close();
    CHECK(!c.verify_otp("012345"));  // 連不上
  }

  // 驗證器狀態：看不懂的一律 unknown，不可以變成 off
  CHECK(parse_otp_state({200, R"({"state":"off"})"}) == otp_state_e::off);
  CHECK(parse_otp_state({200, R"({"state":"on"})"}) == otp_state_e::on);
  CHECK(parse_otp_state({200, R"({"state":"locked"})"}) == otp_state_e::locked);
  for (const char *body : {R"({"state":"OFF"})", R"({"state":0})", "{}", "[]", ""}) {
    CHECK(parse_otp_state({200, body}) == otp_state_e::unknown);
  }
  CHECK(parse_otp_state({404, R"({"state":"off"})"}) == otp_state_e::unknown && parse_otp_state({0, ""}) == otp_state_e::unknown);

  auto rate = parse_bitrate({200, R"({"kbps":2400,"max":4500})"});
  CHECK(rate.status == 200 && rate.kbps == 2400 && rate.max_kbps == 4500);
  rate = parse_bitrate({200, ""});  // 只回 200 的舊 host
  CHECK(rate.status == 200 && rate.kbps == 0 && rate.max_kbps == 0 && rate.fps == 0);
  rate = parse_bitrate({200, R"({"kbps":2400,"max":4500,"fps":30})"});
  CHECK(rate.kbps == 2400 && rate.max_kbps == 4500 && rate.fps == 30);
  rate = parse_bitrate({200, R"({"kbps":"x","max":-5})"});
  CHECK(rate.kbps == 0 && rate.max_kbps == 0);
  CHECK(parse_bitrate({404, R"({"kbps":1,"max":1})"}).max_kbps == 0);

  // codec 字串
  const std::vector<uint8_t> avc {0, 0, 0, 1, 0x67, 0x64, 0x00, 0x2A, 0xAC, 0, 0, 0, 1, 0x68, 1, 2, 3};
  CHECK(codec_string(codec_e::h264, avc) == "avc1.64002a");
  const std::vector<uint8_t> hevc {0, 0, 0, 1, 0x42, 0x01, 0x01, 0x01, 0x60, 0, 0, 3, 0, 0xB0, 0, 0, 3, 0, 0, 3, 0, 0x78, 0xA0, 1, 2, 3};
  CHECK(codec_string(codec_e::hevc, hevc) == "hev1.1.6.L120.B0");
  // 暫時分隔 OBU＋sequence header：profile 0、level 8（4.0）、main tier
  const std::vector<uint8_t> av1 {0x12, 0x00, 0x0A, 0x06, 0x00, 0x00, 0x00, 0x42, 0x00, 0x00};
  CHECK(codec_string(codec_e::av1, av1) == "av01.0.08M.08");
  {  // 尾端的動態向量：找得到、差一個位元組就不認、只看最後一個單位
    const std::vector<uint8_t> uuid {0x7a, 0x1c, 0x56, 0x69, 0x70, 0x6c, 0x65, 0x46, 0x4d, 0x56, 0x9e, 0x31, 0x42, 0xd8, 0x0b, 0x6e};
    const auto join = [&](std::vector<uint8_t> frame, std::vector<uint8_t> head) {
      frame.insert(frame.end(), head.begin(), head.end());
      frame.insert(frame.end(), uuid.begin(), uuid.end());
      frame.insert(frame.end(), 16, 1);
      return frame;
    };
    std::vector<uint8_t> picture {0, 0, 0, 1, 0x26, 1};
    picture.insert(picture.end(), 60, 9);
    auto f = join(picture, {0, 0, 1, 0x50, 1, 5, 32});
    CHECK(motion_offset(codec_e::hevc, f) == picture.size());
    CHECK(motion_offset(codec_e::h264, f) == f.size());
    f = join(picture, {0, 0, 1, 0x06, 5, 32});
    CHECK(motion_offset(codec_e::h264, f) == picture.size());
    f[picture.size() + 8] ^= 1;
    CHECK(motion_offset(codec_e::h264, f) == f.size());
    f = join(picture, {0, 0, 1, 0x06, 5, 32});
    f.insert(f.end(), picture.begin(), picture.end());
    CHECK(motion_offset(codec_e::h264, f) == f.size());
    f = join(av1, {0x7a, 32});
    CHECK(motion_offset(codec_e::av1, f) == av1.size());
    f.pop_back();
    CHECK(motion_offset(codec_e::av1, f) == f.size());
  }
  for (const auto c : {codec_e::h264, codec_e::hevc, codec_e::av1}) {
    CHECK(motion_offset(c, {}) == 0);
    CHECK(motion_offset(c, std::vector<uint8_t> {0, 0, 1}) == 3);
    CHECK(motion_offset(c, std::vector<uint8_t>(5000, 0xFF)) == 5000);
    CHECK(motion_offset(c, std::vector<uint8_t>(5000, 0)) == 5000);
    CHECK(!codec_string(c, {}).empty());  // 壞資料回預設值，不讀過界
    CHECK(!codec_string(c, std::vector<uint8_t> {0, 0, 1}).empty());
    CHECK(!codec_string(c, std::vector<uint8_t>(5000, 0xFF)).empty());
  }
  return report("host_client");
}
