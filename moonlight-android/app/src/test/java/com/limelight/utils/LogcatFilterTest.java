package com.limelight.utils;

import static org.junit.Assert.assertFalse;
import static org.junit.Assert.assertTrue;

import org.junit.Test;

/** §LOGHYG-ANDROID-STATS：系統每 5 秒一行的解碼器統計，正常時只留每分鐘一行。 */
public class LogcatFilterTest {
    private static String stats(String time, String render, String drop, String dqout) {
        return "11-26 " + time + " 21145 21544 I MediaCodec: [mId: 0] [video-debug-dec] state 6 Stats 5003ms:"
                + "Client:com.example,Component:c2.qti.hevc.decoder,Qin:386(Avg:12ms),DQin:386/386,"
                + "Render:" + render + ",Drop:" + drop + ",DQout:" + dqout;
    }

    private static boolean keep(String line) {
        // 上一行有沒有留都不影響：帶檔頭的行不是續行
        boolean kept = LogDrop.keepLogcatLine(line, true);
        assertTrue(kept == LogDrop.keepLogcatLine(line, false));
        return kept;
    }

    @Test
    public void routineStatsKeepOnePerMinute() {
        assertTrue(keep(stats("20:10:00.495", "386(Avg:12ms)", "0", "386/772")));
        assertTrue(keep(stats("20:10:04.999", "386(Avg:12ms)", "0", "386/772")));
        assertFalse(keep(stats("20:10:05.000", "386(Avg:12ms)", "0", "386/772")));
        assertFalse(keep(stats("20:10:50.498", "386(Avg:12ms)", "0", "386/772")));
        assertFalse(keep(stats("20:10:14.498", "386(Avg:12ms)", "0", "386/772")));
    }

    @Test
    public void dropsAndStallsAlwaysKept() {
        assertTrue(keep(stats("20:10:45.495", "324(Avg:15ms)", "3", "327/674")));
        assertTrue(keep(stats("20:10:45.495", "0(Avg:0ms)", "0", "386/772")));
        assertTrue(keep(stats("20:10:45.495", "386(Avg:12ms)", "0", "0/12")));
    }

    @Test
    public void otherCodecLinesUnchanged() {
        assertTrue(keep("11-26 20:10:45.495 1 2 W MediaCodec: onReleaseOutputBuffer dropped"));
        assertTrue(keep("11-26 20:10:45.495 1 2 E MediaCodec: Codec reported err 0x80001000"));
        assertFalse(keep("11-26 20:10:45.495 1 2 I MediaCodec: setCallback"));
    }
}
