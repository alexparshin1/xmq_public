#include "Settings/UriSecret.h"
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
#include "ServerController.h"
#include "NodeCommand.h"
#include "BackupArchive.h"
#include "base/DescriptorLimit.h"
#include "base/ThreadCount.h"
#include "base/CpuAffinity.h"
#include "base/xmq-config.h"
#include "common/DirectoryNames.h"

#include <fstream>
#include <iostream>
#ifndef _WIN32
#include <termios.h>
#include <unistd.h>
#if defined(__linux__)
#include <csignal>
#include <cstring>
#include <execinfo.h>
#endif
#else
#include <process.h>
#endif

#include "server/Server.h"
#include "server/ServerCommandLine.h"
#include "server/Settings/Settings.h"

using namespace std;
using namespace sptk;
using namespace xmq;

namespace {

void signalHandler(const int theSignal)
{
    // Async-signal-safe: restore the default handler (so a second Ctrl+C force-terminates if a
    // graceful shutdown ever stalls) and request termination. The actual shutdown — which takes
    // locks and joins threads — runs on the service thread, not here.
    (void) signal(theSignal, SIG_DFL);
    OSService::requestTermination(theSignal);
}

#ifndef _WIN32
void reloadSignalHandler(int /*theSignal*/)
{
    // Async-signal-safe: only sets a flag. The actual reload - re-reading extension configuration
    // and rotating the log - runs on the service thread, not here. The handler stays installed
    // (unlike signalHandler above), so a second SIGHUP does another reload rather than falling
    // through to SIG_DFL's default action, which for SIGHUP is to terminate the process - the one
    // thing this signal must not do.
    OSService::requestReload();
}

void statisticsSignalHandler(int /*theSignal*/)
{
    // Async-signal-safe, and installed the same way as the reload handler: a second SIGUSR1 asks
    // for a second snapshot rather than ending the process, which is SIGUSR1's default action.
    OSService::requestStatistics();
}
#endif

/**
 * @brief The file the log engine will actually write to.
 *
 * The configured name is not always that file: a bare name is resolved against the logs
 * directory. Worked out here only to report it, because the engine itself belongs to the
 * controller - one process wrote its log through three engines over the same file, and each
 * one opening it discarded what the previous had written.
 *
 * @param settings          Server settings.
 * @return the log file path.
 */
filesystem::path resolveLogFilePath(const Settings& settings)
{
    // Asked of the controller rather than worked out again here. Written out twice, the two copies
    // agreed on being wrong: a bare name was replaced by xmq_server.log rather than resolved.
    return ServerController::logFilePath(settings);
}

/**
 * @brief Describes where the log is going, for the startup message.
 *
 * The engine always writes to stdout, so the file is the only part worth reporting - and it is
 * not always kept: the Docker image points it at /dev/null, where naming the file as the
 * destination promises a log nobody will find.
 * @param logFilePath       Log file the engine was given.
 * @return description of the log destinations.
 */
String logDestination(const filesystem::path& logFilePath)
{
    error_code error;
    const auto resolved = filesystem::canonical(logFilePath, error);
    if (!error && filesystem::is_character_file(resolved, error))
    {
        return "stdout only (" + logFilePath.string() + " is " + resolved.string() + ")";
    }
    return "stdout and " + logFilePath.string();
}

int processId()
{
#ifdef _WIN32
    return _getpid();
#else
    return ::getpid();
#endif
}

/**
 * @brief The running broker's pid file, removed when the process leaves main().
 *
 * Removed by the destructor rather than by the shutdown path, so a start that fails after the
 * file was written - a port already taken, a storage that will not open - does not leave a file
 * naming a process nobody can signal. A write that fails is reported and the broker carries on:
 * a supervisor that wanted the file can see it is absent, and refusing to start over it would
 * take a working broker down over an observability feature.
 */
class PidFile
{
public:
    explicit PidFile(const filesystem::path& path)
        : m_path(path)
    {
        if (m_path.empty())
        {
            return;
        }
        ofstream file(m_path, ios::trunc);
        file << processId() << '\n';
        m_written = static_cast<bool>(file);
        if (!m_written)
        {
            m_error = "Can't write the pid file " + m_path.string() + ".";
        }
    }

