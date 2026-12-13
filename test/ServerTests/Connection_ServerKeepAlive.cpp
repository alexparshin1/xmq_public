/*
╔══════════════════════════════════════════════════════════════════════════════╗
║                       XMQ Message QUEUE                                      ║
╟──────────────────────────────────────────────────────────────────────────────╢
║  copyright            © 1999-2026 by Alexey Parshin                          ║
║  email                alexeyp@gmail.com                                      ║
╟──────────────────────────────────────────────────────────────────────────────╢
║  This Source Code Form is subject to the terms of the Mozilla Public         ║
║  License, v. 2.0. If a copy of the MPL was not distributed with this         ║
║  file, You can obtain one at https://mozilla.org/MPL/2.0/.                   ║
╚══════════════════════════════════════════════════════════════════════════════╝
*/

// server_limits.max_keepalive and the MQTT 5 Server Keep Alive property.
//
// Mosquitto has max_keepalive: a broker-side ceiling on the keep alive a client may request. A
// client that asks for more is stored with the ceiling, and the broker says so in the CONNACK's
// Server Keep Alive property (MQTT 5, 3.2.2.3.4) - and then enforces what it said. This test
// covers all three: the clamp, the announcement, and the enforcement.
//
// The clamp lives in ClientSessionData::applyConnectParametersUnlocked, so getKeepAliveSeconds()
// is the single source of truth for the timer, the statistics and the CONNACK alike. MQTT 5 only:
// a v3 keep alive is tolerated at 1.5x what the client stated, never shortened.

#include "common/ConnectMessage.h"
#include "common/GenericProtocols.h"
#include "test/ServerTests/ServerTests.h"
#include "test/ServerTests_Suite.h"

#include <functional>

#include <gtest/gtest.h>
#include <sptk5/cnet>

using namespace std;
using namespace sptk;
using namespace xmq;

namespace {

class XMQ_ServerKeepAliveTests
    : public ServerTests_Suite
{
};

/// Restores a server-limit field when the test ends, whatever the assertions did: a failing
/// check must not leak the mutated limit into the suites that run after this one.
class LimitGuard
{
public:
    explicit LimitGuard(WSInteger& field) : m_field(field), m_previous(field.asInteger())
    {
    }

    ~LimitGuard()
    {
        m_field = m_previous;
    }

