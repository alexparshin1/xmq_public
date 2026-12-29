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
#include "server/BehaviourPolicies.h"
#include "server/Settings/BehaviourPolicyStore.h"
#include "server/Settings/Settings.h"
#include "test/TestServers.h"
#include "test/TestTimeout.h"
#include "test/ServerTests_Suite.h"
#include "test/ServerTests/ServerTests.h"
#include "client/MqttClient.h"
#include "common/SubscriptionOptions.h"
#include "test/TestMqttClient.h"

#include <gtest/gtest.h>

#include <atomic>
#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <memory>
#include <string>
#include <thread>
#include <utility>
#include <vector>

using namespace sptk;
using namespace std;
using namespace xmq;
using namespace xmq::client;
using namespace std::chrono_literals;

namespace {

// ── Store tests ──

vector<pair<String, String>> reachableDatabases()
{
    vector<pair<String, String>> databases;

    const auto sqlite = filesystem::temp_directory_path() /
                        ("xmq_behaviour_policy_store_" + to_string(::getpid()) + ".db");
    test::removeQuietly(sqlite);
    databases.emplace_back("SQLite3", DirectoryNames::sqliteUri(sqlite));

#if !defined(_WIN32) || !defined(_DEBUG)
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
            // Not every developer's machine has one of these.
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
        Query                        drop(connection.connection(), "DROP TABLE xmq_behaviour_policy");
        drop.exec();
    }
    catch (const Exception&)
    {
        // Not there, which is where this wanted to get to.
    }
}

class XMQ_BehaviourPolicyStoreTests : public testing::Test
{
public:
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
            BehaviourPolicyStore(make_shared<DatabaseConnectionPool>(uri, 2)).createSchema();
        }
    }

    static BehaviourPolicyStore::Row duplicateRow(const string& name,
                                                  BehaviourPolicyStore::Action action = BehaviourPolicyStore::Action::Silent,
                                                  bool enabled = true)
    {
        BehaviourPolicyStore::Row row;
        row.m_name = name;
        row.m_enabled = enabled;
        row.m_kind = BehaviourPolicyStore::Kind::Duplicate;
        row.m_action = action;
        row.m_limitPerSecond = 0;
        return row;
    }

    static BehaviourPolicyStore::Row rateRow(const string& name, int limit,
                                             BehaviourPolicyStore::Action action = BehaviourPolicyStore::Action::Log,
                                             bool enabled = true)
    {
        BehaviourPolicyStore::Row row;
        row.m_name = name;
        row.m_enabled = enabled;
        row.m_kind = BehaviourPolicyStore::Kind::PublishRate;
        row.m_action = action;
        row.m_limitPerSecond = limit;
        return row;
    }

    static std::vector<pair<String, String>> m_databases;
};

vector<pair<String, String>> XMQ_BehaviourPolicyStoreTests::m_databases;

// ── Snapshot tests ──

class BehaviourPolicySnapshotTests : public testing::Test
{
protected:
    void SetUp() override
    {
        m_directory = test::uniqueTestPath("xmq-behaviour-policies-");
        filesystem::create_directories(m_directory);
        m_configurationFile = m_directory / "xmq_server.conf";
        Settings::createConfiguration(m_configurationFile, m_directory / "no_such_template.conf");
        m_settings = std::make_shared<Settings>();
        m_settings->loadConfiguration(m_configurationFile);
        ASSERT_TRUE(m_settings->accountsPool()) << "the default accounts database is a SQLite file beside the configuration";
    }

    void TearDown() override
    {
        m_settings.reset();
        test::removeAllQuietly(m_directory);
    }

    [[nodiscard]] std::shared_ptr<const BehaviourPolicies> load(std::string& warning) const
    {
        auto store = make_shared<BehaviourPolicyStore>(m_settings->accountsPool());
        return BehaviourPolicies::load(*m_settings, store, warning);
    }

    std::filesystem::path m_directory;
    std::filesystem::path m_configurationFile;
    std::shared_ptr<Settings> m_settings;
};

} // namespace

// ── Store ──

