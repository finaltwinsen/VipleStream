package com.limelight.binding.input;

/**
 * §CLIENT-CURSOR：主機游標改由這台裝置自己的系統指標顯示的純邏輯（不碰 Android API）。
 *
 * <p>為什麼：游標畫進影像時只跟串流張數走（補幀時游標還是主機幀率），而且要等擷取、編碼、
 * 網路與解碼。主機送來游標的狀態與形狀（0x5516，格式見 common-c 的 ClientCursor.h），觀看端用
 * 自己的系統指標畫，順暢度跟螢幕更新率走。遊戲把游標藏起來或鎖住（HIDDEN／CAPTURED）就馬上切回
 * 相對模式。桌面端對應 moonlight-qt/app/streaming/input/clientcursor.h，這裡是 Android 版，
 * 規則跟那邊對齊，差異只有 Android 特有的三點（見 {@link Controller}）。</p>
 *
 * <p>這支檔只放可以用單元測試驗的部分（ClientCursorPolicyTest）：形狀分段重組與 16 個的 LRU
 * 快取、現在該用「本機指標＋絕對座標」還是「相對」的決定、指標縮放尺寸、主機狀態位置換算成
 * 影像像素、以及 BGRA 轉 Android Bitmap 要的預乘 ARGB。真正去碰 PointerIcon、指標擷取與送
 * 封包的是 Game（只能在主執行緒），它照 Controller 回的 Action 順序做事。</p>
 */
public final class ClientCursorPolicy {
    // 協定常數，跟 common-c 的 ClientCursor.h 一致（那邊不可改，兩邊長度與範圍要相同）。
    public static final int STATE_UNKNOWN = 0;
    public static final int STATE_FREE = 1;
    public static final int STATE_HIDDEN = 2;
    public static final int STATE_CAPTURED = 3;

    public static final int MAX_DIM = 128;
    public static final int CACHE_MAX = 16;
    public static final int CHUNK_MAX = 1024;

    /** 「最近有用真的滑鼠」的窗口：最後一次真的滑鼠事件在這麼久之內才算數。 */
    public static final long REAL_MOUSE_WINDOW_MS = 30_000L;
    /** 1 秒內最多正式切換幾次（防兩邊來回搶）；超過就這一場不再用本機指標。 */
    public static final int MAX_SWITCHES_PER_SECOND = 3;
    public static final long SWITCH_WINDOW_MS = 1_000L;

    private ClientCursorPolicy() {}

    /** 一張湊齊的游標形狀（BGRA、不預乘、由上往下，跟主機送的一樣）。 */
    public static final class Shape {
        public final int shapeId;
        public final int width;
        public final int height;
        public final int hotX;
        public final int hotY;
        public final byte[] bgra;

        public Shape(int shapeId, int width, int height, int hotX, int hotY, byte[] bgra) {
            this.shapeId = shapeId;
            this.width = width;
            this.height = height;
            this.hotX = hotX;
            this.hotY = hotY;
            this.bgra = bgra;
        }
    }

    /** 主機狀態訊息裡觀看端用得到的欄位（0x5516 種類 1）。 */
    public static final class State {
        public final int state;
        public final int shapeId;
        public final int x;
        public final int y;
        public final int displayWidth;
        public final int displayHeight;

        public State(int state, int shapeId, int x, int y, int displayWidth, int displayHeight) {
            this.state = state;
            this.shapeId = shapeId;
            this.x = x;
            this.y = y;
            this.displayWidth = displayWidth;
            this.displayHeight = displayHeight;
        }
    }

    /** 形狀的一段（0x5516 種類 2，已解析、資料是這一段的副本）。 */
    public static final class Chunk {
        public final int shapeId;
        public final int width;
        public final int height;
        public final int hotX;
        public final int hotY;
        public final int offset;
        public final byte[] data;

        public Chunk(int shapeId, int width, int height, int hotX, int hotY, int offset, byte[] data) {
            this.shapeId = shapeId;
            this.width = width;
            this.height = height;
            this.hotX = hotX;
            this.hotY = hotY;
            this.offset = offset;
            this.data = data;
        }
    }

