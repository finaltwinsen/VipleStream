/**
 * @file src/platform/windows/palvr_bridge_win.cpp
 * @brief §PALVR-DIRECT：直接提交的 Windows bridge。只列在 windows.cmake。
 *
 * 一條 bridge 執行緒擁有管線、共享記憶體與貼圖的建立。姿態由 publish_pose() 在呼叫端寫，
 * 與 bridge 執行緒共用同一把 pose 鎖。條碼模式另有一條驗證執行緒，在沒有擷取消費者時
 * 讀回條碼並 Signal consumed_fence。captureSource = 1 不進這個檔。
 *
 * log 不印 handle。管線必須由 SYSTEM 服務建立（擁有者 S-1-5-18）；主控台行程會得到 not-system。
 */
#ifndef NOMINMAX
  #define NOMINMAX
#endif

#include <Windows.h>
#include <aclapi.h>
#include <d3d11_4.h>
#include <dxgi1_6.h>
#include <sddl.h>
#include <wtsapi32.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <condition_variable>
#include <cstdint>
#include <cstring>
#include <format>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "src/config.h"
#include "src/logging.h"
#include "src/platform/windows/misc.h"
#include "src/platform/windows/palvr_bridge_win.h"
#include "src/platform/windows/utf_utils.h"
#include "src/vr/palvr_barcode.h"

using namespace std::literals;

namespace vr::palvr {
  namespace {

    constexpr DWORD kUserPipeAccess = 0x0012019Bu;
    constexpr DWORD kPipeBufferBytes = 4096;
    constexpr DWORD kHelloTimeoutMs = 2000;
    constexpr DWORD kWriteTimeoutMs = 100;
    constexpr int kReadyTimeoutMs = 5000;
    constexpr int kMaxEye = 8192;
    constexpr uint32_t kRecentCap = 64;
    constexpr int kVerifyHandoffMaxMs = 3000; /* §REVIEW-1204 U033#1：擷取開始時等條碼驗證緒交還的上限 */

    int64_t qpf() {
      static const int64_t f = platf::qpc_frequency();
      return f > 0 ? f : 1;
    }

    int64_t now_qpc() {
      return platf::qpc_counter();
    }

    int64_t ms_to_qpc(int64_t ms) {
      return qpf() * ms / 1000;
    }

    bool finite3(const float *p) {
      return std::isfinite(p[0]) && std::isfinite(p[1]) && std::isfinite(p[2]);
    }

    bool finite4(const float *p) {
      return std::isfinite(p[0]) && std::isfinite(p[1]) && std::isfinite(p[2]) && std::isfinite(p[3]);
    }

    class handle_t {
    public:
      handle_t() = default;
      explicit handle_t(HANDLE h) noexcept:
          h_(h) {}
      ~handle_t() {
        reset();
      }
      handle_t(const handle_t &) = delete;
      handle_t &operator=(const handle_t &) = delete;
      handle_t(handle_t &&o) noexcept:
          h_(std::exchange(o.h_, nullptr)) {}
      handle_t &operator=(handle_t &&o) noexcept {
        if (this != &o) {
          reset();
          h_ = std::exchange(o.h_, nullptr);
        }
        return *this;
      }
      HANDLE get() const noexcept {
        return h_;
      }
      explicit operator bool() const noexcept {
        return h_ != nullptr && h_ != INVALID_HANDLE_VALUE;
      }
      void reset(HANDLE h = nullptr) noexcept {
        if (h_ != nullptr && h_ != INVALID_HANDLE_VALUE) {
          CloseHandle(h_);
        }
        h_ = h;
      }

    private:
      HANDLE h_ = nullptr;
    };

    template<class T>
    class com_ptr {
    public:
      com_ptr() = default;
      ~com_ptr() {
        reset();
      }
      com_ptr(const com_ptr &) = delete;
      com_ptr &operator=(const com_ptr &) = delete;
      com_ptr(com_ptr &&o) noexcept:
          p_(std::exchange(o.p_, nullptr)) {}
      com_ptr &operator=(com_ptr &&o) noexcept {
        if (this != &o) {
          reset();
          p_ = std::exchange(o.p_, nullptr);
        }
        return *this;
      }
      T *get() const {
        return p_;
      }
      T *operator->() const {
        return p_;
      }
      explicit operator bool() const {
        return p_ != nullptr;
      }
      T **put() {
        reset();
        return &p_;
      }
      void **put_void() {
        reset();
        return reinterpret_cast<void **>(&p_);
      }
      void reset() {
        if (p_) {
          p_->Release();
          p_ = nullptr;
        }
      }

    private:
      T *p_ = nullptr;
    };

    class local_sd_t {
    public:
      ~local_sd_t() {
        if (p) {
          LocalFree(p);
        }
      }
      bool from_sddl(const wchar_t *sddl) noexcept {
        return ConvertStringSecurityDescriptorToSecurityDescriptorW(sddl, SDDL_REVISION_1, &p, nullptr) != FALSE;
      }
      PSECURITY_DESCRIPTOR p = nullptr;
    };

    using sid_t = std::vector<uint8_t>;

    sid_t copy_sid(PSID sid) {
      if (!sid || !IsValidSid(sid)) {
        return {};
      }
      const DWORD n = GetLengthSid(sid);
      sid_t v(n);
      if (!CopySid(n, v.data(), sid)) {
        return {};
      }
      return v;
    }

    PSID as_psid(const sid_t &s) noexcept {
      return s.empty() ? nullptr : const_cast<PSID>(static_cast<const void *>(s.data()));
    }

    bool sid_equal(const sid_t &a, const sid_t &b) noexcept {
      return !a.empty() && !b.empty() && EqualSid(as_psid(a), as_psid(b)) != FALSE;
    }

    bool sid_equal(PSID a, const sid_t &b) noexcept {
      return a && !b.empty() && IsValidSid(a) && EqualSid(a, as_psid(b)) != FALSE;
    }

    uint32_t sid_rid(PSID s) noexcept {
      if (!s || !IsValidSid(s)) {
        return 0;
      }
      const UCHAR n = *GetSidSubAuthorityCount(s);
      return n ? static_cast<uint32_t>(*GetSidSubAuthority(s, n - 1)) : 0;
    }

    sid_t well_known_sid(WELL_KNOWN_SID_TYPE type) {
      DWORD n = SECURITY_MAX_SID_SIZE;
      sid_t v(n);
      if (!CreateWellKnownSid(type, nullptr, v.data(), &n)) {
        return {};
      }
      v.resize(n);
      return v;
    }

    std::vector<uint8_t> token_info(HANDLE tok, TOKEN_INFORMATION_CLASS cls) {
      DWORD need = 0;
      GetTokenInformation(tok, cls, nullptr, 0, &need);
      if (need == 0 || need > 64 * 1024) {
        return {};
      }
      std::vector<uint8_t> buf(need);
      if (!GetTokenInformation(tok, cls, buf.data(), need, &need)) {
        return {};
      }
      return buf;
    }

    struct token_ident_t {
      bool ok = false;
      sid_t user;
      sid_t logon;
      uint32_t integrity = 0;
      bool app_container = true;
    };

    token_ident_t query_token(HANDLE tok) {
      token_ident_t r;
      if (auto u = token_info(tok, TokenUser); u.size() >= sizeof(TOKEN_USER)) {
        r.user = copy_sid(reinterpret_cast<TOKEN_USER *>(u.data())->User.Sid);
      }
      if (auto l = token_info(tok, TokenLogonSid); l.size() >= sizeof(TOKEN_GROUPS)) {
        auto *g = reinterpret_cast<TOKEN_GROUPS *>(l.data());
        if (g->GroupCount >= 1) {
          r.logon = copy_sid(g->Groups[0].Sid);
        }
      }
      if (r.logon.empty()) {
        if (auto gr = token_info(tok, TokenGroups); gr.size() >= sizeof(TOKEN_GROUPS)) {
          auto *g = reinterpret_cast<TOKEN_GROUPS *>(gr.data());
          const size_t max_groups = gr.size() >= offsetof(TOKEN_GROUPS, Groups) ? (gr.size() - offsetof(TOKEN_GROUPS, Groups)) / sizeof(SID_AND_ATTRIBUTES) : 0;
          const DWORD count = std::min<DWORD>(g->GroupCount, static_cast<DWORD>(max_groups));
          for (DWORD i = 0; i < count; ++i) {
            if ((g->Groups[i].Attributes & SE_GROUP_LOGON_ID) == SE_GROUP_LOGON_ID) {
              r.logon = copy_sid(g->Groups[i].Sid);
              break;
            }
          }
        }
      }
      if (auto il = token_info(tok, TokenIntegrityLevel); il.size() >= sizeof(TOKEN_MANDATORY_LABEL)) {
        r.integrity = sid_rid(reinterpret_cast<TOKEN_MANDATORY_LABEL *>(il.data())->Label.Sid);
      }
      DWORD ac = 1;
      DWORD got = 0;
      if (GetTokenInformation(tok, TokenIsAppContainer, &ac, sizeof ac, &got)) {
        r.app_container = ac != 0;
      }
      r.ok = !r.user.empty() && !r.logon.empty();
      return r;
    }

    struct user_t {
      sid_t user;
      sid_t logon;
    };

    std::optional<user_t> query_session_user(DWORD session) {
      HANDLE raw = nullptr;
      if (!WTSQueryUserToken(session, &raw)) {
        return std::nullopt;
      }
      handle_t tok(raw);
      auto id = query_token(tok.get());
      if (!id.ok) {
        return std::nullopt;
      }
      return user_t {std::move(id.user), std::move(id.logon)};
    }

    class pipe_impersonation_t {
    public:
      explicit pipe_impersonation_t(HANDLE pipe) noexcept {
        ok_ = ImpersonateNamedPipeClient(pipe) != FALSE;
        if (!ok_) {
          err_ = GetLastError();
        }
      }
      ~pipe_impersonation_t() {
        if (ok_ && !RevertToSelf()) {
          BOOST_LOG(fatal) << "[VIPLE-PALVR] RevertToSelf failed after pipe impersonation: "sv << GetLastError();
          std::terminate();
        }
      }
      pipe_impersonation_t(const pipe_impersonation_t &) = delete;
      pipe_impersonation_t &operator=(const pipe_impersonation_t &) = delete;
      bool ok() const noexcept {
        return ok_;
      }
      DWORD error() const noexcept {
        return err_;
      }

    private:
      bool ok_ = false;
      DWORD err_ = 0;
    };

    enum class io_e {
      ok,
      timeout,
      stopped,
      too_big,
      failed,
    };

    struct gen_t {
      uint64_t generation = 0;
      handle_t section;
      handle_t evt_pose;
      handle_t evt_frame;
      palvr_shm_t *shm = nullptr;
      com_ptr<ID3D11Device> dev;
      com_ptr<ID3D11DeviceContext> ctx;
      com_ptr<ID3D11DeviceContext4> ctx4;
      com_ptr<ID3D11Texture2D> tex[PALVR_TEX_COUNT];
      handle_t tex_nt[PALVR_TEX_COUNT];
      com_ptr<ID3D11Fence> shared_fence;
      com_ptr<ID3D11Fence> consumed_fence;
      handle_t shared_fence_nt;
      handle_t consumed_fence_nt;
      uint32_t eye_w = 0;
      uint32_t eye_h = 0;
      uint32_t luid_low = 0;
      int32_t luid_high = 0;
      std::atomic<bool> ready {false};

      ~gen_t() {
        if (shm) {
          UnmapViewOfFile(shm);
          shm = nullptr;
        }
      }
    };

    struct recent_t {
      uint32_t id = 0;
      int64_t qpc = 0;
    };

    struct barcode_stats_t {
      uint64_t generation = 0;
      uint64_t frames = 0;
      uint64_t mismatch = 0;
      uint64_t lost = 0;
      uint64_t invalid = 0;
      uint64_t timeout = 0;
      uint64_t quat_mismatch = 0; /* 四元數對不上姿態環裡同一個 sample_id。與第 1 期的 mismatch 分開計 */
      uint64_t streak = 0;
      uint64_t last_seq = 0;
      uint32_t last_sample = 0;
      bool have_prev = false;
      uint64_t prev_seq = 0;
      bool logged_mismatch = false;
      bool logged_timeout = false;
    };

    void fill_hdr(palvr_msg_hdr_t &h, uint16_t type, uint32_t size, uint32_t seq) noexcept {
      h.magic = PALVR_MAGIC_PIPE;
      h.type = type;
      h.flags = 0;
      h.size = size;
      h.seq = seq;
    }

    void reclaim_remote(HANDLE proc, const uint64_t *vals, size_t n) {
      if (!proc) {
        return;
      }
      for (size_t i = 0; i < n; ++i) {
        if (!vals[i]) {
          continue;
        }
        DuplicateHandle(proc, reinterpret_cast<HANDLE>(static_cast<uintptr_t>(vals[i])), nullptr, nullptr, 0, FALSE, DUPLICATE_CLOSE_SOURCE);
      }
    }

    class bridge_t {
    public:
      bool start();
      void stop();
      bool pose_wanted() const;
      void publish_pose(const pose_in_t &pose);
      void set_layout(const layout_t &layout);
      void arm_session();
      void clear_session();
      bool session_armed() const;
      uint32_t client_pid() const;
      client_process_t client_process() const;
      void set_published_client(uint32_t pid, uint64_t created);
      adapter_luid_t encoder_adapter();
      source_t source();
      phase_e phase();
      read_e read_latest(palvr_frame_desc_t &out, uint64_t &skipped, uint64_t expected_generation = 0);
      bool sample_recent(uint32_t sample_id);
      uint32_t latest_pose_sample_id();
      uint8_t published_layout_epoch() const;
      void note_consume(uint64_t fence, uint64_t frame_seq, uint64_t copied, uint64_t skipped, uint64_t timeouts, uint64_t invalid);
      void begin_capture_consumer();
      void end_capture_consumer();
      void request_bye(uint32_t reason);
      void barcode_from_texture(ID3D11Device *dev, ID3D11DeviceContext *ctx, ID3D11Texture2D *src, const palvr_frame_desc_t &desc);
      int barcode_period() const;

