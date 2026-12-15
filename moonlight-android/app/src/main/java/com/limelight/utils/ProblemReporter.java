package com.limelight.utils;

import android.app.Activity;
import android.app.AlertDialog;
import android.app.ProgressDialog;
import android.content.ClipData;
import android.content.ClipboardManager;
import android.content.Context;
import android.content.DialogInterface;
import android.graphics.Color;
import android.graphics.Typeface;
import android.os.Build;
import android.preference.PreferenceManager;
import android.content.SharedPreferences;
import android.text.Editable;
import android.text.InputType;
import android.text.TextWatcher;
import android.util.Log;
import android.view.View;
import android.view.ViewGroup;
import android.widget.CheckBox;
import android.widget.CompoundButton;
import android.widget.EditText;
import android.widget.LinearLayout;
import android.widget.ScrollView;
import android.widget.TextView;
import android.widget.Toast;

import com.limelight.BuildConfig;
import com.limelight.R;
import com.limelight.computers.ComputerDatabaseManager;
import com.limelight.nvstream.http.ComputerDetails;
import com.limelight.preferences.GlPreferences;
import com.limelight.preferences.PreferenceConfiguration;

import java.io.UnsupportedEncodingException;
import java.net.URLEncoder;
import java.util.ArrayList;
import java.util.Calendar;
import java.util.Collection;
import java.util.LinkedHashMap;
import java.util.List;
import java.util.Locale;
import java.util.Map;
import java.util.regex.Pattern;

/**
 * §VIPLE-REPORT：Android「問題回報」對話框、系統摘要去識別化與 GitHub issue 網址組裝。
 */
public final class ProblemReporter {
    private static final String TAG = "VipleReport";
    private static final String LOG = "[VIPLE-REPORT] ";
    private static final String ISSUE_BASE_URL = "https://github.com/finaltwinsen/VipleStream/issues/new";
    // §VIPLE-REPORT-ABUSE：改用 Issue Form 預填；欄位 id 必須與 bug_report.yml 一致。
    private static final String ISSUE_TEMPLATE = "bug_report.yml";
    private static final String ISSUE_LABELS = "bug,from-app";
    public static final int BROWSER_MAX_URL_LENGTH = 2000;
    public static final int OPEN_COOLDOWN_SECONDS = 60;
    public static final int UPLOAD_COOLDOWN_SECONDS = 600;
    public static final int UPLOAD_DAILY_LIMIT = 5;
    private static final String PREF_LAST_OPEN = "report_last_open_ms";
    private static final String PREF_LAST_UPLOAD = "report_last_upload_ms";
    private static final String PREF_DAY = "report_day";
    private static final String PREF_DAY_COUNT = "report_day_count";

    private static final Pattern WIN_USER_PATH = Pattern.compile(
            "(?i)[A-Z]:\\\\Users\\\\[^\\\\\\s]+(?:\\\\[^\\s]*)?");
    private static final Pattern UNIX_HOME_PATH = Pattern.compile(
            "(?:^|\\s)(?:/home/|/Users/|/data/user/\\d+/|/storage/emulated/\\d+/)[^\\s]*");
    private static final Pattern UUID_PAT = Pattern.compile(
            "\\b[0-9a-fA-F]{8}-[0-9a-fA-F]{4}-[0-9a-fA-F]{4}-[0-9a-fA-F]{4}-[0-9a-fA-F]{12}\\b");
    private static final Pattern SENSITIVE_KV = Pattern.compile(
            "(?i)\\b(?:uniqueid|cert|steam_?id|serial)\\s*[:=]\\s*\\S+");
    private static final Pattern GITHUB_TOKEN = Pattern.compile(
            "\\b(?:ghp|gho|ghu|ghs|ghr|github_pat)_[A-Za-z0-9_]{10,}\\b");

    public interface UrlOpener {
        void openUrl(Context context, String url);
    }

    private static volatile UrlOpener testUrlOpener;

    private ProblemReporter() {
    }

    public static void setUrlOpenerForTesting(UrlOpener opener) {
        testUrlOpener = opener;
    }

