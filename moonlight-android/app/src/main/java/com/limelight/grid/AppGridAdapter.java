package com.limelight.grid;

import android.content.Context;
import android.graphics.BitmapFactory;
import android.view.View;
import android.widget.AdapterView;
import android.widget.ImageView;
import android.widget.ProgressBar;
import android.widget.TextView;

import com.limelight.AppView;
import com.limelight.LimeLog;
import com.limelight.R;
import com.limelight.grid.assets.CachedAppAssetLoader;
import com.limelight.grid.assets.DiskAssetLoader;
import com.limelight.grid.assets.MemoryAssetLoader;
import com.limelight.grid.assets.NetworkAssetLoader;
import com.limelight.nvstream.http.ComputerDetails;
import com.limelight.preferences.PreferenceConfiguration;

import java.util.ArrayList;
import java.util.Collections;
import java.util.Comparator;
import java.util.HashMap;
import java.util.HashSet;
import java.util.List;
import java.util.Map;
import java.util.Set;

@SuppressWarnings("unchecked")
public class AppGridAdapter extends GenericGridAdapter<AppView.AppObject> {
    private static final int ART_WIDTH_PX = 300;
    private static final int SMALL_WIDTH_DP = 100;
    private static final int LARGE_WIDTH_DP = 150;

    private final ComputerDetails computer;
    private final String uniqueId;
    private final boolean showHiddenApps;

    // §REVIEW-1215 R039：AppView 的工作執行緒會在建構後直接呼叫 updateHiddenApps()，主執行緒同時讀寫；
    // 所有集合與 loader 狀態都共用父類別的 dataLock，不在鎖外動到這些欄位。
    private CachedAppAssetLoader loader;
    private Set<Integer> hiddenAppIds = new HashSet<>();
    private ArrayList<AppView.AppObject> allApps = new ArrayList<>();

    // VipleStream H Phase 2: live sort mode. Captured at adapter
    // construction and refreshed by AppView whenever user pops the
    // settings sheet. Volatile because addApps() / removeApp() can be
    // called from a poller thread while the UI thread sets a new mode.
    private volatile PreferenceConfiguration.AppSortMode sortMode =
            PreferenceConfiguration.AppSortMode.RECENT;

    // 目前的分頁與搜尋字；itemList 都是從 allApps 依這兩個條件重建出來的
    private AppListFilter.Tab filterTab = AppListFilter.Tab.ALL;
    private String filterQuery = "";

    // 每款的搜尋正規化結果快取（名稱／別名變了才重算，打字時不對每款重做正規化）；只在 dataLock 內存取
    private final Map<AppView.AppObject, AppListFilter.SearchFields> searchFieldsCache = new HashMap<>();

    public AppGridAdapter(Context context, PreferenceConfiguration prefs, ComputerDetails computer, String uniqueId, boolean showHiddenApps) {
        super(context, getLayoutIdForPreferences(prefs));

        this.computer = computer;
        this.uniqueId = uniqueId;
        this.showHiddenApps = showHiddenApps;
        this.sortMode = prefs.appSortMode;

        updateLayoutWithPreferences(context, prefs);
    }

    /**
     * VipleStream H Phase 2: re-sort current and all-apps lists with a
     * new mode. AppView calls this after the settings activity returns
     * and its prefs have been re-read. Notifies the adapter so the
     * grid redraws in new order without a full refetch.
     */
    public void setSortMode(PreferenceConfiguration.AppSortMode mode) {
        synchronized (dataLock) {
            if (mode == null || mode == this.sortMode) {
                return;
            }
            this.sortMode = mode;
            sortList(allApps);
            rebuildItemListLocked(false);
        }
        notifyDataSetChanged();
    }

    /**
     * VipleStream H Phase 2: re-sort with the current mode.
     * AppView's app-list poller calls this when an existing app's
     * sort-relevant metadata (lastPlayed / playtimeMinutes / source)
     * changes between polls — without re-sorting, the host's fresh
     * playtime updates wouldn't push a just-played game to the top.
     * Caller is responsible for invoking notifyDataSetChanged().
     */
    public void resort() {
        synchronized (dataLock) {
            sortList(allApps);
            rebuildItemListLocked(false);
        }
    }

