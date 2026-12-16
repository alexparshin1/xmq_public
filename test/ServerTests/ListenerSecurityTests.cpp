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

#include "base/MessageProperties.h"
#include "common/mqtt/VariableLength.h"

#include <set>

#include <sptk5/cnet>

using namespace sptk;
using namespace std;
using namespace std::chrono_literals;

namespace xmq {

namespace {

// Two plain MQTT listeners of this suite's own, clear of the dev broker (1883/11883), the standard
// test ports and the bridge/cluster ports. Both speak MQTT without TLS so a policy can be judged on
// the CONNECT alone, with no handshake in the way.
constexpr uint16_t SecurityPortA = ServerTests_Suite::TestTcpPortNumber + 4; // 1884
constexpr uint16_t SecurityPortB = ServerTests_Suite::TestTcpPortNumber + 5; // 1885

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
/// flag is Clean Session for 3.x and Clean Start for 5. An empty clientId is sent as a zero-length
/// string, which is what the zero-length and assigned-id rules are about.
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

/// What a CONNACK said: the reason code, and the Assigned Client Identifier when it carried one.
struct ConnAck
{
    bool     received {false};
    uint8_t  reasonCode {0};
    bool     sessionPresent {false};
    string   assignedClientId;
};

/// Read one CONNACK. The properties, when present, are parsed with the broker's own reader so the
/// test sees exactly what a client would, rather than a second hand-rolled decoder.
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
    result.sessionPresent = (payload[0] & 1) != 0;
    result.reasonCode = payload[1];

    if (remaining > 2)
    {
        uint8_t* cursor = payload.data() + 2;
        const auto propertiesLength = static_cast<size_t>(mqtt::VariableLength::read(cursor, static_cast<int>(remaining - 2)));
        if (propertiesLength > 0)
        {
            MessageProperties properties;
            properties.read(cursor, propertiesLength);
            string_view assigned;
            if (properties.getProperty(Property::AssignedClientIdentifier, assigned))
            {
                result.assignedClientId = string(assigned);
            }
        }
    }
    return result;
}

} // namespace

/**
 * @brief Per-listener security, end to end over a live socket.
 *
 * Two listeners on one broker: one carries a policy, the other inherits the global setting. Every
 * rule is judged on the port the connection arrived at, and a listener that sets nothing behaves
 * exactly as it did before these fields existed.
 */
class ListenerSecurityTests : public ServerTests_Suite
{
protected:
    void SetUp() override
    {
        ServerTests_Suite::SetUp();
        // This suite needs listeners of its own; the default node on the standard test ports has
        // no security fields and would not exercise them.
        stopServers();
    }

    /// Start a broker with two plain MQTT listeners. The callback sets the security fields on
    /// listener[0] (port A) and listener[1] (port B); listener[1] is switched from MQTT+SSL to MQTT
    /// so both ports speak MQTT without TLS.
    static SServer startSecurityServer(const std::function<void(Settings&)>& configure = {})
    {
        return createServer(SecurityPortA, 0, 0, true, "listener-security", "user", "secret",
                            LogPriority::Info, false, false,
                            [&configure](Settings& settings)
                            {
                                settings.m_connections.m_listener[1].m_protocol = "MQTT";
                                settings.m_connections.m_listener[1].m_port = SecurityPortB;
                                settings.m_connections.m_listener[1].m_enable = true;
                                if (configure)
                                {
                                    configure(settings);
                                }
                            });
    }

    /// Let the whole broker admit anonymous clients, for a test where one listener then forbids them.
    static void allowAnonymousGlobally(Settings& settings)
    {
        settings.m_authentication.m_allow_anonymous = true;
        bool changed = false;
        settings.userManager().loadConfiguration(settings.m_authentication, changed);
    }

    static void openClient(TCPSocket& socket, const uint16_t port)
    {
        socket.open(Host("localhost", port), Socket::OpenMode::CONNECT, true, 3000ms);
    }

    /// Send a CONNECT and read the CONNACK that answers it.
    static ConnAck connectAndRead(const uint16_t port, const vector<uint8_t>& connect)
    {
        TCPSocket socket;
        openClient(socket, port);
        EXPECT_EQ(socket.write(connect.data(), connect.size()), connect.size());
        auto ack = readConnAck(socket);
        socket.close();
        return ack;
    }
};

