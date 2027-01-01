/*
 * This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at https://mozilla.org/MPL/2.0/.
 */
#include "server/Cluster/Coordinator.h"
#include "server/Cluster/NodeIdentity.h"
#include "storage/RedisStorage.h"
#include <gtest/gtest.h>

#ifndef _WIN32
#include <arpa/inet.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>
#include <algorithm>
#include <atomic>
#include <chrono>
#include <functional>
#include <map>
#include <mutex>
#include <set>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

using namespace std;
using namespace chrono_literals;
using namespace xmq::cluster;

namespace {
template <typename Condition>
bool CoordinatorWaitFor(Condition&& condition, chrono::milliseconds timeout = 2s)
{
    const auto deadline = chrono::steady_clock::now() + timeout;
    while (chrono::steady_clock::now() < deadline)
    {
        if (condition()) return true;
        this_thread::sleep_for(5ms);
    }
    return condition();
}

// A small RESP peer: no external Redis, cluster membership or network changes.
// The second status reply fails once; recovery must open another TCP connection.
class InterruptedRedis
{
public:
    explicit InterruptedRedis(bool partial) : m_partial(partial)
    {
        m_listener = ::socket(AF_INET, SOCK_STREAM, 0);
        if (m_listener < 0) throw runtime_error("socket failed");
        sockaddr_in address {};
        address.sin_family = AF_INET;
        address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        if (::bind(m_listener, reinterpret_cast<sockaddr*>(&address), sizeof(address)) != 0 ||
            ::listen(m_listener, 4) != 0)
        {
            ::close(m_listener);
            throw runtime_error("bind/listen failed");
        }
        socklen_t size = sizeof(address);
        if (::getsockname(m_listener, reinterpret_cast<sockaddr*>(&address), &size) != 0)
        {
            ::close(m_listener);
            throw runtime_error("getsockname failed");
        }
        port = ntohs(address.sin_port);
        m_worker = thread([this] { serve(); });
    }

    ~InterruptedRedis()
    {
        m_stop = true;
        m_worker.join(); // reads and accept polling are bounded by 50ms
        ::close(m_listener);
    }

    uint16_t port {};
    atomic<int> connections {0};
    atomic<int> statuses {0};

private:
    int m_listener {-1};
    bool m_partial;
    atomic<bool> m_stop {false};
    thread m_worker;

    bool readByte(int fd, char& byte)
    {
        while (!m_stop)
        {
            pollfd descriptor {fd, POLLIN, 0};
            if (::poll(&descriptor, 1, 50) > 0) return ::recv(fd, &byte, 1, 0) == 1;
        }
        return false;
    }

    bool line(int fd, string& text)
    {
        text.clear();
        char byte;
        while (readByte(fd, byte))
        {
            if (byte == '\n')
            {
                if (!text.empty() && text.back() == '\r') text.pop_back();
                return true;
            }
            text += byte;
        }
        return false;
    }

    vector<string> command(int fd)
    {
        string header;
        if (!line(fd, header) || header.empty() || header[0] != '*') return {};
        vector<string> arguments;
        const auto count = stoi(header.substr(1));
        for (int i = 0; i < count; ++i)
        {
            if (!line(fd, header) || header.empty() || header[0] != '$') return {};
            string value(stoul(header.substr(1)), '\0');
            for (auto& byte : value) if (!readByte(fd, byte)) return {};
            char byte;
            if (!readByte(fd, byte) || byte != '\r' || !readByte(fd, byte) || byte != '\n') return {};
            arguments.push_back(std::move(value));
        }
        return arguments;
    }

    bool sendReply(int fd, string_view reply)
    {
        while (!reply.empty())
        {
            const auto sent = ::send(fd, reply.data(), reply.size(), MSG_NOSIGNAL);
            if (sent <= 0) return false;
            reply.remove_prefix(static_cast<size_t>(sent));
        }
        return true;
    }

