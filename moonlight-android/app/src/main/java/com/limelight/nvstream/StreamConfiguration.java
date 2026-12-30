package com.limelight.nvstream;

import com.limelight.nvstream.http.NvApp;
import com.limelight.nvstream.jni.MoonBridge;
import com.limelight.nvstream.vr.VrLaunchConfig;

public class StreamConfiguration {
    public static final int INVALID_APP_ID = 0;

    public static final int STREAM_CFG_LOCAL = 0;
    public static final int STREAM_CFG_REMOTE = 1;
    public static final int STREAM_CFG_AUTO = 2;
    
    private NvApp app;
    private int width, height;
    private int refreshRate;
    private int launchRefreshRate;
    private int clientRefreshRateX100;
    private int bitrate;
    private boolean sops;
    private boolean enableAdaptiveResolution;
    private boolean playLocalAudio;
    private int maxPacketSize;
    private int remote;
    private MoonBridge.AudioConfiguration audioConfiguration;
    private int supportedVideoFormats;
    private int attachedGamepadMask;
    private int encryptionFlags;
    private int colorRange;
    private int colorSpace;
    private boolean persistGamepadsAfterDisconnect;
    private boolean enableMpQuic;
    private int mpQuicScheduler;
    private int mpQuicPort = 48010;
    private int meteredCapMb = 500;  // §CELL-CAP：行動網路每場上限（MB），0＝不限
    private boolean autoAdjustBitrate = true;
    // §CLIENT-CURSOR：使用者設定，這場要不要在 /launch、/resume 提 clientCursor=1。VR 場次一律不提（由 NvHTTP／NvConnection 擋）。
    private boolean clientCursor;

    // §FLAT-FRUC-SRV：這一場打算補幀（/launch 帶 flatFrucSrv=1），上面的幀率是砍過的
    private boolean frucServerAssist;
    // 不補幀時要的幀率；0＝幀率沒有因為補幀砍過
    private int fullRefreshRate;
    private int fullClientRefreshRateX100;
    // 這一場預期的編碼：0＝H.264、1＝HEVC、2＝AV1。server 只拒絕不在這三個值裡的數字；實際包裝看協商出來的格式。
    private int frucServerAssistCodec;
    // §FRUC-3X-HOSTFPS：這一場要的補幀倍率（2 或 3）；主機選顯示器更新率時用
    private int frucServerAssistRatio = 2;
    // §QUEST-VR：null 才是一般 session。非 null 就會把 vr* 接到 /launch，沒有 session 回應就失敗，不降成平面。
    private VrLaunchConfig vrLaunch;

    public static class Builder {
        private StreamConfiguration config = new StreamConfiguration();
        
        public StreamConfiguration.Builder setApp(NvApp app) {
            config.app = app;
            return this;
        }
        
        public StreamConfiguration.Builder setRemoteConfiguration(int remote) {
            config.remote = remote;
            return this;
        }
        
        public StreamConfiguration.Builder setResolution(int width, int height) {
            config.width = width;
            config.height = height;
            return this;
        }
        
        public StreamConfiguration.Builder setRefreshRate(int refreshRate) {
            config.refreshRate = refreshRate;
            return this;
        }

        public StreamConfiguration.Builder setLaunchRefreshRate(int refreshRate) {
            config.launchRefreshRate = refreshRate;
            return this;
        }
        
        public StreamConfiguration.Builder setBitrate(int bitrate) {
            config.bitrate = bitrate;
            return this;
        }
        
        public StreamConfiguration.Builder setEnableSops(boolean enable) {
            config.sops = enable;
            return this;
        }
        
        public StreamConfiguration.Builder enableAdaptiveResolution(boolean enable) {
            config.enableAdaptiveResolution = enable;
            return this;
        }
        
        public StreamConfiguration.Builder enableLocalAudioPlayback(boolean enable) {
            config.playLocalAudio = enable;
            return this;
        }
        
        public StreamConfiguration.Builder setMaxPacketSize(int maxPacketSize) {
            config.maxPacketSize = maxPacketSize;
            return this;
        }

        public StreamConfiguration.Builder setAttachedGamepadMask(int attachedGamepadMask) {
            config.attachedGamepadMask = attachedGamepadMask;
            return this;
        }

        public StreamConfiguration.Builder setAttachedGamepadMaskByCount(int gamepadCount) {
            config.attachedGamepadMask = 0;
            for (int i = 0; i < 4; i++) {
                if (gamepadCount > i) {
                    config.attachedGamepadMask |= 1 << i;
                }
            }
            return this;
        }

        public StreamConfiguration.Builder setPersistGamepadsAfterDisconnect(boolean value) {
            config.persistGamepadsAfterDisconnect = value;
            return this;
        }

        public StreamConfiguration.Builder setClientRefreshRateX100(int refreshRateX100) {
            config.clientRefreshRateX100 = refreshRateX100;
            return this;
        }

        public StreamConfiguration.Builder setAudioConfiguration(MoonBridge.AudioConfiguration audioConfig) {
            config.audioConfiguration = audioConfig;
            return this;
        }
        
        public StreamConfiguration.Builder setSupportedVideoFormats(int supportedVideoFormats) {
            config.supportedVideoFormats = supportedVideoFormats;
            return this;
        }

        public StreamConfiguration.Builder setColorRange(int colorRange) {
            config.colorRange = colorRange;
            return this;
        }

        public StreamConfiguration.Builder setColorSpace(int colorSpace) {
            config.colorSpace = colorSpace;
            return this;
        }

