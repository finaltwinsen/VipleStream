// VipleStream 2.0 §VR-PLAYER-DETECT（2026-12-01）：自動判斷 VR 格式的離線測試（開發機，msys2 ucrt64 的 g++＋FFmpeg）。
//
// 讀 gen_corpus.sh 產生的 manifest.tsv，每一支片：讀中繼資料、解幾張畫面、分析，然後在四種情境下判斷並和正確答案比：
//   content      只看畫面（不給檔名、不給中繼資料）
//   name         只看檔名標記（不分析畫面，＝舊的做法）
//   name+content 加上照慣例取的檔名（_360、_180_LR、_3dh、_mkx200…）
//   full         畫面＋中繼資料＋中性檔名（中繼資料版本的片子才有意義）
// 印每支片的結果、各情境的混淆矩陣與正確率，最後跑 playerfmt::selfTest()。結束碼＝content 與 full 情境的錯誤數。
//
// 建置：bash build.sh（輸出 detect_test.exe）；執行：./detect_test.exe <corpus 目錄>
#include "streaming/player/formatdetect.h"
#include "streaming/player/formatprobe.h"

extern "C" {
#include <libavutil/log.h>
}

#include <cstdio>
#include <cstring>
#include <fstream>
#include <map>
#include <sstream>
#include <string>
#include <vector>

namespace {

struct Clip {
    std::string file;
    std::string truth;
    std::string meta;
};

// 正確格式 → 照慣例取的檔名（每一種挑一個常見的寫法；大小寫、分隔符號故意混著用）
std::string conventionalName(const std::string& truth, int variant)
{
    static const std::map<std::string, std::vector<std::string>> kNames = {
        {"360-mono", {"Trip_360.mp4", "MONO_360_city.mp4", "drone-360x180.mp4"}},
        {"360-tb", {"dive_360_TB.mp4", "concert.360.OU.mp4", "cave_360tb_8k.mp4"}},
        {"360-sbs", {"room_360_SBS.mp4", "night_360LR.mp4", "x_360_3dh.mp4"}},
        {"180-mono", {"room_180_mono.mp4", "pier_180x180.mp4", "beach_VR180_2d.mp4"}},
        {"180-sbs", {"concert_180_LR.mkv", "vr180 beach.mp4", "trip_180_3dh.mp4"}},
        {"180-tb", {"park_180_TB.mp4", "show-180-3dv.mp4", "dance_180_OU.mp4"}},
        {"fisheye-sbs", {"clip_fisheye_sbs.mp4", "dual_FISHEYE_LR.mp4", "cam_FISHEYE180_LR.mp4"}},
        {"fisheye-mono", {"clip_fisheye_mono.mp4", "dome_fisheye_2d.mp4", "sky_fisheye180_mono.mp4"}},
        {"fisheye200-sbs", {"clip_mkx200.mp4", "trip_MKX200_LR.mp4", "a_fisheye200_sbs.mp4"}},
        {"flat", {"Holiday 2024.mp4", "report_v1.80.mp4", "movie.2160p.mkv"}},
        {"flat-sbs", {"Avatar.2009.1080p.3D.HSBS.mkv", "film_3D_SBS.mp4", "clip-LR.mp4"}},
        {"flat-tb", {"movie-3D-HOU.mkv", "film_3D_TAB.mp4", "clip_TB.mp4"}},
    };
    auto it = kNames.find(truth);
    if (it == kNames.end()) {
        return "x.mp4";
    }
    return it->second[static_cast<size_t>(variant) % it->second.size()];
}

struct Matrix {
    std::map<std::string, std::map<std::string, int>> m;
    int ok = 0;
    int total = 0;
    void add(const std::string& truth, const std::string& got)
    {
        m[truth][got]++;
        total++;
        if (truth == got) {
            ok++;
        }
    }
    void print(const char* title) const
    {
        std::printf("\n=== %s：%d/%d 正確（%.0f%%）\n", title, ok, total, total > 0 ? 100.0 * ok / total : 0.0);
        for (const auto& row : m) {
            std::printf("  %-15s ->", row.first.c_str());
            for (const auto& col : row.second) {
                std::printf(" %s%s×%d", col.first == row.first ? "" : "!", col.first.c_str(), col.second);
            }
            std::printf("\n");
        }
    }
};

}  // namespace

