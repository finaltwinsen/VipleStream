package com.limelight.utils;

import android.content.Context;
import android.content.SharedPreferences;
import android.os.Build;
import android.os.Looper;
import android.os.SystemClock;
import android.preference.PreferenceManager;
import android.util.Base64;
import android.util.Log;

import com.limelight.BuildConfig;
import com.limelight.computers.ComputerDatabaseManager;
import com.limelight.nvstream.http.ComputerDetails;

import org.json.JSONException;
import org.json.JSONObject;

import java.io.ByteArrayInputStream;
import java.io.ByteArrayOutputStream;
import java.io.File;
import java.io.FileInputStream;
import java.io.FileOutputStream;
import java.io.IOException;
import java.io.InputStream;
import java.nio.charset.StandardCharsets;
import java.security.SecureRandom;
import java.text.SimpleDateFormat;
import java.util.ArrayList;
import java.util.Collections;
import java.util.Comparator;
import java.util.Date;
import java.util.List;
import java.util.Locale;
import java.util.TimeZone;
import java.util.concurrent.Executors;
import java.util.concurrent.ScheduledExecutorService;
import java.util.concurrent.ThreadFactory;
import java.util.concurrent.TimeUnit;
import java.util.zip.GZIPInputStream;
import java.util.zip.GZIPOutputStream;

import okhttp3.MediaType;
import okhttp3.OkHttpClient;
import okhttp3.Request;
import okhttp3.RequestBody;
import okhttp3.Response;
import okhttp3.ResponseBody;

/**
 * §LOGDROP：測試者不會用 adb。ENDPOINT 空著代表這次建置還沒部署收件端，功能整個關掉。
 */
public final class LogDrop {
    // §REVIEW-1215 R042：不修——收件端網址寫死在 APK；用戶端有每日與間隔限制，收件端的限流不在這個 repo。
    public static final String ENDPOINT = "https://script.google.com/macros/s/AKfycbzaTG_jii7H8485RNs9YRigKwT29F4RnA8wsLFQDGRPdiRVkt2dVMHiea56GNcJehu75w/exec";

    private static final String TAG = "VipleLogDrop";
    private static final String LOG = "[VIPLE-LOGDROP] ";
    private static final String PREF_CONSENT = "logdrop_consent";
    private static final String PREF_INSTALL_ID = "logdrop_install_id";
    private static final String PREF_LAST_CODE = "logdrop_last_code";
    private static final String PREF_LAST_AT = "logdrop_last_success_ms";
    private static final String PREF_DAY = "logdrop_day";
    private static final String PREF_DAY_COUNT = "logdrop_day_count";
    private static final String PREF_TRIGGER_PREFIX = "logdrop_trigger_ms_";
    private static final String ALPHABET = "ABCDEFGHJKMNPQRSTUVWXYZ23456789";
    private static final int INSTALL_ID_LENGTH = 8;
    private static final long TRIGGER_GAP_MS = 10L * 60L * 1000L;
    private static final int DAILY_LIMIT = 8;
    private static final int LOGCAT_LIMIT = 4 * 1024 * 1024;
    // §LOGDROP-1127：串流結束只送最後 512 KB（crash 與手動上傳維持 4 MB）。
    private static final int SESSION_END_LOGCAT_LIMIT = 512 * 1024;
    private static final long LOGCAT_TIMEOUT_MS = 10_000L;
    private static final int NOTE_LIMIT = 2000;
    private static final String CRASH_FILE = "logdrop_crash";
    private static final int CRASH_BYTES = 8 * 1024;
    private static final String PREF_CRASH_BURST = "logdrop_crash_burst";
    // LD-005：上一次送出（或排入）的當機標記內容雜湊
    private static final String PREF_CRASH_LAST_HASH = "logdrop_crash_last_hash";
    private static final String PREF_REPORT_UPLOAD_HASHES = "report_upload_hashes";
    private static final String MARKER_VERSION_KEY = "content-version=";
    private static final String MARKER_TIME_KEY = "crashed-at=";
    private static final String CONTENT_VERSION_HEADER = "# content-version: ";
    private static final String SPOOL_DIR = "logdrop_spool";
    private static final Object SPOOL_LOCK = new Object();
    private static final Object SCHEDULER_LOCK = new Object();
    private static ScheduledExecutorService scheduler;
    private static boolean schedulerStarted;
    // §REVIEW-1215 R042：行程啟動的回收只做一次（見 onProcessStart）。
    private static boolean startupReclaimed;

    private static OkHttpClient client;
    private static volatile boolean crashHandlerInstalled;
    private static volatile String devEndpointOverride;

    public static void setDevEndpointForTesting(String url) {
        if (url == null || url.isEmpty()) {
            devEndpointOverride = null;
            return;
        }
        if (url.startsWith("http://127.0.0.1") || url.startsWith("http://localhost")) {
            devEndpointOverride = url;
        }
    }

    private static String effectiveEndpoint() {
        String dev = devEndpointOverride;
        return (dev != null && dev.length() > 0) ? dev : ENDPOINT;
    }

    private LogDrop() {
    }

    public static final class Result {
        public final boolean ok;
        public final String code;
        public final String error;

        public Result(boolean ok, String code, String error) {
            this.ok = ok;
            this.code = code == null ? "" : code;
            this.error = error == null ? "" : error;
        }

        public static Result failure(String error) {
            return new Result(false, "", error);
        }
    }

    public static boolean isConfigured() {
        return ENDPOINT.length() > 0;
    }

    public static String consent(Context ctx) {
        String value = prefs(ctx).getString(PREF_CONSENT, "");
        if ("yes".equals(value) || "no".equals(value)) {
            return value;
        }
        return "";
    }

    public static void setConsent(Context ctx, boolean allow) {
        // §LOGDROP：apply() 若在程序被殺掉前沒寫完，下次又會再問一次。
        prefs(ctx).edit().putString(PREF_CONSENT, allow ? "yes" : "no").commit();
        Context app = ctx.getApplicationContext() != null ? ctx.getApplicationContext() : ctx;
        if (!allow) {
            clearSpool(app, "consent");
        } else {
            ensureScheduler(app);
        }
    }

    // 行程起來時呼叫。沒同意就清掉補送檔；有同意就收回死掉行程的認領，並排程補送。
    public static void onProcessStart(Context ctx) {
        if (ctx == null || !isConfigured()) {
            return;
        }
        Context app = ctx.getApplicationContext() != null ? ctx.getApplicationContext() : ctx;
        if (!isAutoEnabled(app)) {
            clearSpool(app, "consent");
        } else {
            synchronized (SPOOL_LOCK) {
                // §REVIEW-1215 R042：呼叫點是 PcView.onCreate，Activity 重建（離開串流再回來、轉向）會再進來一次。
                // 只有第一次是「行程啟動」：之後再回收，會把上一輪還在傳送中的 .claim.<自己pid> 當成 PID 重用
                // 改名回 ready，同一份報告被兩條執行緒同時認領／刪除。死行程的認領由 flushSpool 的
                // reclaim(ctx, false) 照常處理。
                if (!startupReclaimed) {
                    reclaim(app, true);
                    clearHolds(app);
                    startupReclaimed = true;
                }
            }
        }
        ensureScheduler(app);
    }

    public static boolean isAutoEnabled(Context ctx) {
        return isConfigured() && "yes".equals(consent(ctx));
    }

    public static String deviceSummary() {
        return deviceLabel();
    }

    // §LOGDROP：眼鏡的呼叫點維持 android-glasses，不經過這裡。
    public static String sourceFor(Context ctx) {
        if (QuestSupport.isQuest(ctx)) {
            return "android-quest";
        }
        return "android";
    }

    // §LOGDROP：沒有 Application 子類別。行程裡只包一層，並把原本的 handler 留在後面。
    public static void installCrashHandler(Context ctx) {
        if (ctx == null || crashHandlerInstalled) {
            return;
        }
        synchronized (LogDrop.class) {
            if (crashHandlerInstalled) {
                return;
            }
            final Context app = ctx.getApplicationContext();
            final Thread.UncaughtExceptionHandler previous = Thread.getDefaultUncaughtExceptionHandler();
            Thread.setDefaultUncaughtExceptionHandler(new Thread.UncaughtExceptionHandler() {
                @Override
                public void uncaughtException(Thread thread, Throwable error) {
                    writeCrashMarker(app, error);
                    if (previous != null) {
                        previous.uncaughtException(thread, error);
                    } else {
                        // 沒有上一層時把例外吃掉，這個行程會停在半死的狀態。
                        android.os.Process.killProcess(android.os.Process.myPid());
                        System.exit(10);
                    }
                }
            });
            crashHandlerInstalled = true;
        }
    }

