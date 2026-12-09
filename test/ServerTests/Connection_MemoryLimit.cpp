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
#include "test/ServerTests/ServerTests.h"
#include "test/SubscribeAndWait.h"
#include "test/TestMqttClient.h"

#include <gtest/gtest.h>
#include <sptk5/cutils>

using namespace std;
using namespace sptk;
using namespace xmq;

namespace {

// memory_limit is one setting the whole broker shares, and the server here is the one every other
// test in the suite uses. A limit left at a small value would drop the traffic of the next test, so
// the guard restores it when the test ends, however it ends.
struct MemoryLimitGuard
{
    explicit MemoryLimitGuard(const shared_ptr<Settings>& settings)
        : m_settings(settings)
    {
        m_memoryLimit = settings->m_server_limits.m_memory_limit;
    }

    ~MemoryLimitGuard()
    {
        m_settings->m_server_limits.m_memory_limit = m_memoryLimit;
    }

private:
    shared_ptr<Settings> m_settings;
    WSInteger            m_memoryLimit;
};

class XMQ_ConnectionMemoryLimitTests
    : public ServerTests_Suite
{
public:
    /// waitForCounter lives with the $SYS suites; the memory limit tests are connection tests and
    /// do not inherit from them, so the same five-millisecond poll is written here.
    static uint64_t waitForCounter(SystemStatistics::SysTopicKind topicKind, uint64_t expected,
                                   const chrono::milliseconds timeout = 5s)
    {
        const auto* statistics = server()->systemStatistics();
        const auto  deadline = chrono::steady_clock::now() + timeout;

        auto value = statistics->getValue(topicKind);
        while (value != expected && chrono::steady_clock::now() < deadline)
        {
            this_thread::sleep_for(5ms);
            value = statistics->getValue(topicKind);
        }
        return value;
    }
};

} // namespace

// The ceiling is broker-wide, so it is the sum of every session queue that matters: a publisher
// feeding a subscriber that never reads has to find the drop once the queue behind it has taken
// memory_limit bytes, and what is counted is the same payload plus topic bytes MessageQueue
// itself uses. The arithmetic of the counter is asserted on the queue directly, in
// XMQ_BrokerMemoryTests; what this case proves is that the setting reaches the check site and the
// drop is counted by the existing $SYS metric.
TEST_F(XMQ_ConnectionMemoryLimitTests, Connection_MemoryLimitDropsQueuedMessages)
{
    using enum SystemStatistics::SysTopicKind;

    const auto [publisherClientId, subscriberClientId, topicName] = XMQ_ServerTests::makeTestNames();

    // Well above what the per-session queue limits will hold, so the per-session canAccept check
    // stays out of the way and every drop comes from the broker-wide ceiling.
    const auto settings = server()->getSettings();
    const auto limitGuard = make_shared<MemoryLimitGuard>(settings);

    constexpr int64_t memoryLimit = 1000;
    settings->m_server_limits.m_memory_limit = memoryLimit;
    settings->m_queue_limits.m_max_size = 1000;
    settings->m_queue_limits.m_max_bytes = 0;

    const auto* statistics = server()->systemStatistics();
    const auto  initial = statistics->getValue(BrokerMessagesPublishDropped);

    // A subscriber that subscribes and then leaves: its session keeps what arrives, which is what
    // makes the broker's total grow.
    auto subscriber = make_shared<TestMqttClient>(logEngine(), subscriberClientId, false, false, ProtocolVersion::MqttV31);
    ASSERT_TRUE(subscriber->isConnected());
    ASSERT_TRUE(test::subscribeAndWait(subscriber, Destination(client::MqttClient::getTopic(topicName), SubscriptionOptions(Qos::Qos1))));
    const auto connectedBeforeDisconnect = statistics->getValue(BrokerClientsConnected);
    subscriber->disconnect();
    // The session is only gone once the broker has processed the DISCONNECT; a message published
    // in the window would go down the still-open socket and drain the queue.
    ASSERT_EQ(connectedBeforeDisconnect - 1, waitForCounter(BrokerClientsConnected, connectedBeforeDisconnect - 1));

    auto publisher = make_shared<TestMqttClient>(logEngine(), publisherClientId, true, false, ProtocolVersion::MqttV31);
    ASSERT_TRUE(publisher->isConnected());

    const auto acknowledged = make_shared<Semaphore>();
    publisher->onAck([acknowledged](const SMessage& message)
                     {
                         if (message->is(Message::Type::PublishAck))
                         {
                             acknowledged->post();
                         }
                     });

    // Each message is about 10 bytes of payload plus the topic name. The topic is longer than the
    // limit itself, so the first delivery past the first one already crosses the ceiling; what the
    // test needs is that it happens inside the published count, not exactly where.
    constexpr size_t publishedCount = 100;
    for (size_t i = 0; i < publishedCount; ++i)
    {
        publisher->publish(topicName, "memory-limit", Qos::Qos1);
        ASSERT_TRUE(acknowledged->wait_for(2s)) << "no PUBACK for message " << i;
    }

    // The drop is counted by the existing metric, not a new one: the counter has to have moved
    // above where it started and below what was published.
    const auto dropped = waitForCounter(BrokerMessagesPublishDropped, initial + 1);
    EXPECT_GT(dropped, initial) << "the broker held " << publishedCount << " messages past a " << memoryLimit
                                << "-byte ceiling and counted none";
    EXPECT_GE(initial + publishedCount, dropped) << "more drops counted than messages published";

    // What the broker holds for this session is at or under the ceiling. The guard restores the
    // setting on scope exit; the sessions still hold their bytes until they are drained.
    EXPECT_LE(server()->getBrokerMemory()->bytes(), static_cast<uint64_t>(memoryLimit))
        << "the broker-wide ceiling was exceeded by the session queues";
}