    ~PidFile()
    {
        if (m_written)
        {
            error_code ignored;
            filesystem::remove(m_path, ignored);
        }
    }

    PidFile(const PidFile&) = delete;
    PidFile& operator=(const PidFile&) = delete;

    [[nodiscard]] const std::string& error() const
    {
        return m_error;
    }

private:
    filesystem::path m_path;
    std::string       m_error;
    bool              m_written {false};
};

filesystem::path getServerConfigurationPath(const ServerCommandLine& serverCommandLine)
{
    // Default configuration path
    filesystem::path serverConfigurationPath = DirectoryNames::confDirectory() / "xmq_server.conf";

    if (serverCommandLine.hasOption("configuration-file"))
    {
        serverConfigurationPath = DirectoryNames::resolveConfigurationFile(
            serverCommandLine.getOptionValue("configuration-file").c_str());
    }

    DirectoryNames::setConfigurationFile(serverConfigurationPath);

    if (serverCommandLine.hasOption("reset-configuration"))
    {
        COUT("Configuration reset: " << Settings::resetConfiguration(serverConfigurationPath) << ".");
        return serverConfigurationPath;
    }

    // A missing configuration is created rather than refused. The interface is how a server is
    // configured, and a server that will not start serves no interface - so refusing here leaves
    // someone writing JSON by hand to reach the page that exists to save them from that.
    if (const auto created = Settings::createConfiguration(serverConfigurationPath);
        !created.empty())
    {
        COUT("Configuration file " << serverConfigurationPath.string()
                                   << " was not found, so a starting one was created (" << created << ").");
    }

    return serverConfigurationPath;
}

} // namespace

/**
 * @brief Opt-in fatal-signal backtrace: XMQ_BACKTRACE_ON_CRASH=1.
 *
 * The test binary got the same thing as XMQ_TEST_BACKTRACE_ON_CRASH: a crash there leaves an exit
 * code and a log that ends mid-sentence - no stack, so no site. With this set, a fatal signal
 * writes the stack to both stdout and stderr, since a farm may keep only one of them, and then
 * re-raises it: the exit code, and anything that reports it, stay exactly as they were. The
 * alternate stack makes it work for a stack overflow too.
 */
#if defined(__linux__)
namespace {
constexpr int crashBacktraceDepth = 64;

void writeBacktrace()
{
    void*     frames[crashBacktraceDepth];
    const int count = backtrace(frames, crashBacktraceDepth);
    backtrace_symbols_fd(frames, count, STDOUT_FILENO);
    backtrace_symbols_fd(frames, count, STDERR_FILENO);
}

void crashSignalHandler(const int signalNumber)
{
    constexpr const char* banner =
        "\n*** fatal signal in xmq_server; backtrace follows ***\n";
    const size_t length = strlen(banner);
    (void)!write(STDOUT_FILENO, banner, length);
    (void)!write(STDERR_FILENO, banner, length);
    writeBacktrace();

    // SA_RESETHAND has already restored the default action, so this terminates as it would have.
    raise(signalNumber);
}

void installCrashBacktrace()
{
    if (::getenv("XMQ_BACKTRACE_ON_CRASH") == nullptr)
    {
        return;
    }

    static char alternateStack[64 * 1024];
    stack_t     stack {};
    stack.ss_sp    = alternateStack;
    stack.ss_size  = sizeof(alternateStack);
    (void)sigaltstack(&stack, nullptr);

    struct sigaction action {};
    action.sa_handler = crashSignalHandler;
    action.sa_flags   = SA_ONSTACK | SA_RESETHAND;
    sigemptyset(&action.sa_mask);
    for (const int signalNumber: {SIGSEGV, SIGABRT, SIGBUS, SIGILL, SIGFPE})
    {
        (void)sigaction(signalNumber, &action, nullptr);
    }
}
} // namespace
#endif

