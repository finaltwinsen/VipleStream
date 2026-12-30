/**
 * @file src/vr/vr_dualgpu_negotiate.h
 * @brief §DUAL-RULES（2026-12-17）/launch、/resume 協商時「這一場用一張還是兩張卡」的整段判斷：蒐集輸入的順序、失敗紀錄、
 *        Windows 的 runtime 路徑，最後交給 vr_dualgpu_decision.h 的 decide()。不依賴 server 全域狀態（系統查詢由呼叫端以函式
 *        提供），單元測試直接打（tests/unit/test_vr_dualgpu_exclude.cpp、test_vr_dualgpu_win.cpp）。
 *
 * 為什麼獨立成一個檔：AV1 的預判（「改成 HEVC 會不會用兩張卡」）與正式判斷原本在 nvhttp.cpp 各組一份輸入，兩份不一致時
 * 「啟用」會停在 AV1 單卡。現在兩處都呼叫 evaluate()，只差 hevc 這個參數。
 */
#pragma once

// standard includes
#include <functional>
#include <string>

// local includes
#include "src/vr/vr_compat.h"
#include "src/vr/vr_dualgpu_decision.h"
#include "src/vr/vr_win_runtime_policy.h"

namespace vr::dualgpu {

  struct negotiate_env_t {
    /// 協商一開始就知道的：client、設定、遊戲。hevc、gpus_*、failed_*、platform_* 由 evaluate() 填
    decision_inputs_t base;
    bool linux_host = false;
    ::vr::compat::ladder_ctx_t records;  ///< 這款遊戲的相容性紀錄（client_on 由 evaluate() 照 base.client_mode 填）
    /// 查兩張卡（NVML）。只有前面的條件都成立才呼叫
    std::function<pair_state_t()> query_gpus;
    /// Windows：以一卡一眼的條件問 runtime 路徑收不收這一場（會讀遊戲資料夾）。只有其他條件都成立才呼叫
    std::function<::vr::win_runtime::decision_t(bool hevc)> query_runtime;
    /// §VR-DUAL-AV1：需要區分 dual_av1 時使用（有設定就優先於 query_runtime）
    std::function<::vr::win_runtime::decision_t(bool hevc, bool dual_av1)> query_runtime_codec;
    /// §AUTO-ALL，Linux：「自動」碰到沒有已知設定的遊戲時，問這款遊戲放不放得了我們的 layer（反作弊；會列遊戲資料夾的檔名）。
    /// 只有其他條件都成立才呼叫。Windows 的反作弊由 query_runtime 擋；「啟用」是使用者的選擇，Linux 照舊不問
    std::function<::vr::win_runtime::decision_t()> query_linux_game;
    /// §VR-DUAL-AUTO：現在環境的指紋裡「協商就知道」的部分（build id、面板 Hz、協商每眼尺寸，由呼叫端填）。
    /// 兩張卡名稱與驅動版本 evaluate() 查完顯示卡後自己補上；has_fp_context=false＝不看量測紀錄（舊呼叫端）
    fingerprint_t fp_context;
    bool has_fp_context = false;
  };

  struct negotiate_result_t {
    decision_t decision;
    ::vr::win_runtime::decision_t runtime;  ///< Windows：query_runtime 的結果；沒問過時 use=false、reason 說明為什麼沒問
    /// §VR-DUAL-AUTO：evaluate() 實際比對用的指紋與兩筆有效紀錄（協商 log「兩筆的數字」用）
    bool has_fp = false;
    fingerprint_t fp;
    std::optional<record_t> rec_one;
    std::optional<record_t> rec_two;  ///< two_way 那一種的紀錄
    way_e two_way = way_e::split;      ///< 用兩張卡時走哪一種（decision.dual 成立才有意義）
    bool prev_auto_dual = false;
  };

  namespace detail {
    /// 顯示卡要不要查：排在它前面的條件都成立才查（要載驅動）。排在後面的（有沒有已知設定、失敗紀錄）不影響要不要查，
    /// 不然沒查的結果會被 decide() 說成「沒有兩張卡」
    inline bool should_query_gpus(decision_inputs_t in) {
      in.gpus_usable = in.gpus_suitable = in.known_game = in.platform_ok = true;
      in.failed_before = false;
      in.auto_records_apply = false;  // §VR-DUAL-AUTO：量測選的一張卡不該讓這裡以為條件不成立
      return decide(in).dual;
    }

    /// 平台要不要問：其他條件都成立才問（要讀遊戲資料夾）
    inline bool should_query_runtime(decision_inputs_t in) {
      in.platform_ok = true;
      // §VR-DUAL-AUTO：同上。強弱配例外：「自動」只有紀錄贏才用兩張卡，不看紀錄就永遠不會問、也就永遠選不到
      in.auto_records_apply = !in.gpus_suitable;
      return decide(in).dual;
    }
  }  // namespace detail

