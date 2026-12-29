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

#include "test/ServerTests_Suite.h"
#include "test/ServerTests/ServerTests.h"
#include "test/TestMqttClient.h"

#include "client/MqttClient.h"
#include "common/PublishMessage.h"
#include "common/SubscriptionOptions.h"

#include <sptk5/cnet>

#ifndef _WIN32
#include <poll.h>
#else
#include <ws2tcpip.h>
#endif

using namespace sptk;
using namespace std;
using namespace xmq;
using namespace xmq::client;
using namespace std::chrono_literals;

namespace xmq {

namespace {

// The suite's own listener, clear of the dev broker (1883) and the duplicate-control suite (1886),
// so a rate policy can be judged on one port without another node's session in the way.
constexpr uint16_t RateLimitControlPort = ServerTests_Suite::TestTcpPortNumber + 7; // 1887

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

/// An MQTT 5 CONNECT with a user name and password, written by hand so the test can hold the
/// socket open and see exactly what the server sends and whether it closes the connection itself.
vector<uint8_t> mqttConnectV5(const string& clientId, const string& username, const string& password)
{
    vector<uint8_t> body;
    appendString(body, "MQTT");
    body.push_back(5); // Protocol version.
    body.push_back(0xC2); // Clean start, user name, password.
    body.push_back(0x00); // Keep alive, 60 seconds.
    body.push_back(0x3C);
    body.push_back(0x00); // No CONNECT properties.
    appendString(body, clientId);
    appendString(body, username);
    appendString(body, password);

    vector<uint8_t> packet;
    packet.push_back(0x10); // CONNECT.
    appendVariableLength(packet, body.size());
    packet.insert(packet.end(), body.begin(), body.end());
    return packet;
}

/// An MQTT 5 QoS 0 PUBLISH. The payload is short and the topic fits a one-byte remaining length.
vector<uint8_t> mqttPublishQos0(const string& topic, const string& payload)
{
    vector<uint8_t> body;
    appendString(body, topic);
    body.push_back(0x00); // No PUBLISH properties.
    body.insert(body.end(), payload.begin(), payload.end());

    vector<uint8_t> packet;
    packet.push_back(0x30); // PUBLISH, QoS 0.
    appendVariableLength(packet, body.size());
    packet.insert(packet.end(), body.begin(), body.end());
    return packet;
}

bool waitForEvents(TCPSocket& socket, const int16_t events, const int timeoutMs)
{
    pollfd descriptor {socket.fd(), events, 0};
#ifdef _WIN32
    return WSAPoll(&descriptor, 1, timeoutMs) > 0;
#else
    return ::poll(&descriptor, 1, timeoutMs) > 0;
#endif
}

bool readExactly(TCPSocket& socket, uint8_t* data, const size_t size, const int timeoutMs = 2000)
{
    size_t     received {0};
    const auto deadline = chrono::steady_clock::now() + chrono::milliseconds(timeoutMs);
    while (received < size)
    {
        const auto left =
            chrono::duration_cast<chrono::milliseconds>(deadline - chrono::steady_clock::now()).count();
        if (left <= 0 || !waitForEvents(socket, POLLIN, static_cast<int>(left)))
        {
            return false;
        }
        const auto got = socket.read(data + received, size - received);
        if (got == 0)
        {
            return false;
        }
        received += got;
    }
    return true;
}

} // namespace

/**
 * @brief The per-client publish rate limit, end to end over a live socket.
 *
 * The default is no limit at all, which is what every release before 1.3 shipped: a burst is
 * delivered in full. Turn the limit on and the same burst is refused past the bucket, however
 * the refusal is actioned.
 */
class RateLimitControlTests : public ServerTests_Suite
{
protected:
    void SetUp() override
    {
        ServerTests_Suite::SetUp();
        stopServers();
    }

