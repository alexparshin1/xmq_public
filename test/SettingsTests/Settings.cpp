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

#include "server/Settings/PasswordHash.h"
#include "server/Settings/Settings.h"
#include "server/Settings/UserStore.h"
#include "server/Settings/ClusterStore.h"
#include "common/RedisCredentials.h"

#include "common/DirectoryNames.h"
#include "common/HostName.h"
#include "server/SelfSignedCertificate.h"
#include "server/Cluster/NodeIdentity.h"

#include <sptk5/xdoc/Document.h>

#include <gtest/gtest.h>
#include <limits>
#include <set>
#include <openssl/pem.h>
#include <openssl/x509_vfy.h>

using namespace std;
using namespace sptk;
using namespace xmq;

static const String g_testConfig = R"({
        "connections": {
            "ssl_keys": {
                "cafile": "${ProgramCerts}/ca.crt",
                "keyfile": "${ProgramCerts}/server.key",
                "certfile": "${ProgramCerts}/server.crt",
                "verify_depth": 0,
            },
            "listener": [
                {
                    "id": 1,
                    "name": "Not Encrypted",
                    "protocol": "MQTT",
                    "bind_ip": "0.0.0.0",
                    "port": 1880,
                    "threads": 16,
                    "enable": true
                },
                {
                    "id": 2,
                    "name": "Encrypted",
                    "protocol": "MQTT+SSL",
                    "bind_ip": "0.0.0.0",
                    "port": 8880,
                    "threads": 1,
                    "enable": true
                }
            ]
        },
        "server_limits": {
            "send_threads": 3,
            "receive_threads": 3,
            "max_topic_alias": 128
        },
        "queue_limits": {
            "max_size": 16384,
            "max_inflight_messages": 128
        },
        "authentication": {
            "allow_anonymous": false,
            "users": [
                {
                    "id": 1,
                    "username": "admin",
                    "password": "eyJ0eXAiOiJKV1QiLCJhbGciOiJIUzI1NiJ9.eyJpYXQiOjE3MTk5MDI2MTIsImlzcyI6InNldHRpbmdzIiwiZXhwIjowLCJwYXNzd29yZCI6ImFkbWluIiwiaW5mbyI6eyJ1c2VybmFtZSI6ImFkbWluIiwiZGVwYXJ0bWVudCI6IiIsImNvbXBhbnkiOiIifX0.Ec1A-kciaOsqU95ljcaiHBBbU63hOf_Tk_C6JRxKCms",
                    "is_admin": true,
                    "is_enabled": true
                },
                {
                    "id": 2,
                    "username": "user",
                    "password": "eyJ0eXAiOiJKV1QiLCJhbGciOiJIUzI1NiJ9.eyJpYXQiOjE3MTk5MDI2MTIsImlzcyI6InNldHRpbmdzIiwiZXhwIjowLCJwYXNzd29yZCI6InNlY3JldCIsImluZm8iOnsidXNlcm5hbWUiOiJ1c2VyIiwiZGVwYXJ0bWVudCI6IiIsImNvbXBhbnkiOiIifX0.2-4mzf9XtnKDCcArX0ZvVWJ6-PaAjKzS_DMvOZASiuU",
                    "is_admin": false,
                    "is_enabled": true
                }
            ]
        },
        "persistence": {
            "redis_uri": "redis://localhost:6379",
            "clean_start": true,
            "max_threads": 4,
            "max_redis_connections": 32
        },
        "logging": {
            "log_to": "xmq_server.log",
            "min_log_level": "DEBUG",
            "log_level_available": ["DEBUG","INFO","NOTICE","WARNING","ERROR","PANIC"],
            "log_level": {
                "ack": "INFO",
                "connect": "DEBUG",
                "disconnect": "DEBUG",
                "publish": "DEBUG",
                "subscribe": "DEBUG",
                "unsubscribe": "DEBUG",
                "server_connections": "DEBUG",
                "server_events": "DEBUG",
                "cluster_connections": "DEBUG",
                "cluster_events": "DEBUG"
            },
        },
        "web_service": {
            "listener_port": 18880
        },
        "bridges": [
            {
                "id": 1,
                "node_name": "EMQX",
                "enabled": false,
                "host_port": "localhost:1883",
                "username": "user",
                "password": "secret",
                "client_id": "xmq_bridge",
                "clean_session": false,
                "topics": ["#"],
                "mode": "out"
            },
            {
                "id": 2,
                "node_name": "Mosquitto",
                "enabled": true,
                "host_port": "localhost:1882",
                "username": "user",
                "password": "secret",
                "client_id": "xmq_bridge",
                "clean_session": false,
                "topics": ["#"],
                "mode": "inout"
            },
            {
                "id": 3,
                "node_name": "xmq-1880",
                "enabled": true,
                "host_port": "localhost:1880",
                "username": "cluster",
                "password": "cluster",
                "client_id": "xmq_bridge",
                "clean_session": false,
                "topics": ["topic/1"],
                "mode": "cluster"
            },
            {
                "id": 4,
                "node_name": "xmq-1886",
                "enabled": true,
                "host_port": "localhost:1886",
                "username": "cluster",
                "password": "cluster",
                "client_id": "xmq_bridge",
                "clean_session": false,
                "topics": ["topic/2"],
                "mode": "cluster"
            }
        ],
        "cluster": {
            "this_node": {
                "node_name": "xmq-1880",
                "host_port": "localhost:1880",
            }
        }
    })";

TEST(XMQ_Settings, load)
{
    const Buffer config(g_testConfig);
    Settings     settings;
    settings.loadConfiguration(config);

    EXPECT_EQ(settings.m_connections.m_listener[0].m_port.asInteger(), 1880);
    EXPECT_STREQ(settings.m_connections.m_listener[0].m_bind_ip.asString().c_str(), "0.0.0.0");
    EXPECT_EQ(settings.m_connections.m_listener[0].m_threads.asInteger(), 16);
    // The shipped configuration does not name a proxy protocol; absent stays absent, and none
    // is what a listener without the key reads.
    EXPECT_TRUE(settings.m_connections.m_listener[0].m_proxy_protocol.isNull());

    EXPECT_EQ(settings.m_queue_limits.m_max_size.asInteger(), 16384);
    EXPECT_EQ(settings.m_queue_limits.m_max_inflight_messages.asInteger(), 128);

    EXPECT_TRUE(settings.userManager().authenticate("user", "secret"));
}

TEST(XMQ_Settings, queueInflightBytesLoadsAndAnAbsentFieldIsNotAClear)
{
    auto text = String(g_testConfig);
    text = text.replace("\"max_inflight_messages\": 128",
                        "\"max_inflight_messages\": 128, \"max_inflight_bytes\": 4096");

    Settings settings;
    settings.loadConfiguration(Buffer(text));
    ASSERT_FALSE(settings.m_queue_limits.m_max_inflight_bytes.isNull());
    EXPECT_EQ(4096, settings.m_queue_limits.m_max_inflight_bytes.asInteger());

    CServerLimits serverLimits = settings.m_server_limits;
    CQueueLimits  queues = settings.m_queue_limits;
    queues.m_max_inflight_bytes = 8192;
    settings.limitsControl("set", serverLimits, queues);
    EXPECT_EQ(8192, settings.m_queue_limits.m_max_inflight_bytes.asInteger());

    // A client that predates the field sends the queue limits without it; that is not a request to
    // clear the configured limit.
    CQueueLimits oldShape;
    oldShape.m_max_size = settings.m_queue_limits.m_max_size;
    oldShape.m_max_inflight_messages = settings.m_queue_limits.m_max_inflight_messages;
    oldShape.m_max_bytes = settings.m_queue_limits.m_max_bytes;
    settings.limitsControl("set", serverLimits, oldShape);
    EXPECT_EQ(8192, settings.m_queue_limits.m_max_inflight_bytes.asInteger());
}

TEST(XMQ_Settings, retainAvailableDefaultsOnAndAnAbsentFieldIsNotAClear)
{
    Settings settings;
    settings.loadConfiguration(Buffer(g_testConfig));
    EXPECT_TRUE(settings.m_server_limits.m_retain_available.asBool())
        << "retained messages are on unless the configuration turns them off";

    CServerLimits serverLimits = settings.m_server_limits;
    CQueueLimits  queues = settings.m_queue_limits;
    serverLimits.m_retain_available = false;
    settings.limitsControl("set", serverLimits, queues);
    EXPECT_FALSE(settings.m_server_limits.m_retain_available.asBool());

    // A client that predates the field sends the limits without it; that is not a request to turn
    // retained messages back on.
    serverLimits = settings.m_server_limits;
    serverLimits.m_retain_available.clear();
    settings.limitsControl("set", serverLimits, queues);
    EXPECT_FALSE(settings.m_server_limits.m_retain_available.asBool())
        << "an absent retain_available must not change the running policy";
}

TEST(XMQ_Settings, messageSizeLimitDefaultsToZeroAndIsStoredInTheNodeRow)
{
    Settings defaults;
    defaults.loadConfiguration(Buffer(g_testConfig));
    EXPECT_EQ(0, defaults.m_server_limits.m_message_size_limit.asInteger())
        << "an absent message_size_limit must default to 0 (unlimited)";

    CServerLimits serverLimits;
    CQueueLimits  queues;
    defaults.limitsControl("get", serverLimits, queues);
    ASSERT_FALSE(serverLimits.m_message_size_limit.isNull());
    EXPECT_EQ(0, serverLimits.m_message_size_limit.asInteger());

    serverLimits.m_message_size_limit = 1024;
    defaults.limitsControl("set", serverLimits, queues);
    EXPECT_EQ(1024, defaults.m_server_limits.m_message_size_limit.asInteger());

    // A client that predates the field sends the limits without it; that is not a request to clear it.
    serverLimits = defaults.m_server_limits;
    serverLimits.m_message_size_limit.clear();
    defaults.limitsControl("set", serverLimits, queues);
    EXPECT_EQ(1024, defaults.m_server_limits.m_message_size_limit.asInteger())
        << "an absent message_size_limit must not clear the running limit";

    // A configuration with a path has a node row; the interface's save must land there and the
    // next start must read it back from the row rather than from the file.
    const auto directory = DirectoryNames::tempDirectory() / "xmq_message_size_limit";
    error_code ignoredError;
    filesystem::remove_all(directory, ignoredError);
    filesystem::create_directories(directory);
    const auto configurationPath = directory / "xmq_server.conf";
    Settings::createConfiguration(configurationPath, directory / "no_such.conf.template");

    Settings settings;
    settings.loadConfiguration(configurationPath);
    CServerLimits configured = settings.m_server_limits;
    CQueueLimits configuredQueues = settings.m_queue_limits;
    configured.m_message_size_limit = 4321;
    settings.limitsControl("set", configured, configuredQueues);

    CServerLimits response;
    CQueueLimits responseQueues;
    settings.limitsControl("get", response, responseQueues);
    ASSERT_FALSE(response.m_message_size_limit.isNull());
    EXPECT_EQ(4321, response.m_message_size_limit.asInteger());

    auto store = make_shared<ClusterStore>(settings.accountsPool());
    const auto row = store->node(settings.nodeIdentity());
    ASSERT_TRUE(row.has_value()) << "the interface did not create/read this node's row";
    ASSERT_TRUE(row->m_messageSizeLimit.has_value()) << "message_size_limit was not written to the node row";
    EXPECT_EQ(4321, *row->m_messageSizeLimit);

    Settings reloaded;
    reloaded.loadConfiguration(configurationPath);
    EXPECT_EQ(4321, reloaded.m_server_limits.m_message_size_limit.asInteger())
        << "a restart did not read message_size_limit back from the node row";

    { error_code ignored; filesystem::remove_all(directory, ignored); }
}

TEST(XMQ_Settings, subjectLogLevels)
{
    const Buffer config(g_testConfig);
    Settings     settings;
    settings.loadConfiguration(config);

    EXPECT_FALSE(settings.logSubjectEnabled(LogSubject::Ack, LogPriority::Debug));
    EXPECT_TRUE(settings.logSubjectEnabled(LogSubject::Publish, LogPriority::Debug));
    EXPECT_TRUE(settings.logSubjectEnabled(LogSubject::ClusterEvents, LogPriority::Debug));

    settings.setLogSubjectsPriority({LogSubject::ClusterEvents, LogSubject::ClusterConnections}, LogPriority::Info);
    EXPECT_FALSE(settings.logSubjectEnabled(LogSubject::ClusterEvents, LogPriority::Debug));
}

TEST(XMQ_Settings, proxyProtocolSurvivesLoadAndSave)
{
    // The listener carries the setting in the configuration file, through the node row and back:
    // what a person saved has to be what the next start reads.
    const Buffer config(String(g_testConfig).replace("\"protocol\": \"MQTT\",",
                                                       "\"protocol\": \"MQTT\", \"proxy_protocol\": \"v2\","));
    Settings     settings;
    settings.loadConfiguration(config);
    ASSERT_EQ(settings.m_connections.m_listener.size(), 2);
    EXPECT_EQ(settings.m_connections.m_listener[0].m_proxy_protocol.asString(), "v2");

    // The listener round-trips through the JSON: written as the connections section the row
    // holds, read back the same way the row is read, the setting is unchanged.
    CConnections stored;
    stored.m_listener = settings.m_connections.m_listener;
    stored.m_ssl_keys = settings.m_connections.m_ssl_keys;
    xdoc::Document document;
    stored.unload(document.root());
    Buffer buffer;
    document.exportTo(xdoc::DataFormat::JSON, buffer, false);

    CConnections roundTrip;
    xdoc::Document loaded;
    loaded.load(String(buffer.c_str(), buffer.bytes()));
    roundTrip.load(loaded.root());
    ASSERT_EQ(roundTrip.m_listener.size(), 2);
    EXPECT_EQ(roundTrip.m_listener[0].m_proxy_protocol.asString(), "v2");
}