  /// 假設這一場編成 hevc（或 dual_av1＝true 時的雙卡 AV1）的判斷
  inline negotiate_result_t evaluate(const negotiate_env_t &env, bool hevc, bool dual_av1 = false) {
    negotiate_result_t r;
    decision_inputs_t in = env.base;
    in.hevc = hevc;
    in.dual_av1 = dual_av1;
    {
      ::vr::compat::ladder_ctx_t ctx = env.records;
      ctx.client_on = in.client_mode == client_mode_e::on;
      ::vr::compat::blocked_by_e by = ::vr::compat::blocked_by_e::none;
      std::string why;
      if (::vr::compat::step_blocked(ctx, ::vr::compat::step_e::dual, &why, &by)) {
        in.failed_before = true;
        in.failed_code = by == ::vr::compat::blocked_by_e::interfaces ? VIPLE_VR_DUAL_UNAVAIL_GAME_UNSUPPORTED : VIPLE_VR_DUAL_UNAVAIL_FAILED_BEFORE;
        in.failed_reason = by == ::vr::compat::blocked_by_e::interfaces ? why : why + "; clear it on the web UI's VR tab to try again";
      }
    }
    pair_state_t pair;
    bool have_pair = false;
    if (env.query_gpus && detail::should_query_gpus(in)) {
      pair = env.query_gpus();
      have_pair = true;
      in.gpus_usable = pair.usable;
      in.gpus_suitable = pair.suitable;
      in.gpus_why = pair.why;
    }
    r.two_way = pick_two_gpu_way(!have_pair || in.gpus_suitable, false, std::nullopt, std::nullopt);
    if (env.has_fp_context) {
      // §VR-DUAL-AUTO：指紋＝呼叫端給的協商部分＋查到的前兩張卡；比對這款遊戲的量測紀錄
      //（指紋不同在 game_records_t::effective 裡就被略掉，等於沒有）。查不到顯示卡時名稱是空的：
      // 那種輸入下面本來就判一張卡，量測不影響結果。
      fingerprint_t fp = env.fp_context;
      if (have_pair) {
        fp.gpu0 = pair.gpu0_name;
        fp.gpu1 = pair.gpu1_name;
        fp.driver = pair.driver_version;
      }
      r.has_fp = true;
      r.fp = fp;
      if (env.records.record) {
        const auto &gr = env.records.record->dual_records;
        in.auto_one = gr.effective(way_e::one, fp);
        const auto split = gr.effective(way_e::split, fp);
        const auto offload = gr.effective(way_e::offload, fp);
        r.two_way = pick_two_gpu_way(in.gpus_suitable, in.client_mode == client_mode_e::automatic, split, offload);
        in.auto_split = r.two_way == way_e::offload ? offload : split;
        in.auto_prev_dual = gr.has_last_auto && gr.last_auto != way_e::one;
        r.rec_one = in.auto_one;
        r.rec_two = in.auto_split;
        r.prev_auto_dual = in.auto_prev_dual;
      }
    }
    if (env.linux_host) {
      in.platform_ok = true;
      if (env.query_linux_game && in.client_mode == client_mode_e::automatic && !in.known_game && decide(in).dual) {
        const ::vr::win_runtime::decision_t g = env.query_linux_game();
        in.platform_ok = g.use;
        in.platform_code = g.code;
        in.platform_why = g.reason;
      }
    } else if ((env.query_runtime_codec || env.query_runtime) && detail::should_query_runtime(in)) {
      r.runtime = env.query_runtime_codec ? env.query_runtime_codec(hevc, dual_av1) : env.query_runtime(hevc);
      in.platform_ok = r.runtime.use;
      in.platform_code = r.runtime.code;
      in.platform_why = r.runtime.reason;
    }
    r.decision = decide(in);
    if (!env.linux_host && !r.runtime.use && r.runtime.reason.empty()) {
      r.runtime.code = r.decision.code;
      r.runtime.reason = "dual-GPU VR does not apply: " + r.decision.reason_text;
    }
    return r;
  }

  /// 協商先選了 AV1：改成 HEVC 這一場會不會用兩張卡（Linux 的 VR 擷取本來就不收 AV1）。
  /// Windows 還要 runtime 路徑收才算（沒走成的場次在協商時退回一張卡）
  inline bool dual_if_hevc(const negotiate_env_t &env, const negotiate_result_t &assumed_hevc) {
    return assumed_hevc.decision.dual && (env.linux_host || assumed_hevc.runtime.use);
  }

  /// 進行中那一場當初的決定（/resume 照它，不重新判斷）
  struct running_t {
    bool dual = false;
    uint8_t code = 0;  ///< negotiated_t::gpu_reason
  };

  /// /resume：遊戲裡的 layer 已經照當初的決定分眼或沒分，改判會讓兩邊對不上（單路的擷取會忽略右眼那條連線）。
  /// 當初是兩張卡而這次的 client 解不了時只能送一路（warn＝要記警告：畫面是 layer 交出的其中一眼）
  inline decision_t resume_decision(const running_t &running, const decision_inputs_t &base, bool hevc, bool *warn, bool dual_av1 = false) {
    if (warn) {
      *warn = false;
    }
    if (running.dual) {
      if (base.pcvr && ((base.client_dual && hevc) || dual_av1)) {
        return {true, 0, "/resume keeps the running session's one GPU per eye"};
      }
      if (warn) {
        *warn = true;
      }
      return {false, static_cast<uint8_t>(base.client_dual ? VIPLE_VR_DUAL_UNAVAIL_HOST_CONDITION : VIPLE_VR_DUAL_UNAVAIL_CLIENT_DECODER),
              "/resume of a one-GPU-per-eye session, but this request cannot take two pictures per frame in HEVC"};
    }
    uint8_t code = running.code;
    if (base.client_mode == client_mode_e::off) {
      code = VIPLE_VR_DUAL_UNAVAIL_CLIENT_OFF;
    } else if (code == VIPLE_VR_DUAL_UNAVAIL_CLIENT_OFF) {
      code = VIPLE_VR_DUAL_UNAVAIL_OTHER;  // 開場時是「關閉」、接回來時已經改了：原因是這一場早就照一張卡開始了
    }
    return {false, code, "/resume keeps the running session's one picture per frame"};
  }

}  // namespace vr::dualgpu
