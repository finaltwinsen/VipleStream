// SPDX-License-Identifier: GPL-3.0-only
// §VR-DUALGPU（2026-12-07）layer 的設定從哪裡來。
//
// 正式場次：server 在 VR 場次期間聽 abstract 控制 socket（../common/viple_vr_ipc.h）。layer 第一次需要設定時以 Role::Layer
// 連上、送自己的 SteamAppId，server 回這一場的 layer_mode 與這款遊戲的設定（KEY=VALUE，鍵名＝開發用的 VIPLE_MIRROR_*）。
//   - layer_mode=Off（不是這一場的遊戲、或這一場不分眼）：所有 VIPLE_MIRROR_* 一律視為沒設＝直通，環境變數也不看。
//   - 有設定：只照 server 的設定，環境變數不看（Steam 開的遊戲本來就收不到環境變數）。
//   - layer_mode 不是 Off 但沒有設定（白名單外的遊戲、開發用的 vr_dual_eye）：照環境變數（開發腳本的用法）。
// 連不上（沒有場次、開發腳本自己開的 server 只有路徑式 socket）：照環境變數，和搬進 repo 之前一樣。
//
// 連線只在 layer_mode 不是 Off 時保持開著（server 以此知道遊戲裡的 layer 還在）；Off 的立刻關掉，
// 場次期間載入 implicit layer 的其他 Vulkan 程式不會佔住 server 的連線數。

struct LayerCfg {
  bool ipc = false;  ///< 連上 server、握手成功
  uint32_t mode = 0;  ///< viple_vr_ipc::LayerMode
  bool has_profile = false;
  uint32_t generation = 0;
  uint32_t steam_appid = 0;  ///< 自己的 SteamAppId（環境變數；Steam 對它開的整棵行程都有）
  std::string capture_name;  ///< 擷取 socket 的 abstract 名稱（空＝只有路徑式）
  std::string why;  ///< 連不上或握手失敗的原因（給 log）
  std::unordered_map<std::string, std::string> kv;  ///< server 下發的設定
  int fd = -1;
};

const LayerCfg &layer_cfg() {
  static const LayerCfg c = [] {
    LayerCfg c;
    if (const char *a = getenv("SteamAppId")) c.steam_appid = (uint32_t) strtoul(a, nullptr, 10);
    // Wine／Proton 的輔助程式：和遊戲在同一棵 Steam 行程樹、SteamAppId 也一樣，server 的遊戲過濾擋不掉（12-07 端到端實測
    // explorer.exe、xalia.exe、Proton 的 steam.exe 都拿到 dual）。它們不是遊戲，一律當成 Off，連 server 都不連
    std::string comm;
    if (vos::helper_process(&comm)) {
      // 當成「連上了、server 說 Off」：vcfg 一律回 nullptr＝直通，環境變數也不看
      c.ipc = true;
      c.mode = (uint32_t) viple_vr_ipc::LayerMode::Off;
      c.why = "helper process " + comm;
      return c;
    }
    std::string err;
    const int fd = vos::ctl_connect(&err);  // Linux：abstract viplestream-vr-<uid>；Windows：pipe viplestream-vr-<登入工作階段>
    if (fd < 0) {
      c.why = "no VR session on the control socket (" + err + ")";
      return c;
    }
    viple_vr_ipc::HandshakeResult r =
      vos::ctl_handshake(fd, viple_vr_ipc::make_hello(viple_vr_ipc::Role::Layer, (uint32_t) getpid(), c.steam_appid, "layer"), 1000);
    for (auto &f : r.region_fd) {
      viple_vr_ipc::close_handle(f);
      f = viple_vr_ipc::kInvalidPlatformHandle;
    }
    if (!r.ok) {
      vos::conn_close(fd);
      c.why = "handshake failed: " + r.error;
      return c;
    }
    c.ipc = true;
    c.mode = r.session.layer_mode;
    c.generation = r.session.generation;
    c.capture_name = viple_vr_ipc::field_str(r.session.capture_name, sizeof(r.session.capture_name));
    c.has_profile = (r.session.flags & viple_vr_ipc::kSessionLayerProfile) != 0;
    if (c.has_profile) {
      size_t pos = 0;
      const std::string &t = r.layer_profile;
      while (pos < t.size()) {
        size_t end = t.find('\n', pos);
        if (end == std::string::npos) end = t.size();
        const size_t eq = t.find('=', pos);
        if (eq != std::string::npos && eq < end && eq > pos) c.kv[t.substr(pos, eq - pos)] = t.substr(eq + 1, end - eq - 1);
        pos = end + 1;
      }
    }
    if (c.mode == (uint32_t) viple_vr_ipc::LayerMode::Off) vos::conn_close(fd);
    else c.fd = fd;  // 留著：server 以此知道 layer 還在
    return c;
  }();
  return c;
}

