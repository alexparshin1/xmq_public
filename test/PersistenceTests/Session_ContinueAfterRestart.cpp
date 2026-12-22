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
#include "storage/StorageBackend.h"
#include "test/PersistenceTests/PersistenceTests.h"
#include "test/TestServers.h"

using namespace std;
using namespace sptk;
using namespace xmq;

namespace {

// Time allowed for a subscribe/publish to reach the server and be persisted before the
// client disconnects. Only used where there is no acknowledgement to wait on.
constexpr auto settleTime = 100ms;

shared_ptr<client::MqttClient> connectClient(const string&                 clientId,
                                             const bool                    cleanSession = false,
                                             const PublishMessageCallback& messageCallback = nullptr)
{
    auto client = make_shared<client::MqttClient>(XMQ_PersistenceTests::logEngine());

    client::ConnectParameters connectParameters;
    connectParameters.m_cleanSession = cleanSession;

    if (messageCallback)
    {
        client->onMessage(messageCallback);
    }

    EXPECT_EQ(ReasonCode::Success,
              client->connect(Host("localhost", XMQ_PersistenceTests::TestTcpPortNumber),
                  ConnectCredentials(clientId, "user", "secret"),
                  connectParameters, ProtocolVersion::MqttV31));

    return client;
}

// Subscribe, then disconnect - leaving a session the server must remember.
void createOfflineSession(const string& clientId, const list<string>& topicNames, const bool cleanSession = false)
{
    const auto subscriber = connectClient(clientId, cleanSession);
    for (const auto& topicName: topicNames)
    {
        subscriber->subscribe(topicName);
    }
    this_thread::sleep_for(settleTime);
    subscriber->disconnect();
}

void publishOneMessagePerTopic(const string& clientId, const list<string>& topicNames, const Qos qos = Qos::Qos1)
{
    const auto publisher = connectClient(clientId);
    for (const auto& topicName: topicNames)
    {
        publisher->publish(topicName, "message in " + topicName, qos);
    }
    this_thread::sleep_for(settleTime);
    publisher->disconnect();
}

// Reconnect and collect deliveries, returning how many arrived within the timeout.
size_t receiveQueuedMessages(const string& clientId, const size_t expectedCount)
{
    atomic_size_t messageCount = 0;
    Semaphore     allReceived;

    const auto subscriber = connectClient(clientId, false,
                                          [&messageCount, &allReceived, expectedCount](const SPublishMessage&)
                                          {
                                              if (++messageCount == expectedCount)
                                              {
                                                  allReceived.post();
                                              }
                                          });

    constexpr auto deliveryTimeout = 1000ms;
    EXPECT_TRUE(allReceived.wait_for(deliveryTimeout));

    subscriber->disconnect();
    return messageCount;
}

} // namespace

void XMQ_PersistenceTests::expectSessionInStorage(const SStorageBackend& backend, const string& clientId,
                                                   const size_t expectedMessageCount)
{
    EXPECT_TRUE(storageGet(backend, storage::key(RecordKind::Session, {clientId})).has_value())
        << "Session " << clientId << " is not in the storage backend";

    EXPECT_TRUE(storageGet(backend, storage::key(RecordKind::NodeSession, {server()->getNodeName(), clientId})).has_value())
        << "Session " << clientId << " is not in its node's session set - it will not be restored";

    EXPECT_EQ(expectedMessageCount, storageCount(backend, storage::keyPrefix(RecordKind::SessionMessage, {clientId})))
        << "Unexpected number of queued messages for " << clientId;
}

void XMQ_PersistenceTests::expectRestoredSession(const string& clientId, const list<string>& topicNames, const size_t expectedMessageCount)
{
    const auto session = server()->getClientSessionManager()->find(clientId);
    ASSERT_TRUE(session) << "Session " << clientId << " was not restored";

    const auto& subscribedTo = session->getSubscribedTo();
    EXPECT_EQ(topicNames.size(), subscribedTo.size());
    for (const auto& topicName: topicNames)
    {
        EXPECT_TRUE(subscribedTo.contains(topicName))
            << "Subscription to " << topicName << " was not restored";
    }

    EXPECT_EQ(expectedMessageCount, session->enqueuedMessages().size())
        << "Unexpected number of queued messages restored for " << clientId;
}

SServer XMQ_PersistenceTests::restartServer()
{
    stopServers();
    return createServer(TestTcpPortNumber, TestSslPortNumber, TestServicePortNumber, false);
}

// A persistent session that is offline across a restart keeps its subscriptions and its
// undelivered messages, and gets them on reconnect.
TEST_F(XMQ_PersistenceTests, Session_ContinueAfterServerRestart)
{
    stopServers();
    auto server = createServer(TestTcpPortNumber, TestSslPortNumber, TestServicePortNumber, true);

    const auto [publisherClientId, subscriberClientId, topicName] = makeTestNames();
    const list topicNames{topicName + "_1", topicName + "_2"};
    const auto messageCount = topicNames.size();

    createOfflineSession(subscriberClientId, topicNames);
    publishOneMessagePerTopic(publisherClientId, topicNames);

    expectSessionInStorage(server->getStorageBackend(), subscriberClientId, messageCount);
    expectRestoredSession(subscriberClientId, topicNames, messageCount);

    server = restartServer();

    // Before any client reconnects - so this measures what startup restored, not what a
    // CONNECT loaded.
    expectSessionInStorage(server->getStorageBackend(), subscriberClientId, messageCount);
    expectRestoredSession(subscriberClientId, topicNames, messageCount);

    const auto restoredCount = server->getClientSessionManager()->clientCount();
    EXPECT_EQ(restoredCount, server->systemStatistics()->getValue(
        SystemStatistics::SysTopicKind::BrokerClientsDisconnected));
    EXPECT_EQ(restoredCount, server->systemStatistics()->getValue(
        SystemStatistics::SysTopicKind::BrokerClientsTotal));

    EXPECT_EQ(messageCount, receiveQueuedMessages(subscriberClientId, messageCount));

    stopServers();
}