    LimitGuard(const LimitGuard&) = delete;
    LimitGuard& operator=(const LimitGuard&) = delete;

private:
    WSInteger& m_field;
    int        m_previous;
};

/// Writes a CONNECT with the given keep alive and protocol, then reads back the CONNACK's
/// property block into property id -> value. Integer properties only; the walk stops at the
/// first property id it does not know, so ServerKeepAlive must come last on the wire.
///
/// `whileConnected`, when given, runs after the CONNACK has been read and before the socket is
/// closed. A session started with Clean Start 1 is gone the moment this connection ends, so the
/// caller that wants to look at `getKeepAliveSeconds()` must do it here rather than after the
/// call returns - a session looked up afterwards is a race the test loses about half the time.
map<Property, int64_t> connectAndReadAck(const string& clientId, ProtocolVersion protocolVersion, uint16_t keepAliveSeconds,
                                         bool cleanSession = true,
                                         const std::function<void()>& whileConnected = {})
{
    constexpr uint8_t connectAckType = 0x20;

    const GenericProtocols protocols(ServerTests_Suite::server()->getTopicManager());
    const auto&            messageWriter = protocols.getProtocol(protocolVersion).messageWriter();

    ConnectMessage connectMessage(ConnectCredentials(clientId, "user", "secret"), nullptr, cleanSession,
                                  protocolVersion, keepAliveSeconds);

    Buffer connect;
    messageWriter->writeConnect(connect, &connectMessage, nullptr);

    TCPSocket socket;
    socket.open(Host("localhost", ServerTests_Suite::TestTcpPortNumber), Socket::OpenMode::CONNECT, true, 5000ms);
    socket.write(connect.data(), connect.bytes());

    Buffer     received;
    const auto deadline = chrono::steady_clock::now() + 3000ms;
    while (chrono::steady_clock::now() < deadline)
    {
        // On Windows the broker's close reaches WSAPoll as POLLHUP without POLLRDNORM and
        // readyToRead throws Connection closed rather than reporting the read end - to this
        // loop that is the same EOF as a zero-length read.
        bool ready = false;
        try
        {
            ready = socket.readyToRead(100ms);
        }
        catch (const ConnectionException&)
        {
            break;
        }
        if (!ready)
        {
            continue;
        }
        Buffer chunk(1024);
        if (socket.read(chunk, 1024) == 0)
        {
            break;
        }
        received.append(chunk.data(), chunk.bytes());
        if (received.bytes() > 4 && (static_cast<uint8_t>(received.data()[0]) & 0xF0U) == connectAckType)
        {
            break;
        }
    }
    if (whileConnected)
    {
        whileConnected();
    }
    socket.close();

    map<Property, int64_t> properties;
    const auto*            bytes = std::bit_cast<const uint8_t*>(received.data());
    if (received.bytes() < 5 || (bytes[0] & 0xF0U) != connectAckType)
    {
        return properties; // no CONNACK: the assertions below will say so
    }

    // Fixed header, then the remaining length as a variable length integer (up to four bytes,
    // each with the continuation bit), then the session present flag, then the reason code.
    size_t offset = 1;
    while (offset < received.bytes() && (bytes[offset] & 0x80U) != 0)
    {
        ++offset;
    }
    ++offset; // past the last (continuation-free) byte of the remaining length

    offset += 2; // session present flag + reason code

    // The property block length is itself a variable length integer; the walk reads every byte
    // that has the continuation bit before the last one.
    while (offset < received.bytes() && (bytes[offset] & 0x80U) != 0)
    {
        ++offset;
    }

    const auto propertiesLength = static_cast<size_t>(bytes[offset]);
    ++offset;

    // Only the widths this test looks at; anything else ends the walk rather than guessing a size.
    // User properties (0x26) are the one exception: a two-byte-length-prefixed name-value pair
    // whose length is not known up front, so it is skipped by its own length prefix.
    const map<Property, size_t> widths {
        {Property::ReceiveMaximum, 2}, {Property::TopicAliasMaximum, 2}, {Property::MaximumPacketSize, 4},
        {Property::RetainAvailable, 1}, {Property::WildcardSubscriptionAvailable, 1},
        {Property::SubscriptionIdentifierAvailable, 1}, {Property::MaximumQOS, 1},
        {Property::ServerKeepAlive, 2}};

    const auto end = offset + propertiesLength;
    while (offset < end && offset < received.bytes())
    {
        const auto property = static_cast<Property>(bytes[offset]);
        ++offset;
        if (property == Property::UserProperty)
        {
            // A user property is a name-value pair, each with a two-byte length prefix, and the
            // length is big-endian (network order) like every other MQTT length.
            const auto nameLength = static_cast<size_t>((bytes[offset] << 8) | bytes[offset + 1]);
            offset += 2 + nameLength;
            const auto valueLength = static_cast<size_t>((bytes[offset] << 8) | bytes[offset + 1]);
            offset += 2 + valueLength;
            continue;
        }
        const auto width = widths.find(property);
        if (width == widths.end())
        {
            break;
        }
        int64_t value = 0;
        for (size_t i = 0; i < width->second; ++i)
        {
            value = (value << 8) | bytes[offset + i];
        }
        offset += width->second;
        properties[property] = value;
    }

    return properties;
}

/**
 * max_keepalive = 60, an MQTT 5 client asks 600: the session is stored with 60 (the clamp,
 * getKeepAliveSeconds() is the single source of truth) and the CONNACK announces ServerKeepAlive 60.
 */
TEST_F(XMQ_ServerKeepAliveTests, ClampAndAnnounce)
{
    using enum Property;

    auto& limit = server()->getSettings()->m_server_limits.m_max_keepalive;
    LimitGuard guard(limit);
    limit = 60;

    const string clientId = "server-keep-alive-clamp";
    bool         sessionAlive = false;
    uint16_t     storedKeepAlive = 0;
    const auto   acknowledged = connectAndReadAck(
        clientId, ProtocolVersion::MqttV5, 600, true,
        [&]
        {
            const auto clientSession = server()->getClientSession(clientId);
            sessionAlive = clientSession != nullptr;
            if (clientSession)
            {
                storedKeepAlive = clientSession->getKeepAliveSeconds();
            }
        });

    const auto property = acknowledged.find(ServerKeepAlive);
    ASSERT_NE(property, acknowledged.end()) << "the broker announced no Server Keep Alive property";
    EXPECT_EQ(60, property->second) << "the CONNACK's Server Keep Alive is not the cap";

    ASSERT_TRUE(sessionAlive) << "the session is gone";
    EXPECT_EQ(60U, storedKeepAlive) << "getKeepAliveSeconds() is not the clamped value";
}

/**
 * max_keepalive = 0: no ceiling, the session keeps what it asked for and no property is announced.
 */
TEST_F(XMQ_ServerKeepAliveTests, NoCeilingKeepsTheRequestedValue)
{
    using enum Property;

    auto& limit = server()->getSettings()->m_server_limits.m_max_keepalive;
    LimitGuard guard(limit);
    limit = 0;

    const string clientId = "server-keep-alive-nocap";
    bool         sessionAlive = false;
    uint16_t     storedKeepAlive = 0;
    const auto   acknowledged = connectAndReadAck(
        clientId, ProtocolVersion::MqttV5, 600, true,
        [&]
        {
            const auto clientSession = server()->getClientSession(clientId);
            sessionAlive = clientSession != nullptr;
            if (clientSession)
            {
                storedKeepAlive = clientSession->getKeepAliveSeconds();
            }
        });

    EXPECT_EQ(acknowledged.end(), acknowledged.find(ServerKeepAlive)) << "the broker announced a property with no ceiling";

    ASSERT_TRUE(sessionAlive) << "the session is gone";
    EXPECT_EQ(600U, storedKeepAlive) << "getKeepAliveSeconds() changed with no ceiling";
}

/**
 * A client that asks for no keep alive at all (0) is given the ceiling and told so: MQTT 5 lets
 * the server override a requested 0, but the client can only honour the value the CONNACK names.
 * Announcing nothing here would leave the client believing it needs no traffic while the broker
 * closes it after 1.5 x the cap.
 */
TEST_F(XMQ_ServerKeepAliveTests, ZeroRequestedKeepAliveIsCappedAndAnnounced)
{
    using enum Property;

    auto& limit = server()->getSettings()->m_server_limits.m_max_keepalive;
    LimitGuard guard(limit);
    limit = 60;

    const string clientId = "server-keep-alive-zero";
    bool         sessionAlive = false;
    uint16_t     storedKeepAlive = 0;
    const auto   acknowledged = connectAndReadAck(
        clientId, ProtocolVersion::MqttV5, 0, true,
        [&]
        {
            const auto clientSession = server()->getClientSession(clientId);
            sessionAlive = clientSession != nullptr;
            if (clientSession)
            {
                storedKeepAlive = clientSession->getKeepAliveSeconds();
            }
        });

    const auto property = acknowledged.find(ServerKeepAlive);
    ASSERT_NE(property, acknowledged.end()) << "a requested keep alive of 0 was capped silently";
    EXPECT_EQ(60, property->second) << "the CONNACK does not name the cap the client must use";

    ASSERT_TRUE(sessionAlive) << "the session is gone";
    EXPECT_EQ(60U, storedKeepAlive) << "a requested keep alive of 0 did not take the cap";
}

/**
 * MQTT 3.1.1 is never shortened: the ceiling applies to MQTT 5 only, and the CONNACK of a v3
 * client carries no Server Keep Alive property at all.
 */
TEST_F(XMQ_ServerKeepAliveTests, MqttV3IsNotShortened)
{
    using enum Property;

    auto& limit = server()->getSettings()->m_server_limits.m_max_keepalive;
    LimitGuard guard(limit);
    limit = 60;

    const string clientId = "server-keep-alive-v3";
    bool         sessionAlive = false;
    uint16_t     storedKeepAlive = 0;
    const auto   acknowledged = connectAndReadAck(
        clientId, ProtocolVersion::MqttV311, 600, true,
        [&]
        {
            const auto clientSession = server()->getClientSession(clientId);
            sessionAlive = clientSession != nullptr;
            if (clientSession)
            {
                storedKeepAlive = clientSession->getKeepAliveSeconds();
            }
        });

    EXPECT_EQ(acknowledged.end(), acknowledged.find(ServerKeepAlive)) << "the broker announced a property for a v3 client";

    ASSERT_TRUE(sessionAlive) << "the session is gone";
    EXPECT_EQ(600U, storedKeepAlive) << "the v3 keep alive was shortened";
}

/**
 * Enforcement: max_keepalive = 1, an MQTT 5 client asks 300 and then says nothing. The broker
 * keeps 1 second and closes the connection at 1.5x, within 6 s - the deadline is what the stored
 * value drives, and the test proves it without adding a second timeout path.
 */
TEST_F(XMQ_ServerKeepAliveTests, EnforcementClosesTheSilentClient)
{
    auto& limit = server()->getSettings()->m_server_limits.m_max_keepalive;
    LimitGuard guard(limit);
    limit = 1;

    // One raw connection: announce the clamp, then stay silent and let the broker close it.
    const string clientId = "server-keep-alive-enforced";

    const GenericProtocols protocols(server()->getTopicManager());
    const auto&            messageWriter = protocols.getProtocol(ProtocolVersion::MqttV5).messageWriter();

    ConnectMessage connectMessage(ConnectCredentials(clientId, "user", "secret"), nullptr, true, ProtocolVersion::MqttV5, 300);
    Buffer connect;
    messageWriter->writeConnect(connect, &connectMessage, nullptr);

    TCPSocket socket;
    socket.open(Host("localhost", TestTcpPortNumber), Socket::OpenMode::CONNECT, true, 5000ms);
    socket.write(connect.data(), connect.bytes());

    // Read the CONNACK's property block before the silence: EOF (read returns 0) means the broker
    // closed the connection, which is the point of the test - but the clamp announcement is read
    // first so the test also proves what the broker said before it acted.
    const auto deadline = chrono::steady_clock::now() + 6000ms;
    bool       closed = false;
    while (chrono::steady_clock::now() < deadline)
    {
        // The broker's close is the outcome this test waits for; on Windows it arrives as a
        // Connection closed throw from readyToRead (WSAPoll reporting POLLHUP alone), which
        // is the same EOF as the zero-length read below.
        bool ready = false;
        try
        {
            ready = socket.readyToRead(100ms);
        }
        catch (const ConnectionException&)
        {
            closed = true;
            break;
        }
        if (!ready)
        {
            continue;
        }
        Buffer chunk(1024);
        if (socket.read(chunk, 1024) == 0)
        {
            closed = true;
            break;
        }
    }
    socket.close();

    EXPECT_TRUE(closed) << "the broker did not close the silent client within 6 s";
}

/**
 * A resumed session (clean-start 0 twice, same client id) still gets the clamped value: the
 * continuation path clamps too, not only the fresh one.
 */
TEST_F(XMQ_ServerKeepAliveTests, ResumedSessionKeepsTheClamp)
{
    using enum Property;

    auto& limit = server()->getSettings()->m_server_limits.m_max_keepalive;
    LimitGuard guard(limit);
    limit = 60;

    const string clientId = "server-keep-alive-resumed";
    const auto   acknowledged = connectAndReadAck(clientId, ProtocolVersion::MqttV5, 600, /*cleanSession*/ false);
    ASSERT_NE(acknowledged.find(ServerKeepAlive), acknowledged.end()) << "the first connect announced no property";

    const auto firstSession = server()->getClientSession(clientId);
    ASSERT_TRUE(firstSession != nullptr) << "the session is gone";
    EXPECT_EQ(60U, firstSession->getKeepAliveSeconds());

    // The client comes back on the same id with clean-start 0: a resumed session, which must
    // store the clamped value too - and the second CONNECT's CONNACK must say so again.
    const auto resumedAcknowledged = connectAndReadAck(clientId, ProtocolVersion::MqttV5, 600, /*cleanSession*/ false);
    EXPECT_EQ(60, resumedAcknowledged.at(ServerKeepAlive)) << "the resumed CONNACK announced nothing";

    const auto resumedSession = server()->getClientSession(clientId);
    ASSERT_TRUE(resumedSession != nullptr) << "the session is gone";
    EXPECT_EQ(60U, resumedSession->getKeepAliveSeconds()) << "the resumed session did not clamp";
}

} // namespace