// §VR-HOLD-EULA：vr_host_action.h 的 is_eula_complete_line() 純解析測試（不連 Qt／SDL／網路）。
#include "src/vr/vr_host_action.h"

#include <cstdio>
#include <string>

using vr::host_action::is_eula_complete_line;

static int g_Fail = 0;

#define CHECK(cond)                                                       \
  do {                                                                    \
    if (!(cond)) {                                                        \
      std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);         \
      ++g_Fail;                                                           \
    }                                                                     \
  } while (0)

int main() {
  // 2026-12-08 配戴時 webhelper_js.txt 的那一行（前面可能有時間戳與其他文字）
  CHECK(is_eula_complete_line("eulas complete 488310_eula_0", 488310));
  CHECK(is_eula_complete_line("[2026-12-08 20:14:31] js: eulas complete 488310_eula_1,488310_eula_2", 488310));
  CHECK(is_eula_complete_line("prefix eulas complete 488310_eula_0 suffix", 488310));

  // 同一行提到接受（accepted）不是完成；不同 appid、缺底線、前綴數字都不算
  CHECK(!is_eula_complete_line("accepted eula 488310_eula_0", 488310));
  CHECK(!is_eula_complete_line("eulas complete 488311_eula_0", 488310));
  CHECK(!is_eula_complete_line("eulas complete 48831_eula_0", 488310));
  CHECK(!is_eula_complete_line("eulas complete 488310", 488310));
  CHECK(!is_eula_complete_line("eulas complete 488310X_eula_0", 488310));
  CHECK(!is_eula_complete_line("eulas complete  488310_eula_0", 488310));
  CHECK(!is_eula_complete_line("eulas complete _488310_eula_0", 488310));
  CHECK(!is_eula_complete_line("eulas complete 99999999999999999999_eula_0", 488310));
  CHECK(!is_eula_complete_line("", 488310));

  if (g_Fail != 0) {
    std::printf("FAILED: %d\n", g_Fail);
    return 1;
  }
  std::printf("PASS: 13 EULA complete line cases\n");
  return 0;
}