TEST(XMQ_Settings, refusesAnUnknownProxyProtocolVersion)
{
    const Buffer config(String(g_testConfig).replace("\"protocol\": \"MQTT\",",
                                                       "\"protocol\": \"MQTT\", \"proxy_protocol\": \"v3\","));
    Settings settings;
    try
    {
        settings.loadConfiguration(config);
        FAIL() << "A configuration naming an unknown proxy protocol must be refused";
    }
    catch (const std::exception& e)
    {
        // Refused by the enumeration the listener's proxy_protocol element now carries, which the
        // schema used to state and the generator used to ignore. The message names the field and
        // the value, which is what an operator needs; it is not the invalid_argument
        // ListenerManager raises for the interface, because a file is refused here before any
        // manager sees it.
        const string message(e.what());
        EXPECT_NE(message.find("proxy_protocol"), string::npos) << message;
        EXPECT_NE(message.find("v3"), string::npos) << message;
    }
}

TEST(XMQ_Settings, listenerSecurityDefaultsAreAbsent)
{
    // A configuration written before the per-listener security fields existed carries none of them,
    // and each stays absent so the listener inherits the global policy. This is the migration promise:
    // no field, no change.
    const Buffer config(g_testConfig);
    Settings     settings;
    settings.loadConfiguration(config);
    const auto& listener = settings.m_connections.m_listener[0];
    EXPECT_TRUE(listener.m_allow_anonymous.isNull());
    EXPECT_TRUE(listener.m_protocol_versions.isNull());
    EXPECT_TRUE(listener.m_clientid_prefixes.isNull());
    EXPECT_TRUE(listener.m_allow_zero_length_clientid.isNull());
    EXPECT_TRUE(listener.m_auto_id_prefix.isNull());
    EXPECT_TRUE(listener.m_mount_point.isNull());
    // The global setting still loads as it always did, untouched by the absent listener fields.
    EXPECT_FALSE(settings.userManager().isAllowAnonymous());
}

TEST(XMQ_Settings, listenerSecuritySurvivesLoadAndSave)
{
    // Every field travels in the configuration file, through the node row and back, like proxy_protocol.
    const Buffer config(String(g_testConfig).replace("\"protocol\": \"MQTT\",",
        "\"protocol\": \"MQTT\", \"allow_anonymous\": true, \"protocol_versions\": \"4,5\", "
        "\"clientid_prefixes\": \"dev-,test-\", \"allow_zero_length_clientid\": true, \"auto_id_prefix\": \"gen-\", "
        "\"mount_point\": \"tenant1/\","));
    Settings     settings;
    settings.loadConfiguration(config);
    ASSERT_EQ(settings.m_connections.m_listener.size(), 2);
    const auto& listener = settings.m_connections.m_listener[0];
    EXPECT_TRUE(listener.m_allow_anonymous.asBool());
    EXPECT_EQ(listener.m_protocol_versions.asString(), "4,5");
    EXPECT_EQ(listener.m_clientid_prefixes.asString(), "dev-,test-");
    EXPECT_TRUE(listener.m_allow_zero_length_clientid.asBool());
    EXPECT_EQ(listener.m_auto_id_prefix.asString(), "gen-");
    EXPECT_EQ(listener.m_mount_point.asString(), "tenant1/");
    // The second listener set nothing, so it still inherits.
    EXPECT_TRUE(settings.m_connections.m_listener[1].m_allow_anonymous.isNull());
    EXPECT_TRUE(settings.m_connections.m_listener[1].m_mount_point.isNull());

    // The listener round-trips through the JSON the database row holds: written as the connections
    // section, read back the same way, every field unchanged.
    CConnections stored;
    stored.m_listener = settings.m_connections.m_listener;
    stored.m_ssl_keys = settings.m_connections.m_ssl_keys;
    xdoc::Document document;
    stored.unload(document.root());
    Buffer buffer;
    document.exportTo(xdoc::DataFormat::JSON, buffer, false);

    CConnections roundTrip;
    xdoc::Document loaded;
    loaded.load(String(buffer.c_str(), buffer.bytes()));
    roundTrip.load(loaded.root());
    ASSERT_EQ(roundTrip.m_listener.size(), 2);
    const auto& restored = roundTrip.m_listener[0];
    EXPECT_TRUE(restored.m_allow_anonymous.asBool());
    EXPECT_EQ(restored.m_protocol_versions.asString(), "4,5");
    EXPECT_EQ(restored.m_clientid_prefixes.asString(), "dev-,test-");
    EXPECT_TRUE(restored.m_allow_zero_length_clientid.asBool());
    EXPECT_EQ(restored.m_auto_id_prefix.asString(), "gen-");
    EXPECT_EQ(restored.m_mount_point.asString(), "tenant1/");
}

TEST(XMQ_Settings, refusesBadProtocolVersions)
{
    // Only 3, 4 and 5, each once. A version outside that set, or a repeat, is refused with a message
    // naming the field, the same way an unknown proxy_protocol is.
    for (const auto* bad: {"2", "3,3", "3,4,6", "3,,4", "4,"})
    {
        const Buffer config(String(g_testConfig).replace("\"protocol\": \"MQTT\",",
            string("\"protocol\": \"MQTT\", \"protocol_versions\": \"") + bad + "\","));
        Settings settings;
        EXPECT_THROW(settings.loadConfiguration(config), invalid_argument) << "protocol_versions='" << bad << "'";
    }
    // Empty and the full set load fine.
    for (const auto* good: {"", "3", "4,5", "3,4,5"})
    {
        const Buffer config(String(g_testConfig).replace("\"protocol\": \"MQTT\",",
            string("\"protocol\": \"MQTT\", \"protocol_versions\": \"") + good + "\","));
        Settings settings;
        EXPECT_NO_THROW(settings.loadConfiguration(config)) << "protocol_versions='" << good << "'";
    }
}

TEST(XMQ_Settings, refusesBadMountPoint)
{
    // A mount point is a single topic prefix: whitespace, the wildcards '#' and '+' and a leading
    // '$' are refused, naming the field. Empty mounts nothing, and a trailing '/' is allowed.
    for (const auto* bad: {"tenant 1", "tenant\\t1", "tenant#1", "tenant+1", "$tenant1"})
    {
        const Buffer config(String(g_testConfig).replace("\"protocol\": \"MQTT\",",
            string("\"protocol\": \"MQTT\", \"mount_point\": \"") + bad + "\","));
        Settings settings;
        EXPECT_THROW(settings.loadConfiguration(config), invalid_argument) << "mount_point='" << bad << "'";
    }
    for (const auto* good: {"", "tenant1", "tenant1/", "a/b"})
    {
        const Buffer config(String(g_testConfig).replace("\"protocol\": \"MQTT\",",
            string("\"protocol\": \"MQTT\", \"mount_point\": \"") + good + "\","));
        Settings settings;
        EXPECT_NO_THROW(settings.loadConfiguration(config)) << "mount_point='" << good << "'";
    }
}

TEST(XMQ_Settings, refusesEmptyClientIdPrefix)
{
    // A comma-separated prefix list with an empty entry is refused: an empty prefix would match every
    // client id and silently turn the restriction off.
    for (const auto* bad: {"dev-,,test-", "dev-,", ",test-", "de v-,test-"})
    {
        const Buffer config(String(g_testConfig).replace("\"protocol\": \"MQTT\",",
            string("\"protocol\": \"MQTT\", \"clientid_prefixes\": \"") + bad + "\","));
        Settings settings;
        EXPECT_THROW(settings.loadConfiguration(config), invalid_argument) << "clientid_prefixes='" << bad << "'";
    }
    const Buffer config(String(g_testConfig).replace("\"protocol\": \"MQTT\",",
        "\"protocol\": \"MQTT\", \"clientid_prefixes\": \"dev-,test-\","));
    Settings settings;
    EXPECT_NO_THROW(settings.loadConfiguration(config));
}

namespace {

/**
 * @brief Write the test configuration out as a template, and return where it landed.
 *
 * The initial setup reads a template from disk, so these tests need one; the installed template
 * is not used, because it is what the machine is configured with rather than something the tests
 * may rely on.
 */
/**
 * @brief A certificates directory that goes away with the test.
 *
 * Applying a setup issues this node's certificate, and the directory it would write it into on a
 * developer's machine belongs to that machine's own installation.
 */
class TemporaryCertificateDirectory
{
public:
    TemporaryCertificateDirectory()
        : m_directory(filesystem::temp_directory_path() /
                      ("xmq_settings_tests_" + to_string(::getpid())))
        // Put back rather than cleared: the run as a whole already points certificates at a
        // directory of its own, and clearing would aim whatever comes next at the machine's.
        , m_previous(DirectoryNames::certsDirectory())
    {
        error_code errorCode;
        filesystem::remove_all(m_directory, errorCode);
        DirectoryNames::setCertsDirectory(m_directory);
    }

    ~TemporaryCertificateDirectory()
    {
        DirectoryNames::setCertsDirectory(m_previous);
        error_code errorCode;
        filesystem::remove_all(m_directory, errorCode);
    }

    TemporaryCertificateDirectory(const TemporaryCertificateDirectory&) = delete;
    TemporaryCertificateDirectory& operator=(const TemporaryCertificateDirectory&) = delete;

    [[nodiscard]] const filesystem::path& path() const { return m_directory; }

private:
    filesystem::path m_directory;
    filesystem::path m_previous;
};

filesystem::path writeConfigurationTemplate()
{
    const auto templateFile = DirectoryNames::tempDirectory() / "xmq_settings_test.conf.template";
    const Buffer templateText(g_testConfig);
    templateText.saveToFile(templateFile);
    return templateFile;
}

/**
 * @brief The port a protocol is served on, or 0 when no listener serves it.
 */
int listenerPort(const Settings& settings, const String& protocol)
{
    for (const auto& listener: settings.m_connections.m_listener)
    {
        if (listener.m_protocol.asString() == protocol)
        {
            return listener.m_port.asInteger();
        }
    }
    return 0;
}

/**
 * @brief An empty directory of its own for a test that writes configuration files.
 */
filesystem::path emptyTestDirectory(const String& name)
{
    const auto directory = DirectoryNames::tempDirectory() / name.c_str();
    filesystem::remove_all(directory);
    filesystem::create_directories(directory);
    return directory;
}

CInitialSetup testInitialSetup()
{
    CInitialSetup setup;
    setup.m_admin_password = "New-Secret1";
    setup.m_cluster_password = "Cluster-Secret1";
    setup.m_node_name = "xmq-1884";
    setup.m_mqtt_port = 1884;
    setup.m_mqtt_ssl_port = 8884;
    setup.m_web_service_port = 18884;
    setup.m_redis_host = "redis-host";
    setup.m_redis_port = 6380;
    return setup;
}

} // namespace

TEST(XMQ_Settings, initialSetupDefaults)
{
    const auto templateFile = writeConfigurationTemplate();

    Settings settings;
    settings.loadConfiguration(Buffer(g_testConfig));

    const auto defaults = settings.initialSetup(templateFile);

    EXPECT_EQ(thisHostName(), defaults.m_node_name.asString());
    EXPECT_EQ(1880, defaults.m_mqtt_port.asInteger());
    EXPECT_EQ(8880, defaults.m_mqtt_ssl_port.asInteger());
    EXPECT_EQ(18880, defaults.m_web_service_port.asInteger());
    // No address, because this template does not turn persistence on: it has a redis_uri but no
    // "enabled". On this page an address is what switches persistence on, so offering one that
    // the template never asked for configures a broker against a Redis nobody installed.
    EXPECT_STREQ("", defaults.m_redis_host.asString().c_str());
    EXPECT_EQ(6379, defaults.m_redis_port.asInteger());
}

TEST(XMQ_Settings, applyInitialSetup)
{
    const TemporaryCertificateDirectory certificates;
    const auto                          templateFile = writeConfigurationTemplate();

    Settings settings;
    settings.loadConfiguration(Buffer(g_testConfig));

    // Something the setup screen does not ask about, changed first: applying has to put it back
    // to what the template says, not leave it as the configuration being replaced had it.
    CServerLimits serverLimits;
    CQueueLimits  queueLimits;
    settings.limitsControl("get", serverLimits, queueLimits);
    queueLimits.m_max_size = 999;
    settings.limitsControl("set", serverLimits, queueLimits);

    settings.applyInitialSetup(testInitialSetup(), templateFile);

    EXPECT_STREQ("xmq-1884", settings.m_cluster.m_this_node.m_node_name.asString().c_str());
    // The node's own address follows the port MQTT+SSL is now served on. The setup named no address,
    // so it is this machine's - never the template's "localhost", which resolves on every machine
    // and reaches the wrong server on all but one of them.
    EXPECT_EQ(thisHostName() + ":8884", settings.m_cluster.m_this_node.m_host_port.asString());

    EXPECT_TRUE(settings.m_cluster.m_this_node.m_encrypted.asBool());
    EXPECT_EQ(1884, listenerPort(settings, "MQTT"));
    EXPECT_EQ(8884, listenerPort(settings, "MQTT+SSL"));
    // Replaced rather than added to: the listeners the template defines are the only ones left.
    EXPECT_EQ(2U, settings.m_connections.m_listener.size());

    EXPECT_EQ(18884, settings.m_web_service.m_listener_port.asInteger());

    EXPECT_TRUE(settings.m_persistence.m_enabled.asBool());
    EXPECT_STREQ("redis://redis-host:6380/0", settings.m_persistence.m_redis_uri.asString().c_str());

    EXPECT_EQ(16384, settings.m_queue_limits.m_max_size.asInteger());

    // The accounts are part of what is replaced: what is left is the administrator with the
    // password the setup carried, and the account cluster peers connect as.
    EXPECT_EQ(2U, settings.userManager().getUsers(".*", false).size());
    EXPECT_TRUE(settings.userManager().authenticate("admin", "New-Secret1"));
    EXPECT_FALSE(settings.userManager().authenticate("admin", "admin"));
    EXPECT_TRUE(settings.userManager().isAdministrator("admin"));
    EXPECT_TRUE(settings.userManager().hasUser("cluster"));
    EXPECT_TRUE(settings.userManager().authenticate("cluster", "Cluster-Secret1"));
    EXPECT_EQ("Cluster-Secret1", settings.clusterPassword());
    EXPECT_FALSE(settings.m_cluster.m_enabled.asBool());

    // The previous installation's MQTT clients are not carried over.
    EXPECT_FALSE(settings.userManager().hasUser("user"));
    EXPECT_FALSE(settings.userManager().authenticate("user", "secret"));
}

