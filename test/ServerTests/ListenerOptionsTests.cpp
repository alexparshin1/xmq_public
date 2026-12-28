/*
 * Per-listener options, end to end: max_qos, use_username_as_clientid,
 * max_topic_alias_broker (broker-created outbound aliases) and socket_domain.
 */

#include "base/AckMessage.h"
#include "base/MessageProperties.h"
#include "client/MqttClient.h"
#include "common/mqtt/VariableLength.h"
#include "test/ServerTests_Suite.h"

#include <sptk5/cnet>

#include <optional>
#include <string>
#include <vector>

#ifndef _WIN32
#include <arpa/inet.h>
#include <cerrno>
#include <fcntl.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>
#endif

using namespace sptk;
using namespace std;
using namespace xmq;
using namespace std::chrono_literals;

namespace xmq {

namespace {

// Below the ephemeral port range: a listener port chosen from that range is grabbed by an
// outgoing connection first, and the server then fails to bind it with "port is already in use".
constexpr uint16_t OptionsPortA = 9201;
constexpr uint16_t OptionsPortB = 9202;
constexpr uint16_t OptionsPortSingle = 9203;
constexpr uint16_t OptionsPortAliasDefault = 9204;
constexpr uint16_t OptionsPortAliasZero = 9205;
constexpr uint16_t OptionsPortAliasCapped = 9206;
constexpr uint16_t OptionsPortAliasClientMax = 9207;
constexpr uint16_t OptionsPortIpv4 = 9208;
constexpr uint16_t OptionsPortIpv6 = 9209;
constexpr uint16_t OptionsPortIpv6PubSub = 9210;
constexpr uint16_t OptionsPortIpv6Policy = 9211;
constexpr uint16_t OptionsPortIpv6Live = 9212;
constexpr uint16_t OptionsPortIpv6Loopback = 9213;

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
    uint8_t         header {0};
    vector<uint8_t> body;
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
        size_t  remaining = 0;
        size_t  multiplier = 1;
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
        size_t          got = 0;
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

vector<uint8_t> mqttConnect(const uint8_t version, const string& clientId, const bool clean,
                            const string& username = "user", const string& password = "secret",
                            const optional<uint16_t> topicAliasMaximum = nullopt)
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
        vector<uint8_t> properties;
        if (topicAliasMaximum.has_value())
        {
            properties.push_back(0x22); // TopicAliasMaximum.
            properties.push_back(static_cast<uint8_t>((*topicAliasMaximum >> 8) & 0xFF));
            properties.push_back(static_cast<uint8_t>(*topicAliasMaximum & 0xFF));
        }
        appendVariableLength(body, properties.size());
        body.insert(body.end(), properties.begin(), properties.end());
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
    packet.push_back(0x10);
    appendVariableLength(packet, body.size());
    packet.insert(packet.end(), body.begin(), body.end());
    return packet;
}

vector<uint8_t> mqttSubscribe(const string& topic, const uint16_t packetId = 1)
{
    vector<uint8_t> body;
    body.push_back(static_cast<uint8_t>(packetId >> 8));
    body.push_back(static_cast<uint8_t>(packetId & 0xFF));
    body.push_back(0x00); // No SUBSCRIBE properties (MQTT 5).
    appendString(body, topic);
    body.push_back(0x00); // QoS 0.

    vector<uint8_t> packet;
    packet.push_back(0x82);
    appendVariableLength(packet, body.size());
    packet.insert(packet.end(), body.begin(), body.end());
    return packet;
}

vector<uint8_t> mqttPublish(const uint8_t version, const string& topic, const string& payload,
                            const uint8_t qos, const uint16_t packetId = 0)
{
    vector<uint8_t> body;
    appendString(body, topic);
    if (qos != 0)
    {
        body.push_back(static_cast<uint8_t>(packetId >> 8));
        body.push_back(static_cast<uint8_t>(packetId & 0xFF));
    }
    if (version == 5)
    {
        body.push_back(0x00); // No PUBLISH properties.
    }
    body.insert(body.end(), payload.begin(), payload.end());

    vector<uint8_t> packet;
    packet.push_back(static_cast<uint8_t>(0x30 | (qos << 1)));
    appendVariableLength(packet, body.size());
    packet.insert(packet.end(), body.begin(), body.end());
    return packet;
}

uint16_t packetIdOf(const Packet& packet)
{
    if (packet.body.size() < 2)
    {
        return 0;
    }
    return static_cast<uint16_t>((packet.body[0] << 8) | packet.body[1]);
}

struct ConnAck
{
    bool   received {false};
    uint8_t reasonCode {0};
    string assignedClientId;
};

ConnAck readConnAck(TCPSocket& socket)
{
    ConnAck result;
    const auto packet = readPacket(socket, 3000ms);
    if (!packet || (packet->header & 0xF0U) != 0x20 || packet->body.size() < 2)
    {
        return result;
    }
    result.received = true;
    result.reasonCode = packet->body[1];
    if (packet->body.size() > 2)
    {
        size_t offset = 2;
        if (const auto propertiesLength = readVariableLength(packet->body, offset); propertiesLength && *propertiesLength > 0)
        {
            MessageProperties properties;
            properties.read(packet->body.data() + offset, *propertiesLength);
            string_view assigned;
            if (properties.getProperty(Property::AssignedClientIdentifier, assigned))
            {
                result.assignedClientId = string(assigned);
            }
        }
    }
    return result;
}

ConnAck connectAndRead(const uint16_t port, const vector<uint8_t>& connect)
{
    TCPSocket socket;
    socket.open(Host("localhost", port), Socket::OpenMode::CONNECT, true, 3000ms);
    EXPECT_EQ(socket.write(connect.data(), connect.size()), connect.size());
    auto ack = readConnAck(socket);
    socket.close();
    return ack;
}

struct RawPublish
{
    string              topic;
    optional<uint16_t>  alias;
    string              payload;
};

optional<RawPublish> parsePublish(const Packet& packet)
{
    if ((packet.header & 0xF0U) != 0x30 || packet.body.size() < 2)
    {
        return nullopt;
    }
    size_t offset = 0;
    const auto topicLength = static_cast<uint16_t>((packet.body[offset] << 8) | packet.body[offset + 1]);
    offset += 2;
    if (offset + topicLength > packet.body.size())
    {
        return nullopt;
    }
    RawPublish result;
    result.topic.assign(reinterpret_cast<const char*>(packet.body.data() + offset), topicLength);
    offset += topicLength;

    const auto qos = (packet.header >> 1) & 0x03;
    if (qos > 0)
    {
        if (offset + 2 > packet.body.size())
        {
            return nullopt;
        }
        offset += 2;
    }
    if (offset >= packet.body.size())
    {
        return nullopt;
    }
    uint8_t* cursor = const_cast<uint8_t*>(packet.body.data() + offset);
    const auto remaining = static_cast<int>(packet.body.size() - offset);
    const auto propertiesLength = static_cast<size_t>(mqtt::VariableLength::read(cursor, remaining));
    const auto propertiesBytesLeft = static_cast<size_t>(packet.body.data() + packet.body.size() - cursor);
    if (propertiesLength > propertiesBytesLeft)
    {
        return nullopt;
    }
    if (propertiesLength > 0)
    {
        MessageProperties properties;
        properties.read(cursor, propertiesLength);
        int64_t alias = 0;
        if (properties.getProperty(Property::TopicAlias, alias))
        {
            result.alias = static_cast<uint16_t>(alias);
        }
    }
    cursor += propertiesLength;
    result.payload.assign(reinterpret_cast<const char*>(cursor),
                          static_cast<size_t>(packet.body.data() + packet.body.size() - cursor));
    return result;
}

optional<RawPublish> readPublish(TCPSocket& socket)
{
    const auto packet = readPacketOfType(socket, 0x30);
    if (!packet)
    {
        return nullopt;
    }
    return parsePublish(*packet);
}

void connectRawSubscriber(TCPSocket& socket, const uint16_t port, const string& clientId,
                          const uint16_t clientTopicAliasMaximum, const string& filter)
{
    socket.open(Host("localhost", port), Socket::OpenMode::CONNECT, true, 3000ms);
    const auto connect = mqttConnect(5, clientId, true, "user", "secret", clientTopicAliasMaximum);
    ASSERT_EQ(socket.write(connect.data(), connect.size()), connect.size());
    const auto ack = readConnAck(socket);
    ASSERT_TRUE(ack.received) << "no CONNACK for raw subscriber " << clientId;
    ASSERT_EQ(static_cast<uint8_t>(ReasonCode::Success), ack.reasonCode);
    const auto subscribe = mqttSubscribe(filter);
    ASSERT_EQ(socket.write(subscribe.data(), subscribe.size()), subscribe.size());
    const auto suback = readPacketOfType(socket, 0x90);
    ASSERT_TRUE(suback.has_value()) << "no SUBACK for raw subscriber " << clientId;
}

#ifndef _WIN32

int connectRawSocket(const int family, const string& address, const uint16_t port, const int timeoutMs = 1000)
{
    const auto fd = ::socket(family, SOCK_STREAM, 0);
    if (fd < 0)
    {
        return -1;
    }
    sockaddr_storage storage {};
    socklen_t        length = 0;
    if (family == AF_INET)
    {
        auto& sockaddr = reinterpret_cast<sockaddr_in&>(storage);
        sockaddr.sin_family = AF_INET;
        sockaddr.sin_port = htons(port);
        if (inet_pton(AF_INET, address.c_str(), &sockaddr.sin_addr) != 1)
        {
            ::close(fd);
            return -1;
        }
        length = sizeof(sockaddr_in);
    }
    else
    {
        auto& sockaddr = reinterpret_cast<sockaddr_in6&>(storage);
        sockaddr.sin6_family = AF_INET6;
        sockaddr.sin6_port = htons(port);
        if (inet_pton(AF_INET6, address.c_str(), &sockaddr.sin6_addr) != 1)
        {
            ::close(fd);
            return -1;
        }
        length = sizeof(sockaddr_in6);
    }

    const auto flags = ::fcntl(fd, F_GETFL, 0);
    ::fcntl(fd, F_SETFL, flags | O_NONBLOCK);
    const auto result = ::connect(fd, reinterpret_cast<const sockaddr*>(&storage), length);
    if (result != 0)
    {
        if (errno != EINPROGRESS)
        {
            ::close(fd);
            return -1;
        }
        pollfd descriptor {fd, POLLOUT, 0};
        if (::poll(&descriptor, 1, timeoutMs) <= 0)
        {
            ::close(fd);
            return -1;
        }
        int error = 0;
        socklen_t errorLength = sizeof(error);
        if (::getsockopt(fd, SOL_SOCKET, SO_ERROR, &error, &errorLength) != 0 || error != 0)
        {
            ::close(fd);
            return -1;
        }
    }
    ::fcntl(fd, F_SETFL, flags);
    return fd;
}

bool sendAll(const int fd, const vector<uint8_t>& data)
{
    size_t sent = 0;
    while (sent < data.size())
    {
        const auto written = ::send(fd, data.data() + sent, data.size() - sent, 0);
        if (written <= 0)
        {
            return false;
        }
        sent += static_cast<size_t>(written);
    }
    return true;
}

bool readExact(const int fd, uint8_t* data, const size_t size, const int timeoutMs = 2000)
{
    size_t received = 0;
    const auto deadline = chrono::steady_clock::now() + chrono::milliseconds(timeoutMs);
    while (received < size && chrono::steady_clock::now() < deadline)
    {
        pollfd descriptor {fd, POLLIN, 0};
        const auto left = chrono::duration_cast<chrono::milliseconds>(deadline - chrono::steady_clock::now()).count();
        if (::poll(&descriptor, 1, left > 0 ? static_cast<int>(left) : 0) <= 0)
        {
            continue;
        }
        const auto got = ::recv(fd, data + received, size - received, 0);
        if (got <= 0)
        {
            return false;
        }
        received += static_cast<size_t>(got);
    }
    return received == size;
}

bool sendConnectAndReadConnAck(const int fd, const string& clientId)
{
    const auto connect = mqttConnect(4, clientId, true, "user", "secret");
    if (!sendAll(fd, connect))
    {
        return false;
    }
    uint8_t response[4] = {};
    return readExact(fd, response, sizeof(response)) && response[0] == 0x20 && response[3] == 0;
}

bool ipv6LoopbackAvailable()
{
    const auto fd = ::socket(AF_INET6, SOCK_STREAM, 0);
    if (fd < 0)
    {
        return false;
    }
    sockaddr_in6 address {};
    address.sin6_family = AF_INET6;
    address.sin6_addr = in6addr_loopback;
    const auto bound = ::bind(fd, reinterpret_cast<const sockaddr*>(&address), sizeof(address)) == 0;
    ::close(fd);
    return bound;
}

/// Open a client connection over IPv6 loopback and hand its descriptor to a TCPSocket, so the
/// existing packet readers can drive an MQTT session over the IPv6 listener.
bool openIpv6Client(TCPSocket& socket, const uint16_t port)
{
    const auto fd = connectRawSocket(AF_INET6, "::1", port);
    if (fd < 0)
    {
        return false;
    }
    socket.attach(fd, false);
    return true;
}

bool connectIpv6Mqtt(TCPSocket& socket, const uint16_t port, const string& clientId)
{
    if (!openIpv6Client(socket, port))
    {
        return false;
    }
    const auto connect = mqttConnect(5, clientId, true, "user", "secret");
    if (socket.write(connect.data(), connect.size()) != connect.size())
    {
        return false;
    }
    const auto ack = readConnAck(socket);
    return ack.received && ack.reasonCode == static_cast<uint8_t>(ReasonCode::Success);
}

#endif

} // namespace

