package com.limelight.utils;

import org.junit.Assert;
import org.junit.Test;

/**
 * §VR-LAUNCH：VrLaunchPolicy 的 JVM 單元測試。
 * 三種 kind × 三種 VR 顯示裝置 × 接續與否 × 主機能不能串 VR 都跑過一輪，
 * 另外把舊 server 的 VrKind fallback 與主機原因的優先序釘住。
 */
public class VrLaunchPolicyTest {
    private static final VrLaunchPolicy.Kind[] KINDS = {
            VrLaunchPolicy.Kind.ONLY,
            VrLaunchPolicy.Kind.OPTIONAL,
            VrLaunchPolicy.Kind.FLAT
    };
    private static final VrLaunchPolicy.VrDisplay[] DISPLAYS = {
            VrLaunchPolicy.VrDisplay.QUEST,
            VrLaunchPolicy.VrDisplay.GLASSES,
            VrLaunchPolicy.VrDisplay.NONE
    };
    private static final VrLaunchPolicy.HostVr[] HOSTS = {
            VrLaunchPolicy.HostVr.OK,
            VrLaunchPolicy.HostVr.NO_PCVR,
            VrLaunchPolicy.HostVr.RELAY_ONLY,
            VrLaunchPolicy.HostVr.OFFLINE
    };
    private static final VrLaunchPolicy.LastMode[] LASTS = {
            VrLaunchPolicy.LastMode.UNKNOWN,
            VrLaunchPolicy.LastMode.VR,
            VrLaunchPolicy.LastMode.FLAT
    };

    @Test
    public void fullMatrixMatchesTheFrameRules() {
        for (VrLaunchPolicy.Kind kind : KINDS) {
            for (VrLaunchPolicy.VrDisplay display : DISPLAYS) {
                for (boolean resuming : new boolean[]{false, true}) {
                    for (VrLaunchPolicy.HostVr host : HOSTS) {
                        for (VrLaunchPolicy.LastMode last : LASTS) {
                            VrLaunchPolicy.Result result =
                                    VrLaunchPolicy.decide(kind, resuming, last, display, host);
                            String where = "kind=" + kind + " display=" + display
                                    + " resume=" + resuming + " host=" + host + " last=" + last;

                            if (kind == VrLaunchPolicy.Kind.FLAT) {
                                assertResult(result, VrLaunchPolicy.Decision.FLAT,
                                        VrLaunchPolicy.Reason.NONE, where);
                            }
                            else if (kind == VrLaunchPolicy.Kind.ONLY) {
                                if (display == VrLaunchPolicy.VrDisplay.NONE) {
                                    // 沒有顯示裝置：不論主機狀態、接續與否都只顯示原因。
                                    assertResult(result, VrLaunchPolicy.Decision.BLOCKED,
                                            VrLaunchPolicy.Reason.NO_VR_DISPLAY, where);
                                }
                                else if (host != VrLaunchPolicy.HostVr.OK) {
                                    assertResult(result, VrLaunchPolicy.Decision.BLOCKED,
                                            expectedHostReason(host), where);
                                }
                                else {
                                    // 有顯示裝置且主機可串 VR：只有 VR，不問。
                                    assertResult(result, VrLaunchPolicy.Decision.VR,
                                            VrLaunchPolicy.Reason.NONE, where);
                                }
                            }
                            else {
                                // optional：只要不能串 VR 就平面（包括接續時上次是 VR）。
                                boolean canVr = display != VrLaunchPolicy.VrDisplay.NONE
                                        && host == VrLaunchPolicy.HostVr.OK;
                                if (!canVr) {
                                    assertResult(result, VrLaunchPolicy.Decision.FLAT,
                                            VrLaunchPolicy.Reason.NONE, where);
                                }
                                else if (!resuming) {
                                    assertResult(result, VrLaunchPolicy.Decision.ASK,
                                            VrLaunchPolicy.Reason.NONE, where);
                                }
                                else if (last == VrLaunchPolicy.LastMode.VR) {
                                    assertResult(result, VrLaunchPolicy.Decision.VR,
                                            VrLaunchPolicy.Reason.NONE, where);
                                }
                                else if (last == VrLaunchPolicy.LastMode.FLAT) {
                                    assertResult(result, VrLaunchPolicy.Decision.FLAT,
                                            VrLaunchPolicy.Reason.NONE, where);
                                }
                                else {
                                    // 記不得上次開法就再問一次。
                                    assertResult(result, VrLaunchPolicy.Decision.ASK,
                                            VrLaunchPolicy.Reason.NONE, where);
                                }
                            }
                        }
                    }
                }
            }
        }
    }