    /**
     * 讀完就刪。呼叫端拿這段當 crash 報告；下一次啟動不該再送同一份。
     *
     * @return 沒有標記檔時是 null
     */
    public static String consumeCrashReport(Context ctx) {
        if (ctx == null) {
            return null;
        }
        File file = new File(ctx.getApplicationContext().getFilesDir(), CRASH_FILE);
        if (!file.isFile()) {
            return null;
        }
        byte[] buf = new byte[CRASH_BYTES];
        int n = 0;
        boolean unreadable = false;
        try {
            FileInputStream in = new FileInputStream(file);
            try {
                int read;
                while (n < buf.length && (read = in.read(buf, n, buf.length - n)) > 0) {
                    n += read;
                }
            } finally {
                in.close();
            }
        } catch (IOException error) {
            unreadable = true;
            Log.w(TAG, LOG + "crash marker unreadable");
        } finally {
            // 讀失敗也刪。壞檔留著的話，每次進主畫面都會再試一次。
            if (!file.delete()) {
                Log.w(TAG, LOG + "crash marker delete failed");
            }
        }
        if (unreadable) {
            return "crash marker unreadable";
        }
        String text = new String(buf, 0, n, StandardCharsets.UTF_8);
        // LD-005（2026-11-30）：標記檔刪不掉時，每次啟動都會再送同一份。標記裡有當機時間，雜湊相同＝同一次當機。
        String hash = sha1Hex(text);
        SharedPreferences preferences = prefs(ctx);
        if (hash.length() > 0 && hash.equals(preferences.getString(PREF_CRASH_LAST_HASH, ""))) {
            Log.i(TAG, LOG + "auto trigger=crash skipped duplicate");
            return null;
        }
        if (hash.length() > 0) {
            preferences.edit().putString(PREF_CRASH_LAST_HASH, hash).apply();
        }
        // 標記開頭的兩行（寫入時的版本、當機時間）不進報告本文；版本改成 `# content-version:`，deliverBuilt 再搬進檔頭。
        String version = "";
        while (text.startsWith(MARKER_VERSION_KEY) || text.startsWith(MARKER_TIME_KEY)) {
            int nl = text.indexOf('\n');
            String row = nl < 0 ? text : text.substring(0, nl);
            if (row.startsWith(MARKER_VERSION_KEY)) {
                version = cleanVersion(row.substring(MARKER_VERSION_KEY.length()));
            }
            text = nl < 0 ? "" : text.substring(nl + 1);
        }
        if (version.length() > 0) {
            text = CONTENT_VERSION_HEADER + version + "\n" + text;
        }
        return text;
    }

    // 版號只留數字與點
    private static String cleanVersion(String value) {
        StringBuilder out = new StringBuilder(16);
        for (int i = 0; i < value.length() && out.length() < 32; i++) {
            char c = value.charAt(i);
            if ((c >= '0' && c <= '9') || c == '.') {
                out.append(c);
            } else {
                break;
            }
        }
        return out.toString();
    }

    private static String findUploadHashCode(Context ctx, String hash) {
        String raw = prefs(ctx).getString(PREF_REPORT_UPLOAD_HASHES, "");
        if (raw == null || raw.length() == 0) {
            return null;
        }
        String prefix = hash + "|";
        String[] lines = raw.split("\n");
        for (String line : lines) {
            if (line.startsWith(prefix)) {
                return line.substring(prefix.length());
            }
        }
        return null;
    }

    private static void rememberUploadHash(Context ctx, String hash, String code) {
        if (hash == null || hash.length() == 0) {
            return;
        }
        String raw = prefs(ctx).getString(PREF_REPORT_UPLOAD_HASHES, "");
        StringBuilder out = new StringBuilder(512);
        int kept = 0;
        if (raw != null && raw.length() > 0) {
            String[] lines = raw.split("\n");
            for (String line : lines) {
                if (line.length() == 0 || line.startsWith(hash + "|")) {
                    continue;
                }
                // 只留最近 8 筆，避免設定無限成長。
                if (kept >= 7) {
                    continue;
                }
                out.append(line).append('\n');
                kept++;
            }
        }
        out.append(hash).append('|').append(code == null ? "" : code);
        prefs(ctx).edit().putString(PREF_REPORT_UPLOAD_HASHES, out.toString()).apply();
    }

    private static String sha1Hex(String text) {
        try {
            java.security.MessageDigest digest = java.security.MessageDigest.getInstance("SHA-1");
            byte[] raw = digest.digest(text.getBytes(StandardCharsets.UTF_8));
            StringBuilder out = new StringBuilder(raw.length * 2);
            for (byte b : raw) {
                out.append(String.format(Locale.US, "%02x", b & 0xff));
            }
            return out.toString();
        } catch (java.security.NoSuchAlgorithmException error) {
            return "";
        }
    }

    public static String installId(Context ctx) {
        synchronized (LogDrop.class) {
            SharedPreferences preferences = prefs(ctx);
            String existing = preferences.getString(PREF_INSTALL_ID, "");
            if (isInstallId(existing)) {
                return existing;
            }
            String created = newInstallId();
            preferences.edit().putString(PREF_INSTALL_ID, created).commit();
            return created;
        }
    }

    public static String lastSuccessCode(Context ctx) {
        String code = prefs(ctx).getString(PREF_LAST_CODE, "");
        return code == null ? "" : code;
    }

    public static long lastSuccessAt(Context ctx) {
        return prefs(ctx).getLong(PREF_LAST_AT, 0L);
    }

    public static Result upload(Context ctx, String source, String report, String note) {
        // §LOGDROP：診斷畫面是手動送出。trigger 用協定裡的 glasses-diag，才不會和自動上傳混成同一種。
        return upload(ctx, source, report, note, "glasses-diag");
    }

    public static Result upload(Context ctx, String source, String report, String note, String trigger) {
        return deliverBuilt(ctx, source, report, note, trigger, true);
    }

    public static void autoUploadAsync(Context appCtx, String source, String trigger, String report) {
        if (appCtx == null || !isAutoEnabled(appCtx)) {
            return;
        }
        final Context app = appCtx.getApplicationContext();
        final String sourceText = source == null ? "" : source;
        final String triggerText = trigger == null ? "" : trigger;
        final String reportText = report == null ? "" : report;
        String block = reserve(app, triggerText);
        if ("defer".equals(block)) {
            // 第 4 次起只寫進 spool。不要在這條路徑 POST，也不要立刻補送。
            new Thread(new Runnable() {
                @Override
                public void run() {
                    try {
                        deliverBuilt(app, sourceText, reportText, "", triggerText, false);
                    } catch (RuntimeException error) {
                        Log.w(TAG, LOG + "auto trigger=" + safeToken(triggerText) + " error=exception", error);
                    }
                }
            }, "viple-logdrop").start();
            return;
        }
        if (block != null) {
            // §LOGDROP：同一個狀況短時間結束兩次、或當天已經送滿，都不要再打收件端。
            Log.i(TAG, LOG + "auto trigger=" + safeToken(triggerText) + " skipped " + block);
            if ("session-end".equals(triggerText)) {
                flushSoon(app);
            }
            return;
        }
        new Thread(new Runnable() {
            @Override
            public void run() {
                try {
                    Result result = upload(app, sourceText, reportText, "", triggerText);
                    if (result.ok) {
                        Log.i(TAG, LOG + "auto trigger=" + safeToken(triggerText) + " ok code=" + result.code);
                    } else {
                        Log.w(TAG, LOG + "auto trigger=" + safeToken(triggerText) + " error=" + result.error);
                    }
                } catch (RuntimeException error) {
                    Log.w(TAG, LOG + "auto trigger=" + safeToken(triggerText) + " error=exception", error);
                }
            }
        }, "viple-logdrop").start();
        if ("session-end".equals(triggerText)) {
            flushSoon(app);
        }
    }

    // §LOGDROP：當機當下不能做網路。檔案要在系統收掉行程前寫進磁碟，下次啟動才讀。
    private static void writeCrashMarker(Context app, Throwable error) {
        if (app == null || error == null) {
            return;
        }
        try {
            // LD-005：記下寫標記時的版本與時間。下次啟動可能已經更新成新版，上傳欄位的 app_version 是新版；
            // 時間讓兩次堆疊相同的當機雜湊不同，去重只擋「同一個標記被送兩次」。
            String head = MARKER_VERSION_KEY + BuildConfig.VERSION_NAME + "\n"
                    + MARKER_TIME_KEY + System.currentTimeMillis() + "\n";
            byte[] raw = (head + crashText(error)).getBytes(StandardCharsets.UTF_8);
            int n = raw.length;
            if (n > CRASH_BYTES) {
                n = CRASH_BYTES;
                // 裁在 UTF-8 續碼中間，下次讀出來會壞掉。
                while (n > 0 && (raw[n - 1] & 0xC0) == 0x80) {
                    n--;
                }
                // §REVIEW-1215 R042：退完續碼後，位元組尾端若還停在 lead byte（0xC0-0xFF），
                // 它的後續位元組都被截掉了，留下的半個字元解碼時還是 U+FFFD；一起退掉。
                if (n > 0 && (raw[n - 1] & 0xC0) == 0xC0) {
                    n--;
                }
            }
            File file = new File(app.getFilesDir(), CRASH_FILE);
            FileOutputStream out = new FileOutputStream(file);
            try {
                out.write(raw, 0, n);
                out.flush();
                out.getFD().sync();
            } finally {
                out.close();
            }
        } catch (Throwable ignored) {
            // 這裡再丟出去會蓋掉原本的當機，上一層 handler 就跑不到。
        }
    }

    private static String crashText(Throwable error) {
        StringBuilder out = new StringBuilder(2048);
        Throwable current = error;
        int depth = 0;
        while (current != null && depth < 4 && out.length() < CRASH_BYTES) {
            if (depth > 0) {
                out.append("Caused by: ");
            }
            out.append(current.getClass().getName());
            String message = current.getMessage();
            if (message != null && message.length() > 0) {
                // 訊息太長會把 stack 擠出 8 KB。
                int keep = Math.min(message.length(), 500);
                out.append(": ").append(message, 0, keep);
            }
            out.append('\n');
            StackTraceElement[] frames = current.getStackTrace();
            if (frames != null) {
                for (int i = 0; i < frames.length && out.length() < CRASH_BYTES; i++) {
                    out.append("  at ").append(frames[i].toString()).append('\n');
                }
            }
            current = current.getCause();
            depth++;
        }
        return out.toString();
    }

