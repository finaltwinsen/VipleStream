// §REVIEW-1213 M7：relay 位址解析與明文政策。純 Java，不需要 Android。
package com.limelight.relay;

import org.junit.Assert;
import org.junit.Test;

public class RelayUrlTest {
    @Test
    public void parsesSchemeHostAndPort() throws Exception {
        RelayUrl u = RelayUrl.parse("wss://relay.example.com:8443");
        Assert.assertTrue(u.useTls);
        Assert.assertEquals("relay.example.com", u.host);
        Assert.assertEquals(8443, u.port);

        u = RelayUrl.parse("wss://relay.example.com");
        Assert.assertEquals(443, u.port);

        u = RelayUrl.parse("ws://10.0.0.5");
        Assert.assertFalse(u.useTls);
        Assert.assertEquals(9999, u.port);

        u = RelayUrl.parse("10.0.0.5:7000");
        Assert.assertFalse(u.useTls);
        Assert.assertEquals("10.0.0.5", u.host);
        Assert.assertEquals(7000, u.port);
    }

    @Test
    public void trailingSlashAndPathAreNotPartOfHost() {
        RelayUrl u = RelayUrl.parse("wss://relay.example.com/");
        Assert.assertEquals("relay.example.com", u.host);
        Assert.assertEquals(443, u.port);
        u = RelayUrl.parse("wss://relay.example.com:9443/ws?x=1");
        Assert.assertEquals("relay.example.com", u.host);
        Assert.assertEquals(9443, u.port);
    }

    @Test
    public void ipv6Literals() {
        RelayUrl u = RelayUrl.parse("ws://[fd00::1]:9999");
        Assert.assertEquals("fd00::1", u.host);
        Assert.assertEquals(9999, u.port);
        u = RelayUrl.parse("wss://[2001:db8::1]");
        Assert.assertEquals("2001:db8::1", u.host);
        Assert.assertEquals(443, u.port);
    }

    @Test
    public void rejectsGarbage() {
        Assert.assertNull(RelayUrl.parse(null));
        Assert.assertNull(RelayUrl.parse(""));
        Assert.assertNull(RelayUrl.parse("wss://"));
        Assert.assertNull(RelayUrl.parse("wss:///path"));
        Assert.assertNull(RelayUrl.parse("ws://host:70000"));
        Assert.assertNull(RelayUrl.parse("ws://[fd00::1"));
    }

    @Test
    public void plaintextOnlyForLocalLiterals() {
        Assert.assertTrue(RelayUrl.parse("ws://127.0.0.1:9999").plaintextAllowed());
        Assert.assertTrue(RelayUrl.parse("ws://localhost").plaintextAllowed());
        Assert.assertTrue(RelayUrl.parse("ws://192.168.1.10").plaintextAllowed());
        Assert.assertTrue(RelayUrl.parse("ws://10.1.2.3").plaintextAllowed());
        Assert.assertTrue(RelayUrl.parse("ws://172.20.0.1").plaintextAllowed());
        Assert.assertTrue(RelayUrl.parse("ws://100.100.1.1").plaintextAllowed());  // CGNAT／Tailscale
        Assert.assertTrue(RelayUrl.parse("ws://169.254.3.4").plaintextAllowed());
        Assert.assertTrue(RelayUrl.parse("ws://[fd12::1]").plaintextAllowed());
        Assert.assertTrue(RelayUrl.parse("ws://[fe80::1]").plaintextAllowed());
        Assert.assertTrue(RelayUrl.parse("ws://[::1]").plaintextAllowed());

        Assert.assertFalse(RelayUrl.parse("ws://8.8.8.8").plaintextAllowed());
        Assert.assertFalse(RelayUrl.parse("8.8.8.8:9999").plaintextAllowed());
        Assert.assertFalse(RelayUrl.parse("ws://100.128.0.1").plaintextAllowed()); // CGNAT 範圍外
        Assert.assertFalse(RelayUrl.parse("ws://100.63.255.255").plaintextAllowed());
        Assert.assertFalse(RelayUrl.parse("ws://172.32.0.1").plaintextAllowed());
        Assert.assertFalse(RelayUrl.parse("ws://[2001:db8::1]").plaintextAllowed());
        // 不做 DNS：主機名稱（localhost 除外）一律不給明文，跟 Qt 端一致
        Assert.assertFalse(RelayUrl.parse("ws://relay.lan").plaintextAllowed());
        Assert.assertFalse(RelayUrl.parse("ws://10.0.0.1.example.com").plaintextAllowed());
        // §REVIEW-1215 R092：前導零一律拒收（有的解析器當八進位），單獨一個 0 照常
        Assert.assertFalse(RelayUrl.plainWsAllowed("010.0.0.1"));
        Assert.assertFalse(RelayUrl.plainWsAllowed("172.016.0.1"));
        Assert.assertTrue(RelayUrl.plainWsAllowed("10.0.0.1"));

        // wss 一律允許
        Assert.assertTrue(RelayUrl.parse("wss://relay.example.com").plaintextAllowed());
    }
}