/**
 * Every listener option is resolved by the listener the connection arrived on. The two listeners
 * below are plain MQTT on distinct ports so they are independent; the second listener keeps the
 * global/default values.
 */
class ListenerOptionsTests : public ServerTests_Suite
{
protected:
    void SetUp() override
    {
        ServerTests_Suite::SetUp();
        stopServers();
    }

    static SServer startOptionsServer(const uint16_t portA, const uint16_t portB,
                                      const function<void(Settings&)>& configure = {})
    {
        return createServer(portA, 0, 0, true, "listener-options", "user", "secret",
                            LogPriority::Info, false, false,
                            [portA, portB, &configure](Settings& settings)
                            {
                                settings.m_connections.m_listener[0].m_protocol = "MQTT";
                                settings.m_connections.m_listener[0].m_port = portA;
                                settings.m_connections.m_listener[0].m_bind_ip = "127.0.0.1";
                                settings.m_connections.m_listener[0].m_enable = true;
                                settings.m_connections.m_listener[1].m_protocol = "MQTT";
                                settings.m_connections.m_listener[1].m_port = portB;
                                settings.m_connections.m_listener[1].m_bind_ip = "127.0.0.1";
                                settings.m_connections.m_listener[1].m_enable = portB != 0;
                                if (configure)
                                {
                                    configure(settings);
                                }
                            });
    }

