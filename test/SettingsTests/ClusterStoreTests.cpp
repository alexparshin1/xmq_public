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

#include "test/TestServers.h"
#include "common/DirectoryNames.h"
#include "server/Cluster/NodeIdentity.h"
#include "server/Settings/ClusterStore.h"

#include <gtest/gtest.h>
#include <sptk5/cdatabase>
#include <sptk5/cutils>

#include <filesystem>
#include <thread>
#include <vector>

using namespace std;
using namespace sptk;
using namespace xmq;

namespace {

int processId()
{
#ifdef _WIN32
    return _getpid();
#else
    return ::getpid();
#endif
}

/// PostgreSQL's search_path is taken from PGOPTIONS at connect time, so this is set for the whole
/// suite and restored when it ends.
void setPostgresOptions(const char* value)
{
#ifdef _WIN32
    _putenv_s("PGOPTIONS", value ? value : "");
#else
    if (value) setenv("PGOPTIONS", value, 1);
    else unsetenv("PGOPTIONS");
#endif
}

/// A cluster database made private to this process.
///
/// The farm builds nine images at once, and every one of them runs this suite: against one shared
/// database they drop and create the same two tables under each other - on 2026-12-13 an fc43 run
/// failed nine of these tests with "xmq_node does not exist" immediately after a createSchema()
/// that had just built it, while the other eight images were doing the same thing. The tables have
/// fixed names and the store has no prefix to give them, so the isolation goes one level up: a
/// schema of this process's own on PostgreSQL - selected through search_path, since the store names
/// its tables unqualified - and a database of its own on MySQL.
struct IsolatedDatabase
{
    String name;     ///< PostgreSQL or MySQL, as the report names it.
    String uri;      ///< What the store is given.
    String baseUri;  ///< The shared one, for creating and dropping the isolation itself.
    String schema;   ///< PostgreSQL schema the connections search; the database name on MySQL.
    bool   postgres {false};
};

/// The database a test can use, made private to this process; nothing when the server does not
/// answer.
optional<IsolatedDatabase> prepareIsolatedDatabase(const String& name, const String& baseUri)
{
    const auto postgres = name == "PostgreSQL";
    const auto suffix = "_store_" + to_string(processId());
    const auto slash = baseUri.rfind('/');
    if (slash == String::npos)
    {
        return nullopt;
    }
    IsolatedDatabase database {name, baseUri, baseUri, "xmq" + suffix, postgres};
    if (!postgres)
    {
        database.uri = baseUri.substr(0, slash + 1) + database.schema;
    }

    try
    {
        DatabaseConnectionPool       pool(baseUri, 1);
        const AutoDatabaseConnection connection(pool);
        if (postgres)
        {
            Query drop(connection.connection(), "DROP SCHEMA IF EXISTS " + database.schema + " CASCADE");
            drop.exec();
            Query create(connection.connection(), "CREATE SCHEMA " + database.schema);
            create.exec();
        }
        else
        {
            Query create(connection.connection(), "CREATE DATABASE " + database.schema);
            create.exec();
        }
    }
    catch (const Exception&)
    {
        // No server, or no right to make one: a test that cannot run is not a test that failed.
        return nullopt;
    }

    if (postgres)
    {
        setPostgresOptions(("-c search_path=" + database.schema).c_str());
    }
    return database;
}

void releaseIsolatedDatabase(const IsolatedDatabase& database)
{
    if (database.postgres)
    {
        setPostgresOptions(nullptr);
    }
    try
    {
        DatabaseConnectionPool       pool(database.baseUri, 1);
        const AutoDatabaseConnection connection(pool);
        Query drop(connection.connection(), database.postgres
                                                ? "DROP SCHEMA IF EXISTS " + database.schema + " CASCADE"
                                                : "DROP DATABASE IF EXISTS " + database.schema);
        drop.exec();
    }
    catch (const Exception&)
    {
        // Left behind, which the next run drops again.
    }
}

/// The databases a cluster can use, where a server answers, each made private to this process.
vector<IsolatedDatabase> reachableClusterDatabases()
{
    vector<IsolatedDatabase> databases;

    vector<pair<String, String>> candidates {
        {"PostgreSQL", TestServers::sharedDatabaseUri("dbhost_pg")}};

#if !defined(_WIN32) || !defined(_DEBUG)
    // Not in a Windows debug build: MySQL's client library is release-only there, and a failed
    // connection across two C runtimes corrupts the heap instead of throwing.
    candidates.emplace_back("MySQL", TestServers::sharedDatabaseUri("dbhost_mysql", "mysql"));
#endif

    String covered;
    for (const auto& [name, uri]: candidates)
    {
        if (const auto database = prepareIsolatedDatabase(name, uri); database)
        {
            try
            {
                DatabaseConnectionPool       pool(database->uri, 1);
                const AutoDatabaseConnection connection(pool);
                Query                        probe(connection.connection(), "SELECT 1");
                probe.open();
                probe.close();
            }
            catch (const Exception&)
            {
                // No server here; a test that cannot run is not a test that failed.
                releaseIsolatedDatabase(*database);
                continue;
            }
            databases.push_back(*database);
            covered += (covered.empty() ? "" : ", ") + name;
        }
    }

    COUT("            Cluster databases reached: " << covered << endl);

    return databases;
}

/// Nothing of an earlier run, so that "created" means created. The tables that reference xmq_node go
/// first: the detail listener table, and the extension instances the broker keeps per node.
void dropClusterTables(DatabaseConnectionPool& pool)
{
    for (const auto* table: {"xmq_listener", "xmq_extension_instance", "xmq_node"})
    {
        try
        {
            const AutoDatabaseConnection connection(pool);
            Query                        drop(connection.connection(), String("DROP TABLE ") + table);
            drop.exec();
        }
        catch (const Exception&)
        {
            // Not there, which is where this wanted to get to.
        }
    }
}

/// One schema per test, on every cluster database that answers, and none left behind.
class XMQ_ClusterStoreTests
    : public ::testing::Test
{
protected:
    static void SetUpTestSuite()
    {
        m_isolation = reachableClusterDatabases();
        for (const auto& database: m_isolation)
        {
            m_databases.emplace_back(database.name, database.uri);
        }
    }

    static void TearDownTestSuite()
    {
        for (const auto& database: m_isolation)
        {
            DatabaseConnectionPool pool(database.uri, 1);
            dropClusterTables(pool);
            releaseIsolatedDatabase(database);
        }
        m_isolation.clear();
        m_databases.clear();
    }

    void SetUp() override
    {
        for (const auto& [name, uri]: m_databases)
        {
            DatabaseConnectionPool pool(uri, 1);
            dropClusterTables(pool);
        }
    }

    static vector<pair<String, String>> m_databases;
    static vector<IsolatedDatabase>     m_isolation;
};

vector<pair<String, String>> XMQ_ClusterStoreTests::m_databases;
vector<IsolatedDatabase>     XMQ_ClusterStoreTests::m_isolation;

ClusterStore::Node sampleNode(const String& nodeId)
{
    ClusterStore::Node node;
    node.m_nodeId = nodeId;
    node.m_name = "node-1";
    node.m_hostPort = "localhost:8883";
    node.m_state = "Standalone";
    node.m_redisUri = "redis://localhost:6379";
    node.m_databaseUri = "postgresql://db/xmq";
    node.m_clusterEnabled = true;
    node.m_persistAckAfterStore = true;
    node.m_leaseSeconds = 2;
    node.m_links = 4;
    node.m_queueMaxSize = 1024;
    node.m_queueMaxInflight = 128;
    node.m_queueMaxInflightBytes = 262'144;
    node.m_queueMaxBytes = 1'048'576;
    node.m_globalMaxClients = 7;
    node.m_globalMaxConnections = 21;
    node.m_persistentClientExpiration = 42;
    node.m_maxKeepAlive = 900;
    node.m_messageSizeLimit = 524'288;
    node.m_logging = R"({"log_to":"xmq_server.log","min_log_level":"DEBUG","log_level":{"publish":"DEBUG"}})";
    node.m_alerts = R"({"alerts":{"enabled":true,"rules":[{"name":"cpu-high","metric":"cpu_percent_total","condition":"above","threshold":80,"duration_seconds":60}]}})";
    return node;
}

} // namespace