    private:
      void run();
      void verify_main();
      bool create_pipe();
      void refresh_user();
      DWORD apply_user_dacl(const std::optional<user_t> &u);
      bool pipe_has_user_ace(const sid_t &logon);
      void start_listen();
      void on_connected();
      void handshake(DWORD pid, handle_t proc, const palvr_hello_t &hello);
      void drop(const char *why);
      void service_tick();
      void server_heartbeat(gen_t &g);
      void write_pose(palvr_shm_t *shm, HANDLE evt_pose, const palvr_pose_slot_t &payload, bool bump_index, uint32_t slot);
      void remember_sample(uint32_t id, int64_t qpc);
      bool sample_recent_locked(uint32_t sample_id, int64_t now) const;
      void reset_pose_writer();
      io_e issue_read(uint8_t *buf, DWORD cap);
      io_e complete_read(DWORD &n);
      void cancel_read();
      io_e read_sync(uint8_t *buf, DWORD cap, DWORD timeout_ms, DWORD &n);
      bool write_msg(const void *msg, DWORD size);
      void send_reject(uint32_t reason, uint32_t detail);
      void send_bye(uint32_t reason);
      bool dup_one(HANDLE proc, HANDLE src, DWORD access, uint64_t &out);
      std::shared_ptr<gen_t> copy_gen();
      void release_staging();
      void account_barcode(const palvr_frame_desc_t &desc, bool core_match, bool quat_ok, uint32_t sample);
      /// 在姿態環裡找 sample_id，取 seq_no 最大的那一筆的 head_rot。找不到回 false。sample_id 0 一律 false。
      bool pose_rot_for_sample(uint32_t sample_id, float out_rot[4]);
      /// 呼叫端要已持有 barcode_mu_。generation 比目前新才把這一輪統計歸零。較舊的幀回 false，不計入新的一輪。0 表示沒有場次。
      bool accept_barcode_gen_locked(uint64_t generation);
      /// 呼叫端要已持有 barcode_mu_。latest_pose 由呼叫端先讀好，避免與姿態鎖交叉。
      std::string barcode_line_locked(uint32_t latest_pose) const;
      bool wait_fence(ID3D11Fence *fence, uint64_t value, uint32_t total_ms, uint64_t &observed);
      void signal_consumed(gen_t &g, uint64_t value);

      std::mutex life_mu_;
      std::condition_variable life_cv_;
      bool started_ = false;
      bool stopping_ = false; /* §REVIEW-1215 R014：stop() 從放開 life_mu_ 到 join 完成期間為 true，start() 必須等它結束 */
      handle_t ev_stop_;
      handle_t ev_read_;
      handle_t ev_write_;
      handle_t fence_evt_;
      std::thread thread_;
      std::thread verify_;

      std::mutex pipe_mu_;
      handle_t pipe_;
      OVERLAPPED ov_read_ {};
      OVERLAPPED ov_write_ {};
      bool read_pending_ = false;
      bool listening_ = false;
      DWORD last_io_error_ = 0;
      DWORD self_session_ = 0xFFFFFFFFu;
      std::string pipe_reason_;
      std::string user_reason_;
      std::optional<user_t> user_;
      int64_t backoff_until_ = 0;
      int64_t last_user_check_ = 0;
      bool conn_ = false;
      handle_t proc_;
      DWORD peer_pid_ = 0;
      uint32_t out_seq_ = 0;
      std::array<uint8_t, PALVR_PIPE_MAX_MSG> rbuf_ {};

      std::mutex gen_mu_;
      std::shared_ptr<gen_t> cur_;
      std::shared_ptr<gen_t> observer_;
      uint64_t generation_counter_ = 0;

      std::atomic<bool> client_up_ {false};
      std::atomic<bool> session_armed_ {false};
      std::atomic<uint32_t> published_pid_ {0}; /* 握手成功的 PID。drop 一進來就清，讀取端不必等 bridge 執行緒 */
      std::atomic<uint64_t> published_created_ {0}; /* 那個 PID 的 FILETIME 建立時間。與 published_seq_ 一起讀 */
      std::atomic<uint32_t> published_seq_ {0}; /* 偶數＝穩定。寫入時先加成奇數，寫完再加回偶數 */
      std::atomic<bool> capture_consumer_ {false};
      std::atomic<bool> verify_busy_ {false};
      std::atomic<uint32_t> bye_request_ {0};
    public:
      std::atomic<uint32_t> view_toggle_ {0}; /* §PALVR-VIEW-TOGGLE：兩手握把長按的次數，經姿態槽 reserved_u32 交給 palvr */
    private:

      std::mutex pose_mu_;
      layout_t layout_ {};
      bool layout_set_ = false;
      uint8_t layout_epoch_ = 0;
      std::atomic<uint8_t> written_epoch_ {0};
      uint64_t pose_write_index_ = 0;
      uint64_t pose_seq_no_ = 0;
      uint64_t pose_slot_seq_[PALVR_POSE_SLOTS] {};
      palvr_pose_slot_t last_local_ {};
      bool have_last_ = false;
      uint32_t last_real_id_ = 0;
      int64_t last_real_qpc_ = 0;
      int64_t last_pose_qpc_ = 0;
      int64_t last_synth_qpc_ = 0;
      uint32_t synth_id_ = 0;
      bool synth_logged_ = false;
      bool nonfinite_logged_ = false;
      bool rewind_logged_ = false;
      recent_t recent_[kRecentCap] {};
      uint32_t recent_i_ = 0;
      uint32_t recent_n_ = 0;
      uint32_t latest_sample_ = 0;

      std::mutex read_mu_;
      uint64_t cursor_gen_ = 0;
      uint64_t cursor_ = 0;
      uint64_t last_fence_ = 0;
      uint32_t invalid_logs_ = 0;

      std::mutex barcode_mu_;
      barcode_stats_t barcode_ {};
      ID3D11Texture2D *staging_ = nullptr;
      ID3D11Device *staging_dev_ = nullptr;

      std::mutex adapter_mu_;
      bool adapter_cached_ = false;
      adapter_luid_t adapter_cache_ {};
      std::string adapter_cache_name_;

      std::mutex consume_mu_;
    };

    bridge_t &instance() {
      static bridge_t *p = new bridge_t();
      return *p;
    }

    int bridge_t::barcode_period() const {
      const int n = config::vr.dev_palvr_barcode;
      if (n <= 0) {
        return 0;
      }
      return n > 10000 ? 10000 : n;
    }

    bool bridge_t::pose_wanted() const {
      return client_up_.load(std::memory_order_acquire) && (session_armed_.load(std::memory_order_acquire) || barcode_period() > 0);
    }

    bool bridge_t::session_armed() const {
      return session_armed_.load(std::memory_order_acquire);
    }

    uint32_t bridge_t::client_pid() const {
      return published_pid_.load(std::memory_order_acquire);
    }

    void bridge_t::set_published_client(uint32_t pid, uint64_t created) {
      // 先把序號改成奇數，讀取端看到奇數就重讀。PID 用 release，client_pid() 的 acquire 才看得到。
      published_seq_.fetch_add(1, std::memory_order_acq_rel);
      published_created_.store(created, std::memory_order_relaxed);
      published_pid_.store(pid, std::memory_order_release);
      published_seq_.fetch_add(1, std::memory_order_release);
    }

    client_process_t bridge_t::client_process() const {
      client_process_t out;
      for (int n = 0; n < 8; ++n) {
        const uint32_t s1 = published_seq_.load(std::memory_order_acquire);
        if ((s1 & 1u) != 0) {
          continue;
        }
        const uint32_t pid = published_pid_.load(std::memory_order_relaxed);
        const uint64_t created = published_created_.load(std::memory_order_relaxed);
        const uint32_t s2 = published_seq_.load(std::memory_order_acquire);
        if (s1 != s2) {
          continue;
        }
        out.pid = pid;
        out.creation_low = static_cast<uint32_t>(created);
        out.creation_high = static_cast<uint32_t>(created >> 32);
        return out;
      }
      out.pid = published_pid_.load(std::memory_order_acquire);
      return out;
    }

    void bridge_t::arm_session() {
      if (!session_armed_.exchange(true, std::memory_order_acq_rel)) {
        BOOST_LOG(info) << "[VIPLE-PALVR] session armed"sv;
      }
    }

    void bridge_t::clear_session() {
      if (session_armed_.exchange(false, std::memory_order_acq_rel)) {
        BOOST_LOG(info) << "[VIPLE-PALVR] session cleared"sv;
      }
    }

    uint8_t bridge_t::published_layout_epoch() const {
      return written_epoch_.load(std::memory_order_acquire);
    }

    uint32_t bridge_t::latest_pose_sample_id() {
      std::lock_guard lk(pose_mu_);
      return latest_sample_;
    }

    std::shared_ptr<gen_t> bridge_t::copy_gen() {
      std::lock_guard lk(gen_mu_);
      return cur_;
    }

    void bridge_t::request_bye(uint32_t reason) {
      const uint32_t use = reason == 0 ? PALVR_BYE_DEVICE_LOST : reason;
      uint32_t expect = 0;
      bye_request_.compare_exchange_strong(expect, use, std::memory_order_release);
    }

    void bridge_t::reset_pose_writer() {
      pose_write_index_ = 0;
      pose_seq_no_ = 0;
      std::memset(pose_slot_seq_, 0, sizeof pose_slot_seq_);
      last_local_ = {};
      have_last_ = false;
      last_real_id_ = 0;
      last_real_qpc_ = 0;
      last_pose_qpc_ = 0;
      last_synth_qpc_ = 0;
      synth_id_ = 0;
      synth_logged_ = false;
      rewind_logged_ = false;
      recent_i_ = 0;
      recent_n_ = 0;
      latest_sample_ = 0;
    }

    void bridge_t::remember_sample(uint32_t id, int64_t qpc) {
      recent_[recent_i_ % kRecentCap] = recent_t {id, qpc};
      ++recent_i_;
      if (recent_n_ < kRecentCap) {
        ++recent_n_;
      }
      latest_sample_ = id;
    }

    bool bridge_t::sample_recent_locked(uint32_t sample_id, int64_t now) const {
      if (sample_id == 0) {
        return false;
      }
      const int64_t window = qpf() * 2;
      const uint32_t n = recent_n_;
      for (uint32_t i = 0; i < n; ++i) {
        const recent_t &e = recent_[(recent_i_ + kRecentCap - 1 - i) % kRecentCap];
        if (now - e.qpc > window) {
          break;
        }
        if (e.id == sample_id) {
          return true;
        }
      }
      return false;
    }

    bool bridge_t::sample_recent(uint32_t sample_id) {
      std::lock_guard lk(pose_mu_);
      return sample_recent_locked(sample_id, now_qpc());
    }

    void bridge_t::set_layout(const layout_t &layout) {
      std::lock_guard lk(pose_mu_);
      layout_ = layout;
      if (layout_.eye_to_head_x[0] == 0.0f && layout_.eye_to_head_x[1] == 0.0f && layout_.ipd_m > 0.0f) {
        layout_.eye_to_head_x[0] = -layout_.ipd_m * 0.5f;
        layout_.eye_to_head_x[1] = layout_.ipd_m * 0.5f;
      }
      layout_set_ = true;
      layout_epoch_ = (layout_epoch_ == 0 || layout_epoch_ == 255) ? 1 : static_cast<uint8_t>(layout_epoch_ + 1);
      BOOST_LOG(info) << "[VIPLE-PALVR] layout epoch="sv << static_cast<int>(layout_epoch_) << " ipdM="sv << layout_.ipd_m << " fov="sv << (layout_.fov_valid ? 1 : 0);
    }

    void bridge_t::write_pose(palvr_shm_t *shm, HANDLE evt_pose, const palvr_pose_slot_t &payload, bool bump_index, uint32_t slot) {
      auto *dst = &shm->poses.slot[slot];
      uint64_t seq = pose_slot_seq_[slot] + 1;
      palvr_seq_write_begin(&dst->seq, seq);
      std::memcpy(reinterpret_cast<char *>(dst) + sizeof(uint64_t), reinterpret_cast<const char *>(&payload) + sizeof(uint64_t), sizeof(payload) - sizeof(uint64_t));
      seq += 1;
      palvr_store_release_u64(&dst->seq, seq);
      pose_slot_seq_[slot] = seq;
      if (bump_index) {
        ++pose_write_index_;
        palvr_store_release_u64(&shm->poses.write_index, pose_write_index_);
      }
      // §REVIEW-1215 R014：告示的 epoch 一定要是 payload 內的 layout_epoch；STALE 重寫已在 service_tick 先套用目前 layout，不會寫回舊 epoch。
      written_epoch_.store(static_cast<uint8_t>(payload.layout_epoch), std::memory_order_release);
      if (evt_pose) {
        SetEvent(evt_pose);
      }
    }