TEST_F(ListenerSecurityTests, AnonymousRefusedOnlyOnTheListenerThatForbidsIt)
{
    // The global setting admits anonymous clients; listener A overrides it to refuse, listener B
    // inherits it. The same anonymous CONNECT is refused on A and accepted on B.
    startSecurityServer([](Settings& settings)
    {
        allowAnonymousGlobally(settings);
        settings.m_connections.m_listener[0].m_allow_anonymous = false;
    });

    const auto anonymous = mqttConnect(4, "anon-client", true);
    const auto refused = connectAndRead(SecurityPortA, anonymous);
    ASSERT_TRUE(refused.received);
    EXPECT_EQ(refused.reasonCode, 0x04); // Bad username or password (3.1.1).

    const auto accepted = connectAndRead(SecurityPortB, anonymous);
    ASSERT_TRUE(accepted.received);
    EXPECT_EQ(accepted.reasonCode, 0x00);
}

TEST_F(ListenerSecurityTests, AnonymousInheritsTheGlobalRefusal)
{
    // The mirror direction: the global setting refuses anonymous clients (the shipped default), and
    // a listener that sets nothing inherits that refusal on both ports.
    startSecurityServer();

    const auto anonymous = mqttConnect(4, "anon-client", true);
    for (const auto port: {SecurityPortA, SecurityPortB})
    {
        const auto ack = connectAndRead(port, anonymous);
        ASSERT_TRUE(ack.received);
        EXPECT_EQ(ack.reasonCode, 0x04);
    }
}

TEST_F(ListenerSecurityTests, ProtocolVersionsRefuseUnlistedVersion)
{
    // Listener A accepts only 4 and 5; listener B inherits and accepts every version.
    startSecurityServer([](Settings& settings)
    {
        settings.m_connections.m_listener[0].m_protocol_versions = "4,5";
    });

    // MQTT 3.1 is refused on A with the 3.x reason code 0x01, and the connection is closed after.
    const auto refused = connectAndRead(SecurityPortA, mqttConnect(3, "old-client", true, "user", "secret"));
    ASSERT_TRUE(refused.received);
    EXPECT_EQ(refused.reasonCode, 0x01);

    // 3.1.1 and 5 are accepted on A.
    const auto v4 = connectAndRead(SecurityPortA, mqttConnect(4, "v4-client", true, "user", "secret"));
    ASSERT_TRUE(v4.received);
    EXPECT_EQ(v4.reasonCode, 0x00);
    const auto v5 = connectAndRead(SecurityPortA, mqttConnect(5, "v5-client", true, "user", "secret"));
    ASSERT_TRUE(v5.received);
    EXPECT_EQ(v5.reasonCode, 0x00);

    // B inherits: 3.1 is accepted there.
    const auto inherited = connectAndRead(SecurityPortB, mqttConnect(3, "old-client", true, "user", "secret"));
    ASSERT_TRUE(inherited.received);
    EXPECT_EQ(inherited.reasonCode, 0x00);
}

TEST_F(ListenerSecurityTests, ProtocolVersion5RefusedWithV5ReasonCode)
{
    // A listener that accepts only 4 refuses a 5 client with the MQTT 5 reason code 0x84.
    startSecurityServer([](Settings& settings)
    {
        settings.m_connections.m_listener[0].m_protocol_versions = "4";
    });

    const auto ack = connectAndRead(SecurityPortA, mqttConnect(5, "v5-client", true, "user", "secret"));
    ASSERT_TRUE(ack.received);
    EXPECT_EQ(ack.reasonCode, 0x84); // Unsupported protocol version.
}

TEST_F(ListenerSecurityTests, ClientIdPrefixesRestrictNames)
{
    // Listener A admits only ids starting dev- or test-; listener B inherits and admits any id.
    startSecurityServer([](Settings& settings)
    {
        settings.m_connections.m_listener[0].m_clientid_prefixes = "dev-,test-";
    });

    const auto accepted = connectAndRead(SecurityPortA, mqttConnect(4, "dev-1", true, "user", "secret"));
    ASSERT_TRUE(accepted.received);
    EXPECT_EQ(accepted.reasonCode, 0x00);

    const auto refused = connectAndRead(SecurityPortA, mqttConnect(4, "prod-1", true, "user", "secret"));
    ASSERT_TRUE(refused.received);
    EXPECT_EQ(refused.reasonCode, 0x02); // Identifier rejected (3.1.1).

    // The same id is accepted on the inheriting listener.
    const auto inherited = connectAndRead(SecurityPortB, mqttConnect(4, "prod-1", true, "user", "secret"));
    ASSERT_TRUE(inherited.received);
    EXPECT_EQ(inherited.reasonCode, 0x00);
}