    static SServer startRateLimitServer(const std::function<void(Settings&)>& configure = {})
    {
        return createServer(RateLimitControlPort, 0, 0, true, "rate-limit-control", "user", "secret",
                            LogPriority::Info, false, false,
                            [&configure](Settings& settings)
                            {
                                settings.m_connections.m_listener[0].m_protocol = "MQTT";
                                settings.m_connections.m_listener[0].m_port = RateLimitControlPort;
                                settings.m_connections.m_listener[0].m_enable = true;
                                if (configure)
                                {
                                    configure(settings);
                                }
                            });
    }
};

namespace {

auto makePublisher(const string& publisherClientId, const string& topicName)
{
    auto publisher = make_shared<TestMqttClient>(ServerTests_Suite::logEngine(), publisherClientId, true, false,
                                                 ProtocolVersion::MqttV5, SMessageProperties{}, RateLimitControlPort);
    return publisher;
}

} // namespace

TEST_F(RateLimitControlTests, DefaultAllowsBurst)
{
    // The default: a burst of publishes goes through unchanged. The rate limit is off because
    // the configuration never mentions it - not a zero limit that behaves the same as no limit.
    startRateLimitServer();

    const auto [publisherClientId, subscriberClientId, topicName] = XMQ_ServerTests::makeTestNames();
    Semaphore subscribed;
    atomic_size_t received {0};

    auto subscriber = make_shared<TestMqttClient>(ServerTests_Suite::logEngine(), subscriberClientId, true, false,
                                                  ProtocolVersion::MqttV5, SMessageProperties{}, RateLimitControlPort);
    subscriber->onMessage([&received](const SPublishMessage&)
                          {
                              ++received;
                          });
    subscriber->onAck([&subscribed](const SMessage& message)
                      {
                          if (message->is(Message::Type::SubscribeAck))
                          {
                              subscribed.post();
                          }
                      });
    subscriber->subscribe(Destination(MqttClient::getTopic(topicName), SubscriptionOptions(Qos::Qos0)));
    ASSERT_TRUE(subscribed.wait_for(1s));

    const auto publisher = makePublisher(publisherClientId, topicName);
    ASSERT_TRUE(publisher->isConnected());

    const sptk::Buffer payload("burst");
    for (int i = 0; i < 10; ++i)
    {
        publisher->publish(MqttClient::getTopic(topicName), payload, Qos::Qos0, {}, false, false);
    }
    this_thread::sleep_for(600ms);

    EXPECT_EQ(received.load(), 10u) << "the default must not refuse a burst";
    subscriber->disconnect();
    publisher->disconnect();
}

TEST_F(RateLimitControlTests, BurstIsRefusedAndCounted)
{
    // A limit of 3 per second, capacity the same: the first three publishes of a burst get
    // through, the rest are refused - and every refused publish is counted, whichever action
    // the configuration picked.
    startRateLimitServer([](Settings& settings)
    {
        settings.m_server_limits.m_publish_rate_limit = 3;
        settings.m_server_limits.m_publish_rate_action = "silent";
    });

    const auto [publisherClientId, subscriberClientId, topicName] = XMQ_ServerTests::makeTestNames();
    Semaphore subscribed;
    atomic_size_t received {0};

    auto subscriber = make_shared<TestMqttClient>(ServerTests_Suite::logEngine(), subscriberClientId, true, false,
                                                  ProtocolVersion::MqttV5, SMessageProperties{}, RateLimitControlPort);
    subscriber->onMessage([&received](const SPublishMessage&)
                          {
                              ++received;
                          });
    subscriber->onAck([&subscribed](const SMessage& message)
                      {
                          if (message->is(Message::Type::SubscribeAck))
                          {
                              subscribed.post();
                          }
                      });
    subscriber->subscribe(Destination(MqttClient::getTopic(topicName), SubscriptionOptions(Qos::Qos0)));
    ASSERT_TRUE(subscribed.wait_for(1s));

    const auto publisher = makePublisher(publisherClientId, topicName);
    ASSERT_TRUE(publisher->isConnected());

    const auto* statistics = server("rate-limit-control")->systemStatistics();
    const auto  initial = statistics->getValue(SystemStatistics::SysTopicKind::BrokerMessagesRateLimited);

    const sptk::Buffer payload("burst");
    for (int i = 0; i < 10; ++i)
    {
        publisher->publish(MqttClient::getTopic(topicName), payload, Qos::Qos0, {}, false, false);
    }
    this_thread::sleep_for(600ms);

    EXPECT_LE(received.load(), 4u) << "more than the bucket's capacity was delivered";
    EXPECT_GE(received.load(), 1u) << "no publish of the burst got through";

    auto rateLimited = statistics->getValue(SystemStatistics::SysTopicKind::BrokerMessagesRateLimited);
    const auto  deadline = chrono::steady_clock::now() + 5s;
    while (rateLimited - initial < 1 && chrono::steady_clock::now() < deadline)
    {
        this_thread::sleep_for(20ms);
        rateLimited = statistics->getValue(SystemStatistics::SysTopicKind::BrokerMessagesRateLimited);
    }
    EXPECT_GE(rateLimited - initial, 1u) << "the refused publish was not counted";
    subscriber->disconnect();
    publisher->disconnect();
}

TEST_F(RateLimitControlTests, DisconnectActionClosesTheSession)
{
    // The disconnect action: a burst past the limit closes the connection rather than dropping
    // the publish. A raw socket is used on purpose - a client library may well close the socket
    // itself on DISCONNECT, which would hide a server that only sends the packet and keeps the
    // session. Here the test proves the server sends DISCONNECT with the "quota exceeded" reason
    // and then closes the connection itself; the client never closes it.
    startRateLimitServer([](Settings& settings)
    {
        settings.m_server_limits.m_publish_rate_limit = 2;
        settings.m_server_limits.m_publish_rate_action = "disconnect";
    });

    const auto [publisherClientId, subscriberClientId, topicName] = XMQ_ServerTests::makeTestNames();

    TCPSocket publisher;
    publisher.open(Host("localhost", RateLimitControlPort), Socket::OpenMode::CONNECT, true, 3000ms);

    const auto connect = mqttConnectV5(publisherClientId, "user", "secret");
    EXPECT_EQ(publisher.write(connect.data(), connect.size()), connect.size());

    // CONNACK for MQTT 5: fixed header, remaining length, acknowledge flags, reason code,
    // properties. The property block is the server's, so it is read to its declared length
    // rather than assumed away.
    uint8_t connackHeader[2] = {};
    ASSERT_TRUE(readExactly(publisher, connackHeader, sizeof(connackHeader))) << "no CONNACK from the server";
    EXPECT_EQ(connackHeader[0], 0x20);
    vector<uint8_t> connackBody(connackHeader[1]);
    ASSERT_TRUE(readExactly(publisher, connackBody.data(), connackBody.size())) << "truncated CONNACK";
    ASSERT_GE(connackBody.size(), 2u);
    EXPECT_EQ(connackBody[1], static_cast<uint8_t>(ReasonCode::Success));
    this_thread::sleep_for(200ms);

    const auto* statistics = server("rate-limit-control")->systemStatistics();
    const auto  initial = statistics->getValue(SystemStatistics::SysTopicKind::BrokerMessagesRateLimited);

    const auto           publish = mqttPublishQos0(topicName, "burst");
    vector<uint8_t>      burst;
    for (int i = 0; i < 6; ++i)
    {
        burst.insert(burst.end(), publish.begin(), publish.end());
    }
    EXPECT_EQ(publisher.write(burst.data(), burst.size()), burst.size());

    // The server's DISCONNECT: fixed header 0xE0 and the frame's declared remaining length; the
    // first byte of the body is the reason code.
    uint8_t disconnectHeader[2] = {};
    ASSERT_TRUE(readExactly(publisher, disconnectHeader, sizeof(disconnectHeader))) << "the server sent no DISCONNECT";
    EXPECT_EQ(disconnectHeader[0], 0xE0);
    vector<uint8_t> disconnectBody(disconnectHeader[1]);
    ASSERT_TRUE(readExactly(publisher, disconnectBody.data(), disconnectBody.size())) << "truncated DISCONNECT";
    ASSERT_GE(disconnectBody.size(), 1u);
    EXPECT_EQ(disconnectBody[0], static_cast<uint8_t>(ReasonCode::QuotaExceeded));

    // And the connection is closed by the server, without the client doing anything.
    const bool closed = waitForEvents(publisher, POLLIN, 2000);
    uint8_t    trailing = 0;
    EXPECT_TRUE(closed) << "the server left the connection open after DISCONNECT";
    if (closed)
    {
        EXPECT_EQ(publisher.read(&trailing, 1), 0u) << "the server sent data after DISCONNECT instead of closing";
    }
    publisher.close();

    auto rateLimited = statistics->getValue(SystemStatistics::SysTopicKind::BrokerMessagesRateLimited);
    const auto deadline = chrono::steady_clock::now() + 5s;
    while (rateLimited - initial < 1 && chrono::steady_clock::now() < deadline)
    {
        this_thread::sleep_for(20ms);
        rateLimited = statistics->getValue(SystemStatistics::SysTopicKind::BrokerMessagesRateLimited);
    }
    EXPECT_GE(rateLimited - initial, 1u) << "the refused publish was not counted";
}

} // namespace xmq
