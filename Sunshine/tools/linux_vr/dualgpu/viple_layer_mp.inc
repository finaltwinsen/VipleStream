// SPDX-License-Identifier: GPL-3.0-only
// 多 pass 立體（VIPLE_MIRROR_MP=1；probe＝只記錄、不分眼）：遊戲左右眼各畫進自己的一張貼圖（Unity Multi Pass 經 xrizer），
// 不是並排、也不是貼圖陣列，所以不能靠 viewport 在左半或右半分眼。
//
// 眼別怎麼來：OpenXR runtime 把顏色 swapchain 的 VkImage 清單寫在 eye_state；遊戲（xrizer）在送出一幀時把
// 左眼貼圖複製到 swapchain 的第 0 層、右眼複製到第 1 層。看到這個複製，來源那張貼圖就記成那一眼（Img::mp_tag）。
// 之後 BeginRendering 的 color／resolve 目標若是記過的貼圖，這一層繪圖的 draw 只送那一眼的卡；
// 同一層繪圖的 MSAA color、深度跟著記成同一眼（之後又被另一眼用到就改記「共用」，共用的兩張卡都畫）。
// 不屬於任何一眼的繪圖（陰影、共用的中間貼圖、桌面視窗）兩張卡都畫，所以每張卡上自己那一眼看到的內容和單卡相同。
//
// 擷取：兩眼都複製進 swapchain 的那一筆提交之後，第一張卡把 swapchain 第 0 層、第二張卡把第 1 層各自複製到
// 自己的擷取環（各一條 VXR1 連線，帶 device_uuid 與眼別）。tick 用 eye_state 的 frame_tick（runtime 蓋章用同一個值）。
// 連線斷了（client 斷線時 server 會拆掉 socket）或一開始就連不上：每 0.5 秒試一次，連上重送 InitMsg 與記憶體 FD。
// 停分眼（第二張卡壞掉、server 要求…）時立即重連，右眼也從第一張卡送（mp_degrade_capture、viple_layer_bfail.inc）。
//
// 每眼一個 swapchain（§VR-DUALGPU-WIN 2026-12-08）：OpenComposite（Windows 的 OpenVR→OpenXR）與每眼各開一個 swapchain 的
// OpenXR 程式，兩眼各複製進「自己那個只有一層的 swapchain」的第 0 層，看層數分不出左右。runtime 在投影層第一次用到 swapchain 時
// 記下它是哪個 view（eye_state 的 proj_eye），這時眼別看 swapchain 本身（mp_sc_eye）；擷取時兩張卡各從自己那一眼的 swapchain 拷。
// 兩眼共用一個兩層 swapchain（xrizer）的路徑不受影響。
//
// 已知限制：
//   - 眼別是從「複製」學的：第一幀兩張卡都畫，從第二幀開始分。
//   - 另一張卡上那一眼的貼圖內容是舊的；CPU 讀回眼睛貼圖、或拿另一眼的貼圖當輸入的繪圖會拿到舊內容。
//   - OpenXR 的平面層（quad）由 runtime 在 xrEndFrame 交清單、補畫進擷取的畫面（§DUAL-QUAD，viple_layer_quad.inc）；圓柱、天空盒等其他層型還不畫。

int mp_mode() {
  if (g_mp.mode < 0) {
    const char *e = vcfg("VIPLE_MIRROR_MP");
    int m = (!e || !e[0] || e[0] == '0') ? 0 : (std::strcmp(e, "probe") == 0 ? 2 : 1);
    if (const char *l = vcfg("VIPLE_MIRROR_MPLOG")) {
      unsigned long long a = 0, b = 0;
      if (sscanf(l, "%llu:%llu", &a, &b) == 2) g_mp.log_from = a, g_mp.log_n = b;
    }
    if (const char *v = vcfg("VIPLE_MIRROR_MP_VERIFY")) g_mp.verify = v[0] == 'A' ? 1 : (v[0] == 'B' ? 2 : 0);
    if (g_mp.verify) logfmt("多 pass 立體核對：第 %d 張卡兩眼都畫（等於單卡），傾印的 tick 多存它畫的另一眼（t<tick>_ref.raw）", g_mp.verify);
    if (const char *t = vcfg("VIPLE_MIRROR_PTRACE"); t && t[0] == '1') vos::allow_any_tracer();  // 偵錯：讓不是祖先的 gdb 也能附加（ptrace_scope=1）
    const char *p = vcfg("VIPLE_MIRROR_MP_PROP");
    g_mp.prop = p && p[0] == '1';
    g_mp.mode = m;
    if (m)
      logfmt("多 pass 立體：%s；記錄第 %llu 幀起 %llu 幀；來源往上傳=%d", m == 2 ? "只記錄（單卡直通）" : "分眼（每眼各自一張貼圖）", (unsigned long long) g_mp.log_from,
        (unsigned long long) g_mp.log_n, g_mp.prop ? 1 : 0);
  }
  return g_mp.mode;
}

bool mp_logging() {
  const uint64_t f = g_mp.frame.load(std::memory_order_relaxed);
  return g_mp.log_n && f >= g_mp.log_from && f < g_mp.log_from + g_mp.log_n;
}

bool mp_is_sc(uint64_t key) {
  map_eye();
  if (!g.eye || !(g.eye->flags & kVipleEyeFlagImages) || g.eye->pid != (uint32_t) getpid()) return false;
  // 新的 runtime 另外給「投影層引用過的 swapchain」：遊戲的 overlay（平面層）也是顏色 swapchain，不可以當成眼睛的畫面
  //（拳擊遊戲一進場景開了 7 個 overlay swapchain，擷取看到尺寸不同的那一張就停了）。第一幀交出去之前還沒有這份清單，先用全部。
  if (g.eye->flags & kVipleEyeFlagProj) {
    const uint32_t np = std::min(g.eye->proj_count, kVipleEyeMaxImages);
    for (uint32_t i = 0; i < np; i++)
      if (g.eye->proj_image[i] == key) return true;
    return false;
  }
  const uint32_t n = std::min(g.eye->sc_count, kVipleEyeMaxImages);
  for (uint32_t i = 0; i < n; i++)
    if (g.eye->sc_image[i] == key) return true;
  return false;
}

// 每眼一個 swapchain：這張 swapchain 影像在投影層是哪一眼（0 左、1 右）。兩眼共用一個兩層 swapchain、runtime 沒給、或不是眼睛的畫面回 -1
int mp_sc_eye(uint64_t key) {
  map_eye();
  if (!g.eye || !(g.eye->flags & kVipleEyeFlagProjEye) || g.eye->pid != (uint32_t) getpid()) return -1;
  const uint32_t np = std::min(g.eye->proj_count, kVipleEyeMaxImages);
  for (uint32_t i = 0; i < np; i++)
    if (g.eye->proj_image[i] == key) {
      const int e = g.eye->proj_eye[i];
      return (e == 0 || e == 1) ? e : -1;
    }
  return -1;
}

constexpr uint32_t kMpViewValid = 1u, kMpViewFlipX = 2u, kMpViewFlipY = 4u;  // mp_read_proj_views() 給的 valid

bool mp_read_proj_views(VipleEyeState::ProjView out[2]) {
  map_eye();
  if (!g.eye || !(g.eye->flags & kVipleEyeFlagProjRect) || g.eye->pid != (uint32_t) getpid()) return false;
  bool ok = false;
  for (int tries = 0; tries < 16; tries++) {
    const uint32_t s1 = __atomic_load_n(&g.eye->proj_rect_seq, __ATOMIC_ACQUIRE);
    if (s1 & 1u) continue;
    out[0] = g.eye->proj_view[0];
    out[1] = g.eye->proj_view[1];
    std::atomic_thread_fence(std::memory_order_acquire);
    const uint32_t s2 = __atomic_load_n(&g.eye->proj_rect_seq, __ATOMIC_RELAXED);
    if (s1 == s2) {
      ok = out[0].valid != 0 || out[1].valid != 0;
      break;
    }
  }
  if (!ok) return false;
  // 測試鉤子：從 server 下發的 profile（含 dual-test.conf）讀一次設定，只縮裁切與建環寬高，偏移不變
  static const uint32_t kJitterPeriod = [] {
    const char *e = vcfg("VIPLE_TEST_RECT_JITTER");
    const uint32_t p = mp_rect_jitter_period(e);
    if (p) {
      const int mode = (p == kMpRectJitterPeriod2) ? 2 : 1;
      logfmt("test hook VIPLE_TEST_RECT_JITTER=%d enabled: proj_view width/height rotates 100%%/94%%/88%% every %u frames", mode, p);
    }
    return p;
  }();
  if (kJitterPeriod) {
    static uint64_t jitter_frames = 0;
    const int pct = mp_rect_jitter_pct(jitter_frames++, kJitterPeriod);
    if (pct != 100) {
      for (int e = 0; e < 2; e++) {
        if (!out[e].valid || out[e].w <= 0 || out[e].h <= 0) continue;
        mp_apply_rect_jitter(out[e].w, out[e].h, pct);
      }
    }
  }
  // §RECT-FLIP（2026-12-16）：負的寬或高＝這個方向要翻轉（OpenComposite 與 xrizer 都用它表示遊戲送來的是上下顛倒的貼圖；
  // The Forest、Tilt Brush）。換成正的範圍，翻轉記在 valid 的旗標裡。之前當成無效區域，整張並排貼圖被塞進每一眼、而且顛倒。
  for (int e = 0; e < 2; e++) {
    if (!out[e].valid) continue;
    out[e].valid = kMpViewValid;
    if (out[e].w < 0) out[e].x += out[e].w, out[e].w = -out[e].w, out[e].valid |= kMpViewFlipX;
    if (out[e].h < 0) out[e].y += out[e].h, out[e].h = -out[e].h, out[e].valid |= kMpViewFlipY;
  }
  return true;
}

// 投影層的 imageRect 是不是「左眼取左半、右眼取右半」（寬 w 的影像）。每眼一個 swapchain、但每個 swapchain 都裝整張並排影像時用
bool mp_views_are_halves(uint32_t w) {
  VipleEyeState::ProjView pv[2] {};
  if (!mp_read_proj_views(pv) || !pv[0].valid || !pv[1].valid || pv[0].w <= 0 || pv[1].w <= 0) return false;
  const int32_t mid = (int32_t) (w / 2);
  return pv[0].x >= 0 && pv[0].x + pv[0].w <= mid && pv[1].x >= mid && pv[1].x + pv[1].w <= (int32_t) w && pv[0].y == pv[1].y;
}

const char *mp_tag_name(int t) { return t == 1 ? "左眼" : t == 2 ? "右眼" : t == 3 ? "共用" : t == 4 ? "並排" : "未知"; }

// 並排（2026-12-08）：遊戲把兩眼並排畫在同一張貼圖（Unreal 引擎常見；經 xrizer 時左半複製到 XR swapchain 第 0 層、右半到第 1 層）。
// 這種貼圖沒有「屬於哪一眼」：照最近一次複製記眼別的話，它每複製一次就從左眼變右眼、再變回來，畫進它的繪圖就輪流只送一張卡，
// 兩隻眼各缺一半的畫面（12-08 Moss：兩眼全黑）。認法：同一張貼圖兩層都複製過，而且寬高比是眼睛的兩倍。
// 認出之後這張貼圖的尺寸就是「眼睛 RT 尺寸」（和不分 pass 的 viewport 分眼同一套）：畫進這個尺寸的繪圖層，viewport 落在左半的
// draw 只送第一張卡、右半只送第二張卡、跨中線的兩張都畫；擷取照舊是各卡擷取 swapchain 自己那一層。
void mp_sbs_set(uint64_t key, Img &im) {
  im.mp_tag = 4;
  if (!g_mp.sbs || g.eye_rt_w != im.w || g.eye_rt_h != im.h) {
    logfmt("多 pass：影像 %llx %ux%u fmt=%d 是兩眼並排的貼圖（兩眼都從它複製，寬高比是眼睛的兩倍或 imageRect 各取一半）；眼睛 RT 尺寸定為 %ux%u，畫進這個尺寸的繪圖層照 viewport 分眼",
      (unsigned long long) key, im.w, im.h, (int) im.format, im.w, im.h);
    g_mp.sbs_xfer_logs.store(0, std::memory_order_relaxed);  // 換了並排尺寸：§SBS-ISR 診斷重新印前 8 筆
    g_mp.sbs_isr_logs.store(0, std::memory_order_relaxed);
  }
  g_mp.sbs = true;
  g.eye_rt_w = im.w;
  g.eye_rt_h = im.h;
}

void mp_tag_set(uint64_t key, Img &im, int e, const char *why) {  // e：1 左、2 右。遊戲自己複製到 XR swapchain 的那一張，以最近一次為準
  if (im.mp_tag == e || im.mp_tag == 4) return;
  if (im.layers > 1) return;  // 陣列貼圖不是「某一眼的貼圖」；一次畫兩眼的陣列另外記（Img::mvs_eye）
  if (mp_is_sc(key)) return;
  const uint8_t old = im.mp_tag;
  im.mp_tag = (uint8_t) e;
  if (g_mp.tag_logs++ < 200)
    logfmt("多 pass：影像 %llx %ux%u fmt=%d samples=%u layers=%u %s → %s（%s）", (unsigned long long) key, im.w, im.h, (int) im.format, (unsigned) im.samples, im.layers, mp_tag_name(old),
      mp_tag_name(im.mp_tag), why);
}

