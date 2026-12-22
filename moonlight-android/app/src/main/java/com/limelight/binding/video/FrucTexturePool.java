package com.limelight.binding.video;

/**
 * §FRUC-ANDROID-PRESENTER：補幀執行緒與顯示執行緒共用的貼圖，用參考計數決定什麼時候可以再寫。
 *
 * <p>同一張真實畫面會同時是「等著顯示」與「下一次補幀的上一張」，兩邊都放開之後才回到可用清單。
 * 這裡只管編號與計數，不碰 GL。</p>
 */
final class FrucTexturePool {
    private final int[] ids;
    private final int[] refs;
    private final long[] fences;  // 最後一次顯示用到它的 GL fence（0＝沒有）；重寫之前要先等
    private int next = 0;
    private boolean closed = false;

    FrucTexturePool(int[] textureIds) {
        ids = textureIds.clone();
        refs = new int[ids.length];
        fences = new long[ids.length];
    }

    /** 拿一張沒人在用的貼圖（計數 1）。等到 timeoutMs 還沒有、或已關閉就回 0。 */
    synchronized int acquire(long timeoutMs) {
        final long deadline = System.nanoTime() + timeoutMs * 1_000_000L;
        while (!closed) {
            for (int k = 0; k < ids.length; k++) {
                final int i = (next + k) % ids.length;
                if (refs[i] == 0) {
                    refs[i] = 1;
                    next = (i + 1) % ids.length;
                    return ids[i];
                }
            }
            final long leftMs = (deadline - System.nanoTime()) / 1_000_000L;
            if (leftMs <= 0) {
                return 0;
            }
            try {
                wait(leftMs);
            } catch (InterruptedException e) {
                Thread.currentThread().interrupt();
                return 0;
            }
        }
        return 0;
    }

    synchronized void retain(int id) {
        final int i = indexOf(id);
        if (i >= 0 && refs[i] > 0) {
            refs[i]++;
        }
    }

    synchronized void release(int id) {
        final int i = indexOf(id);
        if (i >= 0 && refs[i] > 0 && --refs[i] == 0) {
            notifyAll();
        }
    }

    /** 記下顯示端最後用到它的 fence，回傳被換掉的舊 fence（呼叫端負責刪）。 */
    synchronized long setFence(int id, long fence) {
        final int i = indexOf(id);
        if (i < 0) {
            return fence;
        }
        final long old = fences[i];
        fences[i] = fence;
        return old;
    }

    synchronized long takeFence(int id) {
        return setFence(id, 0L);
    }

    synchronized void close() {
        closed = true;
        notifyAll();
    }

    synchronized int freeCount() {
        int n = 0;
        for (int r : refs) {
            if (r == 0) {
                n++;
            }
        }
        return n;
    }

    private int indexOf(int id) {
        for (int i = 0; i < ids.length; i++) {
            if (ids[i] == id) {
                return i;
            }
        }
        return -1;
    }
}
