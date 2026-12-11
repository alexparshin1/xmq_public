/*
╔══════════════════════════════════════════════════════════════════════════════╗
║                       XMQ Message QUEUE                                      ║
║  copyright            © 1999-2026 by Alexey Parshin                          ║
║  email                alexeyp@gmail.com                                      ║
╟──────────────────────────────────────────────────────────────────────────────╢
║  This Source Code Form is subject to the terms of the Mozilla Public         ║
║  License, v. 2.0. If a copy of the MPL was not distributed with this         ║
║  file, You can obtain one at https://mozilla.org/MPL/2.0/.                   ║
╚══════════════════════════════════════════════════════════════════════════════╝
*/

#include "base/AckMessage.h"
#include "client/MqttClient.h"
#include "common/SubscriptionOptions.h"
#include "common/mqtt/PublishMessage.h"
#include "test/ServerTests/ServerTests.h"
#include "test/ServerTests_Suite.h"
#include "test/TestMqttClient.h"

#include <sptk5/cnet>

using namespace sptk;
using namespace std;
using namespace xmq;
using namespace xmq::client;
using namespace std::chrono_literals;

namespace xmq {

namespace {

// Its own plain listener: these tests change policies before the broker starts and must not share
// sessions with the default test node or with the suite that tests duplicate control on 1886.
constexpr uint16_t PolicyPort = ServerTests_Suite::TestTcpPortNumber + 8; // 1888

} // namespace

class ProtocolPolicyTests : public ServerTests_Suite
{
protected:
    void SetUp() override
    {
        ServerTests_Suite::SetUp();
        stopServers();
    }

    static SServer startPolicyServer(const function<void(Settings&)>& configure = {})
    {
        return createServer(PolicyPort, 0, 0, true, "protocol-policy", "user", "secret",
                            LogPriority::Info, false, false,
                            [&configure](Settings& settings)
                            {
                                settings.m_connections.m_listener[0].m_protocol = "MQTT";
                                settings.m_connections.m_listener[0].m_port = PolicyPort;
                                settings.m_connections.m_listener[0].m_enable = true;
                                if (configure)
                                {
                                    configure(settings);
                                }
                            });
    }

    static STestMqttClient connectClient(string_view clientId, const bool cleanSession = true)
    {
        auto client = make_shared<TestMqttClient>(logEngine(), clientId, cleanSession, false,
                                                  ProtocolVersion::MqttV5, SMessageProperties{}, PolicyPort);
        EXPECT_TRUE(client->isConnected());
        return client;
    }

