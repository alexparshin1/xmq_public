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
#include "server/PublishSchemaPolicies.h"
#include "server/SchemaPolicyLoading.h"
#include "server/Settings/SchemaPolicyStore.h"
#include "server/Settings/Settings.h"
#include "test/TestServers.h"
#include "test/TestTimeout.h"
#ifdef XMQ_SPTK_JSON_SCHEMA
#include <sptk5/xdoc/JsonSchema.h>
#endif

#include <gtest/gtest.h>

#include <filesystem>
#include <fstream>

using namespace std;
using namespace sptk;
using namespace xmq;

namespace {

class SchemaPolicyLoadingTests : public testing::Test
{
protected:
    void SetUp() override
    {
        m_directory = test::uniqueTestPath("xmq-schema-loading-");
        filesystem::create_directories(m_directory);
        m_configurationFile = m_directory / "xmq_server.conf";
        Settings::createConfiguration(m_configurationFile, m_directory / "no_such_template.conf");
        m_settings = std::make_shared<Settings>();
        m_settings->loadConfiguration(m_configurationFile);
        ASSERT_TRUE(m_settings->accountsPool()) << "the default accounts database is a SQLite file beside the configuration";
    }

    void TearDown() override
    {
        m_settings.reset(); // close the database before the directory goes
        test::removeAllQuietly(m_directory);
    }

    void writeFile(const char* file, const char* text) const
    {
        ofstream output(m_directory / file);
        output << text;
        output.close();
        EXPECT_TRUE(output.good());
    }

    filesystem::path m_directory;
    filesystem::path m_configurationFile;
    std::shared_ptr<Settings> m_settings;
};

#ifdef XMQ_SPTK_JSON_SCHEMA

TEST_F(SchemaPolicyLoadingTests, emptyStoreImportsTheFileOnceAndAnnouncesIt)
{
    if (!sptk::xdoc::JsonSchema::available())
        GTEST_SKIP() << "SPTK schema validation is disabled";
    writeFile("xmq_publish_schemas.json", R"({"sensors/+":"numbers.json"})");
    writeFile("numbers.json", R"({"type":"number"})");

    auto init = loadSchemaPolicies(*m_settings, true);
    ASSERT_NE(nullptr, init.policies);
    EXPECT_NE("", init.notice) << "the import is announced once, at the start";

    // The store holds the file's entries now.
    SchemaPolicyStore store(m_settings->accountsPool());
    const auto rows = store.list();
    ASSERT_EQ(1U, rows.size());
    EXPECT_EQ("sensors/+", rows[0].m_topicFilter);
    EXPECT_EQ("reject", SchemaPolicyStore::actionName(rows[0].m_action));
}

TEST_F(SchemaPolicyLoadingTests, aSteadyStateReloadDoesNotReimportDeletedPolicies)
{
    if (!sptk::xdoc::JsonSchema::available())
        GTEST_SKIP() << "SPTK schema validation is disabled";
    writeFile("xmq_publish_schemas.json", R"({"sensors/+":"numbers.json"})");
    writeFile("numbers.json", R"({"type":"number"})");

    auto first = loadSchemaPolicies(*m_settings, true);
    ASSERT_NE(nullptr, first.policies);

    // Every policy deleted through the store: a reload must not resurrect the file.
    SchemaPolicyStore store(m_settings->accountsPool());
    for (const auto& row: store.list())
    {
        store.remove(row.m_id);
    }
    ASSERT_EQ(0U, store.list().size());

    auto steady = loadSchemaPolicies(*m_settings, false);
    EXPECT_EQ(nullptr, steady.policies) << "an empty store must not fall back to the file";
    EXPECT_EQ("", steady.notice) << "an empty store must not announce an import";
    EXPECT_EQ(0U, store.list().size()) << "the reload must not re-import the file";
}

TEST_F(SchemaPolicyLoadingTests, reloadAfterDeleteDoesNotImportButStartDoes)
{
    if (!sptk::xdoc::JsonSchema::available())
        GTEST_SKIP() << "SPTK schema validation is disabled";
    writeFile("xmq_publish_schemas.json", R"({"sensors/+":"numbers.json"})");
    writeFile("numbers.json", R"({"type":"number"})");

    // First start: the file is imported.
    loadSchemaPolicies(*m_settings, true);

    // Another start on the same database, still with the file present: the store is not empty,
    // so nothing is imported and the notice stays empty.
    auto second = loadSchemaPolicies(*m_settings, true);
    ASSERT_NE(nullptr, second.policies);
    EXPECT_EQ("", second.notice);

    // The import is not a steady-state thing: after a steady-state reload with an empty
    // store the policies are gone. A following start re-imports (the store is empty, the file
    // is there) - a fresh first boot, not a reload.
    SchemaPolicyStore store(m_settings->accountsPool());
    for (const auto& row: store.list())
    {
        store.remove(row.m_id);
    }
    auto startAgain = loadSchemaPolicies(*m_settings, true);
    ASSERT_NE(nullptr, startAgain.policies);
    EXPECT_NE("", startAgain.notice);
    EXPECT_EQ(1U, store.list().size());
}

// The no-database path is unchanged code: loadSchemaPolicies delegates to the untouched
// PublishSchemaPolicies::load, covered by PublishSchemaPoliciesTests.cpp.

TEST_F(SchemaPolicyLoadingTests, disabledPoliciesAreKeptButNotEnforced)
{
    if (!sptk::xdoc::JsonSchema::available())
        GTEST_SKIP() << "SPTK schema validation is disabled";
    writeFile("xmq_publish_schemas.json", R"({"sensors/+":"numbers.json"})");
    writeFile("numbers.json", R"({"type":"number"})");

    auto init = loadSchemaPolicies(*m_settings, true);
    ASSERT_NE(nullptr, init.policies);

    SchemaPolicyStore store(m_settings->accountsPool());
    for (const auto& row: store.list())
    {
        store.setEnabled(row.m_id, false);
    }
    auto after = loadSchemaPolicies(*m_settings, false);
    EXPECT_EQ(nullptr, after.policies) << "a disabled policy is kept in the store but not enforced";
    // The row is still there.
    EXPECT_EQ(1U, store.list().size());
}

#endif
} // namespace
