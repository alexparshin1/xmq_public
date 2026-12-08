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

#include "server/SystemdNotifier.h"

#include <gtest/gtest.h>

#include <chrono>
#include <cstddef>
#include <cstdlib>
#include <cstring>
#include <string>

#ifndef _WIN32
#include <sys/socket.h>
#include <sys/time.h>
#include <sys/un.h>
#include <unistd.h>
#endif

using namespace std;
using namespace std::chrono_literals;
using namespace xmq;

#ifndef _WIN32

namespace {

/**
 * @brief Stands in for the service manager: owns a datagram socket, points NOTIFY_SOCKET at it and
 * hands back what the notifier sent.
 *
 * The notifier reads the environment, so every test here sets it up and puts it back; the tests run
 * in one process, and a variable left behind would silently decide another test's result.
 */
class SystemdNotifierTests : public ::testing::Test
{
protected:
    int    m_receiver { -1 };
    string m_socketPath;
    bool   m_hadNotifySocket { false };
    string m_savedNotifySocket;

    void SetUp() override
    {
        if (const char* existing = getenv("NOTIFY_SOCKET"); existing != nullptr)
        {
            m_hadNotifySocket = true;
            m_savedNotifySocket = existing;
        }

        m_socketPath = "/tmp/xmq-notify-" + to_string(getpid()) + ".sock";
        unlink(m_socketPath.c_str());

        m_receiver = ::socket(AF_UNIX, SOCK_DGRAM, 0);
        ASSERT_GE(m_receiver, 0);

        sockaddr_un address {};
        address.sun_family = AF_UNIX;
        ASSERT_LT(m_socketPath.size(), sizeof(address.sun_path));
        memcpy(address.sun_path, m_socketPath.c_str(), m_socketPath.size() + 1);
        ASSERT_EQ(::bind(m_receiver, reinterpret_cast<const sockaddr*>(&address),
                         static_cast<socklen_t>(offsetof(sockaddr_un, sun_path) + m_socketPath.size() + 1)), 0);

        setenv("NOTIFY_SOCKET", m_socketPath.c_str(), 1);
        unsetenv("WATCHDOG_USEC");
        unsetenv("WATCHDOG_PID");
    }

    void TearDown() override
    {
        SystemdNotifier::stopWatchdog();
        ServiceHeartbeat::expected(false);

        if (m_receiver >= 0)
        {
            ::close(m_receiver);
            m_receiver = -1;
        }
        unlink(m_socketPath.c_str());

        if (m_hadNotifySocket)
        {
            setenv("NOTIFY_SOCKET", m_savedNotifySocket.c_str(), 1);
        }
        else
        {
            unsetenv("NOTIFY_SOCKET");
        }
        unsetenv("WATCHDOG_USEC");
        unsetenv("WATCHDOG_PID");
    }

    /**
     * @brief One datagram from the notifier, or an empty string when none arrived in time.
     */
    string receive(const chrono::milliseconds timeout = 2000ms)
    {
        timeval value {};
        value.tv_sec = static_cast<time_t>(timeout.count() / 1000);
        value.tv_usec = static_cast<suseconds_t>((timeout.count() % 1000) * 1000);
        (void) setsockopt(m_receiver, SOL_SOCKET, SO_RCVTIMEO, &value, sizeof(value));

        char       buffer[512] {};
        const auto received = ::recv(m_receiver, buffer, sizeof(buffer) - 1, 0);
        return received > 0 ? string(buffer, static_cast<size_t>(received)) : string();
    }

    static bool hasLine(const string& message, const string& line)
    {
        return message.find(line) != string::npos;
    }
};

} // namespace

TEST_F(SystemdNotifierTests, ReadyCarriesTheStatusLine)
{
    SystemdNotifier::ready("MQTT broker is serving");

    const auto message = receive();
    EXPECT_TRUE(hasLine(message, "READY=1"));
    EXPECT_TRUE(hasLine(message, "STATUS=MQTT broker is serving"));
}

TEST_F(SystemdNotifierTests, StoppingCarriesTheStatusLine)
{
    SystemdNotifier::stopping("Stopping");

    const auto message = receive();
    EXPECT_TRUE(hasLine(message, "STOPPING=1"));
    EXPECT_TRUE(hasLine(message, "STATUS=Stopping"));
}

TEST_F(SystemdNotifierTests, WatchdogPingIsItsOwnMessage)
{
    SystemdNotifier::watchdog();

    const auto message = receive();
    EXPECT_TRUE(hasLine(message, "WATCHDOG=1"));
    // A ping says nothing about state: a manager that saw READY here would be told twice that the
    // service had just started.
    EXPECT_FALSE(hasLine(message, "READY=1"));
}

TEST_F(SystemdNotifierTests, NothingIsSentWithoutANotificationSocket)
{
    unsetenv("NOTIFY_SOCKET");

    EXPECT_FALSE(SystemdNotifier::available());
    // Every call is a no-op: a broker started by hand, by an init script or in a container has no
    // manager to talk to, and that must not be an error.
    SystemdNotifier::ready("unused");
    SystemdNotifier::watchdog();
    SystemdNotifier::stopping("unused");
    EXPECT_TRUE(receive(300ms).empty());
}