    private static Result post(Context ctx, JSONObject json) throws IOException {
        RequestBody body = RequestBody.create(
                json.toString(),
                MediaType.parse("application/json; charset=utf-8"));
        Request request = new Request.Builder()
                .url(effectiveEndpoint())
                .post(body)
                .build();
        Response response = client().newCall(request).execute();
        try {
            ResponseBody responseBody = response.body();
            String raw = responseBody == null ? "" : responseBody.string();
            Result result = interpret(response.code(), raw);
            if (result.ok) {
                // §LOGDROP：設定頁的「最近一次」包含手動上傳，不然按了按鈕卻沒有代碼可對。
                noteSuccess(ctx, result.code);
            }
            return result;
        } finally {
            response.close();
        }
    }

    private static Result interpret(int status, String raw) {
        String body = raw == null ? "" : raw.trim();
        if (body.length() == 0) {
            if (status < 200 || status >= 300) {
                Log.w(TAG, LOG + "http_" + status);
                return failure("http_" + status);
            }
            logBad(status, raw);
            return failure("bad_response");
        }
        JSONObject json;
        try {
            json = new JSONObject(body);
        } catch (JSONException error) {
            logBad(status, raw);
            return failure("bad_response");
        }
        Object okValue = json.opt("ok");
        if (!(okValue instanceof Boolean)) {
            return incomplete(status, raw);
        }
        if ((Boolean) okValue) {
            if (!json.has("code") || json.isNull("code")) {
                return incomplete(status, raw);
            }
            String code = clip(json.optString("code", ""), 64);
            if (code.length() == 0) {
                return incomplete(status, raw);
            }
            return new Result(true, code, "");
        }
        if (!json.has("error") || json.isNull("error")) {
            return incomplete(status, raw);
        }
        String error = clip(json.optString("error", ""), 200);
        if (error.length() == 0) {
            return incomplete(status, raw);
        }
        return failure(error);
    }

    private static Result incomplete(int status, String raw) {
        if (status < 200 || status >= 300) {
            Log.w(TAG, LOG + "http_" + status);
            return failure("http_" + status);
        }
        logBad(status, raw);
        return failure("bad_response");
    }

    private static void logBad(int status, String raw) {
        String body = raw == null ? "" : raw;
        if (body.length() > 200) {
            body = body.substring(0, 200);
        }
        body = body.replace('\n', ' ').replace('\r', ' ');
        Log.w(TAG, LOG + "bad_response http=" + status + " body=" + body);
    }

    private static Result failure(String error) {
        return new Result(false, "", error == null ? "" : error);
    }

    private static void noteSuccess(Context ctx, String code) {
        synchronized (LogDrop.class) {
            prefs(ctx).edit()
                    .putString(PREF_LAST_CODE, code)
                    .putLong(PREF_LAST_AT, System.currentTimeMillis())
                    .commit();
        }
    }

    private static String reserve(Context ctx, String trigger) {
        synchronized (LogDrop.class) {
            SharedPreferences preferences = prefs(ctx);
            long now = System.currentTimeMillis();
            if ("crash".equals(trigger)) {
                // 時戳寫在偏好設定：當掉會重開行程。兩個行程同時寫可能少算，最多多一次即時送出。
                // crash 不加每日次數，也不寫這種 trigger 的間隔。
                ArrayList<Long> stamps = loadCrashStamps(preferences);
                int already = LogDropPolicy.crashesInWindow(stamps, now);
                String decision = LogDropPolicy.admitAuto("crash", now, 0L, 0L, 0, 1, already);
                saveCrashStamps(preferences, LogDropPolicy.noteCrash(stamps, now));
                if ("defer".equals(decision)) {
                    return "defer";
                }
                return null;
            }
            String key = PREF_TRIGGER_PREFIX + safeToken(trigger);
            long last = preferences.getLong(key, 0L);
            String day = localDay(now);
            int count = day.equals(preferences.getString(PREF_DAY, ""))
                    ? preferences.getInt(PREF_DAY_COUNT, 0)
                    : 0;
            String decision = LogDropPolicy.admitAuto(trigger, now, last, TRIGGER_GAP_MS, count, DAILY_LIMIT, 0);
            if (!"send".equals(decision)) {
                return decision;
            }
            // §LOGDROP：網路失敗若把次數退回，背景會一直重送。決定送出時就扣。一般報告才扣。
            preferences.edit()
                    .putLong(key, now)
                    .putString(PREF_DAY, day)
                    .putInt(PREF_DAY_COUNT, count + 1)
                    .commit();
            return null;
        }
    }

    private static String localDay(long nowMs) {
        SimpleDateFormat format = new SimpleDateFormat("yyyy-MM-dd", Locale.US);
        format.setTimeZone(TimeZone.getDefault());
        return format.format(new Date(nowMs));
    }

