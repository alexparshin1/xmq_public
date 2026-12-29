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
#include "server/SparkplugPayload.h"
#include "server/SystemStatistics.h"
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


void putVarint(string& out, uint64_t value)
{
    do
    {
        auto byte = static_cast<uint8_t>(value & 0x7fU);
        value >>= 7;
        if (value != 0)
            byte |= 0x80U;
        out.push_back(static_cast<char>(byte));
    } while (value != 0);
}

void putTag(string& out, uint32_t field, uint32_t wire)
{
    putVarint(out, (static_cast<uint64_t>(field) << 3) | wire);
}

void putLengthField(string& out, uint32_t field, string_view value)
{
    putTag(out, field, 2);
    putVarint(out, value.size());
    out.append(value);
}

string metricLong(string_view name, uint32_t datatype, uint64_t value)
{
    string out;
    putLengthField(out, 1, name);
    putTag(out, 4, 0);
    putVarint(out, datatype);
    putTag(out, 11, 0);
    putVarint(out, value);
    return out;
}

string metricDouble(string_view name, double value)
{
    string out;
    putLengthField(out, 1, name);
    putTag(out, 4, 0);
    putVarint(out, 10);
    putTag(out, 13, 1);
    out.append(reinterpret_cast<const char*>(&value), sizeof(value));
    return out;
}

string payloadWithMetrics(const vector<string>& metrics, uint64_t timestamp, uint64_t seq)
{
    string out;
    putTag(out, 1, 0);
    putVarint(out, timestamp);
    for (const auto& metric: metrics)
        putLengthField(out, 2, metric);
    putTag(out, 3, 0);
    putVarint(out, seq);
    return out;
}