TEST_F(ListenerSecurityTests, ZeroLengthClientIdAcceptedWithOption)
{
    // Listener A allows zero-length ids and names them with a prefix of its own. A 3.1.1 client with
    // an empty id and a clean session is accepted, and the session lives under the generated name.
    // An empty id usually comes from an anonymous device, so this listener admits anonymous clients.
    startSecurityServer([](Settings& settings)
    {
        settings.m_connections.m_listener[0].m_allow_anonymous = true;
        settings.m_connections.m_listener[0].m_allow_zero_length_clientid = true;
        settings.m_connections.m_listener[0].m_auto_id_prefix = "gen-";
    });

    const auto ack = connectAndRead(SecurityPortA, mqttConnect(4, "", true));
    ASSERT_TRUE(ack.received);
    EXPECT_EQ(ack.reasonCode, 0x00);
    // 3.1.1 has no CONNACK properties, so the generated name is not carried back to the client.
    EXPECT_TRUE(ack.assignedClientId.empty());

    // The session is registered under a generated id with the listener's prefix and 16 hex characters.
    const auto sessions = server()->getClientSessionManager()->findSessions("gen-", 10);
    ASSERT_EQ(sessions.size(), 1);
    const auto id = sessions[0]->getClientId();
    EXPECT_EQ(id.size(), 4 + 16);
    EXPECT_EQ(id.substr(0, 4), "gen-");
    EXPECT_EQ(id.find_first_not_of("0123456789abcdef", 4), string::npos);
}

TEST_F(ListenerSecurityTests, ZeroLengthClientIdRefusedWithoutOption)
{
    // Without the option, an empty id is refused - today's behaviour, on a listener that sets nothing.
    startSecurityServer();

    const auto ack = connectAndRead(SecurityPortA, mqttConnect(4, "", true));
    ASSERT_TRUE(ack.received);
    EXPECT_EQ(ack.reasonCode, 0x02);
}

TEST_F(ListenerSecurityTests, Mqtt31EmptyClientIdAlwaysRefused)
{
    // MQTT 3.1 requires a non-empty id, even when the listener allows zero-length ids.
    startSecurityServer([](Settings& settings)
    {
        settings.m_connections.m_listener[0].m_allow_zero_length_clientid = true;
    });

    const auto ack = connectAndRead(SecurityPortA, mqttConnect(3, "", true));
    ASSERT_TRUE(ack.received);
    EXPECT_EQ(ack.reasonCode, 0x02);
}

TEST_F(ListenerSecurityTests, Mqtt5AssignedClientIdentifier)
{
    // MQTT 5, empty id, Clean Start=1: the broker assigns a name, accepts the client, and returns the
    // name in the CONNACK as an Assigned Client Identifier. The session is registered under it. The
    // empty id comes from an anonymous device, so this listener admits anonymous clients.
    startSecurityServer([](Settings& settings)
    {
        settings.m_connections.m_listener[0].m_allow_anonymous = true;
        settings.m_connections.m_listener[0].m_allow_zero_length_clientid = true;
    });

    const auto ack = connectAndRead(SecurityPortA, mqttConnect(5, "", true));
    ASSERT_TRUE(ack.received);
    EXPECT_EQ(ack.reasonCode, 0x00);
    ASSERT_FALSE(ack.assignedClientId.empty());
    // The default prefix is "auto-", followed by 16 hex characters from a secure source.
    EXPECT_EQ(ack.assignedClientId.substr(0, 5), "auto-");
    EXPECT_EQ(ack.assignedClientId.size(), 5 + 16);
    EXPECT_EQ(ack.assignedClientId.find_first_not_of("0123456789abcdef", 5), string::npos);

    // The session lives under the assigned name, so a later connect can resume it.
    EXPECT_NE(server()->getClientSession(ack.assignedClientId), nullptr);
}