    private static String safeToken(String value) {
        if (value == null || value.length() == 0) {
            return "";
        }
        StringBuilder out = new StringBuilder(Math.min(value.length(), 32));
        for (int i = 0; i < value.length() && out.length() < 32; i++) {
            char c = value.charAt(i);
            if ((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '-') {
                out.append(c);
            }
        }
        return out.toString();
    }

    private static boolean isInstallId(String value) {
        if (value == null || value.length() != INSTALL_ID_LENGTH) {
            return false;
        }
        for (int i = 0; i < value.length(); i++) {
            if (ALPHABET.indexOf(value.charAt(i)) < 0) {
                return false;
            }
        }
        return true;
    }

    private static String newInstallId() {
        SecureRandom random = new SecureRandom();
        char[] out = new char[INSTALL_ID_LENGTH];
        for (int i = 0; i < out.length; i++) {
            out[i] = ALPHABET.charAt(random.nextInt(ALPHABET.length()));
        }
        return new String(out);
    }

    private static List<String> computerNames(Context ctx) {
        ArrayList<String> names = new ArrayList<String>();
        ComputerDatabaseManager database = null;
        try {
            // §LOGDROP：已存主機的名稱會出現在連線 log。讀不到資料庫就只靠 IP／MAC 規則。
            database = new ComputerDatabaseManager(ctx.getApplicationContext());
            List<ComputerDetails> computers = database.getAllComputers();
            for (int i = 0; i < computers.size(); i++) {
                ComputerDetails details = computers.get(i);
                if (details != null && details.name != null) {
                    names.add(details.name);
                }
            }
        } catch (RuntimeException error) {
            Log.w(TAG, LOG + "computer names unavailable");
        } finally {
            if (database != null) {
                try {
                    database.close();
                } catch (RuntimeException error) {
                    Log.w(TAG, LOG + "computer database close failed");
                }
            }
        }
        return names;
    }

    private static String deviceLabel() {
        String manufacturer = Build.MANUFACTURER == null ? "" : Build.MANUFACTURER;
        String model = Build.MODEL == null ? "" : Build.MODEL;
        String release = Build.VERSION.RELEASE == null ? "" : Build.VERSION.RELEASE;
        // §LOGDROP-1127：補 OS build（Build.ID）。這不是序號，也不能用來追到單一裝置。
        String id = Build.ID == null ? "" : Build.ID;
        String label = manufacturer + " " + model + " / Android " + release;
        if (id.length() > 0) {
            label += " (" + id + ")";
        }
        return clip(label, 200);
    }

    // §STREAM-ID：遮完之後才掃 [VIPLE-STREAM-ID]。本文才算數；已有的 `# streams:` 換掉。沒有就不加這一行。
    private static boolean streamIdChar(char c) {
        if (c >= '2' && c <= '9') {
            return true;
        }
        return c >= 'A' && c <= 'Z' && c != 'I' && c != 'O';
    }

    private static boolean streamIdAt(String text, int at) {
        if (text == null || at < 0 || at + 12 > text.length()) {
            return false;
        }
        for (int k = 0; k < 12; k++) {
            if (!streamIdChar(text.charAt(at + k))) {
                return false;
            }
        }
        return at + 12 == text.length() || !streamIdChar(text.charAt(at + 12));
    }

    private static String withStreamsLine(String text) {
        if (text == null || text.length() == 0) {
            return text;
        }
        boolean trailingNl = text.charAt(text.length() - 1) == '\n';
        ArrayList<String> rows = new ArrayList<String>();
        for (int i = 0; i < text.length();) {
            int eol = text.indexOf('\n', i);
            int end = eol < 0 ? text.length() : eol;
            String raw = text.substring(i, end);
            if (raw.endsWith("\r")) {
                raw = raw.substring(0, raw.length() - 1);
            }
            rows.add(raw);
            if (eol < 0) {
                break;
            }
            i = eol + 1;
            if (i == text.length()) {
                break;
            }
        }
        ArrayList<String> ids = new ArrayList<String>();
        for (int r = 0; r < rows.size(); r++) {
            String row = rows.get(r);
            if (row.indexOf("[VIPLE-STREAM-ID]") < 0) {
                continue;
            }
            int p = 0;
            while (p < row.length()) {
                int at = row.indexOf("id=", p);
                if (at < 0) {
                    break;
                }
                if (streamIdAt(row, at + 3) && ids.size() < 32) {
                    String id = row.substring(at + 3, at + 15);
                    if (!ids.contains(id)) {
                        ids.add(id);
                    }
                }
                p = at + 3;
            }
        }
        ArrayList<String> kept = new ArrayList<String>();
        int headerEnd = 0;
        boolean inHeader = true;
        boolean dropped = false;
        for (int r = 0; r < rows.size(); r++) {
            String row = rows.get(r);
            if (inHeader && row.startsWith("# streams:")) {
                dropped = true;
                continue;
            }
            if (inHeader && (row.startsWith("# summary:") || row.startsWith("# exit:")
                    || row.startsWith("# content-version:") || row.startsWith("# retry:"))) {
                kept.add(row);
                headerEnd = kept.size();
                continue;
            }
            inHeader = false;
            kept.add(row);
        }
        if (ids.isEmpty() && !dropped) {
            return text;
        }
        if (!ids.isEmpty()) {
            StringBuilder line = new StringBuilder("# streams: ");
            for (int i = 0; i < ids.size(); i++) {
                if (i > 0) {
                    line.append(',');
                }
                line.append(ids.get(i));
            }
            kept.add(headerEnd, line.toString());
        }
        StringBuilder out = new StringBuilder(text.length() + 64);
        for (int n = 0; n < kept.size(); n++) {
            if (n != 0) {
                out.append('\n');
            }
            out.append(kept.get(n));
        }
        if (trailingNl) {
            out.append('\n');
        }
        return out.toString();
    }

    // §LOGDROP-1127：`# summary:` 與 `# exit:` 加在 payload 最前面，之後跟本文一起遮。
    // session-end 的報告第一行已經是 `duration_ms=… resolution=… fps=… codec=…`，直接沿用；
    // 其他內容拿不到就不寫（不為了摘要多掃一次報告）。
    private static String payloadHeader(String report, String logcat, String trigger) {
        StringBuilder out = new StringBuilder(320);
        if ("session-end".equals(trigger) || "crash".equals(trigger)) {
            StringBuilder summary = new StringBuilder(280);
            if ("session-end".equals(trigger)) {
                summary.append("sessions=1");
            }
            String first = firstNonEmptyLine(report);
            if (first.length() > 0) {
                if (summary.length() > 0) {
                    summary.append(' ');
                }
                summary.append(first);
            }
            double avgFps = averageFps(logcat);
            if (avgFps > 0.0) {
                if (summary.length() > 0) {
                    summary.append(' ');
                }
                summary.append("avgFps=").append(String.format(Locale.US, "%.1f", avgFps));
            }
            if (summary.length() > 0) {
                out.append("# summary: ").append(clip(summary.toString(), 300)).append('\n');
            }
        }
        if ("crash".equals(trigger)) {
            // §LOGDROP-1127：crash 觸發代表上次寫了當機標記；標記檔只有崩潰處理常式會寫。
            out.append("# exit: exception\n");
        }
        return out.toString();
    }

    private static String firstNonEmptyLine(String report) {
        if (report == null) {
            return "";
        }
        int start = 0;
        while (start < report.length()) {
            int end = report.indexOf('\n', start);
            if (end < 0) {
                end = report.length();
            }
            String line = report.substring(start, end).trim();
            if (line.length() > 0) {
                return clip(line.replace('\r', ' ').replace('\t', ' '), 280);
            }
            start = end + 1;
        }
        return "";
    }

    private static double averageFps(String logcat) {
        if (logcat == null || logcat.length() == 0) {
            return 0.0;
        }
        double sum = 0.0;
        int count = 0;
        int pos = 0;
        // §REVIEW-1215 SV-R042：marker 位置留到迴圈外，落在 pos 之前才重找、找不到就結束；原本每一行都從行首掃到
        // 字串結尾（沒有 2D-PERF 行的 4 MB 當機報告是行數 × 剩餘長度）。結果與原本相同。
        int marker = logcat.indexOf("[VIPLE-2D-PERF]");
        while (pos < logcat.length()) {
            int end = logcat.indexOf('\n', pos);
            if (end < 0) {
                end = logcat.length();
            }
            if (marker >= 0 && marker < pos) {
                marker = logcat.indexOf("[VIPLE-2D-PERF]", pos);
            }
            if (marker < 0) {
                break;
            }
            if (marker < end) {
                int fpsAt = logcat.indexOf("fps=", marker);
                if (fpsAt >= 0 && fpsAt < end) {
                    int e = fpsAt + 4;
                    while (e < end && (Character.isDigit(logcat.charAt(e)) || logcat.charAt(e) == '.')) {
                        e++;
                    }
                    try {
                        double value = Double.parseDouble(logcat.substring(fpsAt + 4, e));
                        if (value > 0.0) {
                            sum += value;
                            count++;
                        }
                    } catch (NumberFormatException ignored) {
                    }
                }
            }
            if (end >= logcat.length()) {
                break;
            }
            pos = end + 1;
        }
        return count > 0 ? sum / count : 0.0;
    }

    // §LOGDROP-HDR（2026-11-26）：logcat 是整個行程，檔頭數字只屬於剛結束的那一場。用裝置本地時間，才對得上 logcat 的時鐘。
    /** §LOGDROP-REC：錄製端（LogcatRecorder）用同一套過濾規則。 */
    static boolean keepLogcatLine(String line, boolean previousKept) {
        return shouldKeepLogcatLine(line, previousKept);
    }

    public static String sessionEndStamp() {
        SimpleDateFormat format = new SimpleDateFormat("yyyy-MM-dd'T'HH:mm:ssZ", Locale.US);
        format.setTimeZone(TimeZone.getDefault());
        return format.format(new Date());
    }

    private static String combine(String report, String logcat) {
        String head = report == null ? "" : report;
        String tail = logcat == null ? "" : logcat;
        StringBuilder out = new StringBuilder(head.length() + tail.length() + 24);
        out.append(head);
        if (head.length() > 0 && !head.endsWith("\n")) {
            out.append('\n');
        }
        out.append("----- logcat -----\n");
        out.append(tail);
        return out.toString();
    }

    private static String gzipBase64(String text) throws IOException {
        ByteArrayOutputStream raw = new ByteArrayOutputStream();
        GZIPOutputStream gzip = new GZIPOutputStream(raw);
        try {
            gzip.write(text.getBytes(StandardCharsets.UTF_8));
        } finally {
            gzip.close();
        }
        return Base64.encodeToString(raw.toByteArray(), Base64.NO_WRAP);
    }

    private static String readOwnLogcat(int limit) {
        java.lang.Process process = null;
        try {
            process = Runtime.getRuntime().exec(new String[] {
                    "logcat", "-d", "-v", "threadtime", "--pid=" + android.os.Process.myPid()
            });
            ByteTail tail = readTail(process.getInputStream(), process, LOGCAT_TIMEOUT_MS, limit);
            String text = new String(tail.toArray(), StandardCharsets.UTF_8);
            if (tail.truncated()) {
                // §LOGDROP：切在擷取上限邊界可能切到半個字或半行，從下一個換行才是完整的一行。
                int newline = text.indexOf('\n');
                if (newline >= 0 && newline + 1 < text.length()) {
                    text = text.substring(newline + 1);
                }
            }
            // §LOGDROP-1127：上傳前先濾掉系統噪音（MIUIInput、VRI[、SurfaceView、OpenGLRenderer…），
            // 單檔最大者 74% 都是這些行。
            return filterLogcat(text);
        } catch (Exception error) {
            Log.w(TAG, LOG + "logcat failed " + error.getClass().getSimpleName());
            return "[VIPLE-LOGDROP] logcat unavailable\n";
        } finally {
            if (process != null) {
                process.destroy();
            }
        }
    }

    // §LOGDROP-1127：只留看得懂事故的 tag。未知 tag 仍留 E/F（錯誤通常量少且關鍵），
    // 續行（堆疊）跟著上一行決定去留。
    private static boolean shouldKeepLogcatLine(String line, boolean previousKept) {
        if (line.length() == 0) {
            return false;
        }
        // threadtime：`MM-DD HH:MM:SS.mmm  PID  TID L TAG: 訊息`
        int p = 0;
        for (int field = 0; field < 4; field++) {
            while (p < line.length() && line.charAt(p) == ' ') {
                p++;
            }
            int start = p;
            while (p < line.length() && line.charAt(p) != ' ') {
                p++;
            }
            if (p == start) {
                return previousKept;
            }
        }
        while (p < line.length() && line.charAt(p) == ' ') {
            p++;
        }
        if (p >= line.length()) {
            return previousKept;
        }
        char level = line.charAt(p);
        if ("VDIWEFA".indexOf(level) < 0) {
            return previousKept;
        }
        p++;
        if (p >= line.length() || line.charAt(p) != ' ') {
            return previousKept;
        }
        while (p < line.length() && line.charAt(p) == ' ') {
            p++;
        }
        int colon = line.indexOf(':', p);
        if (colon < 0) {
            return previousKept;
        }
        String tag = line.substring(p, colon);
        if (tag.length() == 0 || tag.indexOf(' ') >= 0) {
            return previousKept;
        }
        String message = line.substring(colon + 1);

        if (isAppLogTag(tag) || isCrashLogLine(line)) {
            return true;
        }
        if (level == 'E' || level == 'F' || level == 'A') {
            return true;
        }
        if ("AndroidRuntime".equals(tag) || "DEBUG".equals(tag) || "libc".equals(tag)) {
            return true;
        }
        // §LOGDROP-1127：MediaCodec 只留錯誤與統計行；設定類的每幀一行全丟。
        if ("MediaCodec".equals(tag) || "CCodec".equals(tag) || "CCodecBufferChannel".equals(tag)) {
            if (level == 'I' && isRoutineDecoderStats(line, message)) {
                return false;
            }
            return level == 'W'
                    || message.contains("Stats")
                    || message.contains("Drop")
                    || message.contains("dropped")
                    || message.contains("Error");
        }
        if (tag.startsWith("Audio")) {
            return true;
        }
        return isNetworkLogTag(tag);
    }

    /**
     * §LOGHYG-ANDROID-STATS：小米的系統每 5 秒印一行解碼器統計（`[video-debug-dec] state 6 Stats 5001ms:…`），
     * 占 Android 報告將近兩成。沒有丟幀、也有在輸出的只留每分鐘開頭 5 秒內的那一行；有丟幀或停住的全部保留。
     * 只看這一行自己（不記上一行），錄製中與結束時各過濾一次才會得到同樣的內容，LogcatMerge 才接得起來。
     */
    private static boolean isRoutineDecoderStats(String line, String message) {
        if (!message.contains("[video-debug-dec]") || !message.contains(",Drop:0,")
                || message.contains(",Render:0(") || message.contains(",DQout:0/")) {
            return false;
        }
        // threadtime 的時間是 HH:MM:SS.mmm，秒數在第二個冒號後面
        int colon = line.indexOf(':');
        colon = colon < 0 ? -1 : line.indexOf(':', colon + 1);
        if (colon < 0 || colon + 2 >= line.length()) {
            return false;
        }
        char tens = line.charAt(colon + 1);
        char ones = line.charAt(colon + 2);
        return !(tens == '0' && ones >= '0' && ones <= '4');
    }

    private static boolean isAppLogTag(String tag) {
        return tag.startsWith("VIPLE")
                || tag.startsWith("Viple")
                || tag.startsWith("viple")
                || tag.startsWith("com.limelight")
                || "FRUC".equals(tag)
                || "VKBE".equals(tag)
                || "FrucDump".equals(tag)
                || "RelayClient".equals(tag)
                || "RelayTunnel".equals(tag)
                || "RelayTls".equals(tag)
                || "LimeLog".equals(tag)
                || "Moonlight".equals(tag)
                // moonlight-core 的原生日誌（影像／音訊／控制通道）固定用這個 tag，且全是 INFO。
                || "moonlight-common-c".equals(tag)
                || "EvdevReader".equals(tag)
                || "System.err".equals(tag)
                || "System.out".equals(tag);
    }

    // §LOGDROP-1127：Wi-Fi 相關的系統 tag 量不大，但網路問題只能靠它判斷。
    private static boolean isNetworkLogTag(String tag) {
        return "wpa_supplicant".equals(tag)
                || "WifiService".equals(tag)
                || "WifiManager".equals(tag)
                || "WifiHAL".equals(tag)
                || "WifiVendorHal".equals(tag)
                || "wifi_hal".equals(tag)
                || "WifiStateMachine".equals(tag)
                || "WifiClientModeImpl".equals(tag)
                || "ConnectivityService".equals(tag)
                || "NetworkStats".equals(tag)
                || "DnsManager".equals(tag);
    }

    private static boolean isCrashLogLine(String line) {
        return line.contains("FATAL EXCEPTION")
                || line.contains("Fatal signal")
                || line.contains("*** *** ***")
                || line.contains("backtrace:")
                || line.contains("Abort message")
                || line.contains("ANR in ")
                || line.contains("signal 11")
                || line.contains("SIGSEGV")
                || line.contains("tombstone");
    }

    private static String filterLogcat(String text) {
        if (text == null || text.length() == 0) {
            return "";
        }
        StringBuilder out = new StringBuilder(text.length() / 2 + 64);
        int pos = 0;
        boolean previousKept = false;
        while (pos <= text.length()) {
            int newline = text.indexOf('\n', pos);
            int end = newline < 0 ? text.length() : newline;
            String line = text.substring(pos, end);
            boolean keep = shouldKeepLogcatLine(line, previousKept);
            if (keep) {
                out.append(line).append('\n');
            }
            previousKept = keep;
            if (newline < 0) {
                break;
            }
            pos = newline + 1;
        }
        return out.toString();
    }

    // §LOGDROP：Android 上行程輸出的 available() 常常是 0，用它判斷會空等到逾時。
    private static ByteTail readTail(final InputStream in, final java.lang.Process process, long timeoutMs, int limit) {
        final ByteTail tail = new ByteTail(limit);
        final InputStream err = process.getErrorStream();
        Thread reader = new Thread(new Runnable() {
            @Override
            public void run() {
                byte[] chunk = new byte[8192];
                try {
                    int n;
                    while ((n = in.read(chunk)) >= 0) {
                        if (n > 0) {
                            tail.add(chunk, n);
                        }
                    }
                } catch (IOException ignored) {
                    // §LOGDROP：逾時關掉行程時，阻塞的 read 會在這裡結束。
                }
            }
        }, "viple-logdrop-logcat");
        reader.setDaemon(true);
        Thread errReader = new Thread(new Runnable() {
            @Override
            public void run() {
                byte[] chunk = new byte[1024];
                try {
                    // §LOGDROP：不把 stderr 讀掉的話，緩衝寫滿時 logcat 會停住。
                    while (err.read(chunk) >= 0) {
                    }
                } catch (IOException ignored) {
                }
            }
        }, "viple-logdrop-logcat-err");
        errReader.setDaemon(true);
        reader.start();
        errReader.start();
        long deadline = SystemClock.elapsedRealtime() + timeoutMs;
        try {
            while (reader.isAlive()) {
                long left = deadline - SystemClock.elapsedRealtime();
                if (left <= 0L) {
                    Log.w(TAG, LOG + "logcat read timed out");
                    process.destroy();
                    break;
                }
                reader.join(Math.min(left, 200L));
            }
        } catch (InterruptedException interrupted) {
            Thread.currentThread().interrupt();
            process.destroy();
        }
        try {
            reader.join(500L);
        } catch (InterruptedException interrupted) {
            Thread.currentThread().interrupt();
        }
        return tail;
    }

    private static OkHttpClient client() {
        OkHttpClient current = client;
        if (current != null) {
            return current;
        }
        synchronized (LogDrop.class) {
            if (client == null) {
                // §LOGDROP：Apps Script 的 doPost 先回 302。OkHttp 跟隨轉址時會把 POST 改成 GET，才能拿到 JSON。
                // §LOGDROP：預設寫入逾時 10 秒，logcat 壓完仍可能超過，慢速網路會被切掉。
                // §LOGDROP：收件端一收到就計次。連線失敗又自動重送，同一份報告會變成兩筆。
                client = new OkHttpClient.Builder()
                        .connectTimeout(20, TimeUnit.SECONDS)
                        .readTimeout(120, TimeUnit.SECONDS)
                        .writeTimeout(120, TimeUnit.SECONDS)
                        .followRedirects(true)
                        .followSslRedirects(true)
                        .retryOnConnectionFailure(false)
                        .build();
            }
            return client;
        }
    }

    private static SharedPreferences prefs(Context ctx) {
        return PreferenceManager.getDefaultSharedPreferences(ctx);
    }

    private static String clip(String value, int max) {
        if (value == null || value.length() == 0) {
            return "";
        }
        if (value.length() <= max) {
            return value;
        }
        int end = max;
        // §LOGDROP：裁在代理對中間，收件端的 JSON 會壞掉。
        if (end > 0 && Character.isHighSurrogate(value.charAt(end - 1))) {
            end--;
        }
        return value.substring(0, end);
    }

    private static Result deliverBuilt(Context ctx, String source, String report, String note, String trigger, boolean sendNow) {
        if (Looper.getMainLooper() != null && Looper.getMainLooper().isCurrentThread()) {
            // §LOGDROP：讀 logcat 和上傳都不能卡住畫面。
            throw new IllegalStateException("upload must not run on the main thread");
        }
        if (!isConfigured()) {
            Log.i(TAG, LOG + "upload skipped endpoint empty");
            return failure("disabled");
        }
        try {
            // §LOGDROP-1127：串流結束只留最後 512 KB；logcat 量最大，報告本文很小。
            final boolean sessionEnd = "session-end".equals(trigger);
            String endLogcat = readOwnLogcat(sessionEnd ? SESSION_END_LOGCAT_LIMIT : LOGCAT_LIMIT);
            if (sessionEnd) {
                // §LOGDROP-REC：系統緩衝區只留最後幾分鐘；整場錄在檔案裡的接在前面，重疊的部分只留一份。
                endLogcat = LogcatMerge.merge(LogcatRecorder.stopAndRead(), endLogcat);
            } else if ("crash".equals(trigger)) {
                // §LOGDROP-REC：當掉那個行程錄下的檔案還在磁碟上；這個行程的 logcat 看不到當機前的事
                String leftover = LogcatRecorder.readLeftover(ctx);
                if (leftover.length() > 0) {
                    endLogcat = leftover + "[VIPLE-LOGDROP] above: recorded by the crashed process; below: this process\n" + endLogcat;
                }
            }
            final String logcat = endLogcat;
            // LD-005：當機標記帶來的 `# content-version:`（當機那個行程的版本）搬到檔頭，不當成報告第一行（那是摘要用的）。
            String contentVersionLine = "";
            if ("crash".equals(trigger) && report != null && report.startsWith(CONTENT_VERSION_HEADER)) {
                int nl = report.indexOf('\n');
                contentVersionLine = (nl < 0 ? report : report.substring(0, nl)) + "\n";
                report = nl < 0 ? "" : report.substring(nl + 1);
            }
            String body = combine(report, logcat);
            final String prefix = payloadHeader(report, logcat, trigger) + contentVersionLine;
            if (prefix.length() > 0) {
                body = prefix + body;
            }
            // §STREAM-ID：編號從遮完的本文抽出。遮罩會跳過 [VIPLE-STREAM-ID] 與 `# streams:` 裡的編號。
            String redacted = withStreamsLine(LogRedactor.redact(body, computerNames(ctx)));
            // §VIPLE-REPORT-ABUSE：問題回報的手動上傳沿用既有 SHA-1 去重。同一份（遮罩後）
            // 內容送過就不再打收件端，直接把當時的代碼帶回 issue。大小上限沿用 logdrop 的
            // 4 MB 尾端擷取（session-end 512 KB），且只讀本程式 pid 的 logcat。
            // §REVIEW-1215 SV-R042：不修——redacted 含每次重讀的 logcat（每行有時間戳），雜湊幾乎不會命中，這個去重
            // 實際上沒有作用、只剩頻率限制擋著（成立）。改成只雜湊描述＋報告本文的話，使用者重現問題後帶新 log
            // 用同一段描述再送會被當成重複而不送，收件端少一份有用的 log；要不要加時間窗由使用者決定。
            String manualHash = "";
            if ("manual".equals(trigger)) {
                manualHash = sha1Hex(redacted);
                if (manualHash.length() > 0) {
                    String priorCode = findUploadHashCode(ctx, manualHash);
                    if (priorCode != null) {
                        Log.i(TAG, LOG + "upload skipped duplicate");
                        return new Result(true, priorCode.length() > 0
                                ? priorCode : lastSuccessCode(ctx), "");
                    }
                }
            }
            long now = System.currentTimeMillis();
            SpoolMeta meta = new SpoolMeta();
            meta.trigger = trigger == null ? "" : trigger;
            meta.createdMs = now;
            meta.created = isoUtc(now);
            meta.nextMs = now;
            meta.appVersion = clip(BuildConfig.VERSION_NAME, 64);
            // §LOGDROP：Build.SERIAL 要特權權限，而且和匿名 ID 對得起來，所以不讀。
            meta.device = deviceLabel();
            meta.installId = installId(ctx);
            meta.source = source == null ? "" : source;
            // §REVIEW-1213 M10：note 是使用者自由輸入的欄位，上傳說明承諾「IP 等資料會先隱藏」，
            // 原本只裁長度、原樣送出。跟本文用同一套遮罩（IP、MAC、email、電腦名稱），先遮再裁。
            meta.note = clip(note == null ? null : LogRedactor.redact(note, computerNames(ctx)), NOTE_LIMIT);
            meta.encoding = "gzip-base64";
            // 先壓再存。補送時解開插一行，不再讀 logcat，也不再遮一次。
            meta.payload = gzipBase64(redacted);
            if (!sendNow) {
                if (!isAutoEnabled(ctx)) {
                    Log.i(TAG, LOG + "auto trigger=" + safeToken(meta.trigger) + " skipped disabled");
                    return failure("disabled");
                }
                StoredSpool stored = writeSpool(ctx, meta, false);
                if (stored != null && stored.ok && stored.kept) {
                    Log.i(TAG, LOG + "spooled code=- trigger=" + logToken(meta.trigger)
                            + " bytes=" + stored.bytes + " reason=crash_burst");
                }
                return failure("deferred");
            }
            StoredSpool stored = writeSpool(ctx, meta, true);
            Result result;
            try {
                result = post(ctx, wireJson(meta));
            } catch (IOException error) {
                Log.w(TAG, LOG + "network " + error.getClass().getSimpleName());
                result = failure("network");
            } catch (IllegalArgumentException error) {
                // §LOGDROP：網址不合法時 OkHttp 在送出前就丟這個，測試者看到的是連不上。
                Log.w(TAG, LOG + "network " + error.getClass().getSimpleName());
                result = failure("network");
            }
            if (result.ok && manualHash.length() > 0) {
                rememberUploadHash(ctx, manualHash, result.code);
            }
            finishDelivery(ctx, stored, meta, result);
            return result;
        } catch (JSONException error) {
            Log.w(TAG, LOG + "json build failed");
            return failure("bad_response");
        } catch (IOException error) {
            Log.w(TAG, LOG + "network " + error.getClass().getSimpleName());
            return failure("network");
        } catch (IllegalArgumentException error) {
            Log.w(TAG, LOG + "network " + error.getClass().getSimpleName());
            return failure("network");
        }
    }

    private static final class SpoolMeta {
        String trigger = "";
        String created = "";
        long createdMs;
        String appVersion = "";
        String note = "";
        int attempts;
        long nextMs;
        boolean hold;
        String source = "";
        String device = "";
        String installId = "";
        String encoding = "gzip-base64";
        String payload = "";
    }

    private static final class StoredSpool {
        boolean ok;
        boolean kept = true;
        File claim;
        File ready;
        String stem = "";
        long bytes;
    }

    private static final class SpoolJob {
        StoredSpool stored;
        SpoolMeta meta;
    }

    private static final class ListedSpool {
        File file;
        LogDropPolicy.Parsed parsed;
        long bytes;
    }

    private static String isoUtc(long ms) {
        SimpleDateFormat format = new SimpleDateFormat("yyyy-MM-dd'T'HH:mm:ss'Z'", Locale.US);
        format.setTimeZone(TimeZone.getTimeZone("UTC"));
        return format.format(new Date(ms));
    }

    private static String logToken(String value) {
        if (value == null) {
            return "-";
        }
        StringBuilder out = new StringBuilder();
        for (int i = 0; i < value.length() && out.length() < 80; i++) {
            char c = value.charAt(i);
            if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_' || c == '-') {
                out.append(c);
            }
        }
        return out.length() == 0 ? "-" : out.toString();
    }

