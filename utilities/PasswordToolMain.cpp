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
#include "server/ControlApiClient.h"
#include "server/Settings/Settings.h"
#include "service/CAclRule.h"
#include "service/CExportUsers.h"
#include "service/CExportUsersResponse.h"
#include "service/CPermissionsControl.h"
#include "service/CPermissionsControlResponse.h"
#include "service/CUser.h"
#include "service/CUserControl.h"
#include "service/CUserControlResponse.h"

#include <sptk5/CommandLine.h>
#include <sptk5/cutils>

#include <algorithm>
#include <cstring>
#include <fstream>
#include <iostream>
#include <vector>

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

        // The permission verbs are made through the broker's Control API. The account verbs above
        // are local; these options say which broker to ask and who asks. The same options serve
        // both kinds of verb, so a script has one place to put its credentials.
        defineParameter("api-host", "", "host", "", alwaysVisible, "127.0.0.1",
                        "Host the configuration interface listens on. Used by every remote verb.");
        defineParameter("api-port", "", "port", "[0-9]+", alwaysVisible, "0",
                        "Configuration interface port. Zero takes it from the configuration file.");
        defineParameter("admin-user", "", "username", "", alwaysVisible, "admin",
                        "Administrator account used to sign in to the Control API.");
        defineParameter("admin-password", "", "password", "", alwaysVisible, "",
                        "Administrator password for the Control API. Required by the remote verbs.");
        defineParameter("ca-file", "", "certificate", "", alwaysVisible, "",
                        "Trusted certificate for the interface's TLS port. Empty takes the node "
                        "certificate named by the configuration.");
        defineOption("insecure", "", alwaysVisible,
                     "Do not verify the interface's certificate. Only for a node whose certificate "
                     "cannot be trusted from this machine.");

        defineOption("grant", "", alwaysVisible,
                     "Allow a group to publish or subscribe: --grant <group> <publish|subscribe> <filter>.");
        defineOption("deny", "", alwaysVisible,
                     "Refuse a group: --deny <group> <publish|subscribe> <filter>.");
        defineParameter("revoke", "", "rule id", "[0-9]+", alwaysVisible, "",
                        "Remove the rule with this id, as printed by --list-rules.");
        defineOption("list-rules", "", alwaysVisible,
                     "List topic rules, optionally for one group: --list-rules [<group>].");
        defineOption("add-member", "", alwaysVisible,
                     "Put an account in a group: --add-member <group> <account>.");
        defineOption("remove-member", "", alwaysVisible,
                     "Take an account out of a group: --remove-member <group> <account>.");
    }
};

/**
 * @brief Reads a password without echoing it.
 *
 * Twice, and the two have to agree: a password typed blind has no other way of being checked
 * before it is written into the accounts, and the account it would otherwise lock out is the one
 * it was meant to open. Batch mode reads one line and does not ask again - there is nobody to ask.
 * But when standard input is a terminal it still says what it is waiting for, and hides the input:
 * a silent read from a keyboard looks like a hung tool, and an echoed password stays on the screen.
 */