void mp_evidence(uint64_t key, Img &im, int e);
// copy／blit／resolve：來源、目的、目的層
void mp_note_xfer(Cb *c, VkImage src, VkImage dst, const VkImageSubresourceLayers &ss, const VkImageSubresourceLayers &ds, VkOffset3D src_off, uint32_t w, uint32_t h, const char *kind) {
  if (mp_mode() <= 0) return;
  auto is = g.images.find(K(src)), id = g.images.find(K(dst));
  if (is == g.images.end() || id == g.images.end()) return;
  const bool dsc = mp_is_sc(K(dst));
  if (mp_logging())
    logfmt("MP f=%llu #%u %s cb=%llx src=%llx(%ux%u f%d s%u L%u %s) layer=%u+%u srcOff=%d,%d -> dst=%llx(%ux%u f%d L%u %s%s) layer=%u+%u ext=%ux%u", (unsigned long long) g_mp.frame.load(), g_mp.seq++, kind,
      (unsigned long long) K(c), (unsigned long long) K(src), is->second.w, is->second.h, (int) is->second.format, (unsigned) is->second.samples, is->second.layers, mp_tag_name(is->second.mp_tag),
      ss.baseArrayLayer, ss.layerCount, src_off.x, src_off.y, (unsigned long long) K(dst), id->second.w, id->second.h, (int) id->second.format, id->second.layers, mp_tag_name(id->second.mp_tag), dsc ? " XR-swapchain" : "",
      ds.baseArrayLayer, ds.layerCount, w, h);
  mvs_note_xfer(K(src), is->second, K(dst), id->second, ss, ds, dsc);
  if (dsc) {
    const int se = id->second.layers == 1 ? mp_sc_eye(K(dst)) : -1;  // 每眼一個 swapchain：眼別看 swapchain 本身，不看層
    for (uint32_t l = ds.baseArrayLayer; l < ds.baseArrayLayer + ds.layerCount && l < 2; l++) {
      const uint32_t eye = se >= 0 ? (uint32_t) se : l;
      if (ds.layerCount == 1 && is->second.layers == 1 && is->second.mp_tag != 4 && !mp_is_sc(K(src))) {
        Img &S = is->second;
        const uint64_t wide = (uint64_t) S.w * id->second.h, twice = 2ull * S.h * id->second.w;  // 來源的寬高比 ÷ 眼睛的寬高比 ≈ 2
        const bool twice_wide = wide * 100 >= twice * 95 && wide * 100 <= twice * 105;
        if (se < 0) {
          S.mp_lmask |= (uint8_t) (1u << eye);
          if (S.mp_lmask == 3 && twice_wide) mp_sbs_set(K(src), S);
        } else {
          // 每眼一個 swapchain：同一張貼圖複製進兩眼各自的 swapchain。寬是眼睛的兩倍＝並排（同上）；不是的話兩眼都要它
          // （例：OpenComposite 收到 double-wide 的貼圖時，每眼的 swapchain 也開成兩倍寬、整張複製，再用投影層的 imageRect 選半邊），
          // 照「最近一次」記眼別會每次複製就左右換、畫進它的繪圖只送一張卡；改記「共用」，兩張卡都畫。
          // 另外記一份（mp_emask）：swapchain 的眼別要第一幀交出去之後才知道，第一幀照層數記的 mp_lmask 不算數
          S.mp_emask |= (uint8_t) (1u << eye);
          // 12-16：double-wide 整張複製、再用 imageRect 選半邊的，投影層已經說明左眼取左半、右眼取右半，就是並排：照並排分眼
          // （Windows 的 Moss：314 筆 draw 全部兩張卡都畫、28 fps）。擷取本來就照 imageRect 各取一半，不受影響。
          // 第一幀交出去之前讀不到 imageRect，先記共用，之後的複製再升級成並排
          const bool sbs_by_rect = S.w == id->second.w && S.h == id->second.h && w == S.w && mp_views_are_halves(S.w);
          if (S.mp_emask == 3 && (twice_wide || sbs_by_rect)) mp_sbs_set(K(src), S);
          else if (S.mp_emask == 3 && S.mp_tag != 3) {
            if (g_mp.tag_logs++ < 200)
              logfmt("多 pass：影像 %llx %ux%u 整張複製進兩眼各自的 XR swapchain（%ux%u），不是並排：記成共用，兩張卡都畫", (unsigned long long) K(src), S.w, S.h, id->second.w, id->second.h);
            S.mp_tag = 3;
          }
        }
      }
      if (ds.layerCount == 1 && !(se >= 0 && is->second.mp_tag == 3))
        mp_tag_set(K(src), is->second, (int) eye + 1, se >= 0 ? "複製到這一眼的 XR swapchain" : "複製到 XR swapchain");
      if (c) {
        c->mp_sc = K(dst);
        if (se >= 0) c->mp_sc_e[se] = K(dst);
        c->mp_sc_mask |= (uint8_t) (1u << eye);
        if (g.nvk_log) c->nvk_sc |= (uint8_t) (1u << eye);
      }
    }
  } else if (g_mp.prop && (id->second.mp_tag == 1 || id->second.mp_tag == 2) && is->second.w == id->second.w && is->second.h == id->second.h) {
    mp_tag_set(K(src), is->second, id->second.mp_tag, "整張複製到已知眼別的貼圖");
  } else if (std::strcmp(kind, "resolve") == 0 && is->second.layers == 1 && (id->second.mp_tag == 1 || id->second.mp_tag == 2)) {
    mp_evidence(K(src), is->second, id->second.mp_tag);
  }
  ei_xfer(c, src, dst, ss, ds, w, h);  // §EYE-INTER：眼別認完之後（viple_layer_inter.inc）
  // 診斷：並排場次前 8 筆複製到 XR swapchain 時印出 srcOffset／ext，驗證右眼來源偏移（1987 vs 1988）
  if (dsc && g_mp.sbs) {
    if (g_mp.sbs_xfer_logs.load(std::memory_order_relaxed) < 8) {
      const uint32_t idx = g_mp.sbs_xfer_logs.fetch_add(1, std::memory_order_relaxed);
      if (idx < 8)
        logfmt("SBS xfer #%u (%s): src=%llx(%ux%u) srcOff=(%d,%d) ext=(%ux%u) -> dst=%llx(%ux%u) layer=%u",
          idx, kind, (unsigned long long) K(src), is->second.w, is->second.h, src_off.x, src_off.y, w, h,
          (unsigned long long) K(dst), id->second.w, id->second.h, ds.baseArrayLayer);
    }
  }
}

// 中間貼圖（MSAA color）的眼別要等它被 resolve 到哪一眼的貼圖才知道，可是 draw 在那之前就錄了。
// 桌球（Unity Multi Pass）有兩張 MSAA 貼圖、兩組眼睛貼圖，每一幀對調：同一張 MSAA 貼圖這一幀畫左眼、下一幀畫右眼。
// 所以每張中間貼圖記最近兩次的結果，用它猜下一次：兩次不同＝輪流（猜上上次的）、兩次相同＝固定。
// 每次 resolve 都拿實際結果核對；連續猜對 trust_at 次才照猜的分眼，猜錯一次就歸零、回到兩張卡都畫。
void mp_evidence(uint64_t key, Img &im, int e) {
  if (im.mp_pend) {
    if (im.mp_pend == e) {
      if (im.mp_conf < 60000) im.mp_conf++;
    } else {
      if (im.mp_conf >= g_mp.trust_at) {
        g_mp.mispredicts++;
        if (g_mp.mispredicts <= 20 || g_mp.mispredicts % 100 == 0)
          logfmt("多 pass：猜錯眼別 影像 %llx 猜 %s 實際 %s（第 %llu 次；這張貼圖回到兩張卡都畫，連續猜對 %u 次再分）", (unsigned long long) key, mp_tag_name(im.mp_pend), mp_tag_name(e),
            (unsigned long long) g_mp.mispredicts, g_mp.trust_at);
      }
      im.mp_conf = 0;
    }
  }
  im.mp_pend = 0;
  im.mp_e2 = im.mp_e1;
  im.mp_e1 = (uint8_t) e;
}
int mp_predict(Img &im) {  // 回傳可以相信的眼別（1／2），還不能相信回 0
  if (!im.mp_pend) {
    if (!im.mp_e1 || !im.mp_e2) return 0;
    im.mp_pend = im.mp_e1 != im.mp_e2 ? im.mp_e2 : im.mp_e1;
    g_mp.predicts++;
  }
  if (im.mp_conf < g_mp.trust_at) return 0;
  g_mp.trusted++;
  return im.mp_pend;
}

// BeginRendering：決定這一層繪圖送哪張卡（c->mp_side：0＝只有第一張、1＝只有第二張、2＝兩張都畫）
void mp_begin_rp(Cb *c, const VkRenderingInfo *info) {
  if (!c) return;
  c->mp_side = 2;
  c->mp_eye_side = false;
  c->mp_draws = 0;
  if (mp_mode() <= 0 || !info) return;
  const bool sec = c->nvk_sec;  // 次級 command buffer 重做同一層的判斷（viple_layer_nvk.inc）：只要眼別，觸發、證據與統計由主 command buffer 那一次負責
  if (!sec && mvs_on()) mvs_rp(c, info);
  HotLock lk(g.mu);
  MvsAt at[12];
  int n = 0;
  auto add = [&](VkImageView v, bool res, bool dep, int of) {
    if (!v || n >= 12) return -1;
    auto vt = g.views.find(K(v));
    if (vt == g.views.end()) return -1;
    auto im = g.images.find(K(vt->second.image));
    if (im == g.images.end()) return -1;
    at[n] = {K(vt->second.image), &im->second, res, dep, vt->second.base, vt->second.n, of};
    return n++;
  };
  int ncol = 0;
  for (uint32_t i = 0; info->pColorAttachments && i < info->colorAttachmentCount; i++) {
    const auto &a = info->pColorAttachments[i];
    if (!a.imageView) continue;
    ncol++;
    int k = add(a.imageView, false, false, -1);
    if (a.resolveMode != VK_RESOLVE_MODE_NONE) add(a.resolveImageView, true, false, k);
  }
  for (auto *a : {info->pDepthAttachment, info->pStencilAttachment}) {
    if (!a || !a->imageView) continue;
    bool dup = false;
    if (auto vt = g.views.find(K(a->imageView)); vt != g.views.end())
      for (int i = 0; i < n; i++) dup = dup || at[i].key == K(vt->second.image);
    if (!dup) add(a->imageView, false, true, -1);
  }
  // 一次畫兩眼：這一層是不是兩眼一起畫進眼睛陣列（mvs_split）；直接以 XR swapchain 為目標的繪圖也是一幀的結尾
  mvs_rp_decide(c, info, at, n);
  if (g_mp.mode > 0 && !sec)
    for (int i = 0; i < n; i++) {
      if (!at[i].depth && at[i].im->layers == 2 && mp_is_sc(at[i].key)) {
        c->mp_sc = at[i].key;
        c->mp_sc_mask |= (uint8_t) ((at[i].base == 0 && at[i].n >= 2) ? 3 : (at[i].n == 1 && at[i].base < 2 ? (1u << at[i].base) : 0));
      }
      // 直接畫進「每眼一個」的 swapchain（不經複製的 OpenXR 程式）
      if (!at[i].depth && at[i].im->layers == 1) {
        const int se = mp_sc_eye(at[i].key);
        if (se >= 0) {
          c->mp_sc = at[i].key;
          c->mp_sc_e[se] = at[i].key;
          c->mp_sc_mask |= (uint8_t) (1u << se);
        }
      }
    }
  // (a) 目標或 resolve 目標是已知眼別的貼圖（遊戲複製到 XR swapchain 的那幾張），或直接畫進 XR swapchain／眼睛陣列的某一層
  int tag = 0;
  bool conflict = false, layer_tag = false;
  for (int i = 0; i < n; i++) {
    if (at[i].depth) continue;
    int t = at[i].im->layers > 1 ? 0 : at[i].im->mp_tag;
    if (t == 0 && at[i].n == 1 && at[i].base < 2 && at[i].im->layers == 2 && (mp_is_sc(at[i].key) || at[i].im->mvs_eye == 1)) t = (int) at[i].base + 1, layer_tag = true;
    if (t == 0 && at[i].im->layers == 1)
      if (const int se = mp_sc_eye(at[i].key); se >= 0) t = se + 1, layer_tag = true;  // 每眼一個 swapchain
    if (t != 1 && t != 2) continue;
    if (!sec && at[i].resolve && at[i].of >= 0 && at[at[i].of].im->layers == 1) mp_evidence(at[at[i].of].key, *at[at[i].of].im, t);  // (b) 這張中間貼圖這一次是哪一眼
    if (!tag) tag = t;
    else if (tag != t) conflict = true;
  }
  if (conflict) tag = 0;
  // (c) 都不是：看 color 是不是「之後會被 resolve 到某一眼」的中間貼圖，用它的紀錄猜
  // 次級不猜：它可能比前一次 resolve 更早錄，猜到的和主 command buffer 開始這一層時不一定相同
  if (!tag && !conflict && !sec) {
    for (int i = 0; i < n; i++) {
      if (at[i].depth || at[i].resolve || at[i].im->layers > 1 || mp_is_sc(at[i].key)) continue;
      int p = mp_predict(*at[i].im);
      if (!p) continue;
      if (!tag) tag = p;
      else if (tag != p) conflict = true;
    }
    if (conflict) tag = 0;
  }
  if (g_mp.mode == 1 && tag) {
    int side = tag - 1;
    const int vf = c->pv_a ? 1 : g_mp.verify;  // §DUAL-VERIFY：執行中核對＝這條 command buffer 的 VERIFY=A
    if ((vf == 1 && tag == 2) || (vf == 2 && tag == 1)) side = 2;  // 核對：這張卡另一眼也畫
    c->mp_side = (int8_t) side;
    c->mp_eye_side = side != 2;
    c->rp_eye = side != 2;  // occlusion query 在只有第二張卡畫的時候要在第二張卡上算
  }
  c->mp_tag = (int8_t) tag;
  if (layer_tag && tag && !sec) g_mvs.s[tag == 1 ? 4 : 5].fetch_add(1, std::memory_order_relaxed);
  if (mp_logging()) {
    char b[700];
    int o = snprintf(b, sizeof b, "MP f=%llu #%u RP cb=%llx area=%ux%u layers=%u viewMask=%x flags=%x eye=%s side=%d", (unsigned long long) g_mp.frame.load(), g_mp.seq++, (unsigned long long) K(c), info->renderArea.extent.width,
      info->renderArea.extent.height, info->layerCount, (unsigned) info->viewMask, (unsigned) info->flags, c->mvs_split ? "兩眼(分)" : mp_tag_name(tag), (int) c->mp_side);
    for (int i = 0; i < n && o < (int) sizeof b - 110; i++)
      o += snprintf(b + o, sizeof b - o, " %s=%llx(%ux%u f%d s%u L%u@%u %s%s%s e=%u%u p=%u c=%u)", at[i].depth ? "depth" : (at[i].resolve ? "res" : "col"), (unsigned long long) at[i].key, at[i].im->w, at[i].im->h,
        (int) at[i].im->format, (unsigned) at[i].im->samples, at[i].im->layers, at[i].base, mp_tag_name(at[i].im->mp_tag), mp_is_sc(at[i].key) ? " XR" : "", at[i].im->mvs_eye == 1 ? " 眼陣列" : (at[i].im->mvs_eye == 2 ? " 不可分" : ""), at[i].im->mp_e1, at[i].im->mp_e2, at[i].im->mp_pend,
        at[i].im->mp_conf);
    // loadOp（0 LOAD、1 CLEAR、2 DONT_CARE）：color 依序，最後是 depth／stencil
    if (o < (int) sizeof b - 40) o += snprintf(b + o, sizeof b - o, " load=");
    for (uint32_t i = 0; info->pColorAttachments && i < info->colorAttachmentCount && o < (int) sizeof b - 8; i++) o += snprintf(b + o, sizeof b - o, "%d", (int) info->pColorAttachments[i].loadOp);
    if (info->pDepthAttachment && o < (int) sizeof b - 8) o += snprintf(b + o, sizeof b - o, "/d%d", (int) info->pDepthAttachment->loadOp);
    if (info->pStencilAttachment && o < (int) sizeof b - 8) o += snprintf(b + o, sizeof b - o, "/s%d", (int) info->pStencilAttachment->loadOp);
    logf(b);
  }
}

