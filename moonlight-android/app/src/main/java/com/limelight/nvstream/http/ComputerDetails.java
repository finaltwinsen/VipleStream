package com.limelight.nvstream.http;

import java.security.cert.X509Certificate;
import java.util.ArrayList;
import java.util.List;
import java.util.Objects;


public class ComputerDetails {
    public enum State {
        ONLINE, OFFLINE, UNKNOWN
    }

    public static class DisplayMode {
        public int width;
        public int height;
        public int refreshRate;

        public DisplayMode(int width, int height, int refreshRate) {
            this.width = width;
            this.height = height;
            this.refreshRate = refreshRate;
        }

        @Override
        public String toString() {
            return width + "x" + height + "@" + refreshRate + "Hz";
        }
    }

    public static class AddressTuple {
        public String address;
        public int port;

        public AddressTuple(String address, int port) {
            if (address == null) {
                throw new IllegalArgumentException("Address cannot be null");
            }
            if (port <= 0) {
                throw new IllegalArgumentException("Invalid port");
            }

            // If this was an escaped IPv6 address, remove the brackets
            if (address.startsWith("[") && address.endsWith("]")) {
                address = address.substring(1, address.length() - 1);
            }

            this.address = address;
            this.port = port;
        }

        @Override
        public int hashCode() {
            return Objects.hash(address, port);
        }

        @Override
        public boolean equals(Object obj) {
            if (!(obj instanceof AddressTuple)) {
                return false;
            }

            AddressTuple that = (AddressTuple) obj;
            return address.equals(that.address) && port == that.port;
        }

        public String toString() {
            if (address.contains(":")) {
                // IPv6
                return "[" + address + "]:" + port;
            }
            else {
                // IPv4 and hostnames
                return address + ":" + port;
            }
        }
    }

    // Persistent attributes
    public String uuid;
    public String name;
    public AddressTuple localAddress;
    public AddressTuple remoteAddress;
    public AddressTuple manualAddress;
    public AddressTuple ipv6Address;
    // §LAN-PREF：host 的 <VipleStreamLanAddress>，只留私有 IPv4。沒寫進資料庫時，下一輪輪詢會再拿到。
    public List<AddressTuple> lanAddresses = new ArrayList<>();
    public String macAddress;
    public X509Certificate serverCert;

    // Transient attributes
    public State state;
    public AddressTuple activeAddress;
    // §LAN-PREF：這兩個只活在輪詢中的那份物件。update() 不抄，否則每輪成功都會把探測時間清成 0。
    public long lanProbeAtElapsed;
    public boolean lanPrefActive;
    public int httpsPort;
    public int externalPort;
    public PairingManager.PairState pairState;
    public int runningGameId;
    public String rawAppList;
    public boolean nvidiaServer;
    public String stunAddress;  // VipleStream: STUN public endpoint IP
    public String stunNatType;  // VipleStream: NAT type (punchable/symmetric)
    // §REVIEW-1104（使用者決策 B）：STUN 回報的公網控制埠（打洞目標；NAT 換埠時不等於 HTTP 埠＋10）。0＝不知道
    public int stunPunchPort;

    // VipleStream capability marker (v1.2.93). Non-blocking — `false`
    // simply means the host is vanilla Sunshine / GFE and we get
    // standard Moonlight protocol behaviour. `true` lets the UI surface
    // VipleStream-only affordances (badge, extra settings entry points,
    // etc.).
    public boolean isVipleStreamPeer;
    public String vipleStreamProtocol;
    public String vipleStreamVersion;
    // §VIPLE-SRV-VER：/serverinfo 的 <VipleStreamPlatform>（windows／linux／macos）與 <DisplayModeSwitchable>1。
    // 舊主機沒有這兩個元素時是 null／false；開場 log 用，不存檔。
    public String vipleStreamPlatform;
    public boolean displayModeSwitchable;

