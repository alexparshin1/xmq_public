/*
 * SPDX-License-Identifier: MPL-2.0
 */
#include "storage/SQLStorage.h"
#include "test/ServerTests_Suite.h"
#include "test/TestTimeout.h"

#include <gtest/gtest.h>

#include <filesystem>
#include <map>
#include <string>
#include <vector>

using namespace std;
using namespace sptk;
using namespace xmq;

namespace {

class TemporarySqliteFile
{
public:
    explicit TemporarySqliteFile(const string& name)
        : path(test::uniqueTestPath("xmq_sql_" + name, ".db"))
    {
    }
    ~TemporarySqliteFile()
    {
        error_code ec;
        filesystem::remove(path, ec);
        filesystem::remove(filesystem::path(path.string() + "-wal"), ec);
        filesystem::remove(filesystem::path(path.string() + "-shm"), ec);
    }
    [[nodiscard]] string uri() const
    {
        return "sqlite3://localhost/" + path.string();
    }
private:
    filesystem::path path;
};

} // namespace

TEST(XMQ_SQLStorageTests, DialectIsSelectedByScheme)
{
    EXPECT_EQ(SQLStorage::Dialect::SQLite, SQLStorage::dialectOf("sqlite3://localhost//tmp/x.db"));
    EXPECT_EQ(SQLStorage::Dialect::SQLite, SQLStorage::dialectOf("sqlite:///tmp/x.db"));
    EXPECT_EQ(SQLStorage::Dialect::PostgreSQL, SQLStorage::dialectOf("postgresql://user:secret@host/db"));
    EXPECT_EQ(SQLStorage::Dialect::MySQL, SQLStorage::dialectOf("mysql://user:secret@host/db"));
    EXPECT_EQ(nullopt, SQLStorage::dialectOf("redis://host:6379/0"));
    EXPECT_THROW(SQLStorage("not-a-uri", nullptr, 1, false), Exception);
}

TEST(XMQ_SQLStorageTests, RecordContractAndLargeBatchWorkOnSqlite)
{
    TemporarySqliteFile file("contract");
    SQLStorage           storage(file.uri(), nullptr, 2, false);
    StorageBackend&      backend = storage;
    backend.initialize(false);
    backend.connect();
    ASSERT_TRUE(backend.isConnected());
    ASSERT_TRUE(backend.persistent());

    const auto capabilities = backend.capabilities();
    EXPECT_FALSE(capabilities.durable);
    EXPECT_FALSE(capabilities.cluster);
    EXPECT_FALSE(capabilities.backendClock);
    ASSERT_GT(capabilities.maxBatchRecords, 0U);

    const auto session = storage::key(RecordKind::Session, {"sql-client"});
    backend.put(session, Buffer("session-record"));
    optional<RecordData> sessionValue;
    backend.get(session, [&](const optional<RecordData>& value) { sessionValue = value; });
    ASSERT_TRUE(sessionValue.has_value());
    EXPECT_EQ("session-record", string(sessionValue->c_str(), sessionValue->bytes()));

    // The session key has no second part: it must still be storable and readable.
    const auto nodeRecord = storage::key(RecordKind::NodeRecord, {"sql-node"});
    backend.put(nodeRecord, Buffer());
    optional<RecordData> nodeValue;
    backend.get(nodeRecord, [&](const optional<RecordData>& value) { nodeValue = value; });
    ASSERT_TRUE(nodeValue.has_value());

    const auto prefix = storage::keyPrefix(RecordKind::SessionMessage, {"sql-client"});
    vector<BatchItem> batch;
    const auto        count = capabilities.maxBatchRecords + 250;
    for (size_t i = 0; i < count; ++i)
    {
        batch.push_back({storage::key(RecordKind::SessionMessage, {"sql-client", to_string(i)}), Buffer("message-" + to_string(i))});
    }
    backend.writeBatch(batch);

    map<string, string> messages;
    backend.forEach(prefix,
                    [&](const RecordKey& key, const RecordData& data)
                    {
                        messages[storage::parseKey(key).parts[1]] = string(data.c_str(), data.bytes());
                    });
    ASSERT_EQ(count, messages.size());
    EXPECT_EQ("message-0", messages["0"]);
    EXPECT_EQ("message-" + to_string(count - 1), messages[to_string(count - 1)]);

    vector<RecordKey> keys;
    keys.reserve(count / 2);
    for (size_t i = 0; i < count / 2; ++i)
    {
        keys.push_back(storage::key(RecordKind::SessionMessage, {"sql-client", to_string(i)}));
    }
    backend.eraseBatch(keys);
    size_t remaining = 0;
    backend.forEach(prefix, [&](const RecordKey&, const RecordData&) { ++remaining; });
    EXPECT_EQ(count - keys.size(), remaining);

    backend.put(storage::key(RecordKind::Retained, {"sql-node", "a/b"}), Buffer("retained"));
    map<string, string> retained;
    backend.forEach(storage::keyPrefix(RecordKind::Retained, {"sql-node"}),
                    [&](const RecordKey& key, const RecordData& data)
                    {
                        retained[storage::parseKey(key).parts[1]] = string(data.c_str(), data.bytes());
                    });
    EXPECT_EQ((map<string, string> {{"a/b", "retained"}}), retained);

    EXPECT_THROW(backend.prepareDurable(), Exception);
    vector<BatchOperation> operations;
    operations.push_back({BatchOperation::Kind::Put, storage::key(RecordKind::Session, {"durable-client"}), Buffer("durable-record")});
    operations.push_back({BatchOperation::Kind::Erase, session, Buffer()});
    backend.applyBatch(operations);

    backend.get(session, [&](const optional<RecordData>& value) { EXPECT_FALSE(value.has_value()); });
    backend.get(storage::key(RecordKind::Session, {"durable-client"}),
                [&](const optional<RecordData>& value)
                {
                    ASSERT_TRUE(value.has_value());
                    EXPECT_EQ("durable-record", string(value->c_str(), value->bytes()));
                });

    backend.clearNode();
    backend.forEach(prefix, [](const RecordKey&, const RecordData&) { FAIL() << "clearNode left a message"; });
    backend.disconnect();
    EXPECT_FALSE(backend.isConnected());
}