TEST(XMQ_Settings, initialSetupKeepsAutomaticThreadsFromTheShippedTemplate)
{
    const TemporaryCertificateDirectory certificates;
    const auto templateFile = filesystem::path(__FILE__).parent_path().parent_path().parent_path() /
                              "xmq_server.conf.template";
    Settings settings;
    settings.loadConfiguration(Buffer(g_testConfig));
    settings.applyInitialSetup(testInitialSetup(), templateFile);

    EXPECT_EQ("auto", settings.m_server_limits.m_send_threads.asString());
    EXPECT_EQ("auto", settings.m_server_limits.m_receive_threads.asString());

    // The persistence profile the published measurements were taken with. The shipped template
    // kept the pre-0.9.19 values long after the built-in default was corrected, so a fresh
    // installation measured minutes of latency at 60,000 persistent messages a second.
    EXPECT_EQ(2, settings.m_persistence.m_max_redis_connections.asInteger());
    EXPECT_EQ(1000, settings.m_persistence.m_max_queued_writes.asInteger());
}

TEST(XMQ_Settings, applyInitialSetupUsesTheAddressItWasGiven)
{
    const TemporaryCertificateDirectory certificates;
    const auto                          templateFile = writeConfigurationTemplate();

    Settings settings;
    settings.loadConfiguration(Buffer(g_testConfig));

    auto setup = testInitialSetup();
    setup.m_node_host = "mqtt-1.example.net";
    settings.applyInitialSetup(setup, templateFile);

    // The address other nodes are told to connect to. Nothing else in the configuration records
    // how this server is reached rather than how it listens.
    EXPECT_EQ("mqtt-1.example.net:8884", settings.m_cluster.m_this_node.m_host_port.asString());
}

TEST(XMQ_Settings, applyInitialSetupIssuesTheNodeCertificate)
{
    const TemporaryCertificateDirectory certificates;
    const auto                          templateFile = writeConfigurationTemplate();

    Settings settings;
    settings.loadConfiguration(Buffer(g_testConfig));

    auto setup = testInitialSetup();
    setup.m_node_host = "mqtt-1.example.net";
    settings.applyInitialSetup(setup, templateFile);

    const auto [certificateFile, privateKeyFile] = Settings::nodeKeyFiles();
    ASSERT_TRUE(filesystem::exists(certificateFile));
    ASSERT_TRUE(filesystem::exists(privateKeyFile));

    // Made out to the address the setup gave, which is the whole reason it is issued here: at
    // startup the only name available is the one this machine calls itself.
    const auto description = SelfSignedCertificate::describe(certificateFile);
    EXPECT_NE(String::npos, description.find("CN=mqtt-1.example.net")) << description.c_str();

    // Both listeners start out on it. A node has one identity, and the shipped certificate that
    // every other installation of XMQ also holds is not it.
    EXPECT_EQ(certificateFile.string(), settings.m_connections.m_ssl_keys.m_certfile.asString());
    EXPECT_EQ(privateKeyFile.string(), settings.m_connections.m_ssl_keys.m_keyfile.asString());
    EXPECT_EQ(certificateFile.string(), settings.m_web_service.m_certfile.asString());
    EXPECT_EQ(privateKeyFile.string(), settings.m_web_service.m_keyfile.asString());
}

TEST(XMQ_Settings, applyInitialSetupKeepsThePreviousCertificate)
{
    const TemporaryCertificateDirectory certificates;
    const auto                          templateFile = writeConfigurationTemplate();

    Settings settings;
    settings.loadConfiguration(Buffer(g_testConfig));

    settings.applyInitialSetup(testInitialSetup(), templateFile);
    const auto [certificateFile, privateKeyFile] = Settings::nodeKeyFiles();
    const auto replaced = SelfSignedCertificate::describe(certificateFile);

    settings.applyInitialSetup(testInitialSetup(), templateFile);

    // Setting a server up again reissues - and the pair it replaces may be one whose fingerprint
    // was published, or that another node was given, so it is kept rather than removed.
    auto previous = certificateFile;
    previous += ".old";
    ASSERT_TRUE(filesystem::exists(previous));
    EXPECT_EQ(replaced, SelfSignedCertificate::describe(previous));
    EXPECT_NE(replaced, SelfSignedCertificate::describe(certificateFile));
}

TEST(XMQ_Settings, refusesANodeAddressCarryingAPort)
{
    const TemporaryCertificateDirectory certificates;
    const auto                          templateFile = writeConfigurationTemplate();

    Settings settings;
    settings.loadConfiguration(Buffer(g_testConfig));

    auto setup = testInitialSetup();
    setup.m_node_host = "mqtt-1.example.net:1883";

    // The ports are asked for separately and appended to this, so an address carrying one of its
    // own would produce an address with two.
    EXPECT_THROW(settings.applyInitialSetup(setup, templateFile), Exception);
}

TEST(XMQ_Settings, applyInitialSetupCreatesAdministrator)
{
    const auto templateFile = writeConfigurationTemplate();

    // A configuration with accounts, but no administrator among them: the setup has to produce
    // one, or it leaves a server nobody can sign in to administer.
    const String withoutAdministrator =
        String(g_testConfig).replace(R"("username": "admin")", R"("username": "operator")");

    Settings settings;
    settings.loadConfiguration(Buffer(withoutAdministrator));
    EXPECT_FALSE(settings.userManager().hasUser("admin"));

    settings.applyInitialSetup(testInitialSetup(), templateFile);

    EXPECT_TRUE(settings.userManager().hasUser("admin"));
    EXPECT_TRUE(settings.userManager().authenticate("admin", "New-Secret1"));
    EXPECT_TRUE(settings.userManager().findUser("admin").m_is_enabled.asBool());
}

TEST(XMQ_Settings, applyInitialSetupTwiceLeavesOneAdministrator)
{
    const auto templateFile = writeConfigurationTemplate();

    Settings settings;
    settings.loadConfiguration(Buffer(g_testConfig));

    settings.applyInitialSetup(testInitialSetup(), templateFile);
    auto again = testInitialSetup();
    again.m_admin_password = "Later-Secret1";
    settings.applyInitialSetup(again, templateFile);

    // One account per name, however many times the page is used: an account list that grows a
    // duplicate 'admin' on every run is what a modification saved under a fresh id looks like.
    EXPECT_EQ(2U, settings.userManager().getUsers(".*", false).size());
    EXPECT_TRUE(settings.userManager().authenticate("admin", "Later-Secret1"));
}

TEST(XMQ_Settings, modifyUserWithoutIdChangesTheAccountItNames)
{
    Settings settings;
    settings.loadConfiguration(Buffer(g_testConfig));

    const auto accountCount = settings.userManager().getUsers(".*", false).size();

    // The id is what identifies an account; a caller that sends only a username expects the
    // account of that name to change, not a second one to appear beside it.
    CUser user;
    user.m_username = "user";
    user.m_password = "Changed-1!";
    settings.userManager().modifyUser(user);

    EXPECT_EQ(accountCount, settings.userManager().getUsers(".*", false).size());
    EXPECT_TRUE(settings.userManager().authenticate("user", "Changed-1!"));
    EXPECT_FALSE(settings.userManager().authenticate("user", "secret"));
}

TEST(XMQ_Settings, applyInitialSetupWithAccountsDatabaseDoesNotEnableCluster)
{
    const TemporaryCertificateDirectory certificates;
    const auto templateFile = writeConfigurationTemplate();
    Settings settings;
    settings.loadConfiguration(Buffer(g_testConfig));
    auto setup = testInitialSetup();
    // A local SQL store exercises the setup's database-URI path without depending on a service.
    setup.m_database_uri = DirectoryNames::sqliteUri(certificates.path() / "accounts.db");
    settings.applyInitialSetup(setup, templateFile);
    EXPECT_FALSE(settings.m_cluster.m_enabled.asBool());
    EXPECT_EQ("Cluster-Secret1", settings.clusterPassword());
    EXPECT_TRUE(settings.userManager().authenticate("cluster", "Cluster-Secret1"));
}

TEST(XMQ_Settings, setupClusterCredentialSurvivesReloadWithoutConfigurationPassword)
{
    TemporaryCertificateDirectory certificates;
    const auto directory = emptyTestDirectory("xmq_cluster_credential");
    const auto configuration = directory / "xmq_server.conf";
    const auto templateFile = directory / "template.conf";
    xdoc::Document templateDocument;
    templateDocument.load(g_testConfig);
    templateDocument.root()->remove("bridges");
    Buffer templateContents;
    templateDocument.exportTo(xdoc::DataFormat::JSON, templateContents, true);
    templateContents.saveToFile(templateFile);
    Settings::createConfiguration(configuration, templateFile);
    Settings settings;
    settings.loadConfiguration(configuration);
    auto setup = testInitialSetup();
    setup.m_database_uri = DirectoryNames::sqliteUri(directory / "accounts.db");
    settings.applyInitialSetup(setup, templateFile);
    EXPECT_EQ("Cluster-Secret1", settings.clusterPassword());
    // The cluster credential lives in the node's settings row, not in the bootstrap file.
    xdoc::Document saved;
    Buffer contents;
    contents.loadFromFile(configuration);
    saved.load(String(contents));
    // A stale legacy file must not override the credential already in the database.
    auto clusterNode = saved.root()->findFirst("cluster");
    if (!clusterNode) clusterNode = saved.root()->pushNode("cluster", xdoc::Node::Type::Object);
    clusterNode->set("password", "Stale-Secret1");
    saved.exportTo(xdoc::DataFormat::JSON, contents, true);
    contents.saveToFile(configuration);
    Settings reloaded;
    reloaded.loadConfiguration(configuration);
    EXPECT_EQ("Cluster-Secret1", reloaded.clusterPassword());
    EXPECT_TRUE(reloaded.userManager().authenticate("cluster", "Cluster-Secret1"));
}

TEST(XMQ_Settings, nodeSettingsPreserveOtherConfigurationAccountsAndSupportRollback)
{
    const auto directory = emptyTestDirectory("xmq_node_settings");
    const auto path = directory / "node.conf";
    Settings::createConfiguration(path, directory / "missing-template");
    Settings settings;
    settings.loadConfiguration(path);
    settings.m_persistence.m_clean_start = false;
    CServerLimits limits = settings.m_server_limits;
    CQueueLimits queues = settings.m_queue_limits;
    queues.m_max_size = 43210;
    settings.limitsControl("set", limits, queues);
    UserStore users(settings.accountsPool());
    auto admin = *users.findUser("admin");
    admin.m_password = PasswordHash::hash("Admin-Secret1", 1000);
    users.updateUser(admin);
    users.addUser({.m_username = "retained-client", .m_password = PasswordHash::hash("Client-Secret1", 1000)});
    const auto client = *users.findUser("retained-client");
    auto values = settings.nodeSettings(false);
    const auto originalName = values.m_node_name.asString();
    values.m_node_name = "renamed-node";
    values.m_node_host = "renamed-host";
    values.m_mqtt_port = 1885;
    values.m_mqtt_ssl_port = 8885;
    values.m_web_service_port = 18885;
    auto rollback = settings.saveNodeSettings(values);
    settings.loadConfiguration(path);
    EXPECT_EQ("renamed-node", settings.nodeSettings().m_node_name.asString());
    EXPECT_EQ("renamed-host", settings.nodeSettings().m_node_host.asString());
    EXPECT_EQ(1885, settings.nodeSettings().m_mqtt_port.asInteger());
    EXPECT_EQ(43210, settings.m_queue_limits.m_max_size.asInteger());
    EXPECT_FALSE(settings.m_persistence.m_clean_start.asBool());
    EXPECT_EQ(admin.m_password, users.findUser("admin")->m_password);
    EXPECT_EQ(client.m_password, users.findUser("retained-client")->m_password);
    rollback();
    settings.loadConfiguration(path);
    EXPECT_EQ(originalName, settings.nodeSettings().m_node_name.asString());
    EXPECT_EQ(43210, settings.m_queue_limits.m_max_size.asInteger());
    EXPECT_EQ(client.m_password, users.findUser("retained-client")->m_password);
}

