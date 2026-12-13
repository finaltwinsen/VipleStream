/**
 * @file tests/unit/test_vr_game_exit.cpp
 * @brief §VR-GAME-CRASH：遊戲行程的結束碼 → 是不是自己當掉。
 */
#include "../tests_common.h"

#include <src/vr/vr_game_exit.h>

using vr::game_exit::crashed;
using vr::game_exit::describe;

TEST(VrGameExit, AccessViolationIsACrash) {
  // 2026-12-05 配戴那一場：Steam 的 gameprocess_log 記 exit code -1073741819
  EXPECT_TRUE(crashed(static_cast<uint32_t>(-1073741819)));
  EXPECT_TRUE(crashed(0xC0000005u));
  EXPECT_STREQ(describe(0xC0000005u), "access violation");
}

TEST(VrGameExit, OtherFatalStatusesAreCrashes) {
  EXPECT_TRUE(crashed(0xC00000FDu));  // 堆疊溢位
  EXPECT_TRUE(crashed(0xC0000409u));  // fail-fast
  EXPECT_TRUE(crashed(0xC0000374u));  // 堆積損壞
  EXPECT_TRUE(crashed(0xC000001Du));  // 不合法的指令
  EXPECT_TRUE(crashed(0xC0000135u));  // 找不到 DLL
  EXPECT_TRUE(crashed(0xE06D7363u));  // C++ 例外
  EXPECT_TRUE(crashed(0xE0434352u));  // .NET 例外
  EXPECT_TRUE(crashed(0x80000003u));  // 中斷點
  EXPECT_STREQ(describe(0xC0000409u), "fail-fast (stack buffer overrun or abort)");
  EXPECT_STREQ(describe(0xC0000096u), "unhandled exception");  // 沒有專屬說明的也要有字
}

TEST(VrGameExit, NormalExitsAreNotCrashes) {
  EXPECT_FALSE(crashed(0));
  EXPECT_FALSE(crashed(1));  // 遊戲自己回的錯誤碼、或工作管理員結束
  EXPECT_FALSE(crashed(2));
  EXPECT_FALSE(crashed(259));  // STILL_ACTIVE：呼叫端不該拿它來問，問了也不能說是當掉
  EXPECT_STREQ(describe(0), "");
}

TEST(VrGameExit, BeingKilledIsNotACrash) {
  EXPECT_FALSE(crashed(0xFFFFFFFFu));  // Stop-Process／TerminateProcess(-1)
  EXPECT_FALSE(crashed(0xC000013Au));  // 主控台被關掉
  EXPECT_FALSE(crashed(0x40010004u));  // DBG_TERMINATE_PROCESS
  EXPECT_STREQ(describe(0xFFFFFFFFu), "");
  EXPECT_STREQ(describe(0xC000013Au), "");
}

TEST(VrGameExit, HresultStyleCodesAreNotCrashes) {
  // 有些程式拿 HRESULT 當結束碼（0x8007xxxx）：是它自己決定結束，不是例外
  EXPECT_FALSE(crashed(0x80070005u));
  EXPECT_FALSE(crashed(0x80004005u));
  // NTSTATUS 的其他 facility（0xC00Dxxxx 之類）不會是沒被接住的例外
  EXPECT_FALSE(crashed(0xC00D0001u));
}

using vr::game_exit::stuck_after_leaving_vr;

TEST(VrGameExit, StuckIdleGameIsEndedAfterTenSeconds) {
  // 2026-12-06 Arizona：離開 VR 後行程掛著不動
  EXPECT_FALSE(stuck_after_leaving_vr(9.9, 0.0));
  EXPECT_TRUE(stuck_after_leaving_vr(10.0, 0.0));
  EXPECT_TRUE(stuck_after_leaving_vr(12.0, 249.0));
}

TEST(VrGameExit, NormalShutdownWindowIsLeftAlone) {
  // 正常收尾（桌球 3.5 秒、Arizona 約 5 秒）由「行程結束」那條路處理，這裡不能搶先
  EXPECT_FALSE(stuck_after_leaving_vr(3.5, 0.0));
  EXPECT_FALSE(stuck_after_leaving_vr(5.5, 10.0));
}

TEST(VrGameExit, BusyGameGetsAMinute) {
  // 同一個行程裡關掉 VR 繼續跑的遊戲：CPU 一直在動，滿一分鐘才收
  EXPECT_FALSE(stuck_after_leaving_vr(10.0, 250.0));
  EXPECT_FALSE(stuck_after_leaving_vr(59.9, 3000.0));
  EXPECT_TRUE(stuck_after_leaving_vr(60.0, 3000.0));
}

TEST(VrGameExit, UnknownCpuWaitsForTheLongLimit) {
  // 還沒量滿一窗、或拿不到查詢權限
  EXPECT_FALSE(stuck_after_leaving_vr(30.0, -1.0));
  EXPECT_TRUE(stuck_after_leaving_vr(60.0, -1.0));
}

// §VR-GAME-STUCK-NOTIFY：卡住收場時隨 IDLE 送的 code 不可以和既有的 VIPLE_VR_STATE_CODE_* 撞號
//（撞到 ERROR 用的編號，舊 client 會顯示錯的原因）
#include <moonlight-common-c/src/VipleVr.h>

TEST(VrGameExit, StuckCodeDoesNotCollide) {
  constexpr uint16_t k = vr::game_exit::k_state_code_stuck;
  EXPECT_EQ(k, 28);
  EXPECT_NE(k, VIPLE_VR_STATE_CODE_NONE);
  EXPECT_NE(k, VIPLE_VR_STATE_CODE_GAME_CRASHED);
  EXPECT_GT(k, VIPLE_VR_STATE_CODE_COMPAT_UNSUPPORTED);  // 目前最大的既有編號
#ifdef VIPLE_VR_STATE_CODE_GAME_STUCK
  EXPECT_EQ(k, VIPLE_VR_STATE_CODE_GAME_STUCK);
#endif
}