    static shared_ptr<client::MqttClient> connectMqtt(const uint16_t port, const string& clientId)
    {
        auto client = make_shared<client::MqttClient>(logEngine());
        const auto connected = client->connect(Host("127.0.0.1", port),
                                               ConnectCredentials(clientId, "user", "secret"),
                                               {.m_cleanSession = true}, ProtocolVersion::MqttV5);
        EXPECT_EQ(ReasonCode::Success, connected) << "CONNECT failed for " << clientId;
        return client;
    }

    static ReasonCode publishQos2AndReadReason(const uint16_t port, const string& clientId)
    {
        auto client = connectMqtt(port, clientId);
        Semaphore acked;
        ReasonCode reason = ReasonCode::Success;
        client->onAck([&acked, &reason](const SMessage& message)
                      {
                          if (const auto ack = dynamic_pointer_cast<AckMessage>(message);
                              ack && ack->is(Message::Type::PublishReceived))
                          {
                              reason = ack->getReasonCode();
                              acked.post();
                          }
                      });
        client->publish("listener/qos", "payload", Qos::Qos2);
        EXPECT_TRUE(acked.wait_for(2s)) << "no PUBREC for " << clientId;
        client->disconnect();
        return reason;
    }
};

TEST_F(ListenerOptionsTests, MaxQosListenerOverrideAndGlobalInherit)
{
    startOptionsServer(OptionsPortA, OptionsPortB, [](Settings& settings)
    {
        settings.m_connections.m_listener[0].m_max_qos = 1;
        // Listener B leaves max_qos absent and inherits the global value (2 by default).
    });

    EXPECT_EQ(ReasonCode::QosNotSupported, publishQos2AndReadReason(OptionsPortA, "qos-listener-a"));
    EXPECT_EQ(ReasonCode::Success, publishQos2AndReadReason(OptionsPortB, "qos-listener-b"));
}

