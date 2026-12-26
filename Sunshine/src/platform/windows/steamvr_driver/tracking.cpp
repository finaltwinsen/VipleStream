// tracking.cpp - 見 tracking.h（設計 §E.2 tracking、§F.3）。
#include <openvr_driver.h>

#include "tracking.h"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <process.h>
#include <vector>

#include "controller_device.h"
#include "driver_log.h"
#include "hmd_device.h"
#include "pose_policy.h"
#include "seh_guard.h"

namespace vrdrv {

  namespace {
    int64_t now_qpc() {
      LARGE_INTEGER v;
      QueryPerformanceCounter(&v);
      return v.QuadPart;
    }

    bool finite_pose(const vripc_pose_t &p) {
      for (float v : p.pos) {
        if (!std::isfinite(v)) {
          return false;
        }
      }
      for (float v : p.rot) {
        if (!std::isfinite(v)) {
          return false;
        }
      }
      for (float v : p.lin_vel) {
        if (!std::isfinite(v)) {
          return false;
        }
      }
      for (float v : p.ang_vel) {
        if (!std::isfinite(v)) {
          return false;
        }
      }
      return true;
    }

    vr::DriverPose_t base_pose() {
      vr::DriverPose_t p {};
      p.qWorldFromDriverRotation.w = 1.0;
      p.qDriverFromHeadRotation.w = 1.0;
      p.qRotation.w = 1.0;
      p.deviceIsConnected = true;
      return p;
    }

    /// 10 秒統計的百分位數（180 Hz × 10 s ≈ 1800 筆；超過容量的不收）
    // §REVIEW-1215 SV-R016：不修——統計窗口已是 30 秒（§LOGDROP-1127），4096 筆在 136 Hz 以上會裝滿、後段樣本不計入百分位（只影響診斷 log 的數字）；SteamVR driver 的行為要頭盔場次才驗得了。
    struct pct_buf_t {
      static constexpr size_t k_cap = 4096;
      std::vector<int32_t> v;

      pct_buf_t() {
        v.reserve(k_cap);
      }

      void add(int64_t x) {
        if (v.size() < k_cap) {
          v.push_back((int32_t) std::clamp<int64_t>(x, INT32_MIN, INT32_MAX));
        }
      }

      int32_t pct(double p) {
        if (v.empty()) {
          return 0;
        }
        const size_t idx = std::min(v.size() - 1, (size_t) (p * (double) (v.size() - 1) + 0.5));
        std::nth_element(v.begin(), v.begin() + (std::ptrdiff_t) idx, v.end());
        return v[idx];
      }
    };
  }  // namespace

  tracking_t::tracking_t(driver_ctx_t &ctx):
      ctx_(ctx) {
  }

  tracking_t::~tracking_t() {
    if (thread_) {
      CloseHandle(thread_);
    }
    if (stop_evt_) {
      CloseHandle(stop_evt_);
    }
  }

  bool tracking_t::start() {
    stop_evt_ = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    if (!stop_evt_) {
      return false;
    }
    thread_ = (HANDLE) _beginthreadex(nullptr, 0, &tracking_t::entry, this, 0, nullptr);
    return thread_ != nullptr;
  }

  bool tracking_t::stop(uint32_t join_ms) {
    if (!thread_) {
      return true;
    }
    SetEvent(stop_evt_);
    if (WaitForSingleObject(thread_, join_ms) != WAIT_OBJECT_0) {
      VRDRV_LOG_WARN("tracking stop-timeout ms=%u", join_ms);
      return false;
    }
    CloseHandle(thread_);
    thread_ = nullptr;
    return true;
  }

  unsigned __stdcall tracking_t::entry(void *self) {
    static_cast<tracking_t *>(self)->run();
    return 0;
  }

  void tracking_t::report(const vr::DriverPose_t &p) {
    AcquireSRWLockShared(&ctx_.pose_lock);
    const uint32_t idx = ctx_.hmd_index.load();
    if (idx != k_invalid_index) {
      vr::VRServerDriverHost()->TrackedDevicePoseUpdated(idx, p, sizeof(vr::DriverPose_t));
    }
    ReleaseSRWLockShared(&ctx_.pose_lock);
    if (auto *h = hmd_.load()) {
      h->store_pose(p);
    }
  }

