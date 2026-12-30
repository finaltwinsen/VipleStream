// §CLIENT-CURSOR：跟其他純邏輯測試一樣用 javac＋JUnit 4 直接跑（不碰 Android API）。
package com.limelight.binding.input;

import org.junit.Assert;
import org.junit.Test;

import com.limelight.binding.input.ClientCursorPolicy.Action;
import com.limelight.binding.input.ClientCursorPolicy.Controller;
import com.limelight.binding.input.ClientCursorPolicy.Mode;
import com.limelight.binding.input.ClientCursorPolicy.Shape;
import com.limelight.binding.input.ClientCursorPolicy.ShapeStore;
import com.limelight.binding.input.ClientCursorPolicy.State;

public class ClientCursorPolicyTest {
    // 一張 4x2 的形狀圖案（BGRA），每段資料帶編號方便比對內容有沒有錯位。
    private static byte[] patternBgra(int base) {
        byte[] bgra = new byte[4 * 2 * 4];
        for (int i = 0; i < bgra.length; i++) {
            bgra[i] = (byte)(base + i);
        }
        return bgra;
    }

    private static void feedShape(ShapeStore store, int id, byte[] bgra, int chunkBytes) {
        feedShape(store, id, 4, 2, 0, 0, bgra, chunkBytes);
    }

    private static void feedShape(ShapeStore store, int id, int w, int h, int hotX, int hotY,
                                  byte[] bgra, int chunkBytes) {
        for (int off = 0; off < bgra.length; off += chunkBytes) {
            int len = Math.min(chunkBytes, bgra.length - off);
            byte[] part = new byte[len];
            System.arraycopy(bgra, off, part, 0, len);
            Assert.assertTrue(store.addChunk(id, w, h, hotX, hotY, off, part, 0, len));
        }
    }

    private static byte[] slice(byte[] bgra, int off, int len) {
        byte[] part = new byte[len];
        System.arraycopy(bgra, off, part, 0, len);
        return part;
    }

    @Test
    public void shapeAssemblyInOrder() {
        ShapeStore store = new ShapeStore();
        byte[] bgra = patternBgra(0x10);
        feedShape(store, 1, bgra, 12);  // 32 bytes，段落 12/12/8
        Assert.assertTrue(store.hasComplete(1));
        Shape shape = store.peek(1);
        Assert.assertNotNull(shape);
        Assert.assertArrayEquals(bgra, shape.bgra);
        Assert.assertEquals(1, shape.shapeId);
    }

    @Test
    public void shapeAssemblyIgnoresDuplicateAndGap() {
        byte[] bgra = patternBgra(0x10);

        // 段落起點 0 又來一次＝主機重送，從頭收；重複段不錯位
        ShapeStore dup = new ShapeStore();
        Assert.assertTrue(dup.addChunk(2, 4, 2, 0, 0, 0, slice(bgra, 0, 12), 0, 12));
        Assert.assertTrue(dup.addChunk(2, 4, 2, 0, 0, 0, slice(bgra, 0, 12), 0, 12));
        Assert.assertFalse(dup.hasComplete(2));
        Assert.assertTrue(dup.addChunk(2, 4, 2, 0, 0, 12, slice(bgra, 12, 12), 0, 12));
        Assert.assertTrue(dup.addChunk(2, 4, 2, 0, 0, 24, slice(bgra, 24, 8), 0, 8));
        Assert.assertTrue(dup.hasComplete(2));
        Assert.assertArrayEquals(bgra, dup.peek(2).bgra);

        // 跳號：缺中間一段時後段進不來，補齊後才完成且內容正確
        ShapeStore gap = new ShapeStore();
        Assert.assertTrue(gap.addChunk(3, 4, 2, 0, 0, 0, slice(bgra, 0, 12), 0, 12));
        Assert.assertFalse(gap.addChunk(3, 4, 2, 0, 0, 24, slice(bgra, 24, 8), 0, 8));
        Assert.assertFalse(gap.hasComplete(3));
        Assert.assertTrue(gap.addChunk(3, 4, 2, 0, 0, 12, slice(bgra, 12, 12), 0, 12));
        Assert.assertFalse(gap.hasComplete(3));
        Assert.assertTrue(gap.addChunk(3, 4, 2, 0, 0, 24, slice(bgra, 24, 8), 0, 8));
        Assert.assertTrue(gap.hasComplete(3));
        Assert.assertArrayEquals(bgra, gap.peek(3).bgra);
    }

