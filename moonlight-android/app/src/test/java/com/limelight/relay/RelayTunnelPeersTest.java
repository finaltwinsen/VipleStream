// 中繼隧道 peer UUID 宣告（RelayTunnelPeers）的單元測試。純 Java，不需要 Android。
package com.limelight.relay;

import org.junit.Assert;
import org.junit.Test;

public class RelayTunnelPeersTest {
    @Test
    public void makesValidUuid() {
        String server = "01234567-89ab-cdef-0123-456789abcdef";
        Assert.assertEquals("tunnel-01234567-abcdef0123000000",
                RelayTunnelPeers.makeTcpUuid(server, "abcdef0123"));
        Assert.assertEquals("tunnel-short-ho-af00000000000000",
                RelayTunnelPeers.makeUuid("tunnel", "short-host-uuid", "af"));
        Assert.assertTrue(RelayTunnelPeers.validId("tunnel-01234567-abcdef"));
        Assert.assertFalse(RelayTunnelPeers.validId("tunnel,0123"));
        Assert.assertFalse(RelayTunnelPeers.validId(""));
        Assert.assertFalse(RelayTunnelPeers.validId(new String(new char[65]).replace('\0', 'a')));
    }

    @Test
    public void buildsDeclarationParam() {
        String peer = "tunnel-01234567-111111";
        Assert.assertEquals("viplerelay_tunnels=" + peer, RelayTunnelPeers.queryParam(peer));
        Assert.assertEquals("/launch?viplerelay_tunnels=" + peer,
                RelayTunnelPeers.appendToPath("/launch", peer));
        Assert.assertEquals("/resume?appid=1&viplerelay_tunnels=" + peer,
                RelayTunnelPeers.appendToPath("/resume?appid=1", peer));
        // 不合法的 peer 不產生宣告、也不留下尾巴
        Assert.assertEquals("", RelayTunnelPeers.queryParam("bad peer"));
        Assert.assertEquals("/launch", RelayTunnelPeers.appendToPath("/launch", "bad peer"));
        Assert.assertEquals("tunnel~1111", RelayTunnelPeers.logId("tunnel-01234567-111111"));
    }
}
