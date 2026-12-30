package com.limelight.utils;

import android.app.Activity;
import android.app.AlertDialog;
import android.content.DialogInterface;
import android.content.Intent;
import android.widget.Toast;

import com.limelight.AppView;
import com.limelight.Game;
import com.limelight.LimeLog;
import com.limelight.R;
import com.limelight.ShortcutTrampoline;
import com.limelight.glasses.GlassesVrLaunch;
import com.limelight.binding.PlatformBinding;
import com.limelight.computers.ComputerManagerService;
import com.limelight.nvstream.NvConnection;
import com.limelight.nvstream.SessionReleaseGate;
import com.limelight.nvstream.http.ComputerDetails;
import com.limelight.nvstream.http.HostHttpResponseException;
import com.limelight.nvstream.http.NvApp;
import com.limelight.nvstream.http.NvHTTP;
import com.limelight.nvstream.jni.MoonBridge;
import com.limelight.preferences.PreferenceConfiguration;
import com.limelight.relay.RelayClient;

import org.xmlpull.v1.XmlPullParserException;

import java.io.FileNotFoundException;
import java.io.IOException;
import java.net.UnknownHostException;
import java.security.cert.CertificateEncodingException;
import java.util.ArrayList;
import java.util.List;

public class ServerHelper {
    public static final String CONNECTION_TEST_SERVER = "android.conntest.moonlight-stream.org";

    public static ComputerDetails.AddressTuple getCurrentAddressFromComputer(ComputerDetails computer) throws IOException {
        if (computer.activeAddress == null) {
            throw new IOException("No active address for "+computer.name);
        }
        return computer.activeAddress;
    }

    public static Intent createPcShortcutIntent(Activity parent, ComputerDetails computer) {
        Intent i = new Intent(parent, ShortcutTrampoline.class);
        i.putExtra(AppView.NAME_EXTRA, computer.name);
        i.putExtra(AppView.UUID_EXTRA, computer.uuid);
        // §SCUT-TOKEN：捷徑入口靠這個碼分辨是不是我們自己發的捷徑（見 ShortcutToken）
        i.putExtra(ShortcutToken.EXTRA, ShortcutToken.forShortcut(parent, computer.uuid, null));
        i.setAction(Intent.ACTION_DEFAULT);
        return i;
    }

    public static Intent createAppShortcutIntent(Activity parent, ComputerDetails computer, NvApp app) {
        Intent i = new Intent(parent, ShortcutTrampoline.class);
        i.putExtra(AppView.NAME_EXTRA, computer.name);
        i.putExtra(AppView.UUID_EXTRA, computer.uuid);
        i.putExtra(Game.EXTRA_APP_NAME, app.getAppName());
        i.putExtra(Game.EXTRA_APP_ID, ""+app.getAppId());
        i.putExtra(Game.EXTRA_APP_HDR, app.isHdrSupported());
        i.putExtra(ShortcutToken.EXTRA, ShortcutToken.forShortcut(parent, computer.uuid, ""+app.getAppId()));
        i.setAction(Intent.ACTION_DEFAULT);
        return i;
    }

    public static Intent createStartIntent(Activity parent, NvApp app, ComputerDetails computer,
                                           ComputerManagerService.ComputerManagerBinder managerBinder) {
        Intent intent = new Intent(parent, Game.class);
        intent.putExtra(Game.EXTRA_HOST, computer.activeAddress.address);
        intent.putExtra(Game.EXTRA_PORT, computer.activeAddress.port);
        intent.putExtra(Game.EXTRA_HTTPS_PORT, computer.httpsPort);
        intent.putExtra(Game.EXTRA_APP_NAME, app.getAppName());
        intent.putExtra(Game.EXTRA_APP_ID, app.getAppId());
        intent.putExtra(Game.EXTRA_APP_HDR, app.isHdrSupported());
        intent.putExtra(Game.EXTRA_UNIQUEID, managerBinder.getUniqueId());
        intent.putExtra(Game.EXTRA_PC_UUID, computer.uuid);
        intent.putExtra(Game.EXTRA_PC_NAME, computer.name);
        // VipleStream §M.parity W1: propagate server codec mode support
        // so Game can intersect supportedVideoFormats with host caps.
        intent.putExtra(Game.EXTRA_SERVER_CODEC_MODE_SUPPORT, computer.serverCodecModeSupport);
        // VipleStream: Pass STUN address for relay NAT traversal
        if (computer.stunAddress != null) {
            intent.putExtra(Game.EXTRA_STUN_ADDRESS, computer.stunAddress);
            intent.putExtra(Game.EXTRA_STUN_PUNCH_PORT, computer.stunPunchPort);  // §REVIEW-1104
        }
        try {
            if (computer.serverCert != null) {
                intent.putExtra(Game.EXTRA_SERVER_CERT, computer.serverCert.getEncoded());
            }
        } catch (CertificateEncodingException e) {
            e.printStackTrace();
        }
        return intent;
    }

