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

#include "ClusterRegistrySnapshot.h"
#include "RedisLane.h"
#include "RedisScripts.h"
#include "StorageBackend.h"

#include <sptk5/net/Host.h>
#include <sptk5/net/URL.h>

#include <chrono>
#include <functional>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace xmq {

class Server;

/// The AOF settings of a Redis endpoint, read and restored around a mode change.
struct AofSettings
{
    std::string appendOnly;
    std::string appendFsync;
};

/**
 * @brief Redis storage: the facade every Redis operation goes through.
 *
 * Connections are opaque lanes (RedisLane): the pool hands out shared ones round-robin, and a
 * serialised writer - a session, the coordinator, the reliable message store - holds a dedicated
 * lane for its life, because per-connection order is what keeps a session's writes in order and
 * its SCRIPT LOAD state warm. Only this class issues commands on a lane.
 */
class RedisStorage
    : public StorageBackend
{
public:
    using RedisFields = std::unordered_map<std::string, sptk::Variant>;
    using AofSettings = ::xmq::AofSettings;
    using Capabilities = StorageBackend::Capabilities;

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

    void connect() override;
    void disconnect() override;
    void initialize(bool cleanStart) override;
    [[nodiscard]] bool persistent() const override
    {
        return true;
    }

    // StorageBackend record primitives. Keys are logical addresses; the Redis layout is built
    // here and never leaks to the session layer.
    void get(const RecordKey& key, const RecordCallback& done) override;
    void put(const RecordKey& key, const RecordData& record, const Completion& done = {}) override;
    void erase(const RecordKey& key, const Completion& done = {}) override;
    void writeBatch(std::span<const BatchItem> batch, const Completion& done = {}) override;
    void eraseBatch(std::span<const RecordKey> keys, const Completion& done = {}) override;
    void prepareDurable() override;
    void applyBatch(std::span<const BatchOperation> operations) override;
    void fenceDurable() override;
    void forEach(std::string_view keyPrefix,
                 const std::function<void(const RecordKey&, const RecordData&)>& visit) override;
    void clearNode() override;
    void clearAll() override;
    [[nodiscard]] Capabilities capabilities() const override;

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

    /**
     * @brief Redis server host and port, without the credentials.
     */
    [[nodiscard]] sptk::Host host() const
    {
        const auto& [hostname, port] = m_redisUrl.hostAndPort();
        return {hostname, port};
    }

    /**
     * @brief Whether any pool connection is live.
     */
    [[nodiscard]] bool isConnected() const override;

    /**
     * @brief Whether this lane's connection is live - the "Redis is there" check a writer makes
     *        before it queues an operation on its own lane.
     */
    [[nodiscard]] bool isConnected(const SRedisLane& lane) const;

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
     * @brief An explicit session-key namespace for offline tools with no Server object.
     *
     * A running server keeps answering from its Storage; this is only for backup and restore
     * commands that open the backend directly while the broker is stopped.
     */
    void setSessionNamespace(std::string sessionNamespace)
    {
        m_sessionNamespace = std::move(sessionNamespace);
    }

    /**
     * @brief A lane from the shared pool, round-robin. The caller must keep it for the life of
     *        anything whose writes must stay in order; the pool never closes it under the holder.
     */
    [[nodiscard]] SRedisLane sharedLane() const;
    [[nodiscard]] SRedisLane sharedLaneFor(std::string_view orderingKey) const;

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
    [[nodiscard]] sptk::DateTime now() const override;

    /**
     * @brief The persistent identity of this storage, made on first use and kept in Redis.
     * @param clusterIdentity   True for the cluster's identity (cluster:id), false for the
     *                          storage's own (storage:id).
     */
    [[nodiscard]] std::string storageIdentity(bool clusterIdentity = false) const;

    /**
     * @brief The persistent identity, read or created on the caller's lane.
     */
    [[nodiscard]] std::string storageIdentity(const SRedisLane& lane, bool clusterIdentity = false) const;

    /**
     * @brief The persistent identity of the storage at a configured URL, on a lane of its own.
     */
    [[nodiscard]] std::string storageIdentityAt(const sptk::URL& url, bool clusterIdentity = false) const;

    /**
     * @brief Drop one node's persisted state: its sessions, their queued messages, its session
     *        set and its retained messages. Never FLUSHDB - see RedisKeys.
     * @param sessionNamespace  Storage::sessionNamespace(): the GUID prefix including its colon,
     *                          or empty for a cluster member.
     */
    void clearNodeState(const std::string& nodeName, const std::string& sessionNamespace = {}) const;

    /**
     * @brief Write one node's settings record, synchronously on a lane of its own.
     * @return False when Redis is not there - the caller reports that as an error.
     */
    bool storeNodeRecord(std::string_view nodeName, const sptk::Buffer& record) const;

    // ---------------------------------------------------------------------
    // Primitive reads and set operations
    // ---------------------------------------------------------------------

    /// GET one key on the lane; a null Variant when the key is absent.
    [[nodiscard]] sptk::Variant getValue(const SRedisLane& lane, std::string_view key) const;

    /// HGET one field of a hash on the lane; a null Variant when the field is absent.
    [[nodiscard]] sptk::Variant getHashValue(const SRedisLane& lane, std::string_view key,
                                             std::string_view field) const;

    /// MGET several keys on the lane.
    [[nodiscard]] RedisFields getValues(const SRedisLane& lane, const std::vector<std::string>& keys) const;

    /// HGETALL one hash on the lane.
    [[nodiscard]] RedisFields getHashValues(const SRedisLane& lane, std::string_view key) const;

    /// ZCARD a sorted set on the lane.
    [[nodiscard]] int64_t sortedSetCardinality(const SRedisLane& lane, std::string_view key) const;

    /// Whether the member has a score in the sorted set (ZSCORE).
    [[nodiscard]] bool sortedSetContains(const SRedisLane& lane, std::string_view key,
                                         std::string_view member) const;

    /// SCAN the keys matching a pattern on the lane, up to limit.
    [[nodiscard]] std::vector<std::string> scanKeys(const SRedisLane& lane, std::string_view pattern,
                                                    size_t limit) const;

    /// DEL the keys on the lane.
    size_t deleteKeys(const SRedisLane& lane, const std::vector<std::string>& keys) const;

    // ---------------------------------------------------------------------
    // Cluster data snapshot (backup / restore)
    // ---------------------------------------------------------------------

    /// One persistent cluster key, as a backup carries it. Volatile coordination keys - leases,
    /// coordinator and term, adoption/recovery queues - are never included.
    struct ClusterKeyEntry
    {
        enum class Form
        {
            String,
            Hash,
            Set,
            SortedSet
        };

        std::string                     key;
        Form                            form {Form::String};
        std::string                     value;  ///< String form.
        std::map<std::string, std::string> fields; ///< Hash fields or set members (value empty).
        /// Sorted set members with their scores, in score order.
        std::vector<std::pair<std::string, double>> scored;
    };

    /**
     * @brief Every persistent cluster:* key (and storage:id), without volatile coordination state.
     * @throws sptk::Exception when Redis cannot be read.
     */
    [[nodiscard]] std::vector<ClusterKeyEntry> snapshotClusterData() const;

    /// Delete the retained-message shards and their revision counters.
    void clearClusterRetainedData() const;

    /// Delete every persistent cluster key captured by snapshotClusterData(), optionally only data
    /// keys (retained shards and revisions).
    void clearClusterData(bool includeMetadata = true) const;

    /// Write captured cluster keys, replacing their previous contents. Volatile keys are skipped.
    void restoreClusterData(const std::vector<ClusterKeyEntry>& entries) const;

    // ---------------------------------------------------------------------
    // Cluster registry
    // ---------------------------------------------------------------------

    /// Read the cluster membership snapshot (the Snapshot script) on the lane.
    [[nodiscard]] ClusterRegistrySnapshot readSnapshot(const SRedisLane& lane) const;

    /// Atomically refuse a live lease and retain recovery work on the lane.
    bool removeOfflineMember(const SRedisLane& lane, std::string_view nodeId) const;

    /// 1: a member; 0: not a member of a cluster that exists; -1: there is no cluster.
    [[nodiscard]] int membership(const SRedisLane& lane, std::string_view nodeId) const;

    /// Delete every cluster:* key on the lane.
    void clearClusterState(const SRedisLane& lane) const;

    /// URI-scoped registry operations: a dedicated lane at the configured URL, closed on return.
    [[nodiscard]] ClusterRegistrySnapshot snapshotAt(const sptk::URL& url,
                                                     std::chrono::milliseconds timeout = std::chrono::milliseconds(1000)) const;
    [[nodiscard]] int membershipAt(const sptk::URL& url, std::string_view nodeId) const;
    bool removeOfflineMemberAt(const sptk::URL& url, std::string_view nodeId,
                               std::chrono::milliseconds timeout = std::chrono::milliseconds(1000)) const;

    /// Move a node's session set to its new node name in one atomic step.
    void moveNodeSessionSet(const sptk::URL& url, std::string_view ns,
                            std::string_view from, std::string_view to) const;

    // ---------------------------------------------------------------------
    // Sessions
    // ---------------------------------------------------------------------

    /**
     * @brief Queue the read of one session's record on the lane; the callback runs on the
     *        connection's reader thread with the record, or a null Variant when there is none.
     */
    void getSessionRecordAsync(const SRedisLane& lane, std::string_view clientId,
                               const std::function<void(const sptk::Variant&)>& done) const;

    /**
     * @brief One session's record, waited for synchronously on the lane.
     * @return The record, or nullopt when Redis answered that there is none.
     * @throws xmq::Exception  When Redis did not answer within timeout.
     */
    [[nodiscard]] std::optional<std::string> waitSessionRecord(const SRedisLane& lane,
                                                               std::string_view clientId,
                                                               std::chrono::milliseconds timeout) const;

    /**
     * @brief One session's queued messages, synchronously on the lane - the hash a connecting
     *        client's restore reads when the startup batch did not fetch it for it.
     */
    [[nodiscard]] RedisFields loadSessionMessages(const SRedisLane& lane, std::string_view clientId) const;

    /**
     * @brief One session's unreleased QoS 2 packet ids, synchronously on the lane.
     */
    [[nodiscard]] std::vector<std::string> loadSessionQos2Keys(const SRedisLane& lane, std::string_view clientId) const;

    /**
     * @brief Write one session's record synchronously, and link it to its node when asked.
     * @param linkNode          Also add the client id to the node's session set.
     */
    void storeSessionRecord(const SRedisLane& lane, std::string_view clientId,
                            const sptk::Buffer& record, bool linkNode) const;

    /**
     * @brief Queue the write of one session's record, and its link to the node's session set.
     *        Both go on the same lane, so the link never lands before the record.
     * @param done              Runs when both writes have been answered.
     */
    void storeSessionRecordAsync(const SRedisLane& lane, std::string_view clientId,
                                 const sptk::Buffer& record, bool linkNode,
                                 const std::function<void()>& done = {}) const;

    /**
     * @brief Queue the write of one session's record followed by its node link as two async
     *        operations, the new-session connect path. Both stay in the lane's pipeline, with no
     *        synchronous round trip on the reader thread.
     * @param done              Runs when the link, the last of the two writes, has been answered.
     */
    void storeSessionRecordPipelinedAsync(const SRedisLane& lane, std::string_view clientId,
                                          const sptk::Buffer& record, bool linkNode,
                                          const std::function<void()>& done = {}) const;

    /**
     * @brief Move a session between nodes: unlink it from the node it left, link it to the node
     *        it joins, and rewrite its record. All on one lane, in that order.
     */
    void moveSessionToNodeAsync(const SRedisLane& lane, std::string_view clientId,
                                std::string_view fromNode, std::string_view toNode,
                                const sptk::Buffer& record) const;

    /**
     * @brief Remove one session's record, its QoS 2 ids and ownership marker, its queued
     *        messages when asked, and its link from the node's session set - synchronously,
     *        on the lane.
     */
    void removeSession(const SRedisLane& lane, std::string_view clientId,
                       std::string_view nodeName, bool removeMessages) const;

    /**
     * @brief Queue the removal of one session's record read back from the storage: the client
     *        id alone may name a record another node wrote, so the node name comes out of it.
     */
    void removeSessionByIdAsync(const SRedisLane& lane, std::string_view clientId,
                                bool removeMessages) const;

    /// One session as the startup restore reads it: its record, its queued messages and its
    /// unreleased QoS 2 ids, already fetched as a batch.
    struct SessionBatch
    {
        std::string                 clientId;
        std::optional<std::string>  record;    ///< Empty when the record is absent or its read failed.
        RedisFields                 messages;
        std::vector<std::string>    qos2;
    };

    /**
     * @brief Read a node's sessions back in batches: one MGET for the records, the hash reads
     *        queued so the connection pipelines them, one wait per batch - the shape the
     *        restore has always used, at 60,000 sessions worth of round trips saved.
     * @param batchSize       How many sessions one batch fetches for.
     */
    [[nodiscard]] std::vector<SessionBatch> loadNodeSessions(const SRedisLane& lane,
                                                             std::string_view nodeId,
                                                             size_t batchSize = 2048) const;

    // ---------------------------------------------------------------------
    // Delivery records
    // ---------------------------------------------------------------------

    /**
     * @brief Queue one delivery record's write into its session's message hash.
     * @param done            Runs when Redis has answered; false when the write failed.
     */
    void storeDeliveryAsync(const SRedisLane& lane, std::string_view key, std::string_view field,
                            const sptk::Buffer& record, const std::function<void(bool)>& done) const;

    /**
     * @brief Queue one delivery record's removal from its session's message hash.
     * @param done            Runs with the number of fields removed.
     */
    void removeDeliveryAsync(const SRedisLane& lane, std::string_view key, std::string_view field,
                             const std::function<void(size_t)>& done) const;

    /**
     * @brief Queue the mark of one inbound QoS 2 packet id as received.
     */
    void markQos2ReceivedAsync(const SRedisLane& lane, std::string_view clientId,
                               const std::string& messageId) const;

    /**
     * @brief Queue the removal of one inbound QoS 2 packet id.
     */
    void clearQos2ReceivedAsync(const SRedisLane& lane, std::string_view clientId,
                                const std::string& messageId) const;

    // ---------------------------------------------------------------------
    // Retained messages
    // ---------------------------------------------------------------------

    /**
     * @brief Read a node's retained messages back, synchronously on the lane.
     */
    [[nodiscard]] RedisFields loadRetained(const SRedisLane& lane, std::string_view nodeId) const;

    /**
     * @brief Queue one topic's retained message write.
     */
    void storeRetainedAsync(const SRedisLane& lane, std::string_view nodeId,
                            std::string_view topic, const sptk::Buffer& record) const;

    /**
     * @brief Queue one topic's retained message removal.
     */
    void clearRetainedAsync(const SRedisLane& lane, std::string_view nodeId,
                            std::string_view topic) const;

    // ---------------------------------------------------------------------
    // Scripts
    // ---------------------------------------------------------------------

    /**
     * @brief SCRIPT LOAD on the lane, for a writer that will then EVALSHA on the same connection.
     */
    void loadScript(const SRedisLane& lane, RedisScript script) const;

    /**
     * @brief EVAL the script on the lane with the given keys and arguments; returns the first
     *        reply element.
     */
    [[nodiscard]] sptk::Variant evalScript(const SRedisLane& lane, RedisScript script,
                                           const std::vector<std::string>& keys,
                                           const std::vector<std::string>& args) const;

    /**
     * @brief EVAL the script on the lane and return every reply element (a Lua table flattens
     *        into this vector, as the Redis client delivers it).
     */
    [[nodiscard]] std::vector<sptk::Variant> evalScriptResults(const SRedisLane& lane, RedisScript script,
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
     * @brief EVALSHA the script on the lane and return every reply element.
     */
    [[nodiscard]] std::vector<sptk::Variant> evalScriptShaResults(const SRedisLane& lane, RedisScript script,
                                                                  const std::vector<std::string>& keys,
                                                                  const std::vector<std::string>& args) const;

    /**
     * @brief WAITAOF on the lane: block until the local fsync (and replica acks) are confirmed.
     * @return True when Redis confirmed the requested local fsync count.
     */
    [[nodiscard]] bool waitAof(const SRedisLane& lane, int local, int replicas,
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
     * @brief The statistics figures, read on one dedicated lane: a synchronous command on a pool
     *        connection would share its socket with queued async writes and could read another
     *        command's reply. Each figure has its own try, and a failed connection is discarded
     *        before the next figure.
     */
    [[nodiscard]] Statistics statistics() const;

    /// CONFIG GET one setting; throws when Redis does not answer it.
    [[nodiscard]] std::string configGet(const SRedisLane& lane, const std::string& name) const;

    /// CONFIG SET one setting; throws when Redis refuses it.
    void configSet(const SRedisLane& lane, const std::string& name, const std::string& value) const;

    /// CONFIG REWRITE; throws when Redis refuses it.
    void configRewrite(const SRedisLane& lane) const;

    /// Read appendonly and appendfsync from a writable primary at the configured URL.
    [[nodiscard]] AofSettings readAofSettings(const sptk::URL& url) const;

    /// Prove CONFIG SET and CONFIG REWRITE are permitted without changing behavior.
    void validateAofWritable(const sptk::URL& url, const AofSettings& current) const;

    /// Apply the AOF settings for the selected mode, verify and wait for fsync; returns previous.
    [[nodiscard]] AofSettings configureAof(const sptk::URL& url, bool durable) const;

    /// Put the previous AOF settings back and verify them.
    void restoreAof(const sptk::URL& url, const AofSettings& previous) const;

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
    std::string        m_sessionNamespace; ///< Used when m_server is null (offline tools).
    bool               m_cleanStart {false}; ///< If true then clean the database upon the connecting.
    std::atomic_bool   m_connected {false};  ///< connect() completed while this facade has been open.

    /// persistence.max_redis_connections of them, shared round-robin rather than one per thread:
    /// fewer connections carry more commands per write, and Redis spends its time on commands
    /// rather than on reading sockets. Two measured best at 50K persistent messages/s - one was
    /// slower, and more spread the same load thinner.
    mutable std::vector<SRedisLane> m_sharedLanes;
    mutable std::atomic_size_t      m_nextSharedConnection {0};

    /// The clock's own connection - Storage used to hold it (m_redis) - kept off the pool: a
    /// synchronous TIME on a pool socket would share it with the async writes queued there.
    mutable std::mutex    m_clockMutex;
    mutable SRedisLane    m_clockLane;

    /// The serialised durable writer's lane: SCRIPT LOAD state stays warm on this connection and
    /// WAITAOF runs on the same one.
    mutable std::mutex    m_durableMutex;
    SRedisLane            m_durableLane;

    [[nodiscard]] SRedisLane makeConnectionAt(const sptk::URL& url,
                                              std::chrono::milliseconds readTimeout,
                                              std::chrono::milliseconds connectTimeout) const;
    [[nodiscard]] std::string sessionKeyNamespace() const;
    void clear() const;

    [[nodiscard]] AofSettings readAofSettings(const SRedisLane& lane) const;
    void restoreAof(const SRedisLane& lane, const AofSettings& previous) const;
    void waitForAof(const SRedisLane& lane) const;
};

using SRedisStorage = std::shared_ptr<RedisStorage>;

} // namespace xmq