    @Test
    public void shapeAssemblyRejectsInconsistentChunks() {
        byte[] bgra = patternBgra(0x10);
        byte[] other = patternBgra(0x80);

        // 同一編號中途換尺寸：半成品作廢，重新送完整張才算數
        ShapeStore badLen = new ShapeStore();
        Assert.assertTrue(badLen.addChunk(4, 4, 2, 0, 0, 0, slice(bgra, 0, 12), 0, 12));
        Assert.assertFalse(badLen.addChunk(4, 2, 2, 0, 0, 12, slice(other, 12, 4), 0, 4));
        Assert.assertFalse(badLen.hasComplete(4));
        feedShape(badLen, 4, bgra, 16);
        Assert.assertTrue(badLen.hasComplete(4));
        Assert.assertArrayEquals(bgra, badLen.peek(4).bgra);

        // 編號換了：上一張的半成品丟掉
        ShapeStore sw = new ShapeStore();
        Assert.assertTrue(sw.addChunk(5, 4, 2, 0, 0, 0, slice(bgra, 0, 12), 0, 12));
        feedShape(sw, 6, other, 12);
        Assert.assertTrue(sw.hasComplete(6));
        Assert.assertFalse(sw.hasComplete(5));
        Assert.assertArrayEquals(other, sw.peek(6).bgra);

        // 超出全長、熱點越界、超過最大尺寸、編號 0 都直接拒絕
        ShapeStore over = new ShapeStore();
        Assert.assertFalse(over.addChunk(7, 4, 2, 0, 0, 24, slice(bgra, 24, 8), 0, 16));
        Assert.assertFalse(over.addChunk(7, 4, 2, 4, 0, 0, slice(bgra, 0, 12), 0, 12));
        Assert.assertFalse(over.addChunk(0, 4, 2, 0, 0, 0, slice(bgra, 0, 12), 0, 12));
        Assert.assertFalse(over.addChunk(7, 129, 2, 0, 0, 0, slice(bgra, 0, 12), 0, 12));
        Assert.assertFalse(over.hasComplete(7));
    }

    @Test
    public void shapeCacheKeepsSixteenLru() {
        ShapeStore store = new ShapeStore();
        byte[] bgra = patternBgra(0x20);
        for (int id = 1; id <= 16; id++) {
            feedShape(store, id, bgra, 32);
        }
        Assert.assertEquals(ClientCursorPolicy.CACHE_MAX, store.cachedCount());
        Assert.assertNotNull(store.find(1));  // 引用 1 號 → 1 變成最近用過
        feedShape(store, 17, bgra, 32);
        Assert.assertEquals(ClientCursorPolicy.CACHE_MAX, store.cachedCount());
        Assert.assertTrue(store.hasComplete(1));    // 被用過的留下
        Assert.assertFalse(store.hasComplete(2));   // 最久沒用的被淘汰
        Assert.assertTrue(store.hasComplete(17));

        // 被淘汰的編號整張重送（編號不變）可以再進來
        feedShape(store, 2, bgra, 32);
        Assert.assertTrue(store.hasComplete(2));
    }

    private static State makeState(int state, int shapeId) {
        return new State(state, shapeId, 32768, 16384, 1920, 1080);
    }

    private static void completeShape(Controller c, int id, long nowMs) {
        byte[] bgra = patternBgra(0x30);
        for (int off = 0; off < bgra.length; off += 16) {
            int len = Math.min(16, bgra.length - off);
            c.onShapeChunk(id, 4, 2, 1, 1, off, slice(bgra, off, len), nowMs);
        }
    }

    // 預設情境：已協商、已擷取、已聚焦、最近用過滑鼠、形狀 1 號湊齊。
    // 切換都隔開 2 秒，避免撞上 1 秒頻率限制（那個限制有專門的測試）。
    private static Controller readyController(long nowMs) {
        Controller c = new Controller();
        c.setEnabled(true);
        c.setCaptured(true, nowMs);
        c.setFocused(true, nowMs);
        c.onRealMouseUsed(nowMs);
        completeShape(c, 1, nowMs);
        return c;
    }

