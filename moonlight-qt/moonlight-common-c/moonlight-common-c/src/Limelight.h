//
// This header exposes the public streaming API for client usage
//

#pragma once

#include <stdint.h>
#include <stdbool.h>

// VipleStream 2.0：VR 協定定義（ptype、0x81 header、tracking 結構、TLV）
#include "VipleVr.h"
#include "ClientCursor.h"  // §CLIENT-CURSOR

#ifdef __cplusplus
extern "C" {
#endif

// Enable this definition during debugging to enable assertions
//#define LC_DEBUG

// Values for the 'streamingRemotely' field below
#define STREAM_CFG_LOCAL   0
#define STREAM_CFG_REMOTE  1
#define STREAM_CFG_AUTO    2

// Values for the 'colorSpace' field below.
// Rec. 2020 is not supported with H.264 video streams on GFE hosts.
#define COLORSPACE_REC_601  0
#define COLORSPACE_REC_709  1
#define COLORSPACE_REC_2020 2

// Values for the 'colorRange' field below
#define COLOR_RANGE_LIMITED  0
#define COLOR_RANGE_FULL     1

// Values for 'encryptionFlags' field below
#define ENCFLG_NONE  0x00000000
#define ENCFLG_AUDIO 0x00000001
#define ENCFLG_VIDEO 0x00000002
#define ENCFLG_ALL   0xFFFFFFFF

// This function returns a string that you SHOULD append to the /launch and /resume
// query parameter string. This is used to enable certain extended functionality
// with Sunshine hosts. The returned string is owned by moonlight-common-c and
// should not be freed by the caller.
const char* LiGetLaunchUrlQueryParameters(void);

typedef struct _STREAM_CONFIGURATION {
    // Dimensions in pixels of the desired video stream
    int width;
    int height;

    // FPS of the desired video stream
    int fps;

    // Bitrate of the desired video stream (audio adds another ~1 Mbps). This
    // includes error correction data, so the actual encoder bitrate will be
    // about 20% lower when using the standard 20% FEC configuration.
    int bitrate;

    // Max video packet size in bytes (use 1024 if unsure). If STREAM_CFG_AUTO
    // determines the stream is remote (see below), it will cap this value at
    // 1024 to avoid MTU-related issues like packet loss and fragmentation.
    int packetSize;

    // Determines whether to enable remote (over the Internet)
    // streaming optimizations. If unsure, set to STREAM_CFG_AUTO.
    // STREAM_CFG_AUTO uses a heuristic (whether the target address is
    // in the RFC 1918 address blocks) to decide whether the stream
    // is remote or not.
    int streamingRemotely;

    // Specifies the channel configuration of the audio stream.
    // See AUDIO_CONFIGURATION constants and MAKE_AUDIO_CONFIGURATION() below.
    int audioConfiguration;

    // Specifies the mask of supported video formats.
    // See VIDEO_FORMAT constants below.
    int supportedVideoFormats;

    // If specified, the client's display refresh rate x 100. For example,
    // 59.94 Hz would be specified as 5994. This is used by recent versions
    // of GFE for enhanced frame pacing.
    int clientRefreshRateX100;

    // If specified, sets the encoder colorspace to the provided COLORSPACE_*
    // option (listed above). If not set, the encoder will default to Rec 601.
    int colorSpace;

    // If specified, sets the encoder color range to the provided COLOR_RANGE_*
    // option (listed above). If not set, the encoder will default to Limited.
    int colorRange;

    // Specifies the data streams where encryption may be enabled if supported
    // by the host PC. Ideally, you would pass ENCFLG_ALL to encrypt everything
    // that we support encrypting. However, lower performance hardware may not
    // be able to support encrypting heavy stuff like video or audio data, so
    // that encryption may be disabled here. Remote input encryption is always
    // enabled.
    int encryptionFlags;

    // AES encryption data for the remote input stream. This must be
    // the same as what was passed as rikey and rikeyid
    // in /launch and /resume requests.
    char remoteInputAesKey[16];
    char remoteInputAesIv[16];

    // VipleStream §ABR: enable server-side adaptive bitrate (AIMD).
    // 1 = enabled (default), 0 = fixed bitrate.
    int autoAdjustBitrate;

    // VipleStream §RELAY-WS-RATE：>0＝client 到中繼這一段走 WebSocket。bitrate 這時只是起跑值，這個才是使用者要的碼率（kbps），
    // host 照實測從起跑值往上調、最多到這裡。舊 host 不認得這個屬性，整場停在 bitrate。0＝不送。
    int tunnelMaxBitrateKbps;

    // VipleStream 2.0 §VR：VIPLE_VR_SF_* 旗標。只有 client 在 /launch 帶了
    // vr=1、而且 server 回應了 <VipleStreamVRSession> 時才可以設（不變式 1）；
    // 0 代表一般 session，common-c 的行為與桌面完全相同。
    int vrFlags;

    // VipleStream 2.0 §VR-REPAIR-RTT（docs/vr_protocol.md §4.10）：補包的時間預算跟著量到的往返時間走。以下四個只在
    // VR session、vrFlags 帶 VIPLE_VR_SF_REPAIR_RTT、而且 server 也同意時有作用；0＝預設。
    int vrRepairHoldMs;   // 等待上限（後面的幀最多被壓住多久），毫秒：0＝自動（跟著往返時間走，最多 33），否則 8～100
    int vrRepairAbSec;    // 開發用：同一場每這麼多秒（20～600）在原本的規則與新規則之間切換，從原本的規則開始；0＝不切換
    int vrRepairIdle;     // 開發用：「多久沒有新封包才回報」的做法，VRRR_IDLE_*（VrRepairRtt.h）；0＝自動
    // §FLAT-ML（2026-11-18）：平面（2D）場次用多連線。只有 client 在 /launch 帶了 flatMl=1、而且 server 回了
    // <VipleStreamFlatMl>1 時才可以設；和 vrFlags 無關（VR 場次留 0）
    int flatMultilink;

    // §VIEW-PHASE：host 在 /launch、/resume 回應帶 <VipleStreamViewPhase>1 而且這一場會回報
    // pacer 等待時才設為 1（LiSendViewPhaseReport 據此送 0x5515）。0（預設，舊 host 或沒協商成）
    // ＝不送任何回報，行為與以前相同。
    int viewPhase;

    // §CLIENT-CURSOR：host 在 /launch、/resume 回應帶 <VipleStreamClientCursor>1 而且這一場會用
    // 本機指標顯示游標時才設為 1（LiSendClientCursorDraw 據此送 0x5517、0x5516 才會轉給下面的
    // clientCursor 回呼）。0（預設，舊 host 或沒協商成）＝不送不收，行為與以前相同。
    int clientCursor;

    int vrRepairNoAhead;  // 開發用：非 0＝後面整幀沒到的幀不一起回報（只給對照用）

#ifdef VIPLE_MPQUIC
    // VipleStream: MP-QUIC multipath transport.
    // Set useQuicTransport = 1 to use QUIC datagrams instead of raw UDP
    // for video/audio, and a QUIC stream for control.
    int useQuicTransport;
    int quicPort;
    int quicScheduler;
    // §Q-DUP：host 在 /launch、/resume 回應帶 <VipleStreamQuicDup>1 而且使用者選了
    // 「每條路同時送」時才設為 1（影像、聲音在每條可用路徑各送一份、先到先用）。
    // 0（預設）＝照舊一次一條、備援切換，行為不變。
    int quicDup;
    // §Q-DUP-INPUT：host 另回 <VipleStreamQuicDupInput>1（host 已用加密 seq 去重）時才設為 1：
    // 輸入類訊息除了 ENet，也用 QUIC datagram 在每條可用路徑各送一份（同一份已加密 bytes）。
    // 0（預設，舊 host 或舊協商）＝輸入照舊只走 ENet（或既有 fallback），行為不變。
    int quicDupInput;
    // §Q-PUNCH：host 在 /launch、/resume 回應帶 <VipleStreamQuicPunch>1 而且這場會走 MPQUIC 時才設為 1：
    // 某張網卡所有位址都建不成路徑、但主連線還通時，經主連線交換兩邊對外位址並打洞。
    // 0（預設，舊 host 或舊協商）＝加開的路只試固定位址，行為不變；不要求 quicDup。
    int quicPunch;
    // §CELL-CAP：計量（行動）路徑每場收＋送的位元組上限。0（預設）＝不限。
    // 只有 Android 從設定傳進來；桌面端介面不標 metered，這個值不會被用到。
    uint64_t quicMeteredCapBytes;
    int quicCongestion; // QUIC_CC_NEWRENO=0, QUIC_CC_BBR=1, QUIC_CC_CUBIC=2

    // Alt peer addresses for multipath — server 的所有可用 IP。
    // §MP-ADV: 由 Qt 層優先從伺服器廣告的 NetworkInterface 填入，
    // 再 fallback 到 NvComputer 的 localAddress / remoteAddress 等。
    // 從 4 擴大到 8，因為伺服器可能有多張介面（LAN×2 + WiFi + Tailscale + WireGuard 等）。
    #define QUIC_MAX_ALT_PEERS 8
    #define QUIC_ALT_PEER_LEN  64
    char quicAltPeers[QUIC_MAX_ALT_PEERS][QUIC_ALT_PEER_LEN];
    int quicAltPeerCount;

    // §REVIEW-1213 H4：host 在已配對的 /launch、/resume 回應裡給的 QUIC 憑證指紋（<VipleStreamQuicCertSha256>，
    // 葉憑證 DER 的 SHA-256，64 個十六進位字元，NUL 結尾）。空字串＝host 沒給（舊 host），不驗證、照舊連；
    // 有給就一定要對上，對不上 LiStartConnection 失敗（ML_ERROR_QUIC_CERT_MISMATCH），不退回 UDP。
    // 格式不對（長度不是 64、含非十六進位字元）一律當成對不上。
    char quicPeerCertSha256[65];
#endif
} STREAM_CONFIGURATION, *PSTREAM_CONFIGURATION;

// Use this function to zero the stream configuration when allocated on the stack or heap
void LiInitializeStreamConfiguration(PSTREAM_CONFIGURATION streamConfig);

// These identify codec configuration data in the buffer lists
// of frames identified as IDR frames for H.264 and HEVC formats.
// For other codecs, all data is marked as BUFFER_TYPE_PICDATA.
#define BUFFER_TYPE_PICDATA  0x00
#define BUFFER_TYPE_SPS      0x01
#define BUFFER_TYPE_PPS      0x02
#define BUFFER_TYPE_VPS      0x03

typedef struct _LENTRY {
    // Pointer to the next entry or NULL if this is the last entry
    struct _LENTRY* next;

    // Pointer to data (never NULL)
    char* data;

    // Size of data in bytes (never <= 0)
    int length;

    // Buffer type (listed above, only set for H.264 and HEVC formats)
    int bufferType;
} LENTRY, *PLENTRY;

// This is a standard frame which references the IDR frame and
// previous P-frames.
#define FRAME_TYPE_PFRAME 0x00

// This is a key frame.
//
// For H.264 and HEVC, this means the frame contains SPS, PPS, and VPS (HEVC only) NALUs
// as the first buffers in the list. The I-frame data follows immediately
// after the codec configuration NALUs.
//
// For other codecs, any configuration data is not split into separate buffers.
#define FRAME_TYPE_IDR    0x01

// A decode unit describes a buffer chain of video data from multiple packets
typedef struct _DECODE_UNIT {
    // Frame number
    int frameNumber;

    // Frame type
    int frameType;

    // Optional host processing latency of the frame, in 1/10 ms units.
    // Zero when the host doesn't provide the latency data
    // or frame processing latency is not applicable to the current frame
    // (happens when the frame is repeated).
    uint16_t frameHostProcessingLatency;

    // Receive time of first buffer in microseconds.
    uint64_t receiveTimeUs;

    // Time the frame was fully assembled and queued for the video decoder to process.
    // This is also approximately the same time as the final packet was received, so
    // enqueueTimeUs - receiveTimeUs is the time taken to receive the frame. At the
    // time the decode unit is passed to submitDecodeUnit(), the total queue delay
    // can be calculated. This value is in microseconds.
    uint64_t enqueueTimeUs;

    // Presentation time in microseconds with the epoch at the first captured frame.
    // This can be used to aid frame pacing or to drop old frames that were queued too
    // long prior to display.
    uint64_t presentationTimeUs;

    // Original RTP timestamp in 90kHz units. Useful when using APIs that deal with integer
    // time such as Apple's CMTime. To exactly recover the RTP timestamp, use something like
    // CMTimeMake((int64_t)du->rtpTimestamp, 90000);
    uint32_t rtpTimestamp;

    // Length of the entire buffer chain in bytes
    int fullLength;

    // Head of the buffer chain (never NULL)
    PLENTRY bufferList;

    // Determines if this frame is SDR or HDR
    //
    // Note: This is not currently parsed from the actual bitstream, so if your
    // client has access to a bitstream parser, prefer that over this field.
    bool hdrActive;

    // Provides the colorspace of this frame (see COLORSPACE_* defines above)
    //
    // Note: This is not currently parsed from the actual bitstream, so if your
    // client has access to a bitstream parser, prefer that over this field.
    uint8_t colorspace;

    // VipleStream §PYROWAVE: Per-frame decode unit flags (e.g. DU_FLAG_PARTIAL_FRAME)
    uint8_t flags;

    // VipleStream 2.0 §VR：這一幀 0x81 VR header 的內容。一般 session 的
    // vrMeta.present 永遠是 0。decoder 可能丟幀，所以 client 不能用 FIFO
    // 對應 DU 與解出來的幀，要以 frameNumber 為 key 查表（docs/vr_architecture.md §2.3）。
    VIPLE_VR_FRAME_META vrMeta;
} DECODE_UNIT, *PDECODE_UNIT;

#define DU_FLAG_PARTIAL_FRAME 0x01

// Specifies that the audio stream should be encoded in stereo (default)
#define AUDIO_CONFIGURATION_STEREO MAKE_AUDIO_CONFIGURATION(2, 0x3)

// Specifies that the audio stream should be in 5.1 surround sound if the PC is able
#define AUDIO_CONFIGURATION_51_SURROUND MAKE_AUDIO_CONFIGURATION(6, 0x3F)

// Specifies that the audio stream should be in 7.1 surround sound if the PC is able
#define AUDIO_CONFIGURATION_71_SURROUND MAKE_AUDIO_CONFIGURATION(8, 0x63F)

// Specifies an audio configuration by channel count and channel mask
// See https://docs.microsoft.com/en-us/windows-hardware/drivers/audio/channel-mask for channelMask values
// NOTE: Not all combinations are supported by GFE and/or this library.
// §REVIEW-1118：channelMask、channelCount 是有號 int。遮罩 bit 15 為 1 時 << 16 會移進符號位（未定義行為）。
// 先轉 uint32_t 再移，立體聲／5.1／7.1 常數的位元與原本相同。channelCount 補括號，避免傳入加法式時先加再移。
#define MAKE_AUDIO_CONFIGURATION(channelCount, channelMask) \
    ((int)(((uint32_t)(channelMask) << 16) | ((uint32_t)(channelCount) << 8) | 0xCAu))

// Helper macros for retreiving channel count and channel mask from the audio configuration
#define CHANNEL_COUNT_FROM_AUDIO_CONFIGURATION(x) (((x) >> 8) & 0xFF)
#define CHANNEL_MASK_FROM_AUDIO_CONFIGURATION(x) (((x) >> 16) & 0xFFFF)

// Helper macro to retreive the surroundAudioInfo parameter value that must be passed in
// the /launch and /resume HTTPS requests when starting the session.
// §REVIEW-1118：取出的遮罩最大 0xFFFF，再 << 16 會碰到符號位。轉 uint32_t 後位元與兩補數實作相同，而且有定義。
#define SURROUNDAUDIOINFO_FROM_AUDIO_CONFIGURATION(x) \
    ((int)(((uint32_t)CHANNEL_MASK_FROM_AUDIO_CONFIGURATION(x) << 16) | (uint32_t)CHANNEL_COUNT_FROM_AUDIO_CONFIGURATION(x)))

// The maximum number of channels supported
#define AUDIO_CONFIGURATION_MAX_CHANNEL_COUNT 8

// Passed in StreamConfiguration.supportedVideoFormats to specify supported codecs
// and to DecoderRendererSetup() to specify selected codec.
#define VIDEO_FORMAT_H264            0x0001 // H.264 High Profile
#define VIDEO_FORMAT_H264_HIGH8_444  0x0004 // H.264 High 4:4:4 8-bit Profile
#define VIDEO_FORMAT_H265            0x0100 // HEVC Main Profile
#define VIDEO_FORMAT_H265_MAIN10     0x0200 // HEVC Main10 Profile
#define VIDEO_FORMAT_H265_REXT8_444  0x0400 // HEVC RExt 4:4:4 8-bit Profile
#define VIDEO_FORMAT_H265_REXT10_444 0x0800 // HEVC RExt 4:4:4 10-bit Profile
#define VIDEO_FORMAT_AV1_MAIN8       0x1000 // AV1 Main 8-bit profile
#define VIDEO_FORMAT_AV1_MAIN10      0x2000 // AV1 Main 10-bit profile
#define VIDEO_FORMAT_AV1_HIGH8_444   0x4000 // AV1 High 4:4:4 8-bit profile
#define VIDEO_FORMAT_AV1_HIGH10_444  0x8000 // AV1 High 4:4:4 10-bit profile
#define VIDEO_FORMAT_PYROWAVE_MAIN8  0x00100000 // PyroWave 4:2:0 8-bit profile
#define VIDEO_FORMAT_PYROWAVE_MAIN10 0x00200000 // PyroWave 4:2:0 10-bit profile
#define VIDEO_FORMAT_PYROWAVE_444_8  0x00400000 // PyroWave 4:4:4 8-bit profile
#define VIDEO_FORMAT_PYROWAVE_444_10 0x00800000 // PyroWave 4:4:4 10-bit profile

// Masks for clients to use to match video codecs without profile-specific details.
#define VIDEO_FORMAT_MASK_H264   0x000F
#define VIDEO_FORMAT_MASK_H265   0x0F00
#define VIDEO_FORMAT_MASK_AV1    0xF000
#define VIDEO_FORMAT_MASK_PYROWAVE 0x00F00000
#define VIDEO_FORMAT_MASK_10BIT  0x00A0AA00
#define VIDEO_FORMAT_MASK_YUV444 0x00C0CC04

// If set in the renderer capabilities field, this flag will cause audio/video data to
// be submitted directly from the receive thread. This should only be specified if the
// renderer is non-blocking. This flag is valid on both audio and video renderers.
#define CAPABILITY_DIRECT_SUBMIT 0x1

// If set in the video renderer capabilities field, this flag specifies that the renderer
// supports reference frame invalidation for AVC/H.264 streams. This flag is only valid on video renderers.
// If using this feature, the bitstream may not be patched (changing num_ref_frames or max_dec_frame_buffering)
// to avoid video corruption on packet loss.
#define CAPABILITY_REFERENCE_FRAME_INVALIDATION_AVC 0x2

// If set in the video renderer capabilities field, this flag specifies that the renderer
// supports reference frame invalidation for HEVC/H.265 streams. This flag is only valid on video renderers.
#define CAPABILITY_REFERENCE_FRAME_INVALIDATION_HEVC 0x4

// If set in the audio renderer capabilities field, this flag will cause the RTSP negotiation
// to never request the "high quality" audio preset. If unset, high quality audio will be
// used with video streams above 15 Mbps.
#define CAPABILITY_SLOW_OPUS_DECODER 0x8

// If set in the audio renderer capabilities field, this indicates that audio packets
// may contain more or less than 5 ms of audio. This requires that audio renderers read the
// samplesPerFrame field in OPUS_MULTISTREAM_CONFIGURATION to calculate the correct decoded
// buffer size rather than just assuming it will always be 240.
#define CAPABILITY_SUPPORTS_ARBITRARY_AUDIO_DURATION 0x10

// This flag opts the renderer into a pull-based model rather than the default push-based
// callback model. The renderer must invoke the new functions (LiWaitForNextVideoFrame(),
// LiCompleteVideoFrame(), and similar) to receive A/V data. Setting this capability while
// also providing a sample callback is not allowed.
#define CAPABILITY_PULL_RENDERER 0x20

// If set in the video renderer capabilities field, this flag specifies that the renderer
// supports reference frame invalidation for AV1 streams. This flag is only valid on video renderers.
#define CAPABILITY_REFERENCE_FRAME_INVALIDATION_AV1 0x40

// If set in the video renderer capabilities field, this macro specifies that the renderer
// supports slicing to increase decoding performance. The parameter specifies the desired
// number of slices per frame. This capability is only valid on video renderers.
// §REVIEW-1118：unsigned char 在 << 之前會提升成有號 int，x >= 128 時左移 24 位會進入符號位。先轉 uint32_t。實際切片數小於 128，位元不變。
#define CAPABILITY_SLICES_PER_FRAME(x) ((int)((uint32_t)(unsigned char)(x) << 24))

// This callback is invoked to provide details about the video stream and allow configuration of the decoder.
// Returns 0 on success, non-zero on failure.
typedef int(*DecoderRendererSetup)(int videoFormat, int width, int height, int redrawRate, void* context, int drFlags);

// This callback notifies the decoder that the stream is starting. No frames can be submitted before this callback returns.
typedef void(*DecoderRendererStart)(void);

// This callback notifies the decoder that the stream is stopping. Frames may still be submitted but they may be safely discarded.
typedef void(*DecoderRendererStop)(void);

// This callback performs the teardown of the video decoder. No more frames will be submitted when this callback is invoked.
typedef void(*DecoderRendererCleanup)(void);


// This callback provides Annex B formatted elementary stream data to the
// decoder. If the decoder is unable to process the submitted data for some reason,
// it must return DR_NEED_IDR to generate a keyframe.
#define DR_OK 0
#define DR_NEED_IDR -1
typedef int(*DecoderRendererSubmitDecodeUnit)(PDECODE_UNIT decodeUnit);

typedef struct _DECODER_RENDERER_CALLBACKS {
    DecoderRendererSetup setup;
    DecoderRendererStart start;
    DecoderRendererStop stop;
    DecoderRendererCleanup cleanup;
    DecoderRendererSubmitDecodeUnit submitDecodeUnit;
    int capabilities;
} DECODER_RENDERER_CALLBACKS, *PDECODER_RENDERER_CALLBACKS;

// Use this function to zero the video callbacks when allocated on the stack or heap
void LiInitializeVideoCallbacks(PDECODER_RENDERER_CALLBACKS drCallbacks);

// This structure provides the Opus multistream decoder parameters required to successfully
// decode the audio stream being sent from the computer. See opus_multistream_decoder_init docs
// for details about these fields.
//
// The supplied mapping array is indexed according to the following output channel order:
// 0 - Front Left
// 1 - Front Right
// 2 - Center
// 3 - LFE
// 4 - Back Left
// 5 - Back Right
// 6 - Side Left
// 7 - Side Right
//
// If the mapping order does not match the channel order of the audio renderer, you may swap
// the values in the mismatched indices until the mapping array matches the desired channel order.
typedef struct _OPUS_MULTISTREAM_CONFIGURATION {
    int sampleRate;
    int channelCount;
    int streams;
    int coupledStreams;
    int samplesPerFrame;
    unsigned char mapping[AUDIO_CONFIGURATION_MAX_CHANNEL_COUNT];
} OPUS_MULTISTREAM_CONFIGURATION, *POPUS_MULTISTREAM_CONFIGURATION;

// This callback initializes the audio renderer. The audio configuration parameter
// provides the negotiated audio configuration. This may differ from the one
// specified in the stream configuration. Returns 0 on success, non-zero on failure.
typedef int(*AudioRendererInit)(int audioConfiguration, const POPUS_MULTISTREAM_CONFIGURATION opusConfig, void* context, int arFlags);

// This callback notifies the decoder that the stream is starting. No audio can be submitted before this callback returns.
typedef void(*AudioRendererStart)(void);

// This callback notifies the decoder that the stream is stopping. Audio samples may still be submitted but they may be safely discarded.
typedef void(*AudioRendererStop)(void);

// This callback performs the final teardown of the audio decoder. No additional audio will be submitted when this callback is invoked.
typedef void(*AudioRendererCleanup)(void);

// This callback provides Opus audio data to be decoded and played. sampleLength is in bytes.
typedef void(*AudioRendererDecodeAndPlaySample)(char* sampleData, int sampleLength);

typedef struct _AUDIO_RENDERER_CALLBACKS {
    AudioRendererInit init;
    AudioRendererStart start;
    AudioRendererStop stop;
    AudioRendererCleanup cleanup;
    AudioRendererDecodeAndPlaySample decodeAndPlaySample;
    int capabilities;
} AUDIO_RENDERER_CALLBACKS, *PAUDIO_RENDERER_CALLBACKS;

// Use this function to zero the audio callbacks when allocated on the stack or heap
void LiInitializeAudioCallbacks(PAUDIO_RENDERER_CALLBACKS arCallbacks);

// Subject to change in future releases
// Use LiGetStageName() for stable stage names
#define STAGE_NONE 0
#define STAGE_PLATFORM_INIT 1
#define STAGE_NAME_RESOLUTION 2
#define STAGE_AUDIO_STREAM_INIT 3
#define STAGE_RTSP_HANDSHAKE 4
#define STAGE_CONTROL_STREAM_INIT 5
#define STAGE_VIDEO_STREAM_INIT 6
#define STAGE_INPUT_STREAM_INIT 7
#define STAGE_CONTROL_STREAM_START 8
#define STAGE_VIDEO_STREAM_START 9
#define STAGE_AUDIO_STREAM_START 10
#define STAGE_INPUT_STREAM_START 11
#define STAGE_MAX 12

// This callback is invoked to indicate that a stage of initialization is about to begin
typedef void(*ConnListenerStageStarting)(int stage);

// This callback is invoked to indicate that a stage of initialization has completed
typedef void(*ConnListenerStageComplete)(int stage);

// This callback is invoked to indicate that a stage of initialization has failed.
// ConnListenerConnectionTerminated() will not be invoked because the connection was
// not yet fully established. LiInterruptConnection() and LiStopConnection() may
// result in this callback being invoked, but it is not guaranteed.
typedef void(*ConnListenerStageFailed)(int stage, int errorCode);

// This callback is invoked after the connection is successfully established
typedef void(*ConnListenerConnectionStarted)(void);

// This callback is invoked when a connection is terminated after establishment.
// The errorCode will be 0 if the termination was reported to be intentional
// from the server (for example, the user closed the game). If errorCode is
// non-zero, it means the termination was probably unexpected (loss of network,
// crash, or similar conditions). This will not be invoked as a result of a call
// to LiStopConnection() or LiInterruptConnection().
typedef void(*ConnListenerConnectionTerminated)(int errorCode);

// This error code is passed to ConnListenerConnectionTerminated() when the stream
// is being gracefully terminated by the host. It usually means the app on the host
// PC has exited.
#define ML_ERROR_GRACEFUL_TERMINATION 0

// This error is passed to ConnListenerConnectionTerminated() if no video data
// was ever received for this connection after waiting several seconds. It likely
// indicates a problem with traffic on UDP 47998 due to missing or incorrect
// firewall or port forwarding rules.
#define ML_ERROR_NO_VIDEO_TRAFFIC -100

// This error is passed to ConnListenerConnectionTerminated() if a fully formed
// frame could not be received after waiting several seconds. It likely indicates
// an extremely unstable connection or a bitrate that is far too high.
#define ML_ERROR_NO_VIDEO_FRAME -101

// This error is passed to ConnListenerConnectionTerminated() if the stream ends
// very soon after starting due to a graceful termination from the host. Usually
// this seems to happen if DRM protected content is on-screen (pre-GFE 3.22), or
// another issue that prevents the encoder from being able to capture video successfully.
#define ML_ERROR_UNEXPECTED_EARLY_TERMINATION -102

// This error is passed to ConnListenerConnectionTerminated() if the stream ends
// due to a protected content error from the host. This value is supported on GFE 3.22+.
#define ML_ERROR_PROTECTED_CONTENT -103

// This error is passed to ConnListenerConnectionTerminated() if the stream ends
// due a frame conversion error. This is most commonly due to an incompatible
// desktop resolution and streaming resolution with HDR enabled. This value is
// supported on GFE 3.22+.
#define ML_ERROR_FRAME_CONVERSION -104

// VipleStream §REVIEW-1213 H4：host 給了 QUIC 憑證指紋，但 QUIC 握手收到的憑證對不上（或沒有比對到）。
// 可能有人在路徑上冒充 host，所以不退回 UDP，LiStartConnection 直接失敗。
#define ML_ERROR_QUIC_CERT_MISMATCH -105

// ENet 控制連線非預期斷線（unexpected disconnect / service timeout）。
// 值固定 -1：歷史上以魔術數字 -1 傳給 connectionTerminated()，client 端
// （session.cpp）依同名常數對應顯示訊息，不可改值。
// 已知重疊：AudioStream.c / VideoStream.c / ControlStream.c 的 malloc 失敗
// 路徑也傳 -1（OOM 實務上幾乎不發生）；若照 dialog 文字追事故，記得先排
// 除這幾個 site。
#define ML_ERROR_CONTROL_STREAM_DISCONNECT (-1)

// This callback is invoked to log debug message
typedef void(*ConnListenerLogMessage)(const char* format, ...);

// This callback is invoked to rumble a gamepad. The rumble effect values
// set in this callback are expected to persist until a future call sets a
// different haptic effect or turns off the motors by passing 0 for both
// motors. It is possible to receive rumble events for gamepads that aren't
// physically present, so your callback should handle this possibility.
typedef void(*ConnListenerRumble)(unsigned short controllerNumber, unsigned short lowFreqMotor, unsigned short highFreqMotor);

// This callback is used to notify the client of a connection status change.
// Consider displaying an overlay for the user to notify them why their stream
// is not performing as expected.
#define CONN_STATUS_OKAY    0
#define CONN_STATUS_POOR    1
typedef void(*ConnListenerConnectionStatusUpdate)(int connectionStatus);

// This callback is invoked to notify the client of a change in HDR mode on
// the host. The client will probably want to update the local display mode
// to match the state of HDR on the host. This callback may be invoked even
// if the stream is not using an HDR-capable codec.
typedef void(*ConnListenerSetHdrMode)(bool hdrEnabled);

// This callback is invoked to rumble a gamepad's triggers. For more details,
// see the comment above on ConnListenerRumble().
typedef void(*ConnListenerRumbleTriggers)(uint16_t controllerNumber, uint16_t leftTriggerMotor, uint16_t rightTriggerMotor);

// This callback is invoked to notify the client that the host would like motion
// sensor reports for the specified gamepad (see LiSendControllerMotionEvent())
// at the specified reporting rate (or as close as possible).
//
// If reportRateHz is 0, the host is asking for motion event reporting to stop.
typedef void(*ConnListenerSetMotionEventState)(uint16_t controllerNumber, uint8_t motionType, uint16_t reportRateHz);

// This callback is invoked to notify the client of a change in the dualsense
// adaptive trigger configuration.
#define DS_EFFECT_PAYLOAD_SIZE 10
#define DS_EFFECT_RIGHT_TRIGGER 0x04
#define DS_EFFECT_LEFT_TRIGGER 0x08
typedef void(*ConnListenerSetAdaptiveTriggers)(uint16_t controllerNumber, uint8_t eventFlags, uint8_t typeLeft, uint8_t typeRight, uint8_t *left, uint8_t *right);

// This callback is invoked to set a controller's RGB LED (if present).
typedef void(*ConnListenerSetControllerLED)(uint16_t controllerNumber, uint8_t r, uint8_t g, uint8_t b);

// §SC-HID Phase 2C: invoked when the host relays a Steam feature op to the real SC
// (transparent proxy). op: 1=GET (SDL_hid_get_feature_report on the real SC),
// 2=SET (SDL_hid_send_feature_report(query) to the real SC, then read back).
// reportId: HID report id; seq: round-trip cookie; query/queryLen: bytes Steam sent.
// The client forwards the real SC's response via LiSendScHidFeatureReport(seq, ...).
typedef void(*ConnListenerScHidFeatureRequest)(uint8_t reportId, uint8_t op, uint8_t seq,
                                               const uint8_t* query, uint8_t queryLen);

// VipleStream 2.0 §VR：server 送來的 0x5508 VR_S2C（TLV 串，長度 1–251 B）。
// 只在 VR session 呼叫，執行緒是 common-c 的 async callback 執行緒；buffer 在
// 回呼返回後失效，要保留就自己複製。REFRESH_START 已由 common-c 先行處理
// （恢復狀態機），這裡仍會收到，供 client 統計。
typedef void(*ConnListenerVrMessage)(const uint8_t* tlv, int length);

// §CELL-CAP：短暫提示訊息（Android 對應 NvConnectionListener.displayTransientMessage 的 Toast；
// Qt 端沒接的話由 FakeCallbacks 的空函式吃掉）。只能加在 struct 尾端（Qt 以位置初始化）。
typedef void(*ConnListenerDisplayTransientMessage)(const char* message);

// §CLIENT-CURSOR：host 送來的游標狀態（0x5516 種類 1）或形狀的一段（種類 2），已解析好。
// state 與 chunk 只會有一個非 NULL；chunk->data 只在回呼期間有效（指向接收封包），
// 要留就自己複製。在控制接收執行緒上呼叫，回呼必須很快（只複製、推事件即可），
// 不可直接碰 SDL／Qt。沒協商到（StreamConfig.clientCursor＝0）或回呼沒設時不呼叫。
typedef void(*ConnListenerClientCursor)(const VipleCcState* state, const VipleCcShapeChunk* chunk);

typedef struct _CONNECTION_LISTENER_CALLBACKS {
    ConnListenerStageStarting stageStarting;
    ConnListenerStageComplete stageComplete;
    ConnListenerStageFailed stageFailed;
    ConnListenerConnectionStarted connectionStarted;
    ConnListenerConnectionTerminated connectionTerminated;
    ConnListenerLogMessage logMessage;
    ConnListenerRumble rumble;
    ConnListenerConnectionStatusUpdate connectionStatusUpdate;
    ConnListenerSetHdrMode setHdrMode;
    ConnListenerRumbleTriggers rumbleTriggers;
    ConnListenerSetMotionEventState setMotionEventState;
    ConnListenerSetControllerLED setControllerLED;
    ConnListenerSetAdaptiveTriggers setAdaptiveTriggers;
    ConnListenerScHidFeatureRequest scHidFeatureRequest;  // §SC-HID feature tunnel
    ConnListenerVrMessage vrMessage;  // §VR：只能加在尾端（Qt 以位置初始化這個 struct）
    ConnListenerDisplayTransientMessage displayTransientMessage;  // §CELL-CAP：尾端新欄位（同上）
    ConnListenerClientCursor clientCursor;  // §CLIENT-CURSOR：尾端新欄位（同上，只能加在尾端）
} CONNECTION_LISTENER_CALLBACKS, *PCONNECTION_LISTENER_CALLBACKS;

// Use this function to zero the connection callbacks when allocated on the stack or heap
void LiInitializeConnectionCallbacks(PCONNECTION_LISTENER_CALLBACKS clCallbacks);

// ServerCodecModeSupport values
#define SCM_H264            0x00000001
#define SCM_HEVC            0x00000100
#define SCM_HEVC_MAIN10     0x00000200
#define SCM_AV1_MAIN8       0x00010000 // Sunshine extension
#define SCM_AV1_MAIN10      0x00020000 // Sunshine extension
#define SCM_H264_HIGH8_444  0x00040000 // Sunshine extension
#define SCM_HEVC_REXT8_444  0x00080000 // Sunshine extension
#define SCM_HEVC_REXT10_444 0x00100000 // Sunshine extension
#define SCM_AV1_HIGH8_444   0x00200000 // Sunshine extension
#define SCM_AV1_HIGH10_444  0x00400000 // Sunshine extension
#define SCM_PYROWAVE_MAIN8  0x01000000 // VipleStream PyroWave 4:2:0 8-bit
#define SCM_PYROWAVE_MAIN10 0x02000000 // VipleStream PyroWave 4:2:0 10-bit
#define SCM_PYROWAVE_444_8  0x04000000 // VipleStream PyroWave 4:4:4 8-bit
#define SCM_PYROWAVE_444_10 0x08000000 // VipleStream PyroWave 4:4:4 10-bit

// SCM masks to identify various codec capabilities
#define SCM_MASK_H264   (SCM_H264 | SCM_H264_HIGH8_444)
#define SCM_MASK_HEVC   (SCM_HEVC | SCM_HEVC_MAIN10 | SCM_HEVC_REXT8_444 | SCM_HEVC_REXT10_444)
#define SCM_MASK_AV1    (SCM_AV1_MAIN8 | SCM_AV1_MAIN10 | SCM_AV1_HIGH8_444 | SCM_AV1_HIGH10_444)
#define SCM_MASK_PYROWAVE (SCM_PYROWAVE_MAIN8 | SCM_PYROWAVE_MAIN10 | SCM_PYROWAVE_444_8 | SCM_PYROWAVE_444_10)
#define SCM_MASK_10BIT  (SCM_HEVC_MAIN10 | SCM_HEVC_REXT10_444 | SCM_AV1_MAIN10 | SCM_AV1_HIGH10_444 | SCM_PYROWAVE_MAIN10 | SCM_PYROWAVE_444_10)
#define SCM_MASK_YUV444 (SCM_H264_HIGH8_444 | SCM_HEVC_REXT8_444 | SCM_HEVC_REXT10_444 | SCM_AV1_HIGH8_444 | SCM_AV1_HIGH10_444 | SCM_PYROWAVE_444_8 | SCM_PYROWAVE_444_10)

typedef struct _SERVER_INFORMATION {
    // Server host name or IP address in text form
    const char* address;

    // Text inside 'appversion' tag in /serverinfo
    const char* serverInfoAppVersion;

    // Text inside 'GfeVersion' tag in /serverinfo (if present)
    const char* serverInfoGfeVersion;

    // Text inside 'sessionUrl0' tag in /resume and /launch (if present)
    const char* rtspSessionUrl;

    // Specifies the 'ServerCodecModeSupport' from the /serverinfo response.
    int serverCodecModeSupport;
} SERVER_INFORMATION, *PSERVER_INFORMATION;

// Use this function to zero the server information when allocated on the stack or heap
void LiInitializeServerInformation(PSERVER_INFORMATION serverInfo);

// This function begins streaming.
//
// Callbacks are all optional. Pass NULL for individual callbacks within each struct or pass NULL for the entire struct
// to use the defaults for all callbacks.
//
// This function is not thread-safe.
//
int LiStartConnection(PSERVER_INFORMATION serverInfo, PSTREAM_CONFIGURATION streamConfig, PCONNECTION_LISTENER_CALLBACKS clCallbacks,
    PDECODER_RENDERER_CALLBACKS drCallbacks, PAUDIO_RENDERER_CALLBACKS arCallbacks, void* renderContext, int drFlags,
    void* audioContext, int arFlags);

// This function stops streaming. This function is not thread-safe.
void LiStopConnection(void);

// VipleStream: override the UDP port values that would normally be parsed
// from the RTSP SETUP Transport headers. When non-zero, these replace
// VideoPortNumber / AudioPortNumber / ControlPortNumber after RTSP
// parsing. Zero means "use the parsed value". Used by the Qt client when
// it proxies the streaming UDP through a loopback tunnel bound on
// OS-assigned ephemeral ports. Must be called before LiStartConnection.
void LiOverrideUdpPorts(uint16_t videoPort, uint16_t audioPort, uint16_t controlPort);

// This function interrupts a pending LiStartConnection() call. This interruption happens asynchronously
// so it is not safe to start another connection before the first LiStartConnection() call returns.
void LiInterruptConnection(void);

// Use to get a user-visible string to display initialization progress
// from the integer passed to the ConnListenerStageXXX callbacks
const char* LiGetStageName(int stage);

// This function returns an estimate of the current RTT to the host PC obtained via ENet
// protocol statistics. This function will fail if the current GFE version does not use
// ENet for the control stream (very old versions), or if the ENet peer is not connected.
// This function may only be called between LiStartConnection() and LiStopConnection().
bool LiGetEstimatedRttInfo(uint32_t* estimatedRtt, uint32_t* estimatedRttVariance);

// This function queues a relative mouse move event to be sent to the remote server.
int LiSendMouseMoveEvent(short deltaX, short deltaY);

// This function queues a mouse position update event to be sent to the remote server.
// This functionality is only reliably supported on GFE 3.20 or later. Earlier versions
// may not position the mouse correctly.
//
// Absolute mouse motion doesn't work in many games, so this mode should not be the default
// for mice when streaming. It may be desirable as the default touchscreen behavior when
// LiSendTouchEvent() is not supported and the touchscreen is not the primary input method.
// In the latter case, a touchscreen-as-trackpad mode using LiSendMouseMoveEvent() is likely
// to be better for gaming use cases.
//
// The x and y values are transformed to host coordinates as if they are from a plane which
// is referenceWidth by referenceHeight in size. This allows you to provide coordinates that
// are relative to an arbitrary plane, such as a window, screen, or scaled video view.
//
// For example, if you wanted to directly pass window coordinates as x and y, you would set
// referenceWidth and referenceHeight to your window width and height.
int LiSendMousePositionEvent(short x, short y, short referenceWidth, short referenceHeight);

// This function queues a mouse position update event to be sent to the remote server, so
// all of the limitations of LiSendMousePositionEvent() mentioned above apply here too!
//
// This function behaves like a combination of LiSendMouseMoveEvent() and LiSendMousePositionEvent()
// in that it sends a relative motion event, however it sends this data as an absolute position
// based on the computed position of a virtual client cursor which is "moved" any time that
// LiSendMousePositionEvent() or LiSendMouseMoveAsMousePositionEvent() is called. As a result
// of this internal virtual cursor state, callers must ensure LiSendMousePositionEvent() and
// LiSendMouseMoveAsMousePositionEvent() are not called concurrently!
//
// The big advantage of this function is that it allows callers to avoid mouse acceleration that
// would otherwise affect motion when using LiSendMouseMoveEvent(). The downside is that it has the
// same game compatibility issues as LiSendMousePositionEvent().
//
// This function can be useful when mouse capture is the only feasible way to receive mouse input,
// like on Android or iOS, and the OS cannot provide raw unaccelerated mouse motion when capturing.
// Using this function avoids double-acceleration in cases when the client motion is also accelerated.
int LiSendMouseMoveAsMousePositionEvent(short deltaX, short deltaY, short referenceWidth, short referenceHeight);

// Error return value to indicate that the requested functionality is not supported by the host
#define LI_ERR_UNSUPPORTED -5501

// This function allows multi-touch input to be sent directly to Sunshine hosts. The x and y values
// are normalized device coordinates stretching top-left corner (0.0, 0.0) to bottom-right corner
// (1.0, 1.0) of the video area.
//
// Pointer ID is an opaque ID that must uniquely identify each active touch on screen. It must
// remain constant through any down/up/move/cancel events involved in a single touch interaction.
//
// Rotation is in degrees from vertical in Y dimension (parallel to screen, 0..360). If rotation is
// unknown, pass LI_ROT_UNKNOWN.
//
// Pressure is a 0.0 to 1.0 range value from min to max pressure. Sending a down/move event with
// a pressure of 0.0 indicates the actual pressure is unknown.
//
// For hover events, the pressure value is treated as a 1.0 to 0.0 range of distance from the touch
// surface where 1.0 is the farthest measurable distance and 0.0 is actually touching the display
// (which is invalid for a hover event). Reporting distance 0.0 for a hover event indicates the
// actual distance is unknown.
//
// Contact area is modelled as an ellipse with major and minor axis values in normalized device
// coordinates. If contact area is unknown, report 0.0 for both contact area axis parameters.
// For circular contact areas or if a minor axis value is not available, pass the same value
// for major and minor axes. For APIs or devices, that don't report contact area as an ellipse,
// approximations can be used such as: https://docs.kernel.org/input/multi-touch-protocol.html#event-computation
//
// For hover events, the "contact area" is the size of the hovering finger/tool. If unavailable,
// pass 0.0 for both contact area parameters.
//
// Touches can be cancelled using LI_TOUCH_EVENT_CANCEL or LI_TOUCH_EVENT_CANCEL_ALL. When using
// LI_TOUCH_EVENT_CANCEL, only the pointerId parameter is valid. All other parameters are ignored.
// To cancel all active touches (on focus loss, for example), use LI_TOUCH_EVENT_CANCEL_ALL.
//
// If unsupported by the host, this will return LI_ERR_UNSUPPORTED and the caller should consider
// falling back to other functions to send this input (such as LiSendMousePositionEvent()).
//
// To determine if LiSendTouchEvent() is supported without calling it, call LiGetHostFeatureFlags()
// and check for the LI_FF_PEN_TOUCH_EVENTS flag.
#define LI_TOUCH_EVENT_HOVER       0x00
#define LI_TOUCH_EVENT_DOWN        0x01
#define LI_TOUCH_EVENT_UP          0x02
#define LI_TOUCH_EVENT_MOVE        0x03
#define LI_TOUCH_EVENT_CANCEL      0x04
#define LI_TOUCH_EVENT_BUTTON_ONLY 0x05
#define LI_TOUCH_EVENT_HOVER_LEAVE 0x06
#define LI_TOUCH_EVENT_CANCEL_ALL  0x07
#define LI_ROT_UNKNOWN 0xFFFF
int LiSendTouchEvent(uint8_t eventType, uint32_t pointerId, float x, float y, float pressureOrDistance,
                     float contactAreaMajor, float contactAreaMinor, uint16_t rotation);

// This function is similar to LiSendTouchEvent() but allows additional parameters relevant for pen
// input, including tilt and buttons. Tilt is in degrees from vertical in Z dimension (perpendicular
// to screen, 0..90). See LiSendTouchEvent() for detailed documentation on other parameters.
//
// x, y, pressure, rotation, contact area, and tilt are ignored for LI_TOUCH_EVENT_BUTTON_ONLY events.
// If one of those changes, send LI_TOUCH_EVENT_MOVE or LI_TOUCH_EVENT_HOVER instead.
//
// To determine if LiSendPenEvent() is supported without calling it, call LiGetHostFeatureFlags()
// and check for the LI_FF_PEN_TOUCH_EVENTS flag.
#define LI_TOOL_TYPE_UNKNOWN 0x00
#define LI_TOOL_TYPE_PEN     0x01
#define LI_TOOL_TYPE_ERASER  0x02
#define LI_PEN_BUTTON_PRIMARY   0x01
#define LI_PEN_BUTTON_SECONDARY 0x02
#define LI_PEN_BUTTON_TERTIARY  0x04
#define LI_TILT_UNKNOWN 0xFF
int LiSendPenEvent(uint8_t eventType, uint8_t toolType, uint8_t penButtons,
                   float x, float y, float pressureOrDistance,
                   float contactAreaMajor, float contactAreaMinor,
                   uint16_t rotation, uint8_t tilt);

// This function queues a mouse button event to be sent to the remote server.
#define BUTTON_ACTION_PRESS 0x07
#define BUTTON_ACTION_RELEASE 0x08
#define BUTTON_LEFT 0x01
#define BUTTON_MIDDLE 0x02
#define BUTTON_RIGHT 0x03
#define BUTTON_X1 0x04
#define BUTTON_X2 0x05
int LiSendMouseButtonEvent(char action, int button);

// This function queues a keyboard event to be sent to the remote server.
// Key codes are Win32 Virtual Key (VK) codes and interpreted as keys on
// a US English layout.
#define KEY_ACTION_DOWN 0x03
#define KEY_ACTION_UP 0x04
#define MODIFIER_SHIFT 0x01
#define MODIFIER_CTRL 0x02
#define MODIFIER_ALT 0x04
#define MODIFIER_META 0x08
int LiSendKeyboardEvent(short keyCode, char keyAction, char modifiers);

// Similar to LiSendKeyboardEvent() but allows the client to inform the host that
// the keycode was not mapped to a standard US English scancode and should be
// interpreted as-is. This is a Sunshine protocol extension.
#define SS_KBE_FLAG_NON_NORMALIZED 0x01
// §KBD-IME-STATE：頭盔螢幕鍵盤的「中/英」。Windows host 依輸入法狀態切換；不認得的舊 host 忽略這個位元，照舊注入按鍵。
// 只佔 flags 的 bit7。char 可能是有號的，0x80 在線上仍是那個位元組，呼叫端不要另外遮掉。
#define VIPLE_KBE_FLAG_IME_TOGGLE 0x80
int LiSendKeyboardEvent2(short keyCode, char keyAction, char modifiers, char flags);

// This function queues an UTF-8 encoded text to be sent to the remote server.
int LiSendUtf8TextEvent(const char *text, unsigned int length);

// Button flags
#define A_FLAG     0x1000
#define B_FLAG     0x2000
#define X_FLAG     0x4000
#define Y_FLAG     0x8000
#define UP_FLAG    0x0001
#define DOWN_FLAG  0x0002
#define LEFT_FLAG  0x0004
#define RIGHT_FLAG 0x0008
#define LB_FLAG    0x0100
#define RB_FLAG    0x0200
#define PLAY_FLAG  0x0010
#define BACK_FLAG  0x0020
#define LS_CLK_FLAG  0x0040
#define RS_CLK_FLAG  0x0080
#define SPECIAL_FLAG 0x0400

// Extended buttons (Sunshine only)
#define PADDLE1_FLAG  0x010000
#define PADDLE2_FLAG  0x020000
#define PADDLE3_FLAG  0x040000
#define PADDLE4_FLAG  0x080000
#define TOUCHPAD_FLAG 0x100000 // Touchpad buttons on Sony controllers
#define MISC_FLAG     0x200000 // Share/Mic/Capture/Mute buttons on various controllers

// This function queues a controller event to be sent to the remote server. It will
// be seen by the computer as the first controller.
int LiSendControllerEvent(int buttonFlags, unsigned char leftTrigger, unsigned char rightTrigger,
    short leftStickX, short leftStickY, short rightStickX, short rightStickY);

// This function queues a controller event to be sent to the remote server. The controllerNumber
// parameter is a zero-based index of which controller this event corresponds to. The largest legal
// controller number is 3 for GFE hosts and 15 for Sunshine hosts. On generation 3 servers (GFE 2.1.x),
// these will be sent as controller 0 regardless of the controllerNumber parameter.
//
// The activeGamepadMask parameter is a bitfield with bits set for each controller present.
// On GFE, activeGamepadMask is limited to a maximum of 4 bits (0xF).
// On Sunshine, it is limited to 16 bits (0xFFFF).
//
// To indicate arrival of a gamepad, you may send an empty event with the controller number
// set to the new controller and the bit of the new controller set in the active gamepad mask.
// However, you should prefer LiSendControllerArrivalEvent() instead of this function for
// that purpose, because it allows the host to make a better choice of emulated controller.
//
// To indicate removal of a gamepad, send an empty event with the controller number set to the
// removed controller and the bit of the removed controller cleared in the active gamepad mask.
int LiSendMultiControllerEvent(short controllerNumber, short activeGamepadMask,
    int buttonFlags, unsigned char leftTrigger, unsigned char rightTrigger,
    short leftStickX, short leftStickY, short rightStickX, short rightStickY);

// This function provides a method of informing the host of the available buttons and capabilities
// on a new controller. This is the recommended approach for indicating the arrival of a new controller.
//
// This can allow the host to make better decisions about what type of controller to emulate and what
// capabilities to advertise to the OS on the virtual controller.
//
// If controller arrival events are unsupported by the host, this will fall back to indicating
// arrival via LiSendMultiControllerEvent().
#define LI_CTYPE_UNKNOWN  0x00
#define LI_CTYPE_XBOX     0x01
#define LI_CTYPE_PS       0x02
#define LI_CTYPE_NINTENDO 0x03
#define LI_CTYPE_STEAM    0x04
#define LI_CCAP_ANALOG_TRIGGERS 0x01 // Reports values between 0x00 and 0xFF for trigger axes
#define LI_CCAP_RUMBLE          0x02 // Can rumble in response to ConnListenerRumble() callback
#define LI_CCAP_TRIGGER_RUMBLE  0x04 // Can rumble triggers in response to ConnListenerRumbleTriggers() callback
#define LI_CCAP_TOUCHPAD        0x08 // Reports touchpad events via LiSendControllerTouchEvent()
#define LI_CCAP_ACCEL           0x10 // Can report accelerometer events via LiSendControllerMotionEvent()
#define LI_CCAP_GYRO            0x20 // Can report gyroscope events via LiSendControllerMotionEvent()
#define LI_CCAP_BATTERY_STATE   0x40 // Reports battery state via LiSendControllerBatteryEvent()
#define LI_CCAP_RGB_LED         0x80 // Can set RGB LED state via ConnListenerSetControllerLED()
int LiSendControllerArrivalEvent(uint8_t controllerNumber, uint16_t activeGamepadMask, uint8_t type,
                                 uint32_t supportedButtonFlags, uint16_t capabilities);

// This function is similar to LiSendTouchEvent(), but the touch events are associated with a
// touchpad device present on a game controller instead of a touchscreen.
//
// If unsupported by the host, this will return LI_ERR_UNSUPPORTED and the caller should consider
// using this touch input to simulate trackpad input.
//
// To determine if LiSendControllerTouchEvent() is supported without calling it, call LiGetHostFeatureFlags()
// and check for the LI_FF_CONTROLLER_TOUCH_EVENTS flag.
int LiSendControllerTouchEvent(uint8_t controllerNumber, uint8_t eventType, uint32_t pointerId, float x, float y, float pressure);

// This function allows clients to send controller-associated motion events to a supported host.
//
// For power and performance reasons, motion sensors should not be enabled unless the host has
// explicitly asked for motion event reports via ConnListenerSetMotionEventState().
//
// LI_MOTION_TYPE_ACCEL should report data in m/s^2 (inclusive of gravitational acceleration).
// LI_MOTION_TYPE_GYRO should report data in deg/s.
//
// The x/y/z axis assignments follow SDL's convention documented here:
// https://github.com/libsdl-org/SDL/blob/96720f335002bef62115e39327940df454d78f6c/include/SDL3/SDL_sensor.h#L80-L124
#define LI_MOTION_TYPE_ACCEL 0x01
#define LI_MOTION_TYPE_GYRO  0x02
int LiSendControllerMotionEvent(uint8_t controllerNumber, uint8_t motionType, float x, float y, float z);

// This function allows clients to send controller battery state to a supported host. If the
// host can adjust battery state on the emulated controller, it can use this information to
// make the virtual controller match the physical controller on the client.
#define LI_BATTERY_STATE_UNKNOWN      0x00
#define LI_BATTERY_STATE_NOT_PRESENT  0x01
#define LI_BATTERY_STATE_DISCHARGING  0x02
#define LI_BATTERY_STATE_CHARGING     0x03
#define LI_BATTERY_STATE_NOT_CHARGING 0x04 // Connected to power but not charging
#define LI_BATTERY_STATE_FULL         0x05
#define LI_BATTERY_PERCENTAGE_UNKNOWN 0xFF
int LiSendControllerBatteryEvent(uint8_t controllerNumber, uint8_t batteryState, uint8_t batteryPercentage);

// §SC-HID: Send a raw 64-byte Steam Controller HID input report to the host.
int LiSendScHidInputReport(const uint8_t* data, int dataLen);

// §SC-HID Phase 2C: Send the real SC's 64-byte feature RESPONSE back to the host
// (transparent feature proxy). seq echoes the request; reportId is the HID report id.
int LiSendScHidFeatureReport(uint8_t seq, uint8_t reportId, const uint8_t* data, int dataLen);

// This function queues a vertical scroll event to the remote server.
// The number of "clicks" is multiplied by WHEEL_DELTA (120) before
// being sent to the PC.
int LiSendScrollEvent(signed char scrollClicks);

// This function queues a vertical scroll event to the remote server.
// Unlike LiSendScrollEvent(), this function can send wheel events
// smaller than 120 units for devices that support "high resolution"
// scrolling (Apple Trackpads, Microsoft Precision Touchpads, etc.).
int LiSendHighResScrollEvent(short scrollAmount);

// These functions send horizontal scroll events to the host which are
// analogous to LiSendScrollEvent() and LiSendHighResScrollEvent().
// This is a Sunshine protocol extension.
int LiSendHScrollEvent(signed char scrollClicks);
int LiSendHighResHScrollEvent(short scrollAmount);

// This function returns a time in microseconds with an implementation-defined epoch.
// It should only ever be compared with the return value from a previous call to itself.
uint64_t LiGetMicroseconds(void);

// §VIPLE-VR-LAT10：FRAME_FEEDBACK 的到達時間要和 tracking 的 sampleTimeNs 同一個時鐘（host 才能用同一組時鐘偏移
// 換算單向延遲）。app 在 VR session 開始時設「app 的單調時鐘 µs − LiGetMicroseconds()」，送出時加上這個差值。
// 沒設＝0（舊行為；host 的 ABR 只看相對變化，不受影響）。
void LiSetVrFeedbackClockOffsetUs(int64_t offsetUs);

// §LAT-2D（dev，2026-11-05）：相對滑鼠移動改用不保證送達的循序傳送（不等 ACK）。只給 A/B 量測用：掉一個封包就少移一段，
// 正式做法要改成帶累計位移的新封包格式。預設 false（舊行為：可靠傳送）。
void LiSetRelativeMouseUnreliable(bool unreliable);

// §LAT-2D（2026-11-05）：host 宣告 <VipleStreamInput> bit 0 時，相對滑鼠改送累計位移封包（SS_MOUSE_MOVE_REL_CUM_MAGIC，
// 不保證送達、每筆送兩份）：影像方向塞車時不再等 ACK。要在 LiStartConnection 之前設；預設 false（舊行為）。
void LiSetRelativeMouseCumulative(bool cumulative);

// This function returns a time in milliseconds with an implementation-defined epoch.
// It should only ever be compared with the return value from a previous call to itself.
uint64_t LiGetMillis(void);

// This is a simplistic STUN function that can assist clients in getting the WAN address
// for machines they find using mDNS over IPv4. This can be used to pre-populate the external
// address for streaming after GFE stopped sending it a while back. wanAddr is returned in
// network byte order.
int LiFindExternalAddressIP4(const char* stunServer, unsigned short stunPort, unsigned int* wanAddr);

// VipleStream: Attempt UDP hole punch to server's STUN-discovered endpoint.
// Call before LiStartConnection() when connecting through NAT.
// Returns 0 on success, negative on failure (connection can still be attempted).
int LiHolePunch(const char *serverAddr, unsigned short serverPort,
                const uint8_t *serverUuid, const uint8_t *clientUuid,
                int timeoutMs);

// Returns the number of queued video frames ready for delivery. Only relevant
// if CAPABILITY_DIRECT_SUBMIT is not set for the video renderer.
int LiGetPendingVideoFrames(void);

// Returns the number of queued audio frames ready for delivery. Only relevant
// if CAPABILITY_DIRECT_SUBMIT is not set for the audio renderer. For most uses,
// LiGetPendingAudioDuration() is probably a better option than this function.
int LiGetPendingAudioFrames(void);

// Similar to LiGetPendingAudioFrames() except it returns the pending audio in
// milliseconds rather than frames, which allows callers to be agnostic of the
// negotiated audio frame duration.
int LiGetPendingAudioDuration(void);

// VipleStream §Q-DUP：聲音每條路各送一份時，慢的那份通常晚幾毫秒；沒有同時送＝0。播放端用來決定要留多少緩衝。
int LiGetAudioPathLagMs(void);

// VipleStream §STARTUP-SUM：這一場送過幾次 IDR 請求（含丟包復原、解碼器要求；每場 LiStartConnection 歸零）
int LiGetIdrRequestCount(void);

// Returns a pointer to a struct containing various statistics about the RTP audio stream.
// The data should be considered read-only and must not be modified.
typedef struct _RTP_AUDIO_STATS {
    uint32_t packetCountAudio;         // total audio packets
    uint32_t packetCountFec;           // total packets of type FEC
    uint32_t packetCountFecRecovered;  // a packet was saved
    uint32_t packetCountFecFailed;     // tried to recover but too much was lost
    uint32_t packetCountOOS;           // out-of-sequence packets
    uint32_t packetCountInvalid;       // corrupted packets, etc
    uint32_t packetCountFecInvalid;    // invalid FEC packet
} RTP_AUDIO_STATS, *PRTP_AUDIO_STATS;

const RTP_AUDIO_STATS* LiGetRTPAudioStats(void);

// Returns a pointer to a struct containing various statistics about the RTP video stream.
// The data should be considered read-only and must not be modified.
// Right now this is mainly used to track total video and FEC packets, as there are
// many video stats already implemented at a higher level in moonlight-qt.
typedef struct _RTP_VIDEO_STATS {
    uint32_t packetCountVideo;         // total video packets
    uint32_t packetCountFec;           // total packets of type FEC
    uint32_t packetCountFecRecovered;  // a packet was saved
    uint32_t packetCountFecFailed;     // tried to recover but too much was lost
    uint32_t packetCountOOS;           // out-of-sequence packets
    uint32_t packetCountInvalid;       // corrupted packets, etc
    uint32_t packetCountFecInvalid;    // invalid FEC packet
} RTP_VIDEO_STATS, *PRTP_VIDEO_STATS;

const RTP_VIDEO_STATS* LiGetRTPVideoStats(void);

// Port index flags for use with LiGetPortFromPortFlagIndex() and LiGetProtocolFromPortFlagIndex()
#define ML_PORT_INDEX_TCP_47984 0
#define ML_PORT_INDEX_TCP_47989 1
#define ML_PORT_INDEX_TCP_48010 2
#define ML_PORT_INDEX_UDP_47998 8
#define ML_PORT_INDEX_UDP_47999 9
#define ML_PORT_INDEX_UDP_48000 10
#define ML_PORT_INDEX_UDP_48010 11

// Port flags for use with LiTestClientConnectivity()
#define ML_PORT_FLAG_ALL       0xFFFFFFFF
#define ML_PORT_FLAG_TCP_47984 0x0001
#define ML_PORT_FLAG_TCP_47989 0x0002
#define ML_PORT_FLAG_TCP_48010 0x0004
#define ML_PORT_FLAG_UDP_47998 0x0100
#define ML_PORT_FLAG_UDP_47999 0x0200
#define ML_PORT_FLAG_UDP_48000 0x0400
#define ML_PORT_FLAG_UDP_48010 0x0800

// Returns the port flags that correspond to ports involved in a failing connection stage, or
// connection termination error.
//
// These may be used to specifically test the ports that could have caused the connection failure.
// If no ports are likely involved with a given failure, this function returns 0.
unsigned int LiGetPortFlagsFromStage(int stage);
unsigned int LiGetPortFlagsFromTerminationErrorCode(int errorCode);

// Returns the IPPROTO_* value for the specified port index
int LiGetProtocolFromPortFlagIndex(int portFlagIndex);

// Returns the port number for the specified port index
unsigned short LiGetPortFromPortFlagIndex(int portFlagIndex);

// Populates the output buffer with a stringified list of the port flags set in the input argument.
// The second and subsequent entries will be prepended by 'separator' (if provided).
// If the output buffer is too small, the output will be truncated to fit the provided buffer.
void LiStringifyPortFlags(unsigned int portFlags, const char* separator, char* outputBuffer, int outputBufferLength);

// This function may be used to test if the local network is blocking Moonlight's ports. It requires
// a test server running on an Internet-reachable host. To perform a test, pass in the DNS hostname
// of the test server, a reference TCP port to ensure the test host is reachable at all (something
// very unlikely to blocked, like 80 or 443), and a set of ML_PORT_FLAG_* values corresponding to
// the ports you'd like to test. On return, it returns ML_TEST_RESULT_INCONCLUSIVE on catastrophic error,
// or the set of port flags that failed to validate. If all ports validate successfully, it returns 0.
//
// It's encouraged to not use the port flags explicitly (because GameStream ports may change in the future),
// but to instead use ML_PORT_FLAG_ALL or LiGetPortFlagsFromStage() on connection failure.
//
// The test server is available at https://github.com/cgutman/gfe-loopback
#define ML_TEST_RESULT_INCONCLUSIVE 0xFFFFFFFF
unsigned int LiTestClientConnectivity(const char* testServer, unsigned short referencePort, unsigned int testPortFlags);

// This family of functions can be used for pull-based video renderers that opt to manage a decoding/rendering
// thread themselves. After successfully calling the WaitFor/Poll variants that dequeue the video frame, you
// must call LiCompleteVideoFrame() to notify that processing is completed. The same DR_* status values
// from drSubmitDecodeUnit() must be passed to LiCompleteVideoFrame() as the drStatus argument.
//
// In order to safely use these functions, you must set CAPABILITY_PULL_RENDERER on the video decoder.
typedef void* VIDEO_FRAME_HANDLE;
bool LiWaitForNextVideoFrame(VIDEO_FRAME_HANDLE* frameHandle, PDECODE_UNIT* decodeUnit);
bool LiPollNextVideoFrame(VIDEO_FRAME_HANDLE* frameHandle, PDECODE_UNIT* decodeUnit);
bool LiPeekNextVideoFrame(PDECODE_UNIT* decodeUnit);
void LiWakeWaitForVideoFrame(void);
void LiCompleteVideoFrame(VIDEO_FRAME_HANDLE handle, int drStatus);

// This function returns the last reported HDR mode from the host PC.
// See ConnListenerSetHdrMode() for more details.
bool LiGetCurrentHostDisplayHdrMode(void);

// VipleStream §AUD-MON：server 回報的音訊擷取狀態（0x5510）。server 比對「播放裝置的音量計有沒有在出聲」
// 和「擷取有沒有拿到聲音」，只在真的擷取不到時才回報 STALLED，所以主機只是沒出聲不會誤報。
// 回傳最後一筆狀態；這場還沒收到過（舊 server、或平台不支援健康檢查）回傳 -1。
// seq（可為 NULL）每收到一筆 +1，用來分辨同一個狀態又送來一次。
#define LI_AUDIO_STATUS_MONITORING  0 // 擷取已啟動、健康檢查有效
#define LI_AUDIO_STATUS_STALLED     1 // 主機在出聲但擷取不到，server 自動重建後仍然如此
#define LI_AUDIO_STATUS_RECOVERED   2 // STALLED 之後擷取又拿到聲音
#define LI_AUDIO_STATUS_INIT_FAILED 3 // 擷取初始化失敗，這場串流沒有聲音
int LiGetServerAudioStatus(uint32_t* seq);

// VipleStream §LOGFIX-1215 LD-038／LD-007：server 音訊心跳（0x5512）比對 client 接收數之後的分類。
// Windows 主機沒聲音時本來就不送音訊封包，所以「沒收到音訊」本身不是故障；這個分類才分得出主機靜音與真的掉了。
// 回傳 AudioHeartbeat.h 的 AUDIO_HB_CLASS_*：0＝這場還沒收到心跳（舊 server）、1 silent、2 ok、3 send-drop、
// 4 host-queue-starve、5 lost、6 capture-dead。
int LiGetAudioHeartbeatClass(void);

// VipleStream §SRV-LIMIT：server 每 10 秒回報的 2D 擷取／編碼判定（0x5511，定義在 server 的 cap_verdict.h）。
// 回傳最後一則的判定；這一場還沒收到過（舊 server、VR 場次）回 -1。ageMs＝收到多久了，太舊的由呼叫端自己不採用；
// newFpsX10／sentFpsX10＝主機上的新畫面、實際送出的每秒張數 ×10。三個輸出都可為 NULL。可從任何執行緒呼叫。
#define LI_CAPTURE_VERDICT_UNKNOWN      0 // 主機不下結論
#define LI_CAPTURE_VERDICT_OK           1 // 新畫面與送出都跟得上
#define LI_CAPTURE_VERDICT_OK_DUP       2 // 新畫面不足，主機用重複幀補滿
#define LI_CAPTURE_VERDICT_CONTENT_SLOW 3 // 新畫面不足（遊戲或桌面本身更新慢），編碼有餘裕
#define LI_CAPTURE_VERDICT_ENCODE_SLOW  4 // 主機編碼跟不上
#define LI_CAPTURE_VERDICT_HOST_STALL   5 // 主機的編碼迴圈被卡住
int LiGetServerCaptureStatus(uint32_t* ageMs, int* newFpsX10, int* sentFpsX10);

// VipleStream §BROWSER-CURSOR：主機的游標現在有沒有被程式（多半是遊戲）藏起來（0x5514，狀態改變時才送）。
// server 目前只送給瀏覽器閘道的場次；其他場次、舊 server 回 -1。可從任何執行緒呼叫。
#define LI_CURSOR_STATE_UNKNOWN 0 // 主機看不出來（擷取方式不提供）
#define LI_CURSOR_STATE_SHOWN   1
#define LI_CURSOR_STATE_HIDDEN  2
int LiGetServerCursorState(void);

// VipleStream §HOTSPOT-ADAPT：server 回報的「host 這一端加入頭盔熱點的狀態」（0x5508 的 HOTSPOT_STATUS，VR 與平面場次都收）。
// 回傳最後一則的 state（VIPLE_VR_HS_*），內容寫進 status（可為 NULL）；這一場還沒收到過（舊 server、或沒送過
// version 2 的 HOTSPOT_INFO／HOTSPOT_STATE）回 -1。seq（可為 NULL）每收到一則 +1（重送的同一則也算）。
// 只是 server 的說法：留不留熱點仍以 LiVrLinkOnDedicated() 為準。可從任何執行緒呼叫。
int LiGetVrHotspotStatus(VIPLE_VR_TLV_HOTSPOT_STATUS* status, uint32_t* seq);

typedef struct _SS_HDR_METADATA {
    // RGB order
    struct {
        uint16_t x; // Normalized to 50,000
        uint16_t y; // Normalized to 50,000
    } displayPrimaries[3];

    struct {
        uint16_t x; // Normalized to 50,000
        uint16_t y; // Normalized to 50,000
    } whitePoint;

    uint16_t maxDisplayLuminance; // Nits
    uint16_t minDisplayLuminance; // 1/10000th of a nit

    // These are content-specific values which may not be available for all hosts.
    uint16_t maxContentLightLevel; // Nits
    uint16_t maxFrameAverageLightLevel; // Nits

    // These are display-specific values which may not be available for all hosts.
    uint16_t maxFullFrameLuminance; // Nits
} SS_HDR_METADATA, *PSS_HDR_METADATA;

// This function populates the provided mastering metadata struct with the HDR metadata
// from the host PC's monitor and content (if available). It is only valid to call this
// function when HDR mode is active on the host. This is a Sunshine protocol extension.
bool LiGetHdrMetadata(PSS_HDR_METADATA metadata);

// This function requests an IDR frame from the host. Typically this is done using DR_NEED_IDR, but clients
// processing frames asynchronously may need to reset their decoder state even after returning DR_OK for
// the prior frame. Rather than wait for a new frame and return DR_NEED_IDR for that one, they can just
// call this API instead. Note that this function does not guarantee that the *next* frame will be an IDR
// frame, just that an IDR frame will arrive soon.
void LiRequestIdrFrame(void);

// VipleStream: Request the server to change its encoding framerate mid-stream.
// Used when toggling FRUC on/off via hotkey to switch between halved and full FPS.
void LiRequestFpsChange(int newFps);

// §VIEW-PHASE：把 pacer 等垂直同步的等待彙總送給主機（約每秒一則，desktop client）。
// enabled＝這一則是啟用的等待統計（否則是「停用」，條件不成立時只送一次）。seq 是呼叫端
// 自己的遞增序號（每送一則 +1，停用那則也算），主機靠它擋重複與舊的。回 0＝已送出；
// 負值＝這一場沒協商到或控制通道送不出去（呼叫端下一個窗再送，不要因此收場）。
// 可從任何執行緒呼叫。
int LiSendViewPhaseReport(bool enabled, uint32_t seq, uint32_t waitP05Us, uint32_t waitP50Us,
                          uint32_t screenPeriodUs, uint32_t streamFpsX100, uint16_t samples);

// §CLIENT-CURSOR：告訴主機影像裡要不要畫游標（0x5517）。clientDraws=true＝本機指標已經在顯示，
// 影像裡不要畫；true 的送出時機由呼叫端負責（先換好指標、先送一次絕對座標，再送 true）。
// false＝照畫。回 0＝已送出；負值＝這一場沒協商到或控制通道送不出去（呼叫端自己決定，
// 不要因此收場）。可從任何執行緒呼叫。
int LiSendClientCursorDraw(bool clientDraws);

// ── VipleStream 2.0 §VR（docs/vr_protocol.md §4）──────────────────
// 以下 API 只在 VR session（StreamConfig.vrFlags 含 VIPLE_VR_SF_ENABLED）有效，
// 一般 session 呼叫一律回傳 -1、不送任何東西。

// 回傳這次連線生效的 VIPLE_VR_SF_* 旗標（非 VR session 為 0）。
int LiGetVrFlags(void);

// 送一筆 0x5506 tracking 樣本：ENet VR channel、UNSEQUENCED，ENet 不通時
// 自動改走 QUIC datagram。回傳 0 表示已送出；負值表示這筆樣本被丟棄
// （呼叫端只要繼續送下一筆，不可據此終止連線）。可從任何執行緒呼叫。
int LiSendVrTracking(const VIPLE_VR_TRACKING* sample);

// §VR-MULTILINK 的連線數（每張網卡一條，含還沒確認或待命的；0＝沒啟用多連線，tracking 走 ENet）。
// app 用它判斷 tracking 上行是不是只有 session 位址那一條路可走。可從任何執行緒呼叫。
int LiGetVrLinkCount(void);

// §HOTSPOT-VERIFY：1＝有一條已確認的多連線走頭盔自己的串流轉接器熱點（這一場的 server 真的掛在熱點上）。
// 沒啟用多連線、或沒有那樣的連線回 0。可從任何執行緒呼叫。
int LiVrLinkOnDedicated(void);

// 送一則 0x5507 VR_C2S（TLV 串，1–251 B）。reliable=true 走一般控制 channel
// 的可靠傳輸；false 走 VR channel UNSEQUENCED。回傳 0 表示已送出。
int LiSendVrMessage(const uint8_t* tlv, int length, bool reliable);

// ── §VR-GAME-MV（2026-11-27，docs/specs/vr_game_motion_vectors.md §8）────────────────
// server 把遊戲內的動態向量與深度（vr_mv_codec v2 壓縮流，開頭 12 B 是 codec 標頭）切塊、AES-GCM 加密後
// 經每條多連線的影像 socket 送來（VIPLE_VR_LINK_T_MV）。頭盔端湊齊一幀就呼叫下面註冊的 sink。
//
// sink 在影像接收執行緒上呼叫，**必須很快**（microseconds 級）：app 自己把資料複製出去、丟到別的執行緒解壓。
// data 只在呼叫期間有效；len＝整幀壓縮流長度；frameStep＝跨越的遊戲幀數 K_step（1..4）。
// 沒有多連線、沒有協商 F_GAME_MV、或 sink 為 NULL 時永遠不會被呼叫。
typedef void (*LiVrGameMvSink)(uint32_t videoFrameIndex, uint8_t frameStep, uint16_t gainQ10, const uint8_t* data, uint32_t len, void* ctx);

// 設定 sink。要在開始連線之前呼叫：非 NULL 表示這一場會用到，LINK_HELLO 才會提出 F_GAME_MV；NULL 可關掉。
// 舊 server 不認得這個位元，行為完全不變。
void LiSetVrGameMvSink(LiVrGameMvSink sink, void* ctx);

// server 在 LINK_READY 的 hubCaps 同意了 F_GAME_MV 才回 1（多連線協商完成之前、或沒提出時是 0）。可從任何執行緒呼叫。
int LiVrGameMvNegotiated(void);

// §HOTSPOT-FLAT：場次中途才知道的 server 位址（例：host 的無線網卡這時才連上頭盔熱點）加進 MP-QUIC 的 alt peer。
// 已經有就不動；路徑由復原執行緒下一輪探測時建立（以待命路徑加入）。沒有編 MP-QUIC、這一場沒開 QUIC 時什麼都不做
void LiAddQuicAltPeer(const char* ipv4);

// decoder 端回報掉幀（例如解碼錯誤）。recovery=intra 時送 LOSS 並進入恢復
// 狀態機（逾時會重送，最後退回 IDR）；recovery=idr 時等同 LiRequestIdrFrame()。
// reason 是 VIPLE_VR_LOSS_*。
void LiReportVrLoss(uint32_t firstLost, uint32_t lastLost, uint8_t reason);

// §VR-REPAIR-RTT：距上一次「被補包機制拖晚的幀放行」幾毫秒（補包用上才收齊的、等待結束才放行的；報了但補包沒用上、
// 自己收齊的不算）；沒有過回 UINT32_MAX。XR 那一側用它暫時不更新送給 host 的 LATCH 樣本：那幾張的到達時刻反映的是
// 補包花的時間，不是節拍。
// 只在照 §VR-REPAIR-RTT 的規則等待時才會有值，其餘情況恆為 UINT32_MAX。可從任何執行緒呼叫。
uint32_t LiGetVrRepairQuietMs(void);

// §VR-RATE-AUTO：host 已套用的分頻（每幾張送一張；1＝全速）。影像接收那一側用它把補包的等待上限與幀週期
// 換成實際的送出週期。收到 S2C_RATE 時呼叫；每場串流開頭自動回到 1。可從任何執行緒呼叫。
void LiVrSetStreamDiv(uint32_t div);

// §VR-REPAIR-RTT：補包目前照哪一套規則（0＝原本的規則、1＝跟著往返時間走的規則）。只給 log 用。可從任何執行緒呼叫。
int LiGetVrRepairRules(void);

// §VR-HUD T56：補包累計統計（整場累計，client 以相鄰兩次的差算區間值）。
// lost＝沒收齊就被跳過的幀、repaired＝補包真的用上的 block、nack＝送出的補包要求。可從任何執行緒呼叫。
typedef struct _VR_REPAIR_STATS {
    uint32_t lost;
    uint32_t repaired;
    uint32_t nack;
} VR_REPAIR_STATS, *PVR_REPAIR_STATS;
bool LiGetVrRepairStats(VR_REPAIR_STATS* stats);

// This function returns any extended feature flags supported by the host.
#define LI_FF_PEN_TOUCH_EVENTS        0x01 // LiSendTouchEvent()/LiSendPenEvent() supported
#define LI_FF_CONTROLLER_TOUCH_EVENTS 0x02 // LiSendControllerTouchEvent() supported
uint32_t LiGetHostFeatureFlags(void);

#ifdef __cplusplus
}
#endif
