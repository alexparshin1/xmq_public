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

// An AUTH challenge/response completes and the client is admitted; a wrong answer is refused.
//
// Drives the raw socket the way a real client does, packet for packet, because nothing else in the
// suite speaks the AUTH exchange: MqttClient does not carry a challenge, and parsing the broker's
// CONNACK is faster than decoding it. The challenge extension is a fixture - it answers the first
// step with a fixed challenge and only admits the client that sends the matching answer back.

#include "client/MqttClient.h"
#include "common/ConnectMessage.h"
#include "common/GenericProtocols.h"
#include "common/AuthMessage.h"
#include "common/mqtt/MessageWriter.h"
#include "test/ServerTests_Suite.h"

#include <gtest/gtest.h>
#include <sptk5/cnet>

#ifndef _WIN32
#include <netinet/tcp.h>
#endif

using namespace std;
using namespace sptk;
using namespace xmq;

namespace {

constexpr uint8_t authType = 0xF0;
constexpr uint8_t connackType = 0x20;

/// Reads bytes from the socket until the broker has produced a packet whose first byte has the
/// given masked type, or the deadline runs out. Writes the packet into outPacket if one arrives.
bool waitForPacket(TCPSocket& socket, uint8_t maskedType, std::string& outPacket,
                   chrono::milliseconds deadlineMs = 3000ms)
{
    const auto deadline = chrono::steady_clock::now() + deadlineMs;
    Buffer   pending;
    while (chrono::steady_clock::now() < deadline)
    {
        if (!socket.readyToRead(100ms))
        {
            continue;
        }
        Buffer chunk;
        if (socket.read(chunk, 1024) == 0)
        {
            return false; // peer closed
        }
        pending.append(chunk.data(), chunk.bytes());

        size_t offset = 0;
        while (offset < pending.bytes())
        {
            const auto firstByte = static_cast<uint8_t>(pending.data()[offset]);
            const auto masked = firstByte & 0xF0;

            size_t remainingLength = 0;
            size_t multiplier = 1;
            size_t lengthBytes = 0;
            bool   complete = false;
            while (offset + 1 + lengthBytes < pending.bytes())
            {
                const auto lengthByte = static_cast<uint8_t>(pending.data()[offset + 1 + lengthBytes]);
                remainingLength += (lengthByte & 0x7F) * multiplier;
                multiplier *= 128;
                ++lengthBytes;
                if ((lengthByte & 0x80) == 0)
                {
                    complete = true;
                    break;
                }
            }
            if (!complete)
            {
                break; // partial packet; wait for more
            }
            if (offset + 1 + lengthBytes + remainingLength > pending.bytes())
            {
                break; // partial packet; wait for more
            }
            if (masked == maskedType)
            {
                outPacket.assign(reinterpret_cast<const char*>(pending.data() + offset),
                                 1 + lengthBytes + remainingLength);
                return true;
            }
            offset += 1 + lengthBytes + remainingLength;
        }
        if (offset > 0)
        {
            pending.erase(0, offset);
        }
    }
    return false;
}

/// The reason code of a CONNACK packet: after the fixed header byte and the variable-length
/// remaining length, the body is [session present][reason code][properties...].
ReasonCode conackReason(const std::string& packet)
{
    size_t offset = 1;
    while (offset < packet.size() && (packet[offset] & 0x80))
    {
        offset++;
    }
    return offset + 2 < packet.size() ? static_cast<ReasonCode>(packet[offset + 2]) : ReasonCode::ProtocolError;
}

/// Connects over a raw socket and returns it with the packet stream ready. The caller must not
/// close the socket before the test ends.
class ChallengeClient
{
public:
    bool connect(const string& clientId)
    {
        m_socket.open(Host("localhost", ServerTests_Suite::TestTcpPortNumber), Socket::OpenMode::CONNECT, true, 5000ms);
        m_socket.setOption(IPPROTO_TCP, TCP_NODELAY, 1);

        const GenericProtocols protocols(ServerTests_Suite::server()->getTopicManager());
        const auto&            messageWriter = protocols.getProtocol(ProtocolVersion::MqttV5).messageWriter();

        ConnectMessage connectMessage(ConnectCredentials(clientId, "user", "secret"), nullptr,
                                      true, ProtocolVersion::MqttV5);
        const auto properties = std::make_shared<MessageProperties>();
        properties->setProperty(Property::AuthenticationMethod, "test");
        connectMessage.setProperties(properties);

        Buffer buffer;
        messageWriter->writeConnect(buffer, &connectMessage, nullptr);
        m_socket.write(buffer);
        return true;
    }

