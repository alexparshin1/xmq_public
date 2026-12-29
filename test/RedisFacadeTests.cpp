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

// The facade's own contracts: lanes, the script catalog and the key builders. These are the
// pieces every later storage backend review leans on, so they are asserted directly rather than
// only through a broker test.

#include "TestServers.h"
#include "storage/RedisKeys.h"
#include "storage/RedisScripts.h"
#include "storage/RedisStorage.h"
#include "test/StorageTests/TestStorage.h"

#include <gtest/gtest.h>
#include <sptk5/net/RedisCommand.h>

#include <algorithm>
#include <cctype>
#include <chrono>
#include <future>
#include <map>
#include <set>
#include <string>
#include <thread>
#include <vector>

using namespace std;
using namespace sptk;
using namespace xmq;

namespace {

size_t testRedisDatabase()
{
    string path = URL(TestServers::redisUri()).path();
    if (!path.empty() && path.front() == '/')
    {
        path.erase(0, 1);
    }
    // As in the connection itself: a numeric path selects that database; anything else leaves
    // the connection in database 0.
    if (path.empty() || path.size() > 5 ||
        !all_of(path.begin(), path.end(), [](const char c) { return isdigit(static_cast<unsigned char>(c)) != 0; }))
    {
        return 0;
    }
    return stoi(path);
}

size_t countRedisClients()
{
    const auto      redis = testRedisConnection(URL(TestServers::redisUri()));
    vector<Variant> results;
    redis->executeCommand(RedisCommand("CLIENT", "LIST"), results);
    if (results.empty())
    {
        return 0;
    }
    // CLIENT LIST is server-wide, and the build farm runs other systems' tests against other
    // databases of the same Redis server at the same time - so only the clients in this test's
    // own database are counted.
    const auto database = testRedisDatabase();
    const auto list = string(results.front().asString().c_str());
    size_t     clients = 0;
    size_t     position = 0;
    while (position < list.size())
    {
        auto end = list.find('\n', position);
        if (end == string::npos)
        {
            end = list.size();
        }
        const string_view line(list.data() + position, end - position);
        const auto       dbPosition = line.find(" db=");
        if (dbPosition != string_view::npos)
        {
            const auto start = dbPosition + 4;
            auto       stop = line.find(' ', start);
            if (stop == string_view::npos)
            {
                stop = line.size();
            }
            const auto digits = line.substr(start, stop - start);
            if (!digits.empty() &&
                all_of(digits.begin(), digits.end(), [](const char c) { return isdigit(static_cast<unsigned char>(c)) != 0; }) &&
                stoi(string(digits)) == static_cast<int>(database))
            {
                ++clients;
            }
        }
        position = end + 1;
    }
    return clients;
}

vector<RedisScript> allScripts()
{
    return {
        RedisScript::Join, RedisScript::Leave, RedisScript::Members, RedisScript::Snapshot,
        RedisScript::ClaimSession, RedisScript::ReleaseOwnership, RedisScript::ClaimOrphan,
        RedisScript::HandOver, RedisScript::Status, RedisScript::Acquire, RedisScript::Renew,
        RedisScript::Requeue, RedisScript::Distribute, RedisScript::TakeAdopted,
        RedisScript::AdmitAbsent, RedisScript::RemoveOffline, RedisScript::RetainedCommit,
        RedisScript::StorageIdentity, RedisScript::ReliableCommit, RedisScript::MoveSessionSet};
}

} // namespace

class XMQ_RedisFacadeTests : public ::testing::Test
{
protected:
    void SetUp() override
    {
        TestServers::flushRedis();
    }

    static RedisStorage makeStorage(const size_t poolSize = 2)
    {
        return RedisStorage(URL(TestServers::redisUri()), nullptr, poolSize, false);
    }
};

TEST_F(XMQ_RedisFacadeTests, sharedLaneRoundRobinsAcrossPoolConnections)
{
    const auto storage = makeStorage(2);
    const auto first = storage.sharedLane();
    const auto second = storage.sharedLane();
    ASSERT_TRUE(first);
    ASSERT_TRUE(second);
    EXPECT_NE(first, second) << "A two-connection pool must round-robin two sharedLane() calls";

    // Both lanes issue commands, on their own connection.
    const Buffer record("facade-session-record");
    storage.storeSessionRecord(first, "facade-client-1", record, false);
    storage.storeSessionRecord(second, "facade-client-2", record, false);
    const auto readBack = storage.waitSessionRecord(first, "facade-client-1", chrono::milliseconds(2000));
    ASSERT_TRUE(readBack.has_value());
    EXPECT_EQ(string(record.c_str(), record.bytes()), *readBack);
    const auto readBack2 = storage.waitSessionRecord(second, "facade-client-2", chrono::milliseconds(2000));
    ASSERT_TRUE(readBack2.has_value());
}

