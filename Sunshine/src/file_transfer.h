/**
 * @file src/file_transfer.h
 * @brief In-stream 雙向檔案傳輸 manager（server side）。
 *
 * VipleStream §N — 透過 server tray menu 觸發 send/receive 流程，命令以
 * per-paired-client queue 形式餵給 nvhttp `/transfer/poll` 長輪詢端點。檔
 * 案 blob 走 `/transfer/blob/<token>` GET/POST。Wire-compat：完全走 HTTPS
 * sidechannel，不擴充 moonlight-common-c 協定。
 */
#pragma once

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <queue>
#include <string>
#include <vector>

#include "xfer_as_user.h"

namespace file_transfer {

  /// §XFER-AS-USER（R002）：from_client 的目標資料夾是誰的（權杖只有 Windows 服務會有；關閉由 shared_ptr 負責）
  using folder_owner_t = xfer_as_user::owner_t<std::shared_ptr<void>>;

  /**
   * Server → client 命令種類，序列化成 JSON 由 client 長輪詢拉取。
   */
  enum class command_type {
    download_to_client,   ///< server 已備妥檔案，client 來 /transfer/blob/<token> 拉
    pick_upload,          ///< §XFER-PICK：請 client 在 client 端跳選檔視窗，選好後 POST /transfer/blob?token&filename&size
    cancel,               ///< 中止 token
  };
  // §XFER-PICK（2026-12-07）：拿掉 list_dir／upload_from_client。那兩個命令讓 host 的網頁瀏覽 client 任意目錄、
  // 取走任意檔案，client 端沒有同意也沒有範圍限制。改成「哪一邊要出檔案，就在那一邊跳選檔視窗」（同 Chrome 遠端桌面）。

  struct command {
    command_type type;
    std::string token;       ///< transfer token（cancel 也是）
    std::string filename;    ///< download_to_client：顯示名稱；pick_upload：空
    std::uint64_t size;      ///< bytes（download_to_client 才填）
  };

  enum class direction {
    to_client,     ///< server → client
    from_client,   ///< client → server
  };

  enum class state {
    pending,       ///< 已建立 token，等 client 來 transfer
    running,       ///< 傳輸進行中
    done,
    canceled,
    failed,
  };

  /**
   * 一個 in-flight transfer 的所有狀態。
   *
   * 對 `to_client` 方向：`local_path` 是 server 端要讀的檔；client 來 GET。
   * 對 `from_client` 方向：`local_path` 是 server 端要寫的目標檔；client 來 POST。
   */
  struct transfer {
    std::string token;
    direction dir;
    state st;
    std::filesystem::path local_path;
    std::string display_name;
    std::uint64_t total_bytes;
    std::uint64_t bytes_done;
    std::chrono::steady_clock::time_point started_at;
    std::string error_msg;     ///< 失敗訊息（state==failed 時填）
    std::atomic<bool> cancel_flag;
    // §XFER-PICK：pick_upload 建立的 from_client transfer，目標檔名要等 client 選好檔、POST blob 時才決定。
    bool pick_mode = false;    ///< 是 pick_upload 建的
    bool pick_bound = false;   ///< 已依 client 給的檔名決定 local_path
    bool pick_acked = false;   ///< client 回報「選檔視窗已開」（kind=picking）；舊 client 不會送
    std::string client_uuid;   ///< 排命令的對象；pick 模式只接受同一台 client 的 blob
    /// §XFER-AS-USER：決定目標時記下，之後開檔、刪檔都用同一個，傳到一半換人登入也不會拿別人的身分去動這個檔。
    /// 收尾（finalize／cancel／abort_all）時放掉權杖；還在寫的那一條連線手上有快照的那一份
    folder_owner_t owner;

    // file_transfer 的 transfer 物件透過 shared_ptr 共享，需要可 move/copy 的
    // 持有者；atomic<bool> 不可 copy，所以這個 ctor 套清單明列。
    transfer():
        dir(direction::to_client),
        st(state::pending),
        total_bytes(0),
        bytes_done(0),
        started_at(std::chrono::steady_clock::now()),
        cancel_flag(false) {}
  };

