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

// The MessageDelivery invariant in isolation: an HDEL queued on the same lane as the HSET it
// removes must run after it, leaving nothing behind.

#include "TestServers.h"
#include "storage/RedisKeys.h"
#include "storage/RedisStorage.h"

#include <gtest/gtest.h>

#include <chrono>
#include <condition_variable>
#include <mutex>
#include <string>
#include <vector>

using namespace std;
using namespace sptk;
using namespace xmq;

class XMQ_RedisFacadeOrderingTests : public ::testing::Test
{
protected:
    void SetUp() override
    {
        TestServers::flushRedis();
    }
};

TEST_F(XMQ_RedisFacadeOrderingTests, removeDeliveryQueuedAfterStoreRunsAfterItOnTheSameLane)
{
    const RedisStorage storage(URL(TestServers::redisUri()), nullptr, 2, false);
    const auto         lane = storage.dedicatedLane();
    ASSERT_TRUE(storage.isConnected(lane));

    const string clientId = "ordering-client";
    const string key = redis::sessionMessages({}, clientId);
    const string field = "1";

    mutex                mutex;
    condition_variable   cvar;
    vector<string>       callbacks;
    int                  completed = 0;

    const auto record = [&](const string& what)
    {
        const unique_lock lock(mutex);
        callbacks.push_back(what);
        ++completed;
        cvar.notify_all();
    };

    storage.storeDeliveryAsync(lane, key, field, Buffer("delivery-record"),
                               [&](const bool ok)
                               {
                                   EXPECT_TRUE(ok);
                                   record("store");
                               });
    storage.removeDeliveryAsync(lane, key, field,
                                [&](const size_t removed)
                                {
                                    EXPECT_EQ(1U, removed);
                                    record("remove");
                                });

    {
        unique_lock lock(mutex);
        ASSERT_TRUE(cvar.wait_for(lock, chrono::seconds(5), [&] { return completed == 2; }))
            << "Both delivery callbacks must run";
    }

    ASSERT_EQ(2U, callbacks.size());
    EXPECT_EQ("store", callbacks[0]);
    EXPECT_EQ("remove", callbacks[1]);

    // The later read finds nothing: HDEL could not overtake its HSET.
    const auto messages = storage.loadSessionMessages(lane, clientId);
    EXPECT_TRUE(messages.empty());
}