TEST_F(XMQ_ClusterStoreTests, createsItsSchemaOnEveryClusterDatabaseWeSupport)
{
    for (const auto& [name, uri]: m_databases)
    {
        DatabaseConnectionPool pool(uri, 2);
        ClusterStore           store(make_shared<DatabaseConnectionPool>(uri, 2));

        EXPECT_TRUE(store.isClusterDatabase()) << name;
        EXPECT_NO_THROW(store.createSchema()) << name;

        // Called at every start, so it has to be safe when everything is already there.
        EXPECT_NO_THROW(store.createSchema()) << name << ": creating twice must be harmless";

        EXPECT_FALSE(store.node("00000000-0000-4000-8000-000000000000").has_value())
            << name << ": an unknown node must read as absent";
    }
}

/**
 * Confirm that eight starts at once agree on the schema of a database that has none.
 *
 * Setup: A database with nothing in it, and eight stores of their own - as many as a start has
 * callers, since the settings layer asks for the schema from the server, the control service and
 * every settings path that needs the node row - each calling createSchema() at the same moment.
 *
 * Verification: None of them throws, and what they built is the schema a single start builds. The
 * exclusion inside one process is the mutex in createSchema(); the one across processes is the
 * database's own lock, which this cannot see from here.
 */
TEST_F(XMQ_ClusterStoreTests, concurrentStartsAgreeOnAFreshSchema)
{
    for (const auto& [name, uri]: m_databases)
    {
        SCOPED_TRACE(name);

        constexpr int        starts = 8;
        vector<thread>       threads;
        vector<exception_ptr> failures(starts);
        vector<shared_ptr<ClusterStore>> stores;
        stores.reserve(starts);
        for (int i = 0; i < starts; ++i)
        {
            stores.push_back(make_shared<ClusterStore>(make_shared<DatabaseConnectionPool>(uri, 2)));
        }

        for (int i = 0; i < starts; ++i)
        {
            threads.emplace_back([&stores, &failures, i]
            {
                try
                {
                    stores[i]->createSchema();
                }
                catch (...)
                {
                    failures[i] = current_exception();
                }
            });
        }
        for (auto& thread: threads)
        {
            thread.join();
        }

        for (int i = 0; i < starts; ++i)
        {
            if (!failures[i])
            {
                continue;
            }
            try
            {
                rethrow_exception(failures[i]);
            }
            catch (const Exception& exception)
            {
                FAIL() << name << ": start " << i << " of " << starts << " threw: " << exception.message();
            }
        }

        EXPECT_FALSE(stores.front()->node("00000000-0000-4000-8000-000000000000").has_value())
            << name << ": an unknown node must read as absent after the other starts";
    }
}

