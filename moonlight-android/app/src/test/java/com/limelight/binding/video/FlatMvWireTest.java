package com.limelight.binding.video;

import org.junit.Assert;
import org.junit.Assume;
import org.junit.Test;

import java.io.ByteArrayOutputStream;
import java.io.IOException;
import java.io.InputStream;
import java.nio.charset.StandardCharsets;

/**
 * §FLAT-FRUC-SRV：FlatMvWire（線上格式解碼）的單元測試。
 *
 * 注意：這個模組的 gradle 目前還沒把 JUnit 接上（見同目錄其他測試的檔頭），這些測試是給之後接上
 * 測試時用的。goldenVector() 需要 src/test/resources/flatmv_golden.bin 與 flatmv_golden.txt
 * （統籌者提供）；檔案不存在時用 Assume 略過，不會讓測試失敗。
 */
public class FlatMvWireTest {

    /** 沒有 SEI 的 AU：全部 0xAA（不會出現 00 00 01）→ 回 -1。 */
    @Test
    public void noSeiReturnsMinusOne() {
        byte[] au = new byte[100];
        for (int i = 0; i < au.length; i++) {
            au[i] = (byte) 0xAA;
        }
        FlatMvWire.Extract ex = new FlatMvWire.Extract();
        FlatMvWire.findAndExtract(au, au.length, 1, ex);
        Assert.assertEquals(-1, ex.cut);
        Assert.assertNull(ex.body);
    }

    /** UUID 不對的 HEVC SEI NAL → 回 -1。 */
    @Test
    public void wrongUuidReturnsMinusOne() {
        byte[] wrongUuid = new byte[16];
        for (int i = 0; i < wrongUuid.length; i++) {
            wrongUuid[i] = 0x11;  // 跟真正 UUID 的第一個位元組 0x7a 不同
        }
        byte[] body = new byte[FlatMvWire.HEADER_SIZE];  // 16 B 假標頭，讓 size 檢查先過
        byte[] au = hevcSeiAu(wrongUuid, body);

        FlatMvWire.Extract ex = new FlatMvWire.Extract();
        FlatMvWire.findAndExtract(au, au.length, 1, ex);
        Assert.assertEquals(-1, ex.cut);
        Assert.assertNull(ex.body);
    }

    /** 正確 UUID 的 HEVC SEI NAL：找得到、cut 在起始碼位置（自建的最小例子，不依賴 golden 檔）。 */
    @Test
    public void correctUuidIsExtracted() {
        byte[] body = new byte[FlatMvWire.HEADER_SIZE];
        byte[] au = hevcSeiAu(FlatMvWire.UUID, body);

        FlatMvWire.Extract ex = new FlatMvWire.Extract();
        FlatMvWire.findAndExtract(au, au.length, 1, ex);
        Assert.assertEquals(0, ex.cut);
        Assert.assertNotNull(ex.body);
        Assert.assertEquals(FlatMvWire.HEADER_SIZE, ex.bodyLen);
    }

    /**
     * 對照統籌者放的 golden 向量：讀 flatmv_golden.bin（一整段 AU＝假 NAL＋HEVC 向量 SEI）與
     * flatmv_golden.txt（第一行 cut gridW gridH cell srcW srcH flags；之後每格 qx qy）。
     */
    @Test
    public void goldenVector() throws IOException {
        InputStream binIn = getClass().getResourceAsStream("/flatmv_golden.bin");
        Assume.assumeTrue("flatmv_golden.bin not present, skipping", binIn != null);
        byte[] au = readAll(binIn);

        InputStream txtIn = getClass().getResourceAsStream("/flatmv_golden.txt");
        Assume.assumeTrue("flatmv_golden.txt not present, skipping", txtIn != null);
        String txt = new String(readAll(txtIn), StandardCharsets.UTF_8);
        String[] lines = txt.replace("\r", "").split("\n");
        Assert.assertTrue("golden txt too short", lines.length >= 1);

        String[] head = lines[0].trim().split("\\s+");
        Assert.assertEquals("golden header must be: cut gridW gridH cell srcW srcH flags", 7, head.length);
        final int expCut = Integer.parseInt(head[0]);
        final int expGridW = Integer.parseInt(head[1]);
        final int expGridH = Integer.parseInt(head[2]);
        final int expCell = Integer.parseInt(head[3]);
        final int expSrcW = Integer.parseInt(head[4]);
        final int expSrcH = Integer.parseInt(head[5]);
        final int expFlags = Integer.parseInt(head[6]);

        FlatMvWire.Extract ex = new FlatMvWire.Extract();
        FlatMvWire.findAndExtract(au, au.length, 1 /* HEVC */, ex);
        Assert.assertEquals(expCut, ex.cut);
        Assert.assertNotNull("SEI not found in golden AU", ex.body);

        FlatMvWire.Decoded d = new FlatMvWire.Decoded();
        Assert.assertTrue("decode failed", FlatMvWire.decode(ex.body, ex.bodyOff, ex.bodyLen, d));
        Assert.assertEquals(expGridW, d.gridW);
        Assert.assertEquals(expGridH, d.gridH);
        Assert.assertEquals(expCell, 1 << d.cellLog2);
        Assert.assertEquals(expSrcW, d.srcW);
        Assert.assertEquals(expSrcH, d.srcH);
        Assert.assertEquals(expFlags, d.flags);

        if ((expFlags & (FlatMvWire.FLAG_STATIC | FlatMvWire.FLAG_RESET)) == 0) {
            Assert.assertNotNull(d.qx);
            Assert.assertNotNull(d.qy);
            final int count = expGridW * expGridH;
            Assert.assertTrue("golden txt missing per-cell rows", lines.length >= count + 1);
            for (int i = 0; i < count; i++) {
                String[] cell = lines[1 + i].trim().split("\\s+");
                Assert.assertEquals(2, cell.length);
                Assert.assertEquals("qx mismatch at " + i,
                        Integer.parseInt(cell[0]), d.qx[i]);
                Assert.assertEquals("qy mismatch at " + i,
                        Integer.parseInt(cell[1]), d.qy[i]);
            }
        }
    }

