package com.limelight.utils;

import org.junit.Assert;
import org.junit.Test;

/**
 * §CODEC-LOG：CodecRequestNote 的 JVM 單元測試。釘住「指定的編碼被換掉」的判斷與 log 行的文字。
 */
public class CodecRequestNoteTest {
    // MoonBridge.VIDEO_FORMAT_*（這裡不引用 MoonBridge：它會載入原生函式庫）
    private static final int H264 = 0x0001;
    private static final int H265 = 0x0100;
    private static final int H265_MAIN10 = 0x0200;
    private static final int AV1_MAIN8 = 0x1000;
    private static final int AV1_MAIN10 = 0x2000;
    private static final int PYROWAVE_MAIN8 = 0x00100000;

    // 只有 H.264＋HEVC 的主機（回報問題的那台）：SCM_H264 | SCM_HEVC | SCM_HEVC_MAIN10
    private static final int SCM_NO_AV1 = 0x0301;

    @Test
    public void requestedMaskFollowsTheSetting() {
        Assert.assertEquals(0, CodecRequestNote.requestedMask("AUTO"));
        Assert.assertEquals(0, CodecRequestNote.requestedMask(null));
        Assert.assertEquals(0, CodecRequestNote.requestedMask("SOMETHING_NEW"));
        Assert.assertEquals(CodecRequestNote.MASK_H264, CodecRequestNote.requestedMask("FORCE_H264"));
        Assert.assertEquals(CodecRequestNote.MASK_H265, CodecRequestNote.requestedMask("FORCE_HEVC"));
        Assert.assertEquals(CodecRequestNote.MASK_AV1, CodecRequestNote.requestedMask("FORCE_AV1"));
        Assert.assertEquals(CodecRequestNote.MASK_PYROWAVE, CodecRequestNote.requestedMask("FORCE_PYROWAVE"));
    }

    @Test
    public void masksMatchTheWireConstantsAndDoNotOverlap() {
        Assert.assertEquals(0x000F, CodecRequestNote.MASK_H264);
        Assert.assertEquals(0x0F00, CodecRequestNote.MASK_H265);
        Assert.assertEquals(0xF000, CodecRequestNote.MASK_AV1);
        Assert.assertEquals(0x00F00000, CodecRequestNote.MASK_PYROWAVE);
        int[] masks = {CodecRequestNote.MASK_H264, CodecRequestNote.MASK_H265, CodecRequestNote.MASK_AV1, CodecRequestNote.MASK_PYROWAVE};
        for (int i = 0; i < masks.length; i++) {
            for (int j = i + 1; j < masks.length; j++) {
                Assert.assertEquals(0, masks[i] & masks[j]);
            }
        }
    }

    @Test
    public void namesListCodecsInPriorityOrder() {
        Assert.assertEquals("none", CodecRequestNote.names(0));
        Assert.assertEquals("H.264", CodecRequestNote.names(H264));
        Assert.assertEquals("HEVC", CodecRequestNote.names(H265_MAIN10));
        Assert.assertEquals("AV1", CodecRequestNote.names(AV1_MAIN10));
        Assert.assertEquals("HEVC/H.264", CodecRequestNote.names(H264 | H265 | H265_MAIN10));
        Assert.assertEquals("AV1/HEVC/H.264", CodecRequestNote.names(H264 | H265 | AV1_MAIN8));
        Assert.assertEquals("PyroWave/HEVC/H.264", CodecRequestNote.names(H264 | H265 | PYROWAVE_MAIN8));
    }

    @Test
    public void av1RequestedButHostHasNoAv1() {
        // 回報的情況：指定 AV1、裝置有 AV1 解碼器、主機沒有 AV1 → 遮罩只剩 HEVC／H.264
        String line = CodecRequestNote.describeOffer(CodecRequestNote.MASK_AV1, true, SCM_NO_AV1, H264 | H265);
        Assert.assertEquals("[VIPLE-CODEC] AV1 requested but the host does not offer it (host codec modes 0x301); "
                + "offering HEVC/H.264 (formats 0x101)", line);
    }

    @Test
    public void av1RequestedButNoDecoder() {
        String line = CodecRequestNote.describeOffer(CodecRequestNote.MASK_AV1, false, SCM_NO_AV1, H264 | H265);
        Assert.assertEquals("[VIPLE-CODEC] AV1 requested but this device has no usable decoder for it; "
                + "offering HEVC/H.264 (formats 0x101)", line);
    }

    @Test
    public void hevcRequestedButHostHasNoHevc() {
        String line = CodecRequestNote.describeOffer(CodecRequestNote.MASK_H265, true, 0x0001, H264);
        Assert.assertEquals("[VIPLE-CODEC] HEVC requested but the host does not offer it (host codec modes 0x1); "
                + "offering H.264 (formats 0x1)", line);
    }

