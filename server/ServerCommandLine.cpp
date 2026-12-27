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

#include "ServerCommandLine.h"

#include "base/xmq-config.h"
#include "common/DirectoryNames.h"

using namespace std;
using namespace sptk;
using namespace xmq;

ServerCommandLine::ServerCommandLine()
    : CommandLine("XMQ Server " + String(XMQ_VERSION_NUMBER),
                  "Message Queue Server. Copyright (C) 2022-2025 Alexey Parshin",
                  "xmq_server [options]")
{
    const auto       defaultConfigPath = DirectoryNames::confDirectory() / "xmq_server.conf";
    const Visibility alwaysVisible("");
    defineParameter("configuration-file", "c", "configuration file", "", alwaysVisible,
                    defaultConfigPath.string(), "Configuration file path, or a name such as xmq2 for a sibling of the installed configuration directory.");
    defineOption("join-cluster", "", alwaysVisible,
                 "Ask the running node selected by -c to join its shared database's cluster, then exit. "
                 "Read the administrator password from standard input.");
    defineOption("leave-cluster", "", alwaysVisible,
                 "Ask the running node selected by -c to leave its cluster, then exit. "
                 "Read the administrator password from standard input.");
    defineParameter("admin-user", "", "username", "", alwaysVisible, "admin",
                    "Administrator account for --join-cluster and --leave-cluster.");
    defineOption("configuration-root", "", alwaysVisible,
                 "Print the parent directory containing named configurations and exit.");
    defineParameter("clone-nodes", "", "count", "", alwaysVisible, "",
                    "Backend for xmq_clone_nodes: move stopped xmq to xmq1, create xmq2..xmqN "
                    "with ports offset by node index minus one, then exit. No nodes are started.");
    defineParameter("clone-node", "", "source configuration", "", alwaysVisible, "",
                    "Create a standalone clone in a new directory selected by -c, with a new UUID "
                    "and certificates, then exit. Requires --node-name, --node-host, --mqtt-port, "
                    "--mqtt-ssl-port and --web-port. The source node is not changed.");
    defineParameter("node-name", "", "name", "", alwaysVisible, "", "Name of the cloned node.");
    defineParameter("node-host", "", "host", "", alwaysVisible, "", "Advertised host of the cloned node.");
    defineParameter("mqtt-port", "", "port", "", alwaysVisible, "", "MQTT port of the cloned node.");
    defineParameter("mqtt-ssl-port", "", "port", "", alwaysVisible, "", "MQTT TLS port of the cloned node.");
    defineParameter("web-port", "", "port", "", alwaysVisible, "", "Web interface port of the cloned node.");
    defineParameter("users-file", "U", "users file", "", alwaysVisible, "",
                    "Users file path. Defaults to 'xmq_users.conf' beside the configuration file, "
                    "so two servers with configurations in separate directories keep separate "
                    "accounts without being told to.");
    defineParameter("backup", "", "file", "", alwaysVisible, "",
                    "Write a full restorable backup archive to this file and exit. The archive "
                    "holds configuration, secrets, TLS material, the configuration database and "
                    "persistent broker state; protect it like a private key. The broker is not "
                    "started by this command.");
    defineParameter("template", "", "file", "", alwaysVisible, "",
                    "Write a sanitized deployment template archive to this file and exit. The "
                    "template contains no secrets, private keys or persistent broker state, and "
                    "uses a fresh node identity; the broker is not started by this command.");
    defineParameter("restore", "", "file", "", alwaysVisible, "",
                    "Restore a backup archive into the node selected by -c, or the default "
                    "configuration when -c is omitted, and exit. Overwrites the configuration and "
                    "configuration database without reading the current configuration; never starts "
                    "the broker. Stored broker data is handled by --restore-data-mode.");
    defineParameter("restore-data-mode", "", "mode", "", alwaysVisible, "preserve",
                    "What --restore does with stored broker data: preserve leaves the target "
                    "storage untouched, restore clears it and imports the backup records, clear "
                    "removes stored records. Default preserve.");
    defineParameter("restore-database-uri", "", "uri", "", alwaysVisible, "",
                    "Target configuration database for --restore. Required when the backup used "
                    "PostgreSQL or MySQL; empty restores a SQLite backup to xmq_users.db beside "
                    "the configuration.");
    defineParameter("restore-storage-uri", "", "uri", "", alwaysVisible, "",
                    "Target persistence storage URI for --restore. Empty keeps a non-SQLite URI "
                    "from the backup and places a SQLite storage in xmq_storage.db beside the "
                    "configuration.");
    defineParameter("log-file", "l", "log file", "", alwaysVisible,
                    "xmq_server.log", "Log file path.");
    defineParameter("pid-file", "", "file", "", alwaysVisible, "",
                    "Write the process id to this file while the broker runs and remove it on a clean "
                    "stop. Empty (the default) writes none. --check-config and the other "
                    "commands that exit immediately never write it.");
#ifndef _WIN32
    defineParameter("user", "", "account", "", alwaysVisible, "",
                    "Switch to this account after the listeners and files are open, before the first "
                    "client is served. Requires starting as root; an account the process already runs "
                    "as is accepted as nothing to do.");
    defineParameter("group", "", "group", "", alwaysVisible, "",
                    "Switch to this group with --user. Empty uses the account's own primary group.");
#endif
    defineOption("reset", "r", alwaysVisible, "Reset persistent storage. Overrides configuration.");
    defineOption("check-config", "", alwaysVisible,
                 "Check the configuration file selected by -c and exit. Nothing is started, no database "
                 "is opened and the file is not changed. Warnings name keys that have no effect.");
    defineOption("reset-configuration", "", alwaysVisible,
                 "Replace the configuration file with a starting one and carry on: MQTT on 1883 and 8883, "
                 "the configuration interface on 18883, persistence off. The way back when a configuration "
                 "will not start and the interface that would fix it is what is not coming up. The old file "
                 "is kept beside it with an '.old' suffix. Accounts are not touched, and one for 'admin', "
                 "without a password, is created if there are none at all. A node whose accounts live in a "
                 "PostgreSQL or MySQL database also keeps settings there - the storage, the cluster switches, "
                 "the queue and server limits, the logging - so its row in that database is retired first: "
                 "otherwise the next start with the same database would put them all back. If the database "
                 "cannot be reached, nothing is changed.");
    defineParameter("set-password", "", "account", "", alwaysVisible, "",
                    "Set the password of an account and exit. The password is read from standard "
                    "input, not from the command line, so it stays out of the process list and the "
                    "shell history. This is the only way to give the administrator a password "
                    "without the configuration interface - which matters wherever that interface "
                    "cannot be reached, a container being the clearest case: until the "
                    "administrator has a password the interface answers on the loopback address "
                    "only, and a container's loopback is not the host's. To add, list and remove "
                    "accounts as well, xmq_passwd does the same without starting the broker.");
    defineOption("debug", "d", alwaysVisible, "Debug logging. Overrides configuration.");
    defineOption("help", "h", alwaysVisible, "Show help");
    defineOption("version", "v", alwaysVisible, "Print the version and exit.");
#ifdef _WIN32
    defineOption("install-service", "i", alwaysVisible, "Install XMQ Windows service.");
    defineOption("uninstall-service", "u", alwaysVisible, "Uninstall XMQ Windows service.");
    // Windows alone still has two ways to run, so it alone still needs to be told which. Everywhere
    // else the broker stays in the foreground and there is nothing to choose, so the option is gone
    // rather than accepted and ignored.
    defineOption("console", "s", alwaysVisible, "Start as a console application, not as a service.");
#endif
#ifdef __linux__
    // Only where it means something - see CpuAffinity::useBestCores().
    defineOption("use-cpu-affinity", "", alwaysVisible,
                 "Restrict the server to one hardware thread per physical CPU core. By default CPU "
                 "scheduling is left entirely to the OS. This option leaves hyperthread siblings unused, "
                 "which can help on machines where they contend for execution units instead of adding "
                 "throughput.");
#endif
}
