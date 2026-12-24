/**
 * VipleStream §N — in-stream 雙向檔案傳輸 client（Android）。
 *
 * 對應 server `/transfer/*` HTTPS sidechannel。Lifecycle = streaming session
 * 同生命週期：Game.onStart 啟動 polling，Game.onStop 中止。
 *
 * 不動 moonlight-common-c。複用 NvHTTP 的 OkHttpClient + paired cert。
 *
 * Android scoped-storage 規範下檔案進 `MediaStore.Downloads.EXTERNAL_CONTENT_URI`。
 *
 * §XFER-PICK（2026-12-07）：list_dir／upload_from_client（server 列 client 的 Downloads、指定檔名取走）一律拒絕。
 * 要從這台裝置送檔給 host，server 送 pick_upload，由 Game 開系統的選檔畫面（SAF，ACTION_OPEN_DOCUMENT），
 * 使用者自己選；選到的 Uri 用 ContentResolver 串流上傳。
 *
 * §XFER-CHUNK（2026-12-18）：server 在 pick_upload 命令帶 chunk_size 時改成分段上傳（每段一個 POST /transfer/chunk，
 * 斷線退避重送、server 回 409 offset_mismatch 就從它的位置接著送，最後 POST /transfer/chunk/finish）；
 * 沒帶（舊 server）照舊整檔 POST /transfer/blob。規則在 {@link ChunkUploadPlan}。
 */
package com.limelight.transfer;

import android.Manifest;
import android.content.ContentResolver;
import android.content.ContentValues;
import android.content.Context;
import android.content.pm.PackageManager;
import android.database.Cursor;
import android.net.Uri;
import android.os.Build;
import android.os.Environment;
import android.os.StatFs;
import android.provider.MediaStore;
import android.provider.OpenableColumns;
import android.util.Log;

import com.limelight.R;
import com.limelight.nvstream.http.NvHTTP;
import com.limelight.utils.LogRedactor;

import org.json.JSONArray;
import org.json.JSONException;
import org.json.JSONObject;

import java.io.IOException;
import java.io.InputStream;
import java.io.OutputStream;
import java.util.UUID;
import java.util.concurrent.ExecutorService;
import java.util.concurrent.Executors;
import java.util.concurrent.RejectedExecutionException;
import java.util.concurrent.ScheduledExecutorService;
import java.util.concurrent.TimeUnit;
import java.util.concurrent.atomic.AtomicLong;
import java.util.concurrent.atomic.AtomicReference;

import javax.net.ssl.SSLException;
import javax.net.ssl.SSLHandshakeException;
import javax.net.ssl.SSLProtocolException;

import okhttp3.Call;
import okhttp3.ConnectionPool;
import okhttp3.HttpUrl;
import okhttp3.MediaType;
import okhttp3.OkHttpClient;
import okhttp3.Request;
import okhttp3.RequestBody;
import okhttp3.Response;
import okhttp3.ResponseBody;
import okio.BufferedSink;
import okio.BufferedSource;
import okio.Okio;
import okio.Source;

public class FileTransferClient {
    private static final String TAG = "VipleXfer";
    private static final long POLL_INTERVAL_MS = 2000;
    private static final long CHUNK_BYTES = 64 * 1024;
    /** §XFER-STORAGE：記住使用者拒絕過 WRITE_EXTERNAL_STORAGE，之後改存 App 外部資料夾不再彈框。 */
    private static final String STORAGE_PREFS = "FileTransferStorage";
    private static final String PREF_STORAGE_DENIED = "write_external_storage_denied";
    /**
     * §REVIEW-1118B：閒置連線留多久。必須大於 POLL_INTERVAL_MS，否則 204 回來的
     * 連線會在下一輪 poll 之前被清掉，keep-alive 等於沒做。5 分鐘是 OkHttp 預設。
     */
    private static final int TLS_KEEPALIVE_MINUTES = 5;
    /** §REVIEW-1118B：重用／重建累計只每 5 分鐘印一次，不可跟著 2 秒 poll 印。 */
    private static final long CLIENT_STATS_LOG_INTERVAL_NS = 5L * 60L * 1000000000L;

    /** UI 回呼介面：給 Game 顯示 toast / 更新 overlay。 */
    public interface Listener {
        // terminal 為 true 代表傳輸已結束（完成、取消或失敗），避免 UI 靠英文前綴判斷終態
        void onStatus(String message, boolean terminal);
    }

    /**
     * §XFER-PICK：由串流的 Activity 實作。可在任何執行緒呼叫，實作要自己轉到 UI 執行緒。
     * 選好或取消後呼叫 {@link #onFilePicked} 或 {@link #onPickFailed}。
     */
    public interface PickRequester {
        /** 開系統選檔畫面。開不了就呼叫 onPickFailed(token, "unsupported" 或 "no_picker")。 */
        void requestPick(String token);
        /** server 或使用者取消了：選檔畫面還開著就關掉（結果會被忽略）。 */
        void cancelPick(String token);
    }

    /**
     * §XFER-STORAGE：由串流的 Activity 實作。API 28 以下第一次要寫公共 Downloads 前，
     * 請它在 UI 執行緒開系統權限框；結果用 {@link #onStoragePermissionResult} 或
     * {@link #onStoragePermissionUnavailable} 回來。
     */
    public interface StoragePermissionRequester {
        void requestStoragePermission();
    }

    private final Context appContext;
    /**
     * §N.5.bug fix (2026-05-14): supplier 仍是 NvHTTP.getLongConnectClient。
     * 那個方法每次都做新的 SSLContext。同一顆 client 累積太多次握手後，
     * Pixel 5 的 Conscrypt 會丟 TLSV1_ALERT_INTERNAL_ERROR。
     *
     * §REVIEW-1118B：不再每次 newCall 都呼叫 supplier。每次新的 SSLSocketFactory
     * 讓 OkHttp 連線位址對不上，204 也會完整握手。這裡留一顆 client 重用；
     * 只有握手失敗才標成要換，而且傳輸中的 Call 不換。
     */
    private final java.util.function.Supplier<OkHttpClient> clientSupplier;
    /** §REVIEW-1118B：整場共用的 client。null 表示還沒建立。交換時要拿 sharedClientLock。 */
    private volatile OkHttpClient sharedClient;
    /** §REVIEW-1118B：這顆 client 的握手已壞，下次沒有傳輸中的 Call 才換。 */
    private volatile boolean clientStale;
    /**
     * §REVIEW-1118B：只保護 client 的交換。不在持鎖時做 newCall().execute()。
     * start／stop 鎖的是 this，兩邊不互相呼叫，不會死結。
     */
    private final Object sharedClientLock = new Object();
    /** §REVIEW-1118B：交出既有 client 的次數。第一顆以及每次重建的那一次不算。 */
    private final AtomicLong reuseCount = new AtomicLong();
    /** §REVIEW-1118B：握手失敗後真正換掉 client 的次數。 */
    private final AtomicLong rebuildCount = new AtomicLong();
    /** §REVIEW-1118B：只由 poll 執行緒寫。用來每 5 分鐘印一次累計。 */
    private long nextClientStatsLogNs;
    private boolean clientStatsLogArmed;
    private final HttpUrl baseHttpsUrl;
    private final Listener listener;
    private final ScheduledExecutorService scheduler =
            Executors.newSingleThreadScheduledExecutor(r -> {
                Thread t = new Thread(r, "VipleXfer-Poll");
                t.setDaemon(true);
                return t;
            });
    /**
     * §REVIEW-1103：傳輸本體改到獨立執行緒。原本在 poll 執行緒上同步跑完整個傳輸、傳輸期間也不 poll，
     * Web UI 按取消排進來的 cancel 命令要等傳完才收得到（取消無效）。現在 poll 照常跑，收到 cancel 就中止。
     */
    private final ExecutorService transferExecutor =
            Executors.newSingleThreadExecutor(r -> {
                Thread t = new Thread(r, "VipleXfer-Transfer");
                t.setDaemon(true);
                return t;
            });
    /**
     * §REVIEW-1103：/transfer/result 一律非同步送。原本在資料迴圈裡同步送進度（每次都是新的 TLS 連線，拖慢傳輸），
     * cancelCurrent 還會在 UI 執行緒上同步送（NetworkOnMainThreadException 被吞掉，server 收不到）。
     * 單一執行緒，同一筆傳輸的 progress／done／failed 依序送出。
     */
    private final ExecutorService resultExecutor =
            Executors.newSingleThreadExecutor(r -> {
                Thread t = new Thread(r, "VipleXfer-Result");
                t.setDaemon(true);
                return t;
            });
    private final AtomicReference<String> activeToken = new AtomicReference<>(null);
    /** §REVIEW-1103：進行中的 HTTP 呼叫，取消時 cancel() 讓阻塞中的讀寫立刻丟例外。 */
    private final AtomicReference<Call> activeCall = new AtomicReference<>(null);
    /** §REVIEW-1103：被取消的 token（client 自己取消或 server 送 cancel）。 */
    private volatile String canceledToken = null;
    /** §REVIEW-1103：進度回報合併，佇列裡最多一筆，只送最新的。 */
    private final AtomicReference<JSONObject> pendingProgress = new AtomicReference<>(null);
    private volatile boolean started = false;
    /** §XFER-PICK：正在等使用者選檔的 token（null＝沒有）。 */
    private final AtomicReference<String> pendingPickToken = new AtomicReference<>(null);
    /** §XFER-CHUNK：等使用者選檔的那一筆的段大小（0＝server 不支援分段，整檔上傳）。同時只會有一筆在選檔。 */
    private volatile long pendingPickChunkSize = 0;
    private volatile PickRequester pickRequester;
    /** §XFER-STORAGE：等系統權限框結果時，transfer 執行緒在這裡等；stop/cancel 會叫醒它。 */
    private volatile StoragePermissionRequester storagePermissionRequester;
    private final Object storagePermissionLock = new Object();
    private boolean storagePermissionWaitActive;
    private StoragePermissionWait storagePermissionResult;

