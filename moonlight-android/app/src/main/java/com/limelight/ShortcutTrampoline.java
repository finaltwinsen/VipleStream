package com.limelight;

import android.app.Activity;
import android.app.AlertDialog;
import android.app.Service;
import android.content.ComponentName;
import android.content.DialogInterface;
import android.content.Intent;
import android.content.ServiceConnection;
import android.os.Bundle;
import android.os.IBinder;

import com.limelight.computers.ComputerDatabaseManager;
import com.limelight.computers.ComputerManagerListener;
import com.limelight.computers.ComputerManagerService;
import com.limelight.glasses.GlassesVrLaunch;
import com.limelight.nvstream.http.ComputerDetails;
import com.limelight.nvstream.http.NvApp;
import com.limelight.nvstream.http.NvHTTP;
import com.limelight.nvstream.http.PairingManager;
import com.limelight.nvstream.wol.WakeOnLanSender;
import com.limelight.utils.CacheHelper;
import com.limelight.utils.Dialog;
import com.limelight.utils.ServerHelper;
import com.limelight.utils.ShortcutHelper;
import com.limelight.utils.ShortcutToken;
import com.limelight.utils.SpinnerDialog;
import com.limelight.utils.UiHelper;
import com.limelight.utils.VrLaunch;

import org.xmlpull.v1.XmlPullParserException;

import java.io.IOException;
import java.io.StringReader;
import java.util.ArrayList;
import java.util.List;
import java.util.UUID;

public class ShortcutTrampoline extends Activity {
    private String uuidString;
    private NvApp app;
    private ArrayList<Intent> intentStack = new ArrayList<>();

    private int wakeHostTries = 10;
    private ComputerDetails computer;
    private SpinnerDialog blockingLoadSpinner;

    private volatile ComputerManagerService.ComputerManagerBinder managerBinder;
    // §REVIEW-1104：記錄服務綁定狀態，避免取消或銷毀時漏解綁
    // §REVIEW-1215 R036：背景執行緒與 onStop 都會讀寫，設 volatile 並以 serviceLock 保護狀態切換
    private volatile boolean serviceBound;
    private final Object serviceLock = new Object();
    // §REVIEW-1104：追蹤 Activity 是否在前景，供背景執行緒呼叫 startPolling 前確認
    private volatile boolean inForeground;
    // §SCUT-TOKEN：進來的 intent 沒有有效的碼時先問使用者；按了確認才補發帶碼的捷徑
    private AlertDialog confirmDialog;
    private volatile boolean reissueShortcuts;

