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

#include "server/Settings/Settings.h"
#include "common/DirectoryNames.h"

#include <gtest/gtest.h>

#include <filesystem>

#ifdef _WIN32
#include <process.h>
#else
#include <unistd.h>
#endif

using namespace std;
using namespace sptk;
using namespace xmq;

namespace {

String configurationText(const int mqttPort = 18886, const String& extra = {})
{
    String text = R"({
        "connections": {
            "listener": [{"id": 1, "name": "Default", "protocol": "MQTT", "bind_ip": "127.0.0.1",
                          "port": __PORT__, "threads": 1, "enable": true}],
            "ssl_keys": {"cafile": "", "keyfile": "${ProgramCerts}/node.key",
                         "certfile": "${ProgramCerts}/node.crt", "verify_depth": 0}
        },
        "server_limits": {"send_threads": 1, "receive_threads": 1, "max_topic_alias": 8},
        "queue_limits": {"max_size": 128, "max_inflight_messages": 16__QUEUE_EXTRA__},
        "authentication": {"allow_anonymous": false},
        "persistence": {"redis_uri": "redis://localhost:6379", "enabled": false},
        "logging": {"log_to": "xmq_server.log", "min_log_level": "INFO", "log_level": {
            "ack": "INFO", "connect": "INFO", "disconnect": "INFO", "publish": "INFO",
            "subscribe": "INFO", "unsubscribe": "INFO", "server_connections": "INFO",
            "server_events": "INFO", "cluster_connections": "INFO", "cluster_events": "INFO"}},
        "web_service": {"listener_port": 0},
        "bridges": [],
        "cluster": {"this_node": {"node_name": "check-node", "host_port": "localhost:8883"}}
    })";
    text = text.replace("__PORT__", String(to_string(mqttPort)));
    text = text.replace("__QUEUE_EXTRA__", extra);
    return text;
}

int processId()
{
#ifdef _WIN32
    return _getpid();
#else
    return ::getpid();
#endif
}

filesystem::path testDirectory()
{
    // Unique per call, not per process: the name used to be the pid alone, so every test in
    // this file shared one directory, and on Windows remove_all of the previous test's
    // directory throws while its database files are still open in this process ("being used
    // by another process") - and the leftover of a killed run fails the same way before the
    // test starts. A fresh name per call sidesteps both; the non-throwing remove is for the
    // leftovers, which nobody is obliged to collect.
    static unsigned long long counter = 0;
    const auto directory = filesystem::temp_directory_path() /
                           ("xmq_extension_instance_" + to_string(processId()) + "_" + to_string(++counter));
    error_code ignored;
    filesystem::remove_all(directory, ignored);
    filesystem::create_directories(directory);
    return directory;
}

} // namespace

/**
 * A check has to work before a restart, which is the moment it is for: it must not open a
 * database, create an account or rewrite the file it was given.
 */
TEST(XMQ_ConfigurationFile, zeroLeaseSecondsMeansTheDefaultAndANegativeOneIsRefused)
{
    const auto directory = testDirectory();
    const auto path = directory / "xmq_server.conf";
    Strings    warnings;

    auto text = configurationText();
    text = text.replace(R"("cluster": {)", R"("cluster": {"lease_seconds": 0, "links": 0, )");
    Buffer(text).saveToFile(path);
    const auto leaseError = Settings::checkConfiguration(path, warnings);
    EXPECT_TRUE(leaseError.empty()) << leaseError.c_str();

    text = text.replace(R"("lease_seconds": 0)", R"("lease_seconds": -1)");
    Buffer(text).saveToFile(path);
    const auto error = Settings::checkConfiguration(path, warnings);
    EXPECT_NE(error.find("cluster.lease_seconds"), String::npos) << error.c_str();

    { error_code ignored; filesystem::remove_all(directory, ignored); }
}

