// §HOTSPOT-5G-FALLBACK 的純邏輯測試（streaming/framehotspotlogic.h）。不連 Qt。
#include "streaming/framehotspotlogic.h"

#include <cstdio>

using namespace framehotspot;

static int g_fail = 0;
#define CHECK(c)                                                  \
    do {                                                          \
        if (!(c)) {                                               \
            std::printf("FAIL %s:%d %s\n", __FILE__, __LINE__, #c); \
            ++g_fail;                                             \
        }                                                         \
    } while (0)

int main()
{
    // 頻率與頻道
    CHECK(bandOfMhz(5745) == VIPLE_VR_HOTSPOT_BAND_5GHZ && channelOfMhz(5745) == 149);
    CHECK(bandOfMhz(5180) == VIPLE_VR_HOTSPOT_BAND_5GHZ && channelOfMhz(5180) == 36);
    CHECK(bandOfMhz(6135) == VIPLE_VR_HOTSPOT_BAND_6GHZ && channelOfMhz(6135) == 37);
    CHECK(channelOfMhz(5955) == 1 && channelOfMhz(5935) == 2 && channelOfMhz(7115) == 233);
    CHECK(bandOfMhz(2437) == VIPLE_VR_HOTSPOT_BAND_2GHZ && channelOfMhz(2437) == 6 && channelOfMhz(2484) == 14);
    CHECK(bandOfMhz(0) == VIPLE_VR_HOTSPOT_BAND_UNKNOWN && channelOfMhz(0) == 0 && bandOfMhz(5000) == 0 && bandOfMhz(60480) == 0);

    // create 指令
    const std::string six = makeCreate("My AP", "secretkey", kMode6GHz);
    CHECK(six == "create\tMy AP\tsecretkey\thbs6\tnoroute\t--hidden");
    CHECK(modeOf(six) == "hbs6");
    CHECK(withMode(six, kModeSameChannel) == "create\tMy AP\tsecretkey\tscs\tnoroute\t--hidden");
    CHECK(withMode("create\ta\tb\thbs6", kModeSameChannel) == "create\ta\tb\tscs");
    CHECK(withMode("create\thbs6\thbs6hbs6\thbs6\twlan9", kModeSameChannel) == "create\thbs6\thbs6hbs6\tscs\twlan9");  // 名稱與金鑰裡的字樣不動
    CHECK(modeOf("teardown").empty() && modeOf("create\ta\tb").empty() && modeOf("create\ta\tb\t").empty() && withMode("status", "scs").empty());
    CHECK(makeCreate("", "secretkey", kMode6GHz).empty() && makeCreate("a\tb", "secretkey", kMode6GHz).empty() &&
          makeCreate("ab", "short", kMode6GHz).empty() && makeCreate(std::string(33, 'a'), "secretkey", kMode6GHz).empty());

    // 什麼時候切
    const int need = VIPLE_VR_HS_F_NEED_5GHZ;
    CHECK(wantsFiveGHz(VIPLE_VR_HS_UNREACHABLE, need, true, false, false));
    CHECK(wantsFiveGHz(VIPLE_VR_HS_UNREACHABLE, need | VIPLE_VR_HS_F_SEEN, true, false, false));
    CHECK(!wantsFiveGHz(VIPLE_VR_HS_UNREACHABLE, VIPLE_VR_HS_F_SEEN, true, false, false));  // 沒有旗標＝單純連不到
    CHECK(!wantsFiveGHz(VIPLE_VR_HS_TRYING, need, true, false, false));
    CHECK(!wantsFiveGHz(VIPLE_VR_HS_UNREACHABLE, need, false, false, false));  // 熱點沒開
    CHECK(!wantsFiveGHz(VIPLE_VR_HS_UNREACHABLE, need, true, true, false));    // 已經有連線走熱點
    CHECK(!wantsFiveGHz(VIPLE_VR_HS_UNREACHABLE, need, true, false, true));    // 每場一次

    // 切換期間送來的舊結論
    CHECK(!verdictIsCurrent(VIPLE_VR_HS_UNREACHABLE, false, 0) && !verdictIsCurrent(VIPLE_VR_HS_FAILED, false, kScsVerdictMinS - 1));
    CHECK(verdictIsCurrent(VIPLE_VR_HS_UNREACHABLE, true, 1) && verdictIsCurrent(VIPLE_VR_HS_UNREACHABLE, false, kScsVerdictMinS));
    CHECK(verdictIsCurrent(VIPLE_VR_HS_TRYING, false, 0) && verdictIsCurrent(VIPLE_VR_HS_NO_ADAPTER, false, 0));

    // 照紀錄暫停的寬限
    CHECK(nearlyJoined(VIPLE_VR_HS_TRYING, VIPLE_VR_HS_F_RESTARTED) && nearlyJoined(VIPLE_VR_HS_LEFT, VIPLE_VR_HS_F_SEEN));
    CHECK(!nearlyJoined(VIPLE_VR_HS_TRYING, 0) && !nearlyJoined(VIPLE_VR_HS_UNREACHABLE, VIPLE_VR_HS_F_SEEN) && !nearlyJoined(VIPLE_VR_HS_TRYING, need));

    // 還原
    CHECK(staleRestore("2", "scs", "hbs6") == StaleRestore::SwitchBack);
    CHECK(staleRestore("2", "hbs6", "hbs6") == StaleRestore::Discard && staleRestore("2", "", "hbs6") == StaleRestore::Discard);
    CHECK(staleRestore("2", "scs", "scs") == StaleRestore::Discard && staleRestore("0", "scs", "hbs6") == StaleRestore::Create);

    // 熱點資訊
    Info i;
    CHECK(!infoOverride("", 6, 37, 6135, 0, 0, &i) && !infoOverride("hbs6", 6, 37, 6135, 0, 0, &i));
    CHECK(infoOverride("scs", 6, 37, 0, 5745, 149, &i) && i.band == 5 && i.channel == 149 && i.auth == VIPLE_VR_HOTSPOT_AUTH_WPA3_SAE);
    CHECK(infoOverride("hbs6", 5, 149, 0, 5745, 149, &i) && i.band == 6 && i.channel == 0);
    CHECK(infoOverride("hbs6", 5, 149, 6135, 0, 149, &i) && i.band == 6 && i.channel == 37);
    // 家用在 6 GHz：hbs6 開在 5 GHz，照實際的送
    for (const char* mode : {"", "hbs6"}) {
        i = Info();
        CHECK(infoOverride(mode, 6, 36, 5180, 0, 0, &i) && i.band == 5 && i.channel == 36 && i.auth == VIPLE_VR_HOTSPOT_AUTH_WPA3_SAE);
        CHECK(infoOverride(mode, 6, 37, 5200, 0, 0, &i) && i.band == 5 && i.channel == 40);  // hotspot.json 還是舊的
        CHECK(infoOverride(mode, 6, 37, 0, 6135, 0, &i) && i.band == 5 && i.channel == 0);   // 剛 create、還沒起來
        CHECK(infoOverride(mode, 6, 36, 0, 6135, 0, &i) && i.band == 5 && i.channel == 36);
        CHECK(infoOverride(mode, 6, 36, 0, 0, 0, &i) && i.band == 5 && i.channel == 36);     // 都讀不到：看頻道合不合理
        CHECK(!infoOverride(mode, 6, 36, 0, 5745, 0, &i));                                   // 家用在 5 GHz：熱點會在 6 GHz，那個 36 是舊的
        CHECK(!infoOverride(mode, 6, 37, 0, 0, 0, &i) && !infoOverride(mode, 6, 0, 0, 0, 0, &i) && !infoOverride(mode, 6, 149, 0, 0, 0, &i));
    }
    CHECK(infoOverride("hbs6", 5, 36, 5180, 0, 0, &i) && i.band == 5 && i.channel == 36);
    CHECK(!infoOverride("", 5, 36, 5180, 0, 0, &i) && !infoOverride("", 2, 6, 2437, 0, 0, &i));
    CHECK(bandOfAp(0, 6135) == 5 && bandOfAp(6135, 6135) == 6 && bandOfAp(0, 5745) == 0 && bandOfAp(5180, 5745) == 5 && bandOfAp(0, 0) == 0);

    // 紀錄
    std::vector<Need5Entry> e;
    addNeed5(e, "h1", 1000);
    addNeed5(e, "h2", 2000);
    addNeed5(e, "h1", 3000);
    e = parseNeed5(formatNeed5(e) + "bad\n\tx\nh3\tnope\nh4\t\n");
    CHECK(e.size() == 2 && need5At(e, "h1", 3000) == 3000 && need5At(e, "h2", 2500) == 2000 && need5At(e, "h3", 3000) == 0);
    CHECK(need5At(e, "h1", 3000 + kNeed5KeepS) == 0 && need5At(e, "h1", 2999) == 0);
    for (int n = 0; n < 20; ++n) {
        addNeed5(e, "x" + std::to_string(n), 4000 + n);
    }
    CHECK(static_cast<int>(e.size()) == kNeed5MaxHosts && need5At(e, "x19", 5000) == 4019 && need5At(e, "h1", 5000) == 0);

    std::printf(g_fail == 0 ? "frame_hotspot logic: all passed\n" : "frame_hotspot logic: %d failed\n", g_fail);
    return g_fail == 0 ? 0 : 1;
}
