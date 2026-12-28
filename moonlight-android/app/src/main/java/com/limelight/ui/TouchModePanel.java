package com.limelight.ui;

import android.app.Activity;
import android.app.AlertDialog;
import android.graphics.Typeface;
import android.text.SpannableStringBuilder;
import android.text.Spanned;
import android.text.style.RelativeSizeSpan;
import android.text.style.StyleSpan;
import android.view.View;
import android.widget.RadioButton;
import android.widget.TextView;

import com.limelight.R;
import com.limelight.binding.input.touch.TouchMode;

import java.util.function.Consumer;

/**
 * §TOUCH-MODE：串流畫面上三選一的「觸控方式」。第一次串流問一次，之後四根手指點一下叫出來。
 * 選項用設定頁同一組文字，點下去就生效，不用再按確定。
 */
public final class TouchModePanel {
    private TouchModePanel() {
    }

    /** onPick 在面板關掉之前呼叫；按返回鍵離開的不會呼叫。 */
    public static AlertDialog create(Activity activity, String current, Consumer<String> onPick) {
        View body = activity.getLayoutInflater().inflate(R.layout.dialog_touch_mode, null);
        AlertDialog dialog = new AlertDialog.Builder(activity)
                .setTitle(R.string.touch_mode_ask_title)
                .setView(body)
                .create();
        option(body, R.id.touchModeTouch, R.string.touch_mode_touch, TouchMode.TOUCH, current, dialog, onPick);
        option(body, R.id.touchModeTrackpad, R.string.touch_mode_trackpad, TouchMode.TRACKPAD, current, dialog, onPick);
        option(body, R.id.touchModeMouse, R.string.touch_mode_mouse, TouchMode.MOUSE, current, dialog, onPick);
        ((TextView) body.findViewById(R.id.touchModeNote)).setText(
                activity.getString(R.string.touch_mode_ask_note, activity.getString(R.string.title_touch_mode)));
        return dialog;
    }

    private static void option(View body, int id, int text, String mode, String current, AlertDialog dialog, Consumer<String> onPick) {
        RadioButton button = body.findViewById(id);
        button.setText(twoLines(body.getContext().getString(text)));
        if (mode.equals(current)) {
            button.setChecked(true);
            button.requestFocus(); // 遙控器與手把從目前這個開始選
        }
        // 不用 RadioGroup 的變更通知：點已經選著的那個也算選了
        button.setOnClickListener(v -> {
            onPick.accept(mode);
            dialog.dismiss();
        });
    }

    /** 「名稱：說明」拆成兩行，名稱加粗；沒有冒號就原樣 */
    private static CharSequence twoLines(String text) {
        int at = text.indexOf('：') >= 0 ? text.indexOf('：') : text.indexOf(':');
        if (at <= 0) {
            return text;
        }
        SpannableStringBuilder out = new SpannableStringBuilder(text.substring(0, at));
        out.setSpan(new StyleSpan(Typeface.BOLD), 0, at, Spanned.SPAN_EXCLUSIVE_EXCLUSIVE);
        int from = out.length();
        out.append('\n').append(text.substring(at + 1).trim());
        out.setSpan(new RelativeSizeSpan(0.85f), from, out.length(), Spanned.SPAN_EXCLUSIVE_EXCLUSIVE);
        return out;
    }
}