TEST_F(XMQ_ClusterStoreTests, aNodeRowKeepsEverySetting)
{
    for (const auto& [name, uri]: m_databases)
    {
        ClusterStore store(make_shared<DatabaseConnectionPool>(uri, 2));
        store.createSchema();

        const String nodeId = "6f1c2b7e-9a3d-4c55-8e21-0b7d5a9c4e10";
        store.insertNode(sampleNode(nodeId));

        const auto stored = store.node(nodeId);
        ASSERT_TRUE(stored.has_value()) << name;
        EXPECT_EQ(nodeId, stored->m_nodeId) << name;
        EXPECT_EQ(String("node-1"), stored->m_name) << name;
        EXPECT_EQ(String("localhost:8883"), stored->m_hostPort) << name;
        EXPECT_EQ(String("Standalone"), stored->m_state) << name;
        EXPECT_EQ(String("redis://localhost:6379"), stored->m_redisUri) << name;
        EXPECT_EQ(String("postgresql://db/xmq"), stored->m_databaseUri) << name;
        EXPECT_TRUE(stored->m_clusterEnabled) << name;
        ASSERT_TRUE(stored->m_persistAckAfterStore.has_value()) << name;
        EXPECT_TRUE(*stored->m_persistAckAfterStore) << name;
        EXPECT_EQ(2, stored->m_leaseSeconds) << name;
        EXPECT_EQ(4, stored->m_links) << name;
        ASSERT_TRUE(stored->m_queueMaxSize.has_value()) << name;
        EXPECT_EQ(1024, *stored->m_queueMaxSize) << name;
        ASSERT_TRUE(stored->m_queueMaxInflight.has_value()) << name;
        EXPECT_EQ(128, *stored->m_queueMaxInflight) << name;
        ASSERT_TRUE(stored->m_queueMaxInflightBytes.has_value()) << name;
        EXPECT_EQ(262'144, *stored->m_queueMaxInflightBytes) << name;
        ASSERT_TRUE(stored->m_queueMaxBytes.has_value()) << name;
        EXPECT_EQ(1'048'576, *stored->m_queueMaxBytes) << name;
        ASSERT_TRUE(stored->m_globalMaxClients.has_value()) << name;
        EXPECT_EQ(7, *stored->m_globalMaxClients) << name;
        ASSERT_TRUE(stored->m_globalMaxConnections.has_value()) << name;
        EXPECT_EQ(21, *stored->m_globalMaxConnections) << name;
        ASSERT_TRUE(stored->m_persistentClientExpiration.has_value()) << name;
        EXPECT_EQ(42, *stored->m_persistentClientExpiration) << name;
        ASSERT_TRUE(stored->m_maxKeepAlive.has_value()) << name;
        EXPECT_EQ(900, *stored->m_maxKeepAlive) << name;
        ASSERT_TRUE(stored->m_messageSizeLimit.has_value()) << name << ": message_size_limit did not come back";
        EXPECT_EQ(524'288, *stored->m_messageSizeLimit) << name;
        ASSERT_TRUE(stored->m_logging.has_value()) << name;
        EXPECT_NE(String::npos, stored->m_logging->find("DEBUG")) << name << ": the logging section was not stored";
        ASSERT_TRUE(stored->m_alerts.has_value()) << name << ": the alerts section was not stored";
        EXPECT_NE(String::npos, stored->m_alerts->find("cpu-high")) << name;

        // What the interface edits is written back through the same row.
        auto changed = *stored;
        changed.m_name = "node-1-renamed";
        changed.m_state = "Joining";
        changed.m_clusterEnabled = false;
        changed.m_persistAckAfterStore = false;
        changed.m_queueMaxSize = 64;
        changed.m_globalMaxClients = 9;
        changed.m_messageSizeLimit = 65'536;
        changed.m_alerts = R"({"alerts":{"enabled":true,"rules":[{"name":"memory-low","metric":"memory_available","condition":"below","threshold":1024}]}})";
        store.updateNode(changed);

        const auto reread = store.node(nodeId);
        ASSERT_TRUE(reread.has_value()) << name;
        EXPECT_EQ(String("node-1-renamed"), reread->m_name) << name;
        EXPECT_EQ(String("Joining"), reread->m_state) << name;
        EXPECT_FALSE(reread->m_clusterEnabled) << name;
        ASSERT_TRUE(reread->m_persistAckAfterStore.has_value()) << name;
        EXPECT_FALSE(*reread->m_persistAckAfterStore) << name;
        ASSERT_TRUE(reread->m_queueMaxSize.has_value()) << name;
        EXPECT_EQ(64, *reread->m_queueMaxSize) << name << ": the edited limit was not written back";
        // A column left alone keeps what it had, which is what makes a partial update by an older
        // tool harmless.
        ASSERT_TRUE(reread->m_queueMaxInflightBytes.has_value()) << name;
        EXPECT_EQ(262'144, *reread->m_queueMaxInflightBytes) << name << ": an untouched field lost its value";
        ASSERT_TRUE(reread->m_queueMaxBytes.has_value()) << name;
        EXPECT_EQ(1'048'576, *reread->m_queueMaxBytes) << name;
        ASSERT_TRUE(reread->m_globalMaxClients.has_value()) << name;
        EXPECT_EQ(9, *reread->m_globalMaxClients) << name << ": the edited limit was not written back";
        ASSERT_TRUE(reread->m_globalMaxConnections.has_value()) << name;
        EXPECT_EQ(21, *reread->m_globalMaxConnections) << name << ": an untouched field lost its value";
        ASSERT_TRUE(reread->m_persistentClientExpiration.has_value()) << name;
        EXPECT_EQ(42, *reread->m_persistentClientExpiration) << name << ": an untouched field lost its value";
        ASSERT_TRUE(reread->m_maxKeepAlive.has_value()) << name;
        EXPECT_EQ(900, *reread->m_maxKeepAlive) << name << ": an untouched field lost its value";
        ASSERT_TRUE(reread->m_messageSizeLimit.has_value()) << name << ": message_size_limit lost its value";
        EXPECT_EQ(65'536, *reread->m_messageSizeLimit) << name << ": the edited message_size_limit was not written back";
        ASSERT_TRUE(reread->m_alerts.has_value()) << name << ": the alerts section did not come back";
        EXPECT_NE(String::npos, reread->m_alerts->find("memory-low")) << name << ": the edited alerts were not written back";

        // One row per node, one node per name: the second declaration of a name is refused by the
        // database, which is the only place that can decide it for every node at once.
        auto duplicate = sampleNode("7a2d3c8f-0b4e-4d66-9f32-1c8e6b0d5a21");
        duplicate.m_name = "node-1-renamed";
        EXPECT_THROW(store.insertNode(duplicate), Exception) << name << ": a duplicate name was accepted";
    }
}

// Reading a row and writing it back unchanged has to leave it unchanged - the interface edits a
// row it has just read, and a field that does not survive that round trip is a field that turns
// into garbage the first time somebody presses Save. Written because the logging section did
// exactly that.
TEST_F(XMQ_ClusterStoreTests, aRowSurvivesBeingReadAndWrittenBackUnchanged)
{
    for (const auto& [name, uri]: m_databases)
    {
        ClusterStore store(make_shared<DatabaseConnectionPool>(uri, 2));
        store.createSchema();

        const String nodeId = "2c7d1e44-5b6a-4f83-9d02-7a1b3c5e6f90";
        auto         inserted = sampleNode(nodeId);
        // Longer than the driver's first fetch buffer, which is what made a text column come back
        // truncated at 256 bytes with its full length reported - a certificate is read the same way.
        inserted.m_certificate = String(1200, '-') + "END CERTIFICATE-";
        store.insertNode(inserted);

        const auto read = store.node(nodeId);
        ASSERT_TRUE(read.has_value()) << name;
        ASSERT_TRUE(read->m_logging.has_value()) << name << ": the logging section did not come back";
        EXPECT_EQ(*inserted.m_logging, *read->m_logging) << name << ": the section changed on the way out";
        ASSERT_TRUE(read->m_alerts.has_value()) << name << ": the alerts section did not come back";
        EXPECT_EQ(*inserted.m_alerts, *read->m_alerts) << name << ": the alerts section changed on the way out";

        EXPECT_EQ(inserted.m_certificate, read->m_certificate) << name << ": the certificate was truncated";
        ASSERT_TRUE(read->m_globalMaxClients.has_value()) << name << ": global_max_clients did not come back";
        EXPECT_EQ(7, *read->m_globalMaxClients) << name;
        ASSERT_TRUE(read->m_globalMaxConnections.has_value()) << name << ": global_max_connections did not come back";
        EXPECT_EQ(21, *read->m_globalMaxConnections) << name;
        ASSERT_TRUE(read->m_persistentClientExpiration.has_value()) << name << ": persistent_client_expiration did not come back";
        EXPECT_EQ(42, *read->m_persistentClientExpiration) << name;
        ASSERT_TRUE(read->m_maxKeepAlive.has_value()) << name << ": max_keepalive did not come back";
        EXPECT_EQ(900, *read->m_maxKeepAlive) << name;
        ASSERT_TRUE(read->m_messageSizeLimit.has_value()) << name << ": message_size_limit did not come back";
        EXPECT_EQ(524'288, *read->m_messageSizeLimit) << name;

        store.updateNode(*read);

        const auto again = store.node(nodeId);
        ASSERT_TRUE(again.has_value()) << name;
        ASSERT_TRUE(again->m_logging.has_value()) << name;
        EXPECT_EQ(*inserted.m_logging, *again->m_logging) << name << ": writing the row back changed it";
        ASSERT_TRUE(again->m_alerts.has_value()) << name << ": the alerts section did not survive";
        EXPECT_EQ(*inserted.m_alerts, *again->m_alerts) << name << ": writing the row back changed the alerts";
        EXPECT_EQ(inserted.m_certificate, again->m_certificate) << name << ": the certificate changed";
        ASSERT_TRUE(again->m_globalMaxClients.has_value()) << name << ": global_max_clients did not survive";
        EXPECT_EQ(7, *again->m_globalMaxClients) << name;
        ASSERT_TRUE(again->m_globalMaxConnections.has_value()) << name << ": global_max_connections did not survive";
        EXPECT_EQ(21, *again->m_globalMaxConnections) << name;
        ASSERT_TRUE(again->m_persistentClientExpiration.has_value()) << name << ": persistent_client_expiration did not survive";
        EXPECT_EQ(42, *again->m_persistentClientExpiration) << name;
        ASSERT_TRUE(again->m_maxKeepAlive.has_value()) << name << ": max_keepalive did not survive";
        EXPECT_EQ(900, *again->m_maxKeepAlive) << name;
        ASSERT_TRUE(again->m_messageSizeLimit.has_value()) << name << ": message_size_limit did not survive";
        EXPECT_EQ(524'288, *again->m_messageSizeLimit) << name;
    }
}

TEST_F(XMQ_ClusterStoreTests, sqliteIsNotAClusterDatabase)
{
    const auto path = filesystem::temp_directory_path() / ("xmq_cluster_store_" + to_string(::getpid()) + ".db");
    filesystem::remove(path);

    ClusterStore store(make_shared<DatabaseConnectionPool>(DirectoryNames::sqliteUri(path), 1));
    EXPECT_FALSE(store.isClusterDatabase()) << "a file on one machine cannot be a cluster's store";

    filesystem::remove(path);
}

TEST_F(XMQ_ClusterStoreTests, removesTheObsoleteInvitationTableWithoutChangingNodeConfigurations)
{
    for (const auto& [name, uri]: m_databases)
    {
        ClusterStore store(make_shared<DatabaseConnectionPool>(uri, 2));
        store.createSchema();
        const String nodeId = "5e2f1a9d-7c4b-4e68-9d30-2a8c7f6b1d04";
        store.insertNode(sampleNode(nodeId));
        {
            DatabaseConnectionPool pool(uri, 1);
            const AutoDatabaseConnection connection(pool);
            Query create(connection.connection(),
                         "CREATE TABLE xmq_cluster_invitation (node_id varchar(36) PRIMARY KEY, "
                         "inviter_host_port varchar(255), expires_at varchar(40))");
            ASSERT_NO_THROW(create.exec()) << name;
            Query insert(connection.connection(), "INSERT INTO xmq_cluster_invitation (node_id) VALUES (:node_id)");
            insert.param("node_id") = nodeId;
            insert.exec();
        }
        for (const auto* state: {"Not Clustered", "Invited", "Refused", "Expired"})
        {
            auto legacy = sampleNode(cluster::NodeIdentity::generate());
            legacy.m_name = state;
            legacy.m_state = state;
            store.insertNode(legacy);
        }
        ASSERT_NO_THROW(store.createSchema()) << name;
        EXPECT_NO_THROW(store.createSchema()) << name << ": migration must be idempotent";
        const auto node = store.node(nodeId);
        ASSERT_TRUE(node.has_value()) << name;
        EXPECT_EQ("node-1", node->m_name) << name;
        EXPECT_EQ("Standalone", node->m_state) << name;
        EXPECT_TRUE(node->m_clusterEnabled) << name << ": a current configuration must not be changed";
        for (const auto* state: {"Not Clustered", "Invited", "Refused", "Expired"})
        {
            const auto legacy = store.nodeByName(state);
            ASSERT_TRUE(legacy.has_value()) << name;
            EXPECT_EQ("Standalone", legacy->m_state) << name;
            EXPECT_FALSE(legacy->m_clusterEnabled) << name;
            EXPECT_EQ("redis://localhost:6379", legacy->m_redisUri) << name;
        }
        DatabaseConnectionPool pool(uri, 1);
        const AutoDatabaseConnection connection(pool);
        Query probe(connection.connection(), "SELECT node_id FROM xmq_cluster_invitation");
        EXPECT_THROW(probe.open(), Exception) << name << ": the obsolete table remains";
    }
}

TEST_F(XMQ_ClusterStoreTests, removeNodeRemovesItsRow)
{
    for (const auto& [name, uri]: m_databases)
    {
        ClusterStore store(make_shared<DatabaseConnectionPool>(uri, 2));
        store.createSchema();

        const String nodeId = "3c8b6a2e-9d17-4f53-8e24-1b7c5d9f0a36";
        store.insertNode(sampleNode(nodeId));

        store.removeNode(nodeId);

        EXPECT_FALSE(store.node(nodeId).has_value()) << name << ": the node is still declared";
        EXPECT_EQ(0U, store.nodes().size()) << name << ": the node is still listed";

        DatabaseConnectionPool     pool(uri, 2);
        const AutoDatabaseConnection connection(pool);
        Query count(connection.connection(), "SELECT count(*) AS count FROM xmq_listener");
        count.open();
        EXPECT_EQ(0, count["count"].asInteger()) << name << ": a listener row outlived its node";
    }
}

/// The listeners are rows in their own table, and the JSON in the node row is what an older build
/// still reads - it has to survive the trip in both directions, key paths included.
TEST_F(XMQ_ClusterStoreTests, listenersAreRowsBesideTheNode)
{
    const String listeners =
        R"({"listener":[)"
        R"({"id":1,"name":"Not Encrypted","bind_ip":"0.0.0.0","port":1883,"threads":4,"protocol":"MQTT","enable":true},)"
        R"({"id":2,"name":"Encrypted","bind_ip":"0.0.0.0","port":8883,"threads":4,"protocol":"MQTT+SSL","enable":false})"
        R"(],"ssl_keys":{"keyfile":"/etc/xmq/node.key","certfile":"/etc/xmq/node.crt","verify_depth":"0"}})";

    for (const auto& [name, uri]: m_databases)
    {
        ClusterStore store(make_shared<DatabaseConnectionPool>(uri, 2));
        store.createSchema();

        const String nodeId = "4d9e8f7a-1b2c-4d3e-9f40-5a6b7c8d9e01";
        auto         node = sampleNode(nodeId);
        node.m_listeners = listeners;
        store.insertNode(node);

        DatabaseConnectionPool pool(uri, 2);

        // The table has one row per listener, in the order the array declared them.
        {
            const AutoDatabaseConnection connection(pool);
            Query query(connection.connection(),
                        "SELECT name, port, enable, protocol FROM xmq_listener"
                        " WHERE node_id = :node_id ORDER BY listener_id");
            query.param("node_id") = nodeId;
            query.open();

            ASSERT_FALSE(query.eof()) << name << ": no listener row was written";
            EXPECT_EQ(String("Not Encrypted"), query["name"].asString()) << name;
            EXPECT_EQ(1883, query["port"].asInteger()) << name;
            EXPECT_EQ(1, query["enable"].asInteger()) << name;
            EXPECT_EQ(String("MQTT"), query["protocol"].asString()) << name;

            query.next();
            ASSERT_FALSE(query.eof()) << name << ": the second listener is missing";
            EXPECT_EQ(String("Encrypted"), query["name"].asString()) << name;
            EXPECT_EQ(8883, query["port"].asInteger()) << name;
            EXPECT_EQ(0, query["enable"].asInteger()) << name;
            EXPECT_EQ(String("MQTT+SSL"), query["protocol"].asString()) << name;

            query.next();
            EXPECT_TRUE(query.eof()) << name << ": a third listener row appeared";
            query.close();
        }

        // Read back: the array is the table's, and the key paths - which the table does not hold,
        // because they name files on this machine - are still in the JSON.
        const auto stored = store.node(nodeId);
        ASSERT_TRUE(stored.has_value()) << name;
        ASSERT_TRUE(stored->m_listeners.has_value()) << name << ": the listeners were lost";
        EXPECT_NE(String::npos, stored->m_listeners->find("8883")) << name << ": the table's rows were not read";
        EXPECT_NE(String::npos, stored->m_listeners->find("node.key"))
            << name << ": the TLS key paths were dropped from the JSON";

        // A save leaves nothing behind: one listener now, and the row of the one that is gone is
        // deleted by its id.
        auto changed = *stored;
        changed.m_listeners = R"({"listener":[{"id":1,"name":"Only","bind_ip":"0.0.0.0","port":1884,"threads":2,"protocol":"MQTT","enable":true}],"ssl_keys":{"keyfile":"/etc/xmq/node.key","certfile":"/etc/xmq/node.crt","verify_depth":"0"}})";
        store.updateNode(changed);
        {
            const AutoDatabaseConnection connection(pool);
            Query count(connection.connection(),
                        "SELECT count(*) AS count FROM xmq_listener WHERE node_id = :node_id");
            count.param("node_id") = nodeId;
            count.open();
            EXPECT_EQ(1, count["count"].asInteger()) << name << ": a removed listener left its row behind";
            count.close();
        }

        // A row written before the table existed: the rows are gone, the column still holds the
        // listeners, and reading the node has to keep working.
        {
            const AutoDatabaseConnection connection(pool);
            Query remove(connection.connection(), "DELETE FROM xmq_listener WHERE node_id = :node_id");
            remove.param("node_id") = nodeId;
            remove.exec();
        }
        const auto legacy = store.node(nodeId);
        ASSERT_TRUE(legacy.has_value()) << name;
        ASSERT_TRUE(legacy->m_listeners.has_value()) << name << ": a legacy row lost its listeners";
        EXPECT_NE(String::npos, legacy->m_listeners->find("1884")) << name;

        // And the next save moves them into the table, which is the whole migration.
        store.updateNode(*legacy);
        {
            const AutoDatabaseConnection connection(pool);
            Query count(connection.connection(),
                        "SELECT count(*) AS count FROM xmq_listener WHERE node_id = :node_id");
            count.param("node_id") = nodeId;
            count.open();
            EXPECT_EQ(1, count["count"].asInteger()) << name << ": a legacy row was not migrated into the table";
            count.close();
        }

        // The other way round: rows only, no column - an administrator editing the table directly,
        // or a database where the column has been retired. The node still reads, and what it reads
        // has to be text the settings layer can parse.
        {
            const AutoDatabaseConnection connection(pool);
            Query clear(connection.connection(),
                        "UPDATE xmq_node SET listeners_json = NULL WHERE node_id = :node_id");
            clear.param("node_id") = nodeId;
            clear.exec();
        }
        const auto fromRows = store.node(nodeId);
        ASSERT_TRUE(fromRows.has_value()) << name;
        ASSERT_TRUE(fromRows->m_listeners.has_value()) << name << ": the rows were not read without the column";
        EXPECT_NE(String::npos, fromRows->m_listeners->find("1884")) << name;
        EXPECT_NE(String::npos, fromRows->m_listeners->find("ssl_keys"))
            << name << ": the JSON is missing an element the reader requires";
    }
}

/// The row's key is the listener's own id, and a save keeps it: a listener that carries the id of
/// its row is updated in place - so the interface keeps the id it shows - a new listener is
/// inserted with the id the database assigns, and a listener that is gone is deleted by its id.
TEST_F(XMQ_ClusterStoreTests, aListenerKeepsItsRowIdWhenItIsChanged)
{
    const auto listenerText = [](const String& id, const char* name, const char* protocol, const int port)
    {
        return String("{") + (id.empty() ? String() : String("\"id\":") + id + String(",")) +
               String("\"name\":\"") + name + String("\",\"bind_ip\":\"0.0.0.0\",\"port\":") +
               to_string(port) + String(",\"threads\":4,\"protocol\":\"") + protocol +
               String("\",\"enable\":true}");
    };
    const auto listeners = [&listenerText](const String& first, const String& second)
    {
        auto array = first;
        if (!second.empty())
        {
            array += String(",") + second;
        }
        return String(R"({"listener":[)") + array +
               String(R"(],"ssl_keys":{"keyfile":"/etc/xmq/node.key","certfile":"/etc/xmq/node.crt","verify_depth":"0"}})");
    };

    for (const auto& [name, uri]: m_databases)
    {
        ClusterStore store(make_shared<DatabaseConnectionPool>(uri, 2));
        store.createSchema();

        const String nodeId = "9a7b5c3d-2e1f-4a6b-8c9d-0e1f2a3b4c5d";
        auto         node = sampleNode(nodeId);
        node.m_name = "node-listener-ids";
        node.m_listeners = listeners(listenerText("", "Not Encrypted", "MQTT", 1883),
                                     listenerText("", "Encrypted", "MQTT+SSL", 8883));
        store.insertNode(node);

        const auto ids = store.listenerIds(nodeId);
        ASSERT_EQ(2U, ids.size()) << name << ": the rows were not written";
        EXPECT_LT(ids[0], ids[1]) << name << ": the rows are not in the order the node declares them";

        // The first listener changes its port. Its id is the row, so the row and the id stay.
        node.m_listeners = listeners(listenerText(to_string(ids[0]), "Not Encrypted", "MQTT", 1884),
                                     listenerText(to_string(ids[1]), "Encrypted", "MQTT+SSL", 8883));
        store.updateNode(node);
        EXPECT_EQ(ids, store.listenerIds(nodeId)) << name << ": an edited listener was given a new id";

        {
            DatabaseConnectionPool       pool(uri, 2);
            const AutoDatabaseConnection connection(pool);
            Query                        query(connection.connection(),
                                               "SELECT port FROM xmq_listener WHERE listener_id = :listener_id");
            query.param("listener_id") = ids[0];
            query.open();
            ASSERT_FALSE(query.eof()) << name << ": the row of the edited listener is gone";
            EXPECT_EQ(1884, query["port"].asInteger()) << name << ": the edit did not reach the row";
            query.close();
        }

        // The second listener is removed: its row goes by its id, and the first keeps hers.
        node.m_listeners = listeners(listenerText(to_string(ids[0]), "Not Encrypted", "MQTT", 1884), "");
        store.updateNode(node);

        const auto left = store.listenerIds(nodeId);
        ASSERT_EQ(1U, left.size()) << name << ": the removed listener left its row behind";
        EXPECT_EQ(ids[0], left[0]) << name << ": the remaining listener lost its id";
    }
}

/// A listener table of the earlier shape - its key was (node_id, position), so the key was a
/// foreign key and the order was a column - is rebuilt: the key is the listener's own generated id
/// now, and `position` is gone.
TEST_F(XMQ_ClusterStoreTests, anEarlierListenerTableIsRebuiltWithItsOwnKey)
{
    for (const auto& [name, uri]: m_databases)
    {
        {
            DatabaseConnectionPool       pool(uri, 2);
            const AutoDatabaseConnection connection(pool);
            Query drop(connection.connection(), "DROP TABLE IF EXISTS xmq_listener");
            drop.exec();
            Query create(connection.connection(),
                         "CREATE TABLE xmq_listener ("
                         " node_id varchar(36) NOT NULL,"
                         " position int NOT NULL,"
                         " listener_id int,"
                         " name varchar(80),"
                         " CONSTRAINT pk_xmq_listener PRIMARY KEY (node_id, position))");
            create.exec();
        }

        ClusterStore store(make_shared<DatabaseConnectionPool>(uri, 2));
        EXPECT_NO_THROW(store.createSchema()) << name << ": the earlier table was not rebuilt";

        {
            DatabaseConnectionPool       pool(uri, 2);
            const AutoDatabaseConnection connection(pool);

            Query key(connection.connection(), "SELECT listener_id, name FROM xmq_listener LIMIT 1");
            EXPECT_NO_THROW(key.open()) << name << ": the rebuilt table has no listener_id";
            key.close();

            Query position(connection.connection(), "SELECT position FROM xmq_listener LIMIT 1");
            EXPECT_THROW(position.open(), Exception) << name << ": position is still a column";
        }
    }
}

/// A row another node placed for this one carries a GUID that node invented. The joining node
/// brings the GUID of its own identity file, so the row changes key - its listeners with it -
/// rather than being duplicated or left behind under the old one.
TEST_F(XMQ_ClusterStoreTests, aPlacedRowIsReKeyedToTheJoiningNodesIdentity)
{
    const String placedId = "1a2b3c4d-5e6f-4a7b-8c9d-0e1f2a3b4c5d";
    const String joiningId = "9f8e7d6c-5b4a-4392-8170-6f5e4d3c2b1a";

    for (const auto& [name, uri]: m_databases)
    {
        ClusterStore store(make_shared<DatabaseConnectionPool>(uri, 2));
        store.createSchema();

        auto placed = sampleNode(placedId);
        placed.m_name = "joining-node";
        placed.m_listeners =
            R"({"listener":[)"
            R"({"name":"Not Encrypted","bind_ip":"0.0.0.0","port":1883,"threads":4,"protocol":"MQTT","enable":true},)"
            R"({"name":"Encrypted","bind_ip":"0.0.0.0","port":8883,"threads":4,"protocol":"MQTT+SSL","enable":true})"
            R"(],"ssl_keys":{"keyfile":"/etc/xmq/node.key","certfile":"/etc/xmq/node.crt","verify_depth":"0"}})";
        store.insertNode(placed);
        ASSERT_TRUE(store.hasListenerRows(placedId)) << name;

        auto joining = *store.node(placedId);
        joining.m_nodeId = joiningId;
        joining.m_hostPort = "localhost:1884";
        store.rekeyNode(placedId, joining);

        EXPECT_FALSE(store.node(placedId).has_value()) << name << ": the row is still under the placed key";
        EXPECT_FALSE(store.hasListenerRows(placedId)) << name << ": the listeners stayed under the placed key";

        const auto rekeyed = store.node(joiningId);
        ASSERT_TRUE(rekeyed.has_value()) << name << ": the row did not move to the joining node's key";
        EXPECT_EQ(String("joining-node"), rekeyed->m_name) << name;
        EXPECT_EQ(String("localhost:1884"), rekeyed->m_hostPort) << name;
        ASSERT_TRUE(rekeyed->m_listeners.has_value()) << name;
        EXPECT_NE(String::npos, rekeyed->m_listeners->find("8883")) << name << ": the listeners were lost";
        EXPECT_TRUE(store.hasListenerRows(joiningId)) << name;
    }
}

TEST_F(XMQ_ClusterStoreTests, hasListenerRowsTellsANodeWithListenersFromOneWithout)
{
    for (const auto& [name, uri]: m_databases)
    {
        ClusterStore store(make_shared<DatabaseConnectionPool>(uri, 2));
        store.createSchema();

        const String withListeners = "6c1f8e44-2b3a-4d55-8f7e-1a2b3c4d5e6f";
        auto         node = sampleNode(withListeners);
        node.m_name = "node-with-listeners";
        node.m_listeners =
            R"({"listener":[{"id":1,"name":"Only","bind_ip":"0.0.0.0","port":1883,"threads":1,"protocol":"MQTT","enable":true}],)"
            R"("ssl_keys":{"keyfile":"/etc/xmq/node.key","certfile":"/etc/xmq/node.crt","verify_depth":"0"}})";
        store.insertNode(node);
        EXPECT_TRUE(store.hasListenerRows(withListeners)) << name;

        const String without = "7d2f9e55-3c4b-4e66-9a8f-2b3c4d5e6f70";
        auto         bare = sampleNode(without);
        bare.m_name = "node-without-listeners";
        store.insertNode(bare);
        EXPECT_FALSE(store.hasListenerRows(without)) << name;

        // A node whose listeners are removed keeps no row behind, so the next start may take them
        // from the file again.
        auto cleared = *store.node(withListeners);
        cleared.m_listeners = nullopt;
        store.updateNode(cleared);
        EXPECT_FALSE(store.hasListenerRows(withListeners)) << name;
    }
}

/// The node row and its listener rows are one change, in one transaction: a listener set the store
/// cannot read must not leave the new row behind, saying one thing while the table says another.
TEST_F(XMQ_ClusterStoreTests, aListenerWriteThatFailsLeavesTheNodeRowAsItWas)
{
    for (const auto& [name, uri]: m_databases)
    {
        ClusterStore store(make_shared<DatabaseConnectionPool>(uri, 2));
        store.createSchema();

        const String nodeId = "1e6b4a72-9c34-4f18-b7d2-3a5c8e0f1d69";
        auto         node = sampleNode(nodeId);
        node.m_listeners =
            R"({"listener":[{"id":1,"name":"Only","bind_ip":"0.0.0.0","port":1883,"threads":1,)"
            R"("protocol":"MQTT","enable":true}],"ssl_keys":{"keyfile":"/etc/xmq/node.key",)"
            R"("certfile":"/etc/xmq/node.crt","verify_depth":"0"}})";
        store.insertNode(node);
        ASSERT_TRUE(store.hasListenerRows(nodeId)) << name;

        auto broken = *store.node(nodeId);
        broken.m_name = "renamed";
        broken.m_listeners = "this is not a listener document";
        EXPECT_THROW(store.updateNode(broken), Exception) << name << ": an unreadable set was accepted";

        const auto kept = store.node(nodeId);
        ASSERT_TRUE(kept.has_value()) << name;
        EXPECT_EQ(String("node-1"), kept->m_name) << name << ": the row change survived a failed listener write";
        EXPECT_TRUE(store.hasListenerRows(nodeId)) << name << ": the old rows were removed by a failed write";
    }
}

TEST_F(XMQ_ClusterStoreTests, theStoredStateIsKeptApartFromTheComputedOne)
{
    for (const auto& [name, uri]: m_databases)
    {
        ClusterStore store(make_shared<DatabaseConnectionPool>(uri, 2));
        store.createSchema();

        const String nodeId = "8d4c1f3b-2e67-4a95-9f08-5c3d7b1e6a24";
        store.insertNode(sampleNode(nodeId));

        auto [state, error] = store.stateOf(nodeId);
        EXPECT_EQ(String("Standalone"), state) << name;
        EXPECT_TRUE(error.empty()) << name;

        // The state the interface writes: Joining while admission is in progress, Failed with the
        // reason once a join does not happen. Clustered and Offline never reach the table - the
        // screen computes those from Redis.
        auto row = store.node(nodeId);
        row->m_state = "Joining";
        store.updateNode(*row);

        tie(state, error) = store.stateOf(nodeId);
        EXPECT_EQ(String("Joining"), state) << name;

        row->m_state = "Failed";
        row->m_lastError = "the storage did not answer";
        store.updateNode(*row);

        tie(state, error) = store.stateOf(nodeId);
        EXPECT_EQ(String("Failed"), state) << name;
        EXPECT_EQ(String("the storage did not answer"), error) << name;

        store.removeNode(nodeId);
        tie(state, error) = store.stateOf(nodeId);
        EXPECT_TRUE(state.empty() && error.empty()) << name << ": a removed node has no stored state";
    }
}

TEST_F(XMQ_ClusterStoreTests, removingConfigurationKeepsATombstoneAndHidesItFromTheList)
{
    for (const auto& [name, uri]: m_databases)
    {
        ClusterStore store(make_shared<DatabaseConnectionPool>(uri, 2));
        store.createSchema();
        const String id = "00000000-0000-4000-8000-000000000099";
        auto row = sampleNode(id);
        store.insertNode(row);
        store.removeConfiguration(id);
        const auto removed = store.node(id);
        ASSERT_TRUE(removed.has_value());
        EXPECT_EQ("Removed", removed->m_state);
        EXPECT_FALSE(removed->m_clusterEnabled);
        EXPECT_TRUE(store.nodes().empty());
        EXPECT_THROW(store.insertNode(row), Exception) << name;
    }
}

TEST_F(XMQ_ClusterStoreTests, listenerOptionsSurviveTheDetailRows)
{
    const String listeners =
        R"({"listener":[)"
        R"({"id":1,"name":"IPv6 edge","bind_ip":"0.0.0.0","port":1883,"threads":4,"protocol":"MQTT","enable":true,)"
        R"("max_qos":1,"use_username_as_clientid":true,"max_topic_alias_broker":7,"socket_domain":"ipv6"},)"
        R"({"id":2,"name":"Plain","bind_ip":"0.0.0.0","port":1884,"threads":1,"protocol":"MQTT","enable":true})"
        R"(],"ssl_keys":{"keyfile":"/etc/xmq/node.key","certfile":"/etc/xmq/node.crt","verify_depth":"0"}})";

    for (const auto& [name, uri]: m_databases)
    {
        ClusterStore store(make_shared<DatabaseConnectionPool>(uri, 2));
        store.createSchema();

        const String nodeId = "4d9e8f7a-1b2c-4d3e-9f40-5a6b7c8d9e02";
        auto         node = sampleNode(nodeId);
        node.m_name = "listener-options-row";
        node.m_listeners = listeners;
        store.insertNode(node);

        {
            DatabaseConnectionPool       pool(uri, 2);
            const AutoDatabaseConnection connection(pool);
            Query query(connection.connection(),
                        "SELECT max_qos, use_username_as_clientid, max_topic_alias_broker, socket_domain,"
                        " port FROM xmq_listener WHERE node_id = :node_id ORDER BY listener_id");
            query.param("node_id") = nodeId;
            query.open();
            ASSERT_FALSE(query.eof()) << name;
            EXPECT_EQ(1, query["max_qos"].asInteger()) << name;
            EXPECT_EQ(1, query["use_username_as_clientid"].asInteger()) << name;
            EXPECT_EQ(7, query["max_topic_alias_broker"].asInteger()) << name;
            EXPECT_EQ(String("ipv6"), query["socket_domain"].asString()) << name;
            query.next();
            ASSERT_FALSE(query.eof()) << name;
            EXPECT_TRUE(query["max_qos"].isNull()) << name;
            EXPECT_TRUE(query["use_username_as_clientid"].isNull()) << name;
            EXPECT_TRUE(query["max_topic_alias_broker"].isNull()) << name;
            EXPECT_TRUE(query["socket_domain"].isNull()) << name;
            query.close();
        }

        const auto stored = store.node(nodeId);
        ASSERT_TRUE(stored.has_value()) << name;
        ASSERT_TRUE(stored->m_listeners.has_value()) << name;
        EXPECT_NE(String::npos, stored->m_listeners->find("\"max_qos\":1")) << name << stored->m_listeners->c_str();
        EXPECT_NE(String::npos, stored->m_listeners->find("\"use_username_as_clientid\":true")) << name;
        EXPECT_NE(String::npos, stored->m_listeners->find("\"max_topic_alias_broker\":7")) << name;
        EXPECT_NE(String::npos, stored->m_listeners->find("\"socket_domain\":\"ipv6\"")) << name;

        auto changed = *stored;
        changed.m_listeners = String(changed.m_listeners->c_str())
                                  .replace("\"max_qos\":1", "\"max_qos\":2")
                                  .replace("\"socket_domain\":\"ipv6\"", "\"socket_domain\":\"ipv4\"");
        store.updateNode(changed);
        const auto reread = store.node(nodeId);
        ASSERT_TRUE(reread.has_value()) << name;
        ASSERT_TRUE(reread->m_listeners.has_value()) << name;
        EXPECT_NE(String::npos, reread->m_listeners->find("\"max_qos\":2")) << name;
        EXPECT_NE(String::npos, reread->m_listeners->find("\"socket_domain\":\"ipv4\"")) << name;
    }
}

TEST_F(XMQ_ClusterStoreTests, theBridgeEraTableIsDroppedWhenTheSchemaIsCreated)
{
    for (const auto& [name, uri]: m_databases)
    {
        DatabaseConnectionPool pool(uri, 2);
        {
            const AutoDatabaseConnection connection(pool);
            Query create(connection.connection(),
                         "CREATE TABLE xmq_node (id int primary key, node_state int, node_name varchar(128),"
                         " settings varchar(4096), connected_nodes varchar(4096), updated timestamp)");
            create.exec();
        }

        // The old shape cannot be read as the new one; creating the schema replaces it, so a
        // database that saw the bridge era comes out with today's table and no leftovers.
        ClusterStore store(make_shared<DatabaseConnectionPool>(uri, 2));
        EXPECT_NO_THROW(store.createSchema()) << name;
        EXPECT_NO_THROW(store.insertNode(sampleNode("9b1e5d7a-4c28-4f76-8e03-6a2d0c9b4e57"))) << name;
        EXPECT_TRUE(store.node("9b1e5d7a-4c28-4f76-8e03-6a2d0c9b4e57").has_value()) << name;
    }
}
