/*
╔══════════════════════════════════════════════════════════════════════════════╗
║                       XMQ Message QUEUE                                      ║
╟══════════════════════════════════════════════════════════════════════════════╢
║  copyright            © 1999-2026 by Alexey Parshin                          ║
║  email                alexeyp@gmail.com                                      ║
║  code review                                                                 ║
╟──────────────────────────────────────────────────────────────────────────────╢
║  This Source Code Form is subject to the terms of the Mozilla Public         ║
║  License, v. 2.0. If a copy of the MPL was not distributed with this         ║
║  file, You can obtain one at https://mozilla.org/MPL/2.0/.                   ║
╚══════════════════════════════════════════════════════════════════════════════╝
*/

/**
 * @brief Named administrative signals for a running broker: xmq_signal.
 *
 * `kill -HUP` reloads the broker and `kill -USR1` writes its counters to the log; both work, and
 * both are invisible to the person who has to find them. This names the two operations, so that
 * `xmq_signal reload` is what a script and a runbook say instead of a signal number.
 *
 * The process is named by its pid file - written by `xmq_server --pid-file PATH` - or by a pid
 * given directly, for a broker that a service manager started without one.
 */

#include "base/xmq-config.h"

#include <sptk5/CommandLine.h>
#include <sptk5/cutils>

#include <cerrno>
#include <cstring>
#include <fstream>
#include <optional>
#include <string>

#ifndef _WIN32
#include <csignal>
#include <unistd.h>
#endif
using namespace std;
using namespace sptk;

namespace {

class SignalToolCommandLine final : public CommandLine
{
public:
    SignalToolCommandLine()
        : CommandLine("xmq_signal " + String(XMQ_VERSION_NUMBER),
                      "XMQ administrative signals. Copyright (C) 2022-2026 Alexey Parshin",
                      "xmq_signal (--pid-file FILE | --pid PID) {reload|statistics}")
    {
        const Visibility alwaysVisible("");
        defineParameter("pid-file", "p", "file", "", alwaysVisible, "",
                        "File the broker wrote its process id to: 'xmq_server --pid-file FILE'.");
        defineParameter("pid", "", "pid", "", alwaysVisible, "",
                        "Process id of the broker, for a start that wrote no pid file.");
        defineOption("force", "", alwaysVisible,
                     "Send the signal even when the process is not named xmq_server, as a pid file "
                     "left behind by a broker that crashed may hold another process's id.");
        defineOption("help", "h", alwaysVisible, "Show help");
        defineOption("version", "v", alwaysVisible, "Print the version and exit.");
    }
};

/**
 * @brief What the tool can ask the broker to do.
 */
#ifndef _WIN32
struct SignalDescription
{
    const char* name;     ///< The word on the command line.
    int         signal;   ///< The POSIX signal it stands for.
    const char* effect;   ///< What the broker does with it, as the success line says.
};

const SignalDescription signals[] = {
    {"reload", SIGHUP,
     "accounts and extension configuration will be re-read and the log rotated"},
    {"statistics", SIGUSR1, "the broker's counters will be written to its log"},
};

const SignalDescription* findSignal(const string& name)
{
    for (const auto& signal: signals)
    {
        if (name == signal.name)
        {
            return &signal;
        }
    }
    return nullptr;
}

/**
 * @brief The name of a running process, when the platform will say.
 *
 * A pid file outlives the broker that wrote it: a crash, or a reboot with the file left behind,
 * leaves an id that now belongs to somebody else, and SIGHUP to a stranger can kill a shell or
 * restart a service. Linux answers the question from /proc; elsewhere the answer is unknown and
 * the signal goes where it was asked to go.
 */
optional<string> processName(const int pid)
{
#ifdef __linux__
    ifstream comm("/proc/" + to_string(pid) + "/comm");
    if (!comm)
    {
        return nullopt;
    }

    string name;
    getline(comm, name);
    const auto begin = name.find_first_not_of(" \t\r\n");
    const auto end = name.find_last_not_of(" \t\r\n");
    if (begin == string::npos)
    {
        return nullopt;
    }
    return name.substr(begin, end - begin + 1);
#else
    (void) pid;
    return nullopt;
#endif
}

/**
 * @brief The process id a pid file holds.
 *
 * The broker writes the id and a newline and nothing else, but a pid file that was written by
 * someone else's tool may carry spaces; what must not pass is a file whose content cannot be a
 * pid at all, because the alternative is signalling whatever the garbage parses to as zero.
 */
int readPidFile(const string& path)
{
    errno = 0;
    ifstream input(path);
    if (!input)
    {
        const int error = errno;
        if (error == ENOENT)
        {
            throw Exception(path + ": file not found; start the broker with --pid-file " + path +
                            " to have one written");
        }
        throw Exception(path + ": file is not readable; " + strerror(error) + " (errno " +
                        to_string(error) + ")");
    }

    string content;
    getline(input, content);

    const auto begin = content.find_first_not_of(" \t\r\n");
    const auto end = content.find_last_not_of(" \t\r\n");
    if (begin == string::npos)
    {
        throw Exception(path + ": no process id in the file");
    }
    const string value = content.substr(begin, end - begin + 1);

    if (value.find_first_not_of("0123456789") != string::npos)
    {
        throw Exception(path + ": no process id in the file; found '" + value + "'");
    }

    const auto pid = stoll(value);
    if (pid <= 0 || pid > 0x7fffffff)
    {
        throw Exception(path + ": no process id in the file; found '" + value + "'");
    }
    return static_cast<int>(pid);
}
#endif

} // namespace