    void bridge_t::publish_pose(const pose_in_t &pose) {
      if (pose.sample_id == 0) {
        return;
      }
      if (!finite3(pose.head_pos) || !finite4(pose.head_rot)) {
        if (!nonfinite_logged_) {
          nonfinite_logged_ = true;
          BOOST_LOG(warning) << "[VIPLE-PALVR] drop non-finite pose sample="sv << pose.sample_id;
        }
        return;
      }
      std::lock_guard lk(pose_mu_);
      auto g = copy_gen();
      if (!g || !g->shm || !g->evt_pose) {
        return;
      }
      if (last_real_id_ != 0 && pose.sample_id <= last_real_id_) {
        if (!rewind_logged_) {
          rewind_logged_ = true;
          BOOST_LOG(warning) << "[VIPLE-PALVR] drop non-monotonic sample id="sv << pose.sample_id << " last="sv << last_real_id_;
        }
        return;
      }
      const int64_t now = now_qpc();
      palvr_pose_slot_t slot {};
      slot.abi_version = PALVR_ABI_VERSION;
      slot.sample_id = pose.sample_id;
      slot.seq_no = ++pose_seq_no_;
      slot.sample_ticks = pose.sample_ticks;
      slot.predicted_display_ticks = pose.predicted_display_ticks;
      std::memcpy(slot.head_pos, pose.head_pos, sizeof slot.head_pos);
      std::memcpy(slot.head_rot, pose.head_rot, sizeof slot.head_rot);
      slot.flags = PALVR_POSE_F_VALID;
      if (pose.predicted_display_ticks != 0) {
        slot.flags |= PALVR_POSE_F_PREDICTED;
      }
      if (pose.vel_valid && finite3(pose.lin_vel) && finite3(pose.ang_vel)) {
        std::memcpy(slot.lin_vel, pose.lin_vel, sizeof slot.lin_vel);
        std::memcpy(slot.ang_vel, pose.ang_vel, sizeof slot.ang_vel);
        slot.flags |= PALVR_POSE_F_VEL_VALID;
      }
      slot.space_epoch = pose.space_epoch;
      if (layout_set_) {
        std::memcpy(slot.fov_tan, layout_.fov_tan, sizeof slot.fov_tan);
        slot.ipd_m = layout_.ipd_m;
        std::memcpy(slot.eye_to_head_x, layout_.eye_to_head_x, sizeof slot.eye_to_head_x);
        if (layout_.fov_valid) {
          slot.flags |= PALVR_POSE_F_FOV_VALID;
        }
        slot.layout_epoch = layout_epoch_;
        slot.reserved_u32 = palvr_pack_reserved(layout_.render_eye_w, layout_.render_eye_h, view_toggle_.load(std::memory_order_relaxed));
      } else {
        slot.reserved_u32 = palvr_pack_reserved(0, 0, view_toggle_.load(std::memory_order_relaxed));
      }
      const uint32_t index = static_cast<uint32_t>(pose_write_index_ % PALVR_POSE_SLOTS);
      write_pose(g->shm, g->evt_pose.get(), slot, true, index);
      last_local_ = slot;
      have_last_ = true;
      last_real_id_ = pose.sample_id;
      last_real_qpc_ = now;
      last_pose_qpc_ = now;
      remember_sample(pose.sample_id, now);
    }

    adapter_luid_t bridge_t::encoder_adapter() {
      const std::string name = config::video.adapter_name;
      {
        std::lock_guard lk(adapter_mu_);
        if (adapter_cached_ && adapter_cache_name_ == name) {
          return adapter_cache_;
        }
      }
      adapter_luid_t picked;
      std::string why = "no hardware adapter";
      com_ptr<IDXGIFactory1> factory;
      const HRESULT fhr = CreateDXGIFactory1(__uuidof(IDXGIFactory1), factory.put_void());
      if (FAILED(fhr) || !factory) {
        why = std::format("CreateDXGIFactory1 hr={:#x}", static_cast<uint32_t>(fhr));
      } else {
        const std::wstring want = utf_utils::from_utf8(name);
        struct cand_t {
          LUID luid;
          std::wstring desc;
          bool output = false;
        };
        std::vector<cand_t> cands;
        for (UINT i = 0;; ++i) {
          com_ptr<IDXGIAdapter1> adapter;
          // §REVIEW-1215 R014：EnumAdapters1 任何非 S_OK 都停止列舉；原本只在 NOT_FOUND 停，其他持續性錯誤會無限重試。
          const HRESULT ehr = factory->EnumAdapters1(i, adapter.put());
          if (ehr != S_OK) {
            if (ehr != DXGI_ERROR_NOT_FOUND) {
              why = std::format("EnumAdapters1 hr={:#x}", static_cast<uint32_t>(ehr));
            }
            break;
          }
          if (!adapter) {
            break;
          }
          DXGI_ADAPTER_DESC1 desc {};
          if (FAILED(adapter->GetDesc1(&desc))) {
            continue;
          }
          if ((desc.Flags & DXGI_ADAPTER_FLAG_SOFTWARE) != 0 || desc.VendorId == 0x1414u) {
            continue;
          }
          if (!want.empty() && desc.Description != want) {
            continue;
          }
          cand_t c;
          c.luid = desc.AdapterLuid;
          c.desc = desc.Description;
          com_ptr<IDXGIOutput> output;
          c.output = adapter->EnumOutputs(0, output.put()) != DXGI_ERROR_NOT_FOUND;
          cands.push_back(std::move(c));
        }
        const cand_t *choice = nullptr;
        if (cands.size() == 1) {
          choice = &cands[0];
        } else if (cands.size() > 1) {
          const cand_t *only = nullptr;
          int outs = 0;
          for (const auto &c : cands) {
            if (c.output) {
              ++outs;
              only = &c;
            }
          }
          if (outs == 1) {
            choice = only;
          } else {
            why = std::format("ambiguous adapters={} withOutput={}; set adapter_name", cands.size(), outs);
          }
        } else if (!want.empty()) {
          why = "adapter_name matched no hardware adapter";
        }
        if (choice) {
          picked.ok = true;
          picked.low = choice->luid.LowPart;
          picked.high = choice->luid.HighPart;
          BOOST_LOG(info) << "[VIPLE-PALVR] adapter "sv << utf_utils::to_utf8(choice->desc) << " luid="sv << picked.low << ":"sv << picked.high;
        }
      }
      if (!picked.ok) {
        BOOST_LOG(error) << "[VIPLE-PALVR] adapter pick failed ("sv << why << "). Set adapter_name to the encoder GPU."sv;
        // §REVIEW-1215 R014：失敗結果不快取，否則 DXGI 暫時失敗後所有連線都會被永久拒絕直到重啟。
        return picked;
      }
      std::lock_guard lk(adapter_mu_);
      adapter_cached_ = true;
      adapter_cache_ = picked;
      adapter_cache_name_ = name;
      return picked;
    }

    source_t bridge_t::source() {
      source_t s;
      std::lock_guard lk(gen_mu_);
      observer_ = cur_;
      if (!cur_ || !cur_->ready.load(std::memory_order_acquire)) {
        return s;
      }
      s.ready = true;
      s.generation = cur_->generation;
      for (uint32_t i = 0; i < PALVR_TEX_COUNT; ++i) {
        s.tex_nt[i] = cur_->tex_nt[i].get();
      }
      s.shared_fence_nt = cur_->shared_fence_nt.get();
      s.consumed_fence_nt = cur_->consumed_fence_nt.get();
      s.evt_frame = cur_->evt_frame.get();
      s.eye_w = cur_->eye_w;
      s.eye_h = cur_->eye_h;
      s.width = cur_->eye_w * 2;
      s.height = cur_->eye_h;
      s.luid_low = cur_->luid_low;
      s.luid_high = cur_->luid_high;
      return s;
    }

    phase_e bridge_t::phase() {
      auto g = copy_gen();
      if (!g || !g->shm) {
        return phase_e::down;
      }
      if (!g->ready.load(std::memory_order_acquire)) {
        return phase_e::waiting;
      }
      const uint64_t hb = palvr_load_acquire_u64(&g->shm->writer.heartbeat_ticks);
      const int64_t now = now_qpc();
      if (hb == 0 || now - static_cast<int64_t>(hb) > qpf()) {
        return phase_e::writer_stale;
      }
      return phase_e::live;
    }

    read_e bridge_t::read_latest(palvr_frame_desc_t &out, uint64_t &skipped, uint64_t expected_generation) {
      skipped = 0;
      auto g = copy_gen();
      if (!g || !g->shm || !g->ready.load(std::memory_order_acquire)) {
        return read_e::none;
      }
      if (expected_generation != 0 && g->generation != expected_generation) {
        // §REVIEW-1215 R014：呼叫端持有的 generation 已被新連線取代，不可把新 generation 的幀描述符交回去配舊 fence／貼圖。
        return read_e::none;
      }
      std::lock_guard lk(read_mu_);
      if (g->generation != cursor_gen_) {
        cursor_gen_ = g->generation;
        cursor_ = 0;
        last_fence_ = 0;
        invalid_logs_ = 0;
      }
      const uint64_t wi = palvr_load_acquire_u64(&g->shm->frames.write_index);
      if (wi == 0 || wi == cursor_) {
        return read_e::none;
      }
      if (wi < cursor_) {
        cursor_ = wi;
        out = {};
        return read_e::invalid;
      }
      const uint64_t gap = wi > cursor_ + 1 ? wi - cursor_ - 1 : 0;
      auto *slot = &g->shm->frames.slot[wi % PALVR_FRAME_SLOTS];
      palvr_frame_desc_t local {};
      if (!palvr_seq_read(&slot->seq, &local, slot, sizeof local)) {
        return read_e::torn;
      }
      bool bad = false;
      bool hold = false;
      if (local.frame_seq != wi || local.frame_seq == 0 || local.generation != g->generation) {
        bad = true;
      }
      if (local.tex_idx >= PALVR_TEX_COUNT || local.eye_w != g->eye_w || local.eye_h != g->eye_h) {
        bad = true;
      }
      if (local.fence_value == 0 || local.fence_value <= last_fence_) {
        bad = true;
      }
      if (local.gpu_done_ticks == 0) {
        bad = true;
        hold = true;
      }
      if ((local.flags & PALVR_FRM_HUD) != 0 || local.hud_flags != 0 || local.hud_tex_idx != 0 || local.hud_width_m != 0.0f || local.hud_distance_m != 0.0f) {
        bad = true;
      }
      const uint32_t allowed = PALVR_FRM_POSE_VALID | PALVR_FRM_POSE_FALLBACK | PALVR_FRM_ECHO_MATCHED | PALVR_FRM_POSE_NONE | PALVR_FRM_REPEATED;
      if ((local.flags & ~allowed) != 0) {
        bad = true;
      }
      // 還沒有姿態：sample 必須是 0，且不能同時標成有效或過期。對方若自己寫了 ECHO_MATCHED，下面成功路徑會清掉，不單憑這個判無效。
      const bool pose_none = (local.flags & PALVR_FRM_POSE_NONE) != 0;
      if (pose_none && ((local.flags & (PALVR_FRM_POSE_VALID | PALVR_FRM_POSE_FALLBACK)) != 0 || local.sample_id != 0)) {
        bad = true;
      } else if (pose_none) {
        // 清掉對方寫進來的浮點再做有限值檢查。單位四元數也不留，避免被當成可重投影的姿態。
        local.sample_id = 0;
        std::memset(local.render_pos, 0, sizeof local.render_pos);
        std::memset(local.render_rot, 0, sizeof local.render_rot);
        std::memset(local.fov_tan, 0, sizeof local.fov_tan);
        local.ipd_m = 0.0f;
      }
      if (!finite3(local.render_pos) || !finite4(local.render_rot) || !std::isfinite(local.ipd_m)) {
        bad = true;
      }
      for (int eye = 0; eye < 2 && !bad; ++eye) {
        for (int k = 0; k < 4; ++k) {
          if (!std::isfinite(local.fov_tan[eye][k])) {
            bad = true;
          }
        }
      }
      cursor_ = wi;
      if (bad) {
        if (!hold && local.fence_value > last_fence_) {
          last_fence_ = local.fence_value;
        }
        if (hold) {
          local.gpu_done_ticks = 0;
        }
        out = local;
        skipped = gap;
        if (invalid_logs_ < 3 || (invalid_logs_ % 100) == 0) {
          BOOST_LOG(warning) << "[VIPLE-PALVR] invalid frame seq="sv << local.frame_seq << " fence="sv << local.fence_value << " gpuDone="sv << local.gpu_done_ticks << " hold="sv << (hold ? 1 : 0);
        }
        ++invalid_logs_;
        return read_e::invalid;
      }
      local.flags &= ~PALVR_FRM_ECHO_MATCHED;
      if ((local.flags & PALVR_FRM_POSE_NONE) != 0) {
        // 沒有姿態就不是過期姿態。不要改標 POSE_FALLBACK，也不要補 ECHO_MATCHED。
        local.sample_id = 0;
        local.flags &= ~(PALVR_FRM_POSE_VALID | PALVR_FRM_POSE_FALLBACK);
      } else if ((local.flags & PALVR_FRM_POSE_VALID) != 0 && local.sample_id != 0 && sample_recent(local.sample_id)) {
        local.flags |= PALVR_FRM_ECHO_MATCHED;
      } else {
        local.flags &= ~PALVR_FRM_POSE_VALID;
        local.flags |= PALVR_FRM_POSE_FALLBACK;
      }
      if (local.fence_value > last_fence_) {
        last_fence_ = local.fence_value;
      }
      out = local;
      skipped = gap;
      return read_e::ok;
    }

    void bridge_t::note_consume(uint64_t fence, uint64_t frame_seq, uint64_t copied, uint64_t skipped, uint64_t timeouts, uint64_t invalid) {
      uint64_t generation = 0;
      if (auto g = copy_gen(); g && g->shm) {
        generation = g->generation;
        std::lock_guard lk(consume_mu_);
        auto *c = &g->shm->consume;
        if (fence != 0) {
          c->last_consumed_fence = fence;
        }
        if (frame_seq != 0) {
          c->last_consumed_frame_seq = frame_seq;
        }
        c->frames_copied += copied;
        c->frames_skipped_latest += skipped;
        c->frames_fence_timeout += timeouts;
        c->frames_invalid += invalid;
      }
      if ((invalid == 0 && timeouts == 0) || barcode_period() <= 0) {
        return;
      }
      // 先姿態鎖、再條碼鎖，與 account_barcode 相同。
      const uint32_t latest_pose = latest_pose_sample_id();
      std::string line;
      bool warn_timeout = false;
      {
        std::lock_guard lk(barcode_mu_);
        // 新的一連線先歸零。上一輪留下來的逾時不寫進這一輪。
        if (accept_barcode_gen_locked(generation)) {
          barcode_.timeout += timeouts;
          barcode_.invalid += invalid;
          barcode_.streak = 0;
          barcode_.frames += timeouts + invalid;
          // 這一幀有序號，記下來。下一張條碼才不會把 fence 逾時再算成遺失。
          if (frame_seq != 0) {
            if (barcode_.have_prev && frame_seq > barcode_.prev_seq) {
              barcode_.lost += frame_seq - barcode_.prev_seq - 1;
            }
            barcode_.have_prev = true;
            barcode_.prev_seq = frame_seq;
            barcode_.last_seq = frame_seq;
          }
          if (timeouts != 0 && !barcode_.logged_timeout) {
            barcode_.logged_timeout = true;
            warn_timeout = true;
          }
          const int period = barcode_period();
          if (period > 0 && barcode_.frames != 0 && (barcode_.frames % static_cast<uint64_t>(period)) == 0) {
            line = barcode_line_locked(latest_pose);
          }
        }
      }
      if (warn_timeout) {
        BOOST_LOG(warning) << "[VIPLE-PALVR] barcode fence timeout seq="sv << frame_seq << " timeout="sv << timeouts;
      }
      if (!line.empty()) {
        BOOST_LOG(info) << line;
      }
    }