TEST(XMQ_SQLStorageTests, FailedBatchLeavesNoPartialWrite)
{
    TemporarySqliteFile file("atomic");
    SQLStorage           storage(file.uri(), nullptr, 1, false);
    storage.initialize(false);
    storage.connect();

    const auto good = storage::key(RecordKind::Session, {"good"});
    vector<BatchOperation> operations;
    operations.push_back({BatchOperation::Kind::Put, good, Buffer("written")});
    operations.push_back({BatchOperation::Kind::Put, RecordKey("bad-key"), Buffer("bad")});
    EXPECT_THROW(storage.applyBatch(operations), Exception);

    optional<RecordData> value;
    storage.get(good, [&](const optional<RecordData>& found) { value = found; });
    EXPECT_FALSE(value.has_value()) << "the failed transaction must roll back the earlier row";
}

TEST(XMQ_SQLStorageTests, DataSurvivesReconnectAndCleanStartClearsIt)
{
    TemporarySqliteFile file("restart");
    const auto           key = storage::key(RecordKind::Session, {"persistent-client"});
    {
        SQLStorage storage(file.uri(), nullptr, 1, false);
        storage.initialize(false);
        storage.connect();
        storage.put(key, Buffer("persisted"));
    }
    {
        SQLStorage storage(file.uri(), nullptr, 1, false);
        storage.initialize(false);
        storage.connect();
        optional<RecordData> value;
        storage.get(key, [&](const optional<RecordData>& found) { value = found; });
        ASSERT_TRUE(value.has_value());
        EXPECT_EQ("persisted", string(value->c_str(), value->bytes()));
    }
    {
        SQLStorage storage(file.uri(), nullptr, 1, true);
        storage.connect();
        optional<RecordData> value;
        storage.get(key, [&](const optional<RecordData>& found) { value = found; });
        EXPECT_FALSE(value.has_value());
    }
}


class XMQ_SQLServerTests : public ServerTests_Suite
{
protected:
    void SetUp() override
    {
        stopServers();
        m_file = test::uniqueTestPath("xmq_sql_server", ".db");
        const string uri = "sqlite3://localhost/" + m_file.string();
        createServer(TestTcpPortNumber, TestSslPortNumber, TestServicePortNumber, false,
                     "primary", "user", "secret", LogPriority::Error, true, false,
                     [&uri](Settings& settings)
                     {
                         settings.m_persistence.m_uri = uri;
                         settings.m_persistence.m_redis_uri = uri;
                         settings.m_persistence.m_enabled = true;
                     });
    }

    void TearDown() override
    {
        stopServers();
        error_code ec;
        filesystem::remove(m_file, ec);
        filesystem::remove(filesystem::path(m_file.string() + "-wal"), ec);
        filesystem::remove(filesystem::path(m_file.string() + "-shm"), ec);
        ServerTests_Suite::TearDown();
    }

    filesystem::path m_file;
};

