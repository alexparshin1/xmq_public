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

#include "SQLStorage.h"
#include "RedisStorage.h"
#include "server/Server.h"

#include <sptk5/db/AutoDatabaseConnection.h>
#include <sptk5/db/BulkQuery.h>
#include <sptk5/db/Query.h>
#include <sptk5/db/Transaction.h>

#include <openssl/sha.h>

#include <algorithm>
#include <cctype>
#include <cstdio>

using namespace std;
using namespace sptk;
using namespace xmq;

namespace {

constexpr const char* Table = "xmq_storage";

size_t expectedParts(const RecordKind kind)
{
    switch (kind)
    {
        case RecordKind::Session:
        case RecordKind::SessionOwner:
        case RecordKind::NodeRecord:
        case RecordKind::RawString:
            return 1;
        case RecordKind::SessionMessage:
        case RecordKind::SessionQos2:
        case RecordKind::NodeSession:
        case RecordKind::Retained:
        case RecordKind::RawHash:
        case RecordKind::RawSet:
            return 2;
    }
    return 0;
}

string sha256Hex(const string_view value)
{
    unsigned char digest[SHA256_DIGEST_LENGTH];
    SHA256(reinterpret_cast<const unsigned char*>(value.data()), value.size(), digest);
    static constexpr char digits[] = "0123456789abcdef";
    string result(SHA256_DIGEST_LENGTH * 2, '0');
    for (size_t i = 0; i < SHA256_DIGEST_LENGTH; ++i)
    {
        result[2 * i] = digits[digest[i] >> 4];
        result[2 * i + 1] = digits[digest[i] & 0x0F];
    }
    return result;
}

struct SqlKey
{
    RecordKind kind {RecordKind::Session};
    string     owner;
    string     field;
    string     hash;
};

SqlKey splitKey(const RecordKey& key)
{
    const auto parsed = storage::parseKey(key);
    const auto expected = expectedParts(parsed.kind);
    if (parsed.parts.size() != expected)
    {
        throw Exception("Storage record key has an invalid number of parts.");
    }
    SqlKey result;
    result.kind = parsed.kind;
    result.owner = parsed.parts[0];
    result.field = parsed.parts.size() > 1 ? parsed.parts[1] : string();
    result.hash = sha256Hex(key);
    return result;
}

RecordKey joinKey(const RecordKind kind, const string& owner, const string& field)
{
    if (expectedParts(kind) == 1)
    {
        return storage::key(kind, {owner});
    }
    return storage::key(kind, {owner, field});
}

void bindBuffer(Query& query, const char* name, const string& value)
{
    query.param(name) = RecordData(value.data(), value.size());
}

RecordData readBuffer(const Field& field)
{
    if (field.isNull())
    {
        return RecordData();
    }
    const auto buffer = field.asBuffer();
    return RecordData(buffer.c_str(), buffer.bytes());
}

string upsertSql(const SQLStorage::Dialect dialect)
{
    const string prefix = "INSERT INTO xmq_storage (kind, owner, field, key_hash, record) "
                          "VALUES (:kind, :owner, :field, :key_hash, :record) ";
    if (dialect == SQLStorage::Dialect::MySQL)
    {
        return prefix + "ON DUPLICATE KEY UPDATE kind = VALUES(kind), owner = VALUES(owner), "
                        "field = VALUES(field), record = VALUES(record)";
    }
    return prefix + "ON CONFLICT (key_hash) DO UPDATE SET kind = excluded.kind, owner = excluded.owner, "
                    "field = excluded.field, record = excluded.record";
}

string schemeOf(const string_view uri)
{
    const auto separator = uri.find("://");
    string scheme(uri.substr(0, separator == string_view::npos ? 0 : separator));
    transform(scheme.begin(), scheme.end(), scheme.begin(), [](const unsigned char c) { return std::tolower(c); });
    return scheme;
}

} // namespace

