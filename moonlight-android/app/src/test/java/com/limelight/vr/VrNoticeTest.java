package com.limelight.vr;

import com.limelight.R;

import org.junit.Assert;
import org.junit.Test;

/**
 * §VR-NOTICE：VrNotice 的 JVM 單元測試（不連 Android）。
 * 釘住 code／reason 對應的資源編號、未知 code 不顯示，以及短時間去重。
 */
public class VrNoticeTest {
    @Test
    public void knownCodesMapToExistingStrings() {
        Assert.assertEquals(R.string.vr_notice_pad_on_auto, VrNotice.textRes(1, 0));
        Assert.assertEquals(R.string.vr_notice_pad_on_manual, VrNotice.textRes(2, 0));
        Assert.assertEquals(R.string.vr_notice_pad_off_manual, VrNotice.textRes(3, 0));
        Assert.assertEquals(R.string.vr_notice_pad_unavailable, VrNotice.textRes(4, 0));
        Assert.assertEquals(R.string.vr_notice_mic_unavailable, VrNotice.textRes(5, 0));
        Assert.assertEquals(R.string.vr_notice_dual_gpu_degraded, VrNotice.textRes(6, 0));
        Assert.assertEquals(R.string.vr_notice_dual_gpu_unavailable, VrNotice.textRes(7, 0));
        Assert.assertEquals(R.string.vr_notice_game_video_blank, VrNotice.textRes(8, 0));
        Assert.assertEquals(R.string.vr_notice_game_not_in_vr, VrNotice.textRes(9, 0));
        // NOTICE 10 只有 kind=1 是更新中，其餘（含沒有 kind）都是準備中。
        Assert.assertEquals(R.string.vr_notice_steam_busy_updating, VrNotice.textRes(10, 1));
        Assert.assertEquals(R.string.vr_notice_steam_busy_ready, VrNotice.textRes(10, 0));
        Assert.assertEquals(R.string.vr_notice_steam_busy_ready, VrNotice.textRes(10, 2));
        Assert.assertEquals(R.string.vr_notice_steam_busy_ready, VrNotice.textRes(10, 0x7f));
    }

    @Test
    public void unknownCodesReturnZeroSoCallersOnlyLog() {
        Assert.assertEquals(0, VrNotice.textRes(0, 0));
        Assert.assertEquals(0, VrNotice.textRes(11, 0));
        Assert.assertEquals(0, VrNotice.textRes(0xfe, 0x7f));
        Assert.assertEquals(0, VrNotice.textRes(-1, 0));
        Assert.assertEquals(0, VrNotice.reasonRes(0, 0));
        Assert.assertEquals(0, VrNotice.reasonRes(0xfe, 0x7f));
        // 已知但不需要參數的 code 沒有子句。
        Assert.assertEquals(0, VrNotice.reasonRes(1, 0));
        Assert.assertEquals(0, VrNotice.reasonRes(10, 1));
    }

    @Test
    public void dualGpuStoppedReasonsMapToTheExistingStrings() {
        Assert.assertEquals(R.string.vr_notice_dual_stopped_used_feature, VrNotice.reasonRes(6, 1));
        Assert.assertEquals(R.string.vr_notice_dual_stopped_memory_address, VrNotice.reasonRes(6, 2));
        Assert.assertEquals(R.string.vr_notice_dual_stopped_stereo_unknown, VrNotice.reasonRes(6, 3));
        Assert.assertEquals(R.string.vr_notice_dual_stopped_pictures_differ, VrNotice.reasonRes(6, 4));
        Assert.assertEquals(R.string.vr_notice_dual_stopped_test_injection, VrNotice.reasonRes(6, 5));
        Assert.assertEquals(R.string.vr_notice_dual_stopped_capture_unreachable, VrNotice.reasonRes(6, 6));
        Assert.assertEquals(R.string.vr_notice_dual_stopped_second_oom, VrNotice.reasonRes(6, 7));
        Assert.assertEquals(R.string.vr_notice_dual_stopped_second_error, VrNotice.reasonRes(6, 8));
        Assert.assertEquals(R.string.vr_notice_dual_stopped_second_hung, VrNotice.reasonRes(6, 9));
        Assert.assertEquals(R.string.vr_notice_dual_stopped_relaunch_one_gpu, VrNotice.reasonRes(6, 0x80));
        Assert.assertEquals(R.string.vr_notice_dual_stopped_second_gpu, VrNotice.reasonRes(6, 0x81));
        Assert.assertEquals(R.string.vr_notice_dual_stopped_no_picture, VrNotice.reasonRes(6, 0x82));
        Assert.assertEquals(R.string.vr_notice_dual_stopped_unknown, VrNotice.reasonRes(6, 0));
        Assert.assertEquals(R.string.vr_notice_dual_stopped_unknown, VrNotice.reasonRes(6, 10));
        Assert.assertEquals(R.string.vr_notice_dual_stopped_unknown, VrNotice.reasonRes(6, 0x83));
    }

