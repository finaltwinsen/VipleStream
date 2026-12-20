/**
 * @file src/platform/windows/display_vr.cpp
 * @brief VipleStream 2.0 §VR（M1b S1-08、設計 §C）：display_vr_t——從 VR bridge 的 frame ring 擷取 driver 合成的 SBS 影像。
 *
 * - init()（§C.2）：探測與 live 共用，不需要 IPC。adapter 依 K22 規則選（有 session config 時用它的 LUID），
 *   幾何＝協商的打包尺寸、BGRA8、SDR。不做桌面 DDA 的 GPU 優先權區塊（改在 capture() 以 HIGH 為準，§C.7）。
 * - capture()（§C.3）：事件驅動。driver 還沒 READY／generation 換了 → 以 bridge 的 NT handle 在自己的 device 上
 *   重開 ring／fence（不 reinit，避免重建 encoder 與 IDR）；等 evtFrm → frame_reader_t 讀最新一筆（§B.8 驗證）→
 *   fence_waiter_t 在 CPU 端確認 sharedFence（§B.7；上限依週期 2～6 ms，§VR-FENCE-WAIT；不變式 8：絕不 GPU Wait
 *   對方的 fence）→ CopyResource
 *   到影像池 → Signal(影像 fence)、Signal(consumedFence)、Flush。driver 還沒 HMD_PRESENTING 時 10 fps 推黑幀。
 * - §VR-FENCE-LATE（2026-10-09；config `vr_capture_late`，2.0.30 起預設開）：第一段等待逾時後不丟這一張，繼續在 CPU 端等同一個
 *   fence 值到「等待預算」為止，晚到照樣複製；拆線改由 src/vr/vr_capture_health.h 判定（完成值 3 s 不動、或 5 s 沒有
 *   一張複製成功，而且有退避），不再用「連續逾時滿 1 s」。放棄可以連續很久（退避期最長 30 s），所以開關開著時
 *   所有不交影像的路徑都會每 100 ms 讓 captureThread 檢查一次停止（keepalive）。開關關著時走的每一條路徑與之前
 *   相同，只多量測與 log。
 * - §VR-CADENCE（2026-10-10；config `vr_capture_overload`，預設 late＝決定不變）：`vr_capture_late` 開著時，每次餵健康判定
 *   之前讀 bridge 執行緒發布的 Present 節拍摘要（一次 atomic 讀取，在交出影像之後），由 vr_capture_health.h 合併成
 *   發布給 stream.cpp 的兩個決定（LATCH、PREDICT 各自要不要取樣）。late 模式只是影子：照算、照印，不影響決定。
 * - §VR-DIRECT-KICK（2026-10-11；config `vr_direct_kick`，預設關）：開著時，每一張對到姿態的影像在交出去之後，把它的
 *   回聲年齡（Present 的時刻減掉那個姿態被發布給 driver 的時刻；10 s 行的 echoAge 是同一個數）交給 bridge 執行緒的
 *   偵測器（vr::bridge::report_echo_age()）。關著時不呼叫。
 * - log 衛生（S1-02）：不印 handle 值、完整 GUID、SID。LUID 只印 match／n/a。
 *
 * 結構比照 vr_bridge_win.cpp 的 selftest_consume()（V2 的 T2 消費者），差別在：ring／fence 開在 display 自己的
 * capture device 上、複製目的地是影像池的 capture_texture、每一幀帶 VR metadata 交給 encoder。
 */
// standard includes
#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <condition_variable>
#include <cstdio>
#include <deque>
#include <format>
#include <fstream>
#include <mutex>
#include <optional>
#include <string_view>
#include <thread>
#include <vector>

// platform includes
#include <d3d11_4.h>
#include <dxgi1_6.h>

// local includes
#include "display.h"
#include "display_vram.h"
#include "misc.h"
#include "src/config.h"
#include "src/logging.h"
#include "src/platform/windows/vr_mv_bridge_win.h"
#include "src/vr/vr_adapter_rank.h"
#include "src/vr/vr_bridge.h"
#include "src/vr/vr_capture_health.h"
#include "src/vr/vr_capture_publish.h"
#include "src/vr/vr_compat_health.h"
#include "src/vr/vr_compat_host.h"
#include "src/vr/vr_game_mv_job.h"
#include "src/vr/vr_ipc_abi.h"
#include "src/vr/vr_mv_codec.h"
#include "src/vr/vr_mv_pair.h"
#include "src/vr/vr_netbench.h"
#include "src/vr/vr_session.h"
#include "utf_utils.h"
#include "vr_clip_source.h"

namespace platf::dxgi {
  using namespace std::literals;

  namespace {
    constexpr auto k_black_interval = 100ms;  ///< §C.3：HMD_PRESENTING 之前的黑幀節拍（10 fps）
    constexpr uint32_t k_fence_wait_min_ms = 2;  ///< §B.7：CPU 端確認 sharedFence 的上限（原本固定 2 ms）
    constexpr uint32_t k_fence_wait_max_ms = 6;

    /// §VR-FENCE-WAIT（2026-10-04，Frame 實測）：遊戲吃滿 GPU 時 driver 的合成排在遊戲後面，常超過 2 ms
    /// （10 s 內 fenceTimeout 94～274 次，擷取只剩 922～1054／1200 幀）。丟一幀要多等一整個週期才有下一張，
    /// 只要不拖到下一幀就繼續等：上限＝週期的 70%，夾在 2～6 ms（120 Hz 約 5 ms）。
    uint32_t fence_wait_ms(int fps) {
      if (fps <= 0) {
        return k_fence_wait_min_ms;
      }
      return std::clamp<uint32_t>(static_cast<uint32_t>(700 / fps), k_fence_wait_min_ms, k_fence_wait_max_ms);
    }
    constexpr size_t k_stats_samples_max = 200000;  ///< selftest 用的累計樣本上限（60 s × 90 Hz 綽綽有餘）

    /// §VR-FENCE-LATE：第一段等待逾時後繼續等同一個 fence 值時，每次最多等多久就醒來一次（看 generation 還在不在）
    constexpr uint32_t k_late_slice_ms = 2;

    /// §VR-FENCE-LATE：沒有影像可交的路徑上，最多隔多久讓 captureThread 檢查一次停止／新 ctx（同黑幀的節拍）
    constexpr int64_t k_keepalive_ms = 100;

    /// §VR-FENCE-LATE：退避狀態在行程層級的備份。health_t 是 display_vr_t 的成員，活得過 generation 更換；但
    /// captureThread 在 capture_e::reinit 時會銷毀並重建 display（video.cpp），新的 session 也是新的 display。
    /// capture() 進來時從這裡載入、離開時存回，退避的階梯才不會因為重建而歸零。
    /// 備份只是為了跨過重建（以及使用者馬上重連的下一場）：存下來超過 k_backoff_keep_ms 沒有人接手就不還原，
    /// 隔了很久的下一場從第一級開始，不會一拆就是 30 s 的退避。
    /// 正常同一時間只有一個 capture() 在跑；selftest 另外開一個時，以後離開的那一個存的為準。
    constexpr int64_t k_backoff_keep_ms = 60'000;

    struct backoff_save_t {
      vr::capture::backoff_t backoff;
      int64_t saved_qpc = 0;  ///< 存下來的時刻；0＝沒有存過
    };

    std::mutex g_backoff_mtx;
    backoff_save_t g_backoff;

    double qpc_to_ms(int64_t d) {
      const int64_t f = platf::qpc_frequency();
      return f > 0 ? (double) d * 1000.0 / (double) f : 0.0;
    }

    int64_t ms_to_qpc(int64_t ms) {
      return platf::qpc_frequency() * ms / 1000;
    }

    void percentiles(std::vector<double> v, double &p50, double &p95) {
      if (v.empty()) {
        p50 = p95 = 0;
        return;
      }
      std::sort(v.begin(), v.end());
      const auto at = [&](double q) {
        return v[std::min(v.size() - 1, (size_t) (q * (double) (v.size() - 1) + 0.5))];
      };
      p50 = at(0.5);
      p95 = at(0.95);
    }

    bool luid_eq(const LUID &a, const vr::bridge::luid_t &b) {
      return a.LowPart == b.low && a.HighPart == b.high;
    }

    uint64_t luid_to_u64(const LUID &l) {
      return (static_cast<uint64_t>(static_cast<uint32_t>(l.HighPart)) << 32) | static_cast<uint64_t>(l.LowPart);
    }

    struct last_vr_adapter_t {
      std::mutex mtx;
      bool store_checked = false;
      std::optional<vr::adapter_rank::remembered_t> rem;
    };

    last_vr_adapter_t g_last_vr_adapter;

    /// §VR-ADAPTER-RANK：只在實際成功複製出第一張 VR 畫面時記錄，避免剛醒來或探測誤挑污染紀錄
    void remember_last_vr_adapter(const DXGI_ADAPTER_DESC &desc) {
      std::lock_guard lk {g_last_vr_adapter.mtx};
      g_last_vr_adapter.store_checked = true;
      g_last_vr_adapter.rem = vr::adapter_rank::remembered_t {
        {desc.VendorId, desc.DeviceId, desc.SubSysId, desc.Revision},
        luid_to_u64(desc.AdapterLuid),
      };
    }

    std::optional<vr::adapter_rank::remembered_t> load_or_get_last_vr_adapter() {
      {
        std::lock_guard lk {g_last_vr_adapter.mtx};
        if (g_last_vr_adapter.rem.has_value() || g_last_vr_adapter.store_checked) {
          return g_last_vr_adapter.rem;
        }
      }
      // 跨重開機複用既有 vr_probe_cache.txt 的硬體身分（不含 LUID／PCI）；鎖外讀檔避免阻塞
      std::optional<vr::adapter_rank::hw_id_t> hw;
      std::error_code ec;
      const auto path = platf::appdata() / "vr_probe_cache.txt";
      constexpr uintmax_t k_max_probe_store_bytes = 1024u * 1024u;
      const auto sz = std::filesystem::file_size(path, ec);
      if (!ec && sz > 0 && sz <= k_max_probe_store_bytes) {
        std::ifstream in(path, std::ios::binary);
        if (in) {
          std::string buf(static_cast<size_t>(sz), '\0');
          in.read(buf.data(), static_cast<std::streamsize>(buf.size()));
          const auto n = in.gcount();
          if (n > 0) {
            buf.resize(static_cast<size_t>(n));
            hw = vr::adapter_rank::extract_last_adapter_from_probe_store(buf);
          }
        }
      }
      std::lock_guard lk {g_last_vr_adapter.mtx};
      g_last_vr_adapter.store_checked = true;
      if (!g_last_vr_adapter.rem.has_value() && hw.has_value()) {
        g_last_vr_adapter.rem = vr::adapter_rank::remembered_t {*hw, std::nullopt};
      }
      return g_last_vr_adapter.rem;
    }

    struct auto_pick_log_t {
      std::mutex mtx;
      bool valid = false;
      uint64_t luid = 0;
      std::string_view reason;
      size_t count = 0;
    };

    auto_pick_log_t g_auto_pick_log;

    /**
     * @brief 查 KMTQAITYPE_ADAPTERTYPE（15）的 D3DKMT_ADAPTERTYPE 位元（完整位元說明見 src/vr/vr_adapter_rank.h）。
     * @details bit0 RenderSupported、bit4 HybridDiscrete、bit5 HybridIntegrated、bit6 IndirectDisplayDevice。
     *          IddCx 虛擬顯示卡（例：MTT VDD）在 DXGI 會以「渲染 GPU 的名稱」出現成第二張 adapter，
     *          也建得出 device，只能靠這個位元分辨。
     * @return 查詢失敗回 std::nullopt（呼叫端視為「不排除」）。
     */
    std::optional<UINT> kmt_adapter_type(const LUID &luid) {
      HMODULE gdi32 = GetModuleHandleA("GDI32");
      if (!gdi32) {
        return std::nullopt;
      }
      auto open_adapter = (display_base_t::PD3DKMTOpenAdapterFromLuid) GetProcAddress(gdi32, "D3DKMTOpenAdapterFromLuid");
      auto query_info = (display_base_t::PD3DKMTQueryAdapterInfo) GetProcAddress(gdi32, "D3DKMTQueryAdapterInfo");
      auto close_adapter = (display_base_t::PD3DKMTCloseAdapter) GetProcAddress(gdi32, "D3DKMTCloseAdapter");
      if (!open_adapter || !query_info || !close_adapter) {
        return std::nullopt;
      }
      display_base_t::D3DKMT_OPENADAPTERFROMLUID oa = {luid};
      if (FAILED(open_adapter(&oa))) {
        return std::nullopt;
      }
      UINT type = 0;
      display_base_t::D3DKMT_QUERYADAPTERINFO qi = {};
      qi.hAdapter = oa.hAdapter;
      qi.Type = 15;  // KMTQAITYPE_ADAPTERTYPE
      qi.pPrivateDriverData = &type;
      qi.PrivateDriverDataSize = sizeof(type);
      const bool ok = SUCCEEDED(query_info(&qi));
      display_base_t::D3DKMT_CLOSEADAPTER ca = {oa.hAdapter};
      close_adapter(&ca);
      if (!ok) {
        return std::nullopt;
      }
      return type;
    }

