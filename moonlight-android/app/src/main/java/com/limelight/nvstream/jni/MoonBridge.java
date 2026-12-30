package com.limelight.nvstream.jni;

import java.util.concurrent.atomic.AtomicReference;

import com.limelight.nvstream.NvConnectionListener;
import com.limelight.nvstream.av.audio.AudioRenderer;
import com.limelight.nvstream.av.video.VideoDecoderRenderer;

public class MoonBridge {
    /* See documentation in Limelight.h for information about these functions and constants */

    public static final AudioConfiguration AUDIO_CONFIGURATION_STEREO = new AudioConfiguration(2, 0x3);
    public static final AudioConfiguration AUDIO_CONFIGURATION_51_SURROUND = new AudioConfiguration(6, 0x3F);
    public static final AudioConfiguration AUDIO_CONFIGURATION_71_SURROUND = new AudioConfiguration(8, 0x63F);

    public static final int VIDEO_FORMAT_H264 = 0x0001;
    public static final int VIDEO_FORMAT_H264_HIGH8_444 = 0x0004;
    public static final int VIDEO_FORMAT_H265 = 0x0100;
    public static final int VIDEO_FORMAT_H265_MAIN10 = 0x0200;
    public static final int VIDEO_FORMAT_H265_REXT8_444 = 0x0400;
    public static final int VIDEO_FORMAT_H265_REXT10_444 = 0x0800;
    public static final int VIDEO_FORMAT_AV1_MAIN8 = 0x1000;
    public static final int VIDEO_FORMAT_AV1_MAIN10 = 0x2000;
    public static final int VIDEO_FORMAT_AV1_HIGH8_444 = 0x4000;
    public static final int VIDEO_FORMAT_AV1_HIGH10_444 = 0x8000;
    public static final int VIDEO_FORMAT_PYROWAVE_MAIN8 = 0x00100000;
    public static final int VIDEO_FORMAT_PYROWAVE_MAIN10 = 0x00200000;
    public static final int VIDEO_FORMAT_PYROWAVE_444_8 = 0x00400000;
    public static final int VIDEO_FORMAT_PYROWAVE_444_10 = 0x00800000;

    public static final int VIDEO_FORMAT_MASK_H264 = 0x000F;
    public static final int VIDEO_FORMAT_MASK_H265 = 0x0F00;
    public static final int VIDEO_FORMAT_MASK_AV1 = 0xF000;
    public static final int VIDEO_FORMAT_MASK_PYROWAVE = 0x00F00000;
    public static final int VIDEO_FORMAT_MASK_10BIT = 0x00A0AA00;
    public static final int VIDEO_FORMAT_MASK_YUV444 = 0x00C0CC04;

    public static final int BUFFER_TYPE_PICDATA = 0;
    public static final int BUFFER_TYPE_SPS = 1;
    public static final int BUFFER_TYPE_PPS = 2;
    public static final int BUFFER_TYPE_VPS = 3;

    public static final int FRAME_TYPE_PFRAME = 0;
    public static final int FRAME_TYPE_IDR = 1;

    public static final int COLORSPACE_REC_601 = 0;
    public static final int COLORSPACE_REC_709 = 1;
    public static final int COLORSPACE_REC_2020 = 2;

    public static final int COLOR_RANGE_LIMITED = 0;
    public static final int COLOR_RANGE_FULL = 1;

    public static final int CAPABILITY_DIRECT_SUBMIT = 1;
    public static final int CAPABILITY_REFERENCE_FRAME_INVALIDATION_AVC = 2;
    public static final int CAPABILITY_REFERENCE_FRAME_INVALIDATION_HEVC = 4;
    public static final int CAPABILITY_REFERENCE_FRAME_INVALIDATION_AV1 = 0x40;

    public static final int DR_OK = 0;
    public static final int DR_NEED_IDR = -1;

    public static final int CONN_STATUS_OKAY = 0;
    public static final int CONN_STATUS_POOR = 1;

