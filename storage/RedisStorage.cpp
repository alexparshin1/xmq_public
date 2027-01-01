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
#include "Storage.h"
#include "common/RedisCredentials.h"
#include "RedisKeys.h"

#include "server/Cluster/NodeIdentity.h"
#include "server/Server.h"

#include <sptk5/net/RedisCommand.h>

#include <openssl/sha.h>

#include <atomic>
#include <ranges>
#include <sptk5/net/Host.h>

using namespace std;
using namespace sptk;
using namespace xmq;

namespace {

struct ResolvedRecord
{
    enum class Form
    {
        String,
        Hash,
        Set
    };

    Form              form {Form::String};
    string            key;          ///< Physical Redis key (or hash/set key).
    string            field;        ///< Hash field or set member.
    string            orderingKey;  ///< All writes of one session/node share one lane.
};

string recordKindName(const RecordKind kind)
{
    switch (kind)
    {
        case RecordKind::Session: return "session";
        case RecordKind::SessionMessage: return "session message";
        case RecordKind::SessionQos2: return "session qos2";
        case RecordKind::SessionOwner: return "session owner";
        case RecordKind::NodeSession: return "node session";
        case RecordKind::Retained: return "retained";
        case RecordKind::NodeRecord: return "node record";
        case RecordKind::RawString: return "raw string";
        case RecordKind::RawHash: return "raw hash";
        case RecordKind::RawSet: return "raw set";
    }
    return "unknown";
}

void expectParts(const storage::ParsedRecordKey& parsed, const size_t expected)
{
    if (parsed.parts.size() != expected)
    {
        throw Exception(format("Storage record key for {} has {} part(s), expected {}.",
                               recordKindName(parsed.kind), parsed.parts.size(), expected));
    }
}

ResolvedRecord resolveRecordKey(const RecordKey& recordKey, const string& ns)
{
    const auto parsed = storage::parseKey(recordKey);
    switch (parsed.kind)
    {
        case RecordKind::Session:
            expectParts(parsed, 1);
            return {ResolvedRecord::Form::String, redis::session(ns, parsed.parts[0]), {},
                    redis::session(ns, parsed.parts[0])};
        case RecordKind::SessionMessage:
            expectParts(parsed, 2);
            return {ResolvedRecord::Form::Hash, redis::sessionMessages(ns, parsed.parts[0]), parsed.parts[1],
                    redis::session(ns, parsed.parts[0])};
        case RecordKind::SessionQos2:
            expectParts(parsed, 2);
            return {ResolvedRecord::Form::Hash, redis::sessionQos2(ns, parsed.parts[0]), parsed.parts[1],
                    redis::session(ns, parsed.parts[0])};
        case RecordKind::SessionOwner:
            expectParts(parsed, 1);
            return {ResolvedRecord::Form::String, redis::sessionOwner(ns, parsed.parts[0]), {},
                    redis::session(ns, parsed.parts[0])};
        case RecordKind::NodeSession:
            expectParts(parsed, 2);
            return {ResolvedRecord::Form::Set, redis::nodeSessions(ns, parsed.parts[0]), parsed.parts[1],
                    redis::session(ns, parsed.parts[1])};
        case RecordKind::Retained:
            expectParts(parsed, 2);
            return {ResolvedRecord::Form::Hash, redis::nodeRetained(ns, parsed.parts[0]), parsed.parts[1],
                    redis::nodeRetained(ns, parsed.parts[0])};
        case RecordKind::NodeRecord:
            expectParts(parsed, 1);
            return {ResolvedRecord::Form::String, redis::nodeRecord(parsed.parts[0]), {},
                    redis::nodeRecord(parsed.parts[0])};
        case RecordKind::RawString:
            expectParts(parsed, 1);
            return {ResolvedRecord::Form::String, parsed.parts[0], {}, parsed.parts[0]};
        case RecordKind::RawHash:
            expectParts(parsed, 2);
            return {ResolvedRecord::Form::Hash, parsed.parts[0], parsed.parts[1], parsed.parts[0]};
        case RecordKind::RawSet:
            expectParts(parsed, 2);
            return {ResolvedRecord::Form::Set, parsed.parts[0], parsed.parts[1], parsed.parts[0]};
    }
    throw Exception("Storage record key has an unknown record kind.");
}

optional<RecordData> optionalRecordData(const Variant& value)
{
    if (value.isNull())
    {
        return nullopt;
    }
    const auto buffer = value.asBuffer();
    return RecordData(buffer.c_str(), buffer.bytes());
}

RecordData copyRecordData(const Variant& value)
{
    const auto buffer = value.asBuffer();
    return RecordData(buffer.c_str(), buffer.bytes());
}

string removePrefix(const string& value, const string& prefix)
{
    return value.starts_with(prefix) ? value.substr(prefix.size()) : value;
}

string betweenPrefixAndSuffix(const string& value, const string& prefix, const string& suffix)
{
    auto middle = removePrefix(value, prefix);
    if (middle.ends_with(suffix))
    {
        middle.resize(middle.size() - suffix.size());
    }
    return middle;
}

} // namespace

RedisStorage::RedisStorage(URL redisUrl, Server* server, const size_t connectionPoolSize, const bool cleanStart)
    : m_redisUrl(redisConnectionUrl(redisUrl))
    , m_server(server)
    , m_cleanStart(cleanStart)
    , m_sharedLanes(max<size_t>(connectionPoolSize, 1))
{
}

RedisStorage::~RedisStorage()
{
    disconnect();
}

void RedisStorage::connect()
{
    const scoped_lock lock(m_mutex);
    if (m_cleanStart)
    {
        clear();
    }
    (void) storageIdentity();
    m_connected = true;
}

void RedisStorage::initialize(const bool cleanStart)
{
    m_cleanStart = cleanStart;
    if (cleanStart && isConnected())
    {
        clear();
    }
}

bool RedisStorage::waitForWrites(const chrono::milliseconds timeout) const
{
    vector<SRedisLane> lanes;
    {
        const scoped_lock lock(m_mutex);
        lanes = m_sharedLanes;
    }
    bool finished = true;
    for (const auto& lane: lanes)
    {
        if (lane && lane->m_connection && lane->m_connection->isConnected() &&
            !lane->m_connection->waitForAsyncCompletion(timeout))
        {
            finished = false;
        }
    }
    return finished;
}

void RedisStorage::disconnect()
{
    m_connected = false;
    {
        const scoped_lock lock(m_mutex);
        for (const auto& lane: m_sharedLanes)
        {
            if (lane && lane->m_connection)
            {
                lane->m_connection->disconnect();
            }
        }
    }
    {
        const scoped_lock lock(m_clockMutex);
        if (m_clockLane && m_clockLane->m_connection)
        {
            m_clockLane->m_connection->disconnect();
        }
        m_clockLane.reset();
    }
    {
        const scoped_lock lock(m_durableMutex);
        m_durableLane.reset();
    }
}

void RedisStorage::clear() const
{
    // Clean start drops THIS node's persisted state only - never FLUSHDB. See
    // RedisStorage::clearNodeState().
    clearNodeState(m_server->getNodeName());
}

bool RedisStorage::isConnected() const
{
    if (m_connected.load())
    {
        return true;
    }
    const scoped_lock lock(m_mutex);
    return ranges::any_of(m_sharedLanes,
                          [](const auto& lane)
                          {
                              return lane && lane->m_connection && lane->m_connection->isConnected();
                          });
}

