// 輪詢時問中繼的規則（RelayPollState）的單元測試。純 Java，不需要 Android。
package com.limelight.relay;

import static org.junit.Assert.assertFalse;
import static org.junit.Assert.assertNotEquals;
import static org.junit.Assert.assertNotNull;
import static org.junit.Assert.assertNull;
import static org.junit.Assert.assertSame;
import static org.junit.Assert.assertTrue;

import org.junit.Test;

public class RelayPollStateTest {
    private static final String KEY = RelayPollState.key(0, "wss://relay.example", "a");

    private final RelayPollState state = new RelayPollState();

    private static RelayClient.LookupResult result(boolean success, String stunIp) {
        RelayClient.LookupResult r = new RelayClient.LookupResult();
        r.success = success;
        r.stunIp = stunIp;
        return r;
    }

    @Test
    public void asksInTheFirstFailedRound() {
        assertTrue(RelayPollState.shouldAsk(false, 0));
    }

    @Test
    public void aDirectHostNeedsASecondMiss() {
        assertFalse(RelayPollState.shouldAsk(true, 0));
        assertTrue(RelayPollState.shouldAsk(true, 1));
    }

    @Test
    public void nothingIsKnownAtFirst() {
        assertNull(state.cachedLookup(KEY, 0, true));
        assertFalse(state.proxiedRecently(KEY, 0));
    }

    @Test
    public void aFoundHostIsRememberedFor30Seconds() {
        RelayClient.LookupResult found = result(true, "192.0.2.1");
        state.lookedUp(KEY, found, 1000);
        assertSame(found, state.cachedLookup(KEY, 30999, true));
        assertSame(found, state.cachedLookup(KEY, 30999, false));
        assertNull(state.cachedLookup(KEY, 31000, true));
    }

    @Test
    public void aMissIsRememberedFor15Seconds() {
        RelayClient.LookupResult missing = result(false, null);
        state.lookedUp(KEY, missing, 1000);
        assertSame(missing, state.cachedLookup(KEY, 15999, true));
        assertNull(state.cachedLookup(KEY, 15999, false));
        assertNull(state.cachedLookup(KEY, 16000, true));
    }

    @Test
    public void anyChangeOfRelayTokenOrNetworkStartsOver() {
        state.lookedUp(KEY, result(true, "192.0.2.1"), 0);
        state.proxied(0);
        String[] others = {
                RelayPollState.key(1, "wss://relay.example", "a"),
                RelayPollState.key(0, "wss://other.example", "a"),
                RelayPollState.key(0, "wss://relay.example", "b"),
        };
        for (String other : others) {
            assertNotEquals(KEY, other);
            assertNull(state.cachedLookup(other, 1, true));
            assertFalse(state.proxiedRecently(other, 1));
        }
    }

    @Test
    public void anAnswerFromBeforeANetworkChangeIsNotUsed() {
        // 查詢開始時的 key；查詢途中換了網路，下一輪的 key 不同
        state.lookedUp(KEY, result(false, null), 0);
        assertNull(state.cachedLookup(RelayPollState.key(1, "wss://relay.example", "a"), 1, true));
    }

    @Test
    public void hostStateIsAskedEvery12Seconds() {
        state.lookedUp(KEY, result(true, "192.0.2.1"), 0);
        assertFalse(state.proxiedRecently(KEY, 0));
        state.proxied(1000);
        assertTrue(state.proxiedRecently(KEY, 12999));
        assertFalse(state.proxiedRecently(KEY, 13000));
        assertNotNull(state.cachedLookup(KEY, 13000, true));
    }

    @Test
    public void aNewLookupIsAlwaysCheckedWithTheHost() {
        state.lookedUp(KEY, result(true, "192.0.2.1"), 0);
        state.proxied(29000);
        state.lookedUp(KEY, result(true, "192.0.2.1"), 30000);
        assertFalse(state.proxiedRecently(KEY, 30001));
    }

    @Test
    public void aFailedProxyCountsAsNotFoundForAWhile() {
        state.lookedUp(KEY, result(true, "192.0.2.1"), 0);
        state.proxied(0);
        state.proxyFailed(KEY, 1000);
        assertFalse(state.proxiedRecently(KEY, 1001));
        assertFalse(state.cachedLookup(KEY, 15999, true).success);
        assertNull(state.cachedLookup(KEY, 15999, false));  // 判離線之前照樣重問
        assertNull(state.cachedLookup(KEY, 16000, true));
    }

    @Test
    public void clearForgetsEverything() {
        state.lookedUp(KEY, result(true, "192.0.2.1"), 0);
        state.proxied(0);
        state.clear();
        assertNull(state.cachedLookup(KEY, 1, true));
        assertFalse(state.proxiedRecently(KEY, 1));
    }
}