    void bridge_t::begin_capture_consumer() {
      // §REVIEW-1204 U033#1：這組旗標是 Dekker 式交接（各自先寫自己的旗標、再讀對方的），要 seq_cst；release／acquire
      // 允許「寫後讀」重排，兩邊可能同時讀到舊值。驗證緒讀走一幀之後，要等它把那一幀還掉（Signal consumed）、
      // busy 落下才開始擷取：忙碌區間最長是 fence 等待（vr_capture_late_max_ms，最多 250 ms）加讀條碼。
      // 以前只等 200 ms，交接撞上 fence 等待時，驗證緒手上那一幀就沒人還。上限只防驗證緒卡在驅動裡，正常碰不到。
      capture_consumer_.store(true, std::memory_order_seq_cst);
      const int64_t give_up = now_qpc() + ms_to_qpc(kVerifyHandoffMaxMs);
      while (verify_busy_.load(std::memory_order_seq_cst)) {
        if (now_qpc() >= give_up) {
          BOOST_LOG(warning) << "[VIPLE-PALVR] barcode verify still busy after "sv << kVerifyHandoffMaxMs << " ms; capture starts anyway"sv;
          break;
        }
        Sleep(1);
      }
    }

    void bridge_t::end_capture_consumer() {
      capture_consumer_.store(false, std::memory_order_release);
      ID3D11Device *keep = nullptr;
      {
        std::lock_guard lk(gen_mu_);
        if (cur_ && cur_->dev) {
          keep = cur_->dev.get();
        }
        observer_.reset();
      }
      std::lock_guard lk(barcode_mu_);
      if (staging_ && staging_dev_ != keep) {
        staging_->Release();
        staging_ = nullptr;
        staging_dev_ = nullptr;
      }
    }

    void bridge_t::release_staging() {
      std::lock_guard lk(barcode_mu_);
      if (staging_) {
        staging_->Release();
        staging_ = nullptr;
        staging_dev_ = nullptr;
      }
    }

    std::string bridge_t::barcode_line_locked(uint32_t latest_pose) const {
      const int pass = (barcode_.streak >= 3000 && barcode_.mismatch == 0 && barcode_.lost == 0 && barcode_.invalid == 0 && barcode_.timeout == 0 && barcode_.quat_mismatch == 0) ? 1 : 0;
      return std::format("[VIPLE-PALVR] barcode gen={} frames={} mismatch={} lost={} invalid={} timeout={} quatMismatch={} streak={} lastSeq={} lastSample={} latestPose={} pass={}", barcode_.generation, barcode_.frames, barcode_.mismatch, barcode_.lost, barcode_.invalid, barcode_.timeout, barcode_.quat_mismatch, barcode_.streak, barcode_.last_seq, barcode_.last_sample, latest_pose, pass);
    }

    bool bridge_t::accept_barcode_gen_locked(uint64_t generation) {
      if (generation == 0 || generation < barcode_.generation) {
        return false;
      }
      if (generation != barcode_.generation) {
        barcode_ = {};
        barcode_.generation = generation;
      }
      return true;
    }

    void bridge_t::account_barcode(const palvr_frame_desc_t &desc, bool core_match, bool quat_ok, uint32_t sample) {
      const int period = barcode_period();
      if (period <= 0) {
        return;
      }
      // 先拿姿態鎖再拿條碼鎖。反過來會跟「持有姿態鎖再碰別的鎖」的路徑交叉。
      const uint32_t latest_pose = latest_pose_sample_id();
      std::string line;
      {
        std::lock_guard lk(barcode_mu_);
        // 必須在 prev_seq 比較之前歸零，否則新連線的 frame_seq 從 1 起會被上一輪的序號判成倒退。
        if (!accept_barcode_gen_locked(desc.generation)) {
          return;
        }
        if (barcode_.have_prev && desc.frame_seq > barcode_.prev_seq) {
          const uint64_t gap = desc.frame_seq - barcode_.prev_seq - 1;
          if (gap != 0) {
            barcode_.lost += gap;
            barcode_.streak = 0;
          }
        } else if (barcode_.have_prev && desc.frame_seq <= barcode_.prev_seq) {
          core_match = false;
        }
        // 第 1 期的 mismatch 只算眼別、frame_lo、sample。四元數另計，兩者任一失敗都把 streak 歸零。
        if (core_match && quat_ok) {
          ++barcode_.streak;
        } else {
          barcode_.streak = 0;
          if (!barcode_.logged_mismatch) {
            barcode_.logged_mismatch = true;
          }
        }
        if (!core_match) {
          ++barcode_.mismatch;
        }
        if (!quat_ok) {
          ++barcode_.quat_mismatch;
        }
        barcode_.have_prev = true;
        barcode_.prev_seq = desc.frame_seq;
        barcode_.last_seq = desc.frame_seq;
        barcode_.last_sample = sample;
        ++barcode_.frames;
        const bool periodic = (barcode_.frames % static_cast<uint64_t>(period)) == 0;
        const bool first_bad = (!core_match && barcode_.mismatch == 1) || (!quat_ok && barcode_.quat_mismatch == 1);
        if (periodic || first_bad) {
          line = barcode_line_locked(latest_pose);
        }
      }
      if (!line.empty()) {
        BOOST_LOG(info) << line;
      }
    }

    bool bridge_t::pose_rot_for_sample(uint32_t sample_id, float out_rot[4]) {
      if (sample_id == 0 || !out_rot) {
        return false;
      }
      const auto g = copy_gen();
      if (!g || !g->shm) {
        return false;
      }
      bool found = false;
      uint64_t best_seq = 0;
      float best_rot[4] = {};
      for (uint32_t i = 0; i < PALVR_POSE_SLOTS; ++i) {
        const palvr_pose_slot_t *src = &g->shm->poses.slot[i];
        palvr_pose_slot_t local {};
        if (!palvr_seq_read(&src->seq, &local, src, sizeof local)) {
          continue;
        }
        if (local.sample_id != sample_id) {
          continue;
        }
        if (!found || local.seq_no >= best_seq) {
          found = true;
          best_seq = local.seq_no;
          std::memcpy(best_rot, local.head_rot, sizeof best_rot);
        }
      }
      if (!found) {
        return false;
      }
      std::memcpy(out_rot, best_rot, sizeof best_rot);
      return true;
    }

    void bridge_t::barcode_from_texture(ID3D11Device *dev, ID3D11DeviceContext *ctx, ID3D11Texture2D *src, const palvr_frame_desc_t &desc) {
      if (barcode_period() <= 0 || !dev || !ctx || !src) {
        return;
      }
      // 0x81 會帶的 echo：對得上近期姿態才是 sample_id，否則是 0。條碼要比這個值，不是描述符原樣。
      const uint32_t echo = (desc.flags & PALVR_FRM_ECHO_MATCHED) != 0 ? desc.sample_id : 0u;
      if (desc.eye_w < static_cast<uint32_t>(::palvr::barcode::k_grid_w) || desc.eye_h < static_cast<uint32_t>(::palvr::barcode::k_grid_h)) {
        account_barcode(desc, false, true, echo);
        return;
      }
      ID3D11Texture2D *staging = nullptr;
      bool create_failed = false;
      {
        std::lock_guard lk(barcode_mu_);
        if (staging_ && staging_dev_ != dev) {
          staging_->Release();
          staging_ = nullptr;
          staging_dev_ = nullptr;
        }
        if (!staging_) {
          D3D11_TEXTURE2D_DESC td {};
          td.Width = ::palvr::barcode::k_grid_w;
          td.Height = ::palvr::barcode::k_grid_h * 2;
          td.MipLevels = 1;
          td.ArraySize = 1;
          td.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
          td.SampleDesc.Count = 1;
          td.Usage = D3D11_USAGE_STAGING;
          td.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
          if (FAILED(dev->CreateTexture2D(&td, nullptr, &staging_))) {
            staging_ = nullptr;
            create_failed = true;
          } else {
            staging_dev_ = dev;
          }
        }
        if (!create_failed && staging_) {
          staging = staging_;
          staging->AddRef();
        }
      }
      if (create_failed || !staging) {
        account_barcode(desc, false, true, echo);
        return;
      }
      const UINT gw = static_cast<UINT>(::palvr::barcode::k_grid_w);
      const UINT gh = static_cast<UINT>(::palvr::barcode::k_grid_h);
      D3D11_BOX left {0, 0, 0, gw, gh, 1};
      D3D11_BOX right {desc.eye_w, 0, 0, desc.eye_w + gw, gh, 1};
      ctx->CopySubresourceRegion(staging, 0, 0, 0, 0, src, 0, &left);
      ctx->CopySubresourceRegion(staging, 0, 0, gh, 0, src, 0, &right);
      D3D11_MAPPED_SUBRESOURCE map {};
      bool match = false;
      bool quat_ok = true; /* 讀不到貼圖時不當成四元數錯誤 */
      if (SUCCEEDED(ctx->Map(staging, 0, D3D11_MAP_READ, 0, &map)) && map.pData) {
        const auto *base = static_cast<const uint8_t *>(map.pData);
        const int pitch = static_cast<int>(map.RowPitch);
        const uint8_t *right_px = base + static_cast<size_t>(gh) * static_cast<size_t>(pitch);
        const bool colors = ::palvr::barcode::eye_color_ok(base, pitch, 0) && ::palvr::barcode::eye_color_ok(right_px, pitch, 1);
        const auto dl = ::palvr::barcode::decode_eye(base, pitch);
        const auto dr = ::palvr::barcode::decode_eye(right_px, pitch);
        const uint32_t lo = static_cast<uint32_t>(desc.frame_seq);
        match = colors && dl.ok && dr.ok && dl.eye == 0 && dr.eye == 1 && dl.frame_lo == lo && dr.frame_lo == lo && dl.sample_id == echo && dr.sample_id == echo;
        ctx->Unmap(staging, 0);
        // echo 0（POSE_NONE 或對不上近兩秒的姿態）不把四元數算成失敗，否則第一幀會把 pass 弄掉。
        // 有 echo 時比的是姿態環裡同一個 sample_id，不是最新一筆。容許量化差 1。
        if (echo != 0) {
          float slot_rot[4] = {};
          int16_t expect[4] = {};
          const bool have = pose_rot_for_sample(echo, slot_rot);
          if (have) {
            ::palvr::barcode::quantize_quat(slot_rot, expect);
          }
          quat_ok = have && dl.quat_ok && dr.quat_ok && ::palvr::barcode::quat_quant_close(dl.quat, expect) && ::palvr::barcode::quat_quant_close(dr.quat, expect);
        }
      }
      staging->Release();
      account_barcode(desc, match, quat_ok, echo);
    }

    bool bridge_t::wait_fence(ID3D11Fence *fence, uint64_t value, uint32_t total_ms, uint64_t &observed) {
      observed = 0;
      if (!fence || !fence_evt_) {
        return false;
      }
      // §REVIEW-1204 U032#1：只認完成值，等到期限為止。SetEventOnCompletion 的登記取消不了：上一幀逾時留下的登記會在
      // 較小的值完成時把這個 auto-reset 事件設起來；以前把 WAIT_OBJECT_0 當成到值，會去讀還在寫的貼圖、提早 Signal consumed。
      const int64_t deadline = now_qpc() + ms_to_qpc(total_ms);
      for (;;) {
        observed = fence->GetCompletedValue();
        if (observed == UINT64_MAX) {
          return false;
        }
        if (observed >= value) {
          return true;
        }
        const int64_t rem = deadline - now_qpc();
        if (rem <= 0) {
          return false;
        }
        ResetEvent(fence_evt_.get());
        if (FAILED(fence->SetEventOnCompletion(value, fence_evt_.get()))) {
          observed = fence->GetCompletedValue();
          return false;
        }
        // 登記前剛好到值時，前一次登記的訊號可能已被上面的 ResetEvent 清掉：登記後先重讀一次，不白等到期限
        observed = fence->GetCompletedValue();
        if (observed == UINT64_MAX) {
          return false;
        }
        if (observed >= value) {
          return true;
        }
        const DWORD wait_ms = static_cast<DWORD>(std::max<int64_t>(1, (rem * 1000 + qpf() - 1) / qpf()));
        if (WaitForSingleObject(fence_evt_.get(), wait_ms) != WAIT_OBJECT_0) {
          observed = fence->GetCompletedValue();
          return observed != UINT64_MAX && observed >= value;
        }
        // WAIT_OBJECT_0 也可能是舊登記：回到開頭重讀完成值，不夠就以剩餘時間再登記
      }
    }

    void bridge_t::signal_consumed(gen_t &g, uint64_t value) {
      if (!g.ctx4 || !g.consumed_fence || value == 0) {
        return;
      }
      g.ctx4->Signal(g.consumed_fence.get(), value);
      if (g.ctx) {
        g.ctx->Flush();
      }
    }

