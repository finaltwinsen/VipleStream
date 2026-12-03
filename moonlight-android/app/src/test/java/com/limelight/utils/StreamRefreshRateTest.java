// §FRUC-RATE：跟 LogRedactorTest 一樣，gradle 還沒掛 junit，這個檔用 javac＋JUnit 4 直接跑。
package com.limelight.utils;

import org.junit.Assert;
import org.junit.Test;

public class StreamRefreshRateTest {
    private static final float EPS = 0.001f;
    private static final int A14 = 34;
    private static final int A15 = StreamRefreshRate.SDK_ANDROID_15;

    // 跟 Game.onCreate 的補幀段落同一套算法：目標＝min(使用者設定, 螢幕)，主機給一半；螢幕太慢就不補幀
    private static int hostFps(int userFps, float displayHz) {
        int rounded = Math.round(displayHz);
        int target = Math.min(userFps, rounded);
        if (StreamRefreshRate.tooSlowToInterpolate(userFps, rounded)) {
            return target;
        }
        return target / 2;
    }

    @Test
    public void gameDefaultMatchesSurfaceFlingerDivisors() {
        Assert.assertEquals(60f, StreamRefreshRate.gameDefaultHz(60f), EPS);
        Assert.assertEquals(60.000004f, StreamRefreshRate.gameDefaultHz(60.000004f), EPS);
        Assert.assertEquals(45f, StreamRefreshRate.gameDefaultHz(90f), EPS);
        Assert.assertEquals(60f, StreamRefreshRate.gameDefaultHz(120f), EPS);
        Assert.assertEquals(48f, StreamRefreshRate.gameDefaultHz(144f), EPS);
        Assert.assertEquals(55f, StreamRefreshRate.gameDefaultHz(165f), EPS);
        Assert.assertEquals(60f, StreamRefreshRate.gameDefaultHz(240f), EPS);
        Assert.assertEquals(30f, StreamRefreshRate.gameDefaultHz(30f), EPS);
        Assert.assertEquals(0f, StreamRefreshRate.gameDefaultHz(0f), EPS);
        Assert.assertEquals(0f, StreamRefreshRate.gameDefaultHz(Float.NaN), EPS);
    }

    @Test
    public void testersCaseOnAndroid15IgnoresTheGameDefault() {
        // Pixel 5 實測：Current display mode 90、Display refresh rate 45、設定 90
        StreamRefreshRate.Result r = StreamRefreshRate.expected(A15, 90f, 90f, 45f, false, 0f);
        Assert.assertEquals(90f, r.hz, EPS);
        Assert.assertEquals("game-default", r.reason);
        Assert.assertEquals(45, hostFps(90, r.hz));

        // 同一支手機設 60：選到 60.000004 的模式
        r = StreamRefreshRate.expected(A15, 60.000004f, 90f, 45f, false, 0f);
        Assert.assertEquals(60f, r.hz, EPS);
        Assert.assertEquals(30, hostFps(60, r.hz));
    }

    @Test
    public void idlePanelIsNotALimitOnAndroid15() {
        // 開串流那一刻面板閒置在 60：串流 Surface 投 90 之後會升上去
        StreamRefreshRate.Result r = StreamRefreshRate.expected(A15, 90f, 60f, 60f, false, 0f);
        Assert.assertEquals(90f, r.hz, EPS);
        Assert.assertEquals("game-default", r.reason);

        // 120 Hz 面板：遊戲預設讀成 60
        r = StreamRefreshRate.expected(A15, 120f, 120f, 60f, false, 0f);
        Assert.assertEquals(120f, r.hz, EPS);
        Assert.assertEquals(60, hostFps(120, r.hz));
        Assert.assertEquals(30, hostFps(60, r.hz));

        // 144 Hz 面板：讀成 48
        r = StreamRefreshRate.expected(A15, 144f, 144f, 48f, false, 0f);
        Assert.assertEquals(144f, r.hz, EPS);
        Assert.assertEquals(60, hostFps(120, r.hz));
    }

