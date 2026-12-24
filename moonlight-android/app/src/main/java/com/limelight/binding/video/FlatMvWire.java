package com.limelight.binding.video;

/**
 * §FLAT-FRUC-SRV：平面（2D）串流 server 協力補幀的向量線上格式。
 *
 * 這個檔案是 moonlight-qt/app/streaming/video/flatmvwire.h（C++）的逐位元 Java 移植，兩邊的
 * find_and_extract／decode 必須位元級一致：server 用同一份格式編碼，client 這裡解碼。
 *
 * 資料流：
 *   H.264／HEVC：影像幀尾端一個 SEI NAL（user_data_unregistered；HEVC suffix SEI＝NAL type 40、
 *   H.264 NAL type 6）。AV1：尾端一個 OBU_PADDING（header 0x7A，有 size、沒有 extension），
 *   酬載是「16 B UUID＋16 B 標頭＋位元流」。client 在把 AU 交給 MediaCodec 之前用
 *   {@link #findAndExtract} 找到就截掉，再用 {@link #decode} 解出位移格網。
 *   解碼器對這兩種附加資料都會自己跳過；剝掉是為了拿到向量，不是為了讓解碼器活下去。
 *
 * 標頭（little-endian，16 B）：
 *   version(u8)、flags(u8)、cell_log2(u8)、step_q3(u8)、grid_w(u16)、grid_h(u16)、
 *   src_w(u16)、src_h(u16)、payload_bits(u32)。
 * 位元流：兩個平面（先 x 再 y）、逐列；每格殘差 r = q − MED(左, 上, 左上)，z = r>0 ? 2r−1 : −2r，
 *   0 階 Exp-Golomb（MSB 先）。q 的單位是 step（全解析度像素 × step_q3 / 8），
 *   方向＝上一張的位置 − 這一張的位置。
 *
 * 注意：Java 的 byte 有號，所有讀位元組的地方都用 & 0xFF 轉無號。
 */
public final class FlatMvWire {

    public static final int VERSION = 1;
    /** 這一張跟上一張是同一個畫面（server 重送舊幀）：沒有位元流，位移全 0。 */
    public static final int FLAG_STATIC = 0x01;
    /** 這一張沒有可用的上一張（第一張、解析度變了）：不要拿來補幀。 */
    public static final int FLAG_RESET = 0x02;
    /** 這一張向量信心不足：補幀時重複上一張，不照向量位移。 */
    public static final int FLAG_LOW_CONFIDENCE = 0x04;
    /**
     * 主機量到向量計算太慢而停用。會跟 {@link #FLAG_STATIC} 一起出現，沒有位元流，
     * 標頭後面 8 B 是 {@link Status}。繪製端要停補、請主機改送全幀，不能繼續用零向量平均。
     */
    public static final int FLAG_HOST_OFF = 0x08;
    public static final int HOST_OFF_REASON_COST = 1;
    public static final int HOST_OFF_REASON_FPS = 2;
    public static final int MAX_GRID = 1024;
    public static final int HEADER_SIZE = 16;
    /** AV1 OBU_PADDING：forbidden=0、type=15、extension=0、has_size=1、reserved=0。 */
    public static final int AV1_OBU_PADDING_HDR = 0x7A;

    /** host_off 附在標頭後面的 8 B（little-endian，跟 flatmvwire.h 的 status_t 相同）。 */
    public static final class Status {
        public int gpuMsX100;
        public int cpuMsX100;
        public int budgetMsX100;
        public int loadPct;
        public int reason;
    }

    /** SEI user_data_unregistered 的 UUID（跟 flatmvwire.h 的 k_uuid 完全相同）。 */
    public static final byte[] UUID = {
            0x7a, 0x1c, 0x56, 0x69, 0x70, 0x6c, 0x65, 0x46,
            0x4d, 0x56, (byte) 0x9e, 0x31, 0x42, (byte) 0xd8, 0x0b, 0x6e
    };

    /** decode 的輸出。qx／qy 會盡量重用同一個物件內既有的陣列，避免每幀配置大量記憶體。 */
    public static final class Decoded {
        public int flags;
        public int cellLog2;
        public int stepQ3;
        public int gridW;
        public int gridH;
        public int srcW;
        public int srcH;
        public long payloadBits;
        /** static／reset 時為 null；否則長度 gridW*gridH。 */
        public short[] qx;
        public short[] qy;

