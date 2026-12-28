package com.limelight.binding.audio;

import org.junit.Assert;
import org.junit.Test;

public class AudioBacklogPolicyTest {
    private static final int PACKET = 5;

    /** 每 5 ms 一包；每 everyMs 停 stallMs 再一次補來。裝置端墊 10 ms。回傳 {丟掉 ms, 斷音 ms, 結束時積壓 ms, 最後 10 秒丟掉 ms}。 */
    private static int[] run(AudioBacklogPolicy policy, int seconds, int stallMs, int everyMs, int calmAfterMs) {
        int queued = 0, held = 0, device = 10, dropped = 0, silent = 0, lateDropped = 0;
        for (int now = 0; now < seconds * 1000; now += PACKET) {
            final boolean stalled = now < calmAfterMs && now >= everyMs && now % everyMs < stallMs;
            if (stalled) {
                held++;
            } else {
                queued += 1 + held;
                held = 0;
            }
            // 裝置放掉一包的時間；有空位就從佇列補，要丟的不佔時間
            if (device >= PACKET) device -= PACKET; else silent += PACKET;
            while (queued > 0) {
                final int pending = (queued - 1) * PACKET;
                final boolean play = policy == null ? pending < 40 : policy.shouldPlay(pending, now);
                if (!play) {
                    queued--;
                    dropped += PACKET;
                    if (now >= (seconds - 10) * 1000) lateDropped += PACKET;
                } else if (device < 10) {
                    queued--;
                    device += PACKET;
                } else {
                    break;
                }
            }
        }
        return new int[]{dropped, silent, queued * PACKET, lateDropped};
    }

    @Test
    public void repeatedStallsStopCuttingTheSound() {
        final int[] before = run(null, 255, 100, 2500, Integer.MAX_VALUE);
        final int[] after = run(new AudioBacklogPolicy(PACKET), 255, 100, 2500, Integer.MAX_VALUE);
        System.out.println("100 ms stall every 2.5 s: before dropped/silent=" + before[0] + "/" + before[1]
                + " after=" + after[0] + "/" + after[1]);
        Assert.assertTrue("before " + before[0], before[0] > 3000);
        Assert.assertTrue("after " + after[0], after[0] <= 200);
        Assert.assertTrue("after silent " + after[1], after[1] <= 200);
    }

    @Test
    public void delayReturnsOnceTheNetworkIsCalm() {
        final AudioBacklogPolicy policy = new AudioBacklogPolicy(PACKET);
        final int[] r = run(policy, 90, 100, 2500, 30000);
        Assert.assertEquals(AudioBacklogPolicy.MIN_LIMIT_MS, policy.limitMs());
        Assert.assertTrue("backlog " + r[2], r[2] <= AudioBacklogPolicy.MIN_LIMIT_MS);
        Assert.assertEquals(0, r[3]);
    }

    @Test
    public void steadyNetworkAndSingleHiccupKeepTheOldLimit() {
        final AudioBacklogPolicy policy = new AudioBacklogPolicy(PACKET);
        Assert.assertEquals(0, run(policy, 60, 0, 1000, 0)[0]);
        Assert.assertEquals(40, policy.limitMs());
        Assert.assertFalse(policy.shouldPlay(60, 70000));
        Assert.assertFalse(policy.shouldPlay(55, 70001));
        Assert.assertTrue(policy.shouldPlay(35, 70002));
        Assert.assertEquals(40, policy.limitMs());
        Assert.assertTrue(policy.shouldPlay(60, 73000));  // 十秒內又一次：放寬
        Assert.assertEquals(65, policy.limitMs());
    }

    @Test
    public void limitNeverExceedsTheCap() {
        final AudioBacklogPolicy policy = new AudioBacklogPolicy(PACKET);
        for (int i = 0; i < 50; i++) policy.shouldPlay(145, i * 1000L);
        Assert.assertEquals(AudioBacklogPolicy.MAX_LIMIT_MS, policy.limitMs());
        Assert.assertFalse(policy.shouldPlay(120, 51000));
        Assert.assertTrue(policy.shouldPlay(115, 51001));
    }
}
