#pragma once

// §LOGDROP-1127：匿名 log 開頭的 `# summary:`。只用 log 裡固定格式的數字與代碼，不搬自由文字；欄位找不到就省略。
//
// 同一個檔可以有好幾場（同一次開啟程式串流了幾次）。§SUMMARY-LAST（2.1.239）：一律只算最後一場——以前是整個檔掃到底，
// 後面那場沒寫到的欄位會留著前面某一場的值，例如最後一場是 AV1 卻寫 h265、早就換過主機了還寫那台編碼太慢。
// 純邏輯、不需要 Qt；測試在 tests/log_summary。

#include <cstdio>
#include <cstdlib>
#include <string>
#include <string_view>

namespace LogSummary {

struct Scan {
    std::string res;
    std::string fps;
    std::string codec;
    std::string audio;
    std::string srvCap;
    std::string id;         // 這一場的編號
    bool started = false;   // 開場的那幾行在這一段文字裡
    bool ended = false;
    long long received = 0;
    long long dropped = 0;
    double fpsSum = 0.0;
    int fpsCount = 0;
};

/** key 後面連續的、在 allowed 裡的字，最多 max 個；沒有 key 回空字串 */
inline std::string after(std::string_view line, std::string_view key, std::string_view allowed, size_t max)
{
    const size_t p = line.find(key);
    if (p == std::string_view::npos) {
        return {};
    }
    std::string_view rest = line.substr(p + key.size());
    rest = rest.substr(0, rest.find_first_not_of(allowed));
    return std::string(rest.substr(0, max));
}

inline constexpr std::string_view kDigits = "0123456789";
inline constexpr std::string_view kHex = "0123456789abcdefABCDEF";

/** VIDEO_FORMAT_* 的遮罩（定義同 MoonBridge）。同時有好幾種時看不出用哪一種，回空字串 */
inline std::string codecOf(const std::string& hex)
{
    const unsigned long mask = std::strtoul(hex.c_str(), nullptr, 16);
    std::string out;
    int kinds = 0;
    const auto add = [&](unsigned long bits, const char* name) {
        if (mask & bits) {
            out = name;
            ++kinds;
        }
    };
    add(0x00F00000u, "pyrowave");
    add(0x0000000Fu, "h264");
    add(0x00000F00u, "h265");
    add(0x0000F000u, "av1");
    return kinds == 1 ? out : std::string();
}

inline bool capOk(const std::string& v)
{
    return v == "ok" || v == "ok_dup" || v == "unknown";
}

/** 有過非正常的判定就留最後一個非正常的（content_slow＝主機上的新畫面不足、encode_slow／host_stall＝主機慢） */
inline void addCap(std::string& to, const std::string& verdict)
{
    if (!verdict.empty() && (!capOk(verdict) || to.empty() || capOk(to))) {
        to = verdict;
    }
}

inline Scan scan(std::string_view text)
{
    Scan s;
    while (!text.empty()) {
        const size_t nl = text.find('\n');
        const std::string_view line = text.substr(0, nl);
        text = nl == std::string_view::npos ? std::string_view() : text.substr(nl + 1);
        const auto has = [line](std::string_view what) { return line.find(what) != std::string_view::npos; };

        // 開場的順序：Video stream is →（音訊狀態）→ [VIPLE-SESSION] → [VIPLE-STREAM-ID] start。
        // 結束之後又看到其中一行，就是下一場：前一場的全部不算
        const bool setup = has("Video stream is ");
        const bool session = has("[VIPLE-SESSION]");
        const std::string status = after(line, "server audio status ", "0123", 1);
        if (s.ended && (setup || session || !status.empty())) {
            s = Scan();
        }
        if (setup) {
            // Video stream is 1920x1080x60 (format 0x1000)
            const std::string size = after(line, "Video stream is ", "0123456789x", 24);
            const size_t last = size.rfind('x');
            if (last != std::string::npos && last > size.find('x')) {
                s.res = size.substr(0, last);
                s.fps = size.substr(last + 1);
            }
            s.codec = codecOf(after(line, "(format 0x", kHex, 8));
            s.started = true;
        }
        if (session) {
            const std::string fps = after(line, " fps=", "0123456789.", 8);
            if (!fps.empty()) {
                s.fps = fps;
            }
            if (s.codec.empty()) {
                s.codec = codecOf(after(line, "codecs=0x", kHex, 8));
            }
            s.started = true;
        }
        if (!status.empty()) {
            s.audio = status == "1" ? "stalled" : status == "3" ? "none" : "ok";
        }
        if (has("[VIPLE-STREAM-ID]")) {
            const std::string id = after(line, " id=", "ABCDEFGHJKLMNPQRSTUVWXYZ23456789", 12);
            if (!id.empty()) {
                s.id = id;
            }
            s.ended = has("[VIPLE-STREAM-ID] end");
        }
        if (has("[VIPLE-2D-PERF]")) {
            const double fps = std::strtod(after(line, "fps=", "0123456789.", 16).c_str(), nullptr);
            if (fps > 0.0) {
                s.fpsSum += fps;
                ++s.fpsCount;
            }
        }
        // §SRV-LIMIT（2026-12-13）：server 的擷取／編碼判定（common-c 收到 0x5511、判定變了才記的那一行）。
        // 匿名 log 的 SERVER_LIMITED 靠這個分開「遊戲本身慢」與「主機跟不上」
        addCap(s.srvCap, after(line, "[VIPLE-SRV-CAP] verdict=", "abcdefghijklmnopqrstuvwxyz_", 16));
        // 丟包率用影像的實際丟幀（每 10 秒的 received／networkDropped 累加），不可用 [VIPLE-MPQUIC] 路徑行的 loss=N%：
        // 那是上行短視窗的比例，外部報告因此出現過 loss=45.5% 但影像一格都沒掉（2026-11-28 更正）
        if (has("[VIPLE-NET10]")) {
            const std::string rx = after(line, " received=", kDigits, 12);
            const std::string drop = after(line, " networkDropped=", kDigits, 12);
            if (!rx.empty() && !drop.empty()) {
                s.received += std::atoll(rx.c_str());
                s.dropped += std::atoll(drop.c_str());
            }
            const std::string codec = codecOf(after(line, " fmt=0x", kHex, 8));
            if (!codec.empty()) {
                s.codec = codec; // 實際在解的格式，比開場要求的準
            }
        }
    }
    return s;
}

/** head＝檔頭（給開場設定）、body＝要送的那一段（給取樣；兩段會重疊，取樣只算 body 的）。沒有東西可寫回空字串 */
inline std::string summarize(std::string_view head, std::string_view body, bool sessionEnd)
{
    Scan s = scan(body);
    if (!s.started) {
        // 開場那幾行不在 body 裡才看檔頭，而且要是同一場
        const Scan h = scan(head);
        if (s.id.empty() || h.id == s.id) {
            const auto fill = [](std::string& to, const std::string& from) {
                if (to.empty()) {
                    to = from;
                }
            };
            fill(s.res, h.res);
            fill(s.fps, h.fps);
            fill(s.codec, h.codec);
            fill(s.audio, h.audio);
            if (s.srvCap.empty() || (capOk(s.srvCap) && !capOk(h.srvCap) && !h.srvCap.empty())) {
                s.srvCap = h.srvCap;
            }
        }
    }

    std::string out;
    const auto put = [&out](const std::string& part) {
        out += out.empty() ? part : ' ' + part;
    };
    const auto number = [](double v, int digits) {
        char buf[32];
        std::snprintf(buf, sizeof(buf), "%.*f", digits, v);
        return std::string(buf);
    };
    if (sessionEnd) {
        // 串流結束一定有一場（client 端的 log 沒有 server 的 CLIENT CONNECTED 可以數）
        put("sessions=1");
    }
    if (!s.res.empty()) {
        put("res=" + s.res + (s.fps.empty() ? std::string() : '@' + s.fps));
    }
    if (!s.codec.empty()) {
        put("codec=" + s.codec);
    }
    if (s.fpsCount > 0) {
        put("avgFps=" + number(s.fpsSum / s.fpsCount, 1));
    }
    if (s.received + s.dropped > 0) {
        put("loss=" + number(100.0 * static_cast<double>(s.dropped) / static_cast<double>(s.received + s.dropped), 2) + '%');
    }
    if (!s.audio.empty()) {
        put("audio=" + s.audio);
    }
    if (!s.srvCap.empty()) {
        put("srvCap=" + s.srvCap);
    }
    return out;
}

} // namespace LogSummary