    // VipleStream §M.parity Wire-W1/W2 (2026-05-20). Surface host
    // codec capability bit field (SCM_*) + advertised primary display
    // modes from /serverinfo so streamConfig negotiation can AND with
    // server caps and the UI can hint host native resolution.  Both
    // optional — vanilla Moonlight servers omit these elements and
    // we degrade to current default behaviour (0 / empty list).
    public int serverCodecModeSupport;
    public List<DisplayMode> supportedDisplayModes = new ArrayList<>();

    // §QUEST-VR：/serverinfo 的 <VipleStreamVR> bitmask 與 <VipleStreamVRProto>。沒有元素是 0。
    public int vipleStreamVr;
    public int vipleStreamVrProto;

    // §VR-LAUNCH：這一輪只有 relay 連得到（直接輪詢全失敗、改走 relay HTTP 代理）。
    // VR 串流需要直連，決策用它擋下「只能經 relay」的主機。
    public boolean onlineViaRelay;

    // activeAddress 還沒有真的連通過，是只能走中繼時先拿存過的位址頂著的。直接連到一次就清掉；不存檔、update() 不抄
    public boolean activeAddressGuessed;

    // §REVIEW-1223 U1：連不上（OFFLINE），而且有位址用別的憑證回應（主機重裝過，或位址被別台電腦拿走）。只給介面說明原因用、不存檔
    public boolean certMismatch;

    // 這一份是明文 HTTP 的 /serverinfo 解出來的，沒有驗證過身分。只給剛拿到結果的那一段程式判斷用，update() 不抄
    public boolean unverified;

    public ComputerDetails() {
        // Use defaults
        state = State.UNKNOWN;
    }

    public ComputerDetails(ComputerDetails details) {
        // Copy details from the other computer
        update(details);
    }

    /**
     * §REVIEW-1223 U1：配對過的主機回「沒有配對」時，明文只拿來確認這件事（桌面 tryPollComputer 同一條規則）：
     * 位址、MAC、名稱、STUN 這些會存檔、之後拿去連線的欄位都沿用原本的值。
     * 明文說的不是「沒有配對」就回 null，當成這個位址沒有回應。
     */
    public static ComputerDetails unpairedStateOnly(ComputerDetails known, ComputerDetails answer) {
        if (answer.pairState != PairingManager.PairState.NOT_PAIRED) {
            return null;
        }
        ComputerDetails out = new ComputerDetails(known);
        out.state = State.ONLINE;
        out.pairState = PairingManager.PairState.NOT_PAIRED;
        out.onlineViaRelay = false;
        out.certMismatch = false;
        out.runningGameId = answer.runningGameId;  // 配對畫面用它提示「遊戲執行中不能配對」
        if (out.httpsPort == 0) {
            out.httpsPort = answer.httpsPort;
        }
        out.adoptServerVersion(answer);
        return out;
    }

    /**
     * 採用這一輪回應裡的主機版號。給沒有經過配對憑證驗證的回應用（relay 轉來的、配對紀錄被清掉的主機）：版號只拿來顯示，不存檔、
     * 也不影響連線。不更新的話，主機更新之後會一直被標成比這個 app 舊（§HOST-OUTDATED）。
     */
    public void adoptServerVersion(ComputerDetails answer) {
        if (!answer.isVipleStreamPeer) {
            return;
        }
        this.vipleStreamVersion = answer.vipleStreamVersion;  // 先寫版號，理由同 update()
        this.vipleStreamPlatform = answer.vipleStreamPlatform;
        this.displayModeSwitchable = answer.displayModeSwitchable;
        this.vipleStreamProtocol = answer.vipleStreamProtocol;
        this.isVipleStreamPeer = true;
    }

    public int guessExternalPort() {
        if (externalPort != 0) {
            return externalPort;
        }
        else if (remoteAddress != null) {
            return remoteAddress.port;
        }
        else if (activeAddress != null) {
            return activeAddress.port;
        }
        else if (ipv6Address != null) {
            return ipv6Address.port;
        }
        else if (localAddress != null) {
            return localAddress.port;
        }
        else {
            return NvHTTP.DEFAULT_HTTP_PORT;
        }
    }

