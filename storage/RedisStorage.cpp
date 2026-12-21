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

#include "RedisStorage.h"
#include "common/RedisCredentials.h"
#include "RedisKeys.h"

#include "MessageDeliveryPacker.h"
#include "server/ClientSession/ClientSession.h"
#include "server/Cluster/NodeIdentity.h"
#include "server/MessageDelivery.h"
#include "server/Server.h"

#include <sptk5/net/RedisCommand.h>

#include <openssl/sha.h>

#include <ranges>
#include <sptk5/net/Host.h>

using namespace std;
using namespace sptk;
using namespace xmq;

RedisStorage::RedisStorage(URL redisUrl, Server* server, const size_t connectionPoolSize, const bool cleanStart)
    : m_redisUrl(redisConnectionUrl(redisUrl))
    , m_server(server)
    , m_cleanStart(cleanStart)
    , m_sharedConnections(max<size_t>(connectionPoolSize, 1))
{
}

RedisStorage::~RedisStorage()
{
    disconnect();
}

void RedisStorage::connect() const
{
    const scoped_lock lock(m_mutex);
    if (m_cleanStart)
    {
        clear();
    }
    (void) storageIdentity();
}

bool RedisStorage::waitForWrites(const chrono::milliseconds timeout) const
{
    vector<SRedisConnect> connections;
    {
        const scoped_lock lock(m_mutex);
        connections = m_sharedConnections;
    }
    bool finished = true;
    for (const auto& connection: connections)
    {
        if (connection && connection->isConnected() && !connection->waitForAsyncCompletion(timeout))
        {
            finished = false;
        }
    }
    return finished;
}

void RedisStorage::disconnect() const
{
    const scoped_lock lock(m_mutex);
    for (const auto& redisConnection: m_sharedConnections)
    {
        if (redisConnection)
        {
            redisConnection->disconnect();
        }
    }
}

void RedisStorage::clear() const
{
    const auto redisConnection = make_shared<RedisConnect>();
    redisConnection->connect(m_redisUrl);

    // Clean start drops THIS node's persisted state only - never FLUSHDB.
    clearNodeState(m_server->getNodeName());
}

SRedisConnect RedisStorage::getRedis() const
{
    const auto index = m_nextSharedConnection++ % m_sharedConnections.size();
    const scoped_lock lock(m_mutex);
    auto& connection = m_sharedConnections[index];
    if (!connection)
    {
        connection = makeConnection();
    }
    return connection;
}

SRedisConnect RedisStorage::connection()
{
    return getRedis();
}

SRedisConnect RedisStorage::makeConnection() const
{
    return makeConnectionAt(m_redisUrl, {}, {});
}

SRedisConnect RedisStorage::makeConnectionAt(const URL&              url,
                                             const chrono::milliseconds readTimeout,
                                             const chrono::milliseconds connectTimeout) const
{
    auto redisConnect = make_shared<RedisConnect>();

    // Asynchronous writes report failures here and nowhere else - without a handler a session
    // that failed to persist would be silently lost. The connect path queues its writes rather
    // than waiting for them (see PersistentClientSession::initSession), which is what makes this
    // handler load-bearing rather than decorative.
    redisConnect->setAsyncErrorHandler(
        [server = m_server](const Exception& exception)
        {
            if (server != nullptr)
            {
                server->logMessage(LogSubject::SessionErrors, LogPriority::Error,
                                   format("Asynchronous session write failed: {}.", exception.what()));
            }
        });
    if (readTimeout.count() > 0)
    {
        redisConnect->setReadTimeout(readTimeout);
    }
    redisConnect->connect(url);
    (void) connectTimeout; // The URL's own connect_timeout names it when given; see RedisConnect.
    return redisConnect;
}

std::string RedisStorage::sessionMessagesHash(const SClientSession& session)
{
    return format("session_{}_messages", session->getClientId());
}

// ---------------------------------------------------------------------------
// Lifecycle and identity
// ---------------------------------------------------------------------------

SRedisLane RedisStorage::sharedLane() const
{
    return SRedisLane(new RedisLane(getRedis(), false));
}

SRedisLane RedisStorage::dedicatedLane(const chrono::milliseconds readTimeout,
                                       const chrono::milliseconds connectTimeout) const
{
    return SRedisLane(new RedisLane(makeConnectionAt(m_redisUrl, readTimeout, connectTimeout), true));
}

SRedisLane RedisStorage::dedicatedLaneAt(const URL&                   url,
                                         const chrono::milliseconds   readTimeout,
                                         const chrono::milliseconds   connectTimeout) const
{
    return SRedisLane(new RedisLane(makeConnectionAt(redisConnectionUrl(url), readTimeout, connectTimeout), true));
}