    /**
     * @brief §VR-ADAPTER-RANK（K22）：候選＝非 SOFTWARE、VendorId ≠ 0x1414、非 IddCx、能建 FL 11_0 device 的 adapter；
     *        `adapter_name` 有設時只留符合的。多張候選依 vr_adapter_rank.h 自動挑出一張，不再因多卡停用 PCVR。
     */
    adapter_t pick_vr_adapter(std::string &why) {
      factory1_t factory;
      if (FAILED(CreateDXGIFactory1(IID_IDXGIFactory1, (void **) &factory))) {
        why = "CreateDXGIFactory1 failed";
        return nullptr;
      }
      const auto adapter_name = utf_utils::from_utf8(config::video.adapter_name);
      struct cand_t {
        adapter_t adapter;
        DXGI_ADAPTER_DESC1 desc {};
        std::optional<UINT> kmt;
      };
      std::vector<cand_t> candidates;
      int skipped_indirect = 0;
      adapter_t::pointer adapter_p {};
      for (UINT i = 0; SUCCEEDED(factory->EnumAdapters1(i, &adapter_p)) && adapter_p; ++i) {
        adapter_t a {adapter_p};
        DXGI_ADAPTER_DESC1 desc {};
        if (FAILED(a->GetDesc1(&desc))) {
          continue;
        }
        if ((desc.Flags & DXGI_ADAPTER_FLAG_SOFTWARE) || desc.VendorId == 0x1414) {
          continue;
        }
        if (!adapter_name.empty() && desc.Description != adapter_name) {
          continue;
        }
        // IddCx 虛擬顯示卡：DXGI 描述與 VRAM 跟實體 GPU 一模一樣，只有 KMT adapter type 看得出來
        const auto kmt = kmt_adapter_type(desc.AdapterLuid);
        if (kmt && ((*kmt & vr::adapter_rank::k_kmt_indirect_display) || !(*kmt & vr::adapter_rank::k_kmt_render_supported))) {
          ++skipped_indirect;
          continue;
        }
        const D3D_FEATURE_LEVEL levels[] {D3D_FEATURE_LEVEL_11_1, D3D_FEATURE_LEVEL_11_0};
        ID3D11Device *probe_dev = nullptr;
        const HRESULT hr = D3D11CreateDevice(a.get(), D3D_DRIVER_TYPE_UNKNOWN, nullptr, 0, levels, 2, D3D11_SDK_VERSION, &probe_dev, nullptr, nullptr);
        if (FAILED(hr) || !probe_dev) {
          continue;  // IddCx 虛擬顯示卡（例：MTT VDD）建不出 device，不會是候選
        }
        probe_dev->Release();
        candidates.push_back({std::move(a), desc, kmt});
      }
      if (candidates.empty()) {
        why = adapter_name.empty() ?
                std::format("no hardware adapter can create a feature level 11_0 device (skippedIndirect={})", skipped_indirect) :
                std::format("no hardware adapter matched adapter_name '{}' (skippedIndirect={})", config::video.adapter_name, skipped_indirect);
        return nullptr;
      }
      if (candidates.size() == 1) {
        return std::move(candidates.front().adapter);
      }

      const auto rem = load_or_get_last_vr_adapter();
      std::vector<vr::adapter_rank::identity_t> ids;
      ids.reserve(candidates.size());
      for (const auto &c : candidates) {
        ids.push_back({
          {c.desc.VendorId, c.desc.DeviceId, c.desc.SubSysId, c.desc.Revision},
          luid_to_u64(c.desc.AdapterLuid),
        });
      }
      const std::vector<bool> last_used = rem ? vr::adapter_rank::match_last_used(ids, *rem) : std::vector<bool>(candidates.size(), false);

      std::vector<vr::adapter_rank::candidate_t> rank_cands;
      rank_cands.reserve(candidates.size());
      for (size_t i = 0; i < candidates.size(); ++i) {
        IDXGIOutput *out = nullptr;
        const bool has_output = SUCCEEDED(candidates[i].adapter->EnumOutputs(0, &out)) && out;
        if (out) {
          out->Release();
        }
        rank_cands.push_back({
          candidates[i].desc.VendorId,
          candidates[i].desc.DedicatedVideoMemory,
          candidates[i].kmt,
          has_output,
          last_used[i],
        });
      }

      const auto picked = vr::adapter_rank::pick(rank_cands);
      if (!picked) {
        why = "adapter ranking returned no candidate";
        return nullptr;
      }
      auto &chosen = candidates[picked->index];
      const uint64_t picked_luid = luid_to_u64(chosen.desc.AdapterLuid);
      bool should_log = false;
      {
        std::lock_guard lk {g_auto_pick_log.mtx};
        // 同一個選卡結果不重複印（避免例行探測或輸出短暫重排洗版）
        if (!g_auto_pick_log.valid || g_auto_pick_log.luid != picked_luid ||
            g_auto_pick_log.reason != picked->reason || g_auto_pick_log.count != candidates.size()) {
          g_auto_pick_log.valid = true;
          g_auto_pick_log.luid = picked_luid;
          g_auto_pick_log.reason = picked->reason;
          g_auto_pick_log.count = candidates.size();
          should_log = true;
        }
      }
      if (should_log) {
        BOOST_LOG(info) << "[VIPLE-VR-CAP] adapter auto-pick: "sv << utf_utils::to_utf8(chosen.desc.Description)
                        << " ("sv << picked->reason << ") of "sv << candidates.size();
      }
      return std::move(chosen.adapter);
    }

    /// §C.7：HAGS 狀態（與 display_base_t::init() 的判斷相同）
    bool hags_enabled(const LUID &luid) {
      HMODULE gdi32 = GetModuleHandleA("GDI32");
      if (!gdi32) {
        return false;
      }
      auto open_adapter = (display_base_t::PD3DKMTOpenAdapterFromLuid) GetProcAddress(gdi32, "D3DKMTOpenAdapterFromLuid");
      auto query_info = (display_base_t::PD3DKMTQueryAdapterInfo) GetProcAddress(gdi32, "D3DKMTQueryAdapterInfo");
      auto close_adapter = (display_base_t::PD3DKMTCloseAdapter) GetProcAddress(gdi32, "D3DKMTCloseAdapter");
      if (!open_adapter || !query_info || !close_adapter) {
        return false;
      }
      display_base_t::D3DKMT_OPENADAPTERFROMLUID oa = {luid};
      if (FAILED(open_adapter(&oa))) {
        return false;
      }
      display_base_t::D3DKMT_WDDM_2_7_CAPS caps = {};
      display_base_t::D3DKMT_QUERYADAPTERINFO qi = {};
      qi.hAdapter = oa.hAdapter;
      qi.Type = 70;  // KMTQAITYPE_WDDM_2_7_CAPS
      qi.pPrivateDriverData = &caps;
      qi.PrivateDriverDataSize = sizeof(caps);
      const bool enabled = SUCCEEDED(query_info(&qi)) && caps.HwSchEnabled;
      display_base_t::D3DKMT_CLOSEADAPTER ca = {oa.hAdapter};
      close_adapter(&ca);
      return enabled;
    }

    /**
     * @brief §C.7：擷取期間把行程的 GPU 排程優先權設成 HIGH（vrcompositor 與遊戲在同一張卡，REALTIME 會搶走遊戲的 GPU）；
     *        結束時還原成「依設定該有的值」（HAGS＋NVIDIA＋!nv_realtime_hags → HIGH，其他 REALTIME；同 display_base.cpp）。
     *
     * §VR-GPU-PRIO（2026-10-11）：vr_gpu_priority = realtime 時擷取期間不降，用「依設定該有的值」。量到的依據（重負載、
     * 同一場由外部來回切）：HIGH 時進 NVENC 的兩個呼叫平均多等約 4.4 ms、Present→第一個封包 p50 16.8 ms；REALTIME 時
     * 回到輕負載的水準（9.5 ms），遊戲的 presentToFence 只多 0.2 ms、出幀數不變。HIGH 和遊戲在同一個排程層級，
     * 不會搶佔；合成器與 vrserver 本來就是 REALTIME。
     * §PERF-1113（註解更正）：vr_gpu_priority 的預設值現在是 realtime（config.h），擷取期間預設不降；
     * 設成 high 才是第一段描述的舊行為。
     */
    class gpu_priority_guard {
    public:
      gpu_priority_guard(const LUID &luid, UINT vendor) {
        HMODULE gdi32 = GetModuleHandleA("GDI32");
        set_ = gdi32 ? (display_base_t::PD3DKMTSetProcessSchedulingPriorityClass) GetProcAddress(gdi32, "D3DKMTSetProcessSchedulingPriorityClass") : nullptr;
        if (!set_) {
          return;
        }
        restore_ = (vendor == 0x10DE && hags_enabled(luid) && !config::video.nv_realtime_hags) ? display_base_t::D3DKMT_SCHEDULINGPRIORITYCLASS_HIGH : display_base_t::D3DKMT_SCHEDULINGPRIORITYCLASS_REALTIME;
        const bool want_realtime = config::vr.gpu_priority == config::vr_t::gpu_priority_e::realtime;
        const auto during = want_realtime ? restore_ : display_base_t::D3DKMT_SCHEDULINGPRIORITYCLASS_HIGH;
        const bool ok = SUCCEEDED(set_(GetCurrentProcess(), during));
        BOOST_LOG(info) << "[VIPLE-VR-CAP] gpu-priority="sv << (during == display_base_t::D3DKMT_SCHEDULINGPRIORITYCLASS_HIGH ? "high"sv : "realtime"sv)
                        << " (was "sv << (restore_ == display_base_t::D3DKMT_SCHEDULINGPRIORITYCLASS_HIGH ? "high"sv : "realtime"sv) << ')'
                        << (want_realtime ? " vr_gpu_priority=realtime"sv : ""sv) << (ok ? ""sv : " set-failed"sv);
      }

      ~gpu_priority_guard() {
        if (set_) {
          set_(GetCurrentProcess(), restore_);
        }
      }

      gpu_priority_guard(const gpu_priority_guard &) = delete;
      gpu_priority_guard &operator=(const gpu_priority_guard &) = delete;

    private:
      display_base_t::PD3DKMTSetProcessSchedulingPriorityClass set_ = nullptr;
      display_base_t::D3DKMT_SCHEDULINGPRIORITYCLASS restore_ = display_base_t::D3DKMT_SCHEDULINGPRIORITYCLASS_REALTIME;
    };
  }  // namespace

  /// 本 generation 的 ring／fence（開在 display 的 capture device 上）與讀取器
  struct display_vr_t::consumer_state_t {
    std::shared_ptr<vr::bridge::frame_source_t> src;
    std::optional<vr::bridge::frame_reader_t> reader;
    std::optional<vr::bridge::fence_waiter_t> waiter;
    texture2d_t tex[VRIPC_TEX_COUNT];
    fence_t shared_fence;
    fence_t consumed_fence;
    uint64_t last_consumed = 0;
    int64_t fence_timeout_since = 0;
    bool first_timeout_logged = false;  ///< §VR-FENCE-LATE：這個 generation 的第一次 fence 逾時已經印過
    bool deferred_logged = false;  ///< §VR-FENCE-LATE：這個 generation 的「判定成立但還在退避期」已經印過
  };

  // §VR-RAWDUMP（dev，config vr_dev_rawdump = <開始秒>:<張數>）：第一張影像之後先配好 staging 貼圖（在 signal_consumed 之後配，
  // 不拖住 driver），到 <開始秒> 起每張在 GPU 複製一份（signal_consumed 之前，讀到的一定是這一張）；抓滿才 Map 讀回，寫成一個
  // 原始 BGRA 檔（每張 width×height×4，逐列無間隔）。一個行程只傾印一次（擷取重建時不再抓）。
  struct display_vr_t::rawdump_t {
    int start_sec = 0;
    int frames = 0;
    int64_t first_qpc = 0;
    int next = 0;
    bool full = false;
    bool done = false;
    uint64_t first_frame_id = 0;
    uint64_t last_frame_id = 0;
    std::vector<texture2d_t> staging;
  };

  namespace {
    std::atomic<bool> g_rawdump_written {false};
    std::atomic<bool> g_mvdump_written {false};
  }  // namespace

  /// §VR-GAME-MV（M-MV1）：10 秒統計視窗（只在擷取執行緒寫入與重置）
  struct display_vr_t::mv_window_stats_t {
    uint64_t total = 0;
    uint64_t hits = 0;
    uint64_t miss_no_data = 0;
    uint64_t miss_too_old = 0;
    uint64_t miss_too_new = 0;
    uint64_t miss_eye_incomplete = 0;
    uint64_t miss_already_used = 0;
    uint64_t miss_torn = 0;
    uint64_t miss_enc_busy = 0;
    uint64_t miss_pending = 0;
    double gain_sum = 0.0;
    uint64_t k_step_counts[4] {};
    std::vector<double> wait_us;
    std::vector<double> copy_compress_us;
    std::vector<double> compressed_bytes;

    void reserve() {
      constexpr size_t k_cap = 2048;
      wait_us.reserve(k_cap);
      copy_compress_us.reserve(k_cap);
      compressed_bytes.reserve(k_cap);
    }

    void reset() {
      total = 0;
      hits = 0;
      miss_no_data = 0;
      miss_too_old = 0;
      miss_too_new = 0;
      miss_eye_incomplete = 0;
      miss_already_used = 0;
      miss_torn = 0;
      miss_enc_busy = 0;
      miss_pending = 0;
      gain_sum = 0.0;
      std::fill(std::begin(k_step_counts), std::end(k_step_counts), 0);
      wait_us.clear();
      copy_compress_us.clear();
      compressed_bytes.clear();
    }
  };

  /// §VR-GAME-MV（M-MV1）：vr_dev_mvdump = <開始秒>:<幀數>，於背景執行緒解碼並寫出 mvpair_<driverFrameId>.{json,bin}
  struct display_vr_t::mvdump_t {
    struct item_t {
      uint64_t driver_frame_id = 0;
      int64_t present_qpc = 0;
      uint64_t mv_frame_id = 0;
      int64_t game_present_qpc = 0;
      double delta_us = 0.0;
      uint8_t k_step = 0;
      uint16_t grid_w = 0;
      uint16_t grid_h = 0;
      uint8_t flags = 0;
      uint32_t desc_flags = 0;
      std::shared_ptr<::video::vr_game_mv_job_t> job;  // 背景壓縮完才寫檔（worker 先 wait_ready）
    };

    int start_sec = 0;
    int frames = 0;
    int64_t first_qpc = 0;
    int queued = 0;
    bool done = false;

    std::mutex mtx;
    std::condition_variable cv;
    std::deque<item_t> queue;
    bool stop_worker = false;
    std::thread worker;

    mvdump_t(int s, int f):
        start_sec(s),
        frames(f) {
      worker = std::thread([this]() {
        worker_main();
      });
    }

    ~mvdump_t() {
      {
        std::lock_guard lk(mtx);
        stop_worker = true;
      }
      cv.notify_all();
      if (worker.joinable()) {
        worker.join();
      }
    }

    void on_frame_seen(int64_t now_qpc) noexcept {
      if (first_qpc == 0) {
        first_qpc = now_qpc;
        BOOST_LOG(info) << "[VIPLE-VR-MV] mvdump armed: "sv << frames << " matched frames from "sv << start_sec
                        << " s after the first frame"sv;
      }
    }

    void enqueue_if_active(int64_t now_qpc, item_t &&item) {
      if (done || first_qpc == 0) {
        return;
      }
      if (qpc_to_ms(now_qpc - first_qpc) < start_sec * 1000.0) {
        return;
      }
      {
        std::lock_guard lk(mtx);
        if (queued >= frames) {
          done = true;
          return;
        }
        queue.push_back(std::move(item));
        if (++queued >= frames) {
          done = true;
          g_mvdump_written.store(true, std::memory_order_release);
        }
      }
      cv.notify_one();
    }

    void worker_main() {
      platf::set_thread_name("vr_mvdump");
      const auto dir = platf::appdata();
      int written = 0;
      for (;;) {
        item_t item;
        {
          std::unique_lock lk(mtx);
          cv.wait(lk, [this]() {
            return stop_worker || !queue.empty();
          });
          if (queue.empty()) {
            break;
          }
          item = std::move(queue.front());
          queue.pop_front();
        }
        if (!item.job || !item.job->wait_ready(std::chrono::milliseconds(200)) || item.job->compressed.empty()) {
          BOOST_LOG(warning) << "[VIPLE-VR-MV] mvdump: encode not ready for driver_frame_id="sv << item.driver_frame_id;
          continue;
        }
        const auto &compressed = item.job->compressed;
        vr::mv_codec::decoded_planes_t dec {};
        if (!vr::mv_codec::decode(compressed.data(), compressed.size(), dec)) {
          BOOST_LOG(warning) << "[VIPLE-VR-MV] mvdump decode failed for driver_frame_id="sv << item.driver_frame_id;
          continue;
        }
        const auto json_path = dir / std::format("mvpair_{}.json", item.driver_frame_id);
        const auto bin_path = dir / std::format("mvpair_{}.bin", item.driver_frame_id);
        {
          std::ofstream jout(json_path, std::ios::binary | std::ios::trunc);
          if (jout) {
            const std::string jtxt = std::format(
              "{{\n"
              "  \"driver_frame_id\": {},\n"
              "  \"present_qpc\": {},\n"
              "  \"mv_frame_id\": {},\n"
              "  \"game_present_qpc\": {},\n"
              "  \"delta_us\": {:.3f},\n"
              "  \"k_step\": {},\n"
              "  \"grid_w\": {},\n"
              "  \"grid_h\": {},\n"
              "  \"flags\": {},\n"
              "  \"desc_flags\": {},\n"
              "  \"compressed_bytes\": {}\n"
              "}}\n",
              item.driver_frame_id,
              item.present_qpc,
              item.mv_frame_id,
              item.game_present_qpc,
              item.delta_us,
              static_cast<unsigned>(item.k_step),
              item.grid_w,
              item.grid_h,
              static_cast<unsigned>(item.flags),
              item.desc_flags,
              compressed.size()
            );
            jout.write(jtxt.data(), static_cast<std::streamsize>(jtxt.size()));
          }
        }
        {
          std::ofstream bout(bin_path, std::ios::binary | std::ios::trunc);
          if (bout) {
            if (!dec.vx.empty()) {
              bout.write(reinterpret_cast<const char *>(dec.vx.data()), static_cast<std::streamsize>(dec.vx.size() * sizeof(int16_t)));
            }
            if (!dec.vy.empty()) {
              bout.write(reinterpret_cast<const char *>(dec.vy.data()), static_cast<std::streamsize>(dec.vy.size() * sizeof(int16_t)));
            }
            if (!dec.depth.empty()) {
              bout.write(reinterpret_cast<const char *>(dec.depth.data()), static_cast<std::streamsize>(dec.depth.size() * sizeof(uint8_t)));
            }
          }
        }
        ++written;
        if (written == frames) {
          BOOST_LOG(info) << "[VIPLE-VR-MV] mvdump wrote "sv << written << " matched frames to "sv << dir.string();
        }
      }
    }
  };

