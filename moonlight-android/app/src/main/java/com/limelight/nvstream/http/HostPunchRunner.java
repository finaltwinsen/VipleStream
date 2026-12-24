package com.limelight.nvstream.http;

import java.io.FileNotFoundException;
import java.security.cert.X509Certificate;

import com.limelight.LimeLog;

import okhttp3.Call;

/**
 * §TS-PUNCH（2026-12-24）：Android 開場時在背景請 Tailscale 主機先打一輪洞。
 *
 * 只持有位址、埠、釘選憑證與 crypto provider，不持有 Activity；不等待結果、失敗只記一行 log，
 * 絕不影響開場。stop() 會立刻取消在途的 HTTPS 請求、叫醒等待中的執行緒並結束它。
 * 主機端點是 /viple/tspunch，連線 2 秒、讀取 3 秒；規則在 HostPunchPolicy。
 */
public final class HostPunchRunner {
    private static final int CONNECT_TIMEOUT_MS = 2000;
    private static final int READ_TIMEOUT_MS = 3000;

    private final String address;
    private final int httpPort;
    private final int httpsPort;
    private final String uniqueId;
    private final X509Certificate serverCert;
    private final LimelightCryptoProvider cryptoProvider;
    private final HostPunchPolicy policy = new HostPunchPolicy();
    private final Object lock = new Object();
    private boolean startRequested;
    private boolean stopRequested;
    private Thread worker;
    private Call activeCall;

    private final NvHTTP.HostPunchCallGate callGate = new NvHTTP.HostPunchCallGate() {
        @Override
        public boolean beforeExecute(Call call) {
            synchronized (lock) {
                if (stopRequested) {
                    return false;
                }
                activeCall = call;
                return true;
            }
        }

        @Override
        public void afterExecute(Call call) {
            synchronized (lock) {
                if (activeCall == call) {
                    activeCall = null;
                }
            }
        }
    };

    public HostPunchRunner(String address, int httpPort, int httpsPort, String uniqueId,
                           X509Certificate serverCert, LimelightCryptoProvider cryptoProvider) {
        this.address = address;
        this.httpPort = httpPort;
        this.httpsPort = httpsPort;
        this.uniqueId = uniqueId;
        this.serverCert = serverCert;
        this.cryptoProvider = cryptoProvider;
    }

    public void start() {
        Thread thread;
        synchronized (lock) {
            if (startRequested || stopRequested) {
                return;
            }
            startRequested = true;
            thread = new Thread(new Runnable() {
                @Override
                public void run() {
                    runPunch();
                }
            }, "viple-ts-punch");
            thread.setDaemon(true);
            worker = thread;
        }
        try {
            thread.start();
        } catch (RuntimeException e) {
            synchronized (lock) {
                worker = null;
                stopRequested = true;
            }
            LimeLog.warning("[VIPLE-TS-PATH] host punch thread could not start: " + e.getClass().getSimpleName());
        }
    }

    public void stop() {
        Call call;
        Thread thread;
        synchronized (lock) {
            stopRequested = true;
            policy.cancel();
            call = activeCall;
            activeCall = null;
            thread = worker;
            lock.notifyAll();
        }
        if (call != null) {
            try {
                call.cancel();
            } catch (RuntimeException ignored) {
            }
        }
        if (thread != null && thread != Thread.currentThread()) {
            thread.interrupt();
            try {
                thread.join(200);
            } catch (InterruptedException e) {
                Thread.currentThread().interrupt();
            }
        }
    }

    private boolean isStopped() {
        synchronized (lock) {
            return stopRequested;
        }
    }

    private static long nowMs() {
        return System.nanoTime() / 1000000L;
    }

    private void runPunch() {
        try {
            if (!policy.start(address, nowMs())) {
                return;
            }
            NvHTTP punchHttp;
            try {
                punchHttp = new NvHTTP(new ComputerDetails.AddressTuple(address, httpPort),
                        httpsPort, uniqueId, serverCert, cryptoProvider);
            } catch (Exception e) {
                policy.onFailure(nowMs());
                if (!isStopped()) {
                    LimeLog.warning("[VIPLE-TS-PATH] host punch failed: " + e.getClass().getSimpleName());
                }
                return;
            }
            while (true) {
                if (isStopped()) {
                    return;
                }
                long now = nowMs();
                if (!policy.shouldCall(now)) {
                    long delay = policy.nextDelayMs(now);
                    if (delay < 0) {
                        return;
                    }
                    synchronized (lock) {
                        if (stopRequested) {
                            return;
                        }
                        if (delay > 0) {
                            lock.wait(delay);
                        }
                    }
                    continue;
                }
                long remaining = policy.remainingMs(now);
                if (remaining <= 0) {
                    return;
                }
                int callTimeoutMs = (int) Math.min(CONNECT_TIMEOUT_MS + READ_TIMEOUT_MS, remaining);
                String response;
                try {
                    response = punchHttp.requestHostPunch(CONNECT_TIMEOUT_MS, READ_TIMEOUT_MS,
                            callTimeoutMs, callGate);
                } catch (FileNotFoundException e) {
                    if (isStopped()) {
                        return;
                    }
                    policy.onNotFound(nowMs());
                    LimeLog.info("[VIPLE-TS-PATH] host punch: this host has no /viple/tspunch (older server) - not retrying");
                    return;
                } catch (HostHttpResponseException e) {
                    if (isStopped()) {
                        return;
                    }
                    policy.onFailure(nowMs());
                    LimeLog.warning("[VIPLE-TS-PATH] host punch failed: HTTP " + e.getErrorCode());
                    return;
                } catch (Exception e) {
                    if (isStopped()) {
                        return;
                    }
                    policy.onFailure(nowMs());
                    LimeLog.warning("[VIPLE-TS-PATH] host punch failed: " + e.getClass().getSimpleName());
                    return;
                }
                if (isStopped()) {
                    return;
                }
                String result;
                String path;
                try {
                    result = trimOrNull(NvHTTP.getXmlString(response, "Result", false));
                    path = trimOrNull(NvHTTP.getXmlString(response, "Path", false));
                } catch (Exception e) {
                    policy.onFailure(nowMs());
                    if (!isStopped()) {
                        LimeLog.warning("[VIPLE-TS-PATH] host punch failed: " + e.getClass().getSimpleName());
                    }
                    return;
                }
                if (isStopped()) {
                    return;
                }
                LimeLog.info("[VIPLE-TS-PATH] host punch -> Result=" + logField(result)
                        + " Path=" + logField(path));
                if (!policy.onResponse(result, path, nowMs())) {
                    return;
                }
            }
        } catch (InterruptedException e) {
            // stop() 叫醒等待中的執行緒
        } catch (Throwable t) {
            if (!isStopped()) {
                LimeLog.warning("[VIPLE-TS-PATH] host punch failed: " + t.getClass().getSimpleName());
            }
        }
    }

    private static String trimOrNull(String value) {
        if (value == null) {
            return null;
        }
        String trimmed = value.trim();
        return trimmed.isEmpty() ? null : trimmed;
    }

    // 主機回的值只留可列印字元、最多 24 字；不含位址。
    private static String logField(String value) {
        if (value == null) {
            return "?";
        }
        StringBuilder out = new StringBuilder();
        for (int i = 0; i < value.length() && out.length() < 24; i++) {
            char c = value.charAt(i);
            out.append(c >= 32 && c != 127 ? c : '?');
        }
        return out.length() == 0 ? "?" : out.toString();
    }
}
