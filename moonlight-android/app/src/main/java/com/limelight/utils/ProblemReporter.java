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
import android.text.Editable;
import android.text.InputType;
import android.text.TextWatcher;
import android.util.Log;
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
import java.util.Collection;
import java.util.List;
import java.util.Locale;
import java.util.regex.Pattern;

/**
 * §VIPLE-REPORT：Android「問題回報」對話框、系統摘要去識別化與 GitHub issue 網址組裝。
 */
public final class ProblemReporter {
    private static final String TAG = "VipleReport";
    private static final String LOG = "[VIPLE-REPORT] ";
    private static final String ISSUE_BASE_URL = "https://github.com/finaltwinsen/VipleStream/issues/new";
    public static final int BROWSER_MAX_URL_LENGTH = 2000;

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

    public static String encodeGithubIssueUrl(String title, String body, int maxUrlLength) {
        String t = title == null ? "" : title.trim();
        String b = body == null ? "" : body;
        String encoded = buildRawUrl(t, b);
        if (encoded.length() <= maxUrlLength) {
            return encoded;
        }
        if (t.length() > 80) {
            t = clipUtf16Safe(t, 77) + "...";
            encoded = buildRawUrl(t, b);
            if (encoded.length() <= maxUrlLength) {
                return encoded;
            }
        }
        final String suffix = "\n...(truncated)";
        int lo = 0;
        int hi = b.length();
        String best = buildRawUrl(t, "");
        while (lo <= hi) {
            int mid = lo + (hi - lo) / 2;
            String candidateBody = (mid == 0) ? "" : (clipUtf16Safe(b, mid) + suffix);
            String candidateUrl = buildRawUrl(t, candidateBody);
            if (candidateUrl.length() <= maxUrlLength) {
                best = candidateUrl;
                lo = mid + 1;
            } else {
                hi = mid - 1;
            }
        }
        if (best.length() > maxUrlLength) {
            best = buildRawUrl("", "");
        }
        return best;
    }

    private static String buildRawUrl(String title, String body) {
        StringBuilder url = new StringBuilder(512);
        url.append(ISSUE_BASE_URL).append("?labels=bug");
        if (title != null && title.length() > 0) {
            url.append("&title=").append(urlEncode(title));
        }
        if (body != null && body.length() > 0) {
            url.append("&body=").append(urlEncode(body));
        }
        return url.toString();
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
        List<String> secrets = collectSecrets(ctx);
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
        List<String> secrets = collectSecrets(ctx);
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
        final Diagnostics diag = collectDiagnostics(activity, serverVersion);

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
                String body = buildBody(activity, diag, descInput.getText().toString(), "", false, "");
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
                        String body = buildBody(activity, diag, descInput.getText().toString(), "", false, "");
                        String url = encodeGithubIssueUrl(title, body, BROWSER_MAX_URL_LENGTH);
                        ClipboardManager cm = (ClipboardManager) activity.getSystemService(Context.CLIPBOARD_SERVICE);
                        if (cm != null) {
                            cm.setPrimaryClip(ClipData.newPlainText("VipleStream issue URL", url));
                            Toast.makeText(activity, R.string.report_problem_url_copied, Toast.LENGTH_SHORT).show();
                            Log.i(TAG, LOG + "copied url len=" + url.length());
                        }
                    }
                })
                .setPositiveButton(R.string.report_problem_open_github, new DialogInterface.OnClickListener() {
                    @Override
                    public void onClick(DialogInterface dialog, int which) {
                        final String rawTitle = titleInput.getText().toString();
                        final String rawDesc = descInput.getText().toString();
                        if (!attachLogCheck.isChecked()) {
                            String url = encodeGithubIssueUrl(
                                    buildTitle(activity, rawTitle),
                                    buildBody(activity, diag, rawDesc, "", false, ""),
                                    BROWSER_MAX_URL_LENGTH);
                            dispatchOpenUrl(activity, url);
                            return;
                        }
                        uploadThenOpen(activity, diag, rawTitle, rawDesc);
                    }
                });
        builder.show();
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
                                buildBody(activity, diag, rawDesc, code, true, err),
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