    public static final class Diagnostics {
        public final String platform;
        public final String clientVersion;
        public final String serverVersion;
        public final String os;
        public final String gpu;
        public final String streamSummary;
        public final String locale;

        public Diagnostics(String platform, String clientVersion, String serverVersion,
                           String os, String gpu, String streamSummary, String locale) {
            this.platform = platform;
            this.clientVersion = clientVersion;
            this.serverVersion = serverVersion;
            this.os = os;
            this.gpu = gpu;
            this.streamSummary = streamSummary;
            this.locale = locale;
        }
    }

    public static String sanitizeForIssue(String text, Collection<String> extraSecrets) {
        if (text == null) {
            return "";
        }
        String s = LogRedactor.redact(text, extraSecrets);
        s = WIN_USER_PATH.matcher(s).replaceAll("<path>");
        s = UNIX_HOME_PATH.matcher(s).replaceAll(" <path>");
        s = UUID_PAT.matcher(s).replaceAll("<uuid>");
        s = SENSITIVE_KV.matcher(s).replaceAll("<redacted>");
        s = GITHUB_TOKEN.matcher(s).replaceAll("<token>");
        return s;
    }

    public static String encodeGithubIssueUrl(String title, Map<String, String> fields, int maxUrlLength) {
        String t = title == null ? "" : title.trim();
        Map<String, String> f = new LinkedHashMap<String, String>(fields == null
                ? new LinkedHashMap<String, String>() : fields);
        String encoded = buildRawUrl(t, f);
        if (encoded.length() <= maxUrlLength) {
            return encoded;
        }
        if (t.length() > 80) {
            t = clipUtf16Safe(t, 77) + "...";
            encoded = buildRawUrl(t, f);
            if (encoded.length() <= maxUrlLength) {
                return encoded;
            }
        }
        final String suffix = "\n...(truncated)";
        String[] shrinkOrder = {"description", "environment", "steps"};
        for (String key : shrinkOrder) {
            String original = f.get(key);
            if (original == null || original.length() == 0) {
                continue;
            }
            int lo = 0;
            int hi = original.length();
            Map<String, String> best = null;
            while (lo <= hi) {
                int mid = lo + (hi - lo) / 2;
                Map<String, String> candidate = new LinkedHashMap<String, String>(f);
                if (mid == 0) {
                    candidate.remove(key);
                } else {
                    candidate.put(key, clipUtf16Safe(original, mid) + suffix);
                }
                if (buildRawUrl(t, candidate).length() <= maxUrlLength) {
                    best = candidate;
                    lo = mid + 1;
                } else {
                    hi = mid - 1;
                }
            }
            if (best != null) {
                f = best;
            } else {
                f.remove(key);
            }
            if (buildRawUrl(t, f).length() <= maxUrlLength) {
                return buildRawUrl(t, f);
            }
        }
        f.remove("environment");
        encoded = buildRawUrl(t, f);
        if (encoded.length() <= maxUrlLength) {
            return encoded;
        }
        return buildRawUrl("", new LinkedHashMap<String, String>());
    }

    private static String buildRawUrl(String title, Map<String, String> fields) {
        StringBuilder url = new StringBuilder(512);
        url.append(ISSUE_BASE_URL)
                .append("?template=").append(urlEncode(ISSUE_TEMPLATE))
                .append("&labels=").append(urlEncode(ISSUE_LABELS));
        if (title != null && title.length() > 0) {
            url.append("&title=").append(urlEncode(title));
        }
        String[] order = {"platform", "versions", "environment", "logdrop_code", "description", "steps"};
        for (String key : order) {
            String value = fields.get(key);
            if (value != null && value.length() > 0) {
                url.append('&').append(key).append('=').append(urlEncode(value));
            }
        }
        return url.toString();
    }

    public static final class RateLimit {
        public final boolean allowed;
        public final String reason;
        public final long retryAfterSeconds;
        public final int dailyRemaining;

        RateLimit(boolean allowed, String reason, long retryAfterSeconds, int dailyRemaining) {
            this.allowed = allowed;
            this.reason = reason;
            this.retryAfterSeconds = retryAfterSeconds;
            this.dailyRemaining = dailyRemaining;
        }
    }

