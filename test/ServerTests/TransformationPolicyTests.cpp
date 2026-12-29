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

#include "server/PublishTransformations.h"
#include "server/Settings/TransformationPolicyStore.h"

#include "base/AckMessage.h"
#include "common/DirectoryNames.h"
#include "common/mqtt/PublishMessage.h"
#include "test/ControlServiceTests/ControlServiceTests.h"
#include "test/ServerTests/ServerTests.h"
#include "test/SubscribeAndWait.h"
#include "test/TestMqttClient.h"
#include "test/TestServers.h"
#include "test/TestTimeout.h"

#include <gtest/gtest.h>

#include <chrono>
#include <filesystem>
#include <memory>
#include <string>
#include <utility>
#include <vector>

using namespace sptk;
using namespace std;
using namespace xmq;
using namespace std::chrono_literals;

namespace {

vector<pair<String, String>> reachableDatabases()
{
    vector<pair<String, String>> databases;
    const auto sqlite = filesystem::temp_directory_path() /
                        ("xmq_transformation_policy_store_" + to_string(::getpid()) + ".db");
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
        Query                        drop(connection.connection(), "DROP TABLE xmq_transformation_policy");
        drop.exec();
    }
    catch (const Exception&)
    {
    }
}

class TransformationPolicyStoreTests : public testing::Test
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
        ASSERT_FALSE(m_databases.empty());
        for (const auto& [name, uri]: m_databases)
        {
            DatabaseConnectionPool pool(uri, 1);
            dropPolicyTable(pool);
            TransformationPolicyStore(make_shared<DatabaseConnectionPool>(uri, 2)).createSchema();
        }
    }

    static TransformationPolicyStore::Row row(const string& name)
    {
        TransformationPolicyStore::Row r;
        r.m_name = name;
        r.m_enabled = true;
        r.m_topicFilter = "sensors/+";
        r.m_script = "return payload + '!';";
        return r;
    }

    static std::vector<pair<String, String>> m_databases;
};

std::vector<pair<String, String>> TransformationPolicyStoreTests::m_databases;

TEST_F(TransformationPolicyStoreTests, roundTripInsertListFindUpdateRemove)
{
    for (const auto& [name, uri]: m_databases)
    {
        SCOPED_TRACE(name);
        auto store = TransformationPolicyStore(make_shared<DatabaseConnectionPool>(uri, 2));
        const auto id = store.insert(row("tag"));
        EXPECT_GT(id, 0);
        const auto found = store.find(id);
        ASSERT_TRUE(found.has_value());
        EXPECT_EQ("tag", found->m_name);
        EXPECT_EQ("sensors/+", found->m_topicFilter);
        EXPECT_EQ("return payload + '!';", found->m_script);
        EXPECT_TRUE(found->m_enabled);

        auto edit = *found;
        edit.m_script = "return payload + '?';";
        edit.m_topicFilter = "devices/#";
        store.update(edit);
        const auto updated = store.find(id);
        ASSERT_TRUE(updated.has_value());
        EXPECT_EQ("return payload + '?';", updated->m_script);
        EXPECT_EQ("devices/#", updated->m_topicFilter);

        store.setEnabled(id, false);
        EXPECT_FALSE(store.find(id)->m_enabled);
        store.remove(id);
        EXPECT_EQ(0U, store.list().size());
        EXPECT_FALSE(store.find(id).has_value());
    }
}

TEST_F(TransformationPolicyStoreTests, duplicateNamesAreRefusedCaseInsensitively)
{
    for (const auto& [name, uri]: m_databases)
    {
        SCOPED_TRACE(name);
        auto store = TransformationPolicyStore(make_shared<DatabaseConnectionPool>(uri, 2));
        store.insert(row("Tag"));
        EXPECT_THROW(store.insert(row("tag")), sptk::Exception);
    }
}