void mp_end_rp(Cb *c) {
  if (!c || g_mp.mode <= 0) return;
  if (mp_logging()) logfmt("MP f=%llu #%u RPEND cb=%llx draws=%u side=%d", (unsigned long long) g_mp.frame.load(), g_mp.seq++, (unsigned long long) K(c), c->mp_draws, (int) c->mp_side);
  if (c->mp_draws) g_mp.n_eye[c->mp_tag == 1 ? 0 : c->mp_tag == 2 ? 1 : 2] += c->mp_draws;
  c->mp_side = 2;
  c->mp_eye_side = false;
  c->mp_tag = 0;
  c->mvs_split = c->mvs_tgt = c->mvs_shape = c->mvs_undec = c->mvs_all_full = false;
  c->mvs_vma = c->mvs_vmb = 0;
}

// ---------------------------------------------------------------- 擷取

void mp_record_eye(bool on_b, VkCommandBuffer cb, VkImage src, uint32_t layer, VkImageLayout src_layout, int32_t src_x, int32_t src_y, uint32_t src_w, uint32_t src_h, VkImage dst, VkImageLayout dst_old, uint32_t dst_w, uint32_t dst_h, bool raw_copy, VkFilter blit_filter, VkImage scale_tmp = VK_NULL_HANDLE, uint32_t flip = 0) {
  Disp &d = own_disp(on_b);
  if (!d.cmd_barrier) return;
  // §RECT-FLIP：翻轉只能用 blit（來源範圍的起訖對調）
  if (flip) raw_copy = false;
  VkOffset3D src_o[2] = {{src_x, src_y, 0}, {src_x + (int32_t) src_w, src_y + (int32_t) src_h, 1}};
  if (flip & kMpViewFlipX) std::swap(src_o[0].x, src_o[1].x);
  if (flip & kMpViewFlipY) std::swap(src_o[0].y, src_o[1].y);
  VkImageLayout sl = src_layout == VK_IMAGE_LAYOUT_UNDEFINED || src_layout == VK_IMAGE_LAYOUT_PREINITIALIZED ? VK_IMAGE_LAYOUT_GENERAL : src_layout;
  auto barrier = [&](VkImage img, uint32_t lyr, VkImageLayout o, VkImageLayout nw, VkAccessFlags sa, VkAccessFlags da) {
    VkImageMemoryBarrier b {VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
    b.srcAccessMask = sa;
    b.dstAccessMask = da;
    b.oldLayout = o;
    b.newLayout = nw;
    b.srcQueueFamilyIndex = b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    b.image = img;
    b.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, lyr, 1};
    d.cmd_barrier(cb, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 0, nullptr, 0, nullptr, 1, &b);
  };
  barrier(src, layer, sl, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_ACCESS_MEMORY_WRITE_BIT, VK_ACCESS_TRANSFER_READ_BIT);
  if (scale_tmp != VK_NULL_HANDLE && d.cmd_blit && d.cmd_copy_img) {
    // sRGB 來源縮放：先 blit（LINEAR）進同通道順序的 sRGB 暫存圖讓硬體編碼回 sRGB，再逐位元複製進 UNORM 擷取環。
    // 同一張暫存圖在同一個 queue 上連幀重複使用：blit 前等前一幀的 TRANSFER 讀取做完，copy 前轉為 TRANSFER_SRC。
    barrier(scale_tmp, 0, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_ACCESS_TRANSFER_READ_BIT, VK_ACCESS_TRANSFER_WRITE_BIT);
    VkImageBlit bl {};
    bl.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, layer, 1};
    bl.srcOffsets[0] = src_o[0];
    bl.srcOffsets[1] = src_o[1];
    bl.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    bl.dstOffsets[0] = {0, 0, 0};
    bl.dstOffsets[1] = {(int32_t) dst_w, (int32_t) dst_h, 1};
    d.cmd_blit(cb, src, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, scale_tmp, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &bl, blit_filter);
    barrier(scale_tmp, 0, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_TRANSFER_READ_BIT);
    barrier(dst, 0, dst_old == VK_IMAGE_LAYOUT_UNDEFINED ? VK_IMAGE_LAYOUT_UNDEFINED : VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_ACCESS_MEMORY_READ_BIT, VK_ACCESS_TRANSFER_WRITE_BIT);
    VkImageCopy cp {};
    cp.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    cp.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    cp.extent = {dst_w, dst_h, 1};
    d.cmd_copy_img(cb, scale_tmp, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, dst, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &cp);
  } else {
    barrier(dst, 0, dst_old == VK_IMAGE_LAYOUT_UNDEFINED ? VK_IMAGE_LAYOUT_UNDEFINED : VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_ACCESS_MEMORY_READ_BIT, VK_ACCESS_TRANSFER_WRITE_BIT);
    if (raw_copy && src_w == dst_w && src_h == dst_h && d.cmd_copy_img) {
      // 同樣是 32 位元、通道順序相同（UNORM／SRGB）且尺寸 1:1：位元原樣搬，擷取環裡是 sRGB 編碼過的值
      VkImageCopy cp {};
      cp.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, layer, 1};
      cp.srcOffset = {src_x, src_y, 0};
      cp.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
      cp.extent = {dst_w, dst_h, 1};
      d.cmd_copy_img(cb, src, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, dst, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &cp);
    } else if (d.cmd_blit) {
      VkImageBlit bl {};
      bl.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, layer, 1};
      bl.srcOffsets[0] = src_o[0];
      bl.srcOffsets[1] = src_o[1];
      bl.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
      bl.dstOffsets[0] = {0, 0, 0};
      bl.dstOffsets[1] = {(int32_t) dst_w, (int32_t) dst_h, 1};
      d.cmd_blit(cb, src, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, dst, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &bl, blit_filter);
    }
  }
  barrier(dst, 0, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_GENERAL, VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_MEMORY_READ_BIT);
  barrier(src, layer, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, sl, VK_ACCESS_TRANSFER_READ_BIT, VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT);
}

// 連線斷了或計畫內重建：等還在路上的拷貝做完，關掉 socket、放掉所有槽、換一個 epoch，並依原因決定重連延遲
void mp_cap_reset(std::unique_lock<DevMu> &lk, MpCapResetKind kind = MpCapResetKind::Disconnect) {
  cap_status_deactivate();  // §VR-CAP-WAIT：擷取環重建／斷線，舊幀的完成狀態作廢，正在等的人立刻放行
  s1b_cap_drain(&lk);
  if (g.cap_sock >= 0) vos::conn_close(g.cap_sock);
  if (g.cap_sock2 >= 0) vos::conn_close(g.cap_sock2);
  g.cap_sock = g.cap_sock2 = -1;
  g.cap_ready = false;
  if (g.nvk) g_nvk_sock.store(false, std::memory_order_release);
  for (int k = 0; k < 3; k++) g.slot_state[k] = 0, g.ack_mask[k] = 0;
  for (auto &c : g.capq) c.live = false, c.skip = true;
  g.cap_epoch++;
  g_mp.cap_broken.store(false);
  const MpCapResetPolicy pol = mp_cap_reset_policy(kind);
  const uint64_t now = now_ns();
  g_mp.cap_reset_kind = kind;
  g_mp.connect_attempts = 0;
  if (pol.count_disconnect) {
    g_mp.disconnects++;
    g_mp.reconnect_at = now + pol.reconnect_delay_ns;
    logfmt("多 pass：擷取連線中斷（第 %llu 次），之後每 0.5 秒重連一次；下一個 epoch=%u", (unsigned long long) g_mp.disconnects, g.cap_epoch);
  } else {
    g_mp.reconnect_at = pol.reconnect_delay_ns ? (now + pol.reconnect_delay_ns) : 0ull;
    logfmt("多 pass：%s，重新連線（epoch=%u）", kind == MpCapResetKind::SplitStop ? "停分眼，右眼的擷取搬到第一張卡" : "擷取環換尺寸", g.cap_epoch);
  }
  {
    std::lock_guard ck(g.s1b_cmu);
    if (g.s1b_cjobs[0].empty() && g.s1b_cjobs[1].empty() && !g.s1b_cbusy[0] && !g.s1b_cbusy[1]) {
      drop_scale_tmp();
    }
  }
}

int mp_connect_once() {
  // §VR-DUALGPU：server 給了 abstract 擷取名稱就先連它（Steam 開的遊戲在容器裡，路徑式 socket 只有 runtime 的轉接在聽）
  {
    const LayerCfg &cfg = layer_cfg();
    if (cfg.ipc && !cfg.capture_name.empty()) {
      std::string err;
      const int afd = vos::conn_connect_name(cfg.capture_name, &err);
      if (afd >= 0) return afd;
    }
  }
  return vos::conn_connect_dir(viple_xr::kSocketName);  // 路徑式（Linux）；Windows 是這個登入工作階段預設的擷取 pipe
}

// XR swapchain 換了尺寸或格式（2026-12-08 All-In-One Sports VR：第一幀用 2160x2160，接著改開 2592x2592 的 swapchain 給投影層）：
// 收掉兩條擷取連線（新 epoch，計畫內重建不計入斷線也不等 0.5 秒）、等還在路上的拷貝做完、放掉兩眼的舊擷取環，
// 讓 mp_ensure_ring 照新尺寸重建並立即重連（InitMsg 帶新尺寸；server 的編碼尺寸不變，擷取環和編碼尺寸不同時 server 會縮放）。
// 拷貝沒做完（s1b_cap_drain 等到上限）就先不放，下一幀再試。回 true＝舊環已放掉
bool mp_ring_drop(std::unique_lock<DevMu> &lk) {
  if (g.cap_sock >= 0 || g.cap_sock2 >= 0 || g.cap_ready) {
    mp_cap_reset(lk, MpCapResetKind::PlannedRebuild);
  } else {
    // 還沒連上（開場第一個環，或斷線後還在等 0.5 秒重連）：照舊立即重連；原因標籤不改，斷線的就還是斷線
    s1b_cap_drain(&lk);
    g_mp.reconnect_at = 0ull;
    g_mp.connect_attempts = 0;
  }
  {
    std::lock_guard ck(g.s1b_cmu);
    if (g.s1b_cjobs[0].empty() && g.s1b_cjobs[1].empty() && !g.s1b_cbusy[0] && !g.s1b_cbusy[1]) {
      drop_scale_tmp();
    } else {
      logf("多 pass：擷取環換尺寸時還有拷貝沒做完，下一幀再放舊環");
      return false;
    }
  }
  drop_cap_ring_slots();
  g_mp.ring_made = false;
  return true;
}

void mp_note_ring_fail(const char *where, int eye, bool on_b, uint32_t w, uint32_t h, VkFormat fmt, int slot, const ExportImgFail &fail) {
  const uint64_t now = now_ns();
  if (!g_mp.ring_fail_t0) g_mp.ring_fail_t0 = now;
  g_mp.ring_fails++;
  if (g.nvk) g_nvk_ring_fail.fetch_add(1, std::memory_order_relaxed);
  // 前 60 秒每 1 秒重試，之後每 5 秒重試直到成功或場次結束
  const uint64_t delay_ns = (now - g_mp.ring_fail_t0 < 60000000000ull) ? 1000000000ull : 5000000000ull;
  g_mp.ring_retry_at = now + delay_ns;
  logfmt("%s（eye=%d %s %ux%u fmt=%d slot=%d %s VkResult=%d size=%llu bytes，第 %u 次，%llu 秒後重試）",
    where, eye, on_b ? "GPU-B" : "GPU-A", w, h, (int) fmt, slot, fail.step, (int) fail.res, (unsigned long long) fail.bytes,
    g_mp.ring_fails, (unsigned long long) (delay_ns / 1000000000ull));
}

VkFormatFeatureFlags mp_format_opt_features(bool on_b, VkFormat fmt) {
  const int idx = on_b ? 1 : 0;
  auto &cache = g.cap_fmt_feats[idx];
  auto it = cache.find((uint32_t) fmt);
  if (it != cache.end()) return it->second;
  VkFormatFeatureFlags feats = 0;
  VkPhysicalDevice phys = on_b ? g.phys_b : g.phys_a;
  if (phys && g.next_gipa && g.instance) {
    auto fp = (PFN_vkGetPhysicalDeviceFormatProperties) g.next_gipa(g.instance, "vkGetPhysicalDeviceFormatProperties");
    if (fp) {
      VkFormatProperties props {};
      fp(phys, fmt, &props);
      feats = props.optimalTilingFeatures;
    }
  }
  cache[(uint32_t) fmt] = feats;
  return feats;
}

