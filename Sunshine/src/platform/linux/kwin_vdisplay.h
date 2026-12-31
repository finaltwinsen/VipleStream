/**
 * @file src/platform/linux/kwin_vdisplay.h
 * @brief §LINUX-VDISP：平面串流時在 KDE Plasma（KWin Wayland）建一個虛擬螢幕來擷取，像 Windows host 的 VDD。
 *
 * - 用 KWin 的 zkde_screencast_unstable_v1.stream_virtual_output(_with_description) 建輸出，KWin 交出 PipeWire node，
 *   擷取沿用 portalgrab.cpp 的 PipeWire→DMA-BUF→編碼路徑。
 * - 串流期間只留虛擬螢幕（主螢幕、0,0），實體螢幕停用；結束時恢復。關之前把實體輸出的設定寫進標記檔
 *   （設定目錄的 vdisplay_restore.json），並起一個看門狗子行程：server 被 kill 或當掉時由它恢復實體螢幕。
 *   server 下次啟動看到標記檔也會恢復。
 * - 虛擬螢幕在最後一個擷取者放開後 3 秒才收掉（擷取重建、同解析度重連時不必重建、實體螢幕不會閃）。
 */
#pragma once

#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>

#include "kwin_vdisplay_logic.h"
#include "kwin_vdisplay_policy.h"

namespace kwin_vdisplay {

  struct session_info_t {
    std::uint32_t node = 0;  ///< PipeWire node
    int width = 0;  ///< 虛擬螢幕實際的像素大小
    int height = 0;
    double hz = 0.0;  ///< 虛擬螢幕實際的更新率
    logic::geometry_t geo;  ///< uinput 絕對座標用的外框與位移
    bool exclusive = false;  ///< 實體螢幕已停用
    // §KWIN-MODE-INPLACE：這次怎麼準備好的、花在哪裡（[VIPLE-KWIN-MODE] 用）
    policy::path_e path = policy::path_e::fresh;
    std::int64_t lock_ms = 0;  ///< 等上一個虛擬螢幕收完（管理者的鎖）
    std::int64_t teardown_ms = 0;  ///< 收掉舊模式的虛擬螢幕
    std::int64_t setup_ms = 0;  ///< 建立與對模式
    bool inplace = false;  ///< node 是改模式後另外開的串流（stream_output），不是建立虛擬輸出的那一條
    bool sole_output = false;  ///< 這台虛擬輸出是唯一啟用的輸出（別台全關）：B 的 id==0 才能當成「藏起來」
  };

  /// §CLIENT-CURSOR：另外開的 metadata 串流（B）的 node 與世代。世代給 close_metadata_stream 對照：
  /// 舊擷取晚一點收尾時不可以把新擷取的那一條關掉。
  struct meta_stream_t {
    std::uint32_t node = 0;
    std::uint64_t generation = 0;
  };

  /// 擷取端持有的租約；最後一份放開後 3 秒收掉虛擬螢幕。
  class lease_t {
  public:
    /// §REVIEW-1215 R007：租約記住取得時的世代，重建虛擬螢幕後舊租約放開不得再動新螢幕的 refs_。
    explicit lease_t(std::uint64_t generation = 0) : generation_(generation) {}
    lease_t(const lease_t &) = delete;
    lease_t &operator=(const lease_t &) = delete;
    ~lease_t();

    /// 擷取初始化失敗：放開時不等 3 秒，立刻收掉並恢復實體螢幕（讓接下來退回的 KMS 擷取拿得到螢幕）。
    void abandon() {
      abandoned_ = true;
    }

  private:
    std::uint64_t generation_ = 0;
    bool abandoned_ = false;
  };

  enum class use_e {
    none,  ///< 不用虛擬螢幕
    attach,  ///< 只接上已經存在的虛擬螢幕（編碼器探測）
    create,  ///< 需要時建立
  };

  /**
   * @brief 這次擷取要不要用虛擬螢幕。
   * @param stream_capture 真的串流場次（video::config_t::streamCapture），false＝編碼器探測
   * @param no_other_source 除了 XDG portal 之外沒有任何可用的擷取來源（探測時改用虛擬螢幕，免得 portal 跳對話框）
   */
  use_e decide(bool stream_capture, bool no_other_source);

  /// 真的串流時有沒有可能用虛擬螢幕（設定允許而且 KWin 支援）。不看最近有沒有失敗過：那只是暫時的，宣告能力時要用長期成立的條件。
  bool may_use_for_stream();