    static void subscribeTo(const STestMqttClient& client, string_view topic, const Qos qos, Semaphore& subscribed)
    {
        client->onAck([&subscribed](const SMessage& message)
                      { if (message->is(Message::Type::SubscribeAck)) subscribed.post(); });
        client->subscribe(Destination(MqttClient::getTopic(topic), SubscriptionOptions(qos)));
    }
};

TEST_F(ProtocolPolicyTests, DefaultMaxQosAcceptsQos2)
{
    startPolicyServer();

    const auto [publisherClientId, subscriberClientId, topicName] = XMQ_ServerTests::makeTestNames();
    auto subscriber = connectClient(subscriberClientId);
    Semaphore subscribed;
    subscribeTo(subscriber, topicName, Qos::Qos2, subscribed);
    ASSERT_TRUE(subscribed.wait_for(1s));

    Semaphore received;
    auto receivedQos = Qos::Invalid;
    subscriber->onMessage([&received, &receivedQos](const SPublishMessage& message)
                          { receivedQos = message->getQos(); received.post(); });

    auto publisher = connectClient(publisherClientId);
    publisher->publish(MqttClient::getTopic(topicName), Buffer("ceiling"), Qos::Qos2);
    EXPECT_TRUE(received.wait_for(1s));
    EXPECT_EQ(receivedQos, Qos::Qos2);

    subscriber->disconnect();
    publisher->disconnect();
}

TEST_F(ProtocolPolicyTests, MaxQosRefusesQos2WithReasonCode)
{
    startPolicyServer([](Settings& settings)
                      { settings.m_server_limits.m_max_qos = 1; });

    const auto [publisherClientId, subscriberClientId, topicName] = XMQ_ServerTests::makeTestNames();
    auto subscriber = connectClient(subscriberClientId);
    Semaphore subscribed;
    subscribeTo(subscriber, topicName, Qos::Qos1, subscribed);
    ASSERT_TRUE(subscribed.wait_for(1s));

    atomic_bool received {false};
    subscriber->onMessage([&received](const SPublishMessage&) { received = true; });

    auto publisher = connectClient(publisherClientId);
    Semaphore acked;
    auto reason = ReasonCode::Success;
    publisher->onAck([&acked, &reason](const SMessage& message)
                     {
                         const auto ack = dynamic_pointer_cast<AckMessage>(message);
                         if (ack && ack->is(Message::Type::PublishReceived))
                         {
                             reason = ack->getReasonCode();
                             acked.post();
                         }
                     });
    publisher->publish(MqttClient::getTopic(topicName), Buffer("too high"), Qos::Qos2);
    ASSERT_TRUE(acked.wait_for(1s));
    EXPECT_EQ(reason, ReasonCode::QosNotSupported);

    this_thread::sleep_for(200ms);
    EXPECT_FALSE(received.load()) << "a refused publication must reach no subscriber";

    subscriber->disconnect();
    publisher->disconnect();
}

TEST_F(ProtocolPolicyTests, DefaultUpgradesOutgoingQosToTheSubscription)
{
    startPolicyServer();

    const auto [publisherClientId, subscriberClientId, topicName] = XMQ_ServerTests::makeTestNames();
    auto subscriber = connectClient(subscriberClientId);
    Semaphore subscribed;
    subscribeTo(subscriber, topicName, Qos::Qos1, subscribed);
    ASSERT_TRUE(subscribed.wait_for(1s));

    Semaphore received;
    auto receivedQos = Qos::Invalid;
    subscriber->onMessage([&received, &receivedQos](const SPublishMessage& message)
                          { receivedQos = message->getQos(); received.post(); });

    auto publisher = connectClient(publisherClientId);
    publisher->publish(MqttClient::getTopic(topicName), Buffer("published at zero"), Qos::Qos0);
    ASSERT_TRUE(received.wait_for(1s));
    EXPECT_EQ(receivedQos, Qos::Qos1) << "XMQ has always delivered at the granted subscription QoS";

    subscriber->disconnect();
    publisher->disconnect();
}

TEST_F(ProtocolPolicyTests, UpgradeOffCapsOutgoingQosAtThePublisher)
{
    startPolicyServer([](Settings& settings)
                      { settings.m_server_limits.m_upgrade_outgoing_qos = false; });

    const auto [publisherClientId, subscriberClientId, topicName] = XMQ_ServerTests::makeTestNames();
    auto subscriber = connectClient(subscriberClientId);
    Semaphore subscribed;
    subscribeTo(subscriber, topicName, Qos::Qos1, subscribed);
    ASSERT_TRUE(subscribed.wait_for(1s));

    Semaphore received;
    auto receivedQos = Qos::Invalid;
    subscriber->onMessage([&received, &receivedQos](const SPublishMessage& message)
                          { receivedQos = message->getQos(); received.post(); });

    auto publisher = connectClient(publisherClientId);
    publisher->publish(MqttClient::getTopic(topicName), Buffer("published at zero"), Qos::Qos0);
    ASSERT_TRUE(received.wait_for(1s));
    EXPECT_EQ(receivedQos, Qos::Qos0) << "the publisher's QoS is the ceiling with upgrading off";

    subscriber->disconnect();
    publisher->disconnect();
}

TEST_F(ProtocolPolicyTests, DefaultQueuesQos0ForAnOfflineSession)
{
    startPolicyServer();

    const auto [publisherClientId, subscriberClientId, topicName] = XMQ_ServerTests::makeTestNames();
    {
        auto subscriber = connectClient(subscriberClientId, false);
        Semaphore subscribed;
    subscribeTo(subscriber, topicName, Qos::Qos1, subscribed);
        ASSERT_TRUE(subscribed.wait_for(1s));
    }
    this_thread::sleep_for(200ms);

    auto publisher = connectClient(publisherClientId);
    publisher->publish(MqttClient::getTopic(topicName), Buffer("held while offline"), Qos::Qos0);
    this_thread::sleep_for(200ms);
    publisher->disconnect();

    auto subscriber = connectClient(subscriberClientId, false);
    Semaphore received;
    subscriber->onMessage([&received](const SPublishMessage&) { received.post(); });
    EXPECT_TRUE(received.wait_for(1s)) << "the default holds QoS 0 for a durable session";
    subscriber->disconnect();
}

TEST_F(ProtocolPolicyTests, QueueQos0MessagesOffDropsForAnOfflineSession)
{
    startPolicyServer([](Settings& settings)
                      { settings.m_server_limits.m_queue_qos0_messages = false; });

    const auto [publisherClientId, subscriberClientId, topicName] = XMQ_ServerTests::makeTestNames();
    {
        auto subscriber = connectClient(subscriberClientId, false);
        Semaphore subscribed;
    subscribeTo(subscriber, topicName, Qos::Qos1, subscribed);
        ASSERT_TRUE(subscribed.wait_for(1s));
    }
    this_thread::sleep_for(200ms);

    auto publisher = connectClient(publisherClientId);
    publisher->publish(MqttClient::getTopic(topicName), Buffer("not held while offline"), Qos::Qos0);
    this_thread::sleep_for(200ms);
    publisher->disconnect();

    auto subscriber = connectClient(subscriberClientId, false);
    Semaphore received;
    subscriber->onMessage([&received](const SPublishMessage&) { received.post(); });
    EXPECT_FALSE(received.wait_for(500ms)) << "the policy drops QoS 0 instead of holding it";
    subscriber->disconnect();
}

TEST_F(ProtocolPolicyTests, DefaultKeepsRetainedMessages)
{
    startPolicyServer();

    const auto [publisherClientId, subscriberClientId, topicName] = XMQ_ServerTests::makeTestNames();
    auto publisher = connectClient(publisherClientId);
    publisher->publish(MqttClient::getTopic(topicName), Buffer("held"), Qos::Qos1, {}, true);
    this_thread::sleep_for(200ms);
    publisher->disconnect();

    auto subscriber = connectClient(subscriberClientId);
    Semaphore received;
    subscriber->onMessage([&received](const SPublishMessage&) { received.post(); });
    Semaphore subscribed;
    subscribeTo(subscriber, topicName, Qos::Qos1, subscribed);
    ASSERT_TRUE(subscribed.wait_for(1s));
    EXPECT_TRUE(received.wait_for(1s)) << "no expiry means the retained message stays";
    subscriber->disconnect();
}

TEST_F(ProtocolPolicyTests, RetainExpiryIntervalRemovesRetainedMessages)
{
    startPolicyServer([](Settings& settings)
                      { settings.m_server_limits.m_retain_expiry_interval = 1; });

    const auto [publisherClientId, subscriberClientId, topicName] = XMQ_ServerTests::makeTestNames();
    auto publisher = connectClient(publisherClientId);
    publisher->publish(MqttClient::getTopic(topicName), Buffer("short lived"), Qos::Qos1, {}, true);
    this_thread::sleep_for(200ms);
    publisher->disconnect();

    // The interval is in whole seconds, so the expiry falls at the next second boundary.
    this_thread::sleep_for(1200ms);

    auto subscriber = connectClient(subscriberClientId);
    Semaphore received;
    subscriber->onMessage([&received](const SPublishMessage&) { received.post(); });
    Semaphore subscribed;
    subscribeTo(subscriber, topicName, Qos::Qos1, subscribed);
    ASSERT_TRUE(subscribed.wait_for(1s));
    EXPECT_FALSE(received.wait_for(500ms)) << "the retained message outlived its interval";
    subscriber->disconnect();
}

TEST_F(ProtocolPolicyTests, CheckRetainSourceHidesMessagesTheSourceMayNoLongerPublish)
{
    const auto server = startPolicyServer([](Settings& settings)
                                          { settings.m_server_limits.m_check_retain_source = true; });

    const auto [publisherClientId, subscriberClientId, topicName] = XMQ_ServerTests::makeTestNames();
    auto publisher = connectClient(publisherClientId);
    publisher->publish(MqttClient::getTopic(topicName), Buffer("published while allowed"), Qos::Qos1, {}, true);
    this_thread::sleep_for(200ms);
    publisher->disconnect();

    // The publisher's right is taken away after the message was stored. The message is still held,
    // but the next subscriber must not be sent something the source could no longer publish.
    server->getSettings()->userManager().store()->setDefaultDeny(true);
    server->accountsChanged();

    auto subscriber = connectClient(subscriberClientId);
    Semaphore received;
    subscriber->onMessage([&received](const SPublishMessage&) { received.post(); });
    Semaphore subscribed;
    subscribeTo(subscriber, topicName, Qos::Qos1, subscribed);
    ASSERT_TRUE(subscribed.wait_for(1s));
    EXPECT_FALSE(received.wait_for(500ms)) << "the source lost its publish right";
    subscriber->disconnect();
}

} // namespace xmq