    /**
     * §VIPLE-REPORT-ABUSE：同一裝置的「開啟 issue 頁」與「附 log 上傳」各自冷卻。
     * 開啟：每 60 秒一次；上傳：每 10 分鐘一次、每日 5 次。consume=true 且允許時才記下。
     */
    public static RateLimit checkRateLimit(Context ctx, String kind, boolean consume) {
        boolean upload = "upload".equals(kind);
        SharedPreferences prefs = PreferenceManager.getDefaultSharedPreferences(ctx.getApplicationContext());
        long now = System.currentTimeMillis();
        long last = prefs.getLong(upload ? PREF_LAST_UPLOAD : PREF_LAST_OPEN, 0L);
        long cooldownMs = (upload ? UPLOAD_COOLDOWN_SECONDS : OPEN_COOLDOWN_SECONDS) * 1000L;
        String today = dayKey(now);
        int dayCount = today.equals(prefs.getString(PREF_DAY, "")) ? prefs.getInt(PREF_DAY_COUNT, 0) : 0;
        boolean allowed = true;
        String reason = "";
        long retrySeconds = 0L;
        if (last > 0 && now - last < cooldownMs) {
            allowed = false;
            reason = "cooldown";
            retrySeconds = (cooldownMs - (now - last) + 999L) / 1000L;
        }
        if (upload && allowed && dayCount >= UPLOAD_DAILY_LIMIT) {
            allowed = false;
            reason = "daily";
            Calendar cal = Calendar.getInstance();
            cal.set(Calendar.HOUR_OF_DAY, 24);
            cal.set(Calendar.MINUTE, 0);
            cal.set(Calendar.SECOND, 0);
            cal.set(Calendar.MILLISECOND, 0);
            retrySeconds = Math.max(1L, (cal.getTimeInMillis() - now + 999L) / 1000L);
        }
        if (allowed && consume) {
            SharedPreferences.Editor edit = prefs.edit();
            if (upload) {
                edit.putLong(PREF_LAST_UPLOAD, now);
                edit.putString(PREF_DAY, today);
                edit.putInt(PREF_DAY_COUNT, dayCount + 1);
            } else {
                edit.putLong(PREF_LAST_OPEN, now);
            }
            edit.apply();
        }
        Log.i(TAG, LOG + "rate kind=" + kind + " allowed=" + (allowed ? 1 : 0)
                + " reason=" + reason + " retry=" + retrySeconds + " dayCount=" + dayCount);
        return new RateLimit(allowed, reason, retrySeconds,
                Math.max(0, UPLOAD_DAILY_LIMIT - dayCount));
    }

    private static String dayKey(long nowMs) {
        Calendar cal = Calendar.getInstance();
        cal.setTimeInMillis(nowMs);
        return String.format(Locale.US, "%04d-%02d-%02d", cal.get(Calendar.YEAR),
                cal.get(Calendar.MONTH) + 1, cal.get(Calendar.DAY_OF_MONTH));
    }

    private static String urlEncode(String s) {
        try {
            // URLEncoder uses '+', GitHub accepts '%20' cleanly
            return URLEncoder.encode(s, "UTF-8").replace("+", "%20");
        } catch (UnsupportedEncodingException e) {
            return "";
        }
    }

    private static String clipUtf16Safe(String value, int maxChars) {
        if (value.length() <= maxChars) {
            return value;
        }
        int end = Math.max(0, maxChars);
        if (end > 0 && Character.isHighSurrogate(value.charAt(end - 1))) {
            end--;
        }
        return value.substring(0, end);
    }

    private static List<String> collectSecrets(Context ctx) {
        ArrayList<String> secrets = new ArrayList<String>();
        ComputerDatabaseManager db = null;
        try {
            db = new ComputerDatabaseManager(ctx.getApplicationContext());
            List<ComputerDetails> computers = db.getAllComputers();
            for (int i = 0; i < computers.size(); i++) {
                ComputerDetails d = computers.get(i);
                if (d != null && d.name != null && d.name.trim().length() > 0) {
                    secrets.add(d.name.trim());
                }
            }
        } catch (RuntimeException ignored) {
        } finally {
            if (db != null) {
                try {
                    db.close();
                } catch (RuntimeException ignored) {
                }
            }
        }
        if (Build.SERIAL != null && Build.SERIAL.length() > 0 && !"unknown".equalsIgnoreCase(Build.SERIAL)) {
            secrets.add(Build.SERIAL);
        }
        return secrets;
    }

