package com.limelight.nvstream.http;

import com.limelight.LimeLog;
import com.limelight.binding.video.FlatMvStore;
import com.limelight.binding.video.FrucSession;

/**
 * §FLAT-FRUC-SRV：平面串流的補幀在 /launch、/resume 怎麼談。直連（NvHTTP）與中繼（NvConnection）共用，
 * 以前中繼沒有帶要求，從外面連回家的場次就一直沒有主機協力。
 * 只吃基本型別，單元測試見 FlatFrucLaunchTest。
 */
public final class FlatFrucLaunch {
    /** /launch、/resume 回應的元素。 */
    public static final String ANSWER_TAG = "VipleStreamFlatFrucSrv";
    public static final String REASON_TAG = "VipleStreamFlatFrucSrvReason";

    private FlatFrucLaunch() {
    }

    /**
     * 送 /launch 之前就看得出來這台主機不能補幀的原因；None＝可以試。
     * 不能補的場次要在這時改成全幀，/launch 的 mode 才會是完整的幀率。
     */
    public static FrucSession.Reason blocker(boolean viplePeer, String hostVersion, int hostCaps) {
        // 先看版本：太舊的主機更新就能用，講「不支援」會讓人以為沒救
        if (viplePeer && !HostVersion.canChangeRateMidStream(hostVersion)) {
            return FrucSession.Reason.HostTooOld;
        }
        return supported(hostCaps) ? FrucSession.Reason.None : FrucSession.Reason.HostUnsupported;
    }

    /** 這一次 /launch、/resume 要不要帶補幀的要求。VR 場次有自己的一套，不帶。 */
    public static boolean shouldAsk(boolean vrLaunch, boolean planned, int hostCaps) {
        return planned && !vrLaunch && supported(hostCaps);
    }

    /** 接在 /launch、/resume 後面的參數；沒有要求就是空字串。 */
    public static String query(boolean asked, int codec, int ratio) {
        return asked ? "&flatFrucSrv=1&flatFrucSrvCodec=" + codec + "&flatFrucSrvRatio=" + ratio : "";
    }

    /** 主機的回覆：沒回（舊主機）或不是 1 都是拒絕。reason 是主機給的短字，可為空。 */
    public static void readAnswer(String answer, String reason, int codec, int hostCaps) {
        final boolean accepted = "1".equals(answer);
        FlatMvStore.markNegotiated(accepted, reason);
        LimeLog.info("[VIPLE-FRUC-SRV] negotiated=" + accepted + " codec=" + codec
                + " caps=0x" + Integer.toHexString(hostCaps)
                + (reason == null || reason.isEmpty() ? "" : " reason=" + reason));
    }

    private static boolean supported(int hostCaps) {
        return (hostCaps & FlatMvStore.SERVER_CAP_FLAT_FRUC_SRV) != 0;
    }
}