    private static File spoolDirectory(Context ctx) {
        // 私有目錄，不放外部儲存。跟 crash 標記同一個 filesDir。
        return new File(ctx.getFilesDir(), SPOOL_DIR);
    }

    private static long ownPid() {
        return android.os.Process.myPid();
    }

    private static boolean pidAlive(long pid) {
        if (pid <= 0L) {
            return false;
        }
        if (pid == ownPid()) {
            return true;
        }
        return new File("/proc/" + pid).exists();
    }

    private static ArrayList<Long> loadCrashStamps(SharedPreferences preferences) {
        ArrayList<Long> out = new ArrayList<Long>();
        String raw = preferences.getString(PREF_CRASH_BURST, "");
        if (raw == null || raw.length() == 0) {
            return out;
        }
        int start = 0;
        for (int i = 0; i <= raw.length(); i++) {
            if (i == raw.length() || raw.charAt(i) == ',') {
                if (i > start) {
                    long value = LogDropPolicy.parseU64(raw.substring(start, i));
                    if (value >= 0L) {
                        out.add(Long.valueOf(value));
                    }
                }
                start = i + 1;
            }
        }
        return out;
    }

    private static void saveCrashStamps(SharedPreferences preferences, ArrayList<Long> stamps) {
        StringBuilder body = new StringBuilder();
        if (stamps != null) {
            for (int i = 0; i < stamps.size(); i++) {
                if (i > 0) {
                    body.append(',');
                }
                body.append(stamps.get(i).longValue());
            }
        }
        preferences.edit().putString(PREF_CRASH_BURST, body.toString()).commit();
    }

