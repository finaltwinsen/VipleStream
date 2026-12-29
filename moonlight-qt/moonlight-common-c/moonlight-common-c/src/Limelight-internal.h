#pragma once

#include "Platform.h"
#include "Limelight.h"
#include "PlatformSockets.h"
#include "PlatformThreads.h"
#include "PlatformCrypto.h"
#include "Video.h"
#include "Input.h"
#include "RtpAudioQueue.h"
#include "RtpVideoQueue.h"
#include "ByteBuffer.h"

#include <enet/enet.h>

// §REVIEW-1120：一般用途的記憶體屏障（不分 VIPLE_MPQUIC）。HOTSPOT_STATUS 的 seqlock、IDR 請求時刻等「一個執行緒寫、
// 另一個執行緒讀」的 volatile 欄位用：volatile 只擋編譯器重排，arm64（Frame、Android）的 CPU 還是會重排。
// 做法同下面的 QUIC_RING_*：Windows 用 MemoryBarrier()（Platform.h 已引入 Windows.h），其他平台（GCC／Clang／NDK）
// 用 __atomic_thread_fence。
#if defined(_WIN32)
#define VIPLE_ACQUIRE_FENCE() MemoryBarrier()
#define VIPLE_RELEASE_FENCE() MemoryBarrier()
#else
#define VIPLE_ACQUIRE_FENCE() __atomic_thread_fence(__ATOMIC_ACQUIRE)
#define VIPLE_RELEASE_FENCE() __atomic_thread_fence(__ATOMIC_RELEASE)
#endif

#ifdef VIPLE_MPQUIC
// §M01-A：QUIC 接收 ring（AudioStream.c 的 quicAudioRing、VideoStream.c 的
// quicVideoRing）共用的記憶體屏障。兩個 ring 都是 SPSC：生產端是 QuicIO
// 執行緒（recv callback），消費端是 AudioRecv／VideoRecv 執行緒。
// 舊版只把 head/tail 宣告成 volatile，volatile 不保證 slot 的 data/len 與
// head/tail 之間的可見順序：
//   - 硬體：ARM64（弱記憶體序）上消費端可能先看到前進後的 head，卻讀到
//     slot 上一輪殘留的 len／data（2026-09-23 Pixel 5 音訊 blockSize 348
//     SIGABRT 的根因）；x86/x64 是 TSO，硬體不做這種重排。
//   - 編譯器：len[]、data[] 是一般存取，gcc/clang 在 x64 上也可以把 len
//     的 store 移到 volatile head 的 store 之後。
// 屏障同時擋住這兩種重排。用法（兩個 ring 一致）：
//   生產端：讀 tail 判斷滿不滿 → ACQUIRE → 寫 slot（data、len）→ RELEASE → 寫 head
//   消費端：讀 head 判斷空不空 → ACQUIRE → 讀 slot（len、data）→ RELEASE → 寫 tail
// Windows 的 MemoryBarrier()（Platform.h 已引入 Windows.h）在 x64 是
// lock-prefixed 指令、ARM64 是 dmb ish；其他平台用 GCC/Clang 內建的
// __atomic_thread_fence（ARM64 編成 dmb ishld／dmb ish，x86 只是編譯器屏障）。
#if defined(_WIN32)
#define QUIC_RING_ACQUIRE_FENCE() MemoryBarrier()
#define QUIC_RING_RELEASE_FENCE() MemoryBarrier()
#else
#define QUIC_RING_ACQUIRE_FENCE() __atomic_thread_fence(__ATOMIC_ACQUIRE)
#define QUIC_RING_RELEASE_FENCE() __atomic_thread_fence(__ATOMIC_RELEASE)
#endif
#endif

