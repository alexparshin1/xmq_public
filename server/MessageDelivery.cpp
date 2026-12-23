/*
╔══════════════════════════════════════════════════════════════════════════════╗
║                       XMQ Message QUEUE                                      ║
╟──────────────────────────────────────────────────────────────────────────────╢
║  copyright            © 1999-2026 by Alexey Parshin                          ║
║  email                alexeyp@gmail.com                                      ║
║  code review                                                                 ║
╟──────────────────────────────────────────────────────────────────────────────╢
║  This Source Code Form is subject to the terms of the Mozilla Public         ║
║  License, v. 2.0. If a copy of the MPL was not distributed with this         ║
║  file, You can obtain one at https://mozilla.org/MPL/2.0/.                   ║
╚══════════════════════════════════════════════════════════════════════════════╝
*/

#include "MessageDelivery.h"
#include "ClientSession/ClientSession.h"
#include "Server.h"
#include "ReliableMessageStore.h"
#include "common/mqtt/PublishMessage.h"
#include "storage/StorageBackend.h"

#include <chrono>
#include <format>

using namespace std;
using namespace sptk;
using namespace xmq;

atomic<RecordId>   MessageDelivery::m_recordIdSerial{0};
atomic_size_t      MessageDelivery::m_queuedOperations; ///< Number of queued message deliveries not yet stored to Redis.
mutex              MessageDelivery::m_writeCapacityMutex;
condition_variable MessageDelivery::m_writeCapacityAvailable;
atomic_size_t      MessageDelivery::m_queuedWrites;
atomic_size_t      MessageDelivery::m_writeCapacityWaiters;
atomic_size_t      MessageDelivery::m_writeCapacityResumeAt;

mutex                           MessageDelivery::m_pausedSessionsMutex;
vector<weak_ptr<ClientSession>> MessageDelivery::m_pausedSessions;
atomic_size_t                   MessageDelivery::m_pausedSessionCount;
atomic_size_t                   MessageDelivery::m_writeCapacityPauses;

mutex&                                                  MessageDelivery::m_pendingWritesMutex = *new mutex;
condition_variable&                                     MessageDelivery::m_pendingWritesAdded = *new condition_variable;
unordered_map<RecordId, shared_ptr<MessageDelivery::PendingWrite>>& MessageDelivery::m_pendingWrites =
    *new unordered_map<RecordId, shared_ptr<MessageDelivery::PendingWrite>>;
deque<shared_ptr<MessageDelivery::PendingErase>>&       MessageDelivery::m_pendingErases =
    *new deque<shared_ptr<MessageDelivery::PendingErase>>;
atomic_bool                                             MessageDelivery::m_sqlWriteWorkersStarted;
STimerEvent                                             MessageDelivery::m_pauseTimeout;

namespace {

// Never wait forever on Redis: if writes stopped completing the broker should keep delivering,
// degraded, rather than stall every sending thread.
constexpr auto WriteCapacityTimeout = std::chrono::seconds(5);

// How long a record waits before it is written, in case its delivery finishes first. Long enough
// for a subscriber's PUBACK even when a whole burst is being acknowledged at once - on a disk slow
// to flush, a record written costs a flush, and a burst written because its PUBACKs came a few
// milliseconds late fills the window and never drains. Short enough that the records waiting at
// any moment - rate times this - stay inside max_queued_writes: 600 at 60,000 messages a second.
// A waiting record counts against that window, so the delay moves nothing about what a crash loses.
constexpr auto WriteBehindDelay = std::chrono::milliseconds(10);

// How often the flusher looks for records that have waited long enough.
constexpr auto WriteBehindTick = std::chrono::milliseconds(1);

// SQL commits are round-trips to the database: a single sequential writer caps persistent
// delivery at a few hundred records a second. Several workers on independent pool connections
// write disjoint batches, and each batch commits many records in one transaction. Eight fits
// PostgreSQL's best range of 4-10 concurrent writers without oversubscribing the machine.
constexpr size_t SqlWriteWorkers = 8;
constexpr size_t SqlWriteBatchSize = 128;

// 0 (or absent) means every delivery waits for its own record - the fully durable default.
size_t maxQueuedWritesSetting(const std::shared_ptr<ClientSession>& clientSession)
{
    const auto& settings = clientSession->server().getSettings();
    if (!settings)
    {
        return 0;
    }
    const auto& maxQueuedWrites = settings->m_persistence.m_max_queued_writes;
    if (maxQueuedWrites.isNull())
    {
        return 0;
    }
    const auto value = maxQueuedWrites.asInteger();
    return value > 0 ? static_cast<size_t>(value) : 0;
}

} // namespace