    public static Intent createQuestVrStartIntent(Activity parent, NvApp app, ComputerDetails computer,
                                                   ComputerManagerService.ComputerManagerBinder managerBinder) {
        Intent intent = new Intent(parent, com.limelight.vr.VrStreamActivity.class);
        intent.putExtra(Game.EXTRA_HOST, computer.activeAddress.address);
        intent.putExtra(Game.EXTRA_PORT, computer.activeAddress.port);
        intent.putExtra(Game.EXTRA_HTTPS_PORT, computer.httpsPort);
        intent.putExtra(Game.EXTRA_APP_NAME, app.getAppName());
        intent.putExtra(Game.EXTRA_APP_ID, app.getAppId());
        intent.putExtra(Game.EXTRA_APP_HDR, app.isHdrSupported());
        intent.putExtra(Game.EXTRA_UNIQUEID, managerBinder.getUniqueId());
        intent.putExtra(Game.EXTRA_PC_UUID, computer.uuid);
        intent.putExtra(Game.EXTRA_PC_NAME, computer.name);
        intent.putExtra(Game.EXTRA_SERVER_CODEC_MODE_SUPPORT, computer.serverCodecModeSupport);
        if (computer.stunAddress != null) {
            intent.putExtra(Game.EXTRA_STUN_ADDRESS, computer.stunAddress);
            intent.putExtra(Game.EXTRA_STUN_PUNCH_PORT, computer.stunPunchPort);
        }
        try {
            if (computer.serverCert != null) {
                intent.putExtra(Game.EXTRA_SERVER_CERT, computer.serverCert.getEncoded());
            }
        } catch (CertificateEncodingException e) {
            e.printStackTrace();
        }
        intent.putExtra("vr_pcvr", true);
        return intent;
    }

    public static void doStart(Activity parent, NvApp app, ComputerDetails computer,
                               ComputerManagerService.ComputerManagerBinder managerBinder) {
        // §VR-LAUNCH：所有一般啟動（點擊、長按「開始／繼續」、捷徑、主機清單的執行中遊戲）
        // 都先過同一個決策。接續與否看主機回報的執行中 app，和 AppView 的 selectedApp 無關。
        // §RELEASE-GATE：主機回報的是我們自己剛結束的那一場時，這次是重新開始，不是接續
        final boolean resuming = computer != null && computer.runningGameId != 0
                && computer.runningGameId == app.getAppId()
                && !com.limelight.nvstream.SessionReleaseGate.SHARED.isEnding(computer.serverCert, computer.runningGameId);
        VrLaunch.launch(parent, app, computer, resuming, new VrLaunch.Target() {
            @Override
            public void startFlat(NvApp targetApp) {
                doStartFlat(parent, targetApp, computer, managerBinder);
            }

            @Override
            public void startQuestVr(NvApp targetApp) {
                doStartQuestVr(parent, targetApp, computer, managerBinder);
            }

            @Override
            public void startGlassesVr(NvApp targetApp) {
                doStartGlassesVr(parent, targetApp, computer, managerBinder);
            }
        });
    }

    /** 平面串流。決策已經做完，這裡不再判斷 VrKind。 */
    public static void doStartFlat(Activity parent, NvApp app, ComputerDetails computer,
                                   ComputerManagerService.ComputerManagerBinder managerBinder) {
        if (computer == null || computer.state == ComputerDetails.State.OFFLINE || computer.activeAddress == null) {
            LimeLog.info("[VIPLE-APPTAP] not starting: host is offline or has no active address");
            Toast.makeText(parent, parent.getResources().getString(R.string.pair_pc_offline), Toast.LENGTH_SHORT).show();
            return;
        }
        LimeLog.info("[VIPLE-APPTAP] opening the stream activity appId=" + app.getAppId());
        parent.startActivity(createStartIntent(parent, app, computer, managerBinder));
    }