    /**
     * 形狀重組與快取，規則跟桌面端 ShapeStore 相同：
     * 段落起點一定要等於已經收到的長度才收（重複與跳號忽略、半成品保留）；換編號丟掉上一張
     * 半成品；同編號中途換尺寸／熱點整張丟掉；起點 0 又來一次＝主機重送，從頭收；已在快取裡的
     * 編號再送段落就忽略。快取留最近用過的 {@link #CACHE_MAX} 個：湊齊時是「用過」、狀態引用到
     * 它時也算「用過」，超出的淘汰最久沒用的。
     */
    public static final class ShapeStore {
        // 最久沒用的在最前面，最近用過的在最後面。
        private final java.util.ArrayList<Shape> cache = new java.util.ArrayList<>();
        private boolean pendingValid;
        private int pendingId;
        private int pendingWidth;
        private int pendingHeight;
        private int pendingHotX;
        private int pendingHotY;
        private byte[] pendingData;
        private int pendingLen;

        public boolean addChunk(Chunk chunk) {
            if (chunk == null || chunk.data == null) {
                return false;
            }
            return addChunk(chunk.shapeId, chunk.width, chunk.height, chunk.hotX, chunk.hotY,
                    chunk.offset, chunk.data, 0, chunk.data.length);
        }

        public boolean addChunk(int shapeId, int width, int height, int hotX, int hotY,
                                int offset, byte[] data, int dataOffset, int length) {
            if (shapeId == 0 || data == null || length <= 0 || width <= 0 || height <= 0
                    || width > MAX_DIM || height > MAX_DIM || hotX >= width || hotY >= height
                    || dataOffset < 0 || length > data.length - dataOffset) {
                return false;
            }
            final int total = width * height * 4;
            if (offset < 0 || offset >= total || length > total - offset) {
                return false;
            }
            if (peek(shapeId) != null) {
                return false;  // 已在快取裡，同一編號內容不會變
            }

            if (!pendingValid || shapeId != pendingId) {
                beginPending(shapeId, width, height, hotX, hotY, total);
            } else if (width != pendingWidth || height != pendingHeight
                    || hotX != pendingHotX || hotY != pendingHotY) {
                // 同一編號卻換了尺寸／熱點：兩張對不起來，整張丟掉重來
                pendingValid = false;
                pendingData = null;
                pendingLen = 0;
                return false;
            } else if (offset == 0) {
                pendingLen = 0;  // 主機從頭重送
            }

            if (pendingLen != offset) {
                return false;  // 重複（較小）或跳號（較大）：不收，半成品保留
            }
            System.arraycopy(data, dataOffset, pendingData, pendingLen, length);
            pendingLen += length;

            if (pendingLen == total) {
                Shape done = new Shape(pendingId, pendingWidth, pendingHeight,
                        pendingHotX, pendingHotY, pendingData);
                pendingValid = false;
                pendingData = null;
                pendingLen = 0;
                cache.add(done);
                while (cache.size() > CACHE_MAX) {
                    cache.remove(0);  // 最久沒用的（最前面）
                }
            }
            return true;
        }

        private void beginPending(int shapeId, int width, int height, int hotX, int hotY, int total) {
            pendingValid = true;
            pendingId = shapeId;
            pendingWidth = width;
            pendingHeight = height;
            pendingHotX = hotX;
            pendingHotY = hotY;
            pendingData = new byte[total];
            pendingLen = 0;
        }

        /** 查得到就回它，並記成最近用過（狀態引用形狀時用這個）。 */
        public Shape find(int shapeId) {
            for (int i = cache.size() - 1; i >= 0; i--) {
                if (cache.get(i).shapeId == shapeId) {
                    Shape hit = cache.remove(i);
                    cache.add(hit);
                    return hit;
                }
            }
            return null;
        }

        public Shape peek(int shapeId) {
            for (Shape s : cache) {
                if (s.shapeId == shapeId) {
                    return s;
                }
            }
            return null;
        }

        public boolean hasComplete(int shapeId) {
            return peek(shapeId) != null;
        }

        public int cachedCount() {
            return cache.size();
        }
    }

    public enum Mode {
        Relative,       // 相對座標（現在的指標擷取方式），游標由主機畫進影像
        LocalPointer,   // 本機系統指標顯示游標，送絕對座標，請主機不要畫
    }

    public enum Action {
        None,
        SwitchToLocal,
        SwitchToRelative,
        UpdateShape,  // 還在 LocalPointer，但要換顯示的形狀不一樣了，只換圖案
    }