shared_ptr<MessageDelivery> MessageDelivery::create(const shared_ptr<ClientSession>& clientSession, const SMessage&       message, const Qos          qos,
                                                    const MessageId&                 deliveryId, const SubscriptionIdSet& subscriptionIds, const bool setRetainFlag, const int64_t messageDeliveryRecordId)
{
    auto messageDelivery = make_shared<MessageDelivery>(clientSession, message, qos, deliveryId, subscriptionIds, setRetainFlag);
    if (qos != Qos::Qos0 && !clientSession->isCleanSession() && messageDeliveryRecordId == 0)
    {
        const auto messageKey = storage::key(RecordKind::SessionMessage,
                                             {messageDelivery->m_clientId, to_string(messageDelivery->m_recordId)});
        if (auto* transaction = ReliableMessageStore::Transaction::current())
        {
            Buffer record;
            messageDelivery->pack(record);
            transaction->put(messageKey, record);
            transaction->onCommit([messageDelivery] { messageDelivery->m_persisted = true; });
        }
        else if (clientSession->reliableStore())
        {
            ReliableMessageStore::Transaction localTransaction(*clientSession->reliableStore());
            Buffer                            record;
            messageDelivery->pack(record);
            localTransaction.put(messageKey, record);
            localTransaction.commit();
            messageDelivery->m_persisted = true;
        }
        else if (const auto maxQueuedWrites = maxQueuedWritesSetting(clientSession); maxQueuedWrites == 0)
        {
            // Fully durable: the record is in Redis before the message goes anywhere. Costs a
            // full round-trip per message, and since the thread is parked for it, the writes
            // never pipeline - this is what caps the broker at ~25,000 messages/s.
            Semaphore semaphore;
            messageDelivery->storeRecordAsync([&semaphore]
            {
                semaphore.post();
            });
            semaphore.wait();
        }
        else
        {
            // Cached: let the delivery proceed while its record is written, so writes pipeline.
            // Up to maxQueuedWrites messages may then be in flight without a durable record and
            // would be lost if the server crashed - the setting is that window.
            messageDelivery->storeRecordBehind();
            awaitWriteCapacity(maxQueuedWrites);
        }
    }
    return messageDelivery;
}

void MessageDelivery::awaitWriteCapacity(const size_t maxQueuedWrites)
{
    // Called after the write was counted, so a backlog of exactly maxQueuedWrites is the window
    // full, not exceeded. A full window is the receive path's to handle - it pauses the publisher's
    // session before the next PUBLISH (see pauseUntilWriteCapacity()). Blocking here at a full
    // window would park the thread first, every time, and the pause would never be reached. What
    // is left for this is a PUBLISH whose own fan-out overran the window.
    if (m_queuedWrites.load() <= maxQueuedWrites)
    {
        return;
    }

    // Redis is behind. Block until the backlog has halved rather than releasing at the limit:
    // waking every waiter the moment one operation completes would leave the broker oscillating
    // at the threshold instead of draining.
    const auto resumeAt = maxQueuedWrites / 2;
    m_writeCapacityResumeAt.store(resumeAt);

    ++m_writeCapacityWaiters;
    {
        unique_lock lock(m_writeCapacityMutex);
        m_writeCapacityAvailable.wait_for(lock, WriteCapacityTimeout, [resumeAt]
        {
            return m_queuedWrites.load() <= resumeAt;
        });
    }
    --m_writeCapacityWaiters;
}

bool MessageDelivery::writeCapacityExhausted(const shared_ptr<ClientSession>& clientSession)
{
    const auto maxQueuedWrites = maxQueuedWritesSetting(clientSession);
    return maxQueuedWrites != 0 && m_queuedWrites.load(memory_order_relaxed) >= maxQueuedWrites;
}