  /// §VR-GAME-MV（M-MV1）：MV 量化＋Planar＋LZ4 的背景執行緒。擷取執行緒只複製 payload 再 submit（不等它）：
  /// 360×180 在 host 上量化＋壓縮約 0.4 ms（變化大的畫面約 1.1 ms），放在擷取執行緒會直接加在延遲上。
  /// 佇列上限 4：落後時新的那筆不帶 MV（統計 encBusy），不會累積延遲。
  struct display_vr_t::mv_encoder_t {
    struct task_t {
      std::shared_ptr<::video::vr_game_mv_job_t> job;
      vrmv_desc_t desc {};
      std::vector<uint8_t> payload;
      float gain = 1.0f;
    };

    std::mutex mtx;
    std::condition_variable cv;
    std::deque<task_t> queue;
    std::vector<std::vector<uint8_t>> pool;  // payload 緩衝重複使用（每個 VRMV_SLOT_PAYLOAD_BYTES）
    bool stop = false;
    std::vector<uint8_t> planar_scratch;  // 只有 worker 用

    // 統計（worker 寫、擷取執行緒每 10 秒取走；都在 mtx 內）
    std::vector<double> encode_us;
    std::vector<double> compressed_bytes;
    uint64_t failed = 0;

    std::thread worker;  // 最後一個成員：建構時其他成員都已初始化

    mv_encoder_t() {
      worker = std::thread([this]() {
        worker_main();
      });
    }

    ~mv_encoder_t() {
      {
        std::lock_guard lk(mtx);
        stop = true;
      }
      cv.notify_all();
      if (worker.joinable()) {
        worker.join();
      }
    }

    std::vector<uint8_t> take_buffer() {
      {
        std::lock_guard lk(mtx);
        if (!pool.empty()) {
          auto b = std::move(pool.back());
          pool.pop_back();
          return b;
        }
      }
      return std::vector<uint8_t>(VRMV_SLOT_PAYLOAD_BYTES);
    }

    void give_back_locked(std::vector<uint8_t> &&b) {
      if (b.size() == VRMV_SLOT_PAYLOAD_BYTES && pool.size() < 6) {
        pool.push_back(std::move(b));
      }
    }

    void give_back(std::vector<uint8_t> &&b) {
      std::lock_guard lk(mtx);
      give_back_locked(std::move(b));
    }

    bool submit(const std::shared_ptr<::video::vr_game_mv_job_t> &job, const vrmv_desc_t &desc, std::vector<uint8_t> &&payload, float gain) {
      {
        std::lock_guard lk(mtx);
        if (queue.size() >= 4) {
          give_back_locked(std::move(payload));
          return false;
        }
        queue.push_back(task_t {job, desc, std::move(payload), gain});
      }
      cv.notify_one();
      return true;
    }

    void take_stats(std::vector<double> &enc_us, std::vector<double> &bytes, uint64_t &fail) {
      std::lock_guard lk(mtx);
      enc_us.swap(encode_us);
      bytes.swap(compressed_bytes);
      encode_us.clear();
      compressed_bytes.clear();
      fail = failed;
      failed = 0;
    }

    void worker_main() {
      platf::set_thread_name("vr_mvenc");
      const int64_t freq = platf::qpc_frequency();
      for (;;) {
        task_t t;
        {
          std::unique_lock lk(mtx);
          cv.wait(lk, [this]() {
            return stop || !queue.empty();
          });
          if (stop) {
            break;  // 沒做完的 job 留在 pending：送出端 wait_ready 逾時就當沒有 MV
          }
          t = std::move(queue.front());
          queue.pop_front();
        }
        const int64_t t0 = platf::qpc_counter();
        const bool ok = vr::mv_codec::encode_rgba16f(t.desc, t.payload.data(), t.desc.payload_bytes, t.job->compressed, &planar_scratch, t.gain);
        const double us = freq > 0 ? static_cast<double>(platf::qpc_counter() - t0) * 1e6 / static_cast<double>(freq) : 0.0;
        t.job->encode_us = us;
        if (!ok) {
          t.job->compressed.clear();
        }
        t.job->state.store(ok ? ::video::vr_game_mv_job_t::ready : ::video::vr_game_mv_job_t::failed, std::memory_order_release);
        {
          std::lock_guard lk(mtx);
          if (ok) {
            if (encode_us.size() < 4096) {
              encode_us.push_back(us);
              compressed_bytes.push_back(static_cast<double>(t.job->compressed.size()));
            }
          } else {
            ++failed;
          }
          give_back_locked(std::move(t.payload));
        }
      }
    }
  };

  void display_vr_t::rawdump_copy(ID3D11Texture2D *src, uint64_t frame_id) {
    auto &r = *rawdump_;
    if (r.done || r.full) {
      return;
    }
    const int64_t now = platf::qpc_counter();
    if (r.first_qpc == 0) {
      r.first_qpc = now;
      return;
    }
    if (r.staging.empty() || qpc_to_ms(now - r.first_qpc) < r.start_sec * 1000.0) {
      return;
    }
    if (r.next == 0) {
      r.first_frame_id = frame_id;
    }
    r.last_frame_id = frame_id;
    device_ctx->CopyResource(r.staging[r.next].get(), src);
    if (++r.next == r.frames) {
      r.full = true;
    }
  }

  void display_vr_t::rawdump_after_frame(ID3D11Texture2D *src) {
    auto &r = *rawdump_;
    if (r.done || r.first_qpc == 0) {
      return;
    }
    if (r.staging.empty()) {
      D3D11_TEXTURE2D_DESC desc {};
      src->GetDesc(&desc);
      desc.MipLevels = 1;
      desc.ArraySize = 1;
      desc.SampleDesc = {1, 0};
      desc.Usage = D3D11_USAGE_STAGING;
      desc.BindFlags = 0;
      desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
      desc.MiscFlags = 0;
      r.staging.resize(r.frames);
      for (auto &t : r.staging) {
        if (FAILED(device->CreateTexture2D(&desc, nullptr, &t))) {
          BOOST_LOG(error) << "[VIPLE-VR-RAWDUMP] CreateTexture2D(staging) failed; dump disabled"sv;
          r.staging.clear();
          r.done = true;
          return;
        }
      }
      BOOST_LOG(info) << "[VIPLE-VR-RAWDUMP] armed: "sv << r.frames << " frames "sv << desc.Width << 'x' << desc.Height
                      << " BGRA from "sv << r.start_sec << " s after the first frame"sv;
      return;
    }
    if (!r.full) {
      return;
    }
    r.done = true;
    g_rawdump_written = true;
    D3D11_TEXTURE2D_DESC desc {};
    r.staging[0]->GetDesc(&desc);
    const auto path = platf::appdata() / std::format("rawdump_{}x{}_{}f.bgra", desc.Width, desc.Height, r.frames);
    const int64_t t0 = platf::qpc_counter();
    std::ofstream out(path, std::ios::binary | std::ios::trunc);
    const size_t row = (size_t) desc.Width * 4;
    bool ok = (bool) out;
    for (int i = 0; i < r.frames && ok; ++i) {
      D3D11_MAPPED_SUBRESOURCE m {};
      if (FAILED(device_ctx->Map(r.staging[i].get(), 0, D3D11_MAP_READ, 0, &m))) {
        ok = false;
        break;
      }
      const auto *p = static_cast<const char *>(m.pData);
      for (UINT y = 0; y < desc.Height && ok; ++y) {
        out.write(p + (size_t) y * m.RowPitch, (std::streamsize) row);
        ok = (bool) out;
      }
      device_ctx->Unmap(r.staging[i].get(), 0);
    }
    out.close();
    r.staging.clear();
    const bool contiguous = r.last_frame_id - r.first_frame_id + 1 == (uint64_t) r.frames;
    BOOST_LOG(info) << "[VIPLE-VR-RAWDUMP] "sv << (ok ? "wrote "sv : "FAILED writing "sv) << r.frames << " frames "sv << desc.Width << 'x'
                    << desc.Height << " BGRA frame_id "sv << r.first_frame_id << ".."sv << r.last_frame_id << " ("sv
                    << (contiguous ? "contiguous"sv : "GAPS"sv) << ") to "sv << path.string() << " in "sv
                    << std::format("{:.0f}", qpc_to_ms(platf::qpc_counter() - t0)) << " ms"sv;
  }

  void display_vr_t::luma_maybe_copy(ID3D11Texture2D *src) {
    if (luma_disabled_ || luma_pending_ || src == nullptr || width < 16 || height < 16) {
      return;
    }
    const auto now = std::chrono::steady_clock::now();
    if (now < next_luma_time_) {
      return;
    }
    next_luma_time_ = now + 1s;
    constexpr int kLumaRows = 8;
    if (!luma_staging_) {
      D3D11_TEXTURE2D_DESC desc {};
      desc.Width = static_cast<UINT>(width);
      desc.Height = kLumaRows;
      desc.MipLevels = 1;
      desc.ArraySize = 1;
      desc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
      desc.SampleDesc = {1, 0};
      desc.Usage = D3D11_USAGE_STAGING;
      desc.BindFlags = 0;
      desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
      desc.MiscFlags = 0;
      if (FAILED(device->CreateTexture2D(&desc, nullptr, &luma_staging_))) {
        luma_disabled_ = true;
        return;
      }
    }
    for (int i = 0; i < kLumaRows; ++i) {
      const UINT row = static_cast<UINT>(::vr::compat::luma_row(i, kLumaRows, height, luma_seq_));
      const D3D11_BOX box {0, row, 0, static_cast<UINT>(width), row + 1, 1};
      device_ctx->CopySubresourceRegion(luma_staging_.get(), 0, 0, static_cast<UINT>(i), 0, src, 0, &box);
    }
    ++luma_seq_;
    luma_pending_ = true;
  }

  void display_vr_t::luma_poll_readback() {
    if (!luma_pending_ || !luma_staging_) {
      return;
    }
    D3D11_MAPPED_SUBRESOURCE m {};
    const HRESULT hr = device_ctx->Map(luma_staging_.get(), 0, D3D11_MAP_READ, D3D11_MAP_FLAG_DO_NOT_WAIT, &m);
    if (hr == DXGI_ERROR_WAS_STILL_DRAWING) {
      return;
    }
    luma_pending_ = false;
    if (FAILED(hr) || m.pData == nullptr) {
      return;
    }
    constexpr int kLumaRows = 8;
    const ::vr::compat::luma_sample_t luma = ::vr::compat::sample_bgra_luma(static_cast<const uint8_t *>(m.pData), m.RowPitch, width, kLumaRows, luma_full_range_);
    device_ctx->Unmap(luma_staging_.get(), 0);
    if (luma.mean >= 0 && luma.max >= 0) {
      ::vr::compat::note_frame_luma(luma.mean, luma.max, luma_full_range_);
    }
  }

  bool vr_pick_adapter_luid_cached(LUID &out, std::string &why);  // 下面定義（§LAUNCH-FAST：init 沒有 session config 時用）

  int display_vr_t::init(const ::video::config_t &config) {
    if (config.width <= 0 || config.height <= 0 || config.framerate <= 0) {
      BOOST_LOG(error) << "[VIPLE-VR-CAP] init: invalid shape "sv << config.width << 'x' << config.height << '@' << config.framerate;
      return -1;
    }

    // 1. adapter（K22）：有 session config 時用它的 LUID（server 先選 LUID，driver 照做）；否則依候選規則
    std::string why;
    const auto cfg_luid = vr::bridge::session_config_luid();
    bool luid_match = false;
    if (cfg_luid) {
      adapter = find_adapter_by_luid(LUID {cfg_luid->low, cfg_luid->high});
      luid_match = (bool) adapter;
      if (!adapter) {
        why = "session config adapter LUID not found";
      }
    } else {
      // §LAUNCH-FAST（12-13）：還沒有 session config（服務啟動後的 /launch 探測、串流剛開始）時，探測一次要 init 好幾次，
      // 每次完整重選都要對每張卡建一次 D3D11 device（host 兩張卡約 0.2～0.45 秒）。改用快取的選卡結果：同一套規則，
      // 卡的列舉、驅動、輸出接在哪一張、adapter_name 任一變了就照舊完整重選（vr_pick_adapter_luid_cached）。
      LUID picked {};
      if (vr_pick_adapter_luid_cached(picked, why)) {
        adapter = find_adapter_by_luid(picked);
      }
      if (!adapter) {
        why.clear();
        adapter = pick_vr_adapter(why);
      }
    }
    if (!adapter) {
      BOOST_LOG(error) << "[VIPLE-VR-CAP] VR_DISABLED: "sv << why;
      return -1;
    }

    if (FAILED(CreateDXGIFactory1(IID_IDXGIFactory1, (void **) &factory))) {
      BOOST_LOG(error) << "[VIPLE-VR-CAP] init: CreateDXGIFactory1 failed"sv;
      return -1;
    }

    // 2. 幾何：協商的打包尺寸，1:1、無旋轉、BGRA8（§C.2 第 2 步；make_port 以 width／height 當除數）
    width = config.width;
    height = config.height;
    env_width = width;
    env_height = height;
    offset_x = 0;
    offset_y = 0;
    width_before_rotation = width;
    height_before_rotation = height;
    display_rotation = DXGI_MODE_ROTATION_IDENTITY;
    capture_format = DXGI_FORMAT_B8G8R8A8_UNORM;
    display_refresh_rate = DXGI_RATIONAL {(UINT) config.framerate, 1};
    display_refresh_rate_rounded = config.framerate;
    client_frame_rate = config.framerate;
    client_frame_rate_strict = {0, 0};

    // 3. device（不做桌面的 GPU 優先權區塊；§C.7 在 capture() 設 HIGH）
    if (init_device(adapter.get()) || configure_frame_latency()) {
      return -1;
    }
    if (!device_ctx4) {
      BOOST_LOG(error) << "[VIPLE-VR-CAP] init: ID3D11DeviceContext4 is required for fence synchronization"sv;
      return -1;
    }
    {
      // §PERF-1113：capture device 的 GPU 執行緒優先權也設成 7，和 encoder device（display_vram.cpp）、桌面擷取
      // （display_base.cpp）一致。VR 不走桌面那個優先權區塊，這一行原本漏掉：同一個行程裡複製排在色彩轉換前面，
      // 兩者的相對優先權卻不一樣。行程層級的排程類別不在這裡動（仍由 capture() 的 gpu_priority_guard 管）。
      // 失敗只警告、照常繼續（和另外兩處相同）；init 每個 display 只跑一次。
      dxgi::dxgi_t dxgi_dev;
      if (FAILED(device->QueryInterface(IID_IDXGIDevice, (void **) &dxgi_dev)) || FAILED(dxgi_dev->SetGPUThreadPriority(7))) {
        BOOST_LOG(warning) << "[VIPLE-VR-CAP] init: failed to raise capture GPU thread priority"sv;
      }
    }
    if (!timer || !*timer) {
      BOOST_LOG(error) << "Uninitialized high precision timer";
      return -1;
    }

    DXGI_ADAPTER_DESC desc {};
    adapter->GetDesc(&desc);
    adapter_luid = desc.AdapterLuid;

    // 4. log（mode 只看 bridge 有沒有 frame source；探測與 live 走同一條 init）
    const bool live = vr::bridge::frame_source() != nullptr;
    BOOST_LOG(info) << "[VIPLE-VR-CAP] init adapter="sv << utf_utils::to_utf8(desc.Description)
                    << " luid="sv << (luid_match ? "match"sv : "n/a"sv)
                    << " size="sv << width << 'x' << height << '@' << config.framerate
                    << " mode="sv << (live ? "live"sv : "probe"sv);

    // §VR-RAWDUMP（dev）：一個行程只傾印一次；格式不對只警告。不看 live：init 時 driver 常常還沒接上（mode=probe），
    // 之後收到真的影像時沿用同一個物件、不會再 init；probe 階段只有黑幀，走不到 rawdump_copy
    luma_full_range_ = (config.encoderCscMode & 0x1) != 0;
    luma_pending_ = false;
    luma_disabled_ = false;
    next_luma_time_ = {};
    luma_staging_.reset();
    rawdump_.reset();
    if (!config::vr.dev_rawdump.empty() && !g_rawdump_written) {
      int start_sec = -1;
      int frames = -1;
      if (std::sscanf(config::vr.dev_rawdump.c_str(), "%d:%d", &start_sec, &frames) == 2 && start_sec >= 0 && frames > 0 && frames <= 2000) {
        rawdump_ = std::make_shared<rawdump_t>();
        rawdump_->start_sec = start_sec;
        rawdump_->frames = frames;
      } else {
        BOOST_LOG(warning) << "[VIPLE-VR-RAWDUMP] invalid vr_dev_rawdump '"sv << config::vr.dev_rawdump << "' (want <startSec>:<frames>, frames 1-2000)"sv;
      }
    }

    // §VR-GAME-MV（M-MV1）：初始化 MV 統計視窗與 vr_dev_mvdump 背景傾印
    last_matched_mv_frame_id_ = 0;
    mv_window_ = std::make_shared<mv_window_stats_t>();
    mv_window_->reserve();
    mvdump_.reset();
    if (!config::vr.dev_mvdump.empty() && !g_mvdump_written.load(std::memory_order_acquire)) {
      int start_sec = -1;
      int frames = -1;
      if (std::sscanf(config::vr.dev_mvdump.c_str(), "%d:%d", &start_sec, &frames) == 2 && start_sec >= 0 && frames > 0 && frames <= 2000) {
        mvdump_ = std::make_shared<mvdump_t>(start_sec, frames);
      } else {
        BOOST_LOG(warning) << "[VIPLE-VR-MV] invalid vr_dev_mvdump '"sv << config::vr.dev_mvdump << "' (want <startSec>:<frames>, frames 1-2000)"sv;
      }
    }
    return 0;
  }

