// §VR-HEAD-SMOOTH：兩支 viple_xr_probe 的 --head-replay 共用部分。
// 軌跡、取樣、vr_head_replay_data.h 的序列與抖動／誤差算法都在這裡；OpenXR 幀迴圈各探測程式自己跑。
#pragma once

#include "../runtime/viple_xr_head.h"
#include "../runtime/viple_xr_track.h"
#include "../../../tests/unit/vr_head_replay_data.h"

#if defined(_WIN32)
  #include "../runtime/viple_xr_platform_win32.h"
#else
  #include "../runtime/viple_xr_platform_posix.h"
#endif

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <string>
#include <vector>

namespace vr_head_probe {
  constexpr double kPi = 3.14159265358979323846;
  constexpr int64_t kReplayNs = 5500000000ll;  // 至少 5 秒，留一點餘裕

  // 探測程式的頭部軌跡：x＝15 cm @ 1.0 Hz、y＝1.6 m＋5 cm @ 1.3 Hz（速度、加速度解析導數）
  struct Motion {
    static void eval(double t, float pos[3], float vel[3], float acc[3]) {
      const double wx = 2.0 * kPi * 1.0, wy = 2.0 * kPi * 1.3;
      pos[0] = (float) (0.15 * std::sin(wx * t));
      pos[1] = (float) (1.6 + 0.05 * std::sin(wy * t));
      pos[2] = 0.0f;
      vel[0] = (float) (0.15 * wx * std::cos(wx * t));
      vel[1] = (float) (0.05 * wy * std::cos(wy * t));
      vel[2] = 0.0f;
      acc[0] = (float) (-0.15 * wx * wx * std::sin(wx * t));
      acc[1] = (float) (-0.05 * wy * wy * std::sin(wy * t));
      acc[2] = 0.0f;
    }
  };

  inline bool pick_rows(const std::string &mode, const vr_head_replay::row_t *&rows, size_t &n) {
    if (mode == "a") {
      rows = vr_head_replay::k_wan_a;
      n = sizeof(vr_head_replay::k_wan_a) / sizeof(vr_head_replay::k_wan_a[0]);
      return true;
    }
    if (mode == "b") {
      rows = vr_head_replay::k_wan_b;
      n = sizeof(vr_head_replay::k_wan_b) / sizeof(vr_head_replay::k_wan_b[0]);
      return true;
    }
    if (mode == "lan") {
      rows = vr_head_replay::k_lan;
      n = sizeof(vr_head_replay::k_lan) / sizeof(vr_head_replay::k_lan[0]);
      return true;
    }
    return false;
  }

  inline viple_xr::TrackShm make_sample(int64_t display_ns, int64_t sample_ns, int64_t ref_ns, uint64_t writes, uint32_t sample_id, bool on, float gain,
                                        int64_t arrival_ns) {
    viple_xr::TrackShm s {};
    s.magic = viple_xr::kTrackMagic;
    s.version = viple_xr::kTrackVersion;
    s.session_open = 1;
    s.writes = writes;
    s.pose_time_ns = sample_ns;
    s.arrival_ns = arrival_ns;
    s.sample_id = sample_id;
    s.space_epoch = 1;
    s.flags = viple_xr::kTrkHmd;
    float pos[3], vel[3], acc[3];
    Motion::eval((double) (sample_ns - ref_ns) * 1e-9, pos, vel, acc);
    for (int i = 0; i < 3; i++) {
      s.pose[0].pos[i] = pos[i];
      s.pose[0].lin_vel[i] = vel[i];
      s.pose[0].ang_vel[i] = 0.0f;
      s.head_acc.lin[i] = acc[i];
    }
    s.pose[0].rot[0] = 0;
    s.pose[0].rot[1] = 0;
    s.pose[0].rot[2] = 0;
    s.pose[0].rot[3] = 1;
    s.head_acc.gain = gain;
    s.head_acc.flags = on ? viple_xr::kHeadSmooth : 0u;
    s.head_acc.writes = writes;
    (void) display_ns;
    return s;
  }

