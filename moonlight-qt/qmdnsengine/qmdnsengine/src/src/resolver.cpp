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

#include <QTimer>

#include <qmdnsengine/abstractserver.h>
#include <qmdnsengine/dns.h>
#include <qmdnsengine/cache.h>
#include <qmdnsengine/message.h>
#include <qmdnsengine/query.h>
#include <qmdnsengine/record.h>
#include <qmdnsengine/resolver.h>

#include "resolver_p.h"
#include "resolver_retry.h"

using namespace QMdnsEngine;

ResolverPrivate::ResolverPrivate(Resolver *resolver, AbstractServer *server, const QByteArray &name, Cache *cache)
    : QObject(resolver),
      q(resolver),
      server(server),
      name(name),
      cache(cache ? cache : new Cache(this)),
      retries(0)
{
    connect(server, &AbstractServer::messageReceived, this, &ResolverPrivate::onMessageReceived);
    connect(&timer, &QTimer::timeout, this, &ResolverPrivate::onTimeout);
    connect(&retryTimer, &QTimer::timeout, this, &ResolverPrivate::onRetryTimeout);
    retryTimer.setSingleShot(true);

    // Query for new records
    query();

    // Pull the existing records from the cache
    timer.setSingleShot(true);
    timer.start(0);
}

QList<Record> ResolverPrivate::existing() const
{
    QList<Record> records;
    cache->lookupRecords(name, A, records);
    cache->lookupRecords(name, AAAA, records);
    return records;
}

void ResolverPrivate::query() const
{
    Message message;

    // Add a query for A and AAAA records
    Query query;
    query.setName(name);
    query.setType(A);
    message.addQuery(query);
    query.setType(AAAA);
    message.addQuery(query);

    // Add existing (known) records to the query
    foreach (Record record, existing()) {
        message.addRecord(record);
    }

    // Send the query
    server->sendMessageToAll(message);
}

// VIPLE §REVIEW-1224 S3-3：只處理這個名稱的位址紀錄，數量同樣有上限（快取的上限在 Cache::addRecord）
QList<Record> ResolverPrivate::relevantRecords(const Message &message) const
{
    const QList<Record> received = message.records();
    QList<Record> records;
    for (const Record &record : received) {
        if ((record.type() == A || record.type() == AAAA) && record.name() == name) {
            records.append(record);
            if (records.count() >= Cache::MaxRecords) {
                break;
            }
        }
    }
    return records;
}

void ResolverPrivate::onMessageReceived(const Message &message)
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

    for (const Record &record : records) {
        cache->addRecord(record);
        if (addresses.count() < Cache::MaxRecords && !addresses.contains(record.address())) {
            emit q->resolved(record.address());
            addresses.insert(record.address());
        }
    }

    // 拿到任何位址就不必再重問 A／AAAA。
    if (!addresses.isEmpty()) {
        retryTimer.stop();
    }
}

void ResolverPrivate::onTimeout()
{
    foreach (Record record, existing()) {
        if (addresses.count() >= Cache::MaxRecords || addresses.contains(record.address())) {
            continue;
        }
        emit q->resolved(record.address());
        addresses.insert(record.address());
    }

    // 快取裡沒有位址，第一次沒回答就照退避間隔重問。
    if (addresses.isEmpty()) {
        scheduleRetry();
    }
}

void ResolverPrivate::scheduleRetry()
{
    if (!addresses.isEmpty() || retries >= ResolverRetry::maxRetries) {
        return;
    }
    retryTimer.start(ResolverRetry::delayMs(retries));
}

void ResolverPrivate::onRetryTimeout()
{
    if (!addresses.isEmpty()) {
        return;
    }
    query();
    ++retries;
    scheduleRetry();
}

Resolver::Resolver(AbstractServer *server, const QByteArray &name, Cache *cache, QObject *parent)
    : QObject(parent),
      d(new ResolverPrivate(this, server, name, cache))
{
}