    private final ServiceConnection serviceConnection = new ServiceConnection() {
        public void onServiceConnected(ComponentName className, IBinder binder) {
            final ComputerManagerService.ComputerManagerBinder localBinder =
                    ((ComputerManagerService.ComputerManagerBinder)binder);

            // Wait in a separate thread to avoid stalling the UI
            new Thread() {
                @Override
                public void run() {
                    // Wait for the binder to be ready
                    localBinder.waitForReady();

                    // §REVIEW-1104：若 Activity 正在關閉或已離開前景，停止後續流程
                    if (!inForeground || isFinishing()) {
                        return;
                    }

                    // Now make the binder visible
                    // §REVIEW-1215 R036：與 onStop 共用 serviceLock，避免 onStop 之後才把已解綁的 binder 寫回欄位
                    synchronized (serviceLock) {
                        if (!inForeground || isFinishing() || !serviceBound) {
                            return;
                        }
                        managerBinder = localBinder;
                    }

                    // Get the computer object
                    // §REVIEW-1215 R036：用區域變數 localBinder，避免欄位在呼叫之間被 onStop 清成 null
                    computer = localBinder.getComputer(uuidString);

                    if (computer == null) {
                        Dialog.displayDialog(ShortcutTrampoline.this,
                                getResources().getString(R.string.conn_error_title),
                                getResources().getString(R.string.scut_pc_not_found),
                                true);

                        if (blockingLoadSpinner != null) {
                            blockingLoadSpinner.dismiss();
                            blockingLoadSpinner = null;
                        }

                        // §REVIEW-1104：依 serviceBound 解綁並重設旗標
                        stopPollingAndUnbind();

                        return;
                    }

                    // §SCUT-TOKEN：使用者剛確認過這個舊捷徑，換成帶碼的版本（每次啟動只做一次）
                    if (reissueShortcuts) {
                        reissueShortcuts = false;
                        try {
                            int updated = new ShortcutHelper(ShortcutTrampoline.this).reissueAfterConfirmation(computer, app);
                            LimeLog.info("[VIPLE-SCUT] reissued shortcuts with a token: updated=" + updated);
                        } catch (RuntimeException e) {
                            LimeLog.warning("[VIPLE-SCUT] reissue failed: " + e);
                        }
                    }

                    // Force CMS to repoll this machine
                    // §REVIEW-1104：背景執行緒呼叫 startPolling 前確認畫面仍在前景且服務未解綁，避免 onStop 完成後才啟動輪詢導致洩漏
                    if (!inForeground || isFinishing() || !serviceBound || managerBinder == null) {
                        return;
                    }
                    // §REVIEW-1215 R036：後續呼叫一律使用 localBinder，欄位被 onStop 清空也不會 NPE
                    localBinder.invalidateStateForComputer(computer.uuid);

                    // Start polling
                    localBinder.startPolling(new ComputerManagerListener() {
                        @Override
                        public void notifyComputerUpdated(final ComputerDetails details) {
                            // §REVIEW-1104：進回呼先把 managerBinder 抄到區域變數判空，防止 onStop 置 null 後 WoL 路徑 NPE
                            final ComputerManagerService.ComputerManagerBinder binder = managerBinder;
                            if (binder == null) {
                                return;
                            }
                            // Don't care about other computers
                            // §REVIEW-1215 R036：ComputerManagerService.tryPollIp 已拒絕 uuid 為 null 的 serverinfo
                            if (!details.uuid.equalsIgnoreCase(uuidString)) {
                                return;
                            }

                            // Try to wake the target PC if it's offline (up to some retry limit)
                            if (details.state == ComputerDetails.State.OFFLINE && details.macAddress != null && --wakeHostTries >= 0) {
                                try {
                                    // Make a best effort attempt to wake the target PC
                                    WakeOnLanSender.sendWolPacket(computer);

                                    // If we sent at least one WoL packet, reset the computer state
                                    // to force ComputerManager to poll it again.
                                    // §REVIEW-1104：使用區域變數 binder 避免 managerBinder 被清空引發 NPE
                                    binder.invalidateStateForComputer(computer.uuid);
                                    return;
                                } catch (IOException e) {
                                    // If we got an exception, we couldn't send a single WoL packet,
                                    // so fallthrough into the offline error path.
                                    e.printStackTrace();
                                }
                            }

                            if (details.state != ComputerDetails.State.UNKNOWN) {
                                runOnUiThread(new Runnable() {
                                    @Override
                                    public void run() {
                                        // Stop showing the spinner
                                        if (blockingLoadSpinner != null) {
                                            blockingLoadSpinner.dismiss();
                                            blockingLoadSpinner = null;
                                        }

                                        // If the managerBinder was destroyed before this callback,
                                        // just finish the activity.
                                        // §REVIEW-1104：若 Activity 正在關閉或 binder 已被銷毀，不再啟動後續 Activity
                                        if (managerBinder == null || isFinishing()) {
                                                                                finish();
                                            return;
                                        }

                                        // VipleStream §REVIEW-1111: a host that is only reachable through the relay is ONLINE with a null
                                        // activeAddress; building the start intent dereferenced it on the UI thread. Treat it as offline here.
                                        if (details.state == ComputerDetails.State.ONLINE && details.pairState == PairingManager.PairState.PAIRED
                                                && details.activeAddress != null) {
                                            
                                            // Launch game if provided app ID, otherwise launch app view
                                            if (app != null) {
                                                // §VR-LAUNCH：捷徑也是啟動入口，先過跟 AppView 一樣的決策。
                                                final NvApp shortcutApp = app;
                                                final ComputerDetails shortcutDetails = details;
                                                final ComputerManagerService.ComputerManagerBinder shortcutBinder = managerBinder;
                                                VrLaunch.launch(ShortcutTrampoline.this, shortcutApp, shortcutDetails,
                                                        shortcutDetails.runningGameId == shortcutApp.getAppId(),
                                                        new VrLaunch.Target() {
                                                            @Override
                                                            public void startFlat(NvApp targetApp) {
                                                                addStreamAndStart(ServerHelper.createStartIntent(
                                                                        ShortcutTrampoline.this, targetApp,
                                                                        shortcutDetails, shortcutBinder),
                                                                        shortcutDetails, targetApp);
                                                            }

                                                            @Override
                                                            public void startQuestVr(NvApp targetApp) {
                                                                addStreamAndStart(ServerHelper.createQuestVrStartIntent(
                                                                        ShortcutTrampoline.this, targetApp,
                                                                        shortcutDetails, shortcutBinder),
                                                                        shortcutDetails, targetApp);
                                                            }

                                                            @Override
                                                            public void startGlassesVr(NvApp targetApp) {
                                                                Intent vrIntent = ServerHelper.createStartIntent(
                                                                        ShortcutTrampoline.this, targetApp,
                                                                        shortcutDetails, shortcutBinder);
                                                                GlassesVrLaunch.applyExtras(vrIntent, null,
                                                                        GlassesVrLaunch.DEFAULT_HZ);
                                                                addStreamAndStart(vrIntent, shortcutDetails, targetApp);
                                                            }

                                                            @Override
                                                            public void onAborted() {
                                                                finish();
                                                            }
                                                        });
                                            } else {
                                                // §VR-LAUNCH：先不要 finish，執行中的遊戲可能要跳 VR／平面選擇。
                                                // Add the PC view at the back (and clear the task)
                                                Intent i;
                                                i = new Intent(ShortcutTrampoline.this, PcView.class);
                                                i.setAction(Intent.ACTION_MAIN);
                                                i.setFlags(Intent.FLAG_ACTIVITY_CLEAR_TASK | Intent.FLAG_ACTIVITY_NEW_TASK);
                                                intentStack.add(i);

                                                // Take this intent's data and create an intent to start the app view
                                                i = new Intent(getIntent());
                                                i.setClass(ShortcutTrampoline.this, AppView.class);
                                                intentStack.add(i);

                                                // If a game is running, we'll make the stream the top level activity.
                                                // §VR-LAUNCH：執行中的 VR-only 遊戲也要用 VR 接回去；沒有顯示裝置就
                                                // 只顯示原因，不要送到 host 被 400 拒絕。
                                                if (details.runningGameId != 0) {
                                                    NvApp running = lookupCachedApp(uuidString, details.runningGameId);
                                                    if (running == null) {
                                                        running = new NvApp(null, details.runningGameId, false);
                                                    }
                                                    final ComputerDetails shortcutDetails = details;
                                                    final ComputerManagerService.ComputerManagerBinder shortcutBinder = managerBinder;
                                                    VrLaunch.launch(ShortcutTrampoline.this, running, shortcutDetails, true,
                                                            new VrLaunch.Target() {
                                                                @Override
                                                                public void startFlat(NvApp targetApp) {
                                                                    addStreamAndStart(ServerHelper.createStartIntent(
                                                                            ShortcutTrampoline.this, targetApp,
                                                                            shortcutDetails, shortcutBinder),
                                                                            shortcutDetails, targetApp);
                                                                }

                                                                @Override
                                                                public void startQuestVr(NvApp targetApp) {
                                                                    addStreamAndStart(ServerHelper.createQuestVrStartIntent(
                                                                            ShortcutTrampoline.this, targetApp,
                                                                            shortcutDetails, shortcutBinder),
                                                                            shortcutDetails, targetApp);
                                                                }

                                                                @Override
                                                                public void startGlassesVr(NvApp targetApp) {
                                                                    Intent vrIntent = ServerHelper.createStartIntent(
                                                                            ShortcutTrampoline.this, targetApp,
                                                                            shortcutDetails, shortcutBinder);
                                                                    GlassesVrLaunch.applyExtras(vrIntent, null,
                                                                            GlassesVrLaunch.DEFAULT_HZ);
                                                                    addStreamAndStart(vrIntent, shortcutDetails, targetApp);
                                                                }

                                                                @Override
                                                                public void onAborted() {
                                                                    finish();
                                                                }
                                                            });
                                                } else {
                                                    // Now start the activities
                                                    finish();
                                                    startActivities(intentStack.toArray(new Intent[]{}));
                                                }
                                            }
                                            
                                        }
                                        else if (details.state == ComputerDetails.State.OFFLINE) {
                                            // Computer offline - display an error dialog
                                            Dialog.displayDialog(ShortcutTrampoline.this,
                                                    getResources().getString(R.string.conn_error_title),
                                                    details.certMismatch ?
                                                            getResources().getString(R.string.pc_identity_changed, details.name) :
                                                            getResources().getString(R.string.error_pc_offline),
                                                    true);
                                        } else if (details.pairState != PairingManager.PairState.PAIRED) {
                                            // Computer not paired - display an error dialog
                                            Dialog.displayDialog(ShortcutTrampoline.this,
                                                    getResources().getString(R.string.conn_error_title),
                                                    getResources().getString(R.string.scut_not_paired),
                                                    true);
                                        } else {
                                            // §REVIEW-1215 SV-R036：ONLINE＋已配對但 activeAddress 是 null（只能經 relay 連）時前三個分支
                                            // 都不成立，原本停在空白畫面；沿用離線對話框，關閉後會 finish()。
                                            Dialog.displayDialog(ShortcutTrampoline.this,
                                                    getResources().getString(R.string.conn_error_title),
                                                    getResources().getString(R.string.error_pc_offline),
                                                    true);
                                        }

                                        // We don't want any more callbacks from now on, so go ahead
                                        // and unbind from the service

                        stopPollingAndUnbind();
                                    }
                                });
                            }
                        }
                    });
                    // §REVIEW-1104：若 startPolling 期間畫面已離開前景，立即補停輪詢避免洩漏
                    // §REVIEW-1215 R036：使用 localBinder；服務若在期間解綁／斷線也一併停止輪詢
                    if (!inForeground || isFinishing() || !serviceBound || managerBinder != localBinder) {
                        localBinder.stopPolling();
                    }
                }
            }.start();
        }

        public void onServiceDisconnected(ComponentName className) {
            // §REVIEW-1215 R036：與背景執行緒的讀寫共用 serviceLock，避免寫回舊 binder
            synchronized (serviceLock) {
                managerBinder = null;
            }
        }
    };