  /**
   * Read-only 快照（給 endpoint 回傳進度用）。`transfer` 含 atomic 不可 copy，
   * 所以 `get_transfer` 改回 snapshot。
   */
  struct transfer_snapshot {
    std::string token;
    direction dir;
    state st;
    std::filesystem::path local_path;
    std::string display_name;
    std::uint64_t total_bytes;
    std::uint64_t bytes_done;
    std::string error_msg;
    bool cancel_flag;
    bool pick_mode;            ///< §XFER-PICK
    bool pick_bound;           ///< §XFER-PICK
    std::string client_uuid;   ///< §XFER-PICK
    folder_owner_t owner;      ///< §XFER-AS-USER
  };

  /// §XFER-PICK：bind_pick_target 的結果
  enum class pick_bind_result {
    ok,
    not_found,       ///< token 不存在
    not_pick,        ///< 不是 pick 模式（或已決定目標）——呼叫端照舊流程
    wrong_client,    ///< 不是排命令的那台 client
    not_pending,     ///< 已取消／已結束
    bad_filename,    ///< 檔名不合法（空、含路徑、保留字元）
    no_folder,       ///< §XFER-AS-USER：找不到下載資料夾，或沒辦法用它主人的身分存取
  };

  /**
   * Manager 是單例（per-Sunshine-process），由 tray callbacks + nvhttp
   * endpoints 共享。
   */
  class manager {
  public:
    static manager &instance();

    /**
     * Tray「Send file to client」流程入口：建立 download_to_client 命令、
     * 把 local_path 內容備妥給 client 拉，token 由內部產。
     *
     * @return token，或空 string 代表失敗（無 active client）
     */
    std::string queue_send_to_client(const std::string &client_uuid,
                                     const std::filesystem::path &local_path);

    /**
     * §XFER-PICK：Tray「Receive file from client」入口。建立一筆 from_client、目標未定的 transfer，
     * 排 pick_upload 命令給 client；client 在自己那邊跳選檔視窗，選好後帶檔名與大小 POST /transfer/blob。
     *
     * @return token，或空 string 代表失敗
     */
    std::string queue_pick_upload(const std::string &client_uuid);

    /**
     * §XFER-PICK：client 回報選檔視窗已開（POST /transfer/result kind=picking）。把等待上限從
     * STALE_PENDING_TIMEOUT 放寬到 PICK_SELECT_TIMEOUT，並從現在起重新計時。不是同一台 client 就忽略。
     */
    void ack_picking(const std::string &client_uuid, const std::string &token);

    /**
     * §XFER-PICK：client 選好檔、POST /transfer/blob 時呼叫。依 client 給的檔名在 downloads_dir()
     * 決定目標（衝突自動加尾碼），設 display_name／total_bytes。持鎖完成，同一個 token 只會決定一次。
     *
     * @param out_target 成功時填目標路徑
     */
    pick_bind_result bind_pick_target(const std::string &token,
                                      const std::string &client_uuid,
                                      const std::string &raw_filename,
                                      std::uint64_t size,
                                      std::filesystem::path *out_target);

    /**
     * 排入 cancel 命令並標記對應 transfer cancel_flag。
     */
    void cancel(const std::string &client_uuid, const std::string &token);

    /**
     * Long-poll：等命令上來或 timeout。回傳 nullopt 代表 timeout。
     */
    std::optional<command> poll(const std::string &client_uuid,
                                std::chrono::milliseconds timeout);

    /**
     * 取得指定 transfer 的狀態快照（給 progress endpoint）。
     */
    std::optional<transfer_snapshot> get_transfer(const std::string &token);

    /**
     * Client 拉檔（GET /transfer/blob/<token>）— 開啟 ifstream 並推送。
     */
    bool open_for_send(const std::string &token, std::ifstream &out_stream);

    /**
     * Client 推檔（POST /transfer/blob/<token>）— 開啟 ofstream 接收。
     * §XFER-AS-USER：用目標資料夾主人的身分建一個新檔（不截斷既有的）。開好之後的寫入不必再換身分。
     */
    bool open_for_receive(const std::string &token, std::ofstream &out_stream);

    /**
     * §XFER-AS-USER：刪掉寫到一半的目標檔（取消、太大、寫入失敗、長度不符）。呼叫端要先關掉串流。
     * 一律從這裡刪：服務用自己的身分照路徑刪的話，資料夾中途被換成連結時會刪到別處的同名檔。
     */
    static void discard_received(const transfer_snapshot &t);

