// SPDX-License-Identifier: GPL-3.0-only
// §DUAL-BFAIL（2026-12-17）第二張卡（B）中途壞掉：第一張卡（A）當場接手兩眼，遊戲不可以跟著停。決策在 viple_layer_bfail.h。
//
// 以前：B 配置失敗只印一行 log（右眼可能缺東西）；B 提交失敗或等逾時就不再擷取，頭盔停在舊畫面，最後由 server 重開遊戲；
// 而且停分眼會拿著 g.mu 等 B 做完，每筆最多 30 秒，B 卡死時遊戲整個停住。
//
// 現在：
//   1. 哪裡發現的都只做一件事：b_fault_raise() 立一個原子旗標（不拿鎖，哪一把鎖拿著都可以叫）。
//   2. 所有等 B 的地方都經過 b_wait_fence()：一段 50 ms，旗標一立就回來；B 沒有進度滿 3 秒自己立旗標。
//   3. 拿得到外層鎖的地方（s1b_poll、下一次送出、mp_present）做 b_cut()：g.B 的驅動函式換成立刻返回的空函式、還沒做完的提交
//      標成做完（不讀回、不重設它們的 fence）。之後對 B 的呼叫都到不了驅動，不會卡住、也不會銷毀 B 還在用的東西。
//   4. 下一次送出的開頭（QueueSubmit2；載入畫面沒有擷取幀，不可以等 mp_present）或 mp_present 停分眼（b_fault_service），原因回報 server；
//      mp_present 把右眼的擷取搬到 A。
//   5. 旗標一立就不再送任何東西給 B，包括配置失敗（NoMemory）：綁在那塊記憶體上的影像在 B 上有 handle、沒有記憶體，
//      錄進去的上傳或繪圖送出去就是 MMU fault，本來可以平順接手的變成裝置遺失。
// B 上的物件不釋放，留到行程結束：B 可能還在用，而且對一張不回應的卡叫銷毀本身就可能卡住。
// 配置失敗（NoMemory）時 B 還活著：照常等它做完、照常銷毀，只是不再在它上面配置。
// 救不了的：已經進到驅動裡面才卡住的呼叫（例如 B 的 vkQueueSubmit2 自己不回來）。那要等驅動的逾時機制（Windows 的 TDR 約 2 秒）放出來，
// 它一回錯誤就走上面的路；看門狗（viple_layer_wd.inc）照樣會記是誰卡在哪裡。

template <class F>
struct BNop;
template <class R, class... A>
struct BNop<R(VKAPI_PTR *)(A...)> {
  static VKAPI_ATTR R VKAPI_CALL f(A...) {
    if constexpr (std::is_same_v<R, VkResult>) return VK_ERROR_DEVICE_LOST;
    else if constexpr (!std::is_void_v<R>) return R {};
  }
};

BFault b_fault_now() { return (BFault) g.b_fault.load(std::memory_order_acquire); }
/// B 卡住或遺失：不可以再等它
bool b_dead() { return b_fault_dead(b_fault_now()); }
/// 不要再在 B 上建東西
bool b_unused() { return b_fault_now() != BFault::None || nvk_b_dead(); }

// 立過旗標就抄出它的說明與原因，回 true。停分眼、放棄分眼都先看它：第二張卡壞了之後別的地方會跟著出錯（綁不了記憶體、位址對不上），
// 那些是結果。照它們的原因回報，server 會把「記憶體不足」記成「這款遊戲分不了眼」，注入的場次也會留下失敗紀錄
bool b_fault_info(char (&why)[96], uint32_t *reason) {
  if (b_fault_now() == BFault::None) return false;
  std::lock_guard fl(g.b_fault_mu);
  memcpy(why, g.b_fault_why, sizeof why);
  *reason = g.b_fault_rsn;
  return true;
}