    void bridge_t::server_heartbeat(gen_t &g) {
      if (!g.shm) {
        return;
      }
      palvr_store_release_u64(&g.shm->server.heartbeat_ticks, static_cast<uint64_t>(now_qpc()));
    }

    void bridge_t::service_tick() {
      const uint32_t bye = bye_request_.exchange(0, std::memory_order_acq_rel);
      if (bye != 0 && conn_) {
        send_bye(bye);
        drop("bye-request");
        return;
      }
      auto g = copy_gen();
      if (!g || !g->shm) {
        return;
      }
      server_heartbeat(*g);
      const int64_t now = now_qpc();
      if (now - last_user_check_ > qpf()) {
        last_user_check_ = now;
        refresh_user();
        if (!conn_) {
          return;
        }
      }
      std::lock_guard lk(pose_mu_);
      g = copy_gen();
      if (!g || !g->shm) {
        return;
      }
      const bool synth_on = barcode_period() > 0 && !session_armed_.load(std::memory_order_acquire) && (last_real_qpc_ == 0 || now - last_real_qpc_ > ms_to_qpc(80));
      if (have_last_ && pose_write_index_ != 0 && now - last_pose_qpc_ > ms_to_qpc(100)) {
        palvr_pose_slot_t slot = last_local_;
        slot.flags |= PALVR_POSE_F_STALE;
        // §REVIEW-1215 R014：STALE 重寫前先套用目前 layout，否則會把 last_local_ 裡的舊 layout_epoch／FOV／IPD 寫回去並讓 epoch 倒退。
        if (layout_set_) {
          std::memcpy(slot.fov_tan, layout_.fov_tan, sizeof slot.fov_tan);
          slot.ipd_m = layout_.ipd_m;
          std::memcpy(slot.eye_to_head_x, layout_.eye_to_head_x, sizeof slot.eye_to_head_x);
          if (layout_.fov_valid) {
            slot.flags |= PALVR_POSE_F_FOV_VALID;
          } else {
            slot.flags &= ~PALVR_POSE_F_FOV_VALID;
          }
          slot.layout_epoch = layout_epoch_;
          slot.reserved_u32 = palvr_pack_reserved(layout_.render_eye_w, layout_.render_eye_h, view_toggle_.load(std::memory_order_relaxed));
        } else {
          slot.flags &= ~PALVR_POSE_F_FOV_VALID;
          slot.layout_epoch = 0;
          slot.reserved_u32 = palvr_pack_reserved(0, 0, view_toggle_.load(std::memory_order_relaxed));
        }
        const uint32_t index = static_cast<uint32_t>((pose_write_index_ - 1) % PALVR_POSE_SLOTS);
        write_pose(g->shm, g->evt_pose.get(), slot, false, index);
        last_local_ = slot;
        last_pose_qpc_ = now;
      }
      if (synth_on && now - last_synth_qpc_ >= ms_to_qpc(10)) {
        ++synth_id_;
        if (synth_id_ == 0) {
          synth_id_ = 1;
        }
        // 第 2 期固定公式：繞 +Y 的 yaw = sample_id × 0.5°，其餘為 0。四元數是 (0, sin(yaw/2), 0, cos(yaw/2))。
        const double yaw = static_cast<double>(synth_id_) * 0.5 * 3.14159265358979323846 / 180.0;
        const float s = static_cast<float>(std::sin(yaw * 0.5));
        const float c = static_cast<float>(std::cos(yaw * 0.5));
        palvr_pose_slot_t slot {};
        slot.abi_version = PALVR_ABI_VERSION;
        slot.sample_id = synth_id_;
        slot.seq_no = ++pose_seq_no_;
        slot.sample_ticks = now;
        slot.predicted_display_ticks = now;
        slot.head_rot[0] = 0.0f;
        slot.head_rot[1] = s;
        slot.head_rot[2] = 0.0f;
        slot.head_rot[3] = c;
        slot.flags = PALVR_POSE_F_VALID | PALVR_POSE_F_PREDICTED;
        if (layout_set_) {
          std::memcpy(slot.fov_tan, layout_.fov_tan, sizeof slot.fov_tan);
          slot.ipd_m = layout_.ipd_m;
          std::memcpy(slot.eye_to_head_x, layout_.eye_to_head_x, sizeof slot.eye_to_head_x);
          if (layout_.fov_valid) {
            slot.flags |= PALVR_POSE_F_FOV_VALID;
          }
          slot.layout_epoch = layout_epoch_;
        } else {
          for (int eye = 0; eye < 2; ++eye) {
            slot.fov_tan[eye][0] = -1.0f;
            slot.fov_tan[eye][1] = 1.0f;
            slot.fov_tan[eye][2] = 1.0f;
            slot.fov_tan[eye][3] = -1.0f;
          }
          slot.ipd_m = 0.063f;
          slot.eye_to_head_x[0] = -0.0315f;
          slot.eye_to_head_x[1] = 0.0315f;
          slot.flags |= PALVR_POSE_F_FOV_VALID;
          slot.layout_epoch = 1;
        }
        const uint32_t index = static_cast<uint32_t>(pose_write_index_ % PALVR_POSE_SLOTS);
        write_pose(g->shm, g->evt_pose.get(), slot, true, index);
        last_local_ = slot;
        have_last_ = true;
        last_pose_qpc_ = now;
        last_synth_qpc_ = now;
        remember_sample(synth_id_, now);
        if (!synth_logged_) {
          synth_logged_ = true;
          BOOST_LOG(info) << "[VIPLE-PALVR] synthetic pose for barcode (no headset sample) yawDeg=0.5*sample"sv;
        }
      }
    }

    io_e bridge_t::issue_read(uint8_t *buf, DWORD cap) {
      ov_read_ = {};
      ov_read_.hEvent = ev_read_.get();
      ResetEvent(ev_read_.get());
      if (ReadFile(pipe_.get(), buf, cap, nullptr, &ov_read_)) {
        read_pending_ = true;
        return io_e::ok;
      }
      const DWORD e = GetLastError();
      if (e == ERROR_IO_PENDING) {
        read_pending_ = true;
        return io_e::ok;
      }
      last_io_error_ = e;
      return e == ERROR_MORE_DATA ? io_e::too_big : io_e::failed;
    }

    io_e bridge_t::complete_read(DWORD &n) {
      read_pending_ = false;
      n = 0;
      if (GetOverlappedResult(pipe_.get(), &ov_read_, &n, FALSE)) {
        return io_e::ok;
      }
      const DWORD e = GetLastError();
      last_io_error_ = e;
      return e == ERROR_MORE_DATA ? io_e::too_big : io_e::failed;
    }

    void bridge_t::cancel_read() {
      if (!read_pending_ || !pipe_) {
        read_pending_ = false;
        return;
      }
      CancelIoEx(pipe_.get(), &ov_read_);
      DWORD n = 0;
      GetOverlappedResult(pipe_.get(), &ov_read_, &n, TRUE);
      read_pending_ = false;
    }

    io_e bridge_t::read_sync(uint8_t *buf, DWORD cap, DWORD timeout_ms, DWORD &n) {
      n = 0;
      if (auto r = issue_read(buf, cap); r != io_e::ok) {
        return r;
      }
      HANDLE hs[2] = {ev_read_.get(), ev_stop_.get()};
      const DWORD w = WaitForMultipleObjects(2, hs, FALSE, timeout_ms);
      if (w == WAIT_OBJECT_0) {
        return complete_read(n);
      }
      cancel_read();
      return w == WAIT_OBJECT_0 + 1 ? io_e::stopped : io_e::timeout;
    }

    bool bridge_t::write_msg(const void *msg, DWORD size) {
      ov_write_ = {};
      ov_write_.hEvent = ev_write_.get();
      ResetEvent(ev_write_.get());
      if (!WriteFile(pipe_.get(), msg, size, nullptr, &ov_write_)) {
        const DWORD e = GetLastError();
        if (e != ERROR_IO_PENDING) {
          last_io_error_ = e;
          return false;
        }
      }
      if (WaitForSingleObject(ev_write_.get(), kWriteTimeoutMs) != WAIT_OBJECT_0) {
        CancelIoEx(pipe_.get(), &ov_write_);
        DWORD x = 0;
        GetOverlappedResult(pipe_.get(), &ov_write_, &x, TRUE);
        last_io_error_ = WAIT_TIMEOUT;
        return false;
      }
      DWORD done = 0;
      if (!GetOverlappedResult(pipe_.get(), &ov_write_, &done, FALSE) || done != size) {
        last_io_error_ = GetLastError();
        return false;
      }
      return true;
    }

    void bridge_t::send_reject(uint32_t reason, uint32_t detail) {
      palvr_reject_t m {};
      fill_hdr(m.hdr, PALVR_MSG_REJECT, sizeof m, 1);
      m.reason = reason;
      m.detail = detail;
      write_msg(&m, sizeof m);
    }

    void bridge_t::send_bye(uint32_t reason) {
      palvr_bye_t m {};
      fill_hdr(m.hdr, PALVR_MSG_BYE, sizeof m, ++out_seq_);
      m.reason = reason;
      m.detail = 0;
      write_msg(&m, sizeof m);
    }

    bool bridge_t::dup_one(HANDLE proc, HANDLE src, DWORD access, uint64_t &out) {
      out = 0;
      HANDLE remote = nullptr;
      const DWORD flags = access == 0 ? DUPLICATE_SAME_ACCESS : 0;
      const DWORD acc = access == 0 ? 0 : access;
      if (!DuplicateHandle(GetCurrentProcess(), src, proc, &remote, acc, FALSE, flags)) {
        last_io_error_ = GetLastError();
        return false;
      }
      out = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(remote));
      return true;
    }

    bool bridge_t::create_pipe() {
      DWORD self = 0xFFFFFFFFu;
      if (!ProcessIdToSessionId(GetCurrentProcessId(), &self)) {
        self = 0xFFFFFFFFu;
      }
      const DWORD console = WTSGetActiveConsoleSessionId();
      self_session_ = self;
      std::string reason;
      if (self == 0xFFFFFFFFu || self != console) {
        reason = "session-mismatch";
      } else {
        local_sd_t sd;
        if (!sd.from_sddl(L"O:SYG:SYD:P(A;;GA;;;SY)S:(ML;;NWNR;;;ME)")) {
          reason = std::format("sddl-error-{}", GetLastError());
        } else {
          SECURITY_ATTRIBUTES sa {sizeof(SECURITY_ATTRIBUTES), sd.p, FALSE};
          const std::wstring name = std::wstring(L"\\\\.\\pipe\\VipleStreamPALVR-") + std::to_wstring(self);
          HANDLE h = CreateNamedPipeW(name.c_str(), PIPE_ACCESS_DUPLEX | FILE_FLAG_FIRST_PIPE_INSTANCE | FILE_FLAG_OVERLAPPED | WRITE_DAC, PIPE_TYPE_MESSAGE | PIPE_READMODE_MESSAGE | PIPE_WAIT | PIPE_REJECT_REMOTE_CLIENTS, 1, kPipeBufferBytes, kPipeBufferBytes, 0, &sa);
          if (h == INVALID_HANDLE_VALUE) {
            const DWORD e = GetLastError();
            if (e == ERROR_INVALID_OWNER) {
              reason = "not-system";
            } else if (e == ERROR_ACCESS_DENIED || e == ERROR_PIPE_BUSY) {
              reason = "squatted";
            } else {
              reason = std::format("error-{}", e);
            }
          } else {
            std::lock_guard lk(pipe_mu_);
            pipe_.reset(h);
          }
        }
      }
      if (!reason.empty()) {
        if (reason != pipe_reason_) {
          pipe_reason_ = reason;
          BOOST_LOG(warning) << "[VIPLE-PALVR] pipe unavailable reason="sv << reason << " self="sv << static_cast<int64_t>(static_cast<int32_t>(self)) << " console="sv << static_cast<int64_t>(static_cast<int32_t>(console));
        }
        return false;
      }
      pipe_reason_ = "ok";
      BOOST_LOG(info) << "[VIPLE-PALVR] listening session="sv << self;
      return true;
    }

    DWORD bridge_t::apply_user_dacl(const std::optional<user_t> &u) {
      const auto sys = well_known_sid(WinLocalSystemSid);
      const DWORD acl_size = static_cast<DWORD>((sizeof(ACL) + 2 * sizeof(ACCESS_ALLOWED_ACE) + sys.size() + (u ? u->logon.size() : 0) + 16 + 3) & ~size_t {3});
      std::vector<uint8_t> acl_buf(acl_size, 0);
      auto *acl = reinterpret_cast<PACL>(acl_buf.data());
      const bool built = !sys.empty() && InitializeAcl(acl, acl_size, ACL_REVISION) && AddAccessAllowedAce(acl, ACL_REVISION, FILE_ALL_ACCESS, as_psid(sys)) && (!u || AddAccessAllowedAce(acl, ACL_REVISION, kUserPipeAccess, as_psid(u->logon)));
      if (!built) {
        const DWORD e = GetLastError();
        return e != ERROR_SUCCESS ? e : ERROR_INVALID_ACL;
      }
      std::lock_guard lk(pipe_mu_);
      if (!pipe_) {
        return ERROR_INVALID_HANDLE;
      }
      return SetSecurityInfo(pipe_.get(), SE_KERNEL_OBJECT, DACL_SECURITY_INFORMATION | PROTECTED_DACL_SECURITY_INFORMATION, nullptr, nullptr, acl, nullptr);
    }