TEST(XMQ_ConfigurationFile, protocolPolicyValuesAreCheckedAndDefaulted)
{
    const auto directory = testDirectory();
    const auto path = directory / "xmq_server.conf";
    Strings    warnings;

    // An absent policy is the old behaviour: upgrading, QoS 0 queueing and retained messages on,
    // the other three off, and no QoS ceiling.
    Buffer(configurationText()).saveToFile(path);
    EXPECT_TRUE(Settings::checkConfiguration(path, warnings).empty());

    Settings settings;
    const auto usersPath = directory / "xmq_users.conf";
    Buffer(R"({"users": []})").saveToFile(usersPath);
    settings.loadConfiguration(path, usersPath);
    EXPECT_TRUE(settings.m_server_limits.m_upgrade_outgoing_qos.asBool());
    EXPECT_TRUE(settings.m_server_limits.m_queue_qos0_messages.asBool());
    EXPECT_FALSE(settings.m_server_limits.m_check_retain_source.asBool());
    EXPECT_FALSE(settings.m_server_limits.m_use_username_as_clientid.asBool());
    EXPECT_TRUE(settings.m_server_limits.m_retain_available.asBool());
    EXPECT_EQ(2, settings.m_server_limits.m_max_qos.asInteger());
    EXPECT_EQ(0, settings.m_server_limits.m_retain_expiry_interval.asInteger());

    // The two numbers are bounded: a QoS ceiling outside the protocol's range and a negative
    // retain life are refused before a restart, with the key that is wrong named.
    auto text = configurationText();
    text = text.replace(R"("send_threads": 1)", R"("send_threads": 1, "max_qos": 3)");
    Buffer(text).saveToFile(path);
    EXPECT_NE(Settings::checkConfiguration(path, warnings).find("server_limits.max_qos"), String::npos);

    text = text.replace(R"("max_qos": 3)", R"("max_qos": 1, "retain_expiry_interval": -1)");
    Buffer(text).saveToFile(path);
    EXPECT_NE(Settings::checkConfiguration(path, warnings).find("server_limits.retain_expiry_interval"), String::npos);

    { error_code ignored; filesystem::remove_all(directory, ignored); }
}

TEST(XMQ_ConfigurationFile, messageSizeLimitDefaultsToZeroAndNegativeIsRefused)
{
    const auto directory = testDirectory();
    const auto path = directory / "xmq_server.conf";
    Strings    warnings;

    Buffer(configurationText()).saveToFile(path);
    EXPECT_TRUE(Settings::checkConfiguration(path, warnings).empty());

    Settings settings;
    const auto usersPath = directory / "xmq_users.conf";
    Buffer(R"({"users": []})").saveToFile(usersPath);
    settings.loadConfiguration(path, usersPath);
    EXPECT_EQ(0, settings.m_server_limits.m_message_size_limit.asInteger())
        << "an absent message_size_limit must default to 0 (unlimited)";

    auto text = configurationText();
    text = text.replace(R"("send_threads": 1)", R"("send_threads": 1, "message_size_limit": 0)");
    Buffer(text).saveToFile(path);
    EXPECT_TRUE(Settings::checkConfiguration(path, warnings).empty());

    text = text.replace(R"("message_size_limit": 0)", R"("message_size_limit": 1024)");
    Buffer(text).saveToFile(path);
    EXPECT_TRUE(Settings::checkConfiguration(path, warnings).empty());

    text = text.replace(R"("message_size_limit": 1024)", R"("message_size_limit": -1)");
    Buffer(text).saveToFile(path);
    const auto error = Settings::checkConfiguration(path, warnings);
    EXPECT_NE(error.find("server_limits.message_size_limit"), String::npos)
        << "a negative message_size_limit was not refused by its key: " << error.c_str();

    { error_code ignored; filesystem::remove_all(directory, ignored); }
}

