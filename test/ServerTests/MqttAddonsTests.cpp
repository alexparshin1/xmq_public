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

#include "server/MqttAddons.h"
#include "service/CMqttAddons.h"
#include "base/MessageProperties.h"
#include "common/mqtt/PublishMessage.h"
#include "test/PersistenceTests/PersistenceTests.h"
#include "test/SubscribeAndWait.h"
#include "test/TestMqttClient.h"

#include <gtest/gtest.h>
#include <sptk5/cutils>

#include <chrono>
#include <string>
#include <vector>

using namespace std;
using namespace std::chrono_literals;
using namespace sptk;
using namespace xmq;

namespace {

CMqttAddons addons()
{
    CMqttAddons values;
    values.m_expired_enabled = false;
    values.m_dropped_enabled = false;
    values.m_dead_enabled = false;
    values.m_client_lifecycle_enabled = false;
    values.m_lifecycle_identifier = "client-id";
    values.m_client_groups = "";
    values.m_declared_shared_subscriptions = "";
    return values;
}

void applyAddons(const shared_ptr<Settings>& settings, const CMqttAddons& values)
{
    settings->setMqttAddonsSettings(values);
    if (const auto running = Server::instances(); !running.empty())
    {
        for (auto* instance: running)
        {
            instance->reloadMqttAddonsConfig();
        }
    }
}

void applyAddonsTo(Server* server, const shared_ptr<Settings>& settings, const CMqttAddons& values)
{
    settings->setMqttAddonsSettings(values);
    server->reloadMqttAddonsConfig();
}

shared_ptr<TestMqttClient> observer(const shared_ptr<LogEngine>& logEngine, const string& clientId,
                                    const string& filter, Semaphore& received,
                                    vector<SPublishMessage>& messages)
{
    auto client = make_shared<TestMqttClient>(logEngine, clientId, true, false, ProtocolVersion::MqttV5);
    if (!client->isConnected())
    {
        return nullptr;
    }
    client->onMessage([&received, &messages](const SPublishMessage& message)
                      {
                          messages.push_back(message);
                          received.post();
                      });
    if (!test::subscribeAndWait(client, filter, Qos::Qos1))
    {
        return nullptr;
    }
    return client;
}

string property(const SPublishMessage& message, const string_view name)
{
    if (!message || !message->getProperties())
    {
        return {};
    }
    return string(message->getProperties()->getUserProperty(name));
}

} // namespace

TEST(MqttAddonsParsingTests, parsesGroupsAndDeclaredSubscriptions)
{
    CMqttAddons values = addons();
    values.m_dropped_enabled = true;
    values.m_expired_enabled = true;
    values.m_dead_enabled = true;
    values.m_client_lifecycle_enabled = true;
    values.m_lifecycle_identifier = "username";
    values.m_client_groups = "devices=client-id:dev-.*,edge-.*\nops=username:admin";
    values.m_declared_shared_subscriptions = "$share/g1/alerts/# qos=2 expiry=30 max_messages=5";

    const auto config = parseMqttAddonsConfig(values);
    EXPECT_TRUE(config.droppedEnabled);
    EXPECT_TRUE(config.expiredEnabled);
    EXPECT_TRUE(config.deadEnabled);
    EXPECT_TRUE(config.lifecycleEnabled);
    EXPECT_EQ("username", config.lifecycleIdentifier);
    ASSERT_EQ(2U, config.groups.size());
    EXPECT_EQ("devices", config.groups[0].name);
    EXPECT_EQ("client-id", config.groups[0].identifierType);
    EXPECT_EQ(2U, config.groups[0].patterns.size());
    EXPECT_FALSE(config.allEnabled);
    EXPECT_TRUE(config.remainingEnabled);
    ASSERT_EQ(1U, config.declared.size());
    EXPECT_EQ("$share/g1/alerts/#", config.declared[0].fullFilter);
    EXPECT_EQ("alerts/#", config.declared[0].topicFilter);
    EXPECT_EQ(2, config.declared[0].qos);
    EXPECT_EQ(30, config.declared[0].expirySeconds);
    EXPECT_EQ(5U, config.declared[0].maxMessages);

    auto bad = values;
    bad.m_client_groups = "all=client-id:foo";
    EXPECT_THROW(parseMqttAddonsConfig(bad), invalid_argument);
    bad = values;
    bad.m_declared_shared_subscriptions = "$share/g1/# qos=3";
    EXPECT_THROW(parseMqttAddonsConfig(bad), invalid_argument);
    bad = values;
    bad.m_lifecycle_identifier = "email";
    EXPECT_THROW(parseMqttAddonsConfig(bad), invalid_argument);
}