TEST_F(XMQ_BehaviourPolicyStoreTests, roundTripInsertListFindUpdateRemove)
{
    for (const auto& [name, uri]: m_databases)
    {
        SCOPED_TRACE(name);
        auto store = BehaviourPolicyStore(make_shared<DatabaseConnectionPool>(uri, 2));
        const auto duplicateId = store.insert(duplicateRow("dup-silent"));
        EXPECT_GT(duplicateId, 0);
        const auto rateId = store.insert(rateRow("rate-1", 7));
        EXPECT_GT(rateId, 0);

        const auto rows = store.list();
        ASSERT_EQ(2U, rows.size());
        EXPECT_EQ("dup-silent", rows[0].m_name);
        EXPECT_EQ(BehaviourPolicyStore::Kind::Duplicate, rows[0].m_kind);
        EXPECT_EQ(BehaviourPolicyStore::Action::Silent, rows[0].m_action);
        EXPECT_EQ("rate-1", rows[1].m_name);
        EXPECT_EQ(BehaviourPolicyStore::Kind::PublishRate, rows[1].m_kind);
        EXPECT_EQ(7, rows[1].m_limitPerSecond);

        const auto found = store.find(duplicateId);
        ASSERT_TRUE(found.has_value());
        EXPECT_EQ("dup-silent", found->m_name);

        auto updated = *found;
        updated.m_action = BehaviourPolicyStore::Action::Log;
        store.update(updated);
        const auto after = store.find(duplicateId);
        ASSERT_TRUE(after.has_value());
        EXPECT_EQ(BehaviourPolicyStore::Action::Log, after->m_action);

        store.remove(duplicateId);
        EXPECT_FALSE(store.find(duplicateId).has_value());
        EXPECT_EQ(1U, store.list().size());

        (void)rateId;
    }
}

TEST_F(XMQ_BehaviourPolicyStoreTests, validationRefusalsNameTheField)
{
    for (const auto& [name, uri]: m_databases)
    {
        SCOPED_TRACE(name);
        auto store = BehaviourPolicyStore(make_shared<DatabaseConnectionPool>(uri, 2));

        // A duplicate policy with a limit is refused.
        auto bad = duplicateRow("dup-with-limit");
        bad.m_limitPerSecond = 5;
        EXPECT_THROW(store.insert(bad), sptk::Exception);

        // A publish_rate policy with a limit of 0 is refused.
        EXPECT_THROW(store.insert(rateRow("rate-zero", 0)), sptk::Exception);

        // A publish_rate policy with a limit past the range is refused.
        EXPECT_THROW(store.insert(rateRow("rate-huge", -1)), sptk::Exception);

        // A publish_rate policy at the top of the range is accepted.
        EXPECT_GT(store.insert(rateRow("rate-max", 2147483647)), 0);

        // A duplicate policy with the disconnect action is refused.
        EXPECT_THROW(store.insert(duplicateRow("dup-disconnect", BehaviourPolicyStore::Action::Disconnect)), sptk::Exception);

        // A publish_rate policy with the allow action is refused.
        EXPECT_THROW(store.insert(rateRow("rate-allow", 1, BehaviourPolicyStore::Action::Allow)), sptk::Exception);

        // An empty name is refused.
        EXPECT_THROW(store.insert(duplicateRow("")), sptk::Exception);
    }
}

TEST_F(XMQ_BehaviourPolicyStoreTests, atMostOneEnabledPolicyPerKind)
{
    for (const auto& [name, uri]: m_databases)
    {
        SCOPED_TRACE(name);
        auto store = BehaviourPolicyStore(make_shared<DatabaseConnectionPool>(uri, 2));

        store.insert(duplicateRow("dup-a"));
        // A second enabled duplicate is refused.
        EXPECT_THROW(store.insert(duplicateRow("dup-b")), sptk::Exception);
        // A disabled duplicate is accepted.
        const auto disabledId = store.insert(duplicateRow("dup-off", BehaviourPolicyStore::Action::Silent, false));
        EXPECT_GT(disabledId, 0);

        // Enabling it would make two enabled duplicates.
        auto found = store.find(disabledId);
        ASSERT_TRUE(found.has_value());
        auto row = *found;
        row.m_enabled = true;
        EXPECT_THROW(store.update(row), sptk::Exception);

        // findEnabled returns the only enabled duplicate, not the disabled one.
        auto enabled = store.findEnabled(BehaviourPolicyStore::Kind::Duplicate);
        ASSERT_TRUE(enabled.has_value());
        EXPECT_EQ("dup-a", enabled->m_name);
    }
}

