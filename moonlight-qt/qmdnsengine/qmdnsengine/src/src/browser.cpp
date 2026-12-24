/*
 * The MIT License (MIT)
 *
 * Copyright (c) 2017 Nathan Osman
 *
 * Permission is hereby granted, free of charge, to any person obtaining a copy
 * of this software and associated documentation files (the "Software"), to
 * deal in the Software without restriction, including without limitation the
 * rights to use, copy, modify, merge, publish, distribute, sublicense, and/or
 * sell copies of the Software, and to permit persons to whom the Software is
 * furnished to do so, subject to the following conditions:
 *
 * The above copyright notice and this permission notice shall be included in
 * all copies or substantial portions of the Software.
 *
 * THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
 * IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
 * FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
 * AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
 * LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING
 * FROM, OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS
 * IN THE SOFTWARE.
 */

#include <qmdnsengine/abstractserver.h>
#include <qmdnsengine/browser.h>
#include <qmdnsengine/cache.h>
#include <qmdnsengine/dns.h>
#include <qmdnsengine/mdns.h>
#include <qmdnsengine/message.h>
#include <qmdnsengine/query.h>
#include <qmdnsengine/record.h>

#include "browser_p.h"

using namespace QMdnsEngine;

// VIPLE §REVIEW-1224 S3-3：一秒內最多查幾個服務的 SRV／TXT、定期的 PTR 查詢最多附幾筆已知答案
static const int MaxServiceQueriesPerSecond = 32;
static const int MaxKnownAnswers = 32;

BrowserPrivate::BrowserPrivate(Browser *browser, AbstractServer *server, const QByteArray &type, Cache *existingCache)
    : QObject(browser),
      q(browser),
      server(server),
      type(type),
      cache(existingCache ? existingCache : new Cache(this))
{
    connect(server, &AbstractServer::messageReceived, this, &BrowserPrivate::onMessageReceived);
    connect(cache, &Cache::shouldQuery, this, &BrowserPrivate::onShouldQuery);
    connect(cache, &Cache::recordExpired, this, &BrowserPrivate::onRecordExpired);
    connect(&queryTimer, &QTimer::timeout, this, &BrowserPrivate::onQueryTimeout);
    connect(&serviceTimer, &QTimer::timeout, this, &BrowserPrivate::onServiceTimeout);
    connect(&detailTimer, &QTimer::timeout, this, &BrowserPrivate::onDetailTimeout);

    queryTimer.setInterval(60 * 1000);
    queryTimer.setSingleShot(true);

    // VIPLE §perf — was 100ms.  This is a single-shot debounce that batches
    // service-discovery callbacks; 100ms forced a fire ~10x/sec under a busy
    // LAN.  500ms still batches efficiently and adds at most ~0.4s to "new
    // host appeared" UI feedback — below human perception threshold for a
    // discovery flow that's already a slow async operation.
    serviceTimer.setInterval(500);
    serviceTimer.setSingleShot(true);

    detailTimer.setInterval(1000);
    detailTimer.setSingleShot(true);

    // Immediately begin browsing for services
    onQueryTimeout();
}

// TODO: multiple SRV records not supported

// VIPLE §REVIEW-1224 S3-4：文字表示裡的 \.、\\、\DDD、\X 還原成原始位元組。
static QByteArray unescapeDnsNameText(const QByteArray &text)
{
    QByteArray out;
    for (int i = 0; i < text.length();) {
        const char c = text.at(i++);
        if (c != '\\' || i >= text.length()) {
            out.append(c);
            continue;
        }
        if (i + 2 < text.length() &&
                text.at(i) >= '0' && text.at(i) <= '9' &&
                text.at(i + 1) >= '0' && text.at(i + 1) <= '9' &&
                text.at(i + 2) >= '0' && text.at(i + 2) <= '9') {
            const int value = (text.at(i) - '0') * 100 +
                    (text.at(i + 1) - '0') * 10 +
                    (text.at(i + 2) - '0');
            if (value <= 255) {
                out.append(static_cast<char>(value));
                i += 3;
                continue;
            }
        }
        out.append(text.at(i++));
    }
    return out;
}

// 第一個未跳脫的點；label 內的點前面有反斜線。
static int firstUnescapedDotIndex(const QByteArray &text)
{
    for (int i = 0; i < text.length(); ++i) {
        if (text.at(i) == '\\') {
            ++i;
        } else if (text.at(i) == '.') {
            return i;
        }
    }
    return -1;
}