int main(int argc, char** argv)
{
    if (argc < 2) {
        std::fprintf(stderr, "usage: detect_test <corpus dir>\n");
        return 2;
    }
    av_log_set_level(AV_LOG_ERROR);
    const std::string dir = argv[1];
    std::ifstream mf(dir + "/manifest.tsv");
    std::vector<Clip> clips;
    std::string line;
    while (std::getline(mf, line)) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        std::istringstream ss(line);
        Clip c;
        if (std::getline(ss, c.file, '\t') && std::getline(ss, c.truth, '\t') && std::getline(ss, c.meta, '\t')) {
            clips.push_back(c);
        }
    }
    if (clips.empty()) {
        std::fprintf(stderr, "no clips in %s/manifest.tsv\n", dir.c_str());
        return 2;
    }
    Matrix mContent, mName, mNameContent, mFull, mLowConf;
    // 魚眼的視角從畫面看不出來（只能靠檔名或中繼資料）：另外算一個「投影與立體排列都對、視角不管」的正確率
    int lenientOk = 0, lenientTotal = 0;
    auto family = [](const std::string& n) {
        if (n.compare(0, 7, "fisheye") == 0) {
            const size_t dash = n.find('-');
            return std::string("fisheye") + (dash == std::string::npos ? std::string() : n.substr(dash));
        }
        return n;
    };
    int lowConfWrong = 0, lowConfFlagged = 0;
    int idx = 0;
    for (const Clip& c : clips) {
        playerfmt::Hints hints;
        playerprobe::Result pr;
        playerprobe::Params pp;
        std::string err;
        if (!playerprobe::probeFile(dir + "/" + c.file, pp, &hints, &pr, &err)) {
            std::printf("%-22s OPEN FAILED: %s\n", c.file.c_str(), err.c_str());
            continue;
        }
        if (pr.frameHints.haveStereo) {
            hints.haveStereo = true;
            hints.stereo = pr.frameHints.stereo;
            hints.fromSei = true;
        }
        const playerdetect::Content content = playerdetect::analyze(pr.images);
        auto run = [&](bool useContent, bool useMeta, const std::string& name) {
            playerdetect::Inputs in;
            if (useMeta) in.hints = hints;
            in.fileName = name;
            if (useContent) in.content = content;
            in.frameAspect = pr.frameAspect;
            return playerdetect::decide(in);
        };
        const bool metaClip = c.meta != "none";
        if (!metaClip) {
            const playerdetect::Decision d = run(true, false, "clip.mp4");
            const std::string got = playerfmt::name(d.format);
            mContent.add(c.truth, got);
            lenientTotal++;
            lenientOk += family(got) == family(c.truth) ? 1 : 0;
            if (d.confidence < playerdetect::kConfidentAt) {
                lowConfFlagged++;
                if (got != c.truth) lowConfWrong++;
            }
            std::printf("%-22s %-15s content=%-15s conf=%.2f %s | LR=%.2f TB=%.2f a=%.2f corner=%.2f/%.2f/%.2f pole=%.2f/%.2f/%.2f wrap=%.1f/%.1f/%.1f | %s\n",
                        c.file.c_str(), c.truth.c_str(), got.c_str(), d.confidence, got == c.truth ? "ok" : "WRONG", content.simLR,
                        content.simTB, content.aspect, content.eye[0].cornerDark, content.eye[1].cornerDark, content.eye[2].cornerDark,
                        content.eye[0].poleRatio, content.eye[1].poleRatio, content.eye[2].poleRatio, content.eye[0].wrapRatio,
                        content.eye[1].wrapRatio, content.eye[2].wrapRatio, d.why.c_str());
            for (int v = 0; v < 3; v++) {
                const std::string nm = conventionalName(c.truth, v + idx);
                const playerdetect::Decision dn = run(false, false, nm);
                mName.add(c.truth, playerfmt::name(dn.format));
                const playerdetect::Decision dnc = run(true, false, nm);
                mNameContent.add(c.truth, playerfmt::name(dnc.format));
                if (playerfmt::name(dnc.format) != c.truth) {
                    std::printf("    name+content WRONG: %s -> %s (%s)\n", nm.c_str(), playerfmt::name(dnc.format).c_str(), dnc.why.c_str());
                }
            }
        }
        else {
            const playerdetect::Decision d = run(true, true, "clip.mp4");
            const std::string got = playerfmt::name(d.format);
            mFull.add(c.truth, got);
            std::printf("%-22s %-15s full=%-15s conf=%.2f %s [%s] | %s\n", c.file.c_str(), c.truth.c_str(), got.c_str(), d.confidence,
                        got == c.truth ? "ok" : "WRONG", c.meta.c_str(), d.why.c_str());
        }
        idx++;
    }
    mContent.print("只看畫面（content）");
    std::printf("  （魚眼視角不計：%d/%d）\n", lenientOk, lenientTotal);
    mName.print("只看檔名（新的標記表、不看畫面；三種慣例檔名）");
    mNameContent.print("檔名＋畫面（name+content）");
    mFull.print("中繼資料＋畫面（full，中繼資料版本）");
    std::printf("\n低信心（< %.2f）的判斷 %d 個，其中錯的 %d 個（錯的都應該落在這裡）\n", playerdetect::kConfidentAt, lowConfFlagged, lowConfWrong);
    int selfFail = playerfmt::selfTest([](const char* name, bool ok, const std::string& detail) {
        if (!ok) std::printf("selftest FAIL %s: %s\n", name, detail.c_str());
    });
    std::printf("playerfmt selftest failures: %d\n", selfFail);
    // §REVIEW-1203：一般 2D 影片的檔名剛好含常見短字（Santa Fe、Fish、rl）時，不看畫面也要判成平面
    int plainNameFail = 0;
    for (const char* nm : {"Santa Fe road trip.mp4", "Fish tank.mp4", "rl_vs_bots.mp4", "FE fan meetup.mp4"}) {
        playerdetect::Inputs in;
        in.fileName = nm;
        in.frameAspect = 16.0f / 9.0f;
        const playerdetect::Decision d = playerdetect::decide(in);
        const std::string got = playerfmt::name(d.format);
        if (got != "flat") {
            plainNameFail++;
            std::printf("plain-name FAIL %s -> %s conf=%.2f (%s)\n", nm, got.c_str(), d.confidence, d.why.c_str());
        }
    }
    std::printf("plain-name failures: %d\n", plainNameFail);
    return (lenientTotal - lenientOk) + (mFull.total - mFull.ok) + selfFail + plainNameFail;
}