    private enum StoragePermissionWait {
        GRANTED,
        DENIED,
        UNAVAILABLE,
        CANCELED
    }

    private interface DownloadOutput {
        OutputStream open() throws IOException;
        void finish(boolean ok);
    }

    public FileTransferClient(Context appContext, java.util.function.Supplier<OkHttpClient> clientSupplier,
                              HttpUrl httpsBase, Listener listener) {
        this.appContext = appContext.getApplicationContext();
        this.clientSupplier = clientSupplier;
        this.baseHttpsUrl = httpsBase;
        this.listener = listener;
    }

    /** §XFER-PICK：要在 start() 之前設。沒設的話 pick_upload 一律回報 unsupported。 */
    public void setPickRequester(PickRequester requester) {
        this.pickRequester = requester;
    }

    /** §XFER-STORAGE：要在 start() 之前設。沒設或 Activity 開不了權限框時改存 App 外部資料夾。 */
    public void setStoragePermissionRequester(StoragePermissionRequester requester) {
        this.storagePermissionRequester = requester;
    }

    /** 啟動 polling，可重入。 */
    // §REVIEW-1215 R041：不修——stop() 之後同一個實例不能再 start()（executor 已關）；目前呼叫端每次都建新實例。
    public synchronized void start() {
        if (started) return;
        started = true;
        Log.i(TAG, "[VIPLE-XFER] FileTransferClient start base=" + baseHttpsUrl);
        scheduler.scheduleWithFixedDelay(this::pollOnce, 500, POLL_INTERVAL_MS, TimeUnit.MILLISECONDS);
    }

    /** 停止 polling，中止 in-flight transfer。 */
    public synchronized void stop() {
        if (!started) return;
        started = false;
        Log.i(TAG, "[VIPLE-XFER] FileTransferClient stop");
        scheduler.shutdownNow();
        // §REVIEW-1103：原本只清 token，進行中的傳輸照跑到結束；現在直接中止 HTTP 呼叫
        String token = activeToken.get();
        if (token != null) {
            canceledToken = token;
        }
        Call call = activeCall.get();
        if (call != null) {
            call.cancel();
        }
        // §XFER-STORAGE：正在等系統權限框的傳輸執行緒要立刻醒來，不能卡住 shutdownNow 之後的收尾
        wakeStoragePermissionWait();
        transferExecutor.shutdownNow();
        // §XFER-PICK：選檔畫面還開著的話，結果回來時不再處理（server 那筆由串流結束的 abort_all 收掉）
        String pick = pendingPickToken.getAndSet(null);
        PickRequester requester = pickRequester;
        if (pick != null && requester != null) {
            requester.cancelPick(pick);
        }
        // 已排隊的 done／failed／canceled 讓它送完（shutdown 不丟棄已排入的工作）
        resultExecutor.shutdown();
    }

    /** Game.java 觸發 cancel（點檔案傳輸浮層）。可在任何執行緒呼叫，不做網路 I/O。 */
    public void cancelCurrent() {
        String token = activeToken.get();
        if (token == null) {
            // §XFER-PICK：還在選檔：關掉選檔畫面並告訴 server
            String pick = pendingPickToken.getAndSet(null);
            if (pick != null) {
                PickRequester requester = pickRequester;
                if (requester != null) {
                    requester.cancelPick(pick);
                }
                try {
                    JSONObject obj = new JSONObject();
                    obj.put("kind", "canceled");
                    obj.put("token", pick);
                    postResult(obj);
                } catch (JSONException ignored) {}
                emit(appContext.getString(R.string.xfer_cancelled), true);
                Log.i(TAG, "[VIPLE-XFER] pick canceled by user token=" + shortToken(pick));
            }
            return;
        }
        cancelToken(token);
    }

    private void cancelToken(String token) {
        if (token.equals(canceledToken)) return;  // 已經取消過
        canceledToken = token;
        Call call = activeCall.get();
        if (call != null) {
            call.cancel();
        }
        // §XFER-STORAGE：等系統權限框時也支援取消
        wakeStoragePermissionWait();
        try {
            JSONObject obj = new JSONObject();
            obj.put("kind", "canceled");
            obj.put("token", token);
            postResult(obj);
        } catch (JSONException ignored) {}
        emit(appContext.getString(R.string.xfer_cancelled), true);
        Log.i(TAG, "[VIPLE-XFER] cancel token=" + shortToken(token));
    }

    /** §REVIEW-1224 S4-4：token 是 /transfer/* 的存取憑證，log 只印前 8 碼（跟主機的 log 對得起來）。 */
    private static String shortToken(String token) {
        return token != null && token.length() > 8 ? token.substring(0, 8) + "..." : token;
    }

    private boolean isCanceled(String token) {
        return !started || token.equals(canceledToken) || !token.equals(activeToken.get());
    }

    /**
     * §REVIEW-1118B：getLongConnectClient 繼承 NvHTTP 的 ConnectionPool(0, 1ms)，
     * 閒置連線會立刻關掉，同一顆 client 也不會 keep-alive。這裡換一顆只給
     * 檔案傳輸用的 pool。SSLSocketFactory 沿用，連線位址才對得上。
     */
    private static OkHttpClient keepAliveClient(OkHttpClient fresh) {
        return fresh.newBuilder()
                .connectionPool(new ConnectionPool(1, TLS_KEEPALIVE_MINUTES, TimeUnit.MINUTES))
                .build();
    }

    /**
     * §REVIEW-1118B：正常情況不拿鎖，直接交出現有的 client。
     * 要新建或重建才進 sharedClientLock，而且鎖裡不做 HTTP。
     * activeCall 還在時不換：那次傳輸的 Call 已經綁在舊 client 上，
     * poll 與 /transfer/result 也繼續用同一顆，避免傳輸中途換連線。
     */
    private OkHttpClient clientForNewCall() {
        OkHttpClient current = sharedClient;
        if (current != null && !clientStale) {
            reuseCount.incrementAndGet();
            return current;
        }
        synchronized (sharedClientLock) {
            current = sharedClient;
            if (current != null && !clientStale) {
                reuseCount.incrementAndGet();
                return current;
            }
            if (current != null && activeCall.get() != null) {
                reuseCount.incrementAndGet();
                return current;
            }
            OkHttpClient created = keepAliveClient(clientSupplier.get());
            boolean rebuild = current != null;
            // 先公布新 client，再清 stale。反過來的話，另一條執行緒可能看到
            // stale==false 卻還拿到舊的那顆。
            sharedClient = created;
            clientStale = false;
            if (rebuild) {
                long rebuilds = rebuildCount.incrementAndGet();
                Log.i(TAG, "[VIPLE-XFER] tls client rebuilt reuse=" + reuseCount.get()
                        + " rebuild=" + rebuilds);
            }
            return created;
        }
    }

