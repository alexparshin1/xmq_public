/*
╔══════════════════════════════════════════════════════════════════════════════╗
║                       XMQ Message QUEUE                                      ║
║  copyright            © 1999-2026 by Alexey Parshin                          ║
║  email                alexeyp@gmail.com                                      ║
╟──────────────────────────────────────────────────────────────────────────────╢
║  This Source Code Form is subject to the terms of the Mozilla Public         ║
║  License, v. 2.0. If a copy of the MPL was not distributed with this         ║
║  file, You can obtain one at https://mozilla.org/MPL/2.0/.                   ║
╚══════════════════════════════════════════════════════════════════════════════╝
*/

// server_limits.retain_available, end to end over a live socket.
//
// The switch has two halves that have to agree: the CONNACK's RetainAvailable property says
// whether the server stores retained messages, and a PUBLISH carrying the retain bit is the only
// way a client can ask for one when the answer is no. With the switch on nothing changes - the
// default is what XMQ has always done - and with it off the first retained publication closes the
// session, because a broker that stored nothing while claiming to is worse than one that says so.

#include "test/ServerTests_Suite.h"
#include "test/ServerTests/ServerTests.h"

#include "client/MqttClient.h"
#include "common/PublishMessage.h"

#include <sptk5/cnet>

#include <chrono>

using namespace sptk;
using namespace std;
using namespace xmq;
using namespace std::chrono_literals;

namespace xmq {

namespace {

void appendString(vector<uint8_t>& payload, const string& text)
{
    payload.push_back(static_cast<uint8_t>(text.size() >> 8));
    payload.push_back(static_cast<uint8_t>(text.size() & 0xFF));
    payload.insert(payload.end(), text.begin(), text.end());
}

void appendVariableLength(vector<uint8_t>& packet, size_t value)
{
    do
    {
        auto byte = static_cast<uint8_t>(value % 128);
        value /= 128;
        if (value > 0)
        {
            byte |= 0x80;
        }
        packet.push_back(byte);
    } while (value > 0);
}

// A listener of its own, clear of the default test node and of the ports the other policy suites
// use, so the switch is judged on one port without another node's session in the way.
constexpr uint16_t RetainPort = ServerTests_Suite::TestTcpPortNumber + 9; // 1889

/// A CONNECT packet for MQTT 5, written by hand so a test can send exactly the bytes it means to.
vector<uint8_t> mqttConnect(const string& clientId, const bool retainWill = false)
{
    vector<uint8_t> body;
    appendString(body, "MQTT");
    body.push_back(5);
    uint8_t flags = 0x02 | 0x80 | 0x40; // Clean session; user name and password follow.
    if (retainWill)
    {
        flags |= 0x04 | 0x20; // Will flag and Will Retain, Will QoS 0.
    }
    body.push_back(flags);
    body.push_back(0x00); // Keep alive, 60 seconds.
    body.push_back(0x3C);
    body.push_back(0x00); // No CONNECT properties.
    appendString(body, clientId);
    if (retainWill)
    {
        body.push_back(0x00); // No Will properties.
        appendString(body, "will/retain");
        appendString(body, "gone");
    }
    appendString(body, "user");
    appendString(body, "secret");

    vector<uint8_t> packet;
    packet.push_back(0x10); // CONNECT.
    appendVariableLength(packet, body.size());
    packet.insert(packet.end(), body.begin(), body.end());
    return packet;
}

/// A QoS 1 PUBLISH for a topic, with the retain bit set or not, written by hand: the client
/// library's publish() goes through its own session and a test of this refusal has to send the
/// exact bytes.
vector<uint8_t> mqttPublish(const uint16_t packetId, const string& topic, const string& payload,
                            const bool retain)
{
    vector<uint8_t> body;
    appendString(body, topic);
    body.push_back(static_cast<uint8_t>(packetId >> 8));
    body.push_back(static_cast<uint8_t>(packetId & 0xFF));
    body.push_back(0x00); // No PUBLISH properties.
    body.insert(body.end(), payload.begin(), payload.end());

    const uint8_t firstHeader = static_cast<uint8_t>(0x30 | 0x02 | (retain ? 0x01 : 0x00));

    vector<uint8_t> packet;
    packet.push_back(firstHeader); // PUBLISH, QoS 1, retain as asked.
    appendVariableLength(packet, body.size());
    packet.insert(packet.end(), body.begin(), body.end());
    return packet;
}

/// Read one complete packet: first byte, remaining length, then the rest. An empty result means
/// the connection ended first.
vector<uint8_t> readPacket(TCPSocket& socket, const chrono::milliseconds timeout)
{
    const auto deadline = chrono::steady_clock::now() + timeout;
    vector<uint8_t> packet;

    while (packet.empty() && chrono::steady_clock::now() < deadline)
    {
        if (!socket.readyToRead(100ms))
        {
            continue;
        }
        uint8_t byte = 0;
        if (socket.read(&byte, 1) != 1)
        {
            return {}; // The connection ended.
        }
        packet.push_back(byte);
    }

    if (packet.empty())
    {
        return {}; // Nothing at all within the deadline.
    }

    size_t remaining = 0;
    size_t multiplier = 1;
    uint8_t byte = 0;
    do
    {
        if (socket.read(&byte, 1) != 1)
        {
            return {};
        }
        packet.push_back(byte);
        remaining += static_cast<size_t>(byte & 0x7F) * multiplier;
        multiplier *= 128;
    } while ((byte & 0x80) != 0);

    if (remaining > 0)
    {
        vector<uint8_t> payload(remaining);
        if (socket.read(payload.data(), remaining) != remaining)
        {
            return {};
        }
        packet.insert(packet.end(), payload.begin(), payload.end());
    }
    return packet;
}

/// The CONNACK's reason code, or 0xFF when no CONNACK arrived.
uint8_t readConnAckReasonCode(TCPSocket& socket)
{
    const auto connack = readPacket(socket, 3000ms);
    if (connack.size() < 4 || connack[0] != 0x20)
    {
        return 0xFF;
    }
    return connack[3]; // Fixed header, remaining length, acknowledge flags, reason code.
}

} // namespace

/**
 * @brief The retain switch, judged on a broker of its own.
 *
 * The default - on - is the behaviour that shipped before the setting existed, and the tests below
 * run it first to prove the default did not change anything.
 */
class RetainAvailableTests : public ServerTests_Suite
{
protected:
    void SetUp() override
    {
        ServerTests_Suite::SetUp();
        // This suite needs a listener of its own; the default node's sessions are shared with
        // other suites of the run.
        stopServers();
    }