    public static Diagnostics collectDiagnostics(Context ctx, String serverVersion) {
        return collectDiagnostics(ctx, serverVersion, collectSecrets(ctx));
    }

    // §REVIEW-1215 R042：secrets 改由呼叫端一次收集後傳進來（資料庫只開一次，見 showDialog）。
    private static Diagnostics collectDiagnostics(Context ctx, String serverVersion, List<String> secrets) {
        boolean isQuest = QuestSupport.isQuest(ctx);
        String platform = isQuest ? "Android (Quest)" : "Android";
        String clientVer = BuildConfig.VERSION_NAME;
        String srvVer = (serverVersion == null || serverVersion.trim().isEmpty())
                ? "unknown" : serverVersion.trim();

        String abi = (Build.SUPPORTED_ABIS != null && Build.SUPPORTED_ABIS.length > 0)
                ? Build.SUPPORTED_ABIS[0] : "unknown";
        String manufacturer = Build.MANUFACTURER == null ? "" : Build.MANUFACTURER.trim();
        String model = Build.MODEL == null ? "" : Build.MODEL.trim();
        String osStr = "Android " + Build.VERSION.RELEASE + " (API " + Build.VERSION.SDK_INT + ", " + abi + ")";
        if (!manufacturer.isEmpty() || !model.isEmpty()) {
            osStr += " / " + (manufacturer + " " + model).trim();
        }

        GlPreferences glPrefs = GlPreferences.readPreferences(ctx);
        String gpuStr = (glPrefs != null && glPrefs.glRenderer != null && !glPrefs.glRenderer.trim().isEmpty())
                ? glPrefs.glRenderer.trim() : "unknown";

        PreferenceConfiguration cfg = PreferenceConfiguration.readPreferences(ctx);
        String codec;
        switch (cfg.videoFormat) {
            case FORCE_AV1: codec = "AV1"; break;
            case FORCE_HEVC: codec = "HEVC"; break;
            case FORCE_H264: codec = "H.264"; break;
            case FORCE_PYROWAVE: codec = "PyroWave"; break;
            default: codec = "Auto"; break;
        }
        if (cfg.enableHdr) {
            codec += " HDR";
        }
        if (cfg.enableYuv444) {
            codec += " YUV444";
        }
        String bitrateStr = String.format(Locale.US, "%.1f Mbps", cfg.bitrate / 1000.0);
        String frucStr;
        if (!cfg.enableFruc) {
            frucStr = "Off";
        } else {
            String quality = cfg.frucQuality == 0 ? "Quality" : (cfg.frucQuality == 2 ? "Performance" : "Balanced");
            String backend = cfg.frucBackendVulkan ? "Vulkan" : "GLES";
            frucStr = "On (" + backend + "/" + quality + ")";
        }
        String vrStr = (isQuest || cfg.externalDisplay) ? "Yes" : "No";
        String streamSummary = String.format(Locale.US, "%dx%d @ %dfps, %s, %s, FRUC: %s, VR: %s",
                cfg.width, cfg.height, cfg.fps, codec, bitrateStr, frucStr, vrStr);

        String sysLang = Locale.getDefault().toLanguageTag();
        String localeStr = (cfg.language == null || PreferenceConfiguration.DEFAULT_LANGUAGE.equals(cfg.language))
                ? "auto (" + sysLang + ")" : cfg.language;

        return new Diagnostics(
                sanitizeForIssue(platform, secrets),
                sanitizeForIssue(clientVer, secrets),
                sanitizeForIssue(srvVer, secrets),
                sanitizeForIssue(osStr, secrets),
                sanitizeForIssue(gpuStr, secrets),
                sanitizeForIssue(streamSummary, secrets),
                sanitizeForIssue(localeStr, secrets));
    }

    public static String buildBody(Context ctx, Diagnostics d, String userDescription,
                                   String logCode, boolean logAttempted, String logError) {
        return buildBody(d, collectSecrets(ctx), userDescription, logCode, logAttempted, logError);
    }

