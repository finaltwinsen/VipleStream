package com.limelight.utils;

import java.util.ArrayList;
import java.util.Iterator;

import android.app.Activity;
import android.app.ProgressDialog;
import android.content.DialogInterface;
import android.content.DialogInterface.OnCancelListener;
import android.os.SystemClock;

import com.limelight.nvstream.StreamTips;

public class SpinnerDialog implements Runnable,OnCancelListener {
    private final String title;
    private String message;   // displayDialog 之後只在主執行緒動
    private String tip;       // §TIPS：固定在訊息下面，換訊息不會蓋掉；同上
    private long tipShownAt;  // 那一條第一次看得到的時間（elapsedRealtime），0＝還沒
    private final Activity activity;
    private ProgressDialog progress;
    private final boolean finish;
    // §UI-DESKTOP-MODE：給了取消後續處理時，按返回只跑它，不結束畫面（finish=false 的主機清單不能跟著關）。
    private final Runnable onCancelAction;

    private static final ArrayList<SpinnerDialog> rundownDialogs = new ArrayList<>();

    private SpinnerDialog(Activity activity, String title, String message, boolean finish)
    {
        this(activity, title, message, finish, null);
    }

    private SpinnerDialog(Activity activity, String title, String message, boolean finish, Runnable onCancelAction)
    {
        this.activity = activity;
        this.title = title;
        this.message = message;
        this.progress = null;
        this.finish = finish;
        this.onCancelAction = onCancelAction;
    }

    public static SpinnerDialog displayDialog(Activity activity, String title, String message, boolean finish)
    {
        SpinnerDialog spinner = new SpinnerDialog(activity, title, message, finish);
        activity.runOnUiThread(spinner);
        return spinner;
    }

    /** 可按返回取消、但取消不結束畫面，改跑 onCancelAction。 */
    public static SpinnerDialog displayDialog(Activity activity, String title, String message,
                                              boolean finish, Runnable onCancelAction)
    {
        SpinnerDialog spinner = new SpinnerDialog(activity, title, message, finish, onCancelAction);
        activity.runOnUiThread(spinner);
        return spinner;
    }

    public static void closeDialogs(Activity activity)
    {
        synchronized (rundownDialogs) {
            Iterator<SpinnerDialog> i = rundownDialogs.iterator();
            while (i.hasNext()) {
                SpinnerDialog dialog = i.next();
                if (dialog.activity == activity) {
                    i.remove();
                    // §REVIEW-1215 R042：displayDialog 是 post 出去的，run() 還沒跑（progress 仍是 null）
                    // 就可能被關掉，這裡直接解參考會 NPE。
                    if (dialog.progress != null && dialog.progress.isShowing()) {
                        dialog.progress.dismiss();
                    }
                }
            }
        }
    }

    public void dismiss()
    {
        // Running again with progress != null will destroy it
        activity.runOnUiThread(this);
    }

    public void setMessage(final String message)
    {
        activity.runOnUiThread(new Runnable() {
            @Override
            public void run() {
                SpinnerDialog.this.message = message;
                updateText();
            }
        });
    }

    /** §TIPS（2.1.188 起）：在訊息下面加一條操作說明，之後的 setMessage 不會蓋掉它。 */
    public void setTip(final String tip)
    {
        activity.runOnUiThread(new Runnable() {
            @Override
            public void run() {
                SpinnerDialog.this.tip = tip;
                updateText();
                noteTipShown();
            }
        });
    }

    private void noteTipShown()
    {
        if (tip != null && tipShownAt == 0 && progress != null && progress.isShowing()) {
            tipShownAt = SystemClock.elapsedRealtime();
        }
    }

    /** 主執行緒呼叫：那一條還沒看滿 {@link StreamTips#MIN_READ_MS} 就回傳它（主機接通得快時對話框只閃一下），否則 null。 */
    public String unreadTip()
    {
        return StreamTips.unread(tip, tipShownAt, SystemClock.elapsedRealtime()) ? tip : null;
    }

    private void updateText()
    {
        // §REVIEW-1103：run() 在 activity 已 finishing 時提早 return，progress 會維持 null
        if (progress != null) {
            progress.setMessage(StreamTips.compose(message, tip));
        }
    }

    @Override
    public void run() {

        // If we're dying, don't bother doing anything
        // §REVIEW-1215 R042：原本這裡直接 return，但這顆對話框是 dismiss() post 回來的：
        // 退出時 run() 什麼都不做就把 this 永遠留在 rundownDialogs（static 持有 Activity 與 ProgressDialog），
        // 且 API 17+ 重建中的 Activity isFinishing() 是 false、isDestroyed() 才是 true，
        // 對它 progress.show() 會拋 BadTokenException。要進來的都先清掉再返回。
        if (activity.isFinishing() || activity.isDestroyed()) {
            synchronized (rundownDialogs) {
                rundownDialogs.remove(this);
            }
            if (progress != null) {
                try {
                    if (progress.isShowing()) {
                        progress.dismiss();
                    }
                } catch (RuntimeException ignored) {
                    // 視窗已經被系統拆掉（Activity 銷毀中），沒有東西可以 dismiss 了。
                }
            }
            return;
        }

        if (progress == null)
        {
            progress = new ProgressDialog(activity);

            progress.setTitle(title);
            progress.setMessage(StreamTips.compose(message, tip));
            progress.setProgressStyle(ProgressDialog.STYLE_SPINNER);
            progress.setOnCancelListener(this);

            // If we want to finish the activity when this is killed, make it cancellable.
            // 有取消後續處理時同樣可取消，但 onCancel 只跑後續處理、不結束畫面。
            if (finish || onCancelAction != null)
            {
                progress.setCancelable(true);
                progress.setCanceledOnTouchOutside(false);
            }
            else
            {
                progress.setCancelable(false);
            }

            synchronized (rundownDialogs) {
                rundownDialogs.add(this);
                progress.show();
            noteTipShown();
            }
        }
        else
        {
            synchronized (rundownDialogs) {
                if (rundownDialogs.remove(this) && progress.isShowing()) {
                    progress.dismiss();
                }
            }
        }
    }

    @Override
    public void onCancel(DialogInterface dialog) {
        synchronized (rundownDialogs) {
            rundownDialogs.remove(this);
        }

        if (onCancelAction != null) {
            onCancelAction.run();
            return;
        }

        // This will only be called if finish was true, so we don't need to check again
        activity.finish();
    }
}