TEST(XMQ_ConfigurationFile, tlsVersionFloorIsCheckedBeforeARestart)
{
    const auto directory = testDirectory();
    const auto path = directory / "xmq_server.conf";
    Strings    warnings;

    auto text = configurationText();
    text = text.replace(R"("verify_depth": 0})", R"("verify_depth": 0, "tls_version": "1.3"})");
    Buffer(text).saveToFile(path);
    EXPECT_TRUE(Settings::checkConfiguration(path, warnings).empty()) << "a known TLS version was refused";

    text = text.replace(R"("tls_version": "1.3")", R"("tls_version": "1.1")");
    Buffer(text).saveToFile(path);
    const auto error = Settings::checkConfiguration(path, warnings);
    EXPECT_NE(error.find("connections.ssl_keys.tls_version"), String::npos) << error.c_str();

    { error_code ignored; filesystem::remove_all(directory, ignored); }
}

TEST(XMQ_ConfigurationFile, includeDirMergesFilesOverTheMainConfiguration)
{
    const auto directory = testDirectory();
    const auto path = directory / "xmq_server.conf";
    const auto includes = directory / "conf.d";
    filesystem::create_directories(includes);

    // One setting the main file does not carry, so a value found after a load can only have come
    // from the include; and one key of an object the main file also has, merged rather than
    // replacing its neighbours.
    Buffer(R"({"server_limits": {"max_topic_alias": 16, "sys_interval": 5}})").saveToFile(includes / "10-extra.conf");

    auto text = configurationText();
    text = text.replace(R"("connections": {)", R"("include_dir": "conf.d", "connections": {)");
    Buffer(text).saveToFile(path);

    Strings warnings;
    const auto error = Settings::checkConfiguration(path, warnings);
    EXPECT_TRUE(error.empty()) << error.c_str();

    Settings settings;
    settings.loadConfiguration(path);
    EXPECT_EQ(16, settings.m_server_limits.m_max_topic_alias.asInteger());
    EXPECT_EQ(5, settings.m_server_limits.m_sys_interval.asInteger());

    // A name that is made up is a start-time stop that names the key and the directory, not a
    // broker serving the main file as though the include had been read.
    text = text.replace(R"("include_dir": "conf.d")", R"("include_dir": "no_such_dir")");
    Buffer(text).saveToFile(path);
    const auto missing = Settings::checkConfiguration(path, warnings);
    EXPECT_NE(missing.find("include_dir"), String::npos) << missing.c_str();

    { error_code ignored; filesystem::remove_all(directory, ignored); }
}

TEST(XMQ_ConfigurationFile, sysIntervalIsBounded)
{
    const auto directory = testDirectory();
    const auto path = directory / "xmq_server.conf";
    Strings    warnings;

    auto text = configurationText();
    text = text.replace(R"("send_threads": 1)", R"("send_threads": 1, "sys_interval": 0)");
    Buffer(text).saveToFile(path);
    const auto error = Settings::checkConfiguration(path, warnings);
    EXPECT_NE(error.find("server_limits.sys_interval"), String::npos) << error.c_str();

    text = text.replace(R"("sys_interval": 0)", R"("sys_interval": 5)");
    Buffer(text).saveToFile(path);
    EXPECT_TRUE(Settings::checkConfiguration(path, warnings).empty());

    { error_code ignored; filesystem::remove_all(directory, ignored); }
}

