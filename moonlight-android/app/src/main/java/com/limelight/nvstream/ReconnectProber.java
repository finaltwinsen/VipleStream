package com.limelight.nvstream;

import java.util.List;
import java.util.concurrent.ExecutorService;
import java.util.concurrent.Executors;

/**
 * §AUTO-RECONNECT：等主機回來時，同時問它的每一條路（目前位址、其他已知位址、relay）。純 Java，不碰 Android API。
 *
 * §REVIEW-1223 R8 L3、R7 M2：原本只問斷線當下那個位址，換了網路就永遠問不到。各條路各自一條執行緒：
 * 連不到的位址要等連線逾時，不可以拖慢其他位址；一條路上一次還沒問完就不再加問，執行緒數不會超過路的數目。
 */
public final class ReconnectProber<T> {
    /** 排在後面的路先回時，再等前面的路一下（例如區網與外網同時通，優先用區網）。 */
    static final long PREFER_MS = 1000;

    /**
     * §REVIEW-1223：斷線前走區網時，先只問原本那個位址這麼久。Wi-Fi 斷一下就回來的時候，外網或 VPN 的位址一定先回，
     * 不等的話整場會改走行動數據，而且之後不會自己換回來。桌面 client 的 kOtherAddressAfterMs 是同一個數字。
     */
    public static final long LAN_HEAD_START_MS = 4000;

    public static final class Reply {
        public final AutoReconnect.Probe probe;
        /** 這次問到的 HTTPS 埠；0＝不知道。 */
        public final int httpsPort;

        public Reply(AutoReconnect.Probe probe, int httpsPort) {
            this.probe = probe;
            this.httpsPort = httpsPort;
        }
    }

    public static final class Found<T> {
        public final T target;
        public final Reply reply;

        Found(T target, Reply reply) {
            this.target = target;
            this.reply = reply;
        }
    }

    public interface Asker<T> {
        /** 在自己的執行緒上問一次，可以做網路 I/O。丟例外＝這次連不到。 */
        Reply ask(T target) throws Exception;
    }

    private final List<T> targets;
    private final Asker<T> asker;
    private final ExecutorService pool;
    private final Object lock = new Object();
    private final boolean[] busy;      // lock 保護
    private final Reply[] replies;     // lock 保護；只放有結論的（不是 UNREACHABLE）
    private final long othersFromNs;

    /**
     * @param targets     依優先順序排列。
     * @param headStartMs 建立後這段時間內只問第一個；0＝一開始就全部一起問。
     */
    public ReconnectProber(List<T> targets, Asker<T> asker, long headStartMs) {
        this.othersFromNs = System.nanoTime() + headStartMs * 1000000L;
        this.targets = targets;
        this.asker = asker;
        this.busy = new boolean[targets.size()];
        this.replies = new Reply[targets.size()];
        this.pool = Executors.newCachedThreadPool(r -> {
            Thread t = new Thread(r, "AutoReconnect-probe");
            t.setDaemon(true);
            return t;
        });
    }

    /**
     * 問一輪，最多等 waitMs；沒有結論就等滿（這就是兩輪之間的間隔）。
     * @return 有結論的那條路；null＝這段時間裡都還連不到。
     */
    public Found<T> poll(long waitMs) throws InterruptedException {
        final long deadlineNs = System.nanoTime() + waitMs * 1000000L;
        synchronized (lock) {
            final boolean onlyFirst = System.nanoTime() - othersFromNs < 0;
            for (int i = 0; i < busy.length; i++) {
                if (!busy[i] && (i == 0 || !onlyFirst)) {
                    busy[i] = true;
                    final int index = i;
                    pool.execute(() -> askOne(index));
                }
            }
            long preferUntilNs = 0;
            while (true) {
                final long nowNs = System.nanoTime();
                final int best = best();
                long untilNs = deadlineNs;
                if (best >= 0) {
                    if (preferUntilNs == 0) {
                        preferUntilNs = nowNs + PREFER_MS * 1000000L;
                    }
                    if (replies[best].probe != AutoReconnect.Probe.SAME_APP || !earlierStillBusy(best)
                            || nowNs - preferUntilNs >= 0) {
                        return new Found<>(targets.get(best), replies[best]);
                    }
                    untilNs = preferUntilNs;
                }
                else if (nowNs - deadlineNs >= 0) {
                    return null;
                }
                lock.wait(Math.max(1, (untilNs - nowNs + 999999L) / 1000000L));
            }
        }
    }

    /** 不再問了。正在問的那幾次會在自己的逾時內結束，結果不看。 */
    public void close() {
        pool.shutdownNow();
    }

    private void askOne(int index) {
        Reply reply = null;
        try {
            reply = asker.ask(targets.get(index));
        } catch (Exception ignored) {
            // 連不到（或回應看不懂）：下一輪再問
        } finally {
            synchronized (lock) {
                busy[index] = false;
                replies[index] = reply != null && reply.probe != AutoReconnect.Probe.UNREACHABLE ? reply : null;
                lock.notifyAll();
            }
        }
    }

    // 同一個 app 還在跑的優先，其次才是「連得到但 app 不在了」；同一種取排在前面的。-1＝都沒有結論
    private int best() {
        int other = -1;
        for (int i = 0; i < replies.length; i++) {
            if (replies[i] == null) {
                continue;
            }
            if (replies[i].probe == AutoReconnect.Probe.SAME_APP) {
                return i;
            }
            if (other < 0) {
                other = i;
            }
        }
        return other;
    }

    private boolean earlierStillBusy(int index) {
        for (int i = 0; i < index; i++) {
            if (busy[i]) {
                return true;
            }
        }
        return false;
    }
}
