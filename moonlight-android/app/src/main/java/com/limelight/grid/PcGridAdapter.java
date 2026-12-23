package com.limelight.grid;

import android.content.Context;
import android.view.View;
import android.widget.AdapterView;
import android.widget.ImageView;
import android.widget.ProgressBar;
import android.widget.TextView;

import com.limelight.PcView;
import com.limelight.R;
import com.limelight.nvstream.http.ComputerDetails;
import com.limelight.nvstream.http.PairingManager;
import com.limelight.preferences.PreferenceConfiguration;

import java.util.Collections;
import java.util.Comparator;

public class PcGridAdapter extends GenericGridAdapter<PcView.ComputerObject> {

    public PcGridAdapter(Context context, PreferenceConfiguration prefs) {
        super(context, getLayoutIdForPreferences(prefs));
    }

    // 主機照名稱排序，晚一點才找到的主機會插進來；用 uuid 當識別碼，選取的格子才會留在同一台（理由同 AppGridAdapter）
    @Override
    public long getItemId(int i) {
        synchronized (dataLock) {
            return i >= 0 && i < itemList.size() ?
                    itemList.get(i).details.uuid.hashCode() & 0xFFFFFFFFL : AdapterView.INVALID_ROW_ID;
        }
    }

    private static int getLayoutIdForPreferences(PreferenceConfiguration prefs) {
        return R.layout.pc_grid_item;
    }

    public void updateLayoutWithPreferences(Context context, PreferenceConfiguration prefs) {
        // This will trigger the view to reload with the new layout
        setLayoutId(getLayoutIdForPreferences(prefs));
    }

    public void addComputer(PcView.ComputerObject computer) {
        synchronized (dataLock) {
            itemList.add(computer);
            sortList();
        }
    }

    // §REVIEW-1104：資料變更（如主機改名）時重新排序，避免畫面顯示新名稱但位置仍停在舊字母順序
    @Override
    public void notifyDataSetChanged() {
        synchronized (dataLock) {
            sortList();
        }
        super.notifyDataSetChanged();
    }

    // 排序與下面的 populateView 都只讀 ComputerObject 的 shown* 欄位（UI 執行緒在
    // PcView.updateComputer 同步的那一份），不直接讀輪詢執行緒會原地改的 details：
    // 這樣「有沒有變」的比對與實際畫出的內容永遠是同一份值。
    public void sortList() {
        // §REVIEW-1215 R039：跟父類別的 itemList 讀取共用 dataLock（呼叫端可能已持有，synchronized 可重入）。
        synchronized (dataLock) {
            Collections.sort(itemList, new Comparator<PcView.ComputerObject>() {
                @Override
                public int compare(PcView.ComputerObject lhs, PcView.ComputerObject rhs) {
                    return lhs.shownName.toLowerCase().compareTo(rhs.shownName.toLowerCase());
                }
            });
        }
    }

    public boolean removeComputer(PcView.ComputerObject computer) {
        synchronized (dataLock) {
            return itemList.remove(computer);
        }
    }

    @Override
    public void populateView(View parentView, ImageView imgView, ProgressBar prgView, TextView txtView, ImageView overlayView, PcView.ComputerObject obj) {
        imgView.setImageResource(R.drawable.ic_computer);
        if (obj.shownState == ComputerDetails.State.ONLINE) {
            imgView.setAlpha(1.0f);
        }
        else {
            imgView.setAlpha(0.4f);
        }

        if (obj.shownState == ComputerDetails.State.UNKNOWN) {
            prgView.setVisibility(View.VISIBLE);
        }
        else {
            prgView.setVisibility(View.INVISIBLE);
        }

        txtView.setText(obj.shownName);
        if (obj.shownState == ComputerDetails.State.ONLINE) {
            txtView.setAlpha(1.0f);
        }
        else {
            txtView.setAlpha(0.4f);
        }

        // §REVIEW-1223 U1：連得上但身分和配對時不同，用「未配對」的鎖頭，不畫成離線（點下去有說明）
        if (obj.shownState == ComputerDetails.State.OFFLINE && obj.shownCertMismatch) {
            overlayView.setImageResource(R.drawable.ic_lock);
            overlayView.setAlpha(1.0f);
            overlayView.setVisibility(View.VISIBLE);
        }
        else if (obj.shownState == ComputerDetails.State.OFFLINE) {
            overlayView.setImageResource(R.drawable.ic_pc_offline);
            overlayView.setAlpha(0.4f);
            overlayView.setVisibility(View.VISIBLE);
        }
        // We must check if the status is exactly online and unpaired
        // to avoid colliding with the loading spinner when status is unknown
        else if (obj.shownState == ComputerDetails.State.ONLINE &&
                obj.shownPairState == PairingManager.PairState.NOT_PAIRED) {
            overlayView.setImageResource(R.drawable.ic_lock);
            overlayView.setAlpha(1.0f);
            overlayView.setVisibility(View.VISIBLE);
        }
        else {
            overlayView.setVisibility(View.GONE);
        }

        // VipleStream H.5: capability badge.  parentView is the
        // root RelativeLayout from pc_grid_item.xml; the badge lives
        // inside the meta row.  Hidden when peer is vanilla Sunshine
        // / GFE (or when we haven't probed serverinfo yet, in which
        // case isVipleStreamPeer is false by default).
        View vipleBadge = parentView.findViewById(R.id.grid_viple_badge);
        if (vipleBadge != null) {
            vipleBadge.setVisibility(obj.shownViplePeer ? View.VISIBLE : View.GONE);
        }

        // 沒有版號可以顯示時也要佔著那一行：GridView 同一列的格子高度不同會疊在一起
        TextView versionText = parentView.findViewById(R.id.grid_host_version);
        versionText.setText(obj.shownHostVersion != null ? "v" + obj.shownHostVersion : "");
        versionText.setVisibility(obj.shownHostVersion != null ? View.VISIBLE : View.INVISIBLE);

        // §HOST-OUTDATED
        versionText.setTextColor(context.getColor(obj.shownHostOutdated ? R.color.vs_warn : R.color.vs_mute));
        parentView.findViewById(R.id.grid_host_outdated).setVisibility(obj.shownHostOutdated ? View.VISIBLE : View.GONE);
    }
}