SQLStorage::SQLStorage(string uri, Server* server, const size_t connectionPoolSize, const bool cleanStart)
    : m_uri(std::move(uri))
    , m_dialect(dialectOf(m_uri).value_or(Dialect::SQLite))
    , m_server(server)
    , m_poolSize(max<size_t>(connectionPoolSize, 1))
    , m_cleanStart(cleanStart)
{
    if (!dialectOf(m_uri))
    {
        const auto separator = m_uri.find("://");
        const string scheme = separator == string::npos ? string() : m_uri.substr(0, separator);
        throw Exception(format("Storage URI scheme '{}' is not supported; use sqlite3://, postgresql:// or mysql://.",
                               scheme.empty() ? m_uri : scheme));
    }
    // SPTK's driver names are the canonical schemes; accept the friendly aliases on input.
    if (const auto separator = m_uri.find("://"); separator != string::npos)
    {
        const string scheme = m_uri.substr(0, separator);
        string       canonical;
        if (scheme == "sqlite")
        {
            canonical = "sqlite3";
        }
        else if (scheme == "mariadb")
        {
            canonical = "mysql";
        }
        if (!canonical.empty())
        {
            m_uri.replace(0, separator, canonical);
        }
    }
}

SQLStorage::~SQLStorage()
{
    disconnect();
}

optional<SQLStorage::Dialect> SQLStorage::dialectOf(const string_view uri)
{
    const auto scheme = schemeOf(uri);
    if (scheme == "sqlite3" || scheme == "sqlite")
    {
        return Dialect::SQLite;
    }
    if (scheme == "postgresql" || scheme == "postgres")
    {
        return Dialect::PostgreSQL;
    }
    if (scheme == "mysql" || scheme == "mariadb")
    {
        return Dialect::MySQL;
    }
    return nullopt;
}

shared_ptr<DatabaseConnectionPool> SQLStorage::pool() const
{
    const scoped_lock lock(m_mutex);
    if (!m_pool)
    {
        throw Exception("SQL storage is not connected.");
    }
    return m_pool;
}

bool SQLStorage::isConnected() const
{
    return m_connected.load();
}

void SQLStorage::ensureSchema(DatabaseConnectionPool& connectionPool) const
{
    const AutoDatabaseConnection connection(connectionPool);
    const string idColumn = m_dialect == Dialect::SQLite
                                ? "record_id INTEGER PRIMARY KEY AUTOINCREMENT"
                                : (m_dialect == Dialect::PostgreSQL ? "record_id BIGSERIAL PRIMARY KEY"
                                                                    : "record_id BIGINT NOT NULL AUTO_INCREMENT PRIMARY KEY");
    const string blobType = m_dialect == Dialect::SQLite ? "BLOB" : (m_dialect == Dialect::PostgreSQL ? "BYTEA" : "LONGBLOB");
    const string create = "CREATE TABLE IF NOT EXISTS " + string(Table) + " (" + idColumn +
                          ", kind SMALLINT NOT NULL, owner " + blobType + " NOT NULL, field " + blobType +
                          " NOT NULL, key_hash CHAR(64) NOT NULL UNIQUE, record " + blobType + " NOT NULL)";
    Query createQuery(connection.connection(), String(create));
    createQuery.exec();

    const string index = m_dialect == Dialect::MySQL
                             ? "CREATE INDEX xmq_storage_owner ON xmq_storage (kind, owner(191), field(191))"
                             : "CREATE INDEX IF NOT EXISTS xmq_storage_owner ON xmq_storage (kind, owner)";
    try
    {
        Query indexQuery(connection.connection(), String(index));
        indexQuery.exec();
    }
    catch (const Exception&)
    {
        // MySQL has no CREATE INDEX IF NOT EXISTS; an existing index is the intended state.
    }

    if (m_dialect == Dialect::SQLite)
    {
        Query wal(connection.connection(), "PRAGMA journal_mode=WAL");
        wal.exec();
    }
}

void SQLStorage::clearNode(DatabaseConnectionPool& connectionPool) const
{
    const AutoDatabaseConnection connection(connectionPool);
    Query                          query(connection.connection(), String("DELETE FROM " + string(Table)));
    query.exec();
}

void SQLStorage::connect()
{
    const scoped_lock lock(m_mutex);
    if (m_connected.load())
    {
        return;
    }
    auto newPool = make_shared<DatabaseConnectionPool>(String(m_uri), static_cast<unsigned>(m_poolSize));
    {
        const AutoDatabaseConnection connection(*newPool);
        Query                          probe(connection.connection(), "SELECT 1");
        probe.open();
        probe.close();
    }
    m_pool = newPool;
    try
    {
        ensureSchema(*m_pool);
        if (m_cleanStart)
        {
            clearNode(*m_pool);
        }
    }
    catch (...)
    {
        m_pool.reset();
        throw;
    }
    m_connected = true;
}

