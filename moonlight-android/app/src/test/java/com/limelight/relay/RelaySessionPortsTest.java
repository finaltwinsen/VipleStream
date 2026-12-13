// §REVIEW-1214 RELAY-PORTS：經中繼時從 sessionUrl0 推 host 埠。純 Java，不需要 Android。
// 測試向量照抄 moonlight-qt/tests/relay_stream_plan/test_relay_stream_plan.cpp。
package com.limelight.relay;

import org.junit.Assert;
import org.junit.Test;

public class RelaySessionPortsTest {
    @Test
    public void parsesPort() {
        Assert.assertEquals(48010, RelaySessionPorts.parseSessionUrlPort("rtspenc://host.example:48010"));
        Assert.assertEquals(42010, RelaySessionPorts.parseSessionUrlPort("rtsp://host.example:42010/"));
        Assert.assertEquals(51010, RelaySessionPorts.parseSessionUrlPort("rtspenc://[v6-literal]:51010"));
        Assert.assertEquals(51010, RelaySessionPorts.parseSessionUrlPort("rtspenc://[v6-literal%25eth0]:51010?x=1"));
        Assert.assertEquals(48010, RelaySessionPorts.parseSessionUrlPort("rtspenc://host.example:48010#f"));
    }

    @Test
    public void noUsablePort() {
        Assert.assertEquals(0, RelaySessionPorts.parseSessionUrlPort(null));
        Assert.assertEquals(0, RelaySessionPorts.parseSessionUrlPort(""));
        Assert.assertEquals(0, RelaySessionPorts.parseSessionUrlPort("rtspenc://host.example"));
        Assert.assertEquals(0, RelaySessionPorts.parseSessionUrlPort("rtspenc://host.example:"));
        Assert.assertEquals(0, RelaySessionPorts.parseSessionUrlPort("rtspenc://[v6-literal]"));
        Assert.assertEquals(0, RelaySessionPorts.parseSessionUrlPort("rtspenc://aa::bb:48010"));
        Assert.assertEquals(0, RelaySessionPorts.parseSessionUrlPort("rtspenc://host.example:48a10"));
        Assert.assertEquals(0, RelaySessionPorts.parseSessionUrlPort("rtspenc://host.example:70000"));
        Assert.assertEquals(0, RelaySessionPorts.parseSessionUrlPort("rtspenc://host.example:123456"));
        Assert.assertEquals(0, RelaySessionPorts.parseSessionUrlPort("rtspenc://host.example:0"));
    }

    @Test
    public void derivesPortSet() {
        RelaySessionPorts p = RelaySessionPorts.fromSessionUrl("rtspenc://host.example:48010");
        Assert.assertTrue(p.fromHost);
        Assert.assertEquals(48010, p.rtsp);
        Assert.assertEquals(47998, p.video);
        Assert.assertEquals(47999, p.control);
        Assert.assertEquals(48000, p.audio);

        p = RelaySessionPorts.fromSessionUrl("rtspenc://host.example:42010");
        Assert.assertTrue(p.fromHost);
        Assert.assertEquals(42010, p.rtsp);
        Assert.assertEquals(41998, p.video);
        Assert.assertEquals(41999, p.control);
        Assert.assertEquals(42000, p.audio);

        p = RelaySessionPorts.fromSessionUrl("");
        Assert.assertFalse(p.fromHost);
        Assert.assertEquals(48010, p.rtsp);
        Assert.assertEquals(47998, p.video);

        p = RelaySessionPorts.fromRtspPort(5);
        Assert.assertFalse(p.fromHost);
        Assert.assertEquals(48010, p.rtsp);

        p = RelaySessionPorts.fromRtspPort(13);
        Assert.assertTrue(p.fromHost);
        Assert.assertEquals(1, p.video);
        Assert.assertEquals(3, p.audio);

        p = RelaySessionPorts.fromRtspPort(65535);
        Assert.assertTrue(p.fromHost);
        Assert.assertEquals(65535, p.rtsp);
        Assert.assertEquals(65525, p.audio);
    }
}
