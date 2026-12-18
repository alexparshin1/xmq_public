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

using namespace std;
using namespace sptk;

using namespace xmq;

namespace {
set<MessageId> queueMessages(const STopicManager& topicManager, MessageQueue& inflightQueue, const size_t expectedMessageCount, Qos qos)
{
    const string   payload("payload");
    set<MessageId> messageIds;

    for (size_t i = 0; i < expectedMessageCount; ++i)
    {
        SMessage message(new mqtt::PublishMessage(topicManager->getTopic("topic1"), string_view(payload)));
        auto     messageDispatch = make_shared<MessageDispatch>(message, qos);
        auto     messageId = inflightQueue.queueMessage(messageDispatch);
        if (qos != Qos::Qos0)
        {
            messageIds.insert(messageId);
        }
    }
    return messageIds;
}

void passMessages(Qos qos, size_t totalMessageCount, uint16_t maxInflightMessages, bool ackAllMessages, bool expectSuccess)
{
    size_t messageCount = 0;

    MessageQueue messageQueue(maxInflightMessages,
                              [&messageCount](const SMessageDispatch& messageDispatch)
                              {
                                  if (messageDispatch->m_message->is(Message::Type::Publish))
                                  {
                                      ++messageCount;
                                  }
                              });

    const auto measurePerformance = totalMessageCount >= 1000;

    auto topicManager = make_shared<TopicManager>();

    Stopwatch stopwatch;

    const auto messageIds = queueMessages(topicManager, messageQueue, totalMessageCount, qos);

    if (ackAllMessages)
    {
        if (qos == Qos::Qos1)
        {
            for (const auto& messageId: messageIds)
            {
                messageQueue.receiveAck(messageId, Message::Type::PublishAck);
            }
        }
        else if (qos == Qos::Qos2)
        {
            for (const auto& messageId: messageIds)
            {
                messageQueue.receiveAck(messageId, Message::Type::PublishReceived);
                messageQueue.receiveAck(messageId, Message::Type::PublishComplete);
            }
        }
    }

    if (expectSuccess)
    {
        EXPECT_EQ(totalMessageCount, messageCount);
    }
    else
    {
        EXPECT_EQ(maxInflightMessages, messageCount);
    }

    stopwatch.stop();

    if (measurePerformance)
    {
        COUT("InflightQueue, getQos" << static_cast<int>(qos) << ": Passed " << totalMessageCount << " msgs, " << setprecision(1) << fixed << totalMessageCount / stopwatch.milliseconds() << "K msgs/s");
    }
}

constexpr uint16_t maxInflightMessages = 10;

} // namespace

// MQTT 5.0 4.4 requires unacknowledged messages to be resent under their original packet ids, so
// that an acknowledgement still in flight when a session moves between nodes matches the message
// it was sent for. Restoring under a fresh id would let a late ack retire an unrelated message.
TEST(XMQ_InflightQueue, restoreKeepsOriginalDeliveryId)
{
    MessageQueue messageQueue(maxInflightMessages, [](const SMessageDispatch&) {});

    const auto topicManager = make_shared<TopicManager>();
    const auto payload = string("payload");

    constexpr MessageId originalId = 700;

    SMessage   message(new mqtt::PublishMessage(topicManager->getTopic("topic1"), string_view(payload)));
    auto       restored = make_shared<MessageDispatch>(message, Qos::Qos1, originalId);
    const auto restoredCopy = restored;

    EXPECT_EQ(originalId, messageQueue.restoreMessage(restored));
    EXPECT_EQ(originalId, restoredCopy->m_deliveryId);

    // The allocator must now sit above the restored id, or a message queued afterwards would be
    // handed an id the client is still expecting to acknowledge.
    SMessage   freshMessage(new mqtt::PublishMessage(topicManager->getTopic("topic1"), string_view(payload)));
    auto       fresh = make_shared<MessageDispatch>(freshMessage, Qos::Qos1);
    const auto freshId = messageQueue.queueMessage(fresh);
    EXPECT_GT(freshId, originalId);
}