    /**
     * §REVIEW-1118B：涵蓋當初 Pixel 5 的 TLSV1_ALERT_INTERNAL_ERROR。
     * Conscrypt 有時把 alert 包在 SSLHandshakeException／SSLProtocolException，
     * 有時只出現在 SSLException 或 IOException 的訊息裡，原因鏈也要看。
     * 一般斷線、逾時不要算，否則 host 不在時又會每 2 秒換一顆 client。
     */
    private static boolean isTlsHandshakeFailure(Throwable error) {
        Throwable current = error;
        for (int depth = 0; current != null && depth < 8; depth++) {
            if (current instanceof SSLHandshakeException || current instanceof SSLProtocolException) {
                return true;
            }
            if (current instanceof SSLException || current instanceof IOException) {
                String message = current.getMessage();
                if (message != null && message.contains("TLSV1_ALERT")) {
                    return true;
                }
            }
            Throwable next = current.getCause();
            if (next == current) {
                break;
            }
            current = next;
        }
        return false;
    }

    /** §REVIEW-1118B：只把「還在用的那顆」標成要換。已經換過的新 client 不要連坐。 */
    private void noteTlsHandshakeFailure(OkHttpClient used, Throwable error) {
        if (used == null || !isTlsHandshakeFailure(error)) {
            return;
        }
        synchronized (sharedClientLock) {
            if (sharedClient == used) {
                clientStale = true;
            }
        }
    }

    /** §REVIEW-1118B：只由 poll 執行緒呼叫。第一次不印，之後每 5 分鐘一行。 */
    private void maybeLogClientStats() {
        long now = System.nanoTime();
        if (!clientStatsLogArmed) {
            clientStatsLogArmed = true;
            nextClientStatsLogNs = now + CLIENT_STATS_LOG_INTERVAL_NS;
            return;
        }
        if (now - nextClientStatsLogNs < 0) {
            return;
        }
        nextClientStatsLogNs = now + CLIENT_STATS_LOG_INTERVAL_NS;
        Log.i(TAG, "[VIPLE-XFER] tls client reuse=" + reuseCount.get()
                + " rebuild=" + rebuildCount.get());
    }

    private void pollOnce() {
        if (!started) return;
        maybeLogClientStats();
        // §REVIEW-1103：傳輸中也照常 poll（才收得到 cancel）；新的傳輸命令在 dispatch 回 busy
        // §REVIEW-1118B：這一次輪詢最多重建一次。第二次握手失敗就等到下一輪，
        // 避免 Conscrypt 一直壞時在這條執行緒上忙迴圈。
        boolean rebuiltThisPoll = false;
        long rebuildsAtStart = rebuildCount.get();
        for (int attempt = 0; attempt < 2; attempt++) {
            OkHttpClient used = null;
            Response opened = null;
            try {
                Request req = new Request.Builder()
                        .url(baseHttpsUrl.newBuilder().addPathSegments("transfer/poll").build())
                        .get()
                        .build();
                used = clientForNewCall();
                // execute() 失敗才考慮重打。已經拿到回應就不要重打，避免 host 已交出的命令被丟掉。
                opened = used.newCall(req).execute();
            } catch (Exception e) {
                boolean retry = false;
                if (isTlsHandshakeFailure(e)) {
                    synchronized (sharedClientLock) {
                        // 傳輸中不重試：clientForNewCall 不會換 client，重打只是再失敗一次。
                        if (used != null && sharedClient == used) {
                            clientStale = true;
                            retry = !rebuiltThisPoll
                                    && rebuildCount.get() == rebuildsAtStart
                                    && activeCall.get() == null;
                        }
                    }
                }
                if (retry) {
                    rebuiltThisPoll = true;
                    continue;
                }
                // Silent — server 短暫不在、stream 收尾、暫時 SSL 重連都會這裡產生例外
                Log.d(TAG, "[VIPLE-XFER] poll error: " + e.getMessage());
                return;
            }
            try (Response r = opened) {
                int code = r.code();
                if (code == 204) return;
                if (code != 200) {
                    Log.d(TAG, "[VIPLE-XFER] poll non-200 " + code);
                    return;
                }
                ResponseBody body = r.body();
                if (body == null) return;
                JSONObject cmd = new JSONObject(NvHTTP.readLimited(body, DownloadLimits.MAX_REPLY_BYTES));  // §REVIEW-1224 S3-9
                dispatch(cmd);
                return;
            } catch (Exception e) {
                noteTlsHandshakeFailure(used, e);
                Log.d(TAG, "[VIPLE-XFER] poll error: " + e.getMessage());
                return;
            }
        }
    }

    private void dispatch(JSONObject cmd) throws JSONException {
        String type = cmd.optString("type", "");
        String token = cmd.optString("token", "");
        String filename = cmd.optString("filename", "");
        long size = cmd.optLong("size", 0);
        Log.i(TAG, "[VIPLE-XFER] cmd type=" + type + " token=" + shortToken(token)
                + (filename.isEmpty() ? "" : " " + LogRedactor.describeFile(filename)) + " size=" + size);  // 不印檔名（log 會匿名上傳）
        switch (type) {
            case "list_dir":
                handleListDir(token);
                break;
            case "download_to_client":
                startTransfer(token, () -> handleDownload(token, filename, size));
                break;
            case "upload_from_client":
                // §XFER-PICK：不再依 server 給的檔名從 Downloads 取檔（client 端沒有同意）。要送檔改走 pick_upload
                Log.w(TAG, "[VIPLE-XFER] upload_from_client rejected (picker_required) token=" + shortToken(token));
                postFailed(token, "picker_required");
                break;
            case "pick_upload":
                // §XFER-CHUNK：能力協商。舊 server 不帶 chunk_size → 0＝照舊整檔上傳
                handlePickUpload(token, ChunkUploadPlan.segmentSizeFromCommand(cmd.optDouble("chunk_size", 0)));
                break;
            case "cancel":
                if (token.equals(activeToken.get())) {
                    cancelToken(token);
                } else if (!token.isEmpty() && pendingPickToken.compareAndSet(token, null)) {
                    // §XFER-PICK：server 取消了還在選檔的那一筆（server 已經知道，不必回報）
                    PickRequester requester = pickRequester;
                    if (requester != null) {
                        requester.cancelPick(token);
                    }
                    emit(appContext.getString(R.string.xfer_cancelled), true);
                    Log.i(TAG, "[VIPLE-XFER] pick canceled by server token=" + shortToken(token));
                }
                break;
            default:
                Log.w(TAG, "[VIPLE-XFER] unknown cmd type " + type);
        }
    }

    private interface TransferBody {
        void run() throws Exception;
    }

    /**
     * §REVIEW-1103：取得 token、在傳輸執行緒上跑，結束（含任何例外）一律釋放 token。
     * 原本 activeToken.set 之後 MediaStore 丟例外（SecurityException 等）就不會釋放，
     * pollOnce 看到 token 非 null 就不再 poll，整場串流的檔案傳輸停擺。
     */
    private void startTransfer(String token, TransferBody body) {
        if (token.isEmpty()) {
            return;
        }
        if (!activeToken.compareAndSet(null, token)) {
            Log.w(TAG, "[VIPLE-XFER] transfer requested but another transfer in progress");
            postFailed(token, "busy");
            return;
        }
        try {
            transferExecutor.execute(() -> {
                try {
                    body.run();
                } catch (Exception e) {
                    Log.w(TAG, "[VIPLE-XFER] transfer error token=" + shortToken(token), e);
                    if (!isCanceled(token)) {
                        postFailed(token, "client_error");
                    }
                } finally {
                    activeCall.set(null);
                    activeToken.compareAndSet(token, null);
                }
            });
        } catch (RejectedExecutionException e) {
            // stop() 之後才進來
            activeToken.compareAndSet(token, null);
        }
    }

