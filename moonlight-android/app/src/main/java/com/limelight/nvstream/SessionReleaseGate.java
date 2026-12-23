package com.limelight.nvstream;

import java.util.ArrayList;
import java.util.Iterator;
import java.util.List;
import java.util.function.BooleanSupplier;

/**
 * §RELEASE-GATE：同一個行程裡，上一場對某台主機的 /cancel 送完（或等到上限）之後，才開始對同一台主機的新場次。
 *
 * 場次結束時是先停連線、再由背景執行緒送 /cancel。主機只看「送的是不是擁有者」，分不出這個 /cancel 是哪一場的，
 * 所以它晚到、而新場次的 /launch 或 /resume 已經成功時，被關掉的是新場次。
 *
 * 用法：要送 /cancel 的一方在「決定要送」的當下（還在主執行緒、換執行緒之前）open()，送完 close()；
 * 新場次在自己的連線執行緒上 await()。等到上限時放行，並把還沒送出的那些標成作廢（beginSend() 回 false），
 * 它們之後就不可以再送。已經送出去的收不回來，那就是等到上限的殘餘風險。
 *
 * 另外回答「主機說還在跑的這個 app，是不是我們自己剛結束的那一場」（isEnding()）。/cancel 送到、主機收完、
 * 下一次輪詢之前，app 清單看到的執行中 app 是舊的；這段時間點 app 應該直接開始，不是跳「繼續／結束」選單。
 *
 * 純 Java，不碰 Android API（單元測試直接跑）。主機的識別用伺服器憑證：同一台主機可能經不同位址連。
 */
public final class SessionReleaseGate {
    /** 新場次最多等多久。桌面 client 的 /cancel 逾時也是 30 秒。主機連不上時 /cancel 5 秒就會失敗，不會等滿。 */
    public static final long MAX_WAIT_MS = 30000;

    /**
     * 上一場的 /cancel 經中繼送時，另外多等這麼久。主機收遊戲可以到 30 秒，外加連上中繼與結束後再問一次狀態；
     * 先放行的話，主機還在處理的那次 /cancel 會關到新場次。連不上中繼時約 10 秒就會失敗，不會等滿。
     */
    static final long RELAY_EXTRA_WAIT_MS = 15000;

    /** /cancel 成功之後，多久以內主機狀態的快取可能還沒更新。輪詢間隔約 1.5～3 秒，留一次逾時的餘裕。 */
    static final long STALE_RUNNING_MS = 5000;

    /** 同上，只能走中繼的主機：狀態 12 秒才問一次（RelayPollState.PROXY_INTERVAL_MS），加上輪詢與轉送的時間。 */
    static final long RELAY_STALE_RUNNING_MS = 17000;

    // 放棄等待（使用者離開）沒有人會來叫醒，所以分段等、每段回頭看一次
    private static final long WAIT_SLICE_MS = 100;

    /** 整個行程共用的一份。 */
    public static final SessionReleaseGate SHARED = new SessionReleaseGate();

    public enum Outcome {
        /** 沒有東西要等。 */
        CLEAR,
        /** 等過，上一場的 /cancel 都結束了。 */
        RELEASED,
        /** 等到上限，放行；還沒送出的 /cancel 已作廢。 */
        TIMED_OUT,
        /** 等的途中呼叫端不要了（使用者離開）。 */
        ABORTED
    }

    public final class Ticket {
        private final Object host;
        private final int appId;
        private boolean superseded;
        private boolean viaRelay;

        private Ticket(Object host, int appId) {
            this.host = host;
            this.appId = appId;
        }

        /** 這次 /cancel 經中繼送：比直連久，等的人多給 RELAY_EXTRA_WAIT_MS。開始送之前呼叫。 */
        public void markViaRelay() {
            synchronized (pending) {
                viaRelay = true;
            }
        }

        /** 主機確認 app 已經結束。失敗時不要呼叫：app 可能真的還在跑，清單要照舊開選單。 */
        public void markReleased() {
            synchronized (pending) {
                if (superseded) {
                    return;  // 新場次已經開始，主機回報在跑的可能就是它，清單要照舊開選單
                }
                endedHost = host;
                endedAppId = appId;
                endedAtNs = System.nanoTime();
                endedStaleMs = viaRelay ? relayStaleRunningMs : staleRunningMs;
            }
        }

        /** 真的要送出 /cancel 的那一刻問一次。回 false＝新場次已經等不及先開始了，不可以再送。 */
        public boolean beginSend() {
            synchronized (pending) {
                return !superseded;
            }
        }