    /**
     * 套用分頁與搜尋字。使用者改過濾才整份重算；內容相同就不動清單回傳 false。
     * 背景更新（addApps／removeApp／updateHiddenApps／resort）走 rebuildItemListLocked(false)，
     * 目前看得到的項目會留著，不會只因為不再符合過濾就被移走。
     */
    public boolean setFilter(AppListFilter.Tab tab, String query) {
        if (tab == null) {
            tab = AppListFilter.Tab.ALL;
        }
        if (query == null) {
            query = "";
        }
        boolean changed;
        synchronized (dataLock) {
            String newNormalized = AppListFilter.normalize(query);
            String oldNormalized = AppListFilter.normalize(this.filterQuery);
            changed = tab != this.filterTab || !newNormalized.equals(oldNormalized);
            if (!changed) {
                this.filterQuery = query;
                return false;
            }
            this.filterTab = tab;
            this.filterQuery = query;
            rebuildItemListLocked(true);
        }
        notifyDataSetChanged();
        return true;
    }

    /** 過濾前的項目數（沒被隱藏的；開著「顯示隱藏的 app」時是全部） */
    public int getTotalCount() {
        synchronized (dataLock) {
            int total = 0;
            for (AppView.AppObject app : allApps) {
                if (showHiddenApps || !app.isHidden) {
                    total++;
                }
            }
            return total;
        }
    }

    public boolean isFilterActive() {
        synchronized (dataLock) {
            return AppListFilter.isActive(filterTab, filterQuery);
        }
    }

    private AppListFilter.Item toFilterItem(AppView.AppObject app) {
        List<String> aliases = app.app.getAliases();
        AppListFilter.SearchFields fields = searchFieldsCache.get(app);
        if (fields == null || !fields.sameSource(app.app.getAppName(), aliases)) {
            fields = AppListFilter.SearchFields.of(app.app.getAppName(), aliases);
            searchFieldsCache.put(app, fields);
        }
        return new AppListFilter.Item(
                app.app.getAppName(),
                aliases,
                app.app.isVr(),
                app.app.getVrKind(),
                app.app.getSource(),
                app.app.getLastPlayed(),
                app.app.getPlaytimeMinutes(),
                app.isRunning,
                app.isHidden,
                fields);
    }

    /**
     * 唯一的 itemList 重建路徑：依 allApps 目前排序產生清單。
     * fullRecompute=true 是完全照目前過濾條件重算（使用者改過濾）；
     * false 是背景更新，原本在 itemList 的項目即使已不再符合也留著，
     * 新加入或原本被濾掉的項目才重新判斷是否符合。呼叫端需持有 dataLock。
     */
    private void rebuildItemListLocked(boolean fullRecompute) {
        Set<AppView.AppObject> oldVisible = new HashSet<>(itemList);
        ArrayList<AppView.AppObject> rebuilt = new ArrayList<>();
        long nowSeconds = System.currentTimeMillis() / 1000L;
        // 搜尋字每次重建只正規化一次；每款欄位的正規化走快取（見 searchFieldsCache）
        String normalizedFilterQuery = AppListFilter.normalize(filterQuery);

        for (AppView.AppObject app : allApps) {
            boolean keep = false;
            if (!fullRecompute && oldVisible.contains(app)) {
                keep = true;
            } else if ((showHiddenApps || !app.isHidden)
                    && AppListFilter.matchesPrepared(toFilterItem(app), filterTab, normalizedFilterQuery,
                            nowSeconds, showHiddenApps)) {
                keep = true;
            }

            if (keep) {
                rebuilt.add(app);
                if (!oldVisible.contains(app) && loader != null) {
                    loader.queueCacheLoad(app.app);
                }
            }
        }

        itemList.clear();
        itemList.addAll(rebuilt);
    }