bool mp_blit_supported(bool on_b, VkFormat src_fmt, VkFormat dst_fmt) {
  Disp &d = own_disp(on_b);
  if (!d.cmd_blit) return false;
  const VkFormat tmp_fmt = (VkFormat) mp_scale_tmp_format((uint32_t) src_fmt, (uint32_t) dst_fmt);
  if (tmp_fmt != VK_FORMAT_UNDEFINED && !d.cmd_copy_img) return false;
  const VkFormat blit_dst = tmp_fmt != VK_FORMAT_UNDEFINED ? tmp_fmt : dst_fmt;
  const bool src_ok = (mp_format_opt_features(on_b, src_fmt) & VK_FORMAT_FEATURE_BLIT_SRC_BIT) != 0;
  const bool dst_ok = (mp_format_opt_features(on_b, blit_dst) & VK_FORMAT_FEATURE_BLIT_DST_BIT) != 0;
  return src_ok && dst_ok;
}

bool mp_ensure_scale_tmp(std::unique_lock<DevMu> &lk, int e, VkFormat tmp_fmt, ExportImgFail *fail) {
  const bool on_b = cap_on_b(e);
  State::ScaleTmp &t = g.cap_scale_tmp[e];
  if (t.img && t.w == g.cap_w && t.h == g.cap_h && t.fmt == tmp_fmt && t.on_b == on_b) return true;
  if (t.img || t.mem) {
    s1b_cap_drain(&lk);
    {
      std::lock_guard ck(g.s1b_cmu);
      if (!g.s1b_cjobs[0].empty() || !g.s1b_cjobs[1].empty() || g.s1b_cbusy[0] || g.s1b_cbusy[1]) {
        if (fail) *fail = {"drain_timeout", VK_TIMEOUT, 0};
        return false;
      }
    }
    drop_scale_tmp_eye(e);
    if (!g.cap_ready || !g.dev_b) {
      if (fail) *fail = {"ring_reset", VK_ERROR_DEVICE_LOST, 0};
      return false;
    }
  }
  VkImage im = VK_NULL_HANDLE;
  VkDeviceMemory mm = VK_NULL_HANDLE;
  if (on_b) own_hold_release("scaling image", VK_NULL_HANDLE, true);
  const bool ok = make_scale_tmp_image(on_b, g.cap_w, g.cap_h, tmp_fmt, &im, &mm, fail);
  if (on_b) own_hold_refill();
  if (!ok) return false;
  t.img = im;
  t.mem = mm;
  t.w = g.cap_w;
  t.h = g.cap_h;
  t.fmt = tmp_fmt;
  t.on_b = on_b;
  return true;
}

void mp_emit_scale_log(const MpScaleLogResult &r, uint32_t src_w, uint32_t src_h, VkFormat src_fmt, const char *leave_why) {
  if (r.log_enter) {
    logfmt("多 pass：進入縮放模式（來源 %ux%u fmt=%d → 擷取環 %ux%u fmt=%d）",
      src_w, src_h, (int) src_fmt, g.cap_w, g.cap_h, (int) g.cap_fmt);
  }
  if (r.log_summary) {
    const MpScaleSummary &s = r.summary;
    logfmt("多 pass：縮放模式摘要（過去 %.1f 秒：縮放 %llu 幀、原樣複製 %llu 幀，進入 %llu 次、離開 %llu 次；來源 %ux%u～%ux%u → 環 %ux%u；累計縮放 %llu 幀）",
      s.window_ns / 1e9, (unsigned long long) s.scale_frames, (unsigned long long) s.copy_frames,
      (unsigned long long) s.enters, (unsigned long long) s.leaves,
      s.min_w, s.min_h, s.max_w, s.max_h, g.cap_w, g.cap_h, (unsigned long long) s.total_scale_frames);
  }
  if (r.log_leave) {
    logfmt("多 pass：離開縮放模式（累計縮放 %llu 幀，原因：%s）",
      (unsigned long long) r.leave_total_scale_frames, leave_why);
  }
}

void mp_note_scale_leave(const char *why) {
  const MpScaleLogResult r = g_mp.scale_log.leave(now_ns());
  mp_emit_scale_log(r, 0, 0, VK_FORMAT_UNDEFINED, why);
}

MpRingAction mp_ensure_ring(std::unique_lock<DevMu> &lk, uint32_t w, uint32_t h, VkFormat ring_fmt, VkFormat src_fmt0, VkFormat src_fmt1, uint64_t tick) {
  if (g.cap_failed || !g.dev_b || w == 0 || h == 0) return MpRingAction::Skip;
  MpRingAction act = MpRingAction::Copy;
  if (g_mp.ring_made) {
    if (g.cap_w == w && g.cap_h == h && g.cap_fmt == ring_fmt) {
      g_mp.pend_w = 0;
      g_mp.pend_h = 0;
      g_mp.pend_fmt = VK_FORMAT_UNDEFINED;
      g_mp.pend_stable = 0;
      if (std::exchange(g_mp.rebuild_pre, false)) {  // §DUAL-RING-EARLY：替換尺寸先建好的還沒換上，尺寸又回來了
        pre_ring_drop(0, "the size went back");
        pre_ring_drop(1, "the size went back");
      }
    } else {
      if (g_mp.last_pend_tick != tick) {
        g_mp.last_pend_tick = tick;
        if (g_mp.pend_w == w && g_mp.pend_h == h && g_mp.pend_fmt == ring_fmt) {
          if (g_mp.pend_stable < UINT32_MAX) g_mp.pend_stable++;
        } else {
          g_mp.pend_w = w;
          g_mp.pend_h = h;
          g_mp.pend_fmt = ring_fmt;
          g_mp.pend_stable = 1;
        }
      }
      const bool blit_ok = mp_blit_supported(cap_on_b(0), src_fmt0, g.cap_fmt) && mp_blit_supported(cap_on_b(1), src_fmt1, g.cap_fmt);
      const uint64_t now = now_ns();
      const uint64_t ns_since_rebuild = g_mp.last_rebuild_ns ? (now >= g_mp.last_rebuild_ns ? now - g_mp.last_rebuild_ns : 0) : 0;
      act = mp_ring_action(g.cap_w, g.cap_h, (uint32_t) g.cap_fmt, w, h, (uint32_t) ring_fmt, g_mp.pend_stable, g_mp.ring_rebuilds, ns_since_rebuild, blit_ok);
      // §DUAL-RING-EARLY：舊環縮放著還能用時，新尺寸的影像在兩張卡都先建好才放舊環。配不到（顯示卡被遊戲用滿）就沿用舊環
      // 縮放，隔一段時間再試。以前是先放舊環再配，配不到就一直沒有畫面，第二張卡的還會因此改回一張卡
      if (act == MpRingAction::Rebuild && blit_ok && pre_ring_idx(ring_fmt) >= 0 && cap_on_b(1) && !cap_on_b(0)) {
        if (g_mp.rebuild_block_until && now < g_mp.rebuild_block_until) {
          act = MpRingAction::BlitScale;
        } else {
          const int pi = pre_ring_idx(ring_fmt);
          ExportImgFail pf {};
          own_hold_release("capture ring", VK_NULL_HANDLE, true);
          int bad = -1;
          for (int gpu = 1; gpu >= 0 && bad < 0; gpu--)
            if (!pre_ring_make(gpu, pi, w, h, &pf)) bad = gpu;
          own_hold_refill();
          if (bad >= 0) {
            pre_ring_drop(0, nullptr);
            pre_ring_drop(1, nullptr);
            g_mp.rebuild_pre = false;
            g_mp.rebuild_fails++;
            const uint64_t wait_ns = ring_rebuild_backoff_ns(g_mp.rebuild_fails);
            g_mp.rebuild_block_until = now_ns() + wait_ns;
            logfmt("[VIPLE-DUAL-RING] %s GPU: could not make %ux%u capture images for the new size (%s VkResult %d, %s), keeping the %ux%u ones and scaling; next try in %llu s",
              bad ? "second" : "first", w, h, pf.step, (int) pf.res, vs_budget_text().c_str(), g.cap_w, g.cap_h, (unsigned long long) (wait_ns / 1000000000ull));
            act = MpRingAction::BlitScale;
          } else {
            g_mp.rebuild_pre = true;
          }
        }
      }
      if (act == MpRingAction::Rebuild) {
        const uint32_t old_w = g.cap_w, old_h = g.cap_h;
        const VkFormat old_fmt = g.cap_fmt;
        mp_note_scale_leave("重建擷取環");
        if (!mp_ring_drop(lk)) return MpRingAction::Skip;
        g_mp.ring_rebuilds++;
        g_mp.last_rebuild_ns = now_ns();
        g_mp.pend_w = 0;
        g_mp.pend_h = 0;
        g_mp.pend_fmt = VK_FORMAT_UNDEFINED;
        g_mp.pend_stable = 0;
        logfmt("多 pass：擷取環重建（第 %u 次，%ux%u fmt=%d → %ux%u fmt=%d）", g_mp.ring_rebuilds, old_w, old_h, (int) old_fmt, w, h, (int) ring_fmt);
        act = MpRingAction::Copy;  // 重建完成後直接 1:1 複製
      } else if (act == MpRingAction::Skip) {
        mp_note_scale_leave("無法 blit 且尚未達重建條件");
        g_mp.skip_frames++;
        if (!g_mp.skip_log_ns || now - g_mp.skip_log_ns >= 10000000000ull) {
          logfmt("多 pass：略過擷取（來源 %ux%u fmt=%d 與環 %ux%u fmt=%d 不符且不支援 blit，等穩定後重建；已略過 %llu 幀）",
            w, h, (int) src_fmt0, g.cap_w, g.cap_h, (int) g.cap_fmt, (unsigned long long) g_mp.skip_frames);
          g_mp.skip_log_ns = now;
        }
        return MpRingAction::Skip;
      }
    }
  }
  if (!g_mp.ring_made) {
    const uint64_t now = now_ns();
    if (g_mp.ring_retry_at && now < g_mp.ring_retry_at) return MpRingAction::Skip;
    if (cap_on_b(1)) own_hold_release("capture ring", VK_NULL_HANDLE, true);
    struct HoldRefill {
      bool on_b;
      ~HoldRefill() {
        if (on_b) own_hold_refill();
      }
    } hold_refill {cap_on_b(1)};
    ExportImgFail fail {};
    // §DUAL-RING-EARLY：先用開場（或換尺寸時）已經建好的；沒有的那一眼才現在配
    uint32_t rw = w, rh = h;
    bool pre[2] {pre_ring_adopt(0, w, h, ring_fmt), pre_ring_adopt(1, w, h, ring_fmt)};
    int fail_eye = -1, fail_slot = 0;
    auto make_eye = [&](int e) {
      for (int s = 0; s < 3; s++) {
        g.cap_layout[e][s] = VK_IMAGE_LAYOUT_UNDEFINED;
        if (!make_export_image(cap_on_b(e), rw, rh, ring_fmt, &g.cap_img[e][s], &g.cap_mem[e][s], &g.cap_size[e][s], &fail)) {
          fail_eye = e, fail_slot = s;
          return false;
        }
      }
      return true;
    };
    for (int e = 1; e >= 0 && fail_eye < 0; e--)  // 右眼先：第二張卡比較容易配不到
      if (!pre[e]) make_eye(e);
    if (fail_eye >= 0 && (fail.res == VK_ERROR_OUT_OF_DEVICE_MEMORY || fail.res == VK_ERROR_OUT_OF_HOST_MEMORY)) {
      // 遊戲要的尺寸跟開場先建好的不同、現在又配不到：兩眼都改用先建好的那個尺寸，每一幀縮放著放進去（之後照換尺寸的規則再試）
      uint32_t pw[2] {}, ph[2] {};
      const bool both = pre_ring_peek(cap_on_b(0) ? 1 : 0, ring_fmt, &pw[0], &ph[0]) && pre_ring_peek(cap_on_b(1) ? 1 : 0, ring_fmt, &pw[1], &ph[1]) &&
                        pw[0] == pw[1] && ph[0] == ph[1] && cap_on_b(0) != cap_on_b(1);
      if (both && mp_blit_supported(cap_on_b(0), src_fmt0, ring_fmt) && mp_blit_supported(cap_on_b(1), src_fmt1, ring_fmt)) {
        const int was_eye = fail_eye;
        const ExportImgFail was = fail;
        drop_cap_ring_slots();
        if (pre_ring_adopt(0, pw[0], ph[0], ring_fmt) && pre_ring_adopt(1, pw[0], ph[0], ring_fmt)) {
          pre[0] = pre[1] = true;
          rw = pw[0], rh = ph[0];
          fail_eye = -1;
          act = MpRingAction::BlitScale;
          logfmt("[VIPLE-DUAL-RING] %s GPU: could not make %ux%u capture images (%s VkResult %d, %s), using the %ux%u ones made ahead and scaling",
            cap_on_b(was_eye) ? "second" : "first", w, h, was.step, (int) was.res, vs_budget_text().c_str(), rw, rh);
        }
      }
    }
    if (fail_eye >= 0) {
      const int e = fail_eye;
      drop_cap_ring_slots();
      mp_note_ring_fail("多 pass：建擷取環失敗", e, cap_on_b(e), rw, rh, ring_fmt, fail_slot, fail);
      if (g_mp.ring_fails <= 3 || g_mp.ring_fails % 10 == 0) logfmt("[VIPLE-DUAL-RING] capture images could not be made: %s", vs_budget_text().c_str());
      // §DUAL-BFAIL：第二張卡連擷取環都配不出來，重試也是一直沒有畫面（原生 Vulkan 的有自己的退路，見 nvk_state_for_runtime）。
      // §DUAL-BFAIL-RING：記憶體不足要持續 10 秒（還沒送過畫面放寬到 30 秒）、失敗 5 次才算（遊戲載入時常常只是瞬間吃滿）
      if (cap_on_b(e) && !g.nvk && ring_fail_is_fault((int32_t) fail.res, g_mp.ring_fails, now - g_mp.ring_fail_t0, g.cap_sent > 0))
        b_fault_raise_result("capture images", fail.res);
      return MpRingAction::Skip;
    }
    g.cap_w = rw, g.cap_h = rh, g.cap_fmt = ring_fmt;
    g_mp.ring_made = true;
    g_mp.rebuild_pre = false;
    if (rw == w && rh == h) g_mp.rebuild_fails = 0, g_mp.rebuild_block_until = 0;
    g_mp.pend_w = 0;
    g_mp.pend_h = 0;
    g_mp.pend_fmt = VK_FORMAT_UNDEFINED;
    g_mp.pend_stable = 0;
    if (g_mp.ring_fails > 0) {
      logfmt("多 pass：建擷取環重試成功（重試 %u 次，%ux%u fmt=%d）", g_mp.ring_fails, w, h, (int) ring_fmt);
    }
    g_mp.ring_fails = 0;
    g_mp.ring_fail_t0 = 0;
    g_mp.ring_retry_at = 0;
    logfmt("多 pass：擷取環 %ux%u fmt=%d，兩張卡各 3 張（先建好的：左眼%s、右眼%s）", rw, rh, (int) ring_fmt, pre[0] ? "用上" : "沒有", pre[1] ? "用上" : "沒有");
    pre_ring_release_all("the capture ring is in place");
  }
  if (!g.cap_ready) {
    const uint64_t now = now_ns();
    if (now < g_mp.reconnect_at) return MpRingAction::Skip;
    g_mp.connect_attempts++;
    if (g.cap_sock < 0) g.cap_sock = mp_connect_once();
    if (g.cap_sock >= 0 && g.cap_sock2 < 0) g.cap_sock2 = mp_connect_once();
    if (g.cap_sock < 0 || g.cap_sock2 < 0 || !send_init_x2()) {
      if (g.cap_sock >= 0) vos::conn_close(g.cap_sock);
      if (g.cap_sock2 >= 0) vos::conn_close(g.cap_sock2);
      g.cap_sock = g.cap_sock2 = -1;
      const uint64_t retry_delay_ns = mp_reconnect_retry_delay_ns(g_mp.cap_reset_kind, g_mp.connect_attempts);
      g_mp.reconnect_at = retry_delay_ns ? now + retry_delay_ns : 0ull;
      if (g.nvk) g_nvk_conn_fail.fetch_add(1, std::memory_order_relaxed);
      if (g_mp.connect_fails++ % 20 == 0)
        logfmt("多 pass：連不上 %s（第 %llu 次；%s，這次已試 %u 次，%llu ms 後再試），繼續重試", viple_xr::kSocketName, (unsigned long long) g_mp.connect_fails,
          mp_cap_connect_reason_name(g_mp.cap_reset_kind, g_mp.connects), g_mp.connect_attempts, (unsigned long long) (retry_delay_ns / 1000000ull));
      return MpRingAction::Skip;
    }
    for (int e = 0; e < 2; e++)
      for (int s = 0; s < 3; s++) g.cap_layout[e][s] = VK_IMAGE_LAYOUT_UNDEFINED;
    g.cap_ready = true;
    g_mp.reconnect_at = 0;
    g_mp.connect_attempts = 0;
    g_mp.connects++;
    if (g.nvk) g_nvk_conn_ok.fetch_add(1, std::memory_order_relaxed), g_nvk_sock.store(true, std::memory_order_release);
    logfmt("多 pass：兩條 VXR1 連線已連上（第 %llu 次，epoch=%u；%s；左＝第一張卡、右＝%s）", (unsigned long long) g_mp.connects, g.cap_epoch,
      mp_cap_connect_reason_name(g_mp.cap_reset_kind, g_mp.connects - 1),
      g.cap_eye1_on_a ? "也是第一張卡（已停分眼）" : "第二張卡");
  }
  return act;
}