/// The bridge's connection options survive a file: the address list as an array of strings, and
/// the four scalars beside it. A bridge written before they existed still loads, which is the
/// other half of the same check - every one of them is optional.
TEST(XMQ_ConfigurationFile, bridgeConnectionOptionsRoundTrip)
{
    const auto directory = testDirectory();
    const auto path = directory / "xmq_server.conf";

    auto text = configurationText();
    // Placed by position rather than by String::replace: the pattern would be a regular
    // expression, and "[]" is not a character class.
    const String emptyBridges = R"("bridges": [],)";
    const auto   position = text.find(emptyBridges);
    ASSERT_NE(String::npos, position);
    text = text.substr(0, position) + R"("bridges": [{
        "id": 1, "node_name": "remote", "enabled": true, "host_port": "remotea:1883",
        "clean_session": false, "mode": "out",
        "addresses": ["remoteb:1883", "remotec:1883"],
        "restart_timeout": 5, "protocol_version": 4, "keepalive": 30, "max_packet_size": 262144
    }],)" + text.substr(position + emptyBridges.length());
    Buffer(text).saveToFile(path);

    Strings warnings;
    const auto error = Settings::checkConfiguration(path, warnings);
    EXPECT_TRUE(error.empty()) << error.c_str();

    Settings settings;
    settings.loadConfiguration(path);
    ASSERT_EQ(1u, settings.m_bridges.size());
    const auto& bridge = settings.m_bridges.front();
    EXPECT_EQ("remotea:1883", bridge.m_host_port.asString());
    ASSERT_EQ(2u, bridge.m_addresses.size());
    EXPECT_EQ("remoteb:1883", bridge.m_addresses[0].asString());
    EXPECT_EQ("remotec:1883", bridge.m_addresses[1].asString());
    EXPECT_EQ(5, bridge.m_restart_timeout.asInteger());
    EXPECT_EQ(4, bridge.m_protocol_version.asInteger());
    EXPECT_EQ(30, bridge.m_keepalive.asInteger());
    EXPECT_EQ(262144, bridge.m_max_packet_size.asInteger());

    // An address that is not host:port is refused where it is written, not at the first attempt.
    text = text.replace(R"("remotec:1883")", R"("remote-c")");
    Buffer(text).saveToFile(path);
    const auto bad = Settings::checkConfiguration(path, warnings);
    EXPECT_NE(bad.find("addresses"), String::npos) << bad.c_str();

    { error_code ignored; filesystem::remove_all(directory, ignored); }
}

TEST(XMQ_ConfigurationFile, maxInflightBytesIsCheckedAndRoundTrips)
{
    const auto directory = testDirectory();
    const auto path = directory / "xmq_server.conf";
    Strings    warnings;

    Buffer(configurationText(18888, R"(, "max_inflight_bytes": 4096)")).saveToFile(path);
    EXPECT_TRUE(Settings::checkConfiguration(path, warnings).empty());

    Settings settings;
    settings.loadConfiguration(path, directory / "xmq_users.conf");
    ASSERT_FALSE(settings.m_queue_limits.m_max_inflight_bytes.isNull());
    EXPECT_EQ(4096, settings.m_queue_limits.m_max_inflight_bytes.asInteger());

    Buffer(configurationText(18888, R"(, "max_inflight_bytes": -1)")).saveToFile(path);
    const auto error = Settings::checkConfiguration(path, warnings);
    EXPECT_NE(error.find("queue_limits.max_inflight_bytes"), String::npos) << error.c_str();

    { error_code ignored; filesystem::remove_all(directory, ignored); }
}