    /**
     * 「現在該用哪種模式」的決定（純邏輯，呼叫端在主執行緒照 Action 做事）。
     *
     * <p>切到本機指標需要全部成立：已協商、主機狀態是 FREE、形狀齊全、指標正被擷取、視窗有
     * 焦點、最近有用真的滑鼠、按鍵沒有按著、使用者沒有親自切過模式、這一場沒有被切換頻率
     * 限制停用。任一不成立就回相對；其中「由本機指標切回相對」馬上切（遊戲藏起游標時不能拖），
     * 反方向「由相對切到本機指標」在按鍵按著時不切（拖曳時換模式會亂掉），放開後才切。
     * 「擷取」在切到本機指標之後以假擷取{@code (isLocal)}維持（跟桌面端 fake capture 同一招），
     * 呼叫端不要在切過去後再把字面的 {@code hasPointerCapture=false} 餵進來。</p>
     *
     * <p>跟桌面端不同的地方有三點：桌面端的「使用者本來就是絕對模式」在 Android 不適用——
     * Android 的絕對模式還是靠擷取的相對位移換算，放開擷取就改成 SOURCE_MOUSE 絕對事件，
     * 按著按鍵時切一樣會亂，所以不分模式都等放開；Android 另外要求最近有用真的滑鼠（形狀與
     * 觸控模式的裝置不會自己跳成本機指標）；Android 另外有切換頻率限制，1 秒超過
     * {@link #MAX_SWITCHES_PER_SECOND} 次就這一場停用（只允許最後一次切回相對還原）。</p>
     *
     * <p>呼叫端（Game）只在主執行緒呼叫這裡的方法；時間一律由呼叫端傳進來（單調時鐘毫秒），
     * 這支類別自己不讀時鐘，測試才測得到頻率限制。</p>
     */
    public static final class Controller {
        private boolean enabled;
        private boolean captured;
        private boolean focused;
        private boolean buttonHeld;
        private boolean userOverride;
        private boolean gaveUp;
        private boolean haveState;
        private Mode mode = Mode.Relative;
        private int shownShapeId;
        private boolean hasRealMouse;
        private long lastRealMouseMs;
        private State state;
        private final ShapeStore shapes = new ShapeStore();
        // 最近幾次正式切換的時刻（Long.MIN_VALUE＝還沒切過）。
        private final long[] switchTimesMs =
                new long[] { Long.MIN_VALUE, Long.MIN_VALUE, Long.MIN_VALUE };

        public void setEnabled(boolean enabled) {
            this.enabled = enabled;
        }

        public boolean isEnabled() {
            return enabled;
        }

        public boolean isCaptured() {
            return captured;
        }

        public boolean isFocused() {
            return focused;
        }

        public boolean isButtonHeld() {
            return buttonHeld;
        }

        public boolean userOverride() {
            return userOverride;
        }

        public boolean gaveUp() {
            return gaveUp;
        }

        public Mode mode() {
            return mode;
        }

        public boolean isLocal() {
            return mode == Mode.LocalPointer;
        }

        public State state() {
            return haveState ? state : null;
        }

        public ShapeStore shapes() {
            return shapes;
        }

        /** 目前狀態引用的形狀（湊齊才有；查到時算一次「用過」更新 LRU）。 */
        public Shape currentShape() {
            if (!haveState || state.shapeId == 0) {
                return null;
            }
            return shapes.find(state.shapeId);
        }

        public boolean hasRecentRealMouse(long nowMs) {
            if (!hasRealMouse) {
                return false;
            }
            long elapsed = nowMs - lastRealMouseMs;
            return elapsed >= 0 && elapsed <= REAL_MOUSE_WINDOW_MS;
        }

        public Action onState(State newState, long nowMs) {
            state = newState;
            haveState = true;
            if (newState.shapeId != 0) {
                shapes.find(newState.shapeId);  // 引用到了＝用過
            }
            return reevaluate(nowMs);
        }

        public Action onShapeChunk(Chunk chunk, long nowMs) {
            if (!enabled) {
                return Action.None;
            }
            shapes.addChunk(chunk);
            return reevaluate(nowMs);
        }

        public Action onShapeChunk(int shapeId, int width, int height, int hotX, int hotY,
                                   int offset, byte[] data, long nowMs) {
            return onShapeChunk(new Chunk(shapeId, width, height, hotX, hotY, offset, data), nowMs);
        }

        /** 記一次真的滑鼠事件（SOURCE_MOUSE、擷取中的滑鼠、或擷取中的觸控板）。 */
        public Action onRealMouseUsed(long nowMs) {
            hasRealMouse = true;
            lastRealMouseMs = nowMs;
            return reevaluate(nowMs);
        }

