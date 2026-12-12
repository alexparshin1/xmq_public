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

#include "ServerTests_Suite.h"

#include "common/mqtt/VariableLength.h"
#include "server/ListenerKey.h"

#include <sptk5/cnet>

using namespace sptk;
using namespace std;
using namespace std::chrono_literals;

namespace xmq {

namespace {

// Two plain MQTT listeners of this suite's own, clear of the dev broker (1883/11883), the standard
// test ports and the bridge/cluster ports. Both speak MQTT without TLS so the limit can be judged
// on the CONNECT alone, with no handshake in the way.
constexpr uint16_t LimitPortA = ServerTests_Suite::TestTcpPortNumber + 4; // 1884
constexpr uint16_t LimitPortB = ServerTests_Suite::TestTcpPortNumber + 5; // 1885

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

/// A CONNECT packet for the given version. An empty username means an anonymous client; the clean
/// flag is Clean Session for 3.x and Clean Start for 5.
vector<uint8_t> mqttConnect(const uint8_t version, const string& clientId, const bool clean,
                            const string& username = "", const string& password = "")
{
    vector<uint8_t> body;
    appendString(body, version == 3 ? "MQIsdp" : "MQTT");
    body.push_back(version);

    uint8_t flags = clean ? 0x02 : 0x00;
    if (!username.empty())
    {
        flags |= 0x80;
        if (!password.empty())
        {
            flags |= 0x40;
        }
    }
    body.push_back(flags);
    body.push_back(0x00); // Keep alive, 60 seconds.
    body.push_back(0x3C);
    if (version == 5)
    {
        body.push_back(0x00); // No CONNECT properties.
    }

    appendString(body, clientId);
    if (!username.empty())
    {
        appendString(body, username);
        if (!password.empty())
        {
            appendString(body, password);
        }
    }

    vector<uint8_t> packet;
    packet.push_back(0x10); // CONNECT.
    appendVariableLength(packet, body.size());
    packet.insert(packet.end(), body.begin(), body.end());
    return packet;
}

/// Read exactly size bytes from a socket, returning how many arrived before it closed.
size_t readFully(TCPSocket& socket, uint8_t* buffer, const size_t size)
{
    size_t received = 0;
    while (received < size)
    {
        const auto bytes = socket.read(buffer + received, size - received);
        if (bytes == 0)
        {
            break;
        }
        received += bytes;
    }
    return received;
}

/// What a CONNACK said: the reason code byte.
struct ConnAck
{
    bool     received {false};
    uint8_t  reasonCode {0};
};

/// Read one CONNACK's reason code.
ConnAck readConnAck(TCPSocket& socket)
{
    ConnAck result;
    uint8_t header = 0;
    if (readFully(socket, &header, 1) != 1 || header != 0x20)
    {
        return result;
    }

    // Remaining length, as MQTT's variable-length integer.
    size_t remaining = 0;
    size_t multiplier = 1;
    for (int i = 0; i < 4; ++i)
    {
        uint8_t byte = 0;
        if (readFully(socket, &byte, 1) != 1)
        {
            return result;
        }
        remaining += (byte & 0x7F) * multiplier;
        multiplier *= 128;
        if ((byte & 0x80) == 0)
        {
            break;
        }
    }

    vector<uint8_t> payload(remaining);
    if (remaining > 0 && readFully(socket, payload.data(), remaining) != remaining)
    {
        return result;
    }
    if (remaining < 2)
    {
        return result;
    }

    result.received = true;
    result.reasonCode = payload[1];
    return result;
}

} // namespace

/**
 * @brief Per-listener max_connections, end to end over a live socket.
 *
 * A listener that caps its clients refuses the over-limit CONNECT with ServerBusy (MQTT 5) or
 * ErrorServerNotAvailable (3.1.1), accepts again once a client leaves, and never refuses a takeover:
 * a connection that replaces one already counted is not a new one. A listener that sets nothing, or
 * sets 0, has no limit and behaves exactly as it did before the field existed.
 */
class ListenerMaxConnectionsTests : public ServerTests_Suite
{
protected:
    void SetUp() override
    {
        ServerTests_Suite::SetUp();
        // This suite needs listeners of its own; the default node on the standard test ports has
        // no max_connections and would not exercise it.
        stopServers();
    }