    public static final int ML_ERROR_GRACEFUL_TERMINATION = 0;
    public static final int ML_ERROR_NO_VIDEO_TRAFFIC = -100;
    public static final int ML_ERROR_NO_VIDEO_FRAME = -101;
    public static final int ML_ERROR_UNEXPECTED_EARLY_TERMINATION = -102;
    public static final int ML_ERROR_PROTECTED_CONTENT = -103;
    public static final int ML_ERROR_FRAME_CONVERSION = -104;

    public static final int ML_PORT_INDEX_TCP_47984 = 0;
    public static final int ML_PORT_INDEX_TCP_47989 = 1;
    public static final int ML_PORT_INDEX_TCP_48010 = 2;
    public static final int ML_PORT_INDEX_UDP_47998 = 8;
    public static final int ML_PORT_INDEX_UDP_47999 = 9;
    public static final int ML_PORT_INDEX_UDP_48000 = 10;
    public static final int ML_PORT_INDEX_UDP_48010 = 11;

    public static final int ML_PORT_FLAG_ALL = 0xFFFFFFFF;
    public static final int ML_PORT_FLAG_TCP_47984 = 0x0001;
    public static final int ML_PORT_FLAG_TCP_47989 = 0x0002;
    public static final int ML_PORT_FLAG_TCP_48010 = 0x0004;
    public static final int ML_PORT_FLAG_UDP_47998 = 0x0100;
    public static final int ML_PORT_FLAG_UDP_47999 = 0x0200;
    public static final int ML_PORT_FLAG_UDP_48000 = 0x0400;
    public static final int ML_PORT_FLAG_UDP_48010 = 0x0800;

    public static final int ML_TEST_RESULT_INCONCLUSIVE = 0xFFFFFFFF;

    public static final byte SS_KBE_FLAG_NON_NORMALIZED = 0x01;

    public static final int LI_ERR_UNSUPPORTED = -5501;

    public static final byte LI_TOUCH_EVENT_HOVER       = 0x00;
    public static final byte LI_TOUCH_EVENT_DOWN        = 0x01;
    public static final byte LI_TOUCH_EVENT_UP          = 0x02;
    public static final byte LI_TOUCH_EVENT_MOVE        = 0x03;
    public static final byte LI_TOUCH_EVENT_CANCEL      = 0x04;
    public static final byte LI_TOUCH_EVENT_BUTTON_ONLY = 0x05;
    public static final byte LI_TOUCH_EVENT_HOVER_LEAVE = 0x06;
    public static final byte LI_TOUCH_EVENT_CANCEL_ALL  = 0x07;

    public static final byte LI_TOOL_TYPE_UNKNOWN = 0x00;
    public static final byte LI_TOOL_TYPE_PEN = 0x01;
    public static final byte LI_TOOL_TYPE_ERASER = 0x02;

    public static final byte LI_PEN_BUTTON_PRIMARY = 0x01;
    public static final byte LI_PEN_BUTTON_SECONDARY = 0x02;
    public static final byte LI_PEN_BUTTON_TERTIARY = 0x04;

    public static final byte LI_TILT_UNKNOWN = (byte)0xFF;
    public static final short LI_ROT_UNKNOWN = (short)0xFFFF;

    public static final byte LI_CTYPE_UNKNOWN  = 0x00;
    public static final byte LI_CTYPE_XBOX     = 0x01;
    public static final byte LI_CTYPE_PS       = 0x02;
    public static final byte LI_CTYPE_NINTENDO = 0x03;
    public static final byte LI_CTYPE_STEAM    = 0x04;

    public static final short LI_CCAP_ANALOG_TRIGGERS = 0x01;
    public static final short LI_CCAP_RUMBLE          = 0x02;
    public static final short LI_CCAP_TRIGGER_RUMBLE  = 0x04;
    public static final short LI_CCAP_TOUCHPAD        = 0x08;
    public static final short LI_CCAP_ACCEL           = 0x10;
    public static final short LI_CCAP_GYRO            = 0x20;
    public static final short LI_CCAP_BATTERY_STATE   = 0x40;
    public static final short LI_CCAP_RGB_LED         = 0x80;

    public static final byte LI_MOTION_TYPE_ACCEL = 0x01;
    public static final byte LI_MOTION_TYPE_GYRO  = 0x02;