TEST(PublishTransformationsTests, transformsMatchingPayloadsInOrderAndCounts)
{
    const vector<PublishTransformations::RuleInput> inputs {
        {"first", "sensors/#", "var o = JSON.parse(payload); o.a = o.a + 1; return JSON.stringify(o);"},
        {"second", "sensors/temp/#", "var o = JSON.parse(payload); o.b = topic; return JSON.stringify(o);"},
        {"other", "devices/#", "return 'never';"},
    };
    const auto policies = PublishTransformations::fromInputs(inputs);
    ASSERT_NE(nullptr, policies);

    const string_view path[] {"sensors", "temp", "reading"};
    const auto decision = policies->transform(path, "sensors/temp/reading", R"({"a":1})");
    ASSERT_TRUE(decision.accepted) << decision.error;
    EXPECT_TRUE(decision.matched);
    EXPECT_EQ(R"({"a":2,"b":"sensors/temp/reading"})", decision.payload);

    const string_view unmatched[] {"status"};
    const auto skipped = policies->transform(unmatched, "status", "raw");
    EXPECT_TRUE(skipped.accepted);
    EXPECT_FALSE(skipped.matched);

    const auto stats = policies->stats();
    ASSERT_EQ(3U, stats.size());
    EXPECT_EQ(1U, stats[0].evaluated);
    EXPECT_EQ(1U, stats[0].transformed);
    EXPECT_EQ(0U, stats[0].failed);
    EXPECT_EQ(1U, stats[1].transformed);
    EXPECT_EQ(0U, stats[2].evaluated);
}

TEST(PublishTransformationsTests, rejectsInvalidFilterOrScriptAtCompile)
{
    const vector<PublishTransformations::RuleInput> badFilter {
        {"bad-filter", "sensors/foo/#/bar", "return payload;"},
    };
    EXPECT_THROW((void)PublishTransformations::fromInputs(badFilter), runtime_error);

    const vector<PublishTransformations::RuleInput> badScript {
        {"bad-script", "sensors/+", "var = ;"},
    };
    try
    {
        (void)PublishTransformations::fromInputs(badScript);
        FAIL() << "a syntax error was accepted";
    }
    catch (const runtime_error& error)
    {
        EXPECT_NE(string::npos, string(error.what()).find("bad-script")) << error.what();
    }
}

TEST(PublishTransformationsTests, runtimeErrorFailsTheDecisionAndCountsIt)
{
    const vector<PublishTransformations::RuleInput> inputs {
        {"parse", "sensors/+", "var o = JSON.parse(payload); return JSON.stringify(o);"},
    };
    const auto policies = PublishTransformations::fromInputs(inputs);
    ASSERT_NE(nullptr, policies);
    const string_view path[] {"sensors", "temp"};
    const auto decision = policies->transform(path, "sensors/temp", "not-json");
    EXPECT_FALSE(decision.accepted);
    ASSERT_NE(nullptr, decision.rule);
    EXPECT_EQ("parse", decision.rule->name);
    EXPECT_NE(string::npos, decision.error.find("SyntaxError")) << decision.error;
    const auto stats = policies->stats();
    EXPECT_EQ(1U, stats[0].evaluated);
    EXPECT_EQ(1U, stats[0].failed);
    EXPECT_EQ(0U, stats[0].transformed);
}

TEST(PublishTransformationsTests, timeoutIsBoundedAndContextStaysUsable)
{
    const vector<PublishTransformations::RuleInput> inputs {
        {"slow", "slow/+", "if (payload === 'slow') { while (true) {} } return payload + '!';"},
    };
    const auto policies = PublishTransformations::fromInputs(inputs);
    ASSERT_NE(nullptr, policies);
    const string_view path[] {"slow", "x"};
    const auto start = chrono::steady_clock::now();
    const auto slow = policies->transform(path, "slow/x", "slow");
    const auto elapsed = chrono::duration_cast<chrono::milliseconds>(chrono::steady_clock::now() - start).count();
    EXPECT_FALSE(slow.accepted);
    EXPECT_NE(string::npos, slow.error.find("execution timeout")) << slow.error;
    EXPECT_GE(elapsed, 50) << "the timeout fired too early";
    EXPECT_LT(elapsed, 2000) << "the timeout was not bounded";

    const auto fast = policies->transform(path, "slow/x", "fast");
    EXPECT_TRUE(fast.accepted) << fast.error;
    EXPECT_EQ("fast!", fast.payload);
    const auto stats = policies->stats();
    EXPECT_EQ(1U, stats[0].failed);
    EXPECT_EQ(1U, stats[0].transformed);
}