    @Test
    public void nothingToCorrect() {
        StreamRefreshRate.Result r = StreamRefreshRate.expected(A15, 90f, 90f, 90f, false, 0f);
        Assert.assertEquals(90f, r.hz, EPS);
        Assert.assertEquals("selected", r.reason);
        // 讀不到（0）就不當上限
        r = StreamRefreshRate.expected(A15, 90f, 90f, 0f, false, 0f);
        Assert.assertEquals(90f, r.hz, EPS);
    }

    @Test
    public void batterySaverCapsAt60() {
        StreamRefreshRate.Result r = StreamRefreshRate.expected(A15, 90f, 60f, 60f, true, 0f);
        Assert.assertEquals(60f, r.hz, EPS);
        Assert.assertEquals("battery-saver", r.reason);
        Assert.assertEquals(30, hostFps(90, r.hz));

        r = StreamRefreshRate.expected(A15, 120f, 60f, 60f, true, 0f);
        Assert.assertEquals(60f, r.hz, EPS);
        Assert.assertEquals(30, hostFps(120, r.hz));

        // 設定 60 時本來就不超過
        r = StreamRefreshRate.expected(A15, 60f, 60f, 60f, true, 0f);
        Assert.assertEquals(60f, r.hz, EPS);
        Assert.assertEquals("selected", r.reason);
    }

    @Test
    public void batterySaverIgnoredWhenThePanelRunsFaster() {
        // 有些廠商的省電模式不限更新率：面板現在就跑在 90，不採信 60 的上限
        StreamRefreshRate.Result r = StreamRefreshRate.expected(A15, 90f, 90f, 45f, true, 0f);
        Assert.assertEquals(90f, r.hz, EPS);
    }

    @Test
    public void userPeakSettingCaps() {
        // 120 Hz 面板，使用者關掉流暢顯示（peak 60）
        StreamRefreshRate.Result r = StreamRefreshRate.expected(A15, 120f, 60f, 60f, false, 60f);
        Assert.assertEquals(60f, r.hz, EPS);
        Assert.assertEquals("user-peak", r.reason);
        Assert.assertEquals(30, hostFps(120, r.hz));

        // 設定說 60、面板卻跑在 90：設定沒有生效，不採信
        r = StreamRefreshRate.expected(A15, 90f, 90f, 45f, false, 60f);
        Assert.assertEquals(90f, r.hz, EPS);

        // 上限比選定模式高：不影響
        r = StreamRefreshRate.expected(A15, 90f, 60f, 60f, false, 120f);
        Assert.assertEquals(90f, r.hz, EPS);
    }

    @Test
    public void lockBelowTheGameDefaultIsReal() {
        // 遊戲模式介入鎖 30：90 Hz 面板上讀到 30（遊戲預設只會是 45）
        StreamRefreshRate.Result r = StreamRefreshRate.expected(A15, 90f, 90f, 30f, false, 0f);
        Assert.assertEquals(30f, r.hz, EPS);
        Assert.assertEquals("locked", r.reason);
        // 不補幀，直接要 30
        Assert.assertEquals(30, hostFps(90, r.hz));

        r = StreamRefreshRate.expected(A15, 120f, 120f, 40f, false, 0f);
        Assert.assertEquals(40f, r.hz, EPS);
        Assert.assertEquals(40, hostFps(120, r.hz));

        // 省電模式不會把鎖住的值往上拉
        r = StreamRefreshRate.expected(A15, 120f, 60f, 30f, true, 0f);
        Assert.assertEquals(30f, r.hz, EPS);
    }

    @Test
    public void android14KeepsTheOldMinimum() {
        StreamRefreshRate.Result r = StreamRefreshRate.expected(A14, 90f, 90f, 45f, false, 0f);
        Assert.assertEquals(45f, r.hz, EPS);
        Assert.assertEquals("current", r.reason);
        r = StreamRefreshRate.expected(A14, 60f, 90f, 90f, false, 0f);
        Assert.assertEquals(60f, r.hz, EPS);
        Assert.assertEquals("selected", r.reason);
        // Android 14 以前不看省電模式與設定（照舊取目前更新率）
        r = StreamRefreshRate.expected(A14, 120f, 120f, 120f, true, 60f);
        Assert.assertEquals(120f, r.hz, EPS);
        r = StreamRefreshRate.expected(28, 90f, 60f, 60f, false, 0f);
        Assert.assertEquals(60f, r.hz, EPS);
    }