    public static final byte LI_BATTERY_STATE_UNKNOWN      = 0x00;
    public static final byte LI_BATTERY_STATE_NOT_PRESENT  = 0x01;
    public static final byte LI_BATTERY_STATE_DISCHARGING  = 0x02;
    public static final byte LI_BATTERY_STATE_CHARGING     = 0x03;
    public static final byte LI_BATTERY_STATE_NOT_CHARGING = 0x04; // Connected to power but not charging
    public static final byte LI_BATTERY_STATE_FULL         = 0x05;

    public static final byte LI_BATTERY_PERCENTAGE_UNKNOWN = (byte)0xFF;

    // §SC-HID: handler for feature report requests relayed by the host
    // (Steam's GetControllerInfo handshake replayed against the real SC).
    // Implemented by SteamControllerDriver; registered while a Steam
    // Controller is claimed over USB.
    public interface ScHidFeatureRequestHandler {
        void onScHidFeatureRequest(byte reportId, byte op, byte seq, byte[] query, byte queryLen);
    }

    // §REVIEW-1104：欄位宣告為 volatile 確保 cleanupBridge 寫入的 null 對 callback 執行緒可見；scHidFeatureRequestHandler 改為 AtomicReference 以支援原子 CAS
    private static volatile AudioRenderer audioRenderer;
    private static volatile VideoDecoderRenderer videoRenderer;
    private static volatile NvConnectionListener connectionListener;
    // §REVIEW-1223 R8：這一場 native 有沒有回報過 stageFailed（setupBridge 時清掉）
    private static volatile boolean stageFailureReported;
    private static final AtomicReference<ScHidFeatureRequestHandler> scHidFeatureRequestHandler = new AtomicReference<>(null);

    static {
        System.loadLibrary("moonlight-core");
        init();
    }

    public static int CAPABILITY_SLICES_PER_FRAME(byte slices) {
        return slices << 24;
    }

    public static class AudioConfiguration {
        public final int channelCount;
        public final int channelMask;

        public AudioConfiguration(int channelCount, int channelMask) {
            this.channelCount = channelCount;
            this.channelMask = channelMask;
        }

        // Creates an AudioConfiguration from the integer value returned by moonlight-common-c
        // See CHANNEL_COUNT_FROM_AUDIO_CONFIGURATION() and CHANNEL_MASK_FROM_AUDIO_CONFIGURATION()
        // in Limelight.h
        private AudioConfiguration(int audioConfiguration) {
            // Check the magic byte before decoding to make sure we got something that's actually
            // a MAKE_AUDIO_CONFIGURATION()-based value and not something else like an older version
            // hardcoded AUDIO_CONFIGURATION value from an earlier version of moonlight-common-c.
            if ((audioConfiguration & 0xFF) != 0xCA) {
                throw new IllegalArgumentException("Audio configuration has invalid magic byte!");
            }

            this.channelCount = (audioConfiguration >> 8) & 0xFF;
            this.channelMask = (audioConfiguration >> 16) & 0xFFFF;
        }

        // See SURROUNDAUDIOINFO_FROM_AUDIO_CONFIGURATION() in Limelight.h
        public int getSurroundAudioInfo() {
            return channelMask << 16 | channelCount;
        }

        @Override
        public boolean equals(Object obj) {
            if (obj instanceof AudioConfiguration) {
                AudioConfiguration that = (AudioConfiguration)obj;
                return this.toInt() == that.toInt();
            }

            return false;
        }

        @Override
        public int hashCode() {
            return toInt();
        }

        // Returns the integer value expected by moonlight-common-c
        // See MAKE_AUDIO_CONFIGURATION() in Limelight.h
        public int toInt() {
            return ((channelMask) << 16) | (channelCount << 8) | 0xCA;
        }
    }

    public static int bridgeDrSetup(int videoFormat, int width, int height, int redrawRate) {
        // §REVIEW-1104：先將靜態參考抄至區域變數再檢查與呼叫，防止與 cleanupBridge 產生資料競爭導致 NPE
        VideoDecoderRenderer renderer = videoRenderer;
        if (renderer != null) {
            return renderer.setup(videoFormat, width, height, redrawRate);
        }
        else {
            return -1;
        }
    }

