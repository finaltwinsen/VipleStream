// §VR-PLAYER-PIN：真的 MediaPipeline 對著假主機（share_server.py）開 host 分享的影片，確認只有持有那張憑證的主機連得上。
// 用法（由 run.sh 呼叫）：player_pin_test <憑證資料夾> <名稱>=<埠>…
//   host-a 是配對過的主機；host-b 是冒充的（同名、不同金鑰）；其他見 make_certs.cpp
#include "streaming/player/mediapipeline.h"

#include <SDL.h>

#include <chrono>
#include <cstdio>
#include <cstring>
#include <map>
#include <string>
#include <thread>

extern "C" {
#include <libavformat/avformat.h>
#include <libavutil/frame.h>
#include <libavutil/log.h>
}

namespace {

int g_Failures = 0;
int g_Checks = 0;
std::string g_Certs;
std::map<std::string, std::string> g_Ports;

const char* const kName = "Sunshine Gamestream Host";

void check(bool ok, const char* scenario, const char* what)
{
    g_Checks++;
    if (!ok) {
        g_Failures++;
        std::printf("FAIL [%s] %s\n", scenario, what);
    }
}

struct Result {
    bool opened = false;
    bool playedStart = false;
    bool playedLate = false;  // 跳到後面：一定要再開新的一段連線（每段 8 MB）
    std::string error;
    long long ms = 0;
};

bool waitFrame(player::MediaPipeline& media, double from)
{
    const auto until = std::chrono::steady_clock::now() + std::chrono::seconds(15);
    while (std::chrono::steady_clock::now() < until) {
        double pts = 0.0, nextPts = 0.0;
        int serial = 0;
        bool haveNext = false;
        if (media.peekVideo(&pts, &serial, &haveNext, &nextPts) && serial == media.serial()) {
            AVFrame* frame = media.takeVideo();
            av_frame_free(&frame);
            if (pts >= from) {
                return true;
            }
        }
        else if (!media.fatalError().empty()) {
            return false;
        }
        else {
            media.waitVideo(50);
        }
    }
    return false;
}

Result play(const std::string& address, const std::string& port, const std::vector<player::MediaOptions::TlsPin>& pins)
{
    player::MediaOptions o;
    o.url = "https://" + address + ":" + port + "/viple/media/file?root=0&path=media.mp4";
    o.hwDecode = false;
    o.enableAudio = false;
    o.tlsCertFile = g_Certs + "/client.crt";
    o.tlsKeyFile = g_Certs + "/client.key";
    o.tlsPins = pins;
    Result r;
    player::MediaPipeline media;
    const auto t0 = std::chrono::steady_clock::now();
    r.opened = media.open(o, &r.error);
    r.ms = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t0).count();
    if (r.opened) {
        r.playedStart = waitFrame(media, 0.0);
        media.seek(media.info().durationSec * 0.8);
        r.playedLate = waitFrame(media, media.info().durationSec * 0.7);
    }
    media.close();
    return r;
}

player::MediaOptions::TlsPin pin(const char* cert, const char* name = kName)
{
    return {g_Certs + "/" + cert + ".crt", name};
}

void plays(const char* scenario, const std::string& host, const std::vector<player::MediaOptions::TlsPin>& pins,
           const std::string& address = "127.0.0.1")
{
    const Result r = play(address, g_Ports[host], pins);
    check(r.opened, scenario, r.error.c_str());
    check(r.playedStart, scenario, "decodes the beginning");
    check(r.playedLate, scenario, "decodes after a seek into another 8 MB segment");
    std::printf("  %-52s %s (%lld ms)\n", scenario, r.opened ? "plays" : "refused", r.ms);
}

void refuses(const char* scenario, const std::string& host, const std::vector<player::MediaOptions::TlsPin>& pins, long long maxMs = 3000)
{
    const Result r = play("127.0.0.1", g_Ports[host], pins);
    check(!r.opened, scenario, "must not open");
    check(r.error.find("shared folder") != std::string::npos, scenario, "reports that the PC's share cannot be opened");
    check(r.ms < maxMs, scenario, "fails promptly");
    std::printf("  %-52s %s (%lld ms)\n", scenario, r.opened ? "PLAYS" : "refused", r.ms);
}

}  // namespace

int main(int argc, char** argv)
{
    if (argc < 3) {
        std::printf("usage: player_pin_test <certs> name=port ...\n");
        return 2;
    }
    g_Certs = argv[1];
    for (int i = 2; i < argc; i++) {
        const std::string a = argv[i];
        const size_t eq = a.find('=');
        g_Ports[a.substr(0, eq)] = a.substr(eq + 1);
    }
    av_log_set_level(AV_LOG_QUIET);
    const bool gnutls = std::strstr(avformat_configuration(), "--enable-gnutls") != nullptr;
    std::printf("TLS backend: %s\n", gnutls ? "GnuTLS" : "OpenSSL");

    plays("paired PC", "host-a", {pin("host-a")});
    plays("paired PC, opened by name", "host-a", {pin("host-a")}, "localhost");
    plays("two candidates, the right one second", "host-a", {pin("host-b"), pin("host-a")});
    plays("two candidates, the right one first", "host-a", {pin("host-a"), pin("host-b")});
    plays("own certificate with alternative names", "host-san", {pin("host-san", "pc.example.com")});

    refuses("impostor with the same name", "host-b", {pin("host-a")});
    refuses("impostor, several candidates", "host-b", {pin("host-a"), pin("host-san", "pc.example.com")});
    refuses("impostor with a CA-issued certificate", "host-issued", {pin("host-a")});
    refuses("certificate not valid yet (clock off)", "host-early", {pin("host-early")});
    refuses("certificate expired (clock off)", "host-expired", {pin("host-expired")});
    refuses("nobody is listening", "closed", {pin("host-a"), pin("host-b")});

    // certscope.h 的 planPins 靠這兩點決定 issuedOk：GnuTLS 肯直接信任別人簽發的憑證本身，OpenSSL 不肯
    const Result issued = play("127.0.0.1", g_Ports["host-issued"], {pin("host-issued", "pc.example.com")});
    check(issued.opened == gnutls, "CA-issued certificate, pinned directly", "only the GnuTLS backend accepts it");
    std::printf("  %-52s %s\n", "CA-issued certificate, pinned directly", issued.opened ? "plays" : "refused");

    // 沒有可以驗的憑證（使用者換過、FFmpeg 驗不了）：照原本的方式播，不驗
    plays("no pin (custom certificate FFmpeg cannot check)", "host-issued", {});

    std::printf("player_pin_test: %d checks, %d failure(s)\n", g_Checks, g_Failures);
    return g_Failures == 0 ? 0 : 1;
}
