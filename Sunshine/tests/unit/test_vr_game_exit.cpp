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
