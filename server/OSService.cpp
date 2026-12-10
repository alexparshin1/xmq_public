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

#include "OSService.h"
#include "ControlService.h"
#include "Settings/ClusterStore.h"
#include "StatisticsReport.h"
#include "SystemdNotifier.h"
#include <mutex>
#include <vector>
#include <csignal>

#ifndef _WIN32
#include <grp.h>
#include <pwd.h>
#include <unistd.h>
#endif

using namespace std;
using namespace sptk;
using namespace xmq;

IServerController* OSService::m_controlledServer;
std::atomic_bool   OSService::s_terminationRequested {false};
std::atomic_int    OSService::s_terminationSignal {0};
std::atomic_bool   OSService::s_reloadRequested {false};
std::atomic_bool   OSService::s_statisticsRequested {false};

// Stored from a signal handler, which is only safe for an atomic that never takes a lock.
static_assert(std::atomic_int::is_always_lock_free);

namespace {
std::atomic<bool> restartRequestedFlag {false};
struct NodeAction { String nodeId, database, action; std::function<void(IServerController&)> task; };
mutex nodeActionsMutex;
vector<NodeAction> nodeActions;
}

void OSService::queueNodeAction(const String& nodeId, const String& database, const String& action)
{
    const scoped_lock lock(nodeActionsMutex);
    for (const auto& pending: nodeActions)
    {
        if (pending.nodeId == nodeId)
        {
            if (pending.database == database && pending.action == action) return;
            throw Exception("Another action is already pending for this node.");
        }
    }
    nodeActions.push_back({nodeId, database, action});
}

void OSService::queueNodeTask(const String& nodeId, const String& database, std::function<void(IServerController&)> task)
{
    const scoped_lock lock(nodeActionsMutex);
    for (const auto& pending: nodeActions)
        if (pending.nodeId == nodeId) throw Exception("Another action is already pending for this node.");
    nodeActions.push_back({nodeId, database, "", std::move(task)});
}

void OSService::processNodeActions(IServerController& controller)
{
    vector<NodeAction> ready;
    const auto settings = controller.getSettings();
    {
        const scoped_lock lock(nodeActionsMutex);
        for (auto it = nodeActions.begin(); it != nodeActions.end();)
        {
            if (it->nodeId == settings->nodeIdentity())
            {
                ready.push_back(*it);
                it = nodeActions.erase(it);
            }
            else
            {
                ++it;
            }
        }
    }
    for (const auto& pending: ready)
    {
        try
        {
            if (pending.database != settings->userDatabaseUri())
            {
                throw Exception("The node's accounts database changed before executing the action.");
            }
            if (pending.task) pending.task(controller);
            else
            {
                ControlService control(&controller);
                control.applyLocalClusterAction(pending.action);
            }
        }
        catch (const std::exception& error)
        {
            if (pending.task) settings->nodeSettingsStatus(false, "Settings were not applied: the queued update could not execute.");
            if (Server* server = controller.getServer())
            {
                server->logMessage(LogSubject::ServerEvents, LogPriority::Error,
                                   std::string("Selected node action failed: ") + error.what() + ".");
            }
            else
            {
                CERR("Selected node action failed: " << error.what());
            }
            try
            {
                if (pending.database != settings->userDatabaseUri()) continue;
                ClusterStore store(settings->accountsPool());
                if (auto row = store.node(pending.nodeId))
                {
                    row->m_lastError = error.what();
                    store.updateNode(*row);
                }
            }
            catch (const std::exception&) {}
        }
    }
}

void OSService::requestRestart()
{
    restartRequestedFlag = true;
}

bool OSService::restartRequested()
{
    return restartRequestedFlag;
}

void OSService::requestTermination(const int signal)
{
    // The signal first: the service loop reads it once it has seen the flag.
    s_terminationSignal.store(signal, std::memory_order_relaxed);
    s_terminationRequested.store(true, std::memory_order_release);
}

bool OSService::terminationRequested()
{
    return s_terminationRequested.load(std::memory_order_acquire);
}

int OSService::terminationSignal()
{
    return s_terminationSignal.load(std::memory_order_relaxed);
}

void OSService::requestReload()
{
    s_reloadRequested.store(true, std::memory_order_release);
}