    /**
     * 目標資料夾所在磁碟的剩餘空間（位元組），用資料夾主人的身分查。查不到回 nullopt。
     */
    static std::optional<std::uint64_t> receive_space(const transfer_snapshot &t);

    /**
     * Chunk 進度回報；達 5% 或 done 時 atomically update bytes_done。
     */
    void report_progress(const std::string &token, std::uint64_t delta_bytes);

    /**
     * §REVIEW-1103：client 回報的絕對進度（POST /transfer/result kind=progress）。
     * 只套用在 to_client（server 送、client 收）方向——那個方向 server 把整檔交給 HTTP 層後就看不到進度；
     * from_client 方向 server 自己在 blob_post 算，忽略 client 的數字。
     */
    void set_client_progress(const std::string &token, std::uint64_t bytes_done);

    /**
     * §REVIEW-1103：這筆傳輸是否已被取消（Web UI／tray 取消、或串流結束 abort_all）。不存在也回 true。
     */
    bool is_canceled(const std::string &token) const;

    /**
     * Transfer 結束（client 寫完或拉完）— 標記 done/failed。
     */
    void finalize(const std::string &token, bool success, std::string error_msg = {});

    /**
     * Tray gating：是否有正在進行中的 transfer（避免並行）。
     *
     * §N.5.bug (2026-05-13)：呼叫前會 sweep stale `pending` transfers。
     * 修「client SSL fail 在 `/transfer/blob` 階段，server 從未收到 finalize
     * → `m_active[token]` 一直停在 `pending`，下個 `queue_send_to_client`
     * 被 `busy()` 擋成『another transfer in progress』」的 stale lock bug。
     */
    bool busy() const;

    /**
     * Stream 中止時清除所有 in-flight（呼叫自 system_tray::update_tray_stopped）。
     */
    void abort_all(const std::string &reason);

    /**
     * Sanitize 一個 filename 變成只允許單一檔名（無 ../、無絕對路徑、無空 byte、
     * 無檔系保留字元）。失敗回傳空 string。
     */
    static std::string sanitize_filename(const std::string &raw);

    /**
     * 回傳 server 端 Downloads 路徑（Windows: %USERPROFILE%\Downloads；
     * Linux: $XDG_DOWNLOAD_DIR or ~/Downloads）。只查位置、不建立；找不到回空路徑。
     */
    static std::filesystem::path downloads_dir();

  private:
    manager() = default;
    manager(const manager &) = delete;
    manager &operator=(const manager &) = delete;

    mutable std::mutex m_mutex;
    std::condition_variable m_cv;
    std::map<std::string, std::queue<command>> m_queues;      ///< per-client uuid
    std::map<std::string, std::shared_ptr<transfer>> m_active; ///< token → transfer

    std::string make_token();

    /**
     * §N.5.bug (2026-05-13) — Sweep `state::pending` transfers 若 `started_at`
     * 超過 STALE_PENDING_TIMEOUT 仍沒進 running 視為 stale (client `/transfer/blob`
     * 沒抵達 / SSL fail / app crash)，標 `state::failed` 釋出 `busy()`.
     *
     * 呼叫者必須已持 `m_mutex`（`_locked` 後綴）。`pending` 是還沒 transition
     * 到 `running` 的 transfer — 一旦 `open_for_send` / `open_for_receive` 被
     * server-side handler invoke 過就會切 running，那階段就改吃 progress
     * timeout（v1 先不做，因為大檔正常 transfer 也可能停滯多秒）。
     */
    void sweep_stale_locked() const;

    /// §N.5.bug — pending state 視為 stale 的時間門檻。
    /// 30s 比 client poll interval (2s) 寬鬆 15×，使用者 retry 也夠時間。
    static constexpr std::chrono::seconds STALE_PENDING_TIMEOUT {30};

    /// §XFER-PICK：client 回報選檔視窗已開之後，等使用者選檔的上限。舊 client 不認得 pick_upload、
    /// 不會回報，仍在 STALE_PENDING_TIMEOUT（30 秒）後收掉。
    static constexpr std::chrono::seconds PICK_SELECT_TIMEOUT {600};
  };

}  // namespace file_transfer