    private static void ensureScheduler(final Context ctx) {
        if (ctx == null || !isConfigured()) {
            return;
        }
        synchronized (SCHEDULER_LOCK) {
            if (schedulerStarted) {
                return;
            }
            schedulerStarted = true;
            final Context app = ctx.getApplicationContext() != null ? ctx.getApplicationContext() : ctx;
            scheduler = Executors.newSingleThreadScheduledExecutor(new ThreadFactory() {
                @Override
                public Thread newThread(Runnable runnable) {
                    Thread thread = new Thread(runnable, "viple-logdrop-retry");
                    thread.setDaemon(true);
                    return thread;
                }
            });
            scheduler.scheduleWithFixedDelay(new Runnable() {
                @Override
                public void run() {
                    try {
                        flushSpool(app);
                    } catch (Throwable error) {
                        Log.w(TAG, LOG + "retry failed attempt=0 next=0s reason=internal");
                    }
                }
            }, LogDropPolicy.RETRY_STARTUP_DELAY_MS, LogDropPolicy.RETRY_PERIOD_MS, TimeUnit.MILLISECONDS);
        }
    }

    private static void flushSoon(final Context ctx) {
        if (ctx == null || !isConfigured()) {
            return;
        }
        final Context app = ctx.getApplicationContext() != null ? ctx.getApplicationContext() : ctx;
        ensureScheduler(app);
        synchronized (SCHEDULER_LOCK) {
            if (scheduler == null) {
                return;
            }
            scheduler.execute(new Runnable() {
                @Override
                public void run() {
                    try {
                        flushSpool(app);
                    } catch (Throwable error) {
                        Log.w(TAG, LOG + "retry failed attempt=0 next=0s reason=internal");
                    }
                }
            });
        }
    }

    private static boolean pauseRetry() {
        long waited = 0L;
        while (waited < LogDropPolicy.RETRY_GAP_MS) {
            try {
                Thread.sleep(200L);
            } catch (InterruptedException error) {
                Thread.currentThread().interrupt();
                return false;
            }
            waited += 200L;
        }
        return true;
    }

    private static void flushSpool(Context ctx) {
        if (ctx == null || !isConfigured()) {
            return;
        }
        if (!isAutoEnabled(ctx)) {
            clearSpool(ctx, "consent");
            return;
        }
        synchronized (SPOOL_LOCK) {
            reclaim(ctx, false);
            retain(ctx);
        }
        for (int n = 0; n < LogDropPolicy.RETRY_BATCH; n++) {
            if (n > 0 && !pauseRetry()) {
                return;
            }
            if (!isAutoEnabled(ctx)) {
                clearSpool(ctx, "consent");
                return;
            }
            SpoolJob job = claimNext(ctx);
            if (job == null) {
                return;
            }
            Result result;
            try {
                result = post(ctx, wireJson(job.meta));
            } catch (IOException error) {
                Log.w(TAG, LOG + "network " + error.getClass().getSimpleName());
                result = failure("network");
            } catch (IllegalArgumentException error) {
                Log.w(TAG, LOG + "network " + error.getClass().getSimpleName());
                result = failure("network");
            } catch (JSONException error) {
                result = failure("bad_response");
            }
            finishDelivery(ctx, job.stored, job.meta, result);
        }
    }