TEST_F(ListenerOptionsTests, MaxQosListenerCanRaiseGlobalCeilingAndUnsetInheritsRefusal)
{
    startOptionsServer(OptionsPortA, OptionsPortB, [](Settings& settings)
    {
        settings.m_server_limits.m_max_qos = 1;
        settings.m_connections.m_listener[0].m_max_qos = 2;
        // Listener B leaves max_qos absent and inherits the global 1.
    });

    EXPECT_EQ(ReasonCode::Success, publishQos2AndReadReason(OptionsPortA, "qos-raised-a"));
    EXPECT_EQ(ReasonCode::QosNotSupported, publishQos2AndReadReason(OptionsPortB, "qos-inherited-b"));
}

TEST_F(ListenerOptionsTests, UseUsernameAsClientIdListenerOverrideAndInherit)
{
    startOptionsServer(OptionsPortA, OptionsPortB, [](Settings& settings)
    {
        settings.m_connections.m_listener[0].m_allow_zero_length_clientid = true;
        settings.m_connections.m_listener[0].m_use_username_as_clientid = true;
        settings.m_connections.m_listener[1].m_allow_zero_length_clientid = true;
        // Listener B does not set the option; global default is off.
    });

    const auto ackA = connectAndRead(OptionsPortA, mqttConnect(5, "", true));
    ASSERT_TRUE(ackA.received);
    EXPECT_EQ(static_cast<uint8_t>(ReasonCode::Success), ackA.reasonCode);
    EXPECT_EQ("user", ackA.assignedClientId);

    const auto ackB = connectAndRead(OptionsPortB, mqttConnect(5, "", true));
    ASSERT_TRUE(ackB.received);
    EXPECT_EQ(static_cast<uint8_t>(ReasonCode::Success), ackB.reasonCode);
    EXPECT_EQ("auto-", ackB.assignedClientId.substr(0, 5))
        << "the inheriting listener should have generated a client id, got " << ackB.assignedClientId;
}