    bool bridge_t::pipe_has_user_ace(const sid_t &logon) {
      std::lock_guard lk(pipe_mu_);
      if (!pipe_) {
        return true;
      }
      PACL dacl = nullptr;
      PSECURITY_DESCRIPTOR sd = nullptr;
      if (GetSecurityInfo(pipe_.get(), SE_KERNEL_OBJECT, DACL_SECURITY_INFORMATION, nullptr, nullptr, &dacl, nullptr, &sd) != ERROR_SUCCESS) {
        return true;
      }
      bool found = false;
      for (DWORD i = 0; dacl && i < dacl->AceCount && !found; ++i) {
        void *p = nullptr;
        if (!GetAce(dacl, i, &p)) {
          continue;
        }
        const auto *h = static_cast<const ACE_HEADER *>(p);
        if (h->AceType != ACCESS_ALLOWED_ACE_TYPE || h->AceSize < sizeof(ACCESS_ALLOWED_ACE)) {
          continue;
        }
        auto *a = static_cast<ACCESS_ALLOWED_ACE *>(p);
        found = a->Mask == kUserPipeAccess && sid_equal(reinterpret_cast<PSID>(&a->SidStart), logon);
      }
      LocalFree(sd);
      return found;
    }

    void bridge_t::refresh_user() {
      const DWORD console = WTSGetActiveConsoleSessionId();
      std::optional<user_t> u;
      if (console == self_session_) {
        u = query_session_user(self_session_);
      }
      const bool same = (u && user_ && sid_equal(u->logon, user_->logon)) || (!u && !user_);
      if (same) {
        if (user_ && !pipe_has_user_ace(user_->logon)) {
          const DWORD err = apply_user_dacl(user_);
          if (err != ERROR_SUCCESS) {
            BOOST_LOG(error) << "[VIPLE-PALVR] user-ace reapply failed err="sv << err;
          }
        }
        return;
      }
      if (conn_) {
        drop("user-changed");
      }
      const DWORD err = apply_user_dacl(u);
      if (err != ERROR_SUCCESS) {
        BOOST_LOG(error) << "[VIPLE-PALVR] user-ace update failed err="sv << err;
        user_.reset();
        return;
      }
      user_ = std::move(u);
      if (!user_ && user_reason_ != "no-console-user") {
        user_reason_ = "no-console-user";
        BOOST_LOG(warning) << "[VIPLE-PALVR] pipe waiting reason=no-console-user session="sv << self_session_;
      }
      if (user_) {
        user_reason_.clear();
      }
    }

    void bridge_t::start_listen() {
      if (!pipe_) {
        return;
      }
      ov_read_ = {};
      ov_read_.hEvent = ev_read_.get();
      ResetEvent(ev_read_.get());
      if (ConnectNamedPipe(pipe_.get(), &ov_read_)) {
        on_connected();
        return;
      }
      const DWORD e = GetLastError();
      if (e == ERROR_IO_PENDING) {
        listening_ = true;
        return;
      }
      if (e == ERROR_PIPE_CONNECTED) {
        on_connected();
        return;
      }
      DisconnectNamedPipe(pipe_.get());
      backoff_until_ = now_qpc() + ms_to_qpc(e == ERROR_NO_DATA ? 100 : 1000);
      if (e != ERROR_NO_DATA) {
        BOOST_LOG(warning) << "[VIPLE-PALVR] ConnectNamedPipe failed err="sv << e;
      }
    }

    void bridge_t::drop(const char *why) {
      // 先清 PID 與建立時間，讀取端才不會在 client_up 已經是 false 之後還看到舊的行程。
      set_published_client(0, 0);
      if (!conn_ && !client_up_.load(std::memory_order_acquire)) {
        return;
      }
      client_up_.store(false, std::memory_order_release);
      {
        std::lock_guard pose(pose_mu_);
        std::lock_guard gen(gen_mu_);
        cur_.reset();
      }
      cancel_read();
      if (pipe_) {
        DisconnectNamedPipe(pipe_.get());
      }
      conn_ = false;
      listening_ = false;
      proc_.reset();
      peer_pid_ = 0;
      backoff_until_ = now_qpc() + ms_to_qpc(500);
      BOOST_LOG(info) << "[VIPLE-PALVR] disconnected reason="sv << why;
    }

