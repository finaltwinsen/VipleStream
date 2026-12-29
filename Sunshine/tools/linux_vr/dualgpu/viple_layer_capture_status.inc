// §VR-CAP-WAIT（2026-12-24）：一卡一眼時，layer 公布每一幀左右兩張卡的擷取 fence 完成了沒。
//
// 多 pass 分眼擷取（viple_layer_mp.inc 的 mp_present）在兩張卡各送一條拷貝、各有一個 fence；tick 用 eye_state 的
// frame_tick（runtime 的 xrBeginFrame 序號）。兩條拷貝都送出後 publish_frame(kFrameSubmitted)，兩條背景執行緒各自
// 等到自己那張卡的 fence 就加上 LeftDone／RightDone；丟掉的幀（佔不到槽、送出失敗、連線斷、錯誤）加 Dropped。
// runtime 在 xrWaitFrame 讀這份狀態等第 k−2 幀；layer 不通知 runtime，runtime 自己輪詢共享記憶體（不拿這裡的鎖）。
// 關閉時 enabled==0，下面的函式只讀一次 enabled 就回傳，不寫任何狀態、不加鎖、不改 Vulkan 指令。
//
// 這份檔案在 viple_layer.cpp 的匿名命名空間裡、g_mp 之後被引入；狀態由 g.mu 序列化（mp_present／s1b_cap_finish
// 都持有 g.mu），事件（停分眼、裝置錯誤、重建）可能從其他執行緒呼叫，只用原子操作。

viple_vr_capture::Status g_cap_status {};

bool cap_status_enabled() {
  return __atomic_load_n(&g_cap_status.enabled, __ATOMIC_ACQUIRE) != 0;
}

uint32_t cap_status_epoch() {
  return __atomic_load_n(&g_cap_status.epoch, __ATOMIC_ACQUIRE);
}

// 停止這一場的等待（layer 停分眼、裝置遺失、擷取環重建……）：active 立刻變 0、epoch +1，正在等的 runtime 下一次
// 輪詢就看到而放行；舊 epoch 的完成紀錄也永遠對不上。
void cap_status_deactivate() {
  if (!cap_status_enabled()) return;
  if (__atomic_exchange_n(&g_cap_status.active, 0u, __ATOMIC_ACQ_REL) != 0) {
    __atomic_add_fetch(&g_cap_status.epoch, 1u, __ATOMIC_ACQ_REL);
  }
}

// 這一幀的 tick 已經確定：可以等時公布 active 與 tick 來源；不行（停分眼、只有一張卡、不是 frame_tick）就停用。
void cap_status_publish_tick(bool can_wait) {
  if (!cap_status_enabled()) return;
  if (!can_wait) {
    cap_status_deactivate();
    return;
  }
  __atomic_store_n(&g_cap_status.tick_source, viple_vr_capture::kTickSourceFrameTick, __ATOMIC_RELAXED);
  if (__atomic_load_n(&g_cap_status.active, __ATOMIC_ACQUIRE) == 0) {
    __atomic_store_n(&g_cap_status.active, 1u, __ATOMIC_RELEASE);
  }
}

bool cap_status_waiting_frame() {
  return cap_status_enabled() && __atomic_load_n(&g_cap_status.active, __ATOMIC_ACQUIRE) != 0 &&
         __atomic_load_n(&g_cap_status.tick_source, __ATOMIC_ACQUIRE) == viple_vr_capture::kTickSourceFrameTick;
}

// 兩張卡的拷貝都送出、各有一個 fence（在叫背景執行緒等 fence 之前呼叫，完成位元才不會早於這筆紀錄）。
void cap_status_note_submitted(uint64_t tick) {
  if (!tick || !cap_status_waiting_frame()) return;
  viple_vr_capture::publish_frame(&g_cap_status, cap_status_epoch(), tick, viple_vr_capture::kFrameSubmitted);
}

// 某一張卡的 fence 完成了（eye 是遊戲第幾眼：0／1）。LeftDone／RightDone 按「使用者的左／右眼」記
// （§DUAL-SWAP-EYES 對調時第 0 眼的使用者眼別是右眼），與 viple_vr_capture_status.h 的位元定義一致；
// runtime 只要求兩位元都亮（complete），標記對調與否不影響等待。只讀鎖存的決定，不在這裡問 runtime。
// 只有這一幀的紀錄還在同一個 epoch 才加位元。
void cap_status_note_done(uint64_t tick, int eye) {
  if (!tick || !cap_status_waiting_frame()) return;
  const uint32_t bit = vswap::user_right(eye, swap_eyes_on_cached()) ? viple_vr_capture::kFrameRightDone : viple_vr_capture::kFrameLeftDone;
  viple_vr_capture::update_frame_state(&g_cap_status, cap_status_epoch(), tick, bit);
}

// 這一幀被丟掉（沒有 fence 或送出／等待失敗）：runtime 不可以等它。
void cap_status_note_drop(uint64_t tick) {
  if (!tick || !cap_status_waiting_frame()) return;
  viple_vr_capture::mark_frame_dropped(&g_cap_status, cap_status_epoch(), tick);
}

// runtime 在這一幀的 xrWaitFrame 等了多久（runtime 寫在 waits[]；send_cap 用來調整 FrameMsg 的 t_submit）。
int64_t cap_status_wait_ns(uint64_t tick) {
  if (!tick || !cap_status_enabled()) return 0;
  return viple_vr_capture::read_wait(&g_cap_status, tick);
}

// 匯出給 runtime 的開啟／關閉（viple_dualgpu_capture_status）：先驗呼叫端的版面與版本，不合回 nullptr；
// 開啟時清空兩張表、epoch +1，最後才設 enabled，runtime 拿到指標時常數與版面已經寫好。
viple_vr_capture::Status *cap_status_export(uint32_t caller_size, uint32_t caller_version, uint32_t enable) {
  if (caller_size != (uint32_t) sizeof(viple_vr_capture::Status) || caller_version != viple_vr_capture::kVersion) return nullptr;
  viple_vr_capture::Status &s = g_cap_status;
  __atomic_store_n(&s.enabled, 0u, __ATOMIC_RELEASE);
  const uint32_t next_epoch = __atomic_load_n(&s.epoch, __ATOMIC_RELAXED) + 1u;
  __atomic_store_n(&s.active, 0u, __ATOMIC_RELEASE);
  __atomic_store_n(&s.tick_source, 0u, __ATOMIC_RELAXED);
  for (uint32_t i = 0; i < viple_vr_capture::kRing; i++) {
    __atomic_store_n(&s.frames[i].tick, 0ull, __ATOMIC_RELAXED);
    __atomic_store_n(&s.frames[i].epoch, 0u, __ATOMIC_RELAXED);
    __atomic_store_n(&s.frames[i].state, 0u, __ATOMIC_RELAXED);
    __atomic_store_n(&s.waits[i].tick, 0ull, __ATOMIC_RELAXED);
    __atomic_store_n(&s.waits[i].wait_ns, 0, __ATOMIC_RELAXED);
  }
  __atomic_store_n(&s.epoch, next_epoch, __ATOMIC_RELEASE);
  __atomic_store_n(&s.struct_size, (uint32_t) sizeof(s), __ATOMIC_RELAXED);
  __atomic_store_n(&s.version, viple_vr_capture::kVersion, __ATOMIC_RELAXED);
  __atomic_store_n(&s.magic, viple_vr_capture::kMagic, __ATOMIC_RELAXED);
  if (!enable) return nullptr;
  __atomic_store_n(&s.enabled, 1u, __ATOMIC_RELEASE);
  return &s;
}
