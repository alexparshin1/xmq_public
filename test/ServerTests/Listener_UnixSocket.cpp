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
#include "common/ListenerPort.h"
#include "server/ListenerKey.h"

#include <sptk5/cnet>

#ifndef _WIN32
#include <fcntl.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>
#endif

using namespace sptk;
using namespace std;
using namespace std::chrono_literals;
using namespace xmq::client;

namespace xmq {

namespace {

/// A TCP port and a socket path of this suite's own, clear of the other suites' ports.
constexpr uint16_t UnixSuiteTcpPort = ServerTests_Suite::TestTcpPortNumber + 7; // 1887

#ifndef _WIN32

string unixSocketPath()
{
    return (filesystem::temp_directory_path() /
            ("xmq-test-listener-" + to_string(::getpid()) + ".sock")).string();
}

/// Whether a socket file is there. lstat, so a symlink is not followed: the listener's own file is
/// a socket, and anything else at the path is a fault this test should see.
bool unixSocketFileExists(const string& path)
{
    struct stat status = {};
    return ::lstat(path.c_str(), &status) == 0;
}

#endif

} // namespace

/**
 * @brief A Unix-domain listener, end to end: the broker opens the socket file, a client connects to
 * it over MQTT, and the file is removed when the broker stops.
 *
 * The configuration tests cover what Settings accepts. This covers what happens after that: the
 * accept path, the listener key the session is judged by, the delivery of a message, and the file's
 * life cycle. A listener keyed by a port number would have made all of it silently fall back to the
 * global policy, and nothing but a live client can tell that apart from correct behaviour.
 */
class ListenerUnixSocketTests : public ServerTests_Suite
{
protected:
    void SetUp() override
    {
        ServerTests_Suite::SetUp();
        // This suite needs a listener of its own; the default node on the standard test ports has
        // none, and would not exercise it.
        stopServers();
    }

#ifndef _WIN32

    /// Start a broker with one TCP listener (the suite's port, so other tests' helpers still work)
    /// and one Unix-domain listener on path.
    static SServer startUnixServer(const string& path)
    {
        return createServer(UnixSuiteTcpPort, 0, 0, true, "listener-unix-socket", "user", "secret",
                            LogPriority::Info, false, false,
                            [&path](Settings& settings)
                            {
                                CListener listener;
                                listener.m_id.setInt64(3);
                                listener.m_name = "Local socket";
                                listener.m_protocol = "MQTT";
                                listener.m_path = path;
                                listener.m_threads.setInt64(1);
                                listener.m_enable.setBool(true);
                                settings.m_connections.m_listener.push_back(listener);
                            });
    }