        public boolean hasField() {
            return qx != null && qy != null && gridW > 0 && gridH > 0;
        }
    }

    /**
     * findAndExtract 的輸出：cut＝AU 要截斷到的長度（起始碼位置），body 是已去防偽的 SEI 酬載（UUID 之後）。
     * bodyBuf／leb 重複使用：每張畫面都新配置酬載與 LEB 暫存會在送幀路徑製造垃圾。
     */
    public static final class Extract {
        public int cut = -1;
        public byte[] body;
        public int bodyOff;
        public int bodyLen;
        private byte[] bodyBuf;
        private final long[] leb = new long[2];
    }

    private FlatMvWire() {
    }

    private static int u16(byte[] d, int off) {
        return (d[off] & 0xFF) | ((d[off + 1] & 0xFF) << 8);
    }

    private static long u32(byte[] d, int off) {
        return ((long) (d[off] & 0xFF))
                | ((long) (d[off + 1] & 0xFF) << 8)
                | ((long) (d[off + 2] & 0xFF) << 16)
                | ((long) (d[off + 3] & 0xFF) << 24);
    }

    private static int medPred(int a, int b, int c) {
        final int mx = a > b ? a : b;
        final int mn = a < b ? a : b;
        if (c >= mx) {
            return mn;
        }
        if (c <= mn) {
            return mx;
        }
        return a + b - c;
    }

    /**
     * client：在一張 AU 的尾端找我們的向量 SEI。找到就把 body（標頭＋位元流，已去掉防偽 0x03）
     * 放進 out，並回傳起始碼位移；呼叫端把 AU 截斷到那裡。沒找到回傳 -1。
     *
     * 防偽之後我們的 NAL 內不會有 00 00 0x（x≤3），所以 AU 裡最後一個 00 00 01 若是我們的就一定
     * 是它——這跟 flatmvwire.h 的 find_and_extract 完全一致。
     *
     * @param codec 0＝H.264、1＝HEVC、2＝AV1
     */
    public static void findAndExtract(byte[] au, int len, int codec, Extract out) {
        out.cut = -1;
        out.body = null;
        out.bodyOff = 0;
        out.bodyLen = 0;
        if (au == null || len > au.length) {
            return;
        }
        if (codec == 2) {
            findAndExtractAv1(au, len, out);
            return;
        }
        if (len < 40) {
            return;
        }

        final int scanFrom = len > 262144 ? len - 262144 : 0;
        int sc = -1;
        for (int i = len - 3; i >= scanFrom; i--) {
            if (au[i] == 0 && au[i + 1] == 0 && au[i + 2] == 1) {
                sc = i;
                break;
            }
        }
        if (sc < 0) {
            return;
        }

        int p = sc + 3;
        if (codec == 1) {
            // HEVC suffix SEI：NAL header 兩個位元組 0x50 0x01（type 40、layer 0、temporal id + 1）
            if (p + 2 > len || (au[p] & 0xFF) != (40 << 1) || (au[p + 1] & 0xFF) != 1) {
                return;
            }
            p += 2;
        } else {
            // H.264 SEI：NAL header 0x06（nal_ref_idc 0）
            if (p + 1 > len || (au[p] & 0xFF) != 0x06) {
                return;
            }
            p += 1;
        }

        // 去防偽 0x03：p..len 就是最後一個 NAL（我們的 SEI）。緩衝沿用 Extract 裡的，夠大就不再配置。
        final int tail = len - p;
        final byte[] rbsp = ensureBodyBuffer(out, tail);
        int n = 0;
        int zeros = 0;
        for (int i = p; i < len; i++) {
            final int b = au[i] & 0xFF;
            if (zeros >= 2 && b == 3) {
                zeros = 0;
                continue;
            }
            rbsp[n++] = (byte) b;
            zeros = (b == 0) ? zeros + 1 : 0;
        }

        int q = 0;
        if (n < 2 || (rbsp[q++] & 0xFF) != 5) {
            return;  // payloadType 必須是 5（user_data_unregistered）
        }
        int size = 0;
        while (q < n && (rbsp[q] & 0xFF) == 0xFF) {
            size += 255;
            q++;
        }
        if (q >= n) {
            return;
        }
        size += (rbsp[q++] & 0xFF);
        if (size < UUID.length + HEADER_SIZE || q + size > n) {
            return;
        }
        // UUID 比對
        for (int i = 0; i < UUID.length; i++) {
            if (rbsp[q + i] != UUID[i]) {
                return;
            }
        }

        out.cut = sc;
        out.body = rbsp;
        out.bodyOff = q + UUID.length;
        out.bodyLen = size - UUID.length;
    }