TEST_F(ListenerOptionsTests, UseUsernameAsClientIdListenerFalseOverridesGlobalTrue)
{
    startOptionsServer(OptionsPortA, OptionsPortB, [](Settings& settings)
    {
        settings.m_server_limits.m_use_username_as_clientid = true;
        settings.m_connections.m_listener[0].m_allow_zero_length_clientid = true;
        settings.m_connections.m_listener[0].m_use_username_as_clientid = false;
        settings.m_connections.m_listener[1].m_allow_zero_length_clientid = true;
        // Listener B inherits the global true.
    });

    const auto ackA = connectAndRead(OptionsPortA, mqttConnect(5, "", true));
    ASSERT_TRUE(ackA.received);
    EXPECT_EQ(static_cast<uint8_t>(ReasonCode::Success), ackA.reasonCode);
    EXPECT_EQ("auto-", ackA.assignedClientId.substr(0, 5));

    const auto ackB = connectAndRead(OptionsPortB, mqttConnect(5, "", true));
    ASSERT_TRUE(ackB.received);
    EXPECT_EQ(static_cast<uint8_t>(ReasonCode::Success), ackB.reasonCode);
    EXPECT_EQ("user", ackB.assignedClientId);
}

TEST_F(ListenerOptionsTests, MaxTopicAliasBrokerHonoursListenerCapAndMapsTopics)
{
    startOptionsServer(OptionsPortAliasCapped, 0, [](Settings& settings)
    {
        settings.m_connections.m_listener[0].m_max_topic_alias_broker = 3;
    });

    TCPSocket subscriber;
    ASSERT_NO_FATAL_FAILURE(connectRawSubscriber(subscriber, OptionsPortAliasCapped,
                                                 "alias-cap-subscriber", 100, "alias/#"));
    auto publisher = connectMqtt(OptionsPortAliasCapped, "alias-cap-publisher");

    vector<RawPublish> received;
    for (int i = 0; i < 4; ++i)
    {
        publisher->publish("alias/t" + to_string(i), "message-" + to_string(i), Qos::Qos0);
        const auto publish = readPublish(subscriber);
        ASSERT_TRUE(publish.has_value()) << "no PUBLISH " << i;
        received.push_back(*publish);
    }

    // First three distinct topics establish aliases 1..3; the fourth cannot get one.
    for (uint16_t i = 0; i < 3; ++i)
    {
        EXPECT_EQ("alias/t" + to_string(i), received[i].topic);
        ASSERT_TRUE(received[i].alias.has_value()) << "missing alias for publish " << i;
        EXPECT_EQ(i + 1, *received[i].alias);
    }
    EXPECT_EQ("alias/t3", received[3].topic);
    EXPECT_FALSE(received[3].alias.has_value());
    EXPECT_EQ("message-3", received[3].payload);

    // A subsequent publish to t1 uses its alias and omits the topic name; the client can map it
    // back to the correct topic from the alias established above.
    publisher->publish("alias/t1", "second-t1", Qos::Qos0);
    const auto repeat = readPublish(subscriber);
    ASSERT_TRUE(repeat.has_value());
    EXPECT_TRUE(repeat->topic.empty());
    ASSERT_TRUE(repeat->alias.has_value());
    EXPECT_EQ(2, *repeat->alias);
    EXPECT_EQ("second-t1", repeat->payload);

    publisher->disconnect();
    subscriber.close();
}

TEST_F(ListenerOptionsTests, MaxTopicAliasBrokerZeroSendsNoAliases)
{
    startOptionsServer(OptionsPortAliasZero, 0, [](Settings& settings)
    {
        settings.m_connections.m_listener[0].m_max_topic_alias_broker = 0;
    });

    TCPSocket subscriber;
    ASSERT_NO_FATAL_FAILURE(connectRawSubscriber(subscriber, OptionsPortAliasZero,
                                                 "alias-zero-subscriber", 100, "alias/#"));
    auto publisher = connectMqtt(OptionsPortAliasZero, "alias-zero-publisher");

    for (int i = 0; i < 2; ++i)
    {
        const auto topic = "alias/zero" + to_string(i);
        publisher->publish(topic, "payload", Qos::Qos0);
        const auto publish = readPublish(subscriber);
        ASSERT_TRUE(publish.has_value());
        EXPECT_EQ(topic, publish->topic);
        EXPECT_FALSE(publish->alias.has_value()) << "alias was sent although the listener cap is 0";
    }

    publisher->disconnect();
    subscriber.close();
}