// §VR-DUALGPU B5：分眼中途停了（split_off）。第一張卡已經兩眼都畫，XR swapchain 兩層在第一張卡上都是對的：
// 收掉兩條擷取連線（新 epoch），右眼的擷取環改建在第一張卡、立即重連，右眼的 InitMsg 帶第一張卡的 uuid，
// server 把右眼的編碼器搬到第一張卡（display_linux_vr.cpp 的 apply_eye）。第二張卡上的舊環與命令放掉，第二張卡之後閒著。
// §DUAL-BFAIL：第二張卡壞掉的（b_gone），它的環不銷毀（own_disp(true) 的函式都換成空的了），留到行程結束。
// 回 false＝還有拷貝沒做完（擷取執行緒手上還拿著舊的 fence），下一幀再換
bool mp_degrade_capture(std::unique_lock<DevMu> &lk) {
  mp_cap_reset(lk, MpCapResetKind::SplitStop);  // 等還在路上的拷貝做完、關掉連線
  {
    std::lock_guard ck(g.s1b_cmu);
    if (!g.s1b_cjobs[0].empty() || !g.s1b_cjobs[1].empty() || g.s1b_cbusy[0] || g.s1b_cbusy[1]) {
      logf("多 pass：停分眼時還有擷取的拷貝沒做完，下一幀再換到第一張卡");
      return false;
    }
  }
  // 兩眼的環都換新的，不沿用左眼那三張：server 可能還在讀舊連線上最後一張（CUDA 轉換中），立即重連之後接著寫同一張會蓋掉它讀到一半的內容
  // （小程式實測抓到左眼出現後面某一幀的畫面；以前隔 0.5 秒才重連，碰不到）。server 手上有自己匯入的那一份，這邊釋放不影響它。
  // 釋放很慢（一張幾毫秒），交給背景執行緒；新的環由 mp_ensure_ring 在這一幀建好、連上
  for (int e = 0; e < 2; e++) {
    const bool on_b = e == 1;
    Disp &d = own_disp(on_b);
    VkDevice dev = on_b ? g.dev_b : devA();
    for (int s = 0; s < 3; s++) {
      if (g.cap_mem[e][s]) vos::export_forget(dev, g.cap_mem[e][s]);  // Windows：關掉匯出時留著的 NT handle
      if (!on_b || !g.b_gone)
        slow_free_post([di = d.destroy_image, fm = d.free_mem, dev, img = g.cap_img[e][s], mem = g.cap_mem[e][s], on_b, st = t_dev] {
          if (on_b && st_b_dead(st)) return;  // 排隊的時候才壞：不要再碰它
          if (img && di) di(dev, img, nullptr);
          if (mem && fm) fm(dev, mem, nullptr);
        });
      g.cap_img[e][s] = VK_NULL_HANDLE;
      g.cap_mem[e][s] = VK_NULL_HANDLE;
      g.cap_size[e][s] = 0;
      g.cap_layout[e][s] = VK_IMAGE_LAYOUT_UNDEFINED;
    }
  }
  for (int s = 0; s < 3; s++) {  // 右眼的 command buffer 與 fence 改在第一張卡建（s1b_cap_res）
    if (g.s1b_capfen[1][s] && own_disp(true).destroy_fence) own_disp(true).destroy_fence(g.dev_b, g.s1b_capfen[1][s], nullptr);
    g.s1b_capfen[1][s] = VK_NULL_HANDLE;
    g.s1b_capcb[1][s] = VK_NULL_HANDLE;  // 屬於第二張卡的 command pool，隨 pool 一起放
  }
  drop_scale_tmp();
  g.cap_eye1_on_a = true;
  g_mp.ring_made = false;
  g_mp.ring_retry_at = 0;
  g_mp.rebuild_pre = false;
  pre_ring_drop(1, "split stopped");  // §DUAL-RING-EARLY：第二張卡那一份不會再用（第一張卡的留給左眼）
  logfmt("多 pass：已停分眼（%s），右眼擷取改由第一張卡送，立即重連", g.split_off_why.c_str());
  return true;
}

// 開發用的故障注入（server 的 vr_dual_gpu_dev_fault 經設定下發成 VIPLE_MIRROR_DEV_FAULT）：
//   degrade:<秒>  第一個擷取幀之後 <秒> 秒自己停分眼；stall:<秒>  之後不再送擷取幀（server 的「2 秒沒有幀」後備判斷）
//   blost:<秒>    第二張卡的提交與等待從那時起都回 VK_ERROR_DEVICE_LOST；bhang:<秒>  第二張卡有一筆永遠做不完；
//   badeye:<秒>   之後第二張卡的右眼每 3 筆 draw 少 1 筆（§DUAL-VERIFY 要抓得到）
//   stale:<秒>    之後核對時第一張卡的右眼每 3 筆 draw 少 1 筆（第二張卡是對的，§DUAL-VERIFY 不可以判成第二張卡畫錯）
//   bblank:<秒>／bfreeze:<秒>  核對看到的第二張卡右眼改成整片單色／凍在同一張（§DUAL-VERIFY-HARD；只改縮圖）
//   balloc:<秒>   在第二張卡配置記憶體都失敗（§DUAL-BFAIL，驗「不等第二張卡、第一張卡當場接手」）
// capture＝false：送出的開頭叫的，只有過了時間 0.2 秒還沒有擷取幀來開始（停在載入畫面）才由它開始：一般情況要從擷取那邊開始，
// 才會走到「左眼的拷貝已經送出、右眼那張卡才壞」。第一個擷取幀之前不算時間，只有在擷取的那個裝置算數。
// 回 true＝這一幀不擷取
bool mp_dev_fault(bool capture) {
  static const DevFaultCfg cfg = [] {
    const DevFaultCfg c = dev_fault_parse(vcfg("VIPLE_MIRROR_DEV_FAULT"));
    if (c.kind != DevFault::None) logfmt("[VIPLE-VR-DUAL] 開發用故障注入：%s，分眼開始後 %u 秒", dev_fault_name(c.kind), c.secs);
    return c;
  }();
  static std::atomic<uint64_t> t0 {0};
  static std::atomic<bool> logged {false};
  if (cfg.kind == DevFault::None || (!capture && !g.s1b_cthr)) return false;
  const uint64_t now = now_ns();
  uint64_t from = t0.load(std::memory_order_relaxed);
  if (!from) {
    if (!capture) return false;
    t0.store(from = now, std::memory_order_relaxed);
  }
  if (now < from + cfg.secs * 1000000000ull + (capture || logged.load(std::memory_order_relaxed) ? 0ull : 200000000ull)) return false;
  if (cfg.kind == DevFault::Badeye || cfg.kind == DevFault::Stale || cfg.kind == DevFault::BBlank || cfg.kind == DevFault::BFreeze) {  // §DUAL-VERIFY 的注入：只改核對看到的內容
    const int v = cfg.kind == DevFault::Badeye ? 1 : cfg.kind == DevFault::Stale ? 2 : cfg.kind == DevFault::BBlank ? 3 : 4;
    if (g_pv_fault.exchange(v, std::memory_order_relaxed) == 0) logfmt("[VIPLE-VR-DUAL] 開發用故障注入開始：%s", dev_fault_name(cfg.kind));
    return false;
  }
  if (!logged.exchange(true)) {
    logfmt("[VIPLE-VR-DUAL] 開發用故障注入開始：%s", dev_fault_name(cfg.kind));
    if (cfg.kind != DevFault::Stall) g_mp.inject.store((int) cfg.kind);  // 從這裡起回報的原因都是 DevInjected
  }
  if (cfg.kind == DevFault::Degrade && !g.split_off) split_disable("development fault injection (VIPLE_MIRROR_DEV_FAULT)", (uint32_t) viple_vr_ipc::DegradeReason::DevInjected);
  return cfg.kind == DevFault::Stall;
}

// server → layer 的命令（§DUAL-BFAIL／§DUAL-VERIFY）：握手留著的那條控制連線，每個擷取幀不等待地讀一次。
// 只有 mp_present 讀它（送出那條執行緒，拿著 g.mu）；對方關了、壞掉的訊息都只影響這裡，不影響遊戲
void mp_poll_commands() {
  static std::atomic<bool> closed {false};
  static std::atomic<int> bad_logs {0};
  static std::mutex one;  // 同一個行程有兩個裝置都在擷取時，一條連線仍然只有一條執行緒在讀
  const int fd = layer_cfg().fd;
  if (fd < 0 || closed.load(std::memory_order_relaxed)) return;
  std::unique_lock ol(one, std::try_to_lock);
  if (!ol) return;
  for (int i = 0; i < 8; i++) {  // 一幀最多看幾則：對方一直塞也不會把這一幀拖住
    alignas(8) unsigned char buf[512];
    const ssize_t n = vos::conn_recv_nb(fd, buf, sizeof buf);
    if (n == 0) {
      if (!closed.exchange(true)) logf("[VIPLE-VR-DUAL] server 關了控制連線，之後不再收命令");
      return;
    }
    if (n < 0) {
      if (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR) return;
      if (errno == EMSGSIZE) {  // Windows：比緩衝大的一則，傳輸層已經整則丟掉
        if (bad_logs.fetch_add(1) < 8) logf("[VIPLE-VR-DUAL] server 的訊息太長，略過");
        continue;
      }
      if (!closed.exchange(true)) logfmt("[VIPLE-VR-DUAL] 控制連線讀取失敗 errno=%d，之後不再收命令", errno);
      return;
    }
    viple_vr_ipc::LayerCommand m {};
    viple_vr_ipc::Decode why;
    const LayerCmdAct act = layer_cmd_parse(buf, (size_t) n, m, &why);
    if (act == LayerCmdAct::Bad) {
      if (bad_logs.fetch_add(1) < 8) logfmt("[VIPLE-VR-DUAL] server 的訊息解不開（%s，%zd bytes），略過", viple_vr_ipc::decode_name(why), n);
      continue;
    }
    const std::string detail = viple_vr_ipc::field_str(m.detail, sizeof m.detail);
    if (act == LayerCmdAct::Unknown) {
      if (bad_logs.fetch_add(1) < 8) logfmt("[VIPLE-VR-DUAL] 不認得的命令 cmd=%u seq=%u，略過", m.cmd, m.seq);
      continue;
    }
    logfmt("[VIPLE-VR-DUAL] server command %s seq=%u reason=%s%s%s", act == LayerCmdAct::StopSplit ? "stop-split" : "verify-now", m.seq, viple_vr_ipc::degrade_reason_name(m.reason),
      detail.empty() ? "" : " ", detail.c_str());
    if (act == LayerCmdAct::VerifyNow) g_mp.verify_req.store(m.seq ? m.seq : 1u, std::memory_order_release);
    else if (!g.split_off) split_disable(("requested by the server" + (detail.empty() ? std::string() : ": " + detail)).c_str(), m.reason);
  }
}