        /** 送完、失敗或決定不送時呼叫。重複呼叫沒有作用。 */
        public void close() {
            synchronized (pending) {
                for (Iterator<Ticket> it = pending.iterator(); it.hasNext(); ) {
                    if (it.next() == this) {
                        it.remove();
                        break;
                    }
                }
                pending.notifyAll();
            }
        }
    }

    private final long staleRunningMs;
    private final long relayStaleRunningMs;
    private final long relayExtraWaitMs;

    public SessionReleaseGate() {
        this(STALE_RUNNING_MS, RELAY_STALE_RUNNING_MS, RELAY_EXTRA_WAIT_MS);
    }

    // 測試用：不必真的等那麼久
    SessionReleaseGate(long staleRunningMs, long relayStaleRunningMs, long relayExtraWaitMs) {
        this.staleRunningMs = staleRunningMs;
        this.relayStaleRunningMs = relayStaleRunningMs;
        this.relayExtraWaitMs = relayExtraWaitMs;
    }

    private final List<Ticket> pending = new ArrayList<>();
    // 最近一次確認結束的 app（pending 的鎖保護）；endedHost 為 null＝沒有
    private Object endedHost;
    private int endedAppId;
    private long endedAtNs;
    private long endedStaleMs;

    /**
     * @param host  主機識別；null（不知道是哪一台）的票不會讓任何人等。
     * @param appId 這個 /cancel 要結束的 app；0＝不知道。
     */
    public Ticket open(Object host, int appId) {
        Ticket ticket = new Ticket(host, appId);
        synchronized (pending) {
            pending.add(ticket);
        }
        return ticket;
    }

    /**
     * 主機回報在跑的 runningAppId 是不是我們自己正在結束、或剛剛確認結束的那一場。不會等待，主執行緒可以呼叫。
     * 別台裝置開的、意外斷線留在主機上的（沒有送 /cancel）、/cancel 失敗的，都回 false。
     */
    public boolean isEnding(Object host, int runningAppId) {
        if (runningAppId == 0) {
            return false;
        }
        synchronized (pending) {
            for (Ticket t : pending) {
                if (matches(t, host) && t.appId == runningAppId) {
                    return true;
                }
            }
            return host != null && host.equals(endedHost) && endedAppId == runningAppId
                    && System.nanoTime() - endedAtNs < endedStaleMs * 1000000L;
        }
    }

    /** 不可以在主執行緒呼叫。要等的有一個經中繼送時，上限是 maxWaitMs 加 RELAY_EXTRA_WAIT_MS。 */
    public Outcome await(Object host, long maxWaitMs, BooleanSupplier aborted) throws InterruptedException {
        final long deadline = System.nanoTime() + maxWaitMs * 1000000L;
        boolean waited = false;
        synchronized (pending) {
            while (hasPending(host)) {
                if (aborted.getAsBoolean()) {
                    return Outcome.ABORTED;
                }
                // 等的途中才知道要經中繼送的也算，所以每一輪都重算
                long leftMs = (deadline - System.nanoTime() + 999999L) / 1000000L
                        + (hasPendingViaRelay(host) ? relayExtraWaitMs : 0);
                if (leftMs <= 0) {
                    for (Ticket t : pending) {
                        if (matches(t, host)) {
                            t.superseded = true;
                        }
                    }
                    forgetEnded(host);
                    return Outcome.TIMED_OUT;
                }
                waited = true;
                pending.wait(Math.min(leftMs, WAIT_SLICE_MS));
            }
            forgetEnded(host);
        }
        return waited ? Outcome.RELEASED : Outcome.CLEAR;
    }

    // 新場次要開始了：之後主機回報在跑的就是它，不可以再當成「剛結束的」。呼叫端要拿著 pending 的鎖
    private void forgetEnded(Object host) {
        if (host != null && host.equals(endedHost)) {
            endedHost = null;
        }
    }

    private boolean hasPending(Object host) {
        for (Ticket t : pending) {
            if (matches(t, host)) {
                return true;
            }
        }
        return false;
    }

    private boolean hasPendingViaRelay(Object host) {
        for (Ticket t : pending) {
            if (matches(t, host) && t.viaRelay) {
                return true;
            }
        }
        return false;
    }

    // 已作廢的不必再等：它不會再送，或早就送出去、上一個新場次已經等滿過一次
    private static boolean matches(Ticket t, Object host) {
        return !t.superseded && host != null && host.equals(t.host);
    }
}