TEST(XMQ_ConfigurationFile, brokenTlsMaterialMakesTheConfigurationUnusable)
{
    const auto directory = testDirectory();
    const auto path = directory / "xmq_server.conf";
    Strings    warnings;

    // A listener that names a certificate and a key that are not there: a start would not open
    // the port, so --check-config must call the configuration not usable and exit non-zero.
    // The lines are separate, each with the listener and the file, because an operator greps
    // for the path.
    auto text = configurationText(18887);
    text = text.replace(R"("name": "Default", "protocol": "MQTT")",
                        R"("name": "Edge", "protocol": "MQTT+SSL")");
    text = text.replace(R"("threads": 1, "enable": true})",
                        R"("threads": 1, "enable": true,)"
                        R"( "certfile": "/nonexistent/edge.crt", "keyfile": "/nonexistent/edge.key"})");
    Buffer(text).saveToFile(path);

    Strings problems;
    const auto error = Settings::checkConfiguration(path, warnings, &problems);
    EXPECT_FALSE(error.empty()) << "a listener whose TLS material cannot be loaded was called usable";
    ASSERT_EQ(problems.size(), 2U);
    EXPECT_NE(problems[0].find("Listener 'Edge' (MQTT+SSL port 18887)"), String::npos) << problems[0].c_str();
    EXPECT_NE(problems[0].find("edge.crt: file not found"), String::npos) << problems[0].c_str();
    EXPECT_NE(problems[1].find("edge.key: file not found"), String::npos) << problems[1].c_str();

    // A certificate and a key the global set names but which are not on disk are not a problem:
    // a start issues a self-signed pair at those paths, and the default configuration names
    // exactly such a pair on an installation that was never given one.
    Strings generated;
    Buffer(configurationText()).saveToFile(path);
    EXPECT_TRUE(Settings::checkConfiguration(path, warnings, &generated).empty());
    EXPECT_TRUE(generated.empty());

    // A file that is there and is not a certificate is a problem the start cannot repair.
    const auto certificate = directory / "node.crt";
    const auto privateKey = directory / "node.key";
    Buffer("this is not a certificate").saveToFile(certificate);
    Buffer("this is not a key").saveToFile(privateKey);
    std::string json = configurationText().c_str();
    // generic_string: a Windows path's backslashes are not JSON escapes, and the configuration
    // would then be refused for its syntax rather than for the broken material it names.
    for (const auto& [placeholder, replacement]:
         {std::pair{"${ProgramCerts}/node.crt", certificate.generic_string()},
          std::pair{"${ProgramCerts}/node.key", privateKey.generic_string()}})
    {
        const auto position = json.find(placeholder);
        ASSERT_NE(position, std::string::npos) << placeholder;
        json.replace(position, std::string(placeholder).size(), replacement);
    }
    Buffer(String(json)).saveToFile(path);

    Strings brokenGlobal;
    EXPECT_FALSE(Settings::checkConfiguration(path, warnings, &brokenGlobal).empty());
    ASSERT_FALSE(brokenGlobal.empty());
    EXPECT_NE(brokenGlobal.front().find("Server TLS material: "), String::npos) << brokenGlobal.front().c_str();
    EXPECT_NE(brokenGlobal.front().find("no PEM certificate in the file"), String::npos)
        << brokenGlobal.front().c_str();

    { error_code ignored; filesystem::remove_all(directory, ignored); }
}

TEST(XMQ_ConfigurationFile, checkConfigurationNamesWhatIsWrong)
{
    const auto directory = testDirectory();
    const auto path = directory / "xmq_server.conf";

    Buffer(configurationText()).saveToFile(path);

    Strings warnings;
    EXPECT_TRUE(Settings::checkConfiguration(path, warnings).empty());
    EXPECT_TRUE(warnings.empty());

    Buffer(configurationText(99999)).saveToFile(path);
    const auto error = Settings::checkConfiguration(path, warnings);
    EXPECT_NE(error.find("connections.listener[0].port"), String::npos) << error.c_str();

    Buffer(configurationText(18886, R"(, "max_sizee": 1)")).saveToFile(path);
    EXPECT_TRUE(Settings::checkConfiguration(path, warnings).empty());
    ASSERT_FALSE(warnings.empty());
    EXPECT_NE(warnings.front().find("queue_limits.max_sizee"), String::npos) << warnings.front().c_str();

    { error_code ignored; filesystem::remove_all(directory, ignored); }
}

/**
 * An allow list is checked where the rest of a listener is checked: before the file is used, so a
 * typo in it is named rather than leaving a port that quietly admits nobody.
 */
TEST(XMQ_ConfigurationFile, checkConfigurationNamesABadAllowList)
{
    const auto directory = testDirectory();
    const auto path = directory / "xmq_server.conf";
    const String from = R"("threads": 1, "enable": true})";

    auto text = configurationText();
    text = text.replace(from, R"("threads": 1, "enable": true, "whitelist": "10.1.1.1/24, 127.0.0.1"})");
    Buffer(text).saveToFile(path);

    Strings warnings;
    EXPECT_TRUE(Settings::checkConfiguration(path, warnings).empty()) << "a valid allow list was refused";

    text = configurationText();
    text = text.replace(from, R"("threads": 1, "enable": true, "whitelist": "10.1.1.999"})");
    Buffer(text).saveToFile(path);

    const auto error = Settings::checkConfiguration(path, warnings);
    EXPECT_NE(error.find("connections.listener[0].whitelist"), String::npos) << error.c_str();

    { error_code ignored; filesystem::remove_all(directory, ignored); }
}