    // §REVIEW-1215 R036：停輪詢與解綁集中在同一把鎖內判定，避免背景執行緒與 onStop 重複解綁／漏停輪詢
    private void stopPollingAndUnbind() {
        final ComputerManagerService.ComputerManagerBinder binder;
        final boolean bound;
        synchronized (serviceLock) {
            binder = managerBinder;
            managerBinder = null;
            bound = serviceBound;
            serviceBound = false;
        }
        if (binder != null) {
            binder.stopPolling();
        }
        if (bound) {
            unbindService(serviceConnection);
        }
    }

    protected boolean validateInput(String uuidString, String appIdString, String nameString) {
        // Validate PC UUID/Name
        if (uuidString == null && nameString == null) {
            Dialog.displayDialog(ShortcutTrampoline.this,
                    getResources().getString(R.string.conn_error_title),
                    getResources().getString(R.string.scut_invalid_uuid),
                    true);
            return false;
        }

        if (uuidString != null && !uuidString.isEmpty()) {
            try {
                UUID.fromString(uuidString);
            } catch (IllegalArgumentException ex) {
                Dialog.displayDialog(ShortcutTrampoline.this,
                        getResources().getString(R.string.conn_error_title),
                        getResources().getString(R.string.scut_invalid_uuid),
                        true);
                return false;
            }
        } else {
            // UUID is null, so fallback to Name
            if (nameString == null || nameString.isEmpty()) {
                Dialog.displayDialog(ShortcutTrampoline.this,
                        getResources().getString(R.string.conn_error_title),
                        getResources().getString(R.string.scut_invalid_uuid),
                        true);
                return false;
            }
        }

        // Validate App ID (if provided)
        if (appIdString != null && !appIdString.isEmpty()) {
            try {
                Integer.parseInt(appIdString);
            } catch (NumberFormatException ex) {
                Dialog.displayDialog(ShortcutTrampoline.this,
                        getResources().getString(R.string.conn_error_title),
                        getResources().getString(R.string.scut_invalid_app_id),
                        true);
                return false;
            }
        }

        return true;
    }

