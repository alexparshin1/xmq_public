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
#include <vector>

using namespace std;
using namespace sptk;
using namespace xmq;

namespace {

/// The databases a cluster can use, where a server answers. SQLite is deliberately not among them:
/// the store reports it as not a cluster database, which is a test of its own.
vector<pair<String, String>> reachableClusterDatabases()
{
    vector<pair<String, String>> databases;

    vector<pair<String, String>> candidates {
        {"PostgreSQL", TestServers::sharedDatabaseUri("dbhost_pg")}};

#if !defined(_WIN32) || !defined(_DEBUG)
    // Not in a Windows debug build: MySQL's client library is release-only there, and a failed
    // connection across two C runtimes corrupts the heap instead of throwing.
    candidates.emplace_back("MySQL", TestServers::sharedDatabaseUri("dbhost_mysql", "mysql"));
#endif

    for (const auto& [name, uri]: candidates)
    {
        try
        {
            DatabaseConnectionPool       pool(uri, 1);
            const AutoDatabaseConnection connection(pool);
            Query                        probe(connection.connection(), "SELECT 1");
            probe.open();
            probe.close();
            databases.emplace_back(name, uri);
        }
        catch (const Exception&)
        {
            // No server here; a test that cannot run is not a test that failed.
        }
    }

    String covered;
    for (const auto& [name, uri]: databases)
    {
        covered += (covered.empty() ? "" : ", ") + name;
    }
    COUT("            Cluster databases reached: " << covered << endl);

    return databases;
}

/// Nothing of an earlier run, so that "created" means created.
void dropClusterTables(DatabaseConnectionPool& pool)
{
    for (const auto* table: {"xmq_node"})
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
        m_databases = reachableClusterDatabases();
    }

    static void TearDownTestSuite()
    {
        for (const auto& [name, uri]: m_databases)
        {
            DatabaseConnectionPool pool(uri, 1);
            dropClusterTables(pool);
        }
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
};

vector<pair<String, String>> XMQ_ClusterStoreTests::m_databases;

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
    node.m_queueMaxBytes = 1'048'576;
    node.m_globalMaxClients = 7;
    node.m_globalMaxConnections = 21;
    node.m_persistentClientExpiration = 42;
    node.m_maxKeepAlive = 900;
    node.m_logging = R"({"log_to":"xmq_server.log","min_log_level":"DEBUG","log_level":{"publish":"DEBUG"}})";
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
        ASSERT_TRUE(stored->m_logging.has_value()) << name;
        EXPECT_NE(String::npos, stored->m_logging->find("DEBUG")) << name << ": the logging section was not stored";

        // What the interface edits is written back through the same row.
        auto changed = *stored;
        changed.m_name = "node-1-renamed";
        changed.m_state = "Joining";
        changed.m_clusterEnabled = false;
        changed.m_persistAckAfterStore = false;
        changed.m_queueMaxSize = 64;
        changed.m_globalMaxClients = 9;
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

        EXPECT_EQ(inserted.m_certificate, read->m_certificate) << name << ": the certificate was truncated";
        ASSERT_TRUE(read->m_globalMaxClients.has_value()) << name << ": global_max_clients did not come back";
        EXPECT_EQ(7, *read->m_globalMaxClients) << name;
        ASSERT_TRUE(read->m_globalMaxConnections.has_value()) << name << ": global_max_connections did not come back";
        EXPECT_EQ(21, *read->m_globalMaxConnections) << name;
        ASSERT_TRUE(read->m_persistentClientExpiration.has_value()) << name << ": persistent_client_expiration did not come back";
        EXPECT_EQ(42, *read->m_persistentClientExpiration) << name;
        ASSERT_TRUE(read->m_maxKeepAlive.has_value()) << name << ": max_keepalive did not come back";
        EXPECT_EQ(900, *read->m_maxKeepAlive) << name;

        store.updateNode(*read);

        const auto again = store.node(nodeId);
        ASSERT_TRUE(again.has_value()) << name;
        ASSERT_TRUE(again->m_logging.has_value()) << name;
        EXPECT_EQ(*inserted.m_logging, *again->m_logging) << name << ": writing the row back changed it";
        EXPECT_EQ(inserted.m_certificate, again->m_certificate) << name << ": the certificate changed";
        ASSERT_TRUE(again->m_globalMaxClients.has_value()) << name << ": global_max_clients did not survive";
        EXPECT_EQ(7, *again->m_globalMaxClients) << name;
        ASSERT_TRUE(again->m_globalMaxConnections.has_value()) << name << ": global_max_connections did not survive";
        EXPECT_EQ(21, *again->m_globalMaxConnections) << name;
        ASSERT_TRUE(again->m_persistentClientExpiration.has_value()) << name << ": persistent_client_expiration did not survive";
        EXPECT_EQ(42, *again->m_persistentClientExpiration) << name;
        ASSERT_TRUE(again->m_maxKeepAlive.has_value()) << name << ": max_keepalive did not survive";
        EXPECT_EQ(900, *again->m_maxKeepAlive) << name;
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