    public static void bridgeDrStart() {
        // §REVIEW-1104：先將靜態參考抄至區域變數再檢查與呼叫，防止與 cleanupBridge 產生資料競爭導致 NPE
        VideoDecoderRenderer renderer = videoRenderer;
        if (renderer != null) {
            renderer.start();
        }
    }

    public static void bridgeDrStop() {
        // §REVIEW-1104：先將靜態參考抄至區域變數再檢查與呼叫，防止與 cleanupBridge 產生資料競爭導致 NPE
        VideoDecoderRenderer renderer = videoRenderer;
        if (renderer != null) {
            renderer.stop();
        }
    }

    public static void bridgeDrCleanup() {
        // §REVIEW-1104：先將靜態參考抄至區域變數再檢查與呼叫，防止與 cleanupBridge 產生資料競爭導致 NPE
        VideoDecoderRenderer renderer = videoRenderer;
        if (renderer != null) {
            renderer.cleanup();
        }
    }

    public static int bridgeDrSubmitDecodeUnit(byte[] decodeUnitData, int decodeUnitLength, int decodeUnitType,
                                               int frameNumber, int frameType, char frameHostProcessingLatency,
                                               long receiveTimeMs, long enqueueTimeMs) {
        // §REVIEW-1104：先將靜態參考抄至區域變數再檢查與呼叫，防止與 cleanupBridge 產生資料競爭導致 NPE
        VideoDecoderRenderer renderer = videoRenderer;
        if (renderer != null) {
            return renderer.submitDecodeUnit(decodeUnitData, decodeUnitLength,
                    decodeUnitType, frameNumber, frameType, frameHostProcessingLatency, receiveTimeMs, enqueueTimeMs);
        }
        else {
            return DR_OK;
        }
    }

    public static int bridgeArInit(int audioConfiguration, int sampleRate, int samplesPerFrame) {
        // §REVIEW-1104：先將靜態參考抄至區域變數再檢查與呼叫，防止與 cleanupBridge 產生資料競爭導致 NPE
        AudioRenderer renderer = audioRenderer;
        if (renderer != null) {
            return renderer.setup(new AudioConfiguration(audioConfiguration), sampleRate, samplesPerFrame);
        }
        else {
            return -1;
        }
    }

    public static void bridgeArStart() {
        // §REVIEW-1104：先將靜態參考抄至區域變數再檢查與呼叫，防止與 cleanupBridge 產生資料競爭導致 NPE
        AudioRenderer renderer = audioRenderer;
        if (renderer != null) {
            renderer.start();
        }
    }

    public static void bridgeArStop() {
        // §REVIEW-1104：先將靜態參考抄至區域變數再檢查與呼叫，防止與 cleanupBridge 產生資料競爭導致 NPE
        AudioRenderer renderer = audioRenderer;
        if (renderer != null) {
            renderer.stop();
        }
    }

    public static void bridgeArCleanup() {
        // §REVIEW-1104：先將靜態參考抄至區域變數再檢查與呼叫，防止與 cleanupBridge 產生資料競爭導致 NPE
        AudioRenderer renderer = audioRenderer;
        if (renderer != null) {
            renderer.cleanup();
        }
    }

    public static void bridgeArPlaySample(short[] pcmData) {
        // §REVIEW-1104：先將靜態參考抄至區域變數再檢查與呼叫，防止與 cleanupBridge 產生資料競爭導致 NPE
        AudioRenderer renderer = audioRenderer;
        if (renderer != null) {
            renderer.playDecodedAudio(pcmData);
        }
    }

    public static void bridgeClStageStarting(int stage) {
        // §REVIEW-1104：先將靜態參考抄至區域變數再檢查與呼叫，防止與 cleanupBridge 產生資料競爭導致 NPE
        NvConnectionListener listener = connectionListener;
        if (listener != null) {
            listener.stageStarting(getStageName(stage));
        }
    }

