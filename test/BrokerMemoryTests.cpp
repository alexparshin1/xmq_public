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

#include "base/MessageQueue.h"
#include "common/mqtt/PublishMessage.h"
#include <gtest/gtest.h>
#include <sptk5/cutils>

using namespace std;
using namespace sptk;
using namespace xmq;

namespace
{
SMessageDispatch makeDispatch(TopicManager& topicManager, const string_view topic, const string_view payload,
                              const Qos qos)
{
    const SMessage message = make_shared<mqtt::PublishMessage>(topicManager.getTopic(topic), payload);
    return make_shared<MessageDispatch>(message, qos);
}

/// A payload of `size` bytes. string_view has no fill constructor, so the string makes it.
string_view makePayload(const size_t size)
{
    const auto text = string(size, 'p');
    return string_view(text);
}

/// What one queued publication costs, as MessageQueue counts it: its payload and the topic it
/// names. The same number ClientSession::publishedBytes() reports against the ceiling.
uint64_t bytesOf(const string_view topic, const string_view payload)
{
    return topic.size() + payload.size();
}
} // namespace

/**
 * @brief The broker-wide ceiling on queued message bytes: every session queue reports the payload
 * and topic bytes it holds to the one instance the server owns, and the counter never underflows.
 */
TEST(XMQ_BrokerMemoryTests, SharedCounterSumsQueues)
{
    auto brokerMemory = make_shared<BrokerMemory>();
    auto topicManager = make_shared<TopicManager>();
    auto forward      = [](const SMessageDispatch&)
    {
    };

    const auto topic1 = string_view("t1");
    const auto topic2 = string_view("t2");
    const auto payload = makePayload(100);

    // One queue holding a 100-byte payload on "t1".
    MessageQueue queue1(100, forward, brokerMemory);
    queue1.queueMessage(makeDispatch(*topicManager, topic1, payload, Qos::Qos1));
    EXPECT_EQ(bytesOf(topic1, payload), brokerMemory->bytes());

    // A second queue holds its own bytes; the counter is the sum of both.
    MessageQueue queue2(100, forward, brokerMemory);
    queue2.queueMessage(makeDispatch(*topicManager, topic2, payload, Qos::Qos1));
    EXPECT_EQ(bytesOf(topic1, payload) + bytesOf(topic2, payload), brokerMemory->bytes());

    // Draining the first queue leaves only the second queue's bytes.
    queue1.clear();
    EXPECT_EQ(bytesOf(topic2, payload), brokerMemory->bytes());

    // A queue without a broker reports to nothing.
    {
        MessageQueue queue3(100, forward);
        queue3.queueMessage(makeDispatch(*topicManager, string_view("t3"), payload, Qos::Qos1));
        EXPECT_EQ(bytesOf(topic2, payload), brokerMemory->bytes());
    }
}

TEST(XMQ_BrokerMemoryTests, DestructorReturnsHeldBytes)
{
    auto brokerMemory = make_shared<BrokerMemory>();
    auto topicManager = make_shared<TopicManager>();
    auto forward      = [](const SMessageDispatch&)
    {
    };

    const auto topic = string_view("t1");
    const auto payload = makePayload(200);

    {
        MessageQueue queue(100, forward, brokerMemory);
        queue.queueMessage(makeDispatch(*topicManager, topic, payload, Qos::Qos1));
        queue.queueMessage(makeDispatch(*topicManager, topic, payload, Qos::Qos1));
        EXPECT_EQ(2 * bytesOf(topic, payload), brokerMemory->bytes());
    }
    EXPECT_EQ(0u, brokerMemory->bytes());
}

TEST(XMQ_BrokerMemoryTests, QueuedBytesCountPayloadAndTopic)
{
    // The counter counts what the queue holds, as MessageQueue and ClientSession count it:
    // payload plus topic - not the object's size in memory.
    auto brokerMemory = make_shared<BrokerMemory>();
    auto topicManager = make_shared<TopicManager>();
    auto forward      = [](const SMessageDispatch&)
    {
    };

    const auto topic = string_view("t1");
    const auto payload = makePayload(100);

    MessageQueue queue(100, forward, brokerMemory);
    queue.queueMessage(makeDispatch(*topicManager, topic, payload, Qos::Qos1));
    EXPECT_EQ(bytesOf(topic, payload), brokerMemory->bytes());
}