        public StreamConfiguration.Builder setMpQuic(boolean enable, int scheduler) {
            config.enableMpQuic = enable;
            config.mpQuicScheduler = scheduler;
            return this;
        }

        // §CELL-CAP
        public StreamConfiguration.Builder setMeteredCapMb(int meteredCapMb) {
            config.meteredCapMb = meteredCapMb;
            return this;
        }

        public StreamConfiguration.Builder setAutoAdjustBitrate(boolean enable) {
            config.autoAdjustBitrate = enable;
            return this;
        }

        // §CLIENT-CURSOR
        public StreamConfiguration.Builder setClientCursor(boolean enable) {
            config.clientCursor = enable;
            return this;
        }

        // §FLAT-FRUC-SRV：這一場打算補幀時為 true（/launch 會帶 flatFrucSrv=1）；要一起給 setFullFrameRate
        public StreamConfiguration.Builder setFrucServerAssist(boolean enable) {
            config.frucServerAssist = enable;
            return this;
        }

        public StreamConfiguration.Builder setFullFrameRate(int fps, int clientRefreshRateX100) {
            config.fullRefreshRate = fps;
            config.fullClientRefreshRateX100 = clientRefreshRateX100;
            return this;
        }

        public StreamConfiguration.Builder setFrucServerAssistCodec(int codec) {
            config.frucServerAssistCodec = codec;
            return this;
        }

        public StreamConfiguration.Builder setFrucServerAssistRatio(int ratio) {
            config.frucServerAssistRatio = ratio;
            return this;
        }

        // §QUEST-VR
        public StreamConfiguration.Builder setVrLaunch(VrLaunchConfig vrLaunch) {
            config.vrLaunch = vrLaunch;
            return this;
        }

        public StreamConfiguration build() {
            return config;
        }
    }
    
    private StreamConfiguration() {
        // Set default attributes
        this.app = new NvApp("Steam");
        this.width = 1280;
        this.height = 720;
        this.refreshRate = 60;
        this.launchRefreshRate = 60;
        this.bitrate = 10000;
        this.maxPacketSize = 1024;
        this.remote = STREAM_CFG_AUTO;
        this.sops = true;
        this.enableAdaptiveResolution = false;
        this.audioConfiguration = MoonBridge.AUDIO_CONFIGURATION_STEREO;
        this.supportedVideoFormats = MoonBridge.VIDEO_FORMAT_H264;
        this.attachedGamepadMask = 0;
    }
    
    public int getWidth() {
        return width;
    }
    
    public int getHeight() {
        return height;
    }
    
    public int getRefreshRate() {
        return refreshRate;
    }

    public int getLaunchRefreshRate() {
        return launchRefreshRate;
    }
    
    public int getBitrate() {
        return bitrate;
    }
    
    public int getMaxPacketSize() {
        return maxPacketSize;
    }

    public NvApp getApp() {
        return app;
    }
    
    public boolean getSops() {
        return sops;
    }
    
    public boolean getAdaptiveResolutionEnabled() {
        return enableAdaptiveResolution;
    }
    
    public boolean getPlayLocalAudio() {
        return playLocalAudio;
    }
    
    public int getRemote() {
        return remote;
    }

    public MoonBridge.AudioConfiguration getAudioConfiguration() {
        return audioConfiguration;
    }
    
    public int getSupportedVideoFormats() {
        return supportedVideoFormats;
    }

    public int getAttachedGamepadMask() {
        return attachedGamepadMask;
    }

    public boolean getPersistGamepadsAfterDisconnect() {
        return persistGamepadsAfterDisconnect;
    }

    public int getClientRefreshRateX100() {
        return clientRefreshRateX100;
    }

    public int getColorRange() {
        return colorRange;
    }

    public int getColorSpace() {
        return colorSpace;
    }

    public boolean getMpQuicEnabled() {
        return enableMpQuic;
    }

    // §FLAT-FRUC-SRV：這一場打算補幀，/launch 要帶要求
    public boolean getFrucServerAssist() {
        return frucServerAssist;
    }

    /**
     * 補不了：把幀率改回完整的，這一場不再要求補幀。實際幀率在 RTSP 才送，所以 /launch 之後改也來得及。
     * 只由連線執行緒呼叫。回傳改完的幀率。
     */
    public int useFullFrameRate() {
        frucServerAssist = false;
        if (fullRefreshRate > 0) {
            refreshRate = fullRefreshRate;
            launchRefreshRate = fullRefreshRate;
            clientRefreshRateX100 = fullClientRefreshRateX100;
        }
        return refreshRate;
    }

    public int getFrucServerAssistCodec() {
        return frucServerAssistCodec;
    }

    public int getFrucServerAssistRatio() {
        return frucServerAssistRatio;
    }

    public boolean getAutoAdjustBitrate() {
        return autoAdjustBitrate;
    }

    // §CLIENT-CURSOR：這場要不要提 clientCursor=1（不是協商結果；結果看 ConnectionContext.clientCursor）
    public boolean getClientCursor() {
        return clientCursor;
    }

    public int getMpQuicScheduler() {
        return mpQuicScheduler;
    }

    // §CELL-CAP
    public int getMeteredCapMb() {
        return meteredCapMb;
    }

    public int getMpQuicPort() {
        return mpQuicPort;
    }

    // §QUEST-VR
    public VrLaunchConfig getVrLaunch() {
        return vrLaunch;
    }
}