    /// Start a broker with two plain MQTT listeners. The callback sets the fields on listener[0]
    /// (port A) and listener[1] (port B); listener[1] is switched from MQTT+SSL to MQTT so both
    /// ports speak MQTT without TLS.
    static SServer startLimitServer(const std::function<void(Settings&)>& configure = {})
    {
        return createServer(LimitPortA, 0, 0, true, "listener-max-connections", "user", "secret",
                            LogPriority::Info, false, false,
                            [&configure](Settings& settings)
                            {
                                settings.m_connections.m_listener[1].m_protocol = "MQTT";
                                settings.m_connections.m_listener[1].m_port = LimitPortB;
                                settings.m_connections.m_listener[1].m_enable = true;
                                if (configure)
                                {
                                    configure(settings);
                                }
                            });
    }

    static void openClient(TCPSocket& socket, const uint16_t port)
    {
        socket.open(Host("localhost", port), Socket::OpenMode::CONNECT, true, 3000ms);
    }

    /// Wait for a listener's live count to reach the expected value, then assert it.
    ///
    /// The count moves on the broker's threads - a CONNACK is written before the connection is
    /// registered - so an immediate read races the very event the test just caused.
    static void expectListenerCount(const uint16_t port, const size_t expected)
    {
        for (int attempt = 0; attempt < 40 && server()->listenerConnectionCount(tcpListenerKey(port)) != expected; ++attempt)
        {
            this_thread::sleep_for(50ms);
        }
        EXPECT_EQ(server()->listenerConnectionCount(tcpListenerKey(port)), expected) << "listener port " << port;
    }