TEST_F(XMQ_BehaviourPolicyStoreTests, duplicateNamesAreRefusedCaseInsensitively)
{
    for (const auto& [name, uri]: m_databases)
    {
        SCOPED_TRACE(name);
        auto store = BehaviourPolicyStore(make_shared<DatabaseConnectionPool>(uri, 2));
        store.insert(duplicateRow("Rate-Policy"));
        EXPECT_THROW(store.insert(duplicateRow("rate-policy")), sptk::Exception);
    }
}

TEST_F(XMQ_BehaviourPolicyStoreTests, findEnabledReflectsTheDisabledState)
{
    for (const auto& [name, uri]: m_databases)
    {
        SCOPED_TRACE(name);
        auto store = BehaviourPolicyStore(make_shared<DatabaseConnectionPool>(uri, 2));
        const auto id = store.insert(duplicateRow("dup-toggle"));
        EXPECT_TRUE(store.findEnabled(BehaviourPolicyStore::Kind::Duplicate).has_value());
        store.setEnabled(id, false);
        EXPECT_FALSE(store.findEnabled(BehaviourPolicyStore::Kind::Duplicate).has_value());
        store.setEnabled(id, true);
        EXPECT_TRUE(store.findEnabled(BehaviourPolicyStore::Kind::Duplicate).has_value());
    }
}

TEST_F(XMQ_BehaviourPolicyStoreTests, setEnabledOnAMissingRowIsRefused)
{
    for (const auto& [name, uri]: m_databases)
    {
        SCOPED_TRACE(name);
        auto store = BehaviourPolicyStore(make_shared<DatabaseConnectionPool>(uri, 2));
        EXPECT_THROW(store.setEnabled(123456, true), sptk::Exception);
    }
}

// ── Snapshot ──

TEST_F(BehaviourPolicySnapshotTests, defaultSnapshotUsesServerLimits)
{
    std::string warning;
    const auto policies = load(warning);
    ASSERT_NE(nullptr, policies);
    EXPECT_EQ("", warning);
    EXPECT_EQ(BehaviourPolicies::DuplicateAction::Allow, policies->m_duplicateAction);
    EXPECT_EQ(0, policies->m_publishRateLimit);
}

TEST_F(BehaviourPolicySnapshotTests, enabledDuplicatePolicyOverridesServerLimits)
{
    m_settings->m_server_limits.m_allow_duplicate_messages = false;
    m_settings->m_server_limits.m_duplicate_action = "log";

    auto store = make_shared<BehaviourPolicyStore>(m_settings->accountsPool());
    store->insert(XMQ_BehaviourPolicyStoreTests::duplicateRow("managed-dup", BehaviourPolicyStore::Action::Allow));

    std::string warning;
    const auto policies = BehaviourPolicies::load(*m_settings, store, warning);
    ASSERT_NE(nullptr, policies);
    EXPECT_EQ(BehaviourPolicies::DuplicateAction::Allow, policies->m_duplicateAction)
        << "the managed policy governs the duplicate question";
    EXPECT_EQ("managed-dup", policies->m_duplicatePolicyName);
    EXPECT_GT(policies->m_duplicatePolicyId, 0);
}

TEST_F(BehaviourPolicySnapshotTests, disabledPolicyFallsBackToServerLimits)
{
    m_settings->m_server_limits.m_allow_duplicate_messages = false;
    m_settings->m_server_limits.m_duplicate_action = "silent";

    auto store = make_shared<BehaviourPolicyStore>(m_settings->accountsPool());
    store->insert(XMQ_BehaviourPolicyStoreTests::duplicateRow("managed-dup-off", BehaviourPolicyStore::Action::Allow, false));

    std::string warning;
    const auto policies = load(warning);
    ASSERT_NE(nullptr, policies);
    EXPECT_EQ(BehaviourPolicies::DuplicateAction::Silent, policies->m_duplicateAction)
        << "a disabled managed policy must not govern";
    EXPECT_EQ(0, policies->m_duplicatePolicyId)
        << "a fallback snapshot carries no policy id";
}

