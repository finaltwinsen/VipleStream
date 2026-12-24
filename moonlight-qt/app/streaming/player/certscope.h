// VipleStream 2.0 §VR-PLAYER（V3）／§REVIEW-1118B：配對憑證只給「通過檢查的那一個端點」。
//
// playersession.cpp 只檢查影像來源（MediaOptions::url）是不是媒體庫記下的已配對電腦；同一場還可以另外帶一條
// 音訊網址（MediaOptions::audioUrl）。mediapipeline.cpp 開每一條輸入之前用這裡的 sameEndpoint() 比對：
// 協定、主機、連接埠都和影像來源相同才出示憑證；指到別台的那一條照一般 https 連線處理，不帶憑證、照常驗證對方。
//
// §VR-PLAYER-PIN：出示憑證的那一條也要驗主機，用配對時存下來的主機憑證（下面的 planPins）。
//
// 只用標準函式庫（tests/player_format/cert_scope_test.cpp 直接 include）。
#pragma once

#include <cctype>
#include <cstring>
#include <string>
#include <vector>

namespace playercert {

struct Endpoint {
    std::string scheme;  // 小寫
    std::string host;    // 小寫；IPv6 不含中括號
    int port = -1;
    bool valid = false;
};

inline std::string lower(std::string s)
{
    for (char& c : s) {
        c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    }
    return s;
}

// 只認 http／https 的 "scheme://[user@]host[:port][/…]"；其餘（本機路徑、file://、空主機、埠不是數字）都是無效
inline Endpoint endpointOf(const std::string& url)
{
    Endpoint ep;
    const size_t schemeEnd = url.find("://");
    if (schemeEnd == std::string::npos || schemeEnd == 0) {
        return ep;
    }
    ep.scheme = lower(url.substr(0, schemeEnd));
    int defaultPort = 0;
    if (ep.scheme == "https") {
        defaultPort = 443;
    }
    else if (ep.scheme == "http") {
        defaultPort = 80;
    }
    else {
        return ep;
    }
    const size_t authStart = schemeEnd + 3;
    size_t authEnd = url.find_first_of("/?#", authStart);
    if (authEnd == std::string::npos) {
        authEnd = url.size();
    }
    std::string auth = url.substr(authStart, authEnd - authStart);
    // 反斜線、空白、控制字元：各家解析器的看法不一樣（有的把 '\' 當成 '/'），一律不認
    for (char c : auth) {
        if (c == '\\' || static_cast<unsigned char>(c) <= 0x20 || static_cast<unsigned char>(c) == 0x7F) {
            return ep;
        }
    }
    const size_t at = auth.rfind('@');
    if (at != std::string::npos) {
        auth = auth.substr(at + 1);  // 帳號密碼不算端點的一部分；主機是最後一個 '@' 之後
    }
    std::string host, port;
    bool hasPort = false;
    if (!auth.empty() && auth[0] == '[') {
        const size_t close = auth.find(']');
        if (close == std::string::npos) {
            return ep;
        }
        host = auth.substr(1, close - 1);
        const std::string rest = auth.substr(close + 1);
        if (!rest.empty()) {
            if (rest[0] != ':') {
                return ep;
            }
            port = rest.substr(1);
            hasPort = true;
        }
    }
    else {
        const size_t colon = auth.find(':');
        if (colon != std::string::npos) {
            if (auth.find(':', colon + 1) != std::string::npos) {
                return ep;  // 沒有中括號的 IPv6 或多個冒號：不認
            }
            host = auth.substr(0, colon);
            port = auth.substr(colon + 1);
            hasPort = true;
        }
        else {
            host = auth;
        }
    }
    if (host.empty()) {
        return ep;
    }
    ep.port = defaultPort;
    if (hasPort) {
        if (port.empty() || port.size() > 5) {  // "host:"（冒號後面沒有數字）各家解析器的看法不一樣，不認
            return ep;
        }
        int value = 0;
        for (char c : port) {
            if (c < '0' || c > '9') {
                return ep;
            }
            value = value * 10 + (c - '0');
        }
        if (value < 1 || value > 65535) {
            return ep;
        }
        ep.port = value;
    }
    ep.host = lower(host);
    ep.valid = true;
    return ep;
}

// 兩個網址是不是同一個端點（協定、主機、連接埠）。任何一邊無法解析就是「不同」
inline bool sameEndpoint(const std::string& a, const std::string& b)
{
    const Endpoint ea = endpointOf(a), eb = endpointOf(b);
    return ea.valid && eb.valid && ea.scheme == eb.scheme && ea.host == eb.host && ea.port == eb.port;
}

// ── §VR-PLAYER-PIN：固定驗證主機憑證 ────────────────────────────────────────────
//
// 主機的憑證是自己簽的，上面也沒有 IP，照一般 https 的驗法（系統信任的簽發者、名稱要和網址一樣）一定不過。改成：
//   - 信任的簽發者只有「配對時存下來的那張主機憑證」（FFmpeg 的 ca_file）：對方要有它的私鑰才連得上，真正擋人的是這一條；
//   - 名稱比對：GnuTLS 後端會拿 verifyhost（憑證自己的名稱）來比，這一項只是讓它過得了；OpenSSL 後端用空的 verifyhost
//     清掉名稱比對（見下面 ffmpegVerifyHost），身分只靠釘選的那張憑證。
// 這裡只看本機存的憑證，不看對方送什麼，所以結果不受網路上的人影響。

// 從憑證讀出來、判斷要用的幾項
struct HostCert {
    std::string pem;
    std::vector<std::string> commonNames;  // 主旨的 CN
    std::vector<std::string> dnsNames;     // 替代名稱（SAN）裡的 DNS
    bool otherAltNames = false;            // 替代名稱裡有 DNS 以外的（IP、email）
    bool selfSigned = false;
};

// 給 FFmpeg 的一組：ca_file 的內容與憑證上的名稱（實際傳給 FFmpeg 的 verifyhost 由 ffmpegVerifyHost 決定）
struct Pin {
    std::string pem;
    std::string verifyHost;
};

struct PinPlan {
    std::vector<Pin> pins;  // 照順序試，第一組驗得過的用到底。空＝驗不了
    std::string reason;     // 空的時候為什麼（給 log）
};

// FFmpeg 是不是 GnuTLS 後端（頭盔的 Flatpak 版）；不是就是 OpenSSL（Quest 與其他建置）
inline bool isGnuTlsBackend(const char* configuration)
{
    return configuration != nullptr && std::strstr(configuration, "--enable-gnutls") != nullptr;
}

// 傳給 FFmpeg 的 verifyhost 選項。GnuTLS 不管有沒有這個選項都會拿網址的主機名稱去比，一定要填憑證自己的名稱才過得了；
// OpenSSL 後端要填空字串：X509_VERIFY_PARAM_set1_host 在 3.x 與 4 都把空字串當成清除名稱比對，而 Sunshine 自己產生的
// 主機 CN 有空白（Sunshine Gamestream Host），OpenSSL 4 的 SSL_set1_host 不收這種名稱，填了就連線開不起來。
// 不能省略這個選項：FFmpeg 沒收到時會拿網址的主機名稱（例如 127.0.0.1）去比，主機憑證上沒有那個名稱。
// 釘選的那張憑證（ca_file）才是驗對方身分的依據；不填名稱比對不會讓別張憑證過得了。
inline std::string ffmpegVerifyHost(const std::string& certName, bool gnutlsBackend)
{
    return gnutlsBackend ? certName : std::string();
}

// 有 pin 卻沒有 ca_file 路徑（設定不完整）：呼叫端要拒絕這條連線，不可以當成不驗
inline bool pinFileUsable(const std::string& caFile)
{
    return !caFile.empty();
}

// 憑證上能拿來比的名稱；沒有就回空字串。兩個後端的規則不完全一樣，只用兩邊都認的：有替代名稱時 CN 不算數；CN 只能有一個；
// 萬用字元、看起來像 IP 的（會被當成位址去比）、不是可見 ASCII 的都不用。
// 主機自己產生的 CN 有空白（Sunshine Gamestream Host）：GnuTLS 收；OpenSSL 後端不拿這個名稱去比（見 ffmpegVerifyHost）
inline std::string verifyNameOf(const HostCert& cert)
{
    const auto usable = [](const std::string& name) {
        bool numeric = !name.empty() && name[0] >= '0' && name[0] <= '9';
        for (char c : name) {
            const unsigned char u = static_cast<unsigned char>(c);
            if (u < 0x20 || u > 0x7E || c == '*' || c == ':') {
                return false;
            }
            numeric = numeric && (std::isxdigit(u) != 0 || c == '.' || c == 'x' || c == 'X');
        }
        return !name.empty() && !numeric;
    };
    for (const std::string& name : cert.dnsNames) {
        if (usable(name)) {
            return name;
        }
    }
    if (cert.dnsNames.empty() && !cert.otherAltNames && cert.commonNames.size() == 1 && usable(cert.commonNames[0])) {
        return cert.commonNames[0];
    }
    return std::string();
}

// certs＝這個端點可能的主機憑證，最可靠的排前面。通常只有一張；同一個位址可能對到兩台存檔的主機、或主機重新配對過，所以
// 不一定。不能全部放進同一個 ca_file：主機憑證的主旨都一樣，OpenSSL 只拿第一張主旨相同的去驗，其他台就過不了（3.5 實測）。
// issuedOk＝FFmpeg 的後端肯直接信任「別人簽發的憑證本身」：GnuTLS 可以，OpenSSL 只收自簽的。
// 一張都驗不了只會發生在使用者自己換過主機憑證；VipleStream／Sunshine 自己產生的（自簽、只有一個 CN）都驗得了
inline PinPlan planPins(const std::vector<HostCert>& certs, bool issuedOk)
{
    PinPlan plan;
    for (const HostCert& cert : certs) {
        if (cert.pem.empty()) {
            continue;
        }
        const std::string name = verifyNameOf(cert);
        if (!cert.selfSigned && !issuedOk) {
            plan.reason = "its certificate is issued by another certificate, which this build cannot pin";
            continue;
        }
        if (name.empty()) {
            plan.reason = "its certificate has no name that can be checked";
            continue;
        }
        bool seen = false;
        for (const Pin& pin : plan.pins) {
            seen = seen || pin.pem == cert.pem;
        }
        if (!seen) {
            plan.pins.push_back({cert.pem, name});
        }
    }
    if (!plan.pins.empty()) {
        plan.reason.clear();
    }
    else if (plan.reason.empty()) {
        plan.reason = "no saved certificate";
    }
    return plan;
}

}  // namespace playercert