TEST(XMQ_Settings, initialSetupPersistsRedisCredentialsWithCorrectUriEncoding)
{
    TemporaryCertificateDirectory certificates;
    Settings settings;
    settings.loadConfiguration(Buffer(g_testConfig));
    auto setup = testInitialSetup();
    setup.m_redis_username = "cache@role";
    setup.m_redis_password = "P:a/ss%40+ word!";
    settings.applyInitialSetup(setup, writeConfigurationTemplate());
    EXPECT_EQ("redis://cache%40role:P%3Aa%2Fss%2540%2B%20word%21@redis-host:6380/0", settings.m_persistence.m_redis_uri.asString());
    const auto connection = redisConnectionUrl(settings.m_persistence.m_redis_uri.asString());
    EXPECT_EQ("cache@role", connection.username());
    EXPECT_EQ("P:a/ss%40+ word!", connection.password());
    setup.m_redis_username = "";
    setup.m_redis_password = "Secret7!";
    settings.applyInitialSetup(setup, writeConfigurationTemplate());
    EXPECT_EQ("default", redisConnectionUrl(settings.m_persistence.m_redis_uri.asString()).username());
    EXPECT_EQ("Secret7!", redisConnectionUrl(string("redis://:Secret7%21@localhost:6379")).password());
    EXPECT_THROW(redisConnectionUrl(string("redis://user@localhost:6379")), Exception);
}

TEST(XMQ_Settings, applyInitialSetupWithoutRedis)
{
    const auto templateFile = writeConfigurationTemplate();

    Settings settings;
    settings.loadConfiguration(Buffer(g_testConfig));

    auto setup = testInitialSetup();
    setup.m_redis_host = "";
    settings.applyInitialSetup(setup, templateFile);

    EXPECT_FALSE(settings.m_persistence.m_enabled.asBool());
}

TEST(XMQ_Settings, applyInitialSetupWithPostgresqlPersistence)
{
    const TemporaryCertificateDirectory certificates;
    const auto                          templateFile = writeConfigurationTemplate();

    Settings settings;
    settings.loadConfiguration(Buffer(g_testConfig));
    auto setup = testInitialSetup();
    setup.m_persistence_database_type = "postgresql";
    setup.m_persistence_database = "xmq_state";
    setup.m_redis_host = "theater";
    setup.m_redis_port = 5433;
    setup.m_redis_username = "xmq";
    setup.m_redis_password = "s:e";

    settings.applyInitialSetup(setup, templateFile);
    EXPECT_TRUE(settings.m_persistence.m_enabled.asBool());
    EXPECT_STREQ("postgresql://xmq:s%3Ae@theater:5433/xmq_state",
                 settings.m_persistence.m_uri.asString().c_str());

    setup.m_persistence_database = "bad-name";
    EXPECT_ANY_THROW(settings.applyInitialSetup(setup, templateFile));
}

TEST(XMQ_Settings, applyInitialSetupRejectsUnusableSettings)
{
    const auto templateFile = writeConfigurationTemplate();

    Settings settings;
    settings.loadConfiguration(Buffer(g_testConfig));

    auto withoutPassword = testInitialSetup();
    withoutPassword.m_admin_password = "";
    EXPECT_ANY_THROW(settings.applyInitialSetup(withoutPassword, templateFile));

    auto withoutClusterPassword = testInitialSetup();
    withoutClusterPassword.m_cluster_password = "";
    EXPECT_ANY_THROW(settings.applyInitialSetup(withoutClusterPassword, templateFile));

    auto sharedPorts = testInitialSetup();
    sharedPorts.m_web_service_port = sharedPorts.m_mqtt_port.asInteger();
    EXPECT_ANY_THROW(settings.applyInitialSetup(sharedPorts, templateFile));

    auto privilegedPort = testInitialSetup();
    privilegedPort.m_mqtt_port = 80;
    EXPECT_ANY_THROW(settings.applyInitialSetup(privilegedPort, templateFile));

    auto missingTemplate = testInitialSetup();
    EXPECT_ANY_THROW(settings.applyInitialSetup(
        missingTemplate, DirectoryNames::tempDirectory() / "xmq_no_such.conf.template"));

    // Rejected before anything was written: the configuration is the one it started with.
    EXPECT_STREQ("xmq-1880", settings.m_cluster.m_this_node.m_node_name.asString().c_str());
    EXPECT_EQ(1880, listenerPort(settings, "MQTT"));
}


TEST(XMQ_Settings, createConfigurationFromTemplateBesideIt)
{
    const auto directory = emptyTestDirectory("xmq_create_from_template");
    const auto configurationFile = directory / "xmq_server.conf";

    const Buffer templateText(g_testConfig);
    auto         templateFile = configurationFile;
    templateFile += ".template";
    templateText.saveToFile(templateFile);

    EXPECT_FALSE(Settings::createConfiguration(configurationFile).empty());
    EXPECT_TRUE(filesystem::exists(configurationFile));

    // The template beside the file wins over the installed one, so the configuration is the one
    // this installation says a server should start from.
    Settings settings;
    settings.loadConfiguration(configurationFile);
    EXPECT_EQ(18880, settings.m_web_service.m_listener_port.asInteger());

    // Called again, it leaves the configuration in use alone.
    EXPECT_TRUE(Settings::createConfiguration(configurationFile).empty());
}

TEST(XMQ_Settings, createConfigurationFromBuiltInDefaults)
{
    const auto directory = emptyTestDirectory("xmq_create_from_defaults");
    const auto configurationFile = directory / "xmq_server.conf";
    const auto missingTemplate = directory / "no_such.conf.template";

    EXPECT_STREQ("built-in defaults",
                 Settings::createConfiguration(configurationFile, missingTemplate).c_str());

    // The point of the built-in configuration: a server built from it comes up and serves the
    // interface, so the rest can be corrected there.
    Settings settings;
    settings.loadConfiguration(configurationFile);
    EXPECT_EQ(18883, settings.m_web_service.m_listener_port.asInteger());
    EXPECT_EQ(1883, listenerPort(settings, "MQTT"));
    EXPECT_EQ(8883, listenerPort(settings, "MQTT+SSL"));
    EXPECT_FALSE(settings.m_persistence.m_enabled.asBool());
}

TEST(XMQ_Settings, createsUsersFileWithAdministrator)
{
    const auto directory = emptyTestDirectory("xmq_create_users");
    const auto configurationFile = directory / "xmq_server.conf";
    const auto missingTemplate = directory / "no_such.conf.template";
    Settings::createConfiguration(configurationFile, missingTemplate);

    // Neither the configuration nor a users file carries an account, which is what a fresh
    // installation looks like.
    Settings settings;
    settings.loadConfiguration(configurationFile);

    // A fresh installation: the starting accounts go straight into the database, and no accounts
    // file is written at all - not even one to be renamed a moment later.
    EXPECT_TRUE(filesystem::exists(directory / "xmq_users.db"));
    EXPECT_FALSE(filesystem::exists(directory / "xmq_users.conf"))
        << "an accounts file was created beside the database";
    EXPECT_FALSE(filesystem::exists(directory / "xmq_users.hide"))
        << "an accounts file was created and then renamed, which is churn nobody asked for";

    EXPECT_TRUE(settings.userManager().isAdministrator("admin"));

    // The account exists and has no password, and no password gets in with it - not even the
    // empty one, which is what a client that sent no password at all arrives with. The interface
    // admits it by asking administratorPasswordSet(), and binds itself to the loopback address
    // on the same answer.
    EXPECT_FALSE(settings.administratorPasswordSet());
    EXPECT_FALSE(settings.userManager().authenticate("admin", ""));
    EXPECT_FALSE(settings.userManager().authenticate("admin", "admin"));

    // The node's own cluster entry is built at startup whether or not there is a cluster, and it
    // is built with this account - so a server without one does not start.
    EXPECT_TRUE(settings.userManager().hasUser("cluster"));
    EXPECT_FALSE(settings.userManager().isAdministrator("cluster"));

    // Written out, not just held in memory: the next start has to find it there, and has to read
    // back the same "no password yet" rather than an account it cannot tell from a broken one.
    Settings restarted;
    restarted.loadConfiguration(configurationFile);
    EXPECT_TRUE(restarted.userManager().hasUser("admin"));
    EXPECT_FALSE(restarted.administratorPasswordSet());
}

TEST(XMQ_Settings, initialSetupOffersNoRedisWhenPersistenceIsOff)
{
    const auto directory = emptyTestDirectory("xmq_setup_redis");
    const auto configurationFile = directory / "xmq_server.conf";
    const auto missingTemplate = directory / "no_such.conf.template";
    Settings::createConfiguration(configurationFile, missingTemplate);

    Settings settings;
    settings.loadConfiguration(configurationFile);

    // The starting configuration has persistence off while still carrying an address for it. The
    // page must not offer that address: on this page an address means "switch persistence on",
    // and accepting the defaults would configure a broker against a Redis nobody installed.
    const auto offered = settings.initialSetup(configurationFile);
    EXPECT_STREQ("", offered.m_redis_host.asString().c_str());
    EXPECT_EQ(6379, offered.m_redis_port.asInteger()) << "the port is still offered, so that "
                                                        "typing a host is all it takes";

    // With persistence on, the address is what the template says. Edited in the file rather than
    // through Settings, because initialSetup() reads the template from disk and never consults
    // the configuration in force.
    xdoc::Document templateDocument;
    templateDocument.load(g_testConfig);
    auto persistenceNode = templateDocument.root()->findFirst("persistence");
    ASSERT_TRUE(persistenceNode);
    persistenceNode->set("redis_uri", "redis://cache-host:6390");
    persistenceNode->set("enabled", true);
    Buffer edited;
    templateDocument.exportTo(xdoc::DataFormat::JSON, edited, true);
    const auto templateFile = directory / "edited.template";
    edited.saveToFile(templateFile);

    const auto offeredWithRedis = settings.initialSetup(templateFile);
    EXPECT_STREQ("cache-host", offeredWithRedis.m_redis_host.asString().c_str());
    EXPECT_EQ(6390, offeredWithRedis.m_redis_port.asInteger());
}

/**
 * @brief Database accounts keep their IDs and anonymous access setting after restart.
 */
TEST(XMQ_Settings, databaseAccountsKeepTheirIdsAndAnonymousSettingAfterRestart)
{
    const auto directory = emptyTestDirectory("xmq_users_after_restart");
    const auto configurationFile = directory / "xmq_server.conf";
    Settings::createConfiguration(configurationFile, directory / "no_such.conf.template");

    {
        Settings first;
        first.loadConfiguration(configurationFile);
        CUser temporary;
        temporary.m_username = "temporary";
        temporary.m_password = "Secret#1";
        first.userManager().addUser(temporary);
        first.userManager().removeUser(first.userManager().findUser("temporary"));
    }

    Settings restarted;
    restarted.loadConfiguration(configurationFile);
    const auto adminId = restarted.userManager().findUser("admin").m_id.asInt64();

    CUser added;
    added.m_username = "user";
    added.m_password = "Secret#1";
    restarted.userManager().addUser(added);

    EXPECT_EQ(adminId, restarted.userManager().findUser("admin").m_id.asInt64());
    EXPECT_TRUE(restarted.userManager().isAdministrator("admin"));
    EXPECT_TRUE(restarted.userManager().authenticate("user", "Secret#1"));
    EXPECT_NE(adminId, restarted.userManager().findUser("user").m_id.asInt64());
    const auto groups = restarted.userManager().groupsOf("user");
    EXPECT_NE(groups.end(), ranges::find(groups, "Default"));

    restarted.userManager().allowAnonymous(true);
    Settings reloaded;
    reloaded.loadConfiguration(configurationFile);
    EXPECT_TRUE(reloaded.userManager().isAllowAnonymous());
    EXPECT_EQ(adminId, reloaded.userManager().findUser("admin").m_id.asInt64());
    EXPECT_EQ(restarted.userManager().findUser("user").m_id.asInt64(),
              reloaded.userManager().findUser("user").m_id.asInt64());
}

TEST(XMQ_Settings, initialSetupGivesTheAdministratorAPassword)
{
    const auto directory = emptyTestDirectory("xmq_first_setup");
    const auto configurationFile = directory / "xmq_server.conf";
    const auto missingTemplate = directory / "no_such.conf.template";
    Settings::createConfiguration(configurationFile, missingTemplate);

    Settings settings;
    settings.loadConfiguration(configurationFile);
    ASSERT_FALSE(settings.administratorPasswordSet());

    // The template the setup builds from is the configuration just written, this installation
    // having no installed one to read.
    auto setup = settings.initialSetup(configurationFile);
    setup.m_admin_password = "First-Secret1";
    setup.m_cluster_password = "Cluster-Secret1";
    settings.applyInitialSetup(setup, configurationFile);

    // Which is the whole point of the state: it ends, and it ends here.
    EXPECT_TRUE(settings.administratorPasswordSet());
    EXPECT_TRUE(settings.userManager().authenticate("admin", "First-Secret1"));
    EXPECT_FALSE(settings.userManager().authenticate("admin", ""));

    Settings restarted;
    restarted.loadConfiguration(configurationFile);
    EXPECT_TRUE(restarted.administratorPasswordSet());
}