bool OSService::takeReloadRequest()
{
    return s_reloadRequested.exchange(false, std::memory_order_acq_rel);
}

void OSService::requestStatistics()
{
    s_statisticsRequested.store(true, std::memory_order_release);
}

bool OSService::takeStatisticsRequest()
{
    return s_statisticsRequested.exchange(false, std::memory_order_acq_rel);
}

namespace {

/// The signals main() installs a handler for, by name; anything else by number.
String signalName(const int signal)
{
    switch (signal)
    {
        case SIGINT:
            return "SIGINT";
        case SIGTERM:
            return "SIGTERM";
#ifndef _WIN32
        case SIGHUP:
            return "SIGHUP";
        case SIGUSR1:
            return "SIGUSR1";
#endif
        default:
            return "signal " + to_string(signal);
    }
}

} // namespace

#ifdef _WIN32
namespace {

SERVICE_STATUS        g_ServiceStatus = {};
SERVICE_STATUS_HANDLE g_StatusHandle = nullptr;
HANDLE                g_ServiceStopEvent = INVALID_HANDLE_VALUE;

string serviceError;
} // namespace

VOID WINAPI ServiceMain(DWORD argc, LPTSTR* argv);

VOID WINAPI ServiceCtrlHandler(DWORD CtrlCode)
{
    if (CtrlCode == SERVICE_CONTROL_STOP && g_ServiceStatus.dwCurrentState == SERVICE_RUNNING)
    {
        Logger logger(*OSService::m_controlledServer->getLogEngine());
        // Terminating service here, and waiting for termination to complete
        logger.info("Received service stop command.");
        OSService::m_controlledServer->stopService();

        g_ServiceStatus.dwControlsAccepted = 0;
        g_ServiceStatus.dwCurrentState = SERVICE_STOP_PENDING;
        g_ServiceStatus.dwWin32ExitCode = 0;
        g_ServiceStatus.dwCheckPoint = 4;
        SetServiceStatus(g_StatusHandle, &g_ServiceStatus);

        // This will signal the worker thread to start shutting down
        SetEvent(g_ServiceStopEvent);
    }
}

VOID WINAPI ServiceMain(DWORD /*argc*/, LPTSTR* /*argv*/)
{
    serviceError = "";

    auto serviceName = OSService::m_controlledServer->getServiceName();
    g_StatusHandle = RegisterServiceCtrlHandler(serviceName.c_str(), ServiceCtrlHandler);
    if (g_StatusHandle == nullptr)
    {
        serviceError = "ServiceMain: RegisterServiceCtrlHandler returned error";
        return;
    }

    // Tell the service controller we are starting
    ZeroMemory(&g_ServiceStatus, sizeof(g_ServiceStatus));
    g_ServiceStatus.dwServiceType = SERVICE_WIN32_OWN_PROCESS;
    g_ServiceStatus.dwControlsAccepted = 0;
    g_ServiceStatus.dwCurrentState = SERVICE_START_PENDING;
    g_ServiceStatus.dwWin32ExitCode = 0;
    g_ServiceStatus.dwServiceSpecificExitCode = 0;
    g_ServiceStatus.dwCheckPoint = 0;
    SetServiceStatus(g_StatusHandle, &g_ServiceStatus);

    // Perform tasks necessary to start the service here
    OSService::m_controlledServer->startService();

    // Create stop event to wait on later.
    g_ServiceStopEvent = CreateEvent(nullptr, TRUE, FALSE, nullptr);
    if (g_ServiceStopEvent == nullptr)
    {
        serviceError = "ServiceMain: CreateEvent(g_ServiceStopEvent) returned error";
        g_ServiceStatus.dwCheckPoint = 0;
    }
    else
    {
        // Tell the service controller we are started
        g_ServiceStatus.dwControlsAccepted = SERVICE_ACCEPT_STOP;
        g_ServiceStatus.dwCurrentState = SERVICE_RUNNING;
        g_ServiceStatus.dwWin32ExitCode = 0;
        g_ServiceStatus.dwCheckPoint = 0;
        SetServiceStatus(g_StatusHandle, &g_ServiceStatus);

        //  Periodically check if the service has been requested to stop
        while (!OSService::restartRequested() && WaitForSingleObject(g_ServiceStopEvent, 1000) != WAIT_OBJECT_0)
        {
        }
        if (OSService::restartRequested())
        {
            OSService::m_controlledServer->stopService();
        }

        // Perform any cleanup tasks
        CloseHandle(g_ServiceStopEvent);

        g_ServiceStatus.dwCheckPoint = 3;
    }

    g_ServiceStatus.dwControlsAccepted = 0;
    g_ServiceStatus.dwCurrentState = SERVICE_STOPPED;
    g_ServiceStatus.dwWin32ExitCode = 0;
    SetServiceStatus(g_StatusHandle, &g_ServiceStatus);
}
#endif

