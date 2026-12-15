#pragma once

// §REVIEW-1213 H22／M6／M7：relay WebSocket 訊框的編解碼與明文 ws:// 政策。純邏輯（不依賴 Qt），
// 單元測試在 tests/review_1213_d。relayudptunnel.cpp、relaytcptunnel.cpp、relaylookup.cpp 共用。
//
// 原本三個檔各有一份「讀滿 N 個位元組，逾時就回傳短資料」的讀法：訊框讀到一半逾時，已讀的部分被丟掉、剩下的
// 位元組留在 socket 裡，下一次把它們當成新訊框的標頭解析，之後整條隧道錯位（畫面永久凍結、沒有錯誤訊息）。
// 64 位元長度（len＝127）沒檢查短讀就讀 ext[0..7]（越界讀），而且用 int 累加會溢位。
// 改成：收到的位元組先進 FrameDecoder 的緩衝，湊滿一整個訊框才交出去，不完整的部分留到下一次。

#include <cstddef>
#include <cstdint>
#include <string>

namespace RelayWs {

enum class Status {
    NeedMore,  // 緩衝裡還沒有完整的訊框
    Frame,     // 交出一個完整的訊框
    Error,     // 協定錯誤（長度超過上限、64 位元長度的最高位元非 0）：這條連線已經無法對齊，要關掉
};

struct Frame {
    uint8_t opcode = 0;  // 0x1 text、0x2 binary、0x8 close、0x9 ping、0xA pong
    bool fin = true;
    std::string payload;
};

class FrameDecoder
{
public:
    explicit FrameDecoder(size_t maxPayload = 1u << 20)
        : m_MaxPayload(maxPayload)
    {
    }

    void feed(const char* data, size_t len)
    {
        if (len > 0) {
            m_Buf.append(data, len);
        }
    }

    size_t buffered() const
    {
        return m_Buf.size() - m_Pos;
    }