    void bridge_t::on_connected() {
      listening_ = false;
      ULONG pid = 0;
      if (!pipe_ || !GetNamedPipeClientProcessId(pipe_.get(), &pid) || pid == 0) {
        BOOST_LOG(warning) << "[VIPLE-PALVR] rejected reason=client-pid err="sv << GetLastError();
        DisconnectNamedPipe(pipe_.get());
        backoff_until_ = now_qpc() + ms_to_qpc(500);
        return;
      }
      HANDLE hp = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION | PROCESS_DUP_HANDLE | SYNCHRONIZE, FALSE, pid);
      if (!hp) {
        BOOST_LOG(warning) << "[VIPLE-PALVR] rejected reason=open-process err="sv << GetLastError() << " pid="sv << pid;
        DisconnectNamedPipe(pipe_.get());
        backoff_until_ = now_qpc() + ms_to_qpc(500);
        return;
      }
      handle_t proc(hp);
      FILETIME created {}, ex {}, kt {}, ut {}, connected {};
      GetSystemTimeAsFileTime(&connected);
      if (!GetProcessTimes(hp, &created, &ex, &kt, &ut) || CompareFileTime(&created, &connected) >= 0 || WaitForSingleObject(hp, 0) != WAIT_TIMEOUT) {
        BOOST_LOG(warning) << "[VIPLE-PALVR] rejected reason=pid-reuse pid="sv << pid;
        DisconnectNamedPipe(pipe_.get());
        backoff_until_ = now_qpc() + ms_to_qpc(500);
        return;
      }
      ULONG pid2 = 0;
      ULONG csess = 0xFFFFFFFFu;
      if (!GetNamedPipeClientProcessId(pipe_.get(), &pid2) || pid2 != pid || !GetNamedPipeClientSessionId(pipe_.get(), &csess) || csess != self_session_) {
        BOOST_LOG(warning) << "[VIPLE-PALVR] rejected reason=session-or-pid pid="sv << pid;
        DisconnectNamedPipe(pipe_.get());
        backoff_until_ = now_qpc() + ms_to_qpc(500);
        return;
      }
      if (!user_) {
        send_reject(PALVR_REJ_IDENTITY, 0);
        BOOST_LOG(warning) << "[VIPLE-PALVR] rejected reason=no-console-user pid="sv << pid;
        DisconnectNamedPipe(pipe_.get());
        backoff_until_ = now_qpc() + ms_to_qpc(500);
        return;
      }
      // 先讀 hello 再模擬連線端：ImpersonateNamedPipeClient 在還沒從管線讀到資料前會回 1368（ERROR_CANNOT_IMPERSONATE）。
      // 順序同 vr_mv_bridge_win.cpp 的 verify()。
      DWORD n = 0;
      const auto rr = read_sync(rbuf_.data(), static_cast<DWORD>(rbuf_.size()), kHelloTimeoutMs, n);
      if (rr != io_e::ok) {
        const char *why = rr == io_e::timeout ? "hello-timeout" : "hello-read";
        if (rr != io_e::stopped) {
          BOOST_LOG(warning) << "[VIPLE-PALVR] rejected reason="sv << why << " err="sv << last_io_error_;
        }
        DisconnectNamedPipe(pipe_.get());
        backoff_until_ = now_qpc() + ms_to_qpc(500);
        return;
      }
      handle_t conn_tok;
      {
        pipe_impersonation_t imp(pipe_.get());
        if (!imp.ok()) {
          send_reject(PALVR_REJ_IDENTITY, imp.error());
          BOOST_LOG(warning) << "[VIPLE-PALVR] rejected reason=impersonate err="sv << imp.error();
          DisconnectNamedPipe(pipe_.get());
          backoff_until_ = now_qpc() + ms_to_qpc(500);
          return;
        }
        HANDLE t = nullptr;
        if (OpenThreadToken(GetCurrentThread(), TOKEN_QUERY, TRUE, &t)) {
          conn_tok.reset(t);
        }
      }
      handle_t proc_tok;
      {
        HANDLE t = nullptr;
        if (OpenProcessToken(hp, TOKEN_QUERY, &t)) {
          proc_tok.reset(t);
        }
      }
      if (!conn_tok || !proc_tok) {
        send_reject(PALVR_REJ_IDENTITY, 0);
        BOOST_LOG(warning) << "[VIPLE-PALVR] rejected reason=token-open pid="sv << pid;
        DisconnectNamedPipe(pipe_.get());
        backoff_until_ = now_qpc() + ms_to_qpc(500);
        return;
      }
      for (HANDLE tok : {conn_tok.get(), proc_tok.get()}) {
        const auto id = query_token(tok);
        const char *fail = nullptr;
        if (!id.ok) {
          fail = "query";
        } else if (!sid_equal(id.user, user_->user)) {
          fail = "user-sid";
        } else if (!sid_equal(id.logon, user_->logon)) {
          fail = "logon-sid";
        } else if (id.integrity < 0x2000) {
          fail = "integrity";
        } else if (id.app_container) {
          fail = "appcontainer";
        }
        if (fail) {
          send_reject(PALVR_REJ_IDENTITY, 0);
          BOOST_LOG(warning) << "[VIPLE-PALVR] rejected reason=token-"sv << fail << " pid="sv << pid << " sid=*"sv << (id.user.empty() ? 0 : sid_rid(as_psid(id.user)));
          DisconnectNamedPipe(pipe_.get());
          backoff_until_ = now_qpc() + ms_to_qpc(500);
          return;
        }
      }
      palvr_hello_t hello {};
      if (n < sizeof(palvr_msg_hdr_t)) {
        BOOST_LOG(warning) << "[VIPLE-PALVR] rejected reason=not-protocol bytes="sv << n;
        DisconnectNamedPipe(pipe_.get());
        backoff_until_ = now_qpc() + ms_to_qpc(500);
        return;
      }
      palvr_msg_hdr_t hdr {};
      std::memcpy(&hdr, rbuf_.data(), sizeof hdr);
      if (hdr.magic != PALVR_MAGIC_PIPE || hdr.type != PALVR_MSG_HELLO || hdr.flags != 0 || hdr.size != n || n != sizeof(palvr_hello_t)) {
        send_reject(PALVR_REJ_BAD_MESSAGE, n);
        BOOST_LOG(warning) << "[VIPLE-PALVR] rejected reason=bad-hello bytes="sv << n;
        DisconnectNamedPipe(pipe_.get());
        backoff_until_ = now_qpc() + ms_to_qpc(500);
        return;
      }
      std::memcpy(&hello, rbuf_.data(), sizeof hello);
      if (hello.abi_version != PALVR_ABI_VERSION) {
        send_reject(PALVR_REJ_ABI_MISMATCH, hello.abi_version);
        BOOST_LOG(warning) << "[VIPLE-PALVR] rejected reason=abi-mismatch peer="sv << hello.abi_version;
        DisconnectNamedPipe(pipe_.get());
        backoff_until_ = now_qpc() + ms_to_qpc(500);
        return;
      }
      if (hello.eye_w == 0 || hello.eye_h == 0 || hello.eye_w > kMaxEye || hello.eye_h > kMaxEye) {
        send_reject(PALVR_REJ_BAD_MESSAGE, hello.eye_w);
        BOOST_LOG(warning) << "[VIPLE-PALVR] rejected reason=eye-size "sv << hello.eye_w << "x"sv << hello.eye_h;
        DisconnectNamedPipe(pipe_.get());
        backoff_until_ = now_qpc() + ms_to_qpc(500);
        return;
      }
      if (hello.dxgi_format != PALVR_DXGI_FORMAT_B8G8R8A8_UNORM) {
        send_reject(PALVR_REJ_TEXTURE_INVALID, hello.dxgi_format);
        BOOST_LOG(warning) << "[VIPLE-PALVR] rejected reason=format "sv << hello.dxgi_format;
        DisconnectNamedPipe(pipe_.get());
        backoff_until_ = now_qpc() + ms_to_qpc(500);
        return;
      }
      const auto ad = encoder_adapter();
      if (!ad.ok || hello.adapter_luid_low != ad.low || hello.adapter_luid_high != ad.high) {
        send_reject(PALVR_REJ_ADAPTER_MISMATCH, hello.adapter_luid_low);
        BOOST_LOG(warning) << "[VIPLE-PALVR] rejected reason=adapter-mismatch peer="sv << hello.adapter_luid_low << ":"sv << hello.adapter_luid_high << " server="sv << ad.low << ":"sv << ad.high;
        DisconnectNamedPipe(pipe_.get());
        backoff_until_ = now_qpc() + ms_to_qpc(500);
        return;
      }
      handshake(pid, std::move(proc), hello);
    }

    void bridge_t::handshake(DWORD pid, handle_t proc, const palvr_hello_t &hello) {
      auto gen = std::make_shared<gen_t>();
      gen->generation = ++generation_counter_;
      gen->eye_w = hello.eye_w;
      gen->eye_h = hello.eye_h;
      gen->luid_low = hello.adapter_luid_low;
      gen->luid_high = hello.adapter_luid_high;
      local_sd_t sd;
      SECURITY_ATTRIBUTES sa {sizeof(SECURITY_ATTRIBUTES), nullptr, FALSE};
      if (sd.from_sddl(L"O:SYG:SYD:P(A;;GA;;;SY)")) {
        sa.lpSecurityDescriptor = sd.p;
      }
      std::string fail;
      SetLastError(0);
      gen->section.reset(CreateFileMappingW(INVALID_HANDLE_VALUE, &sa, PAGE_READWRITE, 0, PALVR_SHM_SECTION_SIZE, nullptr));
      if (!gen->section || GetLastError() == ERROR_ALREADY_EXISTS) {
        fail = std::format("section err={}", GetLastError());
      } else {
        gen->shm = static_cast<palvr_shm_t *>(MapViewOfFile(gen->section.get(), FILE_MAP_READ | FILE_MAP_WRITE, 0, 0, PALVR_SHM_SECTION_SIZE));
        if (!gen->shm) {
          fail = std::format("map err={}", GetLastError());
        }
      }
      if (fail.empty()) {
        for (handle_t *e : {&gen->evt_pose, &gen->evt_frame}) {
          SetLastError(0);
          e->reset(CreateEventW(&sa, FALSE, FALSE, nullptr));
          if (!*e || GetLastError() == ERROR_ALREADY_EXISTS) {
            fail = std::format("event err={}", GetLastError());
            break;
          }
        }
      }
      if (!fail.empty()) {
        send_reject(PALVR_REJ_BUSY, 0);
        BOOST_LOG(error) << "[VIPLE-PALVR] handshake failed stage=create "sv << fail;
        DisconnectNamedPipe(pipe_.get());
        backoff_until_ = now_qpc() + ms_to_qpc(500);
        return;
      }
      std::memset(gen->shm, 0, PALVR_SHM_SECTION_SIZE);
      gen->shm->server.magic = PALVR_MAGIC_SHM;
      gen->shm->server.abi_version = PALVR_ABI_VERSION;
      gen->shm->server.shm_size = PALVR_SHM_SECTION_SIZE;
      gen->shm->server.struct_size = static_cast<uint32_t>(sizeof(palvr_shm_t));
      gen->shm->server.generation = gen->generation;
      gen->shm->server.tick_hz = qpf();
      gen->shm->server.clock_id = PALVR_CLOCK_QPC;
      gen->shm->server.server_pid = GetCurrentProcessId();
      gen->shm->server.eye_w = hello.eye_w;
      gen->shm->server.eye_h = hello.eye_h;
      gen->shm->server.tex_count = PALVR_TEX_COUNT;
      gen->shm->server.format = PALVR_DXGI_FORMAT_B8G8R8A8_UNORM;
      server_heartbeat(*gen);

      uint64_t remote[3] = {};
      HANDLE src_h[3] = {gen->section.get(), gen->evt_pose.get(), gen->evt_frame.get()};
      DWORD access[3] = {FILE_MAP_READ | FILE_MAP_WRITE, SYNCHRONIZE, EVENT_MODIFY_STATE};
      bool dup_ok = true;
      for (int i = 0; i < 3; ++i) {
        if (!dup_one(proc.get(), src_h[i], access[i], remote[i])) {
          dup_ok = false;
          break;
        }
      }
      if (!dup_ok) {
        reclaim_remote(proc.get(), remote, 3);
        send_reject(PALVR_REJ_BUSY, last_io_error_);
        BOOST_LOG(error) << "[VIPLE-PALVR] handshake failed stage=duplicate err="sv << last_io_error_;
        DisconnectNamedPipe(pipe_.get());
        backoff_until_ = now_qpc() + ms_to_qpc(500);
        return;
      }
      palvr_welcome_t welcome {};
      fill_hdr(welcome.hdr, PALVR_MSG_WELCOME, sizeof welcome, ++out_seq_);
      welcome.abi_version = PALVR_ABI_VERSION;
      welcome.server_pid = GetCurrentProcessId();
      welcome.generation = gen->generation;
      welcome.tick_hz = qpf();
      welcome.clock_id = PALVR_CLOCK_QPC;
      welcome.section_size = PALVR_SHM_SECTION_SIZE;
      welcome.shm_handle = remote[0];
      welcome.evt_pose_handle = remote[1];
      welcome.evt_frame_handle = remote[2];
      if (!write_msg(&welcome, sizeof welcome)) {
        reclaim_remote(proc.get(), remote, 3);
        BOOST_LOG(warning) << "[VIPLE-PALVR] handshake failed stage=welcome-write err="sv << last_io_error_;
        DisconnectNamedPipe(pipe_.get());
        backoff_until_ = now_qpc() + ms_to_qpc(1000);
        return;
      }
      // §REVIEW-1215 SV-R014：上一條連線留下、還沒被 service_tick 取走的 bye 請求在發佈新 generation 之前清掉，
      // 不然新連線的第一次 service_tick 就會被 BYE(DEVICE_LOST) 踢掉。放在 cur_ = gen 之前，才不會吃掉針對新連線的請求。
      bye_request_.store(0, std::memory_order_release);
      {
        std::lock_guard pose(pose_mu_);
        reset_pose_writer();
        std::lock_guard genlk(gen_mu_);
        cur_ = gen;
      }
      conn_ = true;
      proc_ = std::move(proc);
      peer_pid_ = pid;
      uint64_t created_u64 = 0;
      {
        FILETIME created {}, ex {}, kt {}, ut {};
        if (proc_ && GetProcessTimes(proc_.get(), &created, &ex, &kt, &ut)) {
          ULARGE_INTEGER u {};
          u.LowPart = created.dwLowDateTime;
          u.HighPart = created.dwHighDateTime;
          created_u64 = u.QuadPart;
        }
      }
      // PID 與建立時間一起發布。收場用這組對 handle，避免之後 PID 被重用。
      set_published_client(pid, created_u64);
      client_up_.store(true, std::memory_order_release);
      BOOST_LOG(info) << "[VIPLE-PALVR] handshake gen="sv << gen->generation << " pid="sv << pid << " eye="sv << hello.eye_w << "x"sv << hello.eye_h << " luid="sv << hello.adapter_luid_low << ":"sv << hello.adapter_luid_high;

      HRESULT hr = S_OK;
      com_ptr<IDXGIFactory1> factory;
      hr = CreateDXGIFactory1(__uuidof(IDXGIFactory1), factory.put_void());
      com_ptr<IDXGIFactory4> factory4;
      if (SUCCEEDED(hr)) {
        hr = factory->QueryInterface(__uuidof(IDXGIFactory4), factory4.put_void());
      }
      com_ptr<IDXGIAdapter1> adapter;
      if (SUCCEEDED(hr)) {
        LUID l {};
        l.LowPart = hello.adapter_luid_low;
        l.HighPart = hello.adapter_luid_high;
        hr = factory4->EnumAdapterByLuid(l, __uuidof(IDXGIAdapter1), adapter.put_void());
      }
      const D3D_FEATURE_LEVEL levels[] = {D3D_FEATURE_LEVEL_11_1, D3D_FEATURE_LEVEL_11_0};
      if (SUCCEEDED(hr)) {
        hr = D3D11CreateDevice(adapter.get(), D3D_DRIVER_TYPE_UNKNOWN, nullptr, 0, levels, 2, D3D11_SDK_VERSION, gen->dev.put(), nullptr, gen->ctx.put());
      }
      com_ptr<ID3D11Device5> dev5;
      if (SUCCEEDED(hr)) {
        hr = gen->dev->QueryInterface(__uuidof(ID3D11Device5), dev5.put_void());
      }
      if (SUCCEEDED(hr)) {
        hr = gen->ctx->QueryInterface(__uuidof(ID3D11DeviceContext4), gen->ctx4.put_void());
      }
      if (SUCCEEDED(hr)) {
        D3D11_TEXTURE2D_DESC d {};
        d.Width = hello.eye_w * 2;
        d.Height = hello.eye_h;
        d.MipLevels = 1;
        d.ArraySize = 1;
        d.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
        d.SampleDesc.Count = 1;
        d.Usage = D3D11_USAGE_DEFAULT;
        d.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
        d.MiscFlags = D3D11_RESOURCE_MISC_SHARED | D3D11_RESOURCE_MISC_SHARED_NTHANDLE;
        for (uint32_t i = 0; i < PALVR_TEX_COUNT && SUCCEEDED(hr); ++i) {
          hr = gen->dev->CreateTexture2D(&d, nullptr, gen->tex[i].put());
          com_ptr<IDXGIResource1> res;
          if (SUCCEEDED(hr)) {
            hr = gen->tex[i]->QueryInterface(__uuidof(IDXGIResource1), res.put_void());
          }
          if (SUCCEEDED(hr)) {
            HANDLE h = nullptr;
            hr = res->CreateSharedHandle(nullptr, DXGI_SHARED_RESOURCE_READ | DXGI_SHARED_RESOURCE_WRITE, nullptr, &h);
            if (SUCCEEDED(hr)) {
              gen->tex_nt[i].reset(h);
            }
          }
        }
      }
      if (SUCCEEDED(hr)) {
        for (com_ptr<ID3D11Fence> *pair : {&gen->shared_fence, &gen->consumed_fence}) {
          hr = dev5->CreateFence(0, D3D11_FENCE_FLAG_SHARED, __uuidof(ID3D11Fence), pair->put_void());
          if (FAILED(hr)) {
            break;
          }
          HANDLE h = nullptr;
          hr = (*pair)->CreateSharedHandle(nullptr, GENERIC_ALL, nullptr, &h);
          if (FAILED(hr)) {
            break;
          }
          (pair == &gen->shared_fence ? gen->shared_fence_nt : gen->consumed_fence_nt).reset(h);
        }
      }
      if (FAILED(hr)) {
        BOOST_LOG(error) << "[VIPLE-PALVR] textures failed hr="sv << std::format("{:#x}", static_cast<uint32_t>(hr)) << " eye="sv << hello.eye_w << "x"sv << hello.eye_h;
        send_bye(PALVR_BYE_PROTOCOL_ERROR);
        drop("textures-failed");
        return;
      }
      uint64_t tex_remote[PALVR_TEX_COUNT + 2] = {};
      HANDLE tex_src[PALVR_TEX_COUNT + 2];
      for (uint32_t i = 0; i < PALVR_TEX_COUNT; ++i) {
        tex_src[i] = gen->tex_nt[i].get();
      }
      tex_src[PALVR_TEX_COUNT] = gen->shared_fence_nt.get();
      tex_src[PALVR_TEX_COUNT + 1] = gen->consumed_fence_nt.get();
      bool tex_dup = true;
      for (size_t i = 0; i < PALVR_TEX_COUNT + 2; ++i) {
        if (!dup_one(proc_.get(), tex_src[i], 0, tex_remote[i])) {
          tex_dup = false;
          break;
        }
      }
      if (!tex_dup) {
        reclaim_remote(proc_.get(), tex_remote, PALVR_TEX_COUNT + 2);
        BOOST_LOG(error) << "[VIPLE-PALVR] textures duplicate failed err="sv << last_io_error_;
        send_bye(PALVR_BYE_PROTOCOL_ERROR);
        drop("textures-duplicate");
        return;
      }
      palvr_textures_t textures {};
      fill_hdr(textures.hdr, PALVR_MSG_TEXTURES, sizeof textures, ++out_seq_);
      textures.generation = gen->generation;
      textures.adapter_luid_low = hello.adapter_luid_low;
      textures.adapter_luid_high = hello.adapter_luid_high;
      textures.width = hello.eye_w * 2;
      textures.height = hello.eye_h;
      textures.dxgi_format = PALVR_DXGI_FORMAT_B8G8R8A8_UNORM;
      textures.tex_count = PALVR_TEX_COUNT;
      for (uint32_t i = 0; i < PALVR_TEX_COUNT; ++i) {
        textures.tex_handle[i] = tex_remote[i];
      }
      textures.shared_fence_handle = tex_remote[PALVR_TEX_COUNT];
      textures.consumed_fence_handle = tex_remote[PALVR_TEX_COUNT + 1];
      textures.shared_fence_initial = 0;
      if (!write_msg(&textures, sizeof textures)) {
        reclaim_remote(proc_.get(), tex_remote, PALVR_TEX_COUNT + 2);
        BOOST_LOG(warning) << "[VIPLE-PALVR] handshake failed stage=textures-write err="sv << last_io_error_;
        drop("textures-write");
        return;
      }
      const int64_t deadline = now_qpc() + ms_to_qpc(kReadyTimeoutMs);
      bool got = false;
      while (now_qpc() < deadline && WaitForSingleObject(ev_stop_.get(), 0) != WAIT_OBJECT_0) {
        server_heartbeat(*gen);
        DWORD n = 0;
        const auto rr = read_sync(rbuf_.data(), static_cast<DWORD>(rbuf_.size()), 100, n);
        if (rr == io_e::timeout) {
          continue;
        }
        if (rr == io_e::stopped) {
          drop("stop");
          return;
        }
        if (rr != io_e::ok || n < sizeof(palvr_msg_hdr_t)) {
          BOOST_LOG(warning) << "[VIPLE-PALVR] pipe-closed err="sv << last_io_error_;
          drop("pipe-closed");
          return;
        }
        palvr_msg_hdr_t hdr {};
        std::memcpy(&hdr, rbuf_.data(), sizeof hdr);
        if (hdr.magic != PALVR_MAGIC_PIPE || hdr.size != n) {
          send_bye(PALVR_BYE_PROTOCOL_ERROR);
          drop("bad-message");
          return;
        }
        if (hdr.type == PALVR_MSG_BYE) {
          palvr_bye_t bye {};
          if (n >= sizeof bye) {
            std::memcpy(&bye, rbuf_.data(), sizeof bye);
          }
          BOOST_LOG(info) << "[VIPLE-PALVR] client bye reason="sv << bye.reason << " before ready";
          drop("client-bye");
          return;
        }
        if (hdr.type != PALVR_MSG_READY || n != sizeof(palvr_ready_t)) {
          send_bye(PALVR_BYE_PROTOCOL_ERROR);
          drop("bad-ready");
          return;
        }
        palvr_ready_t ready {};
        std::memcpy(&ready, rbuf_.data(), sizeof ready);
        if (ready.generation != gen->generation) {
          send_bye(PALVR_BYE_PROTOCOL_ERROR);
          drop("generation");
          return;
        }
        got = true;
        break;
      }
      if (!got) {
        BOOST_LOG(warning) << "[VIPLE-PALVR] ready timeout gen="sv << gen->generation;
        send_bye(PALVR_BYE_PROTOCOL_ERROR);
        drop("ready-timeout");
        return;
      }
      gen->ready.store(true, std::memory_order_release);
      BOOST_LOG(info) << "[VIPLE-PALVR] ready gen="sv << gen->generation;
      if (auto r = issue_read(rbuf_.data(), static_cast<DWORD>(rbuf_.size())); r != io_e::ok) {
        BOOST_LOG(warning) << "[VIPLE-PALVR] pipe-closed err="sv << last_io_error_;
        drop("pipe-closed");
      }
    }

    void bridge_t::run() {
      // bridge 是單例，start()/stop() 每場串流各一次。上一輪留下的 I/O 狀態一律清掉：
      // 舊管道已關，listening_ 若還是 true，新管道就永遠不會 ConnectNamedPipe（見 run() 結尾）。
      listening_ = false;
      read_pending_ = false;
      backoff_until_ = 0;
      while (WaitForSingleObject(ev_stop_.get(), 0) != WAIT_OBJECT_0) {
        if (!pipe_) {
          if (!create_pipe()) {
            if (WaitForSingleObject(ev_stop_.get(), 30000) == WAIT_OBJECT_0) {
              break;
            }
            continue;
          }
        }
        refresh_user();
        if (!user_) {
          if (WaitForSingleObject(ev_stop_.get(), 1000) == WAIT_OBJECT_0) {
            break;
          }
          continue;
        }
        if (!conn_ && !listening_) {
          const int64_t now = now_qpc();
          if (now < backoff_until_) {
            const DWORD ms = static_cast<DWORD>(std::min<int64_t>((backoff_until_ - now) * 1000 / qpf() + 1, 1000));
            if (WaitForSingleObject(ev_stop_.get(), ms) == WAIT_OBJECT_0) {
              break;
            }
            continue;
          }
          start_listen();
        }
        HANDLE hs[2] = {ev_read_.get(), ev_stop_.get()};
        DWORD timeout = 100;
        if (client_up_.load(std::memory_order_acquire) && barcode_period() > 0 && !session_armed_.load(std::memory_order_acquire)) {
          timeout = 10;
        }
        const DWORD w = WaitForMultipleObjects(2, hs, FALSE, timeout);
        if (w == WAIT_OBJECT_0 + 1) {
          break;
        }
        if (w == WAIT_OBJECT_0) {
          if (listening_) {
            DWORD n = 0;
            if (GetOverlappedResult(pipe_.get(), &ov_read_, &n, FALSE) || GetLastError() == ERROR_PIPE_CONNECTED) {
              on_connected();
            } else {
              listening_ = false;
              DisconnectNamedPipe(pipe_.get());
              backoff_until_ = now_qpc() + ms_to_qpc(100);
            }
          } else if (conn_ && read_pending_) {
            DWORD n = 0;
            const auto r = complete_read(n);
            if (r == io_e::ok && n >= sizeof(palvr_msg_hdr_t)) {
              palvr_msg_hdr_t hdr {};
              std::memcpy(&hdr, rbuf_.data(), sizeof hdr);
              if (hdr.type == PALVR_MSG_BYE) {
                drop("client-bye");
              } else if (issue_read(rbuf_.data(), static_cast<DWORD>(rbuf_.size())) != io_e::ok) {
                BOOST_LOG(warning) << "[VIPLE-PALVR] pipe-closed err="sv << last_io_error_;
                drop("pipe-closed");
              }
            } else if (r != io_e::ok) {
              BOOST_LOG(warning) << "[VIPLE-PALVR] pipe-closed err="sv << last_io_error_;
              drop("pipe-closed");
            } else {
              // §REVIEW-1215 SV-R014：讀成功但短於標頭（含 0 bytes）。原本既不 drop 也不重新 issue_read，連線從此沒人讀；
              // 比照等 READY 階段對短訊息的處理直接斷線。
              drop("pipe-closed");
            }
          }
        }
        if (conn_) {
          service_tick();
        }
      }
      if (conn_) {
        send_bye(PALVR_BYE_SERVER_SHUTDOWN);
        drop("stop");
      }
      // 用戶端在串流場次結束前就先斷線（遊戲 device removed 後送 bye、或行程被結束）時，drop() 之後已重新
      // ConnectNamedPipe，停下來的這一刻 listening_ 是 true。以前這裡沒清，下一場 run() 建了新管道卻跳過
      // start_listen()：遊戲連得上、HELLO 寫得進去，但 server 永遠不讀，用戶端逾時關掉後實例卡在待斷線狀態，
      // 之後每次連線都是 ERROR_PIPE_BUSY（231），要重啟服務才好。
      if (listening_ && pipe_) {
        CancelIoEx(pipe_.get(), &ov_read_);
        DWORD n = 0;
        GetOverlappedResult(pipe_.get(), &ov_read_, &n, TRUE);
        DisconnectNamedPipe(pipe_.get());
      }
      listening_ = false;
      {
        std::lock_guard lk(pipe_mu_);
        pipe_.reset();
      }
    }

    void bridge_t::verify_main() {
      uint64_t last_signaled = 0;
      uint64_t signaled_gen = 0;
      while (WaitForSingleObject(ev_stop_.get(), 0) != WAIT_OBJECT_0) {
        if (barcode_period() <= 0) {
          if (WaitForSingleObject(ev_stop_.get(), 100) == WAIT_OBJECT_0) {
            break;
          }
          continue;
        }
        if (capture_consumer_.load(std::memory_order_acquire)) {
          Sleep(10);
          continue;
        }
        auto g = copy_gen();
        if (!g || !g->ready.load(std::memory_order_acquire) || !g->shared_fence || !g->evt_frame) {
          Sleep(10);
          continue;
        }
        if (g->generation != signaled_gen) {
          // 新連線的 fence 從 1 重數。沿用上一場的完成值會把新的 slot 全部當成已交還。
          last_signaled = 0;
          signaled_gen = g->generation;
        }
        // §REVIEW-1204 U033#1：與 begin_capture_consumer 成對的交接（先寫自己的旗標、再讀對方的），兩步都要 seq_cst
        verify_busy_.store(true, std::memory_order_seq_cst);
        if (capture_consumer_.load(std::memory_order_seq_cst)) {
          verify_busy_.store(false, std::memory_order_release);
          continue;
        }
        const DWORD w = WaitForSingleObject(g->evt_frame.get(), 100);
        if (capture_consumer_.load(std::memory_order_acquire) || w != WAIT_OBJECT_0) {
          verify_busy_.store(false, std::memory_order_release);
          continue;
        }
        palvr_frame_desc_t desc {};
        uint64_t skipped = 0;
        // §REVIEW-1215 R014：把等待事件時的 generation 傳給 read_latest，連線換 generation 時不要拿舊 g 操作新幀。
        const read_e rd = read_latest(desc, skipped, g->generation);
        if (rd == read_e::none || rd == read_e::torn) {
          verify_busy_.store(false, std::memory_order_release);
          continue;
        }
        if (rd == read_e::invalid) {
          if (desc.generation != g->generation) {
            verify_busy_.store(false, std::memory_order_release);
            continue;
          }
          if (desc.gpu_done_ticks != 0 && desc.fence_value > last_signaled) {
            signal_consumed(*g, desc.fence_value);
            last_signaled = desc.fence_value;
          }
          note_consume(desc.fence_value, desc.frame_seq, 0, skipped, 0, 1);
          verify_busy_.store(false, std::memory_order_release);
          continue;
        }
        uint64_t observed = 0;
        const bool reached = wait_fence(g->shared_fence.get(), desc.fence_value, static_cast<uint32_t>(std::max(20, config::vr.capture_late_max_ms)), observed);
        if (observed == UINT64_MAX || (g->dev && g->dev->GetDeviceRemovedReason() != S_OK)) {
          request_bye(PALVR_BYE_DEVICE_LOST);
          verify_busy_.store(false, std::memory_order_release);
          continue;
        }
        if (!reached) {
          if (desc.fence_value > last_signaled) {
            signal_consumed(*g, desc.fence_value);
            last_signaled = desc.fence_value;
          }
          note_consume(desc.fence_value, desc.frame_seq, 0, skipped, 1, 0);
          verify_busy_.store(false, std::memory_order_release);
          continue;
        }
        if (capture_consumer_.load(std::memory_order_acquire)) {
          // §REVIEW-1204 U033#1：read_latest 已把 cursor 推過這一幀，擷取緒不會再讀到它；不在這裡還，遊戲端的槽就卡在
          // 這一筆（三個槽都比上次 Signal 的值新時遊戲端停止送幀）。擷取緒在 begin_capture_consumer 等 busy 落下才開始，
          // 所以這個 Signal 在擷取緒送出任何 Signal 之前就已送出（Flush）。不讀條碼，盡快交出去。
          if (observed >= desc.fence_value && desc.fence_value > last_signaled) {
            signal_consumed(*g, desc.fence_value);
            last_signaled = desc.fence_value;
          }
          note_consume(desc.fence_value, desc.frame_seq, 0, skipped, 0, 0);
          verify_busy_.store(false, std::memory_order_release);
          continue;
        }
        if (desc.tex_idx < PALVR_TEX_COUNT && g->tex[desc.tex_idx]) {
          barcode_from_texture(g->dev.get(), g->ctx.get(), g->tex[desc.tex_idx].get(), desc);
        }
        if (desc.fence_value > last_signaled) {
          signal_consumed(*g, desc.fence_value);
          last_signaled = desc.fence_value;
        }
        note_consume(desc.fence_value, desc.frame_seq, 1, skipped, 0, 0);
        verify_busy_.store(false, std::memory_order_release);
      }
    }

    bool bridge_t::start() {
      std::unique_lock lk(life_mu_);
      // §REVIEW-1215 R014：前一次 stop() 還在 join 時不能重建事件與執行緒，等它完整結束再啟動。
      life_cv_.wait(lk, [this]() { return !stopping_; });
      if (started_) {
        return true;
      }
      ev_stop_.reset(CreateEventW(nullptr, TRUE, FALSE, nullptr));
      ev_read_.reset(CreateEventW(nullptr, FALSE, FALSE, nullptr));
      ev_write_.reset(CreateEventW(nullptr, FALSE, FALSE, nullptr));
      fence_evt_.reset(CreateEventW(nullptr, FALSE, FALSE, nullptr));
      if (!ev_stop_ || !ev_read_ || !ev_write_ || !fence_evt_) {
        BOOST_LOG(error) << "[VIPLE-PALVR] start failed to create events err="sv << GetLastError();
        return false;
      }
      ResetEvent(ev_stop_.get());
      thread_ = std::thread([this]() { run(); });
      verify_ = std::thread([this]() { verify_main(); });
      started_ = true;
      return true;
    }

    void bridge_t::stop() {
      std::thread bridge;
      std::thread verify;
      {
        std::unique_lock lk(life_mu_);
        life_cv_.wait(lk, [this]() { return !stopping_; });
        if (!started_) {
          return;
        }
        // §REVIEW-1215 R014：stopping_ 涵蓋整個 join 過程，避免 start() 在舊執行緒仍存活時重建事件。
        stopping_ = true;
        SetEvent(ev_stop_.get());
        {
          // §REVIEW-1215 R014：與 bridge 執行緒的 pipe_.reset() 共用 pipe_mu_，不可讀未加鎖的 handle 呼叫 CancelIoEx。
          std::lock_guard plk(pipe_mu_);
          if (pipe_) {
            CancelIoEx(pipe_.get(), nullptr);
          }
        }
        bridge = std::move(thread_);
        verify = std::move(verify_);
        started_ = false;
      }
      if (bridge.joinable()) {
        bridge.join();
      }
      if (verify.joinable()) {
        verify.join();
      }
      client_up_.store(false, std::memory_order_release);
      set_published_client(0, 0);
      {
        std::lock_guard pose(pose_mu_);
        std::lock_guard gen(gen_mu_);
        cur_.reset();
        if (!capture_consumer_.load(std::memory_order_acquire)) {
          observer_.reset();
        }
      }
      release_staging();
      ResetEvent(ev_stop_.get());
      {
        std::lock_guard lk(life_mu_);
        stopping_ = false;
      }
      life_cv_.notify_all();
      BOOST_LOG(info) << "[VIPLE-PALVR] stopped"sv;
    }

  }  // namespace

  bool start() {
    return instance().start();
  }
  void stop() {
    instance().stop();
  }
  bool pose_wanted() {
    return instance().pose_wanted();
  }
  void publish_pose(const pose_in_t &pose) {
    instance().publish_pose(pose);
  }
  void set_layout(const layout_t &layout) {
    instance().set_layout(layout);
  }
  void arm_session() {
    instance().arm_session();
  }
  void clear_session() {
    instance().clear_session();
  }
  bool session_armed() {
    return instance().session_armed();
  }
  uint32_t bump_view_toggle() {
    return instance().view_toggle_.fetch_add(1, std::memory_order_relaxed) + 1;
  }
  uint32_t client_pid() {
    return instance().client_pid();
  }
  client_process_t client_process() {
    return instance().client_process();
  }
  adapter_luid_t encoder_adapter() {
    return instance().encoder_adapter();
  }
  source_t source() {
    return instance().source();
  }
  phase_e phase() {
    return instance().phase();
  }
  read_e read_latest(palvr_frame_desc_t &out, uint64_t &skipped, uint64_t expected_generation) {
    return instance().read_latest(out, skipped, expected_generation);
  }
  bool sample_recent(uint32_t sample_id) {
    return instance().sample_recent(sample_id);
  }
  uint32_t latest_pose_sample_id() {
    return instance().latest_pose_sample_id();
  }
  uint8_t published_layout_epoch() {
    return instance().published_layout_epoch();
  }
  void note_consume(uint64_t fence, uint64_t frame_seq, uint64_t copied, uint64_t skipped, uint64_t timeouts, uint64_t invalid) {
    instance().note_consume(fence, frame_seq, copied, skipped, timeouts, invalid);
  }
  void begin_capture_consumer() {
    instance().begin_capture_consumer();
  }
  void end_capture_consumer() {
    instance().end_capture_consumer();
  }
  void request_bye(uint32_t reason) {
    instance().request_bye(reason);
  }
  void barcode_from_texture(ID3D11Device *dev, ID3D11DeviceContext *ctx, ID3D11Texture2D *src, const palvr_frame_desc_t &desc) {
    instance().barcode_from_texture(dev, ctx, src, desc);
  }
  int barcode_period() {
    return instance().barcode_period();
  }

}  // namespace vr::palvr