// §THREAD-WAIT：跟 MP-STAT 同一個 5 秒視窗印每條執行緒在等什麼。兩次快照相減、
// 依總等待時間取前 8、每幀總計不到 0.05 ms 不印；只印不為零的欄。名稱印的時候才讀
// （vos::thread_name），快照本身只讀原子欄位，不拿額外的鎖（mp_stats_tick 本來就持有鎖）。
void thread_wait_print(double secs, uint64_t frames, double divisor) {
  viple_dual_thread_wait::Table &tw = tw_table();
  if (!tw.enabled()) return;
  const auto cur = tw.snapshot();
  if (!g_mp.tw_prev_valid) {
    g_mp.tw_prev = cur, g_mp.tw_prev_valid = true;
    return;
  }
  const auto diff = viple_dual_thread_wait::diff_snapshots(g_mp.tw_prev, cur);
  g_mp.tw_prev = cur;
  const auto order = viple_dual_thread_wait::sorted_slots_by_total(diff);
  int printed = 0;
  for (int slot : order) {
    if (printed >= 8) break;
    const auto &r = diff.rows[(size_t) slot];
    const double per_frame = divisor > 0 ? (double) r.total_ns() / 1e6 / divisor : 0.0;
    if (per_frame < 0.05) break;  // 已依總時間遞減排好，後面只會更小
    char name[64] = "";
    if (r.other)
      snprintf(name, sizeof name, "other");
    else
      vos::thread_name(r.tid, name, sizeof name);
    for (char *p = name; *p; p++)  // 名稱不能把 log 斷成兩行
      if (*p == '\n' || *p == '\r') *p = ' ';
    char buf[640];
    int o = snprintf(buf, sizeof buf, "THREAD-WAIT %.1fs frames=%llu tid=%ld name=%s | per_frame ms:", secs, (unsigned long long) frames, r.tid, name);
    auto add_field = [&](const char *label, uint64_t ns) {
      if (ns && o > 0 && o < (int) sizeof buf - 40) o += snprintf(buf + o, sizeof buf - (size_t) o, " %s=%.3f", label, (double) ns / 1e6 / divisor);
    };
    add_field("submit", r.ns_of(TwKind::Submit));
    add_field("present", r.ns_of(TwKind::Present));
    add_field("fence", r.ns_of(TwKind::Fence));
    add_field("sem", r.ns_of(TwKind::Sem));
    if ((r.ns_of(TwKind::Query) || r.query_calls || r.query_notready) && o > 0 && o < (int) sizeof buf - 80)
      o += snprintf(buf + o, sizeof buf - (size_t) o, " query=%.3f(n=%llu,notready=%llu)", (double) r.ns_of(TwKind::Query) / 1e6 / divisor,
        (unsigned long long) r.query_calls, (unsigned long long) r.query_notready);
    add_field("acquire", r.ns_of(TwKind::Acquire));
    add_field("idle", r.ns_of(TwKind::Idle));
    add_field("map", r.ns_of(TwKind::Map));
    if (r.inside_ns() && o > 0 && o < (int) sizeof buf - 40) {
      o += snprintf(buf + o, sizeof buf - (size_t) o, " | inside:");
      add_field("lock", r.ns_of(TwKind::Lock));
      add_field("bq", r.ns_of(TwKind::Bq));
      add_field("waitB", r.ns_of(TwKind::WaitB));
    }
    if (o > 0) logf(buf);
    printed++;
  }
}

void mp_stats_tick() {
  const uint64_t now = now_ns();
  if (!g_mp.stat_ns) g_mp.stat_ns = now;
  if (now - g_mp.stat_ns < 5000000000ull) return;
  const uint64_t f = g_mp.frame.load(), df = f - g_mp.stat_frame;
  const double secs = (now - g_mp.stat_ns) / 1e9, d = df ? (double) df : 1.0;
  // §SBS-ISR：夾成兩半的 draw 每張卡只畫一眼，和 multiview 分眼一樣算「分到單眼」
  const uint64_t n_half = g_mp.n_side_half.load(std::memory_order_relaxed);
  const uint64_t half = n_half - g_mp.s_side_half;
  g_mp.s_side_half = n_half;
  const uint64_t n_cs_half = g_mp.n_cs_half.load(std::memory_order_relaxed);
  const uint64_t cs_half = n_cs_half - g_mp.s_cs_half;
  g_mp.s_cs_half = n_cs_half;
  logfmt("MP-STAT %.1fs frames=%llu fps=%.1f draws/frame 左眼=%.0f 右眼=%.0f 其他=%.0f 猜=%llu 採用=%llu 猜錯=%llu | 送卡 A=%.0f B=%.0f both=%.0f half=%.0f cs_half=%.0f cap sent=%llu drops=%llu busy=%llu full=%llu connects=%llu disconnects=%llu b_lag_max=%llu spec_skip=%llu taint_drop=%llu%s", secs, (unsigned long long) df, df / secs,
    (g_mp.n_eye[0] - g_mp.s_eye[0]) / d, (g_mp.n_eye[1] - g_mp.s_eye[1]) / d, (g_mp.n_eye[2] - g_mp.s_eye[2]) / d, (unsigned long long) g_mp.predicts, (unsigned long long) g_mp.trusted,
    (unsigned long long) g_mp.mispredicts, (g_mp.n_side[0] - g_mp.s_side[0]) / d, (g_mp.n_side[1] - g_mp.s_side[1]) / d, (g_mp.n_side[2] - g_mp.s_side[2]) / d, half / d, cs_half / d, (unsigned long long) g.cap_sent, (unsigned long long) g.cap_drops,
    (unsigned long long) g.cap_drop_busy, (unsigned long long) g.cap_drop_full, (unsigned long long) g_mp.connects, (unsigned long long) g_mp.disconnects, (unsigned long long) g.s1b_lag_max, (unsigned long long) g.spec_skip,
    (unsigned long long) g_mp.taint_drop, g_mp.taint_off ? "(off)" : "");
  {
    // §VR-COMPAT：這個視窗的 draw 有沒有真的分到單眼（逐眼分類的左右眼＋multiview 分眼＋§SBS-ISR 夾半＋§SBS-CS-SPLIT，以及因逐眼路由而只送一張卡的筆數），報給 server（viple_layer_cfg.inc）
    const uint64_t eye[3] = {g_mp.n_eye[0] - g_mp.s_eye[0], g_mp.n_eye[1] - g_mp.s_eye[1], g_mp.n_eye[2] - g_mp.s_eye[2]};
    const uint64_t side[3] = {g_mp.n_side[0] - g_mp.s_side[0], g_mp.n_side[1] - g_mp.s_side[1], g_mp.n_side[2] - g_mp.s_side[2]};
    const uint64_t n_eye_one = g_mp.n_side_eye.load(std::memory_order_relaxed);
    const uint64_t n_noneye_one = g_mp.n_side_noneye.load(std::memory_order_relaxed);
    const uint64_t eye_one = n_eye_one - g_mp.s_side_eye;
    const uint64_t noneye_one = n_noneye_one - g_mp.s_side_noneye;
    g_mp.s_side_eye = n_eye_one;
    g_mp.s_side_noneye = n_noneye_one;
    const uint64_t mvs_split = g_mvs.split > 0 ? g_mvs.s[2].load(std::memory_order_relaxed) : 0;
    char detail[96];  // 線上的 LayerReport::detail 固定 96 bytes（viple_vr_ipc_proto.h:177），不要加大；多的 " cs=NNN" 約 6 字，放得下
    std::snprintf(detail, sizeof detail, "fps=%.0f L=%.0f R=%.0f other=%.0f mvs=%.0f half=%.0f cs=%.0f A=%.0f B=%.0f both=%.0f eyeOne=%.0f nonEyeOne=%.0f",
      df / secs, eye[0] / d, eye[1] / d, eye[2] / d, mvs_split / d, half / d, cs_half / d, side[0] / d, side[1] / d, side[2] / d, eye_one / d, noneye_one / d);
    // §DUAL-VERIFY：核對中的幀兩張卡都畫右眼。一個視窗裡超過四分之一是這種幀時比例不代表平常，這一則不送
    //（server 拿它判斷「這款遊戲有沒有真的分眼」）
    if (g_mp.pv_win_frames * 4ull <= df)
      report_split_stats(eye[0] + eye[1] + mvs_split + half + cs_half, eye[0] + eye[1] + eye[2] + cs_half, eye_one + cs_half, side[0] + side[1] + side[2] + cs_half, (double) df, detail);
  }
  g_mp.pv_win_frames = 0;
  for (int i = 0; i < 3; i++) g_mp.s_side[i] = g_mp.n_side[i], g_mp.s_eye[i] = g_mp.n_eye[i];
  mvs_split_stats((double) df);
  vs_stats();
  vrs_stats((double) df);
  ep_stats((double) df);
  ei_stats((double) df);
  xfb_stats((double) df);
  if (rptime_cfg()) rptime_poll(false);
  thread_wait_print(secs, df, d);  // §THREAD-WAIT：同一個視窗，未開 RPTIME 時函式一進來就回去
  {
    const uint64_t cur[4] = {g.prescan_n, g.prescan_ns, g.prescan_fb_n, g.prescan_fb_ns};
    logfmt("PRESCAN-STAT %.1fs scans=%llu scan_ms_per_frame=%.3f fallback_full_compares=%llu fallback_ms=%.2f busy_now=%d", secs,
      (unsigned long long) (cur[0] - g.prescan_stat[0]), (double) (cur[1] - g.prescan_stat[1]) / 1e6 / d, (unsigned long long) (cur[2] - g.prescan_stat[2]),
      (double) (cur[3] - g.prescan_stat[3]) / 1e6, g.prescan_busy.load());
    const uint64_t nscan = std::max<uint64_t>(1, cur[0] - g.prescan_stat[0]);
    for (int i = 0; i < 4; i++) g.prescan_stat[i] = cur[i];
    // §SCAN-PAR：每次鎖外掃描的塊數／大小、所有 wp_scan（含鎖內、各執行緒加總）的 CPU 時間、輔助執行緒分到的比例與喚醒延遲
    const uint64_t c2[10] = {g.prescan_mems, g.prescan_bytes, g_wp.scans.load(), g_wp.scan_ns.load(), g_wpp.batches.load(), g_wpp.jobs.load(), g_wpp.helper_jobs.load(),
      g_wpp.lag_ns.load(), g_wpp.lag_n.load(), g_wpp.busy_serial.load()};
    uint64_t dd[10];
    for (int i = 0; i < 10; i++) dd[i] = c2[i] - g.prescan_stat2[i], g.prescan_stat2[i] = c2[i];
    logfmt("PRESCAN-PAR helpers=%d mems_per_scan=%.2f MB_per_scan=%.1f max_mem_MB=%.1f wp_calls_per_frame=%.1f wp_cpu_ms_per_frame=%.3f batches=%llu jobs=%llu helper_share=%.0f%% wake_lag_us=%.0f pool_busy_serial=%llu",
      g_wpp.nthreads, dd[0] / (double) nscan, dd[1] / 1048576.0 / (double) nscan, g.prescan_maxb / 1048576.0, dd[2] / d, dd[3] / 1e6 / d, (unsigned long long) dd[4], (unsigned long long) dd[5],
      dd[5] ? 100.0 * dd[6] / dd[5] : 0.0, dd[8] ? dd[7] / 1e3 / dd[8] : 0.0, (unsigned long long) dd[9]);
    g.prescan_maxb = 0;
  }
  {
    // §UPLOAD-STAT：跟 MP-STAT 同一個 5 秒視窗，報告 CPU→GPU 上傳各部分每幀平均
    const UploadStat &c = g.up;
    const UploadStat &s = g.up_stat;
    auto ms = [&](uint64_t a, uint64_t b) { return (double) (a - b) / 1e6 / d; };
    auto mb = [&](uint64_t a, uint64_t b) { return (double) (a - b) / 1048576.0 / d; };
    auto cnt = [&](uint64_t a, uint64_t b) { return (double) (a - b) / d; };
    const viple_dual_upload::UploadWorker::Stats ws = upload_worker().stats();
    const uint64_t worker_ns = ws.copy_ns - g.up_stat_worker_ns;
    g.up_stat_worker_ns = ws.copy_ns;
    const double wb_ms = ((double) (c.wb_ns - s.wb_ns) + (double) worker_ns) / 1e6 / d;  // 原地做＋輔助執行緒
    logfmt("UPLOAD-STAT %.1fs frames=%llu per_frame: sends=%.2f calls=%.2f puts=%.2f scan_ms=%.3f compare_MB=%.2f compare_ms=%.3f writeA_MB=%.2f writeA_ms=%.3f writeB_MB=%.2f writeB_ms=%.3f outer_lock_ms=%.3f waitB_ms=%.3f ranges=%.1f s1b_exact_blk=%.1f | MB device_local A=%.2f B=%.2f non_local A=%.2f B=%.2f",
      secs, (unsigned long long) df, cnt(c.puts, s.puts), cnt(c.calls, s.calls), cnt(c.puts, s.puts), ms(c.scan_ns, s.scan_ns), mb(c.cmp_bytes, s.cmp_bytes),
      ms(c.cmp_ns, s.cmp_ns), mb(c.wa_bytes, s.wa_bytes), ms(c.wa_ns, s.wa_ns), mb(c.wb_bytes, s.wb_bytes), wb_ms,
      ms(c.lock_ns, s.lock_ns), ms(c.wait_b_ns, s.wait_b_ns), cnt(c.ranges, s.ranges),
      cnt(g.s1b_exact_blk, g.up_stat_exact), mb(c.wa_local, s.wa_local), mb(c.wb_local, s.wb_local), mb(c.wa_nonlocal, s.wa_nonlocal), mb(c.wb_nonlocal, s.wb_nonlocal));
    logfmt("READBACK-STAT %.1fs per_frame: ms=%.3f uncached_MB=%.3f cached_MB=%.3f gpu_copy_MB=%.3f cpu_fallback_MB=%.3f ranges=%.1f fallback: disabled=%llu cached=%llu small=%llu no_buffer=%llu dedicated=%llu no_transfer=%llu ring_full=%llu alloc_fail=%llu record_fail=%llu unaligned=%llu",
      secs, ms(c.pull_ns, s.pull_ns), mb(c.pull_wc, s.pull_wc), mb(c.pull_cached, s.pull_cached), mb(c.rb_gpu_bytes, s.rb_gpu_bytes), mb(c.rb_cpu_bytes, s.rb_cpu_bytes),
      cnt(g.s1b_rb_ranges, g.up_stat_rb),
      (unsigned long long) (c.rb_fb_n[(size_t) viple_dual_rb::Fallback::Disabled] - s.rb_fb_n[(size_t) viple_dual_rb::Fallback::Disabled]),
      (unsigned long long) (c.rb_fb_n[(size_t) viple_dual_rb::Fallback::Cached] - s.rb_fb_n[(size_t) viple_dual_rb::Fallback::Cached]),
      (unsigned long long) (c.rb_fb_n[(size_t) viple_dual_rb::Fallback::Small] - s.rb_fb_n[(size_t) viple_dual_rb::Fallback::Small]),
      (unsigned long long) (c.rb_fb_n[(size_t) viple_dual_rb::Fallback::NoBuffer] - s.rb_fb_n[(size_t) viple_dual_rb::Fallback::NoBuffer]),
      (unsigned long long) (c.rb_fb_n[(size_t) viple_dual_rb::Fallback::Dedicated] - s.rb_fb_n[(size_t) viple_dual_rb::Fallback::Dedicated]),
      (unsigned long long) (c.rb_fb_n[(size_t) viple_dual_rb::Fallback::NoTransfer] - s.rb_fb_n[(size_t) viple_dual_rb::Fallback::NoTransfer]),
      (unsigned long long) (c.rb_fb_n[(size_t) viple_dual_rb::Fallback::RingFull] - s.rb_fb_n[(size_t) viple_dual_rb::Fallback::RingFull]),
      (unsigned long long) (c.rb_fb_n[(size_t) viple_dual_rb::Fallback::AllocFail] - s.rb_fb_n[(size_t) viple_dual_rb::Fallback::AllocFail]),
      (unsigned long long) (c.rb_fb_n[(size_t) viple_dual_rb::Fallback::RecordFail] - s.rb_fb_n[(size_t) viple_dual_rb::Fallback::RecordFail]),
      (unsigned long long) (c.rb_fb_n[(size_t) viple_dual_rb::Fallback::Unaligned] - s.rb_fb_n[(size_t) viple_dual_rb::Fallback::Unaligned]));
    g.up_stat_rb = g.s1b_rb_ranges;
    g.up_stat = c;
    g.up_stat_exact = g.s1b_exact_blk;
  }
  g_mp.stat_ns = now;
  g_mp.stat_frame = f;
}

