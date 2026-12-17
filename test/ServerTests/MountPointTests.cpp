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

#include "client/MqttClient.h"

#include <chrono>
#include <string>

using namespace sptk;
using namespace std;
using namespace std::chrono_literals;

namespace xmq {

namespace {

// Two plain MQTT listeners of this suite's own, clear of the dev broker, the standard test ports
// and CertificateIdentityTests' 1891. Listener A carries a mount point, listener B mounts nothing.
constexpr uint16_t MountPortA = ServerTests_Suite::TestTcpPortNumber + 12; // 1892
constexpr uint16_t MountPortB = ServerTests_Suite::TestTcpPortNumber + 13; // 1893

/// Collects the topics and payloads a mounted client receives, so a test can assert on what the
/// client saw without the prefix ever appearing.
class MessageRecorder
{
public:
    void onMessage(const SPublishMessage& message)
    {
        const auto topic = message->destination() != nullptr ? string(message->destination()->name()) : string();
        lock_guard lock(m_mutex);
        m_messages.emplace_back(topic, string(message->payload()));
    }

    /// True once a message with the given topic and payload has been recorded.
    bool saw(const string_view topic, const string_view payload, const chrono::milliseconds timeout = 2000ms) const
    {
        const auto deadline = chrono::steady_clock::now() + timeout;
        while (chrono::steady_clock::now() < deadline)
        {
            {
                lock_guard lock(m_mutex);
                for (const auto& [seenTopic, seenPayload]: m_messages)
                {
                    if (seenTopic == topic && seenPayload == payload)
                    {
                        return true;
                    }
                }
            }
            this_thread::sleep_for(50ms);
        }
        return false;
    }

    /// True if no message with the given topic was recorded within the timeout.
    bool neverSawTopic(const string_view topic, const chrono::milliseconds timeout = 500ms) const
    {
        const auto deadline = chrono::steady_clock::now() + timeout;
        while (chrono::steady_clock::now() < deadline)
        {
            {
                lock_guard lock(m_mutex);
                for (const auto& [seenTopic, seenPayload]: m_messages)
                {
                    if (seenTopic == topic)
                    {
                        return false;
                    }
                }
            }
            this_thread::sleep_for(50ms);
        }
        return true;
    }

    /// True once a message whose topic starts with the given prefix was recorded, within the
    /// timeout. Used for system topics, where the exact name is not known ahead of time.
    bool sawTopicWithPrefix(const string_view prefix, const chrono::milliseconds timeout = 5000ms) const
    {
        const auto deadline = chrono::steady_clock::now() + timeout;
        while (chrono::steady_clock::now() < deadline)
        {
            {
                lock_guard lock(m_mutex);
                for (const auto& [seenTopic, seenPayload]: m_messages)
                {
                    if (seenTopic.starts_with(prefix))
                    {
                        return true;
                    }
                }
            }
            this_thread::sleep_for(100ms);
        }
        return false;
    }

private:
    mutable mutex                                m_mutex;
    vector<pair<string, string>>                m_messages;
};

} // namespace

/**
 * @brief Per-listener mount point, end to end over a live broker.
 *
 * A mount point isolates the clients of one listener from the rest of the broker: every topic a
 * client on that listener names is stored and matched under the prefix, and the prefix is stripped
 * again from everything sent back to it, so the client never sees it. Two listeners on one broker -
 * one mounted, one not - show that a mounted client's traffic stays inside its prefix while an
 * unmounted client's does not reach it.
 */
class MountPointTests : public ServerTests_Suite
{
protected:
    void SetUp() override
    {
        ServerTests_Suite::SetUp();
        // This suite needs listeners of its own; the default node has no mount point.
        stopServers();
    }

    /// Start a broker with two plain MQTT listeners: A (port MountPortA) mounted under "tenant1/",
    /// B (port MountPortB) mounting nothing.
    static SServer startMountServer()
    {
        return createServer(MountPortA, 0, 0, true, "mount-point", "user", "secret",
                            LogPriority::Info, false, false,
                            [](Settings& settings)
                            {
                                settings.m_connections.m_listener[1].m_protocol = "MQTT";
                                settings.m_connections.m_listener[1].m_port = MountPortB;
                                settings.m_connections.m_listener[1].m_enable = true;
                                settings.m_connections.m_listener[0].m_mount_point = "tenant1/";
                            });
    }