bool RedisStorage::isConnected(const SRedisLane& lane) const
{
    return lane && lane->m_connection && lane->m_connection->isConnected();
}

SRedisLane RedisStorage::makeConnectionAt(const URL&              url,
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
    else if (url.params().has("read_timeout"))
    {
        redisConnect->setReadTimeout(chrono::seconds(url.params().get("read_timeout").toInt()));
    }
    auto effectiveConnectTimeout = chrono::milliseconds(0);
    if (url.params().has("connect_timeout"))
    {
        effectiveConnectTimeout = chrono::seconds(url.params().get("connect_timeout").toInt());
    }
    // A timeout the caller names is kept when it is shorter than the URL's own: a step or a
    // probe must not outlast its window because the configured endpoint names a longer one.
    if (connectTimeout.count() > 0 &&
        (effectiveConnectTimeout.count() == 0 || connectTimeout < effectiveConnectTimeout))
    {
        effectiveConnectTimeout = connectTimeout;
    }
    const auto& [host, port] = url.hostAndPort();
    redisConnect->connect(host, port, url.username(), url.password(), url.path(), effectiveConnectTimeout);
    return SRedisLane(new RedisLane(redisConnect, true));
}

// ---------------------------------------------------------------------------
// Lifecycle and identity
// ---------------------------------------------------------------------------

SRedisLane RedisStorage::sharedLane() const
{
    const auto index = m_nextSharedConnection++ % m_sharedLanes.size();
    const scoped_lock lock(m_mutex);
    auto& lane = m_sharedLanes[index];
    if (!lane)
    {
        lane = makeConnectionAt(m_redisUrl, {}, {});
    }
    return lane;
}

SRedisLane RedisStorage::sharedLaneFor(const string_view orderingKey) const
{
    const auto index = std::hash<string_view>{}(orderingKey) % m_sharedLanes.size();
    const scoped_lock lock(m_mutex);
    auto& lane = m_sharedLanes[index];
    if (!lane)
    {
        lane = makeConnectionAt(m_redisUrl, {}, {});
    }
    return lane;
}

string RedisStorage::sessionKeyNamespace() const
{
    if (m_server != nullptr)
    {
        if (const auto storage = m_server->getStorage())
        {
            return storage->sessionNamespace();
        }
    }
    return m_sessionNamespace;
}

SRedisLane RedisStorage::dedicatedLane(const chrono::milliseconds readTimeout,
                                       const chrono::milliseconds connectTimeout) const
{
    return makeConnectionAt(m_redisUrl, readTimeout, connectTimeout);
}

SRedisLane RedisStorage::dedicatedLaneAt(const URL&                   url,
                                         const chrono::milliseconds   readTimeout,
                                         const chrono::milliseconds   connectTimeout) const
{
    return makeConnectionAt(redisConnectionUrl(url), readTimeout, connectTimeout);
}

