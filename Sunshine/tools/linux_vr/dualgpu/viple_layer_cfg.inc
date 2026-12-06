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

// Wine／Proton 的輔助程式：和遊戲在同一棵 Steam 行程樹、SteamAppId 也一樣，server 的遊戲過濾擋不掉（12-07 端到端實測
// explorer.exe、xalia.exe、Proton 的 steam.exe 都拿到 dual）。它們不是遊戲，一律當成 Off，連 server 都不連
bool is_wine_helper(const char *comm) {
  static const char *const kHelpers[] = {"explorer.exe", "xalia.exe", "steam.exe", "services.exe", "winedevice.exe", "plugplay.exe",
    "svchost.exe", "rpcss.exe", "tabtip.exe", "conhost.exe", "wineboot.exe", "start.exe", "rundll32.exe", "winemenubuilder.exe",
    "wineserver", "pressure-vessel-wrap", "steam-runtime-launcher-service"};
  for (const char *h : kHelpers)
    if (strcasecmp(comm, h) == 0) return true;
  return false;
}

std::string self_comm() {
  char buf[64] = {};
  const int fd = open("/proc/self/comm", O_RDONLY | O_CLOEXEC);
  if (fd < 0) return {};
  const ssize_t n = read(fd, buf, sizeof(buf) - 1);
  close(fd);
  std::string s(buf, n > 0 ? (size_t) n : 0);
  while (!s.empty() && (s.back() == '\n' || s.back() == ' ')) s.pop_back();
  return s;
}

const LayerCfg &layer_cfg() {
  static const LayerCfg c = [] {
    LayerCfg c;
    if (const char *a = getenv("SteamAppId")) c.steam_appid = (uint32_t) strtoul(a, nullptr, 10);
    const std::string comm = self_comm();
    if (is_wine_helper(comm.c_str())) {
      // 當成「連上了、server 說 Off」：vcfg 一律回 nullptr＝直通，環境變數也不看
      c.ipc = true;
      c.mode = (uint32_t) viple_vr_ipc::LayerMode::Off;
      c.why = "helper process " + comm;
      return c;
    }
    const uid_t uid = getuid();
    std::string err;
    const int fd = viple_vr_ipc::connect_abstract(viple_vr_ipc::control_name(uid), uid, &err);
    if (fd < 0) {
      c.why = "no VR session on the control socket (" + err + ")";
      return c;
    }
    viple_vr_ipc::HandshakeResult r =
      viple_vr_ipc::handshake(fd, viple_vr_ipc::make_hello(viple_vr_ipc::Role::Layer, (uint32_t) getpid(), c.steam_appid, "layer"), 1000);
    for (int &f : r.region_fd) {
      if (f >= 0) close(f);
      f = -1;
    }
    if (!r.ok) {
      close(fd);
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
    if (c.mode == (uint32_t) viple_vr_ipc::LayerMode::Off) close(fd);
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
  if (prev != (uint32_t) s) logfmt("[VIPLE-VR-DUAL] layer state %s (%s)", s == viple_vr_ipc::LayerState::DualReady ? "dual-ready" : "declined", why);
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
