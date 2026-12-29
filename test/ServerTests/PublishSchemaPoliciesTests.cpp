#include "server/PublishSchemaPolicies.h"

#include "base/AckMessage.h"
#include "common/mqtt/PublishMessage.h"
#include "test/ControlServiceTests/ControlServiceTests.h"
#include "test/SubscribeAndWait.h"
#include "test/TestMqttClient.h"

#include <gtest/gtest.h>
#ifdef XMQ_SPTK_JSON_SCHEMA
#include <sptk5/xdoc/JsonSchema.h>
#endif

#include <chrono>
#include <fstream>

namespace xmq {
namespace {

class PublishSchemaPoliciesTests : public testing::Test
{
protected:
    void SetUp() override
    {
        const auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
        m_directory = std::filesystem::temp_directory_path() / ("xmq-publish-schema-" + std::to_string(stamp));
        ASSERT_TRUE(std::filesystem::create_directory(m_directory));
    }

    void TearDown() override
    {
        std::error_code error;
        std::filesystem::remove_all(m_directory, error);
    }

    void write(const char* file, std::string_view text) const
    {
        std::ofstream output(m_directory / file);
        output << text;
        output.close();
        ASSERT_TRUE(output.good());
    }

    auto load() const { return PublishSchemaPolicies::load(m_directory / "xmq_server.conf"); }