void SQLStorage::disconnect()
{
    const scoped_lock lock(m_mutex);
    m_connected = false;
    m_pool.reset();
}

void SQLStorage::initialize(const bool cleanStart)
{
    m_cleanStart = cleanStart;
    const scoped_lock lock(m_mutex);
    if (m_pool)
    {
        ensureSchema(*m_pool);
        if (cleanStart)
        {
            clearNode(*m_pool);
        }
    }
}

void SQLStorage::putRow(const AutoDatabaseConnection& connection, const RecordKey& key, const RecordData& record) const
{
    const auto sqlKey = splitKey(key);
    Query query(connection.connection(), String(upsertSql(m_dialect)));
    query.param("kind") = static_cast<int32_t>(static_cast<uint8_t>(sqlKey.kind));
    bindBuffer(query, "owner", sqlKey.owner);
    bindBuffer(query, "field", sqlKey.field);
    query.param("key_hash") = sqlKey.hash;
    query.param("record") = record;
    query.exec();
}

void SQLStorage::eraseRow(const AutoDatabaseConnection& connection, const RecordKey& key) const
{
    const auto sqlKey = splitKey(key);
    Query query(connection.connection(), "DELETE FROM xmq_storage WHERE key_hash = :key_hash");
    query.param("key_hash") = sqlKey.hash;
    query.exec();
}

void SQLStorage::get(const RecordKey& key, const RecordCallback& done)
{
    const auto storage = pool();
    const auto sqlKey = splitKey(key);
    const AutoDatabaseConnection connection(*storage);
    Query query(connection.connection(), "SELECT record FROM xmq_storage WHERE key_hash = :key_hash");
    query.param("key_hash") = sqlKey.hash;
    query.open();
    optional<RecordData> result;
    if (!query.eof())
    {
        result = readBuffer(query[0]);
    }
    query.close();
    if (done)
    {
        done(result);
    }
}

void SQLStorage::put(const RecordKey& key, const RecordData& record, const Completion& done)
{
    const auto                   storage = pool();
    const AutoDatabaseConnection connection(*storage);
    putRow(connection, key, record);
    if (done)
    {
        done();
    }
}

void SQLStorage::erase(const RecordKey& key, const Completion& done)
{
    const auto                   storage = pool();
    const AutoDatabaseConnection connection(*storage);
    eraseRow(connection, key);
    if (done)
    {
        done();
    }
}

void SQLStorage::writeBatch(const span<const BatchItem> batch, const Completion& done)
{
    if (batch.empty())
    {
        if (done) done();
        return;
    }
    vector<BatchOperation> operations;
    operations.reserve(batch.size());
    for (const auto& item: batch)
    {
        BatchOperation operation;
        operation.kind = BatchOperation::Kind::Put;
        operation.key = item.key;
        operation.record = item.record;
        operations.push_back(std::move(operation));
    }
    applyBatch(operations);
    if (done) done();
}

void SQLStorage::eraseBatch(const span<const RecordKey> keys, const Completion& done)
{
    if (keys.empty())
    {
        if (done) done();
        return;
    }
    vector<BatchOperation> operations;
    operations.reserve(keys.size());
    for (const auto& key: keys)
    {
        BatchOperation operation;
        operation.kind = BatchOperation::Kind::Erase;
        operation.key = key;
        operations.push_back(std::move(operation));
    }
    applyBatch(operations);
    if (done) done();
}

void SQLStorage::prepareDurable()
{
    if (!m_connected.load())
    {
        connect();
    }
    const auto storage = pool();
    const AutoDatabaseConnection connection(*storage);
    if (m_dialect == Dialect::SQLite)
    {
        Query journal(connection.connection(), "PRAGMA journal_mode=WAL");
        journal.exec();
        Query sync(connection.connection(), "PRAGMA synchronous=FULL");
        sync.exec();
    }
    else if (m_dialect == Dialect::PostgreSQL)
    {
        Query sync(connection.connection(), "SET synchronous_commit = remote_apply");
        sync.exec();
    }
    m_durable = true;
}

