// §REVIEW-1224 S3-9：DownloadLimits 的單元測試（純邏輯，在開發機跑）。
// 情境與 moonlight-qt/tests/xfer_download 相同（兩邊的規則要一致）。
package com.limelight.transfer;

import static org.junit.Assert.assertEquals;
import static org.junit.Assert.assertNull;
import static org.junit.Assert.assertTrue;

import org.junit.Test;

import java.util.function.LongSupplier;

public class DownloadLimitsTest {
    private static final long MIB = 1024 * 1024;
    private static final long GIB = 1024 * MIB;

    private long written;

    /** 主機宣告 declared、實際送 sent，一開始有 avail 可用（負的＝查不到）。回傳中止的原因 */
    private String receive(long declared, long sent, long avail, long otherPerMib) {
        DownloadLimits limits = new DownloadLimits(declared);
        written = 0;
        LongSupplier space = () -> avail < 0 ? avail : avail - written - written / MIB * otherPerMib;
        String why = limits.next(0, space);
        int bucket = -1;
        while (why == null && written < sent) {
            long n = Math.min(sent - written, 256 * 1024);
            why = limits.next(n, space);
            if (why == null) {
                written += n;
                assertTrue(limits.bucket() >= bucket && limits.bucket() <= 20);
                bucket = limits.bucket();
            }
        }
        return why != null ? why : limits.finish();
    }

    private String receive(long declared, long sent, long avail) {
        return receive(declared, sent, avail, 0);
    }

    @Test
    public void ordinaryFiles() {
        assertNull(receive(300 * MIB, 300 * MIB, 100 * GIB));
        assertEquals(300 * MIB, written);
        assertNull(receive(300 * MIB, 300 * MIB, -1));  // 查不到剩餘空間就不看
        assertNull(receive(0, 0, 100 * GIB));
        assertEquals("size_mismatch", receive(300 * MIB, 200 * MIB, 100 * GIB));  // 中途斷掉
    }

    @Test
    public void neverWritesMoreThanAnnounced() {
        assertEquals("size_mismatch", receive(1, 500 * MIB, 100 * GIB));
        assertEquals(0, written);
        assertEquals("size_mismatch", receive(MIB, 500 * MIB, 100 * GIB));
        assertTrue(written <= MIB);
        for (long declared : new long[] {0, -1}) {
            assertEquals("size_mismatch", receive(declared, 500 * MIB, 100 * GIB));
            assertEquals(0, written);
        }
    }

    @Test
    public void keepsOneGigabyteFree() {
        assertEquals("no_space", receive(200 * GIB, 200 * GIB, 100 * GIB));
        assertEquals(0, written);
        assertEquals("size_mismatch", receive(99 * GIB, 0, 100 * GIB));  // 剛好放得下（沒有送完）
        assertEquals("no_space", receive(99 * GIB + 1, 0, 100 * GIB));
        assertNull(receive(MIB, MIB, GIB));  // 空間快滿：小檔照收，最多用掉一半
        assertEquals("no_space", receive(600 * MIB, 600 * MIB, GIB));
        assertEquals("no_space", receive(Long.MAX_VALUE, 0, 100 * GIB));
        // 收的時候別的程式也在寫：每寫 1 MiB 另外少 3 MiB
        assertEquals("no_space", receive(4 * GIB, 4 * GIB, 10 * GIB, 3 * MIB));
        assertTrue(written < 3 * GIB);
    }
}
