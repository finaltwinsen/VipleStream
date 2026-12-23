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

#include <QtGlobal>
#if(QT_VERSION >= QT_VERSION_CHECK(5, 15, 0))
#include <QRandomGenerator>
#define USE_QRANDOMGENERATOR
#endif

#include <qmdnsengine/cache.h>
#include <qmdnsengine/dns.h>

#include "cache_p.h"

using namespace QMdnsEngine;

// VIPLE §REVIEW-1224 S3-3：TTL 上限，RFC 6762 §10 建議的 75 分鐘；下面的 ttl * 950 也因此不會超出 32 位元
static const quint32 MaxTtl = 75 * 60;

CachePrivate::CachePrivate(Cache *cache)
    : QObject(cache),
      q(cache)
{
    connect(&timer, &QTimer::timeout, this, &CachePrivate::onTimeout);

    timer.setSingleShot(true);
}

void CachePrivate::onTimeout()
{
    // Loop through all of the records in the cache, emitting the appropriate
    // signal when a trigger has passed, determining when the next trigger
    // will occur, and removing records that have expired
    QDateTime now = QDateTime::currentDateTimeUtc();
    QDateTime newNextTrigger;

    for (auto i = entries.begin(); i != entries.end();) {

        // Loop through the triggers and remove ones that have already
        // passed
        bool shouldQuery = false;
        for (auto j = i->triggers.begin(); j != i->triggers.end();) {
            if ((*j) <= now) {
                shouldQuery = true;
                j = i->triggers.erase(j);
            } else {
                break;
            }
        }

        // If triggers remain, determine the next earliest one; if none
        // remain, the record has expired and should be removed
        if (i->triggers.length()) {
            if (newNextTrigger.isNull() || i->triggers.at(0) < newNextTrigger) {
                newNextTrigger = i->triggers.at(0);
            }
            if (shouldQuery) {
                emit q->shouldQuery(i->record);
            }
            ++i;
        } else {
            emit q->recordExpired(i->record);
            i = entries.erase(i);
        }
    }

    // If newNextTrigger contains a value, it will be the time for the next
    // trigger and the timer should be started again
    nextTrigger = newNextTrigger;
    if (!nextTrigger.isNull()) {
        timer.start(now.msecsTo(nextTrigger));
    }
}

Cache::Cache(QObject *parent)
    : QObject(parent),
      d(new CachePrivate(this))
{
}

void Cache::addRecord(const Record &record)
{
    // No need to add anything if the TTL was set to 0
    if (record.ttl() == 0) {
        return;
    }

    // Use the current time to calculate the triggers and add a random offset
    // VIPLE §REVIEW-1224 S3-3：用 UTC——當地時間每加一次都要查時區，在 Windows 上佔掉這個函式大半的時間
    QDateTime now = QDateTime::currentDateTimeUtc();
#ifdef USE_QRANDOMGENERATOR
    qint64 random = QRandomGenerator::global()->bounded(20);
#else
    qint64 random = qrand() % 20;
#endif

    const quint32 ttl = qMin(record.ttl(), MaxTtl);
    QList<QDateTime> triggers{
        now.addMSecs(ttl * 500 + random),  // 50%
        now.addMSecs(ttl * 850 + random),  // 85%
        now.addMSecs(ttl * 900 + random),  // 90%
        now.addMSecs(ttl * 950 + random),  // 95%
        now.addSecs(ttl)
    };

    // VIPLE §REVIEW-1224 S3-3：滿了先丟最舊的。照過期處理，Browser 記的服務才會跟著移除、不會只增不減
    while (d->entries.count() >= MaxRecords) {
        const Record oldest = d->entries.takeFirst().record;
        emit recordExpired(oldest);
    }

    // Append the record and its triggers
    d->entries.append({record, triggers});

    // Check if the new record's first trigger is earlier than the next
    // scheduled trigger; if so, restart the timer
    if (d->nextTrigger.isNull() || triggers.at(0) < d->nextTrigger) {
        d->nextTrigger = triggers.at(0);
        d->timer.start(now.msecsTo(d->nextTrigger));
    }
}

void Cache::invalidateRecord(const Record &record)
{
    // If a record exists that matches, remove it from the cache
    for (auto i = d->entries.begin(); i != d->entries.end();) {
        if ((record.flushCache() &&
                (*i).record.name() == record.name() &&
                (*i).record.type() == record.type()) ||
                (*i).record == record) {

            // If the TTL is set to 0, indicate that the record was removed
            if (record.ttl() == 0) {
                emit recordExpired((*i).record);
            }

            i = d->entries.erase(i);
        } else {
            ++i;
        }
    }
}

bool Cache::lookupRecord(const QByteArray &name, quint16 type, Record &record) const
{
    // VIPLE §REVIEW-1224 S3-3：找到第一筆就返回；兩個查詢都不複製整份快取
    for (const CachePrivate::Entry &entry : static_cast<const CachePrivate*>(d)->entries) {
        if ((name.isNull() || entry.record.name() == name) &&
                (type == ANY || entry.record.type() == type)) {
            record = entry.record;
            return true;
        }
    }
    return false;
}

bool Cache::lookupRecords(const QByteArray &name, quint16 type, QList<Record> &records) const
{
    bool recordsAdded = false;
    for (const CachePrivate::Entry &entry : static_cast<const CachePrivate*>(d)->entries) {
        if ((name.isNull() || entry.record.name() == name) &&
                (type == ANY || entry.record.type() == type)) {
            records.append(entry.record);
            recordsAdded = true;
        }
    }
    return recordsAdded;
}
