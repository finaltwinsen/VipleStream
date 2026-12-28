package com.limelight.binding.input.touch;

/**
 * 多點觸控原樣送給主機時，還是要認得「三指點一下＝開關鍵盤」。
 *
 * 手指一放下就已經送出去了，不能等看完整個手勢再決定（每一次觸控都會慢半拍）。所以照送，等第一根手指離開、確定是
 * 三指點一下時，再請主機把這幾根手指取消，不會在主機上變成點擊。四根以上、有滑動、按得久的都不算，照常送完。
 */
public final class ThreeFingerTap {
    public enum Step {
        /** 照常送給主機 */
        SEND,
        /** 認出是三指點一下：請主機取消全部手指，這個手勢剩下的都不送 */
        CANCEL,
        /** 已經認出來的手勢剩下的事件：不送 */
        DROP,
        /** 最後一根手指離開：開關鍵盤，不送 */
        TOGGLE
    }

    /** 第一根到第三根要在這段時間內放下，不然是兩指操作中途多碰到一下 */
    static final long GATHER_MS = 200;

    private final long tapMs;
    private final float slopPx;
    private final int[] ids = new int[3];
    private final float[] downX = new float[3];
    private final float[] downY = new float[3];
    private int known;
    private int maxFingers;
    private long firstDownAt;
    private long thirdDownAt;
    private boolean moved;
    private boolean taken;

    public ThreeFingerTap(long tapMs, float slopPx) {
        this.tapMs = tapMs;
        this.slopPx = slopPx;
    }

    public void reset() {
        known = 0;
        maxFingers = 0;
        moved = false;
        taken = false;
    }

    /** fingers＝這一根放下之後一共幾根 */
    public Step down(int fingers, int id, float x, float y, long at) {
        if (fingers <= 1) {
            reset();
            firstDownAt = at;
        }
        if (taken) {
            return Step.DROP;
        }
        maxFingers = Math.max(maxFingers, fingers);
        if (known < ids.length) {
            ids[known] = id;
            downX[known] = x;
            downY[known] = y;
            known++;
        }
        if (fingers == 3) {
            thirdDownAt = at;
        }
        return Step.SEND;
    }

    public Step move(int id, float x, float y) {
        if (taken) {
            return Step.DROP;
        }
        for (int i = 0; i < known && !moved; i++) {
            if (ids[i] == id) {
                moved = Math.hypot(x - downX[i], y - downY[i]) > slopPx;
            }
        }
        return Step.SEND;
    }

    /** fingers＝這一根離開之前一共幾根 */
    public Step up(int fingers, long at) {
        if (taken) {
            return fingers <= 1 ? Step.TOGGLE : Step.DROP;
        }
        if (fingers == 3 && maxFingers == 3 && !moved
                && thirdDownAt - firstDownAt <= GATHER_MS && at - thirdDownAt < tapMs) {
            taken = true;
            return Step.CANCEL;
        }
        return Step.SEND;
    }
}
