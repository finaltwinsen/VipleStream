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

    /** 組一個「起始碼＋HEVC suffix SEI header＋payloadType 5＋size＋UUID＋body＋trailing」的 NAL（不插防偽 0x03）。 */
    private static byte[] hevcSeiAu(byte[] uuid, byte[] body) {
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