    void serve()
    {
        while (!m_stop)
        {
            pollfd descriptor {m_listener, POLLIN, 0};
            if (::poll(&descriptor, 1, 50) <= 0) continue;
            const auto fd = ::accept(m_listener, nullptr, nullptr);
            if (fd < 0) continue;
            ++connections;
            bool interrupted = false;
            while (!m_stop)
            {
                const auto request = command(fd);
                if (request.empty()) break;
                if (interrupted) continue; // incomplete reply must cause client-side timeout
                string reply = ":1\r\n";
                if (request[0] == "HELLO") reply = "%0\r\n";
                else if (request[0] == "SELECT") reply = "+OK\r\n";
                else if (request.size() > 4 && request[0] == "EVAL" &&
                         (request[3] == "storage:id" || request[3] == "cluster:id"))
                {
                    // storageIdentity() creates the value on first use and returns the ARGV[1]
                    // that this peer was given. Replying with the integer default would make the
                    // coordinator reject the identity before it ever reaches the lease logic
                    // this test is about.
                    const auto& identity = request[4];
                    reply = "$" + to_string(identity.size()) + "\r\n" + identity + "\r\n";
                }
                else if (request.size() > 1 && request[1].find("local rank =") != string::npos)
                {
                    if (++statuses == 2)
                    {
                        reply = m_partial ? "*5\r\n$0\r\n\r\n:0\r\n" : ":0\r\n";
                        interrupted = m_partial;
                    }
                    else reply = "*5\r\n$0\r\n\r\n:0\r\n:-1\r\n$0\r\n\r\n:1\r\n";
                }
                if (!sendReply(fd, reply)) break;
            }
            ::close(fd);
        }
    }
};

// A RESP peer that serves any number of connections and records, per session key, which
// connection carried the command for it. With a hold key set, the ClaimSession reply for that key
// is held until another connection sends a command, or until one second passes - enough to tell
// whether a claim for another client really runs on another lane instead of waiting behind it.
class ShardedRedisPeer
{
public:
    explicit ShardedRedisPeer(string holdKey = {}) : m_holdKey(std::move(holdKey))
    {
        m_listener = ::socket(AF_INET, SOCK_STREAM, 0);
        if (m_listener < 0) throw runtime_error("socket failed");
        sockaddr_in address {};
        address.sin_family = AF_INET;
        address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        if (::bind(m_listener, reinterpret_cast<sockaddr*>(&address), sizeof(address)) != 0 ||
            ::listen(m_listener, 16) != 0)
        {
            ::close(m_listener);
            throw runtime_error("bind/listen failed");
        }
        socklen_t size = sizeof(address);
        if (::getsockname(m_listener, reinterpret_cast<sockaddr*>(&address), &size) != 0)
        {
            ::close(m_listener);
            throw runtime_error("getsockname failed");
        }
        port = ntohs(address.sin_port);
        m_worker = thread([this] { serve(); });
    }

    ~ShardedRedisPeer()
    {
        m_stop = true;
        m_worker.join();
        ::close(m_listener);
    }

    uint16_t    port {};
    atomic<int> connections {0}; ///< Connections accepted so far; also the id of the last one.
    atomic<bool> held {false};
    atomic<bool> parallel {false};

    set<int> connectionsFor(const string& key) const
    {
        const scoped_lock lock(m_recordsMutex);
        const auto       found = m_keyConnections.find(key);
        return found == m_keyConnections.end() ? set<int> {} : found->second;
    }

private:
    struct Client
    {
        int    id {};
        int    fd {};
        string buffer;
    };

    int         m_listener {-1};
    string      m_holdKey;
    atomic<bool> m_stop {false};
    thread      m_worker;
    mutable mutex m_recordsMutex;
    map<string, set<int>> m_keyConnections;

    // Owned by the serve thread.
    bool                          m_heldPending {false};
    int                           m_heldFd {-1};
    int                           m_heldId {-1};
    chrono::steady_clock::time_point m_heldAt {};

    static bool readLine(const string& buffer, size_t& pos, string& line)
    {
        const auto end = buffer.find("\r\n", pos);
        if (end == string::npos) return false;
        line = buffer.substr(pos, end - pos);
        pos = end + 2;
        return true;
    }

    static bool parseCommand(string& buffer, vector<string>& args)
    {
        args.clear();
        size_t pos = 0;
        string line;
        if (!readLine(buffer, pos, line)) return false;
        if (line.size() < 2 || line[0] != '*') return false;
        const auto count = stoi(line.substr(1));
        for (int i = 0; i < count; ++i)
        {
            if (!readLine(buffer, pos, line)) return false;
            if (line.size() < 2 || line[0] != '$') return false;
            const auto length = stoul(line.substr(1));
            if (buffer.size() < pos + length + 2) return false;
            args.emplace_back(buffer.data() + pos, length);
            pos += length + 2;
        }
        buffer.erase(0, pos);
        return true;
    }

    static bool sendAll(const int fd, const string_view text)
    {
        auto left = text;
        while (!left.empty())
        {
            const auto sent = ::send(fd, left.data(), left.size(), MSG_NOSIGNAL);
            if (sent <= 0) return false;
            left.remove_prefix(static_cast<size_t>(sent));
        }
        return true;
    }