// Records written before the delivery id was persisted carry 0, and have to keep working.
TEST(XMQ_InflightQueue, restoreWithoutDeliveryIdAllocatesFresh)
{
    MessageQueue messageQueue(maxInflightMessages, [](const SMessageDispatch&) {});

    const auto topicManager = make_shared<TopicManager>();
    const auto payload = string("payload");

    SMessage message(new mqtt::PublishMessage(topicManager->getTopic("topic1"), string_view(payload)));
    auto     restored = make_shared<MessageDispatch>(message, Qos::Qos1);
    ASSERT_EQ(0, restored->m_deliveryId);

    const auto assignedId = messageQueue.restoreMessage(restored);
    EXPECT_NE(0, assignedId) << "0 is not a valid MQTT packet identifier";
}

// An id allocated before the delivery record is persisted must survive queueing unchanged,
// otherwise the record and the wire would disagree about which message the id refers to.
TEST(XMQ_InflightQueue, queueKeepsPreallocatedDeliveryId)
{
    MessageQueue messageQueue(maxInflightMessages, [](const SMessageDispatch&) {});

    const auto topicManager = make_shared<TopicManager>();
    const auto payload = string("payload");

    const auto preallocatedId = messageQueue.nextDeliveryId();
    EXPECT_NE(0, preallocatedId);

    SMessage   message(new mqtt::PublishMessage(topicManager->getTopic("topic1"), string_view(payload)));
    auto       dispatch = make_shared<MessageDispatch>(message, Qos::Qos1, preallocatedId);
    const auto queuedId = messageQueue.queueMessage(dispatch);

    EXPECT_EQ(preallocatedId, queuedId);
    EXPECT_EQ(preallocatedId, dispatch->m_deliveryId);
}

TEST(XMQ_InflightQueue, passFewMessages)
{
    constexpr size_t totalMessageCount = 10;
    passMessages(Qos::Qos0, totalMessageCount, maxInflightMessages, false, true);
    passMessages(Qos::Qos1, totalMessageCount, maxInflightMessages, false, true);
    passMessages(Qos::Qos2, totalMessageCount, maxInflightMessages, false, true);
}

TEST(XMQ_InflightQueue, passMessagesNoAcks)
{
    constexpr size_t totalMessageCount = 20;
    passMessages(Qos::Qos0, totalMessageCount, maxInflightMessages, false, true);
    passMessages(Qos::Qos1, totalMessageCount, maxInflightMessages, false, false);
    passMessages(Qos::Qos2, totalMessageCount, maxInflightMessages, false, false);
}

TEST(XMQ_InflightQueue, passMessagesWithAcks)
{
    constexpr size_t totalMessageCount = 20;
    passMessages(Qos::Qos0, totalMessageCount, maxInflightMessages, true, true);
    passMessages(Qos::Qos1, totalMessageCount, maxInflightMessages, true, true);
    passMessages(Qos::Qos2, totalMessageCount, maxInflightMessages, true, true);
}

TEST(XMQ_InflightQueue, performance)
{
    constexpr size_t totalMessageCount = 1000;
    passMessages(Qos::Qos0, totalMessageCount, maxInflightMessages, true, true);
    passMessages(Qos::Qos1, totalMessageCount, maxInflightMessages, true, true);
    passMessages(Qos::Qos2, totalMessageCount, maxInflightMessages, true, true);
}