OSService::OSService(LogEngine& logEngine, const String& logPrefix, const bool daemon)
    : m_logger(logEngine, logPrefix)
    , m_runAsService(daemon)
{
}

void OSService::setServerController(IServerController* controlledServer)
{
    m_controlledServer = controlledServer;
}

void OSService::runService()
{
    auto serviceName = m_controlledServer->getServiceName();

    if (m_controlledServer == nullptr)
    {
        m_logger.error(serviceName + " : server not set.");
        return;
    }

    m_logger.notice(serviceName + " starting.");

#ifdef _WIN32
    SERVICE_TABLE_ENTRY ServiceTable[] =
        {
            {bit_cast<LPSTR>(serviceName.c_str()), static_cast<LPSERVICE_MAIN_FUNCTIONA>(ServiceMain)},
            {nullptr, nullptr}};

    if (StartServiceCtrlDispatcher(ServiceTable) == FALSE)
    {
        // Get Windows last error
        LPCTSTR lpMsgBuf = nullptr;
        DWORD   dw = GetLastError();
        FormatMessage(
            FORMAT_MESSAGE_ALLOCATE_BUFFER | FORMAT_MESSAGE_FROM_SYSTEM | FORMAT_MESSAGE_IGNORE_INSERTS,
            nullptr,
            dw,
            MAKELANGID(LANG_NEUTRAL, SUBLANG_DEFAULT),
            reinterpret_cast<LPTSTR>(&lpMsgBuf),
            0, nullptr);
        if (lpMsgBuf)
        {
            m_logger.error(string(serviceName) + " returned error: " + string(lpMsgBuf) + ".");
        }
    }
#endif
    // Nothing for anything but Windows: elsewhere the broker always runs in the foreground and
    // execute() never comes here. See the note in main.cpp about the fork this used to do.
}

void OSService::setPrivilegeDrop(std::string user, std::string group)
{
    m_privilegeUser = std::move(user);
    m_privilegeGroup = std::move(group);
}

void OSService::dropPrivileges()
{
#ifdef _WIN32
    if (!m_privilegeUser.empty())
    {
        throw Exception("--user is not supported on Windows");
    }
#else
    if (m_privilegeUser.empty())
    {
        return;
    }

    const auto* account = getpwnam(m_privilegeUser.c_str());
    if (account == nullptr)
    {
        throw Exception("Unknown account '" + m_privilegeUser + "' given to --user");
    }

    auto groupId = account->pw_gid;
    if (!m_privilegeGroup.empty())
    {
        const auto* group = getgrnam(m_privilegeGroup.c_str());
        if (group == nullptr)
        {
            throw Exception("Unknown group '" + m_privilegeGroup + "' given to --group");
        }
        groupId = group->gr_gid;
    }

    if (geteuid() != 0)
    {
        // Started by a supervisor that already runs the broker as this account: nothing to do,
        // and saying so is what keeps the rest of the start from being read as a failure to drop.
        if (geteuid() == account->pw_uid && (m_privilegeGroup.empty() || getegid() == groupId))
        {
            m_logger.info("Already running as " + m_privilegeUser + "; no privilege drop needed.");
            return;
        }
        throw Exception("Switching to account '" + m_privilegeUser + "' requires starting as root");
    }

    // Group before user: after setuid() the process can no longer change its group, and setgid
    // would fail with the account already switched.
    if (initgroups(m_privilegeUser.c_str(), groupId) != 0)
    {
        throw Exception("Can't set the supplementary groups of '" + m_privilegeUser + "'");
    }
    if (setgid(groupId) != 0)
    {
        throw Exception("Can't switch to group id " + to_string(groupId));
    }
    if (setuid(account->pw_uid) != 0)
    {
        throw Exception("Can't switch to account '" + m_privilegeUser + "'");
    }

    // The kernel is asked what it actually did. A broker that believes it dropped privileges it
    // still holds is worse than one that never tried.
    if (getuid() != account->pw_uid || geteuid() != account->pw_uid)
    {
        throw Exception("Switching to account '" + m_privilegeUser + "' did not take effect");
    }

    m_logger.info("Switched to account " + m_privilegeUser + " (uid " + to_string(account->pw_uid) + ")" +
                  (m_privilegeGroup.empty() ? "" : ", group " + m_privilegeGroup) + ".");
#endif
}

