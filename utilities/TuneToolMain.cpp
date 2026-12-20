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

/**
 * @brief Host tuning for a fresh Linux installation: xmq_tune.
 *
 * The broker starts on a stock Linux host with values meant for a desktop: a small accept
 * backlog, TIME_WAIT reuse restricted to loopback, a 524288 login nofile limit and receive packet
 * steering off on a single-queue NIC. Those are host settings rather than broker configuration,
 * and a fresh install should not ask the administrator to find them in kernel documentation.
 *
 * `xmq_tune check` reports the actual and required values without changing anything.
 * `xmq_tune apply` writes the managed drop-ins, applies the runtime sysctl and RPS values, and
 * leaves the settings that only a new login or service restart can pick up clearly noted.
 */

#include "utilities/TuneTool.h"
#include "base/xmq-config.h"

#include <sptk5/CommandLine.h>
#include <sptk5/cutils>

#include <cerrno>
#include <climits>
#include <cstdlib>
#include <cstring>
#include <iostream>
#include <limits>
#include <string>

#ifndef _WIN32
#include <pwd.h>
#include <sys/resource.h>
#include <unistd.h>
#endif

using namespace std;
using namespace sptk;
using namespace xmq;

namespace {

class TuneToolCommandLine final : public CommandLine
{
public:
    TuneToolCommandLine()
        : CommandLine("xmq_tune " + String(XMQ_VERSION_NUMBER),
                      "XMQ host tuning check and apply. Copyright (C) 2022-2026 Alexey Parshin",
                      "xmq_tune [options] {check|apply}")
    {
        const Visibility alwaysVisible("");
        defineParameter("interface", "i", "name", "", alwaysVisible, "",
                        "Network interface to tune for receive packet steering. Omit to select every "
                        "physical interface with a single receive queue.");
        defineOption("yes", "y", alwaysVisible,
                     "Apply without asking for confirmation. Required when standard input is not a terminal.");
        defineOption("dry-run", "n", alwaysVisible,
                     "Print the changes apply would make without writing files or runtime values.");
        defineOption("help", "", alwaysVisible, "Show help");
        defineOption("version", "v", alwaysVisible, "Print the version and exit.");
    }
};

string currentUserName()
{
#ifdef _WIN32
    return "root";
#else
    if (const auto* sudoUser = getenv("SUDO_USER"); sudoUser != nullptr && *sudoUser != '\0')
    {
        return sudoUser;
    }
    if (const auto* passwd = getpwuid(getuid()); passwd != nullptr && passwd->pw_name != nullptr)
    {
        return passwd->pw_name;
    }
    if (const auto* user = getenv("USER"); user != nullptr && *user != '\0')
    {
        return user;
    }
    return "root";
#endif
}

void printNotes(const TuneApplyResult& result)
{
    if (result.needRelogin)
    {
        COUT("Note: the nofile limit applies to new login sessions; open a new SSH session or "
             "re-login, then run 'xmq_tune check' again.");
    }
    if (result.needServiceReload)
    {
        COUT("Note: run 'systemctl daemon-reload' and restart xmq_server so the service picks up "
             "LimitNOFILE.");
    }
}

bool validInterfaceName(const string& name)
{
    if (name.empty())
    {
        return true;
    }
    for (const auto character: name)
    {
        const auto alphaNumeric = (character >= 'a' && character <= 'z') ||
                                  (character >= 'A' && character <= 'Z') ||
                                  (character >= '0' && character <= '9');
        if (!alphaNumeric && character != '_' && character != '-' && character != '.' && character != ':')
        {
            return false;
        }
    }
    return true;
}

} // namespace

int main(int argc, const char* argv[])
{
#ifndef __linux__
    CERR("xmq_tune is supported on Linux only.");
    return 2;
#else
    TuneToolCommandLine commandLine;
    try
    {
        commandLine.init(static_cast<size_t>(argc), argv);
    }
    catch (const Exception& exception)
    {
        CERR(exception.message());
        CERR("Run 'xmq_tune --help' for the list of options.");
        return 2;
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
            CERR("No action named. Give one of check and apply.");
        }
        else
        {
            CERR("One action at a time; '" << arguments[1] << "' was not expected.");
        }
        CERR("Run 'xmq_tune --help' for the list of options.");
        return 2;
    }

    const string action(arguments[0].c_str());
    if (action != "check" && action != "apply")
    {
        CERR("Unknown action '" << action << "'. Give one of check and apply.");
        return 2;
    }

    TuneOptions options;
    options.interfaceName = commandLine.getOptionValue("interface").c_str();
    if (!validInterfaceName(options.interfaceName))
    {
        CERR("--interface: invalid interface name '" << options.interfaceName << "'.");
        return 2;
    }
    options.userName = currentUserName();

    rlimit descriptorLimit {};
    if (getrlimit(RLIMIT_NOFILE, &descriptorLimit) != 0)
    {
        CERR("getrlimit(RLIMIT_NOFILE) failed: " << strerror(errno));
        return 2;
    }
    if (descriptorLimit.rlim_max == RLIM_INFINITY)
    {
        options.sessionHardNofile = numeric_limits<unsigned long long>::max();
    }
    else
    {
        options.sessionHardNofile = static_cast<unsigned long long>(descriptorLimit.rlim_max);
    }

    if (action == "check")
    {
        const auto report = checkTune(options);
        COUT(formatTuneReport(report));
        if (report.hasErrors())
        {
            return 2;
        }
        return report.hasDrift() ? 1 : 0;
    }

    const bool dryRun = commandLine.hasOption("dry-run");
    if (!dryRun && geteuid() != 0)
    {
        CERR("xmq_tune apply must be run as root, not as user '" << currentUserName()
             << "'; run 'sudo xmq_tune apply'.");
        return 1;
    }

    const auto plan = applyTune(options, true);
    if (!plan.errors.empty())
    {
        for (const auto& error: plan.errors)
        {
            CERR(error);
        }
        return 1;
    }

    if (plan.changes.empty())
    {
        COUT("Nothing to change: the managed settings already match.");
        printNotes(plan);
        return 0;
    }

    COUT("Planned changes:");
    for (const auto& change: plan.changes)
    {
        COUT("  " << change);
    }
    if (dryRun)
    {
        printNotes(plan);
        return 0;
    }

    if (!commandLine.hasOption("yes"))
    {
        if (isatty(STDIN_FILENO) == 0)
        {
            CERR("Refusing to change host settings without --yes in a non-interactive session.");
            return 1;
        }
        cout << "Apply these changes? [y/N] " << flush;
        string answer;
        getline(cin, answer);
        if (answer != "y" && answer != "Y" && answer != "yes" && answer != "Yes" && answer != "YES")
        {
            COUT("Cancelled; nothing was changed.");
            return 1;
        }
    }

    const auto result = applyTune(options, false);
    if (!result.errors.empty())
    {
        for (const auto& error: result.errors)
        {
            CERR(error);
        }
    }
    for (const auto& change: result.changes)
    {
        COUT("Applied: " << change);
    }
    printNotes(result);
    return result.ok() ? 0 : 1;
#endif
}