// The in-flight window is the client's own, but what a session holds beyond it is the node's
// memory: a subscriber that stops acknowledging used to grow it without bound, one session at a
// time. On a two-node Windows cluster 3000 subscriptions fanned out to 16 GB of virtual memory on
// 8 GB machines, and both brokers stopped. The queue now drops the newest message instead, and
// says so - counting what is in flight too, because a message in the window is held by the same
// session and costs the same memory.
TEST(XMQ_InflightQueue, queueLimitsDropTheNewestMessageAndCountIt)
{
    size_t forwarded = 0;
    // A window of one: the first message is in flight, the second has to wait, and the limit of two
    // messages is reached by those two together.
    MessageQueue messageQueue(1,
                              [&forwarded](const SMessageDispatch&)
                              {
                                  ++forwarded;
                              });
    messageQueue.setQueueLimits(2, 0);

    const auto topicManager = make_shared<TopicManager>();
    const auto payload = string("payload");

    const auto queue = [&](const char* topic)
    {
        SMessage message(new mqtt::PublishMessage(topicManager->getTopic(topic), string_view(payload)));
        return messageQueue.queueMessage(make_shared<MessageDispatch>(message, Qos::Qos1));
    };

    EXPECT_NE(0U, queue("topic1"));  // in flight, 1 of 2
    EXPECT_NE(0U, queue("topic2"));  // waiting, 2 of 2
    EXPECT_EQ(0U, queue("topic3"));  // dropped: the session already holds two
    EXPECT_EQ(0U, queue("topic4"));  // dropped
    EXPECT_EQ(0U, queue("topic5"));  // dropped

    EXPECT_EQ(2U, messageQueue.size()) << "the session grew past its limit";
    EXPECT_EQ(3U, messageQueue.droppedMessages());
    EXPECT_EQ(1U, forwarded) << "a dropped message was sent anyway";
}

// The same bound in bytes, because a message count says nothing about a queue of 256 KB payloads.
// The two limits are independent: whichever the session reaches first is the one that stops it.
TEST(XMQ_InflightQueue, byteLimitDropsWhatDoesNotFit)
{
    MessageQueue messageQueue(4, [](const SMessageDispatch&) {});
    // Room for one message - 7 bytes of payload and the 6-byte topic name - and not for the second.
    // The window is wide enough for four, so only the byte limit can be what refuses it.
    messageQueue.setQueueLimits(0, 20);

    const auto topicManager = make_shared<TopicManager>();
    const auto payload = string("payload"); // 7 bytes

    const auto queue = [&](const char* topic)
    {
        SMessage message(new mqtt::PublishMessage(topicManager->getTopic(topic), string_view(payload)));
        return messageQueue.queueMessage(make_shared<MessageDispatch>(message, Qos::Qos1));
    };

    EXPECT_NE(0U, queue("topic1")); // 13 bytes, in flight
    EXPECT_EQ(0U, queue("topic2")) << "the byte limit was not applied to what the session holds";
    EXPECT_EQ(1U, messageQueue.droppedMessages());

    // And a message count alone, with room to spare in bytes: the limits do not stand in for one
    // another.
    MessageQueue countLimited(4, [](const SMessageDispatch&) {});
    countLimited.setQueueLimits(2, 1'000'000);

    EXPECT_NE(0U, countLimited.queueMessage(make_shared<MessageDispatch>(
                  SMessage(new mqtt::PublishMessage(topicManager->getTopic("topic1"), string_view(payload))), Qos::Qos1)));
    EXPECT_NE(0U, countLimited.queueMessage(make_shared<MessageDispatch>(
                  SMessage(new mqtt::PublishMessage(topicManager->getTopic("topic2"), string_view(payload))), Qos::Qos1)));
    EXPECT_EQ(0U, countLimited.queueMessage(make_shared<MessageDispatch>(
                  SMessage(new mqtt::PublishMessage(topicManager->getTopic("topic3"), string_view(payload))), Qos::Qos1)))
        << "the message limit was not applied to what the session holds";
    EXPECT_EQ(1U, countLimited.droppedMessages());
}

TEST(XMQ_InflightQueue, durableReservationsCountBeforeRecordsAreCommitted)
{
    MessageQueue queue(4, [](const SMessageDispatch&) {});
    queue.setQueueLimits(2, 1000);
    ASSERT_TRUE(queue.reserve(13));
    ASSERT_TRUE(queue.reserve(13));
    EXPECT_EQ(0U, queue.size());
    EXPECT_FALSE(queue.canAccept(1));
    EXPECT_FALSE(queue.reserve(1));
    queue.cancelReservation(13);
    EXPECT_TRUE(queue.canAccept(13));

    const auto topics = make_shared<TopicManager>();
    auto message = make_shared<mqtt::PublishMessage>(topics->getTopic("topic1"), string_view("payload"));
    const auto id = queue.queueReservedMessage(make_shared<MessageDispatch>(message, Qos::Qos1));
    EXPECT_EQ(1U, queue.size());
    ASSERT_TRUE(queue.reserve(13));
    EXPECT_FALSE(queue.canAccept(1));
    queue.cancelReservation(13);
    queue.receiveAck(id, Message::Type::PublishAck);
    EXPECT_TRUE(queue.canAccept(13));
}