void MessageDelivery::pauseUntilWriteCapacity(const shared_ptr<ClientSession>& clientSession)
{
    const auto maxQueuedWrites = maxQueuedWritesSetting(clientSession);
    const auto resumeAt = maxQueuedWrites / 2;
    m_writeCapacityResumeAt.store(resumeAt);
    m_writeCapacityPauses.fetch_add(1, memory_order_relaxed);

    {
        const scoped_lock lock(m_pausedSessionsMutex);
        m_pausedSessions.push_back(clientSession);
        m_pausedSessionCount.store(m_pausedSessions.size(), memory_order_relaxed);

        if (m_pausedSessions.size() == 1)
        {
            if (const auto timer = clientSession->server().getTimer())
            {
                m_pauseTimeout = timer->fireAt(DateTime::clock::now() + WriteCapacityTimeout, []
                {
                    resumePausedSessions();
                });
            }
        }
    }

    // The writes may all have completed between the caller's check and the session joining the
    // list, and then no completion is left to resume it.
    if (m_queuedWrites.load() <= resumeAt)
    {
        resumePausedSessions();
    }
}

void MessageDelivery::resumePausedSessions()
{
    vector<weak_ptr<ClientSession>> paused;
    STimerEvent                     timeout;
    {
        const scoped_lock lock(m_pausedSessionsMutex);
        paused.swap(m_pausedSessions);
        m_pausedSessionCount.store(0, memory_order_relaxed);
        timeout = std::move(m_pauseTimeout);
    }
    if (timeout)
    {
        timeout->cancel();
    }

    for (const auto& weakSession: paused)
    {
        if (const auto clientSession = weakSession.lock())
        {
            clientSession->resumeAfterWriteCapacity();
        }
    }
}

void MessageDelivery::releaseWriteCapacity()
{
    // Only broadcast when it can actually release someone. Notifying on every completed write
    // means tens of thousands of wakeups per second across all blocked delivery threads, and
    // that thundering herd costs far more than the round-trips it was meant to save.
    if (m_writeCapacityWaiters.load(memory_order_relaxed) == 0 && m_pausedSessionCount.load(memory_order_relaxed) == 0)
    {
        return;
    }
    if (m_queuedWrites.load(memory_order_relaxed) > m_writeCapacityResumeAt.load(memory_order_relaxed))
    {
        return;
    }
    if (m_pausedSessionCount.load(memory_order_relaxed) != 0)
    {
        resumePausedSessions();
    }
    m_writeCapacityAvailable.notify_all();
}

std::shared_ptr<MessageDelivery> MessageDelivery::create(const std::shared_ptr<ClientSession>& clientSession, const SMessage& message, const Qos qos, const MessageId& deliveryId, const SubscriptionIdSet& subscriptionIds, const bool setRetainFlag, const int64_t messageDeliveryRecordId, const function<void(const shared_ptr<MessageDelivery>&)>& completionCallback)
{
    auto messageDelivery = make_shared<MessageDelivery>(clientSession, message, qos, deliveryId, subscriptionIds, setRetainFlag);
    if (qos != Qos::Qos0 && !clientSession->isCleanSession() && messageDeliveryRecordId == 0)
    {
        messageDelivery->storeRecordAsync([messageDelivery, completionCallback]
        {
            completionCallback(messageDelivery);
        });
    }
    return messageDelivery;
}

MessageDelivery::MessageDelivery(const std::shared_ptr<ClientSession>& clientSession, const SMessage&       message, const Qos          qos,
                                 const MessageId&                      deliveryId, const SubscriptionIdSet& subscriptionIds, const bool setRetainFlag)
    : MessageDispatch(message, qos, deliveryId, setRetainFlag, subscriptionIds)
      , PersistentObject(clientSession ? clientSession->backend() : nullptr)
      , m_clientSession(clientSession)
      , m_recordId(++m_recordIdSerial)
{
    if (backend() && clientSession)
    {
        m_clientId = clientSession->getClientIdUnlocked();
    }
}