// where：英文，會跟著回報送到 server（欄位 96 bytes）
void b_fault_raise(BFault k, const char *where, int vr) {
  if (!g.out_local || !g.dev_b) return;
  const bool inj = g_mp.inject.load(std::memory_order_relaxed) != 0;
  {
    std::lock_guard fl(g.b_fault_mu);
    if (g.b_fault.load(std::memory_order_relaxed) >= (int) k) return;
    snprintf(g.b_fault_why, sizeof g.b_fault_why, "%ssecond GPU %s: %s (VkResult %d)", inj ? "injected, " : "", b_fault_name(k), where, vr);
    g.b_fault_rsn = (uint32_t) b_fault_reason(k, inj);
    g.b_fault.store((int) k, std::memory_order_release);
  }
  cap_status_deactivate();  // §VR-CAP-WAIT：第二張卡故障（含裝置遺失），正在等的 xrWaitFrame 立刻放行
  logfmt("[VIPLE-DUAL-BFAIL] %s → 第一張卡接手兩眼%s", g.b_fault_why, b_fault_dead(k) ? "（不等第二張卡）" : "");
}
void b_fault_raise_result(const char *where, VkResult r) {
  b_fault_raise(r == VK_ERROR_OUT_OF_DEVICE_MEMORY || r == VK_ERROR_OUT_OF_HOST_MEMORY ? BFault::NoMemory : BFault::Lost, where, (int) r);
}

// 等 B 的一個 fence。fa：同一筆在 A 的 fence（空＝A 那邊不用看）；a_flag：用旗標代替（§DUAL-SHARED 的背景執行緒做完了沒）。
// judge＝false：只等、不判斷 B 卡住（不知道前面還排著什麼的地方）。拿不拿著鎖都可以，等的時候不放鎖
VkResult b_wait_fence(VkFence f, VkFence fa, const std::atomic<bool> *a_flag, bool judge) {
  const uint64_t limit = split_wait_ns();
  BWaitClock clk;
  std::optional<WdWait> wd;
  for (;;) {
    if (b_dead()) return VK_ERROR_DEVICE_LOST;
    if (g_mp.inject.load(std::memory_order_relaxed) == (int) DevFault::BLost) {
      b_fault_raise(BFault::Lost, "vkWaitForFences", (int) VK_ERROR_DEVICE_LOST);
      return VK_ERROR_DEVICE_LOST;
    }
    auto wf = own_disp(true).wait_fences;
    if (!wf) return VK_ERROR_INITIALIZATION_FAILED;
    const uint64_t t0 = now_ns();
    const VkResult r = wf(g.dev_b, 1, &f, VK_TRUE, kBWaitSliceNs);
    if (r == VK_SUCCESS) return r;
    if (r != VK_TIMEOUT) {
      b_fault_raise_result("vkWaitForFences", r);
      return r;
    }
    if (!wd) wd.emplace("b_fence", (const void *) (uintptr_t) K(f));  // 看門狗看得到「在等第二張卡」
    const bool a_ok = a_flag ? a_flag->load(std::memory_order_acquire) : (!fa || !g.A.fence_status || g.A.fence_status(devA(), fa) == VK_SUCCESS);
    switch (clk.step(now_ns() - t0, judge && a_ok, limit)) {
      case BWaitAct::Keep: break;
      case BWaitAct::Limit: return VK_TIMEOUT;
      case BWaitAct::Hung: b_fault_raise(BFault::Hung, "a submission did not finish for 3 s", (int) VK_TIMEOUT); return VK_TIMEOUT;
    }
  }
}