  // server 寫一筆追蹤（seqlock；與 viple_xr_probe 的 trk_write 同一個做法）
  inline void publish_track(viple_xr::TrackShm *dst, const viple_xr::TrackShm &v) {
    if (!dst) return;
    __atomic_fetch_add(&dst->seq, 1u, __ATOMIC_RELAXED);
    const uint32_t seq = dst->seq;
    *dst = v;
    dst->seq = seq;
    dst->magic = viple_xr::kTrackMagic;
    dst->version = viple_xr::kTrackVersion;
    __atomic_fetch_add(&dst->seq, 1u, __ATOMIC_RELEASE);
  }

  /// 結束時（正常返回或 exit()）把場次標成關閉。不收的話，之後沒有 server 時跑的程式會一直拿到最後一筆樣本。
  /// 要宣告成 static：exit() 只會解構靜態物件。
  struct CloseAtExit {
    viple_xr::TrackShm *trk;
    ~CloseAtExit() {
      viple_xr::TrackShm empty {};
      publish_track(trk, empty);
    }
  };

  /// 照序列的時間找這一幀該用的樣本時刻（不是一幀吃一列：runtime 的更新率不一定是量測時的 72 Hz）。不倒退。
  struct Schedule {
    const vr_head_replay::row_t *rows;
    size_t n;
    int64_t last_ns = INT64_MIN;

    /// 有新樣本時回 true
    bool next(int64_t display_ns, int64_t ref_ns, int64_t *sample_ns) {
      const int64_t span_us = (int64_t) rows[n - 1].t_us - (int64_t) rows[0].t_us;
      const int64_t total_us = span_us + span_us / (int64_t) (n - 1);
      const int64_t rel_us = (display_ns - ref_ns) / 1000 + 500;  // 半毫秒餘裕，免得週期的捨入落到前一列
      const int64_t cycle = rel_us / total_us, in_us = rel_us % total_us;
      size_t i = 0;
      while (i + 1 < n && (int64_t) rows[i + 1].t_us - (int64_t) rows[0].t_us <= in_us) i++;
      const int64_t want = ref_ns + (cycle * total_us + (int64_t) rows[i].t_us - (int64_t) rows[0].t_us - (int64_t) rows[i].extrap_us) * 1000;
      if (last_ns != INT64_MIN && want <= last_ns + 100000) return false;  // 停頓：序列裡差不到 0.1 ms 就是同一筆
      *sample_ns = last_ns = want;
      return true;
    }
  };

  inline bool read_stamp(const viple_xr::StampShm *src, viple_xr::StampShm &out) {
    if (!src) return false;
    for (int n = 0; n < 6; n++) {
      const uint32_t s1 = __atomic_load_n(&src->seq, __ATOMIC_ACQUIRE);
      if (s1 & 1u) continue;
      std::memcpy(&out, src, sizeof(out));
      __atomic_thread_fence(__ATOMIC_ACQUIRE);
      const uint32_t s2 = __atomic_load_n(&src->seq, __ATOMIC_ACQUIRE);
      if (s1 == s2) return out.magic == viple_xr::kStampMagic2;
    }
    return false;
  }

  inline double percentile(std::vector<double> v, double p) {
    if (v.empty()) return 0.0;
    std::sort(v.begin(), v.end());
    const double x = p * (double) (v.size() - 1);
    const size_t i = (size_t) std::floor(x);
    const double f = x - (double) i;
    if (i + 1 >= v.size()) return v.back();
    return v[i] * (1.0 - f) + v[i + 1] * f;
  }

  /// 累積每幀的輸出位置與真值，最後算 judge_sim.py res() 的抖動（mm）與絕對誤差（mm）。
  struct Accum {
    int64_t ref_ns = 0;
    std::vector<int64_t> ts;
    std::vector<std::array<double, 2>> out;
    std::vector<std::array<double, 2>> truth;

    void add(int64_t t_ns, double x, double y) {
      const double t = (double) (t_ns - ref_ns) * 1e-9;
      const double wx = 2.0 * kPi * 1.0, wy = 2.0 * kPi * 1.3;
      ts.push_back(t_ns);
      out.push_back({x, y});
      truth.push_back({0.15 * std::sin(wx * t), 1.6 + 0.05 * std::sin(wy * t)});
    }