        /** 觸控板模式的觸控、手把等用相對位移推主機的游標：本機指標不會跟著動，要讓影像照畫。 */
        public Action onOtherPointerUsed(long nowMs) {
            hasRealMouse = false;
            return reevaluate(nowMs);
        }

        public Action setCaptured(boolean captured, long nowMs) {
            this.captured = captured;
            return reevaluate(nowMs);
        }

        public Action setFocused(boolean focused, long nowMs) {
            this.focused = focused;
            return reevaluate(nowMs);
        }

        public Action setButtonHeld(boolean held, long nowMs) {
            buttonHeld = held;
            return reevaluate(nowMs);
        }

        /**
         * 使用者親自切了游標顯示（Android 的 Ctrl+Alt+Shift+C）：停用自動切換。回傳 true 表示此刻
         * 是 LocalPointer、呼叫端要做「切回相對」的還原（只是不要再進自動模式）；此後 reevaluate
         * 恆回 None。
         */
        public boolean disableAutomation() {
            userOverride = true;
            shownShapeId = 0;
            if (mode == Mode.LocalPointer) {
                mode = Mode.Relative;
                return true;
            }
            return false;
        }

        /**
         * 呼叫端的切換沒成功（例如建不出指標圖案、或這時其實沒有擷取）：回到相對的判斷基準，
         * 下次條件齊了還可以再試，不會卡在 LocalPointer 以為自己在顯示。這次嘗試已經在
         * reevaluate 裡算進頻率限制，失敗也會算，避免兩邊一直搶。
         * 視同還沒拿到擷取：等 onPointerCaptureChange 再試，不然每個滑鼠事件都試一次，
         * 重新擷取的那幾毫秒就會把頻率額度用完、整場停用。
         */
        public void noteSwitchFailed() {
            captured = false;
            mode = Mode.Relative;
            shownShapeId = 0;
        }

        private Mode desiredMode(long nowMs) {
            if (!enabled || userOverride || gaveUp || !haveState) {
                return Mode.Relative;
            }
            if (state.state != STATE_FREE) {
                return Mode.Relative;  // UNKNOWN／HIDDEN／CAPTURED：影像照畫
            }
            if (state.shapeId == 0 || !shapes.hasComplete(state.shapeId)) {
                return Mode.Relative;  // 形狀還沒齊（或主機還沒給編號）
            }
            if (!captured || !focused) {
                return Mode.Relative;
            }
            // 切過去之後放著不動也留在本機指標；改用別的東西移動時 onOtherPointerUsed 會收回
            if (mode == Mode.Relative ? !hasRecentRealMouse(nowMs) : !hasRealMouse) {
                return Mode.Relative;  // 只有觸控、或滑鼠很久沒用過：不自己跳成本機指標
            }
            // 由相對切到本機指標時按鍵按著不切；由本機指標切回相對則不看按鍵（馬上切）。
            if (mode == Mode.Relative && buttonHeld) {
                return Mode.Relative;
            }
            return Mode.LocalPointer;
        }

        private Action reevaluate(long nowMs) {
            Mode desired = desiredMode(nowMs);
            if (desired != mode) {
                if (!tryRecordSwitch(nowMs)) {
                    // 1 秒內切太多次：這一場不再用，只允許把本機指標收掉還原。
                    gaveUp = true;
                    shownShapeId = 0;
                    if (mode == Mode.LocalPointer) {
                        mode = Mode.Relative;
                        return Action.SwitchToRelative;
                    }
                    return Action.None;
                }
                mode = desired;
                shownShapeId = (desired == Mode.LocalPointer && haveState) ? state.shapeId : 0;
                return desired == Mode.LocalPointer ? Action.SwitchToLocal : Action.SwitchToRelative;
            }
            if (desired == Mode.LocalPointer && haveState && state.shapeId != shownShapeId) {
                shownShapeId = state.shapeId;
                return Action.UpdateShape;
            }
            return Action.None;
        }

        private boolean tryRecordSwitch(long nowMs) {
            int active = 0;
            int freeSlot = -1;
            for (int i = 0; i < switchTimesMs.length; i++) {
                long t = switchTimesMs[i];
                if (t == Long.MIN_VALUE || nowMs - t > SWITCH_WINDOW_MS || t > nowMs) {
                    if (freeSlot < 0) {
                        freeSlot = i;
                    }
                } else {
                    active++;
                }
            }
            if (active >= MAX_SWITCHES_PER_SECOND || freeSlot < 0) {
                return false;
            }
            switchTimesMs[freeSlot] = nowMs;
            return true;
        }
    }