    @Test
    public void requestedCodecDroppedWithoutHostMask() {
        // 主機沒給 ServerCodecModeSupport（不遮）、解碼器也有，仍被拿掉：例如模擬 VR 的場次把 AV1 拿掉
        String line = CodecRequestNote.describeOffer(CodecRequestNote.MASK_AV1, true, 0, H264 | H265);
        Assert.assertEquals("[VIPLE-CODEC] AV1 requested but it is not available for this kind of session; "
                + "offering HEVC/H.264 (formats 0x101)", line);
    }

    @Test
    public void hostHasTheCodecButTheSessionDropsIt() {
        // 指定 AV1、主機有 AV1（SCM_AV1_MAIN8）、解碼器也有，但模擬 VR 把 AV1 拿掉：不可以說成「主機不提供」
        String line = CodecRequestNote.describeOffer(CodecRequestNote.MASK_AV1, true, 0x10301, H264 | H265);
        Assert.assertEquals("[VIPLE-CODEC] AV1 requested but it is not available for this kind of session; "
                + "offering HEVC/H.264 (formats 0x101)", line);
    }

    @Test
    public void hostOffersLooksAtTheRightBits() {
        Assert.assertTrue(CodecRequestNote.hostOffers(CodecRequestNote.MASK_AV1, 0x00010000));
        Assert.assertTrue(CodecRequestNote.hostOffers(CodecRequestNote.MASK_AV1, 0x00020000));
        Assert.assertTrue(CodecRequestNote.hostOffers(CodecRequestNote.MASK_AV1, 0x00400000));
        Assert.assertFalse(CodecRequestNote.hostOffers(CodecRequestNote.MASK_AV1, SCM_NO_AV1));
        Assert.assertFalse(CodecRequestNote.hostOffers(CodecRequestNote.MASK_AV1, 0x0F0C0301));  // 其他全有，就是沒有 AV1
        Assert.assertTrue(CodecRequestNote.hostOffers(CodecRequestNote.MASK_H265, 0x00000200));
        Assert.assertTrue(CodecRequestNote.hostOffers(CodecRequestNote.MASK_H265, 0x00100000));
        Assert.assertFalse(CodecRequestNote.hostOffers(CodecRequestNote.MASK_H265, 0x0F670001));
        Assert.assertTrue(CodecRequestNote.hostOffers(CodecRequestNote.MASK_H264, 0x00040000));
        Assert.assertFalse(CodecRequestNote.hostOffers(CodecRequestNote.MASK_H264, 0x0F7B0300));
        Assert.assertTrue(CodecRequestNote.hostOffers(CodecRequestNote.MASK_PYROWAVE, 0x04000000));
        Assert.assertFalse(CodecRequestNote.hostOffers(CodecRequestNote.MASK_PYROWAVE, 0x007F0301));
        Assert.assertFalse(CodecRequestNote.hostOffers(0, 0x0F7F0301));
        Assert.assertFalse(CodecRequestNote.hostOffers(CodecRequestNote.MASK_AV1, 0));
    }

    @Test
    public void noLineWhenTheRequestIsHonouredOrAbsent() {
        Assert.assertNull(CodecRequestNote.describeOffer(CodecRequestNote.MASK_AV1, true, 0x10301, H264 | H265 | AV1_MAIN8));
        Assert.assertNull(CodecRequestNote.describeOffer(CodecRequestNote.MASK_H265, true, SCM_NO_AV1, H264 | H265));
        Assert.assertNull(CodecRequestNote.describeOffer(CodecRequestNote.MASK_H264, true, SCM_NO_AV1, H264));
        // 自動：不論剩下什麼都不算被換掉
        Assert.assertNull(CodecRequestNote.describeOffer(0, true, SCM_NO_AV1, H264));
        Assert.assertNull(CodecRequestNote.describeOffer(0, false, 0, 0));
    }

    @Test
    public void negotiatedFormatCheck() {
        Assert.assertEquals("[VIPLE-CODEC] AV1 was requested, but the stream is HEVC (format 0x100)",
                CodecRequestNote.describeNegotiated(CodecRequestNote.MASK_AV1, H265));
        Assert.assertEquals("[VIPLE-CODEC] HEVC was requested, but the stream is H.264 (format 0x1)",
                CodecRequestNote.describeNegotiated(CodecRequestNote.MASK_H265, H264));
        Assert.assertEquals("[VIPLE-CODEC] PyroWave was requested, but the stream is HEVC (format 0x200)",
                CodecRequestNote.describeNegotiated(CodecRequestNote.MASK_PYROWAVE, H265_MAIN10));
        Assert.assertNull(CodecRequestNote.describeNegotiated(CodecRequestNote.MASK_AV1, AV1_MAIN8));
        Assert.assertNull(CodecRequestNote.describeNegotiated(CodecRequestNote.MASK_AV1, AV1_MAIN10));
        Assert.assertNull(CodecRequestNote.describeNegotiated(CodecRequestNote.MASK_H265, H265_MAIN10));
        Assert.assertNull(CodecRequestNote.describeNegotiated(0, H264));
    }
}