    // ── Handler: LIST_DIR ────────────────────────────────────────────────
    /**
     * §XFER-PICK：不再把 Downloads 的檔案清單交給 server。回一份空清單（舊 server 的 Receive 網頁會停在空清單，
     * 不會一直等）；新 server 不會送這個命令。
     */
    private void handleListDir(String queryId) throws JSONException {
        Log.w(TAG, "[VIPLE-XFER] list_dir rejected (picker_required) query_id=" + shortToken(queryId));
        JSONObject out = new JSONObject();
        out.put("kind", "listing");
        out.put("query_id", queryId);
        out.put("entries", new JSONArray());
        out.put("error", "picker_required");
        postResult(out);
    }

    // ── Handler: PICK_UPLOAD（§XFER-PICK）────────────────────────────────
    private void handlePickUpload(String token, long chunkSize) throws JSONException {
        if (token.isEmpty()) {
            return;
        }
        if (activeToken.get() != null || !pendingPickToken.compareAndSet(null, token)) {
            Log.w(TAG, "[VIPLE-XFER] pick_upload requested but a transfer or picker is in progress");
            postFailed(token, "busy");
            return;
        }
        pendingPickChunkSize = chunkSize;
        PickRequester requester = pickRequester;
        if (requester == null) {
            pendingPickToken.compareAndSet(token, null);
            postFailed(token, "unsupported");
            return;
        }
        // 告訴 server 選檔畫面要開了：server 把等待上限從 30 秒放寬
        JSONObject ack = new JSONObject();
        ack.put("kind", "picking");
        ack.put("token", token);
        postResult(ack);
        emit(appContext.getString(R.string.xfer_pick_prompt), false);
        Log.i(TAG, "[VIPLE-XFER] pick_upload: asking the activity to open the document picker token=" + shortToken(token));
        requester.requestPick(token);
    }

    /** §XFER-PICK：Game 拿到使用者選的檔案（任何執行緒）。token 對不上（已取消）就忽略。 */
    public void onFilePicked(String token, Uri uri) {
        if (token == null || uri == null || !pendingPickToken.compareAndSet(token, null)) {
            Log.i(TAG, "[VIPLE-XFER] pick result ignored token=" + shortToken(token));
            return;
        }
        final long chunkSize = pendingPickChunkSize;
        Log.i(TAG, "[VIPLE-XFER] pick_upload: user chose a document token=" + shortToken(token) + " chunk=" + chunkSize);
        startTransfer(token, () -> handlePickedUpload(token, uri, chunkSize));
    }

    /** §XFER-PICK：選檔取消或開不了（error：cancelled／unsupported／no_picker）。 */
    public void onPickFailed(String token, String error) {
        if (token == null || !pendingPickToken.compareAndSet(token, null)) {
            return;
        }
        Log.i(TAG, "[VIPLE-XFER] pick_upload ended without a file token=" + shortToken(token) + " error=" + error);
        postFailed(token, error);
        if ("cancelled".equals(error)) {
            emit(appContext.getString(R.string.xfer_cancelled), true);
        } else {
            emit(appContext.getString(R.string.xfer_pick_unavailable), true);
        }
    }

