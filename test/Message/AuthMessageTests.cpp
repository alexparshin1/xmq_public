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

#include "common/AuthMessage.h"
#include "common/GenericProtocols.h"
#include "common/Packet.h"
#include "common/PacketReader.h"
#include "common/mqtt/PacketReaderMqtt.h"
#include "base/ProtocolException.h"
#include "client/Session.h"
#include "common/mqtt/MessageReader.h"
#include "common/mqtt/MessageWriter.h"
#include <gtest/gtest.h>

using namespace std;
using namespace sptk;
using namespace xmq;

/**
 * @brief The reason codes MQTT 5 table 3-11 allows in the AUTH packet, and their strings.
 * The broker relies on toString(ReasonCode::ContinueAuthentication) in the re-auth path.
 */
TEST(XMQ_Message, AuthMessage_ReasonCodes)
{
    EXPECT_EQ(static_cast<uint8_t>(ReasonCode::ContinueAuthentication), 0x18);
    EXPECT_EQ(static_cast<uint8_t>(ReasonCode::ReAuthenticate), 0x19);
    EXPECT_EQ(toString(ReasonCode::ContinueAuthentication), "Continue authentication");
    EXPECT_EQ(toString(ReasonCode::ReAuthenticate), "Re-authenticate");
}

/**
 * @brief An AUTH packet round-trips through the MQTT 5 writer and reader, reason code and
 *        properties intact, and the frame is a bare 0xF0 header with flag bits zeroed.
 */
TEST(XMQ_Message, AuthMessage_RoundTrip_WithProperties)
{
    const auto topicManager = make_shared<TopicManager>();
    GenericProtocols protocols(topicManager);
    const auto& writer = protocols.getProtocol(ProtocolVersion::MqttV5).messageWriter();
    const auto& reader = protocols.getProtocol(ProtocolVersion::MqttV5).messageReader();

    auto authMessage = make_shared<AuthMessage>(ReasonCode::ContinueAuthentication);
    authMessage->setAuthenticationMethod("mqtt5-auth-test");
    authMessage->setAuthenticationData("payload-0123456789");

    Buffer messageBuffer;
    const MessageFlags flags(Qos::Qos0, false, false);
    EXPECT_TRUE(writer->appendMessageToBuffer(messageBuffer, *authMessage, flags, 0, 0, {}, 1024));

    // The wire shape: 0xF0 fixed header, remaining length, reason code byte, properties block.
    ASSERT_EQ(messageBuffer[0], 0xF0);
    const auto remainingLength = messageBuffer[1] & 0x7F;
    ASSERT_GT(remainingLength, 0);
    EXPECT_EQ(messageBuffer[2], 0x18);

    xmq::mqtt::PacketReaderMqtt packetReader;
    bool empty = false;
    size_t offset = 0;
    Packet packet = packetReader.readPacket(messageBuffer, empty, offset);
    ASSERT_FALSE(empty);

    client::Session session(nullptr, nullptr, nullptr);
    auto parsed = reader->readMessage(std::move(packet), session, LatencyTrace::now());
    ASSERT_TRUE(parsed);
    EXPECT_EQ(parsed->type(), Message::Type::Auth);

    auto* parsedAuth = dynamic_cast<AuthMessage*>(parsed.get());
    ASSERT_TRUE(parsedAuth);
    EXPECT_EQ(parsedAuth->getReasonCode(), ReasonCode::ContinueAuthentication);
    EXPECT_EQ(parsedAuth->getAuthenticationMethod(), "mqtt5-auth-test");
    EXPECT_EQ(parsedAuth->getAuthenticationData(), "payload-0123456789");
}

/**
 * @brief An AUTH packet with no properties still parses: the reason code and a zero-length
 *        properties block. This is the shape the broker sends to open the exchange.
 *        Any other compatibility claim is NOT made: the broker never writes 0x18/0x19
 *        in a CONNACK - those codes only appear in the AUTH packet.
 */
TEST(XMQ_Message, AuthMessage_RoundTrip_WithoutProperties)
{
    const auto topicManager = make_shared<TopicManager>();
    GenericProtocols protocols(topicManager);
    const auto& writer = protocols.getProtocol(ProtocolVersion::MqttV5).messageWriter();
    const auto& reader = protocols.getProtocol(ProtocolVersion::MqttV5).messageReader();

    auto authMessage = make_shared<AuthMessage>(ReasonCode::ContinueAuthentication);

    Buffer messageBuffer;
    const MessageFlags flags(Qos::Qos0, false, false);
    EXPECT_TRUE(writer->appendMessageToBuffer(messageBuffer, *authMessage, flags, 0, 0, {}, 1024));
    EXPECT_EQ(messageBuffer[0], 0xF0);
    EXPECT_EQ(messageBuffer[2], 0x18);

    xmq::mqtt::PacketReaderMqtt packetReader;
    bool empty = false;
    size_t offset = 0;
    Packet packet = packetReader.readPacket(messageBuffer, empty, offset);
    ASSERT_FALSE(empty);

    client::Session session(nullptr, nullptr, nullptr);
    auto parsed = reader->readMessage(std::move(packet), session, LatencyTrace::now());
    ASSERT_TRUE(parsed);

    auto* parsedAuth = dynamic_cast<AuthMessage*>(parsed.get());
    ASSERT_TRUE(parsedAuth);
    EXPECT_EQ(parsedAuth->getReasonCode(), ReasonCode::ContinueAuthentication);
    EXPECT_EQ(parsedAuth->getAuthenticationMethod(), "");
    EXPECT_EQ(parsedAuth->getAuthenticationData(), "");
}

/**
 * @brief An AUTH packet with an unknown reason code is rejected.
 */
TEST(XMQ_Message, AuthMessage_RejectsUnknownReasonCode)
{
    const auto topicManager = make_shared<TopicManager>();
    GenericProtocols protocols(topicManager);
    const auto& reader = protocols.getProtocol(ProtocolVersion::MqttV5).messageReader();

    // Hand-build a 0xF0 frame: reason code 0x99 (unknown), empty properties block.
    vector<uint8_t> wire {0xF0, 0x02, 0x99, 0x00};

    xmq::mqtt::PacketReaderMqtt packetReader;
    Buffer buffer;
    buffer.append(wire.data(), wire.size());
    bool empty = false;
    size_t offset = 0;
    Packet packet = packetReader.readPacket(buffer, empty, offset);
    ASSERT_FALSE(empty);

    client::Session session(nullptr, nullptr, nullptr);
    EXPECT_THROW(reader->readMessage(std::move(packet), session, LatencyTrace::now()), ProtocolException);
}
