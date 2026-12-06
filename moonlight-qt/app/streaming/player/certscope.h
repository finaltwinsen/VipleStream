// VipleStream 2.0 §VR-PLAYER（V3）／§REVIEW-1118B：配對憑證只給「通過檢查的那一個端點」。
//
// playersession.cpp 只檢查影像來源（MediaOptions::url）是不是媒體庫記下的已配對電腦；同一場還可以另外帶一條
// 音訊網址（MediaOptions::audioUrl）。mediapipeline.cpp 開每一條輸入之前用這裡的 sameEndpoint() 比對：
// 協定、主機、連接埠都和影像來源相同才出示憑證（並略過 server 自簽憑證的驗證）；指到別台的那一條照一般
// https 連線處理，不帶憑證、照常驗證對方。
//
// 只用標準函式庫（tests/player_format/cert_scope_test.cpp 直接 include）。
#pragma once

#include <cctype>
#include <string>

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

}  // namespace playercert
