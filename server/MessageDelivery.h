/*
╔══════════════════════════════════════════════════════════════════════════════╗
║                       XMQ Message QUEUE                                      ║
╟──────────────────────────────────────────────────────────────────────────────╢
║  copyright            © 1999-2026 by Alexey Parshin                          ║
║  email                alexeyp@gmail.com                                      ║
╟──────────────────────────────────────────────────────────────────────────────╢
║  This Source Code Form is subject to the terms of the Mozilla Public         ║
║  License, v. 2.0. If a copy of the MPL was not distributed with this         ║
║  file, You can obtain one at https://mozilla.org/MPL/2.0/.                   ║
╚══════════════════════════════════════════════════════════════════════════════╝
*/

#pragma once

#include "base/MessageDispatch.h"
#include "common/MessageWriter.h"
#include "storage/PersistentObject.h"

#include <sptk5/threads/TimerEvent.h>

#include <condition_variable>
#include <deque>
#include <memory>
#include <mutex>
#include <unordered_map>
#include <vector>

namespace xmq {

class ClientSession;
class Subscription;
class Server;

/**
 * @brief Message delivery.
 * Combines the message writer, message, QoS, and delivery id.
 * The delivery id is the next message id generated for the client connection.
 */
class MessageDelivery final
    : public MessageDispatch
    , public PersistentObject
{
public:
    std::shared_ptr<ClientSession> m_clientSession; ///< Client connection

    /**
     * @brief Factory.
     * @param clientSession     Client session.
     * @param message           Message.
     * @param qos               QoS.
     * @param deliveryId        Delivery id.
     * @param subscriptionIds   Matched subscription ids.
     * @param setRetainFlag     Set retain flag.
     * @param messageDeliveryRecordId   Message delivery record ID.
     */
    static std::shared_ptr<MessageDelivery> create(const std::shared_ptr<ClientSession>& clientSession, const SMessage& message, Qos qos,
                                                   const MessageId& deliveryId, const SubscriptionIdSet& subscriptionIds, bool setRetainFlag,
                                                   int64_t messageDeliveryRecordId = 0);

    /**
     * @brief Factory.
     * @param clientSession     Client session.
     * @param message           Message.
     * @param qos               QoS.
     * @param deliveryId        Delivery id.
     * @param subscriptionIds   Matched subscription ids.
     * @param setRetainFlag     Set retain flag.
     * @param messageDeliveryRecordId   Message delivery record ID.
     * @param completionCallback Completion callback.
     */
    static std::shared_ptr<MessageDelivery> create(const std::shared_ptr<ClientSession>& clientSession, const SMessage& message, Qos qos,
                                                   const MessageId& deliveryId, const SubscriptionIdSet& subscriptionIds, bool setRetainFlag,
                                                   int64_t messageDeliveryRecordId, const std::function<void(const std::shared_ptr<MessageDelivery>&)>& completionCallback);

    /**
     * @brief Constructor.
     * @param clientSession     Client session.
     * @param packedData        Packed data.
     */
    explicit MessageDelivery(const std::shared_ptr<ClientSession>& clientSession, const sptk::Buffer& packedData);

    /**
     * @brief Copy constructor (deleted).
     */
    MessageDelivery(const MessageDelivery&) = delete;

    /**
     * @brief Move constructor.
     */
    MessageDelivery(MessageDelivery&&) = delete;

    /**
     * @brief Move assignment
     */
    MessageDelivery& operator=(MessageDelivery&&) = delete;

    /**
     * @brief Copy assignment (deleted)
     */
    MessageDelivery& operator=(const MessageDelivery&) = delete;

    /**
     * @brief Destructor
     */
    ~MessageDelivery() override;

    /**
     * @brief Get message
     * @return Message
     */
    [[nodiscard]] SMessage message() const
    {
        return m_message;
    }

    /**
     * @brief The shared subscriptions that chose this delivery's session, if any did.
     *
     * A message a session's end leaves unacknowledged goes back to it, to be offered to another member.
     */
    void setSharedSubscriptions(std::vector<std::weak_ptr<Subscription>> sharedSubscriptions)
    {
        m_sharedSubscriptions = std::move(sharedSubscriptions);
    }

    [[nodiscard]] const std::vector<std::weak_ptr<Subscription>>& sharedSubscriptions() const
    {
        return m_sharedSubscriptions;
    }

    /**
     * @brief Get delivery id
     * @return Delivery id
     */
    [[nodiscard]] MessageId deliveryId() const
    {
        return m_deliveryId;
    }

    // Persistence methods
    void pack(sptk::Buffer& record) override;
    void unpack(const sptk::Buffer& record) override;
    void storeRecordAsync(const std::function<void()>& callback) override;

    /**
     * @brief Queue the record to be written WriteBehindDelay from now, unless it is gone by then.
     *
     * For the max_queued_writes path, where the delivery does not wait for its record anyway.
     * Most deliveries are acknowledged within the delay, and a record whose delivery has already
     * finished is dropped from the queue instead of written and then deleted: two Redis commands
     * and two AOF entries fewer per message. A queued record counts as an unconfirmed write, so
     * max_queued_writes bounds what a crash loses exactly as before.
     */
    void storeRecordBehind();

    /**
     * @brief Leave the record in Redis when this delivery is destroyed.
     *
     * For a session another cluster node takes over: its messages are that node's to deliver now,
     * from their records. Queued records must have been sent first (flushPendingWrites()).
     */
    void keepRecord()
    {
        m_persisted = false;
    }

    /// Send every queued record now. Called on shutdown, before storage disconnects.
    static void flushPendingWrites();

    /**
     * @brief Remove this delivery's record from its session's message hash.
     * @param callback    Runs with the number of fields removed: 1 when the record was there,
     *                    0 when there was nothing to remove or Redis could not be reached.
     */
    void removeRecordAsync(const std::function<void(const size_t&)>& callback);

    RecordId getRecordId() const
    {
        return m_recordId;
    }

    /**
     * @brief Get the number of queued operations not yet completed in Redis.
     * @return Number of queued operations.
     */
    static size_t queuedOperations()
    {
        return m_queuedOperations.load();
    }

    /**
     * @brief Wait until Redis has caught up enough to accept more record writes.
     *
     * Only used when persistence.max_queued_writes is above 0. Deliveries then run ahead of
     * their record writes instead of waiting for each one, which is what lets the writes
     * pipeline - a single Redis connection answers ~38,000 unpipelined writes/s but ~600,000
     * pipelined. This caps how far ahead they may run: at the limit a delivery blocks until the
     * backlog has halved, so the broker throttles instead of queueing without bound.
     *
     * Counts record *writes* only. Record removals are fire-and-forget and carry no durability
     * meaning, so including them would couple the throttle to unrelated work and inflate the
     * backlog - with a small window the counter then never falls to the release threshold and
     * every blocked delivery sleeps out its timeout instead.
     *
     * @param maxQueuedWrites   Outstanding writes at which to block. Must be above 0.
     */
    static void awaitWriteCapacity(size_t maxQueuedWrites);

    /**
     * @brief Would a PUBLISH received now have to wait for Redis to catch up?
     *
     * The receive path asks this before handling a QoS 1 or 2 PUBLISH, and pauses the session
     * instead of letting awaitWriteCapacity() park the receive thread.
     */
    [[nodiscard]] static bool writeCapacityExhausted(const std::shared_ptr<ClientSession>& clientSession);

    /**
     * @brief Stop reading the session until the record backlog has halved.
     *
     * Resumed from the Redis completion that brings the backlog down. WriteCapacityTimeout
     * resumes it too, as a guard against a missed wakeup: a session that still finds the backlog
     * full pauses again, so max_queued_writes stays a hard bound, and while Redis confirms nothing
     * its publishers are held by TCP instead of being written past the limit. The keep-alive check
     * skips a paused session - the silence is the broker's, not the client's.
     */
    static void pauseUntilWriteCapacity(const std::shared_ptr<ClientSession>& clientSession);

    /// How many times a session has been paused for write capacity since the process started.
    [[nodiscard]] static size_t writeCapacityPauses()
    {
        return m_writeCapacityPauses.load(std::memory_order_relaxed);
    }

    /// Number of sessions currently paused while persistent writes catch up.
    [[nodiscard]] static size_t pausedSessionCount()
    {
        return m_pausedSessionCount.load(std::memory_order_relaxed);
    }

private:
    static void releaseWriteCapacity();
    static void resumePausedSessions();

    static std::mutex                                m_pausedSessionsMutex;
    static std::vector<std::weak_ptr<ClientSession>> m_pausedSessions;     ///< Sessions not read until Redis catches up.
    static std::atomic_size_t                        m_pausedSessionCount; ///< m_pausedSessions.size(), read without the lock.
    static std::atomic_size_t                        m_writeCapacityPauses; ///< See writeCapacityPauses().
    static sptk::STimerEvent                         m_pauseTimeout;       ///< Resumes every paused session if Redis does not.

    struct PendingWrite
    {
        SStorageBackend         storage; ///< The backend the flush issues put() through.
        RecordKey               key;     ///< Logical SessionMessage key.
        sptk::Buffer            record;
        std::chrono::steady_clock::time_point queuedAt; ///< Written once it is WriteBehindDelay old.
        RecordId                recordId {0};
        std::atomic<bool>       writing {false};  ///< The flusher has taken it; destructor must not drop it.
        std::atomic<bool>       canceled {false}; ///< Destroyed while being written; erase after put().
    };

    struct PendingErase
    {
        SStorageBackend                      storage;
        RecordKey                            key;
        std::function<void(const size_t&)>   callback;
    };

    static void runWriteFlusher();
    static void ensureSqlWriteWorkers();
    static void runSqlWriteWorker();
    static void writeSqlBatch(const std::vector<std::shared_ptr<PendingWrite>>& batch);
    static void eraseSqlBatch(const SStorageBackend& storage, const std::vector<std::shared_ptr<PendingErase>>& batch);
    static void flushSqlPendingWrites();
    /// Move ready entries to writing and issue put() outside m_pendingWritesMutex.
    static void flushPendingWritesUntil(std::chrono::steady_clock::time_point queuedBefore);
    static void finishPendingWrite(const std::shared_ptr<PendingWrite>& write);

    // References to objects that are never destroyed: the flusher thread waits on them until the
    // process ends, and destroying a condition variable something still waits on blocks exit.
    static std::mutex&                                  m_pendingWritesMutex;
    static std::condition_variable&                     m_pendingWritesAdded;
    static std::unordered_map<RecordId, std::shared_ptr<PendingWrite>>& m_pendingWrites; ///< Records waiting out WriteBehindDelay or being written; see storeRecordBehind().
    static std::deque<std::shared_ptr<PendingErase>>&   m_pendingErases; ///< Message records acknowledged before SQL could delete them.
    static std::atomic_bool                             m_sqlWriteWorkersStarted;

    static std::mutex              m_writeCapacityMutex;
    static std::condition_variable m_writeCapacityAvailable;
    static std::atomic_size_t      m_queuedWrites;          ///< Record writes issued but not yet confirmed by Redis.
    static std::atomic_size_t      m_writeCapacityWaiters;  ///< Deliveries currently blocked on Redis catching up.
    static std::atomic_size_t      m_writeCapacityResumeAt; ///< Backlog at which blocked deliveries are released.

    /// The client id whose logical SessionMessage keys identify this delivery's record.
    std::string                  m_clientId;
    std::vector<std::weak_ptr<Subscription>> m_sharedSubscriptions; ///< See setSharedSubscriptions(); not persisted.
    bool                         m_persisted {false};  ///< True if the record exists in Redis under m_recordId; only then is it removed on destruction.
    RecordId                     m_recordId {0};
    static std::atomic<RecordId> m_recordIdSerial;
    static std::atomic_size_t    m_queuedOperations; ///< Number of queued operations not yet completed in Redis.

public:
    // Public so std::make_shared can construct the object in one allocation. Creation remains
    // funnelled through the factories above.
    /**
     * @brief Constructor.
     * @param clientSession     Client session.
     * @param message           Message.
     * @param qos               QoS.
     * @param deliveryId        Delivery id.
     * @param subscriptionIds   Matched subscription ids.
     * @param setRetainFlag     Set retain flag.
     */
    MessageDelivery(const std::shared_ptr<ClientSession>& clientSession, const SMessage& message, Qos qos,
                    const MessageId& deliveryId, const SubscriptionIdSet& subscriptionIds, bool setRetainFlag);
};

/**
 * @brief Message delivery shared pointer
 */
using SMessageDelivery = std::shared_ptr<MessageDelivery>;

} // namespace xmq
