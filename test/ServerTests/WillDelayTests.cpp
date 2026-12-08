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

#include "client/MqttClient.h"
#include "common/DisconnectMessage.h"
#include "common/PublishMessage.h"
#include "test/SubscribeAndWait.h"

using namespace std;
using namespace sptk;
using namespace std::chrono_literals;

namespace xmq {

namespace {

constexpr auto willTopic = "will-delay/notifications";
constexpr auto willPayload = "client vanished";

SMessageProperties propertiesWithWillDelay(const uint32_t seconds, const uint32_t sessionExpirySeconds = 0)
{
    auto properties = make_shared<MessageProperties>();
    properties->setProperty(Property::WillDelayInterval, seconds);
    if (sessionExpirySeconds > 0)
    {
        properties->setProperty(Property::SessionExpiryInterval, sessionExpirySeconds);
    }
    return properties;
}

/// A client subscribed to the will topic, counting what arrives there.
class WillListener
{
public:
    explicit WillListener(const string& clientId)
        : m_client(make_shared<client::MqttClient>(ServerTests_Suite::logEngine()))
    {
        m_client->onMessage([this](const SPublishMessage& message)
                            {
                                if (string(message->payload()) == willPayload)
                                {
                                    m_received.post();
                                }
                            });

        const ConnectCredentials credentials {clientId, "user", "secret"};
        if (m_client->connect(Host("localhost", ServerTests_Suite::TestTcpPortNumber), credentials,
                              {.m_cleanSession = true}) != ReasonCode::Success)
        {
            throw Exception("the will listener could not connect");
        }
        if (!test::subscribeAndWait(m_client, Destination(client::MqttClient::getTopic(willTopic))))
        {
            throw Exception("the will listener could not subscribe");
        }
    }

    ~WillListener() { m_client->disconnect(); }

    /// @return true when a will arrived within the timeout.
    bool waited(const chrono::milliseconds timeout) { return m_received.wait_for(timeout); }

    /// @return false when a will arrived within the timeout.
    bool stayedSilent(const chrono::milliseconds timeout) { return !m_received.wait_for(timeout); }

private:
    shared_ptr<client::MqttClient> m_client;
    Semaphore                      m_received;
};

/// A client that carries the will and is about to vanish.
shared_ptr<client::MqttClient> willClient(const string& clientId, const uint32_t delaySeconds,
                                          const bool cleanSession, const uint32_t sessionExpirySeconds = 0)
{
    const auto client = make_shared<client::MqttClient>(ServerTests_Suite::logEngine());
    const ConnectCredentials credentials {clientId, "user", "secret"};
    const auto               will = make_shared<LastWillInfo>(willTopic, willPayload, false);
    const auto               reason = client->connect(Host("localhost", ServerTests_Suite::TestTcpPortNumber),
                                                      credentials,
                                                      {.m_lastWillInfo = will, .m_cleanSession = cleanSession},
                                                      ProtocolVersion::MqttV5,
                                                      propertiesWithWillDelay(delaySeconds, sessionExpirySeconds));
    EXPECT_EQ(ReasonCode::Success, reason);
    return client;
}

} // namespace

/**
 * @brief MQTT 5 will delay interval, end to end.
 *
 * A will is published when the connection ends without a DISCONNECT. The delay lets that wait: a
 * device that loses its link for a moment and comes back has not failed, and announcing it as
 * failed is what the delay exists to prevent. A client that returns before the delay cancels it,
 * and a session that ends sooner than the delay publishes it then.
 */
class WillDelayTests : public ServerTests_Suite
{
};

TEST_F(WillDelayTests, ADisconnectWithWillPublishesDespiteAnOrderlyGoodbye)
{
    // MQTT 5 reason 0x04: the client leaves on purpose and still wants the will published. The
    // delay is long on purpose - this must not wait for it.
    WillListener listener("will-delay-listener-1");
    const auto   client = willClient("will-delay-client-1", 30, true);

    client->disconnect(static_cast<ReasonCode>(0x04));

    EXPECT_TRUE(listener.waited(3s)) << "0x04 asks for the will even though the client said goodbye";
}

TEST_F(WillDelayTests, AReconnectingClientCancelsItsDelayedWill)
{
    // The client drops and is back before the delay passes: it was not gone, so nothing is
    // announced. The session is persistent, so the second CONNECT resumes the same one.
    WillListener listener("will-delay-listener-2");
    {
        const auto first = willClient("will-delay-client-2", 3, false);
        first->hangup();
    }

    this_thread::sleep_for(500ms);

    {
        const auto second = willClient("will-delay-client-2", 0, false);
        EXPECT_TRUE(listener.stayedSilent(4s)) << "a will was published for a client that came back";
        second->disconnect();
    }
}

TEST_F(WillDelayTests, AnImmediateWillIsStillImmediate)
{
    // No delay asked for: the behaviour every earlier release had, unchanged.
    WillListener listener("will-delay-listener-3");
    const auto   client = willClient("will-delay-client-3", 0, true);

    client->hangup();

    EXPECT_TRUE(listener.waited(3s));
}

TEST_F(WillDelayTests, TheWillWaitsOutItsDelay)
{
    // Two seconds asked for: nothing at half of it, and the will after it. Timed loosely on both
    // sides so a loaded machine does not make the test lie about which path published it.
    WillListener listener("will-delay-listener-4");
    const auto   client = willClient("will-delay-client-4", 2, true);

    client->hangup();

    EXPECT_TRUE(listener.stayedSilent(900ms)) << "the will was published before its delay passed";
    EXPECT_TRUE(listener.waited(5s)) << "the delayed will never arrived";
}

TEST_F(WillDelayTests, ASessionThatEndsFirstPublishesTheWillThen)
{
    // The will is due at the later of two deadlines in the client's mind, but MQTT asks for the
    // earlier of the delay and the end of the session. A session that expires in one second with a
    // will delayed by a minute is published at one second, not at sixty.
    WillListener listener("will-delay-listener-5");
    const auto   client = willClient("will-delay-client-5", 60, false, 1);

    client->hangup();

    EXPECT_TRUE(listener.waited(5s)) << "the session ended before the delay, and the will was not published";
}

} // namespace xmq