  capture_e display_vr_t::snapshot(const pull_free_image_cb_t &, std::shared_ptr<platf::img_t> &, std::chrono::milliseconds, bool) {
    return capture_e::timeout;  // 不使用：capture() 自己驅動（事件驅動）
  }

  capture_e display_vr_t::release_snapshot() {
    return capture_e::ok;
  }

  display_vr_t::stats_t display_vr_t::stats() {
    std::lock_guard lk {stats_mtx_};
    return stats_;
  }

  capture_e display_vr_t::push_black(const push_captured_image_cb_t &push_captured_image_cb, const pull_free_image_cb_t &pull_free_image_cb) {
    std::shared_ptr<platf::img_t> img;
    if (!pull_free_image_cb(img)) {
      return capture_e::ok;
    }
    if (complete_img(img.get(), true)) {
      return capture_e::error;
    }
    // 池子裡回收的影像可能是上一張真幀（blank=false）；黑幀一律標 blank，encoder 端直接輸出黑畫面、不讀貼圖
    static_cast<img_d3d_t *>(img.get())->blank = true;
    ::video::vr_frame_meta_t meta {};
    meta.valid = false;
    meta.flags = VRIPC_FRM_POSE_FALLBACK;
    img->vr = meta;
    img->frame_timestamp = std::chrono::steady_clock::now();
    last_black_ = std::chrono::steady_clock::now();
    {
      std::lock_guard lk {stats_mtx_};
      ++stats_.black;
      ++window_.black;
    }
    if (!push_captured_image_cb(std::move(img), true)) {
      return capture_e::ok;
    }
    return capture_e::timeout;  // 內部用：繼續迴圈
  }