TEST_F(XMQ_PersistenceTests, MqttAddons_DroppedAndExpiredAnalyticalTopics)
{
    stopServers();
    const auto running = createServer(TestTcpPortNumber, TestSslPortNumber, TestServicePortNumber, true);
    const auto settings = running->getSettings();

    auto values = addons();
    values.m_dropped_enabled = true;
    values.m_expired_enabled = true;
    values.m_dead_enabled = true;
    applyAddonsTo(running.get(), settings, values);

    auto originalMaxSize = settings->m_queue_limits.m_max_size;
    auto originalMaxInflight = settings->m_queue_limits.m_max_inflight_messages;
    settings->m_queue_limits.m_max_size = 1;
    settings->m_queue_limits.m_max_inflight_messages = 1;

    Semaphore              droppedReceived;
    vector<SPublishMessage> droppedMessages;
    auto droppedObserver = observer(logEngine(), "addons-dropped-observer", "$dropped/#", droppedReceived, droppedMessages);
    ASSERT_TRUE(droppedObserver);

    Semaphore               expiredReceived;
    vector<SPublishMessage> expiredMessages;
    auto expiredObserver = observer(logEngine(), "addons-expired-observer", "$expired/#", expiredReceived, expiredMessages);
    ASSERT_TRUE(expiredObserver);

    Semaphore               deadReceived;
    vector<SPublishMessage> deadMessages;
    auto deadObserver = observer(logEngine(), "addons-dead-observer", "$dead/#", deadReceived, deadMessages);
    ASSERT_TRUE(deadObserver);

    const string topic = "addons/drop/topic";
    const string clientId = "addons-slow-persistent";
    {
        auto subscriber = make_shared<TestMqttClient>(logEngine(), clientId, false, false, ProtocolVersion::MqttV31);
        ASSERT_TRUE(subscriber->isConnected());
        ASSERT_TRUE(test::subscribeAndWait(subscriber, Destination(client::MqttClient::getTopic(topic), SubscriptionOptions(Qos::Qos1))));
        const auto before = running->systemStatistics()->getValue(SystemStatistics::SysTopicKind::BrokerClientsConnected);
        subscriber->disconnect();
        const auto deadline = chrono::steady_clock::now() + 5s;
        while (running->systemStatistics()->getValue(SystemStatistics::SysTopicKind::BrokerClientsConnected) != before - 1 &&
               chrono::steady_clock::now() < deadline)
        {
            this_thread::sleep_for(20ms);
        }
    }

    {
        auto publisher = make_shared<TestMqttClient>(logEngine(), "addons-drop-publisher", true, false, ProtocolVersion::MqttV31);
        ASSERT_TRUE(publisher->isConnected());
        Semaphore acked;
        publisher->onAck([&acked](const SMessage& message)
                         {
                             if (message && message->is(Message::Type::PublishAck))
                             {
                                 acked.post();
                             }
                         });
        publisher->publish(topic, "first", Qos::Qos1);
        ASSERT_TRUE(acked.wait_for(5s));
        publisher->publish(topic, "second", Qos::Qos1);
        ASSERT_TRUE(acked.wait_for(5s));
        publisher->disconnect();
    }

    ASSERT_TRUE(droppedReceived.wait_for(5s)) << "no $dropped analytical message";
    EXPECT_EQ("$dropped/" + topic, string(droppedMessages.front()->destination()->fullName()));
    EXPECT_EQ("second", string(droppedMessages.front()->payload()));
    EXPECT_EQ(clientId, property(droppedMessages.front(), "hmq-drop-client"));
    EXPECT_EQ(topic, property(droppedMessages.front(), "hmq-drop-topic"));
    EXPECT_EQ("1", property(droppedMessages.front(), "hmq-drop-qos"));
    EXPECT_EQ("Client Message Queue Full", property(droppedMessages.front(), "hmq-drop-reason"));

    // An offline persistent MQTT 5 session holding a message that expires.
    const string expireTopic = "addons/expire/topic";
    const string expireClient = "addons-expire-client";
    {
        auto client = make_shared<client::MqttClient>(logEngine());
        client::ConnectParameters params;
        params.m_cleanSession = false;
        auto connectProps = make_shared<MessageProperties>();
        connectProps->setProperty(Property::SessionExpiryInterval, 3600);
        ASSERT_EQ(ReasonCode::Success,
                  client->connect(Host("localhost", TestTcpPortNumber), ConnectCredentials(expireClient, "user", "secret"),
                                  params, ProtocolVersion::MqttV5, connectProps));
        ASSERT_TRUE(test::subscribeAndWait(client, Destination(client::MqttClient::getTopic(expireTopic), SubscriptionOptions(Qos::Qos1))));
        this_thread::sleep_for(100ms);
        client->disconnect();
        this_thread::sleep_for(100ms);
    }
    {
        auto publisher = make_shared<client::MqttClient>(logEngine());
        client::ConnectParameters params;
        params.m_cleanSession = true;
        ASSERT_EQ(ReasonCode::Success,
                  publisher->connect(Host("localhost", TestTcpPortNumber), ConnectCredentials("addons-expire-pub", "user", "secret"),
                                     params, ProtocolVersion::MqttV5));
        auto props = make_shared<MessageProperties>();
        props->setProperty(Property::MessageExpiryInterval, 1);
        publisher->publish(client::MqttClient::getTopic(expireTopic), Buffer("expiring"), Qos::Qos1, props);
        this_thread::sleep_for(100ms);
        publisher->disconnect();
    }

    ASSERT_TRUE(expiredReceived.wait_for(8s)) << "no $expired analytical message";
    EXPECT_EQ("$expired/" + expireTopic, string(expiredMessages.front()->destination()->fullName()));
    EXPECT_EQ("expiring", string(expiredMessages.front()->payload()));
    EXPECT_EQ(expireClient, property(expiredMessages.front(), "hmq-exp-client"));
    EXPECT_EQ(expireTopic, property(expiredMessages.front(), "hmq-exp-topic"));

    {
        auto publisher = make_shared<TestMqttClient>(logEngine(), "addons-dead-pub", true, false, ProtocolVersion::MqttV5);
        ASSERT_TRUE(publisher->isConnected());
        Semaphore acked;
        publisher->onAck([&acked](const SMessage& message)
                         {
                             if (message && message->is(Message::Type::PublishAck))
                             {
                                 acked.post();
                             }
                         });
        publisher->publish("nobody/listens", "lost", Qos::Qos1);
        ASSERT_TRUE(acked.wait_for(5s));
        publisher->disconnect();
    }
    ASSERT_TRUE(deadReceived.wait_for(5s)) << "no $dead analytical message";
    EXPECT_EQ("$dead/nobody/listens", string(deadMessages.front()->destination()->fullName()));
    EXPECT_EQ("lost", string(deadMessages.front()->payload()));
    EXPECT_EQ("addons-dead-pub", property(deadMessages.front(), "hmq-dead-client"));
    EXPECT_EQ("client", property(deadMessages.front(), "hmq-dead-origin"));

    settings->m_queue_limits.m_max_size = originalMaxSize;
    settings->m_queue_limits.m_max_inflight_messages = originalMaxInflight;
    droppedObserver->disconnect();
    expiredObserver->disconnect();
    deadObserver->disconnect();
    stopServers();
}

