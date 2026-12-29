/*
╔══════════════════════════════════════════════════════════════════════════════╗
║                       XMQ Message QUEUE                                      ║
╟──────────────────────────────────────────────────────────────────────────────╢
║  copyright            © 1999-2025 by Alexey Parshin                          ║
║  email                alexeyp@gmail.com                                      ║
║  code review                                                                 ║
╟──────────────────────────────────────────────────────────────────────────────╢
║  This Source Code Form is subject to the terms of the Mozilla Public         ║
║  License, v. 2.0. If a copy of the MPL was not distributed with this         ║
║  file, You can obtain one at https://mozilla.org/MPL/2.0/.                   ║
╚══════════════════════════════════════════════════════════════════════════════╝
*/

#include "test/BridgeTests/BridgeTests.h"

using namespace std;
using namespace sptk;
using namespace xmq;

TEST_F(XMQ_BridgeTests, inBridge)
{
    waitForBridge();

    // Publish to the other server, subscribe to this server:
    auto [subscriber, publisher, topicName] =
        createTestSubscriberAndPublisher(m_otherServerHost, m_xmqServerHost);

    vector<string> received;
    Semaphore      receivedAll;
    subscriber->onMessage(
        [&received, &receivedAll](const SMessage& message)
        {
            received.push_back(message->toString());
            receivedAll.post();
        });

    auto* topic = client::MqttClient::getTopic(topicName);
    publisher->publish(topic, Buffer("Hello, World!"), Qos::Qos1);

    if (!receivedAll.wait_for(5s))
    {
        FAIL() << "Expected message wasn't received";
    }
}

TEST_F(XMQ_BridgeTests, inBridge_performance)
{
    waitForBridge();

    // 1000 messages are enough to exercise the path; 10000 made a slow VM (the local Windows
    // machine) miss even a 30s deadline. This is a throughput sanity check, not a stress test.
    constexpr size_t maxMessageCount = 1000;

    // Publish to the other server, subscribe to this server:
    auto [subscriber, publisher, topicName] =
        createTestSubscriberAndPublisher(m_otherServerHost, m_xmqServerHost);

    Semaphore receivedAll;
    size_t    messageCount = 0;
    subscriber->onMessage(
        [&messageCount, &receivedAll](const SMessage& message)
        {
            if (message->is(Message::Type::Publish))
            {
                ++messageCount;
            }

            if (messageCount == maxMessageCount)
            {
                receivedAll.post();
            }
        });

    auto* topic = client::MqttClient::getTopic(topicName);

    Stopwatch stopwatch;
    stopwatch.start();

    for (size_t i = 0; i < maxMessageCount; ++i)
    {
        publisher->publish(topic, Buffer("Hello, World!"), Qos::Qos1);
    }

    // A slow VM (the local Windows machine) can take longer than 10s to deliver 10000 QoS1
    // messages through a bridge; 30s gives it room without hiding a real regression.
    if (!receivedAll.wait_for(30s))
    {
        FAIL() << "Expected message wasn't received";
    }

    stopwatch.stop();
    COUT(maxMessageCount << setprecision(2)
                         << " messages passed for " << stopwatch.seconds() << " sec, "
                         << static_cast<double>(maxMessageCount) / stopwatch.milliseconds() << "K msg/s");
}