    @Test
    public void modeBasicSwitchesOnFreeOnly() {
        Controller c = readyController(1000);
        Assert.assertEquals(Action.SwitchToLocal,
                c.onState(makeState(ClientCursorPolicy.STATE_FREE, 1), 2000));
        Assert.assertTrue(c.isLocal());
        Assert.assertEquals(Action.None,
                c.onState(makeState(ClientCursorPolicy.STATE_FREE, 1), 3000));  // 同狀態再來不重複切
        Assert.assertEquals(Action.SwitchToRelative,
                c.onState(makeState(ClientCursorPolicy.STATE_HIDDEN, 1), 4000));
        Assert.assertEquals(Mode.Relative, c.mode());
        Assert.assertEquals(Action.None,
                c.onState(makeState(ClientCursorPolicy.STATE_CAPTURED, 1), 5000));  // 已在相對，不重複切
        Assert.assertEquals(Action.None,
                c.onState(makeState(ClientCursorPolicy.STATE_UNKNOWN, 1), 6000));
        Assert.assertEquals(Action.None,
                c.onState(makeState(ClientCursorPolicy.STATE_FREE, 0), 7000));  // 還沒有形狀編號
    }

    @Test
    public void modeStateBeforeShapeCompletes() {
        Controller c = new Controller();
        c.setEnabled(true);
        c.setCaptured(true, 1000);
        c.setFocused(true, 1000);
        c.onRealMouseUsed(1000);
        Assert.assertEquals(Action.None,
                c.onState(makeState(ClientCursorPolicy.STATE_FREE, 9), 2000));
        Assert.assertFalse(c.isLocal());
        byte[] bgra = patternBgra(0x40);
        Assert.assertEquals(Action.None,
                c.onShapeChunk(9, 4, 2, 0, 0, 0, slice(bgra, 0, 16), 3000));
        Assert.assertEquals(Action.SwitchToLocal,
                c.onShapeChunk(9, 4, 2, 0, 0, 16, slice(bgra, 16, 16), 4000));
        Assert.assertTrue(c.isLocal());
    }

    @Test
    public void modeButtonHeldDelaysSwitchToLocal() {
        Controller c = readyController(1000);
        Assert.assertEquals(Action.SwitchToLocal,
                c.onState(makeState(ClientCursorPolicy.STATE_FREE, 1), 2000));
        Assert.assertEquals(Action.None, c.setButtonHeld(true, 3000));  // 已經在用本機指標時按下按鍵不切回相對
        Assert.assertEquals(Action.SwitchToRelative,
                c.onState(makeState(ClientCursorPolicy.STATE_HIDDEN, 1), 4000));  // 藏起來馬上切
        Assert.assertEquals(Action.None,
                c.onState(makeState(ClientCursorPolicy.STATE_FREE, 1), 5000));  // 放出來但按鍵還按著：等
        Assert.assertFalse(c.isLocal());
        Assert.assertEquals(Action.SwitchToLocal, c.setButtonHeld(false, 6000));  // 放開才切過去
    }

    @Test
    public void modeCaptureAndFocusGate() {
        Controller c = new Controller();
        c.setEnabled(true);
        c.setFocused(true, 1000);
        c.onRealMouseUsed(1000);
        completeShape(c, 1, 1000);
        Assert.assertEquals(Action.None,
                c.onState(makeState(ClientCursorPolicy.STATE_FREE, 1), 2000));  // captured 還是 false
        Assert.assertEquals(Action.SwitchToLocal, c.setCaptured(true, 3000));
        Assert.assertEquals(Action.SwitchToRelative, c.setCaptured(false, 4000));

        Controller f = readyController(1000);
        Assert.assertEquals(Action.SwitchToLocal,
                f.onState(makeState(ClientCursorPolicy.STATE_FREE, 1), 2000));
        Assert.assertEquals(Action.SwitchToRelative, f.setFocused(false, 3000));  // 失焦馬上回相對
        Assert.assertEquals(Action.None,
                f.onState(makeState(ClientCursorPolicy.STATE_HIDDEN, 1), 4000));
        Assert.assertEquals(Action.None,
                f.onState(makeState(ClientCursorPolicy.STATE_FREE, 1), 5000));  // 期間放出來也不切
        Assert.assertFalse(f.isLocal());
        Assert.assertEquals(Action.None, f.onRealMouseUsed(5500));
        Assert.assertEquals(Action.SwitchToLocal, f.setFocused(true, 6000));  // 焦點回來，用最新的 FREE 狀態切
    }

