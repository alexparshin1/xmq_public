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

#include "base/Topic.h"
#include "common/mqtt/PublishMessage.h"
#include "common/mqtt/PacketReaderMqtt.h"

#include <gtest/gtest.h>

using namespace std;
using namespace xmq;

TEST(PublishMessageTests, borrowedBodySurvivesReceiveBufferReuse)
{
    const auto topicManager = make_shared<TopicManager>();
    mqtt::PublishMessage::TopicCache topicCache;
    mqtt::PacketReaderMqtt reader;

    for (const size_t payloadSize : {4, 200})
    {
        const string expected(payloadSize, 'x');
        vector<uint8_t> wire {0x30};
        const auto bodySize = payloadSize + 3;
        if (bodySize >= 128)
        {
            wire.push_back(static_cast<uint8_t>((bodySize & 127) | 128));
            wire.push_back(static_cast<uint8_t>(bodySize >> 7));
        }
        else
            wire.push_back(static_cast<uint8_t>(bodySize));
        const auto headerSize = wire.size();
        wire.insert(wire.end(), {0, 1, 'a'});
        wire.insert(wire.end(), expected.begin(), expected.end());

        sptk::Buffer buffer(wire.size());
        memcpy(buffer.data(), wire.data(), wire.size());
        buffer.bytes(wire.size());
        bool empty = true;
        size_t offset = 0;
        auto packet = reader.readPacket(buffer, empty, offset, true);
        ASSERT_FALSE(empty);
        ASSERT_EQ(packet.view().body.data(), buffer.data() + headerSize);
        EXPECT_EQ(offset, wire.size());

        const auto header = packet.header<mqtt::FixedHeader>();
        const mqtt::PublishMessage message(topicManager, topicCache, header, std::move(packet),
                                           ProtocolVersion::MqttV311);
        memset(buffer.data(), 0, buffer.bytes());
        EXPECT_EQ(message.payload(), expected);
        const mqtt::PublishMessage copy(message);
        EXPECT_EQ(copy.payload(), expected);
    }
}

TEST(PublishMessageTests, rejectsTopicLengthBeyondPacketInsteadOfReadingPastIt)
{
    const auto topicManager = make_shared<TopicManager>();
    mqtt::PublishMessage::TopicCache topicCache;

    // The topic length says 0x6c74, as happened when an HTTP Upgrade was sent to a plain MQTT
    // listener. Treat it as a malformed PUBLISH instead of passing an invalid string_view into
    // TopicManager's hash table.
    const uint8_t payload[] = {0x6c, 0x74, 'f', 'n', 'A', 'r', 'k'};
    const uint8_t fixedHeader[] = {0x30, static_cast<uint8_t>(sizeof(payload))};
    Packet packet(fixedHeader, sizeof(fixedHeader), payload, sizeof(payload));
    mqtt::FixedHeader header{};
    header.m_type = 3;
    header.m_qos = Qos::Qos0;

    EXPECT_THROW(mqtt::PublishMessage(topicManager, topicCache, header, std::move(packet),
                                      ProtocolVersion::MqttV311), sptk::Exception);
}

TEST(PublishMessageTests, rejectsTruncatedTopicLength)
{
    const auto topicManager = make_shared<TopicManager>();
    mqtt::PublishMessage::TopicCache topicCache;

    const uint8_t fixedHeader[] = {0x30, 1};
    Packet packet(fixedHeader, sizeof(fixedHeader), 1);
    mqtt::FixedHeader header{};
    header.m_type = 3;
    header.m_qos = Qos::Qos0;

    EXPECT_THROW(mqtt::PublishMessage(topicManager, topicCache, header, std::move(packet),
                                      ProtocolVersion::MqttV311), sptk::Exception);
}
