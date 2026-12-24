// §REVIEW-1224 S3-3：qmdnsengine 的快取上限、相關性過濾與查詢頻率。封包直接餵給 Browser／Resolver，不開 socket。
// 用法：mdns_cache_test.cmd [輸出目錄] [qmdnsengine 原始碼目錄]
#include <QCoreApplication>
#include <QElapsedTimer>
#include <QEventLoop>
#include <QTimer>

#include <qmdnsengine/abstractserver.h>
#include <qmdnsengine/browser.h>
#include <qmdnsengine/cache.h>
#include <qmdnsengine/dns.h>
#include <qmdnsengine/message.h>
#include <qmdnsengine/query.h>
#include <qmdnsengine/record.h>
#include <qmdnsengine/resolver.h>
#include <qmdnsengine/service.h>

#include "resolver_retry.h"

#include <cstdio>

using namespace QMdnsEngine;

static const QByteArray kType = "_nvstream._tcp.local.";
static const int kMaxRecords = 256;
static int g_Fails = 0;

static void check(bool ok, const char* what)
{
    std::printf("%s %s\n", ok ? "ok  " : "FAIL", what);
    g_Fails += ok ? 0 : 1;
}

static void spin(int ms)
{
    QEventLoop loop;
    QTimer::singleShot(ms, &loop, &QEventLoop::quit);
    loop.exec();
}

class FakeServer : public AbstractServer
{
public:
    void sendMessage(const Message& m) override { sent.append(m); }
    void sendMessageToAll(const Message& m) override { sent.append(m); }
    void deliver(const QList<Record>& records)
    {
        Message m;
        m.setResponse(true);
        for (const Record& r : records) {
            m.addRecord(r);
        }
        emit messageReceived(m);
    }
    void deliverMessage(const Message& m)
    {
        emit messageReceived(m);
    }
    int queriesFor(const QByteArray& name, quint16 type) const
    {
        int n = 0;
        for (const Message& m : sent) {
            const QList<Query> queries = m.queries();
            for (const Query& q : queries) {
                n += q.name() == name && q.type() == type ? 1 : 0;
            }
        }
        return n;
    }
    QList<Message> sent;
};

static Record ptr(const QByteArray& fqdn, const QByteArray& type = kType)
{
    Record r;
    r.setName(type);
    r.setType(PTR);
    r.setTarget(fqdn);
    return r;
}

static Record srv(const QByteArray& fqdn, const QByteArray& host)
{
    Record r;
    r.setName(fqdn);
    r.setType(SRV);
    r.setTarget(host);
    r.setPort(47989);
    r.setFlushCache(true);
    return r;
}

static Record txt(const QByteArray& fqdn)
{
    Record r;
    r.setName(fqdn);
    r.setType(TXT);
    r.addAttribute("k", "v");
    r.setFlushCache(true);
    return r;
}

static Record addr(const QByteArray& host, quint32 v4)
{
    Record r;
    r.setName(host);
    r.setType(A);
    r.setAddress(QHostAddress(v4));
    return r;
}

static int cached(const Cache& cache)
{
    QList<Record> all;
    cache.lookupRecords(QByteArray(), ANY, all);
    return static_cast<int>(all.count());
}

// 測試用的 DNS 文字表示：label 裡的點與反斜線要跳脫。
static QByteArray escapeLabel(const QByteArray& label)
{
    QByteArray escaped;
    for (char c : label) {
        if (c == '.' || c == '\\') {
            escaped.append('\\');
        }
        escaped.append(c);
    }
    return escaped;
}

