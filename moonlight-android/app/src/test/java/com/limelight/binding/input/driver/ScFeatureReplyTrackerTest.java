package com.limelight.binding.input.driver;

import org.junit.Assert;
import org.junit.Test;

/** §SC-HID-NOREPLY：與 moonlight-qt/tests/sc_feature_policy 同一組情境。 */
public class ScFeatureReplyTrackerTest {
    private static final int FULL = 100;

    @Test
    public void directLinkLearnsAckOnlyTypeAndReprobes() {
        ScFeatureReplyTracker t = new ScFeatureReplyTracker();
        Assert.assertEquals(FULL, t.budgetMs(0x87, FULL, 0));
        Assert.assertFalse(t.onNoReply(0x87, true, true, 100));
        Assert.assertEquals(FULL, t.budgetMs(0x87, FULL, 100));
        Assert.assertTrue(t.onNoReply(0x87, true, true, 200));
        Assert.assertEquals(ScFeatureReplyTracker.SHORT_MIN_MS, t.budgetMs(0x87, FULL, 201));
        Assert.assertEquals(FULL, t.budgetMs(0x83, FULL, 201));
        Assert.assertEquals(FULL, t.budgetMs(0x87, FULL, 200 + ScFeatureReplyTracker.REPROBE_MS));
        t.onReply(0x87, 14);
        Assert.assertEquals(FULL, t.budgetMs(0x87, FULL, 300));
    }

    @Test
    public void answeredTypeKeepsFullBudget() {
        ScFeatureReplyTracker t = new ScFeatureReplyTracker();
        t.onReply(0x87, 14);
        t.onNoReply(0x87, true, true, 10);
        t.onNoReply(0x87, true, true, 20);
        Assert.assertEquals(FULL, t.budgetMs(0x87, FULL, 30));
        Assert.assertTrue(t.answered(0x87));
        Assert.assertFalse(t.noReplyExpected(0x87));
        Assert.assertEquals(28, t.shortBudgetMs());
    }

    @Test
    public void asleepControllerIsNotLearned() {
        ScFeatureReplyTracker t = new ScFeatureReplyTracker();
        for (int i = 0; i < 10; i++) {
            Assert.assertFalse(t.onNoReply(0x83, true, false, i));
        }
        Assert.assertEquals(FULL, t.budgetMs(0x83, FULL, 20));
    }
}
