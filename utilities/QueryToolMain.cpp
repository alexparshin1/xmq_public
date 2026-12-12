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
 * @brief A count of the broker's live state from the command line: xmq_query.
 *
 * The broker answers `GetStatistics` with the figures every deployment watches; this asks a
 * question written at the moment it is needed - how many clients on this listener, how many
 * subscriptions to this filter, how many topics under this tree - and prints one number. It is
 * the same `CountState` a script would post to the Control API, with the sign-in and the JSON
 * done here so a shell does not have to.
 *
 * Reads only. The query language and its refusals are described in doc/StateQuery.md.
 */

#include "base/xmq-config.h"
#include "common/DirectoryNames.h"
#include "server/ControlApiClient.h"
#include "service/CCountState.h"
#include "service/CCountStateResponse.h"

#include <sptk5/CommandLine.h>
#include <sptk5/cutils>

#include <string>

using namespace std;
using namespace sptk;
using namespace xmq;

namespace {

class QueryToolCommandLine final : public CommandLine
{
public:
    QueryToolCommandLine()
        : CommandLine("xmq_query " + String(XMQ_VERSION_NUMBER),
                      "XMQ broker state query. Copyright (C) 2022-2026 Alexey Parshin",
                      "xmq_query [options] <query>")
    {
        const auto       defaultConfigPath = DirectoryNames::confDirectory() / "xmq_server.conf";
        const Visibility alwaysVisible("");
        defineParameter("configuration-file", "f", "configuration file", "", alwaysVisible,
                        defaultConfigPath.string(),
                        "Configuration whose Control API port and certificate are used. The query "
                        "itself is answered by the running broker, not read from this file.");

        // The interface, not MQTT: the query is answered by the process that holds the state.
        defineParameter("api-host", "", "host", "", alwaysVisible, "127.0.0.1",
                        "Host the configuration interface listens on.");
        defineParameter("api-port", "", "port", "[0-9]+", alwaysVisible, "0",
                        "Configuration interface port. Zero takes it from the configuration file.");
        defineParameter("admin-user", "", "username", "", alwaysVisible, "admin",
                        "Administrator account used to sign in to the Control API.");
        defineParameter("admin-password", "", "password", "", alwaysVisible, "",
                        "Administrator password for the Control API.");
        defineParameter("ca-file", "", "certificate", "", alwaysVisible, "",
                        "Trusted certificate for the interface's TLS port. Empty takes the node "
                        "certificate named by the configuration.");
        defineOption("insecure", "", alwaysVisible,
                     "Do not verify the interface's certificate. Only for a node whose certificate "
                     "cannot be trusted from this machine.");

        defineOption("help", "h", alwaysVisible, "Show help");
        defineOption("version", "v", alwaysVisible, "Print the version and exit.");
    }
};

} // namespace

int main(int argc, const char* argv[])
{
    QueryToolCommandLine commandLine;
    try
    {
        commandLine.init(static_cast<size_t>(argc), argv);
    }
    catch (const Exception& exception)
    {
        CERR(exception.message());
        CERR("Run 'xmq_query --help' for the list of options.");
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
    if (arguments.empty())
    {
        CERR("No query given. Ask, for example: xmq_query \"SELECT COUNT(clients)\"");
        return 1;
    }
    if (commandLine.getOptionValue("admin-password").empty())
    {
        CERR("--admin-password is required.");
        return 1;
    }

    // The query is one argument in practice, quoted in the shell; joining lets an unquoted one
    // through as well, which is how it is typed when a script builds the words itself.
    string query;
    for (const auto& argument: arguments)
    {
        if (!query.empty())
        {
            query += ' ';
        }
        query += argument.c_str();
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

        auto client = ControlApiClient(ControlApiClient::fromConfiguration(
            configurationPath, commandLine.getOptionValue("api-host"), apiPort,
            commandLine.getOptionValue("admin-user"), commandLine.getOptionValue("admin-password"),
            commandLine.getOptionValue("ca-file"), commandLine.hasOption("insecure")));

        CCountState         request;
        CCountStateResponse response;
        request.m_query = query;
        client.call("CountState", request, response);

        if (response.m_result.m_success.asBool() != true)
        {
            CERR(response.m_result.m_description.asString());
            return 1;
        }
        if (response.m_count.isNull())
        {
            CERR("The broker answered without a count.");
            return 1;
        }

        COUT(response.m_count.asInteger());
        return 0;
    }
    catch (const Exception& exception)
    {
        CERR(exception.message());
        return 1;
    }
    catch (const std::exception& exception)
    {
        CERR(exception.what());
        return 1;
    }
}