int OSService::execute()
{
    m_logger.info("Starting.");
    if (m_runAsService)
    {

        runService();
    }
    else
    {
        m_controlledServer->startService();

        // After everything that needs privilege has been opened - listeners, the log, the storage
        // connections - and before the first client is served.
        dropPrivileges();

        // The service manager is waiting for READY before it calls the service started. Sent here
        // rather than deeper in the startup path because this is the point where everything that
        // can start has: the broker either runs or has been reported as unable to, and the
        // configuration interface is up either way.
        const bool mqttServing = m_controlledServer->getServer() != nullptr;
        SystemdNotifier::ready(mqttServing
                                   ? "MQTT broker is serving"
                                   : "MQTT broker did not start; the configuration interface is up");

        // The pings that follow are what turns a hung broker into a restart. They are withheld only
        // while the broker's scan falls behind; a broker that is not running at all - or was stopped
        // on purpose to repair its configuration - is still supervised, because the interface the
        // operator repairs it with must not be taken away.
        SystemdNotifier::startWatchdog([this](const std::string& message) { m_logger.warning(message); });
        if (const auto interval = SystemdNotifier::watchdogInterval(); interval.count() > 0)
        {
            m_logger.info("Service watchdog: notifying every " + to_string(interval.count()) + " ms.");
        }

        while (!terminationRequested() && !restartRequested() && !m_controlledServer->isStopped(chrono::seconds(1)))
        {
            // SIGHUP: re-read extension configuration and rotate the log, the way a daemon
            // conventionally does on this signal, instead of the broker quietly stopping - which
            // is what shared signalHandler with SIGTERM/SIGINT used to make it do.
            if (takeReloadRequest())
            {
                m_logger.info("Received SIGHUP, reloading.");

                // Accounts before the extensions that may cache them: an extension that answers from
                // a verified password is told about the change by accountsChanged(), and that has to
                // happen after the accounts themselves are current.
                try
                {
                    m_logger.info(m_controlledServer->reloadAccounts());
                }
                catch (const std::exception& e)
                {
                    m_logger.error(std::string("Cannot reload the accounts: ") + e.what());
                }

                const auto extensionsReport = m_controlledServer->reloadExtensions();
                for (const auto& note: extensionsReport.m_notes)
                {
                    m_logger.info(note);
                }
                for (const auto& problem: extensionsReport.m_problems)
                {
                    m_logger.error(problem);
                }
                m_controlledServer->rotateLog();
            }

            // SIGUSR1: the counters, written where a reader can find them after the event they
            // explain. The dashboard, Prometheus and $SYS answer "now"; only the log answers
            // "then", which is what an operator looking at a drop at 03:14 needs.
            if (takeStatisticsRequest())
            {
                m_logger.info("Received SIGUSR1, writing statistics.");

                const auto metrics = m_controlledServer->brokerMetrics();
                if (!metrics)
                {
                    m_logger.warning("No statistics: the MQTT broker is not running.");
                }
                else
                {
                    for (const auto& line: statisticsReport(*metrics))
                    {
                        m_logger.info(line);
                    }
                }
            }
        }
        // Said before the shutdown, so it is the line above "Server stopped." A clean stop with no
        // reason beside it reads as the broker deciding to quit: on 2026-09-28 three restarts by
        // needrestart during an AWS campaign looked exactly like that until systemd's journal was read.
        if (const auto signal = terminationSignal(); signal != 0)
        {
            m_logger.info("Received " + signalName(signal) + " (" + to_string(signal) + "), stopping the server.");
        }
        // Said before the shutdown, and it disables the manager's watchdog: closing hundreds of
        // thousands of sessions takes minutes, and a stop that long must not be read as a hang.
        SystemdNotifier::stopping("Stopping");
        SystemdNotifier::stopWatchdog();
        m_controlledServer->stopService();
    }

    if (restartRequested())
    {
        m_logger.info("The configuration changed; exiting to restart and read it.");
        return RestartExitCode;
    }
    return 0;
}