/**
 * A configuration must not be written that a start would refuse. The check on load is what stops
 * a bad file from running; the same check on save is what keeps it from being written at all.
 */
TEST(XMQ_ConfigurationFile, saveRefusesAValueTheLoadWouldRefuse)
{
    const auto directory = testDirectory();
    const auto path = directory / "xmq_server.conf";
    const auto usersPath = directory / "xmq_users.conf";

    Buffer(configurationText()).saveToFile(path);

    Settings settings;
    settings.loadConfiguration(path, usersPath);

    Buffer before;
    before.loadFromFile(path);

    settings.m_connections.m_listener[0].m_port = 99999;
    EXPECT_THROW(
        settings.setAccountDatabaseUri("sqlite3://localhost/" + (directory / "xmq_users.db").string()),
        invalid_argument);

    // Nothing was persisted: the file is byte-for-byte what was loaded.
    Buffer after;
    after.loadFromFile(path);
    EXPECT_EQ(String(before), String(after));

    { error_code ignored; filesystem::remove_all(directory, ignored); }
}

/**
 * The Settings screen offers Clean start beside the storage it applies to, and what it saves has to
 * be what the next start reads - the screen used to show the value without a way to set it.
 */
TEST(XMQ_ConfigurationFile, theSettingsScreenSavesCleanStart)
{
    const auto directory = testDirectory();
    const auto path = directory / "xmq_server.conf";
    const auto usersPath = directory / "xmq_users.conf";

    Buffer(configurationText()).saveToFile(path);

    Settings settings;
    settings.loadConfiguration(path, usersPath);
    ASSERT_FALSE(settings.m_persistence.m_clean_start.asBool());

    auto values = settings.nodeSettings();
    values.m_clean_start = true;
    const auto rollback = settings.saveNodeSettings(values);

    {
        Settings reloaded;
        reloaded.loadConfiguration(path, usersPath);
        EXPECT_TRUE(reloaded.m_persistence.m_clean_start.asBool())
            << "the value the screen saved is not what the next start reads";
    }

    // The rollback the save hands back is the way out of a failed apply, and it takes this with it.
    rollback();
    Settings restored;
    restored.loadConfiguration(path, usersPath);
    EXPECT_FALSE(restored.m_persistence.m_clean_start.asBool());

    { error_code ignored; filesystem::remove_all(directory, ignored); }
}

/**
 * When the configured file cannot be read, the copy the last successful start kept is what the
 * broker runs on - and a later save must go to the configured file, not to the copy.
 */
TEST(XMQ_ConfigurationFile, lastGoodCopyIsReadAndTheConfiguredPathIsKept)
{
    const auto directory = testDirectory();
    const auto path = directory / "xmq_server.conf";
    const auto usersPath = directory / "xmq_users.conf";

    Buffer(configurationText()).saveToFile(path);

    {
        Settings settings;
        settings.loadConfiguration(path, usersPath);
        ASSERT_EQ(settings.keepLastGoodConfiguration(), "");
    }

    const auto lastGood = Settings::lastGoodConfigurationPath(path);
    ASSERT_TRUE(filesystem::exists(lastGood)) << lastGood.string();

    // What a hand edit gone wrong looks like: a parse error rather than a wrong value.
    Buffer("{\n  \"connections\": {\n").saveToFile(path);

    Settings fallback;
    fallback.loadConfigurationFrom(path, lastGood, usersPath);
    EXPECT_EQ(fallback.configurationPath(), path);
    EXPECT_FALSE(fallback.startupWarning().empty());
    EXPECT_EQ(fallback.m_connections.m_listener[0].m_port.asInteger(), 18886);

    { error_code ignored; filesystem::remove_all(directory, ignored); }
}