    public static void bridgeClStageComplete(int stage) {
        // §REVIEW-1104：先將靜態參考抄至區域變數再檢查與呼叫，防止與 cleanupBridge 產生資料競爭導致 NPE
        NvConnectionListener listener = connectionListener;
        if (listener != null) {
            listener.stageComplete(getStageName(stage));
        }
    }

    public static void bridgeClStageFailed(int stage, int errorCode) {
        stageFailureReported = true;
        // §REVIEW-1104：先將靜態參考抄至區域變數再檢查與呼叫，防止與 cleanupBridge 產生資料競爭導致 NPE
        NvConnectionListener listener = connectionListener;
        if (listener != null) {
            listener.stageFailed(getStageName(stage), getPortFlagsFromStage(stage), errorCode);
        }
    }

    /** §REVIEW-1223 R8：startConnection() 回非 0 時，native 是不是已經回報過失敗。 */
    public static boolean wasStageFailureReported() {
        return stageFailureReported;
    }

    public static void bridgeClConnectionStarted() {
        // §REVIEW-1104：先將靜態參考抄至區域變數再檢查與呼叫，防止與 cleanupBridge 產生資料競爭導致 NPE
        NvConnectionListener listener = connectionListener;
        if (listener != null) {
            listener.connectionStarted();
        }
    }

    public static void bridgeClConnectionTerminated(int errorCode) {
        // §REVIEW-1104：先將靜態參考抄至區域變數再檢查與呼叫，防止與 cleanupBridge 產生資料競爭導致 NPE
        NvConnectionListener listener = connectionListener;
        if (listener != null) {
            listener.connectionTerminated(errorCode);
        }
    }

    public static void bridgeClRumble(short controllerNumber, short lowFreqMotor, short highFreqMotor) {
        // §REVIEW-1104：先將靜態參考抄至區域變數再檢查與呼叫，防止與 cleanupBridge 產生資料競爭導致 NPE
        NvConnectionListener listener = connectionListener;
        if (listener != null) {
            listener.rumble(controllerNumber, lowFreqMotor, highFreqMotor);
        }
    }

    public static void bridgeClConnectionStatusUpdate(int connectionStatus) {
        // §REVIEW-1104：先將靜態參考抄至區域變數再檢查與呼叫，防止與 cleanupBridge 產生資料競爭導致 NPE
        NvConnectionListener listener = connectionListener;
        if (listener != null) {
            listener.connectionStatusUpdate(connectionStatus);
        }
    }

    // §CELL-CAP：common-c 給代碼（cellcap_closed／cellcap_only_path），文字由 Game 依語言挑（Toast）。執行緒由 native 呼叫端決定，
    // 實作端（Game.displayTransientMessage）自己切回 UI 執行緒。
    public static void bridgeClDisplayTransientMessage(String message) {
        NvConnectionListener listener = connectionListener;
        if (listener != null && message != null) {
            listener.displayTransientMessage(message);
        }
    }

    // §CLIENT-CURSOR：common-c 接收執行緒呼叫，只轉給 listener；實作端不可在這裡碰 UI。
    public static void bridgeClClientCursorState(int state, int shapeId, int x, int y, int displayWidth, int displayHeight) {
        NvConnectionListener listener = connectionListener;
        if (listener != null) {
            listener.clientCursorState(state, shapeId, x, y, displayWidth, displayHeight);
        }
    }

    // §CLIENT-CURSOR：data 是這一段形狀的副本（JNI 已複製），只轉給 listener，不在這裡碰 UI。
    public static void bridgeClClientCursorChunk(int shapeId, int width, int height, int hotX, int hotY, int offset, byte[] data) {
        NvConnectionListener listener = connectionListener;
        if (listener != null && data != null) {
            listener.clientCursorChunk(shapeId, width, height, hotX, hotY, offset, data);
        }
    }

    public static void bridgeClSetHdrMode(boolean enabled, byte[] hdrMetadata) {
        // §REVIEW-1104：先將靜態參考抄至區域變數再檢查與呼叫，防止與 cleanupBridge 產生資料競爭導致 NPE
        NvConnectionListener listener = connectionListener;
        if (listener != null) {
            listener.setHdrMode(enabled, hdrMetadata);
        }
    }