    /// Start a broker with one plain MQTT listener on this suite's port. The callback sets the
    /// switch; it runs before the broker comes up, so the flag is in force from the first CONNECT.
    static SServer startRetainServer(const std::function<void(Settings&)>& configure = {})
    {
        return createServer(RetainPort, 0, 0, true, "retain-available", "user", "secret",
                            LogPriority::Info, false, false,
                            [&configure](Settings& settings)
                            {
                                settings.m_connections.m_listener[0].m_protocol = "MQTT";
                                settings.m_connections.m_listener[0].m_port = RetainPort;
                                settings.m_connections.m_listener[0].m_enable = true;
                                if (configure)
                                {
                                    configure(settings);
                                }
                            });
    }

    /// Open a socket and connect as an MQTT 5 client; the connection is up when this returns.
    static void connectClient(TCPSocket& socket, const string& clientId)
    {
        socket.open(Host("localhost", RetainPort), Socket::OpenMode::CONNECT, true, 3000ms);
        const auto connect = mqttConnect(clientId);
        EXPECT_EQ(socket.write(connect.data(), connect.size()), connect.size());
        EXPECT_EQ(readConnAckReasonCode(socket), static_cast<uint8_t>(ReasonCode::Success))
            << "the broker refused the CONNECT";
    }

    /// Read until a packet of the expected type arrives, or the deadline passes.
    static vector<uint8_t> readPacketOfType(TCPSocket& socket, const uint8_t type)
    {
        const auto deadline = chrono::steady_clock::now() + 3000ms;
        while (chrono::steady_clock::now() < deadline)
        {
            const auto packet = readPacket(socket, 100ms);
            if (packet.empty())
            {
                // Nothing arrived within this slice; the loop re-checks the deadline.
                continue;
            }
            if (packet[0] == type)
            {
                return packet;
            }
        }
        return {};
    }