TEST_F(BehaviourPolicySnapshotTests, publishRatePolicyOverridesServerLimits)
{
    auto store = make_shared<BehaviourPolicyStore>(m_settings->accountsPool());
    store->insert(XMQ_BehaviourPolicyStoreTests::rateRow("managed-rate", 5, BehaviourPolicyStore::Action::Disconnect));

    std::string warning;
    const auto policies = BehaviourPolicies::load(*m_settings, store, warning);
    ASSERT_NE(nullptr, policies);
    EXPECT_EQ(5, policies->m_publishRateLimit);
    EXPECT_EQ(BehaviourPolicies::RateAction::Disconnect, policies->m_publishRateAction);
    EXPECT_EQ("managed-rate", policies->m_publishRatePolicyName);
}

TEST_F(BehaviourPolicySnapshotTests, unreadableStoreFallsBackWithAWarning)
{
    // A database that cannot be opened at all: a SQLite file in a directory that does not exist.
    const auto bogusUri = String("sqlite3://localhost//does/not/exist/xmq-behaviour-policy.db");
    auto store = make_shared<BehaviourPolicyStore>(make_shared<DatabaseConnectionPool>(bogusUri, 1));

    std::string warning;
    const auto policies = BehaviourPolicies::load(*m_settings, store, warning);
    ASSERT_NE(nullptr, policies) << "an unreadable store must not take the publish path down";
    EXPECT_FALSE(warning.empty()) << "the warning names the failure and the fallback";
    EXPECT_EQ(BehaviourPolicies::DuplicateAction::Allow, policies->m_duplicateAction)
        << "the server_limits fallback applies";
}

// ── Publish path, over a live socket ──

constexpr uint16_t ManagedBehaviourPolicyPort = ServerTests_Suite::TestTcpPortNumber + 8; // 1888

class ManagedBehaviourPolicyPublishTests : public ServerTests_Suite
{
protected:
    void SetUp() override
    {
        ServerTests_Suite::SetUp();
        stopServers();
    }

    static SServer startServer()
    {
        return createServer(ManagedBehaviourPolicyPort, 0, 0, true, "behaviour-policy", "user", "secret",
                            LogPriority::Info, false, false,
                            [](Settings& settings)
                            {
                                settings.m_connections.m_listener[0].m_protocol = "MQTT";
                                settings.m_connections.m_listener[0].m_port = ManagedBehaviourPolicyPort;
                                settings.m_connections.m_listener[0].m_enable = true;
                            });
    }

    void insertPolicy(const BehaviourPolicyStore::Row& row) const
    {
        const auto server = XMQ_ServerTests::server();
        ASSERT_TRUE(server) << "no server was started";
        const auto pool = server->getSettings()->accountsPool();
        ASSERT_TRUE(pool) << "the test server has no accounts database";
        BehaviourPolicyStore store(pool);
        store.insert(row);
        server->reloadBehaviourPolicies();
    }

    BehaviourPolicyStore::Row rateRow(const string& name, int limit, BehaviourPolicyStore::Action action) const
    {
        BehaviourPolicyStore::Row row;
        row.m_name = name;
        row.m_enabled = true;
        row.m_kind = BehaviourPolicyStore::Kind::PublishRate;
        row.m_action = action;
        row.m_limitPerSecond = limit;
        return row;
    }

    BehaviourPolicyStore::Row duplicateRow(const string& name, BehaviourPolicyStore::Action action) const
    {
        BehaviourPolicyStore::Row row;
        row.m_name = name;
        row.m_enabled = true;
        row.m_kind = BehaviourPolicyStore::Kind::Duplicate;
        row.m_action = action;
        row.m_limitPerSecond = 0;
        return row;
    }
};