MessageDelivery::MessageDelivery(const std::shared_ptr<ClientSession>& clientSession, const Buffer& packedData)
    : PersistentObject(clientSession ? clientSession->backend() : nullptr)
      , m_clientSession(clientSession)
      , m_clientId(clientSession->getClientIdUnlocked())
{
    MessageDelivery::unpack(packedData);
    // The packed data came from Redis, and unpack() restored its record id.
    m_persisted = true;

    // Anything restored from Redis may already have been sent to the client before the server
    // stopped: the record carries no "delivery attempted" state, and adding one would cost
    // another Redis write per message. Flag every restored delivery as a duplicate, which is the
    // safe direction - MQTT 3.1.1 3.3.1.1 says a receiver of DUP=1 "cannot assume that it has
    // seen an earlier copy of this packet", while sending DUP=0 for a message the client already
    // received is a protocol violation. Deduplication is by packet identifier, not by this flag.
    m_flags.setDup(true);
}

MessageDelivery::~MessageDelivery()
{
    // Only remove records that actually exist in Redis: deliveries that were never persisted
    // (QoS 0, clean sessions) must not queue a delete operation per destroyed message.
    // If Redis is not connected, the record is not removed.
    if (m_persisted)
    {
        // Still waiting to be written: then it never will be, and there is nothing to delete.
        // If the flusher is already writing it, it cannot be dropped: mark it canceled so the
        // flusher erases it after its put() completes. Decided under the map lock, so there is
        // no window in which neither the destructor nor the flusher owns the entry.
        bool            dropped = false;
        bool            writing = false;
        {
            const scoped_lock lock(m_pendingWritesMutex);
            if (const auto iterator = m_pendingWrites.find(m_recordId); iterator != m_pendingWrites.end())
            {
                const auto& write = iterator->second;
                if (write->writing.load(memory_order_relaxed))
                {
                    write->canceled.store(true, memory_order_relaxed);
                    writing = true;
                }
                else
                {
                    m_pendingWrites.erase(iterator);
                    dropped = true;
                }
            }
        }
        if (writing)
        {
            return;
        }
        if (dropped)
        {
            --m_queuedOperations;
            --m_queuedWrites;
            releaseWriteCapacity();
            return;
        }
        removeRecordAsync({});
    }
}

void MessageDelivery::storeRecordBehind()
{
    const auto storage = backend();
    if (!storage || !storage->persistent() || !storage->isConnected())
    {
        return;
    }

    if (storage->capabilities().maxBatchRecords > 0)
    {
        ensureSqlWriteWorkers();
    }
    else
    {
        static once_flag flusherStarted;
        call_once(flusherStarted, []
        {
            thread(runWriteFlusher).detach();
        });
    }

    Buffer record;
    pack(record);
    const auto key = storage::key(RecordKind::SessionMessage, {m_clientId, to_string(m_recordId)});
    auto       write = make_shared<PendingWrite>();
    write->storage = storage;
    write->key = key;
    write->record = std::move(record);
    write->queuedAt = chrono::steady_clock::now();
    write->recordId = m_recordId;
    m_persisted = true;
    ++m_queuedOperations;
    ++m_queuedWrites;
    bool notify = false;
    {
        const scoped_lock lock(m_pendingWritesMutex);
        notify = m_pendingWrites.empty() && m_pendingErases.empty();
        m_pendingWrites.emplace(m_recordId, std::move(write));
    }
    // A worker already awake waits for the earliest queued record to reach WriteBehindDelay;
    // notifying it for every new record makes it rescan the whole pending map at message rate,
    // holding the map lock long enough for deliveries to become older than the delay.
    if (notify)
    {
        m_pendingWritesAdded.notify_one();
    }
}

void MessageDelivery::ensureSqlWriteWorkers()
{
    static once_flag workersStarted;
    call_once(workersStarted, []
    {
        for (size_t i = 0; i < SqlWriteWorkers; ++i)
        {
            thread(runSqlWriteWorker).detach();
        }
        m_sqlWriteWorkersStarted.store(true, memory_order_release);
    });
}

void MessageDelivery::runWriteFlusher()
{
    while (true)
    {
        {
            unique_lock lock(m_pendingWritesMutex);
            m_pendingWritesAdded.wait(lock, []
            {
                return !m_pendingWrites.empty();
            });
        }
        // Only what has waited the whole delay: a record queued a moment before the flush gets its
        // full chance to be acknowledged, and dropped, like any other.
        this_thread::sleep_for(WriteBehindTick);
        flushPendingWritesUntil(chrono::steady_clock::now() - WriteBehindDelay);
    }
}