    /// Send a CONNECT and read the CONNACK that answers it. The socket stays open so the client
    /// counts until it is closed: the tests below need the connection to stay counted.
    static ConnAck connectAndRead(TCPSocket& socket, const uint16_t port, const vector<uint8_t>& connect)
    {
        openClient(socket, port);
        EXPECT_EQ(socket.write(connect.data(), connect.size()), connect.size());
        return readConnAck(socket);
    }
};

TEST_F(ListenerMaxConnectionsTests, AtTheLimitNewClientRefusedOnThatListenerOnly)
{
    // Listener A carries the limit, listener B inherits it and has none.
    startLimitServer([](Settings& settings)
    {
        settings.m_connections.m_listener[0].m_max_connections = 1;
    });

    // The first client is accepted on A.
    TCPSocket first;
    const auto accepted = connectAndRead(first, LimitPortA, mqttConnect(4, "limit-1", true, "user", "secret"));
    ASSERT_TRUE(accepted.received);
    EXPECT_EQ(accepted.reasonCode, 0x00);

    // At the limit, a second client is refused - with ServerBusy (0x89) on v5. Assert on the raw
    // byte the wire carries.
    TCPSocket second;
    const auto v5 = connectAndRead(second, LimitPortA, mqttConnect(5, "limit-2", true, "user", "secret"));
    ASSERT_TRUE(v5.received);
    EXPECT_EQ(v5.reasonCode, 0x89); // ServerBusy (MQTT 5).

    // On 3.1.1 the refusal is ErrorServerNotAvailable (0x03).
    TCPSocket third;
    const auto v311 = connectAndRead(third, LimitPortA, mqttConnect(4, "limit-3", true, "user", "secret"));
    ASSERT_TRUE(v311.received);
    EXPECT_EQ(v311.reasonCode, 0x03); // ErrorServerNotAvailable (3.1.1).

    // The limit belongs to A alone: B accepts a new client however full A is.
    TCPSocket onB;
    const auto otherListener = connectAndRead(onB, LimitPortB, mqttConnect(4, "limit-b", true, "user", "secret"));
    ASSERT_TRUE(otherListener.received);
    EXPECT_EQ(otherListener.reasonCode, 0x00);

    first.close();
    second.close();
    third.close();
    onB.close();
}

TEST_F(ListenerMaxConnectionsTests, AfterDisconnectThePortAcceptsAgain)
{
    startLimitServer([](Settings& settings)
    {
        settings.m_connections.m_listener[0].m_max_connections = 1;
    });

    TCPSocket first;
    const auto accepted = connectAndRead(first, LimitPortA, mqttConnect(4, "limit-1", true, "user", "secret"));
    ASSERT_TRUE(accepted.received);
    EXPECT_EQ(accepted.reasonCode, 0x00);

    // With the first client gone, the next one is accepted: the count moved down with the session.
    first.close();
    // Give the hangup time to run the session close: the count is decremented there.
    this_thread::sleep_for(300ms);

    TCPSocket second;
    const auto again = connectAndRead(second, LimitPortA, mqttConnect(4, "limit-2", true, "user", "secret"));
    ASSERT_TRUE(again.received);
    EXPECT_EQ(again.reasonCode, 0x00);

    second.close();
}

TEST_F(ListenerMaxConnectionsTests, ZeroIsUnlimited)
{
    // The default, set explicitly: 0 means no limit, and several clients are all accepted.
    startLimitServer([](Settings& settings)
    {
        settings.m_connections.m_listener[0].m_max_connections = 0;
    });

    TCPSocket sockets[5];
    for (int i = 0; i < 5; ++i)
    {
        const auto ack = connectAndRead(sockets[i], LimitPortA,
                                        mqttConnect(4, "unlimited-" + to_string(i), true, "user", "secret"));
        ASSERT_TRUE(ack.received) << "client " << i;
        EXPECT_EQ(ack.reasonCode, 0x00) << "client " << i;
    }

    for (auto& socket: sockets)
    {
        socket.close();
    }
}

TEST_F(ListenerMaxConnectionsTests, TakeoverAtTheLimitIsAccepted)
{
    // A takeover replaces a connection that is already counted; it is not a new connection and is
    // never refused by the limit, even at the limit.
    startLimitServer([](Settings& settings)
    {
        settings.m_connections.m_listener[0].m_max_connections = 1;
    });

    // Clean session 0: the session survives the disconnect, so the second connect takes it over.
    TCPSocket first;
    const auto accepted = connectAndRead(first, LimitPortA, mqttConnect(4, "takeover-1", false, "user", "secret"));
    ASSERT_TRUE(accepted.received);
    EXPECT_EQ(accepted.reasonCode, 0x00);
    first.close();
    this_thread::sleep_for(300ms);

    // Same client id, new connection: accepted at the limit, taking the old session over.
    TCPSocket second;
    const auto takeover = connectAndRead(second, LimitPortA, mqttConnect(4, "takeover-1", false, "user", "secret"));
    ASSERT_TRUE(takeover.received);
    EXPECT_EQ(takeover.reasonCode, 0x00);

    second.close();
}

TEST_F(ListenerMaxConnectionsTests, TakeoverAcrossListenersMovesTheCount)
{
    // A client that reconnects on a different listener takes its session over there. The connection
    // on the old listener ends and one on the new begins, and the counts must follow: a count left
    // behind shrinks the old listener's limit by one for every such move, and it never comes back.
    startLimitServer([](Settings& settings)
    {
        settings.m_connections.m_listener[0].m_max_connections = 1; // port A
        settings.m_connections.m_listener[1].m_max_connections = 1; // port B
    });

    TCPSocket onB;
    const auto accepted = connectAndRead(onB, LimitPortB, mqttConnect(4, "moving-1", false, "user", "secret"));
    ASSERT_TRUE(accepted.received);
    EXPECT_EQ(accepted.reasonCode, 0x00);
    expectListenerCount(LimitPortB, 1);
    expectListenerCount(LimitPortA, 0);

    TCPSocket onA;
    const auto takeover = connectAndRead(onA, LimitPortA, mqttConnect(4, "moving-1", false, "user", "secret"));
    ASSERT_TRUE(takeover.received);
    EXPECT_EQ(takeover.reasonCode, 0x00);
    expectListenerCount(LimitPortA, 1);
    expectListenerCount(LimitPortB, 0);

    // The freed listener is usable again: its limit is one and nothing is connected there.
    TCPSocket another;
    const auto fresh = connectAndRead(another, LimitPortB, mqttConnect(4, "moving-2", true, "user", "secret"));
    ASSERT_TRUE(fresh.received);
    EXPECT_EQ(fresh.reasonCode, 0x00);

    another.close();
}

TEST_F(ListenerMaxConnectionsTests, NoLeakOverConnectDisconnectCycles)
{
    // Ten connect/disconnect cycles at the limit, then one more connect: if a decrement were lost
    // the count would sit above the limit and this connect would be refused.
    startLimitServer([](Settings& settings)
    {
        settings.m_connections.m_listener[0].m_max_connections = 1;
    });

    for (int i = 0; i < 10; ++i)
    {
        TCPSocket socket;
        const auto ack = connectAndRead(socket, LimitPortA,
                                        mqttConnect(4, "cycle-" + to_string(i), true, "user", "secret"));
        ASSERT_TRUE(ack.received) << "cycle " << i;
        EXPECT_EQ(ack.reasonCode, 0x00) << "cycle " << i;
        socket.close();
        this_thread::sleep_for(50ms);
    }

    // One more connect, at the limit of 1: accepted, so the counts balanced exactly.
    TCPSocket last;
    const auto ack = connectAndRead(last, LimitPortA, mqttConnect(4, "after-cycles", true, "user", "secret"));
    ASSERT_TRUE(ack.received);
    EXPECT_EQ(ack.reasonCode, 0x00);

    last.close();
}

} // namespace xmq