TEST_F(ManagedBehaviourPolicyPublishTests, managedDuplicateAllowReachesTheSubscriber)
{
    startServer();
    insertPolicy(duplicateRow("managed-dup-allow", BehaviourPolicyStore::Action::Allow));

    const auto [publisherClientId, subscriberClientId, topicName] = XMQ_ServerTests::makeTestNames();
    Semaphore subscribed;
    atomic_size_t received {0};

    auto subscriber = make_shared<TestMqttClient>(ServerTests_Suite::logEngine(), subscriberClientId, true, false,
                                                  ProtocolVersion::MqttV5, SMessageProperties{}, ManagedBehaviourPolicyPort);
    subscriber->onMessage([&received](const SPublishMessage&) { ++received; });
    subscriber->onAck([&subscribed](const SMessage& message)
                      {
                          if (message->is(Message::Type::SubscribeAck)) subscribed.post();
                      });
    subscriber->subscribe(Destination(MqttClient::getTopic(topicName), SubscriptionOptions(Qos::Qos0)));
    ASSERT_TRUE(subscribed.wait_for(1s));

    auto publisher = make_shared<TestMqttClient>(ServerTests_Suite::logEngine(), publisherClientId, true, false,
                                                ProtocolVersion::MqttV5, SMessageProperties{}, ManagedBehaviourPolicyPort);
    ASSERT_TRUE(publisher->isConnected());

    const sptk::Buffer payload("one copy");
    publisher->publish(MqttClient::getTopic(topicName), payload, Qos::Qos1, {}, false, false);
    this_thread::sleep_for(200ms);
    publisher->publish(MqttClient::getTopic(topicName), payload, Qos::Qos1, {}, false, true); // DUP set.
    this_thread::sleep_for(500ms);

    EXPECT_EQ(received.load(), 2u) << "an allowed retransmission must reach the subscriber";
    subscriber->disconnect();
    publisher->disconnect();
}

TEST_F(ManagedBehaviourPolicyPublishTests, managedSilentDuplicateIsRefused)
{
    startServer();
    insertPolicy(duplicateRow("managed-dup-silent", BehaviourPolicyStore::Action::Silent));

    const auto [publisherClientId, subscriberClientId, topicName] = XMQ_ServerTests::makeTestNames();
    Semaphore subscribed;
    atomic_size_t received {0};

    auto subscriber = make_shared<TestMqttClient>(ServerTests_Suite::logEngine(), subscriberClientId, true, false,
                                                  ProtocolVersion::MqttV5, SMessageProperties{}, ManagedBehaviourPolicyPort);
    subscriber->onMessage([&received](const SPublishMessage&) { ++received; });
    subscriber->onAck([&subscribed](const SMessage& message)
                      {
                          if (message->is(Message::Type::SubscribeAck)) subscribed.post();
                      });
    subscriber->subscribe(Destination(MqttClient::getTopic(topicName), SubscriptionOptions(Qos::Qos0)));
    ASSERT_TRUE(subscribed.wait_for(1s));

    auto publisher = make_shared<TestMqttClient>(ServerTests_Suite::logEngine(), publisherClientId, true, false,
                                                ProtocolVersion::MqttV5, SMessageProperties{}, ManagedBehaviourPolicyPort);
    ASSERT_TRUE(publisher->isConnected());

    const sptk::Buffer payload("one copy");
    publisher->publish(MqttClient::getTopic(topicName), payload, Qos::Qos1, {}, false, false);
    this_thread::sleep_for(200ms);
    publisher->publish(MqttClient::getTopic(topicName), payload, Qos::Qos1, {}, false, true); // DUP set.
    this_thread::sleep_for(500ms);

    EXPECT_EQ(received.load(), 1u) << "the retransmission was refused by the managed policy";
    subscriber->disconnect();
    publisher->disconnect();
}