TEST_F(ListenerOptionsTests, MaxTopicAliasBrokerDefaultsToTen)
{
    startOptionsServer(OptionsPortAliasDefault, 0, [](Settings& settings)
    {
        // No max_topic_alias_broker set: absences uses the Mosquitto default 10.
        (void) settings;
    });

    TCPSocket subscriber;
    ASSERT_NO_FATAL_FAILURE(connectRawSubscriber(subscriber, OptionsPortAliasDefault,
                                                 "alias-default-subscriber", 100, "alias/#"));
    auto publisher = connectMqtt(OptionsPortAliasDefault, "alias-default-publisher");

    uint32_t aliased = 0;
    for (int i = 0; i < 11; ++i)
    {
        publisher->publish("alias/default" + to_string(i), "payload", Qos::Qos0);
        const auto publish = readPublish(subscriber);
        ASSERT_TRUE(publish.has_value()) << "no PUBLISH " << i;
        if (publish->alias.has_value())
        {
            ++aliased;
            EXPECT_FALSE(publish->topic.empty());
        }
        else
        {
            EXPECT_EQ("alias/default" + to_string(i), publish->topic);
        }
    }
    EXPECT_EQ(10U, aliased) << "the default broker alias cap is 10";

    publisher->disconnect();
    subscriber.close();
}

TEST_F(ListenerOptionsTests, MaxTopicAliasBrokerUsesClientMaxWhenLowerThanListenerCap)
{
    startOptionsServer(OptionsPortAliasClientMax, 0, [](Settings& settings)
    {
        settings.m_connections.m_listener[0].m_max_topic_alias_broker = 100;
    });

    TCPSocket subscriber;
    ASSERT_NO_FATAL_FAILURE(connectRawSubscriber(subscriber, OptionsPortAliasClientMax,
                                                 "alias-clientmax-subscriber", 2, "alias/#"));
    auto publisher = connectMqtt(OptionsPortAliasClientMax, "alias-clientmax-publisher");

    vector<RawPublish> received;
    for (int i = 0; i < 3; ++i)
    {
        publisher->publish("alias/client" + to_string(i), "payload", Qos::Qos0);
        const auto publish = readPublish(subscriber);
        ASSERT_TRUE(publish.has_value());
        received.push_back(*publish);
    }
    ASSERT_TRUE(received[0].alias.has_value());
    EXPECT_EQ(1, *received[0].alias);
    ASSERT_TRUE(received[1].alias.has_value());
    EXPECT_EQ(2, *received[1].alias);
    EXPECT_FALSE(received[2].alias.has_value()) << "alias exceeds the client's TopicAliasMaximum";

    publisher->disconnect();
    subscriber.close();
}

#ifndef _WIN32

TEST_F(ListenerOptionsTests, SocketDomainIpv4ListenerAcceptsIpv4AndRejectsIpv6)
{
    startOptionsServer(OptionsPortIpv4, 0, [](Settings& settings)
    {
        settings.m_connections.m_listener[0].m_socket_domain = "ipv4";
        settings.m_connections.m_listener[0].m_bind_ip = "0.0.0.0";
    });

    const auto ipv4 = connectRawSocket(AF_INET, "127.0.0.1", OptionsPortIpv4);
    ASSERT_GE(ipv4, 0) << "the IPv4-only listener did not accept an IPv4 connection";
    EXPECT_TRUE(sendConnectAndReadConnAck(ipv4, "socket-v4-client"));
    ::close(ipv4);

    if (!ipv6LoopbackAvailable())
    {
        GTEST_SKIP() << "IPv6 loopback is not available on this host";
    }
    const auto ipv6 = connectRawSocket(AF_INET6, "::1", OptionsPortIpv4);
    EXPECT_LT(ipv6, 0) << "the IPv4-only listener accepted an IPv6 connection";
    if (ipv6 >= 0)
    {
        ::close(ipv6);
    }
}