    public void update(ComputerDetails details) {
        this.state = details.state;
        this.name = details.name;
        this.uuid = details.uuid;
        if (details.activeAddress != null) {
            this.activeAddress = details.activeAddress;
        }
        // We can get IPv4 loopback addresses with GS IPv6 Forwarder
        if (details.localAddress != null && !details.localAddress.address.startsWith("127.")) {
            this.localAddress = details.localAddress;
        }
        if (details.remoteAddress != null) {
            this.remoteAddress = details.remoteAddress;
        }
        else if (this.remoteAddress != null && details.externalPort != 0) {
            // If we have a remote address already (perhaps via STUN) but our updated details
            // don't have a new one (because GFE doesn't send one), propagate the external
            // port to the current remote address. We may have tried to guess it previously.
            this.remoteAddress.port = details.externalPort;
        }
        if (details.manualAddress != null) {
            this.manualAddress = details.manualAddress;
        }
        if (details.ipv6Address != null) {
            this.ipv6Address = details.ipv6Address;
        }
        if (details.macAddress != null && !details.macAddress.equals("00:00:00:00:00:00")) {
            this.macAddress = details.macAddress;
        }
        if (details.serverCert != null) {
            this.serverCert = details.serverCert;
        }
        this.externalPort = details.externalPort;
        this.httpsPort = details.httpsPort;
        this.pairState = details.pairState;
        this.runningGameId = details.runningGameId;
        this.nvidiaServer = details.nvidiaServer;
        // §REVIEW-1223 U1：/serverinfo 不帶遊戲清單，以前每輪輪詢都把已經抓到的清單清掉（上游 moonlight-android 4078d6a6）
        if (details.rawAppList != null) {
            this.rawAppList = details.rawAppList;
        }
        // §REVIEW-1104：當傳入的 stunAddress 非空時更新，避免直連成功後仍保留舊的 STUN 位址
        if (details.stunAddress != null) {
            this.stunAddress = details.stunAddress;
            // §REVIEW-1215 R040：IP 與埠要成對更新。新位址沒有埠（或格式錯誤）時 stunPunchPort 是 0，
            // 原本會保留上一個位址的舊埠，打洞就打向「新 IP＋舊埠」而逾時。這裡一併重設（0＝退回 HTTP 埠＋10）。
            this.stunPunchPort = details.stunPunchPort;
        }
        // §HOST-OUTDATED：版號要比 isVipleStreamPeer 先寫。介面執行緒可能正好讀到一半，
        // 「是 VipleStream 主機、沒有版號」會被當成很舊的主機
        if (details.vipleStreamVersion != null) {
            this.vipleStreamVersion = details.vipleStreamVersion;
        }
        if (details.vipleStreamPlatform != null) {
            this.vipleStreamPlatform = details.vipleStreamPlatform;
        }
        this.displayModeSwitchable = details.displayModeSwitchable;
        this.isVipleStreamPeer = details.isVipleStreamPeer;
        this.vipleStreamProtocol = details.vipleStreamProtocol;
        this.serverCodecModeSupport = details.serverCodecModeSupport;
        // §QUEST-VR：漏複製的話，輪詢換過一份 ComputerDetails 之後能力會變回 0。
        this.vipleStreamVr = details.vipleStreamVr;
        this.vipleStreamVrProto = details.vipleStreamVrProto;
        this.onlineViaRelay = details.onlineViaRelay;
        this.certMismatch = details.certMismatch;
        if (details.supportedDisplayModes != null && !details.supportedDisplayModes.isEmpty()) {
            this.supportedDisplayModes = details.supportedDisplayModes;
        }
        // §LAN-PREF：這一輪 serverinfo 的清單整個換上。空清單代表 host 這次沒廣告區網位址。
        List<AddressTuple> incomingLan = details.lanAddresses;
        this.lanAddresses = incomingLan == null
                ? new ArrayList<AddressTuple>()
                : new ArrayList<AddressTuple>(incomingLan);
    }

