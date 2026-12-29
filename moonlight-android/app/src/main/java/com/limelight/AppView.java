package com.limelight;

import java.io.FileNotFoundException;
import java.io.IOException;
import java.io.StringReader;
import java.security.cert.CertificateEncodingException;
import java.util.ArrayList;
import java.util.EnumMap;
import java.util.EnumSet;
import java.util.HashSet;
import java.util.LinkedList;
import java.util.List;
import java.util.Map;

import com.limelight.binding.PlatformBinding;
import com.limelight.computers.ComputerManagerListener;
import com.limelight.computers.ComputerManagerService;
import com.limelight.glasses.GlassesVrLaunch;
import com.limelight.grid.AppGridAdapter;
import com.limelight.grid.AppListFilter;
import com.limelight.grid.assets.CachedAppAssetLoader;
import com.limelight.nvstream.http.ComputerDetails;
import com.limelight.nvstream.http.HostHttpResponseException;
import com.limelight.nvstream.http.NvApp;
import com.limelight.nvstream.http.NvHTTP;
import com.limelight.nvstream.http.PairingManager;
import com.limelight.nvstream.http.SteamProfile;
import com.limelight.nvstream.http.SteamSwitchStatus;
import com.limelight.preferences.PreferenceConfiguration;
import com.limelight.ui.AdapterFragment;
import com.limelight.ui.AdapterFragmentCallbacks;
import com.limelight.utils.CacheHelper;
import com.limelight.utils.Dialog;
import com.limelight.utils.QuestSupport;
import com.limelight.utils.VrLaunch;
import com.limelight.utils.ServerHelper;
import com.limelight.vr.VrStreamActivity;
import com.limelight.utils.ShortcutHelper;
import com.limelight.utils.SpinnerDialog;
import com.limelight.utils.SteamProfileGate;
import com.limelight.utils.UiHelper;

import android.app.Activity;
import android.app.Service;
import android.content.BroadcastReceiver;
import android.content.ComponentName;
import android.content.Intent;
import android.content.ServiceConnection;
import android.content.SharedPreferences;
import android.content.res.Configuration;
import android.graphics.Bitmap;
import android.graphics.drawable.BitmapDrawable;
import android.os.Build;
import android.os.Bundle;
import android.os.Handler;
import android.os.IBinder;
import android.os.Looper;
import android.os.SystemClock;
import android.text.Editable;
import android.text.TextWatcher;
import android.view.ContextMenu;
import android.view.KeyEvent;
import android.view.Menu;
import android.view.MenuItem;
import android.view.MotionEvent;
import android.view.View;
import android.view.ViewParent;
import android.view.ContextMenu.ContextMenuInfo;
import android.view.inputmethod.BaseInputConnection;
import android.view.inputmethod.EditorInfo;
import android.view.inputmethod.InputMethodManager;
import android.widget.AbsListView;
import android.widget.AdapterView;
import android.widget.AdapterView.OnItemClickListener;
import android.widget.ArrayAdapter;
import android.widget.Button;
import android.widget.EditText;
import android.widget.GridView;
import android.widget.HorizontalScrollView;
import android.widget.ImageButton;
import android.widget.ImageView;
import android.widget.ProgressBar;
import android.widget.LinearLayout;
import android.widget.Spinner;
import android.widget.TextView;
import android.widget.Toast;
import android.widget.AdapterView.AdapterContextMenuInfo;
import android.window.OnBackInvokedCallback;
import android.window.OnBackInvokedDispatcher;

import org.xmlpull.v1.XmlPullParserException;

public class AppView extends Activity implements AdapterFragmentCallbacks {
    private AppGridAdapter appGridAdapter;
    private String uuidString;
    private ShortcutHelper shortcutHelper;

    private ComputerDetails computer;
    private ComputerManagerService.ApplistPoller poller;
    private final Object appListPollerLock = new Object();
    private boolean appListPollerStarted;
    private SpinnerDialog blockingLoadSpinner;
    private String lastRawApplist;
    // §REVIEW-1215 R034：由輪詢執行緒寫入、UI 執行緒讀取，改為 volatile 確保跨執行緒可見性
    private volatile int lastRunningAppId;
    // §REVIEW-1215 R034：由 UI 執行緒寫入、輪詢執行緒監聽器讀取，改為 volatile 確保跨執行緒可見性
    private volatile boolean suspendGridUpdates;
    // §REVIEW-1104：將 inForeground 設為 volatile，並新增 contextMenuAppId 與完整應用清單 allApps
    private volatile boolean inForeground;
    // §APP-TAP：回到清單之後這麼久以內的觸控與焦點要留紀錄，查「串流剛結束時點擊沒有反應」停在哪一步
    private static final long TAP_DIAG_MS = 3000;
    private long resumedAtMs;
    private int contextMenuAppId;
    private BroadcastReceiver glassesUsbWatcher;
    private final ArrayList<AppObject> allApps = new ArrayList<>();
    private boolean showHiddenApps;
    private HashSet<Integer> hiddenAppIds = new HashSet<>();

    // app 選單過濾列與搜尋狀態（只在 UI 執行緒用）
    private View appFilterBar;
    private HorizontalScrollView appFilterTabsScroll;
    private LinearLayout appFilterTabs;
    private EditText appFilterSearchInput;
    private ImageButton appFilterSearchButton;
    private TextView appFilterCount;
    private View appFilterEmpty;
    private Button appFilterShowAllButton;
    private final Map<AppListFilter.Tab, TextView> filterTabViews =
            new EnumMap<>(AppListFilter.Tab.class);
    private final EnumSet<AppListFilter.Tab> filterShownTabs =
            EnumSet.noneOf(AppListFilter.Tab.class);
    private AppListFilter.Tab filterTab = AppListFilter.Tab.ALL;
    private String filterAppliedQuery = "";
    // 換分頁後原本選的不在，會先停在第一款（filterAutoAppId）。那不是使用者選的，記住原本那一款，切回來時選回它
    private long filterWantedAppId = AdapterView.INVALID_ROW_ID;
    private long filterAutoAppId = AdapterView.INVALID_ROW_ID;
    private boolean filterVisibilityDecided;
    private boolean filterBarVisible;
    private boolean narrowSearchExpanded;
    private boolean updatingSearchText;
    private Handler filterHandler;
    private Runnable pendingSearchApply;
    private boolean backCallbackRegistered;
    private OnBackInvokedCallback onBackInvokedCallback;

    // 這一頁建立的時刻，[VIPLE-APPLIST] 的時間從這裡算
    private long createdAtMs;
    // 格線有過可以選的遊戲（只在 UI 執行緒用），見 focusGridOnFirstContent
    private boolean gridHadContent;

    // VipleStream H.4: Steam profile dropdown state.  Populated by
    // /steamprofiles once the host is known to be reachable (the game
    // grid never waits for it); spinner fires onItemSelected when the
    // user picks a different account, kicking off the async switch.
    private final SteamProfileGate steamProfileGate = new SteamProfileGate();
    private LinearLayout steamProfileBar;
    private Spinner      steamProfileSpinner;
    private LinkedList<SteamProfile> steamProfiles = new LinkedList<>();
    // §REVIEW-1215 R034：記錄 spinner 目前已同步到的位置，用來忽略初始 layout 與程式 setSelection 的回呼，不再靠 post 清旗標
    private int steamProfileSelectionIdx = -1;
    // Latches true during a switch + the post-switch refresh window
    // so a stray spinner change doesn't fire a second switch.
    private boolean steamSwitchInProgress = false;
    // §REVIEW-1215 R034：Steam 帳號切換的背景執行緒與取消旗標，Activity 銷毀時要立刻停止並避免操作舊 Activity
    private volatile Thread steamSwitchThread;
    private volatile boolean steamSwitchCancelled;

    private final static int START_OR_RESUME_ID = 1;
    private final static int QUIT_ID = 2;
    private final static int START_WITH_QUIT = 4;
    private final static int VIEW_DETAILS_ID = 5;
    private final static int CREATE_SHORTCUT_ID = 6;
    private final static int HIDE_APP_ID = 7;
    private final static int VR_PCVR_ID = 8;
    private final static int VR_SCREEN_ID = 9;
    private final static int GLASSES_VR_ID = 10;

    public final static String HIDDEN_APPS_PREF_FILENAME = "HiddenApps";
    // uuid → 上次打開遊戲頁時這台主機有沒有 Steam 帳號清單
    public final static String STEAM_PROFILE_PREF_FILENAME = "SteamProfileHosts";
    // uuid → 上次記住的 app 選單分頁（只存 all／vr／flat）
    public final static String APP_FILTER_PREF_FILENAME = "AppFilterTabs";

    public final static String NAME_EXTRA = "Name";
    public final static String UUID_EXTRA = "UUID";
    public final static String NEW_PAIR_EXTRA = "NewPair";
    public final static String SHOW_HIDDEN_APPS_EXTRA = "ShowHiddenApps";

    // §REVIEW-1215 R034：onServiceDisconnected（主執行緒）與服務連線執行緒會跨執行緒讀寫，改為 volatile
    private volatile ComputerManagerService.ComputerManagerBinder managerBinder;
    private boolean serviceBound;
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
                    // §REVIEW-1104：等待服務就緒後確認 Activity 未結束，避免離開畫面後才啟動輪詢導致洩漏
                    if (isFinishing()) {
                        return;
                    }

                    // Get the computer object
                    computer = localBinder.getComputer(uuidString);
                    if (computer == null) {
                        finish();
                        return;
                    }

                    // Add a launcher shortcut for this PC (forced, since this is user interaction)
                    shortcutHelper.createAppViewShortcut(computer, true, getIntent().getBooleanExtra(NEW_PAIR_EXTRA, false));
                    shortcutHelper.reportComputerShortcutUsed(computer);

                    try {
                        appGridAdapter = new AppGridAdapter(AppView.this,
                                PreferenceConfiguration.readPreferences(AppView.this),
                                computer, localBinder.getUniqueId(),
                                showHiddenApps);
                    } catch (Exception e) {
                        e.printStackTrace();
                        finish();
                        return;
                    }

                    appGridAdapter.updateHiddenApps(hiddenAppIds, true);

                    // Now make the binder visible. We must do this after appGridAdapter
                    // is set to prevent us from reaching updateUiWithServerinfo() and
                    // touching the appGridAdapter prior to initialization.
                    managerBinder = localBinder;

                    // Load the app grid with cached data (if possible).
                    // This must be done _before_ startComputerUpdates()
                    // so the initial serverinfo response can update the running
                    // icon.
                    populateAppGridWithCache();