    /** §QUEST-PCVR：Quest 頭盔上的 VR 模式（原本是長按選單的「以 VR 模式串流」）。 */
    public static void doStartQuestVr(Activity parent, NvApp app, ComputerDetails computer,
                                      ComputerManagerService.ComputerManagerBinder managerBinder) {
        if (computer == null || computer.state == ComputerDetails.State.OFFLINE || computer.activeAddress == null) {
            Toast.makeText(parent, parent.getResources().getString(R.string.pair_pc_offline), Toast.LENGTH_SHORT).show();
            return;
        }
        if (managerBinder == null) {
            return;
        }
        VrLaunch.remember(parent, computer, app, true);
        LimeLog.info("[VIPLE-QXR-ACT] app menu vr_pcvr appId=" + app.getAppId());
        parent.startActivity(createQuestVrStartIntent(parent, app, computer, managerBinder));
    }

    public static void doStartGlassesVr(Activity parent, NvApp app, ComputerDetails computer,
                                        ComputerManagerService.ComputerManagerBinder managerBinder) {
        if (computer == null || computer.state == ComputerDetails.State.OFFLINE || computer.activeAddress == null) {
            Toast.makeText(parent, parent.getResources().getString(R.string.pair_pc_offline), Toast.LENGTH_SHORT).show();
            return;
        }
        if (managerBinder == null) {
            Toast.makeText(parent, parent.getResources().getString(R.string.error_manager_not_running), Toast.LENGTH_LONG).show();
            return;
        }
        Intent intent = createStartIntent(parent, app, computer, managerBinder);
        // §VITURE：介面沒有 adb 的 vr_eye／vr_hz，跟 CLI 沒帶這兩個參數時用同一組預設。
        GlassesVrLaunch.applyExtras(intent, null, GlassesVrLaunch.DEFAULT_HZ);
        VrLaunch.remember(parent, computer, app, true);
        LimeLog.info("[VIPLE-VITURE] glasses_vr start appId=" + app.getAppId() + " name=" + app.getAppName());
        parent.startActivity(intent);
    }

    /**
     * §UI-DESKTOP-MODE：AppView 的「結束並開始」與主機清單「預設桌面模式」共用的啟動前確認。
     * 主機上有別的 app 在跑時，先問要不要結束它再開始；正在跑的就是這個 app、沒有 app 在跑、
     * 或是我們自己剛結束的那一場還在收尾，就直接開始。該問還是該直接開始由
     * {@link DefaultDesktopPolicy} 判斷，這裡只負責問與開。
     */
    public static void startWithQuitConfirmation(Activity parent, NvApp app, ComputerDetails computer,
                                                 ComputerManagerService.ComputerManagerBinder managerBinder,
                                                 int runningAppId) {
        boolean ending = computer != null && runningAppId != 0 &&
                com.limelight.nvstream.SessionReleaseGate.SHARED.isEnding(computer.serverCert, runningAppId);
        switch (DefaultDesktopPolicy.decideLaunch(app.getAppId(), runningAppId, ending)) {
            case CONFIRM_QUIT:
                UiHelper.displayQuitConfirmationDialog(parent, new Runnable() {
                    @Override
                    public void run() {
                        doStart(parent, app, computer, managerBinder);
                    }
                }, null);
                break;
            default:
                doStart(parent, app, computer, managerBinder);
                break;
        }
    }