void MessageDelivery::runSqlWriteWorker()
{
    // Prefer the other queue on the next round when both have work: a steady stream of
    // acknowledgements must not starve the records they belong to, and vice versa.
    thread_local bool preferErase = false;

    while (true)
    {
        vector<shared_ptr<PendingErase>> erases;
        SStorageBackend                  eraseStorage;
        vector<shared_ptr<PendingWrite>> writes;

        {
            unique_lock lock(m_pendingWritesMutex);
            for (;;)
            {
                const auto now = chrono::steady_clock::now();
                const auto cutoff = now - WriteBehindDelay;

                bool                       hasReadyWrite = false;
                chrono::steady_clock::time_point earliestWrite = chrono::steady_clock::time_point::max();
                for (const auto& [recordId, write]: m_pendingWrites)
                {
                    if (write->storage->capabilities().maxBatchRecords == 0 ||
                        write->writing.load(memory_order_relaxed))
                    {
                        continue;
                    }
                    if (write->queuedAt <= cutoff)
                    {
                        hasReadyWrite = true;
                        break;
                    }
                    earliestWrite = min(earliestWrite, write->queuedAt);
                }

                const bool hasErases = !m_pendingErases.empty();
                if (hasErases && (preferErase || !hasReadyWrite))
                {
                    eraseStorage = m_pendingErases.front()->storage;
                    while (!m_pendingErases.empty() && erases.size() < SqlWriteBatchSize &&
                           m_pendingErases.front()->storage.get() == eraseStorage.get())
                    {
                        erases.push_back(std::move(m_pendingErases.front()));
                        m_pendingErases.pop_front();
                    }
                    preferErase = false;
                    break;
                }
                if (hasReadyWrite)
                {
                    for (const auto& [recordId, write]: m_pendingWrites)
                    {
                        if (write->storage->capabilities().maxBatchRecords == 0)
                        {
                            continue;
                        }
                        if (write->queuedAt <= cutoff &&
                            !write->writing.exchange(true, memory_order_relaxed))
                        {
                            writes.push_back(write);
                            if (writes.size() >= SqlWriteBatchSize)
                            {
                                break;
                            }
                        }
                    }
                    preferErase = true;
                    break;
                }

                if (earliestWrite != chrono::steady_clock::time_point::max())
                {
                    m_pendingWritesAdded.wait_until(lock, earliestWrite + WriteBehindDelay);
                }
                else
                {
                    m_pendingWritesAdded.wait_for(lock, WriteBehindTick);
                }
            }
        }

        if (!erases.empty())
        {
            eraseSqlBatch(eraseStorage, erases);
        }
        else if (!writes.empty())
        {
            writeSqlBatch(writes);
        }
    }
}

void MessageDelivery::writeSqlBatch(const vector<shared_ptr<PendingWrite>>& batch)
{
    if (batch.empty())
    {
        return;
    }

    const auto storage = batch.front()->storage;
    vector<BatchItem> items;
    items.reserve(batch.size());
    for (const auto& write: batch)
    {
        items.push_back(BatchItem{write->key, write->record});
    }
    try
    {
        storage->writeBatch(items);
    }
    catch (const Exception&)
    {
        // Same best-effort handling as the single put path: the counts still fall so a backend
        // error cannot leave every publisher paused forever.
    }

    vector<RecordKey> canceledKeys;
    vector<shared_ptr<PendingWrite>> completed;
    completed.reserve(batch.size());
    {
        const scoped_lock lock(m_pendingWritesMutex);
        for (const auto& write: batch)
        {
            if (write->canceled.load(memory_order_relaxed))
            {
                canceledKeys.push_back(write->key);
            }
            m_pendingWrites.erase(write->recordId);
            completed.push_back(write);
        }
    }
    for (const auto& write: completed)
    {
        finishPendingWrite(write);
    }
    if (!canceledKeys.empty())
    {
        try
        {
            storage->eraseBatch(canceledKeys);
        }
        catch (const Exception&)
        {
        }
    }
}