    public static final class ScaledShape {
        public final int width;
        public final int height;
        public final int hotX;
        public final int hotY;
        public final boolean scaled;

        public ScaledShape(int width, int height, int hotX, int hotY, boolean scaled) {
            this.width = width;
            this.height = height;
            this.hotX = hotX;
            this.hotY = hotY;
            this.scaled = scaled;
        }
    }

    /**
     * 指標縮放：指標大小＝形狀像素 × 影像區寬 ÷ 主機螢幕寬（寬高取小的比例），結果夾在
     * 8～256，熱點跟著縮、夾在圖案範圍內。比例接近 1（±10% 內）就不縮，避免把 1:1 的圖案附近
     * 取樣弄模糊。用整數算（比例 = num/den，取小的那一對）。跟桌面端 scaledSize() 相同。
     */
    public static ScaledShape scaledSize(int shapeW, int shapeH, int hotX, int hotY,
                                         int dstW, int dstH, int hostW, int hostH) {
        if (shapeW <= 0 || shapeH <= 0 || dstW <= 0 || dstH <= 0 || hostW <= 0 || hostH <= 0) {
            return new ScaledShape(shapeW, shapeH, hotX, hotY, false);
        }
        long num;
        long den;
        if ((long)dstW * hostH <= (long)dstH * hostW) {
            num = dstW;
            den = hostW;
        } else {
            num = dstH;
            den = hostH;
        }
        if (num * 10 >= den * 9 && num * 10 <= den * 11) {
            return new ScaledShape(shapeW, shapeH, hotX, hotY, false);  // ±10% 內不縮
        }
        int scaledW = scaleDim(shapeW, num, den);
        int scaledH = scaleDim(shapeH, num, den);
        return new ScaledShape(scaledW, scaledH,
                scaleHot(hotX, num, den, scaledW), scaleHot(hotY, num, den, scaledH), true);
    }

    private static int scaleDim(int v, long num, long den) {
        long r = ((long)v * num + den / 2) / den;
        if (r < 8) {
            r = 8;
        }
        if (r > 256) {
            r = 256;
        }
        return (int)r;
    }

    private static int scaleHot(int v, long num, long den, int dim) {
        long r = ((long)v * num + den / 2) / den;
        if (r < 0) {
            r = 0;
        }
        if (r > dim - 1) {
            r = dim - 1;
        }
        return (int)r;
    }

    /**
     * 主機狀態的位置（串流畫面內的比例 0..65535）→ 影像區內的像素座標（夾在區內）。
     * 結果寫進 {@code out[0]}、{@code out[1]}。跟桌面端 fractionToRegion() 相同。
     */
    public static void fractionToRegion(int fx, int fy, int dstX, int dstY, int dstW, int dstH, int[] out) {
        long x = dstW > 0 ? (long)fx * dstW / 65535 : 0;
        long y = dstH > 0 ? (long)fy * dstH / 65535 : 0;
        if (x < 0) {
            x = 0;
        }
        if (y < 0) {
            y = 0;
        }
        if (dstW > 0 && x > dstW) {
            x = dstW;
        }
        if (dstH > 0 && y > dstH) {
            y = dstH;
        }
        out[0] = dstX + (int)x;
        out[1] = dstY + (int)y;
    }

    /**
     * BGRA（協定格式）→ Bitmap.createBitmap(int[]) 要的 ARGB。那個 API 收「不預乘」的顏色、自己預乘；
     * 這裡先乘會變成乘兩次，半透明邊緣會發黑。資料不夠長回空陣列，呼叫端據此放棄這次切換。
     */
    public static int[] toArgb(Shape shape) {
        if (shape == null || shape.bgra == null || shape.width <= 0 || shape.height <= 0
                || shape.bgra.length < shape.width * shape.height * 4) {
            return new int[0];
        }
        int[] out = new int[shape.width * shape.height];
        for (int i = 0; i < out.length; i++) {
            int p = i * 4;
            out[i] = ((shape.bgra[p + 3] & 0xFF) << 24) | ((shape.bgra[p + 2] & 0xFF) << 16)
                    | ((shape.bgra[p + 1] & 0xFF) << 8) | (shape.bgra[p] & 0xFF);
        }
        return out;
    }
}
