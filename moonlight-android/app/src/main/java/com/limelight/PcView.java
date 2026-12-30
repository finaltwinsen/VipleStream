package com.limelight;

import java.io.FileNotFoundException;
import java.io.IOException;
import java.io.StringReader;
import java.net.UnknownHostException;
import java.util.ArrayList;
import java.util.HashSet;
import java.util.List;
import java.util.Objects;
import java.util.Set;
import java.util.concurrent.CountDownLatch;

import com.limelight.binding.PlatformBinding;
import com.limelight.computers.ComputerManagerListener;
import com.limelight.computers.ComputerManagerService;
import com.limelight.glasses.GlassesVrLaunch;
import com.limelight.grid.PcGridAdapter;
import com.limelight.grid.assets.DiskAssetLoader;
import com.limelight.nvstream.http.ComputerDetails;
import com.limelight.nvstream.http.HostVersion;
import com.limelight.nvstream.http.NvApp;
import com.limelight.nvstream.http.NvHTTP;
import com.limelight.nvstream.http.PairingManager;
import com.limelight.nvstream.http.PairingManager.PairState;
import com.limelight.nvstream.wol.WakeOnLanSender;
import com.limelight.preferences.AddComputerManually;
import com.limelight.preferences.GlPreferences;
import com.limelight.preferences.PreferenceConfiguration;
import com.limelight.preferences.StreamSettings;
import com.limelight.ui.AdapterFragment;
import com.limelight.ui.AdapterFragmentCallbacks;
import com.limelight.utils.AppUpdater;
import com.limelight.utils.CacheHelper;
import com.limelight.utils.DefaultDesktopPolicy;
import com.limelight.utils.Dialog;
import com.limelight.utils.HelpLauncher;
import com.limelight.utils.LogDrop;
import com.limelight.utils.ProblemReporter;
import com.limelight.utils.ServerHelper;
import com.limelight.utils.ShortcutHelper;
import com.limelight.utils.SpinnerDialog;
import com.limelight.utils.UiHelper;

import android.app.Activity;
import android.app.ActivityManager;
import android.app.AlertDialog;
import android.app.Service;
import android.content.BroadcastReceiver;
import android.content.ComponentName;
import android.content.DialogInterface;
import android.content.Intent;
import android.content.ServiceConnection;
import android.content.SharedPreferences;
import android.content.res.Configuration;
import android.opengl.GLSurfaceView;
import android.os.Build;
import android.os.Bundle;
import android.os.Handler;
import android.os.IBinder;
import android.os.Looper;
import android.preference.PreferenceManager;
import android.view.ContextMenu;
import android.view.Menu;
import android.view.MenuItem;
import android.view.View;
import android.view.ContextMenu.ContextMenuInfo;
import android.view.View.OnClickListener;
import android.widget.AbsListView;
import android.widget.AdapterView;
import android.widget.AdapterView.OnItemClickListener;
import android.widget.ImageButton;
import android.widget.RelativeLayout;
import android.widget.TextView;
import android.widget.Toast;
import android.widget.AdapterView.AdapterContextMenuInfo;

import org.xmlpull.v1.XmlPullParserException;

import javax.microedition.khronos.egl.EGLConfig;
import javax.microedition.khronos.opengles.GL10;

public class PcView extends Activity implements AdapterFragmentCallbacks {
    private static final String RELEASES_PAGE = "github.com/finaltwinsen/VipleStream/releases";

    // §HOST-OUTDATED：這次執行已經記過 log、提醒過的主機（uuid）。畫面重建不重來，所以是 static；只在 UI 執行緒用
    private static final Set<String> hostOutdatedLogged = new HashSet<>();
    private static final Set<String> hostOutdatedReminded = new HashSet<>();

    // §UI-DESKTOP-MODE：直接進桌面的查找一次只能進行一個。連點兩下、轉向或畫面重建都不重來，
    // 所以跟 §HOST-OUTDATED 一樣用 static；claim／reset 只在 UI 執行緒，序號給背景執行緒比對晚到的結果。
    private static volatile int desktopAttemptSequence;
    private static volatile boolean desktopAttemptInFlight;
    // 派發啟動的時間：清單在快取裡時查找只要幾毫秒，連點的第二下會在串流畫面蓋上來之前到，再開一次
    private static long desktopDispatchedMs;
    private static final long DESKTOP_RELAUNCH_GUARD_MS = 1500;
    private SpinnerDialog desktopLoadSpinner;

    private RelativeLayout noPcFoundLayout;
    private boolean gridHadFocus;
    private PcGridAdapter pcGridAdapter;
    private ShortcutHelper shortcutHelper;
    // §REVIEW-1119：配對執行緒與 onServiceDisconnected 會跨執行緒讀寫。沒有 volatile 時，
    // 背景執行緒可能一直看到舊的 binder 或舊的輪詢旗標。
    private volatile ComputerManagerService.ComputerManagerBinder managerBinder;
    private volatile boolean runningPolling;
    private boolean completeOnCreateCalled;
    // §REVIEW-1119：配對要等主機上輸入 PIN。這段期間選單關閉與 onResume 會把輪詢開回來，
    // 跟配對請求同時打同一台主機。
    private volatile boolean pairingInProgress;
    // §PAIR-BG：配對中的 PIN 對話框內容。切到別的 App 時 onStop 會把對話框關掉，切回來（onResume）時若還在配對就重新顯示
    private volatile String pairingDialogMessage;
    private volatile String pairingNotifTitle;
    private volatile String pairingNotifText;
    // §REVIEW-1104：freezeUpdates 跨執行緒讀取需設為 volatile，並記錄選單目標主機之 uuid
    private volatile boolean freezeUpdates;
    private String contextMenuComputerUuid;
    // §REVIEW-1104：inForeground 跨執行緒需 volatile；增加 isDestroyed 停止旗標與 serviceBound 紀錄綁定狀態
    private volatile boolean inForeground;
    private volatile boolean isDestroyed;
    private boolean serviceBound;
    private BroadcastReceiver glassesUsbWatcher;
    private AlertDialog logDropConsentDialog;
    private AlertDialog certMismatchDialog;
    private AlertDialog hostOutdatedDialog;
    private boolean logDropConsentScheduled;
    private int logDropConsentWaits;
    private final Handler logDropHandler = new Handler(Looper.getMainLooper());
    private final Runnable logDropConsentPoll = new Runnable() {
        @Override
        public void run() {
            if (isDestroyed || isFinishing() || !inForeground) {
                logDropConsentScheduled = false;
                return;
            }
            if (decoderCrashPending() && logDropConsentWaits < 40) {
                logDropConsentWaits++;
                logDropHandler.postDelayed(this, 500);
                return;
            }
            logDropConsentScheduled = false;
            if (decoderCrashPending()) {
                // §LOGDROP：解碼器當機對話框還在。這次先讓路，下次回到前景再問。
                return;
            }
            showLogDropConsent();
        }
    };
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

                    // §REVIEW-1104：若 Activity 已銷毀，停止設定 binder 與啟動更新
                    if (isDestroyed) {
                        return;
                    }

                    // §REVIEW-1119：startComputerUpdates 會改 runningPolling。放在這條背景執行緒時，
                    // 可能停在「已檢查尚未設旗標」，onPause 的 stop 以為沒在輪詢就 return，
                    // 退到背景後 mDNS 與輪詢仍繼續。改回 UI 執行緒，與 onPause／onResume 同一條。
                    runOnUiThread(new Runnable() {
                        @Override
                        public void run() {
                            if (isDestroyed) {
                                return;
                            }
                            managerBinder = localBinder;
                            startComputerUpdates();
                        }
                    });