    // ── Handler: DOWNLOAD_TO_CLIENT（在傳輸執行緒上跑）────────────────────
    private void handleDownload(String token, String filename, long expectedSize) throws Exception {
        String safeName = sanitizeFilename(filename);
        if (safeName == null) {
            Log.w(TAG, "[VIPLE-XFER] download: bad filename (" + LogRedactor.describeFile(filename) + ")");
            postFailed(token, "bad_filename");  // §REVIEW-1103：原本不回報，server 端一直等
            return;
        }
        emit(appContext.getString(R.string.xfer_receiving, safeName, 0), false);
        // §REVIEW-1224 S3-9：大小與儲存空間的上限
        DownloadLimits limits = new DownloadLimits(expectedSize);
        String error = limits.next(0, FileTransferClient::freeSpace);
        if (error != null) {
            Log.w(TAG, "[VIPLE-XFER] download refused: " + error + " size=" + expectedSize + " free=" + freeSpace());
            emit(appContext.getString(R.string.xfer_receive_failed, safeName + " (" + error + ")"), true);
            postFailed(token, error);
            return;
        }

        // §XFER-STORAGE：API 28 以下第一次要寫公共 Downloads 前先要求權限；
        // 使用者拒絕過就存 App 自己的外部資料夾，不再問。
        DownloadStoragePolicy.Destination destination = resolveDownloadDestination(token);
        if (destination == null) {
            return;  // 等權限時被取消：cancelToken 已經回報 canceled 並顯示訊息
        }

        final ContentResolver cr = appContext.getContentResolver();
        final String appFolderPath;
        String savedName = safeName;
        final DownloadOutput output;
        if (destination == DownloadStoragePolicy.Destination.APP_EXTERNAL_FILES) {
            java.io.File dir = appContext.getExternalFilesDir(Environment.DIRECTORY_DOWNLOADS);
            if (dir == null) {
                dir = appContext.getExternalFilesDir(null);
            }
            if (dir == null) {
                Log.w(TAG, "[VIPLE-XFER] download: getExternalFilesDir returned null");
                emit(appContext.getString(R.string.xfer_receive_failed, safeName + " (no_storage)"), true);
                postFailed(token, "no_storage");
                return;
            }
            //noinspection ResultOfMethodCallIgnored
            dir.mkdirs();
            // 同名檔已存在就換名字：直接覆寫的話，下載失敗時會把使用者先前收的檔一起刪掉
            java.io.File reserved = null;
            for (int i = 0; i < 1000 && reserved == null; i++) {
                java.io.File candidate = new java.io.File(dir, DownloadStoragePolicy.numberedName(safeName, i));
                try {
                    if (candidate.createNewFile()) {
                        reserved = candidate;
                    }
                } catch (IOException e) {
                    Log.w(TAG, "[VIPLE-XFER] download: cannot create a file in the app folder", e);
                    break;
                }
            }
            if (reserved == null) {
                emit(appContext.getString(R.string.xfer_receive_failed, safeName), true);
                postFailed(token, "io_error");
                return;
            }
            final java.io.File outFile = reserved;
            savedName = outFile.getName();
            appFolderPath = dir.getAbsolutePath();
            output = new DownloadOutput() {
                @Override
                public OutputStream open() throws IOException {
                    return new java.io.FileOutputStream(outFile);
                }

                @Override
                public void finish(boolean ok) {
                    if (!ok) {
                        //noinspection ResultOfMethodCallIgnored
                        outFile.delete();
                    }
                }
            };
            Log.i(TAG, "[VIPLE-XFER] download: using app external folder");
        } else {
            appFolderPath = null;
            ContentValues values = new ContentValues();
            values.put(MediaStore.Downloads.DISPLAY_NAME, safeName);
            values.put(MediaStore.Downloads.MIME_TYPE, "application/octet-stream");
            if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.Q) {
                values.put(MediaStore.Downloads.RELATIVE_PATH, Environment.DIRECTORY_DOWNLOADS);
                values.put(MediaStore.Downloads.IS_PENDING, 1);
                // §REVIEW-1219：不修——app 被強制結束時沒有任何路徑刪這筆 IS_PENDING 項目（之後怎麼處理由系統決定，repo 內驗不到）；
                // API 28 以下直接寫最終檔名，和使用者自己的檔分不出來，不可自動清。兩種都不會被續寫（每次下載都 insert 新項目）。
            } else {
                // §REVIEW-1103：API 29 以前沒有 RELATIVE_PATH，用 DATA 指定 Download 資料夾裡的實際路徑
                @SuppressWarnings("deprecation")
                java.io.File dir = Environment.getExternalStoragePublicDirectory(Environment.DIRECTORY_DOWNLOADS);
                //noinspection ResultOfMethodCallIgnored
                dir.mkdirs();
                // §REVIEW-1215 R041：不修——API 28 以下用 DATA 欄位指定路徑，同名檔已存在時的結果依裝置而定，要實機確認。
                values.put(MediaStore.MediaColumns.DATA, new java.io.File(dir, safeName).getAbsolutePath());
            }

            final Uri uri;
            try {
                uri = cr.insert(downloadsCollection(), values);
            } catch (Exception e) {
                if (isCanceled(token)) {
                    return;
                }
                Log.w(TAG, "[VIPLE-XFER] download failed", e);
                emit(appContext.getString(R.string.xfer_receive_failed, safeName), true);
                postFailed(token, "io_error");
                return;
            }
            if (uri == null) {
                Log.w(TAG, "[VIPLE-XFER] download: failed to allocate MediaStore entry");
                // §REVIEW-1104：前面已顯示 0% 進度，配置失敗提早返回也要通知失敗，否則畫面停在 0%
                emit(appContext.getString(R.string.xfer_receive_failed, safeName), true);
                postFailed(token, "mediastore_insert_failed");
                return;
            }
            output = new DownloadOutput() {
                @Override
                public OutputStream open() throws IOException {
                    return cr.openOutputStream(uri);
                }

                @Override
                public void finish(boolean ok) {
                    try {
                        if (ok) {
                            if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.Q) {
                                ContentValues done = new ContentValues();
                                done.put(MediaStore.Downloads.IS_PENDING, 0);
                                cr.update(uri, done, null, null);
                            }
                        } else {
                            cr.delete(uri, null, null);
                        }
                    } catch (Exception e) {
                        Log.w(TAG, "[VIPLE-XFER] download: MediaStore finalize failed: " + e.getMessage());
                    }
                }
            };
        }

        boolean ok = false;
        boolean canceled = false;
        OkHttpClient usedClient = null;
        try {
            Request req = new Request.Builder()
                    .url(baseHttpsUrl.newBuilder().addPathSegments("transfer/blob")
                            .addQueryParameter("token", token).build())
                    .get()
                    .build();
            // §REVIEW-1118B：跟 poll 共用同一顆 keep-alive client，不要每次新握一次手。
            usedClient = clientForNewCall();
            Call call = usedClient.newCall(req);
            activeCall.set(call);
            if (isCanceled(token)) {
                call.cancel();
            }
            int lastBucket = -1;
            boolean completed = false;
            try (Response resp = call.execute();
                 OutputStream out = output.open()) {
                if (resp.code() != 200 || resp.body() == null || out == null) {
                    throw new IOException("HTTP " + resp.code());
                }
                try (InputStream in = resp.body().byteStream()) {
                    byte[] buf = new byte[(int) CHUNK_BYTES];
                    int n;
                    while ((n = in.read(buf)) > 0) {
                        if (isCanceled(token)) {
                            canceled = true;
                            break;
                        }
                        error = limits.next(n, FileTransferClient::freeSpace);
                        if (error != null) {
                            throw new IOException(error + " got=" + (limits.done() + n) + " expected=" + expectedSize);
                        }
                        out.write(buf, 0, n);
                        int bucket = limits.bucket();
                        if (bucket != lastBucket) {
                            lastBucket = bucket;
                            int pct = bucket * 5;
                            emit(appContext.getString(R.string.xfer_receiving, safeName, pct), false);
                            reportProgress(token, limits.done(), expectedSize);
                        }
                    }
                }
                if (!canceled) {
                    // §REVIEW-1103：連線中途被切但沒報錯時大小會對不上，不能當成功
                    error = limits.finish();
                    if (error != null) {
                        throw new IOException(error + " got=" + limits.done() + " expected=" + expectedSize);
                    }
                    completed = true;
                }
            }
            // §REVIEW-1103：放在 try-with-resources 之後，輸出串流 close()（寫回儲存空間）失敗也算失敗
            ok = completed;
        } catch (Exception e) {
            if (isCanceled(token)) {
                canceled = true;
            } else {
                // §N.5.bug diagnostic (2026-05-14) — full stack trace
                noteTlsHandshakeFailure(usedClient, e);
                Log.w(TAG, "[VIPLE-XFER] download failed", e);
            }
        } finally {
            try {
                output.finish(ok);
            } catch (RuntimeException e) {
                Log.w(TAG, "[VIPLE-XFER] download: finalize failed: " + e.getMessage());
            }
        }

        if (canceled) {
            // cancelToken 已回報 canceled 並顯示訊息
        } else if (ok) {
            if (appFolderPath != null) {
                emit(appContext.getString(R.string.xfer_received_app_folder, savedName, appFolderPath), true);
            } else {
                emit(appContext.getString(R.string.xfer_received, safeName), true);
            }
            postDone(token);
        } else {
            // §REVIEW-1104：下載失敗也要通知 UI 進入終態，3 秒後才會收起進度浮層
            emit(appContext.getString(R.string.xfer_receive_failed, error == null ? safeName : safeName + " (" + error + ")"), true);
            postFailed(token, error == null ? "io_error" : error);
        }
        Log.i(TAG, "[VIPLE-XFER] download finished token=" + shortToken(token) + " ok=" + ok
                + " canceled=" + canceled + " bytes=" + limits.done());
    }

    /** §XFER-STORAGE：決定這次存公共 Downloads、先問權限，還是直接存 App 外部資料夾；被取消回 null。 */
    private DownloadStoragePolicy.Destination resolveDownloadDestination(String token) {
        boolean granted = hasWriteStoragePermission();
        boolean deniedBefore = appContext.getSharedPreferences(STORAGE_PREFS, Context.MODE_PRIVATE)
                .getBoolean(PREF_STORAGE_DENIED, false);
        DownloadStoragePolicy.Destination destination =
                DownloadStoragePolicy.beforeSave(Build.VERSION.SDK_INT, granted, deniedBefore);
        if (destination != DownloadStoragePolicy.Destination.REQUEST_PERMISSION) {
            return destination;
        }

        StoragePermissionWait waitResult = requestStoragePermissionAndWait(token);
        if (waitResult == StoragePermissionWait.CANCELED) {
            return null;
        }
        DownloadStoragePolicy.PermissionOutcome outcome;
        switch (waitResult) {
            case GRANTED:
                outcome = DownloadStoragePolicy.PermissionOutcome.GRANTED;
                break;
            case DENIED:
                outcome = DownloadStoragePolicy.PermissionOutcome.DENIED;
                break;
            default:
                outcome = DownloadStoragePolicy.PermissionOutcome.UNAVAILABLE;
                break;
        }
        // 拒絕已經在 onStoragePermissionResult 立即記下（包含等待被取消才回來的結果）
        return DownloadStoragePolicy.afterPermissionRequest(outcome);
    }

    private boolean hasWriteStoragePermission() {
        if (Build.VERSION.SDK_INT >= DownloadStoragePolicy.PUBLIC_DOWNLOADS_FROM_API) {
            return true;
        }
        return appContext.checkSelfPermission(Manifest.permission.WRITE_EXTERNAL_STORAGE)
                == PackageManager.PERMISSION_GRANTED;
    }

    /** §XFER-STORAGE：請 UI 開系統權限框，等在 transfer 執行緒；stop/cancel 會叫醒。 */
    private StoragePermissionWait requestStoragePermissionAndWait(String token) {
        StoragePermissionRequester requester = storagePermissionRequester;
        if (requester == null) {
            return StoragePermissionWait.UNAVAILABLE;
        }
        synchronized (storagePermissionLock) {
            storagePermissionWaitActive = true;
            storagePermissionResult = null;
        }
        try {
            requester.requestStoragePermission();
        } catch (RuntimeException e) {
            synchronized (storagePermissionLock) {
                storagePermissionWaitActive = false;
                storagePermissionResult = null;
            }
            Log.w(TAG, "[VIPLE-XFER] storage permission request failed: " + e.getMessage());
            return StoragePermissionWait.UNAVAILABLE;
        }
        synchronized (storagePermissionLock) {
            while (storagePermissionResult == null) {
                if (isCanceled(token) || !started) {
                    storagePermissionWaitActive = false;
                    storagePermissionResult = null;
                    return StoragePermissionWait.CANCELED;
                }
                try {
                    storagePermissionLock.wait(200);
                } catch (InterruptedException e) {
                    Thread.currentThread().interrupt();
                    storagePermissionWaitActive = false;
                    storagePermissionResult = null;
                    return isCanceled(token) || !started
                            ? StoragePermissionWait.CANCELED : StoragePermissionWait.UNAVAILABLE;
                }
            }
            storagePermissionWaitActive = false;
            StoragePermissionWait result = storagePermissionResult;
            storagePermissionResult = null;
            if (isCanceled(token) || !started) {
                return StoragePermissionWait.CANCELED;
            }
            return result;
        }
    }

    private void wakeStoragePermissionWait() {
        synchronized (storagePermissionLock) {
            storagePermissionLock.notifyAll();
        }
    }

    /** §XFER-STORAGE：還有沒被取消的下載在等權限結果嗎？已被取消／停止或已處理完的舊請求不要再開權限框。 */
    public boolean isAwaitingStoragePermission() {
        if (!started) {
            return false;
        }
        synchronized (storagePermissionLock) {
            if (!storagePermissionWaitActive) {
                return false;
            }
        }
        String token = activeToken.get();
        return token != null && !token.equals(canceledToken);
    }

    /** §XFER-STORAGE：Game 的 onRequestPermissionsResult 在 UI 執行緒呼叫。 */
    public void onStoragePermissionResult(boolean granted) {
        DownloadStoragePolicy.PermissionOutcome outcome = granted
                ? DownloadStoragePolicy.PermissionOutcome.GRANTED
                : DownloadStoragePolicy.PermissionOutcome.DENIED;
        if (DownloadStoragePolicy.rememberDenial(outcome)
                && Build.VERSION.SDK_INT < DownloadStoragePolicy.PUBLIC_DOWNLOADS_FROM_API) {
            rememberStoragePermissionDenied(appContext);
        }
        synchronized (storagePermissionLock) {
            if (storagePermissionWaitActive) {
                storagePermissionResult = granted
                        ? StoragePermissionWait.GRANTED : StoragePermissionWait.DENIED;
                storagePermissionLock.notifyAll();
            }
        }
        Log.i(TAG, "[VIPLE-XFER] storage permission granted=" + granted);
    }

    /** §XFER-STORAGE：Activity 不在前景／開不了權限框、或已有另一個權限框：這次直接存 App 資料夾，不算拒絕。 */
    public void onStoragePermissionUnavailable() {
        synchronized (storagePermissionLock) {
            if (storagePermissionWaitActive) {
                storagePermissionResult = StoragePermissionWait.UNAVAILABLE;
                storagePermissionLock.notifyAll();
            }
        }
        Log.i(TAG, "[VIPLE-XFER] storage permission unavailable; using app folder");
    }

    /** §XFER-STORAGE：記住拒絕過，之後不再要求；Game 在 client 已結束時也可以呼叫。 */
    public static void rememberStoragePermissionDenied(Context context) {
        context.getApplicationContext().getSharedPreferences(STORAGE_PREFS, Context.MODE_PRIVATE)
                .edit().putBoolean(PREF_STORAGE_DENIED, true).apply();
    }

    /** 下載資料夾所在的儲存空間還能寫多少；-1＝查不到 */
    private static long freeSpace() {
        try {
            return new StatFs(Environment.getExternalStorageDirectory().getPath()).getAvailableBytes();
        } catch (RuntimeException e) {
            return -1;
        }
    }

    // ── Handler: 使用者選的檔案上傳（§XFER-PICK，在傳輸執行緒上跑）─────────
    private void handlePickedUpload(String token, Uri srcUri, long chunkSize) throws Exception {
        ContentResolver cr = appContext.getContentResolver();
        String displayName = null;
        long size = -1;
        try (Cursor c = cr.query(srcUri, new String[]{OpenableColumns.DISPLAY_NAME, OpenableColumns.SIZE},
                null, null, null)) {
            if (c != null && c.moveToFirst()) {
                int idxName = c.getColumnIndex(OpenableColumns.DISPLAY_NAME);
                int idxSize = c.getColumnIndex(OpenableColumns.SIZE);
                if (idxName >= 0 && !c.isNull(idxName)) displayName = c.getString(idxName);
                if (idxSize >= 0 && !c.isNull(idxSize)) size = c.getLong(idxSize);
            }
        }
        String safeName = uploadName(displayName);
        if (safeName == null) {
            Log.w(TAG, "[VIPLE-XFER] pick upload: unusable display name (" + LogRedactor.describeFile(displayName) + ")");
            emit(appContext.getString(R.string.xfer_send_failed, displayName != null ? displayName : ""), true);
            postFailed(token, "bad_filename");
            return;
        }
        emit(appContext.getString(R.string.xfer_sending, safeName, 0), false);
        if (chunkSize > 0) {
            handleChunkedUpload(token, srcUri, safeName, size, chunkSize);  // §XFER-CHUNK
            return;
        }

        // Stream upload — OkHttp RequestBody 用 writeTo() 逐塊讀寫，不 buffer 整檔。
        // 大小不明（提供者沒給 SIZE）時送 size=0、不帶 Content-Length：server 改用剩餘磁碟空間當上限
        final long fileSize = size;
        final String fname = safeName;
        RequestBody body = new RequestBody() {
            @Override public MediaType contentType() {
                return MediaType.parse("application/octet-stream");
            }
            @Override public long contentLength() {
                return fileSize >= 0 ? fileSize : -1;
            }
            @Override public void writeTo(BufferedSink sink) throws IOException {
                long written = 0;
                int lastBucket = -1;
                try (InputStream in = cr.openInputStream(srcUri)) {
                    if (in == null) throw new IOException("openInputStream null");
                    try (Source src = Okio.source(in)) {
                        BufferedSource bs = Okio.buffer(src);
                        byte[] buf = new byte[(int) CHUNK_BYTES];
                        int n;
                        while ((n = bs.read(buf)) > 0) {
                            if (isCanceled(token)) {
                                throw new IOException("canceled");  // §REVIEW-1103
                            }
                            sink.write(buf, 0, n);
                            written += n;
                            if (fileSize > 0) {
                                int bucket = (int) (written * 20L / fileSize);
                                if (bucket != lastBucket && bucket <= 20) {
                                    lastBucket = bucket;
                                    int pct = bucket * 5;
                                    emit(appContext.getString(R.string.xfer_sending, fname, pct), false);
                                    // §REVIEW-1103：上傳方向 server 自己數 blob 位元組，不必再送進度
                                }
                            }
                        }
                    }
                }
            }
        };

        Request req = new Request.Builder()
                .url(baseHttpsUrl.newBuilder().addPathSegments("transfer/blob")
                        .addQueryParameter("token", token)
                        // §XFER-PICK：server 依這兩個決定 host 端的落地檔名與檢查長度
                        .addQueryParameter("filename", safeName)
                        .addQueryParameter("size", Long.toString(Math.max(fileSize, 0)))
                        .build())
                .post(body)
                .build();
        OkHttpClient usedClient = clientForNewCall();
        Call call = usedClient.newCall(req);
        activeCall.set(call);
        if (isCanceled(token)) {
            call.cancel();
        }
        boolean ok = false;
        boolean responded = false;
        try (Response resp = call.execute()) {
            responded = true;
            ok = resp.isSuccessful();
        } catch (Exception e) {
            if (!isCanceled(token)) {
                noteTlsHandshakeFailure(usedClient, e);
                Log.w(TAG, "[VIPLE-XFER] upload failed", e);
            }
        }
        boolean canceled = isCanceled(token);
        if (canceled) {
            // cancelToken 已回報 canceled 並顯示訊息
        } else if (ok) {
            emit(appContext.getString(R.string.xfer_sent, safeName), true);
        } else {
            emit(appContext.getString(R.string.xfer_send_failed, safeName), true);
            // server 有回應的話已自己 finalize；沒回應（連線失敗）才由這邊回報
            if (!responded) {
                postFailed(token, "upload_failed");
            }
        }
        Log.i(TAG, "[VIPLE-XFER] upload finished token=" + shortToken(token) + " ok=" + ok + " canceled=" + canceled
                + " size=" + fileSize);
    }

    // ── §XFER-CHUNK：分段上傳（在傳輸執行緒上跑）──────────────────────────
    /**
     * 每段一個 POST /transfer/chunk，記憶體只有一段（server 宣告的段大小，約 8 MiB）。這一段留在 buf 裡：
     * 連線斷了就退避重送；server 已寫了一部分時回 409 offset_mismatch＋next，從 next 接著送（一定落在 buf 內：
     * server 的位置只會因為我們送出的資料前進）。讀到檔尾才確定總長（部分提供者不給大小），最後 POST /transfer/chunk/finish。
     */
    private void handleChunkedUpload(String token, Uri srcUri, String safeName, long size, long segment) throws Exception {
        ContentResolver cr = appContext.getContentResolver();
        ChunkUploadPlan plan = new ChunkUploadPlan(size >= 0 ? size : -1, segment);
        final String shortToken = shortToken(token);
        final long declared = Math.max(size, 0);
        Log.i(TAG, "[VIPLE-XFER] chunked upload started token=" + shortToken + " size=" + size + " seg=" + segment);
        final long startNs = System.nanoTime();
        boolean ok = false;
        boolean canceled = false;
        boolean serverKnows = false;  // server 已經回了失敗（它自己收掉了），不必再回報
        String failReason = null;
        byte[] buf = new byte[(int) segment];
        long bufStart = 0;
        int bufLen = 0;
        int lastBucket = -1;
        boolean finishing = false;
        ChunkUploadPlan.Step step = new ChunkUploadPlan.Step(ChunkUploadPlan.Action.SEND_NEXT, 0, "");
        try (InputStream in = cr.openInputStream(srcUri)) {
            if (in == null) throw new IOException("openInputStream null");
            loop:
            while (true) {
                if (isCanceled(token)) {
                    canceled = true;
                    break;
                }
                switch (step.action) {
                    case FAIL:
                        failReason = step.reason;
                        break loop;
                    case RETRY_AFTER:
                        Log.i(TAG, "[VIPLE-XFER] chunked upload retry token=" + shortToken + " offset=" + plan.offset()
                                + " in_ms=" + step.delayMs);
                        if (!sleepUnlessCanceled(token, step.delayMs)) {
                            canceled = true;
                            break loop;
                        }
                        step = new ChunkUploadPlan.Step(finishing ? ChunkUploadPlan.Action.FINISH
                                : ChunkUploadPlan.Action.SEND_NEXT, 0, "");
                        continue;
                    case FINISH: {
                        finishing = true;
                        Request req = new Request.Builder()
                                .url(baseHttpsUrl.newBuilder().addPathSegments("transfer/chunk/finish")
                                        .addQueryParameter("token", token)
                                        .addQueryParameter("size", Long.toString(plan.offset()))
                                        .build())
                                .post(RequestBody.create(new byte[0], (MediaType) null))
                                .build();
                        ChunkResult r = executeChunkCall(token, req);
                        if (r.code == 200) {
                            ok = true;
                            break loop;
                        }
                        if (ChunkUploadPlan.classify(r.code, false, "busy".equals(r.error))
                                == ChunkUploadPlan.Reply.TRANSIENT) {
                            step = plan.onTransientError();
                            continue;
                        }
                        Log.w(TAG, "[VIPLE-XFER] chunked upload finish rejected token=" + shortToken
                                + " status=" + r.code + " error=" + r.error);
                        failReason = r.error.isEmpty() ? ("http_" + r.code) : r.error;
                        serverKnows = true;
                        break loop;
                    }
                    case SEND_NEXT:
                    default: {
                        finishing = false;
                        long off = plan.offset();
                        if (off == bufStart + bufLen) {
                            // 這一段送完了，讀下一段
                            bufStart = off;
                            int want = (int) plan.nextLength();
                            bufLen = readFully(in, buf, want);
                            if (bufLen < want) {
                                if (plan.totalKnown()) {
                                    failReason = "read_failed";  // 檔案在傳輸中被改短了
                                    break loop;
                                }
                                plan.noteEndOfData(off + bufLen);
                                if (bufLen == 0 && off > 0) {
                                    step = new ChunkUploadPlan.Step(ChunkUploadPlan.Action.FINISH, 0, "");
                                    continue;
                                }
                            }
                        } else if (off < bufStart || off > bufStart + bufLen) {
                            failReason = "bad_next";
                            break loop;
                        }
                        int start = (int) (off - bufStart);
                        int len = bufLen - start;
                        HttpUrl.Builder url = baseHttpsUrl.newBuilder().addPathSegments("transfer/chunk")
                                .addQueryParameter("token", token)
                                .addQueryParameter("offset", Long.toString(off));
                        if (off == 0) {
                            // 第一段決定 host 端的落地檔名（同整檔上傳）；重送時 server 已決定過會忽略
                            url.addQueryParameter("filename", safeName)
                                    .addQueryParameter("size", Long.toString(declared));
                        }
                        Request req = new Request.Builder()
                                .url(url.build())
                                .post(RequestBody.create(buf, MediaType.parse("application/octet-stream"), start, len))
                                .build();
                        ChunkResult r = executeChunkCall(token, req);
                        if (r.code < 0) {
                            canceled = true;
                            break loop;
                        }
                        switch (ChunkUploadPlan.classify(r.code, "offset_mismatch".equals(r.error) && r.hasNext,
                                "busy".equals(r.error))) {
                            case ACCEPTED:
                                if (!r.hasNext) {
                                    failReason = "bad_next";
                                    break loop;
                                }
                                step = plan.onAccepted(r.next, len);
                                if (size > 0) {
                                    int bucket = (int) (Math.min(plan.offset(), size) * 20L / size);
                                    if (bucket != lastBucket) {
                                        lastBucket = bucket;
                                        emit(appContext.getString(R.string.xfer_sending, safeName, bucket * 5), false);
                                    }
                                }
                                break;
                            case OFFSET_MISMATCH:
                                Log.i(TAG, "[VIPLE-XFER] chunked upload resync token=" + shortToken + " offset=" + off
                                        + " server_next=" + r.next);
                                step = plan.onOffsetMismatch(r.next);
                                break;
                            case TRANSIENT:
                                Log.i(TAG, "[VIPLE-XFER] chunked upload segment failed token=" + shortToken
                                        + " offset=" + off + " status=" + r.code + " error=" + r.error);
                                step = plan.onTransientError();
                                break;
                            case FATAL:
                            default:
                                Log.w(TAG, "[VIPLE-XFER] chunked upload rejected token=" + shortToken
                                        + " offset=" + off + " status=" + r.code + " error=" + r.error);
                                failReason = r.error.isEmpty() ? ("http_" + r.code) : r.error;
                                serverKnows = true;
                                break loop;
                        }
                        break;
                    }
                }
            }
        } catch (IOException | SecurityException e) {
            // 來源讀不到（提供者斷線、檔案被移走、權限被收回）：走同一個收尾，畫面要顯示失敗
            if (!isCanceled(token)) {
                Log.w(TAG, "[VIPLE-XFER] chunked upload: reading the source failed: " + e.getMessage());
                failReason = "read_failed";
                ok = false;
            }
        }
        if (isCanceled(token)) {
            canceled = true;
        }
        long ms = (System.nanoTime() - startNs) / 1000000L;
        if (canceled) {
            // cancelToken 已回報 canceled 並顯示訊息；server 刪暫存檔
        } else if (ok) {
            emit(appContext.getString(R.string.xfer_sent, safeName), true);
        } else {
            emit(appContext.getString(R.string.xfer_send_failed, safeName), true);
            if (!serverKnows) {
                // server 不知道 client 放棄了：告訴它（它會刪暫存檔；送不到的話閒置 120 秒後自己收）
                postFailed(token, failReason != null ? failReason : "upload_failed");
            }
        }
        double mbps = ms > 0 ? (plan.offset() / 1048576.0) / (ms / 1000.0) : 0.0;
        Log.i(TAG, "[VIPLE-XFER] chunked upload finished token=" + shortToken + " ok=" + ok + " canceled=" + canceled
                + " bytes=" + plan.offset() + " segs=" + plan.segmentsSent() + " retries=" + plan.retries()
                + " resyncs=" + plan.resyncs() + " ms=" + ms + String.format(java.util.Locale.ROOT, " MBps=%.1f", mbps)
                + (ok || canceled ? "" : " reason=" + failReason));
    }

    /** §XFER-CHUNK：一個分段請求的結果。code＝0：沒有 HTTP 回應（可重試）；code＜0：被取消。 */
    private static final class ChunkResult {
        int code;
        String error = "";
        boolean hasNext;
        long next;
    }

    private ChunkResult executeChunkCall(String token, Request req) {
        ChunkResult res = new ChunkResult();
        // 每個請求都重新拿共用的 client：握手失敗後 poll 會換一顆新的（clientStale），重試不可以一直用壞掉的那顆。
        // 每段的逾時：這段時間內沒有進出就當連線斷了，只重送這一段（整檔上傳時一卡住整檔重來）
        OkHttpClient shared = clientForNewCall();
        OkHttpClient client = shared.newBuilder()
                .writeTimeout(ChunkUploadPlan.SEGMENT_IDLE_TIMEOUT_MS, TimeUnit.MILLISECONDS)
                .readTimeout(ChunkUploadPlan.SEGMENT_IDLE_TIMEOUT_MS, TimeUnit.MILLISECONDS)
                .build();
        Call call = client.newCall(req);
        activeCall.set(call);
        if (isCanceled(token)) {
            call.cancel();
        }
        try (Response resp = call.execute()) {
            res.code = resp.code();
            ResponseBody b = resp.body();
            String text = b != null ? NvHTTP.readLimited(b, DownloadLimits.MAX_REPLY_BYTES) : "";
            try {
                JSONObject j = new JSONObject(text);
                res.error = j.optString("error", "");
                if (j.has("next")) {
                    res.next = j.getLong("next");
                    res.hasNext = true;
                }
            } catch (JSONException ignored) {
                // 本體不是 JSON（例如連線層的錯誤頁）：只看狀態碼
            }
        } catch (Exception e) {
            if (isCanceled(token)) {
                res.code = -1;
            } else {
                res.code = 0;
                noteTlsHandshakeFailure(shared, e);
                Log.i(TAG, "[VIPLE-XFER] chunk request failed: " + e.getMessage());
            }
        } finally {
            activeCall.compareAndSet(call, null);
        }
        return res;
    }

    /** §XFER-CHUNK：等 ms 毫秒，期間被取消（或執行緒被中斷）就回 false */
    private boolean sleepUnlessCanceled(String token, int ms) {
        long end = System.nanoTime() + ms * 1000000L;
        while (System.nanoTime() - end < 0) {
            if (isCanceled(token)) {
                return false;
            }
            try {
                Thread.sleep(100);
            } catch (InterruptedException e) {
                Thread.currentThread().interrupt();
                return false;
            }
        }
        return !isCanceled(token);
    }

    /** 讀滿 want 位元組或到檔尾，回傳實際讀到的長度 */
    private static int readFully(InputStream in, byte[] buf, int want) throws IOException {
        int got = 0;
        while (got < want) {
            int n = in.read(buf, got, want - got);
            if (n < 0) {
                break;
            }
            got += n;
        }
        return got;
    }

    private static Uri downloadsCollection() {
        return (Build.VERSION.SDK_INT >= Build.VERSION_CODES.Q)
                ? MediaStore.Downloads.EXTERNAL_CONTENT_URI
                : MediaStore.Files.getContentUri("external");
    }

    // ── Utilities ─────────────────────────────────────────────────────────
    /** §REVIEW-1103：非同步送出（見 resultExecutor 註解）。 */
    private void postResult(JSONObject obj) {
        try {
            resultExecutor.execute(() -> postResultSync(obj));
        } catch (RejectedExecutionException e) {
            // stop() 之後
        }
    }

    private void postResultSync(JSONObject obj) {
        OkHttpClient usedClient = null;
        try {
            RequestBody body = RequestBody.create(obj.toString(), MediaType.parse("application/json"));
            Request req = new Request.Builder()
                    .url(baseHttpsUrl.newBuilder().addPathSegments("transfer/result").build())
                    .post(body)
                    .build();
            // §REVIEW-1118B：跟 poll 同一顆 client。傳輸中的 Call 還在時不會在這裡換。
            usedClient = clientForNewCall();
            try (Response r = usedClient.newCall(req).execute()) {
                // ignore body
            }
        } catch (Exception e) {
            // §N.5.bug diagnostic — full stack trace, same root cause as
            // handleDownload SSL fail.
            noteTlsHandshakeFailure(usedClient, e);
            Log.w(TAG, "[VIPLE-XFER] postResult err", e);
        }
    }

    private void postDone(String token) {
        try {
            JSONObject obj = new JSONObject();
            obj.put("kind", "done");
            obj.put("token", token);
            postResult(obj);
        } catch (JSONException ignored) {}
    }

    private void postFailed(String token, String err) {
        try {
            JSONObject obj = new JSONObject();
            obj.put("kind", "failed");
            obj.put("token", token);
            obj.put("error", err);
            postResult(obj);
        } catch (JSONException ignored) {}
    }

    /**
     * §REVIEW-1103：下載（server→client）方向的進度回報，server 用它更新 Web UI 進度（server 看不到 client 收了多少）。
     * 非同步、合併：佇列裡已經有一筆還沒送就只換成最新值，不會在資料迴圈裡同步建 TLS 連線。
     */
    private void reportProgress(String token, long done, long total) {
        try {
            JSONObject obj = new JSONObject();
            obj.put("kind", "progress");
            obj.put("token", token);
            obj.put("direction", "in");
            obj.put("bytes_done", done);
            obj.put("total_bytes", total);
            if (pendingProgress.getAndSet(obj) == null) {
                try {
                    resultExecutor.execute(() -> {
                        JSONObject p = pendingProgress.getAndSet(null);
                        if (p != null) {
                            postResultSync(p);
                        }
                    });
                } catch (RejectedExecutionException e) {
                    pendingProgress.set(null);
                }
            }
        } catch (JSONException ignored) {}
    }

    private void emit(String msg, boolean terminal) {
        if (listener != null) listener.onStatus(msg, terminal);
    }

    /**
     * §XFER-PICK：選到的檔案的顯示名稱轉成 server 收得下的單一檔名：server 不接受的字元換成底線
     * （/ \ : * ? " < > | 與控制字元在部分提供者的名稱裡是合法的）。空的回 null。
     */
    private static String uploadName(String raw) {
        if (raw == null) return null;
        String forbidden = "/\\:*?\"<>|";
        StringBuilder sb = new StringBuilder(raw.length());
        for (int i = 0; i < raw.length(); ++i) {
            char ch = raw.charAt(i);
            sb.append(ch < 0x20 || forbidden.indexOf(ch) >= 0 ? '_' : ch);
        }
        String name = sb.toString().trim();
        if (name.isEmpty() || name.equals(".") || name.equals("..")) return null;
        if (name.length() > 200) {
            // server 上限 255 位元組（UTF-8）；保留副檔名、截短主檔名
            int dot = name.lastIndexOf('.');
            String ext = (dot > 0 && name.length() - dot <= 16) ? name.substring(dot) : "";
            name = name.substring(0, 200 - ext.length()) + ext;
        }
        return name;
    }

    private static String sanitizeFilename(String raw) {
        if (raw == null || raw.isEmpty() || raw.length() > 255) return null;
        if (raw.equals(".") || raw.equals("..")) return null;
        String forbidden = "/\\:*?\"<>|";
        for (int i = 0; i < raw.length(); ++i) {
            char ch = raw.charAt(i);
            if (ch < 0x20) return null;
            if (forbidden.indexOf(ch) >= 0) return null;
        }
        return raw;
    }
}