TEST_F(XMQ_RedisFacadeTests, dedicatedLaneOpensAndClosesAConnection)
{
    const auto storage = makeStorage(1);
    const auto before = countRedisClients();
    {
        const auto lane = storage.dedicatedLane();
        ASSERT_TRUE(storage.isConnected(lane));
        const auto opened = countRedisClients();
        EXPECT_EQ(before + 1, opened) << "dedicatedLane() must open a connection of its own";

        // The lane is usable, not merely connected.
        const Buffer record("dedicated-record");
        storage.storeSessionRecord(lane, "dedicated-client", record, false);
        const auto readBack = storage.waitSessionRecord(lane, "dedicated-client", chrono::milliseconds(2000));
        ASSERT_TRUE(readBack.has_value());
    }
    // The lane owned its connection: dropping it closes that connection.
    auto closed = false;
    for (auto attempt = 0; attempt < 50; ++attempt)
    {
        if (countRedisClients() == before)
        {
            closed = true;
            break;
        }
        this_thread::sleep_for(chrono::milliseconds(20));
    }
    EXPECT_TRUE(closed) << "Destroying a dedicated lane must close its connection";
}

TEST_F(XMQ_RedisFacadeTests, clearNodeStateUsesTheNamespaceWithoutAddingAnotherColon)
{
    const RedisStorage storage(URL(TestServers::redisUri()), nullptr, 1, false);
    const auto         raw = testRedisConnection(URL(TestServers::redisUri()));

    raw->setValue("ns:session_c1", Buffer("record"));
    raw->setHashValue("ns:session_c1_messages", "1", Buffer("message"));
    raw->addSetMembers("ns:node_node1_sessions", {"c1"});
    raw->setHashValue("ns:node_node1_retained", "topic", Buffer("retained"));
    raw->setValue("ns::session_c1", Buffer("wrong-prefix"));
    raw->setValue("session_c1", Buffer("global"));

    storage.clearNodeState("node1", "ns:");

    EXPECT_TRUE(raw->getValue("ns:session_c1").isNull());
    EXPECT_TRUE(raw->getHashValues("ns:session_c1_messages").empty());
    EXPECT_TRUE(raw->getSetMembers("ns:node_node1_sessions").empty());
    EXPECT_TRUE(raw->getHashValues("ns:node_node1_retained").empty());
    EXPECT_FALSE(raw->getValue("ns::session_c1").isNull()) << "the namespace already carries its colon";
    EXPECT_FALSE(raw->getValue("session_c1").isNull()) << "another namespace must be left alone";
}

TEST_F(XMQ_RedisFacadeTests, storageBackendRecordContractWorksOnRedis)
{
    RedisStorage    storage(URL(TestServers::redisUri()), nullptr, 2, false);
    StorageBackend& backend = storage;
    backend.initialize(false);
    backend.connect();
    EXPECT_TRUE(backend.persistent());
    const auto capabilities = backend.capabilities();
    EXPECT_TRUE(capabilities.durable);
    EXPECT_TRUE(capabilities.cluster);
    EXPECT_TRUE(capabilities.backendClock);

    const auto waitDone = [](const std::function<void(StorageBackend::Completion)>& action)
    {
        auto completed = make_shared<promise<void>>();
        auto future = completed->get_future();
        action([completed]
               {
                   completed->set_value();
               });
        ASSERT_EQ(future_status::ready, future.wait_for(chrono::seconds(5))) << "completion timed out";
    };

    const auto sessionKey = storage::key(RecordKind::Session, {"backend-client"});
    waitDone([&](const StorageBackend::Completion& done)
    {
        backend.put(sessionKey, Buffer("session-record"), done);
    });

    {
        auto read = make_shared<promise<optional<RecordData>>>();
        auto future = read->get_future();
        backend.get(sessionKey,
                    [read](const optional<RecordData>& record)
                    {
                        read->set_value(record);
                    });
        ASSERT_EQ(future_status::ready, future.wait_for(chrono::seconds(5)));
        const auto record = future.get();
        ASSERT_TRUE(record.has_value());
        EXPECT_EQ("session-record", string(record->c_str(), record->bytes()));
    }

    const auto message1 = storage::key(RecordKind::SessionMessage, {"backend-client", "1"});
    const auto message2 = storage::key(RecordKind::SessionMessage, {"backend-client", "2"});
    const vector<BatchItem> batch {{message1, Buffer("one")}, {message2, Buffer("two")}};
    waitDone([&](const StorageBackend::Completion& done)
    {
        backend.writeBatch(batch, done);
    });

    map<string, string> messages;
    backend.forEach(storage::keyPrefix(RecordKind::SessionMessage, {"backend-client"}),
                    [&](const RecordKey& key, const RecordData& data)
                    {
                        const auto parsed = storage::parseKey(key);
                        ASSERT_EQ(2U, parsed.parts.size());
                        messages[parsed.parts[1]] = string(data.c_str(), data.bytes());
                    });
    EXPECT_EQ((map<string, string> {{"1", "one"}, {"2", "two"}}), messages);

    const vector<RecordKey> messageKeys {message1, message2};
    waitDone([&](const StorageBackend::Completion& done)
    {
        backend.eraseBatch(messageKeys, done);
    });
    backend.forEach(storage::keyPrefix(RecordKind::SessionMessage, {"backend-client"}),
                    [](const RecordKey&, const RecordData&)
                    {
                        FAIL() << "the erased message survived";
                    });

    const auto memberKey = storage::key(RecordKind::NodeSession, {"backend-node", "backend-client"});
    waitDone([&](const StorageBackend::Completion& done)
    {
        backend.put(memberKey, Buffer(), done);
    });
    vector<string> members;
    backend.forEach(storage::keyPrefix(RecordKind::NodeSession, {"backend-node"}),
                    [&](const RecordKey& key, const RecordData&)
                    {
                        members.push_back(storage::parseKey(key).parts[1]);
                    });
    EXPECT_EQ((vector<string> {"backend-client"}), members);
    waitDone([&](const StorageBackend::Completion& done)
    {
        backend.erase(memberKey, done);
    });

    const auto retainedKey = storage::key(RecordKind::Retained, {"backend-node", "topic/retained"});
    waitDone([&](const StorageBackend::Completion& done)
    {
        backend.put(retainedKey, Buffer("retained-record"), done);
    });
    map<string, string> retained;
    backend.forEach(storage::keyPrefix(RecordKind::Retained, {"backend-node"}),
                    [&](const RecordKey& key, const RecordData& data)
                    {
                        retained[storage::parseKey(key).parts[1]] = string(data.c_str(), data.bytes());
                    });
    EXPECT_EQ("retained-record", retained["topic/retained"]);
}