    public void updateHiddenApps(Set<Integer> newHiddenAppIds, boolean hideImmediately) {
        synchronized (dataLock) {
            this.hiddenAppIds.clear();
            this.hiddenAppIds.addAll(newHiddenAppIds);

            for (AppView.AppObject app : allApps) {
                app.isHidden = hiddenAppIds.contains(app.app.getAppId());
            }

            // hideImmediately=false 是長按選單切換隱藏，畫面沿用原本行為留下變暗的格子；
            // rebuild(false) 會保留目前在 itemList 的項目；true 才整份照隱藏狀態重算。
            rebuildItemListLocked(hideImmediately);
        }

        notifyDataSetChanged();
    }

    // 用 app id 當識別碼：清單更新重排後，格線照識別碼把選取的格子移到同一款遊戲（AdapterView.findSyncPosition）。
    // 用位置的話，遙控器或手把選好的那一格會變成另一款
    @Override
    public long getItemId(int i) {
        synchronized (dataLock) {
            return i >= 0 && i < itemList.size() ?
                    itemList.get(i).app.getAppId() & 0xFFFFFFFFL : AdapterView.INVALID_ROW_ID;
        }
    }

    private static int getLayoutIdForPreferences(PreferenceConfiguration prefs) {
        if (prefs.smallIconMode) {
            return R.layout.app_grid_item_small;
        }
        else {
            return R.layout.app_grid_item;
        }
    }

    public void updateLayoutWithPreferences(Context context, PreferenceConfiguration prefs) {
        int dpi = context.getResources().getDisplayMetrics().densityDpi;
        int dp;

        if (prefs.smallIconMode) {
            dp = SMALL_WIDTH_DP;
        }
        else {
            dp = LARGE_WIDTH_DP;
        }

        double scalingDivisor = ART_WIDTH_PX / (dp * (dpi / 160.0));
        if (scalingDivisor < 1.0) {
            // We don't want to make them bigger before draw-time
            scalingDivisor = 1.0;
        }
        LimeLog.info("Art scaling divisor: " + scalingDivisor);

        CachedAppAssetLoader oldLoader;
        synchronized (dataLock) {
            oldLoader = this.loader;
            if (oldLoader != null) {
                // Cancel operations on the old loader
                oldLoader.cancelForegroundLoads();
                oldLoader.cancelBackgroundLoads();
                oldLoader.freeCacheMemory();
            }

            this.loader = new CachedAppAssetLoader(computer, scalingDivisor,
                    new NetworkAssetLoader(context, uniqueId),
                    new MemoryAssetLoader(),
                    new DiskAssetLoader(context),
                    BitmapFactory.decodeResource(context.getResources(), R.drawable.no_app_image));
        }
        if (oldLoader != null) {
            // §REVIEW-1104：被換下來的 loader 不會再用，關掉它的三個執行緒池（原本只取消、執行緒一直留著）
            oldLoader.shutdownNow();
        }

        // This will trigger the view to reload with the new layout
        setLayoutId(getLayoutIdForPreferences(prefs));
    }

    // §REVIEW-1104：Activity 結束時關掉這個 adapter 自己的 loader 執行緒池（不用 static 共用，免得關到別的頁面的）
    public void shutdownLoader() {
        CachedAppAssetLoader current;
        synchronized (dataLock) {
            current = loader;
        }
        if (current != null) {
            current.shutdownNow();
        }
    }

    public void cancelQueuedOperations() {
        CachedAppAssetLoader current;
        synchronized (dataLock) {
            current = loader;
        }
        if (current != null) {
            current.cancelForegroundLoads();
            current.cancelBackgroundLoads();
            current.freeCacheMemory();
        }
    }

    /**
     * Case-insensitive name compare — used both as a tie-breaker for
     * the data-driven modes and as the whole sort key for
     * AppSortMode.NAME / AppSortMode.DEFAULT.
     */
    private static int compareName(AppView.AppObject lhs, AppView.AppObject rhs) {
        return lhs.app.getAppName().toLowerCase().compareTo(rhs.app.getAppName().toLowerCase());
    }

