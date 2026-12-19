package com.limelight.utils;

/**
 * §CODEC-LOG（2026-12-19）：使用者指定的影像編碼（設定的「影像編碼」）有沒有被換掉。只產生 log 文字，不參與選擇。
 *
 * 背景：指定 AV1 連到編不出 AV1 的主機時，送出去的格式遮罩被主機的能力遮掉 AV1、剩 HEVC／H.264，串流照常開始，
 * log 只有一行十六進位的遮罩變化（[VIPLE-PARITY]），看不出「指定的編碼被換掉了」。
 *
 * 不依賴 Android 類別（遮罩常數與 MoonBridge.VIDEO_FORMAT_MASK_* 相同，單元測試會核對數值），JVM 單元測試可直接跑。
 */
public final class CodecRequestNote {
    public static final int MASK_H264 = 0x000F;
    public static final int MASK_H265 = 0x0F00;
    public static final int MASK_AV1 = 0xF000;
    public static final int MASK_PYROWAVE = 0x00F00000;

    // 主機 /serverinfo 的 ServerCodecModeSupport（SCM_*）裡，各種編碼佔的位元（與 Game.java 遮罩那一段的對照相同）
    public static final int SCM_MASK_H264 = 0x00000001 | 0x00040000;
    public static final int SCM_MASK_HEVC = 0x00000100 | 0x00000200 | 0x00080000 | 0x00100000;
    public static final int SCM_MASK_AV1 = 0x00010000 | 0x00020000 | 0x00200000 | 0x00400000;
    public static final int SCM_MASK_PYROWAVE = 0x0F000000;

    private CodecRequestNote() {
    }

    /** 主機宣告的編碼能力裡有沒有 requestedMask 那一種編碼（任何一種 profile 都算）。 */
    public static boolean hostOffers(int requestedMask, int serverCodecModeSupport) {
        int scm = 0;
        if ((requestedMask & MASK_H264) != 0) {
            scm |= SCM_MASK_H264;
        }
        if ((requestedMask & MASK_H265) != 0) {
            scm |= SCM_MASK_HEVC;
        }
        if ((requestedMask & MASK_AV1) != 0) {
            scm |= SCM_MASK_AV1;
        }
        if ((requestedMask & MASK_PYROWAVE) != 0) {
            scm |= SCM_MASK_PYROWAVE;
        }
        return (serverCodecModeSupport & scm) != 0;
    }

    /**
     * 設定值（PreferenceConfiguration.FormatOption 的 name()）指定的是哪一種編碼的遮罩；
     * AUTO、null 或不認得的值回 0（＝沒有指定，自動選的結果不算「被換掉」）。
     */
    public static int requestedMask(String formatOptionName) {
        if (formatOptionName == null) {
            return 0;
        }
        switch (formatOptionName) {
            case "FORCE_H264":
                return MASK_H264;
            case "FORCE_HEVC":
                return MASK_H265;
            case "FORCE_AV1":
                return MASK_AV1;
            case "FORCE_PYROWAVE":
                return MASK_PYROWAVE;
            default:
                return 0;
        }
    }

    /** 遮罩裡有哪些編碼，照優先順序列出（"AV1/HEVC/H.264"）；一種都沒有回 "none"。單一格式就是它的名稱。 */
    public static String names(int formats) {
        StringBuilder out = new StringBuilder();
        if ((formats & MASK_PYROWAVE) != 0) {
            out.append("PyroWave");
        }
        if ((formats & MASK_AV1) != 0) {
            out.append(out.length() > 0 ? "/" : "").append("AV1");
        }
        if ((formats & MASK_H265) != 0) {
            out.append(out.length() > 0 ? "/" : "").append("HEVC");
        }
        if ((formats & MASK_H264) != 0) {
            out.append(out.length() > 0 ? "/" : "").append("H.264");
        }
        return out.length() > 0 ? out.toString() : "none";
    }

    /**
     * 送給主機的格式遮罩定案之後：指定的編碼不在裡面就回一行 log，否則回 null。
     *
     * @param requestedMask          requestedMask() 的結果
     * @param decoderAvailable       這台裝置有沒有那一種編碼可用的解碼器
     * @param serverCodecModeSupport 主機 /serverinfo 的 ServerCodecModeSupport；0＝主機沒給（不遮）
     * @param offeredFormats         最後送出去的 VIDEO_FORMAT_* 遮罩
     */
    public static String describeOffer(int requestedMask, boolean decoderAvailable, int serverCodecModeSupport, int offeredFormats) {
        if (requestedMask == 0 || (offeredFormats & requestedMask) != 0) {
            return null;
        }
        String reason;
        if (!decoderAvailable) {
            reason = "this device has no usable decoder for it";
        } else if (serverCodecModeSupport != 0 && !hostOffers(requestedMask, serverCodecModeSupport)) {
            // 0＝主機沒給這個欄位（不遮），不能當成「主機沒有」
            reason = "the host does not offer it (host codec modes 0x" + Integer.toHexString(serverCodecModeSupport) + ")";
        } else {
            // 解碼器有、主機也有（或主機沒說），還是不在送出去的格式裡：這種場次不用它（例如 VR 只用 H.264／HEVC），
            // 或這一場要的那種 profile（10-bit、4:4:4）兩邊對不上
            reason = "it is not available for this kind of session";
        }
        return "[VIPLE-CODEC] " + names(requestedMask) + " requested but " + reason + "; offering " + names(offeredFormats)
                + " (formats 0x" + Integer.toHexString(offeredFormats) + ")";
    }

    /**
     * 連線談出來的格式不是指定的那一種編碼就回一行 log，否則回 null（總檢查：不管是哪一條路換掉的都看得到）。
     *
     * @param requestedMask    requestedMask() 的結果
     * @param negotiatedFormat 解碼器 setup() 收到的 VIDEO_FORMAT_*
     */
    public static String describeNegotiated(int requestedMask, int negotiatedFormat) {
        if (requestedMask == 0 || (negotiatedFormat & requestedMask) != 0) {
            return null;
        }
        return "[VIPLE-CODEC] " + names(requestedMask) + " was requested, but the stream is " + names(negotiatedFormat)
                + " (format 0x" + Integer.toHexString(negotiatedFormat) + ")";
    }
}