TEST(XMQ_InflightQueue, durableReservationBytesAreReleasedOnRollback)
{
    MessageQueue queue(4, [](const SMessageDispatch&) {});
    queue.setQueueLimits(0, 20);
    ASSERT_TRUE(queue.reserve(13));
    EXPECT_FALSE(queue.canAccept(8));
    EXPECT_FALSE(queue.reserve(8));
    queue.cancelReservation(13);
    EXPECT_TRUE(queue.canAccept(20));
}

// The in-flight window has a byte limit as well as a message count: a count of 128 says nothing
// about how much a client that does not acknowledge holds when the payloads are large. Messages
// over the byte window wait rather than drop, exactly as they do over the count window.
TEST(XMQ_InflightQueue, maxInflightBytesQueuesBehindTheWindow)
{
    size_t forwarded = 0;
    MessageQueue messageQueue(10,
                              [&forwarded](const SMessageDispatch&)
                              {
                                  ++forwarded;
                              });
    messageQueue.setMaxInflightBytes(20);
    messageQueue.setQueueLimits(0, 0);

    const auto topicManager = make_shared<TopicManager>();
    const auto payload = string("payload"); // 7 bytes; topic1 is 6, so each message is 13 bytes

    const auto queue = [&](const char* topic)
    {
        SMessage message(new mqtt::PublishMessage(topicManager->getTopic(topic), string_view(payload)));
        return messageQueue.queueMessage(make_shared<MessageDispatch>(message, Qos::Qos1));
    };

    const auto firstId = queue("topic1");
    EXPECT_NE(0U, firstId);
    EXPECT_EQ(1U, forwarded) << "the first message did not enter the empty window";

    const auto secondId = queue("topic2");
    EXPECT_NE(0U, secondId);
    EXPECT_EQ(1U, forwarded) << "the second message crossed the in-flight byte limit";
    EXPECT_EQ(0U, messageQueue.droppedMessages()) << "the byte window must queue, not drop";

    const auto thirdId = queue("topic3");
    EXPECT_NE(0U, thirdId);
    EXPECT_EQ(3U, messageQueue.size());
    EXPECT_EQ(1U, forwarded);

    messageQueue.receiveAck(firstId, Message::Type::PublishAck);
    EXPECT_EQ(2U, forwarded) << "an acknowledgement did not free the next waiting message";
    EXPECT_EQ(2U, messageQueue.size());

    messageQueue.receiveAck(secondId, Message::Type::PublishAck);
    EXPECT_EQ(3U, forwarded);
    EXPECT_EQ(1U, messageQueue.size());
    messageQueue.receiveAck(thirdId, Message::Type::PublishAck);
    EXPECT_EQ(0U, messageQueue.size());
}

// The byte limit is a window, not a minimum message size: a message larger than the limit is still
// allowed through an empty window, because otherwise it could never be sent and the queue would
// wait forever for room that no acknowledgement can free.
TEST(XMQ_InflightQueue, maxInflightBytesAllowsOneOversizedMessage)
{
    size_t forwarded = 0;
    MessageQueue messageQueue(10,
                              [&forwarded](const SMessageDispatch&)
                              {
                                  ++forwarded;
                              });
    messageQueue.setMaxInflightBytes(10);

    const auto topicManager = make_shared<TopicManager>();
    const auto payload = string("payload"); // 13 bytes with "topic1"

    const auto queue = [&](const char* topic)
    {
        SMessage message(new mqtt::PublishMessage(topicManager->getTopic(topic), string_view(payload)));
        return messageQueue.queueMessage(make_shared<MessageDispatch>(message, Qos::Qos1));
    };

    const auto firstId = queue("topic1");
    EXPECT_NE(0U, firstId);
    EXPECT_EQ(1U, forwarded) << "a single message larger than the byte limit was refused";
    EXPECT_EQ(0U, messageQueue.droppedMessages());

    const auto secondId = queue("topic2");
    EXPECT_NE(0U, secondId);
    EXPECT_EQ(1U, forwarded) << "a second oversized message entered the occupied window";

    messageQueue.receiveAck(firstId, Message::Type::PublishAck);
    EXPECT_EQ(2U, forwarded) << "the second oversized message was not sent after the window emptied";

    messageQueue.receiveAck(secondId, Message::Type::PublishAck);
    EXPECT_EQ(0U, messageQueue.size());
}