// Common globals
extern char* RemoteAddrString;
extern struct sockaddr_storage RemoteAddr;
extern struct sockaddr_storage LocalAddr;
extern SOCKADDR_LEN AddrLen;
extern int AppVersionQuad[4];
extern STREAM_CONFIGURATION StreamConfig;
extern CONNECTION_LISTENER_CALLBACKS ListenerCallbacks;
extern DECODER_RENDERER_CALLBACKS VideoCallbacks;
extern AUDIO_RENDERER_CALLBACKS AudioCallbacks;
extern int NegotiatedVideoFormat;
extern volatile bool ConnectionInterrupted;
extern bool HighQualitySurroundSupported;
extern bool HighQualitySurroundEnabled;
extern OPUS_MULTISTREAM_CONFIGURATION NormalQualityOpusConfig;
extern OPUS_MULTISTREAM_CONFIGURATION HighQualityOpusConfig;
extern int AudioPacketDuration;
extern bool AudioEncryptionEnabled;
extern bool ReferenceFrameInvalidationSupported;
// VipleStream 2.0 §VR：本次連線生效的 VIPLE_VR_SF_*（LiStartConnection 由
// StreamConfig.vrFlags 設定；大端平台一律 0）
extern int VrFlags;

extern uint16_t RtspPortNumber;
extern uint16_t ControlPortNumber;
extern uint16_t AudioPortNumber;
extern uint16_t VideoPortNumber;
extern uint16_t OverrideVideoPort;
extern uint16_t OverrideAudioPort;
extern uint16_t OverrideControlPort;

extern SS_PING AudioPingPayload;
extern SS_PING VideoPingPayload;
extern uint32_t ControlConnectData;

extern uint32_t SunshineFeatureFlags;

// Encryption flags shared by Sunshine and Moonlight in RTSP
#define SS_ENC_CONTROL_V2 0x01
#define SS_ENC_VIDEO 0x02
#define SS_ENC_AUDIO 0x04

extern uint32_t EncryptionFeaturesSupported;
extern uint32_t EncryptionFeaturesRequested;
extern uint32_t EncryptionFeaturesEnabled;

// §ML-PAIR：主機在 DESCRIBE 宣告多連線可以中途換位址（同 id 重綁）。沒宣告就只用原本的配法
extern bool HostMultilinkRebind;

// ENet channel ID values
#define CTRL_CHANNEL_GENERIC      0x00
#define CTRL_CHANNEL_URGENT       0x01 // IDR, LTR ACK and RFI
#define CTRL_CHANNEL_KEYBOARD     0x02
#define CTRL_CHANNEL_MOUSE        0x03
#define CTRL_CHANNEL_PEN          0x04
#define CTRL_CHANNEL_TOUCH        0x05
#define CTRL_CHANNEL_UTF8         0x06 // 不再使用（§REVIEW-1223 U1：文字改走 CTRL_CHANNEL_KEYBOARD）；號碼保留
#define CTRL_CHANNEL_GAMEPAD_BASE 0x10 // 0x10 to 0x1F by controller index
#define CTRL_CHANNEL_SENSOR_BASE  0x20 // 0x20 to 0x2F by controller index
#define CTRL_CHANNEL_COUNT        0x30

#ifndef UINT24_MAX
#define UINT24_MAX 0xFFFFFF
#endif

#define U16(x) ((unsigned short) ((x) & UINT16_MAX))
#define U24(x) ((unsigned int) ((x) & UINT24_MAX))
#define U32(x) ((unsigned int) ((x) & UINT32_MAX))

#define isBefore16(x, y) (U16((x) - (y)) > (UINT16_MAX/2))
#define isBefore24(x, y) (U24((x) - (y)) > (UINT24_MAX/2))
#define isBefore32(x, y) (U32((x) - (y)) > (UINT32_MAX/2))

#define APP_VERSION_AT_LEAST(a, b, c)                                                       \
    ((AppVersionQuad[0] > (a)) ||                                                           \
     (AppVersionQuad[0] == (a) && AppVersionQuad[1] > (b)) ||                               \
     (AppVersionQuad[0] == (a) && AppVersionQuad[1] == (b) && AppVersionQuad[2] >= (c)))

#define IS_SUNSHINE() (AppVersionQuad[3] < 0)

// Client feature flags for x-ml-general.featureFlags SDP attribute
#define ML_FF_FEC_STATUS 0x01 // Client sends SS_FRAME_FEC_STATUS for frame losses
#define ML_FF_SESSION_ID_V1 0x02 // Client supports X-SS-Ping-Payload and X-SS-Connect-Data

