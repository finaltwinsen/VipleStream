package com.limelight.binding.audio;

import static org.junit.Assert.assertEquals;
import static org.junit.Assert.assertTrue;

import org.junit.Test;

import java.util.Random;

public class AudioPlayoutPolicyTest {
    /** 每包 5 ms、線路隨機停 lo～hi 毫秒的模擬（5 分鐘）：回傳空了超過 2 ms 的次數。 */
    private static int dryCount(int lo, int hi, int everyMs, boolean adapt) {
        final Random random = new Random(1);
        final AudioPlayoutPolicy p = new AudioPlayoutPolicy(5, 10);
        final AudioBacklogPolicy backlog = new AudioBacklogPolicy(5);
        int queued = 0;
        int sent = 0;
        int track = 0;
        int dry = 0;
        int emptyMs = 100;  // 開場還沒有聲音，不算
        int stallEnd = -1;
        int nextStall = everyMs;
        for (int t = 0; t < 300000; t++) {
            if (t == nextStall) {
                stallEnd = t + lo + random.nextInt(hi - lo + 1);
                nextStall = t + everyMs / 2 + random.nextInt(everyMs);
            }
            while (t >= stallEnd && sent * 5 <= t) {
                sent++;
                queued++;
            }
            track = Math.max(0, track - 1);
            while (queued > 0 && track <= 5) {
                queued--;
                final int pending = queued * 5;
                if (!backlog.shouldPlay(adapt ? p.excessMs(pending) : pending, t)) {
                    continue;
                }
                final int silence = adapt ? p.silenceBefore(pending, t) : 0;
                track += silence + 5;
                p.written(silence + 5, t + Math.max(0, track - 10));
            }
            emptyMs = track > 0 ? 0 : emptyMs + 1;
            if (emptyMs == 3) {
                dry++;
            }
        }
        return dry;
    }

    @Test
    public void repeatedStallsAreMostlyCovered() {
        for (int[] stall : new int[][] {{40, 60, 5000}, {50, 100, 10000}, {80, 100, 20000}}) {
            final int before = dryCount(stall[0], stall[1], stall[2], false);
            final int after = dryCount(stall[0], stall[1], stall[2], true);
            assertTrue(stall[0] + "-" + stall[1] + " ms: " + before + " -> " + after, after * 3 <= before);
        }
    }

    @Test
    public void stallTooLongToCoverAddsNoDelay() {
        final AudioPlayoutPolicy p = new AudioPlayoutPolicy(5, 10);
        p.written(5, 0);
        assertEquals(0, p.silenceBefore(0, 250));
        assertEquals(1, p.underruns());
        assertEquals(0, p.targetMs());
    }

    @Test
    public void steadyLineAddsNothing() {
        final AudioPlayoutPolicy p = new AudioPlayoutPolicy(5, 10);
        for (int t = 0; t < 60000; t += 5) {
            assertEquals(0, p.silenceBefore(0, t));
            p.written(5, t);
        }
        assertEquals(0, p.targetMs());
        assertEquals(0, p.underruns());
    }

    @Test
    public void hostSilenceIsNotAnUnderrun() {
        final AudioPlayoutPolicy p = new AudioPlayoutPolicy(5, 10);
        p.written(5, 0);
        assertEquals(0, p.silenceBefore(0, 5000));
        assertEquals(0, p.underruns());
    }

    @Test
    public void targetIsBoundedAndGivenBack() {
        final AudioPlayoutPolicy p = new AudioPlayoutPolicy(5, 10);
        p.written(5, 0);
        assertEquals(AudioPlayoutPolicy.MAX_TARGET_MS - 20, p.silenceBefore(20, 95));
        assertEquals(AudioPlayoutPolicy.MAX_TARGET_MS, p.targetMs());
        long t = 95;
        for (; t < 95 + 5 * AudioPlayoutPolicy.DECAY_AFTER_MS; t += 5) {
            p.written(5, t);
            p.silenceBefore(40, t + 5);
        }
        assertEquals(0, p.targetMs());
    }

    @Test
    public void newTrackIsNotAnUnderrun() {
        final AudioPlayoutPolicy p = new AudioPlayoutPolicy(5, 10);
        p.written(5, 0);
        p.trackChanged(20);
        assertEquals(0, p.silenceBefore(0, 200));
        assertEquals(0, p.underruns());
    }

    @Test
    public void nearlyFullQueueStillCountsAsBacklog() {
        final AudioPlayoutPolicy p = new AudioPlayoutPolicy(5, 10);
        p.written(5, 0);
        p.silenceBefore(0, 95);
        assertEquals(20, p.excessMs(100));
        assertEquals(130, p.excessMs(130));
    }
}
