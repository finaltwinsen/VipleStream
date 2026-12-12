package com.limelight.utils;

/**
 * §VR-LAUNCH：Android 端的「這個遊戲要用 VR 還是平面開」決策。
 *
 * <p>規則照抄頭盔版 moonlight-qt 的 AppView.qml {@code decidePlayMode()}：
 * 只處理種類、是否接續、上次開法、這台裝置有沒有 VR 顯示裝置、主機能不能串 VR；
 * 不含任何 Android API，方便 JVM 單元測試。</p>
 *
 * <p>VR 顯示裝置是 Android 多出來的一維：Quest 頭盔本身、手機接著的眼鏡、都沒有。
 * 沒有 VR 顯示裝置時，VR-only 一律 BLOCKED（不送啟動請求），optional 直接平面開。</p>
 */
public final class VrLaunchPolicy {
    /** VipleVr.h VIPLE_VR_SERVER_CAP_PCVR。只有 Windows server 會設。 */
    public static final int SERVER_CAP_PCVR = 0x02;
    /** VipleVr.h VIPLE_VR_PROTO_VERSION。 */
    public static final int VR_PROTO_VERSION = 1;

    public enum Kind {
        ONLY,
        OPTIONAL,
        FLAT
    }

    public enum VrDisplay {
        /** 在 VR 頭盔上執行（QuestSupport.isQuest）。 */
        QUEST,
        /** 手機接著能顯示 VR 的眼鏡（GlassesVrLaunch.canShowMenu／啟動當下重掃）。 */
        GLASSES,
        /** 都沒有。 */
        NONE
    }

    public enum HostVr {
        OK,
        NO_PCVR,
        RELAY_ONLY,
        OFFLINE
    }

    public enum LastMode {
        UNKNOWN,
        VR,
        FLAT
    }

    public enum Decision {
        VR,
        FLAT,
        ASK,
        BLOCKED
    }

    public enum Reason {
        NONE,
        NO_VR_DISPLAY,
        HOST_NO_PCVR,
        HOST_RELAY_ONLY,
        HOST_OFFLINE
    }

    public static final class Result {
        public final Decision decision;
        public final Reason reason;

        Result(Decision decision, Reason reason) {
            this.decision = decision;
            this.reason = reason;
        }

        public boolean isBlocked() {
            return decision == Decision.BLOCKED;
        }
    }

    private VrLaunchPolicy() {
    }

    /**
     * §VR-UNIFY：解析 server 的 VrKind。認不得或沒有欄位時，
     * IsVr＝1 當 optional、其餘 flat（舊 server 的相容規則）。
     */
    public static Kind kindOf(boolean isVr, String vrKind) {
        if ("only".equals(vrKind)) {
            return Kind.ONLY;
        }
        if ("optional".equals(vrKind)) {
            return Kind.OPTIONAL;
        }
        if ("flat".equals(vrKind)) {
            return Kind.FLAT;
        }
        return isVr ? Kind.OPTIONAL : Kind.FLAT;
    }

    /**
     * 主機現在能不能串 VR。判斷順序照 moonlight-qt AppModel::vrUnavailableReason：
     * 先看 PCVR 能力與協定版本，再看是不是只能經 relay，最後才看是否在線。
     */
    public static HostVr hostVr(int vipleStreamVr, int vipleStreamVrProto,
                                boolean onlineViaRelay, boolean online, boolean hasActiveAddress) {
        if ((vipleStreamVr & SERVER_CAP_PCVR) == 0 || vipleStreamVrProto < VR_PROTO_VERSION) {
            return HostVr.NO_PCVR;
        }
        if (onlineViaRelay) {
            return HostVr.RELAY_ONLY;
        }
        if (!online || !hasActiveAddress) {
            return HostVr.OFFLINE;
        }
        return HostVr.OK;
    }

    /**
     * 集中決策。回傳的 reason 只在 BLOCKED 時有意義。
     *
     * <ul>
     *   <li>only：有 VR 顯示裝置且主機可串 VR → VR；否則 BLOCKED（不送啟動）。</li>
     *   <li>optional：接續時看上次開法（VR／平面，記不得就再問）；否則能串 VR 就 ASK，
     *       不能就直接 FLAT。</li>
     *   <li>flat：永遠 FLAT。</li>
     * </ul>
     */
    public static Result decide(Kind kind, boolean resuming, LastMode lastMode,
                                VrDisplay vrDisplay, HostVr hostVr) {
        if (kind == Kind.FLAT) {
            return new Result(Decision.FLAT, Reason.NONE);
        }

        boolean hasDisplay = vrDisplay != null && vrDisplay != VrDisplay.NONE;
        boolean hostOk = hostVr == HostVr.OK;
        boolean canVr = hasDisplay && hostOk;

        if (kind == Kind.ONLY) {
            // 沒有顯示裝置優先講「需要眼鏡／頭盔」，這是最常見、使用者能自己處理的原因。
            if (!hasDisplay) {
                return new Result(Decision.BLOCKED, Reason.NO_VR_DISPLAY);
            }
            if (!hostOk) {
                return new Result(Decision.BLOCKED, hostReason(hostVr));
            }
            return new Result(Decision.VR, Reason.NONE);
        }

        // optional
        if (resuming) {
            if (lastMode == LastMode.VR) {
                // 上次用 VR 開：現在還能 VR 就照舊，不能就退回平面（optional 允許平面）。
                return new Result(canVr ? Decision.VR : Decision.FLAT, Reason.NONE);
            }
            if (lastMode == LastMode.FLAT) {
                return new Result(Decision.FLAT, Reason.NONE);
            }
            // 記不得上次用哪種：能 VR 就再問一次，不能就直接平面。
        }
        return new Result(canVr ? Decision.ASK : Decision.FLAT, Reason.NONE);
    }

    private static Reason hostReason(HostVr hostVr) {
        if (hostVr == HostVr.NO_PCVR) {
            return Reason.HOST_NO_PCVR;
        }
        if (hostVr == HostVr.RELAY_ONLY) {
            return Reason.HOST_RELAY_ONLY;
        }
        return Reason.HOST_OFFLINE;
    }

    public static String kindTag(Kind kind) {
        switch (kind) {
            case ONLY:
                return "only";
            case OPTIONAL:
                return "optional";
            default:
                return "flat";
        }
    }

    public static String displayTag(VrDisplay display) {
        switch (display) {
            case QUEST:
                return "quest";
            case GLASSES:
                return "glasses";
            default:
                return "none";
        }
    }

    public static String hostVrTag(HostVr hostVr) {
        switch (hostVr) {
            case OK:
                return "ok";
            case NO_PCVR:
                return "no_pcvr";
            case RELAY_ONLY:
                return "relay_only";
            default:
                return "offline";
        }
    }

    public static String decisionTag(Decision decision) {
        switch (decision) {
            case VR:
                return "vr";
            case FLAT:
                return "flat";
            case ASK:
                return "ask";
            default:
                return "blocked";
        }
    }
}