    Status next(Frame* out)
    {
        const size_t avail = m_Buf.size() - m_Pos;
        const unsigned char* p = reinterpret_cast<const unsigned char*>(m_Buf.data()) + m_Pos;
        if (avail < 2) {
            return Status::NeedMore;
        }
        const bool fin = (p[0] & 0x80) != 0;
        const uint8_t opcode = p[0] & 0x0F;
        const bool masked = (p[1] & 0x80) != 0;
        uint64_t len = p[1] & 0x7F;
        size_t hdr = 2;
        if (len == 126) {
            if (avail < 4) {
                return Status::NeedMore;
            }
            len = (static_cast<uint64_t>(p[2]) << 8) | p[3];
            hdr = 4;
        }
        else if (len == 127) {
            if (avail < 10) {
                return Status::NeedMore;
            }
            len = 0;
            for (int i = 0; i < 8; i++) {
                len = (len << 8) | p[2 + i];
            }
            if (len >> 63) {
                return Status::Error;  // RFC 6455：最高位元必須是 0
            }
            hdr = 10;
        }
        if (len > m_MaxPayload) {
            return Status::Error;
        }
        const size_t maskOff = hdr;
        if (masked) {
            hdr += 4;
        }
        if (avail < hdr + len) {
            return Status::NeedMore;
        }
        out->fin = fin;
        out->opcode = opcode;
        out->payload.assign(reinterpret_cast<const char*>(p + hdr), static_cast<size_t>(len));
        if (masked) {
            for (size_t i = 0; i < out->payload.size(); i++) {
                out->payload[i] = static_cast<char>(out->payload[i] ^ p[maskOff + (i & 3)]);
            }
        }
        m_Pos += hdr + static_cast<size_t>(len);
        // 消耗掉的前段累積夠多才搬移，避免每個訊框都整段複製
        if (m_Pos == m_Buf.size()) {
            m_Buf.clear();
            m_Pos = 0;
        }
        else if (m_Pos > 65536 && m_Pos * 2 > m_Buf.size()) {
            m_Buf.erase(0, m_Pos);
            m_Pos = 0;
        }
        return Status::Frame;
    }

private:
    std::string m_Buf;
    size_t m_Pos = 0;
    size_t m_MaxPayload;
};

// client→server 的訊框（RFC 6455 規定一定要遮罩）。長度 ≥ 65536 用 64 位元長度欄位（原本 relaylookup 一律用 16 位元
// 欄位而截斷長度；tunnel 的版本用 int 右移 32～56 位元是未定義行為）
inline std::string encodeClientFrame(const std::string& payload, const uint8_t mask[4], uint8_t opcode = 0x1)
{
    std::string frame;
    const uint64_t len = payload.size();
    frame.reserve(payload.size() + 14);
    frame.push_back(static_cast<char>(0x80 | (opcode & 0x0F)));
    if (len < 126) {
        frame.push_back(static_cast<char>(0x80 | len));
    }
    else if (len < 65536) {
        frame.push_back(static_cast<char>(0x80 | 126));
        frame.push_back(static_cast<char>((len >> 8) & 0xFF));
        frame.push_back(static_cast<char>(len & 0xFF));
    }
    else {
        frame.push_back(static_cast<char>(0x80 | 127));
        for (int i = 7; i >= 0; i--) {
            frame.push_back(static_cast<char>((len >> (i * 8)) & 0xFF));
        }
    }
    frame.append(reinterpret_cast<const char*>(mask), 4);
    const size_t base = frame.size();
    frame.append(payload);
    for (size_t i = 0; i < payload.size(); i++) {
        frame[base + i] = static_cast<char>(frame[base + i] ^ mask[i & 3]);
    }
    return frame;
}

// §REVIEW-1213 M7：明文 ws:// 只允許連到本機、私有網段或 100.64.0.0/10（Tailscale）的位址字面值（本機 relay 測試、區網內的 relay）。
// 經過公網的明文連線會讓 /launch 的 rikey（串流金鑰，在 query string 裡）與可離線猜測的 psk_hash 被旁聽者拿到，
// 也能改寫 serverinfo／launch 的回應。主機名稱（就算解析到私有位址）一律要 wss://
inline bool plainWsAllowed(const std::string& hostIn)
{
    std::string host = hostIn;
    for (char& ch : host) {
        if (ch >= 'A' && ch <= 'Z') {
            ch = static_cast<char>(ch - 'A' + 'a');
        }
    }
    if (host.size() >= 2 && host.front() == '[' && host.back() == ']') {
        host = host.substr(1, host.size() - 2);
    }
    if (host == "localhost" || host == "::1") {
        return true;
    }
    // IPv6：只認 fe80::/10（link-local）與 fc00::/7（ULA）
    if (host.find(':') != std::string::npos) {
        if (host.size() >= 4 && host.compare(0, 2, "fe") == 0 && (host[2] == '8' || host[2] == '9' || host[2] == 'a' || host[2] == 'b')) {
            return true;
        }
        return host.size() >= 2 && (host.compare(0, 2, "fc") == 0 || host.compare(0, 2, "fd") == 0);
    }
    // IPv4 字面值：四段、每段 0～255、只有數字
    int parts[4] = {0, 0, 0, 0};
    int idx = 0;
    int digits = 0;
    for (size_t i = 0; i <= host.size(); i++) {
        if (i == host.size() || host[i] == '.') {
            if (digits == 0 || idx >= 4) {
                return false;
            }
            idx++;
            digits = 0;
            continue;
        }
        const char ch = host[i];
        if (idx >= 4 || ch < '0' || ch > '9' || digits == 3) {
            return false;
        }
        // §REVIEW-1215 R092：拒收前導零（"010.0.0.1"）：這裡當十進位，Qt 解析位址時當八進位，放行的與實際連到的可能不是同一個位址
        if (digits >= 1 && parts[idx] == 0) {
            return false;
        }
        parts[idx] = parts[idx] * 10 + (ch - '0');
        if (parts[idx] > 255) {
            return false;
        }
        digits++;
    }
    if (idx != 4) {
        return false;
    }
    return parts[0] == 127 || parts[0] == 10 ||
           (parts[0] == 172 && parts[1] >= 16 && parts[1] <= 31) ||
           (parts[0] == 192 && parts[1] == 168) ||
           (parts[0] == 169 && parts[1] == 254) ||
           (parts[0] == 100 && parts[1] >= 64 && parts[1] <= 127);  // Tailscale 等 VPN（隧道本身已加密）
}

}  // namespace RelayWs
