// SPDX-License-Identifier: GPL-3.0-only
// 第 2a 階段：每個 VkDevice 一份的狀態（原本散在各個 .inc 的 static 變數）。State 繼承這個結構。
// 這個檔由 refactor 時一次搬出來；之後手改。
enum : uint8_t { OWN_CPU = 0, OWN_A = 1, OWN_B = 2, OWN_BOTH = 3 };
struct OwnSeg {
  uint64_t end;
  uint8_t o;
};
using OwnMap = std::map<uint64_t, OwnSeg>;
struct S1RtStat {
  uint64_t left = 0, right = 0, both = 0, forced_both = 0, half = 0;  // half：§SBS-ISR 夾成兩半的 draw
};
struct S1bOp {  // 錄進 command buffer 的一次 buffer 寫入
  bool copy;                   // true＝從 (smem,soff) 拷來，屬主跟著來源走
  uint8_t owner;               // copy=false 時的屬主
  uint64_t mem, off, size;     // 目的（VkDeviceMemory 內的位元組範圍）
  uint64_t smem, soff;
  uint64_t buf = 0;            // 寫入用的目的 buffer（之後優先用它當 GPU 抄回的來源）
};
struct S1bRange {
  uint64_t mem;
  VkDeviceSize off, size;  // 記憶體物件內的位元組範圍（讀回時再查屬主表決定從哪張卡拿）
  uint64_t buf = 0;        // 寫這個範圍的目的 buffer（應用程式的 handle）
};
struct S1bStagePiece {  // §DUAL-READBACK：這個送出在某一張卡上抄進暫存的一段
  uint64_t mem = 0;
  VkDeviceSize off = 0, size = 0;
  uint64_t src = 0;       // 來源 VkBuffer（該張卡的 handle key）
  VkDeviceSize src_base = 0;
  VkDeviceSize src_off = 0;
  int slot = -1;          // 暫存環的實體槽
  VkDeviceSize slot_off = 0;
};
struct RbStageSlot {  // 暫存環的一格：HOST_VISIBLE｜HOST_CACHED 的 buffer 與映射
  VkBuffer buf = VK_NULL_HANDLE;
  VkDeviceMemory mem = VK_NULL_HANDLE;
  void *ptr = nullptr;
  VkDeviceSize size = 0;
  bool coherent = false;
};
struct RbStageGpu {
  viple_dual_rb::Ring ring;
  RbStageSlot slot[viple_dual_rb::kSlotCount];
};
struct RbPool {  // layer 自己的 command pool（每張卡、每個 queue family 一份）與每個暫存槽一條 CB
  VkCommandPool pool = VK_NULL_HANDLE;
  VkCommandBuffer cb[viple_dual_rb::kSlotCount] {};
  uint32_t fam = 0;
};
// 「應用程式確認到哪裡」用（queue, 該 queue 上的提交序號）表示：某條 queue 做到 N，只代表同一條 queue 上 N 以前的，
// 加上那些提交用 semaphore 等過的別條 queue 的提交；不代表全域序號比較小的都做完。
struct S1bPt {
  uint64_t q, seq;
};
using S1bPts = std::vector<S1bPt>;
struct S1bSig {
  uint64_t val;  // timeline 的值；binary semaphore 記 0
  S1bPts pts;
};
struct QCopy {  // query 結果拷進主機 buffer：第二張卡那一部分由 CPU 加進去
  uint64_t mem;
  VkDeviceSize at;
  bool w64;
  std::vector<int> slots;
};
struct RpRec;
struct RpDevState;
struct S1bSub {
  uint64_t seq = 0, frame = 0;
  uint64_t q = 0;       // 應用程式的 queue
  S1bPts deps;          // 這筆用 semaphore 等過的提交
  bool seen = false;    // 應用程式已經確認這筆在 A 做完
  VkFence fa = VK_NULL_HANDLE, fb = VK_NULL_HANDLE;
  bool a_done = false, b_done = false;
  bool a_synced = false, b_synced = false;
  bool has_b_ranges = false;
  bool sent = false;  // A／B 都送出去之後才開始查完成（送出前 fa 是空的）
  int pin = 0;        // 有執行緒放掉 g.mu 在等這筆的 fence：不可以回收
  std::vector<S1bRange> ranges;
  std::vector<S1bStagePiece> stage[2];  // §DUAL-READBACK：A／B 各自抄到暫存環的段
  VkCommandBuffer rb_cb[2] {};          // layer 自己的抄寫 CB（附加在該筆送出最後）
  bool rb_res[2] {};                    // 有向暫存環預留槽（要依 seq 釋放）
  std::vector<QCopy> qcopies;
  std::vector<std::pair<uint64_t, int>> slots;  // (應用程式 CB, 影子槽)
  std::vector<std::shared_ptr<RpRec>> rp_a, rp_b;
  uint64_t t_submit = 0;
};
struct S1bBind {
  uint64_t mem = 0;
  VkDeviceSize off = 0;
};