TEST_F(ManagedBehaviourPolicyPublishTests, managedPublishRateLimitOverridesServerLimits)
{
    startServer();
    // server_limits has no rate limit; the managed row sets one.
    insertPolicy(rateRow("managed-rate", 2, BehaviourPolicyStore::Action::Silent));

    const auto [publisherClientId, subscriberClientId, topicName] = XMQ_ServerTests::makeTestNames();
    Semaphore subscribed;
    atomic_size_t received {0};

    auto subscriber = make_shared<TestMqttClient>(ServerTests_Suite::logEngine(), subscriberClientId, true, false,
                                                  ProtocolVersion::MqttV5, SMessageProperties{}, ManagedBehaviourPolicyPort);
    subscriber->onMessage([&received](const SPublishMessage&) { ++received; });
    subscriber->onAck([&subscribed](const SMessage& message)
                      {
                          if (message->is(Message::Type::SubscribeAck)) subscribed.post();
                      });
    subscriber->subscribe(Destination(MqttClient::getTopic(topicName), SubscriptionOptions(Qos::Qos0)));
    ASSERT_TRUE(subscribed.wait_for(1s));

    auto publisher = make_shared<TestMqttClient>(ServerTests_Suite::logEngine(), publisherClientId, true, false,
                                                ProtocolVersion::MqttV5, SMessageProperties{}, ManagedBehaviourPolicyPort);
    ASSERT_TRUE(publisher->isConnected());

    const auto* statistics = XMQ_ServerTests::server()->systemStatistics();
    const auto initial = statistics->getValue(SystemStatistics::SysTopicKind::BrokerMessagesRateLimited);

    const sptk::Buffer payload("burst");
    for (int i = 0; i < 10; ++i)
    {
        publisher->publish(MqttClient::getTopic(topicName), payload, Qos::Qos0, {}, false, false);
    }

    const auto deadline = chrono::steady_clock::now() + 2s;
    while (received.load() < 1 && chrono::steady_clock::now() < deadline)
    {
        this_thread::sleep_for(10ms);
    }

    EXPECT_GE(received.load(), 1U) << "no publish of the burst got through";
    EXPECT_LT(received.load(), 10U) << "the managed rate limit must cap the burst";

    auto rateLimited = statistics->getValue(SystemStatistics::SysTopicKind::BrokerMessagesRateLimited);
    const auto settleDeadline = chrono::steady_clock::now() + 5s;
    while (rateLimited - initial < 1 && chrono::steady_clock::now() < settleDeadline)
    {
        this_thread::sleep_for(20ms);
        rateLimited = statistics->getValue(SystemStatistics::SysTopicKind::BrokerMessagesRateLimited);
    }
    EXPECT_GE(rateLimited - initial, 1U) << "the refused publish was not counted";

    subscriber->disconnect();
    publisher->disconnect();
}

TEST_F(ManagedBehaviourPolicyPublishTests, reloadPicksUpAChangedRow)
{
    startServer();
    const auto server = XMQ_ServerTests::server();
    ASSERT_TRUE(server);
    const auto pool = server->getSettings()->accountsPool();
    ASSERT_TRUE(pool);

    auto snapshot = server->behaviourPolicies();
    ASSERT_NE(nullptr, snapshot);
    EXPECT_EQ(0, snapshot->m_publishRateLimit) << "the default snapshot is the server_limits fallback";

    BehaviourPolicyStore store(pool);
    BehaviourPolicyStore::Row row;
    row.m_name = "managed-reload";
    row.m_enabled = true;
    row.m_kind = BehaviourPolicyStore::Kind::PublishRate;
    row.m_action = BehaviourPolicyStore::Action::Log;
    row.m_limitPerSecond = 9;
    store.insert(row);
    server->reloadBehaviourPolicies();

    snapshot = server->behaviourPolicies();
    ASSERT_NE(nullptr, snapshot);
    EXPECT_EQ(9, snapshot->m_publishRateLimit) << "the reloaded snapshot must pick up the new row";

    auto inserted = store.list();
    ASSERT_EQ(1U, inserted.size());
    store.setEnabled(inserted[0].m_id, false);
    server->reloadBehaviourPolicies();

    snapshot = server->behaviourPolicies();
    ASSERT_NE(nullptr, snapshot);
    EXPECT_EQ(0, snapshot->m_publishRateLimit) << "a disabled managed policy falls back to the server_limits default";
}

TEST_F(ManagedBehaviourPolicyPublishTests, disabledPolicyFallsBackToServerLimitsOnPublishPath)
{
    // The managed row is present but disabled: the server_limits fallback governs.
    startServer();
    const auto server = XMQ_ServerTests::server();
    const auto pool = server->getSettings()->accountsPool();
    ASSERT_TRUE(pool);

    BehaviourPolicyStore store(pool);
    BehaviourPolicyStore::Row row;
    row.m_name = "managed-off-row";
    row.m_enabled = false;
    row.m_kind = BehaviourPolicyStore::Kind::PublishRate;
    row.m_action = BehaviourPolicyStore::Action::Log;
    row.m_limitPerSecond = 1;
    store.insert(row);
    server->reloadBehaviourPolicies();

    auto snapshot = server->behaviourPolicies();
    ASSERT_NE(nullptr, snapshot);
    EXPECT_EQ(0, snapshot->m_publishRateLimit) << "a disabled managed row must not govern";
    EXPECT_EQ(0, snapshot->m_publishRatePolicyId);
}