#define UDP_RECV_POLL_TIMEOUT_MS 100

// At this value or above, we will request high quality audio unless CAPABILITY_SLOW_OPUS_DECODER
// is set on the audio renderer.
#define HIGH_AUDIO_BITRATE_THRESHOLD 15000

// Below this value, we will request 20 ms audio frames to reduce bandwidth if the audio
// renderer sets CAPABILITY_SUPPORTS_ARBITRARY_AUDIO_DURATION.
#define LOW_AUDIO_BITRATE_TRESHOLD 5000

// Internal macro for checking the magic byte of the audio configuration value
#define MAGIC_BYTE_FROM_AUDIO_CONFIG(x) ((x) & 0xFF)

// §CTRL-BYE：client 主動結束串流時隨 ENet disconnect 帶給主機的識別值（"VPLQ"）；
// 須與 Sunshine/src/bcast_guard.h 的 k_enet_bye_user 一致。舊主機會忽略。
#define VIPLE_ENET_BYE_USER 0x56504C51u

// §CTRL-BYE：ENet 控制連線不可用時，改走 QUIC 控制備援或 VR／平面多連線送出的正常離開訊息型別；
// payload 為 little-endian 的 uint32_t VIPLE_ENET_BYE_USER。須與 Sunshine/src/bcast_guard.h 一致。
#define VIPLE_CTRL_BYE_PTYPE 0x5513

int serviceEnetHost(ENetHost* client, ENetEvent* event, enet_uint32 timeoutMs);
int gracefullyDisconnectEnetPeer(ENetHost* host, ENetPeer* peer, enet_uint32 lingerTimeoutMs, enet_uint32 disconnectData);
int extractVersionQuadFromString(const char* string, int* quad);
bool isReferenceFrameInvalidationSupportedByDecoder(void);
bool isReferenceFrameInvalidationEnabled(void);
void* extendBuffer(void* ptr, size_t newSize);

void fixupMissingCallbacks(PDECODER_RENDERER_CALLBACKS* drCallbacks, PAUDIO_RENDERER_CALLBACKS* arCallbacks,
    PCONNECTION_LISTENER_CALLBACKS* clCallbacks);
void setRecorderCallbacks(PDECODER_RENDERER_CALLBACKS drCallbacks, PAUDIO_RENDERER_CALLBACKS arCallbacks);

char* getSdpPayloadForStreamConfig(int rtspClientVersion, int* length);

int initializeControlStream(void);
void vrApiSetReady(bool ready);  // §VR-API-GATE
int startControlStream(void);
int stopControlStream(enet_uint32 disconnectData);
void sendControlByeFallback(enet_uint32 disconnectData);
void destroyControlStream(void);
void connectionDetectedFrameLoss(uint32_t startFrame, uint32_t endFrame);
void connectionReceivedCompleteFrame(uint32_t frameIndex, bool frameIsLTR);
void connectionSawFrame(uint32_t frameIndex);
void connectionSendFrameFecStatus(PSS_FRAME_FEC_STATUS fecStatus);
// §VR（ControlStream.c）：depacketizer 每組好一幀就通知一次，驅動恢復狀態機
// （REFRESH_DONE 結束 degraded、IDR 清除 degraded、LOSS 逾時重送）。
// 呼叫端是 VideoRecv 執行緒。
void vrRecoveryOnFrame(uint32_t frameIndex, uint8_t vrFrameFlags, bool isIdr);
// §VR-LINK-CTRL（ControlStream.c）：連線層送來的 0x5508 TLV（已解密、已去重）。目前只有 REFRESH_START 會被處理，
// 直接交給恢復狀態機。呼叫端是 VideoRecv 執行緒。
void vrLinkS2C(const uint8_t* tlv, int length);
int sendInputPacketOnControlStream(unsigned char* data, int length, uint8_t channelId, uint32_t flags, bool moreData);
void flushInputOnControlStream(void);
bool isControlDataInTransit(void);
#ifdef VIPLE_MPQUIC
bool isEnetConnected(void);
// §M01-C：ENet 控制平面的 QUIC fallback 是否可用（failover 進行中 或 QUIC
// 傳輸活著）；InputStream 用它決定送失敗時要不要壓制 connectionTerminated。
bool isQuicControlFallbackAvailable(void);
// §REVIEW-1204 U089#1：上面那個條件，或 VR／平面多連線還有連線活著。控制連線重連期間送輸入失敗時，
// 這個成立就等重連，不結束整場。
bool isControlGraceAvailable(void);
#endif

