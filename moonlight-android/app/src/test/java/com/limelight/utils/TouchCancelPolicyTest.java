package com.limelight.utils;

import org.junit.Assert;
import org.junit.Test;

public class TouchCancelPolicyTest {
    private static final int FLAG_CANCELED = 0x20;

    @Test
    public void canceledFlagOnlyAppliesOnTiramisuAndNewer() {
        Assert.assertFalse(TouchCancelPolicy.isCanceled(26, FLAG_CANCELED));
        Assert.assertFalse(TouchCancelPolicy.isCanceled(32, FLAG_CANCELED));
        Assert.assertTrue(TouchCancelPolicy.isCanceled(33, FLAG_CANCELED));
        Assert.assertTrue(TouchCancelPolicy.isCanceled(35, FLAG_CANCELED));
    }

    @Test
    public void otherFlagsDoNotLookLikeCancel() {
        Assert.assertFalse(TouchCancelPolicy.isCanceled(26, 0));
        Assert.assertFalse(TouchCancelPolicy.isCanceled(33, 0));
        Assert.assertFalse(TouchCancelPolicy.isCanceled(33, 0x1));
        Assert.assertFalse(TouchCancelPolicy.isCanceled(33, 0x80000000));
    }
}