// A clean session is deliberately not remembered across a restart.
TEST_F(XMQ_PersistenceTests, Session_CleanSessionNotRestoredAfterServerRestart)
{
    stopServers();
    auto server = createServer(TestTcpPortNumber, TestSslPortNumber, TestServicePortNumber, true);

    const auto [publisherClientId, subscriberClientId, topicName] = makeTestNames();

    createOfflineSession(subscriberClientId, {topicName}, true);

    server = restartServer();

    EXPECT_FALSE(server->getClientSessionManager()->find(subscriberClientId))
        << "A clean session must not survive a restart";
    EXPECT_FALSE(storageGet(server->getStorageBackend(), storage::key(RecordKind::Session, {subscriberClientId})).has_value())
        << "A clean session must not be left behind in storage";

    stopServers();
}

// A restored subscription must be live, not just present: a message published after the
// restart, while the session is still offline, has to be queued for it.
TEST_F(XMQ_PersistenceTests, Session_RestoredSubscriptionReceivesNewMessages)
{
    stopServers();
    auto server = createServer(TestTcpPortNumber, TestSslPortNumber, TestServicePortNumber, true);

    const auto [publisherClientId, subscriberClientId, topicName] = makeTestNames();
    const list topicNames{topicName};

    createOfflineSession(subscriberClientId, topicNames);

    server = restartServer();

    // Nothing queued yet - the session was offline with no traffic.
    expectRestoredSession(subscriberClientId, topicNames, 0);

    publishOneMessagePerTopic(publisherClientId, topicNames);

    expectRestoredSession(subscriberClientId, topicNames, 1);
    EXPECT_EQ(1U, receiveQueuedMessages(subscriberClientId, 1));

    stopServers();
}

// QoS2 publishes must survive a restart the same way QoS1 does.
TEST_F(XMQ_PersistenceTests, Session_Qos2MessagesRestoredAfterServerRestart)
{
    stopServers();
    auto server = createServer(TestTcpPortNumber, TestSslPortNumber, TestServicePortNumber, true);

    const auto [publisherClientId, subscriberClientId, topicName] = makeTestNames();
    const list topicNames{topicName + "_1", topicName + "_2"};
    const auto messageCount = topicNames.size();

    createOfflineSession(subscriberClientId, topicNames);
    publishOneMessagePerTopic(publisherClientId, topicNames, Qos::Qos2);

    expectSessionInStorage(server->getStorageBackend(), subscriberClientId, messageCount);

    server = restartServer();

    expectRestoredSession(subscriberClientId, topicNames, messageCount);
    EXPECT_EQ(messageCount, receiveQueuedMessages(subscriberClientId, messageCount));

    stopServers();
}

// A session restored at startup has never seen a CONNECT in this process. When it takes over the
// connection that carries one, it has to remember that. Without the flag, every packet the client
// sends next was discarded as arriving before CONNECT: the PUBACK for the message restored from
// Redis, a SUBSCRIBE, the DISCONNECT. The acknowledged message stayed in Redis and was delivered
// again after the next restart, and a client's new subscription was silently ignored.
TEST_F(XMQ_PersistenceTests, Session_TakeoverAfterRestartProcessesWhatFollowsTheConnect)
{
    stopServers();
    auto server = createServer(TestTcpPortNumber, TestSslPortNumber, TestServicePortNumber, true);

    const auto [publisherClientId, subscriberClientId, topicName] = makeTestNames();
    const String queuedPayload("queued before the restart");
    const String afterPayload("published after the takeover");
    const string secondTopic = topicName + "_after";

    createOfflineSession(subscriberClientId, {topicName});
    publishOneMessagePerTopic(publisherClientId, {topicName});
    server = restartServer();

    Semaphore queuedDelivered;
    Semaphore afterDelivered;

    const auto subscriber = connectClient(subscriberClientId, false,
                                          [&queuedDelivered, &afterDelivered, &afterPayload](const SPublishMessage& message)
                                          {
                                              if (string(message->payload()) == string(afterPayload))
                                              {
                                                  afterDelivered.post();
                                              }
                                              else
                                              {
                                                  queuedDelivered.post();
                                              }
                                          });

    ASSERT_TRUE(queuedDelivered.wait_for(1000ms))
        << "The message queued before the restart was not delivered";

    // The PUBACK for that delivery has to reach the session. If it does not, the record stays in
    // Redis and the message is delivered again after the next restart.
    this_thread::sleep_for(500ms);
    expectSessionInStorage(server->getStorageBackend(), subscriberClientId, 0);

    // And a SUBSCRIBE sent after the CONNECT has to be processed, not discarded.
    subscriber->subscribe(secondTopic);
    const auto publisher = connectClient(publisherClientId, false);
    publisher->publish(secondTopic, afterPayload.c_str(), Qos::Qos1);

    // Five seconds, not one: this is not a latency assertion. A SUBSCRIBE that was discarded
    // delivers nothing however long it waits, while a takeover that is merely slow - the FreeBSD
    // night of 2026-11-19 spent the second one starting a publisher - does arrive.
    EXPECT_TRUE(afterDelivered.wait_for(5000ms))
        << "A SUBSCRIBE sent after the takeover was discarded";

    publisher->disconnect();
    subscriber->disconnect();
    stopServers();
}