// One acknowledgement can free room for several waiting messages when the window is limited by
// bytes: the waiting queue is promoted until the next message no longer fits, not just one slot.
TEST(XMQ_InflightQueue, maxInflightBytesPromotesAsManyAsFitAfterAnAck)
{
    size_t forwarded = 0;
    MessageQueue messageQueue(10,
                              [&forwarded](const SMessageDispatch&)
                              {
                                  ++forwarded;
                              });
    messageQueue.setMaxInflightBytes(12);

    const auto topicManager = make_shared<TopicManager>();
    const auto topic = topicManager->getTopic("t"); // 1 byte

    const auto queue = [&](const string& payload)
    {
        SMessage message(new mqtt::PublishMessage(topic, string_view(payload)));
        return messageQueue.queueMessage(make_shared<MessageDispatch>(message, Qos::Qos1));
    };

    const auto firstId = queue("12345678"); // 9 bytes, in flight
    EXPECT_EQ(1U, forwarded);
    const auto secondId = queue("12"); // 3 bytes, in flight with the first at 12
    EXPECT_EQ(2U, forwarded);
    const auto thirdId = queue("12"); // waits: 15 bytes
    EXPECT_NE(0U, thirdId);
    const auto fourthId = queue("12"); // waits
    EXPECT_NE(0U, fourthId);
    EXPECT_EQ(2U, forwarded);

    messageQueue.receiveAck(firstId, Message::Type::PublishAck);
    EXPECT_EQ(4U, forwarded) << "the acknowledgement freed room for both waiting messages";
    EXPECT_EQ(3U, messageQueue.size());

    messageQueue.receiveAck(secondId, Message::Type::PublishAck);
    messageQueue.receiveAck(thirdId, Message::Type::PublishAck);
    messageQueue.receiveAck(fourthId, Message::Type::PublishAck);
    EXPECT_EQ(0U, messageQueue.size());
}

// A disconnect puts in-flight messages back into the waiting queue; the reconnect sends them
// through the same byte window, not all at once.
TEST(XMQ_InflightQueue, reconnectKeepsTheInflightByteWindow)
{
    vector<MessageId> forwarded;
    MessageQueue      messageQueue(10,
                                   [&forwarded](const SMessageDispatch& dispatch)
                                   {
                                       forwarded.push_back(dispatch->m_deliveryId);
                                   });
    messageQueue.setMaxInflightBytes(20);

    const auto topicManager = make_shared<TopicManager>();
    const auto payload = string("payload"); // 13 bytes with "topic1"
    const auto queue = [&]()
    {
        SMessage message(new mqtt::PublishMessage(topicManager->getTopic("topic1"), string_view(payload)));
        return messageQueue.queueMessage(make_shared<MessageDispatch>(message, Qos::Qos1));
    };

    queue();
    queue();
    queue();
    ASSERT_EQ(1U, forwarded.size());
    ASSERT_EQ(3U, messageQueue.size());

    messageQueue.rescheduleMessagesWaitingForAck();

    vector<MessageId> resumed;
    messageQueue.sendWaitingMessages(
        [&resumed](const SMessageDispatch& dispatch)
        {
            resumed.push_back(dispatch->m_deliveryId);
        });
    ASSERT_EQ(1U, resumed.size()) << "reconnect sent past the in-flight byte limit";
    EXPECT_EQ(3U, messageQueue.size());

    messageQueue.receiveAck(resumed.front(), Message::Type::PublishAck);
    EXPECT_EQ(2U, forwarded.size()) << "an acknowledgement after reconnect did not start the next message";
}