TEST(XMQ_BrokerMemoryTests, AckReturnsBytes)
{
    auto brokerMemory = make_shared<BrokerMemory>();
    auto topicManager = make_shared<TopicManager>();
    auto forward      = [](const SMessageDispatch&)
    {
    };

    const auto topic = string_view("t1");
    const auto payload = makePayload(100);
    const auto bytes = bytesOf(topic, payload);

    // A QoS 1 dispatch stays in flight until its acknowledgement arrives, so the bytes are
    // held until then.
    MessageQueue queue(100, forward, brokerMemory);
    const auto messageId = queue.queueMessage(makeDispatch(*topicManager, topic, payload, Qos::Qos1));
    EXPECT_NE(MessageId(0), messageId);
    EXPECT_EQ(bytes, brokerMemory->bytes());

    // The acknowledgement path releases the bytes the delivery held.
    queue.receiveAck(messageId, Message::Type::PublishAck);
    EXPECT_EQ(0u, brokerMemory->bytes());
}

TEST(XMQ_BrokerMemoryTests, SharedCounterCountsQueuedMessages)
{
    auto brokerMemory = make_shared<BrokerMemory>();
    auto topicManager = make_shared<TopicManager>();
    auto forward      = [](const SMessageDispatch&)
    {
    };

    const auto topic = string_view("t1");
    const auto payload = makePayload(10);

    {
        MessageQueue queue1(100, forward, brokerMemory);
        const auto firstId = queue1.queueMessage(makeDispatch(*topicManager, topic, payload, Qos::Qos1));
        EXPECT_EQ(1u, brokerMemory->messages());
        queue1.queueMessage(makeDispatch(*topicManager, topic, payload, Qos::Qos1));
        EXPECT_EQ(2u, brokerMemory->messages());

        queue1.receiveAck(firstId, Message::Type::PublishAck);
        EXPECT_EQ(1u, brokerMemory->messages());

        queue1.clear();
        EXPECT_EQ(0u, brokerMemory->messages());
        EXPECT_EQ(0u, brokerMemory->bytes());
    }

    // Destroying a queue with held messages drops its count with its bytes.
    {
        MessageQueue queue2(1, forward, brokerMemory);
        queue2.queueMessage(makeDispatch(*topicManager, topic, payload, Qos::Qos1));
        queue2.queueMessage(makeDispatch(*topicManager, topic, payload, Qos::Qos1)); // waiting behind the one-message window
        EXPECT_EQ(2u, brokerMemory->messages());
    }
    EXPECT_EQ(0u, brokerMemory->messages());
    EXPECT_EQ(0u, brokerMemory->bytes());

    // A queue without a broker reports to nothing.
    MessageQueue standalone(100, forward);
    standalone.queueMessage(makeDispatch(*topicManager, topic, payload, Qos::Qos1));
    EXPECT_EQ(0u, brokerMemory->messages());

    brokerMemory->removeMessage(5);
    EXPECT_EQ(0u, brokerMemory->messages()) << "removing more messages than counted must saturate at zero";
}

TEST(XMQ_BrokerMemoryTests, RemoveSaturatesAtZero)
{
    auto brokerMemory = make_shared<BrokerMemory>();

    brokerMemory->remove(100);
    EXPECT_EQ(0u, brokerMemory->bytes());

    brokerMemory->add(50);
    brokerMemory->remove(100);
    EXPECT_EQ(0u, brokerMemory->bytes());

    brokerMemory->add(200);
    EXPECT_EQ(200u, brokerMemory->bytes());
    brokerMemory->remove(50);
    EXPECT_EQ(150u, brokerMemory->bytes());
}