    void record(const int id, const string& key)
    {
        if (key.empty()) return;
        const scoped_lock lock(m_recordsMutex);
        m_keyConnections[key].insert(id);
    }

    void finishHeld()
    {
        if (!m_heldPending) return;
        sendAll(m_heldFd, "$0\r\n\r\n");
        m_heldPending = false;
        m_heldId = -1;
        held = false;
    }

    void handle(const Client& client, const vector<string>& args)
    {
        if (args.empty()) return;
        const auto& command = args[0];
        if (command == "HELLO")
        {
            sendAll(client.fd, "%0\r\n");
            return;
        }
        if (command == "SELECT")
        {
            sendAll(client.fd, "+OK\r\n");
            return;
        }
        if (command == "GET")
        {
            if (args.size() > 1) record(client.id, args[1]);
            sendAll(client.fd, "$0\r\n\r\n");
            return;
        }
        if (command == "EVAL")
        {
            const string key = args.size() > 3 ? args[3] : string {};
            record(client.id, key);
            const bool claim = args.size() > 1 && args[1].find("return owner") != string::npos;
            if (claim && key == m_holdKey && !m_heldPending)
            {
                m_heldPending = true;
                m_heldFd = client.fd;
                m_heldId = client.id;
                m_heldAt = chrono::steady_clock::now();
                held = true;
                return;
            }
            if (m_heldPending && client.id != m_heldId)
            {
                parallel = true;
                finishHeld();
            }
            sendAll(client.fd, claim ? "$0\r\n\r\n" : ":1\r\n");
            return;
        }
        sendAll(client.fd, ":1\r\n");
    }

    void serve()
    {
        vector<Client> clients;
        vector<pollfd> descriptors;
        while (!m_stop)
        {
            descriptors.clear();
            descriptors.push_back({m_listener, POLLIN, 0});
            for (const auto& client: clients)
            {
                descriptors.push_back({client.fd, POLLIN, 0});
            }
            if (::poll(descriptors.data(), descriptors.size(), 20) > 0)
            {
                if (descriptors[0].revents & POLLIN)
                {
                    const auto fd = ::accept(m_listener, nullptr, nullptr);
                    if (fd >= 0)
                    {
                        const auto id = connections.fetch_add(1) + 1;
                        clients.push_back({id, fd, {}});
                    }
                }
                vector<pair<int, short>> ready;
                // descriptors was built before the poll, so a client accepted above (and
                // added to clients) has no entry in it yet. Walk the descriptors, not clients.
                const auto watched = descriptors.size() - 1;
                for (size_t i = 0; i < watched; ++i)
                {
                    if (descriptors[i + 1].revents)
                    {
                        ready.emplace_back(clients[i].fd, descriptors[i + 1].revents);
                    }
                }
                for (const auto& event: ready)
                {
                    const auto fd = event.first;
                    const auto found = find_if(clients.begin(), clients.end(),
                                               [fd](const Client& client) { return client.fd == fd; });
                    if (found == clients.end())
                    {
                        continue;
                    }
                    auto& client = *found;
                    char chunk[4096];
                    const auto received = ::recv(client.fd, chunk, sizeof chunk, 0);
                    if (received <= 0)
                    {
                        ::close(client.fd);
                        clients.erase(found);
                        continue;
                    }
                    client.buffer.append(chunk, static_cast<size_t>(received));
                    vector<string> args;
                    while (parseCommand(client.buffer, args))
                    {
                        handle(client, args);
                    }
                }
            }
            if (m_heldPending && chrono::steady_clock::now() - m_heldAt > 1s)
            {
                finishHeld();
            }
        }
        for (const auto& client: clients)
        {
            ::close(client.fd);
        }
    }
};

class CoordinatorRedisRecoveryTests : public testing::TestWithParam<bool> {};
}

