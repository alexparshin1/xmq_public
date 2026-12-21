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

#include "RedisLane.h"
#include "RedisScripts.h"

#include <sptk5/net/Host.h>
#include <sptk5/net/URL.h>

#include <functional>
#include <optional>

namespace xmq {

class Server;
class ClientSession;
class MessageDelivery;

// The alias, not the full class: including ClientSession.h here would close the include cycle
// back through ISubscriptionClient.h into this header.
using SClientSession = std::shared_ptr<ClientSession>;

/**
 * @brief Redis storage: the facade every Redis operation goes through.
 *
 * Connections are opaque lanes (RedisLane): the pool hands out shared ones round-robin, and a
 * serialised writer - a session, the coordinator, the reliable message store - holds a dedicated
 * lane for its life, because per-connection order is what keeps a session's writes in order and
 * its SCRIPT LOAD state warm. Only this class issues commands on a lane.
 */
class RedisStorage
{
public:
    /**
     * @brief Constructor.
     * @param redisUrl              Redis server URL, including the optional username and password.
     * @param server                XMQ server.
     * @param connectionPoolSize    Number of Redis connections in the pool.
     * @param cleanStart            If true, then clean the storage upon start.
     */
    RedisStorage(sptk::URL redisUrl, Server* server, size_t connectionPoolSize, bool cleanStart);

    /**
     * @brief Destructor. Closes the Redis connections.
     *
     * disconnect() exists for that, but nothing ever calls it, so the connections were held
     * until the process exited.
     */
    virtual ~RedisStorage();

    void connect() const;
    void disconnect() const;

    /**
     * @brief Wait until every command queued on the pool's connections so far has been answered.
     * @param timeout           How long to wait for each connection.
     * @return False if a connection did not finish in time.
     */
    [[nodiscard]] bool waitForWrites(std::chrono::milliseconds timeout) const;

    [[nodiscard]] Server* server() const
    {
        return m_server;
    }

    [[nodiscard]] sptk::SRedisConnect getRedis() const;

    /**
     * @brief A pool connection, for a caller that keeps it across calls (the membership check,
     *        the CONNECT prefetch). Not the lane: the lane's affinity contract is per session,
     *        and the pool round-robins - a caller holding this across calls is the pre-facade
     *        behaviour, kept only until the stage-1/2 migrations give it a lane.
     */
    [[nodiscard]] sptk::SRedisConnect connection();

    [[nodiscard]] static std::string sessionMessagesHash(const SClientSession& session);

    /**
     * @brief Redis server host and port, without the credentials.
     */
    [[nodiscard]] sptk::Host host() const
    {
        const auto& [hostname, port] = m_redisUrl.hostAndPort();
        return {hostname, port};
    }

    // ---------------------------------------------------------------------
    // Lifecycle and identity
    // ---------------------------------------------------------------------

    /**
     * @brief The configured URL this storage connects to, credentials included.
     */
    [[nodiscard]] const sptk::URL& url() const
    {
        return m_redisUrl;
    }

    /**
     * @brief A lane from the shared pool, round-robin. The caller must keep it for the life of
     *        anything whose writes must stay in order; the pool never closes it under the holder.
     */
    [[nodiscard]] SRedisLane sharedLane() const;

    /**
     * @brief A dedicated connection of this storage's own, closed when the lane dies. For a
     *        serialised writer: one object, one lane, for life.
     * @param readTimeout      How long a synchronous command waits; zero keeps the default.
     * @param connectTimeout   How long the connection attempt waits; zero keeps the default.
     */
    [[nodiscard]] SRedisLane dedicatedLane(std::chrono::milliseconds readTimeout = {},
                                                 std::chrono::milliseconds connectTimeout = {}) const;

    /**
     * @brief A dedicated connection at another endpoint - a configured URL, not one that came
     *        out of a live connection; redisConnectionUrl() is applied to it once.
     */
    [[nodiscard]] SRedisLane dedicatedLaneAt(const sptk::URL& url,
                                                   std::chrono::milliseconds readTimeout = {},
                                                   std::chrono::milliseconds connectTimeout = {}) const;

    /**
     * @brief The storage backend's current time (TIME). The reference every cluster node compares
     *        against; zero when the backend could not be read.
     */
    [[nodiscard]] sptk::DateTime now() const;

    /**
     * @brief The persistent identity of this storage, made on first use and kept in Redis.
     * @param clusterIdentity   True for the cluster's identity (cluster:id), false for the
     *                          storage's own (storage:id).
     */
    [[nodiscard]] std::string storageIdentity(bool clusterIdentity = false) const;