    @Override
    protected void onCreate(Bundle savedInstanceState) {
        super.onCreate(savedInstanceState);
        inForeground = true;

        UiHelper.notifyNewRootView(this);
        ComputerDetails _computer = null;

        // PC arguments, both are optional, but at least one must be provided
        uuidString = getIntent().getStringExtra(AppView.UUID_EXTRA);
        String nameString = getIntent().getStringExtra(AppView.NAME_EXTRA);

        // App arguments, both are optional, but one must be provided in order to start an app
        String appIdString = getIntent().getStringExtra(Game.EXTRA_APP_ID);
        String appNameString = getIntent().getStringExtra(Game.EXTRA_APP_NAME);

        if (!validateInput(uuidString, appIdString, nameString)) {
            // Invalid input, so just return
            return;
        }

        if (uuidString == null || uuidString.isEmpty()) {
            // Use nameString to find the corresponding UUID
            // §REVIEW-1127 android #7：DB 只在這裡用到；原本每次啟動都開連線且從不關閉，
            // 改成用到才開、查完就關
            ComputerDatabaseManager dbManager = new ComputerDatabaseManager(this);
            try {
                _computer = dbManager.getComputerByName(nameString);
            } finally {
                dbManager.close();
            }

            if (_computer == null) {
                Dialog.displayDialog(ShortcutTrampoline.this,
                        getResources().getString(R.string.conn_error_title),
                        getResources().getString(R.string.scut_pc_not_found),
                        true);
                return;
            }

            uuidString = _computer.uuid;

            // Set the AppView UUID intent, since it wasn't provided
            setIntent(new Intent(getIntent()).putExtra(AppView.UUID_EXTRA, uuidString));
        }

        if (appIdString != null && !appIdString.isEmpty()) {
            app = new NvApp(getIntent().getStringExtra(Game.EXTRA_APP_NAME),
                    Integer.parseInt(appIdString),
                    getIntent().getBooleanExtra(Game.EXTRA_APP_HDR, false));
        }
        else if (appNameString != null && !appNameString.isEmpty()) {
            // Use appNameString to find the corresponding AppId
            try {
                int appId = -1;
                String rawAppList = CacheHelper.readInputStreamToString(CacheHelper.openCacheFileForInput(getCacheDir(), "applist", uuidString));

                if (rawAppList.isEmpty()) {
                    Dialog.displayDialog(ShortcutTrampoline.this,
                            getResources().getString(R.string.conn_error_title),
                            getResources().getString(R.string.scut_invalid_app_id),
                            true);
                    return;
                }
                List<NvApp> applist = NvHTTP.getAppListByReader(new StringReader(rawAppList));

                for (NvApp _app : applist) {
                    if (_app.getAppName().equals(appNameString)) {
                        appId = _app.getAppId();
                        break;
                    }
                }
                if (appId < 0) {
                    Dialog.displayDialog(ShortcutTrampoline.this,
                            getResources().getString(R.string.conn_error_title),
                            getResources().getString(R.string.scut_invalid_app_id),
                            true);
                    return;
                }
                setIntent(new Intent(getIntent()).putExtra(Game.EXTRA_APP_ID, appId));
                app = new NvApp(
                        appNameString,
                        appId,
                        getIntent().getBooleanExtra(Game.EXTRA_APP_HDR, false));
            } catch (IOException | XmlPullParserException e) {
                Dialog.displayDialog(ShortcutTrampoline.this,
                        getResources().getString(R.string.conn_error_title),
                        getResources().getString(R.string.scut_invalid_app_id),
                        true);
                return;
            }
        }

        // §VR-LAUNCH：用快取補齊捷徑缺少的 VR 欄位。appName 路徑已經是快取解析出來的，
        // 這裡重設一次結果相同；appId 路徑才真的需要。
        if (app != null) {
            NvApp cached = lookupCachedApp(uuidString, app.getAppId());
            if (cached != null) {
                app.setVr(cached.isVr());
                app.setVrKind(cached.getVrKind());
                app.setSource(cached.getSource());
            }
        }

        // §SCUT-TOKEN：這個入口對所有 App 匯出（啟動器、電視首頁要能叫它），接下來會喚醒主機、
        // 甚至直接開遊戲。只有我們自己發的捷徑帶著對得上的碼；碼是對「解析後」的主機與 app 算的，
        // 拿主機捷徑的碼另外塞一個 app 名稱進來也對不上。
        final String resolvedAppId = app != null ? Integer.toString(app.getAppId()) : null;
        if (ShortcutToken.isValid(this, uuidString, resolvedAppId, getIntent().getStringExtra(ShortcutToken.EXTRA))) {
            LimeLog.info("[VIPLE-SCUT] token ok (app=" + (app != null) + ")");
            startConnecting();
            return;
        }

        // 沒有碼（舊版建立的捷徑）或碼不對（別的 App 自己組的 intent）：先問。
        // 顯示的名稱一律用我們自己存的，不用 intent 帶進來的字。
        if (_computer == null) {
            ComputerDatabaseManager dbManager = new ComputerDatabaseManager(this);
            try {
                _computer = dbManager.getComputerByUUID(uuidString);
            } finally {
                dbManager.close();
            }
        }
        if (_computer == null) {
            Dialog.displayDialog(ShortcutTrampoline.this,
                    getResources().getString(R.string.conn_error_title),
                    getResources().getString(R.string.scut_pc_not_found),
                    true);
            return;
        }

        String message;
        if (app != null) {
            String appLabel = lookupCachedAppName(uuidString, app.getAppId());
            if (appLabel == null) {
                appLabel = "ID " + app.getAppId();
            }
            message = getResources().getString(R.string.scut_confirm_app, appLabel, _computer.name);
        } else {
            message = getResources().getString(R.string.scut_confirm_pc, _computer.name);
        }

        LimeLog.info("[VIPLE-SCUT] no valid token (present=" + (getIntent().getStringExtra(ShortcutToken.EXTRA) != null)
                + " app=" + (app != null) + "): asking the user");

        confirmDialog = new AlertDialog.Builder(this)
                .setTitle(R.string.scut_confirm_title)
                .setMessage(message)
                .setPositiveButton(R.string.yes, new DialogInterface.OnClickListener() {
                    @Override
                    public void onClick(DialogInterface dialog, int which) {
                        confirmDialog = null;
                        LimeLog.info("[VIPLE-SCUT] confirmed by the user");
                        reissueShortcuts = true;
                        startConnecting();
                    }
                })
                .setNegativeButton(R.string.no, new DialogInterface.OnClickListener() {
                    @Override
                    public void onClick(DialogInterface dialog, int which) {
                        confirmDialog = null;
                        LimeLog.info("[VIPLE-SCUT] declined by the user");
                        finish();
                    }
                })
                .setOnCancelListener(new DialogInterface.OnCancelListener() {
                    @Override
                    public void onCancel(DialogInterface dialog) {
                        confirmDialog = null;
                        LimeLog.info("[VIPLE-SCUT] dismissed without an answer");
                        finish();
                    }
                })
                .show();
    }