    // 前後各三點三次擬合、扣掉擬合值在該點的殘差（與離線參考模擬的 res() 相同）
    std::vector<double> jitter_mm() const {
      std::vector<double> res;
      if (ts.size() < 7) return res;
      for (size_t i = 3; i + 3 < ts.size(); i++) {
        double m[4][6] {};
        for (int j = -3; j <= 3; j++) {
          if (j == 0) continue;
          const double x = (double) (ts[i + j] - ts[i]) * 1e-9;
          const double b[4] = {x * x * x, x * x, x, 1.0};
          for (int r = 0; r < 4; r++) {
            for (int c = 0; c < 4; c++) m[r][c] += b[r] * b[c];
            for (int k = 0; k < 2; k++) m[r][4 + k] += b[r] * out[i + j][k];
          }
        }
        for (int col = 0; col < 4; col++) {
          int piv = col;
          for (int r = col + 1; r < 4; r++) {
            if (std::fabs(m[r][col]) > std::fabs(m[piv][col])) piv = r;
          }
          for (int c = 0; c < 6; c++) std::swap(m[col][c], m[piv][c]);
          const double d = m[col][col];
          if (std::fabs(d) < 1e-30) continue;
          for (int c = col; c < 6; c++) m[col][c] /= d;
          for (int r = 0; r < 4; r++) {
            if (r == col) continue;
            const double k = m[r][col];
            for (int c = col; c < 6; c++) m[r][c] -= k * m[col][c];
          }
        }
        const double dx = out[i][0] - m[3][4];
        const double dy = out[i][1] - m[3][5];
        res.push_back(std::sqrt(dx * dx + dy * dy) * 1e3);
      }
      return res;
    }

    std::vector<double> err_mm() const {
      std::vector<double> e;
      for (size_t i = 0; i < out.size(); i++) {
        const double dx = out[i][0] - truth[i][0], dy = out[i][1] - truth[i][1];
        e.push_back(std::sqrt(dx * dx + dy * dy) * 1e3);
      }
      return e;
    }

    void print(const char *mode, bool on) const {
      const std::vector<double> jit = jitter_mm();
      const std::vector<double> err = err_mm();
      printf("[HEAD-REPLAY] mode=%s on=%d frames=%zu jitterMm p50=%.3f p95=%.3f errMm p50=%.3f p95=%.3f\n", mode, on ? 1 : 0, ts.size(),
             percentile(jit, 0.50), percentile(jit, 0.95), percentile(err, 0.50), percentile(err, 0.95));
      fflush(stdout);
    }
  };

  struct Check {
    uint64_t frames = 0;
    uint64_t bad_space = 0;  // LocateSpace(VIEW) 與 LocateViews 同幀不一致
    uint64_t bad_stamp = 0;  // 戳記位置與 VIEW 不一致
    uint64_t bad_tick = 0;   // 戳記 tick／sample 不是這一幀
    uint64_t stamp_missing = 0;
  };

  inline bool near3(float ax, float ay, float az, float bx, float by, float bz, double tol_m) {
    const double dx = (double) ax - bx, dy = (double) ay - by, dz = (double) az - bz;
    return std::sqrt(dx * dx + dy * dy + dz * dz) <= tol_m;
  }

  inline int finish_checks(const Check &c) {
    const bool ok = c.frames > 0 && c.bad_space == 0 && c.bad_stamp == 0 && c.bad_tick == 0 && c.stamp_missing == 0;
    printf("[HEAD-REPLAY] consistency %s frames=%llu badSpace=%llu badStamp=%llu badTick=%llu stampMissing=%llu\n", ok ? "PASS" : "FAIL",
           (unsigned long long) c.frames, (unsigned long long) c.bad_space, (unsigned long long) c.bad_stamp, (unsigned long long) c.bad_tick,
           (unsigned long long) c.stamp_missing);
    fflush(stdout);
    return ok ? 0 : 1;
  }

}  // namespace vr_head_probe