// 核對用：把「兩眼都畫的那張卡」上的另一眼讀回來存檔（和另一張卡擷取環裡的同一眼比，應該逐像素相同）
// layer：im（＝sc）裡要讀的那一層（兩層 swapchain 是另一眼的層；每眼一個 swapchain 時 im 就是另一眼的 swapchain、layer 0）
void mp_dump_ref(VkQueue queue, uint64_t tick, const Img &im, uint64_t sc, VkImageLayout lay, uint32_t layer, int32_t src_x, int32_t src_y, uint32_t w, uint32_t h) {
  const bool on_b = g_mp.verify == 2;
  const VkDeviceSize bytes = (VkDeviceSize) w * h * 4;
  if (!split_ensure_pool(on_b) || !split_ensure_buf(on_b, bytes)) return;
  Disp &d = own_disp(on_b);
  VkDevice dev = on_b ? g.dev_b : devA();
  VkCommandBuffer cb = on_b ? g.split_cb_b : g.split_cb_a;
  VkFence fen = on_b ? g.split_fence_b : g.split_fence_a;
  VkBuffer buf = on_b ? g.split_buf_b : g.split_buf_a;
  void *ptr = on_b ? g.split_ptr_b : g.split_ptr_a;
  VkImage src = on_b ? im.b : as_h<VkImage>(sc);
  if (d.reset_fences) d.reset_fences(dev, 1, &fen);
  if (d.reset_cb) d.reset_cb(cb, 0);
  VkCommandBufferBeginInfo bi {VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
  bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
  if (d.begin_cb(cb, &bi) != VK_SUCCESS) return;
  VkImageLayout sl = lay == VK_IMAGE_LAYOUT_UNDEFINED ? VK_IMAGE_LAYOUT_GENERAL : lay;
  VkImageMemoryBarrier b {VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
  b.srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT;
  b.dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
  b.oldLayout = sl;
  b.newLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
  b.srcQueueFamilyIndex = b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
  b.image = src;
  b.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, layer, 1};
  d.cmd_barrier(cb, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 0, nullptr, 0, nullptr, 1, &b);
  VkBufferImageCopy reg {};
  reg.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, layer, 1};
  reg.imageOffset = {src_x, src_y, 0};
  reg.imageExtent = {w, h, 1};
  if (d.cmd_i2b) d.cmd_i2b(cb, src, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, buf, 1, &reg);
  std::swap(b.oldLayout, b.newLayout);
  b.srcAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
  b.dstAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT;
  d.cmd_barrier(cb, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 0, nullptr, 0, nullptr, 1, &b);
  d.end_cb(cb);
  if (s1_submit_one(on_b, on_b ? s1b_queue_b(queue) : queue, cb, fen) != VK_SUCCESS) return;
  if (d.wait_fences(dev, 1, &fen, VK_TRUE, split_wait_ns()) != VK_SUCCESS) return;
  char path[512];
  snprintf(path, sizeof path, "%s/t%06llu_ref.raw", g.s1_dump_dir.c_str(), (unsigned long long) tick);
  log_push(2, path, std::string((const char *) ptr, (size_t) bytes));
  logfmt("多 pass 核對：tick=%llu 存了第 %d 張卡畫的第 %u 層（%d,%d %ux%u）", (unsigned long long) tick, on_b ? 2 : 1, layer, src_x, src_y, w, h);
}