    public static void bridgeClRumbleTriggers(short controllerNumber, short leftTrigger, short rightTrigger) {
        // §REVIEW-1104：先將靜態參考抄至區域變數再檢查與呼叫，防止與 cleanupBridge 產生資料競爭導致 NPE
        NvConnectionListener listener = connectionListener;
        if (listener != null) {
            listener.rumbleTriggers(controllerNumber, leftTrigger, rightTrigger);
        }
    }

    public static void bridgeClSetMotionEventState(short controllerNumber, byte eventType, short sampleRateHz) {
        // §REVIEW-1104：先將靜態參考抄至區域變數再檢查與呼叫，防止與 cleanupBridge 產生資料競爭導致 NPE
        NvConnectionListener listener = connectionListener;
        if (listener != null) {
            listener.setMotionEventState(controllerNumber, eventType, sampleRateHz);
        }
    }

    public static void bridgeClSetControllerLED(short controllerNumber, byte r, byte g, byte b) {
        // §REVIEW-1104：先將靜態參考抄至區域變數再檢查與呼叫，防止與 cleanupBridge 產生資料競爭導致 NPE
        NvConnectionListener listener = connectionListener;
        if (listener != null) {
            listener.setControllerLED(controllerNumber, r, g, b);
        }
    }

    // §SC-HID: invoked by the native connection listener (callbacks.c) when the
    // host relays a Steam feature op to the real Steam Controller. May be called
    // on an arbitrary native callback thread.
    public static void scHidFeatureRequest(byte reportId, byte op, byte seq, byte[] query, byte queryLen) {
        ScHidFeatureRequestHandler handler = scHidFeatureRequestHandler.get();
        if (handler != null) {
            handler.onScHidFeatureRequest(reportId, op, seq, query, queryLen);
        }
    }

    public static void setScHidFeatureRequestHandler(ScHidFeatureRequestHandler handler) {
        scHidFeatureRequestHandler.set(handler);
    }

    // Clears the handler only if it is still the given one, so a stale driver
    // shutting down late can't unregister its replacement.
    public static void clearScHidFeatureRequestHandler(ScHidFeatureRequestHandler handler) {
        // §REVIEW-1104：以 compareAndSet 確保原子性，只有目前 slot 仍為該 handler 時才清為 null，避免清掉後進 handler
        if (handler != null) {
            scHidFeatureRequestHandler.compareAndSet(handler, null);

        }
    }

    public static void setupBridge(VideoDecoderRenderer videoRenderer, AudioRenderer audioRenderer, NvConnectionListener connectionListener) {
        MoonBridge.videoRenderer = videoRenderer;
        MoonBridge.audioRenderer = audioRenderer;
        MoonBridge.connectionListener = connectionListener;
        stageFailureReported = false;
        // §REVIEW-1104：每次新連線初始化時先將 native 殘留的 LocalControlPort 歸零，避免跳過 NAT 打洞時沿用上一場舊 port
        resetLocalControlPort();
    }

    public static void cleanupBridge() {
        MoonBridge.videoRenderer = null;
        MoonBridge.audioRenderer = null;
        MoonBridge.connectionListener = null;
    }

    // VipleStream §Q: inject network interfaces into native MPQUIC layer.
    // Must be called BEFORE startConnection() so QUIC subflows can be created.
    // names: interface names (wlan0, rmnet0, etc.)
    // types: NetworkCapabilities.TRANSPORT_* values (1=WIFI, 0=CELLULAR, 3=ETHERNET)
    // families: AF_INET (2) or AF_INET6 (10) for each interface
    // addrs: raw IP address bytes (4 bytes for IPv4, 16 for IPv6)
    // §CELL-BIND: netHandles = Network.getNetworkHandle() per entry (0 when unavailable),
    // metered = true when the network has no NET_CAPABILITY_NOT_METERED.
    public static native void setNetInterfaces(String[] names, int[] types,
                                                int[] families, byte[][] addrs,
                                                long[] netHandles, boolean[] metered);