    @Test
    public void userPeakFollowsDisplayModeDirector() {
        Assert.assertEquals(60f, StreamRefreshRate.userPeakHz(0f, 60f), EPS);
        Assert.assertEquals(90f, StreamRefreshRate.userPeakHz(90f, 60f), EPS);
        Assert.assertEquals(90f, StreamRefreshRate.userPeakHz(0f, 90f), EPS);
        Assert.assertEquals(0f, StreamRefreshRate.userPeakHz(0f, 0f), EPS);
        Assert.assertEquals(0f, StreamRefreshRate.userPeakHz(0f, -1f), EPS);
        Assert.assertEquals(0f, StreamRefreshRate.userPeakHz(0f, Float.POSITIVE_INFINITY), EPS);
        Assert.assertEquals(0f, StreamRefreshRate.userPeakHz(Float.POSITIVE_INFINITY, 60f), EPS);
        Assert.assertEquals(0f, StreamRefreshRate.userPeakHz(0f, Float.NaN), EPS);
        Assert.assertEquals(0f, StreamRefreshRate.userPeakHz(Float.NaN, 60f), EPS);
    }

    @Test
    public void interpolationNeedsAtLeast50Hz() {
        Assert.assertTrue(StreamRefreshRate.tooSlowToInterpolate(90, 45));
        Assert.assertTrue(StreamRefreshRate.tooSlowToInterpolate(60, 45));
        Assert.assertTrue(StreamRefreshRate.tooSlowToInterpolate(60, 49));
        Assert.assertTrue(StreamRefreshRate.tooSlowToInterpolate(30, 24));
        Assert.assertFalse(StreamRefreshRate.tooSlowToInterpolate(60, 50));
        Assert.assertFalse(StreamRefreshRate.tooSlowToInterpolate(60, 60));
        Assert.assertFalse(StreamRefreshRate.tooSlowToInterpolate(90, 60));
        // 使用者自己選的低幀率照舊補幀
        Assert.assertFalse(StreamRefreshRate.tooSlowToInterpolate(45, 45));
        Assert.assertFalse(StreamRefreshRate.tooSlowToInterpolate(30, 90));
        Assert.assertFalse(StreamRefreshRate.tooSlowToInterpolate(60, 0));
    }

    @Test
    public void clientRefreshRateFollowsTheRequestedRate() {
        // 跟要求的幀率一致或是 NTSC：照舊送螢幕更新率
        Assert.assertEquals(6000, StreamRefreshRate.clientRefreshRateX100(60, 60.000004f));
        Assert.assertEquals(5994, StreamRefreshRate.clientRefreshRateX100(60, 59.94f));
        Assert.assertEquals(11988, StreamRefreshRate.clientRefreshRateX100(120, 119.88f));
        Assert.assertEquals(2997, StreamRefreshRate.clientRefreshRateX100(30, 29.97f));
        // 主機的 framerateX100_to_rational 把 2397 與 2398 都當 24000/1001
        Assert.assertEquals(2398, StreamRefreshRate.clientRefreshRateX100(24, 23.976f));
        // 對不上就送要求的幀率（主機拿它當擷取節拍）
        Assert.assertEquals(6000, StreamRefreshRate.clientRefreshRateX100(60, 45f));
        Assert.assertEquals(6000, StreamRefreshRate.clientRefreshRateX100(60, 120f));
        Assert.assertEquals(12000, StreamRefreshRate.clientRefreshRateX100(120, 60f));
        // 補幀：跟原本一樣送主機幀率
        Assert.assertEquals(4500, StreamRefreshRate.clientRefreshRateX100(45, 90f));
        Assert.assertEquals(3000, StreamRefreshRate.clientRefreshRateX100(30, 60f));
        // 限幀模式的「螢幕減一」不能被拉回螢幕更新率
        Assert.assertEquals(5900, StreamRefreshRate.clientRefreshRateX100(59, 60f));
        Assert.assertEquals(11900, StreamRefreshRate.clientRefreshRateX100(119, 120f));
        // 沒有要求的幀率：跟原本一樣送螢幕更新率
        Assert.assertEquals(5994, StreamRefreshRate.clientRefreshRateX100(0, 59.94f));
    }
}
