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
 * @brief Account administration without a running broker: xmq_passwd.
 *
 * The broker keeps its accounts in one store - the accounts database when one is configured, the
 * users file otherwise - and this changes that store through the same code the interface uses. It
 * is what a Mosquitto administrator reaches for when they cannot, or would rather not, open a web
 * page: create an account, change a password, delete one, list them, and move a password file in
 * or out.
 *
 * A change made here while the broker runs is picked up at the next CONNECT, because there is no
 * cache on this side of it: the broker's own copy is refreshed by SIGHUP, which is also what a
 * change made on another node reaches it through.
 */

#include "base/xmq-config.h"
#include "common/DirectoryNames.h"
#include "server/Settings/AccountAdmin.h"

#include <sptk5/CommandLine.h>
#include <sptk5/cutils>

#include <algorithm>
#include <cstring>
#include <iostream>

#ifndef _WIN32
#include <termios.h>
#include <unistd.h>
#endif

using namespace std;
using namespace sptk;
using namespace xmq;

namespace {

class PasswordToolCommandLine final : public CommandLine
{
public:
    PasswordToolCommandLine()
        : CommandLine("xmq_passwd " + String(XMQ_VERSION_NUMBER),
                      "XMQ account administration. Copyright (C) 2022-2026 Alexey Parshin",
                      "xmq_passwd [options] [username]")
    {
        const auto       defaultConfigPath = DirectoryNames::confDirectory() / "xmq_server.conf";
        const Visibility alwaysVisible("");
        defineParameter("configuration-file", "f", "configuration file", "", alwaysVisible,
                        defaultConfigPath.string(),
                        "Configuration whose accounts are changed. The accounts database it names, "
                        "or the users file beside it, is the store the broker reads.");
        defineOption("delete", "D", alwaysVisible,
                     "Delete the account given as the argument. The account that can still administer "
                     "the broker is refused, as it is in the interface.");
        defineOption("list", "l", alwaysVisible, "List the accounts and exit.");
        defineParameter("import", "i", "password file", "", alwaysVisible, "",
                        "Add the accounts of a Mosquitto-style password file: 'username:verifier' per line, "
                        "$7$ verifiers copied as they are, clear-text lines hashed. Accounts that already "
                        "exist are skipped.");
        defineParameter("export", "e", "password file", "", alwaysVisible, "",
                        "Write every account to a password file in the same shape --import reads.");
        defineOption("batch", "b", alwaysVisible,
                     "Read the password from standard input instead of asking for it twice at a "
                     "terminal. For scripts: it never appears in the process list.");
        defineOption("help", "h", alwaysVisible, "Show help");
        defineOption("version", "v", alwaysVisible, "Print the version and exit.");
    }
};

/**
 * @brief Reads a password without echoing it.
 *
 * Twice, and the two have to agree: a password typed blind has no other way of being checked
 * before it is written into the accounts, and the account it would otherwise lock out is the one
 * it was meant to open. Batch mode reads one line and does not ask again - there is nobody to ask.
 */
string readPassword(const string& username, const bool batch)
{
    if (batch)
    {
        string password;
        if (!getline(cin, password))
        {
            throw Exception("No password on standard input");
        }
        return password;
    }

#ifndef _WIN32
    bool fromTerminal = isatty(STDIN_FILENO) != 0;
    termios    savedTerminal {};
    if (fromTerminal && tcgetattr(STDIN_FILENO, &savedTerminal) != 0)
    {
        fromTerminal = false;
    }

    const auto ask = [&](const string& prompt) -> string
    {
        cerr << prompt << flush;
        termios silent = savedTerminal;
        silent.c_lflag &= ~static_cast<tcflag_t>(ECHO);
        if (fromTerminal)
        {
            tcsetattr(STDIN_FILENO, TCSANOW, &silent);
        }
        string password;
        const bool read = static_cast<bool>(getline(cin, password));
        if (fromTerminal)
        {
            tcsetattr(STDIN_FILENO, TCSANOW, &savedTerminal);
            cerr << endl;
        }
        if (!read)
        {
            throw Exception("No password on standard input");
        }
        return password;
    };

    const auto password = ask("Password for '" + username + "': ");
    if (const auto repeated = ask("Repeat the password: "); repeated != password)
    {
        throw Exception("The passwords do not match");
    }
    return password;
#else
    string password;
    cerr << "Password for '" << username << "': " << flush;
    if (!getline(cin, password))
    {
        throw Exception("No password on standard input");
    }
    return password;
#endif
}

} // namespace

