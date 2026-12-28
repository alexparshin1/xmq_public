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

#include "test/ServerTests_Suite.h"
#include "test/ServerTests/ServerTests.h"
#include "test/TestMqttClient.h"

#include "client/MqttClient.h"
#include "common/PublishMessage.h"
#include "common/SubscriptionOptions.h"

#include <sptk5/cnet>

using namespace sptk;
using namespace std;
using namespace xmq;
using namespace xmq::client;
using namespace std::chrono_literals;

namespace xmq {

namespace {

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

// The suite's own listener, clear of the dev broker (1883) and the standard test ports, so a
// policy can be judged on one port without another node's session in the way. Plain MQTT, no TLS.
// 1886 is also where the test configuration points its bridges, but this suite runs with bridges
// switched off, as every suite that is not about bridges does.
constexpr uint16_t DuplicateControlPort = ServerTests_Suite::TestTcpPortNumber + 6; // 1886

/// Read one CONNACK's return code over a live socket, as the listener-security tests do: a raw
/// packet in, the answer byte out, no second hand-rolled decoder in between.
uint8_t readConnAckReasonCode(TCPSocket& socket)
{
    uint8_t header = 0;
    if (socket.read(&header, 1) != 1 || header != 0x20)
    {
        return 0xFF; // No CONNACK at all.
    }

    size_t remaining = 0;
    size_t multiplier = 1;
    for (int i = 0; i < 4; ++i)
    {
        uint8_t byte = 0;
        if (socket.read(&byte, 1) != 1)
        {
            return 0xFF;
        }
        remaining += (byte & 0x7F) * multiplier;
        multiplier *= 128;
        if ((byte & 0x80) == 0)
        {
            break;
        }
    }

    vector<uint8_t> payload(remaining);
    if (remaining > 0 && socket.read(payload.data(), remaining) != remaining)
    {
        return 0xFF;
    }
    return remaining >= 2 ? payload[1] : 0xFF;
}

/// A CONNECT packet for the given version, written by hand so a test can send exactly the bytes it
/// means to - including a client id that is already in use, which no client library will send
/// twice on purpose.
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

} // namespace

/**
 * @brief Duplicate-message control and the duplicate client id policy, end to end over a live
 * socket.
 *
 * Both settings live in server_limits and are read per message and per CONNECT, so a node can be
 * turned on for one and off for the other without a restart. The default - both true - is the
 * behaviour that shipped before the settings existed, and every test here runs it first to prove
 * the default did not change anything.
 */
class DuplicateMessageControlTests : public ServerTests_Suite
{
protected:
    void SetUp() override
    {
        ServerTests_Suite::SetUp();
        // This suite needs a listener of its own; the default node's sessions are shared with
        // other suites of the run and a takeover there would belong to somebody else's test.
        stopServers();
    }

