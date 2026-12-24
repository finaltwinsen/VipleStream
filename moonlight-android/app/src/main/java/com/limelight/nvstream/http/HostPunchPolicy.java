package com.limelight.nvstream.http;

import java.net.InetAddress;

/**
 * §TS-PUNCH（2026-12-24）：Android 開串流時要不要請主機 {@code /viple/tspunch}、多久再叫、什麼時候停（純 Java）。
 *
 * 只有主機位址是 Tailscale 位址（IPv4 100.64.0.0/10、IPv6 fd7a:115c:a1e0::/48）才叫。
 * 主機端目前只認 IPv4（來源是 fd7a: 時 request_punch 回 Result=not_tailscale、Path=unknown），所以 IPv6 叫一次就停。
 * 第一次回應的 Path 是主機上一輪看到的結果，還沒有紀錄時是 unknown；relay 或 unknown 都每 3 秒再問一次，
 * 直到 direct、主機已經在監看（watching）、主機不認這個位址（not_tailscale）、主機不可用、404、失敗、
 * 場次建立完成、取消或整段 30 秒。每次只由呼叫端序列化地問，不並行。
 */
public final class HostPunchPolicy {
    public static final long RETRY_INTERVAL_MS = 3000L;
    public static final long MAX_DURATION_MS = 30000L;

    private boolean started;
    private boolean done;
    private boolean unsupported;
    private long startedAtMs;
    private long nextCallAtMs;

    public static boolean isTailscaleAddress(String addressStr) {
        if (addressStr == null || addressStr.isEmpty()) {
            return false;
        }
        try {
            byte[] bytes = InetAddress.getByName(addressStr).getAddress();
            if (bytes.length == 4) {
                return (bytes[0] & 0xFF) == 100 && (bytes[1] & 0xC0) == 0x40;
            } else if (bytes.length == 16) {
                return (bytes[0] & 0xFF) == 0xFD && (bytes[1] & 0xFF) == 0x7A
                        && (bytes[2] & 0xFF) == 0x11 && (bytes[3] & 0xFF) == 0x5C
                        && (bytes[4] & 0xFF) == 0xA1 && (bytes[5] & 0xFF) == 0xE0;
            }
        } catch (Exception ignored) {
        }
        return false;
    }

    public boolean start(String address, long nowMs) {
        return start(isTailscaleAddress(address), nowMs);
    }

    public boolean start(boolean tailscaleAddress, long nowMs) {
        if (started) {
            return !done;
        }
        started = true;
        if (!tailscaleAddress) {
            done = true;
            return false;
        }
        startedAtMs = nowMs;
        nextCallAtMs = nowMs;
        return true;
    }

    public boolean isStarted() {
        return started;
    }

    public boolean isDone() {
        return done;
    }

    public boolean isUnsupported() {
        return unsupported;
    }

    public boolean shouldCall(long nowMs) {
        if (!started || done) {
            return false;
        }
        if (nowMs - startedAtMs >= MAX_DURATION_MS) {
            done = true;
            return false;
        }
        return nowMs >= nextCallAtMs;
    }

    /** 沒在等就回 -1；否則回還要等幾毫秒（0＝現在可以叫）。 */
    public long nextDelayMs(long nowMs) {
        if (!started || done) {
            return -1;
        }
        long deadline = startedAtMs + MAX_DURATION_MS;
        if (nowMs >= deadline || nextCallAtMs >= deadline) {
            done = true;
            return -1;
        }
        long wait = nextCallAtMs - nowMs;
        return wait > 0 ? wait : 0;
    }

    /** 距開始滿 30 秒還剩幾毫秒；還沒開始、已停或已到時回 0。 */
    public long remainingMs(long nowMs) {
        if (!started || done) {
            return 0;
        }
        long remaining = startedAtMs + MAX_DURATION_MS - nowMs;
        if (remaining <= 0) {
            done = true;
            return 0;
        }
        return remaining;
    }

    /** 收到主機 XML 的 Result／Path（字串照主機 tailscale_path.cpp 的 punch_name，用連字號）。回 true＝排下一次（3 秒後）；false＝這個場次不用再叫。 */
    public boolean onResponse(String result, String path, long nowMs) {
        if (!started || done) {
            return false;
        }
        if (nowMs - startedAtMs >= MAX_DURATION_MS) {
            done = true;
            return false;
        }
        if ("direct".equals(path)) {
            done = true;
            return false;
        }
        if ("not-tailscale".equals(result) || "watching".equals(result)
                || "unavailable".equals(result)) {
            done = true;
            return false;
        }
        boolean pathSaysRetry = "relay".equals(path) || "unknown".equals(path);
        boolean resultAllowsRetry = "started".equals(result) || "rate-limited".equals(result)
                || "busy".equals(result);
        if (!pathSaysRetry || !resultAllowsRetry) {
            done = true;
            return false;
        }
        nextCallAtMs = nowMs + RETRY_INTERVAL_MS;
        if (nextCallAtMs - startedAtMs >= MAX_DURATION_MS) {
            done = true;
            return false;
        }
        return true;
    }

    /** HTTP 404：舊主機沒有這個端點，只叫這一次。 */
    public void onNotFound(long nowMs) {
        unsupported = true;
        done = true;
    }

    /** 連線、逾時或解析失敗：不再重試，呼叫端只記一行 log。 */
    public void onFailure(long nowMs) {
        done = true;
    }

    /** 場次已經建立，主機那一端會自己接手打洞。 */
    public void onSessionEstablished(long nowMs) {
        done = true;
    }

    /** 使用者取消、離開畫面或開場流程結束。 */
    public void cancel() {
        done = true;
    }
}