    private static JSONObject wireJson(SpoolMeta meta) throws JSONException, IOException {
        JSONObject json = new JSONObject();
        json.put("v", 1);
        json.put("source", meta.source);
        json.put("app_version", meta.appVersion);
        json.put("device", meta.device);
        json.put("install_id", meta.installId);
        json.put("trigger", meta.trigger);
        json.put("note", meta.note);
        String encoding = meta.encoding;
        String payload = meta.payload;
        if (meta.attempts >= 1 && "gzip-base64".equals(encoding)) {
            String text = null;
            try {
                text = gunzipBase64(meta.payload);
            } catch (IOException ignored) {
                text = null;
            }
            if (text != null) {
                payload = gzipBase64(LogDropPolicy.withRetryLine(text, meta.attempts, meta.created));
            }
        } else if (meta.attempts >= 1) {
            payload = gzipBase64(LogDropPolicy.withRetryLine(meta.payload, meta.attempts, meta.created));
            encoding = "gzip-base64";
        }
        json.put("encoding", encoding);
        json.put("payload", payload);
        return json;
    }

    private static String gunzipBase64(String payload) throws IOException {
        byte[] raw = Base64.decode(payload, Base64.NO_WRAP);
        GZIPInputStream in = new GZIPInputStream(new ByteArrayInputStream(raw));
        try {
            ByteArrayOutputStream out = new ByteArrayOutputStream();
            byte[] buf = new byte[8192];
            int n;
            int total = 0;
            while ((n = in.read(buf)) > 0) {
                total += n;
                if (total > 40 * 1024 * 1024) {
                    return null;
                }
                out.write(buf, 0, n);
            }
            return new String(out.toByteArray(), StandardCharsets.UTF_8);
        } finally {
            in.close();
        }
    }

    private static String recordJson(SpoolMeta meta) throws JSONException {
        JSONObject obj = new JSONObject();
        obj.put("v", 1);
        obj.put("trigger", meta.trigger);
        obj.put("created", meta.created);
        obj.put("created_ms", meta.createdMs);
        obj.put("app_version", meta.appVersion);
        obj.put("note", meta.note);
        obj.put("attempts", meta.attempts);
        obj.put("next_ms", meta.nextMs);
        obj.put("hold", meta.hold);
        obj.put("source", meta.source);
        obj.put("device", meta.device);
        obj.put("install_id", meta.installId);
        obj.put("encoding", meta.encoding);
        obj.put("payload", meta.payload);
        return obj.toString();
    }

    private static SpoolMeta parseRecord(String text) {
        try {
            JSONObject obj = new JSONObject(text);
            if (!obj.has("payload") || obj.isNull("payload")) {
                return null;
            }
            String encoding = obj.optString("encoding", "");
            if (!"text".equals(encoding) && !"gzip-base64".equals(encoding)) {
                return null;
            }
            SpoolMeta meta = new SpoolMeta();
            meta.trigger = obj.optString("trigger", "");
            meta.created = obj.optString("created", "");
            meta.createdMs = obj.optLong("created_ms", 0L);
            meta.appVersion = obj.optString("app_version", "");
            meta.note = obj.optString("note", "");
            meta.attempts = obj.optInt("attempts", 0);
            if (meta.attempts < 0) {
                meta.attempts = 0;
            }
            meta.nextMs = obj.optLong("next_ms", 0L);
            meta.hold = obj.optBoolean("hold", false);
            meta.source = obj.optString("source", "");
            meta.device = obj.optString("device", "");
            meta.installId = obj.optString("install_id", "");
            meta.encoding = encoding;
            meta.payload = obj.optString("payload", "");
            return meta;
        } catch (JSONException error) {
            return null;
        }
    }

    private static boolean writeSynced(File file, byte[] bytes) {
        FileOutputStream out = null;
        try {
            out = new FileOutputStream(file);
            out.write(bytes);
            out.flush();
            out.getFD().sync();
            return true;
        } catch (IOException error) {
            return false;
        } finally {
            if (out != null) {
                try {
                    out.close();
                } catch (IOException ignored) {
                }
            }
        }
    }

    private static int spoolSalt() {
        byte[] buf = new byte[4];
        new SecureRandom().nextBytes(buf);
        return (buf[0] & 0xFF)
                | ((buf[1] & 0xFF) << 8)
                | ((buf[2] & 0xFF) << 16)
                | ((buf[3] & 0xFF) << 24);
    }

    private static StoredSpool writeSpool(Context ctx, SpoolMeta meta, boolean claimNow) {
        synchronized (SPOOL_LOCK) {
            StoredSpool stored = new StoredSpool();
            File dir = spoolDirectory(ctx);
            if (!dir.isDirectory() && !dir.mkdirs()) {
                Log.w(TAG, LOG + "spool dropped reason=write");
                return stored;
            }
            byte[] bytes;
            try {
                bytes = recordJson(meta).getBytes(StandardCharsets.UTF_8);
            } catch (JSONException error) {
                Log.w(TAG, LOG + "spool dropped reason=write");
                return stored;
            }
            long pid = ownPid();
            boolean renamed = false;
            for (int attempt = 0; attempt < 2 && !renamed; attempt++) {
                String stem = LogDropPolicy.spoolStem(meta.createdMs, spoolSalt(), "crash".equals(meta.trigger));
                File ready = new File(dir, stem + ".spool");
                File claim = new File(dir, stem + ".spool.claim." + pid);
                File tmp = new File(dir, stem + ".spool.tmp." + pid);
                if (!writeSynced(tmp, bytes)) {
                    tmp.delete();
                    continue;
                }
                File dest = claimNow ? claim : ready;
                if (!tmp.renameTo(dest)) {
                    tmp.delete();
                    continue;
                }
                stored.stem = stem;
                stored.ready = ready;
                stored.claim = claim;
                stored.bytes = dest.length();
                if (stored.bytes <= 0L) {
                    stored.bytes = bytes.length;
                }
                renamed = true;
            }
            if (!renamed) {
                Log.w(TAG, LOG + "spool dropped reason=write");
                return stored;
            }
            retain(ctx);
            if (!claimNow) {
                stored.kept = stored.ready.isFile();
            }
            stored.ok = true;
            return stored;
        }
    }

    private static boolean releaseSpool(Context ctx, StoredSpool stored, SpoolMeta meta) {
        synchronized (SPOOL_LOCK) {
            if (!isAutoEnabled(ctx)) {
                if (stored.claim != null && stored.claim.delete()) {
                    Log.i(TAG, LOG + "spool dropped reason=consent");
                }
                return false;
            }
            byte[] bytes;
            try {
                bytes = recordJson(meta).getBytes(StandardCharsets.UTF_8);
            } catch (JSONException error) {
                return false;
            }
            File dir = stored.ready.getParentFile();
            File tmp = new File(dir, stored.stem + ".spool.tmp." + ownPid());
            if (!writeSynced(tmp, bytes)) {
                tmp.delete();
                return false;
            }
            if (stored.ready.exists() && !stored.ready.delete()) {
                tmp.delete();
                return false;
            }
            if (!tmp.renameTo(stored.ready)) {
                tmp.delete();
                return false;
            }
            if (stored.claim != null) {
                stored.claim.delete();
            }
            retain(ctx);
            return true;
        }
    }

    private static void deleteStored(StoredSpool stored) {
        synchronized (SPOOL_LOCK) {
            if (stored.claim != null) {
                stored.claim.delete();
            }
            if (stored.ready != null) {
                stored.ready.delete();
            }
        }
    }

    private static void finishDelivery(Context ctx, StoredSpool stored, SpoolMeta meta, Result result) {
        if (stored == null || !stored.ok || meta == null) {
            return;
        }
        if (result != null && result.ok && result.code != null && result.code.length() > 0) {
            deleteStored(stored);
            if (meta.attempts >= 1) {
                Log.i(TAG, LOG + "retry ok code=" + result.code + " attempt=" + meta.attempts);
            }
            return;
        }
        String error = result == null || result.error == null ? "" : result.error;
        if (LogDropPolicy.permanentError(error)) {
            deleteStored(stored);
            Log.i(TAG, LOG + "spool dropped reason=" + logToken(error));
            return;
        }
        if (LogDropPolicy.holdForBackoffCap(error)) {
            // 這個安裝自己的額度用完：直接等到退避上限再送（nextMs），不必等行程重啟。
            meta.attempts = meta.attempts + 1;
            meta.hold = true;
            meta.nextMs = System.currentTimeMillis() + LogDropPolicy.BACKOFF_CAP_MS;
            if (!releaseSpool(ctx, stored, meta)) {
                return;
            }
            Log.i(TAG, LOG + "spool held reason=" + logToken(error));
            return;
        }
        int tried = meta.attempts;
        int failures = tried + 1;
        meta.attempts = failures;
        meta.hold = false;
        long wait = LogDropPolicy.backoffMs(failures);
        meta.nextMs = System.currentTimeMillis() + wait;
        if (!releaseSpool(ctx, stored, meta)) {
            return;
        }
        if (tried == 0) {
            Log.i(TAG, LOG + "spooled code=- trigger=" + logToken(meta.trigger)
                    + " bytes=" + stored.bytes + " reason=" + logToken(error));
        } else {
            Log.w(TAG, LOG + "retry failed attempt=" + tried + " next=" + (wait / 1000L) + "s reason=" + logToken(error));
        }
    }

