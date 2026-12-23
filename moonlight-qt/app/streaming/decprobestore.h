#pragma once

// §DEC-PROBE-STORE（2026-12-23）：解碼器探測結果跨場保存。
//
// 開場前要先建一個測試解碼器確認每種編碼能不能硬體解碼。頭盔上每次約 190 ms，影像編碼選「自動」時 HEVC 與 AV1 各一次，
// 每場合計中位數約 376 ms，全在 initialize() 的主執行緒上（XR 那一段先做完了，等的就是它）。結果幾乎不會變：
// 決定它的是核心驅動、系統映像、client 版本、尺寸與幾個設定。
//
// 規則：
//   - 只存「硬體解碼成功」。失敗與軟體解碼不存，下一場一定重新探測（暫時性的失敗不能變成永久）。
//   - 鍵含所有會影響結果的東西（下面的 Inputs）；任何一項不同就是沒命中。尺寸用實際的寬、高、fps，不分級：同一台裝置的尺寸
//     就那幾種，分級省不到什麼，卻會讓接近硬體上限的尺寸沿用較小尺寸的結果。
//   - 真的解碼器建不起來、或串流中解碼器出錯要重建時整份丟掉（session.cpp），下一場重新探測。
//   - 讀不懂的內容（舊格式、寫壞）一律當成沒有。
//
// 只在頭盔用（呼叫端判斷）：桌面一次探測 55～110 ms，而且會換顯示卡、換驅動、多張卡，省的不值得冒險。
// 純邏輯，不依賴 Qt／SDL／FFmpeg，單元測試在 moonlight-qt/tests/dec_probe_store。

#include <cstddef>
#include <cstdio>
#include <string>
#include <vector>

namespace DecProbeStore {

constexpr const char* kHeader = "decprobe1";
constexpr size_t kMaxEntries = 16;  // 編碼 × 尺寸 × 更新率用不到這麼多；滿了丟最舊的

struct Inputs {
    std::string clientVersion;
    std::string driverStamp;  // 核心與系統映像（V4L2 驅動在核心、韌體在系統映像）
    std::string videoDriver;  // SDL 的視訊後端
    int videoFormat = 0;
    int vds = 0;
    int width = 0;
    int height = 0;
    int frameRate = 0;
    int renderer = 0;             // 會改變挑到哪個解碼器或 renderer 的設定
    int videoFrontend = 0;
    int frucBackend = 0;
    bool frameInterpolation = false;
    bool flatMvExpected = false;  // 上一場平面串流協商留下的狀態，會改變 renderer 的選擇
};

struct Props {
    int capabilities = 0;
    int colorSpace = 0;
    int colorRange = 0;
    bool alwaysFullScreen = false;
};

struct Entry {
    std::string key;
    Props props;
};

// 欄位分隔用 tab 與換行；字串裡的控制字元換成空白，免得一筆被拆成兩筆
inline std::string clean(const std::string& s)
{
    std::string out = s;
    for (char& c : out) {
        if (static_cast<unsigned char>(c) < 0x20) {
            c = ' ';
        }
    }
    return out;
}

// 缺版本、驅動或尺寸就回空字串：不知道在什麼環境，不能存也不能用
inline std::string makeKey(const Inputs& in)
{
    if (in.clientVersion.empty() || in.driverStamp.empty() || in.videoFormat == 0 || in.width <= 0 || in.height <= 0 ||
            in.frameRate <= 0) {
        return std::string();
    }
    char nums[192];
    std::snprintf(nums, sizeof(nums), "fmt=0x%x;vds=%d;%dx%d@%d;r=%d;vf=%d;fb=%d;fi=%d;mv=%d", in.videoFormat, in.vds, in.width,
                  in.height, in.frameRate, in.renderer, in.videoFrontend, in.frucBackend, in.frameInterpolation ? 1 : 0,
                  in.flatMvExpected ? 1 : 0);
    return clean(std::string(nums) + ";sdl=" + in.videoDriver + ";v=" + in.clientVersion + ";drv=" + in.driverStamp);
}

inline const Entry* find(const std::vector<Entry>& entries, const std::string& key)
{
    if (key.empty()) {
        return nullptr;
    }
    for (const Entry& e : entries) {
        if (e.key == key) {
            return &e;
        }
    }
    return nullptr;
}

// 同一個鍵換成新的；加在最後。版本或驅動不同的舊項目一起清掉（它們不會再命中）
inline void put(std::vector<Entry>* entries, const std::string& key, const Props& props)
{
    if (key.empty()) {
        return;
    }
    const size_t envAt = key.find(";v=");
    const std::string env = envAt == std::string::npos ? std::string() : key.substr(envAt);
    std::vector<Entry> kept;
    for (const Entry& e : *entries) {
        const bool sameEnv = e.key.size() >= env.size() && e.key.compare(e.key.size() - env.size(), env.size(), env) == 0;
        if (e.key != key && sameEnv) {
            kept.push_back(e);
        }
    }
    kept.push_back({key, props});
    if (kept.size() > kMaxEntries) {
        kept.erase(kept.begin(), kept.begin() + static_cast<std::ptrdiff_t>(kept.size() - kMaxEntries));
    }
    entries->swap(kept);
}

inline std::string serialize(const std::vector<Entry>& entries)
{
    std::string out = kHeader;
    for (const Entry& e : entries) {
        char nums[80];
        std::snprintf(nums, sizeof(nums), "\n%d\t%d\t%d\t%d\t", e.props.capabilities, e.props.colorSpace, e.props.colorRange,
                      e.props.alwaysFullScreen ? 1 : 0);
        out += nums;
        out += e.key;
    }
    return out;
}

inline std::vector<Entry> parse(const std::string& text)
{
    std::vector<Entry> out;
    size_t at = text.find('\n');
    if (text.substr(0, at) != kHeader) {
        return out;
    }
    while (at != std::string::npos && out.size() < kMaxEntries) {
        const size_t begin = at + 1;
        at = text.find('\n', begin);
        const std::string line = text.substr(begin, at == std::string::npos ? std::string::npos : at - begin);
        Entry e;
        int full = 0, used = 0;
        if (std::sscanf(line.c_str(), "%d\t%d\t%d\t%d%n", &e.props.capabilities, &e.props.colorSpace, &e.props.colorRange, &full,
                        &used) != 4 ||
                (full != 0 && full != 1) || static_cast<size_t>(used) + 1 >= line.size() || line[static_cast<size_t>(used)] != '\t') {
            return std::vector<Entry>();  // 有一筆寫壞，整份不信
        }
        e.props.alwaysFullScreen = full == 1;
        e.key = line.substr(static_cast<size_t>(used) + 1);
        out.push_back(e);
    }
    return out;
}

} // namespace DecProbeStore
