package com.limelight.nvstream.mdns;

import static org.junit.Assert.assertEquals;
import static org.junit.Assert.assertFalse;
import static org.junit.Assert.assertTrue;

import org.junit.Test;

import java.net.Inet4Address;
import java.net.Inet6Address;
import java.net.InetAddress;
import java.util.ArrayList;
import java.util.List;

/** §REVIEW-1224 S3-4：公告裡的位址過濾與筆數上限。 */
public class MdnsDiscoveryAgentTest {
    private final List<MdnsComputer> added = new ArrayList<>();

    private final MdnsDiscoveryAgent agent = new MdnsDiscoveryAgent(new MdnsDiscoveryListener() {
        @Override
        public void notifyComputerAdded(MdnsComputer computer) {
            added.add(computer);
        }

        @Override
        public void notifyDiscoveryFailure(Exception e) {
        }
    }) {
        @Override
        public void startDiscovery(int discoveryIntervalMs) {
        }

        @Override
        public void stopDiscovery() {
        }
    };

    private static boolean ok(String addr) throws Exception {
        return MdnsDiscoveryAgent.isAcceptableAddress(InetAddress.getByName(addr));
    }

    private static boolean okMapped(int a, int b, int c, int d) throws Exception {
        byte[] raw = {0, 0, 0, 0, 0, 0, 0, 0, 0, 0, -1, -1, (byte) a, (byte) b, (byte) c, (byte) d};
        // getByAddress(byte[]) 會自動變成 IPv4；帶介面編號的這一個不會
        return MdnsDiscoveryAgent.isAcceptableAddress(Inet6Address.getByAddress(null, raw, 0));
    }

    private void announce(String name, int port, String v4, String v6) throws Exception {
        agent.reportNewComputer(name, port,
                v4 == null ? new Inet4Address[0] : new Inet4Address[] {(Inet4Address) InetAddress.getByName(v4)},
                v6 == null ? new Inet6Address[0] : new Inet6Address[] {(Inet6Address) InetAddress.getByName(v6)});
    }

    @Test
    public void ordinaryAddressesAreAccepted() throws Exception {
        for (String a : new String[] {"192.168.1.20", "10.0.0.5", "172.16.3.4", "100.64.0.9", "169.254.10.20", "203.0.113.7",
                "fe80::1", "fd00::5", "2001:db8::1"}) {
            assertTrue(a, ok(a));
        }
        assertTrue(okMapped(192, 168, 1, 20));
    }

    @Test
    public void localAndSpecialAddressesAreRejected() throws Exception {
        for (String a : new String[] {"127.0.0.1", "127.8.8.8", "0.0.0.0", "0.1.2.3", "224.0.0.251", "239.1.1.1",
                "255.255.255.255", "169.254.169.254", "::1", "::", "ff02::fb"}) {
            assertFalse(a, ok(a));
        }
        assertFalse(okMapped(127, 0, 0, 1));
        assertFalse(okMapped(169, 254, 169, 254));
        assertFalse(MdnsDiscoveryAgent.isAcceptableAddress(null));
    }

    @Test
    public void rejectedAddressesAreNotReported() throws Exception {
        announce("a", 47989, "127.0.0.1", "::1");
        assertEquals(0, added.size());
        announce("a", 47989, "192.168.1.20", "::1");
        assertEquals(1, added.size());
        assertEquals("192.168.1.20", added.get(0).getLocalAddress().getHostAddress());
        announce("a", 47989, "192.168.1.20", null);  // 同一筆不重複通知
        assertEquals(1, added.size());
        announce("b", 47989, "0.0.0.0", "fd00::5");  // IPv4 不能用時退回 IPv6
        assertEquals(2, added.size());
    }

    @Test
    public void numberOfEntriesIsLimited() throws Exception {
        for (int port = 1000; port < 2000; port++) {
            announce("a", port, "192.168.1.20", null);
        }
        assertEquals(MdnsDiscoveryAgent.MAX_ENTRIES, added.size());
        assertEquals(MdnsDiscoveryAgent.MAX_ENTRIES, agent.getComputerSet().size());
        announce("a", 1000, "192.168.1.20", null);  // 收過的不受影響，也不重複通知
        assertEquals(MdnsDiscoveryAgent.MAX_ENTRIES, added.size());
    }
}