    /**
     * @brief Drop one node's persisted state: its sessions, their queued messages, and its
     *        session set. Never FLUSHDB - see RedisKeys.
     */
    void clearNodeState(const std::string& nodeName, const std::string& sessionNamespace = {}) const;

    // ---------------------------------------------------------------------
    // Scripts
    // ---------------------------------------------------------------------

    /**
     * @brief SCRIPT LOAD on the lane, for a writer that will then EVALSHA on the same connection.
     */
    void loadScript(const SRedisLane& lane, RedisScript script) const;

    /**
     * @brief EVAL the script on the lane with the given keys and arguments.
     */
    [[nodiscard]] sptk::Variant evalScript(const SRedisLane& lane, RedisScript script,
                                           const std::vector<std::string>& keys,
                                           const std::vector<std::string>& args) const;

    /**
     * @brief EVALSHA the script on the lane. Throws when the script cache on that connection is
     *        cold (NOSCRIPT); loadScript() first, or retry after loading.
     */
    [[nodiscard]] sptk::Variant evalScriptSha(const SRedisLane& lane, RedisScript script,
                                              const std::vector<std::string>& keys,
                                              const std::vector<std::string>& args) const;

    /**
     * @brief WAITAOF on the lane: block until the local fsync (and replica acks) are confirmed.
     */
    void waitAof(const SRedisLane& lane, int local, int replicas,
                 std::chrono::milliseconds timeout) const;

    /**
     * @brief Close the lane's connection and drop any partially read reply. The next use of the
     *        lane throws; the owner must acquire a fresh one. This is the discard-on-error a
     *        timed-out read needs: reusing the stream pairs the next command with old data.
     */
    void discard(const SRedisLane& lane) const;

    // ---------------------------------------------------------------------
    // Statistics and admin
    // ---------------------------------------------------------------------

    /// What the statistics panel reads from Redis; every figure optional and its own try.
    struct Statistics
    {
        bool                          connected {};     ///< The storage's connection is live.
        std::optional<int64_t>       keys;             ///< DBSIZE.
        std::optional<int64_t>       usedMemory;       ///< INFO memory used_memory.
        std::optional<int64_t>       usedMemoryPeak;   ///< INFO memory used_memory_peak.
        std::optional<std::string>   dataDirectory;    ///< CONFIG GET dir.
    };

    /**
     * @brief The statistics figures, each read on its own dedicated lane: a synchronous command
     *        on a pool connection would share its socket with queued async writes and could read
     *        another command's reply.
     */
    [[nodiscard]] Statistics statistics() const;

    /// CONFIG GET one setting; throws when Redis does not answer it.
    [[nodiscard]] std::string configGet(const SRedisLane& lane, const std::string& name) const;

    /// CONFIG SET one setting; throws when Redis refuses it.
    void configSet(const SRedisLane& lane, const std::string& name, const std::string& value) const;

    /// CONFIG REWRITE; throws when Redis refuses it.
    void configRewrite(const SRedisLane& lane) const;

    /**
     * @brief Probe an arbitrary endpoint: connect and disconnect, the handshake being the check.
     *        No PING - something else listening on the port must be caught, and only the
     *        protocol handshake does that.
     * @throws sptk::Exception  The endpoint is not a Redis server, or is not there.
     */
    static void probeReachable(const std::string& host, uint16_t port,
                               const std::string& user, const std::string& password, int database);

private:
    mutable std::mutex m_mutex;
    sptk::URL          m_redisUrl; ///< Redis server URL, including the optional credentials.
    Server*            m_server {nullptr};
    bool               m_cleanStart {false}; ///< If true then clean the database upon the connecting.

    /// persistence.max_redis_connections of them, shared round-robin rather than one per thread:
    /// fewer connections carry more commands per write, and Redis spends its time on commands
    /// rather than on reading sockets. Two measured best at 50K persistent messages/s - one was
    /// slower, and more spread the same load thinner.
    mutable std::vector<sptk::SRedisConnect> m_sharedConnections;
    mutable std::atomic_size_t               m_nextSharedConnection {0};

    sptk::SRedisConnect makeConnection() const;
    sptk::SRedisConnect makeConnectionAt(const sptk::URL& url,
                                         std::chrono::milliseconds readTimeout,
                                         std::chrono::milliseconds connectTimeout) const;
    void clear() const;
};

using SRedisStorage = std::shared_ptr<RedisStorage>;

} // namespace xmq