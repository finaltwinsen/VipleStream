/**
 * @file src/platform/linux/drm_broker.h
 * @brief §DRM-BROKER：把需要 CAP_SYS_ADMIN 的 DRM 操作放到獨立的小行程（viple-drm），主行程從此沒有任何一條執行緒帶這個權限。
 *
 * 小行程在 main() 最前面 fork 出來，只做兩件事：開 /dev/dri/card<N>、把 framebuffer 匯出成 dma-buf。訊息格式與檢查規則見
 * drm_broker_proto.h。沒有 CAP_SYS_ADMIN 時不 fork，同樣的操作直接在主行程做（FreeBSD 一律這樣）。
 *
 * 小行程不見了、回覆不對或逾時之後不重建，因為主行程已經沒有權限可以給：KMS 擷取到 server 重新啟動為止都不能用
 * （available() 變成 false），由 display() 改用別的來源或結束這一場。
 */
#pragma once

#ifdef SUNSHINE_BUILD_DRM

  // standard includes
  #include <cstdint>

  // local includes
  #include "drm_broker_proto.h"

namespace platf::drm_broker {
  /**
   * @brief main() 開頭、主執行緒還持有 CAP_SYS_ADMIN 時呼叫一次，返回後呼叫端才丟掉權限。
   *
   * 要由主執行緒呼叫：小行程設了「建立它的那條執行緒結束就結束」（PR_SET_PDEATHSIG）。
   * 開不起來時 available() 是 false，不退回在主行程保留權限的做法。log 還沒起來，結果由 log_startup() 寫出。
   */
  void start();

  /// 把 start() 的結果寫進 sunshine.log（[VIPLE-CAP]）
  void log_startup();

  /// 結束小行程。冪等；之後 open_card() 與 get_fb() 直接在主行程以一般權限執行
  void shutdown(const char *why);

  /// KMS 擷取還能不能用。小行程啟動失敗或遺失之後是 false；沒有 fork 過（沒有權限、FreeBSD）時是 true
  bool available();

  /// 小行程啟動成功過、後來中途不見了（被殺、當掉、逾時）：重啟 server 就會好。一開始就啟動失敗不算
  bool lost_after_start();

  /// 小行程在跑，需要權限的操作要交給它
  bool running();

  /**
   * @brief 開一個 DRM card 節點（O_RDWR | O_CLOEXEC）。小行程在的時候由它開，這樣開出來的 fd 才算通過 DRM 認證；
   *        不在的時候（或路徑不是 /dev/dri/card<N>）直接開。
   * @return fd；失敗回 -1，errno 是原因。
   */
  int open_card(const char *path);

  /**
   * @brief 讀一個 framebuffer 的資訊，export_fds 時另外把各平面匯出成 dma-buf。
   *
   * 小行程在跑時 drm_fd 要是專門交給它用的那一個：主行程不可以再對同一個 fd 下 ioctl（原因見 drm_broker_proto.h）。
   *
   * @param fds 依平面放，沒有的填 -1，由呼叫端關。
   * @return 成功回 true。失敗回 false，errno 是原因（小行程不在了是 EPIPE）。
   */
  bool get_fb(int drm_fd, std::uint32_t fb_id, bool export_fds, fb_info_t &info, int (&fds)[k_max_planes]);
}  // namespace platf::drm_broker

#endif