bool BrowserPrivate::updateService(const QByteArray &fqName)
{
    // Split the FQDN into service name and type. The instance name is a
    // single DNS label and may contain '_' or escaped dots, so it must not
    // be split at the first underscore. For a specific browser the type is
    // known; browsing all types uses the first unescaped label boundary.
    QByteArray serviceNameText;
    QByteArray serviceType;
    if (type == MdnsBrowseType) {
        const int dot = firstUnescapedDotIndex(fqName);
        if (dot <= 0 || dot + 1 >= fqName.length()) {
            return false;
        }
        serviceNameText = fqName.left(dot);
        serviceType = fqName.mid(dot + 1);
    } else {
        const QByteArray suffix = "." + type;
        if (!fqName.endsWith(suffix) || fqName.length() <= suffix.length()) {
            return false;
        }
        serviceNameText = fqName.left(fqName.length() - suffix.length());
        serviceType = type;
    }

    // Immediately return if a PTR record does not exist
    Record ptrRecord;
    if (!cache->lookupRecord(serviceType, PTR, ptrRecord)) {
        return false;
    }

    // If a SRV record is missing, query for it (by returning true)
    Record srvRecord;
    if (!cache->lookupRecord(fqName, SRV, srvRecord)) {
        return true;
    }

    Service service;
    service.setName(unescapeDnsNameText(serviceNameText));
    service.setType(unescapeDnsNameText(serviceType));
    service.setHostname(srvRecord.target());
    service.setPort(srvRecord.port());

    // If TXT records are available for the service, add their values
    QList<Record> txtRecords;
    if (cache->lookupRecords(fqName, TXT, txtRecords)) {
        QMap<QByteArray, QByteArray> attributes;
        foreach (Record record, txtRecords) {
            for (auto i = record.attributes().constBegin();
                    i != record.attributes().constEnd(); ++i) {
                attributes.insert(i.key(), i.value());
            }
        }
        service.setAttributes(attributes);
    }

    // If the service existed, this is an update; otherwise it is a new
    // addition; emit the appropriate signal
    if (!services.contains(fqName)) {
        emit q->serviceAdded(service);
    } else if(services.value(fqName) != service) {
        emit q->serviceUpdated(service);
    }

    services.insert(fqName, service);

    return false;
}

// VIPLE §REVIEW-1224 S3-3：這個 Browser 用得到的紀錄——自己這個服務型別的 PTR，和它底下的 SRV、TXT。
// 位址（A、AAAA）由 Resolver 自己收，不經過這裡。一個封包最多處理快取放得下的筆數
QList<Record> BrowserPrivate::relevantRecords(const Message &message) const
{
    const bool any = type == MdnsBrowseType;
    const QByteArray suffix = "." + type;
    const QList<Record> received = message.records();
    QList<Record> records;
    for (const Record &record : received) {
        const quint16 recordType = record.type();
        if (any || (recordType == PTR && record.name() == type) ||
                ((recordType == SRV || recordType == TXT) && record.name().endsWith(suffix))) {
            records.append(record);
            if (records.count() >= Cache::MaxRecords) {
                break;
            }
        }
    }
    return records;
}

// VIPLE §REVIEW-1224 S3-3：查缺少的 SRV／TXT。第一次馬上查；同一個名稱一秒內再出現、或這一秒查太多個時，
// 留到下一秒，那時還缺才查。等待的名單只留一秒查得完的數量，滿了就隨意丟一個；同一秒超過 64 個名稱時，多的要等它下一次宣告
void BrowserPrivate::queryServices(const QSet<QByteArray> &names)
{
    Message message;
    for (const QByteArray &name : names) {
        if (queriedNames.contains(name) || queriedNames.count() >= MaxServiceQueriesPerSecond) {
            if (deferredNames.count() >= MaxServiceQueriesPerSecond && !deferredNames.contains(name)) {
                deferredNames.erase(deferredNames.begin());
            }
            deferredNames.insert(name);
            continue;
        }
        queriedNames.insert(name);
        Query query;
        query.setName(name);
        query.setType(SRV);
        message.addQuery(query);
        query.setType(TXT);
        message.addQuery(query);
    }
    if (message.queries().count()) {
        server->sendMessageToAll(message);
        if (!detailTimer.isActive()) {
            detailTimer.start();
        }
    }
}