// 取代 getenv("VIPLE_MIRROR_*")：規則見檔頭
const char *vcfg(const char *key) {
  const LayerCfg &c = layer_cfg();
  if (c.ipc) {
    if (c.mode == (uint32_t) viple_vr_ipc::LayerMode::Off) return nullptr;
    if (c.has_profile) {
      auto it = c.kv.find(key);
      return it == c.kv.end() ? nullptr : it->second.c_str();
    }
  }
  return getenv(key);
}

// §DUAL-SWAP-EYES（2026-12-30）：這一場要不要把左右眼對調（強卡 A 畫使用者的右眼）。
// 設定只有這一邊有（vcfg：正式場次看 server 下發的 profile，開發場次看環境變數；規則同 VIPLE_MIRROR_ASYM_VRS），
// runtime 在 xrCreateSession 用下面的匯出 viple_dualgpu_swap_eyes() 來問；runtime 決定完用
// viple_vr_swap_eyes_state() 公布，layer 送標籤前再問回來。兩邊都確定才對調（../common/viple_swap_eyes.h 的 decide）。
// 決定結果存在 g_swap_decision／g_swap_on_cached：mine 是 off 時不用問 runtime 就確定 off。
// 建環時（send_init）每次重新問 runtime，runtime 那邊一場只決定一次、不會中途變；runtime 還 unknown
// （場次還沒建）時沿用上一次已定的值。熱路徑（每幀每個 fence）只讀 g_swap_on_cached，不查設定、不找匯出。
std::atomic<uint32_t> g_swap_decision {(uint32_t) vswap::decision_e::unknown};
std::atomic<bool> g_swap_on_cached {false};

uint32_t swap_eyes_decision() {
  const vswap::decision_e mine = vswap::parse(vcfg("VIPLE_MIRROR_SWAP_EYES"));
  uint32_t rt = (uint32_t) vswap::decision_e::unknown;
  if (mine == vswap::decision_e::on) {
    // 每一次建環都重新問（建環不頻繁）：同一個行程換一場 XR session 時 runtime 的決定可能不同，
    // 不能用第一場的鎖存套到第二場。runtime 還 unknown（場次未建）時沿用上一次已定的值、沒定過就 unknown
    using SwapEyesStateFn = uint32_t (*)();
    if (auto fn = (SwapEyesStateFn) viple_vr_ipc::find_runtime_export("viple_vr_swap_eyes_state")) rt = fn();
  }
  const vswap::decision_e eff = vswap::decide(mine, (vswap::decision_e) rt);
  if (eff == vswap::decision_e::unknown) return g_swap_decision.load(std::memory_order_acquire);
  const bool was_on = g_swap_on_cached.load(std::memory_order_acquire);
  g_swap_decision.store((uint32_t) eff, std::memory_order_release);
  g_swap_on_cached.store(vswap::enabled(eff), std::memory_order_release);
  if (vswap::enabled(eff) && !was_on) {
    logfmt("[VIPLE-VR-DUAL] swap-eyes: on (VIPLE_MIRROR_SWAP_EYES=1, runtime confirmed) the strong GPU draws the user's right eye; eye 0's ring is labelled right");
  }
  return (uint32_t) eff;
}

/// 已經算過的決定（不觸發詢問）：給每幀路徑用。還沒算過回 false（不對調，fail-safe）
bool swap_eyes_on_cached() {
  return g_swap_on_cached.load(std::memory_order_acquire);
}