    // §REVIEW-1215 R042：預覽每打完一個字就重跑一次，secrets 不能每次都去開 SQLite。
    // 改成由呼叫端傳入已收集好的清單。
    private static String buildBody(Diagnostics d, List<String> secrets, String userDescription,
                                    String logCode, boolean logAttempted, String logError) {
        String logLine;
        if (logCode != null && !logCode.trim().isEmpty()) {
            logLine = "LogDrop code: " + sanitizeForIssue(logCode.trim(), secrets);
        } else if (logAttempted) {
            String err = (logError == null || logError.trim().isEmpty()) ? "error" : logError.trim();
            logLine = "LogDrop upload failed (" + sanitizeForIssue(err, secrets) + ")";
        } else {
            logLine = "LogDrop: not attached";
        }
        String cleanDesc = sanitizeForIssue(userDescription == null ? "" : userDescription.trim(), secrets);
        if (cleanDesc.isEmpty()) {
            cleanDesc = "_Please describe what happened and steps to reproduce._";
        }
        return "### Environment\n"
                + "- Platform: " + d.platform + "\n"
                + "- Client / Server: " + d.clientVersion + " / " + d.serverVersion + "\n"
                + "- OS: " + d.os + "\n"
                + "- GPU: " + d.gpu + "\n"
                + "- Stream: " + d.streamSummary + "\n"
                + "- Locale: " + d.locale + "\n"
                + "- " + logLine + "\n\n"
                + "### Description\n" + cleanDesc;
    }

    public static Map<String, String> buildIssueFields(Context ctx, Diagnostics d,
                                                       String userDescription, String logCode,
                                                       boolean logAttempted, String logError) {
        return buildIssueFields(d, collectSecrets(ctx), userDescription, logCode, logAttempted, logError);
    }

    // §REVIEW-1215 R042：同上，預覽路徑不重開資料庫。
    private static Map<String, String> buildIssueFields(Diagnostics d, List<String> secrets,
                                                        String userDescription, String logCode,
                                                        boolean logAttempted, String logError) {
        Map<String, String> fields = new LinkedHashMap<String, String>();
        fields.put("platform", d.platform);
        fields.put("versions", "client " + d.clientVersion + " / server " + d.serverVersion);
        fields.put("environment", "OS: " + d.os + "\nGPU: " + d.gpu
                + "\nStream: " + d.streamSummary + "\nLocale: " + d.locale);
        if (logCode != null && !logCode.trim().isEmpty()) {
            fields.put("logdrop_code", sanitizeForIssue(logCode.trim(), secrets));
        }
        fields.put("description", sanitizeForIssue(
                userDescription == null ? "" : userDescription.trim(), secrets));
        return fields;
    }

    public static String buildTitle(Context ctx, String userTitle) {
        List<String> secrets = collectSecrets(ctx);
        String t = sanitizeForIssue(userTitle == null ? "" : userTitle.trim(), secrets);
        if (t.isEmpty()) {
            return "[Bug]: ";
        }
        if (!t.startsWith("[")) {
            return "[Bug]: " + t;
        }
        return t;
    }

    private static int dp(Context ctx, int value) {
        return Math.round(value * ctx.getResources().getDisplayMetrics().density);
    }

    public static void showDialog(final Activity activity, final String serverVersion) {
        if (activity == null || activity.isFinishing() || activity.isDestroyed()) {
            return;
        }
        Log.i(TAG, LOG + "dialog opened");
        // §REVIEW-1215 R042：預覽每次按鍵都會重建內文，遮罩用的名稱清單與診斷在這裡收一次就好
        // （collectSecrets 會開 SQLite 做 migration 與查詢，原本每個字元都要付一次）。
        final List<String> secrets = collectSecrets(activity);
        final Diagnostics diag = collectDiagnostics(activity, serverVersion, secrets);

        ScrollView scroll = new ScrollView(activity);
        LinearLayout root = new LinearLayout(activity);
        root.setOrientation(LinearLayout.VERTICAL);
        int pad = dp(activity, 16);
        root.setPadding(pad, dp(activity, 8), pad, dp(activity, 8));
        scroll.addView(root, new ViewGroup.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.WRAP_CONTENT));