    // §SCUT-TOKEN：從 app 清單快取找這個 ID 的名稱；找不到回 null
    private String lookupCachedAppName(String uuid, int appId) {
        try {
            String rawAppList = CacheHelper.readInputStreamToString(CacheHelper.openCacheFileForInput(getCacheDir(), "applist", uuid));
            if (rawAppList.isEmpty()) {
                return null;
            }
            for (NvApp cached : NvHTTP.getAppListByReader(new StringReader(rawAppList))) {
                if (cached.getAppId() == appId) {
                    return cached.getAppName();
                }
            }
        } catch (IOException | XmlPullParserException | RuntimeException e) {
            // 沒有快取或讀不懂：呼叫端改顯示 ID
        }
        return null;
    }

    /**
     * §VR-LAUNCH：捷徑的 intent 只有 appId，沒有 VrKind／IsVr。啟動前從 app 清單快取補齊，
     * 決策才知道這是 VR-only、optional 還是平面。
     */
    private NvApp lookupCachedApp(String uuid, int appId) {
        if (uuid == null || uuid.isEmpty()) {
            return null;
        }
        try {
            String rawAppList = CacheHelper.readInputStreamToString(
                    CacheHelper.openCacheFileForInput(getCacheDir(), "applist", uuid));
            if (rawAppList.isEmpty()) {
                return null;
            }
            for (NvApp cached : NvHTTP.getAppListByReader(new StringReader(rawAppList))) {
                if (cached.getAppId() == appId) {
                    return cached;
                }
            }
        } catch (IOException | XmlPullParserException | RuntimeException e) {
            // 沒有快取或讀不懂：呼叫端改用既有的 app 物件（當成平面）。
        }
        return null;
    }

