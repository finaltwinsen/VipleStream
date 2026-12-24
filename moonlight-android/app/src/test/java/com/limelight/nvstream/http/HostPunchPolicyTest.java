package com.limelight.nvstream.http;

import static org.junit.Assert.assertEquals;
import static org.junit.Assert.assertFalse;
import static org.junit.Assert.assertTrue;

import org.junit.Test;

// §TS-PUNCH：要不要叫、下一次多久後叫、什麼時候停（純 Java 規則）
public class HostPunchPolicyTest {
    @Test
    public void tailscaleAddressRanges() {
        assertTrue(HostPunchPolicy.isTailscaleAddress("100.64.0.1"));
        assertTrue(HostPunchPolicy.isTailscaleAddress("100.127.255.254"));
        assertFalse(HostPunchPolicy.isTailscaleAddress("100.63.255.255"));
        assertFalse(HostPunchPolicy.isTailscaleAddress("100.128.0.1"));
        assertFalse(HostPunchPolicy.isTailscaleAddress("203.0.113.10"));
        assertFalse(HostPunchPolicy.isTailscaleAddress(null));
        assertFalse(HostPunchPolicy.isTailscaleAddress(""));

        assertTrue(HostPunchPolicy.isTailscaleAddress("fd7a:115c:a1e0::1"));
        assertTrue(HostPunchPolicy.isTailscaleAddress("fd7a:115c:a1e0:abcd::ffff"));
        assertFalse(HostPunchPolicy.isTailscaleAddress("fd7a:115c:a1e1::1"));
        assertFalse(HostPunchPolicy.isTailscaleAddress("fd7a:115c:a1df::1"));
    }

    @Test
    public void onlyTailscaleAddressStarts() {
        HostPunchPolicy policy = new HostPunchPolicy();
        assertFalse(policy.start("203.0.113.10", 1000));
        assertTrue(policy.isDone());
        assertFalse(policy.shouldCall(1000));
        assertEquals(-1, policy.nextDelayMs(1000));
    }

    @Test
    public void tailscaleCallsImmediatelyThenEveryThreeSeconds() {
        HostPunchPolicy policy = new HostPunchPolicy();
        assertTrue(policy.start("100.64.1.2", 1000));
        assertTrue(policy.shouldCall(1000));
        assertEquals(0, policy.nextDelayMs(1000));

        assertTrue(policy.onResponse("started", "relay", 1000));
        assertFalse(policy.shouldCall(3999));
        assertEquals(2500, policy.nextDelayMs(1500));
        assertTrue(policy.shouldCall(4000));
    }

    @Test
    public void unknownFirstResultIsRetriedToLearnThePath() {
        HostPunchPolicy policy = new HostPunchPolicy();
        assertTrue(policy.start("100.64.1.2", 0));
        assertTrue(policy.onResponse("started", "unknown", 100));
        assertFalse(policy.shouldCall(3099));
        assertTrue(policy.shouldCall(3100));
    }

    @Test
    public void directStops() {
        HostPunchPolicy policy = new HostPunchPolicy();
        assertTrue(policy.start("100.64.1.2", 0));
        assertFalse(policy.onResponse("started", "direct", 10));
        assertTrue(policy.isDone());
        assertFalse(policy.shouldCall(10));
        assertEquals(-1, policy.nextDelayMs(10));
    }

    @Test
    public void notTailscaleStopsForIpv6Host() {
        HostPunchPolicy policy = new HostPunchPolicy();
        assertTrue(policy.start("fd7a:115c:a1e0::1", 0));
        assertFalse(policy.onResponse("not-tailscale", "unknown", 10));
        assertTrue(policy.isDone());
        assertFalse(policy.shouldCall(10));
        assertFalse(policy.isUnsupported());
    }

    @Test
    public void watchingAndUnavailableStop() {
        HostPunchPolicy watching = new HostPunchPolicy();
        assertTrue(watching.start("100.64.1.2", 0));
        assertFalse(watching.onResponse("watching", "relay", 10));
        assertTrue(watching.isDone());

        HostPunchPolicy unavailable = new HostPunchPolicy();
        assertTrue(unavailable.start("100.64.1.2", 0));
        assertFalse(unavailable.onResponse("unavailable", "unknown", 10));
        assertTrue(unavailable.isDone());
    }

    @Test
    public void rateLimitedAndBusyStillRetryWhenPathIsRelay() {
        HostPunchPolicy limited = new HostPunchPolicy();
        assertTrue(limited.start("100.64.1.2", 0));
        assertTrue(limited.onResponse("rate-limited", "relay", 10));
        assertTrue(limited.shouldCall(3010));

        HostPunchPolicy busy = new HostPunchPolicy();
        assertTrue(busy.start("100.64.1.2", 0));
        assertTrue(busy.onResponse("busy", "relay", 10));
        assertTrue(busy.shouldCall(3010));
    }

    @Test
    public void notFoundStopsAndMarksUnsupported() {
        HostPunchPolicy policy = new HostPunchPolicy();
        assertTrue(policy.start("100.64.1.2", 0));
        policy.onNotFound(10);
        assertTrue(policy.isDone());
        assertTrue(policy.isUnsupported());
        assertFalse(policy.shouldCall(10));
        assertEquals(-1, policy.nextDelayMs(10));
    }

    @Test
    public void failureDoesNotRetry() {
        HostPunchPolicy policy = new HostPunchPolicy();
        assertTrue(policy.start("100.64.1.2", 0));
        policy.onFailure(10);
        assertTrue(policy.isDone());
        assertFalse(policy.shouldCall(10));
        assertEquals(-1, policy.nextDelayMs(10));
    }

    @Test
    public void sessionEstablishedAndCancelStop() {
        HostPunchPolicy established = new HostPunchPolicy();
        assertTrue(established.start("100.64.1.2", 0));
        established.onSessionEstablished(10);
        assertTrue(established.isDone());
        assertFalse(established.shouldCall(10));

        HostPunchPolicy cancelled = new HostPunchPolicy();
        assertTrue(cancelled.start("100.64.1.2", 0));
        cancelled.cancel();
        assertTrue(cancelled.isDone());
        assertFalse(cancelled.shouldCall(10));
    }

    @Test
    public void windowNeverExceedsThirtySeconds() {
        HostPunchPolicy policy = new HostPunchPolicy();
        long start = 1000;
        assertTrue(policy.start("100.64.1.2", start));
        assertEquals(HostPunchPolicy.MAX_DURATION_MS, policy.remainingMs(start));
        assertTrue(policy.onResponse("started", "relay", start));
        // 真正到截止前才回應：下一次已落在 30 秒之外，直接停。
        assertFalse(policy.onResponse("started", "relay", start + 28000));
        assertTrue(policy.isDone());
        assertFalse(policy.shouldCall(start + 28000));
        assertEquals(-1, policy.nextDelayMs(start + 28000));

        HostPunchPolicy expired = new HostPunchPolicy();
        assertTrue(expired.start("100.64.1.2", start));
        assertFalse(expired.shouldCall(start + HostPunchPolicy.MAX_DURATION_MS));
        assertTrue(expired.isDone());
    }
}