// 送一筆給 B。app：遊戲的工作（擷取與 §DUAL-SHARED 的不注入卡住）
VkResult b_submit2(VkQueue qb, const VkSubmitInfo2 &si, VkFence fence, bool app) {
  if (b_fault_now() != BFault::None) {  // 呼叫端都先看過旗標，走到這裡只剩「看過之後才立」的；接手那一行 log 會印筆數
    g.b_refused++;
    return VK_ERROR_DEVICE_LOST;
  }
  upload_wait_all();  // §UPLOAD-PAR：B 的提交之前等上傳拷貝做完
  auto fn = own_disp(true).queue_submit2;
  if (!fn) return VK_ERROR_EXTENSION_NOT_PRESENT;
  const int inj = g_mp.inject.load(std::memory_order_relaxed);
  VkResult r;
  if (inj == (int) DevFault::BLost) r = VK_ERROR_DEVICE_LOST;
  else if (inj == (int) DevFault::BHang && app && !g.b_inject_sem && g.B.create_sem) {
    // 只卡一筆：後面的照提交順序排在它後面，一樣做不完
    VkSemaphoreTypeCreateInfo ti {VK_STRUCTURE_TYPE_SEMAPHORE_TYPE_CREATE_INFO};
    ti.semaphoreType = VK_SEMAPHORE_TYPE_TIMELINE;
    VkSemaphoreCreateInfo ci {VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO};
    ci.pNext = &ti;
    g.B.create_sem(g.dev_b, &ci, nullptr, &g.b_inject_sem);
    std::vector<VkSemaphoreSubmitInfo> w(si.pWaitSemaphoreInfos, si.pWaitSemaphoreInfos + si.waitSemaphoreInfoCount);
    VkSemaphoreSubmitInfo x {VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO};
    x.semaphore = g.b_inject_sem;
    x.value = 1;
    x.stageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
    w.push_back(x);
    VkSubmitInfo2 s2 = si;
    s2.waitSemaphoreInfoCount = (uint32_t) w.size();
    s2.pWaitSemaphoreInfos = w.data();
    r = fn(qb, 1, &s2, fence);
  } else r = fn(qb, 1, &si, fence);
  // 提交失敗一律當成 B 不能再用：這一筆要觸發的 timeline 不會觸發，後面的提交會永遠等它
  if (r != VK_SUCCESS) b_fault_raise(BFault::Lost, "vkQueueSubmit2", (int) r);
  return r;
}

// 開發用注入：在 B 配置記憶體失敗
bool b_inject_alloc() { return g_mp.inject.load(std::memory_order_relaxed) == (int) DevFault::BAlloc; }

// 注入 bhang 的收場：放掉那顆 semaphore。行程結束時驅動會等 B 把工作做完，不放就真的結束不了（真的卡住時由驅動的逾時機制放）
void b_inject_release() {
  if (!g.b_inject_sem || !g.B.gdpa) return;
  auto sig = (PFN_vkSignalSemaphore) g.B.gdpa(g.dev_b, "vkSignalSemaphore");
  VkSemaphoreSignalInfo si {VK_STRUCTURE_TYPE_SEMAPHORE_SIGNAL_INFO};
  si.semaphore = g.b_inject_sem;
  si.value = 1;
  if (sig) sig(g.dev_b, &si);
  g.b_inject_sem = VK_NULL_HANDLE;
}