int main(int argc, const char* argv[])
{
    PasswordToolCommandLine commandLine;
    try
    {
        commandLine.init(static_cast<size_t>(argc), argv);
    }
    catch (const Exception& exception)
    {
        CERR(exception.message());
        CERR("Run 'xmq_passwd --help' for the list of options.");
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
    const bool  deleteAccount = commandLine.hasOption("delete");
    const bool  listAccounts = commandLine.hasOption("list");
    const bool  batch = commandLine.hasOption("batch");
    const String importFile = commandLine.getOptionValue("import");
    const String exportFile = commandLine.getOptionValue("export");

    // --list, --import and --export stand on their own; --delete and a bare account name both act on
    // the account named as the argument, which is how mosquitto_passwd spells them.
    int exclusive = 0;
    for (const bool chosen: {listAccounts, !importFile.empty(), !exportFile.empty()})
    {
        if (chosen)
        {
            ++exclusive;
        }
    }
    if (exclusive > 1)
    {
        CERR("Choose one of --list, --import and --export at a time.");
        return 1;
    }
    if (exclusive == 1 && (deleteAccount || !arguments.empty()))
    {
        CERR("Choose one operation at a time: an account name, --delete, --list, --import or --export.");
        return 1;
    }
    if (arguments.size() > 1)
    {
        CERR("One account name at a time; '" << arguments[1] << "' was not expected.");
        return 1;
    }
    if (exclusive == 0 && arguments.empty())
    {
        CERR("Nothing to do. Give an account name, or one of --delete, --list, --import and --export.");
        CERR("Run 'xmq_passwd --help' for the list of options.");
        return 1;
    }

    try
    {
        const auto configurationPath =
            DirectoryNames::resolveConfigurationFile(commandLine.getOptionValue("configuration-file").c_str());
        DirectoryNames::setConfigurationFile(configurationPath);

        AccountAdmin admin(configurationPath, {});
        const auto   where = admin.location();

        if (listAccounts)
        {
            for (const auto& name: admin.usernames())
            {
                COUT(name);
            }
            return 0;
        }

        if (!importFile.empty())
        {
            const auto result = admin.importPasswordFile(filesystem::path(importFile.c_str()));
            COUT("Imported " << result.m_added << " account(s) into " << where << "; "
                             << result.m_skipped << " already existed.");
            for (const auto& problem: result.m_problems)
            {
                CERR("Not imported: " << problem);
            }
            return result.m_problems.empty() ? 0 : 1;
        }

        if (!exportFile.empty())
        {
            const auto result = admin.exportPasswordFile(filesystem::path(exportFile.c_str()));
            COUT("Wrote " << result.m_written << " account(s) to " << exportFile << ".");
            if (result.m_withoutPassword > 0)
            {
                CERR(result.m_withoutPassword
                     << " account(s) have no password and were not written; set one with xmq_passwd first.");
            }
            return 0;
        }

        const string username(arguments.empty() ? "" : arguments[0].c_str());
        if (username.empty())
        {
            CERR("An account is required.");
            return 1;
        }

        if (deleteAccount)
        {
            admin.remove(username);
            COUT("Account '" << username << "' removed from " << where << ".");
            return 0;
        }

        // An account name on its own is Mosquitto's default action: change the password of an
        // account that exists, create one that does not. One word for both is what makes a script
        // that sets a password once and a script that changes it later the same line.
        const auto accounts = admin.usernames();
        if (std::find(accounts.begin(), accounts.end(), username) != accounts.end())
        {
            admin.changePassword(username, readPassword(username, batch));
            COUT("Password of '" << username << "' changed in " << where << ".");
        }
        else
        {
            admin.add(username, readPassword(username, batch));
            COUT("Account '" << username << "' created in " << where << ".");
        }
    }
    catch (const Exception& exception)
    {
        // message(), not what(): the location the exception was thrown from belongs in a debugger,
        // not in the one line an operator reads.
        CERR(exception.message());
        return 1;
    }
    catch (const std::exception& exception)
    {
        CERR(exception.what());
        return 1;
    }
    return 0;
}