DateTime RedisStorage::now() const
{
    try
    {
        const RedisCommand command("TIME");
        vector<Variant>    results;
        const auto         lane = sharedLane();
        lane->m_connection->executeCommand(command, results);

        // TIME answers with two values: whole seconds since the epoch, and microseconds elapsed
        // within that second.
        constexpr size_t expectedResultCount = 2;
        if (results.size() < expectedResultCount)
        {
            return DateTime();
        }

        const auto sinceEpoch = chrono::seconds(results[0].asInt64()) + chrono::microseconds(results[1].asInt64());

        return DateTime(chrono::duration_cast<DateTime::duration>(sinceEpoch));
    }
    catch (const Exception&)
    {
        // Callers treat an epoch result as "unavailable" and keep using what they had.
        return DateTime();
    }
}

string RedisStorage::storageIdentity(const bool clusterIdentity) const
{
    // One dedicated connection per call: initialization is rare, and a Lua script on the pool
    // would sit between async session writes on a socket that must not carry a synchronous one.
    const auto lane = dedicatedLane();
    const auto key = clusterIdentity ? redis::clusterId() : redis::storageId();
    const auto value = evalScript(lane, RedisScript::StorageIdentity, {key}, {cluster::NodeIdentity::generate()});
    const auto  id = value.isNull() ? string() : string(value.asString().c_str());
    if (!cluster::NodeIdentity::isGuid(id))
    {
        throw Exception("Redis returned an invalid storage identity.");
    }
    return id;
}

void RedisStorage::clearNodeState(const string& nodeName, const string& sessionNamespace) const
{
    const string nodeSessionsKey = redis::nodeSessions(sessionNamespace, nodeName);

    // One dedicated connection: the batched deletes below are synchronous, and the pool's
    // connections carry queued async writes.
    const auto lane = dedicatedLane();
    auto&      redis = *lane->m_connection;

    // Delete in batches: one command per session costs a round trip each, and a single
    // command naming a million keys is its own problem.
    constexpr size_t         batchSize = 1000;
    std::vector<std::string> keys;
    keys.reserve(batchSize * 2 + 1);

    for (const auto& clientId: redis.getSetMembers(nodeSessionsKey))
    {
        keys.push_back(redis::session(sessionNamespace, clientId));
        keys.push_back(redis::sessionMessages(sessionNamespace, clientId));
        if (keys.size() >= batchSize * 2)
        {
            (void) redis.deleteKeys(keys);
            keys.clear();
        }
    }

    keys.push_back(nodeSessionsKey);

    // Retained messages belong to this node's persisted state as much as its sessions do.
    keys.push_back(redis::nodeRetained(sessionNamespace, nodeName));

    (void) redis.deleteKeys(keys);
}

// ---------------------------------------------------------------------------
// Scripts
// ---------------------------------------------------------------------------

void RedisStorage::loadScript(const SRedisLane& lane, const RedisScript script) const
{
    RedisCommand command("SCRIPT", "LOAD");
    command.emplace_back(redisScript(script).body);
    vector<Variant> results;
    lane->m_connection->executeCommand(command, results);
    if (results.size() != 1 || results[0].isNull())
    {
        throw Exception("Redis returned an invalid SCRIPT LOAD response");
    }
}

Variant RedisStorage::evalScript(const SRedisLane&              lane,
                                 const RedisScript              script,
                                 const vector<string>&          keys,
                                 const vector<string>&          args) const
{
    RedisCommand command("EVAL", redisScript(script).body);
    command.emplace_back(to_string(keys.size()));
    command.emplace_back(keys);
    command.emplace_back(args);
    vector<Variant> results;
    lane->m_connection->executeCommand(command, results);
    return results.empty() ? Variant() : results.front();
}

/// SHA1 of a script body, hex-encoded the way Redis names scripts. EVALSHA takes the name the
/// server gave SCRIPT LOAD - a digest, not the body.
static string scriptSha(const string& body)
{
    unsigned char digest[SHA_DIGEST_LENGTH];
    SHA1(reinterpret_cast<const unsigned char*>(body.data()), body.size(), digest);
    static constexpr char digits[] = "0123456789abcdef";
    string            sha(SHA_DIGEST_LENGTH * 2, '0');
    for (size_t index = 0; index < SHA_DIGEST_LENGTH; index++)
    {
        sha[2 * index] = digits[digest[index] >> 4];
        sha[2 * index + 1] = digits[digest[index] & 0x0F];
    }
    return sha;
}