    @Test
    public void dualGpuUnavailableReasonsMapToTheExistingStrings() {
        Assert.assertEquals(R.string.vr_notice_dual_unavail_disabled, VrNotice.reasonRes(7, 1));
        Assert.assertEquals(R.string.vr_notice_dual_unavail_no_second_gpu, VrNotice.reasonRes(7, 2));
        Assert.assertEquals(R.string.vr_notice_dual_unavail_game_unsupported, VrNotice.reasonRes(7, 3));
        Assert.assertEquals(R.string.vr_notice_dual_unavail_failed_before, VrNotice.reasonRes(7, 4));
        Assert.assertEquals(R.string.vr_notice_dual_unavail_host_condition, VrNotice.reasonRes(7, 5));
        Assert.assertEquals(R.string.vr_notice_dual_unavail_close_steamvr, VrNotice.reasonRes(7, 6));
        Assert.assertEquals(R.string.vr_notice_dual_unavail_anticheat, VrNotice.reasonRes(7, 7));
        Assert.assertEquals(R.string.vr_notice_dual_unavail_graphics_api, VrNotice.reasonRes(7, 8));
        Assert.assertEquals(R.string.vr_notice_dual_unavail_pair, VrNotice.reasonRes(7, 9));
        Assert.assertEquals(R.string.vr_notice_dual_unavail_client_decoder, VrNotice.reasonRes(7, 10));
        Assert.assertEquals(R.string.vr_notice_dual_unavail_client_off, VrNotice.reasonRes(7, 11));
        Assert.assertEquals(R.string.vr_notice_dual_unavail_unknown, VrNotice.reasonRes(7, 0));
        Assert.assertEquals(R.string.vr_notice_dual_unavail_unknown, VrNotice.reasonRes(7, 12));
    }

    @Test
    public void deduperSuppressesSameNoticeWithinWindow() {
        VrNotice.Deduper d = new VrNotice.Deduper();
        Assert.assertTrue(d.accept(6, 0x80, 1000L));
        Assert.assertFalse(d.accept(6, 0x80, 1000L));
        Assert.assertFalse(d.accept(6, 0x80, 5999L));
        // 時間窗屆滿（差 5000 ms）可以再顯示。
        Assert.assertTrue(d.accept(6, 0x80, 6000L));
        // 不同 reason 視為不同訊息。
        Assert.assertTrue(d.accept(6, 0x81, 6001L));
        // 不同 code 也是不同訊息。
        Assert.assertTrue(d.accept(9, 0, 6002L));
    }

    @Test
    public void deduperTracksEachNoticeEvenIfAnotherComesBetween() {
        VrNotice.Deduper d = new VrNotice.Deduper();
        Assert.assertTrue(d.accept(10, 1, 0L));
        Assert.assertTrue(d.accept(10, 2, 10L));
        Assert.assertFalse(d.accept(10, 1, 20L));
        Assert.assertTrue(d.accept(10, 1, 5000L));
        Assert.assertFalse(d.accept(10, 2, 5009L));
        Assert.assertTrue(d.accept(10, 2, 5010L));
        // 時鐘倒退不當成畫面重複，也不把舊時間記成更晚。
        Assert.assertTrue(d.accept(10, 2, 4000L));
    }

    @Test
    public void deduperResetAllowsSameNoticeAgainAndZeroWindowAlwaysAccepts() {
        VrNotice.Deduper d = new VrNotice.Deduper(1000L);
        Assert.assertTrue(d.accept(1, 0, 0L));
        Assert.assertFalse(d.accept(1, 0, 999L));
        d.reset();
        Assert.assertTrue(d.accept(1, 0, 999L));

        VrNotice.Deduper unlimited = new VrNotice.Deduper(0L);
        Assert.assertTrue(unlimited.accept(1, 0, 0L));
        Assert.assertTrue(unlimited.accept(1, 0, 0L));
        VrNotice.Deduper negative = new VrNotice.Deduper(-5L);
        Assert.assertTrue(negative.accept(1, 0, 0L));
        Assert.assertTrue(negative.accept(1, 0, 0L));
    }
}