    /**
     * §VITURE：跟 Frame 版的 VR 模式一樣，列出 host 標成 VR 的 app（VR 遊戲與 SteamVR Home）讓使用者選。
     * host 那邊照常由 server 帶起 SteamVR 與遊戲，使用者不必自己操作 SteamVR。
     */
    public static void doPickGlassesVrApp(final Activity parent, final ComputerDetails computer,
                                          final ComputerManagerService.ComputerManagerBinder managerBinder) {
        if (computer == null || computer.state == ComputerDetails.State.OFFLINE || computer.activeAddress == null) {
            Toast.makeText(parent, parent.getResources().getString(R.string.pair_pc_offline), Toast.LENGTH_SHORT).show();
            return;
        }
        if (managerBinder == null) {
            Toast.makeText(parent, parent.getResources().getString(R.string.error_manager_not_running), Toast.LENGTH_LONG).show();
            return;
        }
        final SpinnerDialog spinner = SpinnerDialog.displayDialog(parent,
                parent.getResources().getString(R.string.glasses_vr_pick_title),
                parent.getResources().getString(R.string.glasses_vr_pick_loading),
                false);
        final ComputerManagerService.ComputerManagerBinder binder = managerBinder;
        // §VITURE：applist?vr=1 會打到主機，不能在主執行緒上等。
        new Thread(new Runnable() {
            @Override
            public void run() {
                final List<NvApp> vrApps = new ArrayList<>();
                boolean lookupFailed = false;
                try {
                    NvHTTP http = new NvHTTP(getCurrentAddressFromComputer(computer), computer.httpsPort,
                            binder.getUniqueId(), computer.serverCert, PlatformBinding.getCryptoProvider(parent));
                    List<NvApp> apps = http.getVrAppList();
                    if (apps != null) {
                        for (NvApp app : apps) {
                            if (app != null && app.isVr() && app.getAppName() != null) {
                                vrApps.add(app);
                            }
                        }
                    }
                    LimeLog.info("[VIPLE-VITURE] applist?vr=1 total=" + (apps == null ? 0 : apps.size())
                            + " vr=" + vrApps.size());
                } catch (Exception error) {
                    lookupFailed = true;
                    LimeLog.warning("[VIPLE-VITURE] applist?vr=1 failed: " + error.getMessage());
                } finally {
                    // §REVIEW-1215 R042：catch 只收 Exception，Error（例如 UnsatisfiedLinkError）會跳過
                    // 原本的 dismiss()，不可取消的 Spinner 就留在畫面上。關掉它再讓例外照原本路徑傳出去。
                    spinner.dismiss();
                }
                final boolean failed = lookupFailed;
                parent.runOnUiThread(new Runnable() {
                    @Override
                    public void run() {
                        if (parent.isFinishing() || parent.isDestroyed()) {
                            return;
                        }
                        if (failed) {
                            Toast.makeText(parent, parent.getResources().getString(R.string.glasses_vr_pick_failed), Toast.LENGTH_LONG).show();
                            return;
                        }
                        if (vrApps.isEmpty()) {
                            Toast.makeText(parent, parent.getResources().getString(R.string.glasses_vr_pick_none), Toast.LENGTH_LONG).show();
                            return;
                        }
                        CharSequence[] names = new CharSequence[vrApps.size()];
                        for (int i = 0; i < names.length; i++) {
                            names[i] = vrApps.get(i).getAppName();
                        }
                        new AlertDialog.Builder(parent)
                                .setTitle(R.string.glasses_vr_pick_title)
                                .setItems(names, new DialogInterface.OnClickListener() {
                                    @Override
                                    public void onClick(DialogInterface dialog, int which) {
                                        doStartGlassesVr(parent, vrApps.get(which), computer, binder);
                                    }
                                })
                                .setNegativeButton(android.R.string.cancel, null)
                                .show();
                    }
                });
            }
        }, "viple-viture-vrapps").start();
    }

    public static void doNetworkTest(final Activity parent) {
        new Thread(new Runnable() {
            @Override
            public void run() {
                SpinnerDialog spinnerDialog = SpinnerDialog.displayDialog(parent,
                        parent.getResources().getString(R.string.nettest_title_waiting),
                        parent.getResources().getString(R.string.nettest_text_waiting),
                        false);

                int ret;
                try {
                    ret = MoonBridge.testClientConnectivity(CONNECTION_TEST_SERVER, 443, MoonBridge.ML_PORT_FLAG_ALL);
                } finally {
                    // §REVIEW-1215 R042：這個 Spinner 不可取消（finish=false）。測試若丟例外，
                    // 原本 dismiss() 跑不到、PcView.onStop 也不會關它，使用者只能強制關掉 App。
                    spinnerDialog.dismiss();
                }

                String dialogSummary;
                if (ret == MoonBridge.ML_TEST_RESULT_INCONCLUSIVE) {
                    dialogSummary = parent.getResources().getString(R.string.nettest_text_inconclusive);
                }
                else if (ret == 0) {
                    dialogSummary = parent.getResources().getString(R.string.nettest_text_success);
                }
                else {
                    dialogSummary = parent.getResources().getString(R.string.nettest_text_failure);
                    dialogSummary += MoonBridge.stringifyPortFlags(ret, "\n");
                }

                Dialog.displayDialog(parent,
                        parent.getResources().getString(R.string.nettest_title_done),
                        dialogSummary,
                        false);
            }
        }).start();
    }