TEST_F(XMQ_PersistenceTests, MqttAddons_ClientLifecycleGroups)
{
    stopServers();
    const auto running = createServer(TestTcpPortNumber, TestSslPortNumber, TestServicePortNumber, true);
    const auto settings = running->getSettings();

    auto values = addons();
    values.m_client_lifecycle_enabled = true;
    values.m_client_groups = "devices=client-id:dev-.*\nops=username:admin";
    values.m_lifecycle_all_enabled = false;
    values.m_lifecycle_remaining_enabled = true;
    applyAddonsTo(running.get(), settings, values);

    Semaphore               events;
    vector<SPublishMessage> messages;
    auto lifecycleObserver = observer(logEngine(), "addons-lifecycle-observer", "$client-events/#", events, messages);
    ASSERT_TRUE(lifecycleObserver);

    {
        auto device = make_shared<TestMqttClient>(logEngine(), "dev-1", true, false, ProtocolVersion::MqttV5);
        ASSERT_TRUE(device->isConnected());
        device->disconnect();
    }
    ASSERT_TRUE(events.wait_for(5s)) << "no CONNECTED lifecycle event";
    ASSERT_TRUE(events.wait_for(5s)) << "no DISCONNECTED lifecycle event";

    vector<SPublishMessage> deviceEvents;
    for (const auto& message: messages)
    {
        if (string(message->destination()->fullName()).find("/dev-1") != string::npos)
        {
            deviceEvents.push_back(message);
        }
    }
    ASSERT_EQ(2U, deviceEvents.size());
    EXPECT_EQ("$client-events/devices/client-id/dev-1", string(deviceEvents[0]->destination()->fullName()));
    EXPECT_EQ("$client-events/devices/client-id/dev-1", string(deviceEvents[1]->destination()->fullName()));
    const string connectedJson(deviceEvents[0]->payload());
    const string disconnectedJson(deviceEvents[1]->payload());
    EXPECT_NE(string::npos, connectedJson.find("\"eventType\":\"CONNECTED\""));
    EXPECT_NE(string::npos, connectedJson.find("\"clientId\":\"dev-1\""));
    EXPECT_NE(string::npos, disconnectedJson.find("\"eventType\":\"DISCONNECTED\""));
    EXPECT_NE(string::npos, disconnectedJson.find("\"disconnectInitiator\":\"CLIENT\""));

    // A client outside every named group gets the reserved 'remaining' group.
    messages.clear();
    {
        auto guest = make_shared<TestMqttClient>(logEngine(), "guest-1", true, false, ProtocolVersion::MqttV5);
        ASSERT_TRUE(guest->isConnected());
        guest->disconnect();
    }
    ASSERT_TRUE(events.wait_for(5s));
    ASSERT_TRUE(events.wait_for(5s));
    bool sawRemaining = false;
    for (const auto& message: messages)
    {
        if (string(message->destination()->fullName()) == "$client-events/remaining/client-id/guest-1")
        {
            sawRemaining = true;
        }
    }
    EXPECT_TRUE(sawRemaining);

    lifecycleObserver->disconnect();
    stopServers();
}

