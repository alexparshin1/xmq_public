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

#include "common/DirectoryNames.h"
#include "server/Settings/SchemaPolicyStore.h"
#include "test/TestServers.h"
#include "test/TestTimeout.h"

#include <gtest/gtest.h>

#include <filesystem>
#include <vector>

using namespace std;
using namespace sptk;
using namespace xmq;

namespace {

/// Every database this build can reach, so the schema is proven where it will actually run rather
/// than only on the one that needs no server.
vector<pair<String, String>> reachableDatabases()
{
    vector<pair<String, String>> databases;

    const auto sqlite = filesystem::temp_directory_path() /
                        ("xmq_schema_policy_store_" + to_string(::getpid()) + ".db");
    test::removeQuietly(sqlite);
    databases.emplace_back("SQLite3", DirectoryNames::sqliteUri(sqlite));

#if !defined(_WIN32) || !defined(_DEBUG)
    // Not in a Windows debug build. MySQL ships its Windows client library release-only, so the
    // probe would cross two runtimes and corrupt the heap before a single test has run.
    vector<pair<String, String>> candidates {
        {"PostgreSQL", TestServers::sharedDatabaseUri("dbhost_pg")},
        {"MySQL", TestServers::sharedDatabaseUri("dbhost_mysql", "mysql")}};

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
            // Not every developer's machine has one of these, and a schema test that cannot run is
            // not a schema test that failed.
        }
    }
#endif

    return databases;
}

void dropPolicyTable(DatabaseConnectionPool& pool)
{
    try
    {
        const AutoDatabaseConnection connection(pool);
        Query                        drop(connection.connection(), "DROP TABLE xmq_schema_policy");
        drop.exec();
    }
    catch (const Exception&)
    {
        // Not there, which is where this wanted to get to.
    }
}

/**
 * @brief One fresh schema per test, on every database that answers, and none left behind.
 *
 * The servers are shared - PostgreSQL and MySQL both live on the build host alongside the Redis
 * the whole farm uses - so the table is dropped before and after every test.
 */
class XMQ_SchemaPolicyStoreTests
    : public testing::Test
{
protected:
    static void SetUpTestSuite()
    {
        m_databases = reachableDatabases();
    }

    static void TearDownTestSuite()
    {
        for (const auto& [name, uri]: m_databases)
        {
            DatabaseConnectionPool pool(uri, 1);
            dropPolicyTable(pool);
        }
        m_databases.clear();
    }

    void SetUp() override
    {
        ASSERT_FALSE(m_databases.empty()) << "no database answered, so nothing could be tested";
        for (const auto& [name, uri]: m_databases)
        {
            DatabaseConnectionPool pool(uri, 1);
            dropPolicyTable(pool);
            SchemaPolicyStore(make_shared<DatabaseConnectionPool>(uri, 2)).createSchema();
        }
    }

    static std::vector<std::pair<String, String>> m_databases;
};

std::vector<std::pair<String, String>> XMQ_SchemaPolicyStoreTests::m_databases;

SchemaPolicyStore::Row rejectRow(const std::string& name, const std::string& filter = "sensors/+",
                                 const std::string& schema = R"({"type":"number"})")
{
    SchemaPolicyStore::Row row;
    row.m_name = name;
    row.m_topicFilter = filter;
    row.m_schemaJson = schema;
    row.m_enabled = true;
    row.m_action = SchemaPolicyStore::Action::Reject;
    return row;
}

} // namespace

TEST_F(XMQ_SchemaPolicyStoreTests, insertListFindUpdateRemoveRoundTrip)
{
    for (const auto& [name, uri]: m_databases)
    {
        SCOPED_TRACE(name);
        auto store = SchemaPolicyStore(make_shared<DatabaseConnectionPool>(uri, 2));
        auto row = rejectRow("numbers");
        const auto id = store.insert(row);
        EXPECT_GT(id, 0);

        auto listed = store.list();
        ASSERT_EQ(1U, listed.size());
        EXPECT_EQ("numbers", listed[0].m_name);
        EXPECT_EQ("sensors/+", listed[0].m_topicFilter);
        EXPECT_EQ("reject", SchemaPolicyStore::actionName(listed[0].m_action));
        EXPECT_TRUE(listed[0].m_enabled);

        const auto found = store.find(id);
        ASSERT_TRUE(found.has_value());
        EXPECT_EQ("numbers", found->m_name);

        auto edit = *found;
        edit.m_topicFilter = "sensors/temperature/#";
        edit.m_schemaJson = R"({"minimum":0})";
        store.update(edit);
        const auto updated = store.find(id);
        ASSERT_TRUE(updated.has_value());
        EXPECT_EQ("sensors/temperature/#", updated->m_topicFilter);
        EXPECT_EQ(R"({"minimum":0})", updated->m_schemaJson);

        store.remove(id);
        EXPECT_EQ(0U, store.list().size());
        EXPECT_FALSE(store.find(id).has_value());
    }
}