TEST(XMQ_ConfigurationFile, acceptsTheTrimmedShapeTheBrokerWrites)
{
    const auto directory = testDirectory();
    const auto path = directory / "xmq_server.conf";

    // What an installed node keeps in its file: the keys that belong to the machine - listeners,
    // their keys, the account policy, the interface certificate - with every setting that lives in
    // the node's row absent. Checking this as though it were the whole configuration refused every
    // configuration the broker had ever written, including the one it had just installed.
    Buffer(R"({
        "connections": {
            "listener": [{"id": 1, "name": "Default", "protocol": "MQTT", "bind_ip": "127.0.0.1",
                          "port": 18886, "threads": 1, "enable": true}],
            "ssl_keys": {"cafile": "", "keyfile": "", "certfile": "", "verify_depth": 0}
        },
        "authentication": {"allow_anonymous": false},
        "web_service": {"certfile": "node.crt", "keyfile": "node.key"}
    })").saveToFile(path);

    Strings    warnings;
    const auto error = Settings::checkConfiguration(path, warnings);
    EXPECT_TRUE(error.empty()) << error.c_str();

    { error_code ignored; filesystem::remove_all(directory, ignored); }
}

TEST(XMQ_ConfigurationFile, auditSettingsAreDefaultedCheckedAndRoundTripped)
{
    const auto directory = testDirectory();
    const auto path = directory / "xmq_server.conf";
    const auto usersPath = directory / "xmq_users.conf";
    Strings    warnings;

    // Absent section: audit is on, writing audit.log in the logs directory, keeping all archives.
    Buffer(configurationText()).saveToFile(path);
    EXPECT_TRUE(Settings::checkConfiguration(path, warnings).empty());
    Settings defaults;
    defaults.loadConfiguration(path, usersPath);
    EXPECT_TRUE(defaults.auditEnabled());
    EXPECT_EQ(DirectoryNames::logsDirectory() / "audit.log", defaults.auditFilePath());
    EXPECT_EQ(0, defaults.auditKeepDays());

    const auto replaceOnce = [](std::string& text, const std::string& from, const std::string& to)
    {
        const auto at = text.find(from);
        ASSERT_NE(std::string::npos, at) << "missing text: " << from;
        text.replace(at, from.size(), to);
    };
    const std::string bridges = R"("bridges": [],)";
    const std::string base(configurationText().c_str());

    std::string text = base;
    replaceOnce(text, bridges, R"("audit": {"enabled": true, "path": "audit.log", "keep_days": 3}, "bridges": [],)");
    Buffer(text).saveToFile(path);
    EXPECT_TRUE(Settings::checkConfiguration(path, warnings).empty()) << text;

    Settings settings;
    settings.loadConfiguration(path, usersPath);
    EXPECT_TRUE(settings.auditEnabled());
    EXPECT_EQ(3, settings.auditKeepDays());
    EXPECT_EQ(DirectoryNames::logsDirectory() / "audit.log", settings.auditFilePath());

    // Negative retention is refused before a restart, naming the key.
    std::string negative = text;
    replaceOnce(negative, R"("keep_days": 3)", R"("keep_days": -1)");
    Buffer(negative).saveToFile(path);
    EXPECT_NE(Settings::checkConfiguration(path, warnings).find("audit.keep_days"), String::npos);

    // A path naming a directory is refused with the key and the resolved path.
    std::string directoryText = base;
    replaceOnce(directoryText, bridges,
                R"("audit": {"enabled": true, "path": ")" + directory.generic_string() + R"("}, )" + bridges);
    Buffer(directoryText).saveToFile(path);
    const auto directoryError = Settings::checkConfiguration(path, warnings);
    EXPECT_NE(directoryError.find("audit.path"), String::npos) << directoryError.c_str();
    EXPECT_NE(directoryError.find(directory.generic_string().c_str()), String::npos) << directoryError.c_str();

    // A trailing separator cannot name a file either.
    std::string slashText = base;
    replaceOnce(slashText, bridges, R"("audit": {"path": "audit.log/"}, "bridges": [],)");
    Buffer(slashText).saveToFile(path);
    EXPECT_NE(Settings::checkConfiguration(path, warnings).find("audit.path"), String::npos);

    { error_code ignored; filesystem::remove_all(directory, ignored); }
}

