package com.limelight.utils;

import android.app.Activity;
import android.app.AlertDialog;
import android.content.Context;
import android.content.DialogInterface;

import com.limelight.LimeLog;
import com.limelight.R;
import com.limelight.glasses.GlassesVrLaunch;
import com.limelight.nvstream.http.ComputerDetails;
import com.limelight.nvstream.http.NvApp;

/**
 * §VR-LAUNCH：所有啟動入口共用的 Android 黏著層。
 *
 * <p>這裡負責在「點下去的當下」取得三件事，再交給 {@link VrLaunchPolicy} 決策：
 * 這台裝置有沒有 VR 顯示裝置（Quest／眼鏡／都沒有）、主機能不能串 VR、這個遊戲上次用哪種開法。
 * 決策結果是 ASK 就跳「用 VR 玩／用平面玩」對話框，BLOCKED 就只顯示原因、不送啟動請求。</p>
 *
 * <p>眼鏡插拔會變，所以顯示裝置每次啟動都重新判斷（{@link GlassesVrLaunch#hasGlassesNow}），
 * 不在畫面建立時快取。</p>
 */
public final class VrLaunch {
    /** 各入口自己決定 VR／平面要開哪個 Activity；決策與對話框留在這裡。 */
    public interface Target {
        void startFlat(NvApp app);

        void startQuestVr(NvApp app);

        void startGlassesVr(NvApp app);

        /** 對話框被取消或啟動被擋下，入口可以趁機收掉自己的畫面。預設不做任何事。 */
        default void onAborted() {
        }
    }

    private VrLaunch() {
    }

    public static VrLaunchPolicy.VrDisplay vrDisplayNow(Context context) {
        if (QuestSupport.isQuest(context)) {
            return VrLaunchPolicy.VrDisplay.QUEST;
        }
        if (GlassesVrLaunch.hasGlassesNow(context)) {
            return VrLaunchPolicy.VrDisplay.GLASSES;
        }
        return VrLaunchPolicy.VrDisplay.NONE;
    }

    public static VrLaunchPolicy.HostVr hostVr(ComputerDetails computer) {
        if (computer == null) {
            return VrLaunchPolicy.HostVr.OFFLINE;
        }
        return VrLaunchPolicy.hostVr(computer.vipleStreamVr, computer.vipleStreamVrProto,
                computer.onlineViaRelay,
                computer.state == ComputerDetails.State.ONLINE,
                computer.activeAddress != null);
    }

    /**
     * 判斷並啟動。resuming 表示這次是接續同一個執行中的遊戲（長按「繼續」或捷徑）。
     * 呼叫端只要提供三種實際啟動方式即可。
     */
    public static void launch(Activity parent, NvApp app, ComputerDetails computer,
                              boolean resuming, Target target) {
        if (parent == null || app == null || target == null) {
            return;
        }

        String uuid = computer != null ? computer.uuid : null;
        VrLaunchPolicy.Kind kind = VrLaunchPolicy.kindOf(app.isVr(), app.getVrKind());
        // 手寫的 Desktop（沒有 source）永遠平面；同名的 Steam 遊戲有 source，不套用。
        if ("Desktop".equalsIgnoreCase(app.getAppName()) && app.isManualEntry()) {
            kind = VrLaunchPolicy.Kind.FLAT;
        }
        VrLaunchPolicy.VrDisplay display = vrDisplayNow(parent);
        VrLaunchPolicy.HostVr hostVr = hostVr(computer);
        VrLaunchPolicy.LastMode last = VrLaunchHistory.get(parent, uuid, app.getAppId());
        VrLaunchPolicy.Result result =
                VrLaunchPolicy.decide(kind, resuming, last, display, hostVr);

        LimeLog.info("[VIPLE-VR-LAUNCH] app=" + app.getAppName()
                + " kind=" + VrLaunchPolicy.kindTag(kind)
                + " resume=" + (resuming ? 1 : 0)
                + " vrDisplay=" + VrLaunchPolicy.displayTag(display)
                + " hostVr=" + VrLaunchPolicy.hostVrTag(hostVr)
                + " decision=" + VrLaunchPolicy.decisionTag(result.decision));

        switch (result.decision) {
            case BLOCKED:
                showBlocked(parent, computer, result.reason, target);
                return;
            case ASK:
                showChoice(parent, app, computer, target);
                return;
            case VR:
                VrLaunchHistory.remember(parent, uuid, app.getAppId(), true);
                dispatchVr(app, display, target);
                return;
            case FLAT:
            default:
                VrLaunchHistory.remember(parent, uuid, app.getAppId(), false);
                target.startFlat(app);
        }
    }