TEST_F(ListenerOptionsTests, SocketDomainIpv6ListenerAcceptsIpv6AndRejectsIpv4)
{
    startOptionsServer(OptionsPortIpv6, 0, [](Settings& settings)
    {
        settings.m_connections.m_listener[0].m_socket_domain = "ipv6";
        settings.m_connections.m_listener[0].m_bind_ip = "0.0.0.0";
        settings.m_connections.m_listener[0].m_threads = 2;
    });

    if (!ipv6LoopbackAvailable())
    {
        GTEST_SKIP() << "IPv6 loopback is not available on this host";
    }
    const auto ipv6 = connectRawSocket(AF_INET6, "::1", OptionsPortIpv6);
    ASSERT_GE(ipv6, 0) << "the IPv6-only listener did not accept an IPv6 connection";
    EXPECT_TRUE(sendConnectAndReadConnAck(ipv6, "socket-v6-client"))
        << "the IPv6-only listener did not answer MQTT over IPv6";
    ::close(ipv6);

    const auto ipv4 = connectRawSocket(AF_INET, "127.0.0.1", OptionsPortIpv6);
    EXPECT_LT(ipv4, 0) << "the IPv6-only listener accepted an IPv4 connection";
    if (ipv4 >= 0)
    {
        ::close(ipv4);
    }
}

TEST_F(ListenerOptionsTests, SocketDomainIpv6ListenerServesMqttPubSubEndToEnd)
{
    startOptionsServer(OptionsPortIpv6PubSub, 0, [](Settings& settings)
    {
        settings.m_connections.m_listener[0].m_socket_domain = "ipv6";
        settings.m_connections.m_listener[0].m_bind_ip = "0.0.0.0";
        settings.m_connections.m_listener[0].m_threads = 2;
    });

    if (!ipv6LoopbackAvailable())
    {
        GTEST_SKIP() << "IPv6 loopback is not available on this host";
    }

    TCPSocket subscriber;
    ASSERT_TRUE(connectIpv6Mqtt(subscriber, OptionsPortIpv6PubSub, "ipv6-pubsub-subscriber"))
        << "IPv6 subscriber did not receive CONNACK";
    const auto subscribe = mqttSubscribe("ipv6/listener/#");
    ASSERT_EQ(subscriber.write(subscribe.data(), subscribe.size()), subscribe.size());
    ASSERT_TRUE(readPacketOfType(subscriber, 0x90).has_value()) << "no SUBACK over IPv6";

    TCPSocket publisher;
    ASSERT_TRUE(connectIpv6Mqtt(publisher, OptionsPortIpv6PubSub, "ipv6-pubsub-publisher"))
        << "IPv6 publisher did not receive CONNACK";
    const auto publish = mqttPublish(5, "ipv6/listener/temp", "over ipv6", 0);
    ASSERT_EQ(publisher.write(publish.data(), publish.size()), publish.size());

    const auto delivered = readPublish(subscriber);
    ASSERT_TRUE(delivered.has_value()) << "no PUBLISH delivered over IPv6";
    EXPECT_EQ("ipv6/listener/temp", delivered->topic);
    EXPECT_EQ("over ipv6", delivered->payload);

    subscriber.close();
    publisher.close();
}

TEST_F(ListenerOptionsTests, SocketDomainIpv6ListenerResolvesListenerSecurity)
{
    startOptionsServer(OptionsPortIpv6Policy, 0, [](Settings& settings)
    {
        settings.m_connections.m_listener[0].m_socket_domain = "ipv6";
        settings.m_connections.m_listener[0].m_bind_ip = "0.0.0.0";
        settings.m_connections.m_listener[0].m_max_qos = 1;
        settings.m_connections.m_listener[0].m_allow_zero_length_clientid = true;
        settings.m_connections.m_listener[0].m_use_username_as_clientid = true;
    });

    if (!ipv6LoopbackAvailable())
    {
        GTEST_SKIP() << "IPv6 loopback is not available on this host";
    }

    // A policy field resolved from the IPv6 listener's key: an empty client id gets the username.
    TCPSocket usernameClient;
    ASSERT_TRUE(openIpv6Client(usernameClient, OptionsPortIpv6Policy));
    const auto emptyIdConnect = mqttConnect(5, "", true);
    ASSERT_EQ(usernameClient.write(emptyIdConnect.data(), emptyIdConnect.size()), emptyIdConnect.size());
    const auto ack = readConnAck(usernameClient);
    ASSERT_TRUE(ack.received);
    EXPECT_EQ(static_cast<uint8_t>(ReasonCode::Success), ack.reasonCode);
    EXPECT_EQ("user", ack.assignedClientId);
    usernameClient.close();

    // max_qos is enforced on the IPv6 listener as on an IPv4 listener.
    TCPSocket qosClient;
    ASSERT_TRUE(connectIpv6Mqtt(qosClient, OptionsPortIpv6Policy, "ipv6-qos-client"));
    const auto publishQos2 = mqttPublish(5, "ipv6/qos", "too high", 2, 7);
    ASSERT_EQ(qosClient.write(publishQos2.data(), publishQos2.size()), publishQos2.size());
    const auto pubrec = readPacketOfType(qosClient, 0x50);
    ASSERT_TRUE(pubrec.has_value()) << "no PUBREC over IPv6";
    EXPECT_EQ(7, packetIdOf(*pubrec));
    ASSERT_GE(pubrec->body.size(), 3U);
    EXPECT_EQ(static_cast<uint8_t>(ReasonCode::QosNotSupported), pubrec->body[2]);
    qosClient.close();
}