    /** 對照用：一次讀一個位元的寫法，跟 flatmvwire.h 一樣。失敗回 null。 */
    private static short[][] decodeBitByBit(byte[] d, int len) {
        final int w = (d[4] & 0xFF) | (d[5] & 0xFF) << 8;
        final int h = (d[6] & 0xFF) | (d[7] & 0xFF) << 8;
        final long bits = (d[12] & 0xFFL) | (d[13] & 0xFFL) << 8 | (d[14] & 0xFFL) << 16 | (d[15] & 0xFFL) << 24;
        final long limit = Math.min(bits, (len - 16) * 8L);
        final short[][] out = new short[2][w * h];
        long pos = 0;
        for (short[] q : out) {
            for (int i = 0; i < w * h; i++) {
                int zeros = 0;
                while (true) {
                    if (pos >= limit) {
                        return null;
                    }
                    final int bit = (d[16 + (int) (pos >> 3)] >> (7 - (int) (pos & 7))) & 1;
                    pos++;
                    if (bit != 0) {
                        break;
                    }
                    if (++zeros > 30) {
                        return null;
                    }
                }
                long v = 1;
                for (int k = 0; k < zeros; k++, pos++) {
                    if (pos >= limit) {
                        return null;
                    }
                    v = v << 1 | ((d[16 + (int) (pos >> 3)] >> (7 - (int) (pos & 7))) & 1);
                }
                final long z = v - 1;
                final int a = i % w > 0 ? q[i - 1] : 0;
                final int b = i >= w ? q[i - w] : 0;
                final int c = i % w > 0 && i >= w ? q[i - w - 1] : 0;
                final long val = ((z & 1) != 0 ? (z + 1) / 2 : -(z / 2)) + med(a, b, c);
                if (z > 131071 || val < -32768 || val > 32767) {
                    return null;
                }
                q[i] = (short) val;
            }
        }
        return out;
    }

    private static int med(int a, int b, int c) {
        return c >= Math.max(a, b) ? Math.min(a, b) : c <= Math.min(a, b) ? Math.max(a, b) : a + b - c;
    }

    /** server 端的編碼（flatmvwire.h 的 encode）：標頭＋位元流。 */
    static byte[] encode(short[] qx, short[] qy, int w, int h) {
        final java.util.BitSet bits = new java.util.BitSet();
        int n = 0;
        for (short[] q : new short[][] {qx, qy}) {
            for (int i = 0; i < w * h; i++) {
                final int a = i % w > 0 ? q[i - 1] : 0;
                final int b = i >= w ? q[i - w] : 0;
                final int c = i % w > 0 && i >= w ? q[i - w - 1] : 0;
                final int r = q[i] - med(a, b, c);
                final int v = (r > 0 ? 2 * r - 1 : -2 * r) + 1;
                final int len = 31 - Integer.numberOfLeadingZeros(v);
                n += len;
                for (int k = len; k >= 0; k--, n++) {
                    bits.set(n, (v >> k & 1) != 0);
                }
            }
        }
        final byte[] out = new byte[FlatMvWire.HEADER_SIZE + (n + 7) / 8];
        final int[] head = {FlatMvWire.VERSION, 0, 4, 8, w, w >> 8, h, h >> 8, 1920 & 0xFF, 1920 >> 8, 1080 & 0xFF, 1080 >> 8,
                n, n >> 8, n >> 16, n >> 24};
        for (int i = 0; i < head.length; i++) {
            out[i] = (byte) head[i];
        }
        for (int i = bits.nextSetBit(0); i >= 0; i = bits.nextSetBit(i + 1)) {
            out[FlatMvWire.HEADER_SIZE + (i >> 3)] |= (byte) (0x80 >> (i & 7));
        }
        return out;
    }