// 切斷 B（拿著外層鎖）。只換「會進驅動、可能卡住或動到 B 正在用的東西」的函式；錄製命令（cmd_*、begin／end）只動 CPU 上的資料，
// 還在錄的 command buffer 讓它錄完，之後不會再送
void b_cut() {
  if (g.b_gone) return;
  upload_wait_all();  // §UPLOAD-PAR：切斷前把已在寫 B 的拷貝做完，之後不再排新的
  g.b_gone = true;
  g.b_failed = true;  // 熱路徑（draw、query、compute 分眼…）本來就看這個旗標走單卡直通
  cap_status_deactivate();  // §VR-CAP-WAIT：第二張卡壞掉，立刻放行
  for (Disp *d : {&g.B, &g.Br}) {
#define NOP(x) \
  if (d->x) d->x = BNop<decltype(d->x)>::f
    NOP(destroy_device);
    NOP(device_wait);
    NOP(queue_submit);
    NOP(queue_submit2);
    NOP(queue_wait);
    NOP(create_buffer);
    NOP(destroy_buffer);
    NOP(create_image);
    NOP(destroy_image);
    NOP(create_view);
    NOP(destroy_view);
    NOP(create_sampler);
    NOP(destroy_sampler);
    NOP(create_shader);
    NOP(destroy_shader);
    NOP(create_dsl);
    NOP(destroy_dsl);
    NOP(create_dpool);
    NOP(destroy_dpool);
    NOP(alloc_sets);
    NOP(free_sets);
    NOP(update_sets);
    NOP(create_playout);
    NOP(destroy_playout);
    NOP(create_rp);
    NOP(destroy_rp);
    NOP(create_fb);
    NOP(destroy_fb);
    NOP(create_gp);
    NOP(create_cp);
    NOP(destroy_pipe);
    NOP(create_cpool);
    NOP(destroy_cpool);
    NOP(alloc_cb);
    NOP(free_cb);
    NOP(create_fence);
    NOP(destroy_fence);
    NOP(reset_fences);
    NOP(wait_fences);
    NOP(fence_status);
    NOP(create_qp);
    NOP(destroy_qp);
    NOP(get_query);
    NOP(alloc_mem);
    NOP(free_mem);
    NOP(map_mem);
    NOP(unmap_mem);
    NOP(flush_mem);
    NOP(inval_mem);
    NOP(bind_buf);
    NOP(bind_img);
    NOP(buf_req);
    NOP(img_req);
    NOP(get_fd);
    NOP(create_sem);
    NOP(destroy_sem);
#undef NOP
  }
  g.s1b_inval_b = nullptr;  // 快取過的兩個（每次用之前都會看是不是空的）
  g.q_reset_b = nullptr;
  size_t left = 0;
  for (auto &s : g.s1b_subs) {
    if (!s.sent || s.b_done) continue;
    // fence 不還回池子（還回去會重設它）、影子槽維持「在 B 上」：都可能還在用
    left++;
    s.fb = VK_NULL_HANDLE;
    s.b_done = s.b_synced = true;
    s.slots.clear();
    s.rp_b.clear();
  }
  s1b_rb_abort_gpu(true);  // §DUAL-READBACK：B 的暫存槽全部放掉，未讀的也不可以再等
  const size_t kept = g.s1b_dead.size();
  g.s1b_dead.clear();  // 延後的銷毀不做了
  own_hold_forget();  // §DUAL-VRAM-RESERVE：切斷後不可再對 B 叫 free_mem，留到行程結束
  pre_ring_drop(1, nullptr);  // §DUAL-RING-EARLY：同上，只丟紀錄
  logfmt("[VIPLE-DUAL-BFAIL] 第二張卡切斷：%zu 筆還沒做完的提交不等、不讀回；延後的 %zu 筆銷毀不做，它的物件留到行程結束", left, kept);
}

// 立過旗標、還沒處理的在這裡處理（拿著外層鎖、深度 1，手上沒有做到一半的送出：QueueSubmit2、s1b_submit2 開始建狀態之前、mp_present）。
// 停分眼會拿內層鎖並留著，只拿外層的呼叫端要自己再放掉
void b_fault_service() {
  const BFault f = b_fault_now();
  if (f == BFault::None) return;
  if (b_fault_dead(f) && !g.b_gone) b_cut();
  if (g.b_fault_done) return;
  g.b_fault_done = true;
  char why[96];
  uint32_t reason;
  if (!b_fault_info(why, &reason)) return;
  if (g.nvk) nvk_give_up(why, reason);  // 還沒擷取成功過的要交回 runtime，走它自己的路（nvk_on_submit）
  else if (g_mp.mode == 1) split_disable(why, reason);
  else {
    if (!b_dead()) {
      std::lock_guard lk(g.mu);
      own_hold_release("second GPU fault");
      pre_ring_drop(1, "second GPU fault");  // §DUAL-RING-EARLY
    }
    logfmt("[VIPLE-DUAL-BFAIL] 不是多 pass 擷取（mode=%d）：只退成單卡直通，擷取停止", g_mp.mode);
  }
}
