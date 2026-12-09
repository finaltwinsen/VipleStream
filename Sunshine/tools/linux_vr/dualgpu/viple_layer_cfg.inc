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

// 給 OpenXR runtime 問（viple_vr_ipc::query_dual_layer）：Unknown→DualReady／DualDeclined，在應用程式的 vkCreateDevice 決定
std::atomic<uint32_t> g_dual_state {(uint32_t) viple_vr_ipc::LayerState::Unknown};

void set_dual_state(viple_vr_ipc::LayerState s, const char *why) {
  const uint32_t prev = g_dual_state.exchange((uint32_t) s, std::memory_order_acq_rel);
  const char *name = s == viple_vr_ipc::LayerState::DualReady ? "dual-ready" : (s == viple_vr_ipc::LayerState::DualDegraded ? "degraded" : "declined");
  if (prev != (uint32_t) s) logfmt("[VIPLE-VR-DUAL] layer state %s (%s)", name, why);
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
