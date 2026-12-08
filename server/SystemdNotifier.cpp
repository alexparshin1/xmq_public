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

#include "SystemdNotifier.h"

#include <sptk5/threads/Flag.h>
#include <sptk5/threads/JoiningThread.h>

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <string>
#include <thread>

#ifndef _WIN32
#include <cstddef>
#include <fcntl.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>
#endif

using namespace std;

namespace xmq {

namespace {

/// Advanced by the broker's scan thread, read by the watchdog thread.
atomic<uint64_t> heartbeatCounter {0};
/// Whether a broker is running, so that a beat is expected.
atomic_bool heartbeatExpected {false};

#ifndef _WIN32

/**
 * @brief Sends one notification message to the manager that started this process.
 *
 * The address is the one systemd puts in NOTIFY_SOCKET: a filesystem path, or an abstract-namespace
 * name preceded by '@'. A new socket per message keeps this free of shared state; it is created
 * close-on-exec and non-blocking so that a manager which stopped reading can neither stall the
 * broker nor leak the descriptor into a child.
 *
 * @param text  The message body, one KEY=VALUE per line.
 * @return true when a manager was asked and took the message.
 */
bool sendNotification(const string& text) noexcept
{
    const char* socketPath = getenv("NOTIFY_SOCKET");
    if (socketPath == nullptr || *socketPath == '\0')
    {
        return false;
    }

    const size_t pathLength = strlen(socketPath);
    // '@name' is the abstract namespace: one leading '@' is replaced by the NUL that starts the
    // name, so the name itself is one byte shorter than the text in the environment.
    const bool abstractName = socketPath[0] == '@';

    sockaddr_un address {};
    address.sun_family = AF_UNIX;
    if (abstractName)
    {
        if (pathLength > sizeof(address.sun_path))
        {
            return false;
        }
        address.sun_path[0] = '\0';
        memcpy(address.sun_path + 1, socketPath + 1, pathLength - 1);
    }
    else
    {
        if (pathLength >= sizeof(address.sun_path))
        {
            return false;
        }
        memcpy(address.sun_path, socketPath, pathLength);
        address.sun_path[pathLength] = '\0';
    }
    const auto addressLength = static_cast<socklen_t>(offsetof(sockaddr_un, sun_path)) +
                               static_cast<socklen_t>(abstractName ? pathLength : pathLength + 1);

    const int descriptor = ::socket(AF_UNIX, SOCK_DGRAM, 0);
    if (descriptor < 0)
    {
        return false;
    }
    (void) fcntl(descriptor, F_SETFD, FD_CLOEXEC);
    (void) fcntl(descriptor, F_SETFL, O_NONBLOCK);

#ifdef MSG_NOSIGNAL
    constexpr int flags = MSG_NOSIGNAL;
#else
    constexpr int flags = 0;
#endif
    const bool sent = ::connect(descriptor, reinterpret_cast<const sockaddr*>(&address), addressLength) == 0 &&
                      ::send(descriptor, text.data(), text.size(), flags) == static_cast<ssize_t>(text.size());
    ::close(descriptor);
    return sent;
}

#else

bool sendNotification(const string& /*text*/) noexcept
{
    return false;
}

#endif

/**
 * @brief Appends one KEY=VALUE line, if the value says anything.
 */
void appendField(string& message, const char* name, const string_view value)
{
    if (value.empty())
    {
        return;
    }
    message += name;
    message += '=';
    message += value;
    message += '\n';
}

/**
 * @brief Appends a STATUS= line, if the text says anything.
 */
void appendStatus(string& message, const string_view text)
{
    appendField(message, "STATUS", text);
}

#ifndef _WIN32

/// Guards the thread's life cycle, not the messages: those need no shared state.
mutex               watchdogMutex;
sptk::Flag          watchdogStop {false};
sptk::JoiningThread watchdogThread;
bool                watchdogRunning {false};

/**
 * @brief Stops the thread at exit, before the thread object is destroyed.
 *
 * JoiningThread joins in its destructor, so a process that leaves without stopWatchdog() - an
 * exception thrown during startup, say - would otherwise hang at exit on a thread still waiting for
 * a stop that never comes. Static destructors run in reverse declaration order, so this one runs
 * first.
 */
struct WatchdogExitGuard
{
    ~WatchdogExitGuard()
    {
        watchdogStop.set(true);
    }
};

WatchdogExitGuard watchdogExitGuard;

#endif

} // namespace

void ServiceHeartbeat::beat()
{
    heartbeatCounter.fetch_add(1, memory_order_relaxed);
}

uint64_t ServiceHeartbeat::count()
{
    return heartbeatCounter.load(memory_order_relaxed);
}

void ServiceHeartbeat::expected(const bool value)
{
    heartbeatExpected.store(value, memory_order_relaxed);
}

bool ServiceHeartbeat::expected()
{
    return heartbeatExpected.load(memory_order_relaxed);
}

bool SystemdNotifier::available()
{
    const char* socketPath = getenv("NOTIFY_SOCKET");
    return socketPath != nullptr && *socketPath != '\0';
}

void SystemdNotifier::ready(const string_view status)
{
    string message = "READY=1\n";
    appendStatus(message, status);
    (void) sendNotification(message);
}

void SystemdNotifier::stopping(const string_view status)
{
    string message = "STOPPING=1\n";
    appendStatus(message, status);
    (void) sendNotification(message);
}

void SystemdNotifier::status(const string_view text)
{
    string message;
    appendStatus(message, text);
    if (!message.empty())
    {
        (void) sendNotification(message);
    }
}

void SystemdNotifier::watchdog()
{
    (void) sendNotification("WATCHDOG=1\n");
}

chrono::milliseconds SystemdNotifier::watchdogInterval()
{
    const char* usec = getenv("WATCHDOG_USEC");
    char*       end = nullptr;
    if (usec == nullptr || *usec == '\0')
    {
        return chrono::milliseconds::zero();
    }
    errno = 0;
    const auto microseconds = strtoull(usec, &end, 10);
    if (errno != 0 || end == usec || *end != '\0' || microseconds == 0)
    {
        return chrono::milliseconds::zero();
    }

#ifndef _WIN32
    // A manager names the process its watchdog is for. Anything else is somebody else's watchdog,
    // and answering it would keep a process alive that is not the one being supervised.
    if (const char* pid = getenv("WATCHDOG_PID"); pid != nullptr && *pid != '\0')
    {
        char*           pidEnd = nullptr;
        const long long expected = strtoll(pid, &pidEnd, 10);
        if (pidEnd == pid || *pidEnd != '\0' || expected != static_cast<long long>(getpid()))
        {
            return chrono::milliseconds::zero();
        }
    }
#endif

    // A third of what the manager allows: two pings may be missed before it acts on the third.
    const auto interval = chrono::milliseconds(static_cast<long long>(microseconds / 1000 / 3));
    return max(interval, chrono::milliseconds(500));
}

void SystemdNotifier::startWatchdog(std::function<void(const std::string&)> report)
{
    const auto interval = watchdogInterval();
    if (interval.count() == 0)
    {
        if (report)
        {
            report("No service watchdog: WATCHDOG_USEC is not set for this process.");
        }
        return;
    }

#ifndef _WIN32
    const scoped_lock lock(watchdogMutex);
    if (watchdogRunning)
    {
        return;
    }

    watchdogStop.set(false);
    watchdogRunning = true;
    watchdogThread = sptk::JoiningThread(
        [interval, report = std::move(report)]
        {
            uint64_t lastBeat = ServiceHeartbeat::count();
            bool     stalled = false;
            while (!watchdogStop.wait_for(true, interval))
            {
                // The counter only has to advance while a broker is running. A broker stopped from
                // the configuration interface is silent on purpose, and a watchdog that killed the
                // process for it would take away the interface the operator repairs it with.
                if (ServiceHeartbeat::expected())
                {
                    const auto beats = ServiceHeartbeat::count();
                    if (beats == lastBeat)
                    {
                        // Said once per stall, not once per missed ping: a broker stuck for an hour
                        // would otherwise fill the journal with the same line and bury the reason.
                        if (!stalled && report)
                        {
                            report("Not notifying the service watchdog: the broker's one-second scan "
                                   "has not advanced, so the broker is not doing its work.");
                        }
                        stalled = true;
                        continue;
                    }
                    lastBeat = beats;
                    stalled = false;
                }
                SystemdNotifier::watchdog();
            }
        });
#endif
}

void SystemdNotifier::stopWatchdog()
{
#ifndef _WIN32
    {
        const scoped_lock lock(watchdogMutex);
        if (!watchdogRunning)
        {
            return;
        }
        watchdogStop.set(true);
    }
    // Joined outside the lock: the thread reads no state this class owns, and a join under the lock
    // would hold it for as long as the thread takes to notice.
    watchdogThread.join();

    const scoped_lock lock(watchdogMutex);
    watchdogRunning = false;
#endif
}

} // namespace xmq