TEST(SparkplugAwareTests, decodesValidatesJsonAndFansOutMetrics)
{
    const auto bytes = payloadWithMetrics({metricLong("bdSeq", 4, 7), metricDouble("Temp", 21.5)}, 1234, 5);
    SparkplugPayload payload;
    string error;
    ASSERT_TRUE(decodeSparkplugPayload(bytes, payload, error)) << error;
    EXPECT_TRUE(payload.hasTimestamp);
    EXPECT_EQ(1234U, payload.timestamp);
    EXPECT_TRUE(payload.hasSeq);
    EXPECT_EQ(5U, payload.seq);
    ASSERT_EQ(2U, payload.metrics.size());
    EXPECT_EQ("bdSeq", payload.metrics[0].name);
    EXPECT_EQ(SparkplugMetric::ValueKind::Long, payload.metrics[0].valueKind);
    EXPECT_EQ(7U, payload.metrics[0].longValue);
    EXPECT_DOUBLE_EQ(21.5, payload.metrics[1].doubleValue);
    EXPECT_TRUE(validateSparkplugPayload(payload, "NBIRTH", error)) << error;
    EXPECT_TRUE(validateSparkplugPayload(payload, "NDEATH", error)) << error;

    const auto json = sparkplugPayloadToJson("spBv1.0/g/NDATA/e", payload);
    EXPECT_NE(string::npos, json.find("\"topic\":\"spBv1.0/g/NDATA/e\"")) << json;
    EXPECT_NE(string::npos, json.find("\"bdSeq\"")) << json;
    EXPECT_NE(string::npos, json.find("\"value\":21.5")) << json;

    const vector<string_view> path {"spBv1.0", "g", "DDATA", "e", "d"};
    const auto fanout = sparkplugMetricFanout(path, payload);
    ASSERT_EQ(2U, fanout.size());
    EXPECT_EQ("$sparkplug/metrics/g/e/d/bdSeq", fanout[0].topic);
    EXPECT_EQ("7", fanout[0].payload);
    EXPECT_EQ("$sparkplug/metrics/g/e/d/Temp", fanout[1].topic);
    EXPECT_EQ("21.5", fanout[1].payload);

    // Missing bdSeq is refused for NBIRTH, and a datatype/value mismatch is refused.
    const auto noBdSeqBytes = payloadWithMetrics({metricDouble("Temp", 21.5)}, 1, 1);
    SparkplugPayload noBdSeq;
    ASSERT_TRUE(decodeSparkplugPayload(noBdSeqBytes, noBdSeq, error));
    EXPECT_FALSE(validateSparkplugPayload(noBdSeq, "NBIRTH", error));
    EXPECT_NE(string::npos, error.find("bdSeq")) << error;

    string mismatched;
    putLengthField(mismatched, 1, "x");
    putTag(mismatched, 4, 0);
    putVarint(mismatched, 12); // String
    putTag(mismatched, 11, 0);
    putVarint(mismatched, 7);  // long_value instead
    const auto mismatchBytes = payloadWithMetrics({mismatched}, 1, 1);
    SparkplugPayload mismatch;
    ASSERT_TRUE(decodeSparkplugPayload(mismatchBytes, mismatch, error));
    EXPECT_FALSE(validateSparkplugPayload(mismatch, "NDATA", error));

    string malformed("\x08\x80", 2);
    SparkplugPayload bad;
    EXPECT_FALSE(decodeSparkplugPayload(malformed, bad, error));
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

TEST_F(SparkplugAwareServerTests, validatesPublishesJsonFansOutAndCountsInvalid)
{
    HttpAuthentication authentication("bearer " + Login("admin", "admin"));
    CSparkplugControl set;
    set.m_action = "set";
    set.m_settings.m_enabled = true;
    set.m_settings.m_namespace = "spBv1.0";
    set.m_settings.m_validate_payloads = true;
    set.m_settings.m_invalid_action = "reject";
    set.m_settings.m_publish_json = true;
    set.m_settings.m_fanout_metrics = true;
    CSparkplugControlResponse setResponse;
    m_controlService->SparkplugControl(set, setResponse, &authentication);
    ASSERT_TRUE(setResponse.m_result.m_success.asBool()) << setResponse.m_result.m_description.asString();

    const auto jsonSubscriber = make_shared<TestMqttClient>(logEngine(), "sparkplug-json-sub", true, false, ProtocolVersion::MqttV5);
    ASSERT_TRUE(jsonSubscriber->isConnected());
    Semaphore jsonReceived;
    string jsonPayload;
    jsonSubscriber->onMessage([&](const SPublishMessage& message)
    {
        jsonPayload = string(message->payload());
        jsonReceived.post();
    });
    ASSERT_TRUE(test::subscribeAndWait(jsonSubscriber, "$sparkplug/json/spBv1.0/grp/NDATA/edge1", Qos::Qos0));

    const auto metricSubscriber = make_shared<TestMqttClient>(logEngine(), "sparkplug-metric-sub", true, false, ProtocolVersion::MqttV5);
    ASSERT_TRUE(metricSubscriber->isConnected());
    Semaphore metricReceived;
    string metricPayload;
    metricSubscriber->onMessage([&](const SPublishMessage& message)
    {
        metricPayload = string(message->payload());
        metricReceived.post();
    });
    ASSERT_TRUE(test::subscribeAndWait(metricSubscriber, "$sparkplug/metrics/grp/edge1/Temp", Qos::Qos0));

    TestMqttClient publisher(logEngine(), "sparkplug-module-pub", true, false, ProtocolVersion::MqttV5);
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

    const auto before = server()->systemStatistics()->getValue(SystemStatistics::SysTopicKind::BrokerSparkplugInvalidPayloads);
    const auto validPayload = payloadWithMetrics({metricDouble("Temp", 21.5)}, 1234, 5);
    publisher.publish("spBv1.0/grp/NDATA/edge1", validPayload, Qos::Qos1);
    ASSERT_TRUE(acked.wait_for(5s));
    EXPECT_EQ(ReasonCode::Success, ackReason);
    ASSERT_TRUE(jsonReceived.wait_for(5s)) << "no JSON copy was published";
    EXPECT_NE(string::npos, jsonPayload.find("\"value\":21.5")) << jsonPayload;
    ASSERT_TRUE(metricReceived.wait_for(5s)) << "no metric fan-out was published";
    EXPECT_EQ("21.5", metricPayload);

    ackReason = ReasonCode::UnspecifiedError;
    publisher.publish("spBv1.0/grp/NDATA/edge1", "not-a-protobuf-payload", Qos::Qos1);
    ASSERT_TRUE(acked.wait_for(5s));
    EXPECT_EQ(ReasonCode::PayloadFormatInvalid, ackReason);
    EXPECT_EQ(before + 1, server()->systemStatistics()->getValue(SystemStatistics::SysTopicKind::BrokerSparkplugInvalidPayloads));

    publisher.disconnect();
    jsonSubscriber->disconnect();
    metricSubscriber->disconnect();
}

} // namespace