    /** §REVIEW-1224 P8-3：一次讀多個位元的解法，對好的與壞掉的資料都要跟逐位元讀一樣。 */
    @Test
    public void fastDecodeMatchesBitByBit() {
        final java.util.Random r = new java.util.Random(7);
        final FlatMvWire.Decoded out = new FlatMvWire.Decoded();
        int good = 0;
        int bad = 0;
        for (int it = 0; it < 20000; it++) {
            final int w = 1 + r.nextInt(12);
            final int h = 1 + r.nextInt(9);
            final short[] qx = new short[w * h];
            final short[] qy = new short[w * h];
            for (int i = 0; i < w * h; i++) {
                qx[i] = (short) (r.nextInt(12) == 0 ? r.nextInt(65536) - 32768 : r.nextInt(5) - 2);
                qy[i] = (short) (r.nextInt(20) == 0 ? (r.nextBoolean() ? 32767 : -32768) : 0);
            }
            final byte[] d = encode(qx, qy, w, h);
            int len = d.length;
            final int damage = r.nextInt(5);
            if (damage == 1) {
                d[16 + r.nextInt(len - 16)] ^= (byte) (1 << r.nextInt(8));
            } else if (damage == 2) {
                len = 16 + r.nextInt(len - 16);
            } else if (damage == 3) {
                d[12] = (byte) r.nextInt(256);
            } else if (damage == 4) {
                java.util.Arrays.fill(d, 16 + r.nextInt(len - 16), len, (byte) 0);
            }
            final short[][] want = decodeBitByBit(d, len);
            Assert.assertEquals(want != null, FlatMvWire.decode(d, 0, len, out));
            if (want == null) {
                bad++;
                continue;
            }
            good++;
            for (int i = 0; i < w * h; i++) {
                Assert.assertEquals(want[0][i], out.qx[i]);
                Assert.assertEquals(want[1][i], out.qy[i]);
            }
        }
        Assert.assertTrue(good > 4000 && bad > 4000);
    }

    /** 組一個「起始碼＋HEVC suffix SEI header＋payloadType 5＋size＋UUID＋body＋trailing」的 NAL（不插防偽 0x03）。 */
    static byte[] hevcSeiAu(byte[] uuid, byte[] body) {
        final int size = uuid.length + body.length;
        ByteArrayOutputStream o = new ByteArrayOutputStream();
        o.write(0);
        o.write(0);
        o.write(1);
        o.write(40 << 1);   // HEVC suffix SEI、layer 0
        o.write(1);         // temporal id + 1
        o.write(5);         // payloadType = user_data_unregistered
        int s = size;
        while (s >= 255) {
            o.write(0xFF);
            s -= 255;
        }
        o.write(s);
        o.write(uuid, 0, uuid.length);
        o.write(body, 0, body.length);
        o.write(0x80);      // rbsp_trailing_bits
        return o.toByteArray();
    }

    /** 同一個 Extract 重複使用酬載緩衝，不在每張畫面上配置新的 byte[]。 */
    @Test
    public void extractReusesItsBodyBuffer() {
        byte[] body = new byte[FlatMvWire.HEADER_SIZE];
        byte[] au = hevcSeiAu(FlatMvWire.UUID, body);
        FlatMvWire.Extract ex = new FlatMvWire.Extract();
        FlatMvWire.findAndExtract(au, au.length, 1, ex);
        Assert.assertEquals(FlatMvWire.HEADER_SIZE, ex.bodyLen);
        Assert.assertNotNull(ex.body);
        final byte[] first = ex.body;

        FlatMvWire.findAndExtract(au, au.length, 1, ex);
        Assert.assertSame(first, ex.body);
        Assert.assertEquals(FlatMvWire.HEADER_SIZE, ex.bodyLen);

        byte[] largeBody = new byte[FlatMvWire.HEADER_SIZE + 300];
        byte[] largeAu = hevcSeiAu(FlatMvWire.UUID, largeBody);
        FlatMvWire.findAndExtract(largeAu, largeAu.length, 1, ex);
        Assert.assertEquals(largeBody.length, ex.bodyLen);
        Assert.assertNotNull(ex.body);
        final byte[] grown = ex.body;
        Assert.assertNotSame(first, grown);

        FlatMvWire.findAndExtract(au, au.length, 1, ex);
        Assert.assertSame(grown, ex.body);
        Assert.assertEquals(FlatMvWire.HEADER_SIZE, ex.bodyLen);
    }

    private static byte[] readAll(InputStream in) throws IOException {
        try {
            ByteArrayOutputStream out = new ByteArrayOutputStream();
            byte[] buf = new byte[4096];
            int n;
            while ((n = in.read(buf)) > 0) {
                out.write(buf, 0, n);
            }
            return out.toByteArray();
        } finally {
            in.close();
        }
    }
}