    /**
     * AV1：走訪整條都帶 obu_size 的 OBU。最後一個必須是我們的 OBU_PADDING（header 0x7A、UUID 吻合）。
     * 畸形、最後一個不是 padding、或 UUID 不對都回 -1，呼叫端保留原 AU（合規解碼器會自己跳過 padding）。
     */
    private static void findAndExtractAv1(byte[] au, int len, Extract out) {
        if (len < 2 + UUID.length + HEADER_SIZE) {
            return;
        }
        int pos = 0;
        int lastStart = 0;
        int lastHdr = 0;
        int lastPayload = 0;
        long lastSize = 0;
        while (pos < len) {
            final int start = pos;
            final int hdr = au[pos++] & 0xFF;
            if ((hdr & 0x80) != 0) {
                return;
            }
            final boolean hasExt = (hdr & 0x04) != 0;
            final boolean hasSize = (hdr & 0x02) != 0;
            if (hasExt) {
                if (pos >= len) {
                    return;
                }
                pos++;
            }
            if (!hasSize) {
                return;
            }
            if (!readLeb128(au, len, pos, out.leb) || out.leb[1] > (long) len - out.leb[0]) {
                return;
            }
            pos = (int) out.leb[0];
            lastStart = start;
            lastHdr = hdr;
            lastPayload = pos;
            lastSize = out.leb[1];
            pos += (int) out.leb[1];
        }
        if (pos != len || lastHdr != AV1_OBU_PADDING_HDR || lastSize < UUID.length + HEADER_SIZE) {
            return;
        }
        for (int i = 0; i < UUID.length; i++) {
            if (au[lastPayload + i] != UUID[i]) {
                return;
            }
        }
        final int bodyLen = (int) lastSize - UUID.length;
        final byte[] body = ensureBodyBuffer(out, bodyLen);
        System.arraycopy(au, lastPayload + UUID.length, body, 0, bodyLen);
        out.cut = lastStart;
        out.body = body;
        out.bodyOff = 0;
        out.bodyLen = bodyLen;
    }

    private static byte[] ensureBodyBuffer(Extract out, int size) {
        if (out.bodyBuf == null || out.bodyBuf.length < size) {
            out.bodyBuf = new byte[size];
        }
        return out.bodyBuf;
    }

    /** leb[0]＝讀完之後的位置，leb[1]＝數值。AV1 的 leb128 最多 32-bit。 */
    private static boolean readLeb128(byte[] p, int len, int pos, long[] leb) {
        long val = 0;
        int q = pos;
        for (int i = 0; i < 8; i++) {
            if (q >= len) {
                return false;
            }
            final int b = p[q++] & 0xFF;
            if (i == 4 && (b & 0xF0) != 0) {
                return false;
            }
            val |= (long) (b & 0x7F) << (i * 7);
            if ((b & 0x80) == 0) {
                if (val > 0xFFFFFFFFL) {
                    return false;
                }
                leb[0] = q;
                leb[1] = val;
                return true;
            }
        }
        return false;
    }

    /** host_off 的 8 B 狀態。沒有（舊格式、長度不夠）回 false。 */
    public static boolean readStatus(byte[] data, int off, int len, Status out) {
        if (data == null || out == null || len < HEADER_SIZE + 8 || off < 0 || off + HEADER_SIZE + 8 > data.length) {
            return false;
        }
        final int p = off + HEADER_SIZE;
        out.gpuMsX100 = u16(data, p);
        out.cpuMsX100 = u16(data, p + 2);
        out.budgetMsX100 = u16(data, p + 4);
        out.loadPct = data[p + 6] & 0xFF;
        out.reason = data[p + 7] & 0xFF;
        return true;
    }

