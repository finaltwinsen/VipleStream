package io.github.finaltwinsen.viplestream;

import android.content.ActivityNotFoundException;
import android.content.Context;
import android.content.Intent;
import android.net.Uri;
import android.util.Log;

import androidx.core.content.FileProvider;

import java.io.File;

/**
 * Quest 版自動更新的最後一步：把下載好、已驗過 sha256 的 APK 交給 Android 的
 * 套件安裝程式。
 *
 * 走 ACTION_VIEW＋FileProvider（manifest 的 ${applicationId}.qtprovider），
 * 由系統顯示安裝確認畫面；app 不會自己執行安裝，也不會解除安裝舊版。
 * 從 Qt（updater.cpp）以 JNI 呼叫 install()。
 */
public final class QuestUpdateInstaller {
    private static final String TAG = "VipleUpdate";
    private static final String APK_MIME = "application/vnd.android.package-archive";

    private QuestUpdateInstaller() {}

    public static boolean install(Context context, String apkPath) {
        if (context == null || apkPath == null || apkPath.isEmpty()) {
            Log.w(TAG, "[VIPLE-UPDATE] installer: missing context or APK path");
            return false;
        }
        final File apk = new File(apkPath);
        if (!apk.isFile() || !apk.canRead()) {
            Log.w(TAG, "[VIPLE-UPDATE] installer: APK is not readable");
            return false;
        }

        try {
            final String authority = context.getPackageName() + ".qtprovider";
            final Uri uri = FileProvider.getUriForFile(context, authority, apk);
            final Intent intent = new Intent(Intent.ACTION_VIEW);
            intent.setDataAndType(uri, APK_MIME);
            intent.addFlags(Intent.FLAG_GRANT_READ_URI_PERMISSION
                    | Intent.FLAG_ACTIVITY_NEW_TASK);
            context.startActivity(intent);
            Log.i(TAG, "[VIPLE-UPDATE] installer: opened system package installer");
            return true;
        } catch (ActivityNotFoundException | SecurityException | IllegalArgumentException e) {
            Log.w(TAG, "[VIPLE-UPDATE] installer: could not open system installer: " + e);
            return false;
        }
    }
}