    /**
     * 只能走中繼、又還沒有連通過的位址（App 剛開）時，拿存過的位址頂著。開始串流要有一個位址，連不到時會自己改走中繼；
     * 沒有的話主機顯示在線上，點遊戲卻說主機離線。
     */
    public void guessActiveAddress() {
        if (activeAddress != null) {
            return;
        }
        for (AddressTuple known : new AddressTuple[] {localAddress, remoteAddress, manualAddress, ipv6Address}) {
            if (known != null) {
                activeAddress = known;
                activeAddressGuessed = true;
                return;
            }
        }
    }

    public boolean hasLanAddress(AddressTuple tuple) {
        if (tuple == null || lanAddresses == null) {
            return false;
        }
        for (int i = 0; i < lanAddresses.size(); i++) {
            if (tuple.equals(lanAddresses.get(i))) {
                return true;
            }
        }
        return false;
    }

    // §LAN-PREF：不用 InetAddress.getByName。主機名稱會去做 DNS，輪詢執行緒會被卡住。
    public static int[] parseIpv4(String address) {
        if (address == null || address.length() == 0 || address.length() > 15) {
            return null;
        }
        int[] out = new int[4];
        int part = 0;
        int value = 0;
        int digits = 0;
        for (int i = 0; i < address.length(); i++) {
            char c = address.charAt(i);
            if (c == '.') {
                if (digits == 0 || part >= 3) {
                    return null;
                }
                out[part++] = value;
                value = 0;
                digits = 0;
                continue;
            }
            if (c < '0' || c > '9') {
                return null;
            }
            digits++;
            if (digits > 3) {
                return null;
            }
            value = value * 10 + (c - '0');
            if (value > 255) {
                return null;
            }
        }
        if (part != 3 || digits == 0) {
            return null;
        }
        out[3] = value;
        return out;
    }

    // 10/8、172.16/12、192.168/16。169.254 與 100.64/10 不在這裡。
    public static boolean isPrivateLanIpv4(String address) {
        int[] parts = parseIpv4(address);
        if (parts == null) {
            return false;
        }
        if (parts[0] == 10) {
            return true;
        }
        if (parts[0] == 172 && parts[1] >= 16 && parts[1] <= 31) {
            return true;
        }
        return parts[0] == 192 && parts[1] == 168;
    }

    // §LAN-PREF：對齊 Qt tryLanPreferred，只認 100.64.0.0/10。NvConnection 的 IPv6 判斷不在這條規則裡。
    public static boolean isTailscaleIpv4(String address) {
        int[] parts = parseIpv4(address);
        return parts != null && parts[0] == 100 && (parts[1] & 0xC0) == 0x40;
    }

    @Override
    public String toString() {
        StringBuilder str = new StringBuilder();
        str.append("Name: ").append(name).append("\n");
        str.append("State: ").append(state).append("\n");
        str.append("Active Address: ").append(activeAddress).append("\n");
        str.append("UUID: ").append(uuid).append("\n");
        str.append("Local Address: ").append(localAddress).append("\n");
        str.append("Remote Address: ").append(remoteAddress).append("\n");
        str.append("IPv6 Address: ").append(ipv6Address).append("\n");
        str.append("Manual Address: ").append(manualAddress).append("\n");
        str.append("LAN Addresses: ").append(lanAddresses).append("\n");
        str.append("MAC Address: ").append(macAddress).append("\n");
        str.append("Pair State: ").append(pairState).append("\n");
        str.append("Running Game ID: ").append(runningGameId).append("\n");
        str.append("HTTPS Port: ").append(httpsPort).append("\n");
        if (isVipleStreamPeer) {
            str.append("VipleStream Server Version: ").append(HostVersion.display(vipleStreamVersion)).append("\n");
        }
        return str.toString();
    }
}