    @Test
    public void modeRequiresRecentRealMouse() {
        // 沒有用過真的滑鼠（只有觸控）：不切；第一次滑鼠事件到了就切。
        Controller c = new Controller();
        c.setEnabled(true);
        c.setCaptured(true, 1000);
        c.setFocused(true, 1000);
        completeShape(c, 1, 1000);
        Assert.assertEquals(Action.None,
                c.onState(makeState(ClientCursorPolicy.STATE_FREE, 1), 2000));
        Assert.assertFalse(c.isLocal());
        Assert.assertEquals(Action.SwitchToLocal, c.onRealMouseUsed(3000));

        // 滑鼠用過但太久沒用：不切（窗口邊界含等號）。
        Controller stale = readyController(1000);
        Assert.assertEquals(Action.None,
                stale.onState(makeState(ClientCursorPolicy.STATE_FREE, 1),
                        1000 + ClientCursorPolicy.REAL_MOUSE_WINDOW_MS + 1));
        Assert.assertFalse(stale.isLocal());

        Controller edge = readyController(1000);
        Assert.assertEquals(Action.SwitchToLocal,
                edge.onState(makeState(ClientCursorPolicy.STATE_FREE, 1),
                        1000 + ClientCursorPolicy.REAL_MOUSE_WINDOW_MS));
    }

    @Test
    public void localPointerStaysWhileIdleButYieldsToOtherPointers() {
        Controller c = readyController(1000);
        Assert.assertEquals(Action.SwitchToLocal,
                c.onState(makeState(ClientCursorPolicy.STATE_FREE, 1), 2000));
        // 看影片十分鐘沒動滑鼠，主機換了狀態：不收回
        Assert.assertEquals(Action.None,
                c.onState(makeState(ClientCursorPolicy.STATE_FREE, 1), 600_000));
        // 改用觸控板模式的觸控或手把推游標：收回，影像照畫；之後沒動滑鼠就不再切過去
        Assert.assertEquals(Action.SwitchToRelative, c.onOtherPointerUsed(601_000));
        Assert.assertEquals(Action.None,
                c.onState(makeState(ClientCursorPolicy.STATE_FREE, 1), 605_000));
        Assert.assertEquals(Action.SwitchToLocal, c.onRealMouseUsed(610_000));
    }

    @Test
    public void failedSwitchWaitsForCaptureInsteadOfGivingUp() {
        // 重新擷取要幾毫秒；這段時間每個滑鼠事件都失敗一次的話，三次就會整場停用
        Controller c = readyController(1000);
        Assert.assertEquals(Action.SwitchToLocal,
                c.onState(makeState(ClientCursorPolicy.STATE_FREE, 1), 2000));
        c.noteSwitchFailed();
        for (int i = 0; i < 20; i++) {
            Assert.assertEquals(Action.None, c.onRealMouseUsed(2001 + i));
        }
        Assert.assertFalse(c.gaveUp());
        Assert.assertEquals(Action.SwitchToLocal, c.setCaptured(true, 2030));
    }

    @Test
    public void modeUserOverrideStopsAutomation() {
        Controller c = readyController(1000);
        Assert.assertEquals(Action.SwitchToLocal,
                c.onState(makeState(ClientCursorPolicy.STATE_FREE, 1), 2000));
        Assert.assertTrue(c.disableAutomation());  // 呼叫端據此做還原（送 draw(false) 等）
        Assert.assertFalse(c.isLocal());
        Assert.assertEquals(Action.None,
                c.onState(makeState(ClientCursorPolicy.STATE_HIDDEN, 1), 4000));
        Assert.assertEquals(Action.None,
                c.onState(makeState(ClientCursorPolicy.STATE_FREE, 1), 6000));  // 不再自動切過去
        Assert.assertEquals(Action.None, c.onRealMouseUsed(8000));
        Assert.assertFalse(c.isLocal());

        Controller r = readyController(1000);
        Assert.assertFalse(r.disableAutomation());  // 本來就在相對，沒有需要還原的
        Assert.assertEquals(Action.None,
                r.onState(makeState(ClientCursorPolicy.STATE_FREE, 1), 2000));
        Assert.assertFalse(r.isLocal());
    }