    /** §VR-LAUNCH：把串流 intent 疊在既有堆疊上；有別的遊戲在跑時先問要不要結束。 */
    private void addStreamAndStart(final Intent streamIntent, ComputerDetails details, NvApp targetApp) {
        Runnable start = new Runnable() {
            @Override
            public void run() {
                intentStack.add(streamIntent);
                finish();
                startActivities(intentStack.toArray(new Intent[]{}));
            }
        };
        if (details.runningGameId != 0 && details.runningGameId != targetApp.getAppId()) {
            UiHelper.displayQuitConfirmationDialog(this, start, new Runnable() {
                @Override
                public void run() {
                    finish();
                }
            });
        } else {
            start.run();
        }
    }

    private void startConnecting() {
        synchronized (serviceLock) {
            if (isFinishing() || serviceBound) {
                return;
            }

            // Bind to the computer manager service
            // §REVIEW-1104：記錄 serviceBound 狀態，避免取消時 managerBinder 尚未賦值導致漏解綁
            // §REVIEW-1215 R036：與背景執行緒、onStop 共用 serviceLock
            serviceBound = bindService(new Intent(this, ComputerManagerService.class), serviceConnection,
                    Service.BIND_AUTO_CREATE);
        }

        blockingLoadSpinner = SpinnerDialog.displayDialog(this, getResources().getString(R.string.conn_establishing_title),
                getResources().getString(R.string.applist_connect_msg), true);
    }

    @Override
    protected void onStop() {
        super.onStop();
        // §REVIEW-1104：離開前景時標記 inForeground 為 false，阻止背景執行緒在 stop 後啟動輪詢
        inForeground = false;

        if (blockingLoadSpinner != null) {
            blockingLoadSpinner.dismiss();
            blockingLoadSpinner = null;
        }

        Dialog.closeDialogs();

        // §SCUT-TOKEN：確認對話框還開著就收掉（不算同意）
        if (confirmDialog != null) {
            // dismiss() 不會觸發 onCancel，這裡自己留一行，log 才看得出是離開畫面收掉的
            LimeLog.info("[VIPLE-SCUT] dismissed without an answer (left the screen)");
            confirmDialog.dismiss();
            confirmDialog = null;
        }

        // §REVIEW-1104：依 serviceBound 解綁，避免 waitForReady 期間取消時漏解綁
        // §REVIEW-1215 R036：與背景執行緒共用同一組原子化的停止／解綁流程
        stopPollingAndUnbind();

        finish();
    }
}