int performRtspHandshake(PSERVER_INFORMATION serverInfo);

void initializeVideoDepacketizer(int pktSize);
void destroyVideoDepacketizer(void);
void queueRtpPacket(PRTPV_QUEUE_ENTRY queueEntry);
void stopVideoDepacketizer(void);
void requestDecoderRefresh(void);
void notifyFrameLost(unsigned int frameNumber, bool speculative);
bool lossRecoversWithoutIdr(void);
// §FRZ-WATCHDOG: VideoStream 斷糧 watchdog 用（皆 VideoRecv 執行緒）
uint64_t videoDepacketizerLastFrameTimeUs(void);
void videoDepacketizerRequestResync(void);
// §VR-AV1-LOSS：lossHold 的場次（VIPLE_VR_SF_LOSS_HOLD）從下一個幀邊界起停送到 IDR；其他場次不做事
void videoDepacketizerHoldForIdr(void);
// §PERF-1113 A32（RtpVideoQueue.c）：VideoDepacketizer 的「Network dropped」行和 RtpVideoQueue 的 Unrecoverable 行共用
// 同一組限流與 10 秒彙總（[VIPLE-VIDEO] loss 10s）。frames＝這一次跳過幾幀；nowUs＝這一幀第一個封包到達的時刻。
// 回傳 true＝這一行可以印。原型只放這裡：原本兩個 .c 各寫一份，改簽章時編譯器抓不到兩邊不一致
bool RtpvLossLogDropped(uint32_t frames, uint64_t nowUs);
// §IDR-RETRY（ControlStream.c）：最近一次 LiRequestIdrFrame() 的時刻（PltGetMillis 截成 32 位元）。
// 這一場還沒要過就回 false。無鎖，任何執行緒可呼叫
bool idrRequestLastTimeMs(uint32_t* lastMs);
// §IDR-RETRY-RTT-FB／§REVIEW-1120（VideoDepacketizer.c）：2D 復原（IDR 重試、連續丟幀上限、§FRZ-WD-RTT watchdog）用的 RTT。
// 依序 ENet → 多連線控制 PONG → QUIC active 路徑最小 smoothed rtt → 這一場最後一個有效值；回傳來源標籤（"enet"、
// "link"、"quic"、"cached"），都拿不到回 NULL。只在 VideoRecv 執行緒呼叫。
const char* vipleRecoveryRtt(uint64_t nowMs, uint32_t* rttMs);

void initializeVideoStream(void);
void videoNoteRequestedFps(int fps);
void destroyVideoStream(void);
void notifyKeyFrameReceived(void);
int startVideoStream(void* rendererContext, int drFlags);
void stopVideoStream(void);

// §AUDIO-FEC-DELAY：host 在 ANNOUNCE 200 OK 帶 X-Viple-Audio-Fec-Delay: 1 才代表這場真的延後送同位包
// （RtpAudioQueue.c 實作；狀態放檔內 static，初始化時重設）。沒宣告時 client 照舊不等。
void RtpaSetAudioFecDelayNegotiated(bool negotiated);
// §Q-DUP：另一條路的那一份通常晚多少。缺包時多等這麼久（上限 100 ms）；0＝原本的規則
void RtpaSetPathLagUs(uint32_t lagUs);

int initializeAudioStream(void);
uint32_t getAudioPacketsReceived(void);  // §AUDIO-HB-UDP：這一場收到的音訊封包數（含 FEC）
int notifyAudioPortNegotiationComplete(void);
void destroyAudioStream(void);
int startAudioStream(void* audioContext, int arFlags);
void stopAudioStream(void);

int initializeInputStream(void);
void destroyInputStream(void);
int startInputStream(void);
int stopInputStream(void);
int inputResendHeld(void);  // §INPUT-RESEND-HELD