    @Test
    public void modeShapeChangeWhileLocal() {
        Controller c = readyController(1000);
        completeShape(c, 2, 1000);
        Assert.assertEquals(Action.SwitchToLocal,
                c.onState(makeState(ClientCursorPolicy.STATE_FREE, 1), 2000));
        // 本機指標顯示中換形狀：只回 UpdateShape，不切模式
        Assert.assertEquals(Action.UpdateShape,
                c.onState(makeState(ClientCursorPolicy.STATE_FREE, 2), 3000));
        Assert.assertTrue(c.isLocal());
        Assert.assertEquals(2, c.currentShape().shapeId);
        // 換到還沒湊齊的形狀：回相對（主機影像照畫），湊齊的那一段到了再切過去
        Assert.assertEquals(Action.SwitchToRelative,
                c.onState(makeState(ClientCursorPolicy.STATE_FREE, 3), 4000));
        byte[] bgra = patternBgra(0x50);
        Assert.assertEquals(Action.None,
                c.onShapeChunk(3, 4, 2, 0, 0, 0, slice(bgra, 0, 16), 5000));
        Assert.assertEquals(Action.SwitchToLocal,
                c.onShapeChunk(3, 4, 2, 0, 0, 16, slice(bgra, 16, 16), 6000));
        Assert.assertTrue(c.isLocal());
    }

    @Test
    public void switchRateLimitGivesUpForTheSession() {
        Controller c = readyController(0);
        Assert.assertEquals(Action.SwitchToLocal,
                c.onState(makeState(ClientCursorPolicy.STATE_FREE, 1), 0));       // 第 1 次
        Assert.assertEquals(Action.SwitchToRelative,
                c.onState(makeState(ClientCursorPolicy.STATE_HIDDEN, 1), 100));  // 第 2 次
        Assert.assertEquals(Action.SwitchToLocal,
                c.onState(makeState(ClientCursorPolicy.STATE_FREE, 1), 200));     // 第 3 次
        // 第 4 次：不再切去本機指標，只允許收掉還原，並停用這一場的自動切換。
        Assert.assertEquals(Action.SwitchToRelative,
                c.onState(makeState(ClientCursorPolicy.STATE_HIDDEN, 1), 300));
        Assert.assertTrue(c.gaveUp());
        Assert.assertFalse(c.isLocal());
        Assert.assertEquals(Action.None,
                c.onState(makeState(ClientCursorPolicy.STATE_FREE, 1), 400));
        Assert.assertEquals(Action.None, c.onRealMouseUsed(500));
        Assert.assertFalse(c.isLocal());
    }

    @Test
    public void switchRateLimitWindowExpires() {
        Controller c = readyController(0);
        long t = 0;
        for (int i = 0; i < 3; i++) {
            Assert.assertEquals(Action.SwitchToLocal,
                    c.onState(makeState(ClientCursorPolicy.STATE_FREE, 1), t));
            t += 1100;  // 隔開 1 秒窗口
            Assert.assertEquals(Action.SwitchToRelative,
                    c.onState(makeState(ClientCursorPolicy.STATE_HIDDEN, 1), t));
            t += 1100;
            Assert.assertEquals(Action.None, c.onRealMouseUsed(t));
        }
        Assert.assertFalse(c.gaveUp());
    }