TEST_F(XMQ_RedisFacadeTests, everyScriptHasBodyAndMatchingKeyCount)
{
    const auto scripts = allScripts();
    EXPECT_EQ(20U, scripts.size());
    set<string> bodies;
    for (const auto script: scripts)
    {
        const auto definition = redisScript(script);
        ASSERT_FALSE(definition.body.empty()) << "Script " << static_cast<int>(script) << " has no body";
        EXPECT_TRUE(bodies.insert(string(definition.body)).second)
            << "Script " << static_cast<int>(script) << " duplicates another script's body";
        EXPECT_NE(0, definition.keyCount) << "Script " << static_cast<int>(script) << " has no key count";

        if (definition.keyCount < 0)
        {
            continue;
        }
        int maxKeyIndex = 0;
        const string body(definition.body);
        for (size_t pos = body.find("KEYS["); pos != string::npos; pos = body.find("KEYS[", pos + 1))
        {
            size_t end = pos + 5;
            int    index = 0;
            while (end < body.size() && body[end] >= '0' && body[end] <= '9')
            {
                index = index * 10 + (body[end] - '0');
                ++end;
            }
            if (index > 0)
            {
                maxKeyIndex = max(maxKeyIndex, index);
            }
        }
        EXPECT_EQ(definition.keyCount, maxKeyIndex)
            << "Script " << static_cast<int>(script) << " declares " << definition.keyCount
            << " keys but references KEYS[" << maxKeyIndex << "]";
    }
}

TEST_F(XMQ_RedisFacadeTests, keyBuildersMatchTheStoredNames)
{
    EXPECT_EQ("ns:session_c1", redis::session("ns:", "c1"));
    EXPECT_EQ("ns:session_c1_messages", redis::sessionMessages("ns:", "c1"));
    EXPECT_EQ("ns:session_c1_qos2", redis::sessionQos2("ns:", "c1"));
    EXPECT_EQ("ns:session_c1_owner", redis::sessionOwner("ns:", "c1"));
    EXPECT_EQ("ns:node_n1_sessions", redis::nodeSessions("ns:", "n1"));
    EXPECT_EQ("ns:node_n1_retained", redis::nodeRetained("ns:", "n1"));
    EXPECT_EQ("node_n1", redis::nodeRecord("n1"));

    EXPECT_EQ("cluster:members", redis::clusterMembers());
    EXPECT_EQ("cluster:admission", redis::clusterAdmission());
    EXPECT_EQ("cluster:names", redis::clusterNames());
    EXPECT_EQ("cluster:node:n1", redis::clusterNode("n1"));
    EXPECT_EQ("cluster:alive:n1", redis::clusterAlive("n1"));
    EXPECT_EQ("cluster:coordinator", redis::clusterCoordinator());
    EXPECT_EQ("cluster:adopt:n1", redis::clusterAdopt("n1"));
    EXPECT_EQ("cluster:recovery", redis::clusterRecovery());
    EXPECT_EQ("cluster:revoked", redis::clusterRevoked());
    EXPECT_EQ("cluster:term", redis::clusterTerm());
    EXPECT_EQ("cluster:retained_rev:7", redis::retainedRevision("7"));
    EXPECT_EQ("cluster:retained:7", redis::retained("7"));
    EXPECT_EQ("storage:id", redis::storageId());
    EXPECT_EQ("cluster:id", redis::clusterId());
}
