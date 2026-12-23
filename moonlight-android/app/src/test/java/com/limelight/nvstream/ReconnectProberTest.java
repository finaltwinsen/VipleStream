package com.limelight.nvstream;

import static org.junit.Assert.assertEquals;
import static org.junit.Assert.assertNotNull;
import static org.junit.Assert.assertNull;
import static org.junit.Assert.assertTrue;

import org.junit.Test;

import java.io.IOException;
import java.util.Arrays;
import java.util.Collections;
import java.util.concurrent.CountDownLatch;
import java.util.concurrent.atomic.AtomicInteger;

// §REVIEW-1223 R8 L3、R7 M2：換了網路、位址跟著變時也要接得回去
public class ReconnectProberTest {
    private static ReconnectProber.Reply same(int httpsPort) {
        return new ReconnectProber.Reply(AutoReconnect.Probe.SAME_APP, httpsPort);
    }

    @Test(timeout = 5000)
    public void hostFoundAtAnotherAddressWhileTheOldOneHangs() throws Exception {
        CountDownLatch never = new CountDownLatch(1);
        ReconnectProber<String> prober = new ReconnectProber<>(Arrays.asList("old", "new"), address -> {
            if (address.equals("old")) {
                never.await();
            }
            return same(1234);
        }, 0);
        ReconnectProber.Found<String> found = prober.poll(2000);
        prober.close();
        assertNotNull(found);
        assertEquals("new", found.target);
        assertEquals(1234, found.reply.httpsPort);
    }

    @Test(timeout = 5000)
    public void earlierAddressWinsWhenBothAnswer() throws Exception {
        ReconnectProber<String> prober = new ReconnectProber<>(Arrays.asList("lan", "wan"), address -> {
            if (address.equals("lan")) {
                Thread.sleep(50);
            }
            return same(1);
        }, 0);
        ReconnectProber.Found<String> found = prober.poll(2000);
        prober.close();
        assertEquals("lan", found.target);
    }

    @Test(timeout = 5000)
    public void onlyTheFirstAddressIsAskedDuringTheHeadStart() throws Exception {
        AtomicInteger others = new AtomicInteger();
        AtomicInteger lan = new AtomicInteger();
        ReconnectProber<String> prober = new ReconnectProber<>(Arrays.asList("lan", "wan"), address -> {
            if (address.equals("lan")) {
                lan.incrementAndGet();
                throw new IOException("no route");
            }
            others.incrementAndGet();
            return same(1);
        }, 400);
        assertNull(prober.poll(150));
        assertNull(prober.poll(150));
        assertEquals(0, others.get());
        assertEquals(2, lan.get());
        assertNull(prober.poll(150));
        ReconnectProber.Found<String> found = prober.poll(2000);  // 讓先的時間過了，其他位址才接手
        prober.close();
        assertEquals("wan", found.target);
    }

    @Test(timeout = 5000)
    public void noAnswerWaitsTheWholeIntervalThenAsksAgain() throws Exception {
        AtomicInteger asked = new AtomicInteger();
        ReconnectProber<String> prober = new ReconnectProber<>(Collections.singletonList("a"), address -> {
            if (asked.incrementAndGet() < 3) {
                throw new IOException("no route");
            }
            return same(1);
        }, 0);
        long start = System.nanoTime();
        assertNull(prober.poll(100));
        assertNull(prober.poll(100));
        assertTrue((System.nanoTime() - start) / 1000000L >= 190);
        assertNotNull(prober.poll(1000));
        prober.close();
        assertEquals(3, asked.get());
    }

    @Test(timeout = 5000)
    public void hangingAddressIsNotAskedTwice() throws Exception {
        AtomicInteger asked = new AtomicInteger();
        CountDownLatch never = new CountDownLatch(1);
        ReconnectProber<String> prober = new ReconnectProber<>(Collections.singletonList("a"), address -> {
            asked.incrementAndGet();
            never.await();
            return null;
        }, 0);
        assertNull(prober.poll(50));
        assertNull(prober.poll(50));
        assertNull(prober.poll(50));
        prober.close();
        assertEquals(1, asked.get());
    }

    @Test(timeout = 5000)
    public void appGoneIsReported() throws Exception {
        ReconnectProber<String> prober = new ReconnectProber<>(Arrays.asList("a", "b"), address -> {
            if (address.equals("a")) {
                return null;
            }
            return new ReconnectProber.Reply(AutoReconnect.Probe.OTHER, 0);
        }, 0);
        ReconnectProber.Found<String> found = prober.poll(1000);
        prober.close();
        assertEquals(AutoReconnect.Probe.OTHER, found.reply.probe);
        assertEquals("b", found.target);
    }
}
