/*
 * XMQ Message QUEUE
 *
 * server_limits.message_size_limit, end to end over live sockets.
 *
 * The limit is payload-only and separate from max_packet_size: a PUBLISH over the payload limit
 * is not forwarded, retained or stored, but its QoS flow is completed. MQTT 5 QoS 1/2 get
 * ImplementationSpecificError; MQTT 3 completes the acknowledgement without a reason code; QoS 0
 * is dropped without closing the session. Zero means unlimited, and cluster links and bridges
 * are exempt like the other client publish policies.
 */

#include "base/AckMessage.h"
#include "base/MessageProperties.h"
#include "client/MqttClient.h"
#include "common/PublishMessage.h"
#include "common/SubscriptionOptions.h"
#include "test/ServerTests/ServerTests.h"
#include "test/ServerTests_Suite.h"
#include "test/SubscribeAndWait.h"

#include <sptk5/cnet>

#include <algorithm>
#include <chrono>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

using namespace sptk;
using namespace std;
using namespace xmq;
using namespace std::chrono_literals;

namespace xmq {

namespace {

constexpr uint16_t MessageSizeLimitPort = ServerTests_Suite::TestTcpPortNumber + 16;    // 1896
constexpr uint16_t MessageSizeLimitSslPort = ServerTests_Suite::TestSslPortNumber + 16; // 8896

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

struct Packet
{
    uint8_t              header {0};
    vector<uint8_t>      body;
};

optional<uint32_t> readVariableLength(const vector<uint8_t>& data, size_t& offset)
{
    uint32_t value = 0;
    uint32_t multiplier = 1;
    while (offset < data.size())
    {
        const auto byte = data[offset++];
        value += static_cast<uint32_t>(byte & 0x7F) * multiplier;
        if ((byte & 0x80) == 0)
        {
            return value;
        }
        multiplier *= 128;
        if (multiplier > 128 * 128 * 128)
        {
            return nullopt;
        }
    }
    return nullopt;
}

optional<Packet> readPacket(TCPSocket& socket, const chrono::milliseconds timeout)
{
    const auto deadline = chrono::steady_clock::now() + timeout;
    while (chrono::steady_clock::now() < deadline)
    {
        bool ready = false;
        try
        {
            ready = socket.readyToRead(50ms);
        }
        catch (const ConnectionException&)
        {
            return nullopt;
        }
        if (!ready)
        {
            continue;
        }

        uint8_t header = 0;
        if (socket.read(&header, 1) != 1)
        {
            return nullopt;
        }

        size_t remaining = 0;
        size_t multiplier = 1;
        uint8_t byte = 0;
        do
        {
            if (socket.read(&byte, 1) != 1)
            {
                return nullopt;
            }
            remaining += static_cast<size_t>(byte & 0x7F) * multiplier;
            multiplier *= 128;
        } while ((byte & 0x80) != 0);

        vector<uint8_t> body(remaining);
        size_t got = 0;
        while (got < remaining)
        {
            bool bodyReady = false;
            try
            {
                bodyReady = socket.readyToRead(50ms);
            }
            catch (const ConnectionException&)
            {
                return nullopt;
            }
            if (!bodyReady)
            {
                if (chrono::steady_clock::now() >= deadline)
                {
                    return nullopt;
                }
                continue;
            }
            const auto received = socket.read(body.data() + got, remaining - got);
            if (received == 0)
            {
                return nullopt;
            }
            got += static_cast<size_t>(received);
        }
        return Packet {header, std::move(body)};
    }
    return nullopt;
}

optional<Packet> readPacketOfType(TCPSocket& socket, const uint8_t type, const chrono::milliseconds timeout = 3000ms)
{
    const auto deadline = chrono::steady_clock::now() + timeout;
    while (chrono::steady_clock::now() < deadline)
    {
        const auto left = chrono::duration_cast<chrono::milliseconds>(deadline - chrono::steady_clock::now());
        const auto packet = readPacket(socket, left > 100ms ? 100ms : left);
        if (!packet)
        {
            continue;
        }
        if ((packet->header & 0xF0U) == type)
        {
            return packet;
        }
    }
    return nullopt;
}

vector<uint8_t> mqttConnect(const uint8_t version, const string& clientId,
                            const vector<pair<string, string>>& userProperties = {},
                            const uint32_t maxPacketSize = 0)
{
    vector<uint8_t> body;
    appendString(body, "MQTT");
    body.push_back(version);
    body.push_back(0xC2); // Clean start, user name and password.
    body.push_back(0x00); // Keep alive, 60 seconds.
    body.push_back(0x3C);

    if (version == 5)
    {
        vector<uint8_t> properties;
        if (maxPacketSize > 0)
        {
            properties.push_back(0x27); // Maximum Packet Size.
            properties.push_back(static_cast<uint8_t>((maxPacketSize >> 24) & 0xFF));
            properties.push_back(static_cast<uint8_t>((maxPacketSize >> 16) & 0xFF));
            properties.push_back(static_cast<uint8_t>((maxPacketSize >> 8) & 0xFF));
            properties.push_back(static_cast<uint8_t>(maxPacketSize & 0xFF));
        }
        for (const auto& [name, value]: userProperties)
        {
            properties.push_back(0x26); // User Property.
            appendString(properties, name);
            appendString(properties, value);
        }
        appendVariableLength(body, properties.size());
        body.insert(body.end(), properties.begin(), properties.end());
    }

    appendString(body, clientId);
    appendString(body, "user");
    appendString(body, "secret");

    vector<uint8_t> packet;
    packet.push_back(0x10);
    appendVariableLength(packet, body.size());
    packet.insert(packet.end(), body.begin(), body.end());
    return packet;
}

vector<uint8_t> mqttSubscribe(const uint8_t version, const string& topic, const uint16_t packetId = 1,
                              const uint8_t qos = 1)
{
    vector<uint8_t> body;
    body.push_back(static_cast<uint8_t>(packetId >> 8));
    body.push_back(static_cast<uint8_t>(packetId & 0xFF));
    if (version == 5)
    {
        body.push_back(0x00); // No SUBSCRIBE properties.
    }
    appendString(body, topic);
    body.push_back(qos);

    vector<uint8_t> packet;
    packet.push_back(0x82);
    appendVariableLength(packet, body.size());
    packet.insert(packet.end(), body.begin(), body.end());
    return packet;
}

vector<uint8_t> mqttPublish(const uint8_t version, const string& topic, const string& payload,
                            const uint8_t qos, const uint16_t packetId = 1, const bool retain = false,
                            const bool duplicate = false)
{
    vector<uint8_t> body;
    appendString(body, topic);
    if (qos > 0)
    {
        body.push_back(static_cast<uint8_t>(packetId >> 8));
        body.push_back(static_cast<uint8_t>(packetId & 0xFF));
    }
    if (version == 5)
    {
        body.push_back(0x00); // No PUBLISH properties.
    }
    body.insert(body.end(), payload.begin(), payload.end());

    uint8_t first = 0x30;
    if (duplicate)
    {
        first |= 0x08;
    }
    first |= static_cast<uint8_t>(qos << 1);
    if (retain)
    {
        first |= 0x01;
    }

    vector<uint8_t> packet;
    packet.push_back(first);
    appendVariableLength(packet, body.size());
    packet.insert(packet.end(), body.begin(), body.end());
    return packet;
}

vector<uint8_t> mqttPubRel(const uint16_t packetId)
{
    return {0x62, 0x02, static_cast<uint8_t>(packetId >> 8), static_cast<uint8_t>(packetId & 0xFF)};
}

optional<Packet> connectClient(TCPSocket& socket, const uint8_t version, const string& clientId,
                               const vector<pair<string, string>>& userProperties = {},
                               const uint32_t maxPacketSize = 0)
{
    socket.open(Host("localhost", MessageSizeLimitPort), Socket::OpenMode::CONNECT, true, 3000ms);
    const auto connect = mqttConnect(version, clientId, userProperties, maxPacketSize);
    EXPECT_EQ(socket.write(connect.data(), connect.size()), connect.size());
    const auto connack = readPacket(socket, 3000ms);
    EXPECT_TRUE(connack.has_value()) << "no CONNACK for " << clientId;
    if (connack)
    {
        EXPECT_EQ(0x20, connack->header);
        EXPECT_GE(connack->body.size(), 2u);
        if (connack->body.size() >= 2)
        {
            EXPECT_EQ(static_cast<uint8_t>(ReasonCode::Success), connack->body[1])
                << "the broker refused CONNECT for " << clientId;
        }
    }
    return connack;
}

bool subscribeTopic(TCPSocket& socket, const uint8_t version, const string& topic, const uint8_t qos = 1)
{
    const auto subscribe = mqttSubscribe(version, topic, 1, qos);
    EXPECT_EQ(socket.write(subscribe.data(), subscribe.size()), subscribe.size());
    const auto suback = readPacketOfType(socket, 0x90);
    EXPECT_TRUE(suback.has_value()) << "no SUBACK for " << topic;
    return suback.has_value();
}

bool sendPacket(TCPSocket& socket, const vector<uint8_t>& packet)
{
    return socket.write(packet.data(), packet.size()) == packet.size();
}

uint16_t packetIdOf(const Packet& packet)
{
    if (packet.body.size() < 2)
    {
        return 0;
    }
    return static_cast<uint16_t>((packet.body[0] << 8) | packet.body[1]);
}

ReasonCode ackReasonCode(const Packet& packet, const uint8_t version)
{
    if (version != 5 || packet.body.size() < 3)
    {
        return ReasonCode::Success;
    }
    return static_cast<ReasonCode>(packet.body[2]);
}

string publishPayload(const Packet& packet, const uint8_t version)
{
    size_t offset = 0;
    if (packet.body.size() < 2)
    {
        return {};
    }
    const auto topicLength = static_cast<size_t>((packet.body[0] << 8) | packet.body[1]);
    offset = 2 + topicLength;
    const auto qos = static_cast<uint8_t>((packet.header >> 1) & 0x03);
    if (qos > 0)
    {
        offset += 2;
    }
    if (version == 5)
    {
        const auto propertiesLength = readVariableLength(packet.body, offset);
        if (!propertiesLength)
        {
            return {};
        }
        offset += *propertiesLength;
    }
    if (offset > packet.body.size())
    {
        return {};
    }
    return string(reinterpret_cast<const char*>(packet.body.data() + offset), packet.body.size() - offset);
}

bool pingPong(TCPSocket& socket)
{
    const vector<uint8_t> ping {0xC0, 0x00};
    if (!sendPacket(socket, ping))
    {
        return false;
    }
    const auto response = readPacketOfType(socket, 0xD0, 3000ms);
    return response.has_value();
}

optional<int64_t> connectAckIntegerProperty(const Packet& connack, const uint8_t propertyId)
{
    if (connack.body.size() < 3)
    {
        return nullopt;
    }
    size_t offset = 2;
    const auto propertiesLength = readVariableLength(connack.body, offset);
    if (!propertiesLength)
    {
        return nullopt;
    }
    const auto end = std::min(connack.body.size(), offset + *propertiesLength);
    while (offset < end)
    {
        const auto id = connack.body[offset++];
        const auto readInteger = [&](const size_t width) -> optional<int64_t>
        {
            if (offset + width > end)
            {
                return nullopt;
            }
            int64_t value = 0;
            for (size_t i = 0; i < width; ++i)
            {
                value = (value << 8) | connack.body[offset++];
            }
            return value;
        };
        if (id == 0x26)
        {
            for (int part = 0; part < 2; ++part)
            {
                if (offset + 2 > end)
                {
                    return nullopt;
                }
                const auto length = static_cast<size_t>((connack.body[offset] << 8) | connack.body[offset + 1]);
                offset += 2 + length;
            }
            if (offset > end)
            {
                return nullopt;
            }
            continue;
        }
        size_t width = 0;
        switch (id)
        {
            case 0x21:
            case 0x22:
            case 0x13:
                width = 2;
                break;
            case 0x27:
                width = 4;
                break;
            case 0x25:
            case 0x28:
            case 0x29:
            case 0x24:
                width = 1;
                break;
            default:
                return nullopt;
        }
        const auto value = readInteger(width);
        if (!value)
        {
            return nullopt;
        }
        if (id == propertyId)
        {
            return value;
        }
    }
    return nullopt;
}

class MessageSizeLimitTests : public ServerTests_Suite
{
protected:
    void SetUp() override
    {
        ServerTests_Suite::SetUp();
        stopServers();
    }