Variant RedisStorage::evalScriptSha(const SRedisLane&           lane,
                                    const RedisScript           script,
                                    const vector<string>&       keys,
                                    const vector<string>&       args) const
{
    RedisCommand command("EVALSHA", scriptSha(string(redisScript(script).body)));
    command.emplace_back(to_string(keys.size()));
    command.emplace_back(keys);
    command.emplace_back(args);
    vector<Variant> results;
    lane->m_connection->executeCommand(command, results);
    return results.empty() ? Variant() : results.front();
}

void RedisStorage::waitAof(const SRedisLane& lane, const int local, const int replicas,
                           const chrono::milliseconds timeout) const
{
    RedisCommand command("WAITAOF", to_string(local));
    command.emplace_back(to_string(replicas));
    command.emplace_back(to_string(timeout.count()));
    vector<Variant> results;
    lane->m_connection->executeCommand(command, results);
}

void RedisStorage::discard(const SRedisLane& lane) const
{
    if (lane && lane->m_connection)
    {
        lane->m_connection->disconnect();
    }
}

// ---------------------------------------------------------------------------
// Statistics and admin
// ---------------------------------------------------------------------------

RedisStorage::Statistics RedisStorage::statistics() const
{
    Statistics stats;

    // The connection state of the pool itself, then each figure on its own dedicated lane: a
    // synchronous INFO or DBSIZE on a pool connection shares its socket with queued async
    // session writes and can read another command's reply.
    {
        const scoped_lock lock(m_mutex);
        stats.connected = ranges::any_of(m_sharedConnections,
                                         [](const auto& connection)
                                         {
                                             return connection && connection->isConnected();
                                         });
    }
    if (!stats.connected)
    {
        return stats;
    }

    try
    {
        const auto lane = dedicatedLane();
        vector<Variant> keyCount;
        lane->m_connection->executeCommand(RedisCommand("DBSIZE"), keyCount);
        if (!keyCount.empty())
        {
            stats.keys = keyCount.front().asInteger();
        }
    }
    catch (const Exception&)
    {
        // Left unset, and shown as unknown.
    }

    try
    {
        const auto lane = dedicatedLane();
        vector<Variant> results;
        lane->m_connection->executeCommand(RedisCommand("INFO", "memory"), results);
        if (!results.empty())
        {
            const auto info = results.front().asString();
            // INFO answers with a RESP3 verbatim string, which the Redis client does not
            // currently parse, so the figures stay unknown until it does.
            const auto used = info.find("\nused_memory:");
            if (used != string::npos)
            {
                stats.usedMemory = strtoull(info.c_str() + used + 13, nullptr, 10);
            }
            const auto peak = info.find("\nused_memory_peak:");
            if (peak != string::npos)
            {
                stats.usedMemoryPeak = strtoull(info.c_str() + peak + 18, nullptr, 10);
            }
        }
    }
    catch (const Exception&)
    {
        // Memory use stays unknown.
    }

    try
    {
        const auto lane = dedicatedLane();
        stats.dataDirectory = configGet(lane, "dir");
    }
    catch (const Exception&)
    {
        // Unknown; the panel leaves the disk figures out.
    }

    return stats;
}

string RedisStorage::configGet(const SRedisLane& lane, const string& name) const
{
    RedisCommand command("CONFIG", "GET");
    command.emplace_back(name);
    vector<Variant> results;
    lane->m_connection->executeCommand(command, results);
    for (size_t index = 0; index + 1 < results.size(); index += 2)
    {
        if (results[index].asString() == name)
        {
            return results[index + 1].asString().c_str();
        }
    }
    throw Exception("Redis did not return CONFIG GET " + name + ".");
}

void RedisStorage::configSet(const SRedisLane& lane, const string& name, const string& value) const
{
    RedisCommand command("CONFIG", "SET");
    command.emplace_back(name);
    command.emplace_back(value);
    vector<Variant> result;
    lane->m_connection->executeCommand(command, result);
    if (result.size() != 1 || result[0].asString() != "OK")
    {
        throw Exception("Redis refused CONFIG SET " + name + ".");
    }
}

void RedisStorage::configRewrite(const SRedisLane& lane) const
{
    vector<Variant> result;
    lane->m_connection->executeCommand(RedisCommand("CONFIG", "REWRITE"), result);
    if (result.size() != 1 || result[0].asString() != "OK")
    {
        throw Exception("Redis refused CONFIG REWRITE; it must run with a writable configuration file.");
    }
}

void RedisStorage::probeReachable(const string& host, const uint16_t port, const string& user,
                                  const string& password, const int database)
{
    // Really connected to, not merely reached: RedisConnect speaks the protocol and comes back
    // with the server's own description, so something else listening on the port is caught too.
    RedisConnect probe;
    probe.setReadTimeout(chrono::milliseconds(1500));
    (void) probe.connect(host, port, user, password, to_string(database), chrono::milliseconds(1500));
    probe.disconnect();
}