TEST(XMQ_ConfigurationFile, extensionRecheckSecondsIsCheckedBeforeARestart)
{
    const auto directory = testDirectory();
    const auto path = directory / "xmq_server.conf";
    const auto fragments = directory / "xmq_extensions.d";
    filesystem::create_directories(fragments);
    Strings warnings;

    Buffer(configurationText()).saveToFile(path);

    const auto writeFragment = [&](const std::string& name, const std::string& value)
    {
        Buffer(R"({"extensions":[{"name":")" + name +
               R"(","library":"none","enabled":true,"settings":{"recheck_seconds":")" +
               value + R"("}}]})")
            .saveToFile(fragments / "80-jwt.conf");
    };

    for (const char* value : {"0", "1", "86400"})
    {
        writeFragment("jwt", value);
        EXPECT_TRUE(Settings::checkConfiguration(path, warnings).empty()) << value;
    }

    // The key belongs to the broker's periodic-recheck contract, not to one hard-coded
    // extension name: another extension's malformed value is refused the same way.
    for (const char* value : {"-1", "86401", "not-a-number", ""})
    {
        writeFragment("jwt", value);
        Strings problems;
        const auto error = Settings::checkConfiguration(path, warnings, &problems);
        EXPECT_FALSE(error.empty()) << value;
        EXPECT_NE(problems.join("\n").find("Extension 'jwt'"), String::npos) << value << ": " << problems.join("\n").c_str();
        EXPECT_NE(problems.join("\n").find("recheck_seconds"), String::npos) << value << ": " << problems.join("\n").c_str();

        writeFragment("custom", value);
        Strings customProblems;
        const auto customError = Settings::checkConfiguration(path, warnings, &customProblems);
        EXPECT_FALSE(customError.empty()) << value;
        EXPECT_NE(customProblems.join("\n").find("Extension 'custom'"), String::npos)
            << value << ": " << customProblems.join("\n").c_str();
    }

    { error_code ignored; filesystem::remove_all(directory, ignored); }
}

TEST(XMQ_ConfigurationFile, historySettingsAreDefaultedAndRoundTripped)
{
    const auto directory = testDirectory();
    const auto path = directory / "xmq_server.conf";
    const auto usersPath = directory / "xmq_users.conf";
    Strings    warnings;

    // Absent section: history is off.
    Buffer(configurationText()).saveToFile(path);
    EXPECT_TRUE(Settings::checkConfiguration(path, warnings).empty());
    Settings defaults;
    defaults.loadConfiguration(path, usersPath);
    EXPECT_FALSE(defaults.historySettings().m_enabled.asBool());

    const auto replaceOnce = [](std::string& text, const std::string& from, const std::string& to)
    {
        const auto at = text.find(from);
        ASSERT_NE(std::string::npos, at) << "missing text: " << from;
        text.replace(at, from.size(), to);
    };
    const std::string bridges = R"("bridges": [],)";
    const std::string base(configurationText().c_str());

    std::string text = base;
    replaceOnce(text, bridges, R"("history": {"enabled": true}, "bridges": [],)");
    Buffer(text).saveToFile(path);
    EXPECT_TRUE(Settings::checkConfiguration(path, warnings).empty()) << text;

    Settings settings;
    settings.loadConfiguration(path, usersPath);
    EXPECT_TRUE(settings.historySettings().m_enabled.asBool());

    // The old file settings are accepted and ignored: samples now live in the configuration
    // database and retention is fixed at 24 hours.
    Strings     legacyWarnings;
    std::string legacy = base;
    replaceOnce(legacy, bridges,
                R"("history": {"enabled": true, "path": "metrics.jsonl", "keep_hours": 48}, "bridges": [],)");
    Buffer(legacy).saveToFile(path);
    EXPECT_TRUE(Settings::checkConfiguration(path, legacyWarnings).empty()) << legacy;
    EXPECT_TRUE(legacyWarnings.empty()) << legacyWarnings.join("\n").c_str();
    Settings legacySettings;
    legacySettings.loadConfiguration(path, usersPath);
    EXPECT_TRUE(legacySettings.historySettings().m_enabled.asBool());

    { error_code ignored; filesystem::remove_all(directory, ignored); }
}