// 給 OpenXR runtime 問（viple_vr_ipc::query_dual_layer）：Unknown→DualReady／DualDeclined，在應用程式的 vkCreateDevice 決定
std::atomic<uint32_t> g_dual_state {(uint32_t) viple_vr_ipc::LayerState::Unknown};

void set_dual_state(viple_vr_ipc::LayerState s, const char *why) {
  const uint32_t prev = g_dual_state.exchange((uint32_t) s, std::memory_order_acq_rel);
  const char *name = s == viple_vr_ipc::LayerState::DualReady ? "dual-ready" : (s == viple_vr_ipc::LayerState::DualDegraded ? "degraded" : "declined");
  if (prev != (uint32_t) s) logfmt("[VIPLE-VR-DUAL] layer state %s (%s)", name, why);
}

// §DUAL-ABANDON（2026-12-16）：vkCreateDevice 只要有分眼設定與第二張卡就先宣告 DualReady，但裝置之後可能決定不建第二張卡
//（多 pass 模式只替 DXVK 的繪圖裝置建；Unity／Source2 的原生 Vulkan 裝置直通）。這時狀態沒有改回來，runtime 把擷取交給 layer、
// layer 又沒有第二張卡可擷取 → 整場零幀，server 等滿 120 秒才退回單卡（12-16 Little Nightmares VR、Half-Life: Alyx）。
// 判斷不能放在「某個裝置放棄」的當下：xrizer 為了問 runtime 開的暫時裝置（engine=''）會比遊戲的 DXVK 裝置早出現，
// 那時就改成不分眼會讓後面真正的裝置失去機會。改成 runtime 來問狀態時才判斷：XR 的顏色 swapchain 已經在這個行程建好
//（eye_state 的 kVipleEyeFlagImages＋pid），而整個行程還沒有任何裝置開始建第二張卡，才算放棄。
// 本來能分眼的遊戲不受影響：runtime 建 swapchain 影像的 vkCreateImage 會經過 layer 的 CreateImage→ensure_b()，
// 旗標出現之前遊戲裝置一定已經開始建第二張卡（g_dual_b_begun）。
std::atomic<bool> g_dual_b_begun {false};  // 行程裡有裝置開始建第二張卡（只增不減）
std::atomic<bool> g_dual_abandon {false};  // 有裝置決定不建第二張卡（只是候選，還不算放棄）
std::atomic<bool> g_dual_abandoned {false};  // 已判定放棄分眼（之後沒有裝置開始建第二張卡就一直回 DualDeclined）
std::mutex g_dual_abandon_mu;
std::string g_dual_abandon_why;  // 給 log 與 server 的原因；g_dual_abandon_mu 保護

// 裝置決定不建第二張卡時記一筆（ensure_b()）。engine 名稱非空的優先留（暫時裝置是空字串，遊戲裝置才有名字）
void note_dual_abandon(int devno, const char *engine, const char *why) {
  std::lock_guard lk(g_dual_abandon_mu);
  const bool named = engine && engine[0];
  if (g_dual_abandon_why.empty() || named) {
    char b[160];
    snprintf(b, sizeof b, "%s: device #%d engine='%s'", why, devno, engine ? engine : "");
    g_dual_abandon_why = b;
  }
  g_dual_abandon.store(true, std::memory_order_release);
}