    /// Start a broker with one plain MQTT listener on this suite's port. The callback sets the
    /// two policy flags; it runs before the broker comes up, so the flags are in force from the
    /// first CONNECT.
    static SServer startDuplicateControlServer(const std::function<void(Settings&)>& configure = {})
    {
        return createServer(DuplicateControlPort, 0, 0, true, "duplicate-control", "user", "secret",
                            LogPriority::Info, false, false,
                            [&configure](Settings& settings)
                            {
                                settings.m_connections.m_listener[0].m_protocol = "MQTT";
                                settings.m_connections.m_listener[0].m_port = DuplicateControlPort;
                                settings.m_connections.m_listener[0].m_enable = true;
                                if (configure)
                                {
                                    configure(settings);
                                }
                            });
    }
};

// ---------------------------------------------------------------------------
// Duplicate client id policy
// ---------------------------------------------------------------------------

TEST_F(DuplicateMessageControlTests, DefaultAllowsTakeover)
{
    // The default: a second connection for a live client id takes the session over, exactly as it
    // did before the setting existed. The first client is disconnected, the second is accepted.
    startDuplicateControlServer();

    TCPSocket first;
    first.open(Host("localhost", DuplicateControlPort), Socket::OpenMode::CONNECT, true, 3000ms);
    const auto connect = mqttConnect(5, "takeover-probe", true, "user", "secret");
    EXPECT_EQ(first.write(connect.data(), connect.size()), connect.size());
    EXPECT_EQ(readConnAckReasonCode(first), static_cast<uint8_t>(ReasonCode::Success));

    // Let the session settle: the first CONNECT has to have been processed before a second one for
    // the same id means anything. Without the wait the second can arrive while the broker is still
    // reading the first, and "duplicate" then tests nothing.
    this_thread::sleep_for(200ms);

    // The second connection for the same id. With the default it is accepted - the takeover
    // closes the first client's connection, which is what a reader of this socket will see.
    uint8_t secondReason = 0xFF;
    {
        TCPSocket second;
        second.open(Host("localhost", DuplicateControlPort), Socket::OpenMode::CONNECT, true, 3000ms);
        EXPECT_EQ(second.write(connect.data(), connect.size()), connect.size());
        secondReason = readConnAckReasonCode(second);
        second.close();
    }
    EXPECT_EQ(secondReason, static_cast<uint8_t>(ReasonCode::Success));

    // The first client's connection is closed by the takeover.
    uint8_t byte = 0;
    EXPECT_EQ(first.read(&byte, 1), 0);
    first.close();
}

TEST_F(DuplicateMessageControlTests, RefusesDuplicateClientIdWhenOff)
{
    startDuplicateControlServer([](Settings& settings)
    {
        settings.m_server_limits.m_allow_duplicate_clientids = false;
    });

    TCPSocket first;
    first.open(Host("localhost", DuplicateControlPort), Socket::OpenMode::CONNECT, true, 3000ms);
    const auto connect = mqttConnect(5, "no-takeover-probe", true, "user", "secret");
    EXPECT_EQ(first.write(connect.data(), connect.size()), connect.size());
    EXPECT_EQ(readConnAckReasonCode(first), static_cast<uint8_t>(ReasonCode::Success));

    // Let the session settle before the second connection for the same id means anything.
    this_thread::sleep_for(200ms);

    // The second connection for the same live id is refused with "Identifier rejected", and the
    // first client keeps its connection - the refusal leaves the running session alone.
    uint8_t secondReason = 0xFF;
    {
        TCPSocket second;
        second.open(Host("localhost", DuplicateControlPort), Socket::OpenMode::CONNECT, true, 3000ms);
        EXPECT_EQ(second.write(connect.data(), connect.size()), connect.size());
        secondReason = readConnAckReasonCode(second);
        second.close();
    }
    EXPECT_EQ(secondReason, static_cast<uint8_t>(ReasonCode::IdentifierRejected));

    // The first client is still connected. Proved by asking it a question only a live session
    // answers: a PINGREQ goes out and its PINGRESP comes back. A plain read of a silent idle
    // connection proves nothing - it blocks until the keep-alive closes it, and then "no byte"
    // looks the same as "still open".
    const uint8_t pingreq[2] = {0xC0, 0x00};
    EXPECT_EQ(first.write(pingreq, sizeof(pingreq)), sizeof(pingreq));
    uint8_t pingresp[2] = {0, 0};
    EXPECT_EQ(first.read(pingresp, 2), 2u) << "the first client was disconnected by the refusal";
    EXPECT_EQ(pingresp[0], 0xD0) << "expected a PINGRESP from the still-running session";
    first.close();
}

TEST_F(DuplicateMessageControlTests, RefusalComesAfterAuthentication)
{
    // Whether a client id is in use is not something an unauthenticated caller is told. A duplicate
    // connection that cannot prove who it is hears the authentication refusal, not the duplicate
    // one, and the running session is left alone either way.
    startDuplicateControlServer([](Settings& settings)
    {
        settings.m_server_limits.m_allow_duplicate_clientids = false;
    });

    TCPSocket first;
    first.open(Host("localhost", DuplicateControlPort), Socket::OpenMode::CONNECT, true, 3000ms);
    const auto connect = mqttConnect(5, "auth-probe", true, "user", "secret");
    EXPECT_EQ(first.write(connect.data(), connect.size()), connect.size());
    EXPECT_EQ(readConnAckReasonCode(first), static_cast<uint8_t>(ReasonCode::Success));

    this_thread::sleep_for(200ms);

    {
        TCPSocket second;
        second.open(Host("localhost", DuplicateControlPort), Socket::OpenMode::CONNECT, true, 3000ms);
        const auto wrongPassword = mqttConnect(5, "auth-probe", true, "user", "wrong");
        EXPECT_EQ(second.write(wrongPassword.data(), wrongPassword.size()), wrongPassword.size());
        EXPECT_EQ(readConnAckReasonCode(second), static_cast<uint8_t>(ReasonCode::AuthenticationFailed))
            << "a duplicate id must not be disclosed to a caller that failed to authenticate";
        second.close();
    }

    // The same duplicate with the right credentials is refused as a duplicate, which proves the
    // answer above was about the password and not about a policy that never fired.
    {
        TCPSocket third;
        third.open(Host("localhost", DuplicateControlPort), Socket::OpenMode::CONNECT, true, 3000ms);
        EXPECT_EQ(third.write(connect.data(), connect.size()), connect.size());
        EXPECT_EQ(readConnAckReasonCode(third), static_cast<uint8_t>(ReasonCode::IdentifierRejected));
        third.close();
    }

    const uint8_t pingreq[2] = {0xC0, 0x00};
    EXPECT_EQ(first.write(pingreq, sizeof(pingreq)), sizeof(pingreq));
    uint8_t pingresp[2] = {0, 0};
    EXPECT_EQ(first.read(pingresp, 2), 2u) << "the first client was disconnected by the refusals";
    first.close();
}

TEST_F(DuplicateMessageControlTests, RefusesDuplicateClientIdOnMqtt311)
{
    startDuplicateControlServer([](Settings& settings)
    {
        settings.m_server_limits.m_allow_duplicate_clientids = false;
    });

    TCPSocket first;
    first.open(Host("localhost", DuplicateControlPort), Socket::OpenMode::CONNECT, true, 3000ms);
    const auto connect = mqttConnect(4, "no-takeover-v4", true, "user", "secret");
    EXPECT_EQ(first.write(connect.data(), connect.size()), connect.size());
    EXPECT_EQ(readConnAckReasonCode(first), static_cast<uint8_t>(ReasonCode::Success));

    // Let the session settle before the second connection for the same id means anything.
    this_thread::sleep_for(200ms);

    // MQTT 3.1.1 has no MQTT 5 reason codes: the refusal is the older "identifier rejected",
    // which is a different byte on the wire, and the client has to receive that one.
    uint8_t secondReason = 0xFF;
    {
        TCPSocket second;
        second.open(Host("localhost", DuplicateControlPort), Socket::OpenMode::CONNECT, true, 3000ms);
        EXPECT_EQ(second.write(connect.data(), connect.size()), connect.size());
        secondReason = readConnAckReasonCode(second);
        second.close();
    }
    EXPECT_EQ(secondReason, static_cast<uint8_t>(ReasonCode::ErrorIdentifierRejected));

    first.close();
}

TEST_F(DuplicateMessageControlTests, ReconnectAfterDropIsNotADuplicate)
{
    // A session with no live connection is not a duplicate: it is a client reconnecting after a
    // dropped link, and the setting must not turn a legitimate reconnect into a refusal. The
    // first connection is closed without a DISCONNECT, so the session is left behind, and the
    // second connection for the same id is accepted.
    startDuplicateControlServer([](Settings& settings)
    {
        settings.m_server_limits.m_allow_duplicate_clientids = false;
    });

    TCPSocket first;
    first.open(Host("localhost", DuplicateControlPort), Socket::OpenMode::CONNECT, true, 3000ms);
    const auto connect = mqttConnect(5, "reconnect-probe", true, "user", "secret");
    EXPECT_EQ(first.write(connect.data(), connect.size()), connect.size());
    EXPECT_EQ(readConnAckReasonCode(first), static_cast<uint8_t>(ReasonCode::Success));
    first.close(); // No DISCONNECT: the session is left behind, as a crash would.

    // The socket close has to have been processed before the second connection for the id means
    // anything: a session with a live connection is a duplicate, one without is a reconnect.
    this_thread::sleep_for(200ms);

    uint8_t secondReason = 0xFF;
    {
        TCPSocket second;
        second.open(Host("localhost", DuplicateControlPort), Socket::OpenMode::CONNECT, true, 3000ms);
        EXPECT_EQ(second.write(connect.data(), connect.size()), connect.size());
        secondReason = readConnAckReasonCode(second);
        second.close();
    }
    EXPECT_EQ(secondReason, static_cast<uint8_t>(ReasonCode::Success));
}

// ---------------------------------------------------------------------------
// Duplicate-message control
// ---------------------------------------------------------------------------

/// Connect a client, subscribe it to the topic the test publishes to, and return it.
STestMqttClient connectSubscriber(const string& clientId, const string& topicName, Qos qos)
{
    auto subscriber = make_shared<TestMqttClient>(ServerTests_Suite::logEngine(), clientId, true, false,
                                                  ProtocolVersion::MqttV5, SMessageProperties{}, DuplicateControlPort);
    EXPECT_TRUE(subscriber->isConnected());
    subscriber->subscribe(Destination(MqttClient::getTopic(topicName), SubscriptionOptions(qos)));
    return subscriber;
}

TEST_F(DuplicateMessageControlTests, DefaultDeliversRetransmissions)
{
    // The default: a retransmitted QoS 1 publish - the DUP flag set, which is what a client sends
    // when it did not see the PUBACK - is delivered again, exactly as it did before the setting
    // existed. A subscriber sees two copies.
    startDuplicateControlServer();

    const auto [publisherClientId, subscriberClientId, topicName] = XMQ_ServerTests::makeTestNames();
    Semaphore subscribed;
    atomic_size_t received {0};

    auto subscriber = connectSubscriber(subscriberClientId, topicName, Qos::Qos0);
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
    ASSERT_TRUE(subscribed.wait_for(1s));

    auto publisher = make_shared<TestMqttClient>(ServerTests_Suite::logEngine(), publisherClientId, true, false, ProtocolVersion::MqttV5, SMessageProperties{}, DuplicateControlPort);
    ASSERT_TRUE(publisher->isConnected());

    const sptk::Buffer payload("one copy");
    // A first send, then the retransmission: the DUP flag is the client's own word that it did not
    // see the PUBACK. Sending it without a first send would test the flag alone, not the policy.
    publisher->publish(MqttClient::getTopic(topicName), payload, Qos::Qos1, {}, false, false);
    this_thread::sleep_for(200ms);
    publisher->publish(MqttClient::getTopic(topicName), payload, Qos::Qos1, {}, false, true); // DUP set.
    this_thread::sleep_for(500ms);

    EXPECT_EQ(received.load(), 2u) << "the default delivered the retransmission, as it always has";
    subscriber->disconnect();
    publisher->disconnect();
}

TEST_F(DuplicateMessageControlTests, RefusesRetransmissionWhenOff)
{
    // The policy off: the same retransmitted QoS 1 publish is refused. The subscriber sees one
    // copy - the first send - and the retry goes nowhere.
    startDuplicateControlServer([](Settings& settings)
    {
        settings.m_server_limits.m_allow_duplicate_messages = false;
    });

    const auto [publisherClientId, subscriberClientId, topicName] = XMQ_ServerTests::makeTestNames();
    Semaphore subscribed;
    atomic_size_t received {0};

    auto subscriber = connectSubscriber(subscriberClientId, topicName, Qos::Qos0);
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
    ASSERT_TRUE(subscribed.wait_for(1s));

    auto publisher = make_shared<TestMqttClient>(ServerTests_Suite::logEngine(), publisherClientId, true, false, ProtocolVersion::MqttV5, SMessageProperties{}, DuplicateControlPort);
    ASSERT_TRUE(publisher->isConnected());

    const sptk::Buffer payload("one copy");
    // A first send, then the retransmission. The policy refuses the second; the subscriber sees one
    // copy - the first send - and the retry goes nowhere.
    publisher->publish(MqttClient::getTopic(topicName), payload, Qos::Qos1, {}, false, false);
    this_thread::sleep_for(200ms);
    publisher->publish(MqttClient::getTopic(topicName), payload, Qos::Qos1, {}, false, true); // DUP set.
    this_thread::sleep_for(500ms);

    EXPECT_EQ(received.load(), 1u) << "the retransmission was refused, as the policy asks";
    subscriber->disconnect();
    publisher->disconnect();
}

TEST_F(DuplicateMessageControlTests, FirstSendIsNeverRefused)
{
    // The policy must not touch a publish that is not a retransmission. With it off, a first send
    // of a QoS 1 message - no DUP flag, an id the broker has never seen - is delivered normally.
    startDuplicateControlServer([](Settings& settings)
    {
        settings.m_server_limits.m_allow_duplicate_messages = false;
    });

    const auto [publisherClientId, subscriberClientId, topicName] = XMQ_ServerTests::makeTestNames();
    Semaphore subscribed;
    atomic_size_t received {0};

    auto subscriber = connectSubscriber(subscriberClientId, topicName, Qos::Qos0);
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
    ASSERT_TRUE(subscribed.wait_for(1s));

    auto publisher = make_shared<TestMqttClient>(ServerTests_Suite::logEngine(), publisherClientId, true, false, ProtocolVersion::MqttV5, SMessageProperties{}, DuplicateControlPort);
    ASSERT_TRUE(publisher->isConnected());

    const sptk::Buffer payload("first send");
    publisher->publish(MqttClient::getTopic(topicName), payload, Qos::Qos1); // No DUP flag.
    this_thread::sleep_for(500ms);

    EXPECT_EQ(received.load(), 1u);
    subscriber->disconnect();
    publisher->disconnect();
}

TEST_F(DuplicateMessageControlTests, DuplicateCounterCountsAcceptedRetransmission)
{
    // The default policy apporves retransmissions, but a duplicate is still a duplicate: it is
    // counted however the subscriber sees it. Detection must not be a side effect of the refusal.
    startDuplicateControlServer();

    const auto [publisherClientId, subscriberClientId, topicName] = XMQ_ServerTests::makeTestNames();
    Semaphore subscribed;
    atomic_size_t received {0};

    auto subscriber = connectSubscriber(subscriberClientId, topicName, Qos::Qos0);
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
    ASSERT_TRUE(subscribed.wait_for(1s));

    auto publisher = make_shared<TestMqttClient>(ServerTests_Suite::logEngine(), publisherClientId, true, false, ProtocolVersion::MqttV5, SMessageProperties{}, DuplicateControlPort);
    ASSERT_TRUE(publisher->isConnected());

    const auto* statistics = server("duplicate-control")->systemStatistics();
    const auto  initial = statistics->getValue(SystemStatistics::SysTopicKind::BrokerMessagesDuplicate);

    const sptk::Buffer payload("one copy");
    publisher->publish(MqttClient::getTopic(topicName), payload, Qos::Qos1, {}, false, false);
    this_thread::sleep_for(200ms);
    publisher->publish(MqttClient::getTopic(topicName), payload, Qos::Qos1, {}, false, true); // DUP set.
    this_thread::sleep_for(500ms);

    auto duplicateCount = statistics->getValue(SystemStatistics::SysTopicKind::BrokerMessagesDuplicate);
    const auto  deadline = chrono::steady_clock::now() + 5s;
    while (duplicateCount - initial < 1 && chrono::steady_clock::now() < deadline)
    {
        this_thread::sleep_for(20ms);
        duplicateCount = statistics->getValue(SystemStatistics::SysTopicKind::BrokerMessagesDuplicate);
    }

    EXPECT_GE(duplicateCount - initial, 1u) << "the duplicate publish was not counted";
    subscriber->disconnect();
    publisher->disconnect();
}

TEST_F(DuplicateMessageControlTests, DuplicateCounterCountsRefusalWithSilentAction)
{
    // The silent action silences the log line, not the refusal and not the counter: a client
    // stuck on retry is one line a retry, and silence is the operator's choice, not a disappearance.
    startDuplicateControlServer([](Settings& settings)
    {
        settings.m_server_limits.m_allow_duplicate_messages = false;
        settings.m_server_limits.m_duplicate_action = "silent";
    });

    const auto [publisherClientId, subscriberClientId, topicName] = XMQ_ServerTests::makeTestNames();
    Semaphore subscribed;
    atomic_size_t received {0};

    auto subscriber = connectSubscriber(subscriberClientId, topicName, Qos::Qos0);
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
    ASSERT_TRUE(subscribed.wait_for(1s));

    auto publisher = make_shared<TestMqttClient>(ServerTests_Suite::logEngine(), publisherClientId, true, false, ProtocolVersion::MqttV5, SMessageProperties{}, DuplicateControlPort);
    ASSERT_TRUE(publisher->isConnected());

    const auto* statistics = server("duplicate-control")->systemStatistics();
    const auto  initial = statistics->getValue(SystemStatistics::SysTopicKind::BrokerMessagesDuplicate);

    const sptk::Buffer payload("one copy");
    publisher->publish(MqttClient::getTopic(topicName), payload, Qos::Qos1, {}, false, false);
    this_thread::sleep_for(200ms);
    publisher->publish(MqttClient::getTopic(topicName), payload, Qos::Qos1, {}, false, true); // DUP set.
    this_thread::sleep_for(500ms);

    EXPECT_EQ(received.load(), 1u) << "the retransmission was not refused, as the policy asks";

    auto duplicateCount = statistics->getValue(SystemStatistics::SysTopicKind::BrokerMessagesDuplicate);
    const auto  deadline = chrono::steady_clock::now() + 5s;
    while (duplicateCount - initial < 1 && chrono::steady_clock::now() < deadline)
    {
        this_thread::sleep_for(20ms);
        duplicateCount = statistics->getValue(SystemStatistics::SysTopicKind::BrokerMessagesDuplicate);
    }

    EXPECT_GE(duplicateCount - initial, 1u) << "the refused duplicate was not counted";
    subscriber->disconnect();
    publisher->disconnect();
}

} // namespace xmq