// End-to-end: a policy created through the Control API transforms a live publish without a
// restart, and the per-policy counters are the ones the operator sees.
class TransformationPolicyServerTests : public XMQ_ControlServiceTests
{
};

string policySuffix()
{
    return to_string(chrono::steady_clock::now().time_since_epoch().count());
}

TEST_F(TransformationPolicyServerTests, createTransformsLivePublishAndCounts)
{
    HttpAuthentication authentication("bearer " + Login("admin", "admin"));
    const string suffix = policySuffix();
    const string policyName = "transform-" + suffix;
    const string filter = "transformation-policy-" + suffix + "/+";
    const string topic = filter.substr(0, filter.find('/')) + "/reading";

    CTransformationPolicyControl create;
    create.m_action = "create";
    create.m_name = policyName;
    create.m_topic_filter = filter;
    create.m_script = "var o = JSON.parse(payload); o.total = o.a + o.b; o.topic = topic; return JSON.stringify(o);";
    CTransformationPolicyControlResponse created;
    m_controlService->TransformationPolicyControl(create, created, &authentication);
    ASSERT_TRUE(created.m_result.m_success.asBool()) << created.m_result.m_description.asString();
    int64_t policyId = 0;
    for (const auto& policy: created.m_list)
    {
        if (policy.m_name.asString() == policyName.c_str())
            policyId = policy.m_id.asInt64();
    }
    ASSERT_GT(policyId, 0);

    const auto subscriber = make_shared<TestMqttClient>(logEngine(), "transform-sub-" + suffix,
                                                        true, false, ProtocolVersion::MqttV5);
    ASSERT_TRUE(subscriber->isConnected());
    Semaphore received;
    string receivedPayload;
    subscriber->onMessage([&](const SPublishMessage& message)
    {
        receivedPayload = string(message->payload());
        received.post();
    });
    ASSERT_TRUE(test::subscribeAndWait(subscriber, topic, Qos::Qos1));

    TestMqttClient publisher(logEngine(), "transform-pub-" + suffix, true, false, ProtocolVersion::MqttV5);
    ASSERT_TRUE(publisher.isConnected());
    Semaphore acked;
    ReasonCode ackReason = ReasonCode::UnspecifiedError;
    publisher.onAck([&](const SMessage& message)
    {
        if (!message || !message->is(Message::Type::PublishAck))
            return;
        if (const auto ack = dynamic_pointer_cast<AckMessage>(message))
        {
            ackReason = ack->getReasonCode();
            acked.post();
        }
    });
    publisher.publish(topic, R"({"a":2,"b":3})", Qos::Qos1);
    ASSERT_TRUE(acked.wait_for(5s));
    EXPECT_EQ(ReasonCode::Success, ackReason);
    ASSERT_TRUE(received.wait_for(5s)) << "the transformed publish was not delivered";
    EXPECT_EQ(std::string(R"({"a":2,"b":3,"total":5,"topic":")") + topic + "\"}", receivedPayload);

    CTransformationPolicyControl list;
    list.m_action = "list";
    CTransformationPolicyControlResponse listed;
    m_controlService->TransformationPolicyControl(list, listed, &authentication);
    ASSERT_TRUE(listed.m_result.m_success.asBool());
    bool found = false;
    for (const auto& policy: listed.m_list)
    {
        if (policy.m_name.asString() != policyName.c_str())
            continue;
        found = true;
        EXPECT_EQ(1, policy.m_evaluated.asInt64());
        EXPECT_EQ(1, policy.m_transformed.asInt64());
        EXPECT_EQ(0, policy.m_failed.asInt64());
    }
    EXPECT_TRUE(found);

    publisher.disconnect();
    subscriber->disconnect();

    CTransformationPolicyControl remove;
    remove.m_action = "delete";
    remove.m_id = policyId;
    CTransformationPolicyControlResponse removed;
    m_controlService->TransformationPolicyControl(remove, removed, &authentication);
    EXPECT_TRUE(removed.m_result.m_success.asBool()) << removed.m_result.m_description.asString();
}

