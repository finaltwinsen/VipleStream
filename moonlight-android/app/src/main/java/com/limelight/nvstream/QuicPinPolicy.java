package com.limelight.nvstream;

/**
 * §QUIC-PIN（T59）：主機在 /launch、/resume 回應給的 QUIC 憑證指紋，什麼通道上拿到的可以採信。
 *
 * <p>直連走已配對的雙向 TLS，一定可信；經中繼時只有驗證過的 wss（RelayTls 的系統信任或釘選）才可信。
 * relay PSK 不算：它只驗證註冊的身分，明文 ws 上的人照樣能改回應裡的指紋。
 * 規則與 moonlight-common-c 的 QuicCertPin.h（quicPinChannel／quicPinChannelTrusted）一致。
 */
public final class QuicPinPolicy {
    private QuicPinPolicy() {}

    public static boolean channelTrusted(boolean viaRelay, boolean relayTlsVerified) {
        if (!viaRelay) {
            return true;
        }
        return relayTlsVerified;
    }

    /** 回應裡的指紋（未修剪）能不能拿來設給 common-c；沒有指紋或通道未驗證都回 null。 */
    public static String selectPin(String offeredPin, boolean viaRelay, boolean relayTlsVerified) {
        if (offeredPin == null) {
            return null;
        }
        String trimmed = offeredPin.trim();
        if (trimmed.isEmpty()) {
            return null;
        }
        return channelTrusted(viaRelay, relayTlsVerified) ? trimmed : null;
    }
}