    std::filesystem::path m_directory;
};

TEST_F(PublishSchemaPoliciesTests, DisablesValidationForMissingAndEmptyPolicies)
{
    EXPECT_EQ(nullptr, load());
    write("xmq_publish_schemas.json", "{}");
    EXPECT_EQ(nullptr, load());
}

TEST_F(PublishSchemaPoliciesTests, InvalidConfigurationFailsClosed)
{
    write("xmq_publish_schemas.json", R"({"sensors/#/reading":"reading.json"})");
    EXPECT_THROW((void)load(), std::runtime_error);
    write("xmq_publish_schemas.json", R"({"sensors/+":"missing.json"})");
    EXPECT_THROW((void)load(), std::runtime_error);
}

#ifdef XMQ_SPTK_JSON_SCHEMA
TEST_F(PublishSchemaPoliciesTests, EnforcesAllMatchingSchemasAndSkipsUnmatchedPayloads)
{
    if (!sptk::xdoc::JsonSchema::available())
        GTEST_SKIP() << "SPTK schema validation is disabled";

    write("xmq_publish_schemas.json", R"({
        "sensors/+": "numeric.json",
        "sensors/temperature/#": "nonnegative.json"
    })");
    write("numeric.json", R"({"type":"number"})");
    write("nonnegative.json", R"({"minimum":0})");
    const auto policies = load();
    ASSERT_NE(nullptr, policies);
    const std::string_view temperature[]{"sensors", "temperature"};
    const std::string_view pressure[]{"sensors", "pressure"};
    const std::string_view unrelated[]{"status", "health"};
    EXPECT_TRUE(policies->accepts(temperature, "21.5"));
    EXPECT_FALSE(policies->accepts(temperature, "-1"));
    EXPECT_FALSE(policies->accepts(temperature, "\"21.5\""));
    EXPECT_TRUE(policies->accepts(pressure, "-1"));
    EXPECT_TRUE(policies->accepts(unrelated, "plain text"));
}
#endif


#ifdef XMQ_SPTK_JSON_SCHEMA

TEST_F(PublishSchemaPoliciesTests, ManagedPoliciesRejectAndRedirectAndCount)
{
    if (!sptk::xdoc::JsonSchema::available())
        GTEST_SKIP() << "SPTK schema validation is disabled";
    const std::vector<PublishSchemaPolicies::RuleInput> inputs{
        {"numbers", "sensors/+", R"({"type":"number"})", "reject", ""},
        {"bad-reading", "sensors/temperature/#", R"({"minimum":0})", "redirect", "redirect/reading"},
    };
    const auto policies = PublishSchemaPolicies::fromInputs(inputs);
    ASSERT_NE(nullptr, policies);
    const std::string_view temperature[]{"sensors", "temperature", "reading"};
    const std::string_view numbers[]{"sensors", "pressure"};
    const std::string_view unrelated[]{"status", "health"};

    // A number that passes the schema: no rejection.
    auto decision = policies->validate(numbers, "21.5");
    EXPECT_TRUE(decision.accepted);

    // A non-number: the reject policy refuses, increments rejected.
    decision = policies->validate(numbers, "\"not a number\"");
    EXPECT_FALSE(decision.accepted);
    EXPECT_FALSE(decision.redirect);
    EXPECT_NE(nullptr, decision.rule);
    EXPECT_EQ("numbers", decision.rule->name);

    // A negative temperature matched by the redirect policy, which then redirects.
    decision = policies->validate(temperature, "-1");
    EXPECT_FALSE(decision.accepted);
    EXPECT_TRUE(decision.redirect);
    EXPECT_NE(nullptr, decision.rule);
    EXPECT_EQ("bad-reading", decision.rule->name);
    EXPECT_EQ("redirect/reading", decision.rule->redirectTopic);

    // An unmatched topic never reaches a rule.
    decision = policies->validate(unrelated, "anything");
    EXPECT_TRUE(decision.accepted);

    auto stats = policies->stats();
    ASSERT_EQ(2U, stats.size());
    EXPECT_EQ("numbers", stats[0].name);
    EXPECT_EQ("sensors/+", stats[0].filter);
    EXPECT_EQ(2U, stats[0].evaluated);
    EXPECT_EQ(1U, stats[0].rejected);
    EXPECT_EQ("bad-reading", stats[1].name);
    EXPECT_EQ(1U, stats[1].evaluated);
    EXPECT_EQ(1U, stats[1].redirected);
}

TEST_F(PublishSchemaPoliciesTests, RejectedPayloadKeepsTheFirstMatchingRuleDecision)
{
    if (!sptk::xdoc::JsonSchema::available())
        GTEST_SKIP() << "SPTK schema validation is disabled";
    // Two matching rules: the first one in load order decides, not the last.
    const std::vector<PublishSchemaPolicies::RuleInput> inputs{
        {"first", "sensors/+", R"({"type":"number"})", "reject", ""},
        {"second", "sensors/+", R"({"type":"string"})", "reject", ""},
    };
    const auto policies = PublishSchemaPolicies::fromInputs(inputs);
    ASSERT_NE(nullptr, policies);
    const std::string_view topic[]{"sensors", "pressure"};
    auto decision = policies->validate(topic, "\"hello\"");
    EXPECT_FALSE(decision.accepted);
    EXPECT_EQ("first", decision.rule->name);
}

TEST_F(PublishSchemaPoliciesTests, RedirectRequiresATopic)
{
    if (!sptk::xdoc::JsonSchema::available())
        GTEST_SKIP() << "SPTK schema validation is disabled";
    const std::vector<PublishSchemaPolicies::RuleInput> noTopic{
        {"broken", "sensors/+", R"({"type":"number"})", "redirect", ""},
    };
    EXPECT_THROW((void)PublishSchemaPolicies::fromInputs(noTopic), std::runtime_error);

    // A redirect destination is a topic name, never a wildcard filter.
    const std::vector<PublishSchemaPolicies::RuleInput> wildcard{
        {"broken", "sensors/+", R"({"type":"number"})", "redirect", "redirect/+/reading"},
    };
    EXPECT_THROW((void)PublishSchemaPolicies::fromInputs(wildcard), std::runtime_error);
}

TEST_F(PublishSchemaPoliciesTests, DropDisconnectAndRedirectUserProperties)
{
    if (!sptk::xdoc::JsonSchema::available())
        GTEST_SKIP() << "SPTK schema validation is disabled";
    const std::vector<PublishSchemaPolicies::RuleInput> inputs{
        {"drop-bad", "drop/#", R"({"type":"number"})", "drop", "", ""},
        {"disconnect-bad", "disconnect/#", R"({"type":"number"})", "disconnect", "", ""},
        {"tagged", "redirect/#", R"({"type":"number"})", "redirect", "redirect/out",
         "origin=policy\nreason=invalid"},
    };
    const auto policies = PublishSchemaPolicies::fromInputs(inputs);
    ASSERT_NE(nullptr, policies);

    const std::string_view dropTopic[]{"drop", "reading"};
    auto decision = policies->validate(dropTopic, "\"text\"");
    EXPECT_FALSE(decision.accepted);
    EXPECT_TRUE(decision.drop);
    EXPECT_FALSE(decision.disconnect);
    EXPECT_FALSE(decision.redirect);
    ASSERT_NE(nullptr, decision.rule);
    EXPECT_EQ("drop-bad", decision.rule->name);

    const std::string_view disconnectTopic[]{"disconnect", "reading"};
    decision = policies->validate(disconnectTopic, "\"text\"");
    EXPECT_FALSE(decision.accepted);
    EXPECT_TRUE(decision.disconnect);
    EXPECT_FALSE(decision.drop);
    EXPECT_FALSE(decision.redirect);
    ASSERT_NE(nullptr, decision.rule);
    EXPECT_EQ("disconnect-bad", decision.rule->name);

    const std::string_view redirectTopic[]{"redirect", "reading"};
    decision = policies->validate(redirectTopic, "\"text\"");
    EXPECT_FALSE(decision.accepted);
    EXPECT_TRUE(decision.redirect);
    ASSERT_NE(nullptr, decision.rule);
    ASSERT_EQ(2U, decision.rule->userProperties.size());
    EXPECT_EQ("origin", decision.rule->userProperties[0].first);
    EXPECT_EQ("policy", decision.rule->userProperties[0].second);
    EXPECT_EQ("reason", decision.rule->userProperties[1].first);
    EXPECT_EQ("invalid", decision.rule->userProperties[1].second);

    const auto stats = policies->stats();
    ASSERT_EQ(3U, stats.size());
    EXPECT_EQ(1U, stats[0].dropped);
    EXPECT_EQ(1U, stats[1].disconnected);
    EXPECT_EQ(1U, stats[2].redirected);

    // User properties need the redirect action, and malformed lines are refused.
    const std::vector<PublishSchemaPolicies::RuleInput> badAction{
        {"broken", "drop/#", R"({"type":"number"})", "drop", "", "origin=policy"},
    };
    EXPECT_THROW((void)PublishSchemaPolicies::fromInputs(badAction), std::runtime_error);
    const std::vector<PublishSchemaPolicies::RuleInput> badLine{
        {"broken", "redirect/#", R"({"type":"number"})", "redirect", "redirect/out", "no-equals"},
    };
    EXPECT_THROW((void)PublishSchemaPolicies::fromInputs(badLine), std::runtime_error);
    const std::vector<PublishSchemaPolicies::RuleInput> badValue{
        {"broken", "x/#", R"({"type":"number"})", "reject", ""},
    };
    EXPECT_NO_THROW((void)PublishSchemaPolicies::fromInputs(badValue));
}

TEST_F(PublishSchemaPoliciesTests, AnEmptyStoreLoadsNothing)
{
    EXPECT_EQ(nullptr, PublishSchemaPolicies::fromInputs({}));
}

#endif

} // namespace

namespace {

using namespace std;
using namespace sptk;
using namespace std::chrono_literals;

/**
 * The acceptance path of the managed ingress policies, end to end: a policy created through the
 * Control API takes effect on the live publish path with no restart, and the relation between
 * the publish result and the per-policy counters is the one the operator is shown.
 */
class PublishSchemaPoliciesServerTests : public XMQ_ControlServiceTests
{
};

const string policySuffix()
{
    return to_string(chrono::steady_clock::now().time_since_epoch().count());
}

} // namespace

TEST_F(PublishSchemaPoliciesServerTests, managedPolicyRejectsInvalidPublishAndCountsIt)
{
#ifdef XMQ_SPTK_JSON_SCHEMA
    if (!sptk::xdoc::JsonSchema::available())
        GTEST_SKIP() << "SPTK schema validation is disabled";
    HttpAuthentication authentication("bearer " + Login("admin", "admin"));
    const string suffix = policySuffix();
    const string policyName = "reject-number-" + suffix;
    const string filter = "schema-policy-reject-" + suffix + "/+";

    CSchemaPolicyControl create;
    create.m_action = "create";
    create.m_name = policyName;
    create.m_topic_filter = filter;
    create.m_schema_json = R"({"type":"number"})";
    create.m_policy_action = "reject";
    CSchemaPolicyControlResponse created;
    m_controlService->SchemaPolicyControl(create, created, &authentication);
    ASSERT_TRUE(created.m_result.m_success.asBool()) << created.m_result.m_description.asString();
    int64_t policyId = 0;
    for (const auto& policy: created.m_list)
    {
        if (policy.m_name.asString() == policyName.c_str())
            policyId = policy.m_id.asInt64();
    }
    ASSERT_GT(policyId, 0) << "the created policy is not in the list";

    // No restart: the publisher connects after the create and is judged by the new policy.
    TestMqttClient publisher(logEngine(), "schema-reject-publisher-" + suffix, true, false, ProtocolVersion::MqttV5);
    ASSERT_TRUE(publisher.isConnected());

    Semaphore  acked;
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

    const string topic = filter.substr(0, filter.find('/')) + "/reading";
    publisher.publish(topic, "not-a-number", Qos::Qos1);
    ASSERT_TRUE(acked.wait_for(5s)) << "no PUBACK for the rejected publish";
    EXPECT_EQ(ReasonCode::PayloadFormatInvalid, ackReason);

    // A payload that validates passes and is acknowledged normally; it is still evaluated.
    ackReason = ReasonCode::UnspecifiedError;
    publisher.publish(topic, "42", Qos::Qos1);
    ASSERT_TRUE(acked.wait_for(5s)) << "no PUBACK for the valid publish";
    EXPECT_EQ(ReasonCode::Success, ackReason);
    publisher.disconnect();

    // The list response carries the per-policy counters the publish path incremented.
    CSchemaPolicyControl list;
    list.m_action = "list";
    CSchemaPolicyControlResponse listed;
    m_controlService->SchemaPolicyControl(list, listed, &authentication);
    ASSERT_TRUE(listed.m_result.m_success.asBool()) << listed.m_result.m_description.asString();
    bool found = false;
    for (const auto& policy: listed.m_list)
    {
        if (policy.m_name.asString() != policyName.c_str())
            continue;
        found = true;
        EXPECT_EQ(2, policy.m_evaluated.asInt64());
        EXPECT_EQ(1, policy.m_rejected.asInt64());
        EXPECT_EQ(0, policy.m_redirected.asInt64());
    }
    EXPECT_TRUE(found) << "the created policy is missing from the list";

    CSchemaPolicyControl remove;
    remove.m_action = "delete";
    remove.m_id = policyId;
    CSchemaPolicyControlResponse removed;
    m_controlService->SchemaPolicyControl(remove, removed, &authentication);
    EXPECT_TRUE(removed.m_result.m_success.asBool()) << removed.m_result.m_description.asString();
#else
    GTEST_SKIP() << "SPTK schema validation is disabled";
#endif
}

TEST_F(PublishSchemaPoliciesServerTests, validPublishIsDeliveredNormallyAndCountsNeitherRejectedNorRedirected)
{
#ifdef XMQ_SPTK_JSON_SCHEMA
    if (!sptk::xdoc::JsonSchema::available())
        GTEST_SKIP() << "SPTK schema validation is disabled";
    HttpAuthentication authentication("bearer " + Login("admin", "admin"));
    const string suffix = policySuffix();
    const string policyName = "accept-number-" + suffix;
    const string filter = "schema-policy-accept-" + suffix + "/+";

    CSchemaPolicyControl create;
    create.m_action = "create";
    create.m_name = policyName;
    create.m_topic_filter = filter;
    create.m_schema_json = R"({"type":"number"})";
    create.m_policy_action = "reject";
    CSchemaPolicyControlResponse created;
    m_controlService->SchemaPolicyControl(create, created, &authentication);
    ASSERT_TRUE(created.m_result.m_success.asBool()) << created.m_result.m_description.asString();
    int64_t policyId = 0;
    for (const auto& policy: created.m_list)
    {
        if (policy.m_name.asString() == policyName.c_str())
            policyId = policy.m_id.asInt64();
    }
    ASSERT_GT(policyId, 0) << "the created policy is not in the list";

    const auto subscriber = make_shared<TestMqttClient>(logEngine(), "schema-accept-sub-" + suffix,
                                                        true, false, ProtocolVersion::MqttV5);
    ASSERT_TRUE(subscriber->isConnected());
    Semaphore receivedCount;
    string    receivedPayload;
    subscriber->onMessage([&](const SPublishMessage& message)
    {
        receivedPayload = string(message->payload());
        receivedCount.post();
    });
    const string topic = filter.substr(0, filter.find('/')) + "/reading";
    ASSERT_TRUE(test::subscribeAndWait(subscriber, topic, Qos::Qos1));

    TestMqttClient publisher(logEngine(), "schema-accept-publisher-" + suffix, true, false, ProtocolVersion::MqttV5);
    ASSERT_TRUE(publisher.isConnected());
    Semaphore  acked;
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

    publisher.publish(topic, "42", Qos::Qos1);
    ASSERT_TRUE(acked.wait_for(5s)) << "no PUBACK for the valid publish";
    EXPECT_EQ(ReasonCode::Success, ackReason);
    ASSERT_TRUE(receivedCount.wait_for(5s)) << "the valid publish was not delivered";
    EXPECT_EQ("42", receivedPayload);
    publisher.disconnect();
    subscriber->disconnect();

    CSchemaPolicyControl list;
    list.m_action = "list";
    CSchemaPolicyControlResponse listed;
    m_controlService->SchemaPolicyControl(list, listed, &authentication);
    ASSERT_TRUE(listed.m_result.m_success.asBool()) << listed.m_result.m_description.asString();
    bool found = false;
    for (const auto& policy: listed.m_list)
    {
        if (policy.m_name.asString() != policyName.c_str())
            continue;
        found = true;
        EXPECT_EQ(1, policy.m_evaluated.asInt64());
        EXPECT_EQ(0, policy.m_rejected.asInt64());
        EXPECT_EQ(0, policy.m_redirected.asInt64());
    }
    EXPECT_TRUE(found) << "the created policy is missing from the list";

    CSchemaPolicyControl remove;
    remove.m_action = "delete";
    remove.m_id = policyId;
    CSchemaPolicyControlResponse removed;
    m_controlService->SchemaPolicyControl(remove, removed, &authentication);
    EXPECT_TRUE(removed.m_result.m_success.asBool()) << removed.m_result.m_description.asString();
#else
    GTEST_SKIP() << "SPTK schema validation is disabled";
#endif
}

TEST_F(PublishSchemaPoliciesServerTests, redirectPolicyDeliversToItsTopicWithoutReentering)
{
#ifdef XMQ_SPTK_JSON_SCHEMA
    if (!sptk::xdoc::JsonSchema::available())
        GTEST_SKIP() << "SPTK schema validation is disabled";
    HttpAuthentication authentication("bearer " + Login("admin", "admin"));
    const string suffix = policySuffix();
    const string policyName = "redirect-policy-" + suffix;
    const string namespacePrefix = "schema-policy-redirect-" + suffix;
    // The redirect destination is inside the policy's own filter: if the redirect went back
    // through validation, the policy would match it again and redirect forever.
    const string filter = namespacePrefix + "/#";
    const string redirectTopic = namespacePrefix + "/out";

    CSchemaPolicyControl create;
    create.m_action = "create";
    create.m_name = policyName;
    create.m_topic_filter = filter;
    create.m_schema_json = R"({"type":"number"})";
    create.m_policy_action = "redirect";
    create.m_redirect_topic = redirectTopic;
    create.m_user_properties = "origin=policy\nreason=invalid";
    CSchemaPolicyControlResponse created;
    m_controlService->SchemaPolicyControl(create, created, &authentication);
    ASSERT_TRUE(created.m_result.m_success.asBool()) << created.m_result.m_description.asString();
    int64_t policyId = 0;
    for (const auto& policy: created.m_list)
    {
        if (policy.m_name.asString() == policyName.c_str())
            policyId = policy.m_id.asInt64();
    }
    ASSERT_GT(policyId, 0) << "the created policy is not in the list";

    const auto subscriber = make_shared<TestMqttClient>(logEngine(), "schema-redirect-sub-" + suffix,
                                                        true, false, ProtocolVersion::MqttV5);
    ASSERT_TRUE(subscriber->isConnected());
    Semaphore       receivedCount;
    string          receivedPayload;
    SMessageProperties receivedProperties;
    subscriber->onMessage([&](const SPublishMessage& message)
    {
        receivedPayload = string(message->payload());
        receivedProperties = message->getProperties();
        receivedCount.post();
    });
    ASSERT_TRUE(test::subscribeAndWait(subscriber, redirectTopic, Qos::Qos1));

    TestMqttClient publisher(logEngine(), "schema-redirect-publisher-" + suffix, true, false, ProtocolVersion::MqttV5);
    ASSERT_TRUE(publisher.isConnected());
    Semaphore  acked;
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

    publisher.publish(namespacePrefix + "/in", "not-a-number", Qos::Qos1);
    ASSERT_TRUE(acked.wait_for(5s)) << "no PUBACK for the redirected publish";
    EXPECT_EQ(ReasonCode::Success, ackReason) << "a redirected publish is accepted: the payload is delivered elsewhere";
    ASSERT_TRUE(receivedCount.wait_for(5s)) << "the redirected payload was not delivered to its topic";
    EXPECT_EQ("not-a-number", receivedPayload);
    ASSERT_NE(nullptr, receivedProperties) << "the redirected message lost its properties";
    EXPECT_EQ("policy", receivedProperties->getUserProperty("origin"));
    EXPECT_EQ("invalid", receivedProperties->getUserProperty("reason"));
    EXPECT_FALSE(receivedCount.wait_for(300ms)) << "the redirect re-entered the policy that produced it";
    publisher.disconnect();
    subscriber->disconnect();

    CSchemaPolicyControl list;
    list.m_action = "list";
    CSchemaPolicyControlResponse listed;
    m_controlService->SchemaPolicyControl(list, listed, &authentication);
    ASSERT_TRUE(listed.m_result.m_success.asBool()) << listed.m_result.m_description.asString();
    bool found = false;
    for (const auto& policy: listed.m_list)
    {
        if (policy.m_name.asString() != policyName.c_str())
            continue;
        found = true;
        EXPECT_EQ(1, policy.m_evaluated.asInt64());
        EXPECT_EQ(0, policy.m_rejected.asInt64());
        EXPECT_EQ(1, policy.m_redirected.asInt64());
        EXPECT_EQ(0, policy.m_dropped.asInt64());
        EXPECT_EQ(0, policy.m_disconnected.asInt64());
        EXPECT_EQ("origin=policy\nreason=invalid", policy.m_user_properties.asString());
    }
    EXPECT_TRUE(found) << "the created policy is missing from the list";

    CSchemaPolicyControl remove;
    remove.m_action = "delete";
    remove.m_id = policyId;
    CSchemaPolicyControlResponse removed;
    m_controlService->SchemaPolicyControl(remove, removed, &authentication);
    EXPECT_TRUE(removed.m_result.m_success.asBool()) << removed.m_result.m_description.asString();
#else
    GTEST_SKIP() << "SPTK schema validation is disabled";
#endif
}

TEST_F(PublishSchemaPoliciesServerTests, dropPolicyAcknowledgesWithoutDeliveringAndCountsIt)
{
#ifdef XMQ_SPTK_JSON_SCHEMA
    if (!sptk::xdoc::JsonSchema::available())
        GTEST_SKIP() << "SPTK schema validation is disabled";
    HttpAuthentication authentication("bearer " + Login("admin", "admin"));
    const string suffix = policySuffix();
    const string policyName = "drop-policy-" + suffix;
    const string filter = "schema-policy-drop-" + suffix + "/+";

    CSchemaPolicyControl create;
    create.m_action = "create";
    create.m_name = policyName;
    create.m_topic_filter = filter;
    create.m_schema_json = R"({"type":"number"})";
    create.m_policy_action = "drop";
    CSchemaPolicyControlResponse created;
    m_controlService->SchemaPolicyControl(create, created, &authentication);
    ASSERT_TRUE(created.m_result.m_success.asBool()) << created.m_result.m_description.asString();
    int64_t policyId = 0;
    for (const auto& policy: created.m_list)
    {
        if (policy.m_name.asString() == policyName.c_str())
            policyId = policy.m_id.asInt64();
    }
    ASSERT_GT(policyId, 0);

    const string topic = filter.substr(0, filter.find('/')) + "/reading";
    const auto subscriber = make_shared<TestMqttClient>(logEngine(), "schema-drop-sub-" + suffix,
                                                        true, false, ProtocolVersion::MqttV5);
    ASSERT_TRUE(subscriber->isConnected());
    Semaphore receivedCount;
    subscriber->onMessage([&](const SPublishMessage&)
    {
        receivedCount.post();
    });
    ASSERT_TRUE(test::subscribeAndWait(subscriber, topic, Qos::Qos1));

    TestMqttClient publisher(logEngine(), "schema-drop-publisher-" + suffix, true, false, ProtocolVersion::MqttV5);
    ASSERT_TRUE(publisher.isConnected());
    Semaphore  acked;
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
    publisher.publish(topic, "not-a-number", Qos::Qos1);
    ASSERT_TRUE(acked.wait_for(5s)) << "no PUBACK for the dropped publish";
    EXPECT_EQ(ReasonCode::Success, ackReason) << "a dropped publish is acknowledged as accepted";
    EXPECT_FALSE(receivedCount.wait_for(300ms)) << "a dropped publish was delivered";
    publisher.disconnect();
    subscriber->disconnect();

    CSchemaPolicyControl list;
    list.m_action = "list";
    CSchemaPolicyControlResponse listed;
    m_controlService->SchemaPolicyControl(list, listed, &authentication);
    ASSERT_TRUE(listed.m_result.m_success.asBool()) << listed.m_result.m_description.asString();
    bool found = false;
    for (const auto& policy: listed.m_list)
    {
        if (policy.m_name.asString() != policyName.c_str())
            continue;
        found = true;
        EXPECT_EQ(1, policy.m_evaluated.asInt64());
        EXPECT_EQ(1, policy.m_dropped.asInt64());
        EXPECT_EQ(0, policy.m_rejected.asInt64());
    }
    EXPECT_TRUE(found);

    CSchemaPolicyControl remove;
    remove.m_action = "delete";
    remove.m_id = policyId;
    CSchemaPolicyControlResponse removed;
    m_controlService->SchemaPolicyControl(remove, removed, &authentication);
    EXPECT_TRUE(removed.m_result.m_success.asBool()) << removed.m_result.m_description.asString();
#else
    GTEST_SKIP() << "SPTK schema validation is disabled";
#endif
}

TEST_F(PublishSchemaPoliciesServerTests, disconnectPolicyClosesThePublisherAndCountsIt)
{
#ifdef XMQ_SPTK_JSON_SCHEMA
    if (!sptk::xdoc::JsonSchema::available())
        GTEST_SKIP() << "SPTK schema validation is disabled";
    HttpAuthentication authentication("bearer " + Login("admin", "admin"));
    const string suffix = policySuffix();
    const string policyName = "disconnect-policy-" + suffix;
    const string filter = "schema-policy-disconnect-" + suffix + "/+";

    CSchemaPolicyControl create;
    create.m_action = "create";
    create.m_name = policyName;
    create.m_topic_filter = filter;
    create.m_schema_json = R"({"type":"number"})";
    create.m_policy_action = "disconnect";
    CSchemaPolicyControlResponse created;
    m_controlService->SchemaPolicyControl(create, created, &authentication);
    ASSERT_TRUE(created.m_result.m_success.asBool()) << created.m_result.m_description.asString();
    int64_t policyId = 0;
    for (const auto& policy: created.m_list)
    {
        if (policy.m_name.asString() == policyName.c_str())
            policyId = policy.m_id.asInt64();
    }
    ASSERT_GT(policyId, 0);

    const string topic = filter.substr(0, filter.find('/')) + "/reading";
    TestMqttClient publisher(logEngine(), "schema-disconnect-publisher-" + suffix, true, false, ProtocolVersion::MqttV5);
    ASSERT_TRUE(publisher.isConnected());
    Semaphore disconnected;
    publisher.onDisconnect([&](const SMessage&)
    {
        disconnected.post();
    });
    publisher.publish(topic, "not-a-number", Qos::Qos1);
    ASSERT_TRUE(disconnected.wait_for(5s)) << "the publisher was not disconnected by the policy";

    CSchemaPolicyControl list;
    list.m_action = "list";
    CSchemaPolicyControlResponse listed;
    m_controlService->SchemaPolicyControl(list, listed, &authentication);
    ASSERT_TRUE(listed.m_result.m_success.asBool()) << listed.m_result.m_description.asString();
    bool found = false;
    for (const auto& policy: listed.m_list)
    {
        if (policy.m_name.asString() != policyName.c_str())
            continue;
        found = true;
        EXPECT_EQ(1, policy.m_evaluated.asInt64());
        EXPECT_EQ(1, policy.m_disconnected.asInt64());
        EXPECT_EQ(0, policy.m_rejected.asInt64());
    }
    EXPECT_TRUE(found);

    CSchemaPolicyControl remove;
    remove.m_action = "delete";
    remove.m_id = policyId;
    CSchemaPolicyControlResponse removed;
    m_controlService->SchemaPolicyControl(remove, removed, &authentication);
    EXPECT_TRUE(removed.m_result.m_success.asBool()) << removed.m_result.m_description.asString();
#else
    GTEST_SKIP() << "SPTK schema validation is disabled";
#endif
}

} // namespace xmq