                    // Start updates.  This also requests the Steam account
                    // list (H.4) as soon as the host is known to be online,
                    // on its own thread: the grid must not wait for it.
                    startComputerUpdates();

                    runOnUiThread(new Runnable() {
                        @Override
                        public void run() {
                            if (isFinishing() || isChangingConfigurations()) {
                                return;
                            }

                            // Despite my best efforts to catch all conditions that could
                            // cause the activity to be destroyed when we try to commit
                            // I haven't been able to, so we have this try-catch block.
                            try {
                                getFragmentManager().beginTransaction()
                                        .replace(R.id.appFragmentContainer, new AdapterFragment())
                                        .commitAllowingStateLoss();
                            } catch (IllegalStateException e) {
                                e.printStackTrace();
                            }
                            LimeLog.info("[VIPLE-APPLIST] games shown +" + (SystemClock.elapsedRealtime() - createdAtMs)
                                    + "ms count=" + appGridAdapter.getCount());
                        }
                    });
                }
            }.start();
        }

        public void onServiceDisconnected(ComponentName className) {
            managerBinder = null;
        }
    };

    @Override
    public void onConfigurationChanged(Configuration newConfig) {
        super.onConfigurationChanged(newConfig);

        if (appFilterBar != null) {
            // 過濾狀態保留；寬度跨過 600dp 時切換直式搜尋鈕／直接顯示輸入框
            if (newConfig.screenWidthDp >= 600) {
                narrowSearchExpanded = false;
            } else if (hasSearchText()) {
                narrowSearchExpanded = true;
            }
            updateFilterUiState();
        }

        // If appGridAdapter is initialized, let it know about the configuration change.
        // If not, it will pick it up when it initializes.
        if (appGridAdapter != null) {
            // Update the app grid adapter to create grid items with the correct layout
            appGridAdapter.updateLayoutWithPreferences(this, PreferenceConfiguration.readPreferences(this));

            try {
                // Reinflate the app grid itself to pick up the layout change
                getFragmentManager().beginTransaction()
                        .replace(R.id.appFragmentContainer, new AdapterFragment())
                        .commitAllowingStateLoss();
            } catch (IllegalStateException e) {
                e.printStackTrace();
            }
        }
    }

    private void startComputerUpdates() {
        // Don't start polling if we're not bound or in the foreground
        // §REVIEW-1215 R034：先取區域變數再判空並全程使用，避免 onServiceDisconnected 設 null 後解參考 NPE
        final ComputerManagerService.ComputerManagerBinder binder = managerBinder;
        // §REVIEW-1104：呼叫 startPolling 前確認畫面仍在前景且 Activity 未結束，避免 stop 後才啟動輪詢導致洩漏
        if (binder == null || !inForeground || isFinishing()) {
            return;
        }

        binder.startPolling(new ComputerManagerListener() {
            @Override
            public void notifyComputerUpdated(final ComputerDetails details) {
                // Do nothing if updates are suspended
                if (suspendGridUpdates) {
                    return;
                }

                // Don't care about other computers
                if (!details.uuid.equalsIgnoreCase(uuidString)) {
                    return;
                }

                if (details.state == ComputerDetails.State.OFFLINE) {
                    // The PC is unreachable now
                    AppView.this.runOnUiThread(new Runnable() {
                        @Override
                        public void run() {
                            // Display a toast to the user and quit the activity
                            Toast.makeText(AppView.this, getResources().getText(R.string.lost_connection), Toast.LENGTH_SHORT).show();
                            finish();
                        }
                    });

                    return;
                }

                // Close immediately if the PC is no longer paired
                if (details.state == ComputerDetails.State.ONLINE && details.pairState != PairingManager.PairState.PAIRED) {
                    AppView.this.runOnUiThread(new Runnable() {
                        @Override
                        public void run() {
                            // Disable shortcuts referencing this PC for now
                            shortcutHelper.disableComputerShortcut(details,
                                    getResources().getString(R.string.scut_not_paired));

                            // Display a toast to the user and quit the activity
                            Toast.makeText(AppView.this, getResources().getText(R.string.scut_not_paired), Toast.LENGTH_SHORT).show();
                            finish();
                        }
                    });

                    return;
                }

                requestSteamProfilesIfNeeded(details);

                // App list is the same or empty
                if (details.rawAppList == null || details.rawAppList.equals(lastRawApplist)) {

                    // Let's check if the running app ID changed
                    if (details.runningGameId != lastRunningAppId) {
                        // Update the currently running game using the app ID
                        LimeLog.info("[VIPLE-APPTAP] running app " + lastRunningAppId + " -> " + details.runningGameId);
                        lastRunningAppId = details.runningGameId;
                        updateUiWithServerinfo(details);
                    }

                    return;
                }

                lastRunningAppId = details.runningGameId;
                lastRawApplist = details.rawAppList;

                try {
                    updateUiWithAppList(NvHTTP.getAppListByReader(new StringReader(details.rawAppList)));
                    updateUiWithServerinfo(details);

                    if (blockingLoadSpinner != null) {
                        blockingLoadSpinner.dismiss();
                        blockingLoadSpinner = null;
                    }
                } catch (XmlPullParserException | IOException e) {
                    e.printStackTrace();
                }
            }
        });

        synchronized (appListPollerLock) {
            // §REVIEW-1104：若 startPolling 期間畫面已離開前景，立即補停輪詢並放棄啟動 poller
            if (!inForeground || isFinishing()) {
                binder.stopPolling();
                return;
            }
            if (poller == null) {
                // §REVIEW-1215 R034：使用區域變數 binder，避免 managerBinder 已在別的執行緒被設為 null
                poller = binder.createAppListPoller(computer);
            }
            // §REVIEW-1104：onResume 與服務執行緒都會進來，已啟動就不要再 start()，否則舊執行緒參考被蓋掉、停不掉
            if (!appListPollerStarted) {
                poller.start();
                appListPollerStarted = true;
            }
        }
    }

    private void stopComputerUpdates() {
        // §REVIEW-1215 R034：先取區域變數再使用，避免 onServiceDisconnected 設 null 後 NPE
        final ComputerManagerService.ComputerManagerBinder binder = managerBinder;
        synchronized (appListPollerLock) {
            if (poller != null) {
                poller.stop();
                // §REVIEW-1104：停掉之後才允許下一輪 start()，與 appListPollerStarted 成對
                appListPollerStarted = false;
            }
        }

        if (binder != null) {
            binder.stopPolling();
        }

        if (appGridAdapter != null) {
            appGridAdapter.cancelQueuedOperations();
        }
    }

    @Override
    protected void onCreate(Bundle savedInstanceState) {
        super.onCreate(savedInstanceState);

        createdAtMs = SystemClock.elapsedRealtime();

        // Assume we're in the foreground when created to avoid a race
        // between binding to CMS and onResume()
        inForeground = true;

        shortcutHelper = new ShortcutHelper(this);

        UiHelper.setLocale(this);

        setContentView(R.layout.activity_app_view);

        // VipleStream: Safe/Bold editorial tuning. See PcView.initializeViews
        // for the mirror call. Safe shrinks display text + hides §NN meta
        // rows on tagged TextViews.
        com.limelight.ui.VsDesignVariant.apply(
            findViewById(android.R.id.content), this);

        // Allow floating expanded PiP overlays while browsing apps
        if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.TIRAMISU) {
            setShouldDockBigOverlays(false);
        }

        UiHelper.notifyNewRootView(this);

        showHiddenApps = getIntent().getBooleanExtra(SHOW_HIDDEN_APPS_EXTRA, false);
        uuidString = getIntent().getStringExtra(UUID_EXTRA);

        if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.TIRAMISU) {
            onBackInvokedCallback = new OnBackInvokedCallback() {
                @Override
                public void onBackInvoked() {
                    // 只有搜尋開著時才註冊；關掉後會解註冊，下一次返回才離開頁面。
                    if (isSearchOpen()) {
                        closeSearch();
                    }
                }
            };
        }
        setupFilterViews();

        SharedPreferences hiddenAppsPrefs = getSharedPreferences(HIDDEN_APPS_PREF_FILENAME, MODE_PRIVATE);
        for (String hiddenAppIdStr : hiddenAppsPrefs.getStringSet(uuidString, new HashSet<String>())) {
            hiddenAppIds.add(Integer.parseInt(hiddenAppIdStr));
        }

        String computerName = getIntent().getStringExtra(NAME_EXTRA);

        TextView label = findViewById(R.id.appListText);
        setTitle(computerName);
        label.setText(computerName);

        // VipleStream H.4: cache the dropdown views.  Visibility starts
        // at GONE in the layout and is flipped only when the host turns
        // out to be a VipleStream peer with a non-empty Steam profile
        // list — keeps the AppView pixel-perfect identical against
        // vanilla Sunshine hosts.
        steamProfileBar     = findViewById(R.id.steamProfileBar);
        steamProfileSpinner = findViewById(R.id.steamProfileSpinner);
        // 上次這台主機有帳號清單：先把那一列的位置空出來（看不到、也拿不到焦點）。
        // 清單比遊戲晚到，那時才加這一列的話，遊戲會往下跳，正要點的人就點錯
        if (getSharedPreferences(STEAM_PROFILE_PREF_FILENAME, MODE_PRIVATE).getBoolean(uuidString, false)) {
            // 放一個空白項目，高度才會跟真的清單一樣
            steamProfileSpinner.setAdapter(new ArrayAdapter<>(this, android.R.layout.simple_spinner_item, new String[] {" "}));
            steamProfileBar.setVisibility(View.INVISIBLE);
        }

        // Bind to the computer manager service
        // §REVIEW-1104：bind 成功就記住，onDestroy 一律 unbind；不要等 managerBinder，連上前 finish 會漏 ServiceConnection
        serviceBound = bindService(new Intent(this, ComputerManagerService.class), serviceConnection,
                Service.BIND_AUTO_CREATE);
    }

    private void updateHiddenApps(boolean hideImmediately) {
        HashSet<String> hiddenAppIdStringSet = new HashSet<>();

        for (Integer hiddenAppId : hiddenAppIds) {
            hiddenAppIdStringSet.add(hiddenAppId.toString());
        }

        getSharedPreferences(HIDDEN_APPS_PREF_FILENAME, MODE_PRIVATE)
                .edit()
                .putStringSet(uuidString, hiddenAppIdStringSet)
                .apply();

        appGridAdapter.updateHiddenApps(hiddenAppIds, hideImmediately);
        updateVisibleFilterTabs();
        updateFilterUiState();
    }

    // ── app 選單過濾列（分頁、搜尋、空結果） ───────────────────────────────

    private void setupFilterViews() {
        appFilterBar = findViewById(R.id.appFilterBar);
        appFilterTabsScroll = findViewById(R.id.appFilterTabsScroll);
        appFilterTabs = findViewById(R.id.appFilterTabs);
        appFilterSearchInput = findViewById(R.id.appFilterSearchInput);
        appFilterSearchButton = findViewById(R.id.appFilterSearchButton);
        appFilterCount = findViewById(R.id.appFilterCount);
        appFilterEmpty = findViewById(R.id.appFilterEmpty);
        appFilterShowAllButton = findViewById(R.id.appFilterShowAllButton);
        filterHandler = new Handler(Looper.getMainLooper());

        filterTab = loadRememberedFilterTab();

        for (final AppListFilter.Tab tab : AppListFilter.Tab.values()) {
            TextView tabView = (TextView) getLayoutInflater()
                    .inflate(R.layout.item_app_filter_tab, appFilterTabs, false);
            tabView.setText(getFilterTabLabelRes(tab));
            tabView.setId(View.generateViewId());
            tabView.setVisibility(View.GONE);
            tabView.setOnClickListener(new View.OnClickListener() {
                @Override
                public void onClick(View v) {
                    onFilterTabChosenByUser(tab);
                }
            });
            appFilterTabs.addView(tabView);
            filterTabViews.put(tab, tabView);
        }

        appFilterSearchButton.setOnClickListener(new View.OnClickListener() {
            @Override
            public void onClick(View v) {
                if (isWideFilterLayout()) {
                    return;
                }
                if (!narrowSearchExpanded) {
                    narrowSearchExpanded = true;
                    updateFilterSearchControlsUi();
                    updateGridFocusLinks();
                    appFilterSearchInput.requestFocus();
                    appFilterSearchInput.post(new Runnable() {
                        @Override
                        public void run() {
                            if (appFilterSearchInput == null || isFinishing() || isDestroyed()) {
                                return;
                            }
                            InputMethodManager imm = (InputMethodManager) getSystemService(INPUT_METHOD_SERVICE);
                            if (imm != null) {
                                imm.showSoftInput(appFilterSearchInput, InputMethodManager.SHOW_IMPLICIT);
                            }
                        }
                    });
                } else {
                    closeNarrowSearchAndClear();
                }
            }
        });

        appFilterSearchInput.setOnEditorActionListener(new TextView.OnEditorActionListener() {
            @Override
            public boolean onEditorAction(TextView v, int actionId, KeyEvent event) {
                boolean enter = event != null && event.getKeyCode() == KeyEvent.KEYCODE_ENTER
                        && event.getAction() == KeyEvent.ACTION_DOWN;
                if (actionId == EditorInfo.IME_ACTION_SEARCH || enter) {
                    cancelPendingSearchApply();
                    applyUserFilter(filterTab, appFilterSearchInput.getText().toString());
                    hideKeyboard();
                    // 跳到第一個結果；沒有結果就到「顯示全部」
                    AbsListView grid = findViewById(R.id.fragmentView);
                    if (grid != null && appGridAdapter != null && appGridAdapter.getCount() > 0) {
                        grid.requestFocus();
                    } else if (appFilterEmpty != null && appFilterEmpty.getVisibility() == View.VISIBLE) {
                        appFilterShowAllButton.requestFocus();
                    }
                    return true;
                }
                return false;
            }
        });

        appFilterSearchInput.addTextChangedListener(new TextWatcher() {
            @Override
            public void beforeTextChanged(CharSequence s, int start, int count, int after) {
            }

            @Override
            public void onTextChanged(CharSequence s, int start, int before, int count) {
            }

            @Override
            public void afterTextChanged(Editable s) {
                refreshBackDispatchState();
                if (updatingSearchText) {
                    return;
                }
                scheduleSearchApply(s);
            }
        });

        appFilterShowAllButton.setOnClickListener(new View.OnClickListener() {
            @Override
            public void onClick(View v) {
                cancelPendingSearchApply();
                setSearchTextSilently("");
                refreshBackDispatchState();
                narrowSearchExpanded = false;
                applyUserFilter(AppListFilter.Tab.ALL, "");
                saveRememberedFilterTab(AppListFilter.Tab.ALL);
                updateFilterSearchControlsUi();
                updateGridFocusLinks();
                hideKeyboard();
                AbsListView grid = findViewById(R.id.fragmentView);
                if (grid != null && appGridAdapter != null && appGridAdapter.getCount() > 0) {
                    grid.requestFocus();
                } else {
                    View target = getFilterPrimaryFocusView();
                    if (target != null) {
                        target.requestFocus();
                    }
                }
            }
        });

        updateFilterSearchControlsUi();
        updateFilterUiState();
    }

    private int getFilterTabLabelRes(AppListFilter.Tab tab) {
        switch (tab) {
            case VR:
                return R.string.app_filter_vr;
            case FLAT:
                return R.string.app_filter_flat;
            case RECENT:
                return R.string.app_filter_recent;
            case NEW:
                return R.string.app_filter_new;
            case ALL:
            default:
                return R.string.app_filter_all;
        }
    }

    private AppListFilter.Tab loadRememberedFilterTab() {
        if (uuidString == null) {
            return AppListFilter.Tab.ALL;
        }
        String saved = getSharedPreferences(APP_FILTER_PREF_FILENAME, MODE_PRIVATE)
                .getString(uuidString, AppListFilter.Tab.ALL.key);
        if (AppListFilter.Tab.VR.key.equals(saved)) {
            return AppListFilter.Tab.VR;
        }
        if (AppListFilter.Tab.FLAT.key.equals(saved)) {
            return AppListFilter.Tab.FLAT;
        }
        return AppListFilter.Tab.ALL;
    }

    private void saveRememberedFilterTab(AppListFilter.Tab tab) {
        if (uuidString == null) {
            return;
        }
        if (tab != AppListFilter.Tab.ALL && tab != AppListFilter.Tab.VR
                && tab != AppListFilter.Tab.FLAT) {
            return;
        }
        getSharedPreferences(APP_FILTER_PREF_FILENAME, MODE_PRIVATE)
                .edit()
                .putString(uuidString, tab.key)
                .apply();
    }

    private boolean isWideFilterLayout() {
        return getResources().getConfiguration().screenWidthDp >= 600;
    }

    private void updateFilterSearchControlsUi() {
        if (appFilterSearchInput == null || appFilterTabsScroll == null
                || appFilterSearchButton == null) {
            return;
        }
        if (isWideFilterLayout()) {
            appFilterSearchInput.setVisibility(View.VISIBLE);
            appFilterTabsScroll.setVisibility(View.VISIBLE);
            appFilterSearchButton.setVisibility(View.GONE);
            return;
        }
        appFilterSearchButton.setVisibility(View.VISIBLE);
        boolean expanded = narrowSearchExpanded;
        refreshBackDispatchState();
        appFilterTabsScroll.setVisibility(expanded ? View.GONE : View.VISIBLE);
        appFilterSearchInput.setVisibility(expanded ? View.VISIBLE : View.GONE);
        if (expanded) {
            appFilterSearchButton.setImageResource(R.drawable.ic_app_filter_close);
            appFilterSearchButton.setContentDescription(getString(R.string.app_filter_clear_search));
        } else {
            appFilterSearchButton.setImageResource(R.drawable.ic_app_filter_search);
            appFilterSearchButton.setContentDescription(getString(R.string.app_filter_search));
        }
    }

    private void updateFilterUiState() {
        if (appFilterBar == null || filterTabViews.isEmpty() || appFilterTabs == null) {
            return;
        }
        boolean barVisible = filterVisibilityDecided && filterBarVisible;
        appFilterBar.setVisibility(barVisible ? View.VISIBLE : View.GONE);

        for (Map.Entry<AppListFilter.Tab, TextView> entry : filterTabViews.entrySet()) {
            TextView tabView = entry.getValue();
            tabView.setVisibility(filterShownTabs.contains(entry.getKey()) ? View.VISIBLE : View.GONE);
            boolean selected = entry.getKey() == filterTab;
            tabView.setSelected(selected);
            tabView.setTextColor(getResources().getColor(
                    selected ? R.color.vs_lime_ink : R.color.vs_paper));
        }

        boolean showEmpty = barVisible && !allApps.isEmpty() && appGridAdapter != null
                && appGridAdapter.getCount() == 0 && appGridAdapter.isFilterActive();
        if (appFilterEmpty != null) {
            boolean hadFocus = !showEmpty && isViewInside(getCurrentFocus(), appFilterEmpty);
            appFilterEmpty.setVisibility(showEmpty ? View.VISIBLE : View.GONE);
            if (hadFocus) {
                // 焦點所在的按鈕要收掉，不接手的話系統會把焦點丟給最上面的帳號選單
                AbsListView grid = findViewById(R.id.fragmentView);
                if (grid != null) {
                    grid.requestFocus();
                }
            }
        }
        if (showEmpty) {
            AbsListView grid = findViewById(R.id.fragmentView);
            if (grid != null && grid.hasFocus() && appFilterShowAllButton != null) {
                appFilterShowAllButton.requestFocus();
            }
        }

        if (appFilterCount != null && appGridAdapter != null) {
            appFilterCount.setText(getString(R.string.app_filter_count,
                    appGridAdapter.getCount(), appGridAdapter.getTotalCount()));
        }

        updateFilterSearchControlsUi();
        updateGridFocusLinks();
    }

    /**
     * 過濾列在格線上方，手把或遙控器開頁時系統會把焦點給它。開頁焦點要在第一個遊戲，按 A 就能玩。
     */
    private void keepInitialFocusOnGrid() {
        final AbsListView grid = findViewById(R.id.fragmentView);
        if (grid == null) {
            return;
        }
        grid.post(new Runnable() {
            @Override
            public void run() {
                View focused = getCurrentFocus();
                if (!grid.isInTouchMode() && grid.getCount() > 0
                        && (focused == null || isViewInside(focused, appFilterBar))) {
                    grid.requestFocus();
                }
            }
        });
    }

    private void updateVisibleFilterTabs() {
        if (appFilterBar == null || !filterVisibilityDecided || !filterBarVisible) {
            return;
        }
        List<AppListFilter.Item> items = new ArrayList<>();
        for (AppObject object : allApps) {
            items.add(new AppListFilter.Item(
                    object.app.getAppName(),
                    object.app.isVr(),
                    object.app.getVrKind(),
                    object.app.getSource(),
                    object.app.getLastPlayed(),
                    object.app.getPlaytimeMinutes(),
                    object.isRunning,
                    hiddenAppIds.contains(object.app.getAppId())));
        }
        boolean canVr = QuestSupport.isQuest(this) || GlassesVrLaunch.canShowMenu(this);
        List<AppListFilter.Tab> available = AppListFilter.visibleTabs(
                items, canVr, System.currentTimeMillis() / 1000L);
        filterShownTabs.add(AppListFilter.Tab.ALL);
        filterShownTabs.addAll(available);
    }

    private void cancelPendingSearchApply() {
        if (filterHandler != null && pendingSearchApply != null) {
            filterHandler.removeCallbacks(pendingSearchApply);
        }
        pendingSearchApply = null;
    }

    private void scheduleSearchApply(Editable editable) {
        cancelPendingSearchApply();
        if (filterHandler == null || editable == null) {
            return;
        }
        int spanStart = BaseInputConnection.getComposingSpanStart(editable);
        int spanEnd = BaseInputConnection.getComposingSpanEnd(editable);
        boolean composing = spanStart >= 0 && spanEnd >= 0 && spanStart != spanEnd;
        long delayMs;
        if (composing) {
            int from = Math.max(0, Math.min(spanStart, spanEnd));
            int to = Math.min(editable.length(), Math.max(spanStart, spanEnd));
            String composingText = editable.subSequence(from, to).toString();
            if (!isAscii(composingText)) {
                // 組字中（例如注音）先不套用，等組字結束的 150ms 那次再套
                return;
            }
            // 英文鍵盤會一直停在組字狀態，全是 ASCII（含撇號、連字號）時停 600ms 照樣套用
            delayMs = 600;
        } else {
            delayMs = 150;
        }
        pendingSearchApply = new Runnable() {
            @Override
            public void run() {
                pendingSearchApply = null;
                if (isFinishing() || isDestroyed()) {
                    return;
                }
                applyUserFilter(filterTab, appFilterSearchInput.getText().toString());
            }
        };
        filterHandler.postDelayed(pendingSearchApply, delayMs);
    }

    private static boolean isAscii(String text) {
        for (int i = 0; i < text.length(); i++) {
            if (text.charAt(i) >= 0x80) {
                return false;
            }
        }
        return true;
    }

    private boolean hasSearchText() {
        return appFilterSearchInput != null && appFilterSearchInput.getText().length() > 0;
    }

    private void setSearchTextSilently(String text) {
        if (appFilterSearchInput == null) {
            return;
        }
        updatingSearchText = true;
        try {
            appFilterSearchInput.setText(text);
            if (text != null && !text.isEmpty()) {
                appFilterSearchInput.setSelection(appFilterSearchInput.getText().length());
            }
        } finally {
            updatingSearchText = false;
        }
    }

    private void clearSearchAndApply() {
        cancelPendingSearchApply();
        setSearchTextSilently("");
        refreshBackDispatchState();
        applyUserFilter(filterTab, "");
    }

    /** 直式手機展開了搜尋框（就算還沒打字），或是已經有搜尋字 */
    private boolean isSearchOpen() {
        return hasSearchText() || (narrowSearchExpanded && !isWideFilterLayout());
    }

    private void closeSearch() {
        if (!isWideFilterLayout()) {
            // 直式：收起搜尋框，分頁才會回來
            closeNarrowSearchAndClear();
            return;
        }
        clearSearchAndApply();
    }

    private void closeNarrowSearchAndClear() {
        cancelPendingSearchApply();
        setSearchTextSilently("");
        refreshBackDispatchState();
        narrowSearchExpanded = false;
        applyUserFilter(filterTab, "");
        hideKeyboard();
        AbsListView grid = findViewById(R.id.fragmentView);
        if (grid != null && appGridAdapter != null && appGridAdapter.getCount() > 0) {
            grid.requestFocus();
        } else {
            View target = getFilterPrimaryFocusView();
            if (target != null) {
                target.requestFocus();
            }
        }
    }

    private void hideKeyboard() {
        if (appFilterSearchInput == null) {
            return;
        }
        InputMethodManager imm = (InputMethodManager) getSystemService(INPUT_METHOD_SERVICE);
        if (imm != null) {
            imm.hideSoftInputFromWindow(appFilterSearchInput.getWindowToken(), 0);
        }
    }

    private void refreshBackDispatchState() {
        if (Build.VERSION.SDK_INT < Build.VERSION_CODES.TIRAMISU || onBackInvokedCallback == null) {
            return;
        }
        boolean wantRegistered = isSearchOpen();
        if (wantRegistered && !backCallbackRegistered) {
            getOnBackInvokedDispatcher().registerOnBackInvokedCallback(
                    OnBackInvokedDispatcher.PRIORITY_DEFAULT, onBackInvokedCallback);
            backCallbackRegistered = true;
        } else if (!wantRegistered && backCallbackRegistered) {
            getOnBackInvokedDispatcher().unregisterOnBackInvokedCallback(onBackInvokedCallback);
            backCallbackRegistered = false;
        }
    }

    private void onFilterTabChosenByUser(AppListFilter.Tab tab) {
        if (!filterBarVisible || !filterVisibilityDecided
                || !filterShownTabs.contains(tab)) {
            return;
        }
        cancelPendingSearchApply();
        String query = appFilterSearchInput != null
                ? appFilterSearchInput.getText().toString() : "";
        applyUserFilter(tab, query);
        saveRememberedFilterTab(tab);
        scrollSelectedFilterTabIntoView();
    }

    private void applyUserFilter(AppListFilter.Tab newTab, String newQuery) {
        if (newTab == null) {
            newTab = AppListFilter.Tab.ALL;
        }
        if (newQuery == null) {
            newQuery = "";
        }
        filterTab = newTab;
        filterAppliedQuery = newQuery;
        if (appGridAdapter == null) {
            updateFilterUiState();
            return;
        }

        AbsListView grid = findViewById(R.id.fragmentView);
        long selectedAppId = AdapterView.INVALID_ROW_ID;
        if (grid != null) {
            int selectedPosition = grid.getSelectedItemPosition();
            if (selectedPosition >= 0 && selectedPosition < appGridAdapter.getCount()) {
                selectedAppId = appGridAdapter.getItemId(selectedPosition);
            }
        }

        // 觸控模式沒有選取這回事，換分頁就是回頂端
        if (grid != null && !grid.isInTouchMode() && filterWantedAppId != AdapterView.INVALID_ROW_ID
                && (selectedAppId == filterAutoAppId || selectedAppId == AdapterView.INVALID_ROW_ID)) {
            selectedAppId = filterWantedAppId;
        }

        boolean changed = appGridAdapter.setFilter(filterTab, filterAppliedQuery);
        if (changed && grid != null) {
            int count = appGridAdapter.getCount();
            int targetPosition = 0;
            filterWantedAppId = AdapterView.INVALID_ROW_ID;
            filterAutoAppId = AdapterView.INVALID_ROW_ID;
            if (selectedAppId != AdapterView.INVALID_ROW_ID) {
                filterWantedAppId = selectedAppId;
                for (int i = 0; i < count; i++) {
                    if (appGridAdapter.getItemId(i) == selectedAppId) {
                        targetPosition = i;
                        filterWantedAppId = AdapterView.INVALID_ROW_ID;
                        break;
                    }
                }
                if (filterWantedAppId != AdapterView.INVALID_ROW_ID && count > 0) {
                    filterAutoAppId = appGridAdapter.getItemId(0);
                }
            }
            // 改過濾一定回頂端；原本選的 app 還在就選它（位置可能變前面），不在就選第一個
            if (count > 0) {
                grid.setSelection(targetPosition);
            } else {
                grid.setSelection(0);
            }
        }
        updateFilterUiState();
    }

    private void scrollSelectedFilterTabIntoView() {
        final TextView selected = filterTabViews.get(filterTab);
        if (selected == null || appFilterTabsScroll == null) {
            return;
        }
        appFilterTabsScroll.post(new Runnable() {
            @Override
            public void run() {
                if (appFilterTabsScroll == null || selected.getVisibility() != View.VISIBLE) {
                    return;
                }
                int target = Math.max(0, selected.getLeft() - 16);
                appFilterTabsScroll.smoothScrollTo(target, 0);
            }
        });
    }

    private View getFilterPrimaryFocusView() {
        if (!filterVisibilityDecided || !filterBarVisible) {
            return null;
        }
        if (!isWideFilterLayout() && narrowSearchExpanded && appFilterSearchInput != null
                && appFilterSearchInput.getVisibility() == View.VISIBLE) {
            return appFilterSearchInput;
        }
        TextView tabView = filterTabViews.get(filterTab);
        if (tabView == null || tabView.getVisibility() != View.VISIBLE) {
            tabView = filterTabViews.get(AppListFilter.Tab.ALL);
        }
        return tabView;
    }

    private void updateGridFocusLinks() {
        AbsListView grid = findViewById(R.id.fragmentView);
        View primary = getFilterPrimaryFocusView();
        if (grid != null) {
            // 旋轉會換掉 fragment，新的格線要重新設定往上到過濾列的連結
            grid.setNextFocusUpId(primary != null ? primary.getId() : View.NO_ID);
        }
        boolean emptyVisible = appFilterEmpty != null
                && appFilterEmpty.getVisibility() == View.VISIBLE;
        int downId = emptyVisible && appFilterShowAllButton != null
                ? appFilterShowAllButton.getId() : R.id.fragmentView;
        for (TextView tabView : filterTabViews.values()) {
            tabView.setNextFocusDownId(downId);
        }
        if (appFilterSearchButton != null) {
            appFilterSearchButton.setNextFocusDownId(downId);
        }
        if (appFilterSearchInput != null) {
            appFilterSearchInput.setNextFocusDownId(downId);
        }
        if (appFilterShowAllButton != null) {
            int upId = primary != null ? primary.getId() : View.NO_ID;
            appFilterShowAllButton.setNextFocusUpId(upId);
            appFilterShowAllButton.setNextFocusDownId(upId);
        }
    }

    private static boolean isViewInside(View focused, View container) {
        if (focused == null || container == null) {
            return false;
        }
        if (focused == container) {
            return true;
        }
        ViewParent parent = focused.getParent();
        while (parent != null) {
            if (parent == container) {
                return true;
            }
            parent = parent.getParent();
        }
        return false;
    }

    private boolean isGridTopRowFocused(AbsListView grid) {
        View focused = getCurrentFocus();
        if (focused == null || !isViewInside(focused, grid)) {
            return false;
        }
        int selected = grid.getSelectedItemPosition();
        if (selected < 0) {
            return false;
        }
        if (grid instanceof GridView) {
            int columns = ((GridView) grid).getNumColumns();
            return columns <= 0 || selected < columns;
        }
        return selected == 0;
    }

    // ── VipleStream H.4: Steam profile dropdown + async switch ─────────────

    /**
     * 輪詢每次回報這台主機時呼叫（任何執行緒）。該問的時候開一條執行緒去問帳號清單，不佔用輪詢與 UI；
     * 規則在 SteamProfileGate。
     */
    private void requestSteamProfilesIfNeeded(ComputerDetails details) {
        final ComputerDetails.AddressTuple address = details.activeAddress;
        final boolean directlyOnline = details.state == ComputerDetails.State.ONLINE &&
                details.pairState == PairingManager.PairState.PAIRED && !details.onlineViaRelay;
        if (!steamProfileGate.begin(details.isVipleStreamPeer, directlyOnline,
                address == null ? null : address.toString(), SystemClock.elapsedRealtime())) {
            return;
        }
        new Thread("Steam account list") {
            @Override
            public void run() {
                boolean answered = false;
                try {
                    answered = refreshSteamProfilesBlocking();
                } finally {
                    steamProfileGate.finished(answered);
                }
            }
        }.start();
    }

    /**
     * Hit /steamprofiles, populate the dropdown.  Runs on a worker
     * thread (caller's responsibility); does its own runOnUiThread for
     * UI work.  Silently no-ops when host isn't a VipleStream peer.
     *
     * @return true when the host answered, even if the answer is "no such feature"
     */
    private boolean refreshSteamProfilesBlocking() {
        // §REVIEW-1215 R034：先取區域變數再判空並使用，避免 onServiceDisconnected 設 null 後 NPE
        final ComputerManagerService.ComputerManagerBinder binder = managerBinder;
        if (binder == null || computer == null || !computer.isVipleStreamPeer) {
            return false;
        }
        try {
            NvHTTP http = new NvHTTP(
                    ServerHelper.getCurrentAddressFromComputer(computer),
                    computer.httpsPort,
                    binder.getUniqueId(),
                    computer.serverCert,
                    PlatformBinding.getCryptoProvider(AppView.this));
            final LinkedList<SteamProfile> fetched = http.getSteamProfiles();
            runOnUiThread(new Runnable() {
                @Override
                public void run() {
                    // §REVIEW-1215 R034：Activity 正在銷毀／配置變更時不要更新舊 UI
                    if (isFinishing() || isDestroyed() || isChangingConfigurations()) return;
                    steamProfiles = fetched;
                    LimeLog.info("[VIPLE-APPLIST] Steam accounts ready +" + (SystemClock.elapsedRealtime() - createdAtMs)
                            + "ms count=" + fetched.size()
                            + " space=" + (steamProfileBar.getVisibility() == View.GONE ? "new" : "kept"));
                    populateSteamProfileSpinner();
                }
            });
            return true;
        } catch (HostHttpResponseException e) {
            // A Linux host answers 503.  Any refusal is non-fatal; just
            // leave the dropdown hidden.
            LimeLog.info("[H.4] /steamprofiles returned " + e.getErrorCode()
                    + " — hiding profile dropdown");
            onSteamProfilesRefused();
            return true;
        } catch (FileNotFoundException e) {
            // 404: a host without this feature
            LimeLog.info("[H.4] /steamprofiles returned 404 — hiding profile dropdown");
            onSteamProfilesRefused();
            return true;
        } catch (Exception e) {
            LimeLog.warning("[H.4] /steamprofiles failed: " + e.getMessage());
            return false;
        }
    }

    // 主機說沒有清單（或不給這台裝置）：下次打開遊戲頁不必先留位置。這一頁已經有清單時（切換帳號之後重抓）不算
    private void onSteamProfilesRefused() {
        runOnUiThread(new Runnable() {
            @Override
            public void run() {
                if (steamProfiles.isEmpty()) {
                    rememberSteamProfiles(false);
                }
            }
        });
    }

    private void rememberSteamProfiles(boolean any) {
        SharedPreferences prefs = getSharedPreferences(STEAM_PROFILE_PREF_FILENAME, MODE_PRIVATE);
        if (prefs.getBoolean(uuidString, false) != any) {
            prefs.edit().putBoolean(uuidString, any).apply();
        }
    }

    /**
     * UI-thread-only.  Fills the spinner from `steamProfiles`,
     * preselects the active account, and wires the change listener.
     */
    private void populateSteamProfileSpinner() {
        if (steamProfileSpinner == null) return;
        final boolean any = steamProfiles != null && !steamProfiles.isEmpty();
        rememberSteamProfiles(any);
        if (!any) {
            // 位置已經空出來的話這次就留著、只是看不到；現在收掉，遊戲會往上跳。下次打開才不留
            if (steamProfileBar.getVisibility() != View.GONE) {
                steamProfileBar.setVisibility(View.INVISIBLE);
            }
            return;
        }
        // Build display strings (persona names, with "•" prefix on the
        // current one for visual emphasis on TVs that don't theme the
        // selected spinner item differently).
        String[] labels = new String[steamProfiles.size()];
        int currentIdx = -1;
        int i = 0;
        for (SteamProfile p : steamProfiles) {
            labels[i] = p.current ? ("• " + p.displayName()) : p.displayName();
            if (p.current) currentIdx = i;
            i++;
        }

        ArrayAdapter<String> adapter = new ArrayAdapter<>(
                this, android.R.layout.simple_spinner_item, labels);
        adapter.setDropDownViewResource(android.R.layout.simple_spinner_dropdown_item);

        // §REVIEW-1215 R034：不用 post 清抑制旗標；記錄目前同步的選取位置，初始 layout 與程式 setSelection 的回呼都會對到同一位置而被忽略
        int initialSelection = currentIdx >= 0 ? currentIdx : 0;
        steamProfileSelectionIdx = initialSelection;
        steamProfileSpinner.setAdapter(adapter);
        steamProfileSpinner.setSelection(initialSelection);
        steamProfileBar.setVisibility(View.VISIBLE);

        steamProfileSpinner.setOnItemSelectedListener(new AdapterView.OnItemSelectedListener() {
            @Override
            public void onItemSelected(AdapterView<?> parent, View view, int position, long id) {
                if (steamSwitchInProgress) return;
                if (position < 0 || position >= steamProfiles.size()) return;
                // §REVIEW-1215 R034：與目前已同步位置相同（初始選取或程式 rollback）不算使用者操作
                if (position == steamProfileSelectionIdx) return;
                SteamProfile picked = steamProfiles.get(position);
                if (picked.current) {
                    steamProfileSelectionIdx = position;
                    return;
                }
                steamProfileSelectionIdx = position;
                onSteamProfileSelected(picked);
            }
            @Override
            public void onNothingSelected(AdapterView<?> parent) { /* no-op */ }
        });
    }

    /**
     * Kicks off the async switch on a worker thread.  Shows a
     * SpinnerDialog whose message updates each /steamswitch/status
     * poll.  When the task reaches a terminal state, the dialog
     * dismisses and either: (success) we re-fetch profiles + update
     * the spinner highlight, or (error) we show an alert + roll the
     * spinner back to the previously-current profile.
     */
    private void onSteamProfileSelected(final SteamProfile target) {
        // Pre-flight 409: server will reject this with "remember_password=0"
        // anyway, but we get a much better UX by catching it client-side.
        if (!target.rememberPassword) {
            Dialog.displayDialog(AppView.this,
                    getResources().getString(R.string.steam_switch_error_title),
                    getResources().getString(R.string.steam_switch_account_unavailable),
                    false);
            rollbackSteamProfileSpinner();
            return;
        }

        // §REVIEW-1215 R034：先取區域變數再於背景執行緒使用，避免 onServiceDisconnected 設 null 後 NPE
        final ComputerManagerService.ComputerManagerBinder binder = managerBinder;
        steamSwitchCancelled = false;
        steamSwitchInProgress = true;
        final SpinnerDialog spinner = SpinnerDialog.displayDialog(AppView.this,
                getResources().getString(R.string.steam_switch_title),
                getResources().getString(R.string.steam_switch_starting),
                false);

        Thread switchThread = new Thread(new Runnable() {
            @Override
            public void run() {
                String errorMessage = null;
                try {
                    NvHTTP http = new NvHTTP(
                            ServerHelper.getCurrentAddressFromComputer(computer),
                            computer.httpsPort,
                            binder != null ? binder.getUniqueId() : null,
                            computer.serverCert,
                            PlatformBinding.getCryptoProvider(AppView.this));

                    SteamSwitchStatus s = http.startSteamSwitch(target.accountName);
                    if (steamSwitchCancelled) return;
                    updateSpinnerMessage(spinner, s.message);

                    if (s.taskId == null || s.taskId.isEmpty()) {
                        if (!s.isSuccess()) {
                            errorMessage = !s.error.isEmpty() ? s.error
                                    : getResources().getString(R.string.steam_switch_error_no_taskid);
                        }
                    } else {
                        long deadline = System.currentTimeMillis() + 150_000;
                        int consecutiveErrors = 0;
                        while (System.currentTimeMillis() < deadline) {
                            // §REVIEW-1215 R034：每次醒來先檢查取消旗標，Activity 銷毀後不要繼續輪詢
                            if (steamSwitchCancelled) return;
                            try {
                                Thread.sleep(1000);
                            } catch (InterruptedException ie) {
                                if (steamSwitchCancelled) return;
                                Thread.currentThread().interrupt();
                                break;
                            }
                            if (steamSwitchCancelled) return;
                            try {
                                s = http.pollSteamSwitchStatus(s.taskId);
                                consecutiveErrors = 0;
                            } catch (HostHttpResponseException e) {
                                if (e.getErrorCode() == 404) {
                                    errorMessage = getResources().getString(R.string.steam_switch_error_taskgone);
                                    break;
                                }
                                if (++consecutiveErrors >= 5) {
                                    errorMessage = e.getMessage();
                                    break;
                                }
                                continue;
                            } catch (IOException | XmlPullParserException e) {
                                if (++consecutiveErrors >= 5) {
                                    errorMessage = e.getMessage();
                                    break;
                                }
                                continue;
                            }
                            if (steamSwitchCancelled) return;
                            updateSpinnerMessage(spinner, s.message);
                            if (s.isTerminal()) {
                                if (!s.isSuccess()) {
                                    errorMessage = !s.error.isEmpty() ? s.error : s.message;
                                }
                                break;
                            }
                        }
                        if (errorMessage == null && !s.isTerminal()) {
                            errorMessage = getResources().getString(R.string.steam_switch_error_timeout);
                        }
                    }
                } catch (Exception e) {
                    if (steamSwitchCancelled) return;
                    errorMessage = e.getMessage() != null ? e.getMessage()
                            : e.getClass().getSimpleName();
                }

                if (steamSwitchCancelled) return;

                // Refresh the profile list either way so the spinner
                // reflects whatever Steam ended up at.  Do this BEFORE
                // dismissing the spinner so the UI never flashes the
                // stale "current" highlight.
                refreshSteamProfilesBlocking();
                spinner.dismiss();

                final String finalError = errorMessage;
                runOnUiThread(new Runnable() {
                    @Override
                    public void run() {
                        // §REVIEW-1215 R034：Activity 已銷毀或配置變更中就不要顯示 Dialog、不要操作舊 UI
                        if (isFinishing() || isDestroyed() || isChangingConfigurations()) {
                            return;
                        }
                        steamSwitchInProgress = false;
                        if (finalError != null) {
                            Dialog.displayDialog(AppView.this,
                                    getResources().getString(R.string.steam_switch_error_title),
                                    finalError, false);
                            rollbackSteamProfileSpinner();
                        }
                    }
                });
            }
        });
        steamSwitchThread = switchThread;
        switchThread.start();
    }

    private void updateSpinnerMessage(final SpinnerDialog dialog, final String message) {
        if (message == null || message.isEmpty()) return;
        runOnUiThread(new Runnable() {
            @Override
            public void run() {
                // §REVIEW-1215 R034：Activity 銷毀取消後不要再更新舊 SpinnerDialog
                if (steamSwitchCancelled) return;
                dialog.setMessage(message);
            }
        });
    }

    /**
     * Reset the spinner selection back to whatever profile is currently
     * marked `current` in steamProfiles.  Called after a switch fails
     * so the dropdown doesn't visually claim we switched when we
     * didn't.  Suppresses the change listener for the duration so the
     * rollback itself doesn't fire onItemSelected.
     */
    private void rollbackSteamProfileSpinner() {
        if (steamProfileSpinner == null || steamProfiles == null) return;
        int currentIdx = -1;
        for (int i = 0; i < steamProfiles.size(); i++) {
            if (steamProfiles.get(i).current) { currentIdx = i; break; }
        }
        if (currentIdx < 0) return;
        // §REVIEW-1215 R034：先更新已同步位置再 setSelection，回呼（若觸發）會因位置相同而被忽略，不再用 post 清旗標
        steamProfileSelectionIdx = currentIdx;
        steamProfileSpinner.setSelection(currentIdx);
    }

    private void populateAppGridWithCache() {
        try {
            // Try to load from cache
            lastRawApplist = CacheHelper.readInputStreamToString(CacheHelper.openCacheFileForInput(getCacheDir(), "applist", uuidString));
            List<NvApp> applist = NvHTTP.getAppListByReader(new StringReader(lastRawApplist));
            updateUiWithAppList(applist);
            LimeLog.info("Loaded applist from cache");
        } catch (IOException | XmlPullParserException e) {
            if (lastRawApplist != null) {
                LimeLog.warning("Saved applist corrupted: "+lastRawApplist);
                e.printStackTrace();
            }
            LimeLog.info("Loading applist from the network");
            // We'll need to load from the network
            loadAppsBlocking();
        }
    }

    private void loadAppsBlocking() {
        blockingLoadSpinner = SpinnerDialog.displayDialog(this, getResources().getString(R.string.applist_refresh_title),
                getResources().getString(R.string.applist_refresh_msg), true);
    }

    @Override
    protected void onDestroy() {
        if (filterHandler != null) {
            filterHandler.removeCallbacksAndMessages(null);
        }
        pendingSearchApply = null;
        if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.TIRAMISU
                && backCallbackRegistered && onBackInvokedCallback != null) {
            getOnBackInvokedDispatcher().unregisterOnBackInvokedCallback(onBackInvokedCallback);
            backCallbackRegistered = false;
        }
        super.onDestroy();

        // §REVIEW-1215 R034：Activity 銷毀時立即取消 Steam 帳號切換背景執行緒，避免操作已銷毀 Activity
        steamSwitchCancelled = true;
        Thread switchThread = steamSwitchThread;
        if (switchThread != null) {
            switchThread.interrupt();
        }

        SpinnerDialog.closeDialogs(this);
        // §REVIEW-1104：銷毀 Activity 時取消載入並關閉 CachedAppAssetLoader 的三個 ThreadPoolExecutor，避免執行緒洩漏
        if (appGridAdapter != null) {
            appGridAdapter.cancelQueuedOperations();
            appGridAdapter.shutdownLoader();
        }
        Dialog.closeDialogs();

        // §REVIEW-1104：與 managerBinder 是否已賦值分開，避免連上前 finish 漏 unbind
        if (serviceBound) {
            unbindService(serviceConnection);
            serviceBound = false;
        }
    }

    @Override
    protected void onResume() {
        super.onResume();

        // Display a decoder crash notification if we've returned after a crash
        UiHelper.showDecoderCrashDialog(this);
        // 長按選單只讀快取。掃描放背景，插拔廣播再更新。
        glassesUsbWatcher = GlassesVrLaunch.registerPresenceWatcher(this);

        // VipleStream H Phase 2: re-read prefs in case the user just
        // changed the app sort mode in the settings activity. Cheap
        // (a few SharedPreferences reads) and no-ops when the mode is
        // unchanged. Done unconditionally so it also picks up changes
        // made via remote config / debugger / adb.
        if (appGridAdapter != null) {
            PreferenceConfiguration prefs = PreferenceConfiguration.readPreferences(this);
            appGridAdapter.setSortMode(prefs.appSortMode);
            // §REVIEW-1104：返回前景時對仍處於 INVISIBLE 或占位圖的可見項目重新排程載入
            AbsListView gridView = findViewById(R.id.fragmentView);
            if (gridView != null) {
                int firstPosition = gridView.getFirstVisiblePosition();
                for (int i = 0; i < gridView.getChildCount(); i++) {
                    int pos = firstPosition + i;
                    if (pos < 0 || pos >= appGridAdapter.getCount()) {
                        continue;
                    }
                    View child = gridView.getChildAt(i);
                    ImageView imgView = child.findViewById(R.id.grid_image);
                    TextView txtView = child.findViewById(R.id.grid_text);
                    if (imgView != null && txtView != null &&
                            (imgView.getVisibility() != View.VISIBLE ||
                             imgView.getDrawable() instanceof CachedAppAssetLoader.AsyncDrawable)) {
                        AppObject obj = (AppObject) appGridAdapter.getItem(pos);
                        appGridAdapter.populateView(child, imgView,
                                (ProgressBar) child.findViewById(R.id.grid_spinner),
                                txtView,
                                (ImageView) child.findViewById(R.id.grid_overlay),
                                obj);
                    }
                }
            }
        }

        if (appGridAdapter != null) {
            updateVisibleFilterTabs();
            updateFilterUiState();
        }

        resumedAtMs = SystemClock.elapsedRealtime();
        LimeLog.info("[VIPLE-APPTAP] app list resumed running=" + lastRunningAppId);
        inForeground = true;
        startComputerUpdates();
    }

    /** 回到前景後經過幾毫秒；-1＝超過觀察時間（平常瀏覽清單不留紀錄）。 */
    private long tapDiagElapsed() {
        long elapsed = SystemClock.elapsedRealtime() - resumedAtMs;
        return resumedAtMs != 0 && elapsed <= TAP_DIAG_MS ? elapsed : -1;
    }

    @Override
    public boolean dispatchTouchEvent(MotionEvent event) {
        int action = event.getActionMasked();
        long elapsed = action == MotionEvent.ACTION_DOWN || action == MotionEvent.ACTION_UP
                || action == MotionEvent.ACTION_CANCEL ? tapDiagElapsed() : -1;
        boolean handled = super.dispatchTouchEvent(event);
        if (elapsed >= 0) {
            // UP 之後有沒有接著一行 item click，就知道是清單沒認成點擊，還是點擊之後才停住
            LimeLog.info("[VIPLE-APPTAP] " + (action == MotionEvent.ACTION_DOWN ? "down"
                    : action == MotionEvent.ACTION_UP ? "up" : "cancel")
                    + " +" + elapsed + "ms focus=" + (hasWindowFocus() ? 1 : 0)
                    + " handled=" + (handled ? 1 : 0)
                    + " running=" + lastRunningAppId);
        }
        return handled;
    }

    @Override
    public void onWindowFocusChanged(boolean hasFocus) {
        super.onWindowFocusChanged(hasFocus);
        long elapsed = tapDiagElapsed();
        if (elapsed >= 0) {
            LimeLog.info("[VIPLE-APPTAP] window focus=" + (hasFocus ? 1 : 0) + " +" + elapsed + "ms");
        }
    }

    @Override
    protected void onPause() {
        super.onPause();

        inForeground = false;
        stopComputerUpdates();
        GlassesVrLaunch.unregisterPresenceWatcher(this, glassesUsbWatcher);
        glassesUsbWatcher = null;
    }

    @Override
    public void onBackPressed() {
        // Android 13 以上走 OnBackInvokedCallback；舊版回到這裡，先關搜尋，再按才離開
        if (isSearchOpen()) {
            closeSearch();
            return;
        }
        super.onBackPressed();
    }

    @Override
    public boolean dispatchKeyEvent(KeyEvent event) {
        int action = event.getAction();
        int keyCode = event.getKeyCode();
        // 搜尋沒開時不接，照系統原本的處理（Esc 會變成返回）
        if (action == KeyEvent.ACTION_DOWN && keyCode == KeyEvent.KEYCODE_ESCAPE && isSearchOpen()) {
            closeSearch();
            return true;
        }

        if (action == KeyEvent.ACTION_DOWN
                && (keyCode == KeyEvent.KEYCODE_BUTTON_L1 || keyCode == KeyEvent.KEYCODE_BUTTON_R1)) {
            // 焦點在輸入框時不處理，留給輸入框自己
            if (appFilterSearchInput != null && appFilterSearchInput.hasFocus()) {
                return super.dispatchKeyEvent(event);
            }
            if (filterBarVisible && filterVisibilityDecided) {
                if (event.getRepeatCount() != 0) {
                    return true;
                }
                List<AppListFilter.Tab> tabs = new ArrayList<>();
                for (AppListFilter.Tab tab : AppListFilter.Tab.values()) {
                    if (filterShownTabs.contains(tab)) {
                        tabs.add(tab);
                    }
                }
                int index = tabs.indexOf(filterTab);
                int nextIndex = keyCode == KeyEvent.KEYCODE_BUTTON_L1 ? index - 1 : index + 1;
                if (nextIndex >= 0 && nextIndex < tabs.size()) {
                    onFilterTabChosenByUser(tabs.get(nextIndex));
                }
                return true;
            }
        }

        if (action == KeyEvent.ACTION_DOWN && event.getRepeatCount() == 0 && filterBarVisible) {
            if (keyCode == KeyEvent.KEYCODE_DPAD_UP) {
                if (appFilterEmpty != null && appFilterEmpty.getVisibility() == View.VISIBLE
                        && appFilterShowAllButton != null && appFilterShowAllButton.hasFocus()) {
                    View target = getFilterPrimaryFocusView();
                    if (target != null && target.requestFocus()) {
                        return true;
                    }
                }
                AbsListView grid = findViewById(R.id.fragmentView);
                if (grid != null && isGridTopRowFocused(grid)) {
                    View target = getFilterPrimaryFocusView();
                    if (target != null && target.requestFocus()) {
                        return true;
                    }
                }
            } else if (keyCode == KeyEvent.KEYCODE_DPAD_DOWN) {
                View focused = getCurrentFocus();
                if (isViewInside(focused, appFilterBar)) {
                    if (appFilterEmpty != null && appFilterEmpty.getVisibility() == View.VISIBLE) {
                        if (appFilterShowAllButton != null && appFilterShowAllButton.requestFocus()) {
                            return true;
                        }
                    } else {
                        AbsListView grid = findViewById(R.id.fragmentView);
                        if (grid != null && grid.requestFocus()) {
                            if (appGridAdapter != null && appGridAdapter.getCount() > 0
                                    && grid.getSelectedItemPosition() < 0) {
                                grid.setSelection(0);
                            }
                            return true;
                        }
                    }
                } else if (appFilterEmpty != null && appFilterEmpty.getVisibility() == View.VISIBLE
                        && appFilterShowAllButton != null && appFilterShowAllButton.hasFocus()) {
                    View target = getFilterPrimaryFocusView();
                    if (target != null && target.requestFocus()) {
                        return true;
                    }
                }
            }
        }
        return super.dispatchKeyEvent(event);
    }

    @Override
    public void onCreateContextMenu(ContextMenu menu, View v, ContextMenuInfo menuInfo) {
        super.onCreateContextMenu(menu, v, menuInfo);

        AdapterContextMenuInfo info = (AdapterContextMenuInfo) menuInfo;
        if (info == null || info.position < 0 || info.position >= appGridAdapter.getCount()) {
            return;
        }
        // info.position 是過濾後 adapter 的位置，getItem 拿到的就是長按的同一筆 app
        AppObject selectedApp = (AppObject) appGridAdapter.getItem(info.position);

        // §REVIEW-1104：開啟選單時記下 appId，避免背景輪詢重排後索引錯位或越界崩潰
        contextMenuAppId = selectedApp.app.getAppId();
        menu.setHeaderTitle(selectedApp.app.getAppName());

        if (lastRunningAppId != 0) {
            if (lastRunningAppId == selectedApp.app.getAppId()) {
                menu.add(Menu.NONE, START_OR_RESUME_ID, 1, getResources().getString(R.string.applist_menu_resume));
                menu.add(Menu.NONE, QUIT_ID, 2, getResources().getString(R.string.applist_menu_quit));
            }
            else {
                menu.add(Menu.NONE, START_WITH_QUIT, 1, getResources().getString(R.string.applist_menu_quit_and_start));
            }
        }

        // Only show the hide checkbox if this is not the currently running app or it's already hidden
        if (lastRunningAppId != selectedApp.app.getAppId() || selectedApp.isHidden) {
            MenuItem hideAppItem = menu.add(Menu.NONE, HIDE_APP_ID, 3, getResources().getString(R.string.applist_menu_hide_app));
            hideAppItem.setCheckable(true);
            hideAppItem.setChecked(selectedApp.isHidden);
        }

        menu.add(Menu.NONE, VIEW_DETAILS_ID, 4, getResources().getString(R.string.applist_menu_details));

        if (QuestSupport.isQuest(this)) {
            // §QUEST-PCVR：手機沒有這兩條頭盔路徑，選單維持原樣。
            menu.add(Menu.NONE, VR_PCVR_ID, 6, getResources().getString(R.string.applist_menu_vr_pcvr));
            menu.add(Menu.NONE, VR_SCREEN_ID, 7, getResources().getString(R.string.applist_menu_vr_screen));
        }

        if (selectedApp.app.isVr() && GlassesVrLaunch.canShowMenu(this)) {
            // §VITURE：跟 Frame 版一樣只有 VR 遊戲能用 VR 開。沒接眼鏡或程式庫沒載入時不加入，其他裝置的選單維持原樣。
            menu.add(Menu.NONE, GLASSES_VR_ID, 8, getResources().getString(R.string.applist_menu_glasses_vr));
        }

        if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.O) {
            // Only add an option to create shortcut if box art is loaded
            // and when we're in grid-mode (not list-mode).
            // §REVIEW-1215 R034：先確認 info/targetView 存在且 drawable 是 BitmapDrawable，避免轉型丟 ClassCastException
            ImageView appImageView = (info != null && info.targetView != null)
                    ? info.targetView.findViewById(R.id.grid_image) : null;
            if (appImageView != null) {
                // We have a grid ImageView, so we must be in grid-mode
                android.graphics.drawable.Drawable drawable = appImageView.getDrawable();
                if (drawable instanceof BitmapDrawable) {
                    BitmapDrawable bitmapDrawable = (BitmapDrawable) drawable;
                    if (bitmapDrawable.getBitmap() != null) {
                        // We have a bitmap loaded too
                        menu.add(Menu.NONE, CREATE_SHORTCUT_ID, 5, getResources().getString(R.string.applist_menu_scut));
                    }
                }
            }
        }
    }

    @Override
    public void onContextMenuClosed(Menu menu) {
    }

    @Override
    public boolean onContextItemSelected(MenuItem item) {
        AdapterContextMenuInfo info = (AdapterContextMenuInfo) item.getMenuInfo();
        // §REVIEW-1104：改以開啟選單時記下的 appId 查詢目標 AppObject，找不到則忽略
        AppObject selectedApp = null;
        for (int i = 0; i < appGridAdapter.getCount(); i++) {
            AppObject candidate = (AppObject) appGridAdapter.getItem(i);
            if (candidate.app.getAppId() == contextMenuAppId) {
                selectedApp = candidate;
                break;
            }
        }
        if (selectedApp == null) {
            return true;
        }
        final AppObject app = selectedApp;
        switch (item.getItemId()) {
            case START_WITH_QUIT:
                // Display a confirmation dialog first
                UiHelper.displayQuitConfirmationDialog(this, new Runnable() {
                    @Override
                    public void run() {
                        ServerHelper.doStart(AppView.this, app.app, computer, managerBinder);
                    }
                }, null);
                return true;

            case START_OR_RESUME_ID:
                // §VR-LAUNCH：接續也走同一個決策（optional 看上次開法，only 一定 VR）。
                ServerHelper.doStart(AppView.this, app.app, computer, managerBinder);
                return true;

            case QUIT_ID:
                // Display a confirmation dialog first
                UiHelper.displayQuitConfirmationDialog(this, new Runnable() {
                    @Override
                    public void run() {
                        suspendGridUpdates = true;
                        ServerHelper.doQuit(AppView.this, computer,
                                app.app, managerBinder, new Runnable() {
                            @Override
                            public void run() {
                                // Trigger a poll immediately
                                suspendGridUpdates = false;
                                if (poller != null) {
                                    poller.pollNow();
                                }
                            }
                        });
                    }
                }, null);
                return true;

            case VIEW_DETAILS_ID:
                Dialog.displayDialog(AppView.this, getResources().getString(R.string.title_details), app.app.toString(), false);
                return true;

            case HIDE_APP_ID:
                if (item.isChecked()) {
                    // Transitioning hidden to shown
                    hiddenAppIds.remove(app.app.getAppId());
                }
                else {
                    // Transitioning shown to hidden
                    hiddenAppIds.add(app.app.getAppId());
                }
                updateHiddenApps(false);
                return true;

            case VR_PCVR_ID:
                ServerHelper.doStartQuestVr(AppView.this, app.app, computer, managerBinder);
                return true;

            case VR_SCREEN_ID:
                startHeadsetStream(app.app, false);
                return true;

            case GLASSES_VR_ID:
                ServerHelper.doStartGlassesVr(AppView.this, app.app, computer, managerBinder);
                return true;

            case CREATE_SHORTCUT_ID:
                // §REVIEW-1215 R034：選單開啟期間清單可能重排／回收 view，這裡重新檢查型別與 bitmap，並確認 view 仍綁著同一個 app
                Bitmap appBits = null;
                if (info != null && info.targetView != null
                        && info.position >= 0 && info.position < appGridAdapter.getCount()) {
                    AppObject boundApp = (AppObject) appGridAdapter.getItem(info.position);
                    if (boundApp != null && boundApp.app.getAppId() == contextMenuAppId) {
                        ImageView appImageView = info.targetView.findViewById(R.id.grid_image);
                        if (appImageView != null) {
                            android.graphics.drawable.Drawable drawable = appImageView.getDrawable();
                            if (drawable instanceof BitmapDrawable) {
                                appBits = ((BitmapDrawable) drawable).getBitmap();
                            }
                        }
                    }
                }
                if (!shortcutHelper.createPinnedGameShortcut(computer, app.app, appBits)) {
                    Toast.makeText(AppView.this, getResources().getString(R.string.unable_to_pin_shortcut), Toast.LENGTH_LONG).show();
                }
                return true;

            default:
                return super.onContextItemSelected(item);
        }
    }

    private void startHeadsetStream(NvApp app, boolean pcvr) {
        if (computer == null || computer.state == ComputerDetails.State.OFFLINE || computer.activeAddress == null) {
            Toast.makeText(this, getResources().getString(R.string.pair_pc_offline), Toast.LENGTH_SHORT).show();
            return;
        }
        if (managerBinder == null) {
            return;
        }
        Intent intent = new Intent(this, VrStreamActivity.class);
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
        if (pcvr) {
            intent.putExtra("vr_pcvr", true);
        } else {
            // §VR-LAUNCH：頭盔裡的大螢幕是平面 session，接續 optional 時要記得這次不是 VR。
            VrLaunch.remember(this, computer, app, false);
        }
        LimeLog.info("[VIPLE-QXR-ACT] app menu " + (pcvr ? "vr_pcvr" : "vr_screen") + " appId=" + app.getAppId());
        startActivity(intent);
    }

    private void updateUiWithServerinfo(final ComputerDetails details) {
        AppView.this.runOnUiThread(new Runnable() {
            @Override
            public void run() {
                boolean updated = false;

                    // Look through our current app list to tag the running app
                for (int i = 0; i < allApps.size(); i++) {
                    AppObject existingApp = allApps.get(i);

                    // There can only be one or zero apps running.
                    if (existingApp.isRunning &&
                            existingApp.app.getAppId() == details.runningGameId) {
                        // This app was running and still is, so we're done now
                        return;
                    }
                    else if (existingApp.app.getAppId() == details.runningGameId) {
                        // This app wasn't running but now is
                        existingApp.isRunning = true;
                        updated = true;
                    }
                    else if (existingApp.isRunning) {
                        // This app was running but now isn't
                        existingApp.isRunning = false;
                        updated = true;
                    }
                    else {
                        // This app wasn't running and still isn't
                    }
                }

                if (updated) {
                    appGridAdapter.resort();
                    appGridAdapter.notifyDataSetChanged();
                    updateVisibleFilterTabs();
                    updateFilterUiState();
                }
            }
        });
    }

    private void updateUiWithAppList(final List<NvApp> appList) {
        AppView.this.runOnUiThread(new Runnable() {
            @Override
            public void run() {
                boolean updated = false;
                // 這一輪新出現的 app；它們的捷徑在迴圈結束後一次查、一次啟用，格子也是一次加完再排序
                ArrayList<NvApp> addedApps = new ArrayList<>();
                ArrayList<AppObject> addedObjects = new ArrayList<>();

                // First handle app updates and additions
                for (NvApp app : appList) {
                    boolean foundExistingApp = false;

                    // Try to update an existing app in the list first
                    // §REVIEW-1104：增刪比對改走完整清單 allApps 並以 appId 更新同一筆，避免已隱藏應用被重複加入與誤啟用捷徑
                    for (int i = 0; i < allApps.size(); i++) {
                        AppObject existingApp = allApps.get(i);
                        if (existingApp.app.getAppId() == app.getAppId()) {
                            // Found the app; update its properties
                            if (!existingApp.app.getAppName().equals(app.getAppName())) {
                                existingApp.app.setAppName(app.getAppName());
                                updated = true;
                            }
                            // VipleStream H Phase 2: Steam metadata
                            // (lastPlayed / playtime) refreshes on the
                            // server every 5 min when its Steam scanner
                            // re-runs. Pull the new values into the
                            // existing AppObject so the next sort tick
                            // picks them up — without this the client
                            // would keep the first-seen ordering forever.
                            if (existingApp.app.getLastPlayed() != app.getLastPlayed()) {
                                existingApp.app.setLastPlayed(Long.toString(app.getLastPlayed()));
                                updated = true;
                            }
                            if (existingApp.app.getPlaytimeMinutes() != app.getPlaytimeMinutes()) {
                                existingApp.app.setPlaytimeMinutes(Long.toString(app.getPlaytimeMinutes()));
                                updated = true;
                            }
                            // Source typically doesn't change for a
                            // given AppId, but be paranoid: re-tagging
                            // a manual app as auto-import would change
                            // its sort tier (manual-pin → not pinned).
                            if (!existingApp.app.getSource().equals(app.getSource())) {
                                existingApp.app.setSource(app.getSource());
                                updated = true;
                            }
                            // 主機背景查到分類後會補上 IsVr／VrKind（例如 optional 變成 only），
                            // 這兩個欄位也要同步更新，過濾分頁才會跟著變。
                            if (existingApp.app.isVr() != app.isVr()
                                    || !existingApp.app.getVrKind().equals(app.getVrKind())) {
                                existingApp.app.setVrKind(app.getVrKind());
                                existingApp.app.setVr(app.isVr());
                                updated = true;
                            }
                            // 各語言名稱（<AliasName>）主機掃完 Steam 後可能才補上，同步後搜尋才找得到；
                            // AppGridAdapter 的正規化快取會比對名稱與別名自動重算
                            if (!existingApp.app.getAliases().equals(app.getAliases())) {
                                existingApp.app.setAliases(app.getAliases());
                                updated = true;
                            }

                            foundExistingApp = true;
                            break;
                        }
                    }

                    if (!foundExistingApp) {
                        // This app must be new
                        AppObject newApp = new AppObject(app);
                        allApps.add(newApp);
                        addedObjects.add(newApp);

                        // We could have a leftover shortcut from last time this PC was paired
                        // or if this app was removed then added again. Enable those shortcuts
                        // again if present.
                        addedApps.add(app);

                        updated = true;
                    }
                }

                // Next handle app removals
                int i = 0;
                // §REVIEW-1104：移除比對改走完整清單 allApps，主機清單真正刪除時才呼叫 disableAppShortcut
                while (i < allApps.size()) {
                    boolean foundExistingApp = false;
                    AppObject existingApp = allApps.get(i);

                    // Check if this app is in the latest list
                    for (NvApp app : appList) {
                        if (existingApp.app.getAppId() == app.getAppId()) {
                            foundExistingApp = true;
                            break;
                        }
                    }

                    // This app was removed in the latest app list
                    if (!foundExistingApp) {
                        shortcutHelper.disableAppShortcut(computer, existingApp.app, "App removed from PC");
                        appGridAdapter.removeApp(existingApp);
                        allApps.remove(i);
                        updated = true;

                        // Check this same index again because the item at i+1 is now at i after
                        // the removal
                        continue;
                    }

                    // Move on to the next item
                    i++;
                }

                // 過濾列第一次拿到清單時就決定顯示與否；之後頁面關掉前不改，避免版面跳動。
                boolean firstList = !filterVisibilityDecided && !allApps.isEmpty();
                if (firstList) {
                    filterVisibilityDecided = true;
                    int nonHiddenCount = 0;
                    for (AppObject object : allApps) {
                        if (!hiddenAppIds.contains(object.app.getAppId())) {
                            nonHiddenCount++;
                        }
                    }
                    filterBarVisible = nonHiddenCount >= AppListFilter.MIN_FILTER_ROW_APPS;
                    if (filterBarVisible) {
                        updateVisibleFilterTabs();
                        if (!filterShownTabs.contains(filterTab)) {
                            // 記住的分頁這次沒有出現就用 all，不改存檔
                            filterTab = AppListFilter.Tab.ALL;
                        }
                        appGridAdapter.setFilter(filterTab, filterAppliedQuery);
                    } else {
                        filterTab = AppListFilter.Tab.ALL;
                        filterAppliedQuery = "";
                    }
                }

                if (!addedObjects.isEmpty()) {
                    appGridAdapter.addApps(addedObjects);
                }

                // AppView 每次建立，整份清單（Steam 匯入時上百款）都算新 app；
                // 逐個啟用是每個 app 3 次跨行程呼叫，批次只要 3 次
                shortcutHelper.enableAppShortcuts(computer, addedApps);

                if (firstList && filterBarVisible) {
                    updateFilterUiState();
                    keepInitialFocusOnGrid();
                }

                if (updated) {
                    // VipleStream H Phase 2: re-sort before notify so
                    // the fresh playtime / lastPlayed values reposition
                    // games in the grid (without this we'd keep showing
                    // stale ordering until the user re-enters settings).
                    appGridAdapter.resort();
                    appGridAdapter.notifyDataSetChanged();
                    updateVisibleFilterTabs();
                    updateFilterUiState();
                    focusGridOnFirstContent();
                }
            }
        });
    }

    // 格線是空的時候不能聚焦，receiveAbsListView 那次 requestFocus 沒有作用；沒有快取、遊戲比帳號清單晚到時，
    // 焦點就會先落在帳號那一列。第一次有遊戲可以選就把焦點交給格線，遙控器與手把才會從遊戲開始
    private void focusGridOnFirstContent() {
        final AbsListView grid = findViewById(R.id.fragmentView);
        if (gridHadContent || grid == null || appGridAdapter.getCount() == 0) {
            return;
        }
        gridHadContent = true;
        if (!grid.hasFocus()) {
            grid.requestFocus();
        }
    }

    @Override
    public int getAdapterFragmentLayoutId() {
        return PreferenceConfiguration.readPreferences(AppView.this).smallIconMode ?
                    R.layout.app_grid_view_small : R.layout.app_grid_view;
    }

    @Override
    public void receiveAbsListView(AbsListView listView) {
        listView.setAdapter(appGridAdapter);
        listView.setOnItemClickListener(new OnItemClickListener() {
            @Override
            public void onItemClick(AdapterView<?> arg0, View arg1, int pos,
                                    long id) {
                AppObject app = (AppObject) appGridAdapter.getItem(pos);

                // §RELEASE-GATE（12-20 實機 log）：自己剛結束的那一場，/cancel 約一秒後才送完，這段時間主機還回報它在跑。
                // 使用者點 app 是要開始，不是要「繼續／結束」選單；直接開，連線執行緒會等 /cancel 送完。
                final boolean ending = com.limelight.nvstream.SessionReleaseGate.SHARED.isEnding(
                        computer.serverCert, lastRunningAppId);
                final boolean showMenu = lastRunningAppId != 0 && !ending;

                LimeLog.info("[VIPLE-APPTAP] item click appId=" + app.app.getAppId()
                        + " running=" + lastRunningAppId
                        + " sinceResume=" + (SystemClock.elapsedRealtime() - resumedAtMs) + "ms"
                        + " action=" + (showMenu ? "menu" : ending ? "start (our last session is still ending)" : "start"));

                // Only open the context menu if something is running, otherwise start it
                if (showMenu) {
                    openContextMenu(arg1);
                } else {
                    // §VR-LAUNCH：點擊一律走集中決策。Quest 走 PCVR、接眼鏡走眼鏡 VR、
                    // 都沒有時 VR-only 只顯示原因（不再送出會被 host 以 400 拒絕的請求）。
                    ServerHelper.doStart(AppView.this, app.app, computer, managerBinder);
                }
            }
        });
        UiHelper.applyStatusBarPadding(listView);
        registerForContextMenu(listView);
        updateGridFocusLinks();
        listView.requestFocus();
        gridHadContent |= appGridAdapter.getCount() > 0;
    }

    public static class AppObject {
        public final NvApp app;
        public boolean isRunning;
        public boolean isHidden;

        public AppObject(NvApp app) {
            if (app == null) {
                throw new IllegalArgumentException("app must not be null");
            }
            this.app = app;
        }

        @Override
        public String toString() {
            return app.getAppName();
        }
    }
}