void BrowserPrivate::onDetailTimeout()
{
    queriedNames.clear();
    const QSet<QByteArray> waiting = deferredNames;
    deferredNames.clear();
    QSet<QByteArray> missing;
    for (const QByteArray &name : waiting) {
        if (updateService(name)) {
            missing.insert(name);
        }
    }
    queryServices(missing);
}

void BrowserPrivate::onMessageReceived(const Message &message)
{
    if (!message.isResponse()) {
        return;
    }

    const QList<Record> records = relevantRecords(message);

    // Invalidate each record in the cache first. This ensures
    // that we properly handle the case where we have multiple
    // records of the same type with 'flush cache' set.
    for (const Record &record : records) {
        cache->invalidateRecord(record);
    }

    // Use a set to track all services that are updated in the message to
    // prevent unnecessary queries for SRV and TXT records
    QSet<QByteArray> updateNames;
    for (const Record &record : records) {
        cache->addRecord(record);
        bool any = type == MdnsBrowseType;
        switch (record.type()) {
        case PTR:
            if (any && record.name() == MdnsBrowseType) {
                ptrTargets.insert(record.target());
                serviceTimer.start();
            } else if (any || record.name() == type) {
                updateNames.insert(record.target());
            }
            break;
        case SRV:
        case TXT:
            if (any || record.name().endsWith("." + type)) {
                updateNames.insert(record.name());
            }
            break;
        }
    }

    // For each of the services marked to be updated, perform the update and
    // make a list of all missing SRV records
    QSet<QByteArray> queryNames;
    foreach (QByteArray name, updateNames) {
        if (updateService(name)) {
            queryNames.insert(name);
        }
    }

    // Build and send a query for all of the SRV and TXT records
    if (queryNames.count()) {
        queryServices(queryNames);
    }
}

void BrowserPrivate::onShouldQuery(const Record &record)
{
#if 1
    // Moonlight: Never query for expiring DNS records. This action effectively
    // results in amplification of mDNS traffic by retransmitting queries
    // sent by all devices on the network, because we snoop on all other mDNS traffic
    // and populate our cache with it. This breaks accurately reporting serviceRemoved()
    // events since we don't keep those records up to date, however Moonlight doesn't
    // use that signal.
    Q_UNUSED(record);
#else
    // Assume that all messages in the cache are still in use (by the browser)
    // and attempt to renew them immediately

    Query query;
    query.setName(record.name());
    query.setType(record.type());
    Message message;
    message.addQuery(query);
    server->sendMessageToAll(message);
#endif
}

void BrowserPrivate::onRecordExpired(const Record &record)
{
    // If the PTR or SRV record has expired for a service, then it must be
    // removed - TXT records on the other hand, cause an update

    QByteArray serviceName;
    switch (record.type()) {
    case PTR:
        serviceName = record.target();
        break;
    case SRV:
        serviceName = record.name();
        break;
    case TXT:
        updateService(record.name());
        return;
    default:
        return;
    }
    Service service = services.value(serviceName);
    if (!service.name().isNull()) {
        emit q->serviceRemoved(service);
        services.remove(serviceName);
    }
}

void BrowserPrivate::onQueryTimeout()
{
    Query query;
    query.setName(type);
    query.setType(PTR);
    Message message;
    message.addQuery(query);

    // TODO: including too many records could cause problems

    // Include PTR records for the target that are already known
    QList<Record> records;
    if (cache->lookupRecords(query.name(), PTR, records)) {
        // VIPLE §REVIEW-1224 S3-3：筆數有上限；沒附到的只是對方會再回答一次
        foreach (Record record, records.mid(0, MaxKnownAnswers)) {
            message.addRecord(record);
        }
    }

    server->sendMessageToAll(message);
    queryTimer.start();
}

void BrowserPrivate::onServiceTimeout()
{
    if (ptrTargets.count()) {
        Message message;
        foreach (QByteArray target, ptrTargets) {

            // Add a query for PTR records
            Query query;
            query.setName(target);
            query.setType(PTR);
            message.addQuery(query);

            // Include PTR records for the target that are already known
            QList<Record> records;
            if (cache->lookupRecords(target, PTR, records)) {
                foreach (Record record, records) {
                    message.addRecord(record);
                }
            }
        }

        server->sendMessageToAll(message);
        ptrTargets.clear();
    }
}

Browser::Browser(AbstractServer *server, const QByteArray &type, Cache *cache, QObject *parent)
    : QObject(parent),
      d(new BrowserPrivate(this, server, type, cache))
{
}