    bool readPacket(uint8_t maskedType, string& outPacket, chrono::milliseconds deadline = 3000ms)
    {
        return waitForPacket(m_socket, maskedType, outPacket, deadline);
    }

    void sendAuth(const string& data)
    {
        const GenericProtocols protocols(ServerTests_Suite::server()->getTopicManager());
        const auto&            messageWriter = protocols.getProtocol(ProtocolVersion::MqttV5).messageWriter();

        auto authMessage = std::make_shared<AuthMessage>(ReasonCode::ContinueAuthentication);
        authMessage->setAuthenticationMethod("test");
        authMessage->setAuthenticationData(data);

        auto mqttWriter = std::dynamic_pointer_cast<mqtt::MessageWriter>(messageWriter);
        if (!mqttWriter)
        {
            return;
        }
        Buffer buffer;
        mqttWriter->appendAuthToBuffer(buffer, *authMessage);
        m_socket.write(buffer);
    }

    TCPSocket& socket() { return m_socket; }

private:
    TCPSocket m_socket;
};

/// The fixture extension: admits only the client that answers with the matching data.
void writeChallengeFragments(const filesystem::path& fragmentsDirectory)
{
#ifdef XMQ_TEST_CHALLENGE_LIBRARY
    const auto library = filesystem::path(XMQ_TEST_CHALLENGE_LIBRARY).generic_string();
    ofstream file(fragmentsDirectory / "70-challenge-response.conf");
    file << R"({"extensions":[{"name":"challenge-response","library":")" << library
         << R"(","enabled":true,"required":false}]})";
#endif
}

} // namespace

class XMQ_ChallengeResponseTests : public ServerTests_Suite
{
protected:
    void SetUp() override
    {
        ServerTests_Suite::SetUp();
        setExtraExtensionFragments(writeChallengeFragments);
        stopServers();
        createServer(TestTcpPortNumber, TestSslPortNumber, 0, true, "challenge", "user", "secret");
        clearExtraExtensionFragments();
    }

    void TearDown() override
    {
        stopServers();
        ServerTests_Suite::TearDown();
    }
};

#ifdef XMQ_TEST_CHALLENGE_LIBRARY
TEST_F(XMQ_ChallengeResponseTests, ChallengeResponse_CompletesAndClientConnects)
{
    ChallengeClient client;
    ASSERT_TRUE(client.connect("challenge-success"));

    string packet;
    ASSERT_TRUE(client.readPacket(authType, packet, 5000ms)) << "No AUTH packet for a CONNECT that named the method";

    client.sendAuth("correct-answer");
    ASSERT_TRUE(client.readPacket(connackType, packet, 5000ms)) << "No CONNACK after the answer";

    const auto reason = conackReason(packet);
    EXPECT_EQ(ReasonCode::Success, reason) << "CONNACK reason byte does not read as success";
    client.socket().close();
}

TEST_F(XMQ_ChallengeResponseTests, ChallengeResponse_WrongAnswerIsRefused)
{
    ChallengeClient client;
    ASSERT_TRUE(client.connect("challenge-failure"));

    string packet;
    ASSERT_TRUE(client.readPacket(authType, packet, 5000ms)) << "No AUTH packet for a CONNECT that named the method";

    client.sendAuth("wrong-answer");
    ASSERT_TRUE(client.readPacket(connackType, packet, 5000ms)) << "No CONNACK after the answer";

    const auto reason = conackReason(packet);
    EXPECT_NE(ReasonCode::Success, reason);
    client.socket().close();
}
#endif
