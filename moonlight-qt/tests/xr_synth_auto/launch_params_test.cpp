// VipleStream 2.0 §VR-MV-HALF（2026-12-05）：vrlaunchparams 的 vrMvHalf——/launch 的 query 與 <VipleStreamVRSession> 的解析。
// 只連 Qt6Core（不連 OpenXR、不開視窗）。建置：把 app 目錄、moonlight-common-c 的 src 目錄與 Qt 的 include 加進 -I，
// 連同 app/streaming/vr/vrlaunchparams.cpp 一起編，連 Qt6Core。主機那一半的測試在 Sunshine/tests/unit/test_vr_mv_half.cpp
#include "streaming/vr/vrlaunchparams.h"

#include <Limelight.h>  // VIPLE_VR_CLIENT_CAP_*（§MV-PKT-1024）

#include <cstdio>

static int g_Fail = 0;
#define CHECK(cond, msg)                                              \
    do {                                                              \
        if (!(cond)) {                                                \
            std::printf("FAIL line %d: %s\n", __LINE__, msg);         \
            g_Fail++;                                                 \
        }                                                             \
    } while (0)

int main()
{
    {
        VrLaunchConfig c;
        const QString base = c.toQuery();
        CHECK(!base.contains("vrMvHalf") && !base.contains("vrSrvFruc"), "default query carries neither key");
        c.mvHalf = true;
        const QString q = c.toQuery();
        CHECK(q.contains("&vrMvHalf=1"), "mvHalf -> &vrMvHalf=1");
        CHECK(!q.contains("vrSrvFruc"), "mvHalf alone must not ask for vectors on every frame");
        QString without = q;
        without.remove("&vrMvHalf=1");
        CHECK(without == base, "the rest of the query is unchanged");
        c.srvFruc = true;  // 整場都要：只帶 vrSrvFruc
        const QString both = c.toQuery();
        CHECK(both.contains("&vrSrvFruc=1") && !both.contains("vrMvHalf"), "srvFruc wins, vrMvHalf is not sent");
    }
    {
        // §VR-DEV-NOLEARN（2026-12-19）：一般場次不帶 vrDev；開發用場次帶在最後，其他部分不變
        VrLaunchConfig c;
        const QString base = c.toQuery();
        CHECK(!base.contains("vrDev"), "default query carries no vrDev");
        c.devMask = 6;
        const QString q = c.toQuery();
        CHECK(q.endsWith("&vrDev=6"), "devMask -> &vrDev=<mask> at the end");
        QString without = q;
        without.remove("&vrDev=6");
        CHECK(without == base, "the rest of the query is unchanged");
    }
    {
        // §MV-PKT-1024：預設就宣告接收緩衝放得下向量資料報（0x200），主機才會在封包 1024 的場次送向量
        VrLaunchConfig c;
        CHECK(VIPLE_VR_CLIENT_CAP_MV_DGRAM_RX == 0x200, "MV_DGRAM_RX is 0x200");
        CHECK((c.caps & VIPLE_VR_CLIENT_CAP_MV_DGRAM_RX) != 0, "default caps declare MV_DGRAM_RX");
        bool ok = false;
        const QString q = c.toQuery();
        const int at = q.indexOf("&vrCaps=");
        const uint32_t sent = at < 0 ? 0 : q.mid(at + 8).section('&', 0, 0).toUInt(&ok, 16);
        CHECK(ok && (sent & VIPLE_VR_CLIENT_CAP_MV_DGRAM_RX) != 0, "vrCaps in the query carries 0x200");
    }
    {
        // §VR-AV1-RFI：預設宣告停送期間認得作廢參考的恢復幀；server 回 holdRfi=1 才啟用
        VrLaunchConfig c;
        CHECK(VIPLE_VR_CLIENT_CAP_HOLD_RFI == 0x1000, "HOLD_RFI is 0x1000");
        CHECK((c.caps & VIPLE_VR_CLIENT_CAP_HOLD_RFI) != 0, "default caps declare HOLD_RFI");
    }
    const QString head = "proto=1;packed=2880x1440;hz=144;codec=hevc;layout=sbs;overscan=0;recovery=idr;irFrames=0;"
                         "transport=rtp;universeId=1447645260;session=abc;mode=pcvr;multilink=1";
    {
        const VrSessionInfo oldHost = VrSessionInfo::parse(head);  // 舊 host：兩個欄位都沒有
        CHECK(oldHost.valid, "old host reply parses");
        CHECK(!oldHost.srvFruc && !oldHost.mvHalf, "old host: no vectors, no half-only");
        CHECK(!oldHost.describe().contains("vrMvHalf"), "describe: nothing extra for an old host");
    }
    {
        const VrSessionInfo rfi = VrSessionInfo::parse(head + ";lossHold=1;holdRfi=1");
        CHECK(rfi.valid && rfi.lossHold && rfi.holdRfi, "holdRfi=1 parses");
        CHECK(rfi.describe().contains(" lossHold=1 holdRfi=1"), "describe shows holdRfi");
        CHECK(!VrSessionInfo::parse(head + ";lossHold=1").holdRfi, "lossHold alone: IDR only");
    }
    {
        const VrSessionInfo every = VrSessionInfo::parse(head + ";vrSrvFruc=1");
        CHECK(every.valid && every.srvFruc && !every.mvHalf, "vrSrvFruc=1 alone: vectors on every frame");
    }
    {
        const VrSessionInfo half = VrSessionInfo::parse(head + ";vrSrvFruc=1;vrMvHalf=1");
        CHECK(half.valid && half.srvFruc && half.mvHalf, "new host: vectors, only at half rate");
        CHECK(half.describe().contains(" vrSrvFruc=1") && half.describe().contains(" vrMvHalf=1"), "describe shows both");
    }
    {
        const VrSessionInfo zero = VrSessionInfo::parse(head + ";vrSrvFruc=1;vrMvHalf=0");
        CHECK(zero.valid && zero.srvFruc && !zero.mvHalf, "vrMvHalf=0 is not an agreement");
    }
    {
        // 欄位順序不影響；只有 vrMvHalf=1 而沒有 vrSrvFruc=1 的回覆不算同意（由 SynthGate::hostHalfVectorsAgreed 判斷）
        const VrSessionInfo swapped = VrSessionInfo::parse(head + ";vrMvHalf=1;vrSrvFruc=1;lossHold=1");
        CHECK(swapped.valid && swapped.srvFruc && swapped.mvHalf && swapped.lossHold, "key order does not matter");
        const VrSessionInfo lone = VrSessionInfo::parse(head + ";vrMvHalf=1");
        CHECK(lone.valid && !lone.srvFruc && lone.mvHalf, "vrMvHalf=1 alone parses, vectors are still not agreed");
    }
    std::printf("%s (%d failure%s)\n", g_Fail == 0 ? "PASS" : "FAIL", g_Fail, g_Fail == 1 ? "" : "s");
    return g_Fail == 0 ? 0 : 1;
}