DateTime RedisStorage::now() const
{
    try
    {
        SRedisLane lane;
        {
            const scoped_lock lock(m_clockMutex);
            if (!m_clockLane)
            {
                m_clockLane = makeConnectionAt(m_redisUrl, {}, {});
            }
            lane = m_clockLane;
        }
        auto& connection = *lane->m_connection;
        if (!connection.isConnected())
        {
            return DateTime();
        }

        const RedisCommand command("TIME");
        vector<Variant>    results;
        connection.executeCommand(command, results);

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

// ---------------------------------------------------------------------------
// StorageBackend record contract
// ---------------------------------------------------------------------------

void RedisStorage::get(const RecordKey& key, const RecordCallback& done)
{
    const auto target = resolveRecordKey(key, sessionKeyNamespace());
    const auto lane = sharedLaneFor(target.orderingKey);
    auto&      redis = *lane->m_connection;

    switch (target.form)
    {
        case ResolvedRecord::Form::String:
            redis.getValueAsync(target.key,
                                [done](const Variant& value)
                                {
                                    if (done)
                                    {
                                        done(optionalRecordData(value));
                                    }
                                });
            break;
        case ResolvedRecord::Form::Hash:
            redis.getHashValueAsync(target.key, target.field,
                                    [done](const Variant& value)
                                    {
                                        if (done)
                                        {
                                            done(optionalRecordData(value));
                                        }
                                    });
            break;
        case ResolvedRecord::Form::Set:
            redis.isSetMemberAsync(target.key, target.field,
                                   [done](const bool present)
                                   {
                                       if (done)
                                       {
                                           done(present ? optional<RecordData>(RecordData()) : nullopt);
                                       }
                                   });
            break;
    }
}

void RedisStorage::put(const RecordKey& key, const RecordData& record, const Completion& done)
{
    const auto target = resolveRecordKey(key, sessionKeyNamespace());
    const auto lane = sharedLaneFor(target.orderingKey);
    auto&      redis = *lane->m_connection;

    switch (target.form)
    {
        case ResolvedRecord::Form::String:
            redis.setValueAsync(target.key, Variant(record), done);
            break;
        case ResolvedRecord::Form::Hash:
            redis.setHashValueAsync(target.key, target.field, Variant(record), done);
            break;
        case ResolvedRecord::Form::Set:
            redis.addSetMembersAsync(target.key, {target.field},
                                     [done](size_t)
                                     {
                                         if (done)
                                         {
                                             done();
                                         }
                                     });
            break;
    }
}

void RedisStorage::erase(const RecordKey& key, const Completion& done)
{
    const auto target = resolveRecordKey(key, sessionKeyNamespace());
    const auto lane = sharedLaneFor(target.orderingKey);
    auto&      redis = *lane->m_connection;

    switch (target.form)
    {
        case ResolvedRecord::Form::String:
            redis.deleteKeysAsync({target.key},
                                  [done](size_t)
                                  {
                                      if (done)
                                      {
                                          done();
                                      }
                                  });
            break;
        case ResolvedRecord::Form::Hash:
            redis.deleteHashKeysAsync(target.key, {target.field}, done);
            break;
        case ResolvedRecord::Form::Set:
            redis.deleteSetMembersAsync(target.key, {target.field},
                                        [done](size_t)
                                        {
                                            if (done)
                                            {
                                                done();
                                            }
                                        });
            break;
    }
}

void RedisStorage::writeBatch(const span<const BatchItem> batch, const Completion& done)
{
    if (batch.empty())
    {
        if (done)
        {
            done();
        }
        return;
    }

    const string ns = sessionKeyNamespace();
    vector<ResolvedRecord> targets;
    targets.reserve(batch.size());
    for (const auto& item: batch)
    {
        targets.push_back(resolveRecordKey(item.key, ns));
    }

    auto       remaining = make_shared<atomic<size_t>>(batch.size());
    const auto complete = [remaining, done]
    {
        if (remaining->fetch_sub(1) == 1 && done)
        {
            done();
        }
    };

    for (size_t index = 0; index < batch.size(); ++index)
    {
        const auto& target = targets[index];
        const auto& record = batch[index].record;
        const auto  lane = sharedLaneFor(target.orderingKey);
        auto&       redis = *lane->m_connection;
        switch (target.form)
        {
            case ResolvedRecord::Form::String:
                redis.setValueAsync(target.key, Variant(record), complete);
                break;
            case ResolvedRecord::Form::Hash:
                redis.setHashValueAsync(target.key, target.field, Variant(record), complete);
                break;
            case ResolvedRecord::Form::Set:
                redis.addSetMembersAsync(target.key, {target.field},
                                         [complete](size_t)
                                         {
                                             complete();
                                         });
                break;
        }
    }
}

void RedisStorage::eraseBatch(const span<const RecordKey> keys, const Completion& done)
{
    if (keys.empty())
    {
        if (done)
        {
            done();
        }
        return;
    }

    const string ns = sessionKeyNamespace();
    vector<ResolvedRecord> targets;
    targets.reserve(keys.size());
    for (const auto& key: keys)
    {
        targets.push_back(resolveRecordKey(key, ns));
    }

    auto       remaining = make_shared<atomic<size_t>>(keys.size());
    const auto complete = [remaining, done]
    {
        if (remaining->fetch_sub(1) == 1 && done)
        {
            done();
        }
    };

    for (const auto& target: targets)
    {
        const auto lane = sharedLaneFor(target.orderingKey);
        auto&      redis = *lane->m_connection;
        switch (target.form)
        {
            case ResolvedRecord::Form::String:
                redis.deleteKeysAsync({target.key},
                                      [complete](size_t)
                                      {
                                          complete();
                                      });
                break;
            case ResolvedRecord::Form::Hash:
                redis.deleteHashKeysAsync(target.key, {target.field}, complete);
                break;
            case ResolvedRecord::Form::Set:
                redis.deleteSetMembersAsync(target.key, {target.field},
                                            [complete](size_t)
                                            {
                                                complete();
                                            });
                break;
        }
    }
}

void RedisStorage::prepareDurable()
{
    const scoped_lock lock(m_durableMutex);
    if (m_durableLane)
    {
        return;
    }

    // Same timeout the old standalone ReliableMessageStore connection used, and the script cache
    // stays warm on this lane for the life of the storage.
    auto lane = dedicatedLane(chrono::seconds(6));
    if (!waitAof(lane, 1, 0, chrono::milliseconds(5000)))
    {
        throw Exception("Reliable message store: local AOF fsync was not confirmed");
    }
    loadScript(lane, RedisScript::ReliableCommit);
    m_durableLane = std::move(lane);
}

void RedisStorage::applyBatch(const span<const BatchOperation> operations)
{
    if (operations.empty())
    {
        return;
    }

    const scoped_lock lock(m_durableMutex);
    if (!m_durableLane)
    {
        throw Exception("Reliable message store: durable storage was not prepared.");
    }

    const string ns = sessionKeyNamespace();
    vector<string> keys;
    vector<string> arguments;
    keys.reserve(operations.size());
    arguments.reserve(operations.size() * 3);
    for (const auto& operation: operations)
    {
        const auto target = resolveRecordKey(operation.key, ns);
        string     kind;
        string     field;
        string     value;
        if (operation.kind == BatchOperation::Kind::Put)
        {
            switch (target.form)
            {
                case ResolvedRecord::Form::String:
                    kind = "SET";
                    value.assign(operation.record.c_str(), operation.record.bytes());
                    break;
                case ResolvedRecord::Form::Hash:
                    kind = "HSET";
                    field = target.field;
                    value.assign(operation.record.c_str(), operation.record.bytes());
                    break;
                case ResolvedRecord::Form::Set:
                    kind = "SADD";
                    field = target.field;
                    break;
            }
        }
        else
        {
            if (target.form != ResolvedRecord::Form::Hash)
            {
                throw Exception("Reliable durable batch cannot erase a record of this kind.");
            }
            kind = "HDEL";
            field = target.field;
        }
        keys.push_back(target.key);
        arguments.push_back(kind);
        arguments.push_back(field);
        arguments.push_back(value);
    }

    vector<Variant> result;
    try
    {
        result = evalScriptShaResults(m_durableLane, RedisScript::ReliableCommit, keys, arguments);
    }
    catch (const RedisConnectException& error)
    {
        const string message = error.message();
        if (message.compare(0, 9, "NOSCRIPT ") != 0)
        {
            throw;
        }
        loadScript(m_durableLane, RedisScript::ReliableCommit);
        result = evalScriptShaResults(m_durableLane, RedisScript::ReliableCommit, keys, arguments);
    }
    if (result.size() != 1 || result[0].asInt64() != 1)
    {
        throw Exception("Reliable publication batch failed");
    }
}

void RedisStorage::fenceDurable()
{
    const scoped_lock lock(m_durableMutex);
    if (!m_durableLane)
    {
        throw Exception("Reliable message store: durable storage was not prepared.");
    }
    if (!waitAof(m_durableLane, 1, 0, chrono::milliseconds(5000)))
    {
        throw Exception("Reliable message store: local AOF fsync was not confirmed");
    }
}

void RedisStorage::forEach(const string_view keyPrefix,
                           const function<void(const RecordKey&, const RecordData&)>& visit)
{
    const auto parsed = storage::parseKey(keyPrefix);
    const auto ns = sessionKeyNamespace();
    const auto matches = [&keyPrefix](const RecordKey& key)
    {
        return string_view(key).starts_with(keyPrefix);
    };
    const auto lane = sharedLaneFor(keyPrefix);
    auto&      redis = *lane->m_connection;

    const auto visitHash = [&](const RecordKind kind, const string& creator, const string& hashKey)
    {
        for (const auto& [field, value]: redis.getHashValues(hashKey))
        {
            const auto key = storage::key(kind, {creator, field});
            if (matches(key))
            {
                visit(key, copyRecordData(value));
            }
        }
    };

    switch (parsed.kind)
    {
        case RecordKind::Session:
        {
            const auto visitSession = [&](const string& clientId)
            {
                const auto key = storage::key(RecordKind::Session, {clientId});
                if (!matches(key))
                {
                    return;
                }
                const auto value = redis.getValue(redis::session(ns, clientId));
                if (!value.isNull())
                {
                    visit(key, copyRecordData(value));
                }
            };
            if (!parsed.parts.empty())
            {
                visitSession(parsed.parts[0]);
            }
            else
            {
                for (const auto& physical: redis.scan(ns + "session_*", size_t(-1)))
                {
                    const auto relative = removePrefix(physical, ns);
                    if (!relative.starts_with("session_"))
                    {
                        continue;
                    }
                    const auto clientId = relative.substr(8);
                    if (clientId.ends_with("_messages") || clientId.ends_with("_qos2") ||
                        clientId.ends_with("_owner"))
                    {
                        continue;
                    }
                    visitSession(clientId);
                }
            }
            break;
        }
        case RecordKind::SessionOwner:
        {
            const auto visitOwner = [&](const string& clientId)
            {
                const auto key = storage::key(RecordKind::SessionOwner, {clientId});
                if (!matches(key))
                {
                    return;
                }
                const auto value = redis.getValue(redis::sessionOwner(ns, clientId));
                if (!value.isNull())
                {
                    visit(key, copyRecordData(value));
                }
            };
            if (!parsed.parts.empty())
            {
                visitOwner(parsed.parts[0]);
            }
            else
            {
                for (const auto& physical: redis.scan(ns + "session_*_owner", size_t(-1)))
                {
                    const auto relative = removePrefix(physical, ns);
                    if (relative.starts_with("session_") && relative.ends_with("_owner"))
                    {
                        visitOwner(betweenPrefixAndSuffix(relative, "session_", "_owner"));
                    }
                }
            }
            break;
        }
        case RecordKind::SessionMessage:
        {
            const auto visitClient = [&](const string& clientId)
            {
                visitHash(RecordKind::SessionMessage, clientId, redis::sessionMessages(ns, clientId));
            };
            if (!parsed.parts.empty())
            {
                visitClient(parsed.parts[0]);
            }
            else
            {
                for (const auto& physical: redis.scan(ns + "session_*_messages", size_t(-1)))
                {
                    const auto relative = removePrefix(physical, ns);
                    if (relative.starts_with("session_") && relative.ends_with("_messages"))
                    {
                        visitClient(betweenPrefixAndSuffix(relative, "session_", "_messages"));
                    }
                }
            }
            break;
        }
        case RecordKind::SessionQos2:
        {
            const auto visitClient = [&](const string& clientId)
            {
                visitHash(RecordKind::SessionQos2, clientId, redis::sessionQos2(ns, clientId));
            };
            if (!parsed.parts.empty())
            {
                visitClient(parsed.parts[0]);
            }
            else
            {
                for (const auto& physical: redis.scan(ns + "session_*_qos2", size_t(-1)))
                {
                    const auto relative = removePrefix(physical, ns);
                    if (relative.starts_with("session_") && relative.ends_with("_qos2"))
                    {
                        visitClient(betweenPrefixAndSuffix(relative, "session_", "_qos2"));
                    }
                }
            }
            break;
        }
        case RecordKind::NodeSession:
        {
            const auto visitNode = [&](const string& nodeName)
            {
                for (const auto& member: redis.getSetMembers(redis::nodeSessions(ns, nodeName)))
                {
                    const auto key = storage::key(RecordKind::NodeSession, {nodeName, member});
                    if (matches(key))
                    {
                        visit(key, RecordData());
                    }
                }
            };
            if (!parsed.parts.empty())
            {
                visitNode(parsed.parts[0]);
            }
            else
            {
                for (const auto& physical: redis.scan(ns + "node_*_sessions", size_t(-1)))
                {
                    const auto relative = removePrefix(physical, ns);
                    if (relative.starts_with("node_") && relative.ends_with("_sessions"))
                    {
                        visitNode(betweenPrefixAndSuffix(relative, "node_", "_sessions"));
                    }
                }
            }
            break;
        }
        case RecordKind::Retained:
        {
            const auto visitNode = [&](const string& nodeName)
            {
                visitHash(RecordKind::Retained, nodeName, redis::nodeRetained(ns, nodeName));
            };
            if (!parsed.parts.empty())
            {
                visitNode(parsed.parts[0]);
            }
            else
            {
                for (const auto& physical: redis.scan(ns + "node_*_retained", size_t(-1)))
                {
                    const auto relative = removePrefix(physical, ns);
                    if (relative.starts_with("node_") && relative.ends_with("_retained"))
                    {
                        visitNode(betweenPrefixAndSuffix(relative, "node_", "_retained"));
                    }
                }
            }
            break;
        }
        case RecordKind::NodeRecord:
        {
            const auto visitNode = [&](const string& nodeName)
            {
                const auto key = storage::key(RecordKind::NodeRecord, {nodeName});
                if (!matches(key))
                {
                    return;
                }
                const auto value = redis.getValue(redis::nodeRecord(nodeName));
                if (!value.isNull())
                {
                    visit(key, copyRecordData(value));
                }
            };
            if (!parsed.parts.empty())
            {
                visitNode(parsed.parts[0]);
            }
            else
            {
                for (const auto& physical: redis.scan("node_*", size_t(-1)))
                {
                    if (!physical.ends_with("_sessions") && !physical.ends_with("_retained"))
                    {
                        visitNode(removePrefix(physical, "node_"));
                    }
                }
            }
            break;
        }
        case RecordKind::RawString:
        case RecordKind::RawHash:
        case RecordKind::RawSet:
            throw Exception("Storage iteration over raw record keys is not supported.");
    }
}

void RedisStorage::clearNode()
{
    if (m_server == nullptr)
    {
        throw Exception("Storage backend clearNode requires a server node.");
    }
    clearNodeState(m_server->getNodeName(), sessionKeyNamespace());
}

void RedisStorage::clearAll()
{
    const auto lane = dedicatedLane();
    lane->m_connection->flush();
}

RedisStorage::Capabilities RedisStorage::capabilities() const
{
    return {.durable = true, .cluster = true, .maxBatchRecords = 0, .backendClock = true};
}

string RedisStorage::storageIdentity(const bool clusterIdentity) const
{
    // One dedicated connection per call: initialization is rare, and a Lua script on the pool
    // would sit between async session writes on a socket that must not carry a synchronous one.
    const auto lane = dedicatedLane();
    return storageIdentity(lane, clusterIdentity);
}

std::string RedisStorage::storageIdentity(const SRedisLane& lane, const bool clusterIdentity) const
{
    const auto key = clusterIdentity ? redis::clusterId() : redis::storageId();
    const auto value = evalScript(lane, RedisScript::StorageIdentity, {key}, {cluster::NodeIdentity::generate()});
    const auto id = value.isNull() ? string() : string(value.asString().c_str());
    if (!cluster::NodeIdentity::isGuid(id))
    {
        throw Exception("Redis returned an invalid storage identity.");
    }
    return id;
}

std::string RedisStorage::storageIdentityAt(const URL& url, const bool clusterIdentity) const
{
    const auto lane = dedicatedLaneAt(url);
    return storageIdentity(lane, clusterIdentity);
}

void RedisStorage::clearNodeState(const string& nodeName, const string& sessionNamespace) const
{
    // The sessionNamespace already carries its trailing colon (Storage::sessionNamespace()),
    // and the key builders concatenate it verbatim. Node sessions and retained messages take
    // the same namespace, so a standalone node sharing a storage with a cluster clears its own
    // keys and only those.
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

bool RedisStorage::storeNodeRecord(const string_view nodeName, const Buffer& record) const
{
    // Synchronous write on a lane of its own: a pool connection carries queued async writes, and
    // a synchronous command there shares its socket with them. Only an unreachable backend is
    // reported as false; a refused command throws with Redis's own reason for the caller to log.
    SRedisLane lane;
    try
    {
        lane = dedicatedLane();
    }
    catch (const Exception&)
    {
        return false;
    }
    if (!isConnected(lane))
    {
        return false;
    }
    lane->m_connection->setValue(redis::nodeRecord(nodeName), record);
    return true;
}

// ---------------------------------------------------------------------------
// Primitive reads and set operations
// ---------------------------------------------------------------------------

Variant RedisStorage::getValue(const SRedisLane& lane, const string_view key) const
{
    return lane->m_connection->getValue(string(key));
}

Variant RedisStorage::getHashValue(const SRedisLane& lane, const string_view key, const string_view field) const
{
    return lane->m_connection->getHashValue(string(key), string(field));
}

RedisStorage::RedisFields RedisStorage::getValues(const SRedisLane& lane, const vector<string>& keys) const
{
    return lane->m_connection->getValues(keys);
}

RedisStorage::RedisFields RedisStorage::getHashValues(const SRedisLane& lane, const string_view key) const
{
    return lane->m_connection->getHashValues(string(key));
}

int64_t RedisStorage::sortedSetCardinality(const SRedisLane& lane, const string_view key) const
{
    vector<Variant> results;
    lane->m_connection->executeCommand(RedisCommand("ZCARD", key), results);
    return results.empty() ? 0 : results.front().asInt64();
}

bool RedisStorage::sortedSetContains(const SRedisLane& lane, const string_view key,
                                     const string_view member) const
{
    RedisCommand command("ZSCORE", key);
    command.emplace_back(member);
    vector<Variant> results;
    lane->m_connection->executeCommand(command, results);
    return !results.empty() && !results.front().isNull();
}

std::vector<std::string> RedisStorage::scanKeys(const SRedisLane& lane, const string_view pattern,
                                                const size_t limit) const
{
    return lane->m_connection->scan(string(pattern), limit);
}

size_t RedisStorage::deleteKeys(const SRedisLane& lane, const vector<string>& keys) const
{
    return lane->m_connection->deleteKeys(keys);
}

// ---------------------------------------------------------------------------
// Cluster data snapshot (backup / restore)
// ---------------------------------------------------------------------------

namespace {

bool isVolatileClusterKey(const string_view key)
{
    return key == "cluster:coordinator" || key == "cluster:term" ||
           key.starts_with("cluster:alive:") || key.starts_with("cluster:adopt:") ||
           key == "cluster:recovery";
}

string variantBytes(const Variant& value)
{
    const auto buffer = value.asBuffer();
    return string(buffer.c_str(), buffer.bytes());
}

} // namespace

vector<RedisStorage::ClusterKeyEntry> RedisStorage::snapshotClusterData() const
{
    const auto lane = dedicatedLane();
    auto&      redis = *lane->m_connection;

    vector<string> keys;
    for (const auto& key: scanKeys(lane, "cluster:*", size_t(-1)))
    {
        if (!isVolatileClusterKey(key))
        {
            keys.push_back(key);
        }
    }
    if (const auto storageId = getValue(lane, redis::storageId()); !storageId.isNull())
    {
        keys.push_back(redis::storageId());
    }
    sort(keys.begin(), keys.end());
    keys.erase(unique(keys.begin(), keys.end()), keys.end());

    vector<ClusterKeyEntry> entries;
    for (const auto& key: keys)
    {
        ClusterKeyEntry entry;
        entry.key = key;
        if (key == redis::clusterMembers())
        {
            entry.form = ClusterKeyEntry::Form::SortedSet;
            RedisCommand command("ZRANGE", key);
            command.emplace_back("0");
            command.emplace_back("-1");
            command.emplace_back("WITHSCORES");
            vector<Variant> values;
            redis.executeCommand(command, values);
            for (size_t index = 0; index + 1 < values.size(); index += 2)
            {
                const string member(values[index].asString().c_str());
                const double score = atof(values[index + 1].asString().c_str());
                entry.scored.emplace_back(member, score);
            }
        }
        else if (key == redis::clusterRevoked())
        {
            entry.form = ClusterKeyEntry::Form::Set;
            for (const auto& member: redis.getSetMembers(key))
            {
                entry.fields[member] = {};
            }
        }
        else if (key == redis::clusterNames() || key.starts_with("cluster:node:") ||
                 key.starts_with("cluster:retained:") ||
                 key.starts_with("cluster:adopt:") || key.starts_with("cluster:recover"))
        {
            entry.form = ClusterKeyEntry::Form::Hash;
            for (const auto& [field, value]: getHashValues(lane, key))
            {
                entry.fields[field] = variantBytes(value);
            }
        }
        else
        {
            const auto value = getValue(lane, key);
            if (value.isNull())
            {
                continue;
            }
            entry.form = ClusterKeyEntry::Form::String;
            entry.value = variantBytes(value);
        }
        entries.push_back(std::move(entry));
    }
    return entries;
}

void RedisStorage::clearClusterRetainedData() const
{
    const auto lane = dedicatedLane();
    vector<string> keys;
    for (const auto* pattern: {"cluster:retained:*", "cluster:retained_rev:*"})
    {
        for (const auto& key: scanKeys(lane, pattern, size_t(-1)))
        {
            keys.push_back(key);
        }
    }
    sort(keys.begin(), keys.end());
    keys.erase(unique(keys.begin(), keys.end()), keys.end());
    if (!keys.empty())
    {
        (void) deleteKeys(lane, keys);
    }
}

void RedisStorage::clearClusterData(const bool includeMetadata) const
{
    if (!includeMetadata)
    {
        clearClusterRetainedData();
        return;
    }
    const auto lane = dedicatedLane();
    vector<string> keys;
    for (const auto& key: scanKeys(lane, "cluster:*", size_t(-1)))
    {
        if (!isVolatileClusterKey(key))
        {
            keys.push_back(key);
        }
    }
    sort(keys.begin(), keys.end());
    keys.erase(unique(keys.begin(), keys.end()), keys.end());
    if (!keys.empty())
    {
        (void) deleteKeys(lane, keys);
    }
}

void RedisStorage::restoreClusterData(const vector<ClusterKeyEntry>& entries) const
{
    if (entries.empty())
    {
        return;
    }
    const auto lane = dedicatedLane();
    auto&      redis = *lane->m_connection;
    vector<string> keysToDelete;
    for (const auto& entry: entries)
    {
        if (entry.key.empty() || isVolatileClusterKey(entry.key) || entry.key.starts_with("cluster:adopt:"))
        {
            continue;
        }
        keysToDelete.push_back(entry.key);
    }
    // Delete every restored key first: an old hash or set member that the archive does not carry
    // must not survive a hard overwrite.
    if (!keysToDelete.empty())
    {
        (void) redis.deleteKeys(keysToDelete);
    }
    for (const auto& entry: entries)
    {
        if (entry.key.empty() || isVolatileClusterKey(entry.key) || entry.key.starts_with("cluster:adopt:"))
        {
            continue;
        }
        switch (entry.form)
        {
            case ClusterKeyEntry::Form::String:
            {
                const Buffer buffer(entry.value.data(), entry.value.size());
                redis.setValue(entry.key, Variant(buffer));
                break;
            }
            case ClusterKeyEntry::Form::Hash:
            {
                RedisConnect::KeysAndValues values;
                for (const auto& [field, value]: entry.fields)
                {
                    const Buffer buffer(value.data(), value.size());
                    values[field] = Variant(buffer);
                }
                if (!values.empty())
                {
                    redis.setHashValues(entry.key, values);
                }
                break;
            }
            case ClusterKeyEntry::Form::Set:
            {
                vector<string> members;
                for (const auto& [member, ignored]: entry.fields)
                {
                    members.push_back(member);
                }
                if (!members.empty())
                {
                    redis.addSetMembers(entry.key, members);
                }
                break;
            }
            case ClusterKeyEntry::Form::SortedSet:
            {
                if (entry.scored.empty())
                {
                    break;
                }
                RedisCommand command("ZADD", entry.key);
                for (const auto& [member, score]: entry.scored)
                {
                    char number[64];
                    snprintf(number, sizeof(number), "%.17g", score);
                    command.emplace_back(string(number));
                    command.emplace_back(member);
                }
                vector<Variant> results;
                redis.executeCommand(command, results);
                break;
            }
        }
    }
}

// ---------------------------------------------------------------------------
// Cluster registry
// ---------------------------------------------------------------------------

ClusterRegistrySnapshot RedisStorage::readSnapshot(const SRedisLane& lane) const
{
    const auto results = evalScriptResults(lane, RedisScript::Snapshot,
                                           {redis::clusterMembers()},
                                           {redis::clusterNode({}), redis::clusterAlive({})});
    if (results.empty() || (results.size() - 1) % 5 != 0)
    {
        throw Exception("Unexpected cluster snapshot from Redis.");
    }
    ClusterRegistrySnapshot snapshot;
    snapshot.m_coordinatorName = results[0].asString().c_str();
    for (size_t i = 1; i + 4 < results.size(); i += 5)
    {
        snapshot.m_members.push_back({results[i].asString().c_str(), results[i + 1].asString().c_str(),
                                      results[i + 2].asInt64() == 1, results[i + 3].asString().c_str(),
                                      results[i + 4].asString().c_str()});
    }
    return snapshot;
}

bool RedisStorage::removeOfflineMember(const SRedisLane& lane, const string_view nodeId) const
{
    const auto results = evalScriptResults(lane, RedisScript::RemoveOffline,
                                           {redis::clusterMembers(), redis::clusterNames(), redis::clusterCoordinator()},
                                           {string(nodeId), redis::clusterAlive({}), redis::clusterNode({})});
    if (results.size() != 1)
    {
        throw Exception("Unexpected force removal response from Redis.");
    }
    return results[0].asInt64() == 1;
}

int RedisStorage::membership(const SRedisLane& lane, const string_view nodeId) const
{
    if (sortedSetCardinality(lane, redis::clusterMembers()) == 0)
    {
        return -1;
    }
    return sortedSetContains(lane, redis::clusterMembers(), nodeId) ? 1 : 0;
}

void RedisStorage::clearClusterState(const SRedisLane& lane) const
{
    if (const auto keys = scanKeys(lane, "cluster:*", 1000); !keys.empty())
    {
        (void) deleteKeys(lane, keys);
    }
}

ClusterRegistrySnapshot RedisStorage::snapshotAt(const URL& url, const chrono::milliseconds timeout) const
{
    const auto lane = dedicatedLaneAt(url, timeout, timeout);
    return readSnapshot(lane);
}

int RedisStorage::membershipAt(const URL& url, const string_view nodeId) const
{
    const auto lane = dedicatedLaneAt(url);
    return membership(lane, nodeId);
}

bool RedisStorage::removeOfflineMemberAt(const URL& url, const string_view nodeId,
                                         const chrono::milliseconds timeout) const
{
    const auto lane = dedicatedLaneAt(url, timeout, timeout);
    return removeOfflineMember(lane, nodeId);
}

void RedisStorage::moveNodeSessionSet(const URL& url, const string_view ns,
                                      const string_view from, const string_view to) const
{
    if (from == to || std::get<0>(url.hostAndPort()).empty())
    {
        return;
    }
    const auto lane = dedicatedLaneAt(url);
    (void) evalScript(lane, RedisScript::MoveSessionSet,
                      {redis::nodeSessions(ns, from), redis::nodeSessions(ns, to)}, {});
}

// ---------------------------------------------------------------------------
// Sessions
// ---------------------------------------------------------------------------

void RedisStorage::getSessionRecordAsync(const SRedisLane&                                   lane,
                                         const string_view                                  clientId,
                                         const sptk::RedisConnect::ResultCallback<Variant>& done) const
{
    lane->m_connection->getValueAsync(redis::session(sessionKeyNamespace(), clientId), done);
}

optional<string> RedisStorage::waitSessionRecord(const SRedisLane& lane, const string_view clientId,
                                                 const chrono::milliseconds timeout) const
{
    auto& redis = *lane->m_connection;

    // The record is read through the lane's pipeline, not with a synchronous GET: a synchronous
    // command there shares the socket with whatever else that connection carries, and pairing a
    // reply with another command's data is what the lane's affinity exists to prevent. One wait,
    // with the caller's own bound, stands in for the round trip.
    const auto key = redis::session(sessionKeyNamespace(), clientId);
    auto       record = make_shared<Variant>();
    auto       answered = make_shared<promise<void>>();
    const auto future = answered->get_future();
    redis.getValueAsync(key,
                        [record, answered](const Variant& value)
                        {
                            *record = value;
                            answered->set_value();
                        });
    // A failed command reaches the connection's error handler and never this callback, so a
    // timeout is the only signal a dead lookup gives. A session's lane comes from the shared
    // pool, so it cannot be discarded here: the next command must find the connection that is
    // still in the pool. A non-positive timeout waits without a bound, as std::future does.
    const auto answeredInTime = timeout.count() > 0 ? future.wait_for(timeout) == future_status::ready : (future.wait(), true);
    if (!answeredInTime)
    {
        throw Exception("Redis did not answer the session lookup for " + string(clientId));
    }
    if (record->isNull())
    {
        return nullopt;
    }
    const auto buffer = record->asBuffer();
    return string(buffer.c_str(), buffer.bytes());
}

RedisStorage::RedisFields RedisStorage::loadSessionMessages(const SRedisLane& lane, const string_view clientId) const
{
    return lane->m_connection->getHashValues(redis::sessionMessages(sessionKeyNamespace(), clientId));
}

std::vector<std::string> RedisStorage::loadSessionQos2Keys(const SRedisLane& lane, const string_view clientId) const
{
    return lane->m_connection->getHashKeys(redis::sessionQos2(sessionKeyNamespace(), clientId));
}

void RedisStorage::storeSessionRecord(const SRedisLane& lane, const string_view clientId,
                                      const Buffer& record, const bool linkNode) const
{
    const string ns = sessionKeyNamespace();
    auto&        redis = *lane->m_connection;
    redis.setValue(redis::session(ns, clientId), record);
    if (linkNode)
    {
        // The node link names this session as queued on its node; a record without it would
        // survive a restore as an orphan.
        (void) redis.addSetMembers(redis::nodeSessions(ns, m_server->getNodeName()), {string(clientId)});
    }
}

void RedisStorage::storeSessionRecordAsync(const SRedisLane&              lane,
                                           const string_view             clientId,
                                           const Buffer&                 record,
                                           const bool                    linkNode,
                                           const function<void()>&       done) const
{
    // SET then SADD: the link is added only from the SET's success callback, exactly as before
    // the facade. On one lane that callback runs after the record it names is safely in Redis.
    const string ns = sessionKeyNamespace();
    const string key = redis::session(ns, clientId);
    if (linkNode)
    {
        const string nodeKey = redis::nodeSessions(ns, m_server->getNodeName());
        const string client(clientId);
        lane->m_connection->setValueAsync(key, record,
                                          [lane, nodeKey, client, done]
                                          {
                                              lane->m_connection->addSetMembers(nodeKey, {client});
                                              if (done)
                                              {
                                                  done();
                                              }
                                          });
    }
    else
    {
        lane->m_connection->setValueAsync(key, record, done);
    }
}

void RedisStorage::storeSessionRecordPipelinedAsync(const SRedisLane&        lane,
                                                    const string_view        clientId,
                                                    const Buffer&            record,
                                                    const bool               linkNode,
                                                    const function<void()>&  done) const
{
    // Both writes stay in the lane's async pipeline, as the connect path always did: the link
    // is queued after the record on the same connection and never lands before it.
    const string ns = sessionKeyNamespace();
    if (!linkNode)
    {
        lane->m_connection->setValueAsync(redis::session(ns, clientId), record, done);
        return;
    }
    const string client(clientId);
    lane->m_connection->setValueAsync(redis::session(ns, clientId), record);
    lane->m_connection->addSetMembersAsync(redis::nodeSessions(ns, m_server->getNodeName()), {client},
                                           [done](size_t)
                                           {
                                               if (done)
                                               {
                                                   done();
                                               }
                                           });
}

void RedisStorage::moveSessionToNodeAsync(const SRedisLane& lane, const string_view clientId,
                                          const string_view fromNode, const string_view toNode,
                                          const Buffer& record) const
{
    const string ns = sessionKeyNamespace();
    auto&        redis = *lane->m_connection;
    if (!fromNode.empty())
    {
        redis.deleteSetMembersAsync(redis::nodeSessions(ns, fromNode), {string(clientId)}, [](size_t) {});
    }
    redis.addSetMembersAsync(redis::nodeSessions(ns, toNode), {string(clientId)}, [](size_t) {});
    redis.setValueAsync(redis::session(ns, clientId), record);
}

void RedisStorage::removeSession(const SRedisLane& lane, const string_view clientId,
                                 const string_view nodeName, const bool removeMessages) const
{
    const string ns = sessionKeyNamespace();
    auto&        redis = *lane->m_connection;

    // The record, the inbound QoS 2 ids that are meaningless without it, and the cluster
    // ownership marker the claim script wrote: with the session gone there is nothing left to
    // own, and leaving the marker made Redis grow one key per connect.
    vector<string> keys {redis::session(ns, clientId), redis::sessionQos2(ns, clientId),
                         redis::sessionOwner(ns, clientId)};
    if (removeMessages)
    {
        keys.push_back(redis::sessionMessages(ns, clientId));
    }
    (void) redis.deleteKeys(keys);

    if (!nodeName.empty())
    {
        (void) redis.deleteSetMembers(redis::nodeSessions(ns, nodeName), {string(clientId)});
    }
}

namespace {

/// The first string field of a packed session record: the node name it was written under.
/// The record's layout is PersistentClientSession's ('s' + uint32 length + bytes); reading one
/// string here is the whole of what the facade needs of it to unlink a record from its node.
string leadingField(const string& record)
{
    string nodeName;
    if (record.size() < 5 || record.front() != 's')
    {
        return nodeName;
    }
    uint32_t size = 0;
    memcpy(&size, record.data() + 1, sizeof(size));
    if (size <= record.size() - 5)
    {
        nodeName.assign(record.data() + 5, size);
    }
    return nodeName;
}

} // namespace

void RedisStorage::removeSessionByIdAsync(const SRedisLane& lane, const string_view clientId,
                                          const bool removeMessages) const
{
    // The client id alone may name a record another node wrote, so the node it was linked to
    // comes out of the record itself - and when there is no record, there is nothing to remove.
    // The client id is copied for the callback, which runs after the caller's view is gone.
    const string client(clientId);
    getSessionRecordAsync(lane, client,
                          [this, lane, client, removeMessages](const Variant& sessionData)
                          {
                              if (sessionData.isNull())
                              {
                                  return;
                              }
                              const auto buffer = sessionData.asBuffer();
                              const string record(buffer.c_str(), buffer.bytes());
                              removeSession(lane, client, leadingField(record), removeMessages);
                          });
}

vector<RedisStorage::SessionBatch> RedisStorage::loadNodeSessions(const SRedisLane& lane,
                                                                  const string_view nodeId,
                                                                  const size_t batchSize) const
{
    const string ns = sessionKeyNamespace();
    auto&        redis = *lane->m_connection;
    const auto clientIds = redis.getSetMembers(redis::nodeSessions(ns, nodeId));

    vector<SessionBatch> batches;
    batches.reserve(clientIds.size());

    for (size_t start = 0; start < clientIds.size(); start += batchSize)
    {
        const auto count = min(batchSize, clientIds.size() - start);

        vector<string> sessionKeys;
        sessionKeys.reserve(count);
        for (size_t i = 0; i < count; ++i)
        {
            sessionKeys.emplace_back(redis::session(ns, clientIds[start + i]));
        }

        const auto records = redis.getValues(sessionKeys);

        vector<RedisFields>    messages(count);
        vector<vector<string>> qos2Keys(count);
        vector<char>           fetched(count, 0);

        for (size_t i = 0; i < count; ++i)
        {
            // Queued, not waited for: the connection pipelines what it can, and one wait at the
            // end covers the batch. A read that fails leaves its bit clear, so that session is
            // restored by the ordinary path rather than silently without its messages.
            const auto& clientId = clientIds[start + i];
            redis.getHashValuesAsync(redis::sessionMessages(ns, clientId),
                                     [&messages, &fetched, i](const RedisFields& values)
                                     {
                                         messages[i] = values;
                                         fetched[i] |= 1;
                                     });
            redis.getHashKeysAsync(redis::sessionQos2(ns, clientId),
                                   [&qos2Keys, &fetched, i](const vector<string>& keys)
                                   {
                                       qos2Keys[i] = keys;
                                       fetched[i] |= 2;
                                   });
        }
        // One wait per batch, on the caller's lane - the restore is the one place that waits on
        // the pipeline it just filled, and it does so through the lane it holds.
        redis.waitForAsyncCompletion();

        for (size_t i = 0; i < count; ++i)
        {
            SessionBatch batch;
            batch.clientId = clientIds[start + i];
            if (fetched[i] == 3)
            {
                if (const auto record = records.find(sessionKeys[i]);
                    record != records.end() && !record->second.isNull())
                {
                    const auto buffer = record->second.asBuffer();
                    batch.record = string(buffer.c_str(), buffer.bytes());
                }
                batch.messages = std::move(messages[i]);
                batch.qos2 = std::move(qos2Keys[i]);
            }
            batches.emplace_back(std::move(batch));
        }
    }
    return batches;
}

// ---------------------------------------------------------------------------
// Delivery records
// ---------------------------------------------------------------------------

void RedisStorage::storeDeliveryAsync(const SRedisLane& lane, const string_view key, const string_view field,
                                      const Buffer& record, const function<void(bool)>& done) const
{
    // CompletionCallback, not a result: the write's own reply carries no value the caller needs.
    lane->m_connection->setHashValueAsync(string(key), string(field), Variant(record),
                                          [done]
                                          {
                                              if (done) done(true);
                                          });
}

void RedisStorage::removeDeliveryAsync(const SRedisLane& lane, const string_view key, const string_view field,
                                       const function<void(size_t)>& done) const
{
    // deleteHashKeysAsync() reports completion, not a count, so the facade supplies the one the
    // caller wants to see: a field that was there is gone, a field that was not changes nothing.
    // A failed delete reaches the connection's async error handler instead - see makeConnectionAt().
    lane->m_connection->deleteHashKeysAsync(string(key), {string(field)},
                                            [done]
                                            {
                                                if (done) done(1);
                                            });
}

void RedisStorage::markQos2ReceivedAsync(const SRedisLane& lane, const string_view clientId,
                                         const string& messageId) const
{
    lane->m_connection->setHashValueAsync(redis::sessionQos2(sessionKeyNamespace(), clientId), messageId, 1);
}

void RedisStorage::clearQos2ReceivedAsync(const SRedisLane& lane, const string_view clientId,
                                          const string& messageId) const
{
    lane->m_connection->deleteHashKeysAsync(redis::sessionQos2(sessionKeyNamespace(), clientId), {messageId});
}

// ---------------------------------------------------------------------------
// Retained messages
// ---------------------------------------------------------------------------

RedisStorage::RedisFields RedisStorage::loadRetained(const SRedisLane& lane, const string_view nodeId) const
{
    return lane->m_connection->getHashValues(redis::nodeRetained(sessionKeyNamespace(), nodeId));
}

void RedisStorage::storeRetainedAsync(const SRedisLane& lane, const string_view nodeId,
                                      const string_view topic, const Buffer& record) const
{
    lane->m_connection->setHashValueAsync(redis::nodeRetained(sessionKeyNamespace(), nodeId), string(topic), Variant(record));
}

void RedisStorage::clearRetainedAsync(const SRedisLane& lane, const string_view nodeId,
                                      const string_view topic) const
{
    lane->m_connection->deleteHashKeysAsync(redis::nodeRetained(sessionKeyNamespace(), nodeId), {string(topic)});
}

// ---------------------------------------------------------------------------
// Scripts
// ---------------------------------------------------------------------------

static string scriptSha(const string& body);

void RedisStorage::loadScript(const SRedisLane& lane, const RedisScript script) const
{
    const auto body = string(redisScript(script).body);
    RedisCommand command("SCRIPT", "LOAD");
    command.emplace_back(body);
    vector<Variant> results;
    lane->m_connection->executeCommand(command, results);
    if (results.size() != 1 || results[0].isNull())
    {
        throw Exception("Redis returned an invalid SCRIPT LOAD response");
    }
    const auto sha = string(results[0].asString().c_str());
    if (sha.size() != 40 || sha != scriptSha(body))
    {
        throw Exception("Redis returned an invalid SCRIPT LOAD response: SHA does not match the script");
    }
}

Variant RedisStorage::evalScript(const SRedisLane&              lane,
                                 const RedisScript              script,
                                 const vector<string>&          keys,
                                 const vector<string>&          args) const
{
    const auto results = evalScriptResults(lane, script, keys, args);
    return results.empty() ? Variant() : results.front();
}

vector<Variant> RedisStorage::evalScriptResults(const SRedisLane&              lane,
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
    return results;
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
    const auto results = evalScriptShaResults(lane, script, keys, args);
    return results.empty() ? Variant() : results.front();
}

vector<Variant> RedisStorage::evalScriptShaResults(const SRedisLane&           lane,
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
    return results;
}

bool RedisStorage::waitAof(const SRedisLane& lane, const int local, const int replicas,
                           const chrono::milliseconds timeout) const
{
    RedisCommand command("WAITAOF", to_string(local));
    command.emplace_back(to_string(replicas));
    command.emplace_back(to_string(timeout.count()));
    vector<Variant> results;
    lane->m_connection->executeCommand(command, results);
    return results.size() == 2 && results[0].asInt64() == 1;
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

    // One dedicated lane, not the pool: a synchronous DBSIZE, INFO or CONFIG GET on a pool
    // socket shares it with queued async session writes and could read another command's reply.
    // Each figure still has its own try; a failed connection is discarded so the next figure
    // starts on a fresh stream.
    SRedisLane lane;
    const auto ensureLane = [this, &lane]() -> bool
    {
        if (lane && isConnected(lane))
        {
            return true;
        }
        try
        {
            lane = dedicatedLane();
            return isConnected(lane);
        }
        catch (const Exception&)
        {
            lane.reset();
            return false;
        }
    };
    const auto dropLane = [this, &lane]
    {
        if (lane)
        {
            discard(lane);
            lane.reset();
        }
    };

    if (!ensureLane())
    {
        return stats;
    }
    stats.connected = true;

    try
    {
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
        dropLane();
    }

    if (ensureLane())
    {
        try
        {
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
            dropLane();
        }
    }

    if (ensureLane())
    {
        try
        {
            stats.dataDirectory = configGet(lane, "dir");
        }
        catch (const Exception&)
        {
            // Unknown; the panel leaves the disk figures out.
            dropLane();
        }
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

// ---------------------------------------------------------------------------
// AOF administration
// ---------------------------------------------------------------------------

RedisStorage::AofSettings RedisStorage::readAofSettings(const SRedisLane& lane) const
{
    vector<Variant> info;
    lane->m_connection->executeCommand(RedisCommand("INFO", "replication"), info);
    if (info.size() != 1 || string(info[0].asString().c_str()).find("role:master") == string::npos)
    {
        throw Exception("Redis endpoint is not a writable primary.");
    }
    return {configGet(lane, "appendonly"), configGet(lane, "appendfsync")};
}

RedisStorage::AofSettings RedisStorage::readAofSettings(const URL& url) const
{
    if (std::get<0>(url.hostAndPort()).empty())
    {
        throw Exception("Redis address is required while persistence is enabled.");
    }
    const auto lane = dedicatedLaneAt(url);
    return readAofSettings(lane);
}

void RedisStorage::validateAofWritable(const URL& url, const AofSettings& current) const
{
    const auto lane = dedicatedLaneAt(url);
    // Re-applying the live value changes no behavior. It proves CONFIG SET access before MQTT is stopped.
    configSet(lane, "appendfsync", current.appendFsync);
    configRewrite(lane);
}

void RedisStorage::restoreAof(const SRedisLane& lane, const AofSettings& previous) const
{
    configSet(lane, "appendfsync", previous.appendFsync);
    configSet(lane, "appendonly", previous.appendOnly);
    configRewrite(lane);
    const AofSettings actual {configGet(lane, "appendonly"), configGet(lane, "appendfsync")};
    if (actual.appendOnly != previous.appendOnly || actual.appendFsync != previous.appendFsync)
    {
        throw Exception("Redis did not restore its previous AOF settings.");
    }
}

void RedisStorage::restoreAof(const URL& url, const AofSettings& previous) const
{
    const auto lane = dedicatedLaneAt(url);
    restoreAof(lane, previous);
}

void RedisStorage::waitForAof(const SRedisLane& lane) const
{
    const auto deadline = chrono::steady_clock::now() + chrono::minutes(10);
    while (chrono::steady_clock::now() < deadline)
    {
        try
        {
            if (waitAof(lane, 1, 0, chrono::milliseconds(5000)))
            {
                return;
            }
        }
        catch (const RedisConnectException& error)
        {
            // Enabling AOF builds the initial file in the background. Redis can briefly reject
            // commands while it loads/replaces that file; continue waiting for a real fsync reply.
            if (error.message().compare(0, 8, "LOADING ") != 0)
            {
                throw;
            }
        }
        this_thread::sleep_for(chrono::milliseconds(100));
    }
    throw Exception("Redis did not confirm local AOF fsync with WAITAOF within 10 minutes.");
}

RedisStorage::AofSettings RedisStorage::configureAof(const URL& url, const bool durable) const
{
    if (std::get<0>(url.hostAndPort()).empty())
    {
        throw Exception("Redis address is required while persistence is enabled.");
    }
    const auto lane = dedicatedLaneAt(url);
    const auto previous = readAofSettings(lane);
    const string appendOnly = durable ? "yes" : "no";
    const string appendFsync = durable ? "always" : "everysec";
    try
    {
        // Set fsync policy before enabling AOF, so the initial AOF build uses the target policy.
        configSet(lane, "appendfsync", appendFsync);
        configSet(lane, "appendonly", appendOnly);
        configRewrite(lane);
        const AofSettings actual {configGet(lane, "appendonly"), configGet(lane, "appendfsync")};
        if (actual.appendOnly != appendOnly || actual.appendFsync != appendFsync)
        {
            throw Exception("Redis AOF settings do not match the selected XMQ persistence mode.");
        }
        if (durable)
        {
            waitForAof(lane);
        }
    }
    catch (const std::exception& error)
    {
        try
        {
            // Roll back on a fresh lane: the failed lane may be half-read after a timeout, and
            // the old implementation opened a new connection for restoreAof().
            restoreAof(url, previous);
        }
        catch (const std::exception& rollback)
        {
            throw Exception(string(error.what()) + "; Redis AOF rollback failed: " + rollback.what());
        }
        throw;
    }
    return previous;
}