/*
 * palvr_abi.h — VipleStream 帕魯直接提交（路線 B）的跨行程介面。
 *
 * 單一來源：Sunshine/src/vr/palvr_abi.h。server（MinGW UCRT64）、探針（MSVC）與日後的
 * Linux bridge 都只 include 這一個檔。不 include 本專案的其他標頭，也不 include vr_ipc_abi.h。
 *
 * 規則與 vr_ipc_abi.h 的 1–6、8 相同，差的地方：
 *  1. 版面變了就把 PALVR_ABI_VERSION 加 1。
 *  2. 時間是 int64 主機單調 tick，頻率在 server 區塊的 tick_hz。Windows 用 QPC（PALVR_CLOCK_QPC），
 *     Linux 用 CLOCK_MONOTONIC。欄位名稱不寫 QPC。
 *  3. 共享記憶體不放 handle、指標、bool、列舉、bitfield。handle 只出現在管線訊息，而且是
 *     接收方行程內的值。log 不印 handle。
 *  4. seqlock：奇數 seq 用 palvr_seq_write_begin（store 之後加屏障），偶數 seq 用 palvr_store_release_u64。
 *     讀取方整份複製，前後 seq 相同且為偶數，之後只用本地副本（palvr_seq_read）。
 *  5. 不同寫入方的區塊從 64 B 邊界開始。x64 only。
 *  6. REJECT／BYE 的 reason 數字與 VRIPC_REJ_*／VRIPC_BYE_* 相同，這裡用 PALVR_ 前綴再定義一次，
 *     避免這份標頭去 include driver 的 ABI。數字不准各寫各的。
 */
#ifndef VIPLESTREAM_PALVR_ABI_H
#define VIPLESTREAM_PALVR_ABI_H

#include <stddef.h>
#include <stdint.h>
#include <string.h>

#if !defined(_M_X64) && !defined(__x86_64__)
  #error "palvr_abi.h: x64 only (seqlock relies on x64 TSO and aligned 8-byte atomicity)"
#endif

#ifdef __cplusplus
  #define PALVR_STATIC_ASSERT(c, m) static_assert(c, m)