int main(int argc, const char* argv[])
{
#ifdef _WIN32
    // Signals are a POSIX mechanism; on Windows the broker is stopped and started through the
    // service control manager, and the configuration interface does the rest.
    CERR("xmq_signal is not supported on Windows: use the service control manager or the "
         "configuration interface.");
    return 1;
#else
    SignalToolCommandLine commandLine;
    try
    {
        commandLine.init(static_cast<size_t>(argc), argv);
    }
    catch (const Exception& exception)
    {
        CERR(exception.message());
        CERR("Run 'xmq_signal --help' for the list of options.");
        return 1;
    }

    if (commandLine.hasOption("version"))
    {
        COUT(XMQ_VERSION_NUMBER);
        return 0;
    }

    if (commandLine.hasOption("help"))
    {
        commandLine.printHelp(120);
        return 0;
    }

    const auto& arguments = commandLine.arguments();
    if (arguments.size() != 1)
    {
        if (arguments.empty())
        {
            CERR("No signal named. Give one of reload and statistics.");
        }
        else
        {
            CERR("One signal at a time; '" << arguments[1] << "' was not expected.");
        }
        CERR("Run 'xmq_signal --help' for the list of options.");
        return 1;
    }

    const string requested(arguments[0].c_str());
    const auto*  signal = findSignal(requested);
    if (signal == nullptr)
    {
        CERR("Unknown signal '" << requested << "'. Give one of reload and statistics.");
        return 1;
    }

    const String pidFile = commandLine.getOptionValue("pid-file");
    const String pidOption = commandLine.getOptionValue("pid");

    if (pidFile.empty() == pidOption.empty())
    {
        CERR("Give the broker's --pid-file, or its --pid.");
        return 1;
    }

    int pid = 0;
    try
    {
        if (!pidOption.empty())
        {
            const string value(pidOption.c_str());
            if (value.find_first_not_of("0123456789") != string::npos || value.empty())
            {
                CERR("--pid: no process id; found '" + value + "'");
                return 1;
            }
            pid = stoi(value);
            if (pid <= 0)
            {
                CERR("--pid: no process id; found '" + value + "'");
                return 1;
            }
        }
        else
        {
            pid = readPidFile(pidFile.c_str());
        }
    }
    catch (const Exception& exception)
    {
        CERR(exception.message());
        return 1;
    }

    // A pid file that names a stranger is a pid file from another life. Refused rather than sent,
    // because SIGHUP's most common effect on an unrelated process is to end it; --force is the
    // way to say that this is known and meant.
    if (!commandLine.hasOption("force"))
    {
        if (const auto name = processName(pid); name && *name != "xmq_server")
        {
            CERR("xmq_signal: process " << pid << ": is not xmq_server but '" << *name
                 << "'; the pid file is stale. Use --force to send the signal anyway.");
            return 1;
        }
    }

    // Sent through kill(2) rather than raise(3): the process is another one, which is the whole
    // point, and the error it returns is the only way to tell "no such process" from "not mine".
    if (kill(pid, signal->signal) != 0)
    {
        const int error = errno;
        string    reason;
        switch (error)
        {
            case ESRCH:
                reason = "no such process";
                break;
            case EPERM:
                reason = "operation not permitted; the broker runs as another account";
                break;
            default:
                reason = strerror(error);
                break;
        }
        CERR("xmq_signal: process " + to_string(pid) + ": " + reason + " (errno " + to_string(error) +
             ")");
        return 1;
    }

    COUT("Sent SIG" << (signal->signal == SIGHUP ? "HUP" : "USR1") << " (" << signal->signal
                    << ") to process " << pid << "; " << signal->effect << ".");
    return 0;
#endif
}