TEST(XMQ_Settings, resetConfigurationKeepsThePreviousOne)
{
    const auto directory = emptyTestDirectory("xmq_reset");
    const auto configurationFile = directory / "xmq_server.conf";
    const auto missingTemplate = directory / "no_such.conf.template";

    const Buffer unusable(R"({"this": "will not load"})");
    unusable.saveToFile(configurationFile);

    const auto description = Settings::resetConfiguration(configurationFile, missingTemplate);

    auto previousFile = configurationFile;
    previousFile += ".old";
    EXPECT_TRUE(filesystem::exists(previousFile)) << description.c_str();

    Settings settings;
    settings.loadConfiguration(configurationFile);
    EXPECT_EQ(18883, settings.m_web_service.m_listener_port.asInteger());

    // The accounts are in their own file and are not what a reset touches - except that an
    // administrator is created when there are none at all, and a created one has no password.
    EXPECT_TRUE(settings.userManager().hasUser("admin"));
    EXPECT_FALSE(settings.administratorPasswordSet());
}

// Where the accounts live. A fresh installation must need no database and no setting, and two
// brokers configured in different directories must not share accounts without being told to - the
// same rule the users file already follows.
TEST(XMQ_Settings, accountsDefaultToASqliteFileBesideTheConfiguration)
{
    const auto directory = emptyTestDirectory("xmq_user_database");
    const auto configurationFile = directory / "xmq_server.conf";
    Settings::createConfiguration(configurationFile, directory / "no_such.conf.template");

    Settings settings;
    settings.loadConfiguration(configurationFile);

    const auto expected = DirectoryNames::sqliteUri(directory / "xmq_users.db");
    EXPECT_EQ(expected, String(settings.userDatabaseUri()))
        << "the default belongs beside the configuration it serves";

    EXPECT_EQ(PasswordHash::defaultIterations, settings.passwordIterations())
        << "an unset cost is the built-in one, not zero";
}

TEST(XMQ_Settings, aConfiguredDatabaseIsUsedInsteadOfTheDefault)
{
    const auto directory = emptyTestDirectory("xmq_user_database_configured");
    const auto configurationFile = directory / "xmq_server.conf";
    Settings::createConfiguration(configurationFile, directory / "no_such.conf.template");

    Buffer configuration;
    configuration.loadFromFile(configurationFile);
    String edited(configuration.c_str());
    // An address on a closed port: refused at once, where a name waited out a resolver timeout.
    edited = edited.replace(R"("allow_anonymous")",
                            R"("database_uri": "postgresql://someone:secret@127.0.0.1:1/accounts?connect_timeout=1",
            "password_iterations": 25000,
            "allow_anonymous")");
    Buffer(edited).saveToFile(configurationFile);

    Settings settings;
    settings.loadConfiguration(configurationFile);

    EXPECT_STREQ("postgresql://someone:secret@127.0.0.1:1/accounts?connect_timeout=1",
                 settings.userDatabaseUri().c_str());
    EXPECT_EQ(25000, settings.passwordIterations());
}

// An installation from before verifiers: the users file holds each password inside a JWT, in the
// open. Loading it converts them, and the conversion has to be invisible to whoever owns the
// account - nobody is asked to choose a new password, because this reading can still see the old
// one and no later reading will.
TEST(XMQ_Settings, anOldUsersFileIsConvertedOnTheOneReadingThatStillSeesThePasswords)
{
    const auto directory = emptyTestDirectory("xmq_password_migration");
    const auto configurationFile = directory / "xmq_server.conf";
    Settings::createConfiguration(configurationFile, directory / "no_such.conf.template");

    // Written as an older broker wrote it, JWTs and all.
    const String legacyUsers =
        R"({"users":[{"id":1,"username":"admin","password":")" +
        UserManager::makeUserToken("admin", "old-admin-password", "", "", DateTime()) +
        R"(","is_enabled":true,"is_admin":true},)"
        R"({"id":2,"username":"cluster","password":")" +
        UserManager::makeUserToken("cluster", "shared-cluster-secret", "", "", DateTime()) +
        R"(","is_enabled":true,"is_admin":false}]})";
    Buffer(legacyUsers).saveToFile(directory / "xmq_users.conf");

    Settings settings;
    settings.loadConfiguration(configurationFile);

    // The password still works, which is the whole point of converting rather than resetting.
    EXPECT_TRUE(settings.userManager().authenticate("admin", "old-admin-password"));
    EXPECT_FALSE(settings.userManager().authenticate("admin", "not-it"));

    // And it is no longer stored: what is there now is a verifier.
    const auto admin = settings.userManager().findUser("admin");
    EXPECT_TRUE(PasswordHash::isHashed(admin.m_password.asString()))
        << "the account was left in the old form";

    // The cluster secret is the one that cannot become a verifier and nothing else, because this
    // node presents it to its peers. It moves to the accounts database on this same reading.
    EXPECT_STREQ("shared-cluster-secret", settings.clusterPassword().c_str());
    EXPECT_TRUE(PasswordHash::verify("shared-cluster-secret",
                                     settings.userManager().findUser("cluster").m_password.asString()))
        << "peers could no longer be checked against the cluster account";
}

// Nothing readable in the file afterwards. The conversion is worth little if the old form is still
// sitting there for the next person who opens it.
TEST(XMQ_Settings, theConvertedUsersFileNoLongerHoldsAnyPassword)
{
    const auto directory = emptyTestDirectory("xmq_password_migration_file");
    const auto configurationFile = directory / "xmq_server.conf";
    Settings::createConfiguration(configurationFile, directory / "no_such.conf.template");

    const String legacyUsers =
        R"({"users":[{"id":1,"username":"admin","password":")" +
        UserManager::makeUserToken("admin", "a-distinctive-password", "", "", DateTime()) +
        R"(","is_enabled":true,"is_admin":true}]})";
    Buffer(legacyUsers).saveToFile(directory / "xmq_users.conf");

    {
        // Loading is what converts, and writing the file back is part of it: leaving the old form
        // there would keep the password readable and convert again at every start.
        Settings settings;
        settings.loadConfiguration(configurationFile);
    }

    // The file is put aside once its accounts are in the database, so that is where to look - and
    // what it must not hold is the password, whichever name it now goes by.
    const auto asideName = directory / "xmq_users.hide";
    ASSERT_TRUE(filesystem::exists(asideName)) << "the accounts file was not kept";

    Buffer written;
    written.loadFromFile(asideName);
    const String contents(written.c_str());

    EXPECT_EQ(String::npos, contents.find("a-distinctive-password"))
        << "the password is still in the file after conversion";
    EXPECT_NE(String::npos, contents.find("pbkdf2-sha256$"))
        << "the file does not hold a verifier either";
}

// The interface asks for these settings and shows them, so what leaves the broker must not carry
// the password - and what comes back must not overwrite it with the mask it was shown.
TEST(XMQ_Settings, aPasswordInAConnectionUriDoesNotLeaveTheBroker)
{
    const auto directory = emptyTestDirectory("xmq_uri_masking");
    const auto configurationFile = directory / "xmq_server.conf";
    Settings::createConfiguration(configurationFile, directory / "no_such.conf.template");

    Settings settings;
    settings.loadConfiguration(configurationFile);

    CPersistence persistence;
    persistence.m_redis_uri = "redis://someone:hunter2@cache-host:6379";
    persistence.m_enabled = true;

    const auto afterSet = settings.persistenceControl("set", persistence);
    EXPECT_STREQ("redis://someone:*****@cache-host:6379", afterSet.m_redis_uri.getString())
        << "the password was handed to whoever asked";

    // Sent back as shown, meaning "unchanged". The stored password has to survive that, or every
    // save of an unrelated field would quietly break the connection.
    const auto afterUnchangedSave = settings.persistenceControl("set", afterSet);
    EXPECT_STREQ("redis://someone:*****@cache-host:6379", afterUnchangedSave.m_redis_uri.getString());

    Settings reloaded;
    reloaded.loadConfiguration(configurationFile);
    EXPECT_NE(String::npos, reloaded.m_persistence.m_redis_uri.asString().find("hunter2"))
        << "the password was lost by a save that changed nothing else";
    EXPECT_EQ(String::npos, reloaded.m_persistence.m_redis_uri.asString().find("*****"))
        << "the mask became the stored password";
}

// These files hold secrets the broker must be able to present - a database password, the cluster
// secret, a bridge's credentials - and were written readable by every account on the machine.
TEST(XMQ_Settings, theFilesItWritesAreNotReadableByEveryone)
{
#ifdef _WIN32
    // Windows has no owner/group/other bits, and std::filesystem::permissions there mostly does
    // nothing while status() reports everything as permitted. Asserting on those bits would be
    // asserting on the standard library's stand-in rather than on what the broker did. Access to
    // these files on Windows is the installer's business, through the ACL it sets.
    GTEST_SKIP() << "file permission bits are a POSIX notion";
#else
    const auto directory = emptyTestDirectory("xmq_file_permissions");
    const auto configurationFile = directory / "xmq_server.conf";
    Settings::createConfiguration(configurationFile, directory / "no_such.conf.template");

    Settings settings;
    settings.loadConfiguration(configurationFile);
    // Anything that makes the broker write both files. Adding an account does.
    CUser user;
    user.m_username = "someone";
    user.m_password = "A-Password1";
    settings.userManager().addUser(user);

    // The account store as well as the configuration. It used to be left out of this loop, and was
    // world-readable on every installation where the broker created it rather than the package -
    // which is now all of them, because the package no longer ships a live one. It holds a password
    // hash per account.
    for (const auto& path: {configurationFile, directory / "xmq_users.db"})
    {
        ASSERT_TRUE(filesystem::exists(path)) << path.string();
        const auto mode = filesystem::status(path).permissions();
        EXPECT_EQ(filesystem::perms::none, mode & filesystem::perms::others_all)
            << path.string() << " is readable by every account on the machine";
        EXPECT_EQ(filesystem::perms::none, mode & filesystem::perms::group_write)
            << path.string() << " is writable by its group";
    }
#endif
}

TEST(XMQ_Settings, publishEventsAreOffUntilAskedFor)
{
    Settings settings;
    settings.loadConfiguration(Buffer(g_testConfig));

    // The rule in one place: publish and ack happen per message, everything else once per session
    // or per subscription. A configuration that says nothing gets that, not one value for all.
    EXPECT_TRUE(settings.eventEnabled(LogSubject::Connect));
    EXPECT_TRUE(settings.eventEnabled(LogSubject::Disconnect));
    EXPECT_TRUE(settings.eventEnabled(LogSubject::Subscribe));
    EXPECT_TRUE(settings.eventEnabled(LogSubject::Unsubscribe));
    EXPECT_FALSE(settings.eventEnabled(LogSubject::Publish));
    EXPECT_FALSE(settings.eventEnabled(LogSubject::Ack));
}

TEST(XMQ_Settings, theEventsBlockOverridesTheDefaults)
{
    // The block added to the same configuration the other tests use, so what is under test is the
    // block and not a configuration written by hand for it.
    const String withEvents = String(g_testConfig).replace(
        R"("logging")", R"("events": {"publish": true, "connect": false}, "logging")");
    ASSERT_NE(g_testConfig, withEvents) << "the test configuration no longer has a logging block";

    Settings settings;
    settings.loadConfiguration(Buffer(withEvents));

    EXPECT_TRUE(settings.eventEnabled(LogSubject::Publish)) << "asked for, and the cost accepted";
    EXPECT_FALSE(settings.eventEnabled(LogSubject::Connect));

    // Not mentioned in the block is not the same as switched off.
    EXPECT_TRUE(settings.eventEnabled(LogSubject::Disconnect));
}

TEST(XMQ_Settings, duplicatePoliciesDefaultOnAndSurviveTheInterface)
{
    // A configuration written before the options existed says nothing about them. It has to come up
    // with both policies on - the behaviour every release before 1.2.2 had - not with them enforced
    // because an absent boolean reads as false.
    Settings settings;
    settings.loadConfiguration(Buffer(g_testConfig));
    EXPECT_TRUE(settings.m_server_limits.m_allow_duplicate_messages.asBool());
    EXPECT_TRUE(settings.m_server_limits.m_allow_duplicate_clientids.asBool());

    // Switched off by the interface, they stay off. The screen that sets limits sends the section
    // it read back, so this is the shape of a real change.
    CServerLimits limits = settings.m_server_limits;
    limits.m_allow_duplicate_messages = false;
    limits.m_allow_duplicate_clientids = false;
    CQueueLimits queues = settings.m_queue_limits;
    settings.limitsControl("set", limits, queues);
    EXPECT_FALSE(settings.m_server_limits.m_allow_duplicate_messages.asBool());
    EXPECT_FALSE(settings.m_server_limits.m_allow_duplicate_clientids.asBool());

    // And a caller that sends limits without these two fields is not taken to mean "off": a field
    // left out is a field unchanged.
    CServerLimits partial;
    partial.m_max_topic_alias = settings.m_server_limits.m_max_topic_alias;
    partial.m_send_threads = settings.m_server_limits.m_send_threads;
    partial.m_receive_threads = settings.m_server_limits.m_receive_threads;
    partial.m_delivery_threads = settings.m_server_limits.m_delivery_threads;
    partial.m_max_packet_size = settings.m_server_limits.m_max_packet_size;
    settings.limitsControl("set", partial, queues);
    EXPECT_FALSE(settings.m_server_limits.m_allow_duplicate_messages.asBool())
        << "an absent field must not turn the policy back on";
    EXPECT_FALSE(settings.m_server_limits.m_allow_duplicate_clientids.asBool());
}