TEST_P(CoordinatorRedisRecoveryTests, DiscardsBrokenStreamAndKeepsRenewingLease)
{
    InterruptedRedis redis(GetParam());
    atomic<int> failures {0};
    const auto storage = make_shared<xmq::RedisStorage>(sptk::URL("redis://127.0.0.1:" + to_string(redis.port) + "/8"), nullptr, 1, false);
    Coordinator coordinator(NodeIdentity::generate(), "recovery-test", "localhost:13801", "1.2.5",
                            storage, 1s, {},
                            [&](const string& error) { if (!error.empty()) ++failures; });
    coordinator.start();
    ASSERT_TRUE(coordinator.isOnline());
    const auto deadline = chrono::steady_clock::now() + 8s;
    while ((redis.connections < 2 || !coordinator.isOnline() || failures == 0) && chrono::steady_clock::now() < deadline)
        this_thread::sleep_for(20ms);
    ASSERT_GE(redis.connections.load(), 2) << "The interrupted stream was reused";
    ASSERT_GT(failures.load(), 0) << "The original failure was not reported";
    ASSERT_TRUE(coordinator.isOnline());
    const auto statuses = redis.statuses.load();
    const auto observeUntil = chrono::steady_clock::now() + 2200ms;
    while (chrono::steady_clock::now() < observeUntil)
    {
        ASSERT_TRUE(coordinator.isOnline()) << "Lease expired again after reconnect";
        this_thread::sleep_for(50ms);
    }
    EXPECT_GT(redis.statuses.load(), statuses + 5);
    EXPECT_EQ(2, redis.connections.load());
    coordinator.leave();
}

INSTANTIATE_TEST_SUITE_P(PartialOrMalformedReply, CoordinatorRedisRecoveryTests, testing::Values(true, false));

TEST(CoordinatorShardingTests, OwnershipCallsUseShardedLanesAndStayOrderedPerClient)
{
    ShardedRedisPeer peer;
    const auto storage = make_shared<xmq::RedisStorage>(sptk::URL("redis://127.0.0.1:" + to_string(peer.port) + "/8"), nullptr, 1, false);
    Coordinator coordinator(NodeIdentity::generate(), "shard-test", "localhost:13801", "1.2.5", storage, 1s, {});
    ASSERT_TRUE(CoordinatorWaitFor([&] { return peer.connections.load() >= 1; }));

    vector<string> ids;
    for (int i = 0; i < 16; ++i)
    {
        ids.push_back("shard-client-" + to_string(i));
    }
    for (const auto& id: ids)
    {
        EXPECT_EQ("", coordinator.claimSession(id));
    }

    set<int> lanes;
    for (const auto& id: ids)
    {
        const auto connections = peer.connectionsFor("session_" + id + "_owner");
        EXPECT_EQ(1u, connections.size()) << id;
        lanes.insert(connections.begin(), connections.end());
    }
    EXPECT_GE(lanes.size(), 2u) << "ownership calls stayed on one connection";
    EXPECT_LE(lanes.size(), 4u) << "more ownership lanes were opened than the four shards";
    EXPECT_EQ(1 + lanes.size(), static_cast<size_t>(peer.connections.load())) << "an ownership call opened extra connections";

    const auto& id = ids.front();
    const auto  key = "session_" + id + "_owner";
    const auto  before = peer.connectionsFor(key);
    coordinator.releaseSessionOwnership(id);
    coordinator.handOverSession(id, "another-node");
    EXPECT_TRUE(coordinator.claimOrphanSession(id));
    EXPECT_EQ("", coordinator.sessionOwner(id));
    EXPECT_EQ(before, peer.connectionsFor(key)) << "operations for one client used different lanes";
    EXPECT_EQ(1 + lanes.size(), static_cast<size_t>(peer.connections.load()));
}

TEST(CoordinatorShardingTests, OwnershipShardsDoNotWaitForOneAnother)
{
    const auto shard = [](const string& clientId)
    {
        return hash<string_view>{}(clientId) % 4;
    };
    string first = "parallel-client-a";
    string second = "parallel-client-b";
    while (shard(first) == shard(second))
    {
        second += "-branch";
    }

    ShardedRedisPeer peer("session_" + first + "_owner");
    const auto storage = make_shared<xmq::RedisStorage>(sptk::URL("redis://127.0.0.1:" + to_string(peer.port) + "/8"), nullptr, 1, false);
    Coordinator coordinator(NodeIdentity::generate(), "shard-test", "localhost:13801", "1.2.5", storage, 1s, {});
    ASSERT_TRUE(CoordinatorWaitFor([&] { return peer.connections.load() >= 1; }));

    string ownerA;
    string ownerB;
    thread firstThread([&] { ownerA = coordinator.claimSession(first); });
    ASSERT_TRUE(CoordinatorWaitFor([&] { return peer.held.load(); })) << "the first claim did not reach Redis";
    thread secondThread([&] { ownerB = coordinator.claimSession(second); });
    firstThread.join();
    secondThread.join();

    EXPECT_TRUE(peer.parallel.load()) << "a claim for another client waited behind the first lane's reply";
    EXPECT_EQ("", ownerA);
    EXPECT_EQ("", ownerB);
    EXPECT_EQ(3, peer.connections.load()) << "the main lane plus one lane per shard were expected";
}
#endif
