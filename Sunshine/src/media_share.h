/**
 * @file src/media_share.h
 * @brief VipleStream 2.0 §VR-PLAYER（V3）：把 host 上指定的資料夾分享給已配對的 client（頭盔影片模式）。
 *
 * sunshine.conf 的 `media_dirs`（逗號分隔的資料夾清單）有設＝只開放這些資料夾；沒設（預設）＝整台 PC：Windows 的
 * 每一個本機／抽取式磁碟機、Linux 的 /（使用者 2026-10-19 要求「不用設定，直接逛整台 PC」）。`media_share = disabled`
 * 整個關掉。只列子資料夾與影片檔；隱藏與系統的檔案、資料夾不列。所有路徑先正規化（解開 . . 與符號連結）再確認
 * 還在某一個根之內，跑出去的一律拒絕。端點在 nvhttp 的 HTTPS 伺服器上，只有配對過、而且沒被停用的 client 憑證連得進來
 * （同 /launch）。
 *
 * §MEDIA-FILEOPS：預設唯讀。`media_write` 打開後，已配對的裝置可以在「資料夾」根裡面新增資料夾、複製、移動、永久刪除
 * （不進資源回收筒）。整台 PC 的磁碟機根即使打開也不能改。背景的複製／刪除／移動同時只跑一個。
 */
#pragma once

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <string>
#include <vector>

namespace media_share {

  struct root_t {
    int index;
    std::string name;  // 顯示用：資料夾名稱，或磁碟機（「C: Windows」）（UTF-8）
    std::filesystem::path path;  // 正規化後的絕對路徑
    bool drive;  // true＝整台 PC 模式的磁碟機（或 Linux 的 /）
  };

  struct entry_t {
    std::string name;  // UTF-8
    bool is_dir;
    std::uint64_t size;
    std::int64_t mtime;  // 秒（epoch）；拿不到為 0
  };

  /// 功能有沒有開（至少一個存在的分享資料夾）
  bool enabled();

  /// §MEDIA-DEFAULT：沒設 media_dirs 時開放的預設資料夾（Windows「公用影片」、Linux ~/Videos）；找不到時回空路徑
  std::filesystem::path default_dir();

  /// 存在的根：有設 media_dirs 時是那些資料夾（不存在的略過；單獨一個 "*"＝整台 PC 的磁碟機），沒設時是預設資料夾
  std::vector<root_t> roots();

  /**
   * @brief 把「分享資料夾編號＋相對路徑（UTF-8，用 / 分隔）」換成實際路徑。
   * @return false＝編號不對、路徑跑出分享資料夾、或不存在；*error 是英文原因
   * @note 只是第一道檢查；真正開檔／列目錄要用下面的 open_file／list，從分享根以持有的 handle 相對開，不再用這個路徑重開。
   */
  bool resolve(int root, const std::string &relative, std::filesystem::path *out, std::string *error);

  /**
   * @brief §REVIEW-1213 H6/T60：以持有的目錄 handle 相對開好的檔案（只能移動，不可複製）。
   * size 是開檔當下的檔案大小；path 只用來判斷 Content-Type，不可拿去重開。
   */
  struct file_t {
    struct impl_t;
    std::unique_ptr<impl_t> impl;
    std::filesystem::path path;
    std::uint64_t size = 0;
    std::int64_t mtime = 0;  // 開檔當下的修改時間（epoch 秒）；拿不到為 0
    file_t();
    ~file_t();
    file_t(file_t &&) noexcept;
    file_t &operator=(file_t &&) noexcept;
    file_t(const file_t &) = delete;
    file_t &operator=(const file_t &) = delete;
    bool valid() const {
      return impl != nullptr;
    }
  };

  /// 以分享根開一個目錄 handle 逐層不跟隨連結開到檔案（resolve 的結果只當第一道檢查；讀取都用同一個 handle）
  bool open_file(int root, const std::string &relative, file_t *out, std::string *error);

  /**
   * @brief 給縮圖／轉檔等外部程式用的開檔。和 open_file 一樣從分享根逐層相對開，另外把整條上層目錄的 handle 留著：
   * Windows 上每個 handle 的 share mode 都不含 DELETE，所以外部程式讀取期間這個檔與上層資料夾都不能被改名／刪除／換成連結。
   * 呼叫端要讓回傳的 file_t 活到外部程式結束。
   */
  bool open_external_file(int root, const std::string &relative, file_t *out, std::string *error);

  /**
   * @brief 由已經驗證過的 handle 產生一次性的子行程輸入，不再把原檔路徑交給外部程式重開。
   * Linux：回傳獨立的 fd（不共用位移、CLOEXEC）與 input＝"/proc/self/fd/3"；subprocess 要把 fd 映到 3 並繼承。
   * Windows：回傳由 handle 查出的真實路徑（handle 由 file_t 一直開著並擋住改名／刪除）；外部程式結束前不可放掉 file_t。
   * Linux 的命令列輸入只有 /proc/self/fd/3；Windows 交給外部媒體庫的路徑由 handle 查出，log 內一律換成 <file>。
   */
  struct external_source_t {
    std::string input;  // 給媒體庫的輸入字串（Linux：/proc/self/fd/3；Windows：handle 的真實路徑）
    std::filesystem::path native;  // Windows：同一個路徑的 native fs::path（Shell 縮圖用）；其他平台空
    int fd = -1;  // Linux：子行程要繼承的 fd（>=3）；其他平台 -1
    external_source_t();
    ~external_source_t();
    external_source_t(external_source_t &&) noexcept;
    external_source_t &operator=(external_source_t &&) noexcept;
    external_source_t(const external_source_t &) = delete;
    external_source_t &operator=(const external_source_t &) = delete;
    void close_fd();
  };
  bool make_external_source(file_t &file, external_source_t *out, std::string *error);