TEST_F(XMQ_SchemaPolicyStoreTests, duplicateNameIsRefused)
{
    for (const auto& [name, uri]: m_databases)
    {
        SCOPED_TRACE(name);
        auto store = SchemaPolicyStore(make_shared<DatabaseConnectionPool>(uri, 2));
        store.insert(rejectRow("numbers"));
        auto second = rejectRow("numbers", "sensors/other/#");
        EXPECT_THROW(store.insert(second), sptk::Exception);
        // A different spelling of the same name is also a duplicate (case-insensitive).
        auto third = rejectRow("NUMBERS");
        EXPECT_THROW(store.insert(third), sptk::Exception);
    }
}

TEST_F(XMQ_SchemaPolicyStoreTests, setEnabledTogglesWithoutLosingTheRow)
{
    for (const auto& [name, uri]: m_databases)
    {
        SCOPED_TRACE(name);
        auto store = SchemaPolicyStore(make_shared<DatabaseConnectionPool>(uri, 2));
        const auto id = store.insert(rejectRow("numbers"));
        store.setEnabled(id, false);
        const auto found = store.find(id);
        ASSERT_TRUE(found.has_value());
        EXPECT_FALSE(found->m_enabled);
        store.setEnabled(id, true);
        EXPECT_TRUE(store.find(id)->m_enabled);
    }
}

TEST_F(XMQ_SchemaPolicyStoreTests, redirectRowKeepsItsTopicAndAction)
{
    for (const auto& [name, uri]: m_databases)
    {
        SCOPED_TRACE(name);
        auto store = SchemaPolicyStore(make_shared<DatabaseConnectionPool>(uri, 2));
        auto row = rejectRow("reading");
        row.m_action = SchemaPolicyStore::Action::Redirect;
        row.m_redirectTopic = "redirect/reading";
        row.m_userProperties = "origin=policy\nreason=invalid";
        const auto id = store.insert(row);
        const auto found = store.find(id);
        ASSERT_TRUE(found.has_value());
        EXPECT_EQ("redirect", SchemaPolicyStore::actionName(found->m_action));
        EXPECT_EQ("redirect/reading", found->m_redirectTopic);
        EXPECT_EQ("origin=policy\nreason=invalid", found->m_userProperties);
        EXPECT_EQ("drop", SchemaPolicyStore::actionName(SchemaPolicyStore::Action::Drop));
        EXPECT_EQ("disconnect", SchemaPolicyStore::actionName(SchemaPolicyStore::Action::Disconnect));
        EXPECT_EQ(SchemaPolicyStore::Action::Drop, SchemaPolicyStore::actionFromName("drop"));
        EXPECT_EQ(SchemaPolicyStore::Action::Disconnect, SchemaPolicyStore::actionFromName("disconnect"));
        EXPECT_THROW((void)SchemaPolicyStore::actionFromName("nonsense"), sptk::Exception);
    }
}

TEST_F(XMQ_SchemaPolicyStoreTests, listKeepsCreationOrderForEvaluation)
{
    for (const auto& [name, uri]: m_databases)
    {
        SCOPED_TRACE(name);
        auto store = SchemaPolicyStore(make_shared<DatabaseConnectionPool>(uri, 2));
        store.insert(rejectRow("zebra"));
        store.insert(rejectRow("alpha"));
        const auto rows = store.list();
        ASSERT_EQ(2U, rows.size());
        EXPECT_EQ("zebra", rows[0].m_name) << "the first rule created decides first, not alphabetically";
        EXPECT_EQ("alpha", rows[1].m_name);
    }
}

TEST_F(XMQ_SchemaPolicyStoreTests, createSchemaIsIdempotentAndEmptyListIsAllowed)
{
    for (const auto& [name, uri]: m_databases)
    {
        SCOPED_TRACE(name);
        auto store = SchemaPolicyStore(make_shared<DatabaseConnectionPool>(uri, 2));
        // Called at every load; the second call must be a no-op.
        store.createSchema();
        store.createSchema();
        EXPECT_EQ(0U, store.list().size());
    }
}