    /** 經中繼結束遊戲，回傳要給使用者看的文字。會做網路 I/O，不可以在主執行緒呼叫。 */
    private static String quitViaRelay(Activity parent, ComputerDetails computer, NvApp app,
                                       PreferenceConfiguration prefs, SessionReleaseGate.Ticket releaseTicket) {
        releaseTicket.markViaRelay();
        switch (RelayClient.quitApp(prefs.relayUrl, prefs.relayPsk, computer.uuid,
                PlatformBinding.getCryptoProvider(parent), () -> NvConnection.mayStillCancel(releaseTicket))) {
            case QUIT:
                releaseTicket.markReleased();
                // 只能走中繼時約 12 秒才問一次主機狀態，等它的話清單這段時間還顯示遊戲在跑（桌面同樣直接歸零）
                computer.runningGameId = 0;
                return parent.getResources().getString(R.string.applist_quit_success) + " " + app.getAppName();
            case STILL_RUNNING:
                return parent.getString(R.string.conn_quit_other_device, 599);
            default:
                return parent.getResources().getString(R.string.applist_quit_fail) + " " + app.getAppName();
        }
    }

    public static void doQuit(final Activity parent,
                              final ComputerDetails computer,
                              final NvApp app,
                              final ComputerManagerService.ComputerManagerBinder managerBinder,
                              final Runnable onComplete) {
        Toast.makeText(parent, parent.getResources().getString(R.string.applist_quit_app) + " " + app.getAppName() + "...", Toast.LENGTH_SHORT).show();
        // §RELEASE-GATE：結束遊戲還在進行時就開新場次，這個 /cancel 一樣會關到新的
        final com.limelight.nvstream.SessionReleaseGate.Ticket releaseTicket =
                com.limelight.nvstream.SessionReleaseGate.SHARED.open(computer.serverCert, app.getAppId());
        new Thread(new Runnable() {
            @Override
            public void run() {
                NvHTTP httpConn;
                String message;
                try {
                    // 只能走中繼的主機，activeAddress 是以前存的位址，直連只會等到逾時
                    PreferenceConfiguration relay = computer.onlineViaRelay && computer.uuid != null ?
                            PreferenceConfiguration.readPreferences(parent) : null;
                    if (relay != null && relay.relayUrl != null && !relay.relayUrl.isEmpty()) {
                        message = quitViaRelay(parent, computer, app, relay, releaseTicket);
                    }
                    else {
                        httpConn = new NvHTTP(ServerHelper.getCurrentAddressFromComputer(computer), computer.httpsPort,
                                managerBinder.getUniqueId(), computer.serverCert, PlatformBinding.getCryptoProvider(parent));
                        if (httpConn.quitApp()) {
                            releaseTicket.markReleased();
                            message = parent.getResources().getString(R.string.applist_quit_success) + " " + app.getAppName();
                        } else {
                            message = parent.getResources().getString(R.string.applist_quit_fail) + " " + app.getAppName();
                        }
                    }
                } catch (HostHttpResponseException e) {
                    if (e.getErrorCode() == 599) {
                        message = parent.getString(R.string.conn_quit_other_device, e.getErrorCode());
                    }
                    else {
                        message = e.getMessage();
                    }
                } catch (UnknownHostException e) {
                    message = parent.getResources().getString(R.string.error_unknown_host);
                } catch (FileNotFoundException e) {
                    message = parent.getResources().getString(R.string.error_404);
                } catch (IOException | XmlPullParserException e) {
                    message = e.getMessage();
                    e.printStackTrace();
                } finally {
                    releaseTicket.close();
                    if (onComplete != null) {
                        onComplete.run();
                    }
                }

                final String toastMessage = message;
                parent.runOnUiThread(new Runnable() {
                    @Override
                    public void run() {
                        Toast.makeText(parent, toastMessage, Toast.LENGTH_LONG).show();
                    }
                });
            }
        }).start();
    }
}