// §DUAL-NVK（2026-12-16）：原生 Vulkan 引擎（VIPLE_MIRROR_MP_ENGINE 指定的，例：Unity）分眼。擷取的觸發靠 render pass 的目標認出
// XR swapchain，認不出來就一幀都不會擷取，而第二張卡已經建好、上面的 §DUAL-ABANDON 不會成立。這裡給「一幀都還沒擷取成功」的退路：
// 把狀態改成 DualDeclined，runtime 重問時接手自己擷取。已經擷取成功過的走 split_disable（第一張卡送兩眼），兩條路不能混用——
// runtime 只在 DualDeclined 接手，split_disable 之後的擷取又靠這時壞掉的那個觸發。
// 這幾個是行程層級的：runtime 來問時不在任何裝置的情境裡。DXVK 裝置從來不會動到它們。
std::atomic<bool> g_nvk_b {false};  // 有原生 Vulkan 的分眼裝置建好第二張卡
std::atomic<uint64_t> g_nvk_trig {0}, g_nvk_caps {0};  // 擷取被觸發／真的送出的次數
std::atomic<uint32_t> g_nvk_conn_ok {0}, g_nvk_conn_fail {0}, g_nvk_ring_fail {0};
std::atomic<bool> g_nvk_sock {false};  // layer 手上還有擷取連線：runtime 接手之前要先關掉，同一眼不可以有兩條
std::atomic<bool> g_nvk_stop {false};  // 決定退回單卡：裝置在下一次送出時關連線、停分眼
std::atomic<bool> g_nvk_declined {false};  // 已經回過 DualDeclined，之後一直回
std::string g_nvk_why;  // g_dual_abandon_mu 保護（下一個也是）
uint32_t g_nvk_reason = (uint32_t) viple_vr_ipc::DegradeReason::Unsupported;

void nvk_request_stop(const char *why, uint32_t reason) {
  std::lock_guard lk(g_dual_abandon_mu);
  if (g_nvk_stop.load(std::memory_order_acquire)) return;
  g_nvk_why = why;
  g_nvk_reason = reason;
  g_nvk_stop.store(true, std::memory_order_release);
}

// 告訴 server 這一場雙卡沒成。只有 Unsupported 會被記成這款遊戲分不了眼
void nvk_report_declined(uint32_t reason, const char *why) {
  static std::atomic<bool> sent {false};
  if (sent.exchange(true)) return;
  const LayerCfg &c = layer_cfg();
  if (c.fd < 0) return;
  const viple_vr_ipc::LayerReport m = viple_vr_ipc::make_layer_report(viple_vr_ipc::LayerState::DualDeclined, (viple_vr_ipc::DegradeReason) reason, (uint32_t) getpid(), why);
  const ssize_t n = vos::conn_send_nb(c.fd, &m, sizeof m);
  logfmt("[VIPLE-DUAL-NVK] reported dual-declined to the server (%s: %s)%s", viple_vr_ipc::degrade_reason_name(reason), why, n == (ssize_t) sizeof m ? "" : " - send failed");
}