TEST(XMQ_Settings, tlsVersionFloorNamesAVersionOrIsRefused)
{
    const auto directory = emptyTestDirectory("xmq_tls_floor");
    const auto configurationFile = directory / "xmq_server.conf";
    Settings::createConfiguration(configurationFile, directory / "no_such.conf.template");

    Settings settings;
    settings.loadConfiguration(configurationFile);

    // Empty is "the library's default", which is what every configuration written before this
    // setting existed has; it must be stored, not turned into a floor of its own.
    CSSLKeys keys = settings.sslKeysControl("get", CSSLKeys {});
    keys.m_tls_version = "";
    EXPECT_NO_THROW(settings.sslKeysControl("set", keys));
    EXPECT_EQ("", settings.sslKeysControl("get", CSSLKeys {}).m_tls_version.asString());

    keys.m_tls_version = "1.2";
    EXPECT_NO_THROW(settings.sslKeysControl("set", keys));
    EXPECT_EQ("1.2", settings.sslKeysControl("get", CSSLKeys {}).m_tls_version.asString());

    keys.m_tls_version = "1.3";
    EXPECT_NO_THROW(settings.sslKeysControl("set", keys));
    EXPECT_EQ("1.3", settings.sslKeysControl("get", CSSLKeys {}).m_tls_version.asString());

    // A value the broker does not know is refused rather than read as "no floor": that reading
    // would admit clients at the versions the operator meant to refuse.
    keys.m_tls_version = "1.1";
    EXPECT_THROW(settings.sslKeysControl("set", keys), Exception);
    keys.m_tls_version = "TLS1.2";
    EXPECT_THROW(settings.sslKeysControl("set", keys), Exception);

    // A refused set leaves the previous value in place.
    EXPECT_EQ("1.3", settings.sslKeysControl("get", CSSLKeys {}).m_tls_version.asString());
}

TEST(XMQ_Settings, sharedKeysAreReadAsDeltaAfterTheFirstLoad)
{
    // The cluster shape at the Settings level: the table is the source, the first read takes it
    // whole, and every later read takes only what changed - which is what keeps a reload cheap
    // when the table holds every device the fleet has.
    const auto directory = emptyTestDirectory("xmq_psk_delta");
    const auto configurationFile = directory / "xmq_server.conf";
    Settings::createConfiguration(configurationFile, directory / "no_such.conf.template");

    Settings settings;
    settings.loadConfiguration(configurationFile);

    ASSERT_TRUE(settings.accountsPool()) << "the default accounts database is a SQLite file beside the configuration";

    // The node serves the table, not a file.
    CSSLKeys sslKeys = settings.sslKeysControl("get", CSSLKeys {});
    sslKeys.m_psk_file = "";
    sslKeys.m_psk_source = "database";
    settings.sslKeysControl("set", sslKeys);

    ClusterStore store(settings.accountsPool());
    store.createSchema();

    ClusterStore::PskIdentity first;
    first.m_identity = "sensor-01";
    first.m_keyHex = "00112233";
    store.setPskIdentity(first);

    // The node starts: the whole table.
    auto immediate = settings.effectivePskKeys();
    ASSERT_EQ(1U, immediate.m_identities.size());
    // The key is bytes, and the first one is zero: a length has to be given, or the string stops
    // there and the assertion compares two empty strings.
    EXPECT_EQ(std::string("\x00\x11\x22\x33", 4), immediate.m_identities["sensor-01"]);

    // Nothing changed: a delta finds nothing and reports nothing to reload.
    EXPECT_FALSE(settings.applyPskChanges()) << "an unchanged table must not rebuild the TLS context";

    // One device added on another node, and one removed on it.
    ClusterStore::PskIdentity second;
    second.m_identity = "sensor-02";
    second.m_keyHex = "aabbccdd";
    store.setPskIdentity(second);
    store.removePskIdentity("sensor-01");

    ASSERT_TRUE(settings.applyPskChanges()) << "the delta did not see the change";
    auto after = settings.effectivePskKeys();
    EXPECT_FALSE(after.m_identities.contains("sensor-01")) << "the tombstone did not remove the device";
    ASSERT_TRUE(after.m_identities.contains("sensor-02"));
    EXPECT_EQ(std::string("\xaa\xbb\xcc\xdd", 4), after.m_identities["sensor-02"]);

    // And a second delta over an unchanged table is quiet again.
    EXPECT_FALSE(settings.applyPskChanges());
}

TEST(XMQ_Settings, aRemovedKeyIsATombstoneUntilRetentionPasses)
{
    const auto directory = emptyTestDirectory("xmq_psk_tombstone");
    const auto configurationFile = directory / "xmq_server.conf";
    Settings::createConfiguration(configurationFile, directory / "no_such.conf.template");

    Settings settings;
    settings.loadConfiguration(configurationFile);
    ASSERT_TRUE(settings.accountsPool());

    ClusterStore store(settings.accountsPool());
    store.createSchema();

    ClusterStore::PskIdentity key;
    key.m_identity = "sensor-03";
    key.m_keyHex = "0011";
    store.setPskIdentity(key);

    // A node that has not read the change yet sees the device in a delta, as gone: the row is
    // still there, carrying the deletion, because a node that has not read it must learn of it.
    store.removePskIdentity("sensor-03");

    const auto changes = store.pskChangesSince(0);
    ASSERT_FALSE(changes.empty());
    EXPECT_TRUE(changes.back().m_deleted) << "a removed key must stay in the table as a tombstone";
    EXPECT_TRUE(store.pskIdentities().empty()) << "a tombstone is not a live device";
}

TEST(XMQ_Settings, configurationDirectoryFollowsTheSelectedFile)
{
    struct RestoreDirectory
    {
        filesystem::path certificates = DirectoryNames::certsDirectory();
        ~RestoreDirectory()
        {
            DirectoryNames::setConfigurationFile({});
            DirectoryNames::setCertsDirectory(certificates);
        }
    } restore;
    DirectoryNames::setCertsDirectory({});

    const auto selected = filesystem::temp_directory_path() / "xmq2" / "xmq_server.conf";
    DirectoryNames::setConfigurationFile(selected);
    EXPECT_EQ(DirectoryNames::confDirectory(), selected.parent_path());
    EXPECT_EQ(Settings::nodeKeyFiles().first, selected.parent_path() / "certs" / "node.crt");
    EXPECT_EQ(Settings::peerCertificatesDirectory(), selected.parent_path() / "certs" / "peers");
    EXPECT_EQ(Settings::configurationTemplatePath().parent_path(), selected.parent_path());

    DirectoryNames::setConfigurationFile("xmq_server.conf");
    EXPECT_EQ(DirectoryNames::confDirectory(), filesystem::current_path());
}

namespace {
CNodeSettings cloneTestNode()
{
    CNodeSettings node;
    node.m_node_name = "cloned-node";
    node.m_node_host = "clone.example.test";
    node.m_mqtt_port = 2883;
    node.m_mqtt_ssl_port = 9883;
    node.m_web_service_port = 28883;
    return node;
}
}

TEST(XMQ_Settings, cloneCreatesIndependentIdentityKeysAndAccountSnapshot)
{
    const auto directory = emptyTestDirectory("xmq_clone_node");
    const auto source = directory / "source" / "xmq_server.conf";
    const auto destination = directory / "clone" / "xmq_server.conf";
    filesystem::create_directory(source.parent_path());
    xdoc::Document fixture;
    fixture.load(Buffer(g_testConfig));
    fixture.root()->remove("bridges");
    Buffer sourceConfig;
    fixture.exportTo(xdoc::DataFormat::JSON, sourceConfig, true);
    sourceConfig.saveToFile(source);
    Settings original;
    original.loadConfiguration(source);
    const auto sourceId = cluster::NodeIdentity::load(source.parent_path() / cluster::NodeIdentity::FileName);
    String description;
    SelfSignedCertificate::reissue(source.parent_path() / "certs/node.crt",
                                   source.parent_path() / "certs/node.key", "source.example.test", description);
    Buffer before;
    before.loadFromFile(source);
    const auto originalDatabase = original.userDatabaseUri();
    const auto originalPool = make_shared<DatabaseConnectionPool>(originalDatabase, 3);
    UserStore originalUsers(originalPool);
    // Keep a connection open so the source WAL is not checkpointed on last close.
    const AutoDatabaseConnection walConnection(*originalPool);
    Query wal(walConnection.connection(), "PRAGMA journal_mode=WAL");
    wal.open();
    wal.close();
    originalUsers.addUser({.m_username = "clone-account", .m_password = "snapshot-hash"});
    const auto password = originalUsers.findUser("clone-account")->m_password;
    EXPECT_TRUE(filesystem::exists(source.parent_path() / "xmq_users.db-wal"));
    const auto node = cloneTestNode();
    ASSERT_FALSE(Settings::cloneNode(source, destination, node).empty());
    EXPECT_NE(sourceId, cluster::NodeIdentity::load(destination.parent_path() / cluster::NodeIdentity::FileName));
    Buffer sourceKey, cloneKey, cloneConfig, after;
    sourceKey.loadFromFile(source.parent_path() / "certs/node.key");
    cloneKey.loadFromFile(destination.parent_path() / "certs/node.key");
    EXPECT_NE(String(sourceKey), String(cloneKey));
    EXPECT_TRUE(filesystem::exists(destination.parent_path() / "certs/node.crt"));
    after.loadFromFile(source);
    EXPECT_EQ(String(before), String(after));
    cloneConfig.loadFromFile(destination);
    xdoc::Document document;
    document.load(cloneConfig);
    const auto root = document.root();
    EXPECT_FALSE(root->findFirst("cluster")->getBoolean("enabled"));
    EXPECT_EQ(nullptr, root->findFirst("cluster")->findFirst("nodes"));
    const auto identity = root->findFirst("cluster")->findFirst("this_node");
    EXPECT_EQ("cloned-node", identity->getString("node_name"));
    EXPECT_EQ("clone.example.test:9883", identity->getString("host_port"));
    const auto clonePool = make_shared<DatabaseConnectionPool>(
        DirectoryNames::sqliteUri(destination.parent_path() / "xmq_users.db"), 1);
    UserStore clonedUsers(clonePool);
    ASSERT_TRUE(clonedUsers.findUser("clone-account").has_value());
    EXPECT_EQ(password, clonedUsers.findUser("clone-account")->m_password);
    EXPECT_ANY_THROW(Settings::cloneNode(source, destination, node));
    EXPECT_ANY_THROW(Settings::cloneNode(source, source, node));
    auto invalid = node;
    invalid.m_web_service_port = invalid.m_mqtt_port.asInteger();
    const auto rejected = directory / "rejected" / "xmq_server.conf";
    EXPECT_ANY_THROW(Settings::cloneNode(source, rejected, invalid));
    EXPECT_FALSE(filesystem::exists(rejected.parent_path()));
}

TEST(XMQ_Settings, clonePreservesSharedDatabaseWithoutConnectingToIt)
{
    const auto directory = emptyTestDirectory("xmq_clone_shared");
    const auto source = directory / "source" / "xmq_server.conf";
    const auto destination = directory / "clone" / "xmq_server.conf";
    filesystem::create_directory(source.parent_path());
    xdoc::Document document;
    document.load(Buffer(g_testConfig));
    const String uri = "postgresql://unreachable.invalid/accounts";
    document.root()->findFirst("authentication")->set("database_uri", uri);
    document.root()->findFirst("cluster")->set("enabled", true);
    Buffer config;
    document.exportTo(xdoc::DataFormat::JSON, config, true);
    config.saveToFile(source);
    ASSERT_FALSE(Settings::cloneNode(source, destination, cloneTestNode()).empty());
    config.loadFromFile(destination);
    document.load(config);
    EXPECT_EQ(uri, document.root()->findFirst("authentication")->getString("database_uri"));
    EXPECT_FALSE(document.root()->findFirst("cluster")->getBoolean("enabled"));
    EXPECT_FALSE(filesystem::exists(destination.parent_path() / "xmq_users.db"));
    EXPECT_FALSE(filesystem::exists(source.parent_path() / cluster::NodeIdentity::FileName));
    Buffer("invalid extension JSON").saveToFile(source.parent_path() / "xmq_extensions.conf");
    const auto failed = directory / "failed" / "xmq_server.conf";
    EXPECT_ANY_THROW(Settings::cloneNode(source, failed, cloneTestNode()));
    EXPECT_FALSE(filesystem::exists(failed.parent_path()));
}

TEST(XMQ_Settings, configurationNamesUseTheInstalledParentEvenAfterSelectingAnotherNode)
{
    const auto installed = DirectoryNames::confDirectory();
    struct Restore { ~Restore() { DirectoryNames::setConfigurationFile({}); } } restore;
    const auto expected = installed.parent_path() / "xmq2" / "xmq_server.conf";
    EXPECT_EQ(expected, DirectoryNames::resolveConfigurationFile("xmq2"));
    DirectoryNames::setConfigurationFile("xmq1");
    EXPECT_EQ(installed.parent_path() / "xmq1", DirectoryNames::confDirectory());
    EXPECT_EQ(expected, DirectoryNames::resolveConfigurationFile("xmq2"));
    EXPECT_EQ(filesystem::current_path() / "xmq_server.conf",
              DirectoryNames::resolveConfigurationFile("xmq_server.conf"));
    EXPECT_EQ(filesystem::current_path() / "relative" / "node.conf",
              DirectoryNames::resolveConfigurationFile("relative/node.conf"));
}