int main(int argc, char** argv)
{
    QCoreApplication app(argc, argv);

    {
        Cache cache;
        QList<QByteArray> expired;
        QObject::connect(&cache, &Cache::recordExpired, &cache, [&](const Record& r) { expired.append(r.target()); });
        for (int i = 0; i < kMaxRecords + 3; i++) {
            cache.addRecord(ptr("h" + QByteArray::number(i) + "." + kType));
        }
        check(cached(cache) == kMaxRecords, "the cache holds at most 256 records");
        check(expired.count() == 3 && expired.first() == "h0." + kType, "the oldest records are dropped first and reported");
        Record found;
        check(cache.lookupRecord(kType, PTR, found) && found.target() == "h3." + kType, "lookupRecord returns the oldest remaining record");
        Record longTtl = ptr("long." + kType);
        longTtl.setTtl(0xffffffffu);
        cache.addRecord(longTtl);
        spin(50);
        QList<Record> ptrs;
        cache.lookupRecords(kType, PTR, ptrs);
        check(ptrs.last().target() == "long." + kType, "a very long TTL is kept, not expired at once");

        FakeServer server;
        Browser browser(&server, kType, &cache);
        check(server.sent.count() == 1 && server.sent.first().records().count() == 32, "the PTR query carries at most 32 known answers");
    }

    {
        FakeServer server;
        Cache cache;
        Browser browser(&server, kType, &cache);
        QList<QByteArray> added;
        int alive = 0;
        int alivePeak = 0;
        QObject::connect(&browser, &Browser::serviceAdded, &browser, [&](const Service& s) {
            added.append(s.name());
            alivePeak = qMax(alivePeak, ++alive);
        });
        QObject::connect(&browser, &Browser::serviceRemoved, &browser, [&](const Service&) { alive--; });

        // 一般主機：PTR → 馬上查 SRV／TXT → 出現
        const QByteArray first = "first." + kType;
        server.deliver({ptr(first)});
        check(server.queriesFor(first, SRV) == 1 && server.queriesFor(first, TXT) == 1, "a new PTR is queried at once");
        server.deliver({srv(first, "first.local."), txt(first), addr("first.local.", 0x0a000001)});
        check(added == QList<QByteArray>({"first"}), "the host is discovered");
        check(cached(cache) == 3, "only PTR, SRV and TXT of our type are cached");

        // 同一個缺 SRV 的 PTR 一直來：一秒最多查一次，下一秒還缺會再查
        const QByteArray silent = "silent." + kType;
        for (int i = 0; i < 50; i++) {
            server.deliver({ptr(silent)});
        }
        check(server.queriesFor(silent, SRV) == 1, "a repeated PTR is not queried for every packet");
        spin(1200);
        check(server.queriesFor(silent, SRV) == 2, "it is asked again in the next second while SRV is missing");
        spin(1200);
        check(server.queriesFor(silent, SRV) == 2, "and not again without a new PTR");

        // 不相關的紀錄
        const int before = cached(cache);
        QElapsedTimer t;
        t.start();
        for (int p = 0; p < 63; p++) {
            QList<Record> packet;
            for (int i = 0; i < 80; i++) {
                packet.append(ptr("x" + QByteArray::number(p * 80 + i) + "._ipp._tcp.local.", "_ipp._tcp.local."));
            }
            server.deliver(packet);
        }
        std::printf("     unrelated: %.2f ms per packet\n", t.nsecsElapsed() / 63e6);
        check(cached(cache) == before, "unrelated records are not cached");

        // 大量相關的紀錄：每包 80 筆，共 5,040 筆
        const int sentBefore = static_cast<int>(server.sent.count());
        qint64 lastNs = 0;
        for (int p = 0; p < 63; p++) {
            QList<Record> packet;
            for (int i = 0; i < 20; i++) {
                const QByteArray name = "f" + QByteArray::number(p * 40 + i) + "." + kType;
                packet.append(ptr(name));
                packet.append(srv(name, "f.local."));
                packet.append(txt(name));
                packet.append(ptr("g" + QByteArray::number(p * 40 + i) + "." + kType));  // 缺 SRV
            }
            t.restart();
            server.deliver(packet);
            lastNs = t.nsecsElapsed();
        }
        std::printf("     related: %.2f ms for the last packet, %d query messages, %d services at most\n", lastNs / 1e6,
                    static_cast<int>(server.sent.count()) - sentBefore, alivePeak);
        check(cached(cache) <= kMaxRecords, "related records stay within the limit");
        check(lastNs < 200 * 1000 * 1000ll, "one packet stays far below a visible stall");
        check(server.sent.count() - sentBefore <= 3, "queries do not grow with the number of packets");
        check(alivePeak <= kMaxRecords, "the service list is bounded too");

        // 之後正常的主機仍然會被發現（回應分兩包，SRV 要靠我們查）
        const QByteArray late = "late." + kType;
        server.deliver({ptr(late)});
        spin(2300);
        check(server.queriesFor(late, SRV) == 1, "a real host is still queried after many records, from a single PTR");
        server.deliver({srv(late, "late.local."), txt(late)});
        check(added.contains("late"), "a real host is still discovered after many records");
    }

    {
        FakeServer server;
        Resolver resolver(&server, "late.local.");
        QList<QHostAddress> resolved;
        QObject::connect(&resolver, &Resolver::resolved, &resolver, [&](const QHostAddress& a) { resolved.append(a); });
        server.deliver({addr("other.local.", 1), addr("late.local.", 0x0a000002), addr("late.local.", 0x0a000002)});
        check(resolved == QList<QHostAddress>({QHostAddress(0x0a000002)}), "the resolver reports only its own name, once per address");
        for (int p = 0; p < 10; p++) {
            QList<Record> packet;
            for (int i = 0; i < 80; i++) {
                packet.append(addr("late.local.", 0x0b000000 + p * 80 + i));
            }
            server.deliver(packet);
        }
        check(resolved.count() == kMaxRecords, "the number of addresses is limited");
    }

    {
        // 格式錯誤的封包：壓縮指標成環、長度超出封包、名稱過長都要拒絕，不能越界讀或卡住。
        {
            const QByteArray loop("\xc0\x00", 2);
            QByteArray name;
            quint16 offset = 0;
            check(!parseName(loop, offset, name), "a self-referencing compression pointer is rejected");
        }
        {
            const QByteArray backPointer("\x01" "a\xc0\x00", 4);
            QByteArray name;
            quint16 offset = 0;
            check(!parseName(backPointer, offset, name), "a pointer back to the start of the name is rejected");
        }
        {
            const QByteArray truncated("\x05" "abc", 4);
            QByteArray name;
            quint16 offset = 0;
            check(!parseName(truncated, offset, name), "a label longer than the packet is rejected");
        }
        {
            QByteArray overlong;
            for (int i = 0; i < 5; ++i) {
                overlong.append(char(63));
                overlong.append(QByteArray(63, 'a'));
            }
            overlong.append('\0');
            QByteArray name;
            quint16 offset = 0;
            check(!parseName(overlong, offset, name), "a name over 255 wire bytes is rejected");
        }

        auto append16 = [](QByteArray& p, quint16 v) {
            p.append(char((v >> 8) & 0xff));
            p.append(char(v & 0xff));
        };
        auto append32 = [](QByteArray& p, quint32 v) {
            p.append(char((v >> 24) & 0xff));
            p.append(char((v >> 16) & 0xff));
            p.append(char((v >> 8) & 0xff));
            p.append(char(v & 0xff));
        };
        auto header = [&](QByteArray& p, quint16 answers) {
            append16(p, 0);
            append16(p, 0x8400);
            append16(p, 0);
            append16(p, answers);
            append16(p, 0);
            append16(p, 0);
        };
        {
            QByteArray packet;
            header(packet, 1);
            packet.append("\x01h\x00", 3);
            append16(packet, A);
            append16(packet, 1);
            append32(packet, 60);
            append16(packet, 8);
            append32(packet, 0x0a000001);
            Message message;
            check(!fromPacket(packet, message), "record data longer than the packet is rejected");
        }
        {
            QByteArray packet;
            header(packet, 1);
            packet.append("\x01t\x00", 3);
            append16(packet, TXT);
            append16(packet, 1);
            append32(packet, 60);
            append16(packet, 2);
            packet.append("\x05" "ab", 3);
            Message message;
            check(!fromPacket(packet, message), "a TXT string longer than its rdata is rejected");
        }
        {
            QByteArray packet;
            header(packet, 65535);
            packet.append("\x01h\x00", 3);
            Message message;
            check(!fromPacket(packet, message), "a truncated packet with a huge answer count is rejected");
        }
    }

    {
        check(ResolverRetry::delayMs(0) == 1000 &&
              ResolverRetry::delayMs(1) == 2000 &&
              ResolverRetry::delayMs(2) == 4000 &&
              ResolverRetry::delayMs(3) == 8000 &&
              ResolverRetry::delayMs(20) == 8000,
              "resolver retry delays double and are capped");
        check(ResolverRetry::maxRetries == 4, "resolver retries are bounded");
    }

    {
        // 位址回覆遺失：第一次 A／AAAA 查詢沒人回答時，隔 1 秒、再隔 2 秒重問；拿到位址就停。
        FakeServer server;
        Resolver resolver(&server, "retry.local.");
        QList<QHostAddress> resolved;
        QObject::connect(&resolver, &Resolver::resolved, &resolver, [&](const QHostAddress& a) {
            resolved.append(a);
        });
        check(server.queriesFor("retry.local.", A) == 1 &&
              server.queriesFor("retry.local.", AAAA) == 1,
              "the resolver starts with one A and one AAAA query");
        spin(300);
        check(server.queriesFor("retry.local.", A) == 1,
              "the resolver does not resend immediately");
        spin(1000);
        check(server.queriesFor("retry.local.", A) == 2 &&
              server.queriesFor("retry.local.", AAAA) == 2,
              "a missing address reply is asked again after about a second");
        spin(2000);
        check(server.queriesFor("retry.local.", A) == 3,
              "the next retry waits about twice as long");
        server.deliver({addr("retry.local.", 0x0a000020)});
        check(resolved == QList<QHostAddress>({QHostAddress(0x0a000020)}),
              "the retry finds the address");
        spin(4200);
        check(server.queriesFor("retry.local.", A) == 3,
              "an answered resolver stops retrying");
    }

    {
        // 服務消失時呼叫端刪掉解析器：計時器要跟著停，不再送查詢。
        FakeServer server;
        {
            Resolver resolver(&server, "gone.local.");
            spin(300);
            check(server.queriesFor("gone.local.", A) == 1, "the resolver queried once");
        }
        spin(1200);
        check(server.queriesFor("gone.local.", A) == 1,
              "destroying the resolver stops its retry timer");
    }

    {
        // 一直沒有位址時重送有上限：1、2、4、8 秒後停止。
        FakeServer server;
        Resolver resolver(&server, "silent.local.");
        spin(17000);
        check(server.queriesFor("silent.local.", A) == 1 + ResolverRetry::maxRetries &&
              server.queriesFor("silent.local.", AAAA) == 1 + ResolverRetry::maxRetries,
              "retries stop after the configured limit");
        spin(1500);
        check(server.queriesFor("silent.local.", A) == 1 + ResolverRetry::maxRetries,
              "no more queries are sent after the limit");
    }

    {
        // 服務名稱含底線、點、空白與非 ASCII：PTR 的 target 整段名稱要能拆回服務名稱與型別。
        FakeServer server;
        Cache cache;
        Browser browser(&server, kType, &cache);
        QList<Service> added;
        QObject::connect(&browser, &Browser::serviceAdded, &browser, [&](const Service& s) {
            added.append(s);
        });

        const QByteArray nonAscii("\xe4\xb8\xbb\xe6\xa9\x9f");
        const QList<QByteArray> names = {
            QByteArray("my_host"),
            QByteArray("dot.host"),
            QByteArray("with space"),
            nonAscii,
            QByteArray(63, 'a')
        };
        for (const QByteArray& name : names) {
            const QByteArray fq = name + "." + kType;
            server.deliver({ptr(fq)});
            check(server.queriesFor(fq, SRV) == 1 && server.queriesFor(fq, TXT) == 1,
                  "a service name with special bytes is queried");
            server.deliver({srv(fq, "name.local."), txt(fq)});
            bool found = false;
            for (const Service& s : added) {
                if (s.name() == name && s.type() == kType && s.hostname() == "name.local.") {
                    found = true;
                }
            }
            check(found, "the service keeps its full name");
        }

        // 真正的 DNS label 可以含點、反斜線、空白與非 ASCII；文字表示要用反斜線跳脫點與反斜線。
        const QByteArray specialLabel = QByteArray("a.b\\c ") + nonAscii;
        const QByteArray escapedLabel = escapeLabel(specialLabel);
        const QByteArray specialFq = escapedLabel + "." + kType;
        {
            QByteArray packet;
            quint16 offset = 0;
            QMap<QByteArray, quint16> nameMap;
            writeName(packet, offset, specialFq, nameMap);
            // 第一個 label 的長度位元組在封包開頭，內容是未跳脫的原始位元組。
            check(static_cast<unsigned char>(packet.at(0)) == specialLabel.size() &&
                  packet.mid(1, specialLabel.size()) == specialLabel,
                  "a label with dots and backslashes is written as one length-prefixed label");
            QByteArray parsed;
            quint16 readOffset = 0;
            check(parseName(packet, readOffset, parsed) && parsed == specialFq && readOffset == offset,
                  "an escaped label round-trips through the wire format");
        }
        {
            const QByteArray longLabel(63, 'z');
            const QByteArray longFq = longLabel + "." + kType;
            QByteArray packet;
            quint16 offset = 0;
            QMap<QByteArray, quint16> nameMap;
            writeName(packet, offset, longFq, nameMap);
            QByteArray parsed;
            quint16 readOffset = 0;
            check(parseName(packet, readOffset, parsed) && parsed == longFq,
                  "a 63-byte label round-trips");
            const QByteArray tooLong = QByteArray(1, char(64)) + QByteArray(64, 'z') + QByteArray(1, '\0');
            QByteArray ignored;
            quint16 badOffset = 0;
            check(!parseName(tooLong, badOffset, ignored), "a 64-byte label is rejected");
        }

        // 從原始封包進來也要拆得對；toPacket/fromPacket 會經過跳脫。
        added.clear();
        Message response;
        response.setResponse(true);
        response.addRecord(ptr(specialFq));
        QByteArray responsePacket;
        toPacket(response, responsePacket);
        Message parsedResponse;
        check(fromPacket(responsePacket, parsedResponse), "the escaped response parses");
        server.deliverMessage(parsedResponse);
        check(server.queriesFor(specialFq, SRV) >= 1, "the escaped service is queried by its full name");
        server.deliver({srv(specialFq, "wire.local."), txt(specialFq)});
        bool wireFound = false;
        for (const Service& s : added) {
            if (s.name() == specialLabel && s.type() == kType && s.hostname() == "wire.local.") {
                wireFound = true;
            }
        }
        check(wireFound, "the service name from the wire is unescaped");
    }

    std::printf("%s\n", g_Fails == 0 ? "mdns_cache: PASS" : "mdns_cache: FAIL");
    return g_Fails == 0 ? 0 : 1;
}