TEST_F(TransformationPolicyServerTests, brokenScriptIsRefusedAtSave)
{
    HttpAuthentication authentication("bearer " + Login("admin", "admin"));
    CTransformationPolicyControl create;
    create.m_action = "create";
    create.m_name = "broken-" + policySuffix();
    create.m_topic_filter = "broken/+";
    create.m_script = "return (;";
    CTransformationPolicyControlResponse created;
    m_controlService->TransformationPolicyControl(create, created, &authentication);
    EXPECT_FALSE(created.m_result.m_success.asBool());
    const string message(created.m_result.m_description.asString().c_str());
    EXPECT_NE(string::npos, message.find("not usable")) << message;
}

TEST_F(TransformationPolicyServerTests, failingScriptRefusesPublishAndCountsFailure)
{
    HttpAuthentication authentication("bearer " + Login("admin", "admin"));
    const string suffix = policySuffix();
    const string policyName = "failing-" + suffix;
    const string filter = "transformation-fail-" + suffix + "/+";
    const string topic = filter.substr(0, filter.find('/')) + "/reading";
    CTransformationPolicyControl create;
    create.m_action = "create";
    create.m_name = policyName;
    create.m_topic_filter = filter;
    create.m_script = "var o = JSON.parse(payload); return JSON.stringify(o);";
    CTransformationPolicyControlResponse created;
    m_controlService->TransformationPolicyControl(create, created, &authentication);
    ASSERT_TRUE(created.m_result.m_success.asBool()) << created.m_result.m_description.asString();
    int64_t policyId = 0;
    for (const auto& policy: created.m_list)
        if (policy.m_name.asString() == policyName.c_str())
            policyId = policy.m_id.asInt64();
    ASSERT_GT(policyId, 0);

    TestMqttClient publisher(logEngine(), "transform-fail-pub-" + suffix, true, false, ProtocolVersion::MqttV5);
    ASSERT_TRUE(publisher.isConnected());
    Semaphore acked;
    ReasonCode ackReason = ReasonCode::UnspecifiedError;
    publisher.onAck([&](const SMessage& message)
    {
        if (!message || !message->is(Message::Type::PublishAck))
            return;
        if (const auto ack = dynamic_pointer_cast<AckMessage>(message))
        {
            ackReason = ack->getReasonCode();
            acked.post();
        }
    });
    publisher.publish(topic, "not-json", Qos::Qos1);
    ASSERT_TRUE(acked.wait_for(5s));
    EXPECT_EQ(ReasonCode::ImplementationSpecificError, ackReason);
    publisher.disconnect();

    CTransformationPolicyControl list;
    list.m_action = "list";
    CTransformationPolicyControlResponse listed;
    m_controlService->TransformationPolicyControl(list, listed, &authentication);
    for (const auto& policy: listed.m_list)
    {
        if (policy.m_name.asString() == policyName.c_str())
        {
            EXPECT_EQ(1, policy.m_evaluated.asInt64());
            EXPECT_EQ(1, policy.m_failed.asInt64());
            EXPECT_EQ(0, policy.m_transformed.asInt64());
        }
    }

    CTransformationPolicyControl remove;
    remove.m_action = "delete";
    remove.m_id = policyId;
    CTransformationPolicyControlResponse removed;
    m_controlService->TransformationPolicyControl(remove, removed, &authentication);
    EXPECT_TRUE(removed.m_result.m_success.asBool());
}

} // namespace