    /**
     * Comparator: long descending, with 0/missing values sinking to
     * the bottom (handled by callers via the alphabetic tie-break).
     * Used for both lastPlayed and playtimeMinutes.
     */
    private static int compareLongDesc(long lhs, long rhs) {
        return Long.compare(rhs, lhs);
    }

    private void sortList(List<AppView.AppObject> list) {
        // Snapshot the volatile field once per sort so different
        // entries can't disagree mid-sort (Comparator contract).
        final PreferenceConfiguration.AppSortMode mode = this.sortMode;

        Collections.sort(list, new Comparator<AppView.AppObject>() {
            @Override
            public int compare(AppView.AppObject lhs, AppView.AppObject rhs) {
                // Manual entries always pin to the top regardless of
                // mode. Source=="" (or null) means "declared in
                // apps.json by hand" — typically Desktop / Steam Big
                // Picture. Auto-imported Steam apps come after.
                boolean lManual = lhs.app.isManualEntry();
                boolean rManual = rhs.app.isManualEntry();
                if (lManual != rManual) {
                    return lManual ? -1 : 1;
                }

                switch (mode) {
                    case RECENT: {
                        long lp = lhs.app.getLastPlayed();
                        long rp = rhs.app.getLastPlayed();
                        if (lp != rp) {
                            // Both 0 falls through to name; otherwise
                            // descending date with 0s pushed last.
                            if (lp == 0) return 1;
                            if (rp == 0) return -1;
                            return compareLongDesc(lp, rp);
                        }
                        return compareName(lhs, rhs);
                    }
                    case PLAYTIME: {
                        long lp = lhs.app.getPlaytimeMinutes();
                        long rp = rhs.app.getPlaytimeMinutes();
                        if (lp != rp) {
                            if (lp == 0) return 1;
                            if (rp == 0) return -1;
                            return compareLongDesc(lp, rp);
                        }
                        return compareName(lhs, rhs);
                    }
                    case NAME:
                    case DEFAULT:
                    default:
                        return compareName(lhs, rhs);
                }
            }
        });
    }

    // 一次加完再排序。遊戲頁每次打開，整份清單都算新的；每加一款就排兩份清單的話，300 款要比較九萬次（在 UI 執行緒上）
    public void addApps(List<AppView.AppObject> apps) {
        synchronized (dataLock) {
            for (AppView.AppObject app : apps) {
                // Update hidden state
                app.isHidden = hiddenAppIds.contains(app.app.getAppId());

                // Always add the app to the all apps list
                allApps.add(app);
            }

            sortList(allApps);
            rebuildItemListLocked(false);
        }
    }

    public void removeApp(AppView.AppObject app) {
        synchronized (dataLock) {
            allApps.remove(app);
            searchFieldsCache.remove(app);
            rebuildItemListLocked(false);
        }
    }

    @Override
    public void clear() {
        synchronized (dataLock) {
            super.clear();
            allApps.clear();
            searchFieldsCache.clear();
        }
    }

    @Override
    public void populateView(View parentView, ImageView imgView, ProgressBar prgView, TextView txtView, ImageView overlayView, AppView.AppObject obj) {
        // Let the cached asset loader handle it
        CachedAppAssetLoader currentLoader;
        synchronized (dataLock) {
            currentLoader = loader;
        }
        if (currentLoader != null) {
            currentLoader.populateImageView(obj.app, imgView, txtView);
        }

        if (obj.isRunning) {
            // Show the play button overlay
            overlayView.setImageResource(R.drawable.ic_play);
            overlayView.setVisibility(View.VISIBLE);
        }
        else {
            overlayView.setVisibility(View.GONE);
        }

        // 有封面時文字是藏起來的，朗讀工具（TalkBack）就沒有名稱可念
        parentView.setContentDescription(obj.app.getAppName());

        if (obj.isHidden) {
            parentView.setAlpha(0.40f);
        }
        else {
            parentView.setAlpha(1.0f);
        }
    }
}
