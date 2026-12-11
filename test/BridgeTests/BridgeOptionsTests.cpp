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

#include "test/ServerTests_Suite.h"
#include "test/ServerTests/ServerTests.h"
#include "test/TestServers.h"

#include "server/ClientSession/ClientSessionManager.h"
#include "server/Bridge/Bridge.h"

using namespace std;
using namespace sptk;
using namespace std::chrono_literals;

namespace xmq {

namespace {

// Two nodes of this suite's own: the shared test configuration points several bridges at one host,
// which the bridge manager refuses to modify twice. Ports clear of every other suite.
constexpr uint16_t LocalPort = ServerTests_Suite::TestTcpPortNumber + 10;  // 1892
constexpr uint16_t RemotePort = ServerTests_Suite::TestTcpPortNumber + 11; // 1893

constexpr auto BridgeClientId = "bridge-options-probe";
constexpr auto BridgeTopic = "#";

/// A port nothing listens on: the first attempt of a bridge with more than one address must fail
/// here before it tries the next.
constexpr uint16_t ClosedPort = RemotePort + 1; // 1894

} // namespace

/**
 * @brief The MQTT 5 options a bridge tells the remote, end to end.
 *
 * Both are CONNECT-time values, so the only place that can see them is the remote's own session:
 * Receive Maximum becomes the window that session is held to, and Session Expiry Interval is a
 * CONNECT property the remote keeps for the lifetime of the session.
 */
class BridgeOptionsTests : public ServerTests_Suite
{
protected:
    void SetUp() override
    {
        ServerTests_Suite::SetUp();
        stopServers();
        TestServers::flushRedis();

        // The remote broker, plain MQTT, nothing else.
        createServer(RemotePort, 0, 0, true, "bridge-remote", "user", "secret", LogPriority::Info, false, false);

        // The bridging node. Its own bridge, configured before it starts, so the options are in
        // the first CONNECT rather than waiting for a modify.
        createServer(LocalPort, 0, 0, true, "bridge-local", "user", "secret", LogPriority::Info, false, true,
                     [](Settings& settings)
                     {
                         CBridge bridge;
                         bridge.m_node_name = "bridge-remote";
                         bridge.m_enabled = true;
                         bridge.m_host_port = "localhost:" + to_string(RemotePort);
                         bridge.m_username = "user";
                         bridge.m_password = "secret";
                         bridge.m_client_id = BridgeClientId;
                         bridge.m_clean_session = false;
                         bridge.m_mode = "out";
                         bridge.m_receive_maximum = 7;
                         bridge.m_session_expiry_interval = 43;

                         CBridgeTopic topic;
                         topic.m_pattern = BridgeTopic;
                         topic.m_direction = "out";
                         topic.m_qos = 1;
                         bridge.m_topics.push_back(topic);

                         settings.m_bridges.push_back(bridge);
                     });
    }

    void TearDown() override
    {
        stopServers();
        Test::TearDown();
    }

    /// The pair again, with the local bridge configured by the caller. Every test below writes
    /// only what it is about; the rest is the same bridge every earlier release could express.
    void restartWithBridge(const std::function<void(CBridge&)>& configure)
    {
        stopServers();
        TestServers::flushRedis();

        createServer(RemotePort, 0, 0, true, "bridge-remote", "user", "secret", LogPriority::Info, false, false);
        createServer(LocalPort, 0, 0, true, "bridge-local", "user", "secret", LogPriority::Info, false, true,
                     [configure](Settings& settings)
                     {
                         CBridge bridge;
                         bridge.m_node_name = "bridge-remote";
                         bridge.m_enabled = true;
                         bridge.m_host_port = "localhost:" + to_string(RemotePort);
                         bridge.m_username = "user";
                         bridge.m_password = "secret";
                         bridge.m_client_id = BridgeClientId;
                         bridge.m_clean_session = false;
                         bridge.m_mode = "out";

                         CBridgeTopic topic;
                         topic.m_pattern = BridgeTopic;
                         topic.m_direction = "out";
                         topic.m_qos = 1;
                         bridge.m_topics.push_back(topic);

                         configure(bridge);

                         settings.m_bridges.push_back(bridge);
                     });
    }

    /// The remote's session for this bridge, whatever its inflight limit - the tests below ask
    /// about the CONNECT itself rather than about one field of it.
    SClientSession waitForSession()
    {
        const auto remote = server("bridge-remote");
        EXPECT_TRUE(remote);
        if (!remote)
        {
            return {};
        }

        const auto deadline = DateTime::Now() + 15s;
        while (DateTime::Now() < deadline)
        {
            if (const auto session = remote->getClientSessionManager()->find(BridgeClientId))
            {
                return session;
            }
            this_thread::sleep_for(50ms);
        }
        return {};
    }

