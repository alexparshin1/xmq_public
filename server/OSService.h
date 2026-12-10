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
#include <functional>

#include "ServerController.h"
#include "base/xmq.h"
#include <atomic>
#include <sptk5/cutils>

namespace xmq {

class IServerController;

/**
 * OS Service
 *
 * Singleton class that starts and stops service using OS-specific methods.
 * Supports Windows, Linux, and BSD.
 */
class XMQ_EXPORT OSService
{
public:
    static IServerController* m_controlledServer; ///< Controlled server

    /**
     * @brief Constructor.
     * @param logEngine        External logger.
     * @param logPrefix        Log prefix.
     * @param daemon           The 'run as daemon' flag.
     */
    OSService(sptk::LogEngine& logEngine, const sptk::String& logPrefix, bool daemon);

    /**
     * @brief Set controlled server.
     * @param controlledServer Controlled server.
     */
    static void setServerController(IServerController* controlledServer);

    /**
     * @brief Request termination of the running service.
     *
     * Async-signal-safe: only stores to lock-free atomics. The service loop observes them and
     * performs the actual (lock-taking, thread-joining) shutdown on its own thread. Safe to call
     * from a signal handler.
     *
     * @param signal            The signal that asked for it, or 0 when no signal did. Logged by
     *                          the service loop as the reason the server stopped.
     */
    static void requestTermination(int signal = 0);

    /**
     * @brief Whether termination has been requested via requestTermination().
     */
    static bool terminationRequested();

    /**
     * @brief The signal passed to requestTermination(), or 0 if none was.
     */
    static int terminationSignal();

    /**
     * @brief Request a reload - reread extension configuration and rotate the log - as SIGHUP
     * conventionally asks a daemon to do.
     *
     * Async-signal-safe: only sets a lock-free atomic flag. The service loop observes it and does
     * the actual work on its own thread. Safe to call from a signal handler.
     */
    static void requestReload();

    /**
     * @brief The exit code a node exits with after joining a cluster: the
     * configuration is applied and the process must restart to read it. The service manager
     * (systemd Restart=always, FreeBSD daemon -r) brings it back; the code says why it went.
     */
    static constexpr int RestartExitCode = 78;

    /**
     * @brief Ask the service loop to end the process so that the service manager starts it again,
     * as joining a cluster needs: the new configuration is on disk, and only a fresh
     * process reads it whole.
     */
    static void requestRestart();

    /// Queue authenticated peer actions for the controller thread, which can safely stop MQTT.
    static void queueNodeAction(const sptk::String& nodeId, const sptk::String& database,
                                const sptk::String& action);
    static void processNodeActions(IServerController& controller);
    static void queueNodeTask(const sptk::String& nodeId, const sptk::String& database,
                              std::function<void(IServerController&)> task);

    /**
     * @brief Whether a restart was requested - the service loop's answer to how it ended.
     */
    static bool restartRequested();

    /**
     * @brief Take the pending reload request, if there is one.
     *
     * Clears the flag as it reads it, so the service loop's next poll sees no request until
     * another SIGHUP sets one - a reload is serviced once per signal, not repeated.
     *
     * @return true if a reload was pending.
     */
    static bool takeReloadRequest();

    /**
     * @brief Request a statistics snapshot in the log - what SIGUSR1 asks for.
     *
     * Async-signal-safe, for the same reason as requestReload(): only a lock-free flag is set.
     * The service loop reads the counters and writes them, since reading them takes the
     * controller's lock and a log write is not something a signal handler may do.
     */
    static void requestStatistics();

    /**
     * @brief Take the pending statistics request, if there is one.
     * @return true if a snapshot was asked for.
     */
    static bool takeStatisticsRequest();

    /**
     * @brief Switch the process to another account once the broker is running.
     *
     * Sockets, the log and the storage connections are open by then, which is the point of doing
     * it here rather than in main(): a process that drops its privileges before binding is a
     * process that cannot bind a port below 1024 and cannot read a key file root owns. An empty
     * user leaves the process as it is.
     */
    void setPrivilegeDrop(std::string user, std::string group);

    /**
     * @brief Execute service.
     */
    /**
     * @brief Run the service until it is asked to stop. Returns the process exit code: 0 for a
     * clean stop, RestartExitCode when the configuration changed and a restart is wanted.
     */
    int execute();

    /**
     * @brief Terminate service.
     */
    void terminate();

    /**
     * @brief Install service (Windows only).
     */
    void installService();

    /**
     * @brief Uninstall service (Windows only).
     */
    void uninstallService();

private:
    static std::atomic_bool s_terminationRequested; ///< Set by requestTermination(); polled by the service loop.
    static std::atomic_int  s_terminationSignal;    ///< The signal that requested termination, 0 if none.
    static std::atomic_bool s_reloadRequested;      ///< Set by requestReload(); taken (and cleared) by the service loop.
    static std::atomic_bool s_statisticsRequested;  ///< Set by requestStatistics(); taken (and cleared) by the service loop.

    /// Applies setPrivilegeDrop() once the broker has started serving.
    void dropPrivileges();

    sptk::Logger m_logger;          ///< External logger
    bool         m_runAsService;    ///< Run-as-service flag
    std::string  m_privilegeUser;   ///< Account to switch to, empty when none was asked for.
    std::string  m_privilegeGroup;  ///< Group to switch to, empty for the account's own.

    /**
     * @brief Service function.
     */
    void runService();
};

} // namespace xmq