TEST_F(XMQ_PersistenceTests, MqttAddons_DeclaredSharedSubscriptionQueuesAndSurvivesRestart)
{
    stopServers();
    auto running = createServer(TestTcpPortNumber, TestSslPortNumber, TestServicePortNumber, true);
    const auto settings = running->getSettings();

    auto values = addons();
    values.m_declared_shared_subscriptions = "$share/g1/declared/topic qos=1 max_messages=10";
    applyAddonsTo(running.get(), settings, values);

    {
        auto publisher = make_shared<TestMqttClient>(logEngine(), "addons-declared-pub", true, false, ProtocolVersion::MqttV5);
        ASSERT_TRUE(publisher->isConnected());
        Semaphore acked;
        publisher->onAck([&acked](const SMessage& message)
                         {
                             if (message && message->is(Message::Type::PublishAck))
                             {
                                 acked.post();
                             }
                         });
        publisher->publish("declared/topic", "queued-before-member", Qos::Qos1);
        ASSERT_TRUE(acked.wait_for(5s));
        publisher->disconnect();
    }
    this_thread::sleep_for(200ms);

    // The record is persisted under the synthetic declared queue's session id.
    const auto backend = running->getStorageBackend();
    ASSERT_TRUE(backend && backend->persistent());
    size_t stored = 0;
    backend->forEach(storage::keyPrefix(RecordKind::SessionMessage, {"$xmq-declared$$share/g1/declared/topic"}),
                     [&stored](const RecordKey&, const RecordData&) { ++stored; });
    EXPECT_EQ(1U, stored);

    running = restartServer();
    const auto restartedSettings = running->getSettings();
    applyAddonsTo(running.get(), restartedSettings, values);

    auto member = make_shared<TestMqttClient>(logEngine(), "addons-declared-member", true, false, ProtocolVersion::MqttV5);
    ASSERT_TRUE(member->isConnected());
    Semaphore received;
    vector<string> payloads;
    member->onMessage([&received, &payloads](const SPublishMessage& message)
                      {
                          payloads.emplace_back(message->payload());
                          received.post();
                      });
    ASSERT_TRUE(test::subscribeAndWait(member, "$share/g1/declared/topic", Qos::Qos1));
    ASSERT_TRUE(received.wait_for(5s)) << "declared subscription did not deliver the queued message";

    {
        auto publisher = make_shared<TestMqttClient>(logEngine(), "addons-declared-pub2", true, false, ProtocolVersion::MqttV5);
        ASSERT_TRUE(publisher->isConnected());
        publisher->publish("declared/topic", "after-member", Qos::Qos1);
        this_thread::sleep_for(200ms);
        publisher->disconnect();
    }
    ASSERT_TRUE(received.wait_for(5s)) << "declared subscription stopped delivering to its real member";
    EXPECT_EQ((vector<string> {"queued-before-member", "after-member"}), payloads);

    member->disconnect();
    stopServers();
}