    /** 明確走 VR 的入口（長按的「眼鏡 VR」、Quest 的「VR 模式」）也記下上次開法。 */
    public static void remember(Context context, ComputerDetails computer, NvApp app, boolean vr) {
        if (app == null) {
            return;
        }
        VrLaunchHistory.remember(context, computer != null ? computer.uuid : null,
                app.getAppId(), vr);
    }

    private static void dispatchVr(NvApp app, VrLaunchPolicy.VrDisplay display, Target target) {
        if (display == VrLaunchPolicy.VrDisplay.QUEST) {
            target.startQuestVr(app);
        }
        else if (display == VrLaunchPolicy.VrDisplay.GLASSES) {
            target.startGlassesVr(app);
        }
        else {
            // 呼叫端只在 VR 決策且顯示裝置存在時才會進來；保險起見不啟動。
            target.onAborted();
        }
    }

    private static void showChoice(final Activity parent, final NvApp app,
                                   final ComputerDetails computer, final Target target) {
        new AlertDialog.Builder(parent)
                .setTitle(R.string.vr_launch_choice_title)
                .setMessage(parent.getString(R.string.vr_launch_choice_message, app.getAppName()))
                .setPositiveButton(R.string.vr_launch_play_vr, new DialogInterface.OnClickListener() {
                    @Override
                    public void onClick(DialogInterface dialog, int which) {
                        // 選了之後再看一次：對話框開著的期間眼鏡可能被拔掉、主機可能離線。
                        VrLaunchPolicy.VrDisplay display = vrDisplayNow(parent);
                        VrLaunchPolicy.HostVr hostVr = hostVr(computer);
                        if (display == VrLaunchPolicy.VrDisplay.NONE) {
                            showBlocked(parent, computer, VrLaunchPolicy.Reason.NO_VR_DISPLAY, target);
                            return;
                        }
                        if (hostVr != VrLaunchPolicy.HostVr.OK) {
                            showBlocked(parent, computer, hostReason(hostVr), target);
                            return;
                        }
                        VrLaunchHistory.remember(parent, computer != null ? computer.uuid : null,
                                app.getAppId(), true);
                        dispatchVr(app, display, target);
                    }
                })
                .setNegativeButton(R.string.vr_launch_play_flat, new DialogInterface.OnClickListener() {
                    @Override
                    public void onClick(DialogInterface dialog, int which) {
                        VrLaunchHistory.remember(parent, computer != null ? computer.uuid : null,
                                app.getAppId(), false);
                        target.startFlat(app);
                    }
                })
                .setNeutralButton(android.R.string.cancel, new DialogInterface.OnClickListener() {
                    @Override
                    public void onClick(DialogInterface dialog, int which) {
                        target.onAborted();
                    }
                })
                .setOnCancelListener(new DialogInterface.OnCancelListener() {
                    @Override
                    public void onCancel(DialogInterface dialog) {
                        target.onAborted();
                    }
                })
                .show();
    }

    private static void showBlocked(Activity parent, ComputerDetails computer,
                                    VrLaunchPolicy.Reason reason, Target target) {
        String hostName = computer != null && computer.name != null ? computer.name : "";
        String message;
        switch (reason) {
            case HOST_NO_PCVR:
                message = parent.getString(R.string.vr_launch_host_no_pcvr, hostName);
                break;
            case HOST_RELAY_ONLY:
                message = parent.getString(R.string.vr_launch_host_relay, hostName);
                break;
            case HOST_OFFLINE:
                message = parent.getString(R.string.vr_launch_host_offline, hostName);
                break;
            case NO_VR_DISPLAY:
            default:
                message = parent.getString(R.string.vr_launch_need_display);
                break;
        }
        new AlertDialog.Builder(parent)
                .setTitle(R.string.vr_launch_blocked_title)
                .setMessage(message)
                .setPositiveButton(android.R.string.ok, null)
                .setOnDismissListener(new DialogInterface.OnDismissListener() {
                    @Override
                    public void onDismiss(DialogInterface dialog) {
                        target.onAborted();
                    }
                })
                .show();
    }

    private static VrLaunchPolicy.Reason hostReason(VrLaunchPolicy.HostVr hostVr) {
        if (hostVr == VrLaunchPolicy.HostVr.NO_PCVR) {
            return VrLaunchPolicy.Reason.HOST_NO_PCVR;
        }
        if (hostVr == VrLaunchPolicy.HostVr.RELAY_ONLY) {
            return VrLaunchPolicy.Reason.HOST_RELAY_ONLY;
        }
        return VrLaunchPolicy.Reason.HOST_OFFLINE;
    }
}
