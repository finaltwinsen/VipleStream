package com.limelight.nvstream.mdns;

import com.limelight.LimeLog;

import java.net.Inet4Address;
import java.net.Inet6Address;
import java.net.InetAddress;
import java.util.ArrayList;
import java.util.Arrays;
import java.util.HashSet;
import java.util.List;

public abstract class MdnsDiscoveryAgent {
    // §REVIEW-1224 S3-4：每一筆都會連過去查一次，而公告是同網段任何裝置都能送的。名稱、位址、連接埠任一不同就是一筆，
    // 所以留得比主機的上限（64 台，DiscoveryLimit）寬：一台主機有好幾張網卡、換過連接埠都裝得下。
    static final int MAX_ENTRIES = 256;

    protected MdnsDiscoveryListener listener;

    protected HashSet<MdnsComputer> computers = new HashSet<>();

    public MdnsDiscoveryAgent(MdnsDiscoveryListener listener) {
        this.listener = listener;
    }

    public abstract void startDiscovery(final int discoveryIntervalMs);

    public abstract void stopDiscovery();

    /**
     * §REVIEW-1224 S3-4：公告裡的位址能不能連。本機、未指定、多播、廣播的不連；169.254.169.254 是雲端的中繼資料服務，
     * 其餘 169.254/16 留給沒有 DHCP 的直連。和桌面版的 isAcceptableMdnsAddress() 同一套規則。
     */
    static boolean isAcceptableAddress(InetAddress addr) {
        if (addr == null || addr.isAnyLocalAddress() || addr.isLoopbackAddress() || addr.isMulticastAddress()) {
            return false;
        }
        byte[] b = addr.getAddress();
        if (b.length == 16) {
            for (int i = 0; i < 12; i++) {
                if (b[i] != (i < 10 ? 0 : (byte) 0xff)) {
                    return true;  // 真的 IPv6
                }
            }
            b = Arrays.copyOfRange(b, 12, 16);  // ::ffff:a.b.c.d：照裡面的 IPv4 判斷
        }
        int v4 = (b[0] & 0xff) << 24 | (b[1] & 0xff) << 16 | (b[2] & 0xff) << 8 | (b[3] & 0xff);
        return b[0] != 0 && b[0] != 127 && (b[0] & 0xf0) != 0xe0 && v4 != 0xffffffff && v4 != 0xa9fea9fe;
    }

    private static <T extends InetAddress> T[] acceptable(T[] addrs) {
        T[] out = Arrays.copyOf(addrs, addrs.length);
        int n = 0;
        for (T addr : addrs) {
            if (isAcceptableAddress(addr)) {
                out[n++] = addr;
            }
        }
        return Arrays.copyOf(out, n);
    }

    // 新的一筆才回 true。滿了就不收
    private boolean addEntry(MdnsComputer computer) {
        // §REVIEW-1104：add 要在 synchronized 裡防止資料競爭；呼叫端在鎖外通知，避免回呼阻塞 I/O 長時間持鎖
        synchronized (computers) {
            if (computers.size() >= MAX_ENTRIES && !computers.contains(computer)) {
                LimeLog.warning("mDNS: ignoring a new entry, already " + computers.size());
                return false;
            }
            return computers.add(computer);
        }
    }

    protected void reportNewComputer(String name, int port, Inet4Address[] v4Addrs, Inet6Address[] v6Addrs) {
        v4Addrs = acceptable(v4Addrs);
        v6Addrs = acceptable(v6Addrs);

        LimeLog.info("mDNS: "+name+" has "+v4Addrs.length+" IPv4 addresses");
        LimeLog.info("mDNS: "+name+" has "+v6Addrs.length+" IPv6 addresses");

        Inet6Address v6GlobalAddr = getBestIpv6Address(v6Addrs);

        // Add a computer object for each IPv4 address reported by the PC
        for (Inet4Address v4Addr : v4Addrs) {
            {

                MdnsComputer computer = new MdnsComputer(name, v4Addr, v6GlobalAddr, port);
                if (addEntry(computer)) {
                    // This was a new entry
                    listener.notifyComputerAdded(computer);
                }
            }
        }

        // If there were no IPv4 addresses, use IPv6 for registration
        if (v4Addrs.length == 0) {
            Inet6Address v6LocalAddr = getLocalAddress(v6Addrs);

            if (v6LocalAddr != null || v6GlobalAddr != null) {
                MdnsComputer computer = new MdnsComputer(name, v6LocalAddr, v6GlobalAddr, port);
                if (addEntry(computer)) {
                    // This was a new entry
                    listener.notifyComputerAdded(computer);
                }
            }
        }
    }