    SClientSession waitForRemoteSession()
    {
        const auto remote = server("bridge-remote");
        EXPECT_TRUE(remote);
        if (!remote)
        {
            return {};
        }

        const auto deadline = DateTime::Now() + 10s;
        while (DateTime::Now() < deadline)
        {
            if (const auto session = remote->getClientSessionManager()->find(BridgeClientId);
                session && session->inflightLimit() == 7)
            {
                return session;
            }
            this_thread::sleep_for(50ms);
        }
        return remote->getClientSessionManager()->find(BridgeClientId);
    }
};

TEST_F(BridgeOptionsTests, TheRemoteSeesTheConfiguredValues)
{
    const auto session = waitForRemoteSession();
    ASSERT_TRUE(session) << "the remote never saw the bridge connect";

    EXPECT_EQ(7, session->inflightLimit()) << "Receive Maximum did not reach the remote";

    int64_t expiry = 0;
    ASSERT_TRUE(session->getConnectProperties()) << "the remote kept no CONNECT properties";
    ASSERT_TRUE(session->getConnectProperties()->getProperty(Property::SessionExpiryInterval, expiry))
        << "Session Expiry Interval was not sent";
    EXPECT_EQ(43, expiry);
}

TEST_F(BridgeOptionsTests, WithoutTheOptionsNothingIsSent)
{
    // The same pair, with the bridge naming neither value: the remote must not be told an expiry
    // it was never asked for, which is what every earlier release did.
    stopServers();
    TestServers::flushRedis();

    createServer(RemotePort, 0, 0, true, "bridge-remote", "user", "secret", LogPriority::Info, false, false);
    createServer(LocalPort, 0, 0, true, "bridge-local", "user", "secret", LogPriority::Info, false, true,
                 [](Settings& settings)
                 {
                     CBridge bridge;
                     bridge.m_node_name = "bridge-remote";
                     bridge.m_enabled = true;
                     bridge.m_host_port = "localhost:" + to_string(RemotePort);
                     bridge.m_username = "user";
                     bridge.m_password = "secret";
                     bridge.m_client_id = BridgeClientId;
                     bridge.m_clean_session = false;
                     bridge.m_mode = "out";

                     CBridgeTopic topic;
                     topic.m_pattern = BridgeTopic;
                     topic.m_direction = "out";
                     topic.m_qos = 1;
                     bridge.m_topics.push_back(topic);

                     settings.m_bridges.push_back(bridge);
                 });

    const auto remote = server("bridge-remote");
    ASSERT_TRUE(remote);

    SClientSession session;
    const auto     deadline = DateTime::Now() + 10s;
    while (DateTime::Now() < deadline)
    {
        session = remote->getClientSessionManager()->find(BridgeClientId);
        if (session)
        {
            break;
        }
        this_thread::sleep_for(50ms);
    }
    ASSERT_TRUE(session) << "the remote never saw the bridge connect";

    int64_t expiry = 0;
    const auto properties = session->getConnectProperties();
    if (properties)
    {
        EXPECT_FALSE(properties->getProperty(Property::SessionExpiryInterval, expiry))
            << "a bridge that was not configured with an expiry told the remote one";
    }
}


/// A remote with several addresses: the first attempt fails on a closed port and the bridge has to
/// move to the second one by itself, which is the whole point of the address list.
TEST_F(BridgeOptionsTests, failsOverToTheNextAddress)
{
    restartWithBridge([](CBridge& bridge)
                      {
                          bridge.m_host_port = "localhost:" + to_string(ClosedPort);
                          WSString address("addresses", true);
                          address = "localhost:" + to_string(RemotePort);
                          bridge.m_addresses.push_back(address);
                      });

    // The wait for a session is what fails if the bridge sits on the closed address: nothing
    // connects the second one for it.
    ASSERT_TRUE(waitForSession()) << "the bridge never reached the second address";
}

/// protocol_version 4 is MQTT 3.1.1. The remote records what the CONNECT asked for, which is the
/// only place the choice is visible.
TEST_F(BridgeOptionsTests, speaksTheConfiguredProtocolVersion)
{
    restartWithBridge([](CBridge& bridge)
                      {
                          bridge.m_protocol_version = 4;
                      });

    const auto session = waitForSession();
    ASSERT_TRUE(session) << "the bridge never connected";
    EXPECT_EQ(ProtocolVersion::MqttV311, session->getProtocolVersion());
}

/// The keep alive is the connection's own; the maximum packet size is an MQTT 5 CONNECT property
/// the remote keeps with the session, and it is what bounds what the remote may build for the link.
TEST_F(BridgeOptionsTests, tellsTheRemoteItsKeepAliveAndMaximumPacketSize)
{
    restartWithBridge([](CBridge& bridge)
                      {
                          bridge.m_keepalive = 7;
                          bridge.m_max_packet_size = 1024;
                      });

    const auto session = waitForSession();
    ASSERT_TRUE(session) << "the bridge never connected";
    EXPECT_EQ(7, session->getKeepAliveSeconds());

    int64_t maxPacketSize = 0;
    ASSERT_TRUE(session->getConnectProperties()) << "the remote kept no CONNECT properties";
    ASSERT_TRUE(session->getConnectProperties()->getProperty(Property::MaximumPacketSize, maxPacketSize))
        << "Maximum Packet Size was not sent";
    EXPECT_EQ(1024, maxPacketSize);
}

/// restart_timeout is the whole schedule when it is set, and the built-in doubling one otherwise.
/// Checked here rather than by waiting for it: a test that sleeps for a retry schedule is a test
/// that fails on a loaded machine.
TEST_F(BridgeOptionsTests, reconnectIntervalFollowsTheConfiguredTimeout)
{
    using namespace std::chrono_literals;

    // Configured: the same wait before every attempt, and after a success.
    EXPECT_EQ(5s, Bridge::reconnectInterval(5s, 500ms, false));
    EXPECT_EQ(5s, Bridge::reconnectInterval(5s, 20s, false));
    EXPECT_EQ(5s, Bridge::reconnectInterval(5s, 500ms, true));

    // Unconfigured: half a second, doubling, capped at thirty - then half a second again after a
    // connection, so a remote that comes back is picked up promptly.
    EXPECT_EQ(1000ms, Bridge::reconnectInterval(0ms, 500ms, false));
    EXPECT_EQ(2000ms, Bridge::reconnectInterval(0ms, 1000ms, false));
    EXPECT_EQ(30s, Bridge::reconnectInterval(0ms, 20s, false));
    EXPECT_EQ(30s, Bridge::reconnectInterval(0ms, 30s, false));
    EXPECT_EQ(500ms, Bridge::reconnectInterval(0ms, 30s, true));
}

} // namespace xmq