TEST_F(SystemdNotifierTests, AbstractNamespaceAddressIsAccepted)
{
#if !defined(__linux__)
    // The abstract namespace is a Linux feature: elsewhere a sun_path starting with a NUL is a
    // path of zero length, and bind() refuses it. FreeBSD has no systemd to pass such a name in the
    // first place, so there is nothing to check here - the manager that would do it does not exist.
    GTEST_SKIP() << "The abstract namespace is Linux-only, and so is systemd";
#endif

    // systemd can pass the socket as an abstract name, '@name'. Rebind this test's receiver there
    // and point the notifier at it the same way.
    ::close(m_receiver);
    m_receiver = ::socket(AF_UNIX, SOCK_DGRAM, 0);
    ASSERT_GE(m_receiver, 0);

    const string name = "xmq-notify-test-" + to_string(getpid());
    sockaddr_un  address {};
    address.sun_family = AF_UNIX;
    ASSERT_LT(name.size(), sizeof(address.sun_path));
    address.sun_path[0] = '\0';
    memcpy(address.sun_path + 1, name.c_str(), name.size());
    ASSERT_EQ(::bind(m_receiver, reinterpret_cast<const sockaddr*>(&address),
                     static_cast<socklen_t>(offsetof(sockaddr_un, sun_path) + 1 + name.size())), 0);

    const string abstractPath = "@" + name;
    setenv("NOTIFY_SOCKET", abstractPath.c_str(), 1);

    SystemdNotifier::ready("abstract");

    const auto message = receive();
    EXPECT_TRUE(hasLine(message, "READY=1"));
}

TEST_F(SystemdNotifierTests, IntervalIsAThirdOfWhatTheManagerAllows)
{
    EXPECT_EQ(SystemdNotifier::watchdogInterval().count(), 0);

    setenv("WATCHDOG_USEC", "30000000", 1); // 30 s allowed -> a 10 s ping interval
    EXPECT_EQ(SystemdNotifier::watchdogInterval(), 10000ms);

    setenv("WATCHDOG_USEC", "not-a-number", 1);
    EXPECT_EQ(SystemdNotifier::watchdogInterval().count(), 0);

    // A watchdog meant for another process is not ours to answer.
    setenv("WATCHDOG_USEC", "30000000", 1);
    setenv("WATCHDOG_PID", to_string(getpid() + 1).c_str(), 1);
    EXPECT_EQ(SystemdNotifier::watchdogInterval().count(), 0);
    setenv("WATCHDOG_PID", to_string(getpid()).c_str(), 1);
    EXPECT_EQ(SystemdNotifier::watchdogInterval(), 10000ms);

    // Never faster than twice a second, however small the manager's allowance is.
    setenv("WATCHDOG_USEC", "600", 1);
    EXPECT_EQ(SystemdNotifier::watchdogInterval(), 500ms);
}

TEST_F(SystemdNotifierTests, PingsWhileTheBrokerScanAdvances)
{
    setenv("WATCHDOG_USEC", "1500000", 1); // a 500 ms ping interval
    ServiceHeartbeat::expected(true);
    SystemdNotifier::startWatchdog();

    // No scan has completed since the watchdog started, so nothing is claimed before one does.
    EXPECT_TRUE(receive(300ms).empty());

    ServiceHeartbeat::beat();
    const auto message = receive(3s);
    EXPECT_TRUE(hasLine(message, "WATCHDOG=1"));
}

TEST_F(SystemdNotifierTests, NothingIsClaimedWhileTheBrokerScanIsStuck)
{
    setenv("WATCHDOG_USEC", "3000000", 1); // a 1 s ping interval
    ServiceHeartbeat::expected(true);
    SystemdNotifier::startWatchdog();

    // Three times the interval without a beat: every tick is withheld, and the manager is left to
    // conclude what it must.
    for (int attempt = 0; attempt < 3; ++attempt)
    {
        EXPECT_TRUE(receive(1000ms).empty()) << "a ping was sent without a heartbeat";
    }

    ServiceHeartbeat::beat();
    const auto message = receive(3s);
    EXPECT_TRUE(hasLine(message, "WATCHDOG=1")) << "the ping did not resume after the scan advanced";
}

TEST_F(SystemdNotifierTests, PingsWithoutABrokerWhenNoneIsRunning)
{
    // No broker: the configuration interface alone is up, and there is nothing that could lag
    // behind. The watchdog is told that, so the process is pinged regardless of the scan.
    setenv("WATCHDOG_USEC", "1500000", 1);
    ServiceHeartbeat::expected(false);
    SystemdNotifier::startWatchdog();

    const auto message = receive(3s);
    EXPECT_TRUE(hasLine(message, "WATCHDOG=1"));
}

#else

TEST(SystemdNotifier, IsUnavailableOnThisPlatform)
{
    // Windows has no notification socket and no service manager that speaks this protocol; the
    // notifier is a no-op there by design.
    GTEST_SKIP() << "systemd notification is POSIX-only";
}

#endif
