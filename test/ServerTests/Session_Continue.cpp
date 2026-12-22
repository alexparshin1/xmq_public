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

#include "common/mqtt/PublishMessage.h"
#include "test/ServerTests/ExternalClient/ExternalClient.h"
#include "test/ServerTests/ServerTests.h"
#include "test/TestTimeout.h"
#include "test/TestMqttClient.h"
#include "test/SubscribeAndWait.h"
#include "test/TestServers.h"
#include "test/StorageTests/TestStorage.h"
#include "storage/StorageBackend.h"

using namespace std;
using namespace sptk;
using namespace xmq;

void XMQ_ServerTests::testSessionReconnect(bool cleanSession)
{
    constexpr auto qos = Qos::Qos1;
    const auto     protocolVersion = GetParam();

    const auto [publisherClientId, subscriberClientId, topicName] = makeTestNames();

    // Subscribe a client to the topic and exit
    shared_ptr<client::MqttClient> subscriber = make_shared<TestMqttClient>(logEngine(), subscriberClientId, cleanSession, false, protocolVersion);
    ASSERT_TRUE(subscriber->isConnected());
    ASSERT_TRUE(test::subscribeAndWait(subscriber, Destination(client::MqttClient::getTopic(topicName), SubscriptionOptions(qos))));
    subscriber->disconnect();

    // Publish one message while the subscriber is not connected
    const auto publisher = make_shared<TestMqttClient>(logEngine(), publisherClientId, true, false, protocolVersion);
    ASSERT_TRUE(publisher->isConnected());
    const auto published = make_shared<Semaphore>();
    publisher->onAck([published](const SMessage& message)
                     {
                         if (message->is(Message::Type::PublishAck))
                         {
                             published->post();
                         }
                     });
    publisher->publish(topicName, "Test Data", qos);
    ASSERT_TRUE(published->wait_for(2s));

    // Install the receiver before reconnecting: queued messages may arrive with CONNACK.
    // For a persistent session, don't re-subscribe to the same topic as we expect subscriptions to be preserved.
    subscriber = make_shared<client::MqttClient>(logEngine());
    const auto messageCount = make_shared<atomic_size_t>(0);
    const auto received = make_shared<Semaphore>();
    subscriber->onMessage([messageCount, received](const SPublishMessage&)
                          {
                              ++*messageCount;
                              received->post();
                          });
    ASSERT_EQ(ReasonCode::Success,
              subscriber->connect(Host("localhost", TestTcpPortNumber), {subscriberClientId, "user", "secret"},
                                  {.m_cleanSession = cleanSession}, protocolVersion));
    if (cleanSession)
    {
        ASSERT_TRUE(test::subscribeAndWait(subscriber, Destination(client::MqttClient::getTopic(topicName), SubscriptionOptions(qos))));
    }

    if (cleanSession)
    {
        EXPECT_FALSE(received->wait_for(100ms));
    }
    else
    {
        EXPECT_TRUE(received->wait_for(2s));
    }
    subscriber->onMessage({});
    EXPECT_EQ(cleanSession ? 0U : 1U, messageCount->load());
}

TEST_P(XMQ_ServerTests, Session_Clean)
{
    testSessionReconnect(true);
}

TEST_P(XMQ_ServerTests, Session_Continue)
{
    testSessionReconnect(false);
}

TEST_F(XMQ_ServerTests, Session_Clean_RemovesRedisState)
{
    const auto clientId = makeTestNames().m_subscriberClientId;
    const auto host = Host("localhost", TestTcpPortNumber);
    const auto backend = server()->getStorageBackend();
    ASSERT_TRUE(backend);
    const auto waitFor = [](const function<bool()>& predicate, const chrono::milliseconds timeout)
    {
        const auto deadline = chrono::steady_clock::now() + timeout;
        do
        {
            if (predicate())
            {
                return true;
            }
            this_thread::sleep_for(10ms);
        } while (chrono::steady_clock::now() < deadline);
        return predicate();
    };

    const auto stateExists = [&backend, &clientId]
    {
        return storageGet(backend, storage::key(RecordKind::Session, {clientId})).has_value() ||
               storageGet(backend, storage::key(RecordKind::SessionOwner, {clientId})).has_value() ||
               storageGet(backend, storage::key(RecordKind::NodeSession, {server()->getNodeName(), clientId})).has_value() ||
               storageCount(backend, storage::keyPrefix(RecordKind::SessionMessage, {clientId})) > 0 ||
               storageCount(backend, storage::keyPrefix(RecordKind::SessionQos2, {clientId})) > 0;
    };

    auto persistentClient = make_shared<client::MqttClient>();
    ASSERT_EQ(ReasonCode::Success,
              persistentClient->connect(host, {clientId, "user", "secret"}, {.m_cleanSession = false},
                                        ProtocolVersion::MqttV5));
    ASSERT_TRUE(persistentClient->isConnected());
    ASSERT_TRUE(waitFor([&]
                        {
                            return storageGet(backend, storage::key(RecordKind::NodeSession, {server()->getNodeName(), clientId})).has_value() &&
                                   storageGet(backend, storage::key(RecordKind::Session, {clientId})).has_value();
                        }, 5s)) << "persistent session was not stored in the backend";
    persistentClient->disconnect();

    auto cleanClient = make_shared<client::MqttClient>();
    ASSERT_EQ(ReasonCode::Success,
              cleanClient->connect(host, {clientId, "user", "secret"}, {.m_cleanSession = true},
                                   ProtocolVersion::MqttV5));
    ASSERT_TRUE(cleanClient->isConnected());
    cleanClient->disconnect();

    const auto cleared = waitFor([&]
                                 {
                                     return !stateExists();
                                 }, 5s);
    EXPECT_TRUE(cleared) << "clean session left stored state for " << clientId
                         << ": session=" << storageGet(backend, storage::key(RecordKind::Session, {clientId})).has_value()
                         << ", node membership=" << storageGet(backend, storage::key(RecordKind::NodeSession, {server()->getNodeName(), clientId})).has_value()
                         << ", message records=" << storageCount(backend, storage::keyPrefix(RecordKind::SessionMessage, {clientId}))
                         << ", qos2=" << storageCount(backend, storage::keyPrefix(RecordKind::SessionQos2, {clientId}));
}