    /**
     * 解碼：data 從標頭開始（UUID 之後）。成功時 out 填好；static／reset 時 qx／qy 為 null。
     * 會盡量重用 out 內既有的 qx／qy 陣列（避免每幀配置 gridW*gridH 個 short）。
     */
    public static boolean decode(byte[] data, int off, int len, Decoded out) {
        if (!decodeHeader(data, off, len, out)) {
            return false;
        }
        if (!hasVectors(out.flags)) {
            // 沒有位元流：清成 null（繪製端視為沒有可用向量）
            out.qx = null;
            out.qy = null;
            return true;
        }
        return decodeVectors(data, off, len, out);
    }

    /** static／reset 沒有位元流。 */
    static boolean hasVectors(int flags) {
        return (flags & (FLAG_STATIC | FLAG_RESET)) == 0;
    }

    /** 只讀標頭（16 B），不碰 qx／qy。 */
    static boolean decodeHeader(byte[] data, int off, int len, Decoded out) {
        if (data == null || len < HEADER_SIZE || off < 0 || off + len > data.length) {
            return false;
        }
        final int version = data[off] & 0xFF;
        out.flags = data[off + 1] & 0xFF;
        out.cellLog2 = data[off + 2] & 0xFF;
        out.stepQ3 = data[off + 3] & 0xFF;
        out.gridW = u16(data, off + 4);
        out.gridH = u16(data, off + 6);
        out.srcW = u16(data, off + 8);
        out.srcH = u16(data, off + 10);
        out.payloadBits = u32(data, off + 12);

        return version == VERSION && out.gridW != 0 && out.gridH != 0
                && out.gridW <= MAX_GRID && out.gridH <= MAX_GRID
                && out.cellLog2 >= 2 && out.cellLog2 <= 6 && out.stepQ3 != 0;
    }

    /**
     * 解位元流；out 要先由 {@link #decodeHeader} 填好（同一份 data）。
     *
     * §REVIEW-1224 P8-3：一次讀好幾個位元組放進 64 位元的暫存、用前導零的個數直接得到碼長，不再一個位元一個位元讀。
     * 接受與拒絕的條件跟逐位元讀完全相同：值最大 131071，碼長最多 35 位元；碼超出 payloadBits 或資料尾端就失敗。
     */
    static boolean decodeVectors(byte[] data, int off, int len, Decoded out) {
        final int w = out.gridW;
        final int h = out.gridH;
        final int count = w * h;
        // 盡量重用既有陣列（每格都會被完整覆寫，不會有殘留值）
        if (out.qx == null || out.qx.length < count) {
            out.qx = new short[count];
            out.qy = new short[count];
        }

        int src = off + HEADER_SIZE;
        final int end = off + len;
        long left = Math.min(out.payloadBits, (long) (end - src) * 8L);
        long acc = 0;   // 還沒用掉的位元，靠最高位；後面不足的部分是 0
        int have = 0;

        for (int plane = 0; plane < 2; plane++) {
            final short[] q = plane == 0 ? out.qx : out.qy;
            for (int y = 0; y < h; y++) {
                final int row = y * w;
                int a = 0;  // 左
                int c = 0;  // 左上
                for (int x = 0; x < w; x++) {
                    if (have < 35) {
                        while (have <= 56 && src < end) {
                            acc |= (data[src++] & 0xFFL) << (56 - have);
                            have += 8;
                        }
                    }
                    // 0 階 Exp-Golomb：zeros 個 0、一個 1、再 zeros 個位元
                    final int zeros = Long.numberOfLeadingZeros(acc);
                    final int bits = 2 * zeros + 1;
                    if (zeros > 17 || bits > left) {
                        return false;
                    }
                    final int z = (int) (acc >>> (64 - bits)) - 1;
                    if (z > 131071) {
                        return false;
                    }
                    acc <<= bits;
                    have -= bits;
                    left -= bits;

                    final int b = y > 0 ? q[row - w + x] : 0;
                    final int val = ((z & 1) != 0 ? (z + 1) >> 1 : -(z >> 1)) + medPred(a, b, c);
                    if (val < -32768 || val > 32767) {
                        return false;
                    }
                    q[row + x] = (short) val;
                    a = val;
                    c = b;
                }
            }
        }
        return true;
    }
}
