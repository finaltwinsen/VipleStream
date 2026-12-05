package com.limelight.nvstream;

/**
 * §LAT-2D：相對滑鼠要不要改送累計位移封包。不碰 Android API，單元測試直接跑。
 */
public final class RelativeMousePolicy {
    // /serverinfo 的 <VipleStreamInput> bit 0：host 收 SS_MOUSE_MOVE_REL_CUM_MAGIC
    public static final int SERVER_INPUT_REL_MOUSE_CUMULATIVE = 0x1;

    private RelativeMousePolicy() {}

    /**
     * 只有 host 明確宣告才開。舊 host 與上游 Sunshine 不認得這個封包，會整筆丟掉、游標不動，
     * 所以元素不存在（解析成 0）或其他 bit 有設都不算。
     */
    public static boolean useCumulativePackets(int serverVipleStreamInput) {
        return (serverVipleStreamInput & SERVER_INPUT_REL_MOUSE_CUMULATIVE) != 0;
    }
}
