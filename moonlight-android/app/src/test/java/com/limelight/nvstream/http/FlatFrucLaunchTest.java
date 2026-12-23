package com.limelight.nvstream.http;

import static org.junit.Assert.assertEquals;
import static org.junit.Assert.assertFalse;
import static org.junit.Assert.assertTrue;

import com.limelight.binding.video.FlatMvStore;
import com.limelight.binding.video.FrucSession.Reason;

import org.junit.Test;

public class FlatFrucLaunchTest {
    private static final int CAP = 0x1000;

    @Test
    public void onlyCapableHostsMayTry() {
        assertEquals(Reason.None, FlatFrucLaunch.blocker(true, "2.1.196", CAP));
        assertEquals(Reason.None, FlatFrucLaunch.blocker(true, "2.1.27", 0x1fff));
        assertEquals(Reason.HostUnsupported, FlatFrucLaunch.blocker(true, "2.1.196", 0x0fff));
        // 官方主機沒有版號也沒有能力位元：講不支援，不是太舊
        assertEquals(Reason.HostUnsupported, FlatFrucLaunch.blocker(false, null, 0));
    }

    @Test
    public void oldHostsAreAskedToUpdateEvenWithoutTheCapability() {
        assertEquals(Reason.HostTooOld, FlatFrucLaunch.blocker(true, "2.1.1", CAP));
        assertEquals(Reason.HostTooOld, FlatFrucLaunch.blocker(true, "2.0.379", 0));
        assertEquals(Reason.HostTooOld, FlatFrucLaunch.blocker(true, null, CAP));
    }

    @Test
    public void asksOnlyInPlannedFlatSessions() {
        assertTrue(FlatFrucLaunch.shouldAsk(false, true, CAP));
        assertFalse(FlatFrucLaunch.shouldAsk(true, true, CAP));
        assertFalse(FlatFrucLaunch.shouldAsk(false, false, CAP));
        assertFalse(FlatFrucLaunch.shouldAsk(false, true, 0));
    }

    @Test
    public void queryKeepsTheParametersTheHostKnows() {
        assertEquals("&flatFrucSrv=1&flatFrucSrvCodec=1&flatFrucSrvRatio=2", FlatFrucLaunch.query(true, 1, 2));
        assertEquals("&flatFrucSrv=1&flatFrucSrvCodec=2&flatFrucSrvRatio=3", FlatFrucLaunch.query(true, 2, 3));
        assertEquals("", FlatFrucLaunch.query(false, 1, 2));
    }

    @Test
    public void onlyAPlainOneMeansAccepted() {
        for (final String answer : new String[]{null, "", "0", "true", "2"}) {  // null＝舊主機不回這個元素
            FlatMvStore.reset();
            FlatFrucLaunch.readAnswer(answer, "disabled", 1, CAP);
            assertFalse(FlatMvStore.negotiated);
        }
        FlatFrucLaunch.readAnswer("1", null, 1, CAP);
        assertTrue(FlatMvStore.negotiated);
        FlatMvStore.reset();
        assertFalse(FlatMvStore.negotiated);
    }
}