    /// Expect the session to end: either a DISCONNECT naming the reason, or the connection
    /// closing. Anything else is a failure.
    static void expectSessionClosed(TCPSocket& socket, const string& what)
    {
        const auto packet = readPacket(socket, 3000ms);
        if (packet.empty())
        {
            return; // The connection ended: the session is closed.
        }
        ASSERT_EQ(packet[0], 0xE0) << what << ": an unexpected packet arrived instead of a DISCONNECT";
        ASSERT_GE(packet.size(), 3u) << what << ": the DISCONNECT was truncated";
        EXPECT_EQ(packet[2], static_cast<uint8_t>(ReasonCode::ProtocolError))
            << what << ": the DISCONNECT did not name the protocol error";
    }
};

TEST_F(RetainAvailableTests, DefaultKeepsRetainedMessages)
{
    // The default: a retained publication is accepted like any other, and the session stays up.
    startRetainServer();

    TCPSocket socket;
    connectClient(socket, "retain-default");

    const auto publish = mqttPublish(1, "test/retain-default", "retained", true);
    EXPECT_EQ(socket.write(publish.data(), publish.size()), publish.size());

    const auto puback = readPacketOfType(socket, 0x40);
    ASSERT_GE(puback.size(), 4u) << "no PUBACK for the retained publication";

    // The session is still up: a PINGREQ gets its PINGRESP.
    const uint8_t pingreq[2] = {0xC0, 0x00};
    EXPECT_EQ(socket.write(pingreq, sizeof(pingreq)), sizeof(pingreq));
    const auto pingresp = readPacketOfType(socket, 0xD0);
    ASSERT_GE(pingresp.size(), 2u) << "the session was closed by the retained publication";
    socket.close();
}

TEST_F(RetainAvailableTests, RetainedPublishClosesTheSessionWhenTheSwitchIsOff)
{
    startRetainServer([](Settings& settings)
    {
        settings.m_server_limits.m_retain_available = false;
    });

    TCPSocket socket;
    connectClient(socket, "retain-refused");

    const auto publish = mqttPublish(1, "test/retain-refused", "retained", true);
    EXPECT_EQ(socket.write(publish.data(), publish.size()), publish.size());

    expectSessionClosed(socket, "a retained PUBLISH with retain_available off");
    socket.close();
}

TEST_F(RetainAvailableTests, AclDeniedRetainedPublishStillClosesTheSessionWhenTheSwitchIsOff)
{
    // The retain switch is checked before the ACL verdict: a topic this account may not publish
    // to would otherwise answer with an ordinary authorization refusal and keep the session up,
    // telling the client the server supports something it does not.
    startRetainServer([](Settings& settings)
    {
        settings.m_server_limits.m_retain_available = false;
    });

    TCPSocket socket;
    connectClient(socket, "retain-denied");

    const auto publish = mqttPublish(1, "denied/retain", "retained", true);
    EXPECT_EQ(socket.write(publish.data(), publish.size()), publish.size());

    expectSessionClosed(socket, "an ACL-denied retained PUBLISH with retain_available off");
    socket.close();
}

TEST_F(RetainAvailableTests, RetainWillIsRefusedAtConnectWhenTheSwitchIsOff)
{
    startRetainServer([](Settings& settings)
    {
        settings.m_server_limits.m_retain_available = false;
    });

    TCPSocket socket;
    socket.open(Host("localhost", RetainPort), Socket::OpenMode::CONNECT, true, 3000ms);
    const auto connect = mqttConnect("retain-will-refused", true);
    EXPECT_EQ(socket.write(connect.data(), connect.size()), connect.size());
    EXPECT_EQ(readConnAckReasonCode(socket), static_cast<uint8_t>(ReasonCode::RetainNotSupported))
        << "a Will Retain CONNECT must be refused with RetainNotSupported";
    socket.close();

    // The rest of the listener is unaffected: a CONNECT without a retained Will still succeeds.
    TCPSocket plain;
    connectClient(plain, "retain-will-plain");
    plain.close();
}

TEST_F(RetainAvailableTests, RetainWillIsAcceptedByDefault)
{
    startRetainServer();

    TCPSocket socket;
    socket.open(Host("localhost", RetainPort), Socket::OpenMode::CONNECT, true, 3000ms);
    const auto connect = mqttConnect("retain-will-default", true);
    EXPECT_EQ(socket.write(connect.data(), connect.size()), connect.size());
    EXPECT_EQ(readConnAckReasonCode(socket), static_cast<uint8_t>(ReasonCode::Success))
        << "the default keeps accepting a retained Will";
    socket.close();
}

TEST_F(RetainAvailableTests, NonRetainedPublishStillWorksWhenTheSwitchIsOff)
{
    // The switch is about retained messages only: a QoS 1 publication without the retain bit is
    // accepted and answered like any other, and the session stays up.
    startRetainServer([](Settings& settings)
    {
        settings.m_server_limits.m_retain_available = false;
    });

    TCPSocket socket;
    connectClient(socket, "retain-plain");

    const auto publish = mqttPublish(1, "test/retain-plain", "plain", false);
    EXPECT_EQ(socket.write(publish.data(), publish.size()), publish.size());

    const auto puback = readPacketOfType(socket, 0x40);
    ASSERT_GE(puback.size(), 4u) << "no PUBACK for the plain publication";

    const uint8_t pingreq[2] = {0xC0, 0x00};
    EXPECT_EQ(socket.write(pingreq, sizeof(pingreq)), sizeof(pingreq));
    const auto pingresp = readPacketOfType(socket, 0xD0);
    ASSERT_GE(pingresp.size(), 2u) << "the session was closed by the plain publication";
    socket.close();
}

} // namespace xmq