// s：一般的狀態。還沒擷取成功就被一般的 split_disable 停掉（DualDegraded）的也要往下判斷：之後由第一張卡送兩眼，靠的是同一個觸發
// 與連線，那邊壞的話一樣整場零幀，而 runtime 只在 DualDeclined 接手。投影層第一次出現之後等 1500 格（144 Hz 約 10 秒）還沒有任何觸發＝這款遊戲接不上：
// 開場常先交一陣子還沒畫東西的幀，180 格會在真的開始畫之前就放棄（12-16 Little Nightmares VR）。環建不起來等 180 格；觸發了卻沒有畫面（連不上、
// 找不到影子…）多給一些時間（連線每 0.5 秒重試一次）。都落在 runtime 的重問視窗內（投影層出現後 2700 幀、每 45 幀問一次）
uint32_t nvk_state_for_runtime(uint32_t s) {
  if (g_nvk_declined.load(std::memory_order_acquire)) return (uint32_t) viple_vr_ipc::LayerState::DualDeclined;
  if (s != (uint32_t) viple_vr_ipc::LayerState::DualReady && s != (uint32_t) viple_vr_ipc::LayerState::DualDegraded) return s;
  if (!g_nvk_stop.load(std::memory_order_acquire)) {
    if (g_nvk_caps.load(std::memory_order_relaxed)) return s;
    static std::atomic<VipleEyeState *> eye_p {nullptr};
    static std::atomic<uint64_t> t0 {0};
    VipleEyeState *eye = eye_p.load(std::memory_order_acquire);
    if (!eye) {
      const char *how = "";
      void *p = vos::eye_state_map(sizeof(VipleEyeState), &how);
      if (!p) return s;
      if (((VipleEyeState *) p)->magic != kVipleEyeMagic) {
        vos::eye_state_unmap(p, sizeof(VipleEyeState));
        return s;
      }
      eye = (VipleEyeState *) p;
      eye_p.store(eye, std::memory_order_release);
    }
    // Linux 的 eye_state 是共用檔，會留著上一個行程的旗標：pid 一定要比
    if (!(__atomic_load_n(&eye->flags, __ATOMIC_ACQUIRE) & kVipleEyeFlagProj) || eye->pid != (uint32_t) getpid()) return s;
    const uint64_t t = __atomic_load_n(&eye->frame_tick, __ATOMIC_ACQUIRE);
    uint64_t b = t0.load(std::memory_order_relaxed);
    if (!b || t < b) t0.store(b = t ? t : 1, std::memory_order_relaxed);  // 第一次看到投影層，或同一個行程開了新的 session
    const uint64_t dt = t > b ? t - b : 0;
    const uint64_t trig = g_nvk_trig.load(std::memory_order_relaxed);
    const bool conn = g_nvk_conn_ok.load(std::memory_order_relaxed) != 0;
    static std::atomic<uint64_t> t1 {0};  // 第一次看到觸發的 tick：「觸發了卻沒有畫面」從這裡起算
    uint64_t b1 = t1.load(std::memory_order_relaxed);
    if (trig && (!b1 || t < b1)) t1.store(b1 = t ? t : 1, std::memory_order_relaxed);
    const uint64_t dt1 = trig && t > b1 ? t - b1 : 0;
    char w[96];
    if (dt >= 1500 && !trig) {
      nvk_request_stop("native Vulkan: no capture trigger on the XR swapchain", (uint32_t) viple_vr_ipc::DegradeReason::Unsupported);
    } else if (dt1 >= 180 && !conn && g_nvk_ring_fail.load(std::memory_order_relaxed) && !g_nvk_conn_fail.load(std::memory_order_relaxed)) {
      // 試過連線就代表環建成過（前幾次失敗、重試成功）：問題在連線，不可以記成這款遊戲分不了眼，留給下面的 900 格判斷
      nvk_request_stop("native Vulkan: capture ring cannot be created", (uint32_t) viple_vr_ipc::DegradeReason::Unsupported);
    } else if (dt1 >= 900) {
      const bool unreach = !conn && g_nvk_conn_fail.load(std::memory_order_relaxed) != 0;
      snprintf(w, sizeof w, unreach ? "native Vulkan: capture connection failed %llu times" : "native Vulkan: %llu capture triggers, no frame sent",
        (unsigned long long) (unreach ? g_nvk_conn_fail.load(std::memory_order_relaxed) : trig));
      nvk_request_stop(w, (uint32_t) (unreach ? viple_vr_ipc::DegradeReason::CaptureUnreachable : viple_vr_ipc::DegradeReason::Unsupported));
    } else return s;
  }
  // 連線還開著：等裝置在下一次送出時關掉再交給 runtime（下一次重問；裝置一直沒有送出就不等了）
  static std::atomic<uint32_t> waited {0};
  if (g_nvk_sock.load(std::memory_order_acquire) && waited.fetch_add(1) < 3) return s;
  if (g_nvk_declined.exchange(true)) return (uint32_t) viple_vr_ipc::LayerState::DualDeclined;
  std::string why;
  uint32_t reason;
  {
    std::lock_guard lk(g_dual_abandon_mu);
    why = g_nvk_why, reason = g_nvk_reason;
  }
  set_dual_state(viple_vr_ipc::LayerState::DualDeclined, why.c_str());
  logfmt("[VIPLE-DUAL-NVK] 一幀都沒擷取成功（觸發 %llu 次、連上 %u 次、連不上 %u 次、環建立失敗 %u 次）：%s；交回 runtime 擷取", (unsigned long long) g_nvk_trig.load(),
    g_nvk_conn_ok.load(), g_nvk_conn_fail.load(), g_nvk_ring_fail.load(), why.c_str());
  nvk_report_declined(reason, why.c_str());
  return (uint32_t) viple_vr_ipc::LayerState::DualDeclined;
}