    @Test
    public void scaledSizeMatchesDesktopRules() {
        // 0.5 倍：1920x1080 主機 → 960x540 影像區，32x32 熱點 (10,6) → 16x16 (5,3)
        ClientCursorPolicy.ScaledShape s =
                ClientCursorPolicy.scaledSize(32, 32, 10, 6, 960, 540, 1920, 1080);
        Assert.assertTrue(s.scaled);
        Assert.assertEquals(16, s.width);
        Assert.assertEquals(16, s.height);
        Assert.assertEquals(5, s.hotX);
        Assert.assertEquals(3, s.hotY);

        // 1.05 倍：±10% 內不縮，圖案與熱點原樣
        s = ClientCursorPolicy.scaledSize(32, 32, 10, 6, 2016, 1134, 1920, 1080);
        Assert.assertFalse(s.scaled);
        Assert.assertEquals(32, s.width);
        Assert.assertEquals(10, s.hotX);

        // 3 倍：1280x720 主機 → 3840x2160 影像區，32x48 熱點 (10,20) → 96x144 (30,60)
        s = ClientCursorPolicy.scaledSize(32, 48, 10, 20, 3840, 2160, 1280, 720);
        Assert.assertTrue(s.scaled);
        Assert.assertEquals(96, s.width);
        Assert.assertEquals(144, s.height);
        Assert.assertEquals(30, s.hotX);
        Assert.assertEquals(60, s.hotY);

        // 夾住：放很大也最多 256（熱點跟著夾回圖案內）
        s = ClientCursorPolicy.scaledSize(128, 128, 100, 100, 3840, 2160, 1280, 720);
        Assert.assertEquals(256, s.width);
        Assert.assertEquals(256, s.height);
        Assert.assertEquals(255, s.hotX);
        Assert.assertEquals(255, s.hotY);

        // 縮很小也至少 8
        s = ClientCursorPolicy.scaledSize(32, 32, 16, 16, 192, 108, 1920, 1080);
        Assert.assertEquals(8, s.width);
        Assert.assertEquals(8, s.height);

        // 寬高取小的比例：寬給 2 倍、高給 1 倍時用 1 倍（影像區較扁的情況不溢出）
        s = ClientCursorPolicy.scaledSize(32, 32, 10, 6, 3840, 1080, 1920, 1080);
        Assert.assertFalse(s.scaled);
        Assert.assertEquals(32, s.width);
        Assert.assertEquals(10, s.hotX);

        // 主機尺寸未知（0）照原圖
        s = ClientCursorPolicy.scaledSize(32, 32, 10, 6, 960, 540, 0, 0);
        Assert.assertFalse(s.scaled);
        Assert.assertEquals(32, s.width);

        // 比例 0.9 邊界：正好 0.9 還是不縮（±10% 含邊界）
        s = ClientCursorPolicy.scaledSize(32, 32, 10, 6, 1728, 972, 1920, 1080);
        Assert.assertFalse(s.scaled);
    }

    @Test
    public void fractionToRegionClampsIntoRegion() {
        int[] out = new int[2];
        ClientCursorPolicy.fractionToRegion(0, 0, 100, 50, 800, 600, out);
        Assert.assertEquals(100, out[0]);
        Assert.assertEquals(50, out[1]);
        ClientCursorPolicy.fractionToRegion(65535, 65535, 100, 50, 800, 600, out);
        Assert.assertEquals(900, out[0]);
        Assert.assertEquals(650, out[1]);
        ClientCursorPolicy.fractionToRegion(32768, 0, 100, 50, 800, 600, out);
        Assert.assertEquals(100 + 32768 * 800 / 65535, out[0]);
        Assert.assertEquals(50, out[1]);
    }

    @Test
    public void bgraBecomesStraightArgb() {
        // createBitmap(int[]) 自己會預乘：這裡只換順序，半透明的顏色不可先乘
        byte[] bgra = new byte[] {
                100, 50, (byte)200, (byte)128,
                10, 20, 30, 0,
                1, 2, 3, (byte)255,
        };
        Shape shape = new Shape(1, 3, 1, 0, 0, bgra);
        int[] argb = ClientCursorPolicy.toArgb(shape);
        Assert.assertEquals(3, argb.length);
        Assert.assertEquals(0x80C83264, argb[0]);
        Assert.assertEquals(0x001E140A, argb[1]);
        Assert.assertEquals(0xFF030201, argb[2]);

        // 資料不夠長：回空陣列，呼叫端放棄這次切換
        Shape shortShape = new Shape(1, 2, 2, 0, 0, new byte[4]);
        Assert.assertEquals(0, ClientCursorPolicy.toArgb(shortShape).length);
    }
}
