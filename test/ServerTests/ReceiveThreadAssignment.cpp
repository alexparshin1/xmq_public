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

#include "base/ThreadCount.h"
#include "server/ClientSession/ClientSessionReceiveThread.h"
#include "test/ServerTests_Suite.h"

#include <gtest/gtest.h>
#include <thread>

#include <algorithm>
#include <set>

using namespace std;
using namespace xmq;

namespace {

class XMQ_ReceiveThreadAssignmentTests
    : public ServerTests_Suite
{
};

} // namespace

TEST_F(XMQ_ReceiveThreadAssignmentTests, AutomaticReceiveThreadsFollowLogicalCores)
{
    const auto cores = thread::hardware_concurrency();
    const auto expectedCount = clamp<size_t>(max<size_t>(cores == 0 ? 1 : cores, 8), 1, 256);
    EXPECT_EQ(expectedCount, automaticReceiveThreadCount());
    EXPECT_EQ(max<size_t>(1, expectedCount / 2), unencryptedReceiveThreadCount(expectedCount));
    EXPECT_EQ(4U, unencryptedReceiveThreadCount(8));
    EXPECT_EQ(1U, unencryptedReceiveThreadCount(1));
}

TEST_F(XMQ_ReceiveThreadAssignmentTests, PlainConnectionsUseHalfTheReceiveWorkers)
{
    const auto broker = server();
    ASSERT_TRUE(broker);
    const auto configured = resolveReceiveThreadCount(
        broker->getSettings()->m_server_limits.m_receive_threads.asString());
    ASSERT_EQ(8U, configured) << "the test configuration sets receive_threads to 8";

    // Every receive worker is reachable from encrypted connections.
    set<const void*> allWorkers;
    for (size_t index = 0; index < configured * 2; ++index)
    {
        const auto receiveThread = broker->getClientSessionThreads(true).m_receiveThread;
        ASSERT_TRUE(receiveThread);
        allWorkers.insert(receiveThread.get());
    }
    EXPECT_EQ(configured, allWorkers.size());

    // Unencrypted connections stay within the first half of them.
    set<const void*> plainWorkers;
    for (size_t index = 0; index < configured * 2; ++index)
    {
        const auto receiveThread = broker->getClientSessionThreads(false).m_receiveThread;
        ASSERT_TRUE(receiveThread);
        EXPECT_NE(0U, allWorkers.count(receiveThread.get()));
        plainWorkers.insert(receiveThread.get());
    }
    EXPECT_EQ(unencryptedReceiveThreadCount(configured), plainWorkers.size());
}
