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

#include "ServerTests_Suite.h"

#include <sptk5/cnet>

using namespace sptk;
using namespace std;
using namespace std::chrono_literals;

namespace xmq {

namespace {

constexpr uint16_t ProxyTcpPort = ServerTests_Suite::TestTcpPortNumber + 2;

/// An MQTT 3.1.1 CONNECT for the account every test node knows, username and password included.
vector<uint8_t> mqttConnect(const string& clientId)
{
    const string userName = "user";
    const string password = "secret";

    vector<uint8_t> payload;
    const auto appendString = [&payload](const string& text)
    {
        payload.push_back(static_cast<uint8_t>(text.size() >> 8));
        payload.push_back(static_cast<uint8_t>(text.size() & 0xFF));
        payload.insert(payload.end(), text.begin(), text.end());
    };
    appendString(clientId);
    appendString(userName);
    appendString(password);

    vector<uint8_t> packet;
    packet.push_back(0x10); // CONNECT.
    // Remaining length as MQTT's variable-length integer; every test packet is short enough for
    // the one-byte form.
    packet.push_back(static_cast<uint8_t>(10 + payload.size()));
    packet.insert(packet.end(), {0x00, 0x04, 'M', 'Q', 'T', 'T', 0x04, 0xC2, 0x00, 0x3C});
    packet.insert(packet.end(), payload.begin(), payload.end());
    return packet;
}

/// Read exactly size bytes from a socket, returning how many arrived before it closed.
size_t readFully(TCPSocket& socket, uint8_t* buffer, const size_t size)
{
    size_t received = 0;
    // A refused connection reaches the read as a Connection closed throw on Windows
    // (WSAPoll reporting POLLHUP alone) where Linux returns a zero read - to a caller
    // counting how many bytes arrived before the close, both are the same answer.
    try
    {
        while (received < size)
        {
            const auto bytes = socket.read(buffer + received, size - received);
            if (bytes == 0)
            {
                break;
            }
            received += bytes;
        }
    }
    catch (const ConnectionException&)
    {
    }
    return received;
}

} // namespace

/**
 * @brief A listener behind a PROXY-speaking proxy, end to end.
 *
 * The address the proxy advertises has to become the connection's own: the allow list judges it,
 * the session carries it, and the MQTT CONNECT that the proxy pipelined after the header must
 * survive the read of that header.
 */
class ProxyProtocolTests : public ServerTests_Suite
{
protected:
    void SetUp() override
    {
        ServerTests_Suite::SetUp();

        // The node this suite needs is its own: the default one on the standard test ports does
        // not read a header, and every test here starts from a clean listener list.
        stopServers();
    }

    static SServer startProxyServer(const string& whitelist, const string& proxyProtocol = "v1")
    {
        return createServer(ProxyTcpPort, 0, 0, true, "proxy", "user", "secret", LogPriority::Info,
                            true, false,
                            [&whitelist, &proxyProtocol](Settings& settings)
                            {
                                settings.m_connections.m_listener[0].m_proxy_protocol = proxyProtocol;
                                settings.m_connections.m_listener[0].m_whitelist = whitelist;
                            });
    }

    static void openClient(TCPSocket& socket)
    {
        socket.open(Host("localhost", ProxyTcpPort), Socket::OpenMode::CONNECT, true, 3000ms);
    }
};

TEST_F(ProxyProtocolTests, PipelinedHeaderAndConnectAreBothHandled)
{
    // The allow list admits the client the proxy claims, and not the proxy itself: a connection
    // that reaches CONNACK was judged on the advertised address, not on 127.0.0.1.
    startProxyServer("10.1.2.3/32");

    TCPSocket socket;
    openClient(socket);

    // One write: the v1 line and the MQTT CONNECT that follows it in the same segment, exactly as
    // a proxy that does not wait between the header and the relayed bytes sends them.
    const auto connect = mqttConnect("proxy-client");
    vector<uint8_t> wire;
    const string line = "PROXY TCP4 10.1.2.3 127.0.0.1 40000 " + to_string(ProxyTcpPort) + "\r\n";
    wire.insert(wire.end(), line.begin(), line.end());
    wire.insert(wire.end(), connect.begin(), connect.end());
    ASSERT_EQ(socket.write(wire.data(), wire.size()), wire.size());

    uint8_t connAck[4] = {0};
    ASSERT_EQ(readFully(socket, connAck, sizeof(connAck)), sizeof(connAck));
    EXPECT_EQ(connAck[0], 0x20); // CONNACK.
    EXPECT_EQ(connAck[1], 0x02);
    EXPECT_EQ(connAck[3], 0x00); // Accepted.
    socket.close();
}

TEST_F(ProxyProtocolTests, ConnectWithoutTheExpectedHeaderIsRefused)
{
    // The listener expects a v1 line: an MQTT CONNECT arriving first is not a header, and the
    // connection is dropped rather than let through as though it came from the proxy.
    startProxyServer("10.1.2.3/32");

    TCPSocket socket;
    openClient(socket);
    const auto connect = mqttConnect("no-header");
    ASSERT_EQ(socket.write(connect.data(), connect.size()), connect.size());

    uint8_t connAck[4] = {0};
    EXPECT_EQ(readFully(socket, connAck, sizeof(connAck)), 0); // Closed without a CONNACK.
    socket.close();
}

TEST_F(ProxyProtocolTests, AdvertisedClientOutsideTheAllowListIsRefused)
{
    // The allow list admits another address entirely: the header is read and honoured, and the
    // client it names is the one refused.
    startProxyServer("10.9.9.9/32");

    TCPSocket socket;
    openClient(socket);
    const auto connect = mqttConnect("refused-client");
    vector<uint8_t> wire;
    const string line = "PROXY TCP4 10.1.2.3 127.0.0.1 40000 " + to_string(ProxyTcpPort) + "\r\n";
    wire.insert(wire.end(), line.begin(), line.end());
    wire.insert(wire.end(), connect.begin(), connect.end());
    ASSERT_EQ(socket.write(wire.data(), wire.size()), wire.size());

    uint8_t connAck[4] = {0};
    EXPECT_EQ(readFully(socket, connAck, sizeof(connAck)), 0);
    socket.close();
}

} // namespace xmq