struct S1bBq {
  VkSemaphore sem = VK_NULL_HANDLE;
  uint64_t val = 0;
};

struct S1bCapT {
  uint64_t tick;
  int64_t t_app, t_claim, ready[2];
};

struct S1bCapJob {
  uint64_t tick;
  uint32_t slot;
  VkFence fen;
  bool on_b;  // fence 是哪張卡的（送出當時的；停分眼之後右眼也在第一張卡）
};

struct HalfSnap {
  uint64_t img = 0;
  std::vector<uint8_t> bytes;
  uint32_t x = 0, w = 0, h = 0;
};
struct PresentProbe {
  VkBuffer buf = VK_NULL_HANDLE;
  VkDeviceMemory mem = VK_NULL_HANDLE;
  void *ptr = nullptr;
};

constexpr int kGenMax = 400, kHitMax = 1024;
struct UploadStat {
  uint64_t calls = 0, puts = 0, ranges = 0;  // 送出次數、寫出段數、掃描/比對範圍數
  uint64_t scan_ns = 0;                     // 髒頁掃描時間
  uint64_t cmp_bytes = 0, cmp_ns = 0;       // 比對位元組與時間
  uint64_t wa_bytes = 0, wa_ns = 0;         // 寫進第一張卡（含定格）
  uint64_t wb_bytes = 0, wb_ns = 0;         // 寫進第二張卡
  uint64_t lock_ns = 0;                     // 因抄寫持著外層鎖的時間
  uint64_t wait_b_ns = 0;                   // 上傳前等 B 的時間
  uint64_t wa_local = 0, wa_nonlocal = 0;   // 目標記憶體是否 device-local
  uint64_t wb_local = 0, wb_nonlocal = 0;
  uint64_t pull_ns = 0, pull_wc = 0, pull_cached = 0;  // GPU 寫過的內容讀回影子：時間、從不快取／可快取的映射讀了多少
  uint64_t rb_gpu_bytes = 0, rb_cpu_bytes = 0;  // §DUAL-READBACK：走 GPU 抄回／走 CPU 讀的位元組
  uint64_t rb_fb_n[static_cast<size_t>(viple_dual_rb::Fallback::Count)] {};  // 各退回原因的次數
};
struct DevState {
  std::atomic<uint64_t> hit_n[kHitMax] {};  // 各呼叫點的次數
  PFN_vkVoidFunction fn2a[24] {}, fn2b[24] {};  // 手寫包裝用的進入點（A、B）
  HMap gen_obj[3];  // 產生的包裝管理的物件：buffer view、event、ycbcr conversion
  PFN_vkVoidFunction gen_fa[kGenMax] {}, gen_fb[kGenMax] {};
  uint64_t gen_pnext_drop = 0, bda_same = 0, bda_diff = 0, bda_retry = 0, bda_alloc_fail = 0, bda_img_skip = 0, lost_right = 0;
  std::unordered_map<uint64_t, std::vector<uint64_t>> pool_cbs;  // command pool → 應用程式的 command buffer
  uint64_t img_rect_max = 0, img_compacts = 0, img_cs_keep = 0, fmt_unknown = 0;  // 影像屬主：合併後最多幾塊、合併次數、compute 寫入時留著的標記、格式大小不認得
  uint64_t resubmit_b = 0, resubmit_miss = 0;       // 同一條 command buffer 不重錄就再送：補送成功／送不了
  uint64_t wait_before_signal = 0;                  // 先送出等待 timeline 的提交、之後才有人觸發
  HMap timeline;  // 應用程式的 timeline semaphore → 到目前為止有人（提交）要觸發的最大值
  std::unordered_map<uint64_t, OwnMap> own;
  VkImage s1b_last_eye = VK_NULL_HANDLE;  // 不 present 模式：最後一張畫過的眼睛 RT
  std::map<std::tuple<int, uint32_t, uint32_t>, S1RtStat> s1_rt;
  std::vector<double> s1_ready_diff, s1_cap_ms;
  std::vector<uint64_t> s1_dump_ticks;
  std::string s1_dump_dir;
  bool s1_dump_parsed = false;
  std::unordered_map<uint64_t, std::vector<S1bOp>> s1b_cbw;  // 應用程式 CB → 錄進去的 buffer 寫入
  std::unordered_map<uint64_t, S1bBind> s1b_bind;  // buffer → 記憶體
  std::unordered_map<uint64_t, VkDeviceSize> s1b_bufsz;
  std::unordered_map<uint64_t, VkBufferUsageFlags> s1b_bufuse;
  bool rb_gpu_on = true, cmp_out_on = true;  // §DUAL-READBACK 開發開關（VIPLE_MIRROR_RB_GPU／VIPLE_MIRROR_CMP_OUT）
  RbStageGpu rb_stage[2];                    // 兩張卡各自的暫存環
  std::map<uint32_t, RbPool> rb_pools[2];    // (卡, queue family) → layer 的 pool 與抄寫 CB
  std::unordered_map<uint64_t, viple_dual_rb::VersionMap> rb_ver[2];  // 每張卡、每塊記憶體已讀回的提交版本
  std::mutex rb_snap_mu;                     // §DUAL-READBACK 工作 2：鎖外比對讀影子／last 時保護
  std::unordered_map<uint64_t, S1bPts> s1b_fence;  // 應用程式 fence → 它觸發時代表哪些提交做完
  std::unordered_map<uint64_t, std::vector<S1bSig>> s1b_sem;  // semaphore → 每次觸發代表哪些提交做完
  HMap s1b_qlast;  // queue → 最後一筆提交
  std::deque<S1bSub> s1b_subs;
  std::vector<VkFence> s1b_fpool[2];
  uint64_t s1b_seq = 0, s1b_fa_waits = 0;
  int s1b_mode = -1;  // 0＝非同步、1＝同步
  bool s1b_nopresent = false, s1b_env_done = false;
  PFN_vkCmdCopyQueryPoolResults s1b_copy_qp = nullptr;
  PFN_vkWaitSemaphores s1b_wait_sems = nullptr;
  PFN_vkGetSemaphoreCounterValue s1b_sem_val = nullptr;
  PFN_vkInvalidateMappedMemoryRanges s1b_inval_a = nullptr, s1b_inval_b = nullptr;
  uint64_t s1b_rb_a = 0, s1b_rb_b = 0, s1b_map_init = 0, s1b_rb_ranges = 0, s1b_rb_b_ranges = 0;
  uint64_t s1b_up_waits = 0, s1b_rb_b_waits = 0, s1b_slot_waits = 0;
  uint64_t s1b_kept = 0, s1b_exact_blk = 0, s1b_wait_to = 0;
  uint64_t s1b_lag_raw_max = 0, s1b_lag_max = 0, s1b_bp_waits = 0, s1b_a_lag_max = 0;
  std::vector<double> s1b_bp_ms, s1b_up_ms, s1b_lag_hist, s1b_capwait_ms;
  std::vector<std::pair<double, double>> s1b_stalls;  // (A 的 submit ms, B 的 submit ms)
  std::map<uint64_t, S1bBq> s1b_bq;  // B 的 queue → timeline
  uint64_t s1b_xq_waits = 0;
  std::vector<S1bCapT> s1b_capt;
  int64_t s1b_last_sub = 0;
  std::mutex s1b_cmu;
  std::condition_variable s1b_ccv;
  std::deque<S1bCapJob> s1b_cjobs[2];
  int s1b_cbusy[2] = {0, 0};
  bool s1b_cthr = false, s1b_cquit = false;
  int s1b_calive = 0;
  VkCommandBuffer s1b_capcb[2][3] {};
  VkFence s1b_capfen[2][3] {};
  struct S1bDead {
    uint64_t seq;             // 當時最後一筆提交
    std::function<void()> f;  // B 上要銷毀的動作
    uint64_t pos;             // 當時編到第二張卡錄製佇列的哪裡
  };
  std::deque<S1bDead> s1b_dead;
  uint64_t s1b_deferred = 0;
  uint64_t s1b_desc_waits = 0;
  // 第 2b 階段：occlusion query 在第二張卡上的格子（viple_layer_query.inc）
  std::vector<VkQueryPool> q_pools;
  std::vector<int> q_free;
  std::deque<std::pair<uint64_t, int>> q_rel;  // (當時最後一筆提交, 格子)：第二張卡做完才能重用
  PFN_vkResetQueryPool q_reset_b = nullptr;
  uint64_t q_segs = 0, q_clip = 0, q_noclip = 0, q_pending = 0, q_waits = 0, q_timeout = 0, q_copies = 0, q_gpu_copy = 0, q_b_none = 0, q_lost = 0;
  std::vector<uint64_t> q_seq;  // 每個格子最後一次隨哪一筆提交送出
  // transform feedback（viple_layer_xfb.inc）
  HMap playout_sets;       // pipeline layout → 有幾個 descriptor set
  HMap xfb_pipes;          // graphics pipeline → 代用繪圖層要知道的事（見 xfb_note_pipe）
  bool occl_precise = false;  // 應用程式開了 occlusionQueryPrecise（§EYE-INTER 量覆蓋率要用）
  HMap ei_mods, ei_pipes;  // §EYE-INTER：shader module／graphics pipeline → 讀寫了什麼（kEi*；VIPLE_MIRROR_INTER 沒開就是空的）
  std::unordered_set<uint64_t> xfb_ctrs;  // End 寫過、之後還沒被 vkCmdUpdateBuffer 重設的 counter（統計接續寫入用）
  int8_t xfb_feats = -1;   // 第二張卡開了哪些功能：位元 0 transformFeedback、位元 1 dynamicRenderingUnusedAttachments（-1＝還沒看）
  std::unordered_set<uint64_t> buf_ind;  // 可以當間接繪製參數的 buffer
  std::vector<std::pair<uint32_t, uint32_t>> eye_extra;
  std::atomic<bool> in_submit {false};  // 抄 CPU 資料途中會放掉鎖：送出仍然一筆一筆來
  // §LOCK-PRESCAN：送出正在鎖外掃髒頁的筆數（Windows／Linux）。大於 0 時別的路徑在鎖裡抄資料要整段比對（見 copy_all_host）
  std::atomic<int> prescan_busy {0};
  uint64_t prescan_n = 0, prescan_ns = 0, prescan_fb_n = 0, prescan_fb_ns = 0;  // 鎖外掃描次數／時間、因 busy 退回整段比對的次數／時間
  uint64_t prescan_stat[4] {};  // 上一次統計時的值（MP-STAT 視窗差值）
  // §SCAN-PAR：鎖外掃描掃了幾塊、幾位元組、最大一塊（視窗內）；上一次統計時的值（含 g_wp／g_wpp 的計數）
  uint64_t prescan_mems = 0, prescan_bytes = 0, prescan_maxb = 0;
  uint64_t prescan_stat2[10] {};
  UploadStat up, up_stat;  // §UPLOAD-STAT：累計與上一個 MP-STAT 視窗的快照
  uint64_t up_stat_exact = 0;
  uint64_t up_stat_rb = 0;
  uint64_t up_stat_worker_ns = 0;  // 上一次統計時輔助執行緒的 copy_ns 累計
  HalfSnap snaps[6];
  int snap_rr = 0;
  PresentProbe pprobe;
  RpDevState *rptime = nullptr;
  // §SBS-CS-SPLIT：並排後處理 compute 分眼狀態（viple_layer_cs.inc）
  struct CsBvInfo {
    uint64_t buf = 0;
    uint64_t off = 0;
    uint64_t rng = 0;
  };
  struct CsSetBuf {
    uint32_t key = 0;
    VkDescriptorType type = VK_DESCRIPTOR_TYPE_MAX_ENUM;
    uint64_t bv = 0;
    uint64_t buf = 0;
    uint64_t off = 0;
    uint64_t rng = 0;
  };
  std::unordered_map<uint64_t, CsBvInfo> cs_bvs;
  std::unordered_map<const SetRec *, std::vector<CsSetBuf>> cs_eager_bufs;
  struct CsSplitState *cs_split = nullptr;
};
