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
#include "test/TestServers.h"

#include "client/MqttClient.h"
#include "server/Bridge/Bridge.h"

#include <utility>
#include <vector>

using namespace std;
using namespace sptk;
using namespace std::chrono_literals;

namespace xmq {

namespace {

// Two nodes of this suite's own: the shared test configuration points several bridges at one host,
// which the bridge manager refuses to modify twice. Ports clear of every other suite.
constexpr uint16_t LocalPort = ServerTests_Suite::TestTcpPortNumber + 14;  // 1894
constexpr uint16_t RemotePort = ServerTests_Suite::TestTcpPortNumber + 15; // 1895

constexpr auto BridgeClientId = "bridge-notifications-probe";
constexpr auto BridgeTopic = "#";

/// Where the bridge announces its state, and the topic under $SYS the announcement is written to
/// as well. The bridge's client id is BridgeClientId, so the $SYS name is known ahead of time.
constexpr auto NotificationTopic = "bridge/notifications/state";
inline const string SystemTopic = "$SYS/broker/connection/" + string(BridgeClientId) + "/state";

/// Collects the topic/payload pairs a subscriber receives, so a test can assert on the sequence
/// without the subscriber racing the bridge's announcements.
class MessageRecorder
{
public:
    void onMessage(const SPublishMessage& message)
    {
        const auto topic = message->destination() != nullptr ? string(message->destination()->name()) : string();
        lock_guard lock(m_mutex);
        m_messages.emplace_back(topic, string(message->payload()));
    }

    /// How many messages have been recorded so far, for a check that only a new message counts.
    size_t count() const
    {
        lock_guard lock(m_mutex);
        return m_messages.size();
    }

    /// True once a message with the given topic and payload has been recorded at or after the
    /// given index, within the timeout. Used after an earlier state has been observed: the
    /// retained copy a subscriber received on subscribe must not satisfy a check for a new
    /// announcement.
    bool sawAfter(const size_t fromIndex,
                  const string_view topic,
                  const string_view payload,
                  const chrono::milliseconds timeout = 5000ms) const
    {
        const auto deadline = chrono::steady_clock::now() + timeout;
        while (chrono::steady_clock::now() < deadline)
        {
            {
                lock_guard lock(m_mutex);
                for (auto index = fromIndex; index < m_messages.size(); ++index)
                {
                    if (m_messages[index].first == topic && m_messages[index].second == payload)
                    {
                        return true;
                    }
                }
            }
            this_thread::sleep_for(50ms);
        }
        return false;
    }

    /// True once a message with the given topic and payload has been recorded, within the timeout.
    bool saw(const string_view topic, const string_view payload, const chrono::milliseconds timeout = 5000ms) const
    {
        return sawAfter(0, topic, payload, timeout);
    }

private:
    mutable mutex                     m_mutex;
    vector<pair<string, string>>      m_messages;
};

/// Subscribes to one topic on the given listener and records what arrives. The client id must be
/// unique per test: the broker refuses two sessions with the same id, and a test that reconnects
/// with the same id would race the previous one's teardown.
class Subscriber
{
public:
    Subscriber(MessageRecorder& recorder, const uint16_t port, const string_view clientId, const string_view topic)
    {
        m_client = make_shared<client::MqttClient>(ServerTests_Suite::logEngine());
        m_client->onMessage([&recorder](const SPublishMessage& message)
                            {
                                recorder.onMessage(message);
                            });

        client::ConnectParameters connectParameters;
        connectParameters.m_cleanSession = true;
        EXPECT_EQ(ReasonCode::Success,
                  m_client->connect(Host("localhost", port), ConnectCredentials(string(clientId), "user", "secret"),
                                    connectParameters, ProtocolVersion::MqttV5));
        m_client->subscribe(string(topic));
        EXPECT_TRUE(m_client->waitForSubscribeAck(2000ms));
    }

    ~Subscriber()
    {
        if (m_client)
        {
            m_client->hangup();
        }
    }

    Subscriber(const Subscriber&) = delete;
    Subscriber& operator=(const Subscriber&) = delete;

private:
    shared_ptr<client::MqttClient> m_client;
};

} // namespace

/**
 * @brief The bridge announces its connection state on change, end to end.
 *
 * Mosquitto 2.1 semantics: retained '1' when connected, retained '0' when the link dropped, on the
 * bridge's notification_topic and under $SYS/broker/connection/<client id>/state. The tests below
 * observe both from a subscriber on the bridging node, across a remote broker restart.
 */
class BridgeNotificationsTests : public ServerTests_Suite
{
protected:
    void SetUp() override
    {
        ServerTests_Suite::SetUp();
        stopServers();
        TestServers::resetStorage();

        // The remote broker, plain MQTT, nothing else.
        createServer(RemotePort, 0, 0, true, "bridge-remote", "user", "secret", LogPriority::Info, false, false);

        // The bridging node, with the notification topic configured before it starts, so the first
        // announcement is the one after the first connection rather than waiting for a modify.
        createServer(LocalPort, 0, 0, true, "bridge-local", "user", "secret", LogPriority::Info, false, true,
                     [](Settings& settings)
                     {
                         CBridge bridge;
                         bridge.m_node_name = "bridge-remote";
                         bridge.m_enabled = true;
                         bridge.m_host_port = "localhost:" + to_string(RemotePort);
                         bridge.m_username = "user";
                         bridge.m_password = "secret";
                         bridge.m_client_id = BridgeClientId;
                         bridge.m_clean_session = false;
                         bridge.m_mode = "out";
                         bridge.m_notification_topic = NotificationTopic;

                         CBridgeTopic topic;
                         topic.m_pattern = BridgeTopic;
                         topic.m_direction = "out";
                         topic.m_qos = 1;
                         bridge.m_topics.push_back(topic);

                         settings.m_bridges.push_back(bridge);
                     });
    }