  /// 從 open_file 拿到的 handle 讀取 offset 起的 size 位元組（64 位元位移，支援 >4 GiB）；*got 是實際讀到的位元組數
  bool read_file(file_t &file, std::uint64_t offset, char *data, std::size_t size, std::size_t *got);

  /// 資料夾內容：子資料夾與影片檔（隱藏檔略過），子資料夾在前，各自照名稱排序
  bool list(int root, const std::string &relative, std::vector<entry_t> *out, std::string *error);

  /// 依副檔名給 Content-Type
  std::string content_type(const std::filesystem::path &path);

  /**
   * @brief 解析 HTTP Range（只支援單一範圍 bytes=a-、bytes=a-b、bytes=-n），並把長度限制在 max_len 之內。
   * @return false＝格式不對或超出檔案（呼叫端回 416）；沒有 Range 時回 true、範圍從 0 開始
   */
  bool parse_range(const std::string &header, std::uint64_t size, std::uint64_t max_len, std::uint64_t *begin, std::uint64_t *end);

  /**
   * @brief §VR-PLAYER-THUMB：影片檔的縮圖（寬約 320）。Windows 用 Shell 縮圖、Linux 用 freedesktop 快取或
   * ffmpegthumbnailer／ffmpeg（media_thumb.cpp）。同時只做一張、最多等約 9 秒。只讀 file 已驗證的 handle，
   * 不再用路徑重開原檔；file 會被移進工作執行緒，呼叫端傳完就不用再管。
   * @return false＝拿不到（*error 是英文原因）；true 時 *data 是影像、*content_type 是 image/jpeg 或 image/png
   */
  bool thumbnail(file_t file, std::string *data, std::string *content_type, std::string *error);

  /// §MEDIA-FILEOPS：media_write 開著、而且這個根是資料夾（不是整台 PC 的磁碟機）才是 true
  bool root_writable(const root_t &root);

  /**
   * @brief §MEDIA-FILEOPS：client 給的單一路徑元件。
   * 空、`.`、`..`、含 `/ \ : * ? " < > |`、控制字元、UTF-8 超過 255 bytes 都不合法。
   * 另拒不合法的 UTF-8、結尾的空白或句點、Windows 保留裝置名（CON、NUL、COM1…）：那些名稱寫進去會被系統改掉，或指到裝置。
   */
  bool valid_name(const std::string &name);

  /// 檔案操作的結果。status 是 XML 的 status_code；message 空表示成功，否則是協定的固定英文字串
  struct op_result_t {
    int status = 200;
    std::string message;
    std::uint64_t job = 0;  // 背景工作受理成功時才是正整數
  };

  /// /viple/media/opstatus 的內容。state 是 running、done、failed、cancelled
  struct job_status_t {
    std::string state;
    std::uint64_t done = 0;
    std::uint64_t total = 0;
    std::string error;
  };

  /// 同步建立資料夾（父資料夾必須已存在）。成功時 status＝200、message 空
  op_result_t make_directory(int root, const std::string &parent, const std::string &name);

  /**
   * @brief 受理 delete、copy 或 move。成功時 status＝200、job 是正整數；工作在另一條執行緒跑完。
   * @param has_dest delete 為 false；copy／move 為 true，並使用 droot、dpath（目的資料夾）
   * @param force_copy_for_test 僅供單元測試模擬跨磁碟區（強制走複製再刪路徑）；正式路徑一律 false
   */
  op_result_t start_background(const std::string &op, int root, const std::string &path, int droot, const std::string &dpath, bool has_dest, bool force_copy_for_test = false);

  /// 不認得的 id：status＝404、message 是 "not found"
  op_result_t background_status(std::uint64_t id, job_status_t *out);

  /// 這個 id 是目前這一個工作（含剛跑完的）就回 200，還在跑會要求取消。不認得回 404
  op_result_t background_cancel(std::uint64_t id);

  /**
   * @brief §MEDIA-AWAKE：頭盔正在用影片模式，這段時間不讓系統因為閒置而睡眠。每個影片請求呼叫一次，最後一次之後再保留 minutes 分鐘。
   * 影片模式只有 HTTPS 請求、沒有串流場次，系統看來是閒置的：Windows 被網路喚醒後 2 分鐘就會再睡（12-17 看影片看到一半主機消失）。
   * client 有人在操作選單時（/serverinfo 帶 vipleactive=1）與開始串流（/launch、/resume）也用，保留 5 分鐘；串流進行中由 stream.cpp 每 60 秒續期一次（§STREAM-AWAKE）。只擋閒置睡眠，使用者自己按睡眠照樣會睡。（Windows 用 PowerCreateRequest、Linux 依序試 freedesktop PowerManagement／GNOME SessionManager／logind。）
   */
  void keep_awake(int minutes = 10);

  /// 現在有沒有人在用：上面的保留時間還沒到（看影片、操作選單、串流），或背景的複製／搬移還在跑。自動更新用它避開
  bool client_active();

  /// 純邏輯的自測（路徑檢查、Range 解析、名稱與「into itself」）；回傳失敗數
  int self_test();

}  // namespace media_share
