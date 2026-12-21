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

// Lane lifecycle: a lane that saw an error is discarded rather than reused against a possibly
// half-read socket, and WAITAOF answers promptly when Redis has AOF disabled.

#include "TestServers.h"
#include "storage/RedisKeys.h"
#include "storage/RedisStorage.h"

#include <gtest/gtest.h>

#include <chrono>
#include <string>

using namespace std;
using namespace sptk;
using namespace xmq;

class XMQ_RedisLaneLifecycleTests : public ::testing::Test
{
protected:
    void SetUp() override
    {
        TestServers::flushRedis();
    }
};

TEST_F(XMQ_RedisLaneLifecycleTests, discardedLaneIsClosedAndFreshLaneWorks)
{
    const RedisStorage storage(URL(TestServers::redisUri()), nullptr, 1, false);
    const auto         lane = storage.dedicatedLane();
    ASSERT_TRUE(storage.isConnected(lane));

    // A bad script call is answered with a Redis error and throws. EVAL with no keys leaves
    // KEYS[1] unset in the script, which Redis refuses.
    EXPECT_THROW(
        {
            (void) storage.evalScript(lane, RedisScript::StorageIdentity, {}, {});
        },
        sptk::Exception);

    storage.discard(lane);
    EXPECT_FALSE(storage.isConnected(lane)) << "discard() must close the lane's connection";
    // Reusing the discarded lane is an error, not a second command on a poisoned stream.
    EXPECT_THROW(
        {
            (void) storage.configGet(lane, "appendonly");
        },
        sptk::Exception);

    const auto fresh = storage.dedicatedLane();
    ASSERT_TRUE(storage.isConnected(fresh));
    EXPECT_NO_THROW(storage.loadScript(fresh, RedisScript::StorageIdentity));
    const auto identity = storage.evalScriptSha(fresh, RedisScript::StorageIdentity,
                                                {redis::storageId()}, {"00000000-0000-0000-0000-000000000001"});
    EXPECT_FALSE(identity.isNull());
}

TEST_F(XMQ_RedisLaneLifecycleTests, waitAofReturnsPromptlyWhenAofIsDisabled)
{
    const RedisStorage storage(URL(TestServers::redisUri()), nullptr, 1, false);
    const auto         lane = storage.dedicatedLane(chrono::milliseconds(2000));
    ASSERT_TRUE(storage.isConnected(lane));

    const auto appendOnly = storage.configGet(lane, "appendonly");
    ASSERT_EQ("no", appendOnly) << "This test exercises the AOF-disabled WAITAOF answer";

    const auto started = chrono::steady_clock::now();
    // Redis refuses WAITAOF when appendonly is off; the refusal is the answer, not a block.
    EXPECT_THROW(storage.waitAof(lane, 1, 0, chrono::milliseconds(100)), sptk::Exception);
    const auto elapsed = chrono::steady_clock::now() - started;
    EXPECT_LT(elapsed, chrono::seconds(2)) << "WAITAOF must not hang when AOF is disabled";
}