TEST_F(ListenerOptionsTests, SocketDomainIpv6ListenerCanBeAddedAndRemovedWhileRunning)
{
    startOptionsServer(OptionsPortA, 0);
    if (!ipv6LoopbackAvailable())
    {
        GTEST_SKIP() << "IPv6 loopback is not available on this host";
    }

    ASSERT_NO_THROW(server()->addIpv6Listener(ServerConnection::Type::TCP, "::", OptionsPortIpv6Live, 2));

    TCPSocket first;
    ASSERT_TRUE(connectIpv6Mqtt(first, OptionsPortIpv6Live, "ipv6-live-client"))
        << "a live-added IPv6 listener did not accept an IPv6 connection";
    first.close();

    server()->removeIpv6Listener(OptionsPortIpv6Live);

    const auto removed = connectRawSocket(AF_INET6, "::1", OptionsPortIpv6Live);
    EXPECT_LT(removed, 0) << "a live-removed IPv6 listener still accepts connections";
    if (removed >= 0)
    {
        ::close(removed);
    }

    // Removing the IPv6 listener leaves the existing IPv4 listener serving.
    const auto ipv4 = connectRawSocket(AF_INET, "127.0.0.1", OptionsPortA);
    ASSERT_GE(ipv4, 0) << "the IPv4 listener stopped when the IPv6 listener was removed";
    EXPECT_TRUE(sendConnectAndReadConnAck(ipv4, "ipv4-after-ipv6-remove"));
    ::close(ipv4);
}

TEST_F(ListenerOptionsTests, SocketDomainIpv6ListenerBindsExplicitLoopbackAddress)
{
    startOptionsServer(OptionsPortIpv6Loopback, 0, [](Settings& settings)
    {
        settings.m_connections.m_listener[0].m_socket_domain = "ipv6";
        // An explicit IPv6 bind address must be honoured, not only the :: wildcard.
        settings.m_connections.m_listener[0].m_bind_ip = "::1";
    });

    if (!ipv6LoopbackAvailable())
    {
        GTEST_SKIP() << "IPv6 loopback is not available on this host";
    }

    TCPSocket loopback;
    ASSERT_TRUE(connectIpv6Mqtt(loopback, OptionsPortIpv6Loopback, "ipv6-loopback-client"))
        << "the IPv6 listener bound to ::1 did not accept an IPv6 loopback connection";
    loopback.close();

    const auto ipv4 = connectRawSocket(AF_INET, "127.0.0.1", OptionsPortIpv6Loopback);
    EXPECT_LT(ipv4, 0) << "the IPv6 listener bound to ::1 accepted an IPv4 connection";
    if (ipv4 >= 0)
    {
        ::close(ipv4);
    }
}

TEST_F(ListenerOptionsTests, SocketDomainIpv6ListenerRefusesAPortAlreadyInUse)
{
    startOptionsServer(OptionsPortIpv6, 0, [](Settings& settings)
    {
        settings.m_connections.m_listener[0].m_socket_domain = "ipv6";
        settings.m_connections.m_listener[0].m_bind_ip = "0.0.0.0";
    });
    if (!ipv6LoopbackAvailable())
    {
        GTEST_SKIP() << "IPv6 loopback is not available on this host";
    }

    try
    {
        createServer(OptionsPortIpv6, 0, 0, true, "listener-options-duplicate", "user", "secret",
                     LogPriority::Info, false, false,
                     [](Settings& settings)
                     {
                         settings.m_connections.m_listener[0].m_protocol = "MQTT";
                         settings.m_connections.m_listener[0].m_port = OptionsPortIpv6;
                         settings.m_connections.m_listener[0].m_bind_ip = "0.0.0.0";
                         settings.m_connections.m_listener[0].m_enable = true;
                         settings.m_connections.m_listener[0].m_socket_domain = "ipv6";
                         settings.m_connections.m_listener[1].m_enable = false;
                     });
        FAIL() << "a second broker bound an IPv6 listener port already held by the first";
    }
    catch (const std::exception& exception)
    {
        const string message(exception.what());
        EXPECT_NE(message.find("already in use"), string::npos) << message;
        EXPECT_NE(message.find(to_string(OptionsPortIpv6)), string::npos) << message;
    }
}

#endif

} // namespace xmq
