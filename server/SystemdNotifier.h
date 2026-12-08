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

#pragma once

#include <chrono>
#include <cstdint>
#include <functional>
#include <string>
#include <string_view>

#include "base/xmq.h"

namespace xmq {

/**
 * @brief One beat per broker scan, which the service watchdog watches.
 *
 * The scan thread that publishes $SYS metrics takes the broker's locks and reaches the subscription
 * manager once a second, so a beat is evidence that the broker is doing its work rather than merely
 * that the process exists. The service watchdog sends WATCHDOG=1 only while this counter advances:
 * a broker whose scan has stopped is a broker whose supervisor should restart it.
 */
struct XMQ_EXPORT ServiceHeartbeat final
{
    /**
     * @brief Record one completed scan.
     */
    static void beat();

    /**
     * @brief How many scans have completed since the process started.
     */
    [[nodiscard]] static std::uint64_t count();

    /**
     * @brief Whether a broker is running, so that a scan is expected to complete.
     *
     * A broker can be stopped and started again from the configuration interface without the
     * process ending, and the watchdog must not read the silence of a deliberately stopped broker
     * as a hang: while this is false the pings continue regardless of the counter.
     *
     * @param value             True once a broker is serving, false once it has stopped.
     */
    static void expected(bool value);

    /**
     * @brief Whether a broker is running.
     */
    [[nodiscard]] static bool expected();
};

/**
 * @brief The notification protocol a service manager uses to supervise this process.
 *
 * Implemented directly over an AF_UNIX datagram socket rather than through libsystemd: the packages
 * must not gain a build dependency, and the broker builds on FreeBSD and Windows too, where the
 * whole class is a no-op. Everything is taken from the environment the manager sets up:
 * NOTIFY_SOCKET (the socket), WATCHDOG_USEC (the interval) and WATCHDOG_PID (which process the
 * watchdog is for).
 *
 * Nothing here throws, blocks or is reported as an error: a manager that stops reading its socket
 * must never stall the broker, and a broker that cannot notify is a broker that was not started by
 * such a manager in the first place.
 */
class XMQ_EXPORT SystemdNotifier final
{
public:
    /**
     * @brief Whether a service manager asked to be notified.
     */
    [[nodiscard]] static bool available();

    /**
     * @brief Tell the manager the process is up and serving.
     * @param status            Line the manager shows in `systemctl status`; may be empty.
     */
    static void ready(std::string_view status);

    /**
     * @brief Tell the manager the process is shutting down on purpose.
     *
     * Sent before the shutdown rather than after it: the manager disables its watchdog on this
     * message, and a stop that takes minutes - closing hundreds of thousands of sessions - must not
     * be mistaken for a hang.
     *
     * @param status            Line the manager shows in `systemctl status`; may be empty.
     */
    static void stopping(std::string_view status);

    /**
     * @brief Update the status line without changing the state.
     */
    static void status(std::string_view text);

    /**
     * @brief Tell the manager the process is alive.
     */
    static void watchdog();

    /**
     * @brief How often the watchdog should be pinged, from WATCHDOG_USEC.
     *
     * A third of the interval the manager allows, which leaves two missed pings of margin before it
     * decides the process is gone.
     *
     * @return the interval, or 0 when no watchdog is configured for this process.
     */
    [[nodiscard]] static std::chrono::milliseconds watchdogInterval();

    /**
     * @brief Start the thread that pings the manager, if a watchdog is configured.
     *
     * @param report                  Receives the reason when a ping is withheld; may be empty.
     */
    static void startWatchdog(std::function<void(const std::string&)> report = {});

    /**
     * @brief Stop the watchdog thread. Doing it twice, or when it never ran, is harmless.
     */
    static void stopWatchdog();
};

} // namespace xmq