    void TearDown() override
    {
        stopServers();
        Test::TearDown();
    }
};

/// The announcement the acceptance names: a subscriber with notification_topic set sees the bridge
/// go offline when the remote broker is stopped and online when it comes back, within one restart
/// cycle. The remote is restarted in place - the bridge reconnects on its own retry schedule.
TEST_F(BridgeNotificationsTests, TheSubscriberSeesOfflineWhenTheRemoteStopsAndOnlineWhenItComesBack)
{
    // Wait for the first connection to be announced. The bridge connects as soon as the local node
    // is up; '1' is retained, so a late subscriber still sees it, but the sequence below needs the
    // announcement to have happened.
    MessageRecorder onlineRecorder;
    Subscriber      online(onlineRecorder, LocalPort, "notifications-online", NotificationTopic);
    ASSERT_TRUE(onlineRecorder.saw(NotificationTopic, "1", 10000ms))
        << "the bridge never announced its first connection on the notification topic";

    MessageRecorder offlineRecorder;
    Subscriber      offline(offlineRecorder, LocalPort, "notifications-offline", NotificationTopic);

    // Stop the remote broker. The bridge notices on its next poll and announces '0'.
    stopServer("bridge-remote");
    EXPECT_TRUE(offlineRecorder.saw(NotificationTopic, "0", 15000ms))
        << "the bridge never announced the drop when the remote broker stopped";

    // The subscriber already holds '1' from before the drop - either retained on subscribe or the
    // first announcement - so only an announcement recorded after this point proves the return.
    const auto afterDrop = offlineRecorder.count();

    // Bring the remote back. The bridge reconnects on its retry schedule and announces '1' again.
    createServer(RemotePort, 0, 0, true, "bridge-remote", "user", "secret", LogPriority::Info, false, false);
    EXPECT_TRUE(offlineRecorder.sawAfter(afterDrop, NotificationTopic, "1", 30000ms))
        << "the bridge never announced the return when the remote broker came back";
}

/// The same announcement under the $SYS tree, on the bridging node's own listener. The state is
/// written there whether or not a notification topic is configured; here it is configured, so both
/// topics carry the same sequence.
TEST_F(BridgeNotificationsTests, TheSystemTopicCarriesTheSameSequence)
{
    MessageRecorder systemRecorder;
    Subscriber      system(systemRecorder, LocalPort, "notifications-sys", "$SYS/#");
    ASSERT_TRUE(systemRecorder.saw(SystemTopic, "1", 10000ms))
        << "the bridge never announced its first connection under $SYS";

    stopServer("bridge-remote");
    EXPECT_TRUE(systemRecorder.saw(SystemTopic, "0", 15000ms))
        << "the drop was never announced under $SYS";

    // The subscriber saw a '1' before the drop; only a later one proves the bridge re-announced
    // its return.
    const auto afterDrop = systemRecorder.count();

    createServer(RemotePort, 0, 0, true, "bridge-remote", "user", "secret", LogPriority::Info, false, false);
    EXPECT_TRUE(systemRecorder.sawAfter(afterDrop, SystemTopic, "1", 30000ms))
        << "the return was never announced under $SYS";
}

/// The announcements are retained: a subscriber that arrives after the announcement still sees the
/// current state. Checked on the notification topic, where the retained record is the operator's.
TEST_F(BridgeNotificationsTests, TheAnnouncementIsRetained)
{
    // The first connection is announced and retained. A fresh subscriber connects afterwards and
    // must receive the retained '1' as its first message on the topic.
    MessageRecorder earlyRecorder;
    Subscriber      early(earlyRecorder, LocalPort, "notifications-early", NotificationTopic);
    ASSERT_TRUE(earlyRecorder.saw(NotificationTopic, "1", 10000ms))
        << "the bridge never announced its first connection";

    // A second subscriber, after the announcement: the retained message is delivered to it on
    // subscribe, which is what "retained" means.
    MessageRecorder lateRecorder;
    Subscriber      late(lateRecorder, LocalPort, "notifications-late", NotificationTopic);
    EXPECT_TRUE(lateRecorder.saw(NotificationTopic, "1", 5000ms))
        << "the retained announcement was not delivered to a late subscriber";
}

} // namespace xmq
