package io.github.finaltwinsen.viplestream;

import android.Manifest;
import android.app.Activity;
import android.content.ContentResolver;
import android.content.Context;
import android.content.pm.PackageManager;
import android.database.Cursor;
import android.net.Uri;
import android.os.Build;
import android.os.Environment;
import android.provider.MediaStore;
import android.util.Log;

import org.json.JSONArray;
import org.json.JSONException;
import org.json.JSONObject;

/**
 * Quest 版影片庫：Android 的分區儲存下，Qt 的 QStandardPaths 拿不到 /sdcard/Movies 這類共用資料夾，
 * 也不能直接掃描。改由 MediaStore 列「Movies」與「Download」底下的影片，取得每一筆的實際路徑，
 * 播放器（FFmpeg）再用這個路徑直接開檔（Android 11 起有媒體讀取權限的 app 可以走檔案路徑）。
 *
 * 權限：Android 13（API 33）起是 READ_MEDIA_VIDEO，之前是 READ_EXTERNAL_STORAGE。
 * 沒權限時 C++ 會請 QML 顯示按鈕，按下後由 requestVideoPermission() 跳出系統的權限對話框。
 */
public final class MediaQuery {
    private static final String TAG = "VipleMedia";

    private MediaQuery() {}

    public static String videoPermission() {
        return Build.VERSION.SDK_INT >= 33 ? Manifest.permission.READ_MEDIA_VIDEO
                                            : Manifest.permission.READ_EXTERNAL_STORAGE;
    }

    public static boolean hasVideoPermission(Context context) {
        if (context == null) {
            return false;
        }
        return context.checkSelfPermission(videoPermission()) == PackageManager.PERMISSION_GRANTED;
    }

    public static void requestVideoPermission(Context context) {
        if (!(context instanceof Activity)) {
            Log.w(TAG, "[VIPLE-MEDIA] requestVideoPermission: context is not an Activity");
            return;
        }
        try {
            ((Activity) context).requestPermissions(new String[]{videoPermission()}, 0x5650);
        }
        catch (RuntimeException e) {
            Log.w(TAG, "[VIPLE-MEDIA] requestVideoPermission failed: " + e);
        }
    }

    /**
     * 列出某個共用資料夾底下的影片。dir 只接受 "Movies" 或 "Download"。
     * 回傳 JSON 陣列：[{name, path, size}]；沒有權限或查不到時回空陣列。
     *
     * 這裡故意不用 SQL 的 selection（Quest 上帶 RELATIVE_PATH 條件的查詢會回 0 筆，但同一批資料
     * 不帶條件就查得到）；先向 MediaStore 要所有影片，再在 Java 裡依 relative_path／data 過濾。
     */
    public static String listVideos(Context context, String dir) {
        final JSONArray out = new JSONArray();
        if (context == null || dir == null || dir.isEmpty() || !hasVideoPermission(context)) {
            Log.i(TAG, "[VIPLE-MEDIA] listVideos dir=" + dir + " skipped (no permission)");
            return out.toString();
        }
        final ContentResolver resolver = context.getContentResolver();
        final Uri uri = MediaStore.Video.Media.EXTERNAL_CONTENT_URI;
        final String[] projection = {
            MediaStore.Video.Media.DISPLAY_NAME,
            MediaStore.Video.Media.DATA,
            MediaStore.Video.Media.SIZE,
            MediaStore.Video.Media.RELATIVE_PATH,
        };
        try (Cursor c = resolver.query(uri, projection, null, null, MediaStore.Video.Media.DISPLAY_NAME + " ASC")) {
            if (c == null) {
                Log.w(TAG, "[VIPLE-MEDIA] listVideos(" + dir + "): null cursor");
                return out.toString();
            }
            final int nameCol = c.getColumnIndex(MediaStore.Video.Media.DISPLAY_NAME);
            final int dataCol = c.getColumnIndex(MediaStore.Video.Media.DATA);
            final int sizeCol = c.getColumnIndex(MediaStore.Video.Media.SIZE);
            final int relCol = c.getColumnIndex(MediaStore.Video.Media.RELATIVE_PATH);
            int scanned = 0, matched = 0;
            final String root = Environment.getExternalStorageDirectory().getAbsolutePath();
            while (c.moveToNext()) {
                ++scanned;
                final String name = nameCol >= 0 ? c.getString(nameCol) : "";
                final String data = dataCol >= 0 ? c.getString(dataCol) : null;
                final String rel = relCol >= 0 ? c.getString(relCol) : null;
                if (name == null || name.isEmpty()) {
                    continue;
                }
                if (scanned <= 8) {
                    Log.i(TAG, "[VIPLE-MEDIA] row name=" + name + " data=" + data + " rel=" + rel);
                }
                // 這個檔案在不在指定的資料夾底下（relative_path 優先，沒有才看 data）
                String path = data;
                boolean inDir = (rel != null && rel.startsWith(dir + "/"))
                                || (data != null && data.contains("/" + dir + "/"));
                if (!inDir) {
                    // Quest 上 MediaStore 可能不給 RELATIVE_PATH／DATA。共用儲存的主要磁碟是
                    // /storage/emulated/0，直接看 /storage/emulated/0/<dir>/<name> 在不在（有媒體讀取
                    // 權限就開得了；上面的 play 路徑已驗過 /sdcard 可以直接讀）。
                    final String candidate = root + "/" + dir + "/" + name;
                    if (new java.io.File(candidate).isFile()) {
                        inDir = true;
                        path = candidate;
                    }
                }
                if (!inDir) {
                    continue;
                }
                ++matched;
                if (path == null || path.isEmpty()) {
                    path = rel != null && !rel.isEmpty() ? root + "/" + rel + name : root + "/" + dir + "/" + name;
                }
                final JSONObject o = new JSONObject();
                try {
                    o.put("name", name);
                    o.put("path", path);
                    o.put("size", sizeCol >= 0 ? c.getLong(sizeCol) : 0L);
                }
                catch (JSONException e) {
                    continue;
                }
                out.put(o);
            }
            Log.i(TAG, "[VIPLE-MEDIA] listVideos dir=" + dir + " perm=" + hasVideoPermission(context)
                    + " scanned=" + scanned + " matched=" + matched);
        }
        catch (RuntimeException e) {
            Log.w(TAG, "[VIPLE-MEDIA] MediaStore query(" + dir + ") failed: " + e);
        }
        return out.toString();
    }
}