    // VipleStream §Q Phase 5 (5f): set the 0-RTT ticket store file.
    // picoquic auto-loads cached tickets at quicConnect() and auto-saves new
    // ones at disconnect, keyed by SNI — one file holds tickets for every
    // server. Path should be inside Context.getFilesDir() (per-user, sandboxed).
    // Pass null or empty to disable 0-RTT. Must be called BEFORE startConnection.
    public static native void setQuicTicketStorePath(String path);

    // §REVIEW-1213 H4：host 的 QUIC 憑證指紋（/launch、/resume 回應的 <VipleStreamQuicCertSha256>）。
    // null 或空字串＝host 沒給（舊 host），不驗證；有給就一定要對上，對不上 startConnection 失敗、不退回 UDP。
    // 每一場在 startConnection 之前都要呼叫（startConnection 用完就清掉）。
    public static native void setQuicPeerCertSha256(String hex);

    // §Q-DUP：host 同意每條路各送一份時為 true（每一場在 startConnection 之前都要呼叫，開或關）。
    public static native void setQuicDup(boolean quicDup);

    // §Q-DUP-INPUT：host 另同意輸入也逐路徑複製（回 <VipleStreamQuicDupInput>1）時為 true。
    public static native void setQuicDupInput(boolean quicDupInput);

    // §Q-PUNCH：host 另同意加開路徑打洞（回 <VipleStreamQuicPunch>1）時為 true。
    public static native void setQuicPunch(boolean quicPunch);

    // §CELL-CAP：計量路徑每場位元組上限（0＝不限）。要在 startConnection 之前呼叫（每一場都要設）。
    public static native void setQuicMeteredCapBytes(long capBytes);

    // §LAT-2D：相對滑鼠改送累計位移封包（SS_MOUSE_MOVE_REL_CUM_MAGIC）。只有 host 的 <VipleStreamInput> bit 0
    // 有設才可以開；要在 startConnection 之前呼叫，而且每一場都要設（開或關）。
    public static native void setRelativeMouseCumulative(boolean cumulative);

    // §CLIENT-CURSOR：host 在 /launch、/resume 回應帶 <VipleStreamClientCursor>1 時為 true。
    // 要在 startConnection 之前呼叫，而且每一場都要設（開或關）；VR 場次一律 false。
    public static native void setClientCursor(boolean clientCursor);

    public static native int startConnection(String address, String appVersion, String gfeVersion,
                                              String rtspSessionUrl, int serverCodecModeSupport,
                                              int width, int height, int fps,
                                              int bitrate, int packetSize, int streamingRemotely,
                                              int audioConfiguration, int supportedVideoFormats,
                                              int clientRefreshRateX100,
                                              byte[] riAesKey, byte[] riAesIv,
                                              int videoCapabilities,
                                              int colorSpace, int colorRange,
                                              boolean enableMpQuic, int mpQuicScheduler,
                                              int mpQuicPort,
                                              boolean autoAdjustBitrate,
                                              int vrFlags);

    // §QUEST-VR：這一場 common-c 實際用的 VIPLE_VR_SF_*。一般 session 為 0。
    public static native int getVrFlags();

    // §EXT-DISPLAY：要求 host 送一張 IDR。只在串流中呼叫。
    public static native void requestIdrFrame();

    // §FRUC-FULLFPS-ANDROID：請 host 改送這個幀率（0x5504 FPS change，host 接受 10～360）。只在串流中呼叫，
    // 補幀在 /launch 之後才建立失敗時用來改回全幀。
    public static native void requestFpsChange(int fps);

    // VipleStream: client-side NAT hole punch. Must be called BEFORE startConnection()
    // so LocalControlPort is set when ENet binds. Returns 0 on success, negative on failure.
    public static native int holePunch(String serverAddr, int serverPort,
                                       byte[] serverUuid, byte[] clientUuid,
                                       int timeoutMs);

    // VipleStream: diagnostic — returns the local UDP port bound by holePunch()
    // (same port ENet will bind to). 0 = punch not yet performed.
    public static native int getLocalControlPort();