TEST_F(XMQ_SQLServerTests, ServerStartsOnSQLiteStorageAndUsesItForState)
{
    ASSERT_TRUE(server());
    const auto backend = server()->getStorageBackend();
    ASSERT_TRUE(backend);
    EXPECT_TRUE(dynamic_pointer_cast<SQLStorage>(backend));
    EXPECT_FALSE(backend->capabilities().cluster);
    EXPECT_FALSE(backend->capabilities().durable);
    EXPECT_TRUE(server()->getStorage()->isPersistent());
    EXPECT_TRUE(backend->isConnected());

    const auto nodeRecord = storage::key(RecordKind::NodeRecord, {server()->getNodeName()});
    optional<RecordData> stored;
    backend->get(nodeRecord, [&](const optional<RecordData>& value) { stored = value; });
    EXPECT_TRUE(stored.has_value()) << "the server did not write its node record to the SQL backend";
}

TEST_F(XMQ_SQLServerTests, ClusterModeIsRefusedOnSQLiteWithClusterCapabilityNamed)
{
    stopServers();
    const string uri = "sqlite3://localhost/" + m_file.string();
    try
    {
        createServer(TestTcpPortNumber, TestSslPortNumber, TestServicePortNumber, false,
                     "primary", "user", "secret", LogPriority::Error, true, false,
                     [&uri](Settings& settings)
                     {
                         settings.m_persistence.m_uri = uri;
                         settings.m_persistence.m_redis_uri = uri;
                         settings.m_persistence.m_enabled = true;
                         settings.m_cluster.m_enabled = true;
                     });
        FAIL() << "cluster mode must be refused on a single-node SQL backend";
    }
    catch (const Exception& error)
    {
        const string message = error.message();
        EXPECT_NE(string::npos, message.find("Cluster mode")) << message;
        EXPECT_NE(string::npos, message.find("cluster=false")) << message;
    }
}

TEST_F(XMQ_SQLServerTests, DurableModeIsRefusedOnSQLite)
{
    stopServers();
    const string uri = "sqlite3://localhost/" + m_file.string();
    try
    {
        createServer(TestTcpPortNumber, TestSslPortNumber, TestServicePortNumber, false,
                     "primary", "user", "secret", LogPriority::Error, true, false,
                     [&uri](Settings& settings)
                     {
                         settings.m_persistence.m_uri = uri;
                         settings.m_persistence.m_redis_uri = uri;
                         settings.m_persistence.m_enabled = true;
                         settings.m_persistence.m_clean_start = false;
                         settings.m_persistence.m_ack_after_store = true;
                         settings.m_persistence.m_max_queued_writes = 0;
                     });
        FAIL() << "durable mode must be refused on SQL storage";
    }
    catch (const Exception& error)
    {
        const string message = error.message();
        EXPECT_NE(string::npos, message.find("Redis")) << message;
        EXPECT_NE(string::npos, message.find("durable=false")) << message;
    }
}

TEST_F(XMQ_SQLServerTests, PersistentSessionAndQueuedMessageSurviveRestartOnSQLite)
{
    const string clientId = "sql-persistent-client";
    {
        auto parameters = make_shared<ConnectMessageParameters>();
        parameters->setClientId(clientId);
        parameters->m_cleanSession = false;
        auto session = ClientSession::factory(server().get(), parameters);
        ASSERT_TRUE(session);

        const auto subscriptionManager = server()->getSubscriptionManager();
        const auto* topic = server()->getTopic("sql/persistent/topic");
        subscriptionManager->subscribe(topic, session, Qos::Qos1, 1234, SubscriptionOptions(Qos::Qos2));
        const auto message = make_shared<mqtt::PublishMessage>(topic, "queued-before-restart");
        message->setQos(Qos::Qos1);
        subscriptionManager->publishMessage(message);
    }

    const auto     backend = server()->getStorageBackend();
    size_t         storedMessages = 0;
    backend->forEach(storage::keyPrefix(RecordKind::SessionMessage, {clientId}),
                     [&](const RecordKey&, const RecordData&) { ++storedMessages; });
    EXPECT_EQ(1U, storedMessages);

    stopServers();
    const string uri = "sqlite3://localhost/" + m_file.string();
    createServer(TestTcpPortNumber, TestSslPortNumber, TestServicePortNumber, false,
                 "primary", "user", "secret", LogPriority::Error, true, false,
                 [&uri](Settings& settings)
                 {
                     settings.m_persistence.m_uri = uri;
                     settings.m_persistence.m_redis_uri = uri;
                     settings.m_persistence.m_enabled = true;
                     settings.m_persistence.m_clean_start = false;
                 });

    const auto restored = server()->getClientSession(clientId);
    ASSERT_TRUE(restored) << "the persistent session was not restored from SQLite";
    EXPECT_FALSE(restored->getSubscribedTo().empty());
    EXPECT_EQ(1U, restored->getInflightQueue()->size());
}
