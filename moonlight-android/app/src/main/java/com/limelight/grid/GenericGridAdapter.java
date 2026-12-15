package com.limelight.grid;

import android.content.Context;
import android.view.LayoutInflater;
import android.view.View;
import android.view.ViewGroup;
import android.widget.BaseAdapter;
import android.widget.ImageView;
import android.widget.ProgressBar;
import android.widget.TextView;

import com.limelight.R;

import java.util.ArrayList;

public abstract class GenericGridAdapter<T> extends BaseAdapter {
    protected final Context context;
    private int layoutId;
    final ArrayList<T> itemList = new ArrayList<>();
    // §REVIEW-1215 R039：子類別的集合操作會從工作執行緒與主執行緒並行進來，所有 itemList 存取共用這把鎖。
    final Object dataLock = new Object();
    private final LayoutInflater inflater;

    GenericGridAdapter(Context context, int layoutId) {
        this.context = context;
        this.layoutId = layoutId;

        this.inflater = (LayoutInflater) context.getSystemService(Context.LAYOUT_INFLATER_SERVICE);
    }

    void setLayoutId(int layoutId) {
        if (layoutId != this.layoutId) {
            this.layoutId = layoutId;

            // Force the view to be redrawn with the new layout
            notifyDataSetInvalidated();
        }
    }

    public void clear() {
        synchronized (dataLock) {
            itemList.clear();
        }
    }

    @Override
    public int getCount() {
        synchronized (dataLock) {
            return itemList.size();
        }
    }

    @Override
    public Object getItem(int i) {
        synchronized (dataLock) {
            return itemList.get(i);
        }
    }

    @Override
    public long getItemId(int i) {
        return i;
    }

    public abstract void populateView(View parentView, ImageView imgView, ProgressBar prgView, TextView txtView, ImageView overlayView, T obj);

    @Override
    public View getView(int i, View convertView, ViewGroup viewGroup) {
        boolean freshInflate = convertView == null;
        if (freshInflate) {
            convertView = inflater.inflate(layoutId, viewGroup, false);
        }

        ImageView imgView = convertView.findViewById(R.id.grid_image);
        ImageView overlayView = convertView.findViewById(R.id.grid_overlay);
        TextView txtView = convertView.findViewById(R.id.grid_text);
        ProgressBar prgView = convertView.findViewById(R.id.grid_spinner);

        // VipleStream: apply the Safe/Bold editorial tuning per tile
        // when we just inflated a fresh View. Skipped on view-recycle
        // since the tag-based transformation is idempotent, and doing
        // it on every getView() would hit a SharedPreferences read
        // per-scroll-frame.
        if (freshInflate) {
            com.limelight.ui.VsDesignVariant.apply(convertView, context);
        }

        T item;
        synchronized (dataLock) {
            item = itemList.get(i);
        }
        populateView(convertView, imgView, prgView, txtView, overlayView, item);

        return convertView;
    }
}