extern "C" {
#else
  #define PALVR_STATIC_ASSERT(c, m) _Static_assert(c, m)
#endif

#if defined(_MSC_VER) && !defined(__clang__)
  #include <intrin.h>
  #define PALVR_COMPILER_BARRIER() _ReadWriteBarrier()
#else
  #define PALVR_COMPILER_BARRIER() __asm__ __volatile__("" ::: "memory")
#endif

/* x64：8 B 對齊的 MOV 是原子的。acquire／release 只擋編譯器（TSO 不重排 store）。 */
static inline uint64_t palvr_load_acquire_u64(const uint64_t *p) {
  uint64_t v = *(const volatile uint64_t *) p;
  PALVR_COMPILER_BARRIER();
  return v;
}

static inline void palvr_store_release_u64(uint64_t *p, uint64_t v) {
  PALVR_COMPILER_BARRIER();
  *(volatile uint64_t *) p = v;
}

/* 奇數 seq：先 store、再屏障，後面的 payload 才不會被編譯器提前。 */
static inline void palvr_seq_write_begin(uint64_t *p, uint64_t v) {
  *(volatile uint64_t *) p = v;
  PALVR_COMPILER_BARRIER();
}

/* 整份複製。回 1 表示這份副本的 seq 前後相同且為偶數，呼叫端之後只用 dst。回 0 表示撕裂或寫入中。 */
static inline int palvr_seq_read(const uint64_t *seq, void *dst, const void *src, size_t nbytes) {
  int attempt;
  for (attempt = 0; attempt < 16; ++attempt) {
    uint64_t a = palvr_load_acquire_u64(seq);
    if (a & 1ull) {
      continue;
    }
    memcpy(dst, src, nbytes);
    PALVR_COMPILER_BARRIER();
    {
      uint64_t b = palvr_load_acquire_u64(seq);
      if (a == b && (b & 1ull) == 0ull) {
        return 1;
      }
    }
  }
  return 0;
}

/* ── 常數 ─────────────────────────────────────────────────────────────── */
#define PALVR_ABI_VERSION 1u
#define PALVR_MAGIC_PIPE 0x52564C50u /* "PLVR" */
#define PALVR_MAGIC_SHM 0x48564C50u /* "PLVH" */
#define PALVR_PIPE_MAX_MSG 512u
#define PALVR_SHM_SECTION_SIZE 65536u
#define PALVR_POSE_SLOTS 8u
#define PALVR_FRAME_SLOTS 8u
#define PALVR_TEX_COUNT 3u
#define PALVR_DXGI_FORMAT_B8G8R8A8_UNORM 87u
#define PALVR_CLOCK_QPC 1u
#define PALVR_CLOCK_MONOTONIC 2u

/* 管線名稱：後接十進位的 Windows 主控台 session id。寬字元版由兩端各自加 L 前綴。 */
#define PALVR_PIPE_NAME_PREFIX "\\\\.\\pipe\\VipleStreamPALVR-"

#define PALVR_MSG_HELLO 1u
#define PALVR_MSG_WELCOME 2u
#define PALVR_MSG_REJECT 3u
#define PALVR_MSG_TEXTURES 4u
#define PALVR_MSG_READY 5u
#define PALVR_MSG_BYE 6u

/* 與 VRIPC_REJ_* 同值 */
#define PALVR_REJ_ABI_MISMATCH 1u
#define PALVR_REJ_IDENTITY 2u
#define PALVR_REJ_BAD_MESSAGE 3u
#define PALVR_REJ_ADAPTER_MISMATCH 4u
#define PALVR_REJ_TEXTURE_INVALID 5u
#define PALVR_REJ_BUSY 6u
#define PALVR_REJ_VR_DISABLED 7u
#define PALVR_REJ_TIMEOUT 8u
#define PALVR_REJ_GENERATION 9u

/* 與 VRIPC_BYE_* 同值 */
#define PALVR_BYE_NORMAL 0u
#define PALVR_BYE_RECONFIG 1u
#define PALVR_BYE_SERVER_SHUTDOWN 2u
#define PALVR_BYE_DRIVER_CLEANUP 3u
#define PALVR_BYE_PROTOCOL_ERROR 4u
#define PALVR_BYE_DEVICE_LOST 5u

/* palvr_pose_slot_t.flags，server 寫 */
#define PALVR_POSE_F_VALID 0x01u
#define PALVR_POSE_F_STALE 0x02u
#define PALVR_POSE_F_VEL_VALID 0x04u
#define PALVR_POSE_F_FOV_VALID 0x08u
#define PALVR_POSE_F_PREDICTED 0x10u

/* 低 8 bit 與 VRIPC_FRM_*／VIPLE_VR_FF_* 同值。ECHO_MATCHED 只有 server 能設。
 * POSE_NONE 在低 8 bit 之外：0x10 已是 VIPLE_VR_FF_POS_RELATIVE，不能拿來當「沒有姿態」。
 * 這一幀還沒套過任何姿態（sample_id 必須是 0）。不是 POSE_FALLBACK——那個是有上一筆、但過期或對不上。
 * server 看到就清掉 render pose，不送去重投影。 */
#define PALVR_FRM_POSE_VALID 0x01u
#define PALVR_FRM_ECHO_MATCHED 0x02u
#define PALVR_FRM_POSE_FALLBACK 0x04u
#define PALVR_FRM_REPEATED 0x08u
#define PALVR_FRM_HUD 0x100u
#define PALVR_FRM_POSE_NONE 0x200u

#define PALVR_HUD_NONE 0u
#define PALVR_HUD_HEADLOCKED 1u

/* ── 管線訊息（message mode，hdr.size 等於該型別的 sizeof）────────────── */
typedef struct palvr_msg_hdr_t {
  uint32_t magic; /* PALVR_MAGIC_PIPE */
  uint16_t type; /* PALVR_MSG_* */
  uint16_t flags; /* 0 */
  uint32_t size; /* 含 header */
  uint32_t seq; /* 每個方向從 1 起 */
} palvr_msg_hdr_t;

typedef struct palvr_hello_t { /* palvr → server */
  palvr_msg_hdr_t hdr;
  uint32_t abi_version;
  uint32_t pid; /* 只供 log；身分以 GetNamedPipeClientProcessId 為準 */
  uint32_t version_packed;
  uint32_t eye_w;
  uint32_t eye_h;
  uint32_t dxgi_format; /* 必須是 87 */
  uint32_t adapter_luid_low;
  int32_t adapter_luid_high;
  uint32_t caps; /* 第一期 0；server 忽略不認得的 bit */
  uint32_t reserved0;
  uint64_t reserved[4];
} palvr_hello_t;

typedef struct palvr_welcome_t { /* server → palvr */
  palvr_msg_hdr_t hdr;
  uint32_t abi_version;
  uint32_t server_pid;
  uint64_t generation;
  int64_t tick_hz;
  uint32_t clock_id; /* PALVR_CLOCK_* */
  uint32_t section_size;
  uint64_t shm_handle; /* 接收方行程內，FILE_MAP_READ|FILE_MAP_WRITE */
  uint64_t evt_pose_handle; /* 自動重置；server 寫完一筆姿態後設置 */
  uint64_t evt_frame_handle; /* 自動重置；palvr 發布一筆畫面後設置 */
  uint64_t reserved[2];
} palvr_welcome_t;

typedef struct palvr_reject_t {
  palvr_msg_hdr_t hdr;
  uint32_t reason; /* PALVR_REJ_* */
  uint32_t detail;
} palvr_reject_t;

/* 欄位順序與 vripc_textures_t 相同，magic 用 palvr 的。 */
typedef struct palvr_textures_t {
  palvr_msg_hdr_t hdr;
  uint64_t generation;
  uint32_t adapter_luid_low;
  int32_t adapter_luid_high;
  uint32_t width; /* eye_w * 2 */
  uint32_t height; /* eye_h */
  uint32_t dxgi_format;
  uint32_t tex_count; /* PALVR_TEX_COUNT */
  uint64_t tex_handle[PALVR_TEX_COUNT];
  uint64_t shared_fence_handle; /* palvr GPU Signal、server CPU 觀察 */
  uint64_t consumed_fence_handle; /* server GPU Signal、palvr CPU 觀察 */
  uint64_t shared_fence_initial; /* 0；第一幀的 fence_value 必須大於它 */
} palvr_textures_t;

typedef struct palvr_ready_t { /* palvr → server：貼圖與 fence 已打開、尺寸格式相符 */
  palvr_msg_hdr_t hdr;
  uint64_t generation;
} palvr_ready_t;

typedef struct palvr_bye_t {
  palvr_msg_hdr_t hdr;
  uint32_t reason; /* PALVR_BYE_* */
  uint32_t detail;
} palvr_bye_t;

/* ── 共享記憶體 ───────────────────────────────────────────────────────── */
typedef struct palvr_pose_slot_t { /* 192 B，per-slot seqlock。寫入方：server */
  uint64_t seq; /* 0 */
  uint32_t abi_version; /* 8 */
  uint32_t sample_id; /* 12；0＝沒有樣本 */
  uint64_t seq_no; /* 16；從 1 起 */
  int64_t sample_ticks; /* 24 */
  int64_t predicted_display_ticks; /* 32 */
  float head_pos[3]; /* 40：公尺 */
  float head_rot[4]; /* 52：x,y,z,w */
  float lin_vel[3]; /* 68 */
  float ang_vel[3]; /* 80 */
  float fov_tan[2][4]; /* 92：[eye][left,right,up,down]，左與下為負 */
  float ipd_m; /* 124 */
  float eye_to_head_x[2]; /* 128 */
  uint32_t flags; /* 136：PALVR_POSE_F_* */
  uint32_t space_epoch; /* 140 */
  uint32_t layout_epoch; /* 144 */
  uint32_t reserved_u32; /* 148：§PALVR-EYE-AUTO／§PALVR-VIEW-TOGGLE，編法見 palvr_pack_reserved；0＝沒有 */
  uint64_t reserved1[5]; /* 152 */
} palvr_pose_slot_t;

/* palvr_pose_slot_t.reserved_u32（version.dll 原樣轉進 PalVRPoseV1.reserved）：
 *   bit31＝1（這個編法）；bit24..27＝視角切換計數（兩手握把長按一次加一，取 4 位元）；
 *   bit12..23＝client 要求的每眼算圖寬／2；bit0..11＝高／2（0＝沒有）。舊的讀取方忽略它。 */
static inline uint32_t palvr_pack_reserved(uint32_t eye_w, uint32_t eye_h, uint32_t view_toggle) {
  uint32_t w2 = eye_w / 2u, h2 = eye_h / 2u;
  if (w2 > 0xFFFu || h2 > 0xFFFu) {
    w2 = 0;
    h2 = 0;
  }
  return 0x80000000u | ((view_toggle & 0xFu) << 24) | (w2 << 12) | h2;
}

typedef struct palvr_frame_desc_t { /* 192 B，per-slot seqlock。寫入方：palvr，單一執行緒 */
  uint64_t seq; /* 0 */
  uint64_t frame_seq; /* 8：從 1 起；slot = frame_seq % PALVR_FRAME_SLOTS */
  uint64_t generation; /* 16 */
  uint64_t fence_value; /* 24：嚴格遞增，第一幀 > 0 */
  uint32_t tex_idx; /* 32：< PALVR_TEX_COUNT */
  uint32_t flags; /* 36：PALVR_FRM_*，不含 ECHO_MATCHED、不含 HUD */
  uint32_t sample_id; /* 40：畫這一幀時套用的那一筆 */
  uint32_t space_epoch; /* 44 */
  float render_pos[3]; /* 48 */
  float render_rot[4]; /* 60 */
  float fov_tan[2][4]; /* 76 */
  float ipd_m; /* 108 */
  uint32_t eye_w; /* 112 */
  uint32_t eye_h; /* 116 */
  int64_t pose_applied_ticks; /* 120 */
  int64_t present_ticks; /* 128 */
  int64_t gpu_done_ticks; /* 136：0＝server 視同無效 */
  uint64_t engine_frame_seq; /* 144：不知道就 0 */
  uint32_t hud_flags; /* 152：第一期 0 */
  uint32_t hud_tex_idx; /* 156：第一期 0 */
  float hud_width_m; /* 160：第一期 0 */
  float hud_distance_m; /* 164：第一期 0 */
  uint64_t reserved[3]; /* 168 */
} palvr_frame_desc_t;

typedef struct palvr_server_block_t { /* 寫入方 server，64 B */
  uint32_t magic;
  uint32_t abi_version;
  uint32_t shm_size;
  uint32_t struct_size;
  uint64_t generation;
  int64_t tick_hz;
  uint32_t clock_id;
  uint32_t server_pid;
  uint64_t heartbeat_ticks; /* 每 100 ms，release */
  uint32_t eye_w;
  uint32_t eye_h;
  uint32_t tex_count;
  uint32_t format;
} palvr_server_block_t;

typedef struct palvr_writer_block_t { /* 寫入方 palvr，64 B，只供診斷 */
  uint64_t heartbeat_ticks;
  uint64_t frames_published;
  uint64_t frames_dropped_noslot;
  uint32_t writer_pid;
  uint32_t last_applied_sample_id;
  int64_t last_present_ticks;
  uint64_t reserved[3];
} palvr_writer_block_t;

typedef struct palvr_pose_ring_t {
  uint64_t write_index; /* 已完成的筆數。0＝還沒有 */
  uint8_t pad[56];
  palvr_pose_slot_t slot[PALVR_POSE_SLOTS];
} palvr_pose_ring_t;

typedef struct palvr_frame_ring_t {
  uint64_t write_index; /* 最新完成的 frame_seq */
  uint8_t pad[56];
  palvr_frame_desc_t slot[PALVR_FRAME_SLOTS];
} palvr_frame_ring_t;

typedef struct palvr_consume_block_t { /* 寫入方 server，64 B，只供診斷 */
  uint64_t last_consumed_fence;
  uint64_t last_consumed_frame_seq;
  uint64_t frames_copied;
  uint64_t frames_skipped_latest;
  uint64_t frames_fence_timeout;
  uint64_t frames_invalid;
  uint64_t reserved[2];
} palvr_consume_block_t;

typedef struct palvr_shm_t {
  palvr_server_block_t server; /* 0 */
  palvr_writer_block_t writer; /* 64 */
  palvr_pose_ring_t poses; /* 128 */
  palvr_frame_ring_t frames; /* 1728 */
  palvr_consume_block_t consume; /* 3328 */
} palvr_shm_t;

PALVR_STATIC_ASSERT(sizeof(palvr_msg_hdr_t) == 16, "msg hdr");
PALVR_STATIC_ASSERT(sizeof(palvr_hello_t) == 88, "hello");
PALVR_STATIC_ASSERT(sizeof(palvr_welcome_t) == 88, "welcome");
PALVR_STATIC_ASSERT(sizeof(palvr_reject_t) == 24, "reject");
PALVR_STATIC_ASSERT(sizeof(palvr_textures_t) == 96, "textures");
PALVR_STATIC_ASSERT(offsetof(palvr_textures_t, tex_handle) == 48, "textures.tex");
PALVR_STATIC_ASSERT(sizeof(palvr_ready_t) == 24, "ready");
PALVR_STATIC_ASSERT(sizeof(palvr_bye_t) == 24, "bye");
PALVR_STATIC_ASSERT(sizeof(palvr_hello_t) <= PALVR_PIPE_MAX_MSG, "hello fits");
PALVR_STATIC_ASSERT(sizeof(palvr_welcome_t) <= PALVR_PIPE_MAX_MSG, "welcome fits");
PALVR_STATIC_ASSERT(sizeof(palvr_textures_t) <= PALVR_PIPE_MAX_MSG, "textures fits");

PALVR_STATIC_ASSERT(sizeof(palvr_pose_slot_t) == 192, "pose slot");
PALVR_STATIC_ASSERT(offsetof(palvr_pose_slot_t, head_pos) == 40, "pose.head_pos");
PALVR_STATIC_ASSERT(offsetof(palvr_pose_slot_t, fov_tan) == 92, "pose.fov");
PALVR_STATIC_ASSERT(offsetof(palvr_pose_slot_t, eye_to_head_x) == 128, "pose.eye");
PALVR_STATIC_ASSERT(offsetof(palvr_pose_slot_t, reserved1) == 152, "pose.reserved1");

PALVR_STATIC_ASSERT(sizeof(palvr_frame_desc_t) == 192, "frame desc");
PALVR_STATIC_ASSERT(offsetof(palvr_frame_desc_t, render_pos) == 48, "frame.render_pos");
PALVR_STATIC_ASSERT(offsetof(palvr_frame_desc_t, present_ticks) == 128, "frame.present");
PALVR_STATIC_ASSERT(offsetof(palvr_frame_desc_t, engine_frame_seq) == 144, "frame.engine");
PALVR_STATIC_ASSERT(offsetof(palvr_frame_desc_t, reserved) == 168, "frame.reserved");

PALVR_STATIC_ASSERT(sizeof(palvr_server_block_t) == 64, "server block");
PALVR_STATIC_ASSERT(sizeof(palvr_writer_block_t) == 64, "writer block");
PALVR_STATIC_ASSERT(sizeof(palvr_pose_ring_t) == 1600, "pose ring");
PALVR_STATIC_ASSERT(sizeof(palvr_frame_ring_t) == 1600, "frame ring");
PALVR_STATIC_ASSERT(sizeof(palvr_consume_block_t) == 64, "consume block");
PALVR_STATIC_ASSERT(offsetof(palvr_shm_t, server) == 0, "shm.server");
PALVR_STATIC_ASSERT(offsetof(palvr_shm_t, writer) == 64, "shm.writer");
PALVR_STATIC_ASSERT(offsetof(palvr_shm_t, poses) == 128, "shm.poses");
PALVR_STATIC_ASSERT(offsetof(palvr_shm_t, frames) == 1728, "shm.frames");
PALVR_STATIC_ASSERT(offsetof(palvr_shm_t, consume) == 3328, "shm.consume");
PALVR_STATIC_ASSERT(sizeof(palvr_shm_t) == 3392, "shm");
PALVR_STATIC_ASSERT(sizeof(palvr_shm_t) <= PALVR_SHM_SECTION_SIZE, "shm fits section");

#ifdef __cplusplus
}
#endif

#endif