        final EditText titleInput = new EditText(activity);
        titleInput.setHint(R.string.report_problem_title_hint);
        titleInput.setSingleLine(true);
        root.addView(titleInput);

        final EditText descInput = new EditText(activity);
        descInput.setHint(R.string.report_problem_desc_hint);
        descInput.setInputType(InputType.TYPE_CLASS_TEXT | InputType.TYPE_TEXT_FLAG_MULTI_LINE);
        descInput.setMinLines(2);
        descInput.setMaxLines(4);
        root.addView(descInput);

        TextView privacyView = new TextView(activity);
        privacyView.setText(R.string.report_problem_privacy_note);
        privacyView.setTextSize(12f);
        privacyView.setPadding(0, dp(activity, 8), 0, dp(activity, 6));
        root.addView(privacyView);

        final TextView previewView = new TextView(activity);
        previewView.setTypeface(Typeface.MONOSPACE);
        previewView.setTextSize(11f);
        previewView.setPadding(dp(activity, 8), dp(activity, 8), dp(activity, 8), dp(activity, 8));
        previewView.setBackgroundColor(Color.argb(36, 128, 128, 128));
        root.addView(previewView);

        final CheckBox attachLogCheck = new CheckBox(activity);
        attachLogCheck.setText(R.string.report_problem_attach_log);
        // 預設絕對不勾選
        attachLogCheck.setChecked(false);
        LinearLayout.LayoutParams cbParams = new LinearLayout.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.WRAP_CONTENT);
        cbParams.topMargin = dp(activity, 8);
        root.addView(attachLogCheck, cbParams);

        final Runnable refreshPreview = new Runnable() {
            @Override
            public void run() {
                String body = buildBody(diag, secrets, descInput.getText().toString(), "", false, "");
                previewView.setText(body);
            }
        };
        refreshPreview.run();

        descInput.addTextChangedListener(new TextWatcher() {
            @Override public void beforeTextChanged(CharSequence s, int start, int count, int after) {}
            @Override public void onTextChanged(CharSequence s, int start, int before, int count) {}
            @Override public void afterTextChanged(Editable s) { refreshPreview.run(); }
        });
        attachLogCheck.setOnCheckedChangeListener(new CompoundButton.OnCheckedChangeListener() {
            @Override
            public void onCheckedChanged(CompoundButton buttonView, boolean isChecked) {
                refreshPreview.run();
            }
        });

        AlertDialog.Builder builder = new AlertDialog.Builder(activity)
                .setTitle(R.string.report_problem)
                .setView(scroll)
                .setNegativeButton(android.R.string.cancel, null)
                .setNeutralButton(R.string.report_problem_copy_url, new DialogInterface.OnClickListener() {
                    @Override
                    public void onClick(DialogInterface dialog, int which) {
                        String title = buildTitle(activity, titleInput.getText().toString());
                        Map<String, String> fields = buildIssueFields(
                                diag, secrets, descInput.getText().toString(), "", false, "");
                        String url = encodeGithubIssueUrl(title, fields, BROWSER_MAX_URL_LENGTH);
                        ClipboardManager cm = (ClipboardManager) activity.getSystemService(Context.CLIPBOARD_SERVICE);
                        if (cm != null) {
                            cm.setPrimaryClip(ClipData.newPlainText("VipleStream issue URL", url));
                            Toast.makeText(activity, R.string.report_problem_url_copied, Toast.LENGTH_SHORT).show();
                            Log.i(TAG, LOG + "copied url len=" + url.length());
                        }
                    }
                })
                // §REVIEW-1203：listener 先給 null，顯示後才換成不會自動關閉的 View listener（標準 AlertDialog 的按鈕
                // 在 listener 之後一定 dismiss，描述太短或被頻率限制擋下時使用者打的字會跟著不見）
                .setPositiveButton(R.string.report_problem_open_github, null);
        final AlertDialog dlg = builder.create();
        dlg.setOnShowListener(new DialogInterface.OnShowListener() {
            @Override
            public void onShow(DialogInterface shown) {
                dlg.getButton(DialogInterface.BUTTON_POSITIVE).setOnClickListener(new View.OnClickListener() {
                    @Override
                    public void onClick(View v) {
                        final String rawTitle = titleInput.getText().toString();
                        final String rawDesc = descInput.getText().toString();
                        // §VIPLE-REPORT-ABUSE：描述太短先擋下（issue form 也要求必填）。
                        if (rawDesc.trim().length() < 10) {
                            Toast.makeText(activity, R.string.report_problem_desc_too_short,
                                    Toast.LENGTH_LONG).show();
                            Log.i(TAG, LOG + "blocked short description");
                            return;
                        }
                        boolean needsUpload = attachLogCheck.isChecked();
                        RateLimit gate = checkRateLimit(activity,
                                needsUpload ? "upload" : "open", true);
                        if (!gate.allowed) {
                            Toast.makeText(activity,
                                    activity.getString(R.string.report_problem_rate_limited,
                                            gate.retryAfterSeconds),
                                    Toast.LENGTH_LONG).show();
                            Log.i(TAG, LOG + "blocked rate limit kind="
                                    + (needsUpload ? "upload" : "open"));
                            return;
                        }
                        dlg.dismiss();
                        if (!needsUpload) {
                            String url = encodeGithubIssueUrl(
                                    buildTitle(activity, rawTitle),
                                    buildIssueFields(diag, secrets, rawDesc, "", false, ""),
                                    BROWSER_MAX_URL_LENGTH);
                            dispatchOpenUrl(activity, url);
                            return;
                        }
                        uploadThenOpen(activity, diag, rawTitle, rawDesc);
                    }
                });
            }
        });
        dlg.show();
    }

    private static void uploadThenOpen(final Activity activity, final Diagnostics diag,
                                       final String rawTitle, final String rawDesc) {
        Log.i(TAG, LOG + "upload requested");
        final ProgressDialog progress = new ProgressDialog(activity);
        progress.setMessage(activity.getString(R.string.report_problem_uploading_log));
        progress.setIndeterminate(true);
        progress.setCancelable(false);
        progress.show();

        final Context app = activity.getApplicationContext();
        final String source = LogDrop.sourceFor(app);
        final String summary = LogDrop.deviceSummary();
        new Thread(new Runnable() {
            @Override
            public void run() {
                LogDrop.Result result;
                try {
                    if (!LogDrop.isConfigured()) {
                        result = LogDrop.Result.failure("not_configured");
                    } else {
                        result = LogDrop.upload(app, source, summary, "", "manual");
                    }
                } catch (RuntimeException err) {
                    result = LogDrop.Result.failure("exception");
                }
                final LogDrop.Result done = result;
                activity.runOnUiThread(new Runnable() {
                    @Override
                    public void run() {
                        try {
                            if (progress.isShowing()) {
                                progress.dismiss();
                            }
                        } catch (IllegalArgumentException ignored) {
                        }
                        if (activity.isFinishing() || activity.isDestroyed()) {
                            return;
                        }
                        String code = done.ok ? done.code : "";
                        String err = done.ok ? "" : done.error;
                        if (done.ok) {
                            Log.i(TAG, LOG + "upload ok code=" + code);
                        } else {
                            Log.w(TAG, LOG + "upload failed error=" + err);
                            Toast.makeText(activity,
                                    activity.getString(R.string.report_problem_log_failed_toast, err),
                                    Toast.LENGTH_LONG).show();
                        }
                        String url = encodeGithubIssueUrl(
                                buildTitle(activity, rawTitle),
                                buildIssueFields(activity, diag, rawDesc, code, true, err),
                                BROWSER_MAX_URL_LENGTH);
                        dispatchOpenUrl(activity, url);
                    }
                });
            }
        }, "viple-report-upload").start();
    }

    private static void dispatchOpenUrl(Context context, String url) {
        Log.i(TAG, LOG + "open browser urlLen=" + url.length());
        UrlOpener opener = testUrlOpener;
        if (opener != null) {
            opener.openUrl(context, url);
            return;
        }
        HelpLauncher.launchUrl(context, url);
    }
}
