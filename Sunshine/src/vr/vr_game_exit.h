/**
 * @file src/vr/vr_game_exit.h
 * @brief §VR-GAME-CRASH：由遊戲行程的結束碼判斷它是自己當掉的，還是正常結束／被關掉。純函式，單元測試直接呼叫。
 *
 * 2026-12-05 配戴實測：遊戲進關卡時在自己的引擎裡存取違規（結束碼 0xC0000005），server 照「遊戲結束」正常收串流，
 * 頭盔只看到串流自己退出、沒有任何說明。Windows 上沒被接住的例外，行程的結束碼就是那個例外的 NTSTATUS。
 */
#pragma once

#include <cstdint>

namespace vr::game_exit {

  /**
   * @brief 結束碼是不是「行程自己當掉」。
   *
   * 算當掉：NTSTATUS 的錯誤碼（0xC000xxxx：存取違規、堆疊溢位、fail-fast、堆積損壞…）、沒被接住的 C++／.NET 例外、
   * 中斷點（assert）。
   * 不算：0、遊戲自己回的小數字、被 TerminateProcess 結束（工作管理員給 1、Stop-Process 給 0xFFFFFFFF）、
   * 0xC000013A（主控台被關掉＝有人要它結束）。
   */
  constexpr bool crashed(uint32_t code) {
    if (code == 0xC000013Au) {  // STATUS_CONTROL_C_EXIT
      return false;
    }
    if (code == 0xE06D7363u || code == 0xE0434352u) {  // 沒被接住的 C++ 例外、.NET 例外
      return true;
    }
    if (code == 0x80000003u) {  // STATUS_BREAKPOINT
      return true;
    }
    return (code & 0xFFFF0000u) == 0xC0000000u;
  }

  /// log 用的英文說明；不是當掉的結束碼回空字串
  constexpr const char *describe(uint32_t code) {
    if (!crashed(code)) {
      return "";
    }
    switch (code) {
      case 0xC0000005u:
        return "access violation";
      case 0xC00000FDu:
        return "stack overflow";
      case 0xC0000409u:
        return "fail-fast (stack buffer overrun or abort)";
      case 0xC0000374u:
        return "heap corruption";
      case 0xC000001Du:
        return "illegal instruction";
      case 0xC0000017u:
      case 0xC000012Du:
        return "out of memory";
      case 0xC0000135u:
      case 0xC0000142u:
        return "a DLL is missing or failed to initialize";
      case 0xE06D7363u:
        return "unhandled C++ exception";
      case 0xE0434352u:
        return "unhandled .NET exception";
      case 0x80000003u:
        return "breakpoint (assertion)";
      default:
        return "unhandled exception";
    }
  }

}  // namespace vr::game_exit
