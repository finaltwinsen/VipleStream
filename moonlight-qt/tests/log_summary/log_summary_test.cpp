// §SUMMARY-LAST：匿名 log 的摘要只算最後一場（app/backend/logsummary.h）。
#include "backend/logsummary.h"

#include <cstdio>

static int g_fail = 0;
static int g_checks = 0;

static void eq(const char* what, const std::string& got, const std::string& want)
{
    ++g_checks;
    if (got != want) {
        ++g_fail;
        std::printf("FAIL %s\n  got  %s\n  want %s\n", what, got.c_str(), want.c_str());
    }
}

static std::string L(const std::string& s)
{
    return "00:00:01 - SDL Info (0): " + s + "\n";
}

static std::string start(const char* id, const char* size, const char* fmt, const char* fps)
{
    return L(std::string("Video stream is ") + size + " (format " + fmt + ")") + L("[VIPLE-AUD-MON] server audio status 0 (v1)")
        + L(std::string("[VIPLE-SESSION] host=h app=1 fps=") + fps + " bitrate=20000 codecs=" + fmt)
        + L(std::string("[VIPLE-STREAM-ID] start id=") + id + " role=client");
}

static std::string net(int rx, int drop, const char* fmt)
{
    return L("[VIPLE-NET10] secs=10 received=" + std::to_string(rx) + " decoded=1 networkDropped=" + std::to_string(drop) + " decodeMeanMs p50=0.28 fmt=" + fmt + " dups=0");
}

static const std::string A = "AAAABBBBCCCC";
static const std::string B = "DDDDEEEEFFFF";

int main()
{
    using LogSummary::summarize;
    const std::string first = start(A.c_str(), "2560x1440x120", "0x100", "120") + L("[VIPLE-SRV-CAP] verdict=encode_slow newFps=26.4")
        + net(500, 500, "0x100") + L("[VIPLE-2D-PERF] fps=20.0 x") + L("[VIPLE-AUD-MON] server audio status 1") + L("[VIPLE-STREAM-ID] end id=" + A + " dur=5");
    const std::string opening = start(B.c_str(), "1920x1080x30", "0x1000", "30");
    const std::string alive = L("[VIPLE-STREAM-ID] alive id=" + B + " t=2100") + net(300, 0, "0x1000") + L("[VIPLE-2D-PERF] fps=30.0 x");
    const std::string end = L("[VIPLE-STREAM-ID] end id=" + B + " dur=5556");
    const std::string want = "sessions=1 res=1920x1080@30 codec=av1 avgFps=30.0 loss=0.00% audio=ok";

    // 兩場都在同一段裡：只算後面那場
    eq("last of two", summarize(first + opening, first + opening + alive + end, true), want);
    // 開場的音訊狀態比 [VIPLE-SESSION] 早，不可以被當成前一場的
    eq("audio before session", summarize({}, first + opening, true), "sessions=1 res=1920x1080@30 codec=av1 audio=ok");
    // 長場次：要送的那一段沒有開場，檔頭只有更早的別場 → 不可以拿來用；格式從正在解的那一行看
    eq("head is another stream", summarize(first, alive + end, true), "sessions=1 codec=av1 avgFps=30.0 loss=0.00%");
    // 檔頭是同一場：開場設定從那裡補
    eq("head is this stream", summarize(first + opening, alive + end, true), want);
    // 檔頭裡就判定過主機太慢，後面都正常：照舊留著非正常的
    eq("verdict from the head", summarize(opening + L("[VIPLE-SRV-CAP] verdict=encode_slow n=1"), alive + L("[VIPLE-SRV-CAP] verdict=ok n=1") + end, true), want + " srvCap=encode_slow");
    eq("bad verdict stays", summarize({}, opening + L("[VIPLE-SRV-CAP] verdict=content_slow n=1") + L("[VIPLE-SRV-CAP] verdict=ok_dup n=1"), true),
       "sessions=1 res=1920x1080@30 codec=av1 audio=ok srvCap=content_slow");
    // 只有要求的清單、看不出是哪一種：不寫，不要猜
    eq("several codecs", summarize({}, L("[VIPLE-SESSION] host=h app=1 fps=60 bitrate=1 codecs=0x1101"), true), "sessions=1");
    // 兩段重疊：取樣只算一次
    eq("overlap", summarize(opening + net(90, 10, "0x1000"), opening + net(90, 10, "0x1000"), false), "res=1920x1080@30 codec=av1 loss=10.00% audio=ok");
    // 沒有串流過
    eq("nothing", summarize("abc\n", "abc", false), "");
    std::printf("log_summary: %d checks, %d failed\n", g_checks, g_fail);
    return g_fail ? 1 : 0;
}