  void tracking_t::invalidate_controllers() {
    for (auto &c : ctrl_) {
      if (auto *d = c.load()) {
        d->invalidate();
      }
    }
  }

  void tracking_t::run() {
    uint64_t cur_gen = 0;
    uint64_t last_idx = UINT64_MAX;
    bool have = false;
    vripc_tracking_slot_t last {};
    int64_t last_new_qpc = 0;
    int64_t last_send_qpc = 0;
    bool stale = false;
    bool oor = false;
    bool invalid_sent = false;
    // 10 秒統計
    int64_t t0 = now_qpc();
    uint64_t n_new = 0, n_stale_sends = 0, n_stale = 0, n_oor = 0, n_invalid = 0, n_torn = 0;
    int64_t offset_min_us = INT64_MAX, offset_max_us = INT64_MIN;
    // 2026-10-05：HMD／控制器 offset 分布、新樣本到達間隔（含 > 2T 次數）、§VR-STALE-HOLD 次數
    pct_buf_t hmd_off_us, ctrl_off_us;
    int64_t arrival_max_us = 0;
    uint64_t n_arrival_gt2t = 0, n_hold = 0, n_hold_expired = 0;
    bool in_hold = false;
    stale_blender_t hmd_blender;
    hmd_predictor_t hmd_pred;  // §VR-HEAD-PREDICT：HMD 預測器（只在旗標開著時碰輸入；關著時路徑與舊版逐位相同）
    stale_blender_t ctrl_blender[2];
    rate_limiter_t limiter_enter;
    rate_limiter_t limiter_recover;
    uint64_t n_blend_recoveries = 0;
    // §VR-CTRL-EXTRAP：控制器最近一筆回報被往回推了多久（10 秒統計用）
    double ctrl_back_last_s = 0.0;
    // §VR-CTRL-PREDICT：兩手各一個預測器；最近一筆保留的預測長度（10 秒統計用，−1＝沒有在用）
    ctrl_predictor_t ctrl_pred[2];
    double ctrl_keep_last_s = -1.0;
    double ctrl_acc_max = 0.0;
    // §VR-HEAD-PREDICT：HMD 30s 統計（tracking 30s head 那一行）
    pct_buf_t hmd_extrap_us, hmd_off_um, hmd_preshift_us;
    double hmd_acc_max = 0.0;
    double hmd_ang_acc_max = 0.0;
    uint64_t ctrl_acc_ramped = 0;  // §VR-RECOVER-SMOOTH：停頓恢復期間 a·K 打了折的控制器樣本數
    const int64_t f = ctx_.qpf;
    uint32_t unusable_polls = 0;  // §REVIEW-1127 vr #4：連續幾次輪詢都沒有可用 generation

    for (;;) {
      if (degraded()) {
        break;
      }
      auto gen = ctx_.ipc ? ctx_.ipc->current() : generation_ptr {};
      const bool usable = gen && !gen->idle() && gen->evt_trk();
      if (!usable) {
        if (!invalid_sent && ctx_.hmd_index.load() != k_invalid_index) {
          // pipe 斷線：poseIsValid=false、OutOfRange，deviceIsConnected 維持 true
          bool ok = guarded("tracking.invalid", [&]() {
            vr::DriverPose_t p = base_pose();
            p.result = vr::TrackingResult_Running_OutOfRange;
            p.poseIsValid = false;
            report(p);
            invalidate_controllers();
          });
          if (!ok) {
            break;
          }
          invalid_sent = true;
          ++n_invalid;
          ctx_.presence.store(false);
          hmd_blender.reset();
          hmd_pred.reset();
          ctrl_blender[0].reset();
          ctrl_blender[1].reset();
          push_timing(ctx_, VRIPC_TE_STALE, 0, 3, 0);
        }
        have = false;
        // §REVIEW-1127 vr #4：沒有可用 generation 時原本整段（driver 載入到場次開始、場次之間）每 10 ms 輪詢一次。
        // 剛變成不可用的前 50 次（約 0.5 秒）照舊 10 ms，讓短暫斷線／換 generation 馬上接回；之後放慢到 100 ms
        // （場次開始時第一筆追蹤最多晚 100 ms，那時還在握手與 TEXTURES 階段）。
        const DWORD idle_wait_ms = unusable_polls < 50 ? 10 : 100;
        ++unusable_polls;
        if (WaitForSingleObject(stop_evt_, idle_wait_ms) == WAIT_OBJECT_0) {
          break;
        }
        continue;
      }
      unusable_polls = 0;  // §REVIEW-1127 vr #4
      if (gen->id() != cur_gen) {
        cur_gen = gen->id();
        last_idx = UINT64_MAX;
        have = false;
        stale = oor = false;
        hmd_blender.reset();
        hmd_pred.reset();
        ctrl_blender[0].reset();
        ctrl_blender[1].reset();
        ctrl_back_last_s = 0.0;
        ctrl_pred[0].reset();
        ctrl_pred[1].reset();
        ctrl_keep_last_s = -1.0;
        ctrl_acc_max = 0.0;
      }
      const vripc_session_config_t &cfg = gen->config();
      uint32_t zero_vel_us = cfg.stale_zero_vel_us != 0 ? cfg.stale_zero_vel_us : 22222;
      DWORD wait_ms = zero_vel_us / 1000 > 0 ? zero_vel_us / 1000 : 1;
      if ((cfg.pose_flags & VRIPC_POSE_F_STALE_COAST) != 0) {
        // §VR-STALE-COAST：stale 而且軌跡還在變的期間（等速 60 ms＋衰減 40 ms）每 5 ms 重送一次——原本要等到下一個門檻
        // （25 ms）才送，衰減曲線只被取樣一兩次，兩次之間 SteamVR 照上一次回報的速度外插，軌跡是鋸齒。
        // 還沒 stale 時多等 1 ms：逾時剛好落在門檻上，「age > 門檻」常差幾微秒不成立，要再等一整個門檻才進得去
        if (!stale) {
          wait_ms += 1;
        } else if (have && (now_qpc() - last_new_qpc) * 1000 / f < (int64_t) k_coast_resend_until_ms) {
          wait_ms = k_coast_resend_ms;
        }
      }
      HANDLE hs[2] = {stop_evt_, gen->evt_trk()};
      const DWORD w = WaitForMultipleObjects(2, hs, FALSE, wait_ms);
      if (w == WAIT_OBJECT_0) {
        break;
      }
      const int64_t now = now_qpc();

      bool ok = guarded("tracking", [&]() {
        if (!ctx_.active()) {
          // disarm／server heartbeat 逾時：standby
          if (!invalid_sent && ctx_.hmd_index.load() != k_invalid_index) {
            vr::DriverPose_t p = base_pose();
            p.result = vr::TrackingResult_Running_OutOfRange;
            p.poseIsValid = false;
            report(p);
            invalidate_controllers();
            invalid_sent = true;
            ++n_invalid;
            push_timing(ctx_, VRIPC_TE_STALE, 0, 3, 0);
          }
          ctx_.presence.store(false);
          hmd_blender.reset();
          hmd_pred.reset();
          ctrl_blender[0].reset();
          ctrl_blender[1].reset();
          return;
        }
        vripc_tracking_slot_t s {};
        uint64_t idx = 0;
        bool torn = false;
        const bool got = gen->read_latest_tracking(s, idx, &torn);
        if (torn) {
          ++n_torn;
        }
        const bool fresh = got && idx != last_idx && (s.flags & VIPLE_TRK_HMD_FLAG) && finite_pose(s.pose[0]);
        if (fresh) {
          if (have && last_new_qpc != 0) {
            // 新樣本到達間隔（driver 端；含 server 轉送）。> 2T 就是會觸發 stale 規則的空窗
            const int64_t gap_us = (now - last_new_qpc) * 1000000 / f;
            arrival_max_us = gap_us > arrival_max_us ? gap_us : arrival_max_us;
            if (gap_us > (int64_t) zero_vel_us) {
              ++n_arrival_gt2t;
            }
            if (stale || oor) {
              // gap_ms：距上一次 stale 重送；total_ms：整段空窗（上一張新樣本到這一張）
              VRDRV_LOG_INFO("tracking recovered gap_ms=%.1f total_ms=%.1f hold=%d", (double) (now - last_send_qpc) * 1000.0 / (double) f,
                             (double) gap_us / 1000.0, in_hold ? 1 : 0);
            }
          }
          last = s;
          last_idx = idx;
          have = true;
          last_new_qpc = now;
          stale = oor = false;
          in_hold = false;
        }
        if (!have) {
          return;
        }
        const int64_t age_us = (now - last_new_qpc) * 1000000 / f;
        const bool now_stale = age_us > (int64_t) zero_vel_us;
        const uint32_t oor_us = cfg.stale_oor_hmd_us != 0 ? cfg.stale_oor_hmd_us : 1000000;
        const bool now_oor = age_us > (int64_t) oor_us;
        if (!fresh && !now_stale) {
          return;  // 同一筆樣本已送過、還沒 stale：不重送
        }
        const uint32_t ctrl_oor_us = cfg.stale_oor_ctrl_us != 0 ? cfg.stale_oor_ctrl_us : 100000;
        // 速度與 poseTimeOffset 的規則見 pose_policy.h：
        //   §VR-CTRL-OFFSET（pose_flags bit0）：舊版控制器的 poseTimeOffset 一直是 0，SteamVR 把已經預測過的拍子姿態
        //     當成「現在」的姿態再外插一次（拍子超前約 25～31 ms）；開啟後與 HMD 用同一個目標時間。
        //   §VR-STALE-HOLD（pose_flags bit1）：2T < age ≤ stale_oor_ctrl_us（預設 100 ms）的短空窗保留速度與 offset，
        //     舊規則（速度與 offset 歸零）會讓 HMD 與拍子先往回跳、新樣本到了再往前跳。
        pose_policy_in_t pin;
        pin.age_us = age_us;
        pin.zero_vel_us = zero_vel_us;
        pin.hold_max_us = ctrl_oor_us;
        pin.ctrl_offset = (cfg.pose_flags & VRIPC_POSE_F_CTRL_OFFSET) != 0;
        pin.stale_hold = (cfg.pose_flags & VRIPC_POSE_F_STALE_HOLD) != 0;
        pin.stale_blend = (cfg.pose_flags & VRIPC_POSE_F_STALE_BLEND) != 0;
        pin.stale_coast = (cfg.pose_flags & VRIPC_POSE_F_STALE_COAST) != 0;
        pin.raw_off_s = (double) (last.target_server_qpc - now) / (double) f;
        pin.hmd_cap_us = cfg.hmd_extrap_cap_us;
        pin.ctrl_cap_us = cfg.ctrl_extrap_cap_us;
        const pose_policy_t pol = decide_pose_policy(pin);
        const bool hold = pol.hold;
        const bool zero_vel = pol.zero_vel;
        const double off = pol.hmd_off_s;
        const double ctrl_off = pol.ctrl_off_s;
        // SteamVR 目前的姿態預測時間（0＝還沒有畫面）：§VR-STALE-COAST 的軌跡與 §VR-CTRL-EXTRAP 用
        const double pred_s = (double) ctx_.pred_us_recent.load(std::memory_order_relaxed) / 1e6;
        // §VR-CTRL-EXTRAP：SteamVR 對控制器最多外插多久（< 0＝不限制＝原本的行為）；超過的部分由 blender 把姿態往回推
        const double ctrl_keep_cfg_s = cfg.ctrl_keep_ms_p1 != 0 ? (double) (cfg.ctrl_keep_ms_p1 - 1) / 1000.0 : -1.0;
        // §VR-CTRL-PREDICT：auto 時控制器預測到顯示時刻（ctrl_predictor_t 先把樣本改好，blender 不再往回推）
        const bool ctrl_predict = (cfg.pose_flags & VRIPC_POSE_F_CTRL_PREDICT) != 0;
        const double ctrl_keep_s = ctrl_predict ? -1.0 : ctrl_keep_cfg_s;
        if (!ctrl_predict) {
          ctrl_keep_last_s = ctrl_keep_cfg_s;
        }
        if (hold && !in_hold) {
          in_hold = true;
          ++n_hold;
        } else if (!hold && in_hold && now_stale) {
          in_hold = false;
          ++n_hold_expired;  // 空窗超過 hold 上限：回到舊規則
        }

        // S2-09：控制器跟 HMD 同一個節奏（新樣本或 stale 重送）；> stale_oor_ctrl_us（300 ms）OutOfRange
        {
          const uint8_t hand_flag[2] = {0x02, 0x04};  // VIPLE_VR_TRK_LEFT／RIGHT
          const char *hand_name[2] = {"ctrl left", "ctrl right"};
          for (int h = 0; h < 2; ++h) {
            if (auto *d = ctrl_[h].load()) {
              const bool hand_have = (last.flags & hand_flag[h]) != 0;
              // §REVIEW-1215 R016：不修——server 發布端已擋掉非有限值的姿態（含兩手），driver 端再重設預測器會動到調校過的手把預測
              const bool hand_fresh = fresh && hand_have;
              vripc_pose_t cp = last.pose[1 + h];
              if (ctrl_predict) {
                if (hand_fresh) {
                  // 扳機按著（類比值 12.5% 以上或按鍵位元）＝這隻手在拿東西：不預測（見 ctrl_predictor_t）
                  const bool held = last.input[h].trigger >= 0x2000 || (last.input[h].buttons & (1u << 5)) != 0;
                  ctrl_pred[h].on_fresh(cp.pos, cp.rot, cp.lin_vel, cp.ang_vel, last.target_server_qpc, steamvr_extrap_s(pred_s, ctrl_off), held, now, f);
                  ctrl_acc_max = (std::max)(ctrl_acc_max, ctrl_pred[h].acc_len());
                  if (ctrl_pred[h].acc_weight() < 1.0) {
                    ++ctrl_acc_ramped;
                  }
                }
                ctrl_pred[h].apply(cp.pos, cp.rot, cp.lin_vel, cp.ang_vel);
              }

              const auto cres = ctrl_blender[h].process(hand_fresh, cp.pos, cp.rot, cp.lin_vel, cp.ang_vel, pol, ctrl_off, now, f, pred_s, ctrl_keep_s,
                                                        pin.raw_off_s, (double) ctrl_oor_us / 1e6);
              if (hand_have) {
                ctrl_back_last_s = ctrl_predict ? ctrl_pred[h].lag_s() : cres.back_s;
                if (ctrl_predict) {
                  ctrl_keep_last_s = ctrl_pred[h].keep_s();
                }
              }

              if (cres.log_enter && limiter_enter.allow(now, f, 5)) {
                VRDRV_LOG_INFO("[VIPLE-VR-STALE] %s enter age=%.1fms off0=%+.1fms v=%.2fm/s",
                               hand_name[h], cres.enter_age_ms, cres.enter_off0_ms, cres.enter_speed_mps);
              }
              if (cres.log_recover) {
                if (limiter_recover.allow(now, f, 5)) {
                  // §VR-RECOVER-SMOOTH：recMs＝落差用多久消掉（coast；40～100 ms）
                  VRDRV_LOG_INFO("[VIPLE-VR-STALE] %s recover gap=%.1fms jumpMm=%.1f blend=%d recMs=%.0f",
                                 hand_name[h], cres.recover_gap_ms, cres.recover_jump_mm, cres.recover_blended ? 1 : 0, cres.recover_ms);
                }
                if (cres.recover_blended) {
                  ++n_blend_recoveries;
                }
              }

              vripc_pose_t blended_cp = cp;
              blended_cp.pos[0] = (float) cres.pos.x;
              blended_cp.pos[1] = (float) cres.pos.y;
              blended_cp.pos[2] = (float) cres.pos.z;
              blended_cp.rot[0] = (float) cres.rot.x;
              blended_cp.rot[1] = (float) cres.rot.y;
              blended_cp.rot[2] = (float) cres.rot.z;
              blended_cp.rot[3] = (float) cres.rot.w;
              blended_cp.lin_vel[0] = (float) cres.lin_vel.x;
              blended_cp.lin_vel[1] = (float) cres.lin_vel.y;
              blended_cp.lin_vel[2] = (float) cres.lin_vel.z;
              blended_cp.ang_vel[0] = (float) cres.ang_vel.x;
              blended_cp.ang_vel[1] = (float) cres.ang_vel.y;
              blended_cp.ang_vel[2] = (float) cres.ang_vel.z;

              // ang_scale 傳 1.0：blender 的輸出（hold／blend 分支）已經乘過衰減倍率，再乘一次會變成平方衰減
              d->update(blended_cp, last.input[h], hand_have, age_us, ctrl_oor_us, zero_vel, cres.off_s, 1.0,
                        (cfg.pose_flags & VRIPC_POSE_F_ANGVEL_LOCAL) != 0, pol.keep_offset);
            }
          }
        }
        vripc_pose_t hp = last.pose[0];
        double hmd_off = off;
        const bool head_predict = (cfg.pose_flags & VRIPC_POSE_F_HEAD_PREDICT) != 0;
        // §VR-HEAD-PREDICT：比例放在 config.head_accel_gain_pct（0＝舊 server／預設 70；255＝明確的 0%）
        const double head_gain = cfg.head_accel_gain_pct == 0 ? 0.70 :
                                 cfg.head_accel_gain_pct <= 100 ? (double) cfg.head_accel_gain_pct / 100.0 :
                                                                  0.0;
        if (fresh && pred_s > 0.0 && std::isfinite(pred_s)) {
          const int64_t extrap_us = (int64_t) std::llround((pred_s - off) * 1e6);
          hmd_extrap_us.add(extrap_us);
        }
        if (head_predict) {
          if (fresh) {
            (void) hmd_pred.on_fresh(hp.pos, hp.rot, hp.lin_vel, hp.ang_vel, last.target_server_qpc, hmd_off, pred_s, head_gain,
                                     last.space_epoch, now, f);
            if (hmd_pred.valid()) {
              hmd_acc_max = (std::max)(hmd_acc_max, hmd_pred.acc_len());
              hmd_ang_acc_max = (std::max)(hmd_ang_acc_max, hmd_pred.ang_acc_len());
              hmd_off_um.add((int64_t) std::llround(hmd_pred.smooth_offset_m() * 1e6));
              hmd_preshift_us.add((int64_t) std::llround(hmd_pred.pre_shift_s() * 1e6));
            } else {
              hmd_off_um.add(0);
              hmd_preshift_us.add(0);
            }
          }
          // stale 重送沿用上一筆算好的（修正後）樣本；這和 ctrl_predictor_t 一樣，不會動到 stale 的政策
          hmd_pred.apply(hp.pos, hp.rot, hp.lin_vel, hp.ang_vel);
          hmd_off += hmd_pred.pre_shift_s();
        }
        const auto hres = hmd_blender.process(fresh, hp.pos, hp.rot, hp.lin_vel, hp.ang_vel, pol, hmd_off, now, f, pred_s, -1.0,
                                              pin.raw_off_s, (double) ctrl_oor_us / 1e6);

        if (hres.log_enter && limiter_enter.allow(now, f, 5)) {
          VRDRV_LOG_INFO("[VIPLE-VR-STALE] hmd enter age=%.1fms off0=%+.1fms v=%.2fm/s",
                         hres.enter_age_ms, hres.enter_off0_ms, hres.enter_speed_mps);
        }
        if (hres.log_recover) {
          if (limiter_recover.allow(now, f, 5)) {
            VRDRV_LOG_INFO("[VIPLE-VR-STALE] hmd recover gap=%.1fms jumpMm=%.1f blend=%d",
                           hres.recover_gap_ms, hres.recover_jump_mm, hres.recover_blended ? 1 : 0);
          }
          if (hres.recover_blended) {
            ++n_blend_recoveries;
          }
        }

        vr::DriverPose_t p = base_pose();
        p.vecPosition[0] = hres.pos.x;
        p.vecPosition[1] = hres.pos.y;
        p.vecPosition[2] = hres.pos.z;
        math::quat_t q = hres.rot;
        p.qRotation.x = q.x;
        p.qRotation.y = q.y;
        p.qRotation.z = q.z;
        p.qRotation.w = q.w;
        // H:546：SteamVR 的預測只靠我們給的速度；stale 期間速度歸零 = 關掉 SteamVR 外插（hold 時保留，blend 衰減）
        if (!zero_vel || pol.keep_offset) {
          math::vec3_t w = hres.ang_vel;
          if ((cfg.pose_flags & VRIPC_POSE_F_ANGVEL_LOCAL) != 0) {
            // §VR-ANGVEL-LOCAL：SteamVR 以 q·exp(ω t) 外插（ω 是機體座標）；client 給的是世界座標 → ω_local = q⁻¹ ω q。
            // 舊版頭一傾斜（或拍子任何姿態）就繞錯的軸外插；pose_history 仍記世界座標（它以 exp(ω t)·q 外插，結果相同）
            w = math::rotate(math::conj(q), w);
          }
          p.vecVelocity[0] = hres.lin_vel.x;
          p.vecVelocity[1] = hres.lin_vel.y;
          p.vecVelocity[2] = hres.lin_vel.z;
          p.vecAngularVelocity[0] = w.x;
          p.vecAngularVelocity[1] = w.y;
          p.vecAngularVelocity[2] = w.z;
        }
        p.poseTimeOffset = hres.off_s;
        p.result = now_oor ? vr::TrackingResult_Running_OutOfRange : vr::TrackingResult_Running_OK;
        p.poseIsValid = true;
        report(p);
        invalid_sent = false;
        last_send_qpc = now;
        ctx_.presence.store((last.flags & VIPLE_TRK_PRESENCE_FLAG) != 0);
        if (fresh || hold || pol.blend) {
          // hold 與 blend 重送也記進 pose_history：SteamVR 這段時間 render 的姿態是從重送的速度（角速度已衰減）外插出來的
          ph_sample_t hs;
          hs.sample_id = last.sample_id;
          // §VR-HEAD-SMOOTH 第二輪：q 與 hres.ang_vel 就是 hmd_predictor_t 交出的同一組 q'／ω'（世界座標）
          hs.pose.rot = q;
          hs.pose.pos = {p.vecPosition[0], p.vecPosition[1], p.vecPosition[2]};
          hs.lin_vel = {p.vecVelocity[0], p.vecVelocity[1], p.vecVelocity[2]};
          hs.ang_vel = {hres.ang_vel.x, hres.ang_vel.y, hres.ang_vel.z};
          hs.reported_qpc = now;
          hs.offset_s = p.poseTimeOffset;
          ctx_.pose_hist.record(hs);
        }
        if (fresh) {
          ++n_new;
          const int64_t off_us = (int64_t) (off * 1e6);
          offset_min_us = off_us < offset_min_us ? off_us : offset_min_us;
          offset_max_us = off_us > offset_max_us ? off_us : offset_max_us;
          hmd_off_us.add(off_us);
          if ((cfg.pose_flags & VRIPC_POSE_F_CTRL_OFFSET) != 0) {
            ctrl_off_us.add((int64_t) (ctrl_off * 1e6));
          }
          push_timing(ctx_, VRIPC_TE_POSE_UPDATED, last.sample_id, last.sample_id, off_us);
        } else {
          ++n_stale_sends;
          if (!stale) {
            stale = true;
            ++n_stale;
            ctx_.ipc->status().stale_pose_count.fetch_add(1, std::memory_order_relaxed);
            push_timing(ctx_, VRIPC_TE_STALE, last.sample_id, 1, age_us);
          }
          if (now_oor && !oor) {
            oor = true;
            ++n_oor;
            ctx_.ipc->status().outofrange_count.fetch_add(1, std::memory_order_relaxed);
            push_timing(ctx_, VRIPC_TE_STALE, last.sample_id, 2, age_us);
            VRDRV_LOG_WARN("tracking hmd out-of-range age_ms=%lld", (long long) (age_us / 1000));
          }
        }
      });
      if (!ok) {
        break;
      }
      if (now - t0 >= 30 * f) {
        // 前段欄位順序不變（docs/log_tags.md）；2026-10-05 起尾端加 offset 分布、到達間隔、hold 與 pose_flags；2026-10-31 加 blendRecoveries
        // §LOGDROP-1127：10 秒 → 30 秒（欄位不變）
        VRDRV_LOG_INFO("tracking 30s: new=%llu staleSends=%llu stale=%llu oor=%llu invalid=%llu torn=%llu offsetUs min=%lld max=%lld"
                       " p50=%d ctrlOffUs p50=%d p95=%d arrivalMaxMs=%.1f gt2T=%llu hold=%llu holdExpired=%llu poseFlags=0x%x blendRecoveries=%llu",
                       (unsigned long long) n_new, (unsigned long long) n_stale_sends, (unsigned long long) n_stale, (unsigned long long) n_oor,
                       (unsigned long long) n_invalid, (unsigned long long) n_torn, (long long) (n_new ? offset_min_us : 0), (long long) (n_new ? offset_max_us : 0),
                       hmd_off_us.pct(0.50), ctrl_off_us.pct(0.50), ctrl_off_us.pct(0.95), (double) arrival_max_us / 1000.0,
                       (unsigned long long) n_arrival_gt2t, (unsigned long long) n_hold, (unsigned long long) n_hold_expired, cfg.pose_flags,
                       (unsigned long long) n_blend_recoveries);
        // 另外一行：上面那一行已經接近 driver log 單行的長度上限，接在後面的欄位會被截掉（2.0.186 實測 ctrlBackUs 印不出來）
        VRDRV_LOG_INFO("tracking 30s ctrl: predUs=%d ctrlKeepMs=%d ctrlBackUs=%d ctrlKeepNowUs=%d predict=%d accMax=%.0f accRamped=%llu",
                       (int) ctx_.pred_us_recent.load(std::memory_order_relaxed), cfg.ctrl_keep_ms_p1 != 0 ? (int) cfg.ctrl_keep_ms_p1 - 1 : -1,
                       (int) (ctrl_back_last_s * 1e6), ctrl_keep_last_s < 0.0 ? -1 : (int) (ctrl_keep_last_s * 1e6),
                       (cfg.pose_flags & VRIPC_POSE_F_CTRL_PREDICT) != 0 ? 1 : 0, ctrl_acc_max, (unsigned long long) ctrl_acc_ramped);
        // 另外一行（§VR-HEAD-PREDICT，2026-12-27）：放在 ctrl 行之後，避免主行超過 driver log 單行長度
        VRDRV_LOG_INFO("tracking 30s head: predict=%d extrapMs p50/p95=%.1f/%.1f accMax=%.0f offMm p95=%.2f preShiftMs p95=%.1f angAccMax=%.0f",
                       (cfg.pose_flags & VRIPC_POSE_F_HEAD_PREDICT) != 0 ? 1 : 0, (double) hmd_extrap_us.pct(0.50) / 1000.0,
                       (double) hmd_extrap_us.pct(0.95) / 1000.0, hmd_acc_max, (double) hmd_off_um.pct(0.95) / 1000.0,
                       (double) hmd_preshift_us.pct(0.95) / 1000.0, hmd_ang_acc_max);
        ctrl_acc_max = 0.0;
        ctrl_acc_ramped = 0;
        hmd_acc_max = 0.0;
        hmd_ang_acc_max = 0.0;
        hmd_extrap_us.v.clear();
        hmd_off_um.v.clear();
        hmd_preshift_us.v.clear();
        t0 = now;
        n_new = n_stale_sends = n_stale = n_oor = n_invalid = n_torn = 0;
        n_blend_recoveries = 0;
        offset_min_us = INT64_MAX;
        offset_max_us = INT64_MIN;
        hmd_off_us.v.clear();
        ctrl_off_us.v.clear();
        arrival_max_us = 0;
        n_arrival_gt2t = n_hold = n_hold_expired = 0;
      }
    }
  }

}  // namespace vrdrv