    private static void clearSpool(Context ctx, String reason) {
        if (ctx == null) {
            return;
        }
        synchronized (SPOOL_LOCK) {
            int removed = 0;
            File[] files = spoolDirectory(ctx).listFiles();
            if (files == null) {
                return;
            }
            for (int i = 0; i < files.length; i++) {
                LogDropPolicy.Parsed parsed = LogDropPolicy.parseSpoolFilename(files[i].getName());
                if (!parsed.ok || !files[i].isFile()) {
                    continue;
                }
                if (files[i].delete()) {
                    removed++;
                }
            }
            if (removed > 0) {
                Log.i(TAG, LOG + "spool dropped reason=" + logToken(reason));
            }
        }
    }

    private static ArrayList<ListedSpool> listReadyAndClaims(Context ctx) {
        ArrayList<ListedSpool> out = new ArrayList<ListedSpool>();
        File[] files = spoolDirectory(ctx).listFiles();
        if (files == null) {
            return out;
        }
        for (int i = 0; i < files.length; i++) {
            if (!files[i].isFile()) {
                continue;
            }
            LogDropPolicy.Parsed parsed = LogDropPolicy.parseSpoolFilename(files[i].getName());
            if (!parsed.ok) {
                continue;
            }
            ListedSpool row = new ListedSpool();
            row.file = files[i];
            row.parsed = parsed;
            row.bytes = files[i].length();
            if (row.bytes < 0L) {
                row.bytes = 0L;
            }
            out.add(row);
        }
        return out;
    }

    // 呼叫端已持有 SPOOL_LOCK。
    private static void retain(Context ctx) {
        ArrayList<ListedSpool> files = listReadyAndClaims(ctx);
        int claimCount = 0;
        long claimBytes = 0L;
        ArrayList<LogDropPolicy.Entry> ready = new ArrayList<LogDropPolicy.Entry>();
        ArrayList<ListedSpool> refs = new ArrayList<ListedSpool>();
        int nextId = 1;
        for (int i = 0; i < files.size(); i++) {
            ListedSpool file = files.get(i);
            if (file.parsed.tmp) {
                if (!pidAlive(file.parsed.pid) && file.file.delete()) {
                    Log.i(TAG, LOG + "spool dropped reason=tmp");
                }
                continue;
            }
            if (file.parsed.claim) {
                claimCount++;
                claimBytes += file.bytes;
                continue;
            }
            LogDropPolicy.Entry entry = new LogDropPolicy.Entry();
            entry.id = nextId++;
            entry.createdMs = file.parsed.createdMs;
            entry.bytes = file.bytes;
            entry.crash = file.parsed.crash;
            ready.add(entry);
            ListedSpool ref = new ListedSpool();
            ref.file = file.file;
            ref.parsed = file.parsed;
            ref.bytes = entry.id;
            refs.add(ref);
        }
        ArrayList<LogDropPolicy.Drop> drops = LogDropPolicy.planDrops(
                ready,
                System.currentTimeMillis(),
                LogDropPolicy.SPOOL_MAX_COUNT - claimCount,
                LogDropPolicy.SPOOL_MAX_BYTES - claimBytes,
                LogDropPolicy.SPOOL_MAX_AGE_MS);
        for (int i = 0; i < drops.size(); i++) {
            LogDropPolicy.Drop drop = drops.get(i);
            for (int k = 0; k < refs.size(); k++) {
                if (refs.get(k).bytes != drop.id) {
                    continue;
                }
                if (refs.get(k).file.delete()) {
                    Log.i(TAG, LOG + "spool dropped reason=" + drop.reason);
                }
            }
        }
    }

    // 呼叫端已持有 SPOOL_LOCK。行程啟動時把 install_limit 延後的報告放回可送（提早再試一次）。
    private static void clearHolds(Context ctx) {
        ArrayList<ListedSpool> files = listReadyAndClaims(ctx);
        long pid = ownPid();
        for (int i = 0; i < files.size(); i++) {
            ListedSpool file = files.get(i);
            if (file.parsed.claim || file.parsed.tmp) {
                continue;
            }
            String text = readSpoolText(file.file);
            SpoolMeta meta = text == null ? null : parseRecord(text);
            if (meta == null || !meta.hold) {
                continue;
            }
            meta.hold = false;
            meta.nextMs = 0L;
            byte[] bytes;
            try {
                bytes = recordJson(meta).getBytes(StandardCharsets.UTF_8);
            } catch (JSONException error) {
                continue;
            }
            File tmp = new File(file.file.getParentFile(), file.parsed.stem + ".spool.tmp." + pid);
            if (!writeSynced(tmp, bytes)) {
                tmp.delete();
                continue;
            }
            if (!file.file.delete()) {
                tmp.delete();
                continue;
            }
            if (!tmp.renameTo(file.file)) {
                tmp.delete();
                continue;
            }
            Log.i(TAG, LOG + "spool released reason=hold");
        }
    }

    // 呼叫端已持有 SPOOL_LOCK。startup 時自己的 pid 出現在認領檔，是 pid 被重用。
    private static void reclaim(Context ctx, boolean startup) {
        long self = ownPid();
        ArrayList<ListedSpool> files = listReadyAndClaims(ctx);
        File dir = spoolDirectory(ctx);
        for (int i = 0; i < files.size(); i++) {
            ListedSpool file = files.get(i);
            if (!file.parsed.claim && !file.parsed.tmp) {
                continue;
            }
            boolean dead = !pidAlive(file.parsed.pid);
            boolean reused = startup && file.parsed.pid == self;
            if (!dead && !reused) {
                continue;
            }
            if (file.parsed.tmp) {
                if (file.file.delete()) {
                    Log.i(TAG, LOG + "spool dropped reason=tmp");
                }
                continue;
            }
            File ready = new File(dir, file.parsed.stem + ".spool");
            if (!file.file.renameTo(ready)) {
                // 同名 ready 已在。認領檔留著會再送一次。
                if (file.file.delete()) {
                    Log.i(TAG, LOG + "spool dropped reason=claim");
                }
            }
        }
    }

    private static SpoolJob claimNext(Context ctx) {
        synchronized (SPOOL_LOCK) {
            ArrayList<ListedSpool> ready = new ArrayList<ListedSpool>();
            ArrayList<ListedSpool> files = listReadyAndClaims(ctx);
            for (int i = 0; i < files.size(); i++) {
                ListedSpool file = files.get(i);
                if (file.parsed.claim || file.parsed.tmp) {
                    continue;
                }
                ready.add(file);
            }
            Collections.sort(ready, new Comparator<ListedSpool>() {
                @Override
                public int compare(ListedSpool a, ListedSpool b) {
                    if (a.parsed.createdMs != b.parsed.createdMs) {
                        return a.parsed.createdMs < b.parsed.createdMs ? -1 : 1;
                    }
                    return a.file.getName().compareTo(b.file.getName());
                }
            });
            long now = System.currentTimeMillis();
            long pid = ownPid();
            for (int i = 0; i < ready.size(); i++) {
                ListedSpool file = ready.get(i);
                String text = readSpoolText(file.file);
                SpoolMeta meta = text == null ? null : parseRecord(text);
                if (meta == null) {
                    if (file.file.delete()) {
                        Log.i(TAG, LOG + "spool dropped reason=corrupt");
                    }
                    continue;
                }
                // hold 只是「等到退避上限」：nextMs 到了就照常送，不跳過到行程重啟。
                if (meta.nextMs > now) {
                    continue;
                }
                File claim = new File(file.file.getParentFile(), file.parsed.stem + ".spool.claim." + pid);
                if (!file.file.renameTo(claim)) {
                    continue;
                }
                SpoolJob job = new SpoolJob();
                job.meta = meta;
                job.stored = new StoredSpool();
                job.stored.ok = true;
                job.stored.stem = file.parsed.stem;
                job.stored.ready = new File(claim.getParentFile(), file.parsed.stem + ".spool");
                job.stored.claim = claim;
                job.stored.bytes = file.bytes;
                return job;
            }
            return null;
        }
    }

    private static String readSpoolText(File file) {
        try {
            FileInputStream in = new FileInputStream(file);
            try {
                ByteArrayOutputStream out = new ByteArrayOutputStream();
                byte[] buf = new byte[8192];
                int n;
                int total = 0;
                while ((n = in.read(buf)) > 0) {
                    total += n;
                    if (total > 40 * 1024 * 1024 + 1024) {
                        return null;
                    }
                    out.write(buf, 0, n);
                }
                return new String(out.toByteArray(), StandardCharsets.UTF_8);
            } finally {
                in.close();
            }
        } catch (IOException error) {
            return null;
        }
    }

    private static final class ByteTail {
        private final byte[] ring;
        private int size;
        private int write;
        private boolean truncated;

        ByteTail(int limit) {
            ring = new byte[limit];
        }

        synchronized void add(byte[] chunk, int n) {
            if (n <= 0) {
                return;
            }
            if (n >= ring.length) {
                System.arraycopy(chunk, n - ring.length, ring, 0, ring.length);
                write = 0;
                size = ring.length;
                truncated = true;
                return;
            }
            int first = Math.min(n, ring.length - write);
            System.arraycopy(chunk, 0, ring, write, first);
            int rest = n - first;
            if (rest > 0) {
                System.arraycopy(chunk, first, ring, 0, rest);
            }
            write = (write + n) % ring.length;
            if (size + n > ring.length) {
                truncated = true;
                size = ring.length;
            } else {
                size += n;
            }
        }

        synchronized byte[] toArray() {
            byte[] out = new byte[size];
            if (size == 0) {
                return out;
            }
            int start = size < ring.length ? 0 : write;
            int first = Math.min(size, ring.length - start);
            System.arraycopy(ring, start, out, 0, first);
            if (first < size) {
                System.arraycopy(ring, 0, out, first, size - first);
            }
            return out;
        }

        synchronized boolean truncated() {
            return truncated;
        }
    }
}