void SQLStorage::applyBatch(const span<const BatchOperation> operations)
{
    if (operations.empty())
    {
        return;
    }
    const auto storage = pool();
    const AutoDatabaseConnection connection(*storage);
    if (m_durable.load())
    {
        if (m_dialect == Dialect::SQLite)
        {
            Query sync(connection.connection(), "PRAGMA synchronous=FULL");
            sync.exec();
        }
        else if (m_dialect == Dialect::PostgreSQL)
        {
            Query sync(connection.connection(), "SET synchronous_commit = remote_apply");
            sync.exec();
        }
    }

    // Coalesce repeated keys to their final operation: the bulk path deletes every affected
    // key first and then inserts the final puts, so each key must appear at most once.
    unordered_map<RecordKey, size_t> position;
    vector<const BatchOperation*> finalOperations;
    finalOperations.reserve(operations.size());
    for (const auto& operation: operations)
    {
        const auto [it, inserted] = position.emplace(operation.key, finalOperations.size());
        if (inserted)
        {
            finalOperations.push_back(&operation);
        }
        else
        {
            finalOperations[it->second] = &operation;
        }
    }

    VariantVector              deleteKeys;
    vector<VariantVector>      rows;
    deleteKeys.reserve(finalOperations.size());
    rows.reserve(finalOperations.size());
    for (const auto* operation: finalOperations)
    {
        const auto sqlKey = splitKey(operation->key);
        // Session messages and inbound QoS2 ids are created once under a unique record id and are
        // never rewritten. Other records (sessions, subscriptions, retained values) are upserts.
        const bool immutable = sqlKey.kind == RecordKind::SessionMessage || sqlKey.kind == RecordKind::SessionQos2;
        if (operation->kind != BatchOperation::Kind::Put || !immutable)
        {
            deleteKeys.emplace_back(String(sqlKey.hash));
        }
        if (operation->kind != BatchOperation::Kind::Put)
        {
            continue;
        }
        VariantVector row;
        row.reserve(5);
        row.emplace_back(static_cast<int32_t>(static_cast<uint8_t>(sqlKey.kind)));
        row.emplace_back(RecordData(sqlKey.owner.data(), sqlKey.owner.size()));
        row.emplace_back(RecordData(sqlKey.field.data(), sqlKey.field.size()));
        row.emplace_back(String(sqlKey.hash));
        row.emplace_back(operation->record);
        rows.emplace_back(std::move(row));
    }

    const auto groupSize = max<size_t>(1, capabilities().maxBatchRecords);
    const Strings columns{"kind", "owner", "field", "key_hash", "record"};
    connection.beginTransaction();
    try
    {
        // One transaction (one commit) even when the batch is larger than one statement's limit.
        // DELETE first gives BulkQuery's plain multi-row INSERT the upsert semantics of putRow.
        // New session-message records skip that DELETE: the durable path is almost all of them.
        for (size_t base = 0; base < deleteKeys.size(); base += groupSize)
        {
            const auto count = min(groupSize, deleteKeys.size() - base);
            VariantVector group(deleteKeys.begin() + static_cast<ptrdiff_t>(base),
                                deleteKeys.begin() + static_cast<ptrdiff_t>(base + count));
            BulkQuery deleteQuery(connection.connection(), String(Table), "", Strings({"key_hash"}), count);
            deleteQuery.deleteRows(group);
        }
        for (size_t base = 0; base < rows.size(); base += groupSize)
        {
            const auto count = min(groupSize, rows.size() - base);
            vector<VariantVector> group;
            group.reserve(count);
            for (size_t index = 0; index < count; ++index)
            {
                group.push_back(rows[base + index]);
            }
            BulkQuery insertQuery(connection.connection(), String(Table), "", columns, count);
            insertQuery.insertRows(group);
        }
        connection.commitTransaction();
    }
    catch (...)
    {
        try
        {
            connection.rollbackTransaction();
        }
        catch (...)
        {
        }
        throw;
    }
}

void SQLStorage::fenceDurable()
{
    // The transaction commit above already used the configured durable setting.
}