void MessageDelivery::eraseSqlBatch(const SStorageBackend& storage, const vector<shared_ptr<PendingErase>>& batch)
{
    if (batch.empty())
    {
        return;
    }
    vector<RecordKey> keys;
    keys.reserve(batch.size());
    for (const auto& erase: batch)
    {
        keys.push_back(erase->key);
    }

    bool succeeded = true;
    try
    {
        storage->eraseBatch(keys);
    }
    catch (const Exception&)
    {
        succeeded = false;
    }
    for (const auto& erase: batch)
    {
        --m_queuedOperations;
        if (erase->callback)
        {
            erase->callback(succeeded ? 1 : 0);
        }
    }
}

void MessageDelivery::flushSqlPendingWrites()
{
    while (true)
    {
        vector<shared_ptr<PendingErase>> erases;
        SStorageBackend                  eraseStorage;
        vector<shared_ptr<PendingWrite>> batch;

        {
            const scoped_lock lock(m_pendingWritesMutex);
            if (!m_pendingErases.empty())
            {
                eraseStorage = m_pendingErases.front()->storage;
                while (!m_pendingErases.empty() && erases.size() < SqlWriteBatchSize &&
                       m_pendingErases.front()->storage.get() == eraseStorage.get())
                {
                    erases.push_back(std::move(m_pendingErases.front()));
                    m_pendingErases.pop_front();
                }
            }
            else
            {
                SStorageBackend batchStorage;
                bool            anySqlWrite = false;
                for (const auto& [recordId, write]: m_pendingWrites)
                {
                    if (write->storage->capabilities().maxBatchRecords == 0)
                    {
                        continue;
                    }
                    anySqlWrite = true;
                    if (write->writing.load(memory_order_relaxed))
                    {
                        continue;
                    }
                    if (!batchStorage)
                    {
                        batchStorage = write->storage;
                    }
                    if (write->storage.get() != batchStorage.get())
                    {
                        continue;
                    }
                    if (!write->writing.exchange(true, memory_order_relaxed))
                    {
                        batch.push_back(write);
                        if (batch.size() >= SqlWriteBatchSize)
                        {
                            break;
                        }
                    }
                }
                if (batch.empty() && !anySqlWrite)
                {
                    return;
                }
            }
        }

        if (!erases.empty())
        {
            eraseSqlBatch(eraseStorage, erases);
        }
        else if (!batch.empty())
        {
            writeSqlBatch(batch);
        }
        else
        {
            // Every remaining SQL write is already with a worker; wait until it removes itself.
            this_thread::sleep_for(WriteBehindTick);
        }
    }
}

void MessageDelivery::flushPendingWrites()
{
    if (m_sqlWriteWorkersStarted.load(memory_order_acquire))
    {
        flushSqlPendingWrites();
    }
    flushPendingWritesUntil(chrono::steady_clock::time_point::max());
}

void MessageDelivery::finishPendingWrite(const shared_ptr<PendingWrite>&)
{
    --m_queuedOperations;
    --m_queuedWrites;
    releaseWriteCapacity();
}

void MessageDelivery::flushPendingWritesUntil(const chrono::steady_clock::time_point queuedBefore)
{
    vector<shared_ptr<PendingWrite>> ready;
    {
        const scoped_lock lock(m_pendingWritesMutex);
        for (const auto& [recordId, write]: m_pendingWrites)
        {
            if (write->storage->capabilities().maxBatchRecords == 0 &&
                write->queuedAt <= queuedBefore && !write->writing.exchange(true, memory_order_relaxed))
            {
                ready.push_back(write);
            }
        }
    }

    for (const auto& write: ready)
    {
        // The put runs outside the map lock: a slow SQL commit must not hold up delivery or
        // cancellation of every other queued record. The entry stays in the map until put()
        // returns (or its completion callback runs), so the destructor either drops it before
        // this point, marks it canceled above, or removes it after put() has been issued.
        try
        {
            write->storage->put(write->key, write->record,
                                [write]
                                {
                                    finishPendingWrite(write);
                                });
        }
        catch (const Exception&)
        {
            finishPendingWrite(write);
        }

        bool canceled = false;
        {
            const scoped_lock lock(m_pendingWritesMutex);
            canceled = write->canceled.load(memory_order_relaxed);
            m_pendingWrites.erase(write->recordId);
        }
        if (canceled)
        {
            try
            {
                write->storage->erase(write->key, {});
            }
            catch (const Exception&)
            {
            }
        }
    }
}