int main(int argc, const char* argv[])
{
#if defined(__linux__)
    installCrashBacktrace();
#endif

    (void) signal(SIGTERM, signalHandler);
    (void) signal(SIGINT, signalHandler);
#ifndef _WIN32
    // Reload, not terminate - the conventional meaning for a daemon, and the one this used to get
    // wrong: SIGHUP shared signalHandler with SIGTERM/SIGINT and stopped the broker silently.
    signal(SIGHUP, reloadSignalHandler);
    // Statistics, not persistence: XMQ keeps its state in Redis, and a snapshot in the log is the
    // one thing an operator cannot get from a dashboard after the fact.
    signal(SIGUSR1, statisticsSignalHandler);
#endif
    // For some reason, on Windows only, argc becomes 0 and argv becomes null
    // on the first use of argc. Making a copy of both:
    int         argcCopy = argc;
    const char* argvCopy[128];
    memcpy(argvCopy, argv, sizeof(const char*) * argc);

    ServerCommandLine serverCommandLine;
    try
    {
        serverCommandLine.init(argcCopy, argvCopy);
    }
    catch (const Exception& exception)
    {
        // An unrecognised option throws here. Without this catch it propagates out of main()
        // and the process aborts through std::terminate, which reads as a crash rather than
        // as the usage error it is.
        CERR(exception.message());
        CERR("Run 'xmq_server --help' for the list of options.");
        return 1;
    }

    // Answer --version before anything that can fail (configuration, storage, ports), so it
    // stays usable for recording the broker version alongside benchmark results.
    if (serverCommandLine.hasOption("version"))
    {
        COUT(XMQ_VERSION_NUMBER);
        return 0;
    }

    if (serverCommandLine.hasOption("help"))
    {
        constexpr auto helpWidth = 120;
        serverCommandLine.printHelp(helpWidth);
#ifdef _WIN32
        COUT("Note:");
        COUT("On Windows, starting XMQ server without command line arguments attempts to start a service.");
        COUT("If you need to start XMQ server as a console application, add --console argument");
#endif
        return 1;
    }

    if (serverCommandLine.hasOption("configuration-root"))
    {
        COUT(DirectoryNames::resolveConfigurationFile("xmq1").parent_path().parent_path().string());
        return 0;
    }

    if (serverCommandLine.hasOption("check-config"))
    {
        const filesystem::path configurationPath = serverCommandLine.hasOption("configuration-file")
                                                       ? DirectoryNames::resolveConfigurationFile(
                                                             serverCommandLine.getOptionValue("configuration-file").c_str())
                                                       : DirectoryNames::confDirectory() / "xmq_server.conf";
        Strings warnings;
        Strings problems;
        const auto error = Settings::checkConfiguration(configurationPath, warnings, &problems);
        for (const auto& warning: warnings)
        {
            CERR("Warning: " << warning);
        }
        // One line per file and kind, before the verdict: an operator greps for a path, and the
        // verdict line is what the script reading the exit code looks for.
        for (const auto& problem: problems)
        {
            CERR(problem);
        }
        if (!error.empty())
        {
            CERR("Configuration " << configurationPath.string() << " is not usable: " << error);
            return 1;
        }
        COUT("Configuration " << configurationPath.string() << " is valid.");
        return 0;
    }

    if (serverCommandLine.hasOption("clone-nodes"))
    {
        try
        {
            for (const auto* option: {"clone-node", "join-cluster", "leave-cluster", "reset",
                                      "reset-configuration", "set-password", "users-file"})
                if (serverCommandLine.hasOption(option))
                {
                    throw Exception(string("--clone-nodes cannot be combined with --") + option);
                }
            const string count = serverCommandLine.getOptionValue("clone-nodes").c_str();
            if (count.empty() || count.find_first_not_of("0123456789") != string::npos || count.size() > 5)
            {
                throw Exception("Node count must be an integer between 1 and 65535.");
            }
            const auto result = Settings::cloneNodes(serverCommandLine.getOptionValue("configuration-file").c_str(),
                                                    static_cast<unsigned>(stoul(count)));
            COUT(result);
            return 0;
        }
        catch (const std::exception& error)
        {
            CERR("Cannot create node configurations: " << error.what());
            return 1;
        }
    }

    const bool joinCluster = serverCommandLine.hasOption("join-cluster");
    const bool leaveCluster = serverCommandLine.hasOption("leave-cluster");
    const bool backupCommand = serverCommandLine.hasOption("backup");
    const bool templateCommand = serverCommandLine.hasOption("template");
    const bool restoreCommand = serverCommandLine.hasOption("restore");
    const bool clusterCommand = joinCluster || leaveCluster;
    const int  immediateCommands = static_cast<int>(joinCluster) + static_cast<int>(leaveCluster) +
                                   static_cast<int>(backupCommand) + static_cast<int>(templateCommand) +
                                   static_cast<int>(restoreCommand);
    if (immediateCommands > 1 ||
        (clusterCommand && (serverCommandLine.hasOption("clone-node") ||
                            serverCommandLine.hasOption("reset") ||
                            serverCommandLine.hasOption("reset-configuration") ||
                            serverCommandLine.hasOption("set-password"))) ||
        ((backupCommand || templateCommand || restoreCommand) &&
         (serverCommandLine.hasOption("clone-node") ||
          serverCommandLine.hasOption("reset") ||
          serverCommandLine.hasOption("reset-configuration") ||
          serverCommandLine.hasOption("set-password"))))
    {
        CERR("Choose one operation: clone, join, leave, backup, template, restore, reset or set-password.");
        return 1;
    }

    if (restoreCommand)
    {
        try
        {
            bool destinationSpecified = false;
            for (int index = 1; index < argcCopy; ++index)
            {
                const string argument = argvCopy[index];
                if (argument == "-c" || argument == "--configuration-file" ||
                    argument.starts_with("--configuration-file=") || argument.starts_with("-c="))
                {
                    destinationSpecified = true;
                }
            }
            if (!destinationSpecified)
            {
                throw Exception("--restore requires an explicit -c target configuration file path");
            }
            const filesystem::path target =
                DirectoryNames::resolveConfigurationFile(serverCommandLine.getOptionValue("configuration-file").c_str());
            const string archivePath = serverCommandLine.getOptionValue("restore").c_str();
            if (archivePath.empty())
            {
                throw Exception("--restore requires a backup archive file path");
            }
            Buffer archive;
            archive.loadFromFile(archivePath.c_str());
            RestoreOptions options;
            options.targetConfigurationFile = target.string();
            options.databaseUri = serverCommandLine.getOptionValue("restore-database-uri").c_str();
            options.storageUri = serverCommandLine.getOptionValue("restore-storage-uri").c_str();
            restoreBackupArchive(std::string_view(archive.c_str(), archive.bytes()), options);
            COUT("Backup restored into " << target.string() << ".");
            return 0;
        }
        catch (const Exception& exception)
        {
            CERR("Can't restore backup: " << exception.message());
            return 1;
        }
        catch (const std::exception& exception)
        {
            CERR("Can't restore backup: " << exception.what());
            return 1;
        }
    }

    if (serverCommandLine.hasOption("clone-node"))
    {
        try
        {
            bool destinationSpecified = false;
            for (int index = 1; index < argcCopy; ++index)
            {
                const string argument = argvCopy[index];
                if (argument == "-c" || argument == "--configuration-file" ||
                    argument.starts_with("--configuration-file=") || argument.starts_with("-c="))
                {
                    destinationSpecified = true;
                }
            }
            if (!destinationSpecified)
            {
                throw Exception("--clone-node requires an explicit -c destination configuration.");
            }
            for (const auto* option: {"node-name", "node-host", "mqtt-port", "mqtt-ssl-port", "web-port"})
            {
                if (!serverCommandLine.hasOption(option))
                {
                    throw Exception(string("--clone-node requires --") + option);
                }
            }
            for (const auto* option: {"reset", "reset-configuration", "set-password", "users-file"})
            {
                if (serverCommandLine.hasOption(option))
                {
                    throw Exception(string("--clone-node cannot be combined with --") + option);
                }
            }
            const auto port = [&](const char* option)
            {
                const string value = serverCommandLine.getOptionValue(option).c_str();
                if (value.empty() || value.find_first_not_of("0123456789") != string::npos)
                {
                    throw Exception(string("Invalid port for --") + option);
                }
                return stoi(value);
            };
            CNodeSettings node;
            node.m_node_name = serverCommandLine.getOptionValue("node-name");
            node.m_node_host = serverCommandLine.getOptionValue("node-host");
            node.m_mqtt_port = port("mqtt-port");
            node.m_mqtt_ssl_port = port("mqtt-ssl-port");
            node.m_web_service_port = port("web-port");
            const auto message = Settings::cloneNode(serverCommandLine.getOptionValue("clone-node").c_str(),
                                                     serverCommandLine.getOptionValue("configuration-file").c_str(), node);
            COUT(message);
            return 0;
        }
        catch (const std::exception& exception)
        {
            CERR("Cannot clone node: " << exception.what());
            return 1;
        }
    }

    // Before the server is brought up, and before the configuration path is created or reset:
    // this changes an account and exits, and is expected to be run while a server is installed
    // but not running - or running, in which case it will pick the change up when it next reads
    // the accounts.
    if (serverCommandLine.hasOption("set-password") || clusterCommand)
    {
        const String account = serverCommandLine.getOptionValue(clusterCommand ? "admin-user" : "set-password");
        String       password;
        // From standard input rather than the command line: an argument is visible in the process
        // list to every user on the machine, and lands in the shell history besides. Typed at a
        // terminal - `docker exec -it`, for one - it is asked for and not echoed, as passwd does.
#ifndef _WIN32
        termios   savedTerminal {};
        const bool fromTerminal = isatty(STDIN_FILENO) != 0 && tcgetattr(STDIN_FILENO, &savedTerminal) == 0;
        if (fromTerminal)
        {
            cerr << "Password for " << account << ": " << flush;
            termios silent = savedTerminal;
            silent.c_lflag &= ~static_cast<tcflag_t>(ECHO);
            tcsetattr(STDIN_FILENO, TCSANOW, &silent);
        }
#endif
        const bool gotPassword = static_cast<bool>(getline(cin, password));
#ifndef _WIN32
        if (fromTerminal)
        {
            tcsetattr(STDIN_FILENO, TCSANOW, &savedTerminal);
            cerr << endl;
        }
#endif
        if (!gotPassword)
        {
            CERR("No password on standard input. Pipe it in, as in: "
                 "printf '%s' \"$PASSWORD\" | xmq_server --set-password admin");
            return 1;
        }
        try
        {
            const filesystem::path configurationPath = serverCommandLine.hasOption("configuration-file")
                                                           ? DirectoryNames::resolveConfigurationFile(serverCommandLine.getOptionValue(
                                                                 "configuration-file").c_str())
                                                           : DirectoryNames::confDirectory() / "xmq_server.conf";
            DirectoryNames::setConfigurationFile(configurationPath);
            // Done before it is printed, never inside COUT: the macro holds the console lock for
            // the whole statement, and both calls below print their own messages - the password
            // command says why when the accounts database cannot be reached. Printing under the
            // lock a second time from the same thread is a deadlock on a mutex that is not
            // recursive: the command hung on Linux and, the lock being a system one there, aborted
            // on Windows. Found on a Windows node whose accounts database was unreachable.
            if (clusterCommand)
            {
                const auto message = controlNodeCluster(configurationPath, joinCluster, account, password);
                COUT(message);
            }
            else
            {
                const filesystem::path usersPath = serverCommandLine.getOptionValue("users-file").c_str();
                auto                      message = Settings::setAccountPassword(configurationPath, usersPath, account, password);
                message += ".";
                COUT(message);
            }
        }
        catch (const Exception& exception)
        {
            CERR((clusterCommand ? "Cluster command failed: " : "Can't set the password: ") << exception.message());
            return 1;
        }
        return 0;
    }

    filesystem::path serverConfigurationPath;

    auto settings = make_shared<Settings>();
    try
    {
        serverConfigurationPath = getServerConfigurationPath(serverCommandLine);
        const filesystem::path usersPath = serverCommandLine.getOptionValue("users-file").c_str();
        settings->loadConfiguration(serverConfigurationPath, usersPath);
    }
    catch (const Exception& exception)
    {
        // A configuration that cannot be read is usually one somebody edited by hand. The copy the
        // last successful start kept is the way back that needs no operator: the broker starts on
        // it, says so, and the next save repairs the file it was told to use.
        const auto lastGood = Settings::lastGoodConfigurationPath(serverConfigurationPath);
        error_code errorCode;
        if (serverConfigurationPath.empty() || !filesystem::exists(lastGood, errorCode))
        {
            CERR("Can't load configuration file " << serverConfigurationPath.string() << ": " << exception.message());
            return 1;
        }

        CERR("Can't load configuration file " << serverConfigurationPath.string() << ": " << exception.message());
        CERR("Using the last good configuration " << lastGood.string() << ".");
        try
        {
            const filesystem::path usersPath = serverCommandLine.getOptionValue("users-file").c_str();
            settings = make_shared<Settings>();
            settings->loadConfigurationFrom(serverConfigurationPath, lastGood, usersPath);
        }
        catch (const Exception& fallback)
        {
            CERR("Can't load the last good configuration " << lastGood.string() << ": " << fallback.message());
            return 1;
        }
    }

    if (backupCommand || templateCommand)
    {
        const auto option = backupCommand ? "backup" : "template";
        const string outputPath = serverCommandLine.getOptionValue(option).c_str();
        if (outputPath.empty())
        {
            CERR("--" << option << " requires an output file path.");
            return 1;
        }
        try
        {
            const auto result = backupCommand ? createBackupArchive(*settings, nullptr)
                                              : createTemplateArchive(*settings);
            Buffer(result.content.c_str(), result.content.size()).saveToFile(outputPath.c_str());
#ifndef _WIN32
            if (backupCommand)
            {
                error_code ignored;
                filesystem::permissions(outputPath,
                                        filesystem::perms::owner_read | filesystem::perms::owner_write,
                                        filesystem::perm_options::replace, ignored);
            }
#endif
            COUT((backupCommand ? "Backup written to " : "Template written to ")
                 << outputPath << " (" << result.content.size() << " bytes).");
            return 0;
        }
        catch (const Exception& exception)
        {
            CERR("Can't create " << (backupCommand ? "backup" : "template") << " " << outputPath
                 << ": " << exception.message());
            return 1;
        }
        catch (const std::exception& exception)
        {
            CERR("Can't create " << (backupCommand ? "backup" : "template") << " " << outputPath
                 << ": " << exception.what());
            return 1;
        }
    }

    if (serverCommandLine.hasOption("debug"))
    {
        settings->setLogPriority(LogPriority::Debug);
    }

    // Before anything creates a thread: affinity is inherited, so narrowing it here covers every
    // thread the server goes on to start when explicitly requested.
    String cpuAffinityDescription;
    bool   cpuAffinityApplied = false;
#ifdef __linux__
    if (serverCommandLine.hasOption("use-cpu-affinity"))
    {
        cpuAffinityApplied = CpuAffinity::useBestCores(cpuAffinityDescription);
    }
    else
    {
        cpuAffinityDescription = "disabled by default; use --use-cpu-affinity to enable";
    }
#else
    cpuAffinityDescription = "not supported on this platform";
#endif

    const auto logFilePath = resolveLogFilePath(*settings);

    // Built before anything is logged, because the engine is its own: everything this process
    // writes goes through this one.
    ServerController xmqServerController(settings);
    const auto       logEngine = xmqServerController.getLogEngine();

    Logger logger(*logEngine, "(" + settings->m_cluster.m_this_node.m_node_name.asString() + ") ");

#ifndef _WIN32
    if (serverCommandLine.hasOption("group") && !serverCommandLine.hasOption("user"))
    {
        CERR("--group needs --user: a group without an account leaves the process as root.");
        return 1;
    }
#endif

    // Written after every command that exits immediately has already returned, so a pid file only
    // ever names a broker that is running.
    const PidFile pidFile(serverCommandLine.getOptionValue("pid-file").c_str());
    if (!pidFile.error().empty())
    {
        logger.error(pidFile.error());
    }

    try
    {
        if (const auto warning = settings->startupWarning(); !warning.empty())
        {
            logger.warning(warning);
        }

        logger.info("Configuration:        " + serverConfigurationPath.string() + ".");
        logger.info("Log to:               " + logDestination(logFilePath) + ".");
        logger.info("Log level:            " + LogEngine::priorityName(logEngine->minPriority()) + ".");

        if (!cpuAffinityDescription.empty())
        {
            logger.info(String("CPU affinity:         ") + (cpuAffinityApplied ? "" : "not applied - ") +
                        cpuAffinityDescription + ".");
        }

        // The Redis URI stays in the configuration when persistence is switched off, so reporting
        // it on its own would name a database the server is not going to open.
        if (auto redisURI = settings->m_persistence.m_redis_uri.asString();
            settings->m_persistence.m_enabled.asBool() && !redisURI.empty())
        {
            RegularExpression matchPassword("(//.*)(:[^@]+@)");

            bool replaced = false;
            auto safeDatabaseURI = matchPassword.replaceAll(redisURI, "\\1@", replaced);

            logger.info("Persistence database: " + safeDatabaseURI + ".");
        }
        else
        {
            logger.info("Persistence:          off.");
        }

        // What the per-connection tables were sized for, and where the number came from. They are
        // reserved once, at the descriptor limit, because a hash table that grows while connections
        // arrive rebuilds itself in the middle of the run - which is visible as a step in the
        // latency of everything connecting at that moment. The reserve is not free (about 26 Mb of
        // resident memory at two million), and it is invisible: without this line it is a number in
        // ps that nothing explains.
        logger.info("Connection reserve:   " + to_string(possibleConnectionCount()) +
                    " sessions, from the file descriptor limit.");

        // What "auto" came to, because the numbers are a choice and nobody should have to work it
        // out from the source to read a measurement.
        {
            const auto sendThreads = settings->m_server_limits.m_send_threads.asString();
            const auto receiveThreads = settings->m_server_limits.m_receive_threads.asString();
            const auto deliveryThreads = settings->m_server_limits.m_delivery_threads.asString();
            const auto automatic = isAutomaticThreadCount(sendThreads) || isAutomaticThreadCount(receiveThreads) ||
                                   isAutomaticThreadCount(deliveryThreads);
            const auto receiveCount = resolveReceiveThreadCount(receiveThreads);
            const auto plaintextCount = unencryptedReceiveThreadCount(receiveCount);
            logger.info("Threads:              " + to_string(resolveThreadCount(sendThreads)) + " send, " +
                        to_string(receiveCount) + " receive (" +
                        to_string(plaintextCount) + " plaintext/encrypted, " +
                        to_string(receiveCount - plaintextCount) + " encrypted), " +
                        to_string(resolveDeliveryThreadCount(deliveryThreads)) + " delivery" +
                        (automatic ? " (auto)" : "") + ".");
        }

        logger.info("Initialization completed.");

#ifdef _WIN32
        // Windows has two ways to run: under the service dispatcher, or in a terminal.
        const auto runAsService = !serverCommandLine.hasOption("console");
#else
        // Nowhere else. The broker used to put itself into the background unless --console was
        // given, and it forked to do it after its threads were already running: the child inherited
        // a pthread_once that a thread which no longer existed had left half-finished, and the
        // first call to gmtime_r - issuing the self-signed certificate - waited on it for ever.
        //
        // Nothing asked for that fork. rc.d hands the broker to daemon(8) and systemd runs it
        // Type=simple; both want a process that stays where it was started. With the fork gone
        // there is nothing left to choose, so --console is gone with it.
        const auto runAsService = false;
#endif

        OSService osService(*xmqServerController.getLogEngine(), "(xmq service) ", runAsService);
        OSService::setServerController(&xmqServerController);
#ifndef _WIN32
        osService.setPrivilegeDrop(serverCommandLine.getOptionValue("user").c_str(),
                                   serverCommandLine.getOptionValue("group").c_str());
#endif

#ifdef _WIN32
        if (serverCommandLine.hasOption("install-service"))
        {
            osService.installService();
            return 0;
        }

        if (serverCommandLine.hasOption("uninstall-service"))
        {
            osService.uninstallService();
            return 0;
        }
#endif

        return osService.execute();
    }
    catch (const DatabaseException& exception)
    {
        CERR("Can't start XMQ. Redis: " << UriSecret::hidden(settings->m_persistence.m_redis_uri.asString()) << ": " << exception.message());
        logger.error(String(exception.message()) + ".");
        return 1;
    }
    catch (const Exception& exception)
    {
        CERR("Can't start XMQ: " << exception.message());
        logger.error(String(exception.message()) + ".");
        return 1;
    }

    return 0;
}
