package com.limelight.computers;

import static org.junit.Assert.assertEquals;
import static org.junit.Assert.assertFalse;
import static org.junit.Assert.assertTrue;

import org.junit.Test;

import java.util.HashSet;
import java.util.Set;

/** §REVIEW-1224 S3-4：自動探索的台數上限。list 是清單，流程照 ComputerManagerService.addComputerBlocking()。 */
public class DiscoveryLimitTest {
    private final DiscoveryLimit limit = new DiscoveryLimit();
    private final Set<String> list = new HashSet<>();

    private boolean discover(String uuid) {
        if (!limit.reserve(uuid, list.contains(uuid), list.size())) {
            return false;
        }
        list.add(uuid);
        limit.release(uuid);
        return true;
    }

    @Test
    public void stopsAt64() {
        for (int i = 0; i < 200; i++) {
            assertEquals(i < 64, discover("pc" + i));
        }
        assertEquals(64, list.size());
    }

    @Test
    public void knownPcIsAlwaysUpdated() {
        for (int i = 0; i < 64; i++) {
            discover("pc" + i);
        }
        assertTrue(discover("pc5"));
        assertFalse(discover("new"));
        assertEquals(64, list.size());
    }

    @Test
    public void manualAddIsNotLimitedAndRemovalFreesASlot() {
        for (int i = 0; i < 64; i++) {
            discover("pc" + i);
        }
        list.add("manual");  // 手動加入不問上限
        assertFalse(discover("new"));
        list.remove("pc1");
        list.remove("pc2");
        assertTrue(discover("new"));
    }

    @Test
    public void concurrentQueriesShareTheLimit() {
        for (int i = 0; i < 63; i++) {
            discover("pc" + i);
        }
        assertTrue(limit.reserve("a", false, list.size()));  // 正在查，還沒進清單
        assertFalse(limit.reserve("b", false, list.size()));
        assertTrue(limit.reserve("a", false, list.size()));  // 同一台的另一個位址
        limit.release("a");  // 沒查到
        assertTrue(limit.reserve("b", false, list.size()));
    }
}