  capture_e display_vr_t::capture(const push_captured_image_cb_t &push_captured_image_cb, const pull_free_image_cb_t &pull_free_image_cb, bool *) {
    DXGI_ADAPTER_DESC adesc {};
    adapter->GetDesc(&adesc);
    gpu_priority_guard prio {adesc.AdapterLuid, adesc.VendorId};

    device1_t dev1;
    device5_t dev5;
    if (FAILED(device->QueryInterface(__uuidof(ID3D11Device1), (void **) &dev1)) ||
        FAILED(device->QueryInterface(__uuidof(ID3D11Device5), (void **) &dev5))) {
      BOOST_LOG(error) << "[VIPLE-VR-CAP] ID3D11Device1/5 not available"sv;
      return capture_e::error;
    }

    uint64_t abandoned_gen = 0;  ///< 已要求拆除的 generation：等它真的拆掉，不重開
    std::string last_open_error;
    last_log_ = std::chrono::steady_clock::now();

    // §VR-FENCE-LATE：開關與等待上限在進來時讀一次（設定檔改了要重啟 server 才生效）；退避接上一次離開時存的
    // （存下來超過 k_backoff_keep_ms 就不接，從頭開始）
    const bool late_enabled = config::vr.capture_late;
    // §VR-CADENCE：過載時 LATCH／PREDICT 要不要取樣看哪個訊號（vr_capture_overload；同樣在進來時讀一次，只在開關開著時
    // 有作用）。late（預設）＝過載旗標，決定和之前相同；cadence＝Present 的節拍（見 vr_capture_health.h 的 (e)）
    const auto overload_mode = config::vr.capture_overload == config::vr_t::overload_e::cadence ? vr::capture::overload_mode_e::cadence : vr::capture::overload_mode_e::late;
    const bool cadence_mode = overload_mode == vr::capture::overload_mode_e::cadence;
    // §VR-DIRECT-KICK：開著時把每一張對到姿態的影像的回聲年齡交給 bridge（它的偵測器要這個量才會判定「多一格」，
    // 見 vr_direct_kick.h）。同樣在進來時讀一次；關著時下面多的只有一個區域變數的比較
    const bool kick_echo = config::vr.direct_kick;
    health_.configure(late_enabled, client_frame_rate > 0 ? vr::capture::k_ns_per_s / client_frame_rate : 0, (int64_t) config::vr.capture_late_max_ms * vr::capture::k_ns_per_ms, overload_mode);
    {
      vr::capture::backoff_t restored {};
      std::lock_guard lk {g_backoff_mtx};
      if (g_backoff.saved_qpc != 0 && platf::qpc_counter() - g_backoff.saved_qpc < ms_to_qpc(k_backoff_keep_ms)) {
        restored = g_backoff.backoff;
      }
      health_.restore_backoff(restored);
    }
    // 實際生效的設定印一次（每次進 capture() 一行）：之後的 log 只能從 budgetMs 是不是 0 反推開關，看不到上限
    BOOST_LOG(info) << "[VIPLE-VR-CAP] capture late="sv << (late_enabled ? "on"sv : "off"sv)
                    << " firstWaitMs="sv << fence_wait_ms(client_frame_rate) << " maxWaitMs="sv << config::vr.capture_late_max_ms
                    << " backoffStep="sv << health_.backoff().step
                    << " overloadMode="sv << vr::capture::overload_mode_name(overload_mode);
    const int64_t keepalive_qpc = ms_to_qpc(k_keepalive_ms);
    const int64_t period_qpc = client_frame_rate > 0 ? platf::qpc_frequency() / client_frame_rate : 0;  ///< 一個顯示週期
    uint64_t health_gen = 0;  ///< 目前（或最近一個）開著的 generation，log 用
    int64_t last_push_cb_qpc = platf::qpc_counter();  ///< 上一次呼叫 push 回呼的時刻（下面的 keepalive 用；約略即可）
    // 快照什麼時候發布給其他執行緒、狀態變化要印哪幾行，由 vr_capture_publish.h 判斷（純邏輯，有單元測試）；這裡照著做。
    // 它記著已發布的值（stream.cpp 看到的過載旗標與 §VR-CADENCE 的兩個決定）。時間用 QPC，一秒＝QPC 的頻率
    vr::capture::publisher_t health_pub;
    health_pub.configure(overload_mode, platf::qpc_frequency());
    vr::cadence::info_t cadence_info {};  ///< §VR-CADENCE：最近一次從 bridge 讀到的摘要（log 用；發預設快照時一起清掉）
    bool cadence_info_fresh = false;  ///< 那一份摘要夠不夠新（不夠新＝當成沒有報告）

    // 過載旗標變化各印一行（設起來要 ≥ 30%、清掉要 < 5% 持續 2 s，再怎麼來回 10 s 內也只有十行上下）
    auto log_overload = [&](bool on, std::string_view why) {
      const auto snap = health_.snapshot();
      BOOST_LOG(info) << "[VIPLE-VR-CAP] overload "sv << (on ? "on"sv : "off"sv) << " gen="sv << health_gen
                      << " latePermille="sv << snap.late_permille << " fps="sv << snap.pushed_fps
                      << " budgetMs="sv << (health_.wait_budget_ns() + 500'000) / 1'000'000
                      << " waitMaxMs="sv << std::format("{:.1f}", (double) health_.window_wait_max_ns() / 1e6)
                      << " why="sv << why;
    };
    // §VR-CADENCE：擷取端用的節拍狀態（含 2 s 的沿用）變了就一行，同一秒內最多一行；why＝摘要給的原因，沒有夠新的
    // 摘要是 no-report，清除時是清除的原因。div／slips10＝那一份摘要的節拍與最近 10 s 的滑動數（no-report 與清除時是 0）。
    // applied＝這個狀態有沒有拿來做決定（vr_capture_overload = cadence）；0＝只是影子。行尾的 skipped（不是 0 才印）＝
    // 上一行之後還有幾次變化因為限速完全沒有印出來
    auto log_cadence = [&](vr::capture::cadence_e state, std::string_view why, const vr::cadence::info_t &summary, uint32_t skipped) {
      BOOST_LOG(info) << "[VIPLE-VR-CAP] cadence "sv << vr::capture::cadence_name(state) << " gen="sv << health_gen << " why="sv << why
                      << " div="sv << (unsigned) summary.divisor << " slips10="sv << (unsigned) summary.slips_10s
                      << " applied="sv << (cadence_mode ? 1 : 0)
                      << (skipped != 0 ? std::format(" skipped={}", skipped) : std::string {});
    };
    // §VR-CADENCE：cadence 模式下發布給 LATCH／PREDICT 的兩個決定變了就一行，同樣同一秒內最多一行、同樣有 skipped
    // （late 模式下兩者就是 overload on／off，不另外印）
    auto log_hold = [&](const vr::capture::snapshot_t &snap, std::string_view why, uint32_t skipped) {
      BOOST_LOG(info) << "[VIPLE-VR-CAP] hold latch="sv << (snap.latch_hold ? 1 : 0) << " predict="sv << (snap.predict_hold ? 1 : 0)
                      << " gen="sv << health_gen << " cadence="sv << vr::capture::cadence_name(snap.cadence)
                      << " overload="sv << (snap.overload ? 1 : 0) << " abandonOvl="sv << (snap.abandon_overload ? 1 : 0)
                      << " why="sv << why
                      << (skipped != 0 ? std::format(" skipped={}", skipped) : std::string {});
    };
    // §VR-CADENCE：讀 bridge 執行緒發布的節拍摘要（一次 atomic 讀取），隨影像或 on_idle 交給 health_。開關關著：完全不讀。
    // 摘要的時戳和這裡的 now 都是 platf::qpc_ticks_to_ns() 換算的，同一個時鐘；超過 1 s 沒更新的摘要當成沒有報告
    auto read_cadence = [&](int64_t now_qpc) -> vr::capture::cadence_e {
      if (!late_enabled) {
        return vr::capture::cadence_e::unknown;
      }
      cadence_info = vr::bridge::present_cadence();
      cadence_info_fresh = vr::cadence::fresh(cadence_info, (uint32_t) (platf::qpc_ticks_to_ns(now_qpc) / 1'000'000));
      if (!cadence_info_fresh) {
        return vr::capture::cadence_e::unknown;
      }
      switch (cadence_info.state) {
        case vr::cadence::state_e::locked:
          return vr::capture::cadence_e::locked;
        case vr::cadence::state_e::slipping:
          return vr::capture::cadence_e::slipping;
        case vr::cadence::state_e::unsure:
          return vr::capture::cadence_e::unsure;
        default:
          return vr::capture::cadence_e::unknown;
      }
    };
    // 給其他執行緒看的快照（stream.cpp 的 LATCH 讀 latch_hold、PREDICT 讀 predict_hold）：這兩個決定或過載旗標一變就發布，
    // 其餘每秒發布一次。late 模式下三者相等，立刻發布的條件和之前一樣只看過載旗標（判斷都在 vr_capture_publish.h）
    auto publish_health = [&](int64_t now_qpc) {
      const auto snap = health_.snapshot();
      const auto act = health_pub.on_snapshot(snap, now_qpc);
      if (!act.publish) {
        return;
      }
      vr::bridge::set_capture_health(snap);
      if (act.log_overload) {
        log_overload(snap.overload, snap.overload ? "late-frames"sv : "recovered"sv);
      }
      if (act.log_cadence) {
        if (cadence_info_fresh) {
          log_cadence(snap.cadence, vr::cadence::why_name(cadence_info.why), cadence_info, act.cadence_skipped);
        } else {
          // 狀態是沿用的（或沿用期也過了）：手上的摘要已經不新鮮，不印它的數字
          log_cadence(snap.cadence, "no-report"sv, vr::cadence::info_t {}, act.cadence_skipped);
        }
      }
      if (act.log_hold) {
        log_hold(snap, "update"sv, act.hold_skipped);
      }
    };
    // 沒有 frame source、換 generation、離開 capture()：快照清成預設（過載旗標、兩個決定都是 false，節拍 unknown）
    auto clear_health = [&](std::string_view why) {
      const auto act = health_pub.clear();
      if (act.log_overload) {
        log_overload(false, why);
      }
      if (act.log_hold) {
        log_hold(vr::capture::snapshot_t {}, why, act.hold_skipped);
      }
      if (act.log_cadence) {
        log_cadence(vr::capture::cadence_e::unknown, why, vr::cadence::info_t {}, act.cadence_skipped);
      }
      if (act.publish) {
        vr::bridge::set_capture_health({});
        cadence_info = {};  // 最近一次讀到的摘要跟著作廢（10 s 行的 slips10 印 0）
        cadence_info_fresh = false;
      }
    };
    // 任何出口：退避連同現在的時刻存回行程層級的備份、快照清成預設
    const auto on_leave = util::fail_guard([&]() {
      {
        std::lock_guard lk {g_backoff_mtx};
        g_backoff = {health_.backoff(), platf::qpc_counter()};
      }
      clear_health("capture-exit"sv);
    });
    // §VR-FENCE-LATE：沒有影像可交的路徑（放棄、過期、不合格、ring 開不起來）也要定期讓 captureThread 檢查停止與
    // 新的 ctx——它只在 push／pull 回呼裡看。卡死／餓死的判定成立、但還在退避期內時，每一張都放棄而 driver 仍在發布，
    // 「100 ms 沒有新幀」那一支走不到，最長 30 s 不會經過任何回呼；那段時間 session 一結束，session::join 等擷取
    // 執行緒超過 10 s 就會觸發 Hang detector、把 server 行程中止。最多每 k_keepalive_ms 一次；回 false＝該離開 capture()。
    // 只在開關開著時啟用：開關關著的路徑維持原樣（舊規則連續逾時 1 s 就拆線，之後走上面每 100 ms 有回呼的那一支）。
    // tick_health＝順便讓最近 1 s 的視窗往前走：影像一直來、但沒有一張走到等 fence（過期、不合格）時 on_frame 不會被
    // 呼叫，發布出去的過載旗標會停在最後的值。
    auto keepalive = [&](bool tick_health) -> bool {
      if (!late_enabled) {
        return true;
      }
      const int64_t now_qpc = platf::qpc_counter();
      if (now_qpc - last_push_cb_qpc < keepalive_qpc) {
        return true;
      }
      last_push_cb_qpc = now_qpc;
      if (tick_health) {
        health_.on_idle(platf::qpc_ticks_to_ns(now_qpc), read_cadence(now_qpc));
        publish_health(now_qpc);
      }
      return push_captured_image_cb(nullptr, false);
    };

    auto &cs = st_;
    auto signal_consumed = [&](uint64_t v) {
      // 只往上（latest-wins 跳過的 slot 一併放回），Signal 後一定 Flush（跨行程 CPU 觀察）
      v = std::max(v, cs->last_consumed);
      device_ctx4->Signal(cs->consumed_fence.get(), v);
      device_ctx->Flush();
      cs->last_consumed = v;
    };

    // 一張走到「等 fence」這一步的影像處理完：餵健康判定（純整數運算，不配置、不上鎖）。wait_qpc＝從被叫醒到等待結束
    auto feed = [&](vr::capture::outcome_e outcome, const vripc_frame_desc_t &desc, uint64_t completed, int64_t wait_qpc, int64_t now_qpc) {
      vr::capture::frame_t f;
      f.outcome = outcome;
      f.now_ns = platf::qpc_ticks_to_ns(now_qpc);
      f.wait_ns = platf::qpc_ticks_to_ns(wait_qpc);
      f.present_ns = platf::qpc_ticks_to_ns(desc.present_qpc);
      f.frame_id = desc.frame_id;
      f.observed = completed;
      f.cadence = read_cadence(now_qpc);  // §VR-CADENCE：用同一個 now，不另外讀時鐘（開關關著時恆為 unknown、不讀摘要）
      const auto verdict = health_.on_frame(f);
      if (verdict.backoff_reset) {
        // 健康的一秒格在「下一格的第一張」結算，那一張可能是複製成功的、也可能是放棄的：兩條路徑都從這裡印
        BOOST_LOG(info) << "[VIPLE-VR-CAP] teardown backoff reset gen="sv << health_gen << " (10 s healthy)"sv;
      }
      return verdict;
    };

    // 每個 generation 第一次第一段等待逾時要印的一行。數字在逾時的當下記下來，等這一張處理完才印：
    // 放棄的那一支要先把 slot 交還 driver，不讓 log 的格式化擋在前面
    struct {
      bool pending = false;
      bool waiter_error = false;  ///< fence_waiter_t 本身出錯（沒有真的等、也沒有讀完成值），不是逾時
      uint64_t generation = 0;
      uint64_t frame_id = 0;
      uint64_t expected = 0;
      uint64_t completed = 0;
      int64_t waited_qpc = 0;
    } first_timeout;
    auto flush_first_timeout = [&]() {
      if (!first_timeout.pending) {
        return;
      }
      first_timeout.pending = false;
      BOOST_LOG(info) << "[VIPLE-VR-CAP] first fence timeout gen="sv << first_timeout.generation << " frame="sv << first_timeout.frame_id
                      << " expected="sv << first_timeout.expected << " completed="sv << first_timeout.completed
                      << " waitedMs="sv << std::format("{:.3f}", qpc_to_ms(first_timeout.waited_qpc))
                      << " mode="sv << (late_enabled ? "late"sv : "legacy"sv)
                      << (first_timeout.waiter_error ? " result=error"sv : ""sv);
    };

    // 每次要求拆線印一行（why＝legacy-1s／stall／starve／device-lost）。開關關著時也印：sinceAdvanceMs 很小而
    // sinceCopyMs 很大＝完成值一直在前進、只是每一張都比等待上限晚（2026-10-09 的事故）；兩個都大＝fence 真的不動
    auto log_teardown = [&](std::string_view why, uint64_t expected, uint64_t completed, int64_t now_qpc, int64_t next_allowed_ns) {
      const auto g = health_.diag(platf::qpc_ticks_to_ns(now_qpc));
      BOOST_LOG(warning) << "[VIPLE-VR-CAP] teardown request gen="sv << (cs && cs->src ? cs->src->generation : 0) << " why="sv << why
                         << " expected="sv << expected << " completed="sv << completed
                         << " sinceAdvanceMs="sv << g.since_advance_ns / 1'000'000 << " sinceCopyMs="sv << g.since_copy_ns / 1'000'000
                         << " published="sv << g.published << " copied="sv << g.copied
                         << " nextAllowedMs="sv << next_allowed_ns / 1'000'000;
    };

    // §PERF-1113：10 s 視窗的樣本向量先配好容量（每 10 s 換新的一組時也是）：每張 push_back 不再偶爾重新配置。
    // 4096 筆＝10 s × 409 Hz，超過了 vector 自己會長，不會掉樣本
    auto reserve_window = [](stats_t &s) {
      constexpr size_t k_window_reserve = 4096;
      s.evt_to_push_ms.reserve(k_window_reserve);
      s.present_to_push_ms.reserve(k_window_reserve);
      s.echo_age_ms.reserve(k_window_reserve);
      s.fence_wait_ms.reserve(k_window_reserve);
      s.present_to_fence_ms.reserve(k_window_reserve);
    };
    {
      std::lock_guard lk {stats_mtx_};
      reserve_window(window_);
    }
    uint64_t rate_dropped = 0;  ///< §PERF-1113：這個 10 s 視窗裡，半速時在複製之前就丟掉的張數（只有擷取執行緒在用）

    auto log_window = [&]() {
      const auto now = std::chrono::steady_clock::now();
      if (now - last_log_ < 10s) {
        return;
      }
      stats_t w;
      stats_t fresh;
      reserve_window(fresh);  // 配置在鎖外面
      {
        std::lock_guard lk {stats_mtx_};
        w = std::move(window_);
        window_ = std::move(fresh);
      }
      const uint64_t rate_dropped_w = rate_dropped;
      rate_dropped = 0;
      double e50, e95, p50, p95, a50, a95, f50, f95, pf50, pf95;
      const double fmax = w.fence_wait_ms.empty() ? 0.0 : *std::max_element(w.fence_wait_ms.begin(), w.fence_wait_ms.end());
      const double pfmax = w.present_to_fence_ms.empty() ? 0.0 : *std::max_element(w.present_to_fence_ms.begin(), w.present_to_fence_ms.end());
      percentiles(std::move(w.evt_to_push_ms), e50, e95);
      percentiles(std::move(w.present_to_push_ms), p50, p95);
      percentiles(std::move(w.echo_age_ms), a50, a95);
      percentiles(std::move(w.fence_wait_ms), f50, f95);
      percentiles(std::move(w.present_to_fence_ms), pf50, pf95);
      // §VR-FENCE-LATE（2026-10-09）：late 起的欄位都加在行尾，前面的欄位一個字都不動（有分析腳本在讀）。
      // fenceWait＝複製成功的每一張從被叫醒到 fence 到值（含準時的）。fence 晚到超過一個發布間隔時，下一張被取用的
      // 時刻就是上一張做完的時刻，這個數字會貼在發布間隔上，不代表「發布後晚多久」——那要看 presentToFence
      // （present_qpc → 到值）。overPeriod＝複製成功的張數裡 fenceWait 達到一個顯示週期的（評估過載的定義用）。
      // overload＝發布給 stream.cpp 的過載旗標；budgetMs＝目前的等待預算（開關關著印 0）
      // §VR-CADENCE（2026-10-10）：再往後加 ovlMode 起的欄位，印的都是「已發布」的值。ovlMode＝vr_capture_overload；
      // cadence＝已發布的快照裡擷取端用的節拍（含 2 s 的沿用）；slips10＝最近一次讀到的摘要的最近 10 s 滑動數；
      // abandonOvl／latchHold／predictHold＝發布給 stream.cpp 的快照裡的值（overload 仍是晚到的旗標）；
      // cadHold＝cadence 模式會怎麼決定 LATCH——late 模式下拿它和 latchHold 對照就是影子模式的結果。
      // 開關關著，或目前發布的是預設快照（沒有 frame source、generation 還沒開起來）時，這些欄位是 unknown／0
      BOOST_LOG(info) << "[VIPLE-VR-CAP] 10s: gen="sv << (cs && cs->src ? cs->src->generation : 0)
                      << " copied="sv << w.copied << " skipped="sv << w.skipped << " fenceTimeout="sv << w.fence_timeout
                      << " invalid="sv << w.invalid << " stale="sv << w.stale << " black="sv << w.black << " released="sv << w.released
                      << " evtToPush p50="sv << std::format("{:.3f}", e50) << "ms p95="sv << std::format("{:.3f}", e95)
                      << "ms presentToPush p50="sv << std::format("{:.3f}", p50) << "ms p95="sv << std::format("{:.3f}", p95)
                      << "ms echoAge p50="sv << std::format("{:.3f}", a50) << "ms p95="sv << std::format("{:.3f}", a95) << "ms"sv
                      << " late="sv << w.late << " fenceWait p50="sv << std::format("{:.3f}", f50) << "ms p95="sv << std::format("{:.3f}", f95)
                      << "ms max="sv << std::format("{:.3f}", fmax) << "ms teardownReq="sv << w.teardown_requests
                      << " overload="sv << (health_pub.overload() ? 1 : 0)
                      << " budgetMs="sv << (late_enabled ? (health_.wait_budget_ns() + 500'000) / 1'000'000 : 0)
                      << " presentToFence p50="sv << std::format("{:.3f}", pf50) << "ms p95="sv << std::format("{:.3f}", pf95)
                      << "ms max="sv << std::format("{:.3f}", pfmax) << "ms overPeriod="sv << w.over_period
                      << " ovlMode="sv << vr::capture::overload_mode_name(overload_mode)
                      << " cadence="sv << vr::capture::cadence_name(health_pub.cadence())
                      << " slips10="sv << (unsigned) cadence_info.slips_10s
                      << " abandonOvl="sv << (health_pub.abandon_overload() ? 1 : 0)
                      << " latchHold="sv << (health_pub.latch_hold() ? 1 : 0)
                      << " predictHold="sv << (health_pub.predict_hold() ? 1 : 0)
                      << " cadHold="sv << (health_pub.published() && health_.latch_hold_if_cadence() ? 1 : 0)
                      // §PERF-1113：行尾再加一欄。rateDrop＝半速時在複製之前就丟掉的張數（copied 不含它；全速恆為 0）
                      << " rateDrop="sv << rate_dropped_w;

      // §VR-GAME-MV（M-MV1）：每 10 秒一行 [VIPLE-VR-MV] 統計（外掛有連線或本視窗有配對紀錄時印出）
      if (mv_window_ && (mv_window_->total > 0 || vr::mv_bridge::is_active())) {
        auto &mw = *mv_window_;
        double w50 = 0.0, w95 = 0.0, c50 = 0.0, c95 = 0.0, b50 = 0.0, b95 = 0.0;
        percentiles(std::move(mw.wait_us), w50, w95);
        percentiles(std::move(mw.copy_compress_us), c50, c95);
        std::vector<double> enc_us, enc_bytes;
        uint64_t enc_failed = 0;
        if (mv_encoder_) {
          mv_encoder_->take_stats(enc_us, enc_bytes, enc_failed);
        }
        double e50 = 0.0, e95 = 0.0;
        percentiles(std::move(enc_us), e50, e95);
        percentiles(std::move(enc_bytes), b50, b95);
        const double hit_pct = mw.total > 0 ? (static_cast<double>(mw.hits) * 100.0 / static_cast<double>(mw.total)) : 0.0;
        vrmv_writer_block_t wb {};
        uint64_t mv_gen = 0;
        uint64_t write_idx = 0;
        const bool have_wb = vr::mv_bridge::read_writer_block(wb, &mv_gen);
        vr::mv_bridge::peek_write_index(write_idx);
        BOOST_LOG(info) << "[VIPLE-VR-MV] 10s: gen="sv << mv_gen
                        << " hit="sv << mw.hits << '/' << mw.total << " ("sv << std::format("{:.1f}", hit_pct) << "%)"sv
                        << " miss(noData="sv << mw.miss_no_data
                        << " tooOld="sv << mw.miss_too_old
                        << " tooNew="sv << mw.miss_too_new
                        << " eyeInc="sv << mw.miss_eye_incomplete
                        << " used="sv << mw.miss_already_used
                        << " torn="sv << mw.miss_torn
                        << " encBusy="sv << mw.miss_enc_busy
                        << " pend="sv << mw.miss_pending << ')'
                        << " gain="sv << std::format("{:.2f}", mw.hits > 0 ? mw.gain_sum / (double) mw.hits : 0.0)
                        << " waitUs p50="sv << std::format("{:.1f}", w50) << " p95="sv << std::format("{:.1f}", w95)
                        << " copyUs p50="sv << std::format("{:.1f}", c50) << " p95="sv << std::format("{:.1f}", c95)
                        << " encUs p50="sv << std::format("{:.1f}", e50) << " p95="sv << std::format("{:.1f}", e95)
                        << " encFail="sv << enc_failed
                        << " compBytes p50="sv << static_cast<uint64_t>(std::llround(b50))
                        << " p95="sv << static_cast<uint64_t>(std::llround(b95))
                        << " kStep(1="sv << mw.k_step_counts[0]
                        << " 2="sv << mw.k_step_counts[1]
                        << " 3="sv << mw.k_step_counts[2]
                        << " 4="sv << mw.k_step_counts[3] << ')'
                        << " writer(active="sv << (have_wb ? 1 : 0)
                        << " writeIdx="sv << write_idx
                        << " published="sv << wb.frames_published
                        << " dropGpuLate="sv << wb.frames_dropped_gpu_late
                        << " dropIncomplete="sv << wb.frames_dropped_incomplete
                        << " pid="sv << wb.writer_pid << ')';
        mw.reset();
        mw.reserve();
      }
      last_log_ = now;
    };

    auto count = [&](uint64_t stats_t::*field, uint64_t n = 1) {
      std::lock_guard lk {stats_mtx_};
      stats_.*field += n;
      window_.*field += n;
    };

    while (true) {
      log_window();

      // ── frame source：driver 還沒 READY／generation 換了 ──────────────────────
      auto cur = vr::bridge::frame_source();
      if (!cur || !cur->alive() || cur->generation == abandoned_gen) {
        luma_poll_readback();
        if (cs) {
          cs.reset();
        }
        clear_health("no-frame-source"sv);  // §VR-FENCE-LATE：沒有 frame source 時快照是預設值（已經是就什麼都不做）
        const auto now = std::chrono::steady_clock::now();
        if (now - last_black_ >= k_black_interval) {
          if (!vr::bridge::status().hmd_presenting) {
            if (auto r = push_black(push_captured_image_cb, pull_free_image_cb); r != capture_e::timeout) {
              return r;
            }
          } else {
            last_black_ = now;
            if (!push_captured_image_cb(nullptr, false)) {
              return capture_e::ok;  // 讓 captureThread 檢查停止／新 ctx（同 display_base.cpp）
            }
          }
        }
        Sleep(10);
        continue;
      }
      if (!cs || cur->generation != cs->src->generation) {
        // §VR-FENCE-LATE：上一個 generation 發布的快照到此為止。新的還沒開起來（開失敗會一直重試）的期間也是預設值，
        // 不留著舊的過載旗標擋住 LATCH／PREDICT
        clear_health("new-generation"sv);
        // ring／fence 所在的卡必須就是自己的 capture device 那張；不同就重建 display（init 會改用 session config 的 LUID）
        if (!luid_eq(adapter_luid, cur->luid)) {
          BOOST_LOG(warning) << "[VIPLE-VR-CAP] frame source gen="sv << cur->generation << " is on a different adapter; reinit"sv;
          return capture_e::reinit;
        }
        auto ns = std::make_shared<consumer_state_t>();
        std::string err;
        for (uint32_t i = 0; i < VRIPC_TEX_COUNT && err.empty(); ++i) {
          if (FAILED(dev1->OpenSharedResource1(static_cast<HANDLE>(cur->tex_nt[i]), __uuidof(ID3D11Texture2D), (void **) &ns->tex[i]))) {
            err = std::format("open-texture[{}]", i);
          }
        }
        if (err.empty() && FAILED(dev5->OpenSharedFence(static_cast<HANDLE>(cur->shared_fence_nt), __uuidof(ID3D11Fence), (void **) &ns->shared_fence))) {
          err = "open-shared-fence";
        }
        if (err.empty() && FAILED(dev5->OpenSharedFence(static_cast<HANDLE>(cur->consumed_fence_nt), __uuidof(ID3D11Fence), (void **) &ns->consumed_fence))) {
          err = "open-consumed-fence";
        }
        if (err.empty()) {
          D3D11_TEXTURE2D_DESC d {};
          ns->tex[0]->GetDesc(&d);
          if (d.Width != (UINT) width || d.Height != (UINT) height || d.Format != DXGI_FORMAT_B8G8R8A8_UNORM) {
            // 協商尺寸改變 → reinit（§C.3：driver generation 改變本身不 reinit）
            BOOST_LOG(warning) << "[VIPLE-VR-CAP] ring "sv << d.Width << 'x' << d.Height << " fmt="sv << (uint32_t) d.Format
                               << " != display "sv << width << 'x' << height << "; reinit"sv;
            return capture_e::reinit;
          }
        }
        if (!err.empty()) {
          if (err != last_open_error) {
            BOOST_LOG(warning) << "[VIPLE-VR-CAP] open gen="sv << cur->generation << " failed: "sv << err;
            last_open_error = err;
          }
          if (dev5 && device->GetDeviceRemovedReason() != S_OK) {
            return capture_e::reinit;
          }
          if (!keepalive(false)) {
            return capture_e::ok;  // 一直開不起來時也要停得下來（§VR-FENCE-LATE；開關關著時這一行沒有作用）
          }
          Sleep(100);
          continue;
        }
        last_open_error.clear();
        ns->src = cur;
        ns->reader.emplace(cur);
        ns->waiter.emplace();
        ns->last_consumed = ns->consumed_fence->GetCompletedValue();
        if (ns->last_consumed == UINT64_MAX) {
          ns->last_consumed = cur->shared_fence_initial;
        }
        ns->reader->set_fence_baseline(ns->last_consumed);
        cs = ns;
        {
          std::lock_guard lk {stats_mtx_};
          stats_.generation = cur->generation;
        }
        // §VR-FENCE-LATE：新 generation 的 ring／fence 都是新的——發布間隔、完成值、卡死／餓死、過載全部重來（退避不動）
        health_gen = cur->generation;
        health_.begin_generation(platf::qpc_ticks_to_ns(platf::qpc_counter()));
        // 開完先「排空」：上一個消費者沒交還的 slot 直接放回（不複製；避免拿到早就過期的幀）。
        // §VR-RING-RELEASE：不能用 read_latest()——停過 1 s 以上的那一筆會被判不合格而不交還，driver 就沒有 slot 可用
        const uint64_t baseline = cs->last_consumed;
        const uint64_t drained = cs->reader->release_latest();
        if (drained) {
          signal_consumed(drained);
          count(&stats_t::released);
        }
        BOOST_LOG(info) << "[VIPLE-VR-CAP] opened gen="sv << cur->generation << " ring="sv << width << 'x' << height
                        << " released="sv << (drained > baseline ? drained - baseline : 0);
      }

      // ── 等下一幀 ─────────────────────────────────────────────────────────────
      const DWORD w = WaitForSingleObject(static_cast<HANDLE>(cs->src->evt_frm), 100);
      if (w != WAIT_OBJECT_0) {
        luma_poll_readback();
        // §VR-RING-RELEASE：100 ms 沒有新幀時，把 ring 裡還沒交還的幀（例：被判不合格）放回，免得 driver 一直沒 slot
        if (const uint64_t f = cs->reader->release_latest()) {
          signal_consumed(f);
          count(&stats_t::released);
        }
        {
          // §VR-FENCE-LATE：沒有影像時也讓最近 1 s 的視窗往前走（過載旗標才清得掉），快照照常更新
          const int64_t idle_qpc = platf::qpc_counter();
          health_.on_idle(platf::qpc_ticks_to_ns(idle_qpc), read_cadence(idle_qpc));
          publish_health(idle_qpc);
          last_push_cb_qpc = idle_qpc;  // 下面兩條路都會呼叫回呼
        }
        const auto now = std::chrono::steady_clock::now();
        if (!vr::bridge::status().hmd_presenting && now - last_black_ >= k_black_interval) {
          if (auto r = push_black(push_captured_image_cb, pull_free_image_cb); r != capture_e::timeout) {
            return r;
          }
          continue;
        }
        if (!push_captured_image_cb(nullptr, false)) {
          return capture_e::ok;
        }
        continue;
      }
      const int64_t evt_qpc = platf::qpc_counter();

      // 下面幾條不交影像就 continue 的路徑都經過 keepalive()（§VR-FENCE-LATE；開關關著時它什麼都不做）：
      // evtFrm 一直有訊號、卻沒有一張走到複製（不合格與過期交錯出現、時間戳寫得太舊）時，舊程式永遠不會呼叫回呼
      vripc_frame_desc_t d {};
      switch (cs->reader->read_latest(d)) {
        case vr::bridge::frame_reader_t::result_e::ok:
          break;
        case vr::bridge::frame_reader_t::result_e::invalid:
          count(&stats_t::invalid);
          if (!keepalive(true)) {
            return capture_e::ok;
          }
          continue;
        case vr::bridge::frame_reader_t::result_e::torn:
          count(&stats_t::torn);
          if (!keepalive(true)) {
            return capture_e::ok;
          }
          continue;
        case vr::bridge::frame_reader_t::result_e::none:
          if (!keepalive(true)) {
            return capture_e::ok;
          }
          continue;
      }
      count(&stats_t::skipped, cs->reader->last_skipped());
      {
        std::lock_guard lk {stats_mtx_};
        if (stats_.first_frame_id == 0) {
          stats_.first_frame_id = d.frame_id;
        }
        stats_.last_frame_id = d.frame_id;
      }

      if (evt_qpc - d.present_qpc > ms_to_qpc(100)) {
        count(&stats_t::stale);
        signal_consumed(d.fence_value);
        if (!keepalive(true)) {
          return capture_e::ok;
        }
        continue;
      }

      // §B.7：CPU 端確認 driver 的 GPU 寫完（不 GPU Wait 對方的 fence，不變式 8）。
      // observed＝等待結束時讀到的完成值（waiter 本來就會讀，這裡只是多帶出來）
      using fence_result_e = vr::bridge::fence_waiter_t::result_e;
      uint64_t observed = 0;
      auto fr = cs->waiter->wait(cs->shared_fence.get(), d.fence_value, fence_wait_ms(client_frame_rate), &observed);
      bool late = false;  ///< §VR-FENCE-LATE：第一段逾時、在等待預算內到值
      bool gen_gone = false;  ///< §VR-FENCE-LATE：繼續等的期間這個 generation 被換掉了
      if (fr != fence_result_e::reached && fr != fence_result_e::lost) {
        if (!cs->first_timeout_logged) {
          // 每個 generation 的第一次逾時記下期望值與當下的完成值（2026-10-09 的事故沒有這兩個數字，只能反推）。
          // 這裡只記數字，等這一張處理完才印（flush_first_timeout）
          cs->first_timeout_logged = true;
          first_timeout.pending = true;
          first_timeout.waiter_error = fr == fence_result_e::error;
          first_timeout.generation = cs->src->generation;
          first_timeout.frame_id = d.frame_id;
          first_timeout.expected = d.fence_value;
          first_timeout.completed = observed;
          first_timeout.waited_qpc = platf::qpc_counter() - evt_qpc;
        }
        if (late_enabled && fr == fence_result_e::timeout) {
          // §VR-FENCE-LATE：fence 是「晚到」不是「不來」。同一條 GPU 命令流裡的 Signal 依序完成，丟掉這一張不會讓下一張
          // 變快，只是把一張馬上就要好的影像丟掉。繼續在 CPU 端等同一個值（不變式 8 不變），到值就照常複製；
          // 從被叫醒起累計超過等待預算才放棄。每 k_late_slice_ms 醒來一次，這個 generation 已經被換掉（拆線、
          // driver 重連）就不必再等。這個迴圈裡不碰 push／pull 回呼。
          const int64_t budget_ns = health_.wait_budget_ns();
          for (;;) {
            const int64_t waited_ns = platf::qpc_ticks_to_ns(platf::qpc_counter() - evt_qpc);
            if (waited_ns >= budget_ns) {
              break;
            }
            const auto slice_ms = (uint32_t) std::clamp<int64_t>((budget_ns - waited_ns + 999'999) / 1'000'000, 1, k_late_slice_ms);
            fr = cs->waiter->wait(cs->shared_fence.get(), d.fence_value, slice_ms, &observed);
            if (fr != fence_result_e::timeout) {
              break;  // 到值、lost，或 waiter 本身出錯（它不會等，再繞只是空轉）
            }
            const auto now_src = vr::bridge::frame_source();
            if (!now_src || now_src->generation != cs->src->generation || !now_src->alive()) {
              gen_gone = true;
              break;
            }
          }
          late = fr == fence_result_e::reached;
        }
        if (fr == fence_result_e::reached || fr == fence_result_e::lost || gen_gone) {
          flush_first_timeout();  // 這一張不走放棄那一支（晚到照收、lost、generation 換掉）：沒有 slot 要先交還，現在就印
        }
      }
      if (fr == fence_result_e::lost) {
        count(&stats_t::fence_lost);
        if (device->GetDeviceRemovedReason() != S_OK) {
          return capture_e::reinit;  // 自己的 device 掉了
        }
        log_teardown("device-lost"sv, d.fence_value, observed, platf::qpc_counter(), 0);
        vr::bridge::request_teardown(cs->src->generation, VRIPC_BYE_DEVICE_LOST);  // driver 端問題 → 新 generation
        count(&stats_t::teardown_requests);
        abandoned_gen = cs->src->generation;
        cs.reset();
        continue;
      }
      if (gen_gone) {
        // 這一張不複製、不算逾時、也不餵健康判定（不算進餓死的計時：這個 generation 本來就要被換掉）。
        // 10 s 行的任何欄位都不計它（每換一次 generation 最多一張）。迴圈開頭會放掉舊的 ring／fence、重開新的。
        continue;
      }
      if (fr != fence_result_e::reached) {
        count(&stats_t::fence_timeout);
        signal_consumed(d.fence_value);  // 不複製，但仍放回 slot
        const int64_t now = platf::qpc_counter();
        flush_first_timeout();  // slot 交還、時刻也讀了之後才印
        // 健康判定：開關關著時只記數（拆線那一行 log 要用），不判定
        const auto verdict = feed(vr::capture::outcome_e::abandoned, d, observed, now - evt_qpc, now);
        if (!late_enabled) {
          // 舊規則（vr_capture_late = disabled）：連續逾時、距第一次逾時滿 1 s 就拆
          if (cs->fence_timeout_since == 0) {
            cs->fence_timeout_since = now;
          } else if (now - cs->fence_timeout_since >= platf::qpc_frequency()) {
            log_teardown("legacy-1s"sv, d.fence_value, observed, now, 0);
            vr::bridge::request_teardown(cs->src->generation, VRIPC_BYE_PROTOCOL_ERROR);  // 連續逾時累計 ≥ 1 s
            count(&stats_t::teardown_requests);
            abandoned_gen = cs->src->generation;
            cs.reset();
          }
          continue;
        }
        if (verdict.teardown != vr::capture::teardown_e::none) {
          // §VR-FENCE-LATE：完成值 3 s 不動（stall）或 5 s 沒有一張複製成功（starve），而且過了退避期。
          // BYE 代碼沿用 PROTOCOL_ERROR（driver 不必改）；下一次最早 nextAllowedMs 之後才會再拆。
          log_teardown(vr::capture::teardown_name(verdict.teardown), d.fence_value, observed, now, verdict.allowed_in_ns);
          vr::bridge::request_teardown(cs->src->generation, VRIPC_BYE_PROTOCOL_ERROR);
          count(&stats_t::teardown_requests);
          abandoned_gen = cs->src->generation;
          cs.reset();
          continue;
        }
        if (verdict.deferred != vr::capture::teardown_e::none && !cs->deferred_logged) {
          cs->deferred_logged = true;  // 每個 generation 只印一次
          BOOST_LOG(info) << "[VIPLE-VR-CAP] teardown deferred gen="sv << cs->src->generation << " why="sv << vr::capture::teardown_name(verdict.deferred)
                          << " allowedInMs="sv << verdict.allowed_in_ns / 1'000'000 << " backoffStep="sv << health_.backoff().step;
        }
        publish_health(now);
        // 放棄可以連續很久（判定成立前 3～5 s、退避期內最長 30 s），這條路徑沒有影像可交：定期讓 captureThread 檢查停止。
        // 已經離開等 fence 的迴圈，slot 也交還了
        if (!keepalive(false)) {
          return capture_e::ok;
        }
        continue;
      }
      cs->fence_timeout_since = 0;
      const int64_t fence_qpc = platf::qpc_counter();  // fence 到值的時刻（fenceWait 的終點）

      // 影像時間只換算一次：下面的提早丟判斷和交給 encoder 的 frame_timestamp 用同一個值（S1-01 修正後的換算）
      const auto frame_ts = frame_timestamp_from_qpc(d.present_qpc);

      // §PERF-1113：§VR-RATE-AUTO 半速時，編碼執行緒本來就會把一半的影像丟掉（rate_skip_image），但那是在整張複製、
      // 交接、把它叫醒之後。這裡在複製之前用它發布的分頻與「上一張確定要編的影像時間」（video.h）套同一條規則
      // （距上一張送出不到 (2·div−1)/2 個週期就丟；§REVIEW-1111 的時間判斷，不數張數）：會被丟的這一張只交還 slot。
      // 發布值只會比編碼執行緒手上的舊、不會比它新，所以這裡丟的一定是它也會丟的；讀到舊值就照常複製交給它判斷。
      // 全速（div ≤ 1）或沒有編碼執行緒在發布（selftest、探測）時這一段不會成立。
      // 位置在等完 fence 之後：健康判定、過載旗標、回聲年齡照樣每一張都餵，和之前相同；少的只有複製與交接。
      if (const int rate_div = ::video::vr_rate_pub_div.load(std::memory_order_relaxed); rate_div > 1 && client_frame_rate > 0) {
        const int64_t last_sent_ns = ::video::vr_rate_pub_last_sent_ns.load(std::memory_order_relaxed);
        const int64_t img_ns = std::chrono::duration_cast<std::chrono::nanoseconds>(frame_ts.time_since_epoch()).count();
        const int64_t cap_period_ns = 1'000'000'000ll / client_frame_rate;
        if (last_sent_ns != 0 && img_ns > 0 && img_ns - last_sent_ns < cap_period_ns * (2 * (int64_t) rate_div - 1) / 2) {
          signal_consumed(d.fence_value);  // 不複製，slot 立刻交還 driver
          ++rate_dropped;
          const int64_t drop_qpc = platf::qpc_counter();
          feed(late ? vr::capture::outcome_e::late : vr::capture::outcome_e::on_time, d, observed, fence_qpc - evt_qpc, drop_qpc);
          publish_health(drop_qpc);
          if (kick_echo) {
            if (const int64_t pub = cs->reader->last_echo_published_qpc(); pub != 0 && d.present_qpc > pub) {
              vr::bridge::report_echo_age(cs->src->generation, d.present_qpc, d.present_qpc - pub);
            }
          }
          if (!keepalive(false)) {
            return capture_e::ok;
          }
          continue;
        }
      }

      std::shared_ptr<platf::img_t> img_base;
      if (!pull_free_image_cb(img_base)) {
        signal_consumed(d.fence_value);
        return capture_e::ok;
      }
      if (complete_img(img_base.get(), false)) {
        signal_consumed(d.fence_value);
        return capture_e::error;
      }
      auto img = static_cast<img_d3d_t *>(img_base.get());
      {
        texture_fence_helper fence_helper(device_ctx4.get(), img);
        if (!fence_helper.arm()) {
          signal_consumed(d.fence_value);
          return capture_e::error;
        }
        device_ctx->CopyResource(img->capture_texture.get(), cs->tex[d.tex_idx].get());
        luma_maybe_copy(cs->tex[d.tex_idx].get());  // §VR-COMPAT：要在 signal_consumed 之前、只拷 8 列進 staging（不 stall）
        if (rawdump_) {
          rawdump_copy(cs->tex[d.tex_idx].get(), d.frame_id);  // §VR-RAWDUMP：要在 signal_consumed 之前（driver 之後才會覆寫這一張）
        }
        // 解構時 Signal(capture_fence, ++fence_value)：encoder 端以 GPU Wait 自己行程的這個 fence（同行程，允許）
      }
      signal_consumed(d.fence_value);  // 含 Flush：CopyResource 與兩個 Signal 一起送出
      img->blank = false;
      if (rawdump_) {
        rawdump_after_frame(cs->tex[d.tex_idx].get());
      }

      ::video::vr_frame_meta_t meta {};
      meta.valid = (d.flags & VRIPC_FRM_POSE_VALID) != 0;
      meta.echoSampleId = d.echo_sample_id;
      std::copy(std::begin(d.render_pos), std::end(d.render_pos), std::begin(meta.pos));
      std::copy(std::begin(d.render_rot), std::end(d.render_rot), std::begin(meta.rot));
      meta.flags = (uint8_t) (d.flags & 0x6Fu);  // VIPLE_VR_FF_* 與 VRIPC_FRM_* 的低位相同；0x6F 保留 0x40 (FOVEATED)；SPACE_DELTA（0x100）只供診斷
      meta.foveated = (d.flags & VRIPC_FRM_FOVEATED) != 0;
      std::memcpy(meta.fovea_centre, d.fovea_centre, sizeof(meta.fovea_centre));
      meta.layout_epoch = d.layout_epoch;
      meta.space_epoch = d.space_epoch;
      meta.frame_id = d.frame_id;
      meta.present_qpc = d.present_qpc;

      // §VR-GAME-MV（M-MV1）：在確定要編碼此筆 driver frame 之後、push 之前執行 MV 配對、複製與壓縮。
      // 未啟用或無外掛連線時，vr::mv_bridge::is_active() 僅為一次 inline atomic 讀取（零成本）。
      if (mvdump_) {
        mvdump_->on_frame_seen(platf::qpc_counter());
      }
      if (vr::mv_bridge::is_active()) {
        const int64_t mv_t0 = platf::qpc_counter();
        const int64_t freq = platf::qpc_frequency();
        const int64_t vsync_ticks = period_qpc > 0 ? period_qpc : (freq / 90);

        std::array<vrmv_desc_t, VRMV_SLOTS> mv_descs {};
        size_t mv_count = 0;
        uint64_t last_wi = 0;
        int64_t writer_hb = 0;
        if (vr::mv_bridge::snapshot_latest(mv_descs, mv_count, &last_wi, &writer_hb)) {
          vrmv_writer_block_t wb_now {};
          vr::mv_bridge::read_writer_block(wb_now, nullptr);
          auto match = vr::mv_pair::match_mv_frame(
            mv_descs.data(),
            mv_count,
            d.present_qpc,
            last_matched_mv_frame_id_,
            vsync_ticks,
            freq,
            wb_now.pending_mv_frame_id,
            wb_now.pending_gpu_done_qpc
          );

          // 不再輪詢等待：配對改成「driver Present 之前 GPU 已做完的最新一筆」（vr_mv_pair.cpp），
          // 那一筆在 Present 時一定已發布（GPU 完成到發布約 80 µs，合成本身就比這久），等也等不到別的。
          const int64_t mv_t_waited = platf::qpc_counter();
          const double wait_us = freq > 0 ? static_cast<double>(mv_t_waited - mv_t0) * 1e6 / static_cast<double>(freq) : 0.0;
          if (!mv_window_) {
            mv_window_ = std::make_shared<mv_window_stats_t>();
            mv_window_->reserve();
          }
          auto &mw = *mv_window_;
          ++mw.total;
          mw.wait_us.push_back(wait_us);

          if (match.hit) {
            if (!mv_encoder_) {
              mv_encoder_ = std::make_shared<mv_encoder_t>();
            }
            auto &enc = *mv_encoder_;
            std::vector<uint8_t> buf = enc.take_buffer();
            const int64_t mv_t_copy0 = platf::qpc_counter();
            if (!vr::mv_bridge::copy_payload(match.matched, buf.data(), buf.size())) {
              ++mw.miss_torn;
              enc.give_back(std::move(buf));
            } else {
              const int64_t mv_t_copy1 = platf::qpc_counter();
              const double copy_us = freq > 0 ? static_cast<double>(mv_t_copy1 - mv_t_copy0) * 1e6 / static_cast<double>(freq) : 0.0;
              last_matched_mv_frame_id_ = match.matched.mv_frame_id;

              uint8_t codec_flags = ((match.matched.flags & VRMV_F_HAS_DEPTH) != 0) ? vr::mv_codec::k_flag_has_depth : 0u;
              if ((match.matched.flags & VRMV_F_RESET) != 0) {
                codec_flags |= vr::mv_codec::k_flag_reset;
              }
              // §VR-GAME-MV-GAIN（M-MV2 實測後）：外掛送的是「一個遊戲幀」的位移，頭盔的補幀以「一個串流幀」外插。
              // Palworld 卡 GPU 時遊戲 ~30 fps、串流 72 Hz，直接用會外插過頭約 2.4 倍；反過來遊戲比串流快時
              // （半速跳幀）一個串流幀跨好幾個遊戲幀。兩個週期都用實測的移動平均，換算倍數＝串流幀週期／遊戲幀週期，
              // 量化前乘上去，送出的 frameStep 固定 1（頭盔不再乘）。
              {
                const int64_t ticks = d.present_qpc - mv_last_encoded_present_;
                if (mv_last_encoded_present_ != 0 && ticks > 0 && ticks < freq / 5) {
                  mv_stream_period_ = mv_stream_period_ > 0.0 ? (mv_stream_period_ * 7.0 + (double) ticks) / 8.0 : (double) ticks;
                }
                const uint64_t did = match.matched.mv_frame_id - mv_last_gain_frame_id_;
                const int64_t gticks = match.matched.game_present_qpc - mv_last_gain_present_;
                if (mv_last_gain_frame_id_ != 0 && did >= 1 && did <= 8 && gticks > 0 && gticks < freq / 4) {
                  const double per = (double) gticks / (double) did;
                  mv_game_period_ = mv_game_period_ > 0.0 ? (mv_game_period_ * 7.0 + per) / 8.0 : per;
                }
                mv_last_gain_frame_id_ = match.matched.mv_frame_id;
                mv_last_gain_present_ = match.matched.game_present_qpc;
              }
              float mv_gain = 1.0f;
              if (mv_stream_period_ > 0.0 && mv_game_period_ > 0.0) {
                mv_gain = (float) std::clamp(mv_stream_period_ / mv_game_period_, 0.1, 4.0);
              }
              mw.gain_sum += mv_gain;
              auto job = std::make_shared<::video::vr_game_mv_job_t>();
              if (!enc.submit(job, match.matched, std::move(buf), mv_gain)) {
                ++mw.miss_enc_busy;  // 背景執行緒落後（佇列滿）：這張不帶 MV
              } else {
                meta.game_mv = job;
                meta.game_mv_meta.mv_frame_id = match.matched.mv_frame_id;
                meta.game_mv_meta.game_present_qpc = match.matched.game_present_qpc;
                uint16_t tx_w = 0, tx_h = 0;  // 實際傳出去的網格（codec v2 是 1/16），不是外掛的 1/8
                vr::mv_codec::output_grid_dims(match.matched, tx_w, tx_h);
                meta.game_mv_meta.grid_w = tx_w;
                meta.game_mv_meta.grid_h = tx_h;
                meta.game_mv_meta.k_step = 1;  // 已換算成每個串流幀的位移（§VR-GAME-MV-GAIN）；統計仍記 match.k_step
                // 倍數也送給頭盔（分片頭的 gainQ10）：頭盔的 HUD 保護要拿位移去對上一張畫面，重送的舊遊戲幀到這一張之間
                // 物體其實動了一整個遊戲幀的量（位移／倍數）；之後「重送幀續推」也要用。頭部轉動的扣除不必換算
                // （重送幀的姿態每張都更新，本來就是一個串流幀的量）
                meta.game_mv_meta.gain_q10 = (uint16_t) std::clamp(std::lround(mv_gain * 1024.0f), 1L, 65535L);
                meta.game_mv_meta.flags = codec_flags;
                meta.game_mv_meta.desc_flags = match.matched.flags;

                ++mw.hits;
                mw.copy_compress_us.push_back(copy_us);
                if (match.k_step >= 1 && match.k_step <= 4) {
                  ++mw.k_step_counts[match.k_step - 1];
                }

                if (mvdump_ && !mvdump_->done) {
                  mvdump_t::item_t dump_item {};
                  dump_item.driver_frame_id = d.frame_id;
                  dump_item.present_qpc = d.present_qpc;
                  dump_item.mv_frame_id = match.matched.mv_frame_id;
                  dump_item.game_present_qpc = match.matched.game_present_qpc;
                  dump_item.delta_us = freq > 0 ? static_cast<double>(d.present_qpc - match.matched.game_present_qpc) * 1e6 / static_cast<double>(freq) : 0.0;
                  dump_item.k_step = match.k_step;
                  dump_item.grid_w = meta.game_mv_meta.grid_w;
                  dump_item.grid_h = meta.game_mv_meta.grid_h;
                  dump_item.flags = codec_flags;
                  dump_item.desc_flags = match.matched.flags;
                  dump_item.job = job;
                  mvdump_->enqueue_if_active(mv_t_copy1, std::move(dump_item));
                }
              }
            }
          } else {
            switch (match.miss_reason) {
              case vr::mv_pair::miss_reason_e::no_data:
                ++mw.miss_no_data;
                break;
              case vr::mv_pair::miss_reason_e::too_old:
                ++mw.miss_too_old;
                break;
              case vr::mv_pair::miss_reason_e::too_new:
                ++mw.miss_too_new;
                break;
              case vr::mv_pair::miss_reason_e::missing_eye:
                ++mw.miss_eye_incomplete;
                break;
              case vr::mv_pair::miss_reason_e::already_used:
                ++mw.miss_already_used;
                // §VR-GAMEMV-HOLD：這一張串流幀是重送的舊遊戲幀，送 12 B 標頭標記與目前倍數給頭盔續推
                meta.game_mv_meta.repeat_marker = true;
                if (mv_stream_period_ > 0.0 && mv_game_period_ > 0.0) {
                  const float mv_gain = (float) std::clamp(mv_stream_period_ / mv_game_period_, 0.1, 4.0);
                  meta.game_mv_meta.gain_q10 = (uint16_t) std::clamp(std::lround(mv_gain * 1024.0f), 1L, 65535L);
                } else {
                  meta.game_mv_meta.gain_q10 = 0;
                }
                break;
              case vr::mv_pair::miss_reason_e::torn:
                ++mw.miss_torn;
                break;
              case vr::mv_pair::miss_reason_e::pending:
                ++mw.miss_pending;
                break;
              default:
                break;
            }
          }
        }
      }

      mv_last_encoded_present_ = d.present_qpc;  // §VR-GAME-MV-GAIN：每一張送進編碼器的都算（不論有沒有 MV）
      img->vr = meta;
      img->frame_timestamp = frame_ts;  // S1-01 修正後的換算（§PERF-1113：上面已經換算過，同一個值）

      vripc_consume_status_t status {};
      {
        std::lock_guard lk {stats_mtx_};
        ++stats_.copied;
        ++window_.copied;
        status.frames_copied = stats_.copied;
        status.frames_skipped_latest = stats_.skipped;
        status.frames_fence_timeout = stats_.fence_timeout;
        status.frames_invalid = stats_.invalid;
        status.frames_device_lost = stats_.fence_lost;
      }
      status.last_consumed_fence = cs->last_consumed;
      status.last_consumed_frame_id = d.frame_id;
      cs->reader->publish_consume(status);

      if (!live_logged_) {
        live_logged_ = true;
        remember_last_vr_adapter(adesc);
        BOOST_LOG(info) << "[VIPLE-VR-CAP] first frame gen="sv << cs->src->generation << " frame_id="sv << d.frame_id;
      }

      const int64_t push_qpc = platf::qpc_counter();
      int64_t echo_age_qpc = 0;  ///< 這一張的回聲年齡（0＝沒有對到姿態）
      if (const int64_t pub = cs->reader->last_echo_published_qpc(); pub != 0 && d.present_qpc > pub) {
        echo_age_qpc = d.present_qpc - pub;
      }
      const bool keep_going = push_captured_image_cb(std::move(img_base), true);
      last_push_cb_qpc = push_qpc;
      // §VR-FENCE-LATE：這個功能加的量測與健康判定全部放在交出影像之後——準時那條路徑在 push 之前只多讀一次時鐘
      // （fence_qpc）。新的樣本另開一個鎖區段記（配置記憶體也在這裡，不在 push 之前）。
      // §PERF-1113：evtToPush／presentToPush／echoAge 的樣本原本在 push 之前另一個鎖區段記，併到這裡——
      // 數值在 push 之前就量好了（push_qpc、echo_age_qpc），只是寫進向量的動作挪到交出影像之後，少一次上鎖。
      {
        std::lock_guard lk {stats_mtx_};
        const double e = qpc_to_ms(push_qpc - evt_qpc);
        const double p = qpc_to_ms(push_qpc - d.present_qpc);
        window_.evt_to_push_ms.push_back(e);
        window_.present_to_push_ms.push_back(p);
        if (echo_age_qpc > 0) {
          window_.echo_age_ms.push_back(qpc_to_ms(echo_age_qpc));
        }
        if (stats_.evt_to_push_ms.size() < k_stats_samples_max) {
          stats_.evt_to_push_ms.push_back(e);
          stats_.present_to_push_ms.push_back(p);
        }
        const double fw = qpc_to_ms(fence_qpc - evt_qpc);
        const double pf = qpc_to_ms(fence_qpc - d.present_qpc);
        const bool over_period = period_qpc > 0 && fence_qpc - evt_qpc >= period_qpc;
        window_.fence_wait_ms.push_back(fw);
        window_.present_to_fence_ms.push_back(pf);
        window_.late += late ? 1 : 0;
        window_.over_period += over_period ? 1 : 0;
        // 這四個 §VR-FENCE-LATE 欄位只記在 10 秒窗（log 用）：累計那一份（stats_）沒有人讀（selftest 只看
        // copied／evt_to_push_ms 等），不再寫
      }
      // 複製成功的影像不會觸發拆線，回覆只可能帶「退避歸零」（feed 裡印）
      feed(late ? vr::capture::outcome_e::late : vr::capture::outcome_e::on_time, d, observed, fence_qpc - evt_qpc, push_qpc);
      publish_health(push_qpc);
      // §VR-DIRECT-KICK：這一張的回聲年齡（上面算給 10 s 行的同一個數）交給 bridge 的偵測器，同樣放在交出影像之後。
      // bridge 那一頭只在這個 generation 的偵測器會動作時才收，其餘時候是一次 atomic 比對
      if (kick_echo && echo_age_qpc > 0) {
        vr::bridge::report_echo_age(cs->src->generation, d.present_qpc, echo_age_qpc);
      }
      luma_poll_readback();
      if (!keep_going) {
        return capture_e::ok;
      }
    }
  }
  /**
   * @brief M1b V5（§S1-13）：給 vr_platform 的環境探測與編排器用的 K22 adapter 規則（與擷取端同一套）。
   * @return 挑到候選時寫入 out 並回 true；沒有可用候選時回 false 並填入 why。
   */
  bool vr_pick_adapter_luid(LUID &out, std::string &why) {
    auto a = pick_vr_adapter(why);
    if (!a) {
      return false;
    }
    DXGI_ADAPTER_DESC1 desc {};
    if (FAILED(a->GetDesc1(&desc))) {
      why = "GetDesc1 failed";
      return false;
    }
    out = desc.AdapterLuid;
    return true;
  }

  namespace {
    /// UMD 驅動版本（a.b.c.d）；問不到時空字串
    std::string umd_version(IDXGIAdapter1 *a) {
      LARGE_INTEGER v {};
      if (FAILED(a->CheckInterfaceSupport(__uuidof(IDXGIDevice), &v))) {
        return {};
      }
      return std::format("{}.{}.{}.{}", HIWORD(v.HighPart), LOWORD(v.HighPart), HIWORD(v.LowPart), LOWORD(v.LowPart));
    }

    /**
     * @brief §LAUNCH-FAST：全部硬體顯示卡的指紋（廠商、型號、子系統、修訂版、驅動版本、有沒有接輸出）。只列舉、不建 D3D11 device，幾毫秒。
     * @param with_luid 行程內比對用（LUID 開機後才固定，換兩張同型號卡的輸出也看得出來）；落地檔用的不含 LUID
     * @param luid_low／luid_high 不是 nullptr 時，順便找這張卡的身分（含名稱）寫進 *identity
     */
    std::string adapter_topology(IDXGIFactory1 *f, bool with_luid, const LUID *want = nullptr, std::string *identity = nullptr) {
      std::string out;
      adapter_t::pointer p {};
      for (UINT i = 0; SUCCEEDED(f->EnumAdapters1(i, &p)) && p; ++i) {
        adapter_t a {p};
        DXGI_ADAPTER_DESC1 d {};
        if (FAILED(a->GetDesc1(&d)) || (d.Flags & DXGI_ADAPTER_FLAG_SOFTWARE) || d.VendorId == 0x1414) {
          continue;
        }
        IDXGIOutput *o = nullptr;
        const bool has_output = SUCCEEDED(a->EnumOutputs(0, &o)) && o;
        if (o) {
          o->Release();
        }
        const auto base = std::format("{:04x}:{:04x}:{:08x}:{:x}:{}", d.VendorId, d.DeviceId, d.SubSysId, d.Revision, umd_version(a.get()));
        if (!out.empty()) {
          out += '|';
        }
        if (with_luid) {
          out += std::format("{:08x}{:08x}:", (uint32_t) d.AdapterLuid.HighPart, d.AdapterLuid.LowPart);
        }
        out += base;
        out += has_output ? ":o1" : ":o0";
        if (want && identity && d.AdapterLuid.LowPart == want->LowPart && d.AdapterLuid.HighPart == want->HighPart) {
          *identity = base + ':' + utf_utils::to_utf8(d.Description);
        }
      }
      return out;
    }
  }  // namespace

  /**
   * @brief vr_pick_adapter_luid() 的快取版：上一次成功選到之後 DXGI 的 adapter 列舉沒變過（IDXGIFactory1::IsCurrent）、
   *        `adapter_name` 也沒改，就直接回上一次的 LUID。原本只給編排器閒置時每 60 秒的例行探測用——完整重選要對每張
   *        硬體顯示卡建一次 D3D11 device（host 兩張卡約 0.2～0.45 秒），host 開著就是一天 1,440 次。
   *        §LAUNCH-FAST（12-13）：沒有 session config 時 VR 的編碼器探測（display_vr_t::init、探測快取的鍵）也走這裡，
   *        所以另外比對「全部硬體卡＋哪幾張接著輸出」的指紋（只列舉、不建 device）：螢幕改接到另一張卡、驅動更新，
   *        IsCurrent 不一定看得出來，指紋看得出來，不同就照舊完整重選。PRECHECK、selftest 不走這裡。
   *        只快取成功的結果：選不出來（沒有可用候選）時每次重選。
   */
  bool vr_pick_adapter_luid_cached(LUID &out, std::string &why) {
    struct cache_t {
      std::mutex mtx;  // 只保護這份快取，不和任何 display 物件共用
      factory1_t factory;  // 只拿來問 IsCurrent()：在選擇之前建立，選擇期間的變動下一次也看得到
      std::string adapter_name;  // 選的時候的 config::video.adapter_name
      std::string topology;  // 選的時候的 adapter_topology(with_luid=true)
      LUID luid {};
      bool valid = false;
    };
    static cache_t cache;

    std::lock_guard lk {cache.mtx};
    std::string topology;
    {
      factory1_t f;
      if (SUCCEEDED(CreateDXGIFactory1(IID_IDXGIFactory1, (void **) &f))) {
        topology = adapter_topology(f.get(), true);
      }
    }
    if (cache.valid && cache.factory && cache.factory->IsCurrent() && cache.adapter_name == config::video.adapter_name && !topology.empty() && cache.topology == topology) {
      out = cache.luid;
      return true;
    }

    cache.valid = false;
    cache.factory.reset();
    if (FAILED(CreateDXGIFactory1(IID_IDXGIFactory1, (void **) &cache.factory))) {
      cache.factory.release();  // 建不出來就沒有東西可以問「變了沒」：這次照選、不存
    }
    LUID luid {};
    if (!vr_pick_adapter_luid(luid, why)) {
      return false;
    }
    out = luid;
    if (cache.factory && !topology.empty()) {
      cache.luid = luid;
      cache.adapter_name = config::video.adapter_name;
      cache.topology = std::move(topology);
      cache.valid = true;
    }
    return true;
  }

  // ───────────────────────── §VR-NETBENCH：片段擷取 ─────────────────────────

  display_vr_clip_t::display_vr_clip_t() = default;

  display_vr_clip_t::~display_vr_clip_t() {
    for (auto *k : kmutex_) {
      if (k) {
        k->Release();
      }
    }
    kmutex_.clear();
  }

  int display_vr_clip_t::init(const ::video::config_t &config) {
    if (config.width <= 0 || config.height <= 0 || config.framerate <= 0) {
      BOOST_LOG(error) << "[VIPLE-VR-NETBENCH] init: invalid shape "sv << config.width << 'x' << config.height << '@' << config.framerate;
      return -1;
    }
    std::string why;
    adapter = pick_vr_adapter(why);
    if (!adapter) {
      BOOST_LOG(error) << "[VIPLE-VR-NETBENCH] no adapter: "sv << why;
      return -1;
    }
    if (FAILED(CreateDXGIFactory1(IID_IDXGIFactory1, (void **) &factory))) {
      BOOST_LOG(error) << "[VIPLE-VR-NETBENCH] init: CreateDXGIFactory1 failed"sv;
      return -1;
    }
    width = config.width;
    height = config.height;
    env_width = width;
    env_height = height;
    offset_x = 0;
    offset_y = 0;
    width_before_rotation = width;
    height_before_rotation = height;
    display_rotation = DXGI_MODE_ROTATION_IDENTITY;
    capture_format = DXGI_FORMAT_B8G8R8A8_UNORM;
    display_refresh_rate = DXGI_RATIONAL {(UINT) config.framerate, 1};
    display_refresh_rate_rounded = config.framerate;
    client_frame_rate = config.framerate;
    client_frame_rate_strict = {0, 0};
    framerate_ = config.framerate;
    if (init_device(adapter.get()) || configure_frame_latency()) {
      return -1;
    }
    if (!device_ctx4 || !timer || !*timer) {
      BOOST_LOG(error) << "[VIPLE-VR-NETBENCH] init: device context 4 / timer unavailable"sv;
      return -1;
    }
    DXGI_ADAPTER_DESC desc {};
    adapter->GetDesc(&desc);

    const auto path = ::vr::netbench_clip_path();
    clip_ = vr_clip_source_t::open(desc.AdapterLuid, path.wstring(), (uint32_t) width, (uint32_t) height);
    if (!clip_) {
      BOOST_LOG(error) << "[VIPLE-VR-NETBENCH] could not open the clip "sv << path.string();
      return -1;
    }
    device1_t dev1;
    if (FAILED(device->QueryInterface(__uuidof(ID3D11Device1), (void **) &dev1))) {
      BOOST_LOG(error) << "[VIPLE-VR-NETBENCH] ID3D11Device1 not available"sv;
      return -1;
    }
    // 背景解碼輪替寫 ring_size() 張共享貼圖；這裡依序讀（第 k 張讀 slot k % ring），倒帶的停頓被已經解好的幾張吸收
    for (int i = 0; i < clip_->ring_size(); ++i) {
      ID3D11Texture2D *tex = nullptr;
      HRESULT hr = dev1->OpenSharedResource1(clip_->shared_handle(i), __uuidof(ID3D11Texture2D), (void **) &tex);
      if (FAILED(hr) || !tex) {
        BOOST_LOG(error) << "[VIPLE-VR-NETBENCH] OpenSharedResource1 failed 0x"sv << std::format("{:08x}", (unsigned) hr);
        return -1;
      }
      shared_.emplace_back(tex);
      IDXGIKeyedMutex *km = nullptr;
      hr = tex->QueryInterface(__uuidof(IDXGIKeyedMutex), (void **) &km);
      if (FAILED(hr) || !km) {
        BOOST_LOG(error) << "[VIPLE-VR-NETBENCH] keyed mutex not available 0x"sv << std::format("{:08x}", (unsigned) hr);
        return -1;
      }
      kmutex_.push_back(km);
    }
    BOOST_LOG(info) << "[VIPLE-VR-NETBENCH] capture init adapter="sv << utf_utils::to_utf8(desc.Description) << " size="sv << width << 'x' << height << '@'
                    << framerate_ << " clip="sv << clip_->clip_width() << 'x' << clip_->clip_height() << '@' << std::format("{:.2f}", clip_->clip_fps());
    return 0;
  }

  capture_e display_vr_clip_t::capture(const push_captured_image_cb_t &push_captured_image_cb, const pull_free_image_cb_t &pull_free_image_cb, bool *) {
    DXGI_ADAPTER_DESC adesc {};
    adapter->GetDesc(&adesc);
    gpu_priority_guard prio {adesc.AdapterLuid, adesc.VendorId};

    using clk = std::chrono::steady_clock;
    const double nominal_ns = 1e9 / (double) framerate_;
    auto next = clk::now();
    auto last_log = next;
    uint64_t pushed = 0, late = 0, busy = 0;
    uint64_t slot_seq = 0;
    int32_t ppm = 0;
    while (true) {
      // 頭盔的節拍回授（LATCH → ppm／burst）：和 driver 的虛擬 vsync 同一套算法，只是由這裡照著調週期
      ppm = ::vr::bridge::pacing_ppm_now();
      const auto period = std::chrono::nanoseconds {(int64_t) (nominal_ns * (1.0 + (double) ppm * 1e-6))};
      const auto now = clk::now();
      if (next > now) {
        timer->sleep_for(next - now);
      } else if (now - next > 2 * period) {
        ++late;
        next = now;  // 落後太多（解碼卡住等）就重新對齊，不連續補送
      }
      next += period;

      if (clip_->failed()) {
        BOOST_LOG(error) << "[VIPLE-VR-NETBENCH] clip decoder gave up; stopping"sv;
        return capture_e::error;
      }

      std::shared_ptr<platf::img_t> img_base;
      if (!pull_free_image_cb(img_base)) {
        return capture_e::ok;
      }
      if (complete_img(img_base.get(), false)) {
        return capture_e::error;
      }
      auto img = static_cast<img_d3d_t *>(img_base.get());
      const size_t slot = (size_t) (slot_seq % kmutex_.size());
      if (kmutex_[slot]->AcquireSync(1, 100) != S_OK) {  // WAIT_TIMEOUT 也是成功碼，要比 S_OK
        ++busy;  // 背景解碼還沒解好這一張（理論上只有倒帶連續卡住才會）：這一格不出，下一格再試同一個 slot
        continue;
      }
      ++slot_seq;
      {
        texture_fence_helper fence_helper(device_ctx4.get(), img);
        if (!fence_helper.arm()) {
          kmutex_[slot]->ReleaseSync(0);
          return capture_e::error;
        }
        device_ctx->CopyResource(img->capture_texture.get(), shared_[slot].get());
      }
      device_ctx->Flush();
      kmutex_[slot]->ReleaseSync(0);
      img->blank = false;

      // 每張帶出幀當下最新的頭部姿態（遊戲畫面帶的是遊戲那一格用的姿態；這裡等於遊戲算圖不花時間）
      const int64_t present_qpc = platf::qpc_counter();
      ::video::vr_frame_meta_t meta {};
      if (const auto st = ::vr::active()) {
        if (const auto sample = st->snapshot()) {
          meta.valid = true;
          meta.echoSampleId = sample->sample_id;
          std::copy(std::begin(sample->pos), std::end(sample->pos), std::begin(meta.pos));
          std::copy(std::begin(sample->rot), std::end(sample->rot), std::begin(meta.rot));
          meta.space_epoch = sample->space_epoch;
          meta.flags = VIPLE_VR_FF_POSE_VALID | VIPLE_VR_FF_ECHO_MATCHED;
        }
      }
      if (!meta.valid) {
        meta.flags = VIPLE_VR_FF_POSE_FALLBACK;
      }
      meta.layout_epoch = 1;
      meta.frame_id = ++frame_id_;
      meta.present_qpc = present_qpc;
      img->vr = meta;
      img->frame_timestamp = frame_timestamp_from_qpc(present_qpc);

      ++pushed;
      const auto now2 = clk::now();
      if (now2 - last_log >= std::chrono::seconds(10)) {
        BOOST_LOG(info) << "[VIPLE-VR-NETBENCH] 10s: pushed="sv << pushed << " late="sv << late << " notReady="sv << busy
                        << " decodeMaxMs="sv << std::format("{:.1f}", clip_->decode_ms_max_and_reset()) << " ppm="sv << ppm << " clipLoops="sv << clip_->loops()
                        << " clipPosMs="sv << clip_->position_ms();
        last_log = now2;
        pushed = late = busy = 0;
      }
      if (!push_captured_image_cb(std::move(img_base), true)) {
        return capture_e::ok;
      }
    }
  }

}  // namespace platf::dxgi

namespace platf {
  bool vr_probe_pick_luid(uint32_t &low, int32_t &high) {
    LUID l {};
    std::string why;
    if (!dxgi::vr_pick_adapter_luid_cached(l, why)) {
      return false;
    }
    low = l.LowPart;
    high = l.HighPart;
    return true;
  }

  bool vr_probe_adapter_identity(uint32_t low, int32_t high, std::string &adapter, std::string &gpus) {
    dxgi::factory1_t f;
    if (FAILED(CreateDXGIFactory1(IID_IDXGIFactory1, (void **) &f))) {
      return false;
    }
    const LUID want {low, high};
    adapter.clear();
    gpus = dxgi::adapter_topology(f.get(), false, &want, &adapter);
    return !adapter.empty() && !gpus.empty();
  }
}  // namespace platf