// 兩眼都複製進 XR swapchain 的那一筆提交之後：兩張卡各自把自己那一眼拷進擷取環
// eye_sc：每眼一個 swapchain 時左／右眼各自的 swapchain 影像（兩個都有才用；否則照 sc 的第 0／1 層）
void mp_present(std::unique_lock<DevMu> &lk, VkQueue queue, uint64_t sc, const uint64_t eye_sc[2]) {
  qd_release_old();  // §DUAL-QUAD：上一幀留著等平面層、一直沒有人來拿的，先交出去
  cs_split_end_frame();
  g_mp.frame.fetch_add(1);
  if (g.pv_on) g_mp.pv_win_frames++;
  const uint64_t ei_fr = g_eiq.cur, ei_seq = g_eiq.cur_seq;  // 下面會放鎖，先取
  mp_stats_tick();
  {
    // §DUAL-WD 自測：設定 VIPLE_MIRROR_WD_SELFTEST=<毫秒> 時，第 300 個擷取幀在持有 g.mu 的情況下睡這麼久（只一次），
    // 用來驗證看門狗真的會記下卡住的進入點、鎖的持有者與堆疊。預設不設＝完全不做
    static const long wd_selftest_ms = [] {
      const char *e = vcfg("VIPLE_MIRROR_WD_SELFTEST");
      return e ? atol(e) : 0L;
    }();
    if (wd_selftest_ms > 0 && g_mp.frame.load() == 300) {
      logfmt("[VIPLE-WD] 自測：持有 g.mu 睡 %ld ms（VIPLE_MIRROR_WD_SELFTEST）", wd_selftest_ms);
      std::this_thread::sleep_for(std::chrono::milliseconds(wd_selftest_ms));
    }
  }
  mp_poll_commands();
  b_fault_service();  // §DUAL-BFAIL：這一筆送出時才發現的（送出的開頭已經叫過一次）
  if (g.nvk) {
    g_nvk_trig.fetch_add(1, std::memory_order_relaxed);
    if (g_nvk_stop.load(std::memory_order_acquire)) return;  // runtime 要接手擷取，這邊不可以再連
  }
  // 第二張卡壞掉之後已經停分眼的，照樣由第一張卡送兩眼
  if (g_mp.mode != 1 || !g.out_local || !g.dev_b || (g.b_failed && !g.split_off)) {
    cap_status_deactivate();  // §VR-CAP-WAIT：不是一卡一眼的兩張卡擷取，不讓 runtime 等
    return;
  }
  if (mp_dev_fault(true)) return;
  pv_frame();  // §DUAL-VERIFY：收結果、決定要不要核對（可能在這裡停分眼，所以排在決定右眼從哪張卡送之前）
  // §DUAL-BFAIL：等 B 追上的時候最容易發現它壞了，所以排在決定「要不要把右眼搬過來」之前；已經壞了就不可以照分眼的樣子往下送半對
  s1b_backpressure(lk);
  b_fault_service();
  if (b_fault_now() != BFault::None && !g.split_off) return;  // 原生 Vulkan：下一次送出才停分眼（nvk_on_submit）
  // §DUAL-BFAIL：停分眼之前就開始錄的 command buffer，第一張卡那一份可能只有左眼：有這種的幀不送（下面環建好、連上之後才擋，server 先準備）
  const bool gate_hold = g_mp.stop_gate.hold(std::exchange(g_mp.frame_old, false), now_ns());
  // §VR-DUALGPU B5：停分眼之後擷取不停，改第一張卡送兩眼（原本這裡跟著停，頭盔畫面就斷了）
  if (g.split_off && !g.cap_eye1_on_a && !mp_degrade_capture(lk)) return;
  if (g_mp.cap_broken.load()) mp_cap_reset(lk);
  // 兩眼的來源：兩層 swapchain 的第 0／1 層，或每眼一個 swapchain 各自的第 0 層
  const bool per_eye = eye_sc && eye_sc[0] && eye_sc[1];
  const uint64_t src_key[2] = {per_eye ? eye_sc[0] : sc, per_eye ? eye_sc[1] : sc};
  uint32_t src_layer[2] = {0, per_eye ? 0u : 1u};
  Img ims[2];
  for (int e = 0; e < 2; e++) {
    auto is = g.images.find(src_key[e]);
    if (is == g.images.end() || (!is->second.b && cap_on_b(e)) || is->second.layers < (per_eye ? 1u : 2u)) {
      miss(per_eye ? "多 pass 擷取找不到這一眼 XR swapchain 的影子" : "多 pass 擷取找不到 XR swapchain 的影子");
      return;
    }
    ims[e] = is->second;
  }
  if (per_eye && ims[0].format != ims[1].format) {
    miss("多 pass 擷取：兩眼的 XR swapchain 格式不同");
    return;
  }
  int32_t src_x[2] = {0, 0}, src_y[2] = {0, 0};
  uint32_t eye_w[2] = {ims[0].w, ims[1].w}, eye_h[2] = {ims[0].h, ims[1].h};
  uint32_t flip[2] = {0, 0};  // §RECT-FLIP
  VipleEyeState::ProjView pv[2] {};
  if (mp_read_proj_views(pv)) {
    for (int e = 0; e < 2; e++) {
      if (pv[e].valid && pv[e].w > 0 && pv[e].h > 0 && pv[e].x >= 0 && pv[e].y >= 0 &&
          (uint64_t) pv[e].x + (uint64_t) pv[e].w <= ims[e].w &&
          (uint64_t) pv[e].y + (uint64_t) pv[e].h <= ims[e].h) {
        src_x[e] = pv[e].x;
        src_y[e] = pv[e].y;
        eye_w[e] = (uint32_t) pv[e].w;
        eye_h[e] = (uint32_t) pv[e].h;
        flip[e] = pv[e].valid & (kMpViewFlipX | kMpViewFlipY);
        if (pv[e].array_index < ims[e].layers) src_layer[e] = pv[e].array_index;
      }
    }
  }
  if (eye_w[0] != eye_w[1] || eye_h[0] != eye_h[1]) {
    miss("多 pass 擷取：兩眼的 XR swapchain 區域尺寸不同");
    return;
  }
  const uint32_t cap_w = eye_w[0], cap_h = eye_h[0];
  if (per_eye && g_mp.caps == 0) logfmt("多 pass：每眼一個 XR swapchain（左 %llx、右 %llx），各卡從自己那一眼的 swapchain 擷取", (unsigned long long) src_key[0], (unsigned long long) src_key[1]);
  const Img &im = ims[0];  // 格式（兩眼相同）
  if (g_mvs.eyedump_n && !per_eye) mvs_eyedump(queue, im, sc, nvk_src_layout(im));
  const bool bgra = im.format == VK_FORMAT_B8G8R8A8_UNORM || im.format == VK_FORMAT_B8G8R8A8_SRGB;
  const bool rgba = im.format == VK_FORMAT_R8G8B8A8_UNORM || im.format == VK_FORMAT_R8G8B8A8_SRGB;
  const VkFormat ring_fmt = bgra ? VK_FORMAT_B8G8R8A8_UNORM : VK_FORMAT_R8G8B8A8_UNORM;
  map_eye();
  const uint64_t tick = (g.eye && g.eye->frame_tick) ? g.eye->frame_tick : g.present_calls;
  if (cap_status_enabled()) {
    // §VR-CAP-WAIT：只有 tick 真的是 eye_state.frame_tick（runtime 的 xrBeginFrame 序號）才對得到 xrWaitFrame；
    // 停分眼、第二張卡故障中或還沒畫完的這段不公布 active（正在等的人立刻放行）。
    const bool tick_is_eye = g.eye && g.eye->pid == (uint32_t) getpid() && __atomic_load_n(&g.eye->frame_tick, __ATOMIC_ACQUIRE) != 0;
    const bool can_wait = tick_is_eye && g_mp.mode == 1 && g.out_local && g.dev_b && !g.split_off && !g.b_failed && b_fault_now() == BFault::None;
    cap_status_publish_tick(can_wait);
  }
  if (tick == g_mp.last_tick) {  // 同一幀又複製了一次
    if (g.nvk_log) nvk_stat(kNvkDup, 1);  // 不是 0：擷取到的可能是畫到一半的畫面
    return;
  }
  const MpRingAction act = mp_ensure_ring(lk, cap_w, cap_h, ring_fmt, ims[0].format, ims[1].format, tick);
  if (!g.cap_ready || act == MpRingAction::Skip) return;
  if (gate_hold) {
    g_mp.last_tick = tick;  // 同一幀再複製一次也不送
    return;
  }
  if (std::exchange(g_mp.stop_gate.report, false))
    logfmt("[VIPLE-DUAL-BFAIL] 第一張卡接手：停分眼之後 %.0f ms、擋掉 %u 幀，送出第一對兩眼都由第一張卡畫的畫面 tick=%llu；壞掉之後擋下 %u 筆要送第二張卡的%s",
      (double) (now_ns() - g_mp.stop_gate.t0) / 1e6, g_mp.stop_gate.held, (unsigned long long) tick, g.b_refused,
      g_mp.stop_gate.timed_out ? "（等到上限：有 command buffer 一直沒有重錄，右眼可能不完整）" : "");
  // §DUAL-TAINT（2026-12-14）：這一幀送出的 command buffer 裡，B 讀到沒有內容的影像（見 viple_layer_vsave.inc）。
  // 右眼會畫成別的樣子（陰影圖是空的、RT 沒內容），兩眼對不上：整對不送，server 與頭盔沿用上一對（兩眼同進退）。
  // 不知道屬於哪一條 command buffer 的（g_vs_taint_glob）這一幀與下一幀都算。
  {
    const uint32_t tg = g_vs_taint_glob.exchange(0, std::memory_order_relaxed), ts = g_vs_taint_sub.exchange(0, std::memory_order_relaxed);
    const uint32_t t = tg | ts | g_mp.taint_carry;
    g_mp.taint_carry = tg;
    if (!t) g_mp.taint_run = 0;
    else pv_frame_taint();  // §DUAL-VERIFY：B 這一幀本來就不對，不拿來比
    constexpr uint32_t kTaintWin = 120, kTaintWinMax = 12;
    if (++g_mp.taint_win_frames >= kTaintWin) {
      g_mp.taint_bad_wins = g_mp.taint_win_drops > kTaintWinMax ? g_mp.taint_bad_wins + 1 : 0;
      g_mp.taint_win_frames = 0, g_mp.taint_win_drops = 0;
      if (g_mp.taint_bad_wins >= 2 && !g_mp.taint_off) {
        g_mp.taint_off = true;
        logfmt("[VIPLE-DUAL-TAINT] 連續兩段各 %u 張擷取幀裡不送都超過 %u 張：這款遊戲穩定地踩到，之後整場改成照送、只記 log", kTaintWin, kTaintWinMax);
      }
    }
    if (t) {
      g_mp.taint_n++;
      // 連續不送最多 2 幀：某款遊戲若每一幀都踩到（判斷有誤或一直缺內容），頭盔不會因此整個停在舊畫面
      const bool drop = vs_taint_drop_on() && !g_mp.taint_off && g_mp.taint_run < 2;
      if (drop) g_mp.taint_win_drops++;
      g_mp.taint_run = drop ? g_mp.taint_run + 1 : 0;
      if (g_mp.taint_logs++ < 300)
        logfmt("[VIPLE-DUAL-TAINT] tick=%llu 幀=%llu B 這一幀用到沒同步的內容（%s）→ %s", (unsigned long long) tick, (unsigned long long) g_mp.frame.load(), vs_taint_names(t).c_str(),
          drop ? "這一幀兩眼都不送" : "照送（只記 log）");
      if (drop) {
        g_mp.last_tick = tick;
        g_mp.taint_drop++;
        return;
      }
    }
  }
  const VkFormat tmp_fmt = (act == MpRingAction::BlitScale || flip[0] || flip[1]) ? (VkFormat) mp_scale_tmp_format((uint32_t) im.format, (uint32_t) g.cap_fmt) : VK_FORMAT_UNDEFINED;
  if (tmp_fmt != VK_FORMAT_UNDEFINED) {
    for (int e = 0; e < 2; e++) {
      ExportImgFail fail {};
      if (!mp_ensure_scale_tmp(lk, e, tmp_fmt, &fail)) {
        mp_note_scale_leave("縮放暫存圖建立失敗");
        const uint64_t now = now_ns();
        if (cap_on_b(e) && !g.nvk) {
          // §DUAL-BFAIL：配不到就是沒有右眼；§DUAL-BFAIL-RING：記憶體不足要持續才算（每幀都會再試）
          if (!g_mp.scale_tmp_fails++) g_mp.scale_tmp_fail_t0 = now;
          if (ring_fail_is_fault((int32_t) fail.res, g_mp.scale_tmp_fails, now - g_mp.scale_tmp_fail_t0, g.cap_sent > 0)) b_fault_raise_result("scaling image", fail.res);
        }
        g_mp.skip_frames++;
        if (!g_mp.scale_tmp_log_ns || now - g_mp.scale_tmp_log_ns >= 10000000000ull) {
          logfmt("多 pass：略過縮放擷取（建 sRGB 暫存圖失敗 eye=%d %s %ux%u fmt=%d %s VkResult=%d；已略過 %llu 幀）",
            e, cap_on_b(e) ? "GPU-B" : "GPU-A", g.cap_w, g.cap_h, (int) tmp_fmt, fail.step, (int) fail.res, (unsigned long long) g_mp.skip_frames);
          g_mp.scale_tmp_log_ns = now;
        }
        return;
      }
    }
    g_mp.scale_tmp_fails = 0;  // 兩眼都有了
  }
  drain_acks();
  if (g_mp.cap_broken.load()) return;
  {
    static uint64_t lim = 0;
    if (!lim) {
      const char *e = vcfg("VIPLE_MIRROR_CAP_WAIT_MS");
      lim = (uint64_t) ((e && e[0]) ? atoi(e) : 30) * 1000000ull;
      if (!lim) lim = 1;
    }
    uint64_t tw0 = now_ns();
    for (;;) {
      bool any = false;
      for (int k = 0; k < 3; k++)
        if (g.slot_state[k] == 0) any = true;
      if (any || now_ns() - tw0 >= lim || g_mp.cap_broken.load()) break;
      lk.unlock();
      usleep(200);
      lk.lock();
      drain_acks();
    }
  }
  if (b_fault_now() != BFault::None && !g.split_off) return;  // §DUAL-BFAIL：上面等槽時放過鎖，途中才壞的。下一次送出停分眼
  g_mp.last_tick = tick;
  State::CapFrame *cf = s1b_cap_claim(tick);
  if (!cf) {
    static uint64_t nomiss = 0;
    if (nomiss++ < 3 || nomiss % 720 == 0) {
      cap_heartbeat("多 pass 佔不到槽");
      std::lock_guard ck(g.s1b_cmu);
      logfmt("多 pass 佔不到槽：等 fence 的工作 左=%zu 右=%zu 執行中 左=%d 右=%d 執行緒=%d", g.s1b_cjobs[0].size(), g.s1b_cjobs[1].size(), (int) g.s1b_cbusy[0], (int) g.s1b_cbusy[1], (int) g.s1b_calive);
    }
  }
  if (!cf || cf->skip) return;
  cf->ei_fr = ei_fr, cf->ei_seq = ei_seq;  // §EYE-INTER：送出之前要核對到哪裡
  uint32_t s = cf->slot;
  if (!s1b_cap_res(0, s) || !s1b_cap_res(1, s)) {
    logf("多 pass：擷取的 command buffer／fence 建立失敗");
    return;
  }
  if (!g.s1b_cthr) {
    g.s1b_cthr = true;
    g.s1b_cquit = false;
    g.s1b_calive = 2;
    for (int e = 0; e < 2; e++) {
      std::thread([st = t_dev, e] {
        t_dev = st;
        s1b_cap_worker(e);
        std::lock_guard ck(g.s1b_cmu);
        g.s1b_calive--;
        g.s1b_ccv.notify_all();
      }).detach();
    }
  }
  VkImageLayout lays[2];
  for (int e = 0; e < 2; e++) lays[e] = nvk_src_layout(ims[e]);
  const VkImageLayout lay = lays[0];
  const bool use_raw_copy = (act == MpRingAction::Copy) && (bgra || rgba);
  const VkFilter blit_filter = (act == MpRingAction::BlitScale) ? VK_FILTER_LINEAR : VK_FILTER_NEAREST;
  {
    const MpScaleLogResult r = g_mp.scale_log.on_frame(act, cap_w, cap_h, now_ns());
    mp_emit_scale_log(r, cap_w, cap_h, im.format, "尺寸與格式恢復一致");
  }
  if (g_mp.caps < 3) logfmt("多 pass：擷取 tick=%llu swapchain=%llx %ux%u L=(%d,%d %ux%u arr=%u) R=(%d,%d %ux%u arr=%u) fmt=%d layout=%d → 環 %ux%u fmt=%d（%s）",
    (unsigned long long) tick, (unsigned long long) src_key[0], im.w, im.h,
    src_x[0], src_y[0], cap_w, cap_h, src_layer[0], src_x[1], src_y[1], cap_w, cap_h, src_layer[1],
    (int) im.format, (int) lay, g.cap_w, g.cap_h, (int) g.cap_fmt, flip[0] || flip[1] ? "blit翻轉" : use_raw_copy ? "原樣複製" : (act == MpRingAction::BlitScale ? "blit縮放" : "blit"));
  auto drop_slot = [&] {  // 兩眼都還沒送出去：這一格可以馬上還
    g.slot_state[s] = 0;
    cf->skip = true;
    cf->live = false;
    note_cap_drop(tick);
  };
  for (int e = 0; e < 2; e++) {  // 兩眼都錄好才送：錄到一半出錯時，另一眼不會已經在跑
    bool on_b = cap_on_b(e);  // §VR-DUALGPU B5：停分眼之後兩眼都從第一張卡的 XR swapchain 拷
    Disp &d = own_disp(on_b);
    VkDevice dev = on_b ? g.dev_b : devA();
    VkFence fen = g.s1b_capfen[e][s];
    VkCommandBuffer cb = g.s1b_capcb[e][s];
    if (d.reset_fences) d.reset_fences(dev, 1, &fen);
    if (d.reset_cb) d.reset_cb(cb, 0);
    VkCommandBufferBeginInfo bi {VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
    bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    if (VkResult rb = d.begin_cb(cb, &bi); rb != VK_SUCCESS) {
      logfmt("多 pass：擷取的 command buffer begin 失敗 eye=%d slot=%u %d", e, s, (int) rb);
      drop_slot();
      return;
    }
    const VkImage scale_tmp = (tmp_fmt != VK_FORMAT_UNDEFINED) ? g.cap_scale_tmp[e].img : VK_NULL_HANDLE;
    mp_record_eye(on_b, cb, on_b ? ims[e].b : as_h<VkImage>(src_key[e]), src_layer[e], lays[e], src_x[e], src_y[e], cap_w, cap_h, g.cap_img[e][s], g.cap_layout[e][s], g.cap_w, g.cap_h, use_raw_copy, blit_filter, scale_tmp, flip[e]);
    if (VkResult re = d.end_cb(cb); re != VK_SUCCESS) {
      logfmt("多 pass：擷取的 command buffer end 失敗 eye=%d slot=%u %d", e, s, (int) re);
      drop_slot();
      return;
    }
  }
  for (int e = 0; e < 2; e++) {
    const bool on_b = cap_on_b(e);
    const uint64_t ts = now_ns();
    if (e == 0) cf->diag_sub_a = ts;
    else cf->diag_sub_b = ts;
    if (std::strcmp(g.timing_cap_path, "unknown") == 0) g.timing_cap_path = "mp_async";
    if (std::strcmp(g.timing_b_hook, "none") == 0) g.timing_b_hook = "mp_present";
    if (const VkResult r = s1_submit_one(on_b, on_b ? s1b_queue_b(queue) : queue, g.s1b_capcb[e][s], g.s1b_capfen[e][s]); r != VK_SUCCESS) {
      logfmt("多 pass：擷取提交失敗 eye=%d %d", e, (int) r);
      if (e == 0) {
        drop_slot();
        return;
      }
      // §DUAL-BFAIL：左眼那一份已經在第一張卡上跑。照樣交給背景執行緒等它做完（右眼先記成失敗，s1b_cap_finish 收到左眼才還這一格、整對不送）。
      // 以前直接還：接著停分眼要換新的環，佇列是空的就以為沒有拷貝在跑，第一張卡還在寫的影像就被放掉了
      cf->left_copied = true;
      cf->right_done = true;
      cf->t_sub[1] = -1;
      {
        std::lock_guard ck(g.s1b_cmu);
        g.s1b_cjobs[0].push_back({tick, s, g.s1b_capfen[0][s], cap_on_b(0)});
      }
      g.s1b_ccv.notify_all();
      return;
    }
    g.cap_layout[e][s] = VK_IMAGE_LAYOUT_GENERAL;
  }
  if (cap_status_enabled()) cap_status_note_submitted(tick);  // §VR-CAP-WAIT：兩個 fence 都送出了，才讓 runtime 等這一幀
  cf->left_copied = cf->right_copied = true;
  g_mp.caps++;
  if (g.nvk) g_nvk_caps.fetch_add(1, std::memory_order_relaxed);
  pv_capture(queue, ims, src_key, src_layer, lays, src_x, src_y, cap_w, cap_h);  // §DUAL-VERIFY
  if (g_mp.verify) {
    s1_parse_dump();
    const int ref = g_mp.verify == 2 ? 0 : 1;  // 兩眼都畫的那張卡上「另一眼」
    for (uint64_t dt : g.s1_dump_ticks)
      if (dt == tick) mp_dump_ref(queue, tick, ims[ref], src_key[ref], lays[ref], src_layer[ref], src_x[ref], src_y[ref], cap_w, cap_h);
  }
  if (qd_hold(tick, s, queue)) return;  // §DUAL-QUAD：遊戲有在交平面層，等 xrEndFrame 的清單畫上去再交
  {
    std::lock_guard ck(g.s1b_cmu);
    for (int e = 0; e < 2; e++) g.s1b_cjobs[e].push_back({tick, s, g.s1b_capfen[e][s], cap_on_b(e)});
  }
  g.s1b_ccv.notify_all();
}