void MessageDelivery::pack(Buffer& record)
{
    const auto publishMessage = static_cast<mqtt::PublishMessage*>(m_message.get());

    startPacking(record);

    // Reliable mode is standalone and restores directly into this recipient's queue. Routing
    // and No Local have already been decided; the publisher id is not part of outgoing MQTT.
    // Keep the legacy string field (empty) so old records/readers remain format compatible.
    const string emptySender;
    const auto&  storedSender = m_clientSession->reliableStore() ? emptySender : publishMessage->getSender();

    const auto expectedSizeWithoutProperties =
        sizeof(m_recordId) + 1 // recordId
        + sizeof(uint8_t) + 1 // flags
        + sizeof(uint16_t) + 1 + sizeof(uint32_t) * m_subscriptionIds.size() + 1 + sizeof(uint32_t) // subscriptionIds
        + sizeof(uint32_t) + 1 + publishMessage->destination()->fullName().length() // topicName
        + sizeof(uint32_t) + 1 + publishMessage->payloadSize() // payload
        + sizeof(uint32_t) + 1 + storedSender.size() // sender
        + sizeof(uint32_t) + 1 + publishMessage->getSourceNode().size() // sourceNode
        + sizeof(m_deliveryId) + 1 // deliveryId
        + 64; // minimal reserve for properties

    record.reserve(expectedSizeWithoutProperties);

    write(m_recordId);
    write(static_cast<uint8_t>(m_flags));

    const auto subscriptionIdCount = static_cast<uint16_t>(m_subscriptionIds.size());
    write(subscriptionIdCount);
    write(reinterpret_cast<uint8_t*>(m_subscriptionIds.data()), subscriptionIdCount * sizeof(uint32_t));

    write(publishMessage->destination()->fullName());
    write(publishMessage->payloadData(), publishMessage->payloadSize());
    write(storedSender);
    write(publishMessage->getSourceNode());

    const uint8_t hasProperties = publishMessage->getProperties() != nullptr;
    write(hasProperties);
    if (hasProperties)
    {
        write(*publishMessage->getProperties());
    }

    // Appended last, so that records written before the delivery id was persisted still parse:
    // unpack() reads it only if the record actually extends this far.
    write(m_deliveryId);
}

void MessageDelivery::unpack(const Buffer& record)
{
    startUnpacking(string_view(record.c_str(), record.size()));
    read(m_recordId);
    if (m_recordId > m_recordIdSerial.load())
    {
        m_recordIdSerial = m_recordId + 1;
    }
    read(*reinterpret_cast<uint8_t*>(&m_flags));

    uint16_t subscriptionCount{0};
    read(subscriptionCount);
    m_subscriptionIds.resize(subscriptionCount);
    read(reinterpret_cast<uint8_t*>(m_subscriptionIds.data()), subscriptionCount * sizeof(uint32_t));

    string destination;
    read(destination);
    const auto* topic = m_clientSession->server().getTopic(destination);

    Buffer payload;
    read(payload);

    string sender;
    read(sender);

    string sourceNode;
    read(sourceNode);

    uint8_t hasProperties;
    read(hasProperties);

    shared_ptr<MessageProperties> properties;
    if (hasProperties)
    {
        properties = make_shared<MessageProperties>();
        read(*properties);
    }

    // Written by newer versions only. Left at 0 for records that predate it, which restore then
    // treats as "no original id known" and allocates a fresh one for.
    if (hasMoreData())
    {
        read(m_deliveryId);
    }

    const auto publishMessage = make_shared<mqtt::PublishMessage>(topic, string(payload.c_str(), payload.size()));
    publishMessage->setSender(sender);
    publishMessage->setSourceNode(sourceNode);
    if (hasProperties)
    {
        publishMessage->setProperties(properties);
    }
    m_message = publishMessage;
}