    /// Connect a client to the socket, or fail the test with the reason the broker gave.
    static void connectUnixClient(MqttClient& client, const string& clientId, const string& path)
    {
        const ConnectCredentials credentials {clientId, "user", "secret"};
        ASSERT_EQ(ReasonCode::Success,
                  client.connectUnix(path, credentials, {.m_cleanSession = true}, ProtocolVersion::MqttV5))
            << "the broker refused a client on its Unix-domain listener";
        ASSERT_TRUE(client.isConnected());
    }

#endif
};

#ifndef _WIN32

TEST_F(ListenerUnixSocketTests, servesMqttOverTheSocketAndRemovesTheFileOnStop)
{
    const auto path = unixSocketPath();
    ::unlink(path.c_str());

    const auto broker = startUnixServer(path);
    ASSERT_TRUE(unixSocketFileExists(path)) << "the broker should have created the socket file";

    // A subscriber and a publisher on the same socket, as on any other listener: the broker has to
    // route the message between two connections it accepted over the file.
    Semaphore     subscribed;
    Semaphore     delivered;
    MqttClient    subscriber(logEngine());
    MqttClient    publisher(logEngine());
    atomic_size_t received {0};

    subscriber.onAck([&subscribed](const SMessage& message)
                     {
                         if (message->is(Message::Type::SubscribeAck))
                         {
                             subscribed.post();
                         }
                     });
    subscriber.onMessage([&delivered, &received](const SPublishMessage&)
                         {
                             ++received;
                             delivered.post();
                         });

    connectUnixClient(subscriber, "unix-subscriber", path);
    subscriber.subscribe(Destination(MqttClient::getTopic("unix/listener"), SubscriptionOptions(Qos::Qos0)));
    ASSERT_TRUE(subscribed.wait_for(3s)) << "no SUBACK arrived over the socket";

    connectUnixClient(publisher, "unix-publisher", path);
    publisher.publish(MqttClient::getTopic("unix/listener"), Buffer("over the socket"), Qos::Qos0);
    ASSERT_TRUE(delivered.wait_for(3s)) << "the message published over the socket never arrived";
    EXPECT_EQ(1U, received.load());

    // The connection is counted against the listener's own key, not against a port: this is the
    // wiring a port-keyed policy silently got wrong.
    const auto listenerCount = broker->listenerConnectionCount(unixListenerKey(path));
    EXPECT_GE(listenerCount, 1U) << "the Unix-domain listener's clients are not counted";

    subscriber.disconnect();
    publisher.disconnect();

    broker->stopServer();
    EXPECT_FALSE(unixSocketFileExists(path)) << "stopping the broker should remove the socket file";
}

TEST_F(ListenerUnixSocketTests, refusesToStartOnASocketFileThatAlreadyExistsAndNamesItsOwner)
{
    // A file at the path may belong to a broker that is still listening. It is refused, and never
    // removed: the message names the path and the owner, which is what an operator acts on.
    const auto path = unixSocketPath();
    ::unlink(path.c_str());
    ASSERT_EQ(0, ::close(::open(path.c_str(), O_CREAT | O_WRONLY, 0600)));

    try
    {
        checkUnixSocketPathFree("Listener 'Local socket'", path);
        FAIL() << "an existing file at the socket path must be refused";
    }
    catch (const Exception& exception)
    {
        const string message(exception.what());
        EXPECT_NE(message.find(path), string::npos) << message;
        EXPECT_NE(message.find("already exists"), string::npos) << message;
        EXPECT_NE(message.find("uid"), string::npos) << message;
        EXPECT_NE(message.find("not removed automatically"), string::npos) << message;
    }
    EXPECT_TRUE(unixSocketFileExists(path)) << "the refusal must not remove the file it refused";

    // A path with no file at it is free, and says so by not throwing.
    const auto freePath = path + ".free";
    ::unlink(freePath.c_str());
    EXPECT_NO_THROW(checkUnixSocketPathFree("Listener 'Local socket'", freePath));

    ::unlink(path.c_str());
}

TEST_F(ListenerUnixSocketTests, refusesTwoListenersOnOnePathBeforeEitherOpens)
{
    // The loader refuses this pair, but a configuration can also be built by a program - this suite
    // builds one - and then nothing has validated the list. The start refuses it itself, before
    // either listener opens, and names both: bind() would say only that the path is in use.
    const auto path = unixSocketPath();
    ::unlink(path.c_str());

    try
    {
        createServer(UnixSuiteTcpPort, 0, 0, true, "listener-unix-duplicate", "user", "secret",
                     LogPriority::Info, false, false,
                     [&path](Settings& settings)
                     {
                         for (int i = 0; i < 2; ++i)
                         {
                             CListener listener;
                             listener.m_id.setInt64(10 + i);
                             listener.m_name = "Socket " + std::to_string(i + 1);
                             listener.m_protocol = "MQTT";
                             listener.m_path = path;
                             listener.m_threads.setInt64(1);
                             listener.m_enable.setBool(true);
                             settings.m_connections.m_listener.push_back(listener);
                         }
                     });
        FAIL() << "two listeners naming one socket path must be refused at start";
    }
    catch (const std::exception& exception)
    {
        const string message(exception.what());
        EXPECT_NE(message.find(path), string::npos) << message;
        EXPECT_NE(message.find("name the same"), string::npos) << message;
        EXPECT_NE(message.find("Socket 1"), string::npos) << message;
        EXPECT_NE(message.find("Socket 2"), string::npos) << message;
    }
    EXPECT_FALSE(unixSocketFileExists(path)) << "a refused pair must not leave a socket file behind";
}

#endif

} // namespace xmq