TEST_F(ListenerSecurityTests, GeneratedClientIdsAreUniqueAndLegal)
{
    // A batch of generated ids from the same broker: every id has the configured prefix and 16
    // lowercase hex characters, and no two connections receive the same id.
    startSecurityServer([](Settings& settings)
    {
        settings.m_connections.m_listener[0].m_allow_anonymous = true;
        settings.m_connections.m_listener[0].m_allow_zero_length_clientid = true;
        settings.m_connections.m_listener[0].m_auto_id_prefix = "gen-";
    });

    const auto connect = mqttConnect(5, "", true);
    std::set<string> ids;
    for (int i = 0; i < 200; ++i)
    {
        const auto ack = connectAndRead(SecurityPortA, connect);
        ASSERT_TRUE(ack.received);
        ASSERT_EQ(ack.reasonCode, 0x00);
        ASSERT_EQ(ack.assignedClientId.substr(0, 4), "gen-");
        ASSERT_EQ(ack.assignedClientId.size(), 4 + 16);
        ASSERT_EQ(ack.assignedClientId.find_first_not_of("0123456789abcdef", 4), string::npos);
        ids.insert(ack.assignedClientId);
    }
    EXPECT_EQ(ids.size(), 200);
}

TEST_F(ListenerSecurityTests, Mqtt5EmptyIdWithUsernameAsClientId)
{
    // With use_username_as_clientid on, the account the client authenticated as is the id assigned
    // to an empty CONNECT. The rest of the zero-length rule is unchanged: the listener must still
    // allow it and the session is still registered under the assigned name.
    startSecurityServer([](Settings& settings)
    {
        settings.m_server_limits.m_use_username_as_clientid = true;
        settings.m_connections.m_listener[0].m_allow_zero_length_clientid = true;
    });

    const auto ack = connectAndRead(SecurityPortA, mqttConnect(5, "", true, "user", "secret"));
    ASSERT_TRUE(ack.received);
    EXPECT_EQ(ack.reasonCode, 0x00);
    EXPECT_EQ(ack.assignedClientId, "user");
    EXPECT_NE(server()->getClientSession("user"), nullptr);
}

TEST_F(ListenerSecurityTests, Mqtt5EmptyIdCleanStartZeroRefused)
{
    // MQTT 5, empty id, Clean Start=0: there is no session to resume without a name, so the client is
    // refused with Client Identifier not valid (0x85), even though zero-length ids are allowed.
    startSecurityServer([](Settings& settings)
    {
        settings.m_connections.m_listener[0].m_allow_zero_length_clientid = true;
    });

    const auto ack = connectAndRead(SecurityPortA, mqttConnect(5, "", false));
    ASSERT_TRUE(ack.received);
    EXPECT_EQ(ack.reasonCode, 0x85);
    EXPECT_TRUE(ack.assignedClientId.empty());
}

TEST_F(ListenerSecurityTests, Mqtt5EmptyIdRefusedWithoutOption)
{
    // The assigned-id feature is opt-in: without allow_zero_length_clientid, an empty id is refused
    // even for MQTT 5 with Clean Start=1, exactly as before the feature existed.
    startSecurityServer();

    const auto ack = connectAndRead(SecurityPortA, mqttConnect(5, "", true));
    ASSERT_TRUE(ack.received);
    EXPECT_EQ(ack.reasonCode, 0x85);
    EXPECT_TRUE(ack.assignedClientId.empty());
}

TEST_F(ListenerSecurityTests, UnsetFieldsBehaveExactlyAsBefore)
{
    // Regression: a broker whose listeners set none of the new fields behaves as it always did.
    // A named client is accepted on both ports, an anonymous one is refused (the global default),
    // an empty id is refused, and every protocol version is accepted.
    startSecurityServer();

    const auto named = connectAndRead(SecurityPortA, mqttConnect(4, "regression-client", true, "user", "secret"));
    ASSERT_TRUE(named.received);
    EXPECT_EQ(named.reasonCode, 0x00);

    const auto namedB = connectAndRead(SecurityPortB, mqttConnect(4, "regression-client", true, "user", "secret"));
    ASSERT_TRUE(namedB.received);
    EXPECT_EQ(namedB.reasonCode, 0x00);

    const auto anonymous = connectAndRead(SecurityPortA, mqttConnect(4, "anon", true));
    ASSERT_TRUE(anonymous.received);
    EXPECT_EQ(anonymous.reasonCode, 0x04);

    const auto emptyId = connectAndRead(SecurityPortA, mqttConnect(4, "", true));
    ASSERT_TRUE(emptyId.received);
    EXPECT_EQ(emptyId.reasonCode, 0x02);

    const auto oldProtocol = connectAndRead(SecurityPortA, mqttConnect(3, "old-client", true, "user", "secret"));
    ASSERT_TRUE(oldProtocol.received);
    EXPECT_EQ(oldProtocol.reasonCode, 0x00);
}

} // namespace xmq