    public List<MdnsComputer> getComputerSet() {
        synchronized (computers) {
            return new ArrayList<>(computers);
        }
    }

    // §REVIEW-1104：優先挑選無需 scope id 即可連線的 ULA，並跳過無 scope id 的 link-local 避免連線失敗
    protected static Inet6Address getLocalAddress(Inet6Address[] addresses) {
        for (Inet6Address addr : addresses) {
            // 優先尋找 ULA (fc00::/7)
            if ((addr.getAddress()[0] & 0xfe) == 0xfc) {
                return addr;
            }
        }
        // 次選 site-local 或具備有效 scope id 的 link-local
        for (Inet6Address addr : addresses) {
            if (addr.isSiteLocalAddress() || (addr.isLinkLocalAddress() && addr.getScopeId() != 0)) {
                return addr;
            }
        }

        return null;
    }

    protected static Inet6Address getLinkLocalAddress(Inet6Address[] addresses) {
        for (Inet6Address addr : addresses) {
            if (addr.isLinkLocalAddress()) {
                LimeLog.info("Found link-local address: "+addr.getHostAddress());
                return addr;
            }
        }

        return null;
    }

    protected static Inet6Address getBestIpv6Address(Inet6Address[] addresses) {
        // First try to find a link local address, so we can match the interface identifier
        // with a global address (this will work for SLAAC but not DHCPv6).
        Inet6Address linkLocalAddr = getLinkLocalAddress(addresses);

        // We will try once to match a SLAAC interface suffix, then
        // pick the first matching address
        for (int tries = 0; tries < 2; tries++) {
            // We assume the addresses are already sorted in descending order
            // of preference from Bonjour.
            for (Inet6Address addr : addresses) {
                if (addr.isLinkLocalAddress() || addr.isSiteLocalAddress() || addr.isLoopbackAddress()) {
                    // Link-local, site-local, and loopback aren't global
                    LimeLog.info("Ignoring non-global address: "+addr.getHostAddress());
                    continue;
                }

                byte[] addrBytes = addr.getAddress();

                // 2002::/16
                if (addrBytes[0] == 0x20 && addrBytes[1] == 0x02) {
                    // 6to4 has horrible performance
                    LimeLog.info("Ignoring 6to4 address: "+addr.getHostAddress());
                    continue;
                }
                // 2001::/32
                else if (addrBytes[0] == 0x20 && addrBytes[1] == 0x01 && addrBytes[2] == 0x00 && addrBytes[3] == 0x00) {
                    // Teredo also has horrible performance
                    LimeLog.info("Ignoring Teredo address: "+addr.getHostAddress());
                    continue;
                }
                // fc00::/7
                else if ((addrBytes[0] & 0xfe) == 0xfc) {
                    // ULAs aren't global
                    LimeLog.info("Ignoring ULA: "+addr.getHostAddress());
                    continue;
                }

                // Compare the final 64-bit interface identifier and skip the address
                // if it doesn't match our link-local address.
                if (linkLocalAddr != null && tries == 0) {
                    boolean matched = true;

                    for (int i = 8; i < 16; i++) {
                        if (linkLocalAddr.getAddress()[i] != addr.getAddress()[i]) {
                            matched = false;
                            break;
                        }
                    }

                    if (!matched) {
                        LimeLog.info("Ignoring non-matching global address: "+addr.getHostAddress());
                        continue;
                    }
                }

                return addr;
            }
        }

        return null;
    }
}
