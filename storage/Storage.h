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

#pragma once

#include "RecordId.h"
#include "RedisStorage.h"

#include <sptk5/cutils>

namespace xmq {

class Server;

/**
 * @brief Persistent storage.
 */
class XMQ_EXPORT Storage final
{
public:
    /**
     * @brief Process function called for each persistent object.
     */
    using ProcessFunction = std::function<void(RecordId recordId, const sptk::FieldList& data)>;

    explicit Storage(Server* server)
        : m_server(server)
    {
    }

    Storage(const Storage&) = delete;

    Storage(Storage&&) = delete;

    Storage& operator=(const Storage&) = delete;

    Storage& operator=(Storage&&) = delete;

    ~Storage();

    /**
     * Connect to database.
     * @param redisConnectString
     */
    void connect(const std::string& redisConnectString);

    /**
     * @brief Disconnect storage (close database).
     */
    void disconnect();

    /**
     * @brief Initialize storage.
     * @param redisConnectString
     * @param redisConnectString
     * @param reset             If true, then drop and re-create the existing database.
     */
    void initialize(const std::string& redisConnectString, bool reset);

    [[nodiscard]] sptk::String toString() const;

    /**
     * @brief Drops this node's stored state - its sessions, their queued messages and subscriptions.
     *
     * The same call a clean start makes before it restores anything, and never FLUSHDB: another
     * node's state and the rest of the database are left as they are. Used by a stop that is meant
     * to leave nothing behind.
     */
    void clearNodeState();

    /**
     * @brief Check if storage is persistent.
     * @return True if persistent.
     */
    [[nodiscard]] bool isPersistent() const
    {
        return m_persistent.load();
    }

    [[nodiscard]] Server* server() const
    {
        return m_server;
    }

    /**
     * @brief Get the current time on the storage backend's clock.
     *
     * Anchored to the backend rather than the host, so that every node in a cluster compares
     * timestamps against the same reference regardless of how far its own clock has drifted.
     * The backend is not queried on every call: an offset from the host clock is sampled
     * periodically and applied locally, so this stays cheap enough to call freely.
     *
     * @return Current storage time, or host time while the backend is unreachable.
     */
    [[nodiscard]] sptk::DateTime getCurrentTime() const;

    /**
     * @brief Storage factory.
     * @param server            Server.
     * @param redisConnectString       Redis connection string.
     * @param reset             If true, then drop and re-create the existing database.
     * @return storage.
     */
    static std::shared_ptr<Storage> create(Server* server, const std::string& redisConnectString, bool reset);

    void logError(const std::string& message) const;

    /**
     * @deprecated The Redis connection belongs to RedisStorage; use server()->getRedisStorage().
     *             Stage 1 removes this accessor together with its last callers.
     */
    [[deprecated("use RedisStorage")]]
    sptk::SRedisConnect getRedis() const;

    /**
     * @brief The prefix every session key is written under while the node is not a cluster
     *        member and shares the same Redis with a cluster that is.
     *
     * When the node is a cluster member this is empty: the keys are the cluster's own, and the
     * node writes them as theirs. When it is not, the keys are its own normalised by the GUID, so
     * that the cluster's and the node's both live on the same Redis and neither overwrites the
     * other - a client connecting to either sees its sessions, not those of an unaffiliated node.
     *
     * Set by the cluster on startup, and on leaving the cluster, from the coordinator. The
     * namespace is the node's GUID (with a colon separator following, so that the keys read
     * <guid>:<key>), or empty when the node is a full member.
     */
    void setSessionNamespace(const std::string& ns) { m_sessionNamespace = ns; }
    [[nodiscard]] const std::string& sessionNamespace() const { return m_sessionNamespace; }

private:
    /**
     * @brief Offset from the host clock to the storage clock, re-sampled when stale.
     * @return The offset to add to host time.
     */
    [[nodiscard]] std::chrono::milliseconds storageClockOffset() const;

    Server*             m_server;
    std::atomic_bool    m_persistent {false};

    mutable std::mutex                m_clockMutex;      ///< Guards the sampled clock offset.
    mutable std::chrono::milliseconds m_clockOffset {0}; ///< Host-to-storage clock offset.
    mutable sptk::DateTime            m_clockSampledAt;  ///< Host time the offset was last sampled, epoch if never.

    // Non-empty when this node writes session keys under a prefix of its own: its GUID with a
    // colon after it, set on start while it is not a cluster member and the storage it serves on
    // is the very same Redis a cluster uses. Empty in a member, and on a Redis a cluster has
    // never touched.
    std::string                       m_sessionNamespace;
};

/**
 * @brief Shared pointer to persistent storage.
 */
using SStorage = std::shared_ptr<Storage>;

} // namespace xmq