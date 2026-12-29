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

#include "server/SparkplugAware.h"
#include "test/ControlServiceTests/ControlServiceTests.h"
#include "test/ServerTests/ServerTests.h"
#include "test/SubscribeAndWait.h"
#include "test/TestMqttClient.h"

#include "base/AckMessage.h"
#include "common/PublishMessage.h"

#include <gtest/gtest.h>

#include <chrono>
#include <string>
#include <vector>

using namespace sptk;
using namespace std;
using namespace xmq;
using namespace std::chrono_literals;

namespace {

SparkplugConfig enabledConfig(bool rewrite = false)
{
    SparkplugConfig config;
    config.m_enabled = true;
    config.m_namespace = "spBv1.0";
    config.m_rewriteNdeathTimestamp = rewrite;
    return config;
}

TEST(SparkplugAwareTests, classifiesBirthAndDeathTopics)
{
    const vector<string_view> nbirth {"spBv1.0", "group1", "NBIRTH", "edge1"};
    auto action = sparkplugActionFor(enabledConfig(), nbirth);
    EXPECT_EQ("$sparkplug/certificates/spBv1.0/group1/NBIRTH/edge1", action.certificateTopic);
    EXPECT_FALSE(action.rewriteNdeathTimestamp);

    const vector<string_view> dbirth {"spBv1.0", "group1", "DBIRTH", "edge1", "device1"};
    action = sparkplugActionFor(enabledConfig(), dbirth);
    EXPECT_EQ("$sparkplug/certificates/spBv1.0/group1/DBIRTH/edge1/device1", action.certificateTopic);

    const vector<string_view> ndeath {"spBv1.0", "group1", "NDEATH", "edge1"};
    EXPECT_FALSE(sparkplugActionFor(enabledConfig(false), ndeath).rewriteNdeathTimestamp);
    EXPECT_TRUE(sparkplugActionFor(enabledConfig(true), ndeath).rewriteNdeathTimestamp);
    EXPECT_TRUE(sparkplugActionFor(enabledConfig(true), ndeath).certificateTopic.empty());

    const vector<string_view> otherNamespace {"spBv2.0", "group1", "NBIRTH", "edge1"};
    EXPECT_TRUE(sparkplugActionFor(enabledConfig(), otherNamespace).certificateTopic.empty());

    const vector<string_view> nbirthWithDevice {"spBv1.0", "group1", "NBIRTH", "edge1", "device1"};
    EXPECT_TRUE(sparkplugActionFor(enabledConfig(), nbirthWithDevice).certificateTopic.empty());

    SparkplugConfig disabled;
    EXPECT_TRUE(sparkplugActionFor(disabled, nbirth).certificateTopic.empty());
}

TEST(SparkplugAwareTests, rewritesTheTimestampVarintAndKeepsOtherFields)
{
    // field 1 varint 100; field 2 length-delimited "abc"; field 3 varint 7.
    const string original("\x08\x64\x12\x03" "abc\x18\x07", 9);
    const auto rewritten = rewriteSparkplugTimestamp(original, 1000);
    // 1000 = 0x3e8 -> varint e8 07.
    const string expected("\x08\xe8\x07\x12\x03" "abc\x18\x07", 10);
    EXPECT_EQ(expected, rewritten);

    // A payload without field 1 gets the field prepended.
    const string noTimestamp("\x18\x07", 2);
    const auto prepended = rewriteSparkplugTimestamp(noTimestamp, 1000);
    EXPECT_EQ(expected.substr(0, 3) + noTimestamp, prepended);

    // Malformed wire data is returned unchanged.
    const string truncated("\x08\x80", 2);
    EXPECT_EQ(truncated, rewriteSparkplugTimestamp(truncated, 1000));
}

class SparkplugAwareServerTests : public XMQ_ControlServiceTests
{
protected:
    void SetUp() override
    {
        XMQ_ControlServiceTests::SetUp();
        HttpAuthentication authentication("bearer " + Login("admin", "admin"));
        CSparkplugControl get;
        get.m_action = "get";
        CSparkplugControlResponse response;
        m_controlService->SparkplugControl(get, response, &authentication);
        ASSERT_TRUE(response.m_result.m_success.asBool()) << response.m_result.m_description.asString();
        m_original = response.m_settings;
    }

    void TearDown() override
    {
        HttpAuthentication authentication("bearer " + Login("admin", "admin"));
        CSparkplugControl restore;
        restore.m_action = "set";
        restore.m_settings = m_original;
        CSparkplugControlResponse response;
        m_controlService->SparkplugControl(restore, response, &authentication);
        XMQ_ControlServiceTests::TearDown();
    }