TEST(XMQ_Settings, bulkCloneMovesTheOriginalAndOffsetsPortsWithoutChangingItsIdentity)
{
    const auto directory = emptyTestDirectory("xmq_bulk_clone");
    const auto source = directory / "xmq" / "xmq_server.conf";
    filesystem::create_directory(source.parent_path());
    xdoc::Document document;
    document.load(Buffer(g_testConfig));
    document.root()->remove("bridges");
    document.root()->findFirst("authentication")->set("database_uri", String("postgresql://unreachable.invalid/accounts"));
    document.root()->findFirst("logging")->set("log_to", (source.parent_path() / "server.log").string());
    const auto keys = document.root()->findFirst("connections")->findFirst("ssl_keys");
    keys->set("certfile", (source.parent_path() / "certs/node.crt").string());
    keys->set("keyfile", (source.parent_path() / "certs/node.key").string());
    Buffer content;
    document.exportTo(xdoc::DataFormat::JSON, content, true);
    content.saveToFile(source);
    const auto uuid = cluster::NodeIdentity::load(source.parent_path() / cluster::NodeIdentity::FileName);
    String description;
    SelfSignedCertificate::reissue(source.parent_path() / "certs/node.crt", source.parent_path() / "certs/node.key", "localhost", description);
    Buffer originalKey;
    originalKey.loadFromFile(source.parent_path() / "certs/node.key");
    ASSERT_FALSE(Settings::cloneNodes(source, 3).empty());
    EXPECT_FALSE(filesystem::exists(source.parent_path()));
    EXPECT_EQ(uuid, cluster::NodeIdentity::load(directory / "xmq1" / cluster::NodeIdentity::FileName));
    Buffer movedKey;
    movedKey.loadFromFile(directory / "xmq1/certs/node.key");
    EXPECT_EQ(String(originalKey), String(movedKey));
    set<string> identities;
    for (int index = 1; index <= 3; ++index)
    {
        const auto nodeDirectory = directory / ("xmq" + to_string(index));
        identities.insert(cluster::NodeIdentity::load(nodeDirectory / cluster::NodeIdentity::FileName));
        content.loadFromFile(nodeDirectory / "xmq_server.conf");
        document.load(content);
        CServerConfiguration node;
        node.load(document.root());
        for (const auto& listener: node.m_connections.m_listener)
        {
            if (listener.m_protocol.asString() == "MQTT")
            {
                EXPECT_EQ(1880 + index - 1, listener.m_port.asInteger());
            }
            else if (listener.m_protocol.asString() == "MQTT+SSL")
            {
                EXPECT_EQ(8880 + index - 1, listener.m_port.asInteger());
            }
        }
        EXPECT_EQ(18880 + index - 1, node.m_web_service.m_listener_port.asInteger());
        // Compared as paths, not strings: the clone writes the certfile with the native
        // separator, and on Windows the expected side and the written side disagree on
        // slash direction while naming the same file.
        EXPECT_EQ(nodeDirectory / "certs/node.crt",
                  filesystem::path(node.m_connections.m_ssl_keys.m_certfile.asString().c_str()));
    }
    EXPECT_EQ(3U, identities.size());
    vector<String> previous;
    for (int index = 1; index <= 3; ++index)
    {
        content.loadFromFile(directory / ("xmq" + to_string(index)) / "xmq_server.conf");
        previous.emplace_back(content);
    }
    // The original xmq directory is already gone; the batch resumes from xmq1.
    ASSERT_FALSE(Settings::cloneNodes(source, 4).empty());
    EXPECT_TRUE(filesystem::exists(directory / "xmq4/xmq_server.conf"));
    for (int index = 1; index <= 3; ++index)
    {
        content.loadFromFile(directory / ("xmq" + to_string(index)) / "xmq_server.conf");
        EXPECT_EQ(previous[index - 1], String(content));
    }
    EXPECT_FALSE(Settings::cloneNodes(source, 4).empty());
}

TEST(XMQ_Settings, bulkCloneRejectsExistingTargetsAndPortCollisionsBeforeMoving)
{
    const auto directory = emptyTestDirectory("xmq_bulk_preflight");
    const auto source = directory / "xmq" / "xmq_server.conf";
    filesystem::create_directory(source.parent_path());
    xdoc::Document document;
    document.load(Buffer(g_testConfig));
    document.root()->remove("bridges");
    Buffer content;
    document.exportTo(xdoc::DataFormat::JSON, content, true);
    content.saveToFile(source);
    filesystem::create_directory(directory / "xmq2");
    EXPECT_ANY_THROW(Settings::cloneNodes(source, 2));
    EXPECT_TRUE(filesystem::exists(source));
    filesystem::remove(directory / "xmq2");
    document.root()->findFirst("web_service")->set("listener_port", 1881);
    document.exportTo(xdoc::DataFormat::JSON, content, true);
    content.saveToFile(source);
    EXPECT_ANY_THROW(Settings::cloneNodes(source, 2));
    EXPECT_TRUE(filesystem::exists(source));
    EXPECT_FALSE(filesystem::exists(directory / "xmq1"));
    EXPECT_ANY_THROW(Settings::cloneNodes(source, 0));
    document.root()->findFirst("web_service")->set("listener_port", 18880);
    document.root()->findFirst("authentication")->set("database_uri",
        DirectoryNames::sqliteUri(directory / "missing" / "accounts.db"));
    document.exportTo(xdoc::DataFormat::JSON, content, true);
    content.saveToFile(source);
    // SQLite snapshot failure happens after relocation: the source must be restored.
    EXPECT_ANY_THROW(Settings::cloneNodes(source, 2));
    Buffer restored;
    restored.loadFromFile(source);
    EXPECT_EQ(String(content), String(restored));
    EXPECT_FALSE(filesystem::exists(directory / "xmq1"));
    EXPECT_FALSE(filesystem::exists(directory / "xmq2"));
}

TEST(XMQ_Settings, peerAuthoritySelectsTheNamedCertificateInsteadOfOtherCertificatesOnTheSameHost)
{
    const auto directory = emptyTestDirectory("xmq_peer_authority");
    const auto original = DirectoryNames::certsDirectory();
    struct Restore { filesystem::path path; ~Restore() { DirectoryNames::setCertsDirectory(path); } } restore {original};
    DirectoryNames::setCertsDirectory(directory);
    const auto peers = Settings::peerCertificatesDirectory();
    filesystem::create_directory(peers);
    String description;
    for (const auto* name: {"node1", "node2"})
        SelfSignedCertificate::reissue(peers / (string(name) + ".crt"), directory / (string(name) + ".key"),
                                       "same-host.example.test", description);
    const auto verifies = [](const filesystem::path& certificate, const filesystem::path& authority)
    {
        unique_ptr<BIO, decltype(&BIO_free)> input(BIO_new_file(certificate.string().c_str(), "r"), BIO_free);
        if (!input) return false;
        unique_ptr<X509, decltype(&X509_free)> leaf(PEM_read_bio_X509(input.get(), nullptr, nullptr, nullptr), X509_free);
        unique_ptr<X509_STORE, decltype(&X509_STORE_free)> store(X509_STORE_new(), X509_STORE_free);
        unique_ptr<X509_STORE_CTX, decltype(&X509_STORE_CTX_free)> context(X509_STORE_CTX_new(), X509_STORE_CTX_free);
        return leaf && store && context &&
               X509_STORE_load_locations(store.get(), authority.string().c_str(), nullptr) == 1 &&
               X509_STORE_CTX_init(context.get(), store.get(), leaf.get(), nullptr) == 1 &&
               X509_verify_cert(context.get()) == 1;
    };
    EXPECT_TRUE(verifies(peers / "node2.crt", Settings::peerCertificateAuthority("node2")));
    EXPECT_FALSE(verifies(peers / "node2.crt", Settings::peerCertificateAuthority("node1")));
    EXPECT_EQ(peers / "node2.crt", Settings::peerCertificateAuthority("node2"));
    EXPECT_EQ(peers / "node1.crt", Settings::peerCertificateAuthority("node1"));
    EXPECT_NE(peers / "node1.crt", Settings::peerCertificateAuthority("../node1"));
}

namespace {

/// The test configuration with its first listener turned into a Unix-domain socket listener.
/// The address - bind_ip and port - is replaced by the path: a listener names one or the other.
String unixListenerConfig(const String& path, const String& extra = {})
{
    // String::replace returns a new string; it does not mutate.
    return String(String(g_testConfig).replace("\"bind_ip\": \"0.0.0.0\",", ""))
        .replace("\"port\": 1880,", "\"path\": \"" + path + "\"," + extra);
}

} // namespace

TEST(XMQ_Settings, listenerPathIsAnAlternativeToPort)
{
#ifdef _WIN32
    // The validator refuses a Unix-domain socket path outright on Windows ("not available
    // on Windows"), before any of the checks below get to speak - these tests are about
    // those checks, which only exist where the feature does.
    GTEST_SKIP() << "Unix-domain socket listeners are not available on Windows";
#endif
    // A valid absolute path in an existing directory is accepted, and the listener has a path and
    // no port: the two are one address, not two settings.
    Settings settings;
    ASSERT_NO_THROW(settings.loadConfiguration(Buffer(unixListenerConfig("/tmp/xmq-settings-test.sock"))));
    ASSERT_EQ(settings.m_connections.m_listener.size(), 2);
    EXPECT_EQ(settings.m_connections.m_listener[0].m_path.asString(), "/tmp/xmq-settings-test.sock");
    EXPECT_TRUE(settings.m_connections.m_listener[0].m_port.isNull());
}

TEST(XMQ_Settings, listenerRefusesBothPortAndPath)
{
    Settings settings;
    EXPECT_THROW(settings.loadConfiguration(Buffer(unixListenerConfig("/tmp/xmq-settings-test.sock",
                                                                     " \"port\": 1881,"))),
                 invalid_argument) << "a listener with both a port and a path must be refused";
}

TEST(XMQ_Settings, listenerRefusesNeitherPortNorPath)
{
    // bind_ip removed by the helper, port replaced by nothing: the listener has no address at all.
    const auto config = String(String(g_testConfig).replace("\"bind_ip\": \"0.0.0.0\",", ""))
                          .replace("\"port\": 1880,", "");
    Settings settings;
    EXPECT_THROW(settings.loadConfiguration(Buffer(config)), invalid_argument)
        << "a listener with neither a port nor a path must be refused";
}

TEST(XMQ_Settings, listenerRefusesRelativeSocketPath)
{
#ifdef _WIN32
    // The validator refuses a Unix-domain socket path outright on Windows ("not available
    // on Windows"), before any of the checks below get to speak - these tests are about
    // those checks, which only exist where the feature does.
    GTEST_SKIP() << "Unix-domain socket listeners are not available on Windows";
#endif
    Settings settings;
    try
    {
        settings.loadConfiguration(Buffer(unixListenerConfig("run/xmq.sock")));
        FAIL() << "a relative socket path must be refused";
    }
    catch (const invalid_argument& e)
    {
        const string message(e.what());
        EXPECT_NE(message.find("absolute"), string::npos) << message;
        EXPECT_NE(message.find("run/xmq.sock"), string::npos) << message;
    }
}

TEST(XMQ_Settings, listenerRefusesSocketPathWhoseDirectoryIsMissing)
{
#ifdef _WIN32
    // The validator refuses a Unix-domain socket path outright on Windows ("not available
    // on Windows"), before any of the checks below get to speak - these tests are about
    // those checks, which only exist where the feature does.
    GTEST_SKIP() << "Unix-domain socket listeners are not available on Windows";
#endif
    Settings settings;
    try
    {
        settings.loadConfiguration(Buffer(unixListenerConfig("/nonexistent-xmq-directory-7f3a/mqtt.sock")));
        FAIL() << "a socket path in a missing directory must be refused";
    }
    catch (const invalid_argument& e)
    {
        const string message(e.what());
        EXPECT_NE(message.find("/nonexistent-xmq-directory-7f3a"), string::npos) << message;
    }
}

TEST(XMQ_Settings, listenerRefusesSettingsAUnixSocketCannotHonour)
{
    // Refused rather than ignored: an operator who set them expects them to apply, and a Unix
    // socket can neither present a certificate nor have an Internet address.
    const auto refused = [](String config)
    {
        Settings settings;
        EXPECT_THROW(settings.loadConfiguration(Buffer(std::move(config))), invalid_argument);
    };
    refused(unixListenerConfig("/tmp/xmq-settings-test.sock", " \"certfile\": \"/tmp/xmq-test.crt\","));
    refused(unixListenerConfig("/tmp/xmq-settings-test.sock", " \"proxy_protocol\": \"v1\","));
    refused(unixListenerConfig("/tmp/xmq-settings-test.sock", " \"whitelist\": \"10.0.0.0/8\","));
    refused(unixListenerConfig("/tmp/xmq-settings-test.sock", " \"bind_ip\": \"127.0.0.1\","));
    // An encrypted protocol asks for TLS over a socket that carries none - refused even with no
    // TLS files named, because the protocol itself is the mistake.
    refused(String(unixListenerConfig("/tmp/xmq-settings-test.sock"))
                .replace("\"protocol\": \"MQTT\",", "\"protocol\": \"MQTT+SSL\","));
}

namespace {

/// One listener, as JSON, with the address it names. Written rather than patched into the shared
/// configuration: String::replace() takes a regular expression, and "MQTT+SSL" is one - the plus
/// means "one or more T", which quietly matched nothing.
std::string listenerJson(const std::string& name, const std::string& protocol,
                         const std::string& address, const bool enabled = true)
{
    return R"({"id": 1, "name": ")" + name + R"(", "protocol": ")" + protocol +
           R"(", )" + address + R"(, "threads": 1, "enable": )" + (enabled ? "true" : "false") + "}";
}