    @Test
    public void onlyOnPhoneWithoutGlassesShowsDisplayReasonEvenIfHostCannotVr() {
        // 顯示裝置的原因優先：沒接眼鏡的手機點 VR-only，先講「需要眼鏡／頭盔」。
        VrLaunchPolicy.Result result = VrLaunchPolicy.decide(
                VrLaunchPolicy.Kind.ONLY, false, VrLaunchPolicy.LastMode.UNKNOWN,
                VrLaunchPolicy.VrDisplay.NONE, VrLaunchPolicy.HostVr.NO_PCVR);
        assertResult(result, VrLaunchPolicy.Decision.BLOCKED,
                VrLaunchPolicy.Reason.NO_VR_DISPLAY, "only/no-display/no-pcvr");
    }

    @Test
    public void optionalWithoutDisplayNeverAsks() {
        for (VrLaunchPolicy.HostVr host : HOSTS) {
            for (boolean resuming : new boolean[]{false, true}) {
                VrLaunchPolicy.Result result = VrLaunchPolicy.decide(
                        VrLaunchPolicy.Kind.OPTIONAL, resuming, VrLaunchPolicy.LastMode.UNKNOWN,
                        VrLaunchPolicy.VrDisplay.NONE, host);
                assertResult(result, VrLaunchPolicy.Decision.FLAT,
                        VrLaunchPolicy.Reason.NONE, "optional/no-display host=" + host);
            }
        }
    }

    @Test
    public void oldServerKindFallbackUsesIsVr() {
        Assert.assertEquals(VrLaunchPolicy.Kind.ONLY,
                VrLaunchPolicy.kindOf(false, "only"));
        Assert.assertEquals(VrLaunchPolicy.Kind.OPTIONAL,
                VrLaunchPolicy.kindOf(false, "optional"));
        Assert.assertEquals(VrLaunchPolicy.Kind.FLAT,
                VrLaunchPolicy.kindOf(true, "flat"));
        // 舊 server 沒有 VrKind：IsVr＝1 當 optional，其餘 flat。
        Assert.assertEquals(VrLaunchPolicy.Kind.OPTIONAL,
                VrLaunchPolicy.kindOf(true, null));
        Assert.assertEquals(VrLaunchPolicy.Kind.OPTIONAL,
                VrLaunchPolicy.kindOf(true, ""));
        Assert.assertEquals(VrLaunchPolicy.Kind.FLAT,
                VrLaunchPolicy.kindOf(false, null));
        // 認不得的值也不能當成 VR-only。
        Assert.assertEquals(VrLaunchPolicy.Kind.FLAT,
                VrLaunchPolicy.kindOf(false, "something-new"));
    }

    @Test
    public void hostVrChecksPcvrThenRelayThenOnline() {
        Assert.assertEquals(VrLaunchPolicy.HostVr.OK, VrLaunchPolicy.hostVr(
                VrLaunchPolicy.SERVER_CAP_PCVR, VrLaunchPolicy.VR_PROTO_VERSION,
                false, true, true));
        // 沒有 PCVR 能力，即使其他條件都成立也不行。
        Assert.assertEquals(VrLaunchPolicy.HostVr.NO_PCVR, VrLaunchPolicy.hostVr(
                0, VrLaunchPolicy.VR_PROTO_VERSION, false, true, true));
        // 協定版本太舊。
        Assert.assertEquals(VrLaunchPolicy.HostVr.NO_PCVR, VrLaunchPolicy.hostVr(
                VrLaunchPolicy.SERVER_CAP_PCVR, VrLaunchPolicy.VR_PROTO_VERSION - 1,
                false, true, true));
        // 能力與版本都對，但只能走 relay。
        Assert.assertEquals(VrLaunchPolicy.HostVr.RELAY_ONLY, VrLaunchPolicy.hostVr(
                VrLaunchPolicy.SERVER_CAP_PCVR, VrLaunchPolicy.VR_PROTO_VERSION,
                true, true, true));
        // 離線或沒有可用位址。
        Assert.assertEquals(VrLaunchPolicy.HostVr.OFFLINE, VrLaunchPolicy.hostVr(
                VrLaunchPolicy.SERVER_CAP_PCVR, VrLaunchPolicy.VR_PROTO_VERSION,
                false, false, true));
        Assert.assertEquals(VrLaunchPolicy.HostVr.OFFLINE, VrLaunchPolicy.hostVr(
                VrLaunchPolicy.SERVER_CAP_PCVR, VrLaunchPolicy.VR_PROTO_VERSION,
                false, true, false));
    }

    private static VrLaunchPolicy.Reason expectedHostReason(VrLaunchPolicy.HostVr host) {
        switch (host) {
            case NO_PCVR:
                return VrLaunchPolicy.Reason.HOST_NO_PCVR;
            case RELAY_ONLY:
                return VrLaunchPolicy.Reason.HOST_RELAY_ONLY;
            default:
                return VrLaunchPolicy.Reason.HOST_OFFLINE;
        }
    }

    private static void assertResult(VrLaunchPolicy.Result result,
                                     VrLaunchPolicy.Decision decision,
                                     VrLaunchPolicy.Reason reason,
                                     String where) {
        Assert.assertEquals(where + " decision", decision, result.decision);
        Assert.assertEquals(where + " reason", reason, result.reason);
    }
}