    // §REVIEW-1104：跳過 NAT 打洞時供 Java 端將 native 殘留的 LocalControlPort 歸零，避免 ENet socket 綁死舊 port
    public static native void resetLocalControlPort();

    public static native void stopConnection();

    public static native void interruptConnection();

    public static native void sendMouseMove(short deltaX, short deltaY);

    public static native void sendMousePosition(short x, short y, short referenceWidth, short referenceHeight);

    // §CLIENT-CURSOR：告訴主機影像裡要不要畫游標（0x5517）。true＝本機指標已經在顯示。
    // 只在串流中呼叫；回 0＝已送出，負值＝這一場沒協商到或通道送不出去。
    public static native int sendClientCursorDraw(boolean clientDraws);

    public static native void sendMouseMoveAsMousePosition(short deltaX, short deltaY, short referenceWidth, short referenceHeight);

    public static native void sendMouseButton(byte buttonEvent, byte mouseButton);

    public static native void sendMultiControllerInput(short controllerNumber,
                                    short activeGamepadMask, int buttonFlags,
                                    byte leftTrigger, byte rightTrigger,
                                    short leftStickX, short leftStickY,
                                    short rightStickX, short rightStickY);

    public static native int sendTouchEvent(byte eventType, int pointerId, float x, float y, float pressure,
                                            float contactAreaMajor, float contactAreaMinor, short rotation);

    public static native int sendPenEvent(byte eventType, byte toolType, byte penButtons, float x, float y,
                                          float pressure, float contactAreaMajor, float contactAreaMinor,
                                          short rotation, byte tilt);

    public static native int sendControllerArrivalEvent(byte controllerNumber, short activeGamepadMask, byte type, int supportedButtonFlags, short capabilities);

    public static native int sendControllerTouchEvent(byte controllerNumber, byte eventType, int pointerId, float x, float y, float pressure);

    public static native int sendControllerMotionEvent(byte controllerNumber, byte motionType, float x, float y, float z);

    public static native int sendControllerBatteryEvent(byte controllerNumber, byte batteryState, byte batteryPercentage);

    // §SC-HID: send a raw Steam Controller HID input report to the host.
    // data must be exactly 64 bytes (zero-padded by the caller).
    public static native int sendScHidInputReport(byte[] data);

    // §SC-HID Phase 2C: send the real SC's 64-byte feature report response back
    // to the host. seq echoes the cookie from scHidFeatureRequest().
    public static native int sendScHidFeatureReport(byte seq, byte reportId, byte[] data);

    public static native void sendKeyboardInput(short keyMap, byte keyDirection, byte modifier, byte flags);

    public static native void sendMouseHighResScroll(short scrollAmount);

    public static native void sendMouseHighResHScroll(short scrollAmount);

    public static native void sendUtf8Text(String text);

    public static native String getStageName(int stage);

    public static native String findExternalAddressIP4(String stunHostName, int stunPort);

    public static native int getPendingAudioDuration();

    public static native int getPendingVideoFrames();

    public static native int testClientConnectivity(String testServerHostName, int referencePort, int testFlags);

    public static native int getPortFlagsFromStage(int stage);

    public static native int getPortFlagsFromTerminationErrorCode(int errorCode);

    public static native String stringifyPortFlags(int portFlags, String separator);

    // The RTT is in the top 32 bits, and the RTT variance is in the bottom 32 bits
    public static native long getEstimatedRttInfo();

    public static native String getLaunchUrlQueryParameters();

    public static native byte guessControllerType(int vendorId, int productId);

    public static native boolean guessControllerHasPaddles(int vendorId, int productId);

    public static native boolean guessControllerHasShareButton(int vendorId, int productId);

    public static native void init();

    // VipleStream PyroWave Vulkan GPU decoder JNI entry points
    public static native boolean isPyroWaveSupported();
    public static native int pyroWaveInit(Object surface, int videoFormat, int width, int height, int colorSpace, int colorRange);
    public static native int pyroWaveDecodeAndRender(byte[] data, int length, int frameType);
    public static native void pyroWaveCleanup();
}