                    // Force a keypair to be generated early to avoid discovery delays
                    // （走共用的那一個 provider，載入一次之後輪詢就不必再讀檔解析）
                    PlatformBinding.getCryptoProvider(PcView.this).getClientCertificate();
                }
            }.start();
        }

        public void onServiceDisconnected(ComponentName className) {
            // §REVIEW-1215 R036：onServiceDisconnected 不代表已解綁，保留 serviceBound 讓 onDestroy 能 unbind；
            // 同時重設輪詢狀態，服務重連後 startComputerUpdates 才會重新 startPolling
            final ComputerManagerService.ComputerManagerBinder binder = managerBinder;
            managerBinder = null;
            runningPolling = false;
            freezeUpdates = true;
            if (binder != null) {
                try {
                    binder.stopPolling();
                } catch (RuntimeException e) {
                    LimeLog.warning("Failed to stop polling after service disconnect: " + e);
                }
            }
        }
    };

    @Override
    public void onConfigurationChanged(Configuration newConfig) {
        super.onConfigurationChanged(newConfig);

        // Only reinitialize views if completeOnCreate() was called
        // before this callback. If it was not, completeOnCreate() will
        // handle initializing views with the config change accounted for.
        // This is not prone to races because both callbacks are invoked
        // in the main thread.
        if (completeOnCreateCalled) {
            // Reinitialize views just in case orientation changed
            initializeViews();
        }
    }

    private final static int PAIR_ID = 2;
    private final static int UNPAIR_ID = 3;
    private final static int WOL_ID = 4;
    private final static int DELETE_ID = 5;
    private final static int RESUME_ID = 6;
    private final static int QUIT_ID = 7;
    private final static int VIEW_DETAILS_ID = 8;
    private final static int FULL_APP_LIST_ID = 9;
    private final static int TEST_NETWORK_ID = 10;
    private final static int GAMESTREAM_EOL_ID = 11;
    private final static int GLASSES_VR_APPS_ID = 12;
    private final static int UPDATE_HOST_ID = 13;

    private void initializeViews() {
        setContentView(R.layout.activity_pc_view);

        // VipleStream: retune the editorial typography to the current
        // Safe/Bold preference. Walks the layout tree, adjusts
        // vs_display / vs_meta tagged TextViews. Called before
        // UiHelper.notifyNewRootView so downstream layout/measure
        // passes see the final sizes.
        com.limelight.ui.VsDesignVariant.apply(
            findViewById(android.R.id.content), this);

        UiHelper.notifyNewRootView(this);

        // Allow floating expanded PiP overlays while browsing PCs
        if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.TIRAMISU) {
            setShouldDockBigOverlays(false);
        }

        // Set default preferences if we've never been run
        PreferenceManager.setDefaultValues(this, R.xml.preferences, false);

        // Set the correct layout for the PC grid
        pcGridAdapter.updateLayoutWithPreferences(this, PreferenceConfiguration.readPreferences(this));

        TextView appVersionText = findViewById(R.id.appVersionText);
        appVersionText.setText("v" + BuildConfig.VERSION_NAME);
        appVersionText.setContentDescription(getString(R.string.title_app_version) + " " + BuildConfig.VERSION_NAME);

        // Setup the list view
        ImageButton settingsButton = findViewById(R.id.settingsButton);
        ImageButton addComputerButton = findViewById(R.id.manuallyAddPc);
        ImageButton helpButton = findViewById(R.id.helpButton);
        ImageButton reportButton = findViewById(R.id.reportButton);

        settingsButton.setOnClickListener(new OnClickListener() {
            @Override
            public void onClick(View v) {
                startActivity(new Intent(PcView.this, StreamSettings.class));
            }
        });
        addComputerButton.setOnClickListener(new OnClickListener() {
            @Override
            public void onClick(View v) {
                Intent i = new Intent(PcView.this, AddComputerManually.class);
                startActivity(i);
            }
        });
        helpButton.setOnClickListener(new OnClickListener() {
            @Override
            public void onClick(View v) {
                HelpLauncher.launchSetupGuide(PcView.this);
            }
        });
        reportButton.setOnClickListener(new OnClickListener() {
            @Override
            public void onClick(View v) {
                ProblemReporter.showDialog(PcView.this, findOnlineVipleServerVersion());
            }
        });

        // Amazon review didn't like the help button because the wiki was not entirely
        // navigable via the Fire TV remote (though the relevant parts were). Let's hide
        // it on Fire TV.
        if (getPackageManager().hasSystemFeature("amazon.hardware.fire_tv")) {
            helpButton.setVisibility(View.GONE);
        }

        getFragmentManager().beginTransaction()
            .replace(R.id.pcFragmentContainer, new AdapterFragment())
            .commitAllowingStateLoss();

        noPcFoundLayout = findViewById(R.id.no_pc_found_layout);
        if (pcGridAdapter.getCount() == 0) {
            noPcFoundLayout.setVisibility(View.VISIBLE);
        }
        else {
            noPcFoundLayout.setVisibility(View.INVISIBLE);
        }
        pcGridAdapter.notifyDataSetChanged();
    }

    @Override
    protected void onCreate(Bundle savedInstanceState) {
        super.onCreate(savedInstanceState);

        // §LOGDROP：沒有 Application 子類別。這是啟動入口，行程裡只裝一次，並鏈回原本的 handler。
        // 標記檔是上一個行程留下的；現在的 logcat 不是當機那次。
        LogDrop.installCrashHandler(this);
        LogDrop.onProcessStart(this);
        String crashReport = LogDrop.consumeCrashReport(this);
        if (crashReport != null) {
            LogDrop.autoUploadAsync(getApplicationContext(), LogDrop.sourceFor(this), "crash", crashReport);
        }

        // Assume we're in the foreground when created to avoid a race
        // between binding to CMS and onResume()
        inForeground = true;

        // Create a GLSurfaceView to fetch GLRenderer unless we have
        // a cached result already.
        final GlPreferences glPrefs = GlPreferences.readPreferences(this);
        if (!glPrefs.savedFingerprint.equals(Build.FINGERPRINT) || glPrefs.glRenderer.isEmpty()) {
            GLSurfaceView surfaceView = new GLSurfaceView(this);
            surfaceView.setRenderer(new GLSurfaceView.Renderer() {
                @Override
                public void onSurfaceCreated(GL10 gl10, EGLConfig eglConfig) {
                    // Save the GLRenderer string so we don't need to do this next time
                    glPrefs.glRenderer = gl10.glGetString(GL10.GL_RENDERER);
                    glPrefs.savedFingerprint = Build.FINGERPRINT;
                    glPrefs.writePreferences();

                    LimeLog.info("Fetched GL Renderer: " + glPrefs.glRenderer);

                    runOnUiThread(new Runnable() {
                        @Override
                        public void run() {
                            // VipleStream §REVIEW-1111: the GL probe can answer after the activity is gone, or twice
                            if (isDestroyed || isFinishing() || completeOnCreateCalled) {
                                return;
                            }
                            completeOnCreate();
                        }
                    });
                }

                @Override
                public void onSurfaceChanged(GL10 gl10, int i, int i1) {
                }

                @Override
                public void onDrawFrame(GL10 gl10) {
                }
            });
            setContentView(surfaceView);
        }
        else {
            LimeLog.info("Cached GL Renderer: " + glPrefs.glRenderer);
            completeOnCreate();
        }
    }

    private void completeOnCreate() {
        completeOnCreateCalled = true;

        shortcutHelper = new ShortcutHelper(this);

        UiHelper.setLocale(this);

        // Bind to the computer manager service
        // §REVIEW-1104：記錄 serviceBound，確保 onDestroy 能確實解綁
        serviceBound = bindService(new Intent(PcView.this, ComputerManagerService.class), serviceConnection,
                Service.BIND_AUTO_CREATE);

        pcGridAdapter = new PcGridAdapter(this, PreferenceConfiguration.readPreferences(this));

        initializeViews();
    }

    private void startComputerUpdates() {
        // Only allow polling to start if we're bound to CMS, polling is not already running,
        // and our activity is in the foreground.
        // §REVIEW-1119：配對進行中不開輪詢。選單項目選完後 onContextMenuClosed 一定會呼叫這裡，
        // 而 doPair 裡那次 stop 常常因為選單已經先停過、看到沒在輪詢就直接 return。
        if (managerBinder != null && !runningPolling && inForeground && !isDestroyed && !pairingInProgress) {
            freezeUpdates = false;
            managerBinder.startPolling(new ComputerManagerListener() {
                @Override
                public void notifyComputerUpdated(final ComputerDetails details) {
                    if (!freezeUpdates) {
                        PcView.this.runOnUiThread(new Runnable() {
                            @Override
                            public void run() {
                                // §REVIEW-1104：freezeUpdates 設為 true 後丟棄已排隊但尚未執行的 updateComputer Runnable
                                if (!freezeUpdates) {
                                    updateComputer(details);
                                }
                            }
                        });

                        // Add a launcher shortcut for this PC (off the main thread to prevent ANRs)
                        if (details.pairState == PairState.PAIRED) {
                            shortcutHelper.createAppViewShortcutForOnlineHost(details);
                        }
                    }
                }
            });
            runningPolling = true;
        }
    }

    private void stopComputerUpdates(boolean wait) {
        // §REVIEW-1215 R036：狀態修改統一回到主執行緒執行，避免與 onPause／onServiceDisconnected 競態；
        // 配對執行緒用 CountDownLatch 等主執行緒停完，再把等待輪詢停止放在背景做
        if (Looper.myLooper() != Looper.getMainLooper()) {
            final CountDownLatch done = new CountDownLatch(1);
            final ComputerManagerService.ComputerManagerBinder[] binderResult =
                    new ComputerManagerService.ComputerManagerBinder[1];
            runOnUiThread(() -> {
                binderResult[0] = stopComputerUpdatesOnMainThread();
                done.countDown();
            });
            boolean interrupted = false;
            while (true) {
                try {
                    done.await();
                    break;
                } catch (InterruptedException e) {
                    interrupted = true;
                }
            }
            if (interrupted) {
                Thread.currentThread().interrupt();
            }
            if (wait && binderResult[0] != null) {
                binderResult[0].waitForPollingStopped();
            }
            return;
        }

        ComputerManagerService.ComputerManagerBinder binder = stopComputerUpdatesOnMainThread();
        if (wait && binder != null) {
            binder.waitForPollingStopped();
        }
    }

    private ComputerManagerService.ComputerManagerBinder stopComputerUpdatesOnMainThread() {
        if (!runningPolling) {
            return null;
        }

        freezeUpdates = true;
        final ComputerManagerService.ComputerManagerBinder binder = managerBinder;
        runningPolling = false;
        if (binder == null) {
            return null;
        }

        binder.stopPolling();
        return binder;
    }

    @Override
    public void onDestroy() {
        // §LOGDROP：沒有選項就關掉。這裡寫入的話，使用者只是離開主畫面也會被當成拒絕。
        dismissLogDropConsent();

        // §UI-DESKTOP-MODE：畫面銷毀就取消尚未完成的桌面查找，晚到的結果不再啟動串流
        cancelDesktopAttempt(desktopAttemptSequence);
        SpinnerDialog.closeDialogs(this);

        super.onDestroy();

        // §REVIEW-1104：設 volatile 停止旗標並依 serviceBound 必定解綁一次，避免洩漏 PcView 與 Service
        isDestroyed = true;

        if (serviceBound) {
            unbindService(serviceConnection);
            serviceBound = false;
        }

        if (managerBinder != null) {
            // §REVIEW-1104：此處由下方 serviceBound 統一解綁，避免 waitForReady 期間銷毀時漏解綁
        }
    }

    @Override
    protected void onNewIntent(Intent intent) {
        super.onNewIntent(intent);
        // 讓已存活的 PcView 也能收到 adb am start 傳入的單次測試 extra。
        setIntent(intent);
    }

    @Override
    protected void onResume() {
        super.onResume();

        // Display a decoder crash notification if we've returned after a crash
        UiHelper.showDecoderCrashDialog(this);

        inForeground = true;
        startComputerUpdates();

        // §PAIR-BG：還在配對（例如切去遠端桌面輸入 PIN 再回來）就把 PIN 再顯示出來
        final String pairingMsg = pairingDialogMessage;
        if (pairingInProgress && pairingMsg != null) {
            Dialog.displayDialog(this, getResources().getString(R.string.pair_pairing_title), pairingMsg, false);
        }

        // §REVIEW-1127 android #1：PcView 是 exported 的 LAUNCHER，任何 App 都能帶 dev_update_url，
        // 讓手機略過更新關閉與計量網路的限制去下載。改由需要 DUMP 權限的 CliStreamActivity 接收
        // （adb 仍可用、一般 App 不行）；這裡只把 extra 丟掉。
        Intent intent = getIntent();
        if (intent != null && intent.hasExtra(AppUpdater.EXTRA_DEV_UPDATE_URL)) {
            LimeLog.warning("[VIPLE-UPDATE] Ignoring dev_update_url on PcView; use CliStreamActivity (adb) instead");
            intent.removeExtra(AppUpdater.EXTRA_DEV_UPDATE_URL);
        }

        // 檢查應用程式自我更新
        AppUpdater.onActivityResume(this);
        // 長按選單只讀快取。掃描放背景，插拔廣播再更新。
        glassesUsbWatcher = GlassesVrLaunch.registerPresenceWatcher(this);
        maybeAskLogDropConsent();
    }

    @Override
    protected void onPause() {
        super.onPause();

        inForeground = false;
        stopComputerUpdates(false);
        GlassesVrLaunch.unregisterPresenceWatcher(this, glassesUsbWatcher);
        glassesUsbWatcher = null;
    }

    @Override
    protected void onStop() {
        super.onStop();

        // §UI-DESKTOP-MODE：離開前景時取消還在查找的桌面（進度提示一起收掉）；
        // 已經派發去串流時 inFlight 已解除，這裡不影響 Game
        if (desktopAttemptInFlight) {
            cancelDesktopAttempt(desktopAttemptSequence);
        }

        Dialog.closeDialogs();
        if (certMismatchDialog != null) {
            certMismatchDialog.dismiss();
            certMismatchDialog = null;
        }
        if (hostOutdatedDialog != null) {
            hostOutdatedDialog.dismiss();
            hostOutdatedDialog = null;
        }
        // 關閉更新相關對話方塊，避免視窗洩漏
        AppUpdater.onActivityStop(this);
    }

    @Override
    public void onCreateContextMenu(ContextMenu menu, View v, ContextMenuInfo menuInfo) {
        stopComputerUpdates(false);

        // Call superclass
        super.onCreateContextMenu(menu, v, menuInfo);
                
        AdapterContextMenuInfo info = (AdapterContextMenuInfo) menuInfo;
        ComputerObject computer = (ComputerObject) pcGridAdapter.getItem(info.position);
        // §REVIEW-1104：開啟選單時記錄目標電腦 uuid，供後續選單操作依 uuid 檢索
        contextMenuComputerUuid = computer.details.uuid;

        // Add a header with PC status details
        menu.clearHeader();
        String headerTitle = computer.details.name + " - ";
        switch (computer.details.state)
        {
            case ONLINE:
                headerTitle += getResources().getString(R.string.pcview_menu_header_online);
                break;
            case OFFLINE:
                menu.setHeaderIcon(R.drawable.ic_pc_offline);
                headerTitle += getResources().getString(R.string.pcview_menu_header_offline);
                break;
            case UNKNOWN:
                headerTitle += getResources().getString(R.string.pcview_menu_header_unknown);
                break;
        }

        menu.setHeaderTitle(headerTitle);

        // Inflate the context menu
        if (computer.details.state == ComputerDetails.State.OFFLINE ||
            computer.details.state == ComputerDetails.State.UNKNOWN) {
            menu.add(Menu.NONE, WOL_ID, 1, getResources().getString(R.string.pcview_menu_send_wol));
            menu.add(Menu.NONE, GAMESTREAM_EOL_ID, 2, getResources().getString(R.string.pcview_menu_eol));
        }
        else if (computer.details.pairState != PairState.PAIRED) {
            menu.add(Menu.NONE, PAIR_ID, 1, getResources().getString(R.string.pcview_menu_pair_pc));
            if (computer.details.nvidiaServer) {
                menu.add(Menu.NONE, GAMESTREAM_EOL_ID, 2, getResources().getString(R.string.pcview_menu_eol));
            }
        }
        else {
            if (computer.details.runningGameId != 0) {
                menu.add(Menu.NONE, RESUME_ID, 1, getResources().getString(R.string.applist_menu_resume));
                menu.add(Menu.NONE, QUIT_ID, 2, getResources().getString(R.string.applist_menu_quit));
            }

            if (computer.details.nvidiaServer) {
                menu.add(Menu.NONE, GAMESTREAM_EOL_ID, 3, getResources().getString(R.string.pcview_menu_eol));
            }

            menu.add(Menu.NONE, FULL_APP_LIST_ID, 4, getResources().getString(R.string.pcview_menu_app_list));
            if (GlassesVrLaunch.canShowMenu(this)) {
                // §VITURE：跟 Frame 版一樣列出 host 標成 VR 的 app 讓使用者選。沒接眼鏡時不加入，這份選單才跟以前一樣。
                menu.add(Menu.NONE, GLASSES_VR_APPS_ID, 4, getResources().getString(R.string.pcview_menu_glasses_vr_apps));
            }
        }

        if (computer.shownHostOutdated) {
            menu.add(Menu.NONE, UPDATE_HOST_ID, 4, getResources().getString(R.string.pcview_menu_update_host));
        }
        menu.add(Menu.NONE, TEST_NETWORK_ID, 5, getResources().getString(R.string.pcview_menu_test_network));
        menu.add(Menu.NONE, DELETE_ID, 6, getResources().getString(R.string.pcview_menu_delete_pc));
        menu.add(Menu.NONE, VIEW_DETAILS_ID, 7,  getResources().getString(R.string.pcview_menu_details));
    }

    @Override
    public void onContextMenuClosed(Menu menu) {
        // For some reason, this gets called again _after_ onPause() is called on this activity.
        // startComputerUpdates() manages this and won't actual start polling until the activity
        // returns to the foreground.
        startComputerUpdates();
    }

    // §PAIR-BG：Android 13 起通知要權限。沒給也照樣配對（前景服務仍會讓行程不被凍結，只是看不到通知）
    private void requestNotificationPermissionForPairing() {
        if (Build.VERSION.SDK_INT < 33) {
            return;
        }
        runOnUiThread(() -> {
            if (checkSelfPermission(android.Manifest.permission.POST_NOTIFICATIONS) != android.content.pm.PackageManager.PERMISSION_GRANTED) {
                requestPermissions(new String[] {android.Manifest.permission.POST_NOTIFICATIONS}, 0x5041);
            }
        });
    }

    @Override
    public void onRequestPermissionsResult(int requestCode, String[] permissions, int[] grantResults) {
        super.onRequestPermissionsResult(requestCode, permissions, grantResults);
        // §PAIR-BG：授權前送出的前景服務通知會被系統丟掉，授權後還在配對就重送一次（同一個服務，只更新通知）
        if (requestCode == 0x5041 && grantResults.length > 0 && grantResults[0] == android.content.pm.PackageManager.PERMISSION_GRANTED &&
            pairingInProgress && pairingNotifText != null) {
            PairingKeepAliveService.start(this, pairingNotifTitle, pairingNotifText);
        }
    }

    private void doPair(final ComputerDetails computer) {
        if (computer.state == ComputerDetails.State.OFFLINE || computer.activeAddress == null) {
            Toast.makeText(PcView.this, getResources().getString(R.string.pair_pc_offline), Toast.LENGTH_SHORT).show();
            return;
        }
        if (managerBinder == null) {
            Toast.makeText(PcView.this, getResources().getString(R.string.error_manager_not_running), Toast.LENGTH_LONG).show();
            return;
        }
        // §REVIEW-1119：再點一次會開第二組 PIN。先結束的那條會 Dialog.closeDialogs()，
        // 把還在等輸入的另一個對話方塊一起關掉。執行緒裡用這次的 binder，避免欄位稍後被清成 null。
        if (pairingInProgress) {
            Toast.makeText(PcView.this, getResources().getString(R.string.pair_already_in_progress), Toast.LENGTH_SHORT).show();
            return;
        }
        pairingInProgress = true;
        final ComputerManagerService.ComputerManagerBinder binder = managerBinder;

        Toast.makeText(PcView.this, getResources().getString(R.string.pairing), Toast.LENGTH_SHORT).show();
        new Thread(new Runnable() {
            @Override
            public void run() {
                NvHTTP httpConn;
                String message;
                boolean success = false;
                try {
                    // Stop updates and wait while pairing
                    stopComputerUpdates(true);

                    httpConn = new NvHTTP(ServerHelper.getCurrentAddressFromComputer(computer),
                            computer.httpsPort, binder.getUniqueId(), computer.serverCert,
                            PlatformBinding.getCryptoProvider(PcView.this));
                    if (httpConn.getPairState() == PairState.PAIRED) {
                        // Don't display any toast, but open the app list
                        message = null;
                        success = true;
                    }
                    else {
                        final String pinStr = PairingManager.generatePinString();

                        // Spin the dialog off in a thread because it blocks
                        final String dialogMsg = getResources().getString(R.string.pair_pairing_msg)+" "+pinStr+"\n\n"+
                                getResources().getString(R.string.pair_pairing_help);
                        pairingDialogMessage = dialogMsg;
                        Dialog.displayDialog(PcView.this, getResources().getString(R.string.pair_pairing_title),
                                dialogMsg, false);
                        // §PAIR-BG：配對期間掛前景服務（切到別的 App 時行程不被凍結），通知顯示 PIN
                        pairingNotifTitle = getResources().getString(R.string.pair_pairing_title) + " " + computer.name;
                        pairingNotifText = getResources().getString(R.string.pair_pairing_msg) + " " + pinStr;
                        requestNotificationPermissionForPairing();
                        PairingKeepAliveService.start(PcView.this, pairingNotifTitle, pairingNotifText);

                        PairingManager pm = httpConn.getPairingManager();

                        PairState pairState = pm.pair(httpConn.getServerInfo(true), pinStr);
                        if (pairState == PairState.PIN_WRONG) {
                            message = getResources().getString(R.string.pair_incorrect_pin);
                        }
                        else if (pairState == PairState.FAILED) {
                            if (computer.runningGameId != 0) {
                                message = getResources().getString(R.string.pair_pc_ingame);
                            }
                            else {
                                message = getResources().getString(R.string.pair_fail);
                            }
                        }
                        else if (pairState == PairState.ALREADY_IN_PROGRESS) {
                            message = getResources().getString(R.string.pair_already_in_progress);
                        }
                        else if (pairState == PairState.PAIRED) {
                            // §REVIEW-1119：getComputer 在這台已從服務移除時回 null；uuid 為 null 時
                            // 它內部的 uuid.equals 也會 NPE。配對已經成功，但憑證釘不回去，
                            // 直接解參考會把整個行程打下來。改走既有的配對失敗提示，不要開應用程式清單。
                            ComputerDetails pinned = computer.uuid == null ? null : binder.getComputer(computer.uuid);
                            if (pinned == null) {
                                message = getResources().getString(R.string.pair_fail);
                            }
                            else {
                                // Just navigate to the app view without displaying a toast
                                message = null;
                                success = true;

                                // Pin this certificate for later HTTPS use
                                pinned.serverCert = pm.getPairedCert();

                                // Invalidate reachability information after pairing to force
                                // a refresh before reading pair state again
                                binder.invalidateStateForComputer(computer.uuid);
                            }
                        }
                        else {
                            // Should be no other values
                            message = null;
                        }
                    }
                } catch (UnknownHostException e) {
                    message = getResources().getString(R.string.error_unknown_host);
                } catch (FileNotFoundException e) {
                    message = getResources().getString(R.string.error_404);
                } catch (XmlPullParserException | IOException e) {
                    e.printStackTrace();
                    message = e.getMessage();
                } finally {
                    // §REVIEW-1119：成功、失敗、例外都要清旗標。留下 true 的話，
                    // 選單關閉與 onResume 會一直不輪詢。
                    pairingInProgress = false;
                    pairingDialogMessage = null;
                    pairingNotifText = null;
                    PairingKeepAliveService.stop(PcView.this);  // §PAIR-BG
                }

                Dialog.closeDialogs();

                final String toastMessage = message;
                final boolean toastSuccess = success;
                runOnUiThread(new Runnable() {
                    @Override
                    public void run() {
                        if (toastMessage != null) {
                            Toast.makeText(PcView.this, toastMessage, Toast.LENGTH_LONG).show();
                        }

                        if (toastSuccess) {
                            // §UI-DESKTOP-MODE：剛配對完成也照點主機的規則，設定開著就直接進桌面
                            activateHost(computer, true);
                        }
                        else {
                            // Start polling again if we're still in the foreground
                            startComputerUpdates();
                        }
                    }
                });
            }
        }).start();
    }

    private void doWakeOnLan(final ComputerDetails computer) {
        if (computer.state == ComputerDetails.State.ONLINE) {
            Toast.makeText(PcView.this, getResources().getString(R.string.wol_pc_online), Toast.LENGTH_SHORT).show();
            return;
        }

        if (computer.macAddress == null) {
            Toast.makeText(PcView.this, getResources().getString(R.string.wol_no_mac), Toast.LENGTH_SHORT).show();
            return;
        }

        new Thread(new Runnable() {
            @Override
            public void run() {
                String message;
                try {
                    WakeOnLanSender.sendWolPacket(computer);
                    message = getResources().getString(R.string.wol_waking_msg);
                } catch (IOException e) {
                    message = getResources().getString(R.string.wol_fail);
                }

                final String toastMessage = message;
                runOnUiThread(new Runnable() {
                    @Override
                    public void run() {
                        Toast.makeText(PcView.this, toastMessage, Toast.LENGTH_LONG).show();
                    }
                });
            }
        }).start();
    }

    private void doUnpair(final ComputerDetails computer) {
        if (computer.state == ComputerDetails.State.OFFLINE || computer.activeAddress == null) {
            Toast.makeText(PcView.this, getResources().getString(R.string.error_pc_offline), Toast.LENGTH_SHORT).show();
            return;
        }
        if (managerBinder == null) {
            Toast.makeText(PcView.this, getResources().getString(R.string.error_manager_not_running), Toast.LENGTH_LONG).show();
            return;
        }
        // §REVIEW-1119：同 doPair。解開配對在背景跑，欄位若被 onServiceDisconnected 清掉會在 getUniqueId NPE。
        final ComputerManagerService.ComputerManagerBinder binder = managerBinder;

        Toast.makeText(PcView.this, getResources().getString(R.string.unpairing), Toast.LENGTH_SHORT).show();
        new Thread(new Runnable() {
            @Override
            public void run() {
                NvHTTP httpConn;
                String message;
                try {
                    httpConn = new NvHTTP(ServerHelper.getCurrentAddressFromComputer(computer),
                            computer.httpsPort, binder.getUniqueId(), computer.serverCert,
                            PlatformBinding.getCryptoProvider(PcView.this));
                    if (httpConn.getPairState() == PairingManager.PairState.PAIRED) {
                        httpConn.unpair();
                        if (httpConn.getPairState() == PairingManager.PairState.NOT_PAIRED) {
                            message = getResources().getString(R.string.unpair_success);
                        }
                        else {
                            message = getResources().getString(R.string.unpair_fail);
                        }
                    }
                    else {
                        message = getResources().getString(R.string.unpair_error);
                    }
                } catch (UnknownHostException e) {
                    message = getResources().getString(R.string.error_unknown_host);
                } catch (FileNotFoundException e) {
                    message = getResources().getString(R.string.error_404);
                } catch (XmlPullParserException | IOException e) {
                    message = e.getMessage();
                    e.printStackTrace();
                }

                final String toastMessage = message;
                runOnUiThread(new Runnable() {
                    @Override
                    public void run() {
                        Toast.makeText(PcView.this, toastMessage, Toast.LENGTH_LONG).show();
                    }
                });
            }
        }).start();
    }

    private void doAppList(ComputerDetails computer, boolean newlyPaired, boolean showHiddenGames) {
        if (computer.state == ComputerDetails.State.OFFLINE) {
            Toast.makeText(PcView.this, getResources().getString(R.string.error_pc_offline), Toast.LENGTH_SHORT).show();
            return;
        }
        if (managerBinder == null) {
            Toast.makeText(PcView.this, getResources().getString(R.string.error_manager_not_running), Toast.LENGTH_LONG).show();
            return;
        }

        Intent i = new Intent(this, AppView.class);
        i.putExtra(AppView.NAME_EXTRA, computer.name);
        i.putExtra(AppView.UUID_EXTRA, computer.uuid);
        i.putExtra(AppView.NEW_PAIR_EXTRA, newlyPaired);
        i.putExtra(AppView.SHOW_HIDDEN_APPS_EXTRA, showHiddenGames);
        remindIfHostOutdated(computer, newlyPaired);
        startActivity(i);
    }

    // §UI-DESKTOP-MODE：點主機（觸控、遙控器 OK 鍵、手把 A 都走這一條）與剛配對完成共用的入口。
    // 該不該直接進桌面由 DefaultDesktopPolicy 判斷；不進桌面就照原本開應用程式清單。
    // 長按選單的「檢視所有應用程式」不走這裡，照舊開 AppView，不受這個設定影響。
    private void activateHost(ComputerDetails computer, boolean newlyPaired) {
        boolean settingEnabled = PreferenceConfiguration.readPreferences(this).defaultDesktopMode;
        boolean online = computer.state == ComputerDetails.State.ONLINE;
        boolean paired = computer.pairState == PairState.PAIRED;
        if (!DefaultDesktopPolicy.shouldTryDesktop(settingEnabled, newlyPaired, online, paired)) {
            doAppList(computer, newlyPaired, false);
            return;
        }
        if (managerBinder == null) {
            // 交給 doAppList 提示管理服務未啟動（原本的行為）
            doAppList(computer, newlyPaired, false);
            return;
        }
        startDesktopLookup(computer, newlyPaired);
    }

    // §UI-DESKTOP-MODE：先用快取找 Desktop，沒有快取或快取裡沒有時向主機取一次。
    // 讀快取與網路都在背景執行緒；等待時顯示 AppView 載入清單時同一個進度提示，可按返回取消，
    // 取消後序號會被往前推，晚到的結果比對不到序號就不會啟動串流。
    private void startDesktopLookup(final ComputerDetails computer, final boolean newlyPaired) {
        if (desktopAttemptInFlight ||
                (desktopDispatchedMs != 0 &&
                        android.os.SystemClock.elapsedRealtime() - desktopDispatchedMs < DESKTOP_RELAUNCH_GUARD_MS)) {
            return;
        }
        desktopAttemptInFlight = true;
        final int attemptId = ++desktopAttemptSequence;
        final ComputerManagerService.ComputerManagerBinder binder = managerBinder;

        // 用 binder 裡最新那份主機資料：剛配對完成時呼叫端帶來的是配對前的那份，位址與憑證要新的
        ComputerDetails fresh = computer.uuid == null ? null : binder.getComputer(computer.uuid);
        final ComputerDetails host = fresh != null ? fresh : computer;

        new Thread(new Runnable() {
            @Override
            public void run() {
                NvApp desktop = findDesktopInCache(host);
                String source = "cache";
                if (desktop == null) {
                    source = "network";
                    final SpinnerDialog spinner = SpinnerDialog.displayDialog(PcView.this,
                            getResources().getString(R.string.applist_refresh_title),
                            getResources().getString(R.string.applist_refresh_msg), false,
                            new Runnable() {
                                @Override
                                public void run() {
                                    cancelDesktopAttempt(attemptId);
                                }
                            });
                    runOnUiThread(new Runnable() {
                        @Override
                        public void run() {
                            if (desktopAttemptSequence == attemptId) {
                                desktopLoadSpinner = spinner;
                            }
                        }
                    });
                    try {
                        desktop = fetchDesktopFromHost(host, binder);
                    } catch (Exception e) {
                        LimeLog.warning("[VIPLE-UI-DESKTOP] app list fetch failed: " + e.getMessage());
                    } finally {
                        spinner.dismiss();
                    }
                }
                final NvApp foundDesktop = desktop;
                final String foundSource = source;
                runOnUiThread(new Runnable() {
                    @Override
                    public void run() {
                        onDesktopLookupFinished(host, foundDesktop, foundSource, newlyPaired, attemptId);
                    }
                });
            }
        }, "viple-desktop-lookup").start();
    }

    // 背景執行緒：先看輪詢帶回的那份清單，沒有就讀磁碟快取檔（跟 AppView 開清單時同一份）。
    private NvApp findDesktopInCache(ComputerDetails host) {
        NvApp desktop = findDesktopInRawAppList(host.rawAppList);
        if (desktop != null || host.uuid == null) {
            return desktop;
        }
        try {
            String cached = CacheHelper.readInputStreamToString(
                    CacheHelper.openCacheFileForInput(getCacheDir(), "applist", host.uuid));
            desktop = findDesktopInRawAppList(cached);
        } catch (IOException | RuntimeException e) {
            LimeLog.info("[VIPLE-UI-DESKTOP] no usable cached app list: " + e.getMessage());
        }
        return desktop;
    }

    private NvApp findDesktopInRawAppList(String rawAppList) {
        if (rawAppList == null || rawAppList.isEmpty()) {
            return null;
        }
        try {
            return findDesktop(NvHTTP.getAppListByReader(new StringReader(rawAppList)));
        } catch (IOException | XmlPullParserException | RuntimeException e) {
            LimeLog.warning("[VIPLE-UI-DESKTOP] cached app list unparsable: " + e.getMessage());
            return null;
        }
    }

    // 背景執行緒：向主機取一次清單。呼叫端負責顯示進度與攔截失敗。
    private NvApp fetchDesktopFromHost(ComputerDetails host,
                                       ComputerManagerService.ComputerManagerBinder binder)
            throws IOException, XmlPullParserException {
        NvHTTP http = new NvHTTP(ServerHelper.getCurrentAddressFromComputer(host), host.httpsPort,
                binder.getUniqueId(), host.serverCert,
                PlatformBinding.getCryptoProvider(PcView.this));
        return findDesktop(http.getAppList());
    }

    // 規則在 DefaultDesktopPolicy；這裡只把 NvApp 換成 policy 要的三項，挑到的再換回同一個 NvApp。
    private NvApp findDesktop(List<NvApp> apps) {
        if (apps == null) {
            return null;
        }
        ArrayList<DefaultDesktopPolicy.AppEntry> entries = new ArrayList<>(apps.size());
        for (NvApp app : apps) {
            entries.add(app == null ? null
                    : new DefaultDesktopPolicy.AppEntry(app.getAppName(), app.getAppId(), app.getSource()));
        }
        int index = DefaultDesktopPolicy.findDesktopIndex(entries);
        return index < 0 ? null : apps.get(index);
    }

    // UI 執行緒：查找完成（或取消後晚到）的結果。序號已被取消推走、或畫面已離開，就不啟動串流。
    private void onDesktopLookupFinished(ComputerDetails host, NvApp desktop, String source,
                                         boolean newlyPaired, int attemptId) {
        if (desktopAttemptSequence != attemptId || isDestroyed || isFinishing()) {
            if (desktopAttemptSequence == attemptId) {
                desktopAttemptInFlight = false;
            }
            return;
        }
        desktopAttemptInFlight = false;

        if (desktop == null || !inForeground || managerBinder == null) {
            // 取不到清單或沒有 Desktop：提示一句並打開原本的應用程式清單。
            // 離開前景時（例如背景配對完成）不直接開串流，照原本配對完成的路開清單。
            if (desktop == null && inForeground) {
                Toast.makeText(PcView.this,
                        getResources().getString(R.string.default_desktop_mode_unavailable, host.name),
                        Toast.LENGTH_LONG).show();
            }
            doAppList(host, newlyPaired, false);
            return;
        }

        desktopDispatchedMs = android.os.SystemClock.elapsedRealtime();
        LimeLog.info("[VIPLE-UI-DESKTOP] activate host=" + host.name + " via=default source=" + source);
        remindIfHostOutdated(host, newlyPaired);
        // 不經 AppView：串流結束（含返回鍵、連線錯誤）直接回到主機清單。
        // 別的遊戲在跑時先問、正在跑的就是 Desktop 時接續，用 ServerHelper 共用的那一套。
        ServerHelper.startWithQuitConfirmation(this, desktop, host, managerBinder, host.runningGameId);
    }

    // UI 執行緒：取消進行中的查找（進度提示的返回鍵、離開前景、畫面銷毀）。序號往前推讓晚到的結果作廢。
    private void cancelDesktopAttempt(int attemptId) {
        if (desktopAttemptSequence != attemptId) {
            return;
        }
        desktopAttemptSequence++;
        desktopAttemptInFlight = false;
        if (desktopLoadSpinner != null) {
            desktopLoadSpinner.dismiss();
            desktopLoadSpinner = null;
        }
    }

    // §HOST-OUTDATED：進入較舊的主機時提醒，同一次執行每台一次。
    // 一定要在 startActivity 之前：Android 11 起，自訂 view 的 Toast 在送出當下沒有 RESUMED 的畫面就會被系統丟掉，
    // 而 startActivity 回來時這一頁已經是 PAUSING。Toast 不依附畫面，換到遊戲清單後照樣看得到
    @SuppressWarnings("deprecation")
    private void remindIfHostOutdated(ComputerDetails computer, boolean newlyPaired) {
        // 剛配對完時 state 會先被重設成 UNKNOWN，但主機一定在線上
        boolean online = newlyPaired || computer.state == ComputerDetails.State.ONLINE;
        // 在背景配對完成（切去別的 app 輸入 PIN）時 Toast 一樣會被丟掉，留到下一次進入再提醒
        if (!inForeground ||
                !HostVersion.isOutdated(computer.isVipleStreamPeer, online, computer.vipleStreamVersion, BuildConfig.VERSION_NAME) ||
                !hostOutdatedReminded.add(computer.uuid)) {
            return;
        }
        // Android 12 起系統畫的文字 Toast 最多兩行，這一句放不下，後半句「更新主機」會被截掉，所以自己給 view
        TextView text = (TextView) getLayoutInflater().inflate(R.layout.vs_toast, null);
        text.setText(getString(R.string.pcview_host_outdated_toast, computer.name,
                HostVersion.display(computer.vipleStreamVersion)));
        Toast toast = new Toast(this);
        toast.setView(text);
        toast.setDuration(Toast.LENGTH_LONG);
        toast.show();
    }

    private void showHostOutdatedDialog(ComputerDetails details) {
        if (hostOutdatedDialog != null && hostOutdatedDialog.isShowing()) {
            return;
        }
        hostOutdatedDialog = new AlertDialog.Builder(this)
                .setTitle(R.string.pcview_menu_update_host)
                .setMessage(getString(R.string.pcview_host_outdated_message, details.name,
                        HostVersion.display(details.vipleStreamVersion), BuildConfig.VERSION_NAME, RELEASES_PAGE))
                .setPositiveButton(android.R.string.ok, null)
                .show();
    }

    @Override
    public boolean onContextItemSelected(MenuItem item) {
        // §REVIEW-1104：改以電腦 uuid 查詢目標 ComputerObject，避免索引位移操作到錯誤主機
        ComputerObject selectedComputer = null;
        if (contextMenuComputerUuid != null) {
            for (int i = 0; i < pcGridAdapter.getCount(); i++) {
                ComputerObject candidate = (ComputerObject) pcGridAdapter.getItem(i);
                if (contextMenuComputerUuid.equals(candidate.details.uuid)) {
                    selectedComputer = candidate;
                    break;
                }
            }
        }
        if (selectedComputer == null) {
            return super.onContextItemSelected(item);
        }
        final ComputerObject computer = selectedComputer;
        switch (item.getItemId()) {
            case PAIR_ID:
                doPair(computer.details);
                return true;

            case UNPAIR_ID:
                doUnpair(computer.details);
                return true;

            case WOL_ID:
                doWakeOnLan(computer.details);
                return true;

            case DELETE_ID:
                if (ActivityManager.isUserAMonkey()) {
                    LimeLog.info("Ignoring delete PC request from monkey");
                    return true;
                }
                confirmDeleteComputer(computer.details);
                return true;

            case FULL_APP_LIST_ID:
                doAppList(computer.details, false, true);
                return true;

            case GLASSES_VR_APPS_ID:
                ServerHelper.doPickGlassesVrApp(PcView.this, computer.details, managerBinder);
                return true;

            case RESUME_ID:
                if (managerBinder == null) {
                    Toast.makeText(PcView.this, getResources().getString(R.string.error_manager_not_running), Toast.LENGTH_LONG).show();
                    return true;
                }

                ServerHelper.doStart(this, new NvApp("app", computer.details.runningGameId, false), computer.details, managerBinder);
                return true;

            case QUIT_ID:
                if (managerBinder == null) {
                    Toast.makeText(PcView.this, getResources().getString(R.string.error_manager_not_running), Toast.LENGTH_LONG).show();
                    return true;
                }

                // Display a confirmation dialog first
                UiHelper.displayQuitConfirmationDialog(this, new Runnable() {
                    @Override
                    public void run() {
                        ServerHelper.doQuit(PcView.this, computer.details,
                                new NvApp("app", 0, false), managerBinder, null);
                    }
                }, null);
                return true;

            case UPDATE_HOST_ID:
                showHostOutdatedDialog(computer.details);
                return true;

            case VIEW_DETAILS_ID:
                Dialog.displayDialog(PcView.this, getResources().getString(R.string.title_details),
                        computer.details.toString() + "App Version: " + BuildConfig.VERSION_NAME, false);
                return true;

            case TEST_NETWORK_ID:
                ServerHelper.doNetworkTest(PcView.this);
                return true;

            case GAMESTREAM_EOL_ID:
                HelpLauncher.launchGameStreamEolFaq(PcView.this);
                return true;

            default:
                return super.onContextItemSelected(item);
        }
    }
    
    private void removeComputer(ComputerDetails details) {
        managerBinder.removeComputer(details);

        new DiskAssetLoader(this).deleteAssetsForComputer(details.uuid);

        // Delete hidden games preference value
        getSharedPreferences(AppView.HIDDEN_APPS_PREF_FILENAME, MODE_PRIVATE)
                .edit()
                .remove(details.uuid)
                .apply();
        getSharedPreferences(AppView.STEAM_PROFILE_PREF_FILENAME, MODE_PRIVATE)
                .edit()
                .remove(details.uuid)
                .apply();

        for (int i = 0; i < pcGridAdapter.getCount(); i++) {
            ComputerObject computer = (ComputerObject) pcGridAdapter.getItem(i);

            if (details.equals(computer.details)) {
                // Disable or delete shortcuts referencing this PC
                shortcutHelper.disableComputerShortcut(details,
                        getResources().getString(R.string.scut_deleted_pc));

                pcGridAdapter.removeComputer(computer);
                pcGridAdapter.notifyDataSetChanged();

                if (pcGridAdapter.getCount() == 0) {
                    // Show the "Discovery in progress" view
                    noPcFoundLayout.setVisibility(View.VISIBLE);
                }

                break;
            }
        }
    }
    
    private void confirmDeleteComputer(final ComputerDetails details) {
        UiHelper.displayDeletePcConfirmationDialog(this, details, new Runnable() {
            @Override
            public void run() {
                if (managerBinder == null) {
                    Toast.makeText(PcView.this, getResources().getString(R.string.error_manager_not_running), Toast.LENGTH_LONG).show();
                    return;
                }
                removeComputer(details);
            }
        }, null);
    }

    // §REVIEW-1223 U1：主機的身分和配對時不同（重裝過、或憑證重建過），光等不會好。說明原因，讓使用者選重新配對或刪除。
    // 對話框最多三顆按鈕；它正在回應，喚醒用不到，要喚醒的話長按主機還是有。
    private void showCertMismatchDialog(final ComputerDetails details) {
        if (certMismatchDialog != null && certMismatchDialog.isShowing()) {
            return;
        }
        AlertDialog.Builder builder = new AlertDialog.Builder(this)
                .setTitle(details.name)
                .setMessage(getResources().getString(R.string.pc_identity_changed, details.name))
                .setNegativeButton(android.R.string.cancel, null)
                .setNeutralButton(R.string.pcview_menu_delete_pc, new DialogInterface.OnClickListener() {
                    @Override
                    public void onClick(DialogInterface d, int which) {
                        confirmDeleteComputer(details);
                    }
                })
                .setPositiveButton(R.string.pcview_menu_pair_pc, new DialogInterface.OnClickListener() {
                    @Override
                    public void onClick(DialogInterface d, int which) {
                        pairAgain(details);
                    }
                });
        certMismatchDialog = builder.show();
    }

    // 清掉這台釘選的憑證、重新查一次狀態，再走第一次配對的流程。沒先清掉的話，新憑證和釘選的不同，配對會被擋下來
    private void pairAgain(final ComputerDetails details) {
        final ComputerManagerService.ComputerManagerBinder binder = managerBinder;
        if (binder == null) {
            Toast.makeText(PcView.this, getResources().getString(R.string.error_manager_not_running), Toast.LENGTH_LONG).show();
            return;
        }
        // 重新查狀態可能要好幾秒，先讓使用者知道有收到
        Toast.makeText(PcView.this, getResources().getString(R.string.pairing), Toast.LENGTH_SHORT).show();
        new Thread(() -> {
            final ComputerDetails fresh;
            try {
                fresh = binder.forgetPairing(details.uuid);
            } catch (InterruptedException e) {
                return;
            }
            runOnUiThread(() -> {
                if (fresh != null && !isDestroyed && inForeground) {
                    doPair(fresh);
                }
            });
        }).start();
    }

    private void updateComputer(ComputerDetails details) {
        ComputerObject existingEntry = null;

        for (int i = 0; i < pcGridAdapter.getCount(); i++) {
            ComputerObject computer = (ComputerObject) pcGridAdapter.getItem(i);

            // Check if this is the same computer
            // §REVIEW-1215 R036：ComputerManagerService.tryPollIp 已拒絕 uuid 為 null 的 serverinfo
            if (details.uuid.equals(computer.details.uuid)) {
                existingEntry = computer;
                break;
            }
        }

        // 輪詢每 1.5 秒通知一次，傳進來的多半是同一個 details 物件；
        // 格子用到的值沒變就不重排、不重綁、不重畫。
        boolean changed;
        if (existingEntry != null) {
            // Replace the information in the existing entry
            existingEntry.details = details;
            changed = existingEntry.syncShown();
        }
        else {
            // Add a new entry
            existingEntry = new ComputerObject(details);
            pcGridAdapter.addComputer(existingEntry);

            // Remove the "Discovery in progress" view
            noPcFoundLayout.setVisibility(View.INVISIBLE);
            changed = true;
        }

        if (existingEntry.shownHostOutdated && hostOutdatedLogged.add(details.uuid)) {
            LimeLog.info("[VIPLE-HOST-OUTDATED] server=" + existingEntry.shownHostVersion + " client=" + BuildConfig.VERSION_NAME);
        }

        // Notify the view that the data has changed
        if (changed) {
            pcGridAdapter.notifyDataSetChanged();
            focusGridOnFirstHost();
        }
    }

    @Override
    public int getAdapterFragmentLayoutId() {
        return R.layout.pc_grid_view;
    }

    @Override
    public void receiveAbsListView(AbsListView listView) {
        listView.setAdapter(pcGridAdapter);
        listView.setOnItemClickListener(new OnItemClickListener() {
            @Override
            public void onItemClick(AdapterView<?> arg0, View arg1, int pos,
                                    long id) {
                ComputerObject computer = (ComputerObject) pcGridAdapter.getItem(pos);
                if (computer.details.state == ComputerDetails.State.OFFLINE && computer.details.certMismatch) {
                    showCertMismatchDialog(computer.details);
                } else if (computer.details.state == ComputerDetails.State.UNKNOWN ||
                    computer.details.state == ComputerDetails.State.OFFLINE) {
                    // Open the context menu if a PC is offline or refreshing
                    openContextMenu(arg1);
                } else if (computer.details.pairState != PairState.PAIRED) {
                    // Pair an unpaired machine by default
                    doPair(computer.details);
                } else {
                    // §UI-DESKTOP-MODE：設定關著時 activateHost 就照原本開應用程式清單
                    activateHost(computer.details, false);
                }
            }
        });
        UiHelper.applyStatusBarPadding(listView);
        registerForContextMenu(listView);
        gridHadFocus = false; // 換過版面（轉向）的格線是新的
        focusGridOnFirstHost();
    }

    // 遙控器與手把：格線是空的時候不能聚焦，開場焦點會落在設定按鈕，按確定就進了設定而不是連主機。
    // 第一次有主機可以選就把焦點交給格線；使用者已經自己移到別的按鈕就不搶
    private void focusGridOnFirstHost() {
        final View grid = findViewById(R.id.fragmentView);
        if (gridHadFocus || grid == null || grid.isInTouchMode() || pcGridAdapter.getCount() == 0) {
            return;
        }
        final View focused = getCurrentFocus();
        gridHadFocus = focused != null && focused.getId() != R.id.settingsButton || grid.requestFocus();
    }

    private void maybeAskLogDropConsent() {
        if (logDropConsentScheduled) {
            return;
        }
        if (logDropConsentDialog != null && logDropConsentDialog.isShowing()) {
            return;
        }
        if (!LogDrop.isConfigured() || !"".equals(LogDrop.consent(this))) {
            return;
        }
        logDropConsentScheduled = true;
        logDropConsentWaits = 0;
        logDropHandler.post(logDropConsentPoll);
    }

    private boolean decoderCrashPending() {
        // §LOGDROP：當機對話框要等使用者關掉才寫 LastNotifiedCrashCount。同一時間問同意會疊兩個。
        SharedPreferences prefs = getSharedPreferences("DecoderTombstone", MODE_PRIVATE);
        int crashCount = prefs.getInt("CrashCount", 0);
        int notified = prefs.getInt("LastNotifiedCrashCount", 0);
        return crashCount != 0 && crashCount != notified;
    }

    private void showLogDropConsent() {
        if (isDestroyed || isFinishing() || !inForeground) {
            return;
        }
        if (!LogDrop.isConfigured() || !"".equals(LogDrop.consent(this))) {
            return;
        }
        if (logDropConsentDialog != null && logDropConsentDialog.isShowing()) {
            return;
        }
        AlertDialog dialog = new AlertDialog.Builder(this)
                .setTitle(R.string.logdrop_consent_title)
                .setMessage(R.string.logdrop_consent_message)
                .setCancelable(false)
                .setPositiveButton(R.string.logdrop_consent_yes, new DialogInterface.OnClickListener() {
                    @Override
                    public void onClick(DialogInterface d, int which) {
                        LogDrop.setConsent(PcView.this, true);
                    }
                })
                .setNegativeButton(R.string.logdrop_consent_no, new DialogInterface.OnClickListener() {
                    @Override
                    public void onClick(DialogInterface d, int which) {
                        LogDrop.setConsent(PcView.this, false);
                    }
                })
                .create();
        dialog.setCanceledOnTouchOutside(false);
        try {
            dialog.show();
        } catch (RuntimeException error) {
            return;
        }
        logDropConsentDialog = dialog;
    }

    private void dismissLogDropConsent() {
        logDropHandler.removeCallbacks(logDropConsentPoll);
        logDropConsentScheduled = false;
        AlertDialog dialog = logDropConsentDialog;
        logDropConsentDialog = null;
        if (dialog == null) {
            return;
        }
        try {
            if (dialog.isShowing()) {
                dialog.dismiss();
            }
        } catch (RuntimeException ignored) {
            // §LOGDROP：視窗已經被系統拿掉時，不能順便把沒選的同意寫成拒絕。
        }
    }

    private String findOnlineVipleServerVersion() {
        if (pcGridAdapter == null) {
            return "";
        }
        String fallback = "";
        for (int i = 0; i < pcGridAdapter.getCount(); i++) {
            ComputerObject obj = (ComputerObject) pcGridAdapter.getItem(i);
            if (obj == null || obj.details == null || obj.details.vipleStreamVersion == null) {
                continue;
            }
            String ver = obj.details.vipleStreamVersion.trim();
            if (ver.isEmpty()) {
                continue;
            }
            if (obj.details.state == ComputerDetails.State.ONLINE) {
                return ver;
            }
            if (fallback.isEmpty()) {
                fallback = ver;
            }
        }
        return fallback;
    }

    public static class ComputerObject {
        public ComputerDetails details;

        // 格子實際畫的值（PcGridAdapter 只讀這幾個）。details 是輪詢執行緒原地更新的
        // 同一個物件，拿它比不出「跟上次畫的有沒有不同」，所以另存一份只在 UI 執行緒
        // 更新的；畫面讀這一份，就不會有「比對時與畫出時讀到不同值」的空窗。
        public ComputerDetails.State shownState;
        public PairState shownPairState;
        public String shownName;
        public boolean shownViplePeer;
        public boolean shownCertMismatch;
        public String shownHostVersion;  // §HOST-OUTDATED：null＝不是 VipleStream 主機，或還沒連上過
        public boolean shownHostOutdated;

        public ComputerObject(ComputerDetails details) {
            if (details == null) {
                throw new IllegalArgumentException("details must not be null");
            }
            this.details = details;
            syncShown();
        }

        // 把 details 目前的值抄進畫面用的那一份，回傳有沒有任何一項變了。只在 UI 執行緒呼叫。
        public boolean syncShown() {
            ComputerDetails.State state = details.state;
            PairState pairState = details.pairState;
            String name = details.name;
            boolean viplePeer = details.isVipleStreamPeer;
            boolean certMismatch = details.certMismatch;
            String rawVersion = details.vipleStreamVersion;  // 要在 isVipleStreamPeer 之後讀，見 ComputerDetails.update()
            String hostVersion = viplePeer ? HostVersion.display(rawVersion) : null;
            boolean hostOutdated = HostVersion.isOutdated(viplePeer, state == ComputerDetails.State.ONLINE,
                    rawVersion, BuildConfig.VERSION_NAME);

            boolean changed = state != shownState || pairState != shownPairState ||
                    viplePeer != shownViplePeer || certMismatch != shownCertMismatch || hostOutdated != shownHostOutdated ||
                    !Objects.equals(hostVersion, shownHostVersion) || !Objects.equals(name, shownName);

            shownState = state;
            shownPairState = pairState;
            shownName = name;
            shownViplePeer = viplePeer;
            shownCertMismatch = certMismatch;
            shownHostVersion = hostVersion;
            shownHostOutdated = hostOutdated;
            return changed;
        }

        @Override
        public String toString() {
            return details.name;
        }
    }
}