// runtime 問狀態（viple_dualgpu_layer_state()）時呼叫：不在任何裝置的情境裡，不可以用 g
uint32_t dual_state_for_runtime() {
  const uint32_t s = g_dual_state.load(std::memory_order_acquire);
  if (g_nvk_b.load(std::memory_order_acquire)) return nvk_state_for_runtime(s);
  if (g_dual_b_begun.load(std::memory_order_acquire) || !g_dual_abandon.load(std::memory_order_acquire)) return s;
  if (s != (uint32_t) viple_vr_ipc::LayerState::DualReady) return s;
  // 判定過一次之後，別的裝置（例如晚到的暫時裝置）在 vkCreateDevice 又設回 DualReady 也照回不分眼
  if (g_dual_abandoned.load(std::memory_order_acquire)) return (uint32_t) viple_vr_ipc::LayerState::DualDeclined;
  std::lock_guard lk(g_dual_abandon_mu);
  if (g_dual_abandoned.load(std::memory_order_acquire)) return (uint32_t) viple_vr_ipc::LayerState::DualDeclined;
  static VipleEyeState *eye = nullptr;  // 行程層級的映射（每個裝置的 g.eye 這裡拿不到）；g_dual_abandon_mu 保護
  if (!eye) {
    const char *how = "";
    void *p = vos::eye_state_map(sizeof(VipleEyeState), &how);
    if (!p) return s;
    if (((VipleEyeState *) p)->magic != kVipleEyeMagic) {
      vos::eye_state_unmap(p, sizeof(VipleEyeState));
      return s;
    }
    eye = (VipleEyeState *) p;
  }
  // Linux 的 eye_state 是共用檔，會留著上一個行程的旗標：pid 一定要比
  if (!(__atomic_load_n(&eye->flags, __ATOMIC_ACQUIRE) & kVipleEyeFlagImages) || eye->pid != (uint32_t) getpid()) return s;
  if (g_dual_b_begun.load(std::memory_order_acquire)) return s;
  g_dual_abandoned.store(true, std::memory_order_release);
  set_dual_state(viple_vr_ipc::LayerState::DualDeclined, g_dual_abandon_why.c_str());
  logfmt("[VIPLE-VR-DUAL] 放棄分眼：XR swapchain 已建立、行程裡沒有任何裝置建第二張卡（%s），交回 runtime 擷取", g_dual_abandon_why.c_str());
  // 讓 server 知道這一場雙卡沒成（舊版 server 對 DualDeclined 只記一行 log）。每個行程只會走到這裡一次
  const LayerCfg &c = layer_cfg();
  if (c.fd >= 0) {
    const viple_vr_ipc::LayerReport m = viple_vr_ipc::make_layer_report(viple_vr_ipc::LayerState::DualDeclined, viple_vr_ipc::DegradeReason::Unsupported, (uint32_t) getpid(),
      g_dual_abandon_why.c_str());
    const ssize_t n = vos::conn_send_nb(c.fd, &m, sizeof m);
    logfmt("[VIPLE-VR-DUAL] reported dual-declined to the server (%s)%s", g_dual_abandon_why.c_str(), n == (ssize_t) sizeof m ? "" : " - send failed");
  }
  return (uint32_t) viple_vr_ipc::LayerState::DualDeclined;
}

// §VR-DUALGPU B5：場次中途停分眼 → 在握手留著的控制連線上回報 server（server 記失敗紀錄、通知頭盔）。
// 每個行程只報一次；沒有 server 連線（開發腳本、環境變數設定）只記 log
void report_degraded(uint32_t reason, const char *detail) {
  static std::atomic<bool> sent {false};
  set_dual_state(viple_vr_ipc::LayerState::DualDegraded, detail ? detail : "");
  if (sent.exchange(true)) return;
  const LayerCfg &c = layer_cfg();
  if (c.fd < 0) {
    logfmt("[VIPLE-VR-DUAL] stopped splitting the eyes (%s: %s); no server connection to report it", viple_vr_ipc::degrade_reason_name(reason), detail ? detail : "");
    return;
  }
  const viple_vr_ipc::LayerReport m = viple_vr_ipc::make_layer_report(viple_vr_ipc::LayerState::DualDegraded, (viple_vr_ipc::DegradeReason) reason, (uint32_t) getpid(), detail);
  const ssize_t n = vos::conn_send_nb(c.fd, &m, sizeof m);
  logfmt("[VIPLE-VR-DUAL] reported dual-degraded to the server (%s: %s)%s", viple_vr_ipc::degrade_reason_name(reason), detail ? detail : "",
    n == (ssize_t) sizeof m ? "" : " - send failed");
}