/// The shared test configuration with its listener list replaced by the two given listeners.
/// The array is found by matching brackets rather than by a closing token: the shape around it is
/// the file's, and a test that breaks on indentation checks nothing.
String listenerPairConfig(const std::string& first, const std::string& second)
{
    const std::string text = g_testConfig.c_str();
    const auto        key = text.find("\"listener\":");
    const auto        begin = key == std::string::npos ? std::string::npos : text.find('[', key);
    if (begin == std::string::npos)
    {
        throw std::logic_error("the test configuration no longer has a listener array");
    }

    auto depth = 0;
    auto end = begin;
    for (; end < text.size(); ++end)
    {
        if (text[end] == '[')
        {
            ++depth;
        }
        else if (text[end] == ']' && --depth == 0)
        {
            break;
        }
    }
    if (end >= text.size())
    {
        throw std::logic_error("the listener array in the test configuration is not closed");
    }

    auto result = text;
    result.replace(begin, end - begin + 1, "[" + first + ", " + second + "]");
    return String(result);
}

} // namespace

TEST(XMQ_Settings, listenerRefusesTwoListenersOnTheSameSocketPath)
{
#ifdef _WIN32
    // The validator refuses a Unix-domain socket path outright on Windows ("not available
    // on Windows"), before any of the checks below get to speak - these tests are about
    // those checks, which only exist where the feature does.
    GTEST_SKIP() << "Unix-domain socket listeners are not available on Windows";
#endif
    // One address, one listener: a path can be bound once, so a second listener naming it can never
    // open. Caught across the list, and the message names both listeners - bind() would say only
    // that the path is in use, at start, with neither listener named.
    const string path = "/tmp/xmq-settings-test.sock";
    const auto   config = listenerPairConfig(listenerJson("First", "MQTT", R"("path": ")" + path + R"(")"),
                                             listenerJson("Second", "MQTT", R"("path": ")" + path + R"(")"));
    Settings settings;
    try
    {
        settings.loadConfiguration(Buffer(config));
        FAIL() << "two listeners naming one socket path must be refused";
    }
    catch (const invalid_argument& e)
    {
        const string message(e.what());
        EXPECT_NE(message.find("connections.listener[0]"), string::npos) << message;
        EXPECT_NE(message.find("connections.listener[1]"), string::npos) << message;
        EXPECT_NE(message.find(path), string::npos) << message;
        EXPECT_NE(message.find("First"), string::npos) << message;
        EXPECT_NE(message.find("Second"), string::npos) << message;
    }
}

TEST(XMQ_Settings, listenerRefusesTwoListenersOnTheSameAddress)
{
    const auto config = listenerPairConfig(listenerJson("First", "MQTT", R"("bind_ip": "0.0.0.0", "port": 1880)"),
                                           listenerJson("Second", "MQTT", R"("bind_ip": "0.0.0.0", "port": 1880)"));
    Settings settings;
    try
    {
        settings.loadConfiguration(Buffer(config));
        FAIL() << "two listeners naming one address must be refused";
    }
    catch (const invalid_argument& e)
    {
        const string message(e.what());
        EXPECT_NE(message.find("0.0.0.0:1880"), string::npos) << message;
    }

    // The same port on another interface is another address, and stays allowed: binding a port to
    // one interface is how a listener is kept off the others.
    const auto split = listenerPairConfig(listenerJson("First", "MQTT", R"("bind_ip": "127.0.0.1", "port": 1880)"),
                                          listenerJson("Second", "MQTT", R"("bind_ip": "0.0.0.0", "port": 1880)"));
    Settings other;
    EXPECT_NO_THROW(other.loadConfiguration(Buffer(split))) << "the same port on another interface is not a duplicate";
}

TEST(XMQ_Settings, listenerAllowsADisabledListenerOnTheSameAddress)
{
#ifdef _WIN32
    // The validator refuses a Unix-domain socket path outright on Windows ("not available
    // on Windows"), before any of the checks below get to speak - these tests are about
    // those checks, which only exist where the feature does.
    GTEST_SKIP() << "Unix-domain socket listeners are not available on Windows";
#endif
    // A spare listener kept switched off binds nothing, so it collides with nothing: the pair only
    // has to be corrected before the spare is enabled.
    const string path = "/tmp/xmq-settings-test.sock";
    const auto   config = listenerPairConfig(listenerJson("Live", "MQTT", R"("path": ")" + path + R"(")"),
                                             listenerJson("Spare", "MQTT", R"("path": ")" + path + R"(")", false));
    Settings settings;
    EXPECT_NO_THROW(settings.loadConfiguration(Buffer(config)));

    // The same list with the spare enabled is refused, which is the point of keeping it off.
    const auto bothLive = listenerPairConfig(listenerJson("Live", "MQTT", R"("path": ")" + path + R"(")"),
                                             listenerJson("Spare", "MQTT", R"("path": ")" + path + R"(")", true));
    Settings enabled;
    EXPECT_THROW(enabled.loadConfiguration(Buffer(bothLive)), invalid_argument);
}

TEST(XMQ_Settings, otlpSectionIsCheckedAndDefaultsWhenAbsent)
{
    // The defaults an absent section leaves behind: off, a minute between pushes, logs off at
    // "info" - and a password that only says whether one is set.
    Settings settings;
    const auto values = settings.otlpSettings();
    EXPECT_FALSE(values.m_enabled.asBool());
    EXPECT_EQ(60, values.m_interval_seconds.asInteger());
    EXPECT_FALSE(values.m_logs_enabled.asBool());
    EXPECT_STREQ("info", values.m_log_min_priority.asString().c_str());

    // The section is carried through a load of the full test configuration with it filled in.
    auto text = String(g_testConfig);
    text = text.replace(R"("cluster": {)", R"("otlp": {"enabled": true, "endpoint": "http://collector.example:4318",
        "interval_seconds": 30, "username": "collector", "password": "secret", "logs_enabled": true,
        "log_min_priority": "warning", "ca_file": "/etc/xmq/collector.pem"},
        "cluster": {)");
    Settings loaded;
    EXPECT_NO_THROW(loaded.loadConfiguration(Buffer(text)));
    const auto loadedValues = loaded.otlpSettings();
    EXPECT_TRUE(loadedValues.m_enabled.asBool());
    EXPECT_STREQ("http://collector.example:4318", loadedValues.m_endpoint.asString().c_str());
    EXPECT_EQ(30, loadedValues.m_interval_seconds.asInteger());
    EXPECT_TRUE(loadedValues.m_logs_enabled.asBool());
    EXPECT_STREQ("warning", loadedValues.m_log_min_priority.asString().c_str());
    EXPECT_STREQ("/etc/xmq/collector.pem", loadedValues.m_ca_file.asString().c_str());
    // The mask says that a password is set, never what it is; the internal rollback view keeps it.
    EXPECT_STREQ("*****", loadedValues.m_password.asString().c_str());
    EXPECT_STREQ("secret", loaded.otlpSettings(false).m_password.asString().c_str());
    EXPECT_STREQ("*****", loaded.otlpSettings().m_password.asString().c_str());

    // A bracketed IPv6 literal is a valid endpoint, with the default port supplied by the exporter.
    {
        auto text = String(g_testConfig);
        text = text.replace(R"("cluster": {)", R"("otlp": {"endpoint": "http://[::1]:4318"}, "cluster": {)");
        Settings ipv6;
        EXPECT_NO_THROW(ipv6.loadConfiguration(Buffer(text)));
        EXPECT_STREQ("http://[::1]:4318", ipv6.otlpSettings().m_endpoint.asString().c_str());
    }

    // The values the field types cannot express are checked by name, in the sentence the
    // operator needs. The same configuration with one key replaced, so a refusal is about that
    // key alone.
    const auto refused = [](const string& otlp)
    {
        auto text = String(g_testConfig);
        text = text.replace(R"("cluster": {)", R"("otlp": )" + otlp + R"(,
            "cluster": {)");
        Settings settings;
        try
        {
            settings.loadConfiguration(Buffer(text));
        }
        catch (const invalid_argument& e)
        {
            return string(e.what());
        }
        return string();
    };

    const auto expectRefusal = [&refused](const string& otlp, const string& fragment)
    {
        const auto message = refused(otlp);
        // The message quotes the key in single quotes; a fragment that does not appear in the
        // message is reported with the message, not left to a bare number.
        EXPECT_NE(message.find(fragment), string::npos) << fragment << " in: " << message;
    };
    expectRefusal(R"({"endpoint": "ftp://collector.example"})", "http:// or https://");
    expectRefusal(R"({"endpoint": "http://collector.example:70000"})", "port outside 1..65535");
    expectRefusal(R"({"endpoint": "http://[::1"})", "bracketed");
    expectRefusal(R"({"endpoint": "http://collector.example/path with space"})", "whitespace");
    expectRefusal(R"({"interval_seconds": 1})", "between 5 and 86400");
    expectRefusal(R"({"log_min_priority": "silly"})", "log_min_priority");
    expectRefusal(R"({"username": "collector"})", "requires a password");
    expectRefusal(R"({"password": "secret"})", "requires a username");
    expectRefusal(R"({"username": "bad:name", "password": "secret"})", "colon");
}

TEST(XMQ_Settings, alertsAreNotReadFromTheConfigurationFile)
{
    // The default without a stored row: off, no rules.
    Settings settings;
    const auto values = settings.alertsSettings();
    EXPECT_FALSE(values.m_enabled.asBool());
    EXPECT_EQ(0U, values.m_rules.size());

    // The configuration database is the only store. A file that still carries an alerts section
    // is not its source: the section is ignored rather than loaded.
    auto text = String(g_testConfig);
    text = text.replace(R"("cluster": {)", R"("alerts": {"enabled": true, "rules": [
            {"name": "cpu-high", "metric": "cpu_percent_total", "condition": "above",
             "threshold": 80.0, "duration_seconds": 60}
        ]},
        "cluster": {)");
    Settings loaded;
    EXPECT_NO_THROW(loaded.loadConfiguration(Buffer(text)));
    EXPECT_FALSE(loaded.alertsSettings().m_enabled.asBool());
    EXPECT_EQ(0U, loaded.alertsSettings().m_rules.size());

    // What the interface stores is checked by the shared validator, by key.
    auto rule = [](const char* name, const char* metric, const char* condition, const double threshold,
                   const int duration)
    {
        CAlertRule value;
        value.m_name = name;
        value.m_metric = metric;
        value.m_condition = condition;
        value.m_threshold = threshold;
        value.m_duration_seconds = duration;
        return value;
    };
    const auto refused = [](const CAlerts& alerts)
    {
        try
        {
            Settings::validateAlertsSettings(alerts);
        }
        catch (const invalid_argument& e)
        {
            return string(e.what());
        }
        return string();
    };
    const auto makeAlerts = [](std::initializer_list<CAlertRule> rules)
    {
        CAlerts alerts;
        alerts.m_enabled = true;
        for (const auto& value: rules)
        {
            alerts.m_rules.push_back(value);
        }
        return alerts;
    };
    const auto expectRefusal = [&refused](const CAlerts& alerts, const string& fragment)
    {
        const auto message = refused(alerts);
        EXPECT_NE(message.find(fragment), string::npos) << fragment << " in: " << message;
    };

    expectRefusal(makeAlerts({rule("", "cpu_percent_total", "above", 80.0, 5)}), "alerts.rules.name");
    expectRefusal(makeAlerts({rule("  ", "cpu_percent_total", "above", 80.0, 5)}), "alerts.rules.name");
    expectRefusal(makeAlerts({rule("rule", "unknown_metric", "above", 80.0, 5)}), "alerts.rules.metric");
    expectRefusal(makeAlerts({rule("rule", "cpu_percent_total", "sideways", 80.0, 5)}), "alerts.rules.condition");
    expectRefusal(makeAlerts({rule("rule", "cpu_percent_total", "above", numeric_limits<double>::infinity(), 5)}),
                  "alerts.rules.threshold");
    // Duration is at least the 5-second check interval; a shorter value or an absent one is
    // refused, naming the key.
    expectRefusal(makeAlerts({rule("rule", "cpu_percent_total", "above", 80.0, 4)}),
                  "alerts.rules.duration_seconds");
    expectRefusal(makeAlerts({rule("rule", "cpu_percent_total", "above", 80.0, 0)}),
                  "alerts.rules.duration_seconds");
    {
        auto missing = makeAlerts({rule("rule", "cpu_percent_total", "above", 80.0, 5)});
        missing.m_rules[0].m_duration_seconds.setNull();
        expectRefusal(missing, "alerts.rules.duration_seconds");
    }
    expectRefusal(makeAlerts({rule("rule1", "cpu_percent_total", "above", 80.0, 5),
                              rule("rule1", "memory_used", "above", 80.0, 5)}),
                  "alerts.rules.name");
}

TEST(XMQ_Settings, alertsSaveIsRefusedWithoutTheConfigurationDatabase)
{
    Settings settings;
    CAlerts alerts;
    alerts.m_enabled = true;
    CAlertRule rule;
    rule.m_name = "cpu-high";
    rule.m_metric = "cpu_percent_total";
    rule.m_condition = "above";
    rule.m_threshold = 80.0;
    rule.m_duration_seconds = 5;
    alerts.m_rules.push_back(rule);

    try
    {
        settings.setAlertsSettings(alerts);
        FAIL() << "a node with no configuration database accepted alert rules";
    }
    catch (const Exception& e)
    {
        const string message = e.message().c_str();
        EXPECT_NE(message.find("configuration database"), string::npos) << message;
        EXPECT_NE(message.find("authentication.database_uri"), string::npos) << message;
    }
    // Nothing was left in memory behind the refusal.
    EXPECT_FALSE(settings.alertsSettings().m_enabled.asBool());
    EXPECT_EQ(0U, settings.alertsSettings().m_rules.size());
}