string readPassword(const string& username, const bool batch)
{
    const string prompt = (batch ? "Password for '" + username + "' (standard input): "
                                 : "Password for '" + username + "': ");

#ifndef _WIN32
    bool     fromTerminal = isatty(STDIN_FILENO) != 0;
    termios  savedTerminal {};
    if (fromTerminal && tcgetattr(STDIN_FILENO, &savedTerminal) != 0)
    {
        fromTerminal = false;
    }

    const auto ask = [&](const string& label) -> string
    {
        if (fromTerminal || !batch)
        {
            cerr << label << flush;
        }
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

    const auto password = ask(prompt);
    if (!batch)
    {
        if (const auto repeated = ask("Repeat the password: "); repeated != password)
        {
            throw Exception("The passwords do not match");
        }
    }
    return password;
#else
    cerr << prompt << flush;
    string password;
    if (!getline(cin, password))
    {
        throw Exception("No password on standard input");
    }
    if (!batch)
    {
        cerr << "Repeat the password: " << flush;
        string repeated;
        if (!getline(cin, repeated))
        {
            throw Exception("No password on standard input");
        }
        if (repeated != password)
        {
            throw Exception("The passwords do not match");
        }
    }
    return password;
#endif
}

/// A refused Control API call is reported in the body, with HTTP 200. Name the verb and the
/// broker's own words rather than letting a bare description look like a local error.
void checkResult(const CResult& result, const char* verb)
{
    if (!result.m_success.asBool())
    {
        throw Exception(String(verb) + ": " + result.m_description.asString());
    }
}

void addRule(ControlApiClient& client, const String& group, const String& action, const String& filter,
             const bool deny, const char* verb)
{
    if (group.empty())
    {
        throw Exception(String(verb) + ": a group is required.");
    }
    if (action != "publish" && action != "subscribe")
    {
        throw Exception(String(verb) + ": the action must be 'publish' or 'subscribe'.");
    }
    if (filter.empty())
    {
        throw Exception(String(verb) + ": a topic filter is required.");
    }

    CAclRule rule;
    rule.m_group = group;
    rule.m_action = action;
    rule.m_filter = filter;
    rule.m_deny = deny;
    CPermissionsControl request;
    request.m_action = "add";
    request.m_rule = rule;
    CPermissionsControlResponse response;
    client.call("PermissionsControl", request, response);
    checkResult(response.m_result, verb);
    COUT(verb << ": rule '" << filter << "' " << (deny ? "denied" : "allowed") << " for " << action
              << " on group '" << group << "'.");
}

void showRules(ControlApiClient& client, const String& group)
{
    CPermissionsControl      request;
    CPermissionsControlResponse response;
    request.m_action = "list";
    client.call("PermissionsControl", request, response);
    checkResult(response.m_result, "--list-rules");
    for (const auto& rule: response.m_rules)
    {
        if (!group.empty() && String(rule.m_group.asString()) != group)
        {
            continue;
        }
        COUT(rule.m_id.asString() << "  " << rule.m_group.asString() << "  "
             << (rule.m_deny.asBool() ? "deny" : "allow") << "  " << rule.m_action.asString() << "  "
             << rule.m_filter.asString());
    }
}

void revokeRule(ControlApiClient& client, const int id)
{
    CPermissionsControl      request;
    CPermissionsControlResponse response;
    request.m_action = "remove";
    request.m_rule_id = id;
    client.call("PermissionsControl", request, response);
    checkResult(response.m_result, "--revoke");
    COUT("Rule " << id << " removed.");
}

/// Membership is replaced as a whole by UserControl modify. The account is sent back as it was
/// listed, with a masked password meaning "keep the verifier"; an empty group list would mean
/// "no change" to the service, so removing the last group sends one empty name instead, which
/// setGroupsOf() ignores while still applying the removal.
void setMembership(ControlApiClient& client, const String& group, const String& account, const bool adding)
{
    const auto verb = adding ? "--add-member" : "--remove-member";
    if (group.empty() || account.empty())
    {
        throw Exception(String(verb) + ": a group and an account are required.");
    }

    CUserControl         request;
    CUserControlResponse listed;
    request.m_action = "list";
    client.call("UserControl", request, listed);
    checkResult(listed.m_result, verb);

    const CUser* found = nullptr;
    for (const auto& user: listed.m_list)
    {
        if (String(user.m_username.asString()) == account)
        {
            found = &user;
            break;
        }
    }
    if (!found)
    {
        throw Exception(String(verb) + ": account '" + account + "' not found.");
    }

    std::vector<String> groups;
    for (const auto& member: found->m_groups)
    {
        groups.push_back(String(member.asString()));
    }
    const auto existing = ranges::find(groups, group);
    if (adding && existing != groups.end())
    {
        throw Exception(String(verb) + ": account '" + account + "' is already in group '" + group + "'.");
    }
    if (!adding && existing == groups.end())
    {
        throw Exception(String(verb) + ": account '" + account + "' is not in group '" + group + "'.");
    }
    if (adding)
    {
        groups.push_back(group);
    }
    else
    {
        groups.erase(existing);
    }

    CUser user = *found;
    user.m_password = "*****";
    user.m_groups.clear();
    for (const auto& name: groups)
    {
        WSString member;
        member = name;
        user.m_groups.push_back(member);
    }
    if (user.m_groups.empty())
    {
        WSString none;
        user.m_groups.push_back(none);
    }
    CUserControl modify;
    modify.m_action = "modify";
    modify.m_user = user;
    CUserControlResponse reply;
    client.call("UserControl", modify, reply);
    checkResult(reply.m_result, verb);
    COUT(verb << ": account '" << account << "' " << (adding ? "added to" : "removed from")
              << " group '" << group << "'.");
}

/// Create a new account with a plain password.
void addUser(ControlApiClient& client, const String& username, const String& password)
{
    if (username.empty())
    {
        throw Exception("--add: an account name is required.");
    }

    CUser user;
    user.m_username = username;
    user.m_password = password;
    user.m_is_enabled = true;

    CUserControl request;
    request.m_action = "add";
    request.m_user = user;

    CUserControlResponse response;
    client.call("UserControl", request, response);
    checkResult(response.m_result, "--add");
    COUT("Account '" << username << "' created.");
}

/// Remove an existing account.
void removeUser(ControlApiClient& client, const String& username)
{
    if (username.empty())
    {
        throw Exception("--delete: an account name is required.");
    }

    CUser user;
    user.m_username = username;

    CUserControl request;
    request.m_action = "remove";
    request.m_user = user;

    CUserControlResponse response;
    client.call("UserControl", request, response);
    checkResult(response.m_result, "--delete");
    COUT("Account '" << username << "' removed.");
}

/// Change the password of an existing account.
void changeUserPassword(ControlApiClient& client, const String& username, const String& password)
{
    if (username.empty())
    {
        throw Exception("change-password: an account name is required.");
    }

    // Send the account as it is, with only the password replaced. A record built from scratch here
    // would carry is_enabled=true and quietly re-enable an account somebody had disabled.
    CUserControl         list;
    CUserControlResponse listed;
    list.m_action = "list";
    client.call("UserControl", list, listed);
    checkResult(listed.m_result, "change-password");

    const CUser* found = nullptr;
    for (const auto& account: listed.m_list)
    {
        if (String(account.m_username.asString()) == username)
        {
            found = &account;
            break;
        }
    }
    if (!found)
    {
        throw Exception("change-password: account '" + username + "' not found.");
    }

    CUser user = *found;
    user.m_password = password;

    CUserControl request;
    request.m_action = "modify";
    request.m_user = user;

    CUserControlResponse response;
    client.call("UserControl", request, response);
    checkResult(response.m_result, "change-password");
    COUT("Password of '" << username << "' changed.");
}

/// Check whether an account exists.
bool userExists(ControlApiClient& client, const String& username)
{
    if (username.empty())
    {
        return false;
    }

    CUserControl request;
    CUserControlResponse response;
    request.m_action = "list";
    client.call("UserControl", request, response);
    checkResult(response.m_result, "list");

    for (const auto& user: response.m_list)
    {
        if (String(user.m_username.asString()) == username)
        {
            return true;
        }
    }
    return false;
}

/// List all accounts, one per line.
void listUsers(ControlApiClient& client)
{
    CUserControl request;
    CUserControlResponse response;
    request.m_action = "list";
    client.call("UserControl", request, response);
    checkResult(response.m_result, "--list");

    for (const auto& user: response.m_list)
    {
        COUT(user.m_username.asString());
    }
}

/// Import a Mosquitto-style password file; false when a line could not be used.
bool importPasswordFile(ControlApiClient& client, const std::filesystem::path& path)
{
    std::ifstream file(path);
    if (!file.is_open())
    {
        throw Exception("--import: cannot read " + path.string());
    }

    std::vector<std::string> lines;
    std::string              line;
    while (std::getline(file, line))
    {
        lines.push_back(line);
    }
    file.close();

    if (lines.empty())
    {
        throw Exception("--import: the file is empty.");
    }

    CUserControl         request;
    CUserControlResponse response;
    // The broker plans and applies in one call, so a successful answer means the accounts are in
    // the store. "import-plan" answers with counts but writes nothing.
    request.m_action = "import-apply";

    String content;
    for (const auto& entry: lines)
    {
        if (!content.empty())
        {
            content += "\n";
        }
        content += entry;
    }
    request.m_content = content;

    client.call("UserControl", request, response);
    checkResult(response.m_result, "--import");

    const auto unsupported = static_cast<int>(response.m_unsupported_count.asInteger());
    const auto invalid = static_cast<int>(response.m_invalid_count.asInteger());
    COUT("Imported " << static_cast<int>(response.m_new_count.asInteger()) << " account(s); "
                     << static_cast<int>(response.m_existing_count.asInteger()) << " already existed; "
                     << unsupported << " not supported; " << invalid << " invalid.");
    if (unsupported > 0 || invalid > 0)
    {
        CERR(unsupported + invalid << " line(s) were not imported; see the counts above.");
    }
    return unsupported == 0 && invalid == 0;
}

/// Export all accounts to a password file.
void exportPasswordFile(ControlApiClient& client, const std::filesystem::path& path)
{
    // A dedicated operation: UserControl list masks every verifier for the screen, while this file
    // is useless without them. The broker sends them to an administrator over the same interface.
    CExportUsers         request;
    CExportUsersResponse response;
    client.call("ExportUsers", request, response);
    checkResult(response.m_result, "--export");

    std::vector<std::pair<String, String>> lines;
    for (const auto& user: response.m_list)
    {
        const auto verifier = user.m_password.asString();
        if (!verifier.empty())
        {
            lines.emplace_back(user.m_username.asString(), verifier);
        }
    }
    ranges::sort(lines, [](const auto& left, const auto& right) { return left.first < right.first; });

    std::ofstream file(path);
    if (!file.is_open())
    {
        throw Exception("--export: cannot write " + path.string());
    }
    file << "# XMQ accounts, in the password-file shape xmq_passwd reads. "
            "The verifiers are XMQ's own, so mosquitto_passwd cannot read this.\n";
    for (const auto& [username, verifier]: lines)
    {
        file << username << ":" << verifier << "\n";
    }
    file.close();
    if (!file)
    {
        throw Exception("--export: cannot write " + path.string());
    }

    COUT("Wrote " << lines.size() << " account(s) to " << path.string() << ".");
    if (!response.m_without_password_count.isNull() && response.m_without_password_count.asInteger() > 0)
    {
        CERR(response.m_without_password_count.asInteger()
             << " account(s) have no password and were not written; set one with xmq_passwd first.");
    }
}

/// Where the configuration interface listens, as a broker would answer it. A command line port
/// wins; otherwise the port, scheme and certificate come from the same configuration the broker
/// started with.
ControlApiClient::Options apiOptions(const CommandLine& commandLine, const filesystem::path& configuration,
                                     const String& host, const int port, const String& username,
                                     const String& password, const String& certificateFile, const bool insecure)
{
    Settings settings;
    settings.loadConfiguration(configuration);
    const auto configuredPort = settings.m_web_service.m_listener_port.asInteger();
    const auto effectivePort = port > 0 ? port : static_cast<int>(configuredPort);
    if (effectivePort < 1 || effectivePort > 65535)
    {
        throw Exception("No usable configuration interface port in " + configuration.string() +
                        "; set --api-port.");
    }
    const bool encrypted = settings.m_web_service.m_encrypted.isNull() || settings.m_web_service.m_encrypted.asBool();

    filesystem::path certificate = certificateFile.empty()
                                       ? filesystem::path(settings.m_web_service.m_certfile.asString().c_str())
                                       : filesystem::path(certificateFile.c_str());
    if (certificate.empty())
    {
        certificate = configuration.parent_path() / "certs/node.crt";
    }
    if (const auto text = certificate.generic_string(); text.starts_with("${ProgramCerts}/"))
    {
        certificate = configuration.parent_path() / "certs" / text.substr(16);
    }

    ControlApiClient::Options options;
    options.m_host = host;
    options.m_port = static_cast<uint16_t>(effectivePort);
    options.m_username = username;
    options.m_password = password;
    options.m_caCertificate = certificate;
    options.m_encrypted = encrypted;
    options.m_verifyCertificate = !insecure;
    return options;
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
    const bool  grant = commandLine.hasOption("grant");
    const bool  deny = commandLine.hasOption("deny");
    const bool  listRules = commandLine.hasOption("list-rules");
    const bool  addMember = commandLine.hasOption("add-member");
    const bool  removeMember = commandLine.hasOption("remove-member");
    const String revokeId = commandLine.getOptionValue("revoke");
    const bool  permissionVerb = grant || deny || listRules || addMember || removeMember || !revokeId.empty();
    const bool  remoteAccountVerb = deleteAccount || listAccounts || !importFile.empty() ||
                                    !exportFile.empty() || !arguments.empty();

    // One operation per call. A bare account name, --delete, --list, --import and --export are the
    // account verbs; the permission verbs take their own arguments. Both kinds of verb go through
    // the Control API.
    int operations = 0;
    for (const bool chosen: {listAccounts, !importFile.empty(), !exportFile.empty(), permissionVerb,
                            (deleteAccount || !arguments.empty()) && !permissionVerb})
    {
        if (chosen)
        {
            ++operations;
        }
    }
    if (operations > 1)
    {
        CERR("Choose one operation at a time: an account, --list, --import, --export, or a permission verb.");
        return 1;
    }
    if (operations == 0)
    {
        CERR("Nothing to do. Give an account name, or one of --delete, --list, --import, --export, "
             "--grant, --deny, --revoke, --list-rules, --add-member and --remove-member.");
        CERR("Run 'xmq_passwd --help' for the list of options.");
        return 1;
    }

    const auto argumentCount = [&](const size_t wanted, const char* use)
    {
        if (arguments.size() != wanted)
        {
            CERR(use << " needs " << wanted << " argument(s); " << arguments.size() << " were given.");
            return false;
        }
        return true;
    };
    if ((grant || deny) && !argumentCount(3, grant ? "--grant" : "--deny"))
    {
        return 1;
    }
    if ((addMember || removeMember) && !argumentCount(2, addMember ? "--add-member" : "--remove-member"))
    {
        return 1;
    }
    if (listRules && arguments.size() > 1)
    {
        CERR("--list-rules takes at most one argument: a group name.");
        return 1;
    }
    if ((permissionVerb || remoteAccountVerb) && commandLine.getOptionValue("admin-password").empty())
    {
        CERR("--admin-password is required for the remote verbs.");
        return 1;
    }
    if (!permissionVerb && arguments.size() > 1)
    {
        CERR("One account name at a time; '" << arguments[1] << "' was not expected.");
        return 1;
    }

    try
    {
        const auto configurationPath =
            DirectoryNames::resolveConfigurationFile(commandLine.getOptionValue("configuration-file").c_str());
        DirectoryNames::setConfigurationFile(configurationPath);

        int apiPort = 0;
        try
        {
            apiPort = std::stoi(commandLine.getOptionValue("api-port").c_str());
        }
        catch (const std::exception&)
        {
            throw Exception("--api-port must be a number between 1 and 65535.");
        }

        auto client = ControlApiClient(apiOptions(
            commandLine, configurationPath, commandLine.getOptionValue("api-host"), apiPort,
            commandLine.getOptionValue("admin-user"), commandLine.getOptionValue("admin-password"),
            commandLine.getOptionValue("ca-file"), commandLine.hasOption("insecure")));

        if (permissionVerb)
        {
            if (grant || deny)
            {
                addRule(client, arguments[0], arguments[1], arguments[2], deny, grant ? "--grant" : "--deny");
            }
            else if (!revokeId.empty())
            {
                const auto id = std::stoi(revokeId.c_str());
                if (id <= 0)
                {
                    throw Exception("--revoke needs a rule id greater than zero.");
                }
                revokeRule(client, id);
            }
            else if (listRules)
            {
                showRules(client, arguments.empty() ? String() : arguments[0]);
            }
            else
            {
                setMembership(client, arguments[0], arguments[1], addMember);
            }
            return 0;
        }

        if (listAccounts)
        {
            listUsers(client);
            return 0;
        }

        if (!importFile.empty())
        {
            return importPasswordFile(client, filesystem::path(importFile.c_str())) ? 0 : 1;
        }

        if (!exportFile.empty())
        {
            exportPasswordFile(client, filesystem::path(exportFile.c_str()));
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
            removeUser(client, username);
            return 0;
        }

        // An account name on its own is Mosquitto's default action: change the password of an
        // account that exists, create one that does not. One word for both is what makes a script
        // that sets a password once and a script that changes it later the same line.
        const auto exists = userExists(client, username);
        const auto password = readPassword(username, batch);
        if (exists)
        {
            changeUserPassword(client, username, password);
        }
        else
        {
            addUser(client, username, password);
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