    static void openClient(TCPSocket& socket, const uint16_t port)
    {
        socket.open(Host("localhost", port), Socket::OpenMode::CONNECT, true, 3000ms);
    }
};

// A client on the mounted listener publishes and subscribes to "sensors/temp". The broker stores
// it under "tenant1/sensors/temp", but the client receives it back as "sensors/temp" - the prefix
// is stripped on delivery, the way every other message sent to a mounted client is.
TEST_F(MountPointTests, MountedClientSeesTopicsWithoutThePrefix)
{
    startMountServer();

    MessageRecorder recorder;
    auto subscriber = make_shared<client::MqttClient>(ServerTests_Suite::logEngine());
    client::ConnectParameters connectParameters;
    connectParameters.m_cleanSession = true;
    subscriber->onMessage([&recorder](const SPublishMessage& message)
                          {
                              recorder.onMessage(message);
                          });
    ASSERT_EQ(ReasonCode::Success,
              subscriber->connect(Host("localhost", MountPortA),
                                  ConnectCredentials("mounted-sub", "user", "secret"),
                                  connectParameters, ProtocolVersion::MqttV5));
    subscriber->subscribe("sensors/temp");
    subscriber->waitForSubscribeAck(2000ms);

    // Publish from the same mounted listener under the un-prefixed name.
    auto publisher = make_shared<client::MqttClient>(ServerTests_Suite::logEngine());
    publisher->connect(Host("localhost", MountPortA),
                       ConnectCredentials("mounted-pub", "user", "secret"),
                       connectParameters, ProtocolVersion::MqttV5);
    publisher->publish(client::MqttClient::getTopic("sensors/temp"), Buffer("hello"), Qos::Qos1);

    EXPECT_TRUE(recorder.saw("sensors/temp", "hello"))
        << "The mounted client never received its own message back, stripped of the prefix";
    EXPECT_TRUE(recorder.neverSawTopic("tenant1/sensors/temp"))
        << "The prefix leaked to the client: it saw a topic it never named";

    subscriber->disconnect();
    publisher->disconnect();
}

// A client on the unmounted listener publishes to "sensors/temp". The mounted listener's client,
// subscribed to "sensors/temp" (stored as "tenant1/sensors/temp"), does not receive it: the
// un-prefixed topic lives outside the mount, so the two groups are isolated.
TEST_F(MountPointTests, UnmountedPublishDoesNotReachMountedClient)
{
    startMountServer();

    MessageRecorder recorder;
    auto mounted = make_shared<client::MqttClient>(ServerTests_Suite::logEngine());
    client::ConnectParameters connectParameters;
    connectParameters.m_cleanSession = true;
    mounted->onMessage([&recorder](const SPublishMessage& message)
                       {
                           recorder.onMessage(message);
                       });
    ASSERT_EQ(ReasonCode::Success,
              mounted->connect(Host("localhost", MountPortA),
                               ConnectCredentials("mounted-sub", "user", "secret"),
                               connectParameters, ProtocolVersion::MqttV5));
    mounted->subscribe("sensors/temp");
    mounted->waitForSubscribeAck(2000ms);

    // Publish from the unmounted listener, under the plain name.
    auto plain = make_shared<client::MqttClient>(ServerTests_Suite::logEngine());
    plain->connect(Host("localhost", MountPortB),
                   ConnectCredentials("plain-pub", "user", "secret"),
                   connectParameters, ProtocolVersion::MqttV5);
    plain->publish(client::MqttClient::getTopic("sensors/temp"), Buffer(" outsider"), Qos::Qos1);

    EXPECT_TRUE(recorder.neverSawTopic("sensors/temp"))
        << "An unmounted publication reached the mounted client: the mount did not isolate them";

    mounted->disconnect();
    plain->disconnect();
}

// The reverse direction: a client on the mounted listener publishes, and a client on the unmounted
// listener subscribed to the plain "sensors/temp" does not receive it. The mounted traffic stays
// under its prefix.
TEST_F(MountPointTests, MountedPublishDoesNotReachUnmountedClient)
{
    startMountServer();

    MessageRecorder recorder;
    auto plain = make_shared<client::MqttClient>(ServerTests_Suite::logEngine());
    client::ConnectParameters connectParameters;
    connectParameters.m_cleanSession = true;
    plain->onMessage([&recorder](const SPublishMessage& message)
                     {
                         recorder.onMessage(message);
                     });
    ASSERT_EQ(ReasonCode::Success,
              plain->connect(Host("localhost", MountPortB),
                             ConnectCredentials("plain-sub", "user", "secret"),
                             connectParameters, ProtocolVersion::MqttV5));
    plain->subscribe("sensors/temp");
    plain->waitForSubscribeAck(2000ms);

    // Publish from the mounted listener under the un-prefixed name.
    auto mounted = make_shared<client::MqttClient>(ServerTests_Suite::logEngine());
    mounted->connect(Host("localhost", MountPortA),
                     ConnectCredentials("mounted-pub", "user", "secret"),
                     connectParameters, ProtocolVersion::MqttV5);
    mounted->publish(client::MqttClient::getTopic("sensors/temp"), Buffer("inside"), Qos::Qos1);

    EXPECT_TRUE(recorder.neverSawTopic("sensors/temp"))
        << "A mounted publication reached the unmounted client: the mount did not isolate them";

    plain->disconnect();
    mounted->disconnect();
}

// Two clients on the same mounted listener share the prefix: one subscribes to "sensors/#", the
// other publishes to "sensors/temp". Both see the topic without the prefix.
TEST_F(MountPointTests, MountedClientsShareThePrefix)
{
    startMountServer();

    MessageRecorder recorder;
    auto subscriber = make_shared<client::MqttClient>(ServerTests_Suite::logEngine());
    client::ConnectParameters connectParameters;
    connectParameters.m_cleanSession = true;
    subscriber->onMessage([&recorder](const SPublishMessage& message)
                          {
                              recorder.onMessage(message);
                          });
    ASSERT_EQ(ReasonCode::Success,
              subscriber->connect(Host("localhost", MountPortA),
                                  ConnectCredentials("mounted-wild", "user", "secret"),
                                  connectParameters, ProtocolVersion::MqttV5));
    subscriber->subscribe("sensors/#");
    subscriber->waitForSubscribeAck(2000ms);

    auto publisher = make_shared<client::MqttClient>(ServerTests_Suite::logEngine());
    publisher->connect(Host("localhost", MountPortA),
                       ConnectCredentials("mounted-pub2", "user", "secret"),
                       connectParameters, ProtocolVersion::MqttV5);
    publisher->publish(client::MqttClient::getTopic("sensors/temp"), Buffer("wild"), Qos::Qos1);

    EXPECT_TRUE(recorder.saw("sensors/temp", "wild"))
        << "A wildcard subscriber on the mounted listener did not receive the publication";

    subscriber->disconnect();
    publisher->disconnect();
}

// A shared subscription is "$share/<group>/<filter>". On a mounted listener the prefix goes in
// front of the filter, after the group, so the subscription stays shared and mounted: the client
// subscribes to "$share/workers/sensors/#" and receives the mounted publication stripped of the
// prefix. Mounting in front of "$share" would turn the filter into an ordinary topic and lose the
// shared group.
TEST_F(MountPointTests, MountedSharedSubscriptionStaysShared)
{
    startMountServer();

    MessageRecorder recorder;
    auto subscriber = make_shared<client::MqttClient>(ServerTests_Suite::logEngine());
    client::ConnectParameters connectParameters;
    connectParameters.m_cleanSession = true;
    subscriber->onMessage([&recorder](const SPublishMessage& message)
                          {
                              recorder.onMessage(message);
                          });
    ASSERT_EQ(ReasonCode::Success,
              subscriber->connect(Host("localhost", MountPortA),
                                  ConnectCredentials("mounted-share", "user", "secret"),
                                  connectParameters, ProtocolVersion::MqttV5));
    subscriber->subscribe("$share/workers/sensors/#");
    ASSERT_TRUE(subscriber->waitForSubscribeAck(2000ms));

    auto publisher = make_shared<client::MqttClient>(ServerTests_Suite::logEngine());
    ASSERT_EQ(ReasonCode::Success,
              publisher->connect(Host("localhost", MountPortA),
                                 ConnectCredentials("mounted-share-pub", "user", "secret"),
                                 connectParameters, ProtocolVersion::MqttV5));
    publisher->publish(client::MqttClient::getTopic("sensors/temp"), Buffer("shared"), Qos::Qos1);

    EXPECT_TRUE(recorder.saw("sensors/temp", "shared"))
        << "A shared subscriber on the mounted listener did not receive the publication";
    EXPECT_TRUE(recorder.neverSawTopic("tenant1/sensors/temp"))
        << "The prefix leaked to the shared subscriber";

    subscriber->disconnect();
    publisher->disconnect();
}

// A retained message published on a mounted listener is stored under the mounted name, but a
// mounted subscriber gets it back with the prefix stripped; an unmounted subscriber to the
// mounted name sees the prefix, as it named it.
TEST_F(MountPointTests, RetainedMessageIsDeliveredWithoutThePrefix)
{
    startMountServer();

    MessageRecorder mountedRecorder;
    MessageRecorder plainRecorder;
    client::ConnectParameters connectParameters;
    connectParameters.m_cleanSession = true;

    auto mounted = make_shared<client::MqttClient>(ServerTests_Suite::logEngine());
    mounted->onMessage([&mountedRecorder](const SPublishMessage& message)
                       {
                           mountedRecorder.onMessage(message);
                       });
    ASSERT_EQ(ReasonCode::Success,
              mounted->connect(Host("localhost", MountPortA),
                               ConnectCredentials("mounted-retain-pub", "user", "secret"),
                               connectParameters, ProtocolVersion::MqttV5));
    mounted->publish("sensors/retained", "kept", Qos::Qos1, true);
    mounted->flush(2000ms);
    mounted->subscribe("sensors/retained");
    ASSERT_TRUE(mounted->waitForSubscribeAck(2000ms));

    EXPECT_TRUE(mountedRecorder.saw("sensors/retained", "kept"))
        << "The mounted subscriber did not receive the retained message back";
    EXPECT_TRUE(mountedRecorder.neverSawTopic("tenant1/sensors/retained"))
        << "The prefix leaked to the retained subscriber";

    auto plain = make_shared<client::MqttClient>(ServerTests_Suite::logEngine());
    plain->onMessage([&plainRecorder](const SPublishMessage& message)
                     {
                         plainRecorder.onMessage(message);
                     });
    ASSERT_EQ(ReasonCode::Success,
              plain->connect(Host("localhost", MountPortB),
                             ConnectCredentials("plain-retain-sub", "user", "secret"),
                             connectParameters, ProtocolVersion::MqttV5));
    plain->subscribe("tenant1/sensors/retained");
    ASSERT_TRUE(plain->waitForSubscribeAck(2000ms));
    EXPECT_TRUE(plainRecorder.saw("tenant1/sensors/retained", "kept"))
        << "The retained message was not stored under the mounted topic";

    mounted->disconnect();
    plain->disconnect();
}

// A last will is a publish the client asked the broker to make on its behalf, so it is mounted
// too: the will topic is stored under the prefix and delivered stripped to a mounted subscriber.
TEST_F(MountPointTests, LastWillIsMountedAndDeliveredWithoutThePrefix)
{
    startMountServer();

    MessageRecorder recorder;
    client::ConnectParameters connectParameters;
    connectParameters.m_cleanSession = true;

    auto subscriber = make_shared<client::MqttClient>(ServerTests_Suite::logEngine());
    subscriber->onMessage([&recorder](const SPublishMessage& message)
                          {
                              recorder.onMessage(message);
                          });
    ASSERT_EQ(ReasonCode::Success,
              subscriber->connect(Host("localhost", MountPortA),
                                  ConnectCredentials("mounted-will-sub", "user", "secret"),
                                  connectParameters, ProtocolVersion::MqttV5));
    subscriber->subscribe("will/#");
    ASSERT_TRUE(subscriber->waitForSubscribeAck(2000ms));

    client::ConnectParameters willParameters;
    willParameters.m_cleanSession = true;
    willParameters.m_lastWillInfo = make_shared<LastWillInfo>("will/topic", "client gone", false);
    auto willClient = make_shared<client::MqttClient>(ServerTests_Suite::logEngine());
    ASSERT_EQ(ReasonCode::Success,
              willClient->connect(Host("localhost", MountPortA),
                                  ConnectCredentials("mounted-will-pub", "user", "secret"),
                                  willParameters, ProtocolVersion::MqttV5));
    willClient->hangup();

    EXPECT_TRUE(recorder.saw("will/topic", "client gone", 5000ms))
        << "The mounted subscriber did not receive the last will stripped of the prefix";
    EXPECT_TRUE(recorder.neverSawTopic("tenant1/will/topic"))
        << "The prefix leaked to the last will subscriber";

    subscriber->disconnect();
}

// A mounted client subscribes to $SYS/#. System topics are the broker's own and are named without
// any prefix, so the mount must not apply to them: the client keeps seeing $SYS/... as it is, and
// the broker's metrics stay visible to a mounted listener.
TEST_F(MountPointTests, MountedClientSeesSystemTopics)
{
    startMountServer();

    MessageRecorder recorder;
    auto subscriber = make_shared<client::MqttClient>(ServerTests_Suite::logEngine());
    client::ConnectParameters connectParameters;
    connectParameters.m_cleanSession = true;
    subscriber->onMessage([&recorder](const SPublishMessage& message)
                          {
                              recorder.onMessage(message);
                          });
    ASSERT_EQ(ReasonCode::Success,
              subscriber->connect(Host("localhost", MountPortA),
                                  ConnectCredentials("mounted-sys", "user", "secret"),
                                  connectParameters, ProtocolVersion::MqttV5));
    subscriber->subscribe("$SYS/#");
    subscriber->waitForSubscribeAck(2000ms);

    // The broker regenerates $SYS statistics continuously. Wait for at least one to arrive.
    const bool sawSystemTopic = recorder.sawTopicWithPrefix("$SYS/", 5000ms);

    EXPECT_TRUE(sawSystemTopic)
        << "A mounted client subscribed to $SYS/# received no system topics: the mount hid them";

    subscriber->disconnect();
}

} // namespace xmq