// §VR-COMPAT（2026-12-09）：分眼成立時每個 MP-STAT 視窗報一次「draw 真的有沒有分到單眼」（viple_vr_ipc::make_split_stats），
// server 看它抓「名義上一卡一眼、其實兩張卡都畫兩眼」（12-09 host：ETT 新版＋OpenComposite 認不出眼睛陣列，左眼=0 右眼=0，
// 第二張卡畫全部、比單卡還慢又過熱）。只報前 60 次（約 5 分鐘）：判斷只看開場那一段，也免得舊 server 一直記 log
// split_draws／eye_draws：分到單眼的 draw（逐眼分類的左右眼＋multiview 分眼）／逐眼分類看過的全部；one_gpu_draws／side_draws：因逐眼路由只送一張卡的／送卡的全部
void report_split_stats(uint64_t split_draws, uint64_t eye_draws, uint64_t one_gpu_draws, uint64_t side_draws, double frames, const char *detail) {
  static std::atomic<uint32_t> sent {0};
  if (side_draws == 0 || frames <= 0.0 || g_dual_state.load(std::memory_order_acquire) != (uint32_t) viple_vr_ipc::LayerState::DualReady) return;
  const LayerCfg &c = layer_cfg();
  if (c.fd < 0 || sent.fetch_add(1) >= 60) return;
  // 沒有逐眼分類（eye_draws==0）時照樣送，split=0：伺服器才看得到「雙卡沒分眼」的情況
  const uint64_t split = eye_draws == 0 ? 0 : split_draws > eye_draws ? eye_draws : split_draws;
  const viple_vr_ipc::LayerReport m = viple_vr_ipc::make_split_stats((uint32_t) getpid(), (uint32_t) (eye_draws == 0 ? 0 : split * 1000 / eye_draws),
    (uint32_t) (one_gpu_draws * 1000 / side_draws), (uint32_t) ((double) side_draws / frames + 0.5), detail);
  vos::conn_send_nb(c.fd, &m, sizeof m);
}

// §DUAL-VERIFY（2026-12-17）：一次「兩張卡各畫一份右眼」核對的結果（viple_layer_verify.inc）。舊 server 只記一行 log
void report_verify(viple_vr_ipc::VerifyOutcome outcome, uint32_t worst_block, uint32_t bad_permille, uint32_t frames, const char *detail) {
  const LayerCfg &c = layer_cfg();
  if (c.fd < 0) return;
  const viple_vr_ipc::LayerReport m = viple_vr_ipc::make_verify_result((uint32_t) getpid(), outcome, worst_block, bad_permille, frames, detail);
  if (vos::conn_send_nb(c.fd, &m, sizeof m) != (ssize_t) sizeof m) logf("[VIPLE-DUAL-VERIFY] could not send the result to the server");
}

void log_cfg_once() {
  static std::atomic<bool> done {false};
  if (done.exchange(true)) return;
  const LayerCfg &c = layer_cfg();
  if (!c.ipc) {
    logfmt("[VIPLE-VR-DUAL] layer settings from environment variables: %s", c.why.c_str());
    return;
  }
  if (!c.why.empty()) {
    logfmt("[VIPLE-VR-DUAL] pass-through: %s", c.why.c_str());
    return;
  }
  logfmt("[VIPLE-VR-DUAL] server session gen=%u appid=%u mode=%u settings=%s (%zu keys) capture=%s", c.generation, c.steam_appid, c.mode,
    c.mode == (uint32_t) viple_vr_ipc::LayerMode::Off ? "off (pass-through)" : (c.has_profile ? "from server" : "from environment variables"),
    c.kv.size(), c.capture_name.empty() ? "path" : ("@" + c.capture_name).c_str());
  for (const auto &[k, v] : c.kv) logfmt("[VIPLE-VR-DUAL]   %s=%s", k.c_str(), v.c_str());
}