void MessageDelivery::storeRecordAsync(const function<void()>& callback)
{
    const auto storage = backend();
    if (!storage || !storage->persistent() || !storage->isConnected())
    {
        // Nothing to persist, but the callback still has to run: callers treat it as
        // "the record is safe, carry on", and the synchronous create() blocks on a
        // semaphore until it fires. Skipping it deadlocked every QoS1/QoS2 delivery
        // to a persistent session while persistence was disabled.
        if (callback)
        {
            callback();
        }
        return;
    }

    Buffer record;
    pack(record);
    if (auto* store = m_clientSession->reliableStore())
    {
        m_persisted = true;
        ++m_queuedOperations;
        ++m_queuedWrites;
        const auto completed = [callback]
        {
            --m_queuedOperations;
            --m_queuedWrites;
            releaseWriteCapacity();
            if (callback) callback();
        };
        const auto failed = [store](std::exception_ptr)
        {
            --m_queuedOperations;
            --m_queuedWrites;
            releaseWriteCapacity();
            store->invalidate();
        };
        const auto key = storage::key(RecordKind::SessionMessage, {m_clientId, to_string(m_recordId)});
        try { store->writeDeliveryRecord(key, record, completed, failed); }
        catch (...) { failed(std::current_exception()); }
        return;
    }
    const auto key = storage::key(RecordKind::SessionMessage, {m_clientId, to_string(m_recordId)});
    m_persisted = true;
    ++m_queuedOperations;
    ++m_queuedWrites;
    try
    {
        storage->put(key, record,
                     [callback]
                     {
                         --m_queuedOperations;
                         --m_queuedWrites;
                         releaseWriteCapacity();
                         if (callback)
                         {
                             callback();
                         }
                     });
    }
    catch (const Exception&)
    {
        --m_queuedOperations;
        --m_queuedWrites;
        m_persisted = false;
        releaseWriteCapacity();
        if (callback)
        {
            callback();
        }
    }
}

void MessageDelivery::removeRecordAsync(const std::function<void(const size_t&)>& callback)
{
    // Called from the destructor, possibly while the calling thread holds the session's
    // write lock, so it must not acquire any ClientSession locks (see m_sessionMessagesKey).
    const auto storage = backend();
    if (!storage || !storage->persistent() || !storage->isConnected())
    {
        // No record to remove, but the callback must still run - see storeRecordAsync().
        if (callback)
        {
            callback(0);
        }
        return;
    }
    ++m_queuedOperations;
    if (auto* store = m_clientSession->reliableStore())
    {
        // The recipient holds locks here. Enqueue directly without the publication staging
        // mutex, and let these deletes share the next durable batch instead of competing
        // through 32 independent pool sockets and forcing additional AOF flushes.
        try
        {
            store->eraseDeliveryRecord(storage::key(RecordKind::SessionMessage, {m_clientId, to_string(m_recordId)}),
                                       [callback]
                                       {
                                           --m_queuedOperations;
                                           if (callback) callback(1);
                                       },
                                       [store, callback](std::exception_ptr)
                                       {
                                           --m_queuedOperations;
                                           store->invalidate();
                                           if (callback) callback(0);
                                       }, m_flags.getQos() == Qos::Qos1);
        }
        catch (...)
        {
            --m_queuedOperations;
            store->invalidate();
            if (callback) callback(0);
        }
        return;
    }
    const auto key = storage::key(RecordKind::SessionMessage, {m_clientId, to_string(m_recordId)});
    if (storage->capabilities().maxBatchRecords > 0)
    {
        ensureSqlWriteWorkers();
        auto pending = make_shared<PendingErase>();
        pending->storage = storage;
        pending->key = key;
        pending->callback = callback;
        bool notify = false;
        {
            const scoped_lock lock(m_pendingWritesMutex);
            notify = m_pendingErases.empty();
            m_pendingErases.push_back(std::move(pending));
        }
        if (notify)
        {
            m_pendingWritesAdded.notify_one();
        }
        return;
    }
    try
    {
        storage->erase(key,
                       [callback]
                       {
                           --m_queuedOperations;
                           if (callback)
                           {
                               callback(1);
                           }
                       });
    }
    catch (const Exception&)
    {
        --m_queuedOperations;
        if (callback)
        {
            callback(0);
        }
    }
}