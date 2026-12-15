// VipleStream 2.0 §VR-PLAYER — 影片的畫面格式（投影＋立體排列）：判斷規則與名稱（純邏輯）。
//
// 頭盔影片模式要知道一支影片該怎麼擺：一般的平面大螢幕、3D 左右／上下並排、180° 或 360° 的全景。判斷順序：
//   1. 使用者指定（--vr-format 或介面上選的）——一律優先；
//   2. 容器裡的中繼資料（FFmpeg 的 AV_PKT_DATA_SPHERICAL／AV_PKT_DATA_STEREO3D，由呼叫端讀出來填進 Hints）；
//   3. 檔名上的標記（`_360`、`_180`、`_SBS`、`_LR`、`_TB`、`_OU`、`_3dh`…，以非英數字元分隔、不分大小寫）；
//   4. 都沒有＝平面、單眼。
// 180° 沒有立體標記時當成左右並排（VR180 幾乎都是立體的）；360° 沒有標記時當成單眼。
//
// 「半寬／全寬」並排不在這裡判斷：呈現時看整張的長寬比（左右並排的整張比 2.5:1 還寬＝全寬，每一眼用半張的比例；
// 否則＝半寬，每一眼還原成整張的比例），見 eyeAspect()。
//
// header-only，只用標準函式庫（不依賴 Qt／FFmpeg／OpenXR），做法同 xrflight.h：`xr-probe --selftest-latch` 會接著跑這裡的
// selfTest()。

#pragma once

#include <cctype>
#include <cstdlib>
#include <cstdio>
#include <functional>
#include <string>
#include <vector>

namespace playerfmt {

// Eac360＝等角立方體（YouTube 的 360° 影片用這種：3×2 六個面，下排轉 90°，排法同 FFmpeg v360 的 eac）
// Fisheye＝等距魚眼（§VR-PLAYER-DETECT，2026-12-01）：每一眼是一個內切圓，半徑與離正前方的角度成正比，視角 fovDeg
// （VR180 相機常見 180～220°；Canon RF 5.2 mm 雙魚眼是 190°）
enum class Projection { Flat = 0, Equirect180 = 1, Equirect360 = 2, Eac360 = 3, Fisheye = 4 };
enum class Stereo { Mono = 0, LeftRight = 1, TopBottom = 2 };

struct Format {
    Projection projection = Projection::Flat;
    Stereo stereo = Stereo::Mono;
    int fovDeg = 0;  // 只有魚眼用：視角（度）；0＝預設 180
    int fisheyeFov() const { return fovDeg > 0 ? fovDeg : 180; }
    bool operator==(const Format& o) const
    {
        return projection == o.projection && stereo == o.stereo &&
               (projection != Projection::Fisheye || fisheyeFov() == o.fisheyeFov());
    }
    bool operator!=(const Format& o) const { return !(*this == o); }
};

// 從哪裡判斷出來的（給 log 與介面看）。Remembered＝這支片上次手動選的；Folder＝同一個資料夾手動選過的；Content＝畫面內容
enum class Source { User = 0, Metadata = 1, FileName = 2, Default = 3, Remembered = 4, Folder = 5, Content = 6 };

// 呼叫端從容器讀出的中繼資料（沒有就留 false）
struct Hints {
    bool haveSpherical = false;
    bool sphericalEquirect = false;  // AV_SPHERICAL_EQUIRECTANGULAR（含 tile 版本）
    bool spherical180 = false;       // equirect 的左右邊界裁掉約一半（bound_left＋bound_right ≈ 0.5）
    bool sphericalFisheye = false;   // AV_SPHERICAL_FISHEYE（FFmpeg 7.1 起；Apple 的 vexu 等）
    bool sphericalCube = false;      // AV_SPHERICAL_CUBEMAP
    int fisheyeFovDeg = 0;           // 中繼資料給的視角（沒有＝0）
    bool haveStereo = false;
    Stereo stereo = Stereo::Mono;    // AV_STEREO3D_SIDEBYSIDE→LeftRight、TOPBOTTOM→TopBottom、2D→Mono
    bool fromSei = false;            // stereo 來自 H.264／HEVC 的 frame packing SEI（解碼後才知道）
    bool multiView = false;          // MV-HEVC（Apple 空間影片）：兩眼是兩個 view，解碼器只給基本 view（左眼），當成 2D
};

// 正規名稱（CLI、設定、log 共用）：flat、flat-sbs、flat-tb、180-mono、180-sbs、180-tb、360-mono、360-sbs、360-tb、
// 360eac-mono、360eac-sbs、360eac-tb
inline std::string name(const Format& f)
{
    const char* p = f.projection == Projection::Flat          ? "flat"
                    : f.projection == Projection::Equirect180 ? "180"
                    : f.projection == Projection::Equirect360 ? "360"
                    : f.projection == Projection::Fisheye     ? "fisheye"
                                                              : "360eac";
    const char* s = f.stereo == Stereo::Mono ? "mono" : (f.stereo == Stereo::LeftRight ? "sbs" : "tb");
    if (f.projection == Projection::Flat) {
        return f.stereo == Stereo::Mono ? std::string("flat") : std::string("flat-") + s;
    }
    if (f.projection == Projection::Fisheye && f.fisheyeFov() != 180) {
        return std::string(p) + std::to_string(f.fisheyeFov()) + "-" + s;
    }
    return std::string(p) + "-" + s;
}

// 給 XrContext::setPlayerLayout 的投影代碼：0 平面、1 180°、2 360°、3 EAC；魚眼＝1000＋視角（度）
inline int layoutCode(const Format& f)
{
    return f.projection == Projection::Fisheye ? 1000 + f.fisheyeFov() : static_cast<int>(f.projection);
}

inline const char* sourceName(Source s)
{
    switch (s) {
    case Source::User: return "user";
    case Source::Metadata: return "metadata";
    case Source::FileName: return "filename";
    case Source::Remembered: return "remembered";
    case Source::Folder: return "folder";
    case Source::Content: return "content";
    default: return "default";
    }
}

inline std::string lower(std::string s)
{
    for (char& c : s) {
        c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    }
    return s;
}

// 名稱 → 格式。也接受常見的別名（2d、sbs、lr、tb、ou、180、360、vr180…）；"auto" 與不認得的回 false
inline bool parse(const std::string& text, Format* out)
{
    const std::string t = lower(text);
    struct Alias {
        const char* n;
        Projection p;
        Stereo s;
    };
    static const Alias kAliases[] = {
        {"flat", Projection::Flat, Stereo::Mono},          {"2d", Projection::Flat, Stereo::Mono},
        {"flat-mono", Projection::Flat, Stereo::Mono},     {"flat-sbs", Projection::Flat, Stereo::LeftRight},
        {"sbs", Projection::Flat, Stereo::LeftRight},      {"lr", Projection::Flat, Stereo::LeftRight},
        {"3d-sbs", Projection::Flat, Stereo::LeftRight},   {"flat-tb", Projection::Flat, Stereo::TopBottom},
        {"tb", Projection::Flat, Stereo::TopBottom},       {"ou", Projection::Flat, Stereo::TopBottom},
        {"3d-tb", Projection::Flat, Stereo::TopBottom},    {"180", Projection::Equirect180, Stereo::LeftRight},
        {"vr180", Projection::Equirect180, Stereo::LeftRight}, {"180-mono", Projection::Equirect180, Stereo::Mono},
        {"180-sbs", Projection::Equirect180, Stereo::LeftRight}, {"180-tb", Projection::Equirect180, Stereo::TopBottom},
        {"360", Projection::Equirect360, Stereo::Mono},    {"360-mono", Projection::Equirect360, Stereo::Mono},
        {"360-sbs", Projection::Equirect360, Stereo::LeftRight}, {"360-tb", Projection::Equirect360, Stereo::TopBottom},
        {"eac", Projection::Eac360, Stereo::Mono},         {"360-eac", Projection::Eac360, Stereo::Mono},
        {"360eac-mono", Projection::Eac360, Stereo::Mono}, {"360eac-sbs", Projection::Eac360, Stereo::LeftRight},
        {"360eac-tb", Projection::Eac360, Stereo::TopBottom},
    };
    for (const Alias& a : kAliases) {
        if (t == a.n) {
            out->projection = a.p;
            out->stereo = a.s;
            out->fovDeg = 0;
            return true;
        }
    }
    // 魚眼：fisheye[視角]-mono|sbs|tb，或只寫 fisheye[視角]（預設左右立體）
    if (t.compare(0, 7, "fisheye") == 0) {
        size_t i = 7;
        int fov = 0;
        while (i < t.size() && std::isdigit(static_cast<unsigned char>(t[i])) && fov < 1000) {
            fov = fov * 10 + (t[i] - '0');
            i++;
        }
        Stereo st = Stereo::LeftRight;
        const std::string rest = t.substr(i);
        if (rest == "-mono") st = Stereo::Mono;
        else if (rest == "-tb") st = Stereo::TopBottom;
        else if (rest != "-sbs" && !rest.empty()) return false;
        if (fov != 0 && (fov < 120 || fov > 270)) return false;
        out->projection = Projection::Fisheye;
        out->stereo = st;
        out->fovDeg = fov == 180 ? 0 : fov;
        return true;
    }
    return false;
}

// 檔名標記拆成投影與立體兩部分（自動判斷要分開加權）：-1＝沒說
struct NameTags {
    int projection = -1;  // Projection
    int stereo = -1;      // Stereo
    bool eac = false;
    int fovDeg = 0;       // 魚眼的視角（mkx200、vrca220、rf52…）
};
inline NameTags nameTags(const std::string& fileName);

// 檔名（或網址的路徑最後一段）裡的標記。回傳 true＝至少認出一個標記
inline bool fromFileName(const std::string& fileName, Format* out)
{
    const NameTags t = nameTags(fileName);
    if (t.projection < 0 && t.stereo < 0) {
        return false;
    }
    Format f;
    f.projection = t.projection >= 0 ? static_cast<Projection>(t.projection) : Projection::Flat;
    if (f.projection == Projection::Equirect360 && t.eac) {
        f.projection = Projection::Eac360;
    }
    if (f.projection == Projection::Fisheye) {
        f.fovDeg = t.fovDeg == 180 ? 0 : t.fovDeg;
    }
    if (t.stereo >= 0) {
        f.stereo = static_cast<Stereo>(t.stereo);
    }
    else {
        // 只有投影的標記：180°（含魚眼）預設立體左右、360° 預設單眼
        f.stereo = (f.projection == Projection::Equirect180 || f.projection == Projection::Fisheye) ? Stereo::LeftRight : Stereo::Mono;
    }
    *out = f;
    return true;
}

// 標記表（2026-12-01 擴充；大小寫與分隔符號不拘，以非英數字元切開）：
//   360：360、360vr、vr360、360x180、equirect、erp、mono360（＝360 單眼）、360mono、360tb／360ou／360sbs／360lr（黏在一起）
//   180：180、vr180、180vr、180x180、half360、180mono、180sbs／180lr／180tb、180_3dh 這類分開寫的也行
//   魚眼：fisheye、fisheyes、dualfisheye、fisheye180／fisheye190／fisheye200…、fe190（fe 後面接視角）、mkx200／mkx220（視角 200／220）、
//         vrca220（220）、rf52（Canon RF 5.2 mm 雙魚眼，190）
//         §REVIEW-1203：單獨的「fish」「fe」不算（「Fish tank」「Santa Fe」會被判成魚眼）。
//   左右：sbs、lr、3dh、hsbs、fsbs、halfsbs、fullsbs、sidebyside、leftright、stereo；
//         rl（右左也當左右，畫面不交換）只在同一個檔名也有 180／360／魚眼這類投影標記時才採用（「rl_vs_bots」不算）
//   上下：tb、ou、3dv、tab、htab、hou、overunder、topbottom、halftab、fulltab
//   單眼：mono、2d
//   等角立方體：eac
inline NameTags nameTags(const std::string& fileName)
{
    NameTags out;
    // 只看最後一段、去掉副檔名與查詢字串
    std::string base = fileName;
    const size_t q = base.find_first_of("?#");
    if (q != std::string::npos) {
        base.resize(q);
    }
    const size_t slash = base.find_last_of("/\\");
    if (slash != std::string::npos) {
        base = base.substr(slash + 1);
    }
    const size_t dot = base.find_last_of('.');
    if (dot != std::string::npos && dot > 0) {
        base.resize(dot);
    }
    base = lower(base);
    std::vector<std::string> tokens;
    std::string cur;
    for (char c : base) {
        if (std::isalnum(static_cast<unsigned char>(c))) {
            cur += c;
        }
        else if (!cur.empty()) {
            tokens.push_back(cur);
            cur.clear();
        }
    }
    if (!cur.empty()) {
        tokens.push_back(cur);
    }
    bool is180 = false, is360 = false, lr = false, tb = false, mono = false, eac = false, fish = false;
    bool rl = false;
    int fov = 0;
    for (const std::string& k : tokens) {
        if (k == "360" || k == "360vr" || k == "vr360" || k == "360x180" || k == "equirect" || k == "erp" || k == "mono360") {
            is360 = true;
            if (k == "mono360") {
                mono = true;
            }
        }
        else if (k == "180" || k == "vr180" || k == "180vr" || k == "180x180" || k == "half360") {
            is180 = true;
        }
        else if (k == "fisheye" || k == "dualfisheye" || k == "fisheyes") {
            fish = true;
        }
        else if ((k.compare(0, 7, "fisheye") == 0 && k.size() > 7 && std::isdigit(static_cast<unsigned char>(k[7]))) ||
                 (k.compare(0, 3, "mkx") == 0 && k.size() > 3 && std::isdigit(static_cast<unsigned char>(k[3]))) ||
                 (k.compare(0, 4, "vrca") == 0 && k.size() > 4 && std::isdigit(static_cast<unsigned char>(k[4]))) ||
                 (k.compare(0, 2, "fe") == 0 && k.size() == 5 && std::isdigit(static_cast<unsigned char>(k[2])))) {
            // 鏡頭／視角標記：數字就是視角（mkx200＝200°、vrca220＝220°、fisheye190＝190°、fe190＝190°）
            size_t i = 0;
            while (i < k.size() && !std::isdigit(static_cast<unsigned char>(k[i]))) i++;
            const int v = std::atoi(k.c_str() + i);
            if (v >= 120 && v <= 270) {
                fish = true;
                fov = v;
            }
        }
        else if (k == "rf52" || k == "rf5" || k == "dualfish") {
            fish = true;
            fov = k == "dualfish" ? 0 : 190;
        }
        else if (k == "rl") {
            rl = true;  // 迴圈後看有沒有投影標記才決定
        }
        else if (k == "sbs" || k == "lr" || k == "3dh" || k == "hsbs" || k == "fsbs" || k == "halfsbs" ||
                 k == "fullsbs" || k == "sidebyside" || k == "leftright" || k == "stereo") {
            lr = true;
        }
        else if (k == "tb" || k == "ou" || k == "3dv" || k == "tab" || k == "htab" || k == "hou" || k == "overunder" ||
                 k == "topbottom" || k == "halftab" || k == "fulltab") {
            tb = true;
        }
        else if (k == "mono" || k == "2d") {
            mono = true;
        }
        else if (k == "eac") {
            eac = true;
            is360 = true;
        }
        else if (k == "3dh180" || k == "180lr3d") {
            is180 = true;
            lr = true;
        }
        // 常見的黏在一起寫法：「360tb」「180sbs」「360lr」
        else if (k.size() > 3 && (k.compare(0, 3, "360") == 0 || k.compare(0, 3, "180") == 0)) {
            const std::string rest = k.substr(3);
            const bool r360 = k.compare(0, 3, "360") == 0;
            if (rest == "tb" || rest == "ou" || rest == "sbs" || rest == "lr" || rest == "mono") {
                (r360 ? is360 : is180) = true;
                if (rest == "tb" || rest == "ou") {
                    tb = true;
                }
                else if (rest == "mono") {
                    mono = true;
                }
                else {
                    lr = true;
                }
            }
        }
    }
    if (rl && (fish || is360 || is180)) {
        lr = true;
    }
    if (fish) {
        out.projection = static_cast<int>(Projection::Fisheye);
        out.fovDeg = fov;
    }
    else if (is360) {
        out.projection = static_cast<int>(Projection::Equirect360);
        out.eac = eac;
    }
    else if (is180) {
        out.projection = static_cast<int>(Projection::Equirect180);
    }
    if (tb) {
        out.stereo = static_cast<int>(Stereo::TopBottom);
    }
    else if (lr) {
        out.stereo = static_cast<int>(Stereo::LeftRight);
    }
    else if (mono && (fish || is360 || is180)) {
        out.stereo = static_cast<int>(Stereo::Mono);
    }
    return out;
}

// 中繼資料 → 格式。回傳 true＝中繼資料有說
inline bool fromHints(const Hints& h, Format* out)
{
    // 只寫了「單眼」而沒有全景資訊的不算數：很多檔案（例如 YouTube 的 webm）一律帶 StereoMode＝mono，360° 的片也是，
    // 拿它決定就永遠是平面，檔名或片名的標記用不上
    const bool stereoSays = h.haveStereo && h.stereo != Stereo::Mono;
    if (!h.haveSpherical && !stereoSays) {
        return false;
    }
    Format f;
    // §REVIEW-1215 R056：原本只認等距柱狀，立方體與魚眼（含視角）會被當成形狀沒設定的平面
    if (h.haveSpherical && h.sphericalFisheye) {
        f.projection = Projection::Fisheye;
        const int fov = h.fisheyeFovDeg > 0 ? h.fisheyeFovDeg : 180;
        f.fovDeg = fov == 180 ? 0 : fov;
    }
    else if (h.haveSpherical && h.sphericalEquirect) {
        f.projection = h.spherical180 ? Projection::Equirect180 : Projection::Equirect360;
    }
    else if (h.haveSpherical && h.sphericalCube) {
        f.projection = Projection::Eac360;
    }
    if (h.haveStereo) {
        f.stereo = h.stereo;
    }
    else if (f.projection == Projection::Equirect180) {
        f.stereo = Stereo::LeftRight;
    }
    *out = f;
    return true;
}

// 依上面的順序決定。userText 空字串或 "auto"＝沒指定
inline Format decide(const std::string& userText, const Hints& hints, const std::string& fileName, Source* source)
{
    Format f;
    if (!userText.empty() && lower(userText) != "auto" && parse(userText, &f)) {
        *source = Source::User;
        return f;
    }
    if (fromHints(hints, &f)) {
        *source = Source::Metadata;
        return f;
    }
    if (fromFileName(fileName, &f)) {
        *source = Source::FileName;
        return f;
    }
    *source = Source::Default;
    return Format();
}

// 每一眼看到的畫面比例（寬／高）。frameAspect＝整張解碼影像的顯示比例（已含 SAR）
inline float eyeAspect(const Format& f, float frameAspect)
{
    if (frameAspect <= 0.0f) {
        return 16.0f / 9.0f;
    }
    if (f.stereo == Stereo::LeftRight) {
        // 全寬並排（例如 3840x1080）每一眼是半張；半寬並排（1920x1080）每一眼要還原成整張的比例
        return frameAspect > 2.5f ? frameAspect * 0.5f : frameAspect;
    }
    if (f.stereo == Stereo::TopBottom) {
        // 全高上下（1920x2160）每一眼是半張；半高上下（1920x1080）還原成整張
        return frameAspect < 1.2f ? frameAspect * 2.0f : frameAspect;
    }
    return frameAspect;
}

// 第 eye 眼（0 左、1 右）在整張影像裡的範圍（0..1，左上原點）：x0、y0、寬、高
inline void eyeRect(const Format& f, int eye, float r[4])
{
    r[0] = 0.0f;
    r[1] = 0.0f;
    r[2] = 1.0f;
    r[3] = 1.0f;
    if (f.stereo == Stereo::LeftRight) {
        r[0] = eye == 0 ? 0.0f : 0.5f;
        r[2] = 0.5f;
    }
    else if (f.stereo == Stereo::TopBottom) {
        r[1] = eye == 0 ? 0.0f : 0.5f;
        r[3] = 0.5f;
    }
}

// 自測；回傳失敗數。每個案例呼叫 report(名稱, 是否通過, 細節)（簽名同 xrlatch::selfTest）
inline int selfTest(const std::function<void(const char* name, bool ok, const std::string& detail)>& report)
{
    int failures = 0;
    auto check = [&](const char* nm, bool ok, const std::string& detail) {
        if (!ok) {
            failures++;
        }
        report(nm, ok, detail);
    };
    struct NameCase {
        const char* file;
        const char* want;  // nullptr＝沒有標記
    };
    static const NameCase kNames[] = {
        {"/home/u/Videos/Trip_360.mp4", "360-mono"},
        {"concert_180_LR.mkv", "180-sbs"},
        {"Avatar.2009.1080p.3D.HSBS.mkv", "flat-sbs"},
        {"movie-3D-HOU.mkv", "flat-tb"},
        {"https://x.example/v/clip_360_TB.mp4?sig=1#t", "360-tb"},
        {"vr180 beach.mp4", "180-sbs"},
        {"dive_360tb_8k.mp4", "360-tb"},
        {"room_180_mono.mp4", "180-mono"},
        {"Holiday 2024.mp4", nullptr},
        {"report_v1.80.mp4", nullptr},
        {"sbs.mp4", "flat-sbs"},
        // §VR-PLAYER-DETECT（2026-12-01）擴充的標記
        {"MONO_360_city.mp4", "360-mono"},
        {"pier_180x180_3dh.mp4", "180-sbs"},
        {"show-180-3DV.mp4", "180-tb"},
        {"clip_fisheye_sbs.mp4", "fisheye-sbs"},
        {"trip_MKX200.mp4", "fisheye200-sbs"},
        {"cam_vrca220_mono.mp4", "fisheye220-mono"},
        {"raw_RF52.mp4", "fisheye190-sbs"},
        {"drone-360x180.mp4", "360-mono"},
        {"Coffee.mp4", nullptr},
        // §REVIEW-1203：太常見的短字不當標記；rl 只在有投影標記時才算左右
        {"Santa Fe road trip.mp4", nullptr},
        {"Fish tank.mp4", nullptr},
        {"rl_vs_bots.mp4", nullptr},
        {"beach_180_RL.mp4", "180-sbs"},
        {"cam_fe190_rl.mp4", "fisheye190-sbs"},
        {"dual_FISHEYE_LR.mp4", "fisheye-sbs"},
    };
    int idx = 0;
    for (const NameCase& c : kNames) {
        Format f;
        const bool got = fromFileName(c.file, &f);
        const std::string want = c.want != nullptr ? c.want : "-";
        const std::string have = got ? name(f) : "-";
        char nm[48];
        std::snprintf(nm, sizeof(nm), "playerfmt-name-%d", idx);
        check(nm, have == want, std::string(c.file) + " -> " + have + " (want " + want + ")");
        idx++;
    }
    {
        // 名稱來回
        bool ok = true;
        std::string bad;
        for (int p = 0; p < 5; p++) {
            for (int s = 0; s < 3; s++) {
                Format f;
                f.projection = static_cast<Projection>(p);
                f.stereo = static_cast<Stereo>(s);
                Format g;
                if (!parse(name(f), &g) || g != f) {
                    ok = false;
                    bad += name(f) + " ";
                }
            }
        }
        Format g;
        ok = ok && !parse("auto", &g) && !parse("bogus", &g);
        // 魚眼的視角
        Format f200;
        ok = ok && parse("fisheye200-sbs", &f200) && f200.projection == Projection::Fisheye && f200.fisheyeFov() == 200 &&
             name(f200) == "fisheye200-sbs" && layoutCode(f200) == 1200 && parse("fisheye", &g) && name(g) == "fisheye-sbs" &&
             !parse("fisheye999-sbs", &g);
        check("playerfmt-name-roundtrip", ok, bad.empty() ? "ok" : bad);
    }
    {
        // 優先順序：使用者 > 中繼資料 > 檔名 > 預設
        Hints h;
        h.haveSpherical = true;
        h.sphericalEquirect = true;
        Source s1, s2, s3, s4;
        const Format a = decide("flat", h, "x_180_LR.mp4", &s1);
        const Format b = decide("auto", h, "x_180_LR.mp4", &s2);
        const Format c = decide("", Hints(), "x_180_LR.mp4", &s3);
        const Format d = decide("", Hints(), "x.mp4", &s4);
        const bool ok = name(a) == "flat" && s1 == Source::User && name(b) == "360-mono" && s2 == Source::Metadata &&
                        name(c) == "180-sbs" && s3 == Source::FileName && name(d) == "flat" && s4 == Source::Default;
        check("playerfmt-priority", ok, name(a) + "/" + name(b) + "/" + name(c) + "/" + name(d));
    }
    {
        // 中繼資料：180（裁邊）預設立體左右、立體資訊單獨出現
        Hints h;
        h.haveSpherical = true;
        h.sphericalEquirect = true;
        h.spherical180 = true;
        Format f;
        Hints st;
        st.haveStereo = true;
        st.stereo = Stereo::TopBottom;
        Format g;
        Hints mono;  // 只寫單眼、沒有全景資訊：不算數（交給檔名）
        mono.haveStereo = true;
        Format m;
        Source src;
        const Format byName = decide("", mono, "Lions 360 National Geographic", &src);
        const bool ok = fromHints(h, &f) && name(f) == "180-sbs" && fromHints(st, &g) && name(g) == "flat-tb" &&
                        !fromHints(mono, &m) && name(byName) == "360-mono" && src == Source::FileName;
        check("playerfmt-hints", ok, name(f) + "/" + name(g) + "/" + name(byName));
    }
    {
        // 每眼比例與範圍：半寬／全寬並排、半高／全高上下
        Format sbs;
        sbs.stereo = Stereo::LeftRight;
        Format tb;
        tb.stereo = Stereo::TopBottom;
        const float hs = eyeAspect(sbs, 1920.0f / 1080.0f), fs = eyeAspect(sbs, 3840.0f / 1080.0f);
        const float ht = eyeAspect(tb, 1920.0f / 1080.0f), ft = eyeAspect(tb, 1920.0f / 2160.0f);
        float r0[4], r1[4];
        eyeRect(tb, 1, r1);
        eyeRect(sbs, 0, r0);
        auto approx = [](float a, float b) { return a - b < 0.01f && b - a < 0.01f; };
        const bool ok = approx(hs, 1.778f) && approx(fs, 1.778f) && approx(ht, 1.778f) && approx(ft, 1.778f) && r1[1] == 0.5f &&
                        r1[3] == 0.5f && r0[0] == 0.0f && r0[2] == 0.5f;
        char buf[96];
        std::snprintf(buf, sizeof(buf), "hsbs=%.3f fsbs=%.3f htb=%.3f ftb=%.3f", static_cast<double>(hs),
                      static_cast<double>(fs), static_cast<double>(ht), static_cast<double>(ft));
        check("playerfmt-eye", ok, buf);
    }
    return failures;
}

}  // namespace playerfmt