    static SServer startMessageSizeServer(const int limit, const function<void(Settings&)>& configure = {})
    {
        return createServer(MessageSizeLimitPort, MessageSizeLimitSslPort, 0, true, "message-size-limit",
                            "user", "secret", LogPriority::Info, false, false,
                            [limit, &configure](Settings& settings)
                            {
                                settings.m_connections.m_listener[0].m_protocol = "MQTT";
                                settings.m_connections.m_listener[0].m_port = MessageSizeLimitPort;
                                settings.m_connections.m_listener[0].m_enable = true;
                                settings.m_connections.m_listener[1].m_protocol = "MQTT+SSL";
                                settings.m_connections.m_listener[1].m_port = MessageSizeLimitSslPort;
                                settings.m_connections.m_listener[1].m_enable = true;
                                settings.m_server_limits.m_message_size_limit = limit;
                                if (configure)
                                {
                                    configure(settings);
                                }
                            });
    }

    static void expectNoPublish(TCPSocket& socket, const string& what)
    {
        EXPECT_FALSE(readPacketOfType(socket, 0x30, 300ms).has_value()) << what;
    }
};

TEST_F(MessageSizeLimitTests, BoundaryAcceptsExactLimitAndRejectsOneByteOver)
{
    startMessageSizeServer(8);

    TCPSocket subscriber;
    ASSERT_TRUE(connectClient(subscriber, 5, "msl-boundary-sub"));
    ASSERT_TRUE(subscribeTopic(subscriber, 5, "message-size/boundary"));

    TCPSocket publisher;
    ASSERT_TRUE(connectClient(publisher, 5, "msl-boundary-pub"));

    const string accepted(8, 'A');
    const string rejected(9, 'R');

    ASSERT_TRUE(sendPacket(publisher, mqttPublish(5, "message-size/boundary", accepted, 1, 1)));
    const auto acceptedAck = readPacketOfType(publisher, 0x40);
    ASSERT_TRUE(acceptedAck.has_value()) << "no PUBACK for the exact-limit publication";
    EXPECT_EQ(1, packetIdOf(*acceptedAck));
    EXPECT_EQ(ReasonCode::Success, ackReasonCode(*acceptedAck, 5));

    const auto delivered = readPacketOfType(subscriber, 0x30);
    ASSERT_TRUE(delivered.has_value()) << "the exact-limit publication was not delivered";
    EXPECT_EQ(accepted, publishPayload(*delivered, 5));

    ASSERT_TRUE(sendPacket(publisher, mqttPublish(5, "message-size/boundary", rejected, 1, 2, true)));
    const auto rejectedAck = readPacketOfType(publisher, 0x40);
    ASSERT_TRUE(rejectedAck.has_value()) << "no PUBACK for the over-limit publication";
    EXPECT_EQ(2, packetIdOf(*rejectedAck));
    EXPECT_EQ(ReasonCode::ImplementationSpecificError, ackReasonCode(*rejectedAck, 5));

    expectNoPublish(subscriber, "the over-limit publication was delivered to a subscriber");

    TCPSocket fresh;
    ASSERT_TRUE(connectClient(fresh, 5, "msl-boundary-fresh"));
    ASSERT_TRUE(subscribeTopic(fresh, 5, "message-size/boundary"));
    expectNoPublish(fresh, "the rejected retained publication was stored");

    EXPECT_TRUE(pingPong(publisher)) << "the publisher's session was closed by the refusal";
}

TEST_F(MessageSizeLimitTests, Mqtt5Qos1ReturnsImplementationSpecificError)
{
    startMessageSizeServer(4);

    TCPSocket subscriber;
    ASSERT_TRUE(connectClient(subscriber, 5, "msl-qos1-sub"));
    ASSERT_TRUE(subscribeTopic(subscriber, 5, "message-size/qos1"));

    TCPSocket publisher;
    ASSERT_TRUE(connectClient(publisher, 5, "msl-qos1-pub"));
    ASSERT_TRUE(sendPacket(publisher, mqttPublish(5, "message-size/qos1", string(5, 'Q'), 1, 7, true)));

    const auto ack = readPacketOfType(publisher, 0x40);
    ASSERT_TRUE(ack.has_value()) << "no PUBACK for the over-limit QoS 1 publication";
    EXPECT_EQ(7, packetIdOf(*ack));
    EXPECT_EQ(static_cast<uint8_t>(ReasonCode::ImplementationSpecificError), ack->body.size() >= 3 ? ack->body[2] : 0);
    expectNoPublish(subscriber, "the over-limit QoS 1 publication was delivered or retained");
    EXPECT_TRUE(pingPong(publisher));
}

TEST_F(MessageSizeLimitTests, Mqtt5Qos2ReturnsImplementationSpecificError)
{
    startMessageSizeServer(4);

    TCPSocket subscriber;
    ASSERT_TRUE(connectClient(subscriber, 5, "msl-qos2-sub"));
    ASSERT_TRUE(subscribeTopic(subscriber, 5, "message-size/qos2"));

    TCPSocket publisher;
    ASSERT_TRUE(connectClient(publisher, 5, "msl-qos2-pub"));
    ASSERT_TRUE(sendPacket(publisher, mqttPublish(5, "message-size/qos2", string(5, 'Z'), 2, 9, true)));

    const auto pubrec = readPacketOfType(publisher, 0x50);
    ASSERT_TRUE(pubrec.has_value()) << "no PUBREC for the over-limit QoS 2 publication";
    EXPECT_EQ(9, packetIdOf(*pubrec));
    EXPECT_EQ(static_cast<uint8_t>(ReasonCode::ImplementationSpecificError), pubrec->body.size() >= 3 ? pubrec->body[2] : 0);
    expectNoPublish(subscriber, "the over-limit QoS 2 publication was delivered or retained");
    EXPECT_TRUE(pingPong(publisher));

    TCPSocket fresh;
    ASSERT_TRUE(connectClient(fresh, 5, "msl-qos2-fresh"));
    ASSERT_TRUE(subscribeTopic(fresh, 5, "message-size/qos2"));
    expectNoPublish(fresh, "the rejected QoS 2 retained publication was stored");
}

TEST_F(MessageSizeLimitTests, Mqtt3Qos1AcknowledgesWithoutDelivery)
{
    startMessageSizeServer(4);

    TCPSocket subscriber;
    ASSERT_TRUE(connectClient(subscriber, 5, "msl-v3q1-sub"));
    ASSERT_TRUE(subscribeTopic(subscriber, 5, "message-size/v3q1"));

    TCPSocket publisher;
    ASSERT_TRUE(connectClient(publisher, 4, "msl-v3q1-pub"));

    ASSERT_TRUE(sendPacket(publisher, mqttPublish(4, "message-size/v3q1", string(5, 'X'), 1, 3, true)));
    const auto ack = readPacketOfType(publisher, 0x40);
    ASSERT_TRUE(ack.has_value()) << "no PUBACK for the over-limit MQTT 3 QoS 1 publication";
    EXPECT_EQ(3, packetIdOf(*ack));
    EXPECT_EQ(2u, ack->body.size()) << "an MQTT 3 PUBACK must not carry a reason code";
    expectNoPublish(subscriber, "the over-limit MQTT 3 QoS 1 publication was delivered");
    EXPECT_TRUE(pingPong(publisher)) << "the MQTT 3 publisher's session was closed";

    ASSERT_TRUE(sendPacket(publisher, mqttPublish(4, "message-size/v3q1", string(4, 'Y'), 1, 4)));
    const auto acceptedAck = readPacketOfType(publisher, 0x40);
    ASSERT_TRUE(acceptedAck.has_value());
    EXPECT_EQ(ReasonCode::Success, ackReasonCode(*acceptedAck, 4));
    const auto delivered = readPacketOfType(subscriber, 0x30);
    ASSERT_TRUE(delivered.has_value());
    EXPECT_EQ(string(4, 'Y'), publishPayload(*delivered, 5));
}

TEST_F(MessageSizeLimitTests, Mqtt3Qos2CompletesFlowWithoutDelivery)
{
    startMessageSizeServer(4);

    TCPSocket subscriber;
    ASSERT_TRUE(connectClient(subscriber, 5, "msl-v3q2-sub"));
    ASSERT_TRUE(subscribeTopic(subscriber, 5, "message-size/v3q2"));

    TCPSocket publisher;
    ASSERT_TRUE(connectClient(publisher, 4, "msl-v3q2-pub"));
    ASSERT_TRUE(sendPacket(publisher, mqttPublish(4, "message-size/v3q2", string(5, 'W'), 2, 11, true)));

    const auto pubrec = readPacketOfType(publisher, 0x50);
    ASSERT_TRUE(pubrec.has_value()) << "no PUBREC for the over-limit MQTT 3 QoS 2 publication";
    EXPECT_EQ(11, packetIdOf(*pubrec));
    EXPECT_EQ(2u, pubrec->body.size()) << "an MQTT 3 PUBREC must not carry a reason code";

    ASSERT_TRUE(sendPacket(publisher, mqttPubRel(11)));
    const auto pubcomp = readPacketOfType(publisher, 0x70);
    ASSERT_TRUE(pubcomp.has_value()) << "no PUBCOMP after PUBREL for the rejected QoS 2 publication";
    EXPECT_EQ(11, packetIdOf(*pubcomp));
    expectNoPublish(subscriber, "the over-limit MQTT 3 QoS 2 publication was delivered");
    EXPECT_TRUE(pingPong(publisher));
}

TEST_F(MessageSizeLimitTests, Qos0DropsWithoutClosingTheSession)
{
    startMessageSizeServer(4);

    TCPSocket subscriber;
    ASSERT_TRUE(connectClient(subscriber, 5, "msl-qos0-sub"));
    ASSERT_TRUE(subscribeTopic(subscriber, 5, "message-size/qos0"));

    TCPSocket publisher;
    ASSERT_TRUE(connectClient(publisher, 5, "msl-qos0-pub"));
    ASSERT_TRUE(sendPacket(publisher, mqttPublish(5, "message-size/qos0", string(5, 'O'), 0, 0, true)));
    EXPECT_TRUE(pingPong(publisher)) << "an oversized QoS 0 publication closed the session";
    expectNoPublish(subscriber, "the over-limit QoS 0 publication was delivered");

    TCPSocket fresh;
    ASSERT_TRUE(connectClient(fresh, 5, "msl-qos0-fresh"));
    ASSERT_TRUE(subscribeTopic(fresh, 5, "message-size/qos0"));
    expectNoPublish(fresh, "the rejected QoS 0 retained publication was stored");

    ASSERT_TRUE(sendPacket(publisher, mqttPublish(5, "message-size/qos0", string(4, 'K'), 0)));
    const auto delivered = readPacketOfType(subscriber, 0x30);
    ASSERT_TRUE(delivered.has_value()) << "the session stopped delivering within-limit QoS 0";
    EXPECT_EQ(string(4, 'K'), publishPayload(*delivered, 5));
}

TEST_F(MessageSizeLimitTests, ZeroMeansUnlimited)
{
    startMessageSizeServer(0);

    TCPSocket subscriber;
    ASSERT_TRUE(connectClient(subscriber, 5, "msl-zero-sub"));
    ASSERT_TRUE(subscribeTopic(subscriber, 5, "message-size/unlimited"));

    TCPSocket publisher;
    ASSERT_TRUE(connectClient(publisher, 5, "msl-zero-pub"));
    const string payload(4096, 'U');
    ASSERT_TRUE(sendPacket(publisher, mqttPublish(5, "message-size/unlimited", payload, 1, 1, true)));
    const auto ack = readPacketOfType(publisher, 0x40);
    ASSERT_TRUE(ack.has_value());
    EXPECT_EQ(ReasonCode::Success, ackReasonCode(*ack, 5));

    const auto delivered = readPacketOfType(subscriber, 0x30);
    ASSERT_TRUE(delivered.has_value());
    EXPECT_EQ(payload, publishPayload(*delivered, 5));

    TCPSocket fresh;
    ASSERT_TRUE(connectClient(fresh, 5, "msl-zero-fresh"));
    ASSERT_TRUE(subscribeTopic(fresh, 5, "message-size/unlimited"));
    const auto retained = readPacketOfType(fresh, 0x30);
    ASSERT_TRUE(retained.has_value()) << "the unlimited retained publication was not stored";
    EXPECT_EQ(payload, publishPayload(*retained, 5));
}

TEST_F(MessageSizeLimitTests, MaxPacketSizeStillAppliesIndependently)
{
    startMessageSizeServer(1000, [](Settings& settings)
    {
        settings.m_server_limits.m_max_packet_size = 8192;
    });

    TCPSocket subscriber;
    ASSERT_TRUE(connectClient(subscriber, 5, "msl-maxpacket-sub"));
    ASSERT_TRUE(subscribeTopic(subscriber, 5, "message-size/maxpacket"));

    TCPSocket publisher;
    const auto connack = connectClient(publisher, 5, "msl-maxpacket-pub", {}, 64);
    ASSERT_TRUE(connack.has_value());
    const auto announced = connectAckIntegerProperty(*connack, 0x27);
    ASSERT_TRUE(announced.has_value()) << "CONNACK carried no Maximum Packet Size";
    EXPECT_EQ(8192, *announced) << "server_limits.max_packet_size was overwritten or hidden";

    // This payload is under message_size_limit=1000, but the whole packet is over the client's
    // Maximum Packet Size=64, so the reader still drops it before the payload policy sees it.
    ASSERT_TRUE(sendPacket(publisher, mqttPublish(5, "message-size/maxpacket", string(100, 'M'), 1, 1)));
    EXPECT_FALSE(readPacketOfType(publisher, 0x40, 300ms).has_value())
        << "the oversized packet reached the payload policy instead of being dropped by max packet size";
    expectNoPublish(subscriber, "the packet over max_packet_size was delivered");
    EXPECT_TRUE(pingPong(publisher));

    ASSERT_TRUE(sendPacket(publisher, mqttPublish(5, "message-size/maxpacket", string(10, 'm'), 1, 2)));
    const auto accepted = readPacketOfType(publisher, 0x40);
    ASSERT_TRUE(accepted.has_value());
    EXPECT_EQ(ReasonCode::Success, ackReasonCode(*accepted, 5));
    const auto delivered = readPacketOfType(subscriber, 0x30);
    ASSERT_TRUE(delivered.has_value());
    EXPECT_EQ(string(10, 'm'), publishPayload(*delivered, 5));
}

TEST_F(MessageSizeLimitTests, BridgeOriginIsExempt)
{
    startMessageSizeServer(4);

    TCPSocket subscriber;
    ASSERT_TRUE(connectClient(subscriber, 5, "msl-bridge-sub"));
    ASSERT_TRUE(subscribeTopic(subscriber, 5, "message-size/bridge"));

    TCPSocket bridge;
    ASSERT_TRUE(connectClient(bridge, 5, "msl-bridge-pub", {{"origin-node", "remote-node"}}));
    const string payload(100, 'B');
    ASSERT_TRUE(sendPacket(bridge, mqttPublish(5, "message-size/bridge", payload, 1, 21)));
    const auto ack = readPacketOfType(bridge, 0x40);
    ASSERT_TRUE(ack.has_value());
    EXPECT_EQ(ReasonCode::Success, ackReasonCode(*ack, 5));
    const auto delivered = readPacketOfType(subscriber, 0x30);
    ASSERT_TRUE(delivered.has_value()) << "a bridge-origin publication was refused";
    EXPECT_EQ(payload, publishPayload(*delivered, 5));
    EXPECT_TRUE(pingPong(bridge));
}

TEST_F(MessageSizeLimitTests, ClusterLinkIsExempt)
{
    startMessageSizeServer(4);

    Semaphore received;
    string receivedPayload;
    auto subscriber = make_shared<client::MqttClient>(logEngine());
    subscriber->onMessage([&](const SPublishMessage& message)
    {
        receivedPayload = string(message->payload());
        received.post();
    });
    ASSERT_EQ(ReasonCode::Success,
              subscriber->connect(Host("localhost", MessageSizeLimitPort),
                                  ConnectCredentials("msl-cluster-sub", "user", "secret"),
                                  {.m_cleanSession = true}, ProtocolVersion::MqttV5));
    ASSERT_TRUE(test::subscribeAndWait(subscriber, "message-size/cluster", Qos::Qos1));

    Semaphore acked;
    ReasonCode ackReason = ReasonCode::UnspecifiedError;
    auto publisher = make_shared<client::MqttClient>(logEngine());
    publisher->onAck([&](const SMessage& message)
    {
        if (message->is(Message::Type::PublishAck))
        {
            if (const auto ack = dynamic_pointer_cast<AckMessage>(message))
            {
                ackReason = ack->getReasonCode();
                acked.post();
            }
        }
    });
    ASSERT_EQ(ReasonCode::Success,
              publisher->connect(Host("localhost", MessageSizeLimitSslPort),
                                 ConnectCredentials("msl-cluster-pub", "cluster", "cluster"),
                                 {.m_cleanSession = true}, ProtocolVersion::MqttV5, {}, make_shared<SSLKeys>()));

    const string payload(100, 'C');
    publisher->publish("message-size/cluster", payload, Qos::Qos1);
    ASSERT_TRUE(acked.wait_for(3s)) << "no PUBACK for a cluster link's publication";
    EXPECT_EQ(ReasonCode::Success, ackReason);
    ASSERT_TRUE(received.wait_for(3s)) << "a cluster link's publication was not delivered";
    EXPECT_EQ(payload, receivedPayload);

    publisher->disconnect();
    subscriber->disconnect();
}

} // namespace

} // namespace xmq