    CSparkplug m_original;
};

TEST_F(SparkplugAwareServerTests, retainsBirthCertificatesAndRewritesNdeathTimestamp)
{
    HttpAuthentication authentication("bearer " + Login("admin", "admin"));
    CSparkplugControl set;
    set.m_action = "set";
    set.m_settings.m_enabled = true;
    set.m_settings.m_namespace = "spBv1.0";
    set.m_settings.m_rewrite_ndeath_timestamp = false;
    CSparkplugControlResponse setResponse;
    m_controlService->SparkplugControl(set, setResponse, &authentication);
    ASSERT_TRUE(setResponse.m_result.m_success.asBool()) << setResponse.m_result.m_description.asString();

    // A namespace with '/' is refused before anything is stored.
    CSparkplugControl bad = set;
    bad.m_settings.m_namespace = "bad/namespace";
    CSparkplugControlResponse badResponse;
    m_controlService->SparkplugControl(bad, badResponse, &authentication);
    EXPECT_FALSE(badResponse.m_result.m_success.asBool());

    TestMqttClient publisher(logEngine(), "sparkplug-pub", true, false, ProtocolVersion::MqttV5);
    ASSERT_TRUE(publisher.isConnected());
    Semaphore acked;
    publisher.onAck([&](const SMessage& message)
    {
        if (message && message->is(Message::Type::PublishAck))
            acked.post();
    });

    publisher.publish("spBv1.0/group1/NBIRTH/edge1", "nbirth-payload", Qos::Qos1);
    ASSERT_TRUE(acked.wait_for(5s));
    publisher.publish("spBv1.0/group1/DBIRTH/edge1/device1", "dbirth-payload", Qos::Qos1);
    ASSERT_TRUE(acked.wait_for(5s));

    // A late subscriber receives the retained certificates without the original publish being
    // retained itself.
    const auto nbirthSubscriber = make_shared<TestMqttClient>(logEngine(), "sparkplug-cert-n", true, false, ProtocolVersion::MqttV5);
    ASSERT_TRUE(nbirthSubscriber->isConnected());
    Semaphore nbirthReceived;
    string nbirthPayload;
    nbirthSubscriber->onMessage([&](const SPublishMessage& message)
    {
        nbirthPayload = string(message->payload());
        nbirthReceived.post();
    });
    ASSERT_TRUE(test::subscribeAndWait(nbirthSubscriber, "$sparkplug/certificates/spBv1.0/group1/NBIRTH/edge1", Qos::Qos1));
    ASSERT_TRUE(nbirthReceived.wait_for(5s));
    EXPECT_EQ("nbirth-payload", nbirthPayload);

    const auto dbirthSubscriber = make_shared<TestMqttClient>(logEngine(), "sparkplug-cert-d", true, false, ProtocolVersion::MqttV5);
    ASSERT_TRUE(dbirthSubscriber->isConnected());
    Semaphore dbirthReceived;
    string dbirthPayload;
    dbirthSubscriber->onMessage([&](const SPublishMessage& message)
    {
        dbirthPayload = string(message->payload());
        dbirthReceived.post();
    });
    ASSERT_TRUE(test::subscribeAndWait(dbirthSubscriber, "$sparkplug/certificates/spBv1.0/group1/DBIRTH/edge1/device1", Qos::Qos1));
    ASSERT_TRUE(dbirthReceived.wait_for(5s));
    EXPECT_EQ("dbirth-payload", dbirthPayload);

    // NDEATH timestamp rewrite: field 1 varint 1 -> delivery UTC ms; field 2 stays.
    set.m_settings.m_rewrite_ndeath_timestamp = true;
    m_controlService->SparkplugControl(set, setResponse, &authentication);
    ASSERT_TRUE(setResponse.m_result.m_success.asBool()) << setResponse.m_result.m_description.asString();

    const auto ndeathSubscriber = make_shared<TestMqttClient>(logEngine(), "sparkplug-ndeath", true, false, ProtocolVersion::MqttV5);
    ASSERT_TRUE(ndeathSubscriber->isConnected());
    Semaphore ndeathReceived;
    string ndeathPayload;
    ndeathSubscriber->onMessage([&](const SPublishMessage& message)
    {
        ndeathPayload = string(message->payload());
        ndeathReceived.post();
    });
    ASSERT_TRUE(test::subscribeAndWait(ndeathSubscriber, "spBv1.0/group1/NDEATH/edge1", Qos::Qos0));

    const string originalNdeath("\x08\x01\x12\x01x", 5);
    publisher.publish("spBv1.0/group1/NDEATH/edge1", originalNdeath, Qos::Qos0);
    ASSERT_TRUE(ndeathReceived.wait_for(5s));
    ASSERT_GE(ndeathPayload.size(), 7U);
    ASSERT_EQ('\x08', ndeathPayload[0]);
    uint64_t timestamp = 0;
    size_t pos = 1;
    unsigned shift = 0;
    for (;;)
    {
        ASSERT_LT(pos, ndeathPayload.size());
        const auto byte = static_cast<uint8_t>(ndeathPayload[pos++]);
        timestamp |= static_cast<uint64_t>(byte & 0x7fU) << shift;
        if ((byte & 0x80U) == 0)
            break;
        shift += 7;
    }
    EXPECT_GT(timestamp, 1000000000000ULL) << "the timestamp was not replaced with the UTC delivery time";
    EXPECT_EQ(string("\x12\x01x", 3), ndeathPayload.substr(pos));

    publisher.disconnect();
    nbirthSubscriber->disconnect();
    dbirthSubscriber->disconnect();
    ndeathSubscriber->disconnect();
}

} // namespace