  /**
   * @brief 取得（必要時建立）虛擬螢幕。
   * @param width,height,hz client 要的模式
   * @param allow_create false＝只接上已存在的（大小不同也接上）
   * @param info 輸出：node、實際大小與更新率、輸入座標
   * @param cancelled 呼叫端已經不要結果了嗎（§LINUX-VDISP-FALLBACK：等 created 逾時後要不要再建一次時問；空的＝沒有取消這回事）
   * @return 失敗回 nullptr（呼叫端退回原本的擷取方式）
   *
   * 等 KWin 的 created 事件逾時會收乾淨再建一次（上限依最近量到的建立時間放寬），最壞情況約一分鐘才回來；
   * 要新建時請走 acquire_async。
   */
  std::shared_ptr<lease_t> acquire(int width, int height, double hz, bool allow_create, session_info_t &info, const std::function<bool()> &cancelled = {});

  class pending_t;
  std::shared_ptr<pending_t> acquire_async(int width, int height, double hz, bool allow_create);

  /**
   * @brief §CLIENT-CURSOR：對同一個虛擬輸出另外開一條 metadata 串流（pointer=4，影像不帶游標、每張帶游標 meta）。
   * @return 成功把 node 與世代寫進 out 回 true；虛擬螢幕不在、輸出還沒宣告、或 KWin 沒回 created 回 false
   *         （呼叫端整場照舊只有 embedded 那一條，樣本 unknown）。同一世代重複呼叫會先關掉上一條再開新的。
   */
  bool open_metadata_stream(meta_stream_t &out);

  /// §CLIENT-CURSOR：關掉世代相符的那一條 metadata 串流；世代不符（已經被新的接手）或沒有就什麼都不做。
  void close_metadata_stream(std::uint64_t generation);

  /// 虛擬螢幕目前存在（串流中，或放開後 3 秒內）。這時實體螢幕通常關著。
  bool active();

  /// 現在 acquire 會不會立刻回來（已有可用的虛擬螢幕、模式相符或只接上；沒有別的執行緒正在建立）。
  bool can_attach_now(int width, int height, double hz, bool allow_create);

  /**
   * @brief §LINUX-VDISP-ASYNC：在背景執行緒 acquire。
   *
   * 建立虛擬螢幕要 0.6–11 秒（KWin 先套用記住的排列、關實體螢幕要 modeset；2.1.188 以前換模式還要重建一次），
   * 同步做會擋住擷取執行緒：編碼器建不起來、client 收不到任何一張畫面，外網 client 的 10 秒首幀逾時會先到
   * （moonlight-common-c 的 FIRST_FRAME_TIMEOUT_SEC）。改成背景建立，擷取端先讓編碼器送黑畫面。
   */
  class pending_t {
  public:
    enum class state_e {
      pending,
      ready,
      failed,
    };

    /// 最多等 timeout；回傳目前狀態
    state_e wait_for(std::chrono::milliseconds timeout);

    /// 狀態是 ready 時取走租約與資訊
    std::shared_ptr<lease_t> take(session_info_t &info);

    /// 擷取端不要了：之後才完成的租約直接放掉（照常 3 秒寬限）
    void cancel();

  private:
    friend std::shared_ptr<pending_t> acquire_async(int, int, double, bool);
    std::mutex mtx_;
    std::condition_variable cv_;
    state_e state_ = state_e::pending;
    bool cancelled_ = false;
    std::shared_ptr<lease_t> lease_;
    session_info_t info_;
  };

  std::shared_ptr<pending_t> acquire_async(int width, int height, double hz, bool allow_create);

  /**
   * @brief 虛擬螢幕建立或擷取初始化失敗：接下來一段時間不用虛擬螢幕（直接走原本的擷取）。
   *
   * §LINUX-VDISP-FALLBACK：時間照連續失敗次數加長（1、3、10 分鐘；kwin_vdisplay_policy.h）。退回期間原本的擷取
   * 如果一張影像都匯入不了（capture_import_diag.h 的計數），維持最短間隔後提早結束，下一次建立擷取就再試虛擬螢幕。
   */
  void note_failure();

  /**
   * @brief §KWIN-MODE-INPLACE：原地換模式開的串流接不上或沒有畫面。這個行程之後換模式都關掉再建；
   * 不算虛擬螢幕失敗（不退回一般擷取），呼叫端放掉租約（abandon）後重建擷取，就會用以前的做法再建一次。
   */
  void note_inplace_failure(const char *why);

  /// 虛擬螢幕已經接上 PipeWire、開始擷取：連續失敗次數歸零。
  void note_success();

  /// server 啟動：上次沒正常結束留下標記檔 → 依標記檔恢復實體螢幕。
  void startup_recover();

  /// server 正常停止：立刻收掉虛擬螢幕並恢復實體螢幕。
  void shutdown();

}  // namespace kwin_vdisplay