void OSService::terminate()
{
#ifdef _WIN32
    if (m_runAsService)
    {
        ServiceCtrlHandler(SERVICE_CONTROL_STOP);
        return;
    }
#else
    // Nothing to on Linux
#endif
}

void OSService::installService()
{
#ifdef _WIN32
    TCHAR szUnquotedPath[MAX_PATH];

    if (!GetModuleFileName(nullptr, szUnquotedPath, MAX_PATH))
    {
        throw SystemException("Cannot get module name");
    }

    // In case the path contains a space, it must be quoted so that
    // it is correctly interpreted. For example,
    // "d:\my share\myService.exe" should be specified as
    // ""d:\my share\myService.exe"".
    TCHAR szPath[MAX_PATH];
    snprintf(szPath, MAX_PATH, "\"%s\"", szUnquotedPath);

    SC_HANDLE schSCManager {nullptr};
    SC_HANDLE schService {nullptr};

    try
    {
        if (m_controlledServer == nullptr)
        {
            throw Exception("Controlled server is not set.");
        }

        // Get a handle to the SCM database.
        schSCManager = OpenSCManager(
            nullptr,                // local computer
            nullptr,                // ServicesActive database
            SC_MANAGER_ALL_ACCESS); // full access rights

        if (nullptr == schSCManager)
        {
            throw SystemException("OpenSCManager failed");
        }

        // Create the service
        schService = CreateService(
            schSCManager,                                        // SCM database
            m_controlledServer->getServiceName().c_str(),        // name of service
            m_controlledServer->getServiceDescription().c_str(), // service name to display
            SERVICE_ALL_ACCESS,                                  // desired access
            SERVICE_WIN32_OWN_PROCESS,                           // service type
            SERVICE_DEMAND_START,                                // start type
            SERVICE_ERROR_NORMAL,                                // error control type
            szPath,                                              // path to service's binary
            nullptr,                                             // no load ordering group
            nullptr,                                             // no tag identifier
            nullptr,                                             // no dependencies
            nullptr,                                             // LocalSystem account
            nullptr);                                            // no password

        if (schService == nullptr)
        {
            throw SystemException("CreateService failed");
        }
        puts("* Service installed successfully");
    }
    catch (const Exception& e)
    {
        m_logger.error(std::string(e.what()) + ".");
    }

    CloseServiceHandle(schService);
    CloseServiceHandle(schSCManager);
#endif
}

void OSService::uninstallService()
{
#ifdef _WIN32
    SC_HANDLE schSCManager {nullptr};
    SC_HANDLE schService {nullptr};

    try
    {
        if (m_controlledServer == nullptr)
        {
            throw Exception("Controlled server is not set.");
        }

        // Get a handle to the SCM database.
        schSCManager = OpenSCManager(
            nullptr,                // local computer
            nullptr,                // ServicesActive database
            SC_MANAGER_ALL_ACCESS); // full access rights

        if (nullptr == schSCManager)
        {
            throw SystemException("OpenSCManager failed");
        }

        // Open the service
        schService = OpenService(
            schSCManager,                                 // SCM database
            m_controlledServer->getServiceName().c_str(), // name of service
            SERVICE_ALL_ACCESS);                          // desired access
        if (schService == nullptr)
        {
            throw SystemException("OpenService failed");
        }

        if (DeleteService(schService))
        {
            puts("* Service uninstalled successfully");
        }
        else
        {
            throw SystemException("DeleteService failed");
        }
    }
    catch (const Exception& e)
    {
        m_logger.error(std::string(e.what()) + ".");
    }

    CloseServiceHandle(schService);
    CloseServiceHandle(schSCManager);
#endif
}