void SQLStorage::forEach(const string_view keyPrefix,
                         const function<void(const RecordKey&, const RecordData&)>& visit)
{
    const auto parsed = storage::parseKey(keyPrefix);
    const auto storage = pool();
    const AutoDatabaseConnection connection(*storage);
    string baseSql = "SELECT record_id, kind, owner, field, record FROM xmq_storage WHERE kind = :kind";
    if (!parsed.parts.empty())
    {
        baseSql += " AND owner = :owner";
    }
    if (parsed.parts.size() >= 2)
    {
        baseSql += " AND field = :field";
    }
    baseSql += " AND record_id > :after ORDER BY record_id LIMIT :pageSize";

    constexpr size_t pageSize = 512;
    int64_t          after = 0;
    for (;;)
    {
        Query query(connection.connection(), String(baseSql));
        query.param("kind") = static_cast<int32_t>(static_cast<uint8_t>(parsed.kind));
        if (!parsed.parts.empty())
        {
            bindBuffer(query, "owner", parsed.parts[0]);
        }
        if (parsed.parts.size() >= 2)
        {
            bindBuffer(query, "field", parsed.parts[1]);
        }
        query.param("after") = after;
        query.param("pageSize") = static_cast<int32_t>(pageSize);
        query.open();
        size_t rows = 0;
        while (!query.eof())
        {
            const auto recordId = query[0].asInt64();
            const auto kind = static_cast<RecordKind>(static_cast<uint8_t>(query[1].asInt64()));
            const auto ownerBuffer = query[2].isNull() ? Buffer() : query[2].asBuffer();
            const auto fieldBuffer = query[3].isNull() ? Buffer() : query[3].asBuffer();
            const string owner(ownerBuffer.c_str(), ownerBuffer.bytes());
            const string field(fieldBuffer.c_str(), fieldBuffer.bytes());
            const auto key = joinKey(kind, owner, field);
            if (string_view(key).starts_with(keyPrefix))
            {
                visit(key, readBuffer(query[4]));
            }
            after = recordId;
            ++rows;
            query.fetch();
        }
        query.close();
        if (rows < pageSize)
        {
            break;
        }
    }
}

void SQLStorage::clearAll()
{
    clearNode(*pool());
}

void SQLStorage::clearNode()
{
    const auto storage = pool();
    if (!m_server)
    {
        clearNode(*storage);
        return;
    }

    const auto nodeName = m_server->getNodeName();
    if (nodeName.empty())
    {
        clearNode(*storage);
        return;
    }

    const auto                   connection = make_shared<AutoDatabaseConnection>(*storage);
    const auto                   clearRows = [&](const RecordKind kind, const string& owner, const string* field = nullptr)
    {
        string sql = "DELETE FROM xmq_storage WHERE kind = :kind AND owner = :owner";
        if (field != nullptr)
        {
            sql += " AND field = :field";
        }
        Query query(connection->connection(), String(sql));
        query.param("kind") = static_cast<int32_t>(static_cast<uint8_t>(kind));
        bindBuffer(query, "owner", owner);
        if (field != nullptr)
        {
            bindBuffer(query, "field", *field);
        }
        query.exec();
    };
    const auto collectClients = [&]()
    {
        vector<string> clients;
        Query query(connection->connection(),
                    String("SELECT field FROM xmq_storage WHERE kind = :kind AND owner = :owner"));
        query.param("kind") = static_cast<int32_t>(static_cast<uint8_t>(RecordKind::NodeSession));
        bindBuffer(query, "owner", nodeName);
        query.open();
        while (!query.eof())
        {
            const auto field = readBuffer(query[0]);
            clients.emplace_back(field.c_str(), field.bytes());
            query.fetch();
        }
        query.close();
        return clients;
    };

    connection->beginTransaction();
    try
    {
        const auto clients = collectClients();
        for (const auto& clientId: clients)
        {
            clearRows(RecordKind::Session, clientId);
            clearRows(RecordKind::SessionOwner, clientId);
            clearRows(RecordKind::SessionMessage, clientId);
            clearRows(RecordKind::SessionQos2, clientId);
        }
        clearRows(RecordKind::NodeSession, nodeName);
        clearRows(RecordKind::Retained, nodeName);
        clearRows(RecordKind::NodeRecord, nodeName);
        connection->commitTransaction();
    }
    catch (...)
    {
        try
        {
            connection->rollbackTransaction();
        }
        catch (...)
        {
        }
        throw;
    }
}

DateTime SQLStorage::now() const
{
    return DateTime::Now();
}

SQLStorage::Capabilities SQLStorage::capabilities() const
{
    return {
        .durable = true,
        .cluster = false,
        .maxBatchRecords = m_dialect == Dialect::SQLite ? size_t{400} : size_t{5000},
        .backendClock = false
    };
}
