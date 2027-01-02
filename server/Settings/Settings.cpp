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

#include <regex>
#include "Settings.h"
#include "server/MqttAddons.h"
#include "AccountAdmin.h"
#include "server/ManagementAuth.h"
#include "common/RedisCredentials.h"
#include "ClusterStore.h"
#include "common/DirectoryNames.h"
#include "common/HostName.h"
#include "common/IpWhitelist.h"
#include "Cluster/NodeIdentity.h"
#include "server/AlertEngine.h"
#include "server/OtlpEndpoint.h"
#include "server/SelfSignedCertificate.h"
#include "server/TlsMaterial.h"
#include "PasswordHash.h"
#include "UriSecret.h"
#include "service/CUsers.h"

#include <openssl/rand.h>
#include <algorithm>
#include <cctype>
#include <charconv>
#include <cmath>
#include <functional>
#include <limits>
#include <ranges>
#include <set>
#include <sptk5/JWT.h>
#include <sptk5/net/SSLKeys.h>

using namespace std;
using namespace sptk;
using namespace xmq;

using enum LogSubject;

void Settings::validateDurablePersistence(const CPersistence& persistence)
{
    if (persistence.m_ack_after_store.isNull() || !persistence.m_ack_after_store.asBool())
        return;

    String configured;
    if (!persistence.m_uri.isNull() && !persistence.m_uri.asString().empty())
        configured = persistence.m_uri.asString();
    else if (!persistence.m_redis_uri.isNull())
        configured = persistence.m_redis_uri.asString();

    if (configured.empty())
        throw invalid_argument("The configuration key 'persistence.ack_after_store' requires Redis storage "
                               "(redis:// or rediss://); persistence.uri is not set.");

    const auto   text = String(configured);
    const auto   separator = text.find("://");
    const String rawScheme = separator == String::npos ? text : String(text.substr(0, separator));
    const String scheme = rawScheme.toLowerCase();
    if (scheme != "redis" && scheme != "rediss")
    {
        throw invalid_argument("The configuration key 'persistence.ack_after_store' requires Redis storage "
                               "(redis:// or rediss://); persistence.uri scheme is '" + scheme + "'.");
    }
}

namespace {

/**
 * @brief Account cluster peers connect as.
 *
 * Not an interface account: it is what one node signs in to another with, so it needs no
 * administrative rights. Setting its password is the administrator's job; a cluster reads its
 * accounts from one shared SQL store, so its nodes agree on it by construction rather than by
 * being configured one at a time. See generatedClusterPassword() for what a standalone
 * installation starts with, and why it is not a word from the source.
 */
constexpr auto clusterUsername = "cluster";

/**
 * @brief The password this installation's cluster account starts with.
 *
 * Generated, and generated once: it is written to the users file when the accounts are first
 * created, and read back from there afterwards.
 *
 * It used to be the word "cluster". Anonymous access is off by default, which sounds like enough
 * until you notice that every installation then shipped one account whose password was in the
 * source: on a broker listening on 0.0.0.0:1883, anyone who could reach the port could connect
 * and publish. Proved on a freshly installed package from another machine.
 *
 * This is what a standalone installation starts with, and it is meant to be replaced: setting the
 * account's password is the administrator's job. It costs a clustered installation nothing, since
 * the nodes of a cluster share one SQL store of accounts rather than each keeping its own.
 *
 * 24 characters out of 62 is about 143 bits, which is far past anything that has to be guessed
 * remotely over MQTT.
 */
/// A thread count as the node's row stores it: a number, with 0 for "auto". The two spellings
/// already mean the same thing to isAutomaticThreadCount(), which is what resolves them.
int threadCountFrom(const String& configured)
{
    const auto text = String(configured).trim().toLowerCase();
    if (text.empty() || text == "auto")
    {
        return 0;
    }
    return static_cast<int>(text.toInt());
}

String generatedClusterPassword()
{
    static constexpr std::string_view alphabet =
        "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789";
    static constexpr size_t passwordLength = 24;
    // 248 is the largest multiple of 62 below 256. Bytes above it are drawn again rather than
    // folded with %, which would make the first eight letters of the alphabet slightly likelier.
    static constexpr unsigned char largestUnbiasedByte = 248;

    String password;
    password.reserve(passwordLength);
    while (password.length() < passwordLength)
    {
        std::array<unsigned char, passwordLength> bytes{};
        if (RAND_bytes(bytes.data(), static_cast<int>(bytes.size())) != 1)
        {
            throw Exception("Can't generate the cluster account password: OpenSSL has no entropy");
        }
        for (const auto byte: bytes)
        {
            if (byte < largestUnbiasedByte && password.length() < passwordLength)
            {
                password += alphabet[byte % alphabet.size()];
            }
        }
    }
    return password;
}

/**
 * @brief Build an account with a password stored the way the user manager reads them.
 *
 * The password lives inside a token rather than in the file as it stands, which is what
 * UserManager decodes when it loads the accounts.
 */
CUser makeUser(const char* username, const char* password)
{
    CUser user;
    user.m_username = username;
    user.m_password = UserManager::makeUserToken(username, password, "", "", DateTime());
    user.m_is_enabled = true;
    return user;
}

/**
 * @brief The accounts a freshly configured server has.
 *
 * Both are needed for a working server: without the administrator nobody can reach the interface,
 * and the cluster account is what this node's own cluster entry is built with at startup. Nothing
 * else is: MQTT client accounts belong to whatever was connecting to the previous configuration.
 *
 * @param administratorPassword Password for the administrator, or empty for an account with no
 *                              password yet - see administratorPasswordSet().
 */
WSArray<CUser> defaultUsers(const String& administratorPassword = "", const String& clusterPassword = "")
{
    WSArray<CUser> users("users");
    users.push_back(makeUser(Settings::administratorUsername(), administratorPassword.c_str()));
    users.push_back(makeUser(clusterUsername, (clusterPassword.empty() ? generatedClusterPassword() : clusterPassword).c_str()));
    return users;
}

/**
 * @brief A configuration to start from when there is no template to copy.
 *
 * Deliberately the same as the shipped template: MQTT on 1883, MQTT+SSL on 8883, the interface on
 * 18883, and persistence off, so that a server built from it comes up and can be configured from
 * the interface. Kept as text rather than assembled from the configuration classes, because
 * writing those out is not lossless for optional elements with enumerated types.
 */
const char* defaultConfigurationText()
{
    return R"({
  "connections": {
    "listener": [
      {
        "id": 1,
        "name": "Not Encrypted",
        "bind_ip": "0.0.0.0",
        "port": 1883,
        "threads": 4,
        "protocol": "MQTT",
        "enable": true
      },
      {
        "id": 2,
        "name": "Encrypted",
        "bind_ip": "0.0.0.0",
        "port": 8883,
        "threads": 4,
        "protocol": "MQTT+SSL",
        "enable": true
      }
    ],
    "ssl_keys": {
      "cafile": "",
      "keyfile": "${ProgramCerts}/node.key",
      "certfile": "${ProgramCerts}/node.crt",
      "verify_depth": 0
    }
  },
  "queue_limits": {
    "max_size": 16384,
    "max_inflight_messages": 128,
    "max_inflight_bytes": 0,
    "max_bytes": 0
  },
  "server_limits": {
    "send_threads": "auto",
    "receive_threads": "auto",
    "max_topic_alias": 128,
    "message_size_limit": 0,
    "memory_limit": 0,
    "allow_duplicate_messages": true,
    "allow_duplicate_clientids": true,
    "global_max_clients": 0,
    "global_max_connections": 0,
    "persistent_client_expiration": 0,
    "max_keepalive": 0
  },
  "authentication": {
    "allow_anonymous": false
  },
  "management_auth": {
    "mode": "local"
  },
  "persistence": {
    "uri": "redis://localhost:6379",
    "clean_start": true,
    "enabled": false,
    "max_storage_connections": 2,
    "max_queued_writes": 1000
  },
  "logging": {
    "log_to": "xmq_server.log",
    "format": "text",
    "keep_logs": 7,
    "min_log_level": "INFO",
    "log_level": {
      "connect": "INFO",
      "disconnect": "INFO",
      "subscribe": "INFO",
      "unsubscribe": "INFO",
      "publish": "INFO",
      "ack": "INFO",
      "server_connections": "INFO",
      "server_events": "INFO",
      "cluster_connections": "INFO",
      "cluster_events": "INFO"
    }
  },
  "web_service": {
    "listener_port": 18883,
    "encrypted": true
  },
  "prometheus": {
    "enabled": false,
    "bind_ip": "0.0.0.0",
    "port": 9184
  },
  "otlp": {
    "enabled": false,
    "endpoint": "",
    "interval_seconds": 60,
    "username": "",
    "password": "",
    "logs_enabled": false,
    "log_min_priority": "info",
    "ca_file": ""
  },
  "audit": {
    "enabled": true,
    "path": "audit.log",
    "keep_days": 0
  },
  "bridges": [],
  "cluster": {
    "this_node": {
      "node_name": "primary",
      "host_port": "localhost:8883",
      "encrypted": true
    },
    "nodes": []
  }
}
)";
}

} // namespace

Settings::Settings()
    : m_bridgeManager(this, [this]
      {
          saveConfigurationUnlocked();
      })
      , m_listenerManager(this, [this]
      {
          saveConfigurationUnlocked();
      })
      , m_userManager([this]
      {
          updateUsers();
          saveUsersUnlocked();
          saveConfigurationUnlocked();
      })
{
    constexpr auto defaultMqttPort = 1883;
    constexpr auto defaultListenerThreads = 4;
    constexpr auto defaultQueueSizeLimit = 16384;
    // Mosquitto's default, too. The window is per session and counts against a slow client's
    // memory, so a large one is a promise the server may not want to keep by default.
    constexpr auto defaultInflightMessagesLimit = 128;
    constexpr auto defaultInflightBytesLimit = 0;
    constexpr auto defaultQueueBytesLimit = 0;

    CListener defaultListener;
    defaultListener.m_name = "Default";
    defaultListener.m_protocol = "MQTT";
    defaultListener.m_port = defaultMqttPort;
    defaultListener.m_bind_ip = "0.0.0.0";
    defaultListener.m_threads = defaultListenerThreads;
    m_connections.m_listener.push_back(defaultListener);

    m_queue_limits.m_max_size = defaultQueueSizeLimit;
    m_queue_limits.m_max_inflight_messages = defaultInflightMessagesLimit;
    m_queue_limits.m_max_inflight_bytes = defaultInflightBytesLimit;
    m_queue_limits.m_max_bytes = defaultQueueBytesLimit;

    initialize();
}

namespace {
String replacePathDelimiter(const filesystem::path& path)
{
    return String(path.string()).replace("\\\\", "/");
}

// Defined below the loading code, beside the rest of the file-writing helpers.
String expandConfigurationText(const Buffer& config, const filesystem::path& logTo);
void   collectUnknownKeys(const WSComplexType& type, const xdoc::SNode& node, const String& path,
                          Strings& warnings);
void   validateConfigurationValues(const CServerConfiguration& configuration, Strings& warnings);
void   saveAtomically(const filesystem::path& path, const sptk::Buffer& data);
}

namespace {

/// The configuration a node starts with when nothing says otherwise, parsed once: the sections a
/// StartupSettings file does not carry are read from the database, and until it answers they hold
/// the same values a configuration without those sections has always had.
const CServerConfiguration& builtInDefaults();

/**
 * The listeners as JSON, in the shape the configuration file holds them.
 *
 * The section is written whole because the type requires the keys beside the listeners, but only
 * the listeners are read back: the key paths belong to the machine and stay in its file. Written
 * this way the text is a configuration section a person can read, not a private format.
 */
String listenersJson(const CConnections& connections)
{
    // A listener that does not say whether it is enabled is enabled: that is how the file has
    // always been read, and it is the listener a node starts with. An unset boolean is written as
    // false, though, so the omission would become a disabled port the next time the row was read,
    // and a node whose file carries no listeners of its own would never open a port at all.
    CConnections stored;
    stored.m_listener = connections.m_listener;
    stored.m_ssl_keys = connections.m_ssl_keys;
    for (auto& listener: stored.m_listener)
    {
        normalizeStoredListener(listener);
    }

    xdoc::Document document;
    stored.unload(document.root());
    Buffer output;
    document.exportTo(xdoc::DataFormat::JSON, output, false);
    return String(output.c_str(), output.bytes());
}

/// The bridges as JSON: `{"bridges":[ ... ]}`, the shape the configuration file holds them in.
String bridgesJson(const CServerConfiguration& configuration)
{
    xdoc::Document document;
    document.load(String("{}"));
    configuration.m_bridges.exportTo(document.root(), "bridge");
    Buffer buffer;
    document.exportTo(xdoc::DataFormat::JSON, buffer, false);
    return String(buffer.c_str(), buffer.bytes());
}

/// Reads that JSON back into the bridge array.
void applyBridgesJson(const String& text, WSArray<CBridge>& bridges)
{
    xdoc::Document document;
    document.load(text);
    if (const auto node = document.root()->findFirst("bridges"))
    {
        bridges.load(node, false);
    }
}

/// The alerts section as JSON: `{"alerts":{"enabled":...,"rules":[...]}}`, the shape
/// AlertControl carries. One column for the switch and the rules together, since a rule
/// carries several fields and the set of them changes with the release.
String alertsJson(const CAlerts& alerts)
{
    xdoc::Document document;
    document.load(String("{}"));
    alerts.exportTo(document.root(), "alerts");
    Buffer buffer;
    document.exportTo(xdoc::DataFormat::JSON, buffer, false);
    return String(buffer.c_str(), buffer.bytes());
}

/// Reads that JSON back into the alerts section.
void applyAlertsJson(const String& text, CAlerts& alerts)
{
    xdoc::Document document;
    document.load(text);
    if (const auto node = document.root()->findFirst("alerts"))
    {
        alerts.load(node);
    }
}

/// Raises a stored rule's duration to the minimum the 5-second check interval can measure.
///
/// Rows written before the minimum was enforced can hold a shorter value (zero included); the
/// row is the only store, so the value is fixed once on load rather than refusing to start the
/// node over a setting the interface can no longer save.
bool normalizeStoredAlertDurations(CAlerts& alerts)
{
    bool changed = false;
    for (auto& rule: alerts.m_rules)
    {
        if (rule.m_duration_seconds.isNull() ||
            rule.m_duration_seconds.asInteger() < AlertEngine::IntervalSeconds)
        {
            rule.m_duration_seconds = AlertEngine::IntervalSeconds;
            changed = true;
        }
    }
    return changed;
}

/// Reads that JSON back: the listeners, and nothing else - see listenersJson().
void applyListenersJson(const String& text, CConnections& connections)
{
    xdoc::Document document;
    document.load(text);
    CConnections loaded;
    loaded.load(document.root());
    connections.m_listener = loaded.m_listener;
}

/// Re-reads the node's listeners from its rows once the migration into them is written. An inserted
/// row's id is assigned by the database, and the rows are what a save addresses, so the copy this
/// process runs with is the table's: the ids the interface holds are the rows' ids, and the next
/// start reads the same rows and finds the same listeners.
void reloadListenerRows(ClusterStore& store, const String& nodeId, CConnections& connections)
{
    const auto row = store.node(nodeId);
    if (!row || !row->m_listeners || row->m_listeners->empty())
    {
        return;
    }
    applyListenersJson(*row->m_listeners, connections);
}

/// Writes the web service section as JSON: the port, TLS, the whitelist, and the certificate and
/// key file names. The file paths are the names of files on this machine, so they are stored as
/// text like the rest - the row is what a cluster node starts from, and it has to carry what the
/// node would have read from its own file.
String webServiceJson(const CServerConfiguration& configuration)
{
    xdoc::Document document;
    document.load(String("{}"));
    configuration.m_web_service.exportTo(document.root(), "web_service");
    Buffer buffer;
    document.exportTo(xdoc::DataFormat::JSON, buffer, false);
    return String(buffer.c_str(), buffer.bytes());
}

/// The protocol-policy choices as one JSON object, with the shape of their configuration keys.
String protocolPolicyJson(const CServerLimits& limits)
{
    xdoc::Document document;
    document.load(String("{}"));
    const auto root = document.root();
    root->set("upgrade_outgoing_qos", limits.m_upgrade_outgoing_qos.asBool());
    root->set("max_qos", limits.m_max_qos.asInteger());
    root->set("queue_qos0_messages", limits.m_queue_qos0_messages.asBool());
    root->set("check_retain_source", limits.m_check_retain_source.asBool());
    root->set("retain_expiry_interval", limits.m_retain_expiry_interval.asInteger());
    root->set("use_username_as_clientid", limits.m_use_username_as_clientid.asBool());
    root->set("retain_available", limits.m_retain_available.asBool());
    if (!limits.m_duplicate_action.isNull() && !limits.m_duplicate_action.asString().empty())
    {
        root->set("duplicate_action", limits.m_duplicate_action.asString());
    }
    if (!limits.m_publish_rate_limit.isNull())
    {
        root->set("publish_rate_limit", limits.m_publish_rate_limit.asInteger());
    }
    if (!limits.m_publish_rate_action.isNull() && !limits.m_publish_rate_action.asString().empty())
    {
        root->set("publish_rate_action", limits.m_publish_rate_action.asString());
    }
    Buffer output;
    document.exportTo(xdoc::DataFormat::JSON, output, false);
    return String(output.c_str(), output.bytes());
}

/// Reads only the policy keys back: a row written before them leaves the file in charge.
void applyProtocolPolicyJson(const String& text, CServerLimits& limits)
{
    xdoc::Document document;
    document.load(text);
    const auto root = document.root();
    const auto readBool = [root](const char* name, WSBool& field)
    {
        if (const auto node = root->findFirst(name)) field = node->getBoolean();
    };
    const auto readInteger = [root](const char* name, WSInteger& field)
    {
        if (const auto node = root->findFirst(name)) field = node->getInteger();
    };
    readBool("upgrade_outgoing_qos", limits.m_upgrade_outgoing_qos);
    readInteger("max_qos", limits.m_max_qos);
    readBool("queue_qos0_messages", limits.m_queue_qos0_messages);
    readBool("check_retain_source", limits.m_check_retain_source);
    readInteger("retain_expiry_interval", limits.m_retain_expiry_interval);
    readBool("use_username_as_clientid", limits.m_use_username_as_clientid);
    readBool("retain_available", limits.m_retain_available);
    if (const auto node = root->findFirst("duplicate_action"))
    {
        limits.m_duplicate_action = node->getString();
    }
    if (const auto node = root->findFirst("publish_rate_limit"))
    {
        limits.m_publish_rate_limit = node->getInteger();
    }
    if (const auto node = root->findFirst("publish_rate_action"))
    {
        limits.m_publish_rate_action = node->getString();
    }
}

/// Reads that JSON back: the web service section, and nothing else - see webServiceJson().
void applyWebServiceJson(const String& text, CWebService& webService)
{
    xdoc::Document document;
    document.load(text);
    if (const auto node = document.root()->findFirst("web_service"))
    {
        webService.load(node);
    }
}

/**
 * Refuse an unknown listener socket_domain before the generated type's own restriction sees it.
 *
 * The generated CListener checks its enumeration with a message that names only the type field,
 * while every other listener validation names the listener, its protocol and its port. Reading
 * the raw element first keeps that error in the same shape as the rest of the listener errors.
 */
void validateRawListenerSocketDomains(const xdoc::SNode& root)
{
    const auto connections = root->findFirst("connections", xdoc::SearchMode::ImmediateChild);
    if (!connections)
    {
        return;
    }
    const auto listeners = connections->findFirst("listener", xdoc::SearchMode::ImmediateChild);
    if (!listeners)
    {
        return;
    }

    size_t index = 0;
    for (const auto& listener: listeners->nodes())
    {
        const auto prefix = "connections.listener[" + to_string(index++) + "]";
        const auto domainNode = listener->findFirst("socket_domain", xdoc::SearchMode::ImmediateChild);
        if (!domainNode)
        {
            continue;
        }
        const auto domain = string(domainNode->getString());
        if (domain.empty() || domain == "ipv4" || domain == "ipv6")
        {
            continue;
        }

        const auto name = string(listener->getString("name"));
        auto       protocol = string(listener->getString("protocol").toUpperCase());
        if (protocol.empty())
        {
            protocol = "listener";
        }
        string address;
        if (const auto pathNode = listener->findFirst("path", xdoc::SearchMode::ImmediateChild); pathNode)
        {
            address = "socket " + string(pathNode->getString());
        }
        else if (const auto portNode = listener->findFirst("port", xdoc::SearchMode::ImmediateChild); portNode)
        {
            address = "port " + to_string(portNode->getInteger());
        }
        else
        {
            address = "no address";
        }
        throw invalid_argument("Listener '" + name + "' (" + protocol + " " + address +
                               "): configuration key '" + prefix +
                               ".socket_domain' should be empty, \"ipv4\" or \"ipv6\".");
    }
}

/**
 * Refuses a configuration naming both persistence.uri and its legacy alias persistence.redis_uri.
 * Checked on the raw document: after CPersistence::load() both fields would be present and the
 * distinction between "written in the file" and "normalised in memory" would be lost.
 */
void validateRawPersistenceAliases(const xdoc::SNode& root)
{
    const auto persistence = root->findFirst("persistence", xdoc::SearchMode::ImmediateChild);
    if (!persistence || persistence->type() != xdoc::Node::Type::Object)
    {
        return;
    }
    const auto uri = persistence->findFirst("uri", xdoc::SearchMode::ImmediateChild);
    const auto redisUri = persistence->findFirst("redis_uri", xdoc::SearchMode::ImmediateChild);
    if (uri && redisUri)
    {
        throw invalid_argument("The configuration names both 'persistence.uri' and 'persistence.redis_uri'; "
                               "they are aliases, keep only one storage URI.");
    }
}

/// Keeps the canonical fields and the legacy aliases in CServerConfiguration in step. The rest of
/// the broker reads m_redis_uri/m_max_redis_connections (the pre-1.2.4 names), while configuration
/// and the interface name persistence.uri and max_storage_connections.
void normalizePersistenceAliases(CPersistence& persistence)
{
    String uri;
    if (!persistence.m_uri.isNull())
    {
        uri = persistence.m_uri.asString();
    }
    else if (!persistence.m_redis_uri.isNull())
    {
        uri = persistence.m_redis_uri.asString();
    }
    if (!persistence.m_uri.isNull() || !persistence.m_redis_uri.isNull())
    {
        persistence.m_uri = uri;
        persistence.m_redis_uri = uri;
    }

    if (!persistence.m_max_storage_connections.isNull())
    {
        persistence.m_max_redis_connections = persistence.m_max_storage_connections.asInteger();
    }
    else if (!persistence.m_max_redis_connections.isNull())
    {
        persistence.m_max_storage_connections = persistence.m_max_redis_connections.asInteger();
    }
}

/**
 * Loads a configuration file of either shape.
 *
 * The whole configuration, or the StartupSettings form a node writes once its row in a shared
 * database holds the storage, the cluster switches, the limits and the logging. The second has no
 * queue_limits, no server_limits and no logging because the row does, and the full type refuses a
 * file without them; its sections are left at the built-in defaults, which the row then replaces.
 */
void loadEitherShape(CServerConfiguration& target, const xdoc::SNode& root)
{
    validateRawListenerSocketDomains(root);
    validateRawPersistenceAliases(root);
    if (root->findFirst("queue_limits") || root->findFirst("server_limits") || root->findFirst("logging"))
    {
        target.load(root);
        // The cluster's database is at the root of the file now. A file written before that has
        // it inside the cluster section, which the type still reads.
        if (!target.m_database_uri.isNull())
        {
            target.m_cluster.m_database_uri = target.m_database_uri;
        }
        return;
    }

    CStartupSettings startup;
    startup.load(root);

    // How the file is read belongs to the file, not to the node's row: the trimmed shape is
    // written back on every save, and dropping this key would silently stop the next start from
    // reading the files the operator split out.
    if (const auto includeDir = root->findFirst("include_dir", xdoc::SearchMode::ImmediateChild);
        includeDir)
    {
        target.m_include_dir = includeDir->getString();
    }

    target.m_connections.m_ssl_keys = startup.m_connections.m_ssl_keys;

    // A file written by a release that still kept the listeners and the web port in it. The types
    // above no longer read them, and this is the last chance to take them: the next start finds a
    // file that has been rewritten without them, and a row that by then holds whatever this start
    // saw. Missing that here cost a node its MQTT+SSL listener, and then its web interface.
    if (const auto connections = root->findFirst("connections"))
    {
        CConnections legacy;
        legacy.load(connections);
        if (!legacy.m_listener.empty())
        {
            target.m_connections.m_listener = legacy.m_listener;
        }
    }
    if (const auto web = root->findFirst("web_service"))
    {
        if (web->findFirst("listener_port"))
        {
            target.m_web_service.m_listener_port = web->getInteger("listener_port");
        }
        if (web->findFirst("encrypted"))
        {
            target.m_web_service.m_encrypted = web->getBoolean("encrypted");
        }
    }
    target.m_authentication = startup.m_authentication;
    if (!startup.m_management_auth.isNull())
    {
        target.m_management_auth = startup.m_management_auth;
    }
    target.m_web_service.m_certfile = startup.m_web_service.m_certfile;
    target.m_web_service.m_keyfile = startup.m_web_service.m_keyfile;
    // The exporter's address and port are kept in the file, so a trimmed configuration must
    // carry them over rather than fall back to the built-in defaults.
    if (!startup.m_prometheus.isNull())
    {
        target.m_prometheus = startup.m_prometheus;
    }
    // The collector address is a property of this machine, like the Prometheus endpoint.
    if (!startup.m_otlp.isNull())
    {
        target.m_otlp = startup.m_otlp;
    }
    // The audit log file is local to this machine like the exporter, and stays in the file when
    // the node's row holds the rest of the settings.
    if (!startup.m_audit.isNull())
    {
        target.m_audit = startup.m_audit;
    }
    // Whether this node records its metric history; the samples themselves live in the
    // configuration database, not this file.
    if (!startup.m_history.isNull())
    {
        target.m_history = startup.m_history;
    }
    if (!startup.m_sparkplug.isNull())
    {
        target.m_sparkplug = startup.m_sparkplug;
    }
    if (!startup.m_mqtt_addons.isNull())
    {
        target.m_mqtt_addons = startup.m_mqtt_addons;
    }
    if (!startup.m_database_uri.isNull())
    {
        target.m_cluster.m_database_uri = startup.m_database_uri;
    }
    else if (const auto cluster = root->findFirst("cluster"); cluster)
    {
        // A StartupSettings written before the database moved to the root kept it here.
        if (const auto databaseUri = cluster->findFirst("database_uri"); databaseUri)
        {
            target.m_cluster.m_database_uri = databaseUri->getText();
        }
    }
    if (!startup.m_cluster.isNull())
    {
        target.m_cluster.m_password = startup.m_cluster.m_password;
    }

    target.m_queue_limits = builtInDefaults().m_queue_limits;
    target.m_server_limits = builtInDefaults().m_server_limits;
    target.m_logging = builtInDefaults().m_logging;
}

const CServerConfiguration& builtInDefaults()
{
    static const CServerConfiguration defaults = []
    {
        CServerConfiguration configuration;
        xdoc::Document       document;
        document.load(String(defaultConfigurationText()));
        configuration.load(document.root());
        return configuration;
    }();
    return defaults;
}

/**
 * @brief Merges one JSON object over another, in place.
 *
 * An object meets an object key by key, so a file that names one setting changes that setting and
 * leaves its neighbours alone. Everything else - a scalar, an array, a null - replaces what was
 * there: an array is one value, and merging two topic lists element by element would leave a list
 * nobody wrote.
 */
void mergeConfigurationNode(const xdoc::Node::SNode& target, const xdoc::Node::SNode& source)
{
    for (const auto& child: source->nodes())
    {
        const auto existing = target->findFirst(child->getName(), xdoc::SearchMode::ImmediateChild);
        if (existing && existing->type() == xdoc::Node::Type::Object && child->type() == xdoc::Node::Type::Object)
        {
            mergeConfigurationNode(existing, child);
            continue;
        }
        if (existing)
        {
            target->remove(existing);
        }
        target->pushNode(xdoc::Node::createNode(child));
    }
}

/**
 * @brief Loads the files named by the root's include_dir over the document that named it.
 *
 * Read after the main file and before anything is validated, so an included file can override a
 * setting the main file carries. Files are taken in name order and hidden files are skipped, which
 * is what a directory shared with an editor's swap files needs. An included file cannot name a
 * directory of its own: the key is removed from each include, so the merge cannot change where the
 * next start reads from.
 */
void applyConfigurationIncludes(const xdoc::Document& document, const filesystem::path& configurationFile,
                                const filesystem::path& logTo)
{
    const auto node = document.root()->findFirst("include_dir", xdoc::SearchMode::ImmediateChild);
    if (!node)
    {
        return;
    }
    auto directory = filesystem::path(node->getString().c_str());
    if (directory.empty())
    {
        return;
    }
    if (directory.is_relative())
    {
        directory = configurationFile.parent_path() / directory;
    }

    error_code error;
    if (!filesystem::is_directory(directory, error))
    {
        throw invalid_argument("The configuration key 'include_dir' names a directory that does not exist: " +
                               directory.string());
    }

    vector<filesystem::path> files;
    for (const auto& entry: filesystem::directory_iterator(directory, error))
    {
        if (error)
        {
            break;
        }
        if (!entry.is_regular_file(error) || error)
        {
            continue;
        }
        const auto name = entry.path().filename().string();
        if (name.empty() || name.front() == '.')
        {
            continue;
        }
        files.push_back(entry.path());
    }
    if (error)
    {
        throw invalid_argument("The configuration key 'include_dir' cannot be read: " + directory.string() +
                               ": " + error.message());
    }
    sort(files.begin(), files.end());

    for (const auto& file: files)
    {
        Buffer text;
        try
        {
            text.loadFromFile(file);
        }
        catch (const std::exception& e)
        {
            throw invalid_argument("Included configuration file " + file.string() + ": " + e.what());
        }

        xdoc::Document included;
        try
        {
            included.load(expandConfigurationText(text, logTo));
        }
        catch (const std::exception& e)
        {
            throw invalid_argument("Included configuration file " + file.string() + ": " + e.what());
        }
        if (included.root()->type() != xdoc::Node::Type::Object)
        {
            throw invalid_argument("Included configuration file " + file.string() +
                                   " should contain a JSON object.");
        }
        included.root()->remove("include_dir");
        mergeConfigurationNode(document.root(), included.root());
    }
}

} // namespace

void Settings::loadConfigurationUnlocked(const Buffer& config)
{
    const auto logTo = filesystem::path(m_logging.m_log_to.asString().c_str());
    const auto configString = expandConfigurationText(config, logTo);

    xdoc::Document document;
    document.load(configString);
    if (!m_configurationPath.empty())
    {
        applyConfigurationIncludes(document, m_configurationPath, logTo);
    }

    // Noted before the document is consumed: a configuration carrying an accounts element - even
    // an empty one left by an earlier version - is rewritten without it, so the element does not
    // linger in files that have already been migrated.
    const auto authenticationNode = document.root()->findFirst("authentication");
    const auto hasUsersElement = authenticationNode && authenticationNode->findFirst("users");
    const auto clusterNode = document.root()->findFirst("cluster");
    const bool hasClusterPassword = clusterNode && clusterNode->findFirst("password");

    // Whether the file still carries the listeners. A node that has never run a build which keeps
    // them in the table has them here, and they move into the table during this start; after it the
    // file no longer has the section. A node whose file was rewritten by a build that kept them in
    // the row only has them in the row, which is the other source - see below.
    const auto connectionsNode = document.root()->findFirst("connections");
    const bool fileHasListeners = connectionsNode && connectionsNode->findFirst("listener");

    loadEitherShape(*this, document.root());
    normalizePersistenceAliases(m_persistence);

    // Values the field types cannot bound, and keys nothing reads. The first stops a start with
    // the key's name; the second is a warning, because a configuration carrying an old or
    // misspelled key still runs and refusing it would strand an installation over a comment.
    Strings warnings;
    validateConfigurationValues(*this, warnings);
    collectUnknownKeys(*this, document.root(), "", warnings);
    for (const auto& warning: warnings)
    {
        CERR(warning);
    }

    initialize();
    if (hasUsersElement || hasClusterPassword)
    {
        m_changed = true;
    }
    const auto hadUsersFile = loadUsersUnlocked();

    // Whether a database is going to answer for the accounts. Asked before anything is invented,
    // because inventing starting accounts when a database already holds real ones writes an
    // administrator with no password to disk, and only then finds out it was not needed.
    const auto accountsDatabase = userDatabaseUriUnlocked();

    if (!hadUsersFile && accountsDatabase.empty() && m_authentication.m_users.empty())
    {
        // Nothing anywhere holds an account: a fresh installation, or a users file that has been
        // lost. The interface would come up with nobody able to sign in and no way to add anyone,
        // since accounts are only reachable through it. The starting accounts are created
        // instead, the administrator among them with no password at all - see
        // administratorPasswordSet() for what that state means and how it ends.
        for (const auto& user: defaultUsers())
        {
            m_authentication.m_users.push_back(user);
        }
        m_changed = true;
    }
    captureClusterSecretUnlocked();

    // Whether loading changed the accounts themselves - which it does the first time it meets one
    // still holding its password in the old, readable form.
    auto accountsConverted = false;
    m_userManager.loadConfiguration(m_authentication, accountsConverted);
    m_changed = m_changed || accountsConverted;
    // The manager owns them now. Cleared so saveConfigurationUnlocked() writes a configuration
    // without credentials in it - they go to the users file instead.
    m_authentication.m_users.clear();

    if (accountsDatabase.empty() && (!hadUsersFile || accountsConverted))
    {
        // A configuration written before accounts moved to their own file. Write them out now,
        // and before the configuration is rewritten without them: were it the other way round,
        // an interruption in between would leave the accounts in neither file and nobody able
        // to sign in.
        //
        // And again whenever loading converted an account off the old password form: converting in
        // memory and leaving the file as it was would keep every password readable there and do
        // the same conversion at every start, which is the opposite of the point.
        saveUsersUnlocked();
    }

    // After the accounts are in memory and the file has been written back, so that whichever form
    // the file was in, what moves into the database is a verifier and never a readable password.
    openUserDatabaseUnlocked();
    if (hasClusterPassword && !accountsDatabase.empty() && !m_accountsInDatabase)
        throw Exception("Cannot migrate the legacy cluster credential while the accounts database is unavailable. "
                        "The configuration was not rewritten.");
    if (m_accountsInDatabase && m_accountsPool)
    {
        UserStore store(m_accountsPool);
        // Migrate a legacy configuration secret only if its verifier agrees. A stale
        // node must never replace the shared credential or change the cluster account.
        const auto account = store.findUser("cluster");
        const auto legacy = m_cluster.m_password.asString();
        if (store.clusterSecret().empty() && account && account->m_enabled &&
            !legacy.empty() && PasswordHash::verify(legacy, account->m_password))
            store.setClusterSecret(legacy);
        m_cluster.m_password = "";
    }

    // After the accounts: the cluster's settings come from the same database, through the same
    // pool, and one that cannot be read stops the start rather than being guessed at.
    applyClusterConfigurationUnlocked(fileHasListeners);

    m_bridgeManager.initialize(m_changed);
    m_listenerManager.initialize(m_changed);

    if (m_changed)
    {
        saveConfigurationUnlocked();
        m_changed = false;
    }
}

void Settings::loadConfiguration(const Buffer& config)
{
    const WriteLock lock(m_mutex);

    loadConfigurationUnlocked(config);
}

void Settings::loadConfiguration(const filesystem::path& configurationFile, const filesystem::path& usersFile)
{
    const WriteLock lock(m_mutex);

    m_usersPath = usersFile;

    if (!filesystem::exists(configurationFile))
    {
        throw invalid_argument("The configuration file doesn't exist: " + configurationFile.string());
    }

    Buffer config;
    config.loadFromFile(configurationFile);
    m_configurationPath = configurationFile;
    loadConfigurationUnlocked(config);
}

void Settings::loadConfigurationFrom(const filesystem::path& configurationFile,
                                     const filesystem::path& lastGoodFile,
                                     const filesystem::path& usersFile)
{
    const WriteLock lock(m_mutex);

    m_usersPath = usersFile;
    m_configurationPath = configurationFile;

    Buffer config;
    config.loadFromFile(lastGoodFile);
    m_startupWarning = "Configuration file " + configurationFile.string() +
                       " could not be read; the last good configuration was used instead (" +
                       lastGoodFile.string() + ").";
    loadConfigurationUnlocked(config);
}

String Settings::startupWarning() const
{
    const ReadLock lock(m_mutex);
    return m_startupWarning;
}

CManagementAuth Settings::managementAuth() const
{
    const ReadLock lock(m_mutex);
    return m_management_auth;
}

void Settings::updateUsers()
{
    const WriteLock lock(m_mutex);

    // Only allow_anonymous belongs in the configuration file; the accounts go to the users file.
    const auto allowAnonymous = m_userManager.isAllowAnonymous();
    m_authentication.m_allow_anonymous = allowAnonymous;
}

void Settings::saveConfigurationUnlocked(Buffer& config) const
{
    // The write is guarded as well as the read: an edit through the interface must not be able to
    // put a file on disk that the next start will refuse. Warnings are not repeated here - they
    // belong to the load, where the key came from the file rather than from a field being set.
    Strings warnings;
    validateConfigurationValues(*this, warnings);

    if (!m_configurationInDatabase)
    {
        saveFullConfigurationUnlocked(config);
        return;
    }

    xdoc::Document document;
    // The file is the bootstrap now: how to reach the database, what this machine listens on,
    // which keys and bridges it uses. The sections the node's row holds are left out rather
    // than written as a copy nobody reads - a copy that says one thing while the broker runs
    // another is worse than no copy at all.
    CStartupSettings startup;
    startup.m_database_uri = m_cluster.m_database_uri;
    startup.m_connections.m_ssl_keys = m_connections.m_ssl_keys;
    startup.m_authentication = m_authentication;
    startup.m_management_auth = m_management_auth;
    startup.m_web_service.m_certfile = m_web_service.m_certfile;
    startup.m_web_service.m_keyfile = m_web_service.m_keyfile;
    startup.m_prometheus = m_prometheus;
    startup.m_otlp = m_otlp;
    startup.m_audit = m_audit;
    startup.m_history = m_history;
    startup.m_sparkplug = m_sparkplug;
    startup.m_mqtt_addons = m_mqtt_addons;
    // The alert rules are stored only in the node's row in the configuration database; the file
    // never carries them, whether it is a stub or a full configuration.
    // The cluster account's secret is kept in the accounts database; a copy beside it would be
    // the one readable place it had been moved out of.
    startup.unload(document.root());

    // The include directory is how this file is read, so it survives a rewrite even when the
    // settings it names live in the node's row. Without this, the first save after a start would
    // drop the key and the files it names would be ignored from the next start on.
    if (!m_include_dir.isNull() && !m_include_dir.asString().empty())
    {
        document.root()->pushValue("include_dir", m_include_dir.asString());
    }

    // Accounts live in the users file, so the configuration should not carry the element at all -
    // not even as an empty list. Leaving it there invites someone to add an account to the wrong
    // file. The type still has it so a configuration written before the split still loads.
    if (const auto authentication = document.root()->findFirst("authentication");
        authentication)
    {
        authentication->remove("users");
    }

    document.exportTo(xdoc::DataFormat::JSON, config, true);
}

void Settings::saveFullConfigurationUnlocked(Buffer& config) const
{
    // Write the canonical spelling only: both keys in one file are refused on the next load.
    CServerConfiguration snapshot(*this);
    if (!snapshot.m_persistence.m_redis_uri.isNull() || !snapshot.m_persistence.m_uri.isNull())
    {
        const String uri = !snapshot.m_persistence.m_redis_uri.isNull()
                               ? snapshot.m_persistence.m_redis_uri.asString()
                               : snapshot.m_persistence.m_uri.asString();
        snapshot.m_persistence.m_uri = uri;
        snapshot.m_persistence.m_redis_uri.setNull();
    }
    if (!snapshot.m_persistence.m_max_redis_connections.isNull() ||
        !snapshot.m_persistence.m_max_storage_connections.isNull())
    {
        const auto connections = !snapshot.m_persistence.m_max_redis_connections.isNull()
                                     ? snapshot.m_persistence.m_max_redis_connections
                                     : snapshot.m_persistence.m_max_storage_connections;
        snapshot.m_persistence.m_max_storage_connections = connections;
        snapshot.m_persistence.m_max_redis_connections.setNull();
    }
    xdoc::Document document;
    snapshot.unload(document.root());
    // The cluster's database belongs at the root: it is what a start needs before it can read
    // anything else. A file written before that still has it inside the cluster section, which
    // the type above reads so such a file loads.
    const auto databaseUri = m_cluster.m_database_uri.asString();
    if (const auto cluster = document.root()->findFirst("cluster"))
    {
        cluster->remove("password");
        cluster->remove("database_uri");
    }
    if (!databaseUri.empty())
    {
        document.root()->set("database_uri", databaseUri);
    }

    // Accounts live in the users file, so the configuration should not carry the element at all -
    // not even as an empty list. Leaving it there invites someone to add an account to the wrong
    // file. The type still has it so a configuration written before the split still loads.
    if (const auto authentication = document.root()->findFirst("authentication");
        authentication)
    {
        authentication->remove("users");
    }

    document.exportTo(xdoc::DataFormat::JSON, config, true);
}

std::string Settings::fullConfigurationJson() const
{
    Buffer full;
    saveFullConfigurationUnlocked(full);
    return {full.c_str(), full.bytes()};
}

std::string Settings::redactedConfigurationJson() const
{
    Buffer full;
    saveFullConfigurationUnlocked(full);
    xdoc::Document document;
    document.load(String(full.c_str(), full.bytes()));
    // The alert rules live in the node's xmq_node.alerts_json row, outside the configuration
    // file's shape; carry them in the archived configuration too.
    m_alerts.exportTo(document.root(), "alerts");

    const std::function<void(const xdoc::SNode&, const std::string&)> redact =
        [&](const xdoc::SNode& node, const std::string& name)
        {
            const auto type = node->type();
            if (type == xdoc::Node::Type::Object || type == xdoc::Node::Type::DocumentRoot ||
                type == xdoc::Node::Type::Array)
            {
                for (const auto& child: node->nodes())
                {
                    const std::string childName(child->getName());
                    redact(child, type == xdoc::Node::Type::Array ? name : childName);
                }
                return;
            }
            if (type != xdoc::Node::Type::Text && type != xdoc::Node::Type::CData)
            {
                return;
            }
            std::string lower = name;
            std::transform(lower.begin(), lower.end(), lower.begin(),
                           [](const unsigned char character)
                           {
                               return static_cast<char>(std::tolower(character));
                           });
            const std::string text(node->getText());
            if (text.empty())
            {
                return;
            }
            const bool sensitive =
                lower == "password" || lower == "secret" || lower == "token" || lower == "psk_key" ||
                lower.find("password") != std::string::npos || lower.find("secret") != std::string::npos ||
                (lower.size() >= 5 && lower.ends_with("token")) || lower.find("api_key") != std::string::npos;
            if (sensitive)
            {
                node->set(String("*****"));
                return;
            }
            if (lower == "database_uri" || lower == "redis_uri" || lower == "uri")
            {
                const auto hidden = UriSecret::hidden(text);
                if (hidden != text)
                {
                    node->set(String(hidden.c_str()));
                }
            }
        };
    redact(document.root(), "");

    Buffer output;
    document.exportTo(xdoc::DataFormat::JSON, output, true);
    return std::string(output.c_str(), output.bytes());
}

void Settings::rewriteConfigurationFromRowUnlocked() const
{
    if (m_configurationPath.empty())
    {
        return;
    }

    Buffer wanted;
    try
    {
        saveConfigurationUnlocked(wanted);
    }
    catch (const Exception& e)
    {
        // The file is the copy now, so a copy that cannot be written is reported and not fatal:
        // refusing to start over it would take a working node down for a tidiness.
        CERR("Cannot rewrite the configuration without the settings the database holds: " << e.what());
        return;
    }

    error_code errorCode;
    if (filesystem::exists(m_configurationPath, errorCode))
    {
        Buffer current;
        current.loadFromFile(m_configurationPath);
        if (String(current.c_str(), current.bytes()) == String(wanted.c_str(), wanted.bytes()))
        {
            return;
        }
    }

    saveAtomically(m_configurationPath, wanted);
}

namespace {

/**
 * @brief Keeps a file readable by its owner and its group, and by nobody else.
 *
 * These files carry secrets a broker has to be able to present: the password in a database URI,
 * the cluster secret, a bridge's credentials. They were installed and written at 0644, so every
 * account on the machine could read them.
 *
 * Applied after writing rather than by setting a umask, because the umask is process-wide and a
 * broker that quietly narrows every file it touches is a surprise waiting for somebody. Failures
 * are reported and not thrown: a configuration that was written is worth more than one refused
 * over a permission that some filesystems do not have.
 */
void restrictToOwnerAndGroup(const filesystem::path& path)
{
    error_code errorCode;
    filesystem::permissions(path,
                            filesystem::perms::owner_read | filesystem::perms::owner_write |
                            filesystem::perms::group_read,
                            filesystem::perm_options::replace, errorCode);
    if (errorCode)
    {
        CERR("Cannot restrict the permissions of " << path.string() << ": " << errorCode.message());
    }
}

/**
 * @brief Write a file so that a reader never sees a half-written one.
 *
 * Written beside the target and renamed over it: rename is atomic on the filesystems an
 * installation lives on, so the file is either the old one or the new one. A crash in the middle
 * of a write used to leave a truncated configuration, which is exactly what a broker cannot start
 * from and what an interface cannot repair.
 */
void saveAtomically(const filesystem::path& path, const Buffer& data)
{
    auto temporary = path;
    temporary += ".tmp";

    try
    {
        data.saveToFile(temporary);
        restrictToOwnerAndGroup(temporary);

        error_code errorCode;
        filesystem::rename(temporary, path, errorCode);
        if (errorCode)
        {
            throw Exception("Can't replace " + path.string() + ": " + errorCode.message());
        }
    }
    catch (...)
    {
        error_code ignored;
        filesystem::remove(temporary, ignored);
        throw;
    }
}

/**
 * @brief Resolve the placeholders a configuration may carry.
 *
 * Kept apart from loading so that --check-config reads a file the same way a start does without
 * starting anything.
 */
String expandConfigurationText(const Buffer& config, const filesystem::path& logTo)
{
    String configString(config);
    return configString.replace(R"(\$\{ProgramData\})", replacePathDelimiter(DirectoryNames::confDirectory()))
        .replace(R"(\$\{ProgramCerts\})", replacePathDelimiter(DirectoryNames::certsDirectory()))
        .replace(R"(\$\{ProgramTemp\})", replacePathDelimiter(DirectoryNames::tempDirectory()))
        .replace(R"(\$\{ProgramLogs\})", replacePathDelimiter(logTo));
}

/**
 * @brief Keys an older configuration may carry that are deliberately no longer read.
 *
 * They are handled by the migration in loadConfigurationUnlocked() rather than ignored: the
 * accounts once lived in the configuration, and the cluster secret used to as well. Warning about
 * them on every start would train the reader to ignore the warning that matters.
 */
bool isLegacyConfigurationKey(const String& path, const String& name)
{
    return (path == "authentication" && name == "users") ||
           (path == "cluster" && name == "password") ||
           (path == "persistence" && name == "max_threads") ||
           (path == "logging" && name == "log_level_available") ||
           // The metric history moved into the configuration database: one table with a row
           // every five minutes and a fixed 24-hour retention, so these file settings are gone.
           (path == "history" && (name == "path" || name == "keep_hours"));
}

/**
 * @brief Warn about object keys the configuration does not define.
 *
 * A mistyped key is accepted by the loader, which reads the fields it knows and leaves the rest
 * alone, so the setting silently does nothing. Walking the document against the same field lists
 * the loader uses turns that into something the reader can see. Arrays are not descended into:
 * their elements are the generated types' business, and the keys inside them have no effect on
 * the file as a whole.
 */
void collectUnknownKeys(const WSComplexType& type, const xdoc::SNode& node, const String& path,
                        Strings& warnings)
{
    for (const auto& child: node->nodes())
    {
        const String name(std::string(child->getName()));
        String       childPath = path;
        if (!childPath.empty())
        {
            childPath += ".";
        }
        childPath += name;

        WSType* field = nullptr;
        try
        {
            field = type.getField(name);
        }
        catch (const Exception&)
        {
            if (!isLegacyConfigurationKey(path, name))
            {
                warnings.push_back("Unknown configuration key '" + childPath +
                                   "' has no effect. Check its spelling.");
            }
            continue;
        }

        if (const auto* complex = dynamic_cast<const WSComplexType*>(field))
        {
            collectUnknownKeys(*complex, child, childPath, warnings);
        }
    }
}

/**
 * @brief Check the values whose range the field types cannot express.
 *
 * Throws on the first value that would stop the broker from serving, naming the key rather than
 * the class that carries it. Returns what is unusual but usable in @p warnings.
 */
void validateConfigurationValues(const CServerConfiguration& configuration, Strings& warnings)
{
    const auto checkThreadCount = [](const String& value, const String& key)
    {
        const auto text = String(value).trim().toLowerCase();
        if (text.empty() || text == "auto" || text == "0")
        {
            return;
        }
        const auto count = text.toInt();
        if (count < 1 || count > 256)
        {
            throw invalid_argument("The configuration key '" + key +
                                   "' should be \"auto\", 0, or a number in range [1..256].");
        }
    };

    checkThreadCount(configuration.m_server_limits.m_send_threads.asString(),
                     "server_limits.send_threads");
    checkThreadCount(configuration.m_server_limits.m_receive_threads.asString(),
                     "server_limits.receive_threads");
    checkThreadCount(configuration.m_server_limits.m_delivery_threads.asString(),
                     "server_limits.delivery_threads");

    const auto checkPort = [](const WSInteger& value, const String& key, const bool allowZero)
    {
        if (value.isNull())
        {
            return;
        }
        const auto port = value.asInteger();
        if (port < (allowZero ? 0 : 1) || port > 65535)
        {
            throw invalid_argument("The configuration key '" + key + "' should be a port number" +
                                   (allowZero ? " between 0 and 65535." : " between 1 and 65535."));
        }
    };

    size_t listenerIndex = 0;
    for (const auto& listener: configuration.m_connections.m_listener)
    {
        const auto prefix = "connections.listener[" + to_string(listenerIndex++) + "]";
        checkPort(listener.m_port, prefix + ".port", false);
        validateListenerAddress(listener, prefix);
        if (!listener.m_threads.isNull())
        {
            const auto threads = listener.m_threads.asInteger();
            if (threads < 1 || threads > 256)
            {
                throw invalid_argument("The configuration key '" + prefix +
                                       ".threads' should be a number in range [1..256].");
            }
        }
        if (!listener.m_max_connections.isNull() && listener.m_max_connections.asInteger() < 0)
        {
            throw invalid_argument("The configuration key '" + prefix +
                                   ".max_connections' should not be negative.");
        }
        if (listener.m_protocol.asString().empty())
        {
            throw invalid_argument("The configuration key '" + prefix + ".protocol' cannot be empty.");
        }
        if (const auto protocol = listener.m_protocol.asString().toUpperCase();
            protocol != "MQTT" && protocol != "MQTT+SSL" && protocol != "MQTT+WS" && protocol != "MQTT+WSS")
        {
            throw invalid_argument("The configuration key '" + prefix +
                                   ".protocol' should be MQTT, MQTT+SSL, MQTT+WS or MQTT+WSS.");
        }
        if (!IpWhitelist::isValid(listener.m_whitelist.asString()))
        {
            throw invalid_argument("The configuration key '" + prefix + ".whitelist' should be an empty or "
                                   "comma-separated list of IPv4 addresses, each with an optional prefix length.");
        }
        if (!listener.m_proxy_protocol.isNull())
        {
            const auto proxyProtocol = listener.m_proxy_protocol.asString().toLowerCase();
            if (proxyProtocol != "none" && proxyProtocol != "v1" && proxyProtocol != "v2")
            {
                throw invalid_argument("The configuration key '" + prefix +
                                       ".proxy_protocol' should be none, v1 or v2.");
            }
        }
        validateListenerSecurityFields(listener, prefix);
        validateListenerTlsFields(listener, prefix);
    }

    // Across the list, not per listener: one address, one listener. Two listeners naming one
    // socket path, or one bind address and port, cannot both open it - and the cross check is the
    // only place that can say which two they are.
    validateListenersAreDistinct(configuration.m_connections.m_listener);

    checkPort(configuration.m_web_service.m_listener_port, "web_service.listener_port", true);

    if (!configuration.m_prometheus.isNull())
    {
        checkPort(configuration.m_prometheus.m_port, "prometheus.port", false);
    }

    if (!configuration.m_otlp.isNull())
    {
        Settings::validateOtlpSettings(configuration.m_otlp);
    }

    if (!configuration.m_management_auth.isNull())
    {
        ManagementAuth::validateConfiguration(configuration.m_management_auth);
    }

    if (!configuration.m_sparkplug.isNull())
    {
        Settings::validateSparkplugSettings(configuration.m_sparkplug);
    }

    if (!configuration.m_mqtt_addons.isNull())
    {
        Settings::validateMqttAddonsSettings(configuration.m_mqtt_addons);
    }

    if (!configuration.m_audit.isNull())
    {
        if (!configuration.m_audit.m_keep_days.isNull() &&
            configuration.m_audit.m_keep_days.asInteger() < 0)
        {
            throw invalid_argument("The configuration key 'audit.keep_days' should not be negative.");
        }
        if (!configuration.m_audit.m_path.isNull())
        {
            const string pathText(configuration.m_audit.m_path.asString().c_str());
            if (pathText.find('\0') != string::npos)
            {
                throw invalid_argument("The configuration key 'audit.path' cannot contain a NUL character.");
            }
            const auto first = pathText.find_first_not_of(" \t\r\n");
            const auto last = pathText.find_last_not_of(" \t\r\n");
            const string trimmed = first == string::npos ? string() : pathText.substr(first, last - first + 1);
            if (!trimmed.empty() && (trimmed.ends_with("/") || trimmed.ends_with("\\")))
            {
                throw invalid_argument("The configuration key 'audit.path' should name a file, not a directory.");
            }
            if (!trimmed.empty())
            {
                error_code errorCode;
                const auto resolved = Settings::resolveAuditPath(trimmed);
                if (filesystem::is_directory(resolved, errorCode))
                {
                    throw invalid_argument("The configuration key 'audit.path' names a directory: " +
                                           resolved.string());
                }
            }
        }
    }

    if (!configuration.m_logging.m_format.isNull())
    {
        const auto format = configuration.m_logging.m_format.asString().toLowerCase();
        if (format != "text" && format != "json")
        {
            throw invalid_argument("The configuration key 'logging.format' should be 'text' or 'json'.");
        }
    }

    if (!IpWhitelist::isValid(configuration.m_web_service.m_whitelist.asString()))
    {
        throw invalid_argument("The configuration key 'web_service.whitelist' should be an empty or "
                               "comma-separated list of IPv4 addresses, each with an optional prefix length.");
    }

    // Zero is not a bad lease: Cluster.cpp reads it, like an absent setting, as the default.
    if (!configuration.m_cluster.m_lease_seconds.isNull() &&
        configuration.m_cluster.m_lease_seconds.asInteger() < 0)
    {
        throw invalid_argument("The configuration key 'cluster.lease_seconds' should not be negative.");
    }

    // The same goes for the new limits: zero means "no limit" (or, for the expiration, "never"),
    // so only a negative number is a mistake.
    if (!configuration.m_server_limits.m_global_max_clients.isNull() &&
        configuration.m_server_limits.m_global_max_clients.asInteger() < 0)
    {
        throw invalid_argument("The configuration key 'server_limits.global_max_clients' should not be negative.");
    }

    if (!configuration.m_server_limits.m_global_max_connections.isNull() &&
        configuration.m_server_limits.m_global_max_connections.asInteger() < 0)
    {
        throw invalid_argument("The configuration key 'server_limits.global_max_connections' should not be negative.");
    }

    if (!configuration.m_server_limits.m_persistent_client_expiration.isNull() &&
        configuration.m_server_limits.m_persistent_client_expiration.asInteger() < 0)
    {
        throw invalid_argument("The configuration key 'server_limits.persistent_client_expiration' should not be negative.");
    }

    if (!configuration.m_queue_limits.m_max_inflight_bytes.isNull() &&
        configuration.m_queue_limits.m_max_inflight_bytes.asInteger() < 0)
    {
        throw invalid_argument("The configuration key 'queue_limits.max_inflight_bytes' should not be negative.");
    }

    // The keep alive cap is a second value inside one field: a negative number is not a cap at all,
    // and the WSDL already bounds it at 65535, which is what the keep alive field holds.
    if (!configuration.m_server_limits.m_max_keepalive.isNull() &&
        (configuration.m_server_limits.m_max_keepalive.asInteger() < 0 ||
         configuration.m_server_limits.m_max_keepalive.asInteger() > 65535))
    {
        throw invalid_argument("The configuration key 'server_limits.max_keepalive' must be between 0 and 65535.");
    }
    if (!configuration.m_cluster.m_links.isNull() && configuration.m_cluster.m_links.asInteger() < 0)
    {
        warnings.push_back("The configuration key 'cluster.links' is negative; a node will open no links.");
    }
    if (!configuration.m_server_limits.m_memory_limit.isNull() &&
        configuration.m_server_limits.m_memory_limit.asInteger() < 0)
    {
        throw invalid_argument("The configuration key 'server_limits.memory_limit' should not be negative.");
    }

    if (!configuration.m_server_limits.m_message_size_limit.isNull() &&
        configuration.m_server_limits.m_message_size_limit.asInteger() < 0)
    {
        throw invalid_argument("The configuration key 'server_limits.message_size_limit' should not be negative.");
    }

    // The policy values arrive from the configuration file and from the control API, so neither a
    // QoS outside the protocol's range nor a negative retain life may be stored as if it were a
    // valid limit.
    if (!configuration.m_server_limits.m_duplicate_action.isNull() &&
        !configuration.m_server_limits.m_duplicate_action.asString().empty() &&
        configuration.m_server_limits.m_duplicate_action.asString() != "log" &&
        configuration.m_server_limits.m_duplicate_action.asString() != "silent")
    {
        throw invalid_argument("The configuration key 'server_limits.duplicate_action' must be 'log' or 'silent'.");
    }
    if (!configuration.m_server_limits.m_publish_rate_limit.isNull())
    {
        const auto limit = configuration.m_server_limits.m_publish_rate_limit.asInteger();
        if (limit < 0 || limit > numeric_limits<int>::max())
        {
            throw invalid_argument("The configuration key 'server_limits.publish_rate_limit' must be between 0 and " +
                                   to_string(numeric_limits<int>::max()) + ".");
        }
    }
    if (!configuration.m_server_limits.m_publish_rate_action.isNull() &&
        !configuration.m_server_limits.m_publish_rate_action.asString().empty() &&
        configuration.m_server_limits.m_publish_rate_action.asString() != "log" &&
        configuration.m_server_limits.m_publish_rate_action.asString() != "silent" &&
        configuration.m_server_limits.m_publish_rate_action.asString() != "disconnect")
    {
        throw invalid_argument("The configuration key 'server_limits.publish_rate_action' must be 'log', 'silent' or 'disconnect'.");
    }
    if (!configuration.m_server_limits.m_max_qos.isNull())
    {
        const auto maxQos = configuration.m_server_limits.m_max_qos.asInteger();
        if (maxQos < 0 || maxQos > 2)
        {
            throw invalid_argument("The configuration key 'server_limits.max_qos' must be between 0 and 2.");
        }
    }
    if (!configuration.m_server_limits.m_retain_expiry_interval.isNull() &&
        configuration.m_server_limits.m_retain_expiry_interval.asInteger() < 0)
    {
        throw invalid_argument("The configuration key 'server_limits.retain_expiry_interval' should not be negative.");
    }

    // The scan publishes the $SYS topics and samples the process's own CPU between passes; an
    // interval of zero would turn it into a busy loop and an enormous one would stop it looking
    // like a refresh at all.
    if (!configuration.m_server_limits.m_sys_interval.isNull())
    {
        const auto interval = configuration.m_server_limits.m_sys_interval.asInteger();
        if (interval < 1 || interval > 3600)
        {
            throw invalid_argument("The configuration key 'server_limits.sys_interval' should be between 1 and 3600 seconds.");
        }
    }

    // The persistence URI selects the backend by scheme. An unknown or unsupported scheme is
    // refused here, where --check-config and the first start both report the key by name.
    {
        const auto configured = !configuration.m_persistence.m_uri.isNull()
                                    ? configuration.m_persistence.m_uri.asString()
                                    : configuration.m_persistence.m_redis_uri.asString();
        if (!configured.empty())
        {
            const auto        text = String(configured);
            const auto        separator = text.find("://");
            const String      rawScheme = separator == String::npos ? text : String(text.substr(0, separator));
            const String      scheme = rawScheme.toLowerCase();
            const bool        supported = scheme == "redis" || scheme == "rediss" || scheme == "sqlite" ||
                                          scheme == "sqlite3" || scheme == "postgres" || scheme == "postgresql" ||
                                          scheme == "mysql" || scheme == "mariadb";
            if (separator == String::npos || !supported)
            {
                const String key = !configuration.m_persistence.m_uri.isNull() ? "persistence.uri"
                                                                               : "persistence.redis_uri";
                throw invalid_argument("The configuration key '" + key + "' has an unsupported storage scheme '" +
                                       scheme + "'; use redis://, sqlite3://, postgresql:// or mysql://.");
            }
        }
        Settings::validateDurablePersistence(configuration.m_persistence);
        const auto& connections = configuration.m_persistence.m_max_storage_connections.isNull()
                                      ? configuration.m_persistence.m_max_redis_connections
                                      : configuration.m_persistence.m_max_storage_connections;
        if (!connections.isNull() && connections.asInteger() < 0)
        {
            const String key = !configuration.m_persistence.m_max_storage_connections.isNull()
                                   ? "persistence.max_storage_connections"
                                   : "persistence.max_redis_connections";
            throw invalid_argument("The configuration key '" + key + "' should not be negative.");
        }
    }

    // A version floor the broker does not recognise is not "no floor": reading it as one would
    // admit clients at versions the operator meant to refuse.
    if (!configuration.m_connections.m_ssl_keys.m_tls_version.isNull())
    {
        const auto version = configuration.m_connections.m_ssl_keys.m_tls_version.asString();
        if (!version.empty() && version != "1.2" && version != "1.3")
        {
            throw invalid_argument("The configuration key 'connections.ssl_keys.tls_version' should be "
                                   "\"1.2\", \"1.3\", or empty for the library's default.");
        }
    }

    // The revocation automation: the responder URLs and the CRL source are the same values the
    // fetch path reads, so the loader checks them with the same words the fetcher applies.
    validateOcspUrlValue(configuration.m_connections.m_ssl_keys.m_ocsp_responder_url.asString(),
                         "connections.ssl_keys.ocsp_responder_url");
    validateOcspUrlValue(configuration.m_connections.m_ssl_keys.m_ocsp_url.asString(),
                         "connections.ssl_keys.ocsp_url");
    validateCrlUrlValue(configuration.m_connections.m_ssl_keys.m_crl_url.asString(),
                        "connections.ssl_keys.crl_url");
    validateOcspRefreshSecondsValue(configuration.m_connections.m_ssl_keys.m_ocsp_refresh_seconds.asString(),
                                    "connections.ssl_keys.ocsp_refresh_seconds");
}

} // namespace

namespace {

template <typename Otlp>
void validateOtlpValues(const Otlp& otlp)
{
    const auto textOf = [](const WSString& value)
    {
        if (value.isNull())
        {
            return string();
        }
        const String& text = value.asString();
        return string(text.c_str(), text.length());
    };

    if (!otlp.m_endpoint.isNull())
    {
        const string endpoint = textOf(otlp.m_endpoint);
        if (!endpoint.empty())
        {
            string error;
            if (!parseOtlpEndpoint(endpoint, error))
            {
                throw invalid_argument("The OTLP endpoint (otlp.endpoint) " + error + ".");
            }
        }
    }

    if (!otlp.m_interval_seconds.isNull())
    {
        const auto interval = otlp.m_interval_seconds.asInteger();
        if (interval < 5 || interval > 86400)
        {
            throw invalid_argument("The OTLP interval (otlp.interval_seconds) must be between 5 and 86400 seconds.");
        }
    }

    const string username = textOf(otlp.m_username);
    const string password = textOf(otlp.m_password);
    if (username.empty())
    {
        if (!password.empty() && password != "*****")
        {
            throw invalid_argument("An OTLP password (otlp.password) requires a username.");
        }
    }
    else
    {
        if (username.find_first_of(": \t\r\n") != string::npos || username.find('\0') != string::npos)
        {
            throw invalid_argument("The OTLP username (otlp.username) cannot contain a colon or whitespace.");
        }
        if (password.empty())
        {
            throw invalid_argument("An OTLP username (otlp.username) requires a password.");
        }
    }

    if (!otlp.m_log_min_priority.isNull())
    {
        static const Strings names("debug|info|notice|warning|error|critical|alert|panic", "|");
        const auto name = otlp.m_log_min_priority.asString().trim().toLowerCase();
        if (names.indexOf(name) < 0)
        {
            throw invalid_argument("The OTLP log priority (otlp.log_min_priority) must be one of debug, info, "
                                   "notice, warning, error, critical, alert or panic.");
        }
    }

    if (!otlp.m_ca_file.isNull() && otlp.m_ca_file.asString().find('\0') != string::npos)
    {
        throw invalid_argument("The OTLP CA file (otlp.ca_file) must not contain NUL characters.");
    }
}

} // namespace

void Settings::validateOtlpSettings(const COtlp& otlp)
{
    validateOtlpValues(otlp);
}

void Settings::validateOtlpSettings(const COtlpSettings& otlp)
{
    validateOtlpValues(otlp);
}

void Settings::saveConfigurationUnlocked() const
{
    if (m_configurationPath.empty())
    {
        return;
    }

    Buffer config;
    saveConfigurationUnlocked(config);
    saveAtomically(m_configurationPath, config);
}

filesystem::path Settings::usersPathUnlocked() const
{
    if (!m_usersPath.empty())
    {
        return m_usersPath;
    }
    if (m_configurationPath.empty())
    {
        return {};
    }
    // Beside the configuration, so two servers whose configurations live in separate directories
    // keep separate accounts without either being told where to look.
    return filesystem::path(m_configurationPath).replace_filename("xmq_users.conf");
}

String Settings::userDatabaseUri() const
{
    const ReadLock lock(m_mutex);

    return userDatabaseUriUnlocked();
}

String Settings::userDatabaseUriUnlocked() const
{
    if (const auto configured = m_authentication.m_database_uri.asString();
        !configured.empty())
    {
        return configured;
    }

    const auto usersPath = usersPathUnlocked();
    if (usersPath.empty())
    {
        return {};
    }

    return DirectoryNames::sqliteUri(filesystem::path(usersPath).replace_filename("xmq_users.db"));
}

void Settings::setAccountDatabaseUri(const std::string& uri)
{
    const WriteLock lock(m_mutex);

    if (m_authentication.m_database_uri.asString() == sptk::String(uri))
    {
        return;
    }

    m_authentication.m_database_uri = uri;
    saveConfigurationUnlocked();
}

int Settings::passwordIterations() const
{
    const ReadLock lock(m_mutex);

    return passwordIterationsUnlocked();
}

int Settings::passwordIterationsUnlocked() const
{
    if (m_authentication.m_password_iterations.isNull())
    {
        return PasswordHash::defaultIterations;
    }
    return m_authentication.m_password_iterations.asInteger();
}

void Settings::captureClusterSecretUnlocked()
{
    if (!m_cluster.m_password.asString().empty())
    {
        return;
    }

    for (const auto& user: m_authentication.m_users)
    {
        if (String(user.m_username.asString()) != clusterUsername)
        {
            continue;
        }
        if (const auto secret = UserManager::legacyPassword(String(user.m_password.asString()));
            secret && !secret->empty())
        {
            m_cluster.m_password = *secret;
            m_changed = true;
        }
        return;
    }
}

void Settings::openUserDatabaseUnlocked()
{
    const auto uri = userDatabaseUriUnlocked();
    if (uri.empty())
    {
        // A configuration that came from no file, which is how the tests build one: there is
        // nowhere to put a default database and nothing that asked for a particular one.
        return;
    }

    try
    {
        constexpr size_t connections = 4;
        m_accountsPool = std::make_shared<DatabaseConnectionPool>(uri, static_cast<unsigned>(connections));
        auto store = std::make_shared<UserStore>(m_accountsPool);
        store->createSchema();
        const auto usersPath = usersPathUnlocked();
        if (const auto migrated = store->importUsersFrom(usersPath, passwordIterationsUnlocked());
            migrated > 0)
        {
            COUT("Migrated " << migrated << " account(s) into " << UriSecret::hidden(uri) << endl);
        }
        m_userManager.useStore(store);
        m_accountsInDatabase = true;

        // Whichever way the accounts got here, the two groups every installation has are here
        // too. Being an administrator is a membership of one of them, so a database without them
        // is a broker nobody can administer.
        const auto [defaultGroup, administratorsGroup] = store->createStandardGroups();

        if (store->users().empty())
        {
            // A database nobody has used yet, and no file to migrate: the starting accounts go
            // straight into it. Written here rather than earlier so that a database which does
            // hold accounts is never overwritten by invented ones.
            m_authentication.m_users = defaultUsers();
            captureClusterSecretUnlocked();

            auto converted = false;
            m_userManager.loadConfiguration(m_authentication, converted);
            m_authentication.m_users.clear();
            m_userManager.replaceStoredAccounts();

            for (const auto& account: store->users())
            {
                store->addUserToGroup(account.m_id, defaultGroup);
                if (account.m_username == administratorUsername())
                {
                    store->addUserToGroup(account.m_id, administratorsGroup);
                }
            }
        }

        // Put aside rather than removed. It is the only other copy of the accounts, and a
        // migration that went wrong is noticed afterwards - but it must not be left where it is,
        // or the next start reads it as a source again and the two disagree.
        if (!usersPath.empty())
        {
            error_code errorCode;
            if (filesystem::exists(usersPath, errorCode))
            {
                // Written back before it is put aside, so that the copy kept for safety holds
                // verifiers and not the passwords the old form left readable in it. A recovery
                // copy is worth keeping; a readable password in it is the thing this change is about.
                saveUsersToFileUnlocked(usersPath);

                const auto asideName = filesystem::path(usersPath).replace_extension(".hide");
                filesystem::rename(usersPath, asideName, errorCode);
                if (errorCode)
                {
                    CERR("Cannot move " << usersPath.string() << " aside: " << errorCode.message()
                        << ". The accounts are in the database; this file is no longer read.");
                }
                else
                {
                    COUT("The accounts now live in the database; " << usersPath.filename().string()
                        << " was kept as " << asideName.filename().string() << endl);
                }
            }
        }
    }
    catch (const Exception& e)
    {
        // Said with the address so it can be fixed, and with the password taken out of it so the
        // log does not become the place the secret ends up.
        m_accountsError = e.what();
        CERR("Cannot open the accounts database " << UriSecret::hidden(uri) << ": " << e.what()
            << ". The accounts read from the file are used instead.");
    }
}

void Settings::applyClusterConfigurationUnlocked(bool fileHasListeners)
{
    const auto uri = userDatabaseUriUnlocked();
    if (uri.empty())
    {
        // No database at all: nothing is shared, and the file is the whole configuration.
        return;
    }

    // Asked of the URI rather than of a connection: an unreachable database is exactly the case
    // this decides about, and reaching out to learn the driver would fail with it. Any SQL
    // database holds this node's settings row; only a shared one may hold other nodes as well.
    const auto scheme = String(uri).toLowerCase().substr(0, String(uri).find(':'));
    const auto isClusterDatabase = scheme.starts_with("postgres") || scheme.starts_with("mysql") || scheme.starts_with("mariadb");

    m_clusterConfigurationError = "";
    if (!m_accountsPool)
    {
        if (!isClusterDatabase)
        {
            return; // no shared configuration to fail over: the file is still usable
        }
        // Recorded, not thrown: loading a configuration is also what tools and tests do without
        // starting anything, and failing there would take them down for a database they never
        // wanted. The server refuses to start with this, before it serves a single client - a node
        // that cannot read whether it belongs to a cluster has no safe guess.
        stringstream message;
        message << "The cluster configuration is kept in the database " << UriSecret::hidden(uri)
            << ", and it cannot be opened: " << m_accountsError
            << ". A node that cannot read whether it belongs to a cluster does not start.";
        m_clusterConfigurationError = message.str();
        return;
    }

    try
    {
        ClusterStore store(m_accountsPool);
        store.createSchema();

        // Read from the member, not through configurationPath(): this runs under the configuration's
        // write lock, and that accessor takes the read lock of the same mutex - a lock this thread
        // already holds, taken again as a reader, which waits for the writer to finish and never does.
        const auto configuration = m_configurationPath;
        if (configuration.empty())
        {
            // Built from a buffer, as the tests build one: nowhere to keep a GUID, so nothing to key
            // the row on. A node the broker runs from always has a configuration path.
            return;
        }

        const auto nodeId = cluster::NodeIdentity::load(filesystem::path(configuration).replace_filename(cluster::NodeIdentity::FileName));

        if (const auto row = store.node(nodeId))
        {
            if (row->m_state == "Removed" || row->m_state == "Retired")
            {
                throw Exception("This node's configuration in this database was retired or removed. "
                                "Select a different database or explicitly restore its configuration; "
                                "the old configuration will not be recreated automatically.");
            }
            // The database is the configuration from here on. The accounts URI is not taken from the
            // row: it is the address this node reached the database by, and a different one there
            // says nothing about where this node is.
            m_persistence.m_uri = row->m_redisUri;
            m_persistence.m_redis_uri = row->m_redisUri;
            if (isClusterDatabase) m_cluster.m_database_uri = row->m_databaseUri;
            m_cluster.m_enabled = row->m_clusterEnabled;
            m_cluster.m_lease_seconds = row->m_leaseSeconds;
            m_cluster.m_links = row->m_links;
            m_cluster.m_this_node.m_node_name = row->m_name;
            m_cluster.m_this_node.m_host_port = row->m_hostPort;

            // Queue limits, which used to live only in the file. A row that has them decides; one
            // written before they moved here has none, and the file remains in charge of that node
            // rather than being quietly reset to a default.
            if (row->m_queueMaxSize) m_queue_limits.m_max_size = *row->m_queueMaxSize;
            if (row->m_queueMaxInflight) m_queue_limits.m_max_inflight_messages = *row->m_queueMaxInflight;
            if (row->m_queueMaxInflightBytes) m_queue_limits.m_max_inflight_bytes = *row->m_queueMaxInflightBytes;
            if (row->m_queueMaxBytes) m_queue_limits.m_max_bytes = *row->m_queueMaxBytes;

            // server_limits. The thread counts are read when the broker builds its pools, so a
            // change to them takes effect at the next start; the two advertised limits are read
            // for every CONNACK and apply to the next connection.
            if (row->m_sendThreads) m_server_limits.m_send_threads = to_string(*row->m_sendThreads);
            if (row->m_receiveThreads) m_server_limits.m_receive_threads = to_string(*row->m_receiveThreads);
            if (row->m_deliveryThreads) m_server_limits.m_delivery_threads = to_string(*row->m_deliveryThreads);
            if (row->m_maxTopicAlias) m_server_limits.m_max_topic_alias = *row->m_maxTopicAlias;
            if (row->m_maxPacketSize) m_server_limits.m_max_packet_size = *row->m_maxPacketSize;
            if (row->m_messageSizeLimit) m_server_limits.m_message_size_limit = *row->m_messageSizeLimit;
            if (row->m_memoryLimit) m_server_limits.m_memory_limit = *row->m_memoryLimit;
            if (row->m_globalMaxClients) m_server_limits.m_global_max_clients = *row->m_globalMaxClients;
            if (row->m_globalMaxConnections) m_server_limits.m_global_max_connections = *row->m_globalMaxConnections;
            if (row->m_persistentClientExpiration) m_server_limits.m_persistent_client_expiration = *row->m_persistentClientExpiration;
            if (row->m_maxKeepAlive) m_server_limits.m_max_keepalive = *row->m_maxKeepAlive;
            if (row->m_allowDuplicateMessages) m_server_limits.m_allow_duplicate_messages = *row->m_allowDuplicateMessages;
            if (row->m_allowDuplicateClientIds) m_server_limits.m_allow_duplicate_clientids = *row->m_allowDuplicateClientIds;
            if (row->m_protocolPolicy) applyProtocolPolicyJson(*row->m_protocolPolicy, m_server_limits);

            // One copy of the row collects whatever a row written by an older build is missing
            // below, and it is written once at the end: two updates built from the same stale row
            // would each undo the other's migration, and a reader in between would see the row go
            // backwards.
            auto updated = *row;
            auto changed = false;

            // The web interface: the port it listens on and whether it is served over TLS. A row
            // written before they moved here has neither, and the file's copy is taken once.
            if (row->m_webPort)
            {
                m_web_service.m_listener_port = *row->m_webPort;
            }
            if (row->m_webEncrypted)
            {
                m_web_service.m_encrypted = *row->m_webEncrypted;
            }
            if (row->m_webWhitelist.has_value())
            {
                m_web_service.m_whitelist = *row->m_webWhitelist;
            }
            // The whole section, stored as JSON - the listener port, TLS, the whitelist, and the
            // certificate and key paths that name files on this machine. A row written before the
            // section has it in pieces, and those pieces are taken once and migrated into the JSON.
            if (row->m_webSettings)
            {
                applyWebServiceJson(*row->m_webSettings, m_web_service);
            }
            if (!row->m_webPort || !row->m_webEncrypted || !row->m_webWhitelist.has_value() || !row->m_webSettings)
            {
                if (!updated.m_webPort) updated.m_webPort = static_cast<int>(m_web_service.m_listener_port.asInteger());
                if (!updated.m_webEncrypted) updated.m_webEncrypted = m_web_service.m_encrypted.isNull() || m_web_service.m_encrypted.asBool();
                if (!updated.m_webWhitelist.has_value()) updated.m_webWhitelist = m_web_service.m_whitelist.asString();
                if (!updated.m_webSettings) updated.m_webSettings = webServiceJson(*this);
                changed = true;
            }

            // The listeners: the ports and threads this node serves on. A row written before they
            // moved here has none, and the file's copy is taken once - after that the row is the
            // only one, and the file stops carrying them.
            if (row->m_listeners)
            {
                applyListenersJson(*row->m_listeners, m_connections);
            }
            else
            {
                updated.m_listeners = listenersJson(m_connections);
                changed = true;
            }

            // The detail table. A node whose table has no rows of its own has never stored its
            // listeners there, and this is where they move, from the set the node actually serves:
            // the row's `listeners_json` if it has one, otherwise the file's section. Either is a
            // set this build has read, so a node that already has rows keeps them - even on a
            // database where another node created the table first, which is the case a schema-wide
            // copy would get wrong because the other node's start would decide for this one.
            if (!store.hasListenerRows(row->m_nodeId) && (row->m_listeners || fileHasListeners))
            {
                updated.m_listeners = listenersJson(m_connections);
                changed = true;
            }

            // The rest of persistence, and the bridges. The row decides once it has a value, and a
            // row written before this migrates from the file once. has_value() rather than truth,
            // because 0 is a value - a pool size of zero means the default, not "not stored".
            if (row->m_persistEnabled.has_value()) m_persistence.m_enabled = *row->m_persistEnabled;
            if (row->m_persistAckAfterStore.has_value()) m_persistence.m_ack_after_store = *row->m_persistAckAfterStore;
            if (row->m_persistCleanStart.has_value()) m_persistence.m_clean_start = *row->m_persistCleanStart;
            if (row->m_persistMaxRedisConnections.has_value())
            {
                m_persistence.m_max_storage_connections = *row->m_persistMaxRedisConnections;
                m_persistence.m_max_redis_connections = *row->m_persistMaxRedisConnections;
            }
            if (row->m_persistMaxQueuedWrites.has_value()) m_persistence.m_max_queued_writes = *row->m_persistMaxQueuedWrites;
            if (row->m_bridges) applyBridgesJson(*row->m_bridges, m_bridges);
            if (!row->m_persistEnabled.has_value() || !row->m_persistAckAfterStore.has_value() || !row->m_persistCleanStart.has_value() ||
                !row->m_persistMaxRedisConnections.has_value() || !row->m_persistMaxQueuedWrites.has_value() ||
                !row->m_bridges)
            {
                if (!updated.m_persistEnabled.has_value()) updated.m_persistEnabled = m_persistence.m_enabled.asBool();
                if (!updated.m_persistAckAfterStore.has_value()) updated.m_persistAckAfterStore = m_persistence.m_ack_after_store.asBool();
                if (!updated.m_persistCleanStart.has_value()) updated.m_persistCleanStart = m_persistence.m_clean_start.asBool();
                if (!updated.m_persistMaxRedisConnections.has_value())
                    updated.m_persistMaxRedisConnections = static_cast<int>(m_persistence.m_max_redis_connections.asInteger());
                if (!updated.m_persistMaxQueuedWrites.has_value()) updated.m_persistMaxQueuedWrites = static_cast<int>(m_persistence.m_max_queued_writes.asInteger());
                if (!updated.m_bridges) updated.m_bridges = bridgesJson(*this);
                changed = true;
            }

            // The logging section, stored whole: a column per log subject would be a schema change
            // every time a subject is added. Parsed through the same loader the file goes through,
            // so a stored section means exactly what the same text in the file would.
            if (row->m_logging && !row->m_logging->empty())
            {
                xdoc::Document document;
                document.load(String("{\"logging\":") + *row->m_logging + "}");
                m_logging.load(document.root()->findFirst("logging"));
            }

            // The alert rules: the node's row in the configuration database is their only store.
            // A row that has none leaves the defaults - off, no rules; the configuration file is
            // not a fallback and its alerts section, if one is left there, is ignored.
            if (row->m_alerts && !row->m_alerts->empty())
            {
                applyAlertsJson(*row->m_alerts, m_alerts);
                if (normalizeStoredAlertDurations(m_alerts))
                {
                    updated.m_alerts = alertsJson(m_alerts);
                    changed = true;
                }
                try
                {
                    validateAlertsSettings(m_alerts);
                }
                catch (const std::invalid_argument& e)
                {
                    throw Exception(e.what());
                }
            }

            // Write this node's certificate to the shared database so other nodes find it
            // there. Kept up to date on every start, so a reissued certificate is picked up.
            const auto configuredCertificate = m_connections.m_ssl_keys.m_certfile.asString();
            const auto certFile = configuredCertificate.empty() ? nodeKeyFiles().first : filesystem::path(configuredCertificate.c_str());
            if (error_code ec; filesystem::exists(certFile, ec))
            {
                Buffer pem;
                pem.loadFromFile(certFile);
                if (const String pemContent(pem.c_str(), pem.size());
                    updated.m_certificate != pemContent)
                {
                    updated.m_certificate = pemContent;
                    changed = true;
                }
            }

            // One write for everything the row was missing, before the file is rewritten from it.
            if (changed)
            {
                store.updateNode(updated);
            }

            // The listeners are the rows now, and an inserted row's id is the database's: the set
            // this node serves is read back from them, so its ids are the rows' ids.
            reloadListenerRows(store, row->m_nodeId, m_connections);

            // The file is the bootstrap from here on: rewrite it without the sections this row
            // holds, so a file that says one thing cannot sit beside a broker running another.
            m_configurationInDatabase = true;
            rewriteConfigurationFromRowUnlocked();

            // Synchronise certificates: every other node's PEM becomes a trusted peer file.
            if (isClusterDatabase) syncPeerCertificates(store, nodeId);
            return;
        }

        // First start on this database: the row is created from the configuration the node came with,
        // so that the interface has something to edit and the next start has a row to read.
        // But a declaration with the same name may already exist — placed by another node that
        // expects this one to join (ControlService::addClusterNode).  If the name is taken, re-key
        // the existing row with the real GUID instead of inserting a duplicate.
        if (isClusterDatabase)
        {
        if (const auto existing = store.nodeByName(m_cluster.m_this_node.m_node_name.asString()))
        {
            auto updated = *existing;
            updated.m_nodeId = nodeId;
            updated.m_hostPort = m_cluster.m_this_node.m_host_port.asString();
            updated.m_redisUri = m_persistence.m_redis_uri.asString();
            updated.m_databaseUri = uri;
            updated.m_clusterEnabled = !m_cluster.m_enabled.isNull() && m_cluster.m_enabled.asBool();
            updated.m_leaseSeconds = m_cluster.m_lease_seconds.isNull() ? 0 : static_cast<int>(m_cluster.m_lease_seconds.asInteger());
            updated.m_links = m_cluster.m_links.isNull() ? 0 : static_cast<int>(m_cluster.m_links.asInteger());
            // A declaration another node left for this one says nothing about queue limits; the
            // configuration it now starts with does.
            if (!updated.m_queueMaxSize) updated.m_queueMaxSize = static_cast<int>(m_queue_limits.m_max_size.asInteger());
            if (!updated.m_queueMaxInflight) updated.m_queueMaxInflight = static_cast<int>(m_queue_limits.m_max_inflight_messages.asInteger());
            if (!updated.m_queueMaxInflightBytes) updated.m_queueMaxInflightBytes = static_cast<int64_t>(m_queue_limits.m_max_inflight_bytes.isNull() ? 0 : m_queue_limits.m_max_inflight_bytes.asInteger());
            if (!updated.m_queueMaxBytes) updated.m_queueMaxBytes = static_cast<int64_t>(m_queue_limits.m_max_bytes.isNull() ? 0 : m_queue_limits.m_max_bytes.asInteger());
            if (!updated.m_listeners) updated.m_listeners = listenersJson(m_connections);
            if (!updated.m_webPort) updated.m_webPort = static_cast<int>(m_web_service.m_listener_port.asInteger());
            if (!updated.m_webEncrypted) updated.m_webEncrypted = m_web_service.m_encrypted.isNull() || m_web_service.m_encrypted.asBool();
            if (!updated.m_webWhitelist.has_value()) updated.m_webWhitelist = m_web_service.m_whitelist.asString();
            if (!updated.m_logging) updated.m_logging = m_logging.toString(true, false);
            if (!updated.m_alerts) updated.m_alerts = alertsJson(m_alerts);
            if (!updated.m_sendThreads) updated.m_sendThreads = threadCountFrom(m_server_limits.m_send_threads.asString());
            if (!updated.m_receiveThreads) updated.m_receiveThreads = threadCountFrom(m_server_limits.m_receive_threads.asString());
            if (!updated.m_deliveryThreads) updated.m_deliveryThreads = threadCountFrom(m_server_limits.m_delivery_threads.asString());
            if (!updated.m_maxTopicAlias) updated.m_maxTopicAlias = static_cast<int>(m_server_limits.m_max_topic_alias.asInteger());
            if (!updated.m_maxPacketSize) updated.m_maxPacketSize = static_cast<int64_t>(m_server_limits.m_max_packet_size.isNull() ? 0 : m_server_limits.m_max_packet_size.asInteger());
            if (!updated.m_messageSizeLimit) updated.m_messageSizeLimit = static_cast<int64_t>(m_server_limits.m_message_size_limit.isNull() ? 0 : m_server_limits.m_message_size_limit.asInteger());
            if (!updated.m_memoryLimit) updated.m_memoryLimit = static_cast<int64_t>(m_server_limits.m_memory_limit.isNull() ? 0 : m_server_limits.m_memory_limit.asInteger());
            if (!updated.m_globalMaxClients) updated.m_globalMaxClients = static_cast<int64_t>(m_server_limits.m_global_max_clients.isNull() ? 0 : m_server_limits.m_global_max_clients.asInteger());
            if (!updated.m_globalMaxConnections) updated.m_globalMaxConnections = static_cast<int64_t>(m_server_limits.m_global_max_connections.isNull() ? 0 : m_server_limits.m_global_max_connections.asInteger());
            if (!updated.m_persistentClientExpiration) updated.m_persistentClientExpiration = static_cast<int64_t>(m_server_limits.m_persistent_client_expiration.isNull() ? 0 : m_server_limits.m_persistent_client_expiration.asInteger());
            if (!updated.m_maxKeepAlive) updated.m_maxKeepAlive = static_cast<int64_t>(m_server_limits.m_max_keepalive.isNull() ? 0 : m_server_limits.m_max_keepalive.asInteger());
            if (!updated.m_allowDuplicateMessages) updated.m_allowDuplicateMessages =
                m_server_limits.m_allow_duplicate_messages.isNull() || m_server_limits.m_allow_duplicate_messages.asBool();
            if (!updated.m_allowDuplicateClientIds) updated.m_allowDuplicateClientIds =
                m_server_limits.m_allow_duplicate_clientids.isNull() || m_server_limits.m_allow_duplicate_clientids.asBool();
            if (!updated.m_protocolPolicy) updated.m_protocolPolicy = protocolPolicyJson(m_server_limits);
            {
                const auto configuredCertificate = m_connections.m_ssl_keys.m_certfile.asString();
                const auto certFile = configuredCertificate.empty() ? nodeKeyFiles().first : filesystem::path(configuredCertificate.c_str());
                if (error_code ec; filesystem::exists(certFile, ec))
                {
                    Buffer pem;
                    pem.loadFromFile(certFile);
                    updated.m_certificate = String(pem.c_str(), pem.size());
                }
            }
            store.rekeyNode(existing->m_nodeId, updated);
            reloadListenerRows(store, nodeId, m_connections);

            // Populate in-memory state from the re-keyed row.
            m_persistence.m_uri = updated.m_redisUri;
            m_persistence.m_redis_uri = updated.m_redisUri;
            m_cluster.m_database_uri = updated.m_databaseUri;
            m_cluster.m_enabled = updated.m_clusterEnabled;
            m_cluster.m_lease_seconds = updated.m_leaseSeconds;
            m_cluster.m_links = updated.m_links;
            m_cluster.m_this_node.m_node_name = updated.m_name;
            m_cluster.m_this_node.m_host_port = updated.m_hostPort;

            m_configurationInDatabase = true;
            rewriteConfigurationFromRowUnlocked();

            if (isClusterDatabase) syncPeerCertificates(store, nodeId);
            return;
        }
        }

        ClusterStore::Node row;
        row.m_nodeId = nodeId;
        row.m_name = m_cluster.m_this_node.m_node_name.asString();
        row.m_hostPort = m_cluster.m_this_node.m_host_port.asString();
        row.m_state = "Standalone";
        row.m_redisUri = m_persistence.m_redis_uri.asString();
        // In a local database the cluster section is still where a cluster database URI may be
        // declared; do not replace it with the accounts URI simply because we now keep a row.
        row.m_databaseUri = isClusterDatabase ? uri : m_cluster.m_database_uri.asString();
        row.m_clusterEnabled = !m_cluster.m_enabled.isNull() && m_cluster.m_enabled.asBool();
        row.m_leaseSeconds = m_cluster.m_lease_seconds.isNull() ? 0 : static_cast<int>(m_cluster.m_lease_seconds.asInteger());
        row.m_links = m_cluster.m_links.isNull() ? 0 : static_cast<int>(m_cluster.m_links.asInteger());
        // The row is created from the configuration the node came with, queue limits included:
        // from here on it is what the node runs with, not the file.
        row.m_queueMaxSize = static_cast<int>(m_queue_limits.m_max_size.asInteger());
        row.m_queueMaxInflight = static_cast<int>(m_queue_limits.m_max_inflight_messages.asInteger());
        row.m_queueMaxInflightBytes = static_cast<int64_t>(m_queue_limits.m_max_inflight_bytes.isNull() ? 0 : m_queue_limits.m_max_inflight_bytes.asInteger());
        row.m_queueMaxBytes = static_cast<int64_t>(m_queue_limits.m_max_bytes.isNull() ? 0 : m_queue_limits.m_max_bytes.asInteger());
        row.m_listeners = listenersJson(m_connections);
        row.m_webPort = static_cast<int>(m_web_service.m_listener_port.asInteger());
        row.m_webEncrypted = m_web_service.m_encrypted.isNull() || m_web_service.m_encrypted.asBool();
        row.m_webWhitelist = m_web_service.m_whitelist.asString();
        row.m_webSettings = webServiceJson(*this);
        row.m_persistEnabled = m_persistence.m_enabled.asBool();
        row.m_persistAckAfterStore = m_persistence.m_ack_after_store.asBool();
        row.m_persistCleanStart = m_persistence.m_clean_start.asBool();
        row.m_persistMaxRedisConnections = static_cast<int>(m_persistence.m_max_redis_connections.asInteger());
        row.m_persistMaxQueuedWrites = static_cast<int>(m_persistence.m_max_queued_writes.asInteger());
        row.m_bridges = bridgesJson(*this);
        row.m_logging = m_logging.toString(true, false);
        row.m_alerts = alertsJson(m_alerts);
        row.m_sendThreads = threadCountFrom(m_server_limits.m_send_threads.asString());
        row.m_receiveThreads = threadCountFrom(m_server_limits.m_receive_threads.asString());
        row.m_deliveryThreads = threadCountFrom(m_server_limits.m_delivery_threads.asString());
        row.m_maxTopicAlias = static_cast<int>(m_server_limits.m_max_topic_alias.asInteger());
        row.m_maxPacketSize = static_cast<int64_t>(m_server_limits.m_max_packet_size.isNull() ? 0 : m_server_limits.m_max_packet_size.asInteger());
        row.m_messageSizeLimit = static_cast<int64_t>(m_server_limits.m_message_size_limit.isNull() ? 0 : m_server_limits.m_message_size_limit.asInteger());
        row.m_memoryLimit = static_cast<int64_t>(m_server_limits.m_memory_limit.isNull() ? 0 : m_server_limits.m_memory_limit.asInteger());
        row.m_globalMaxClients = static_cast<int64_t>(m_server_limits.m_global_max_clients.isNull() ? 0 : m_server_limits.m_global_max_clients.asInteger());
        row.m_globalMaxConnections = static_cast<int64_t>(m_server_limits.m_global_max_connections.isNull() ? 0 : m_server_limits.m_global_max_connections.asInteger());
        row.m_persistentClientExpiration = static_cast<int64_t>(m_server_limits.m_persistent_client_expiration.isNull() ? 0 : m_server_limits.m_persistent_client_expiration.asInteger());
        row.m_maxKeepAlive = static_cast<int64_t>(m_server_limits.m_max_keepalive.isNull() ? 0 : m_server_limits.m_max_keepalive.asInteger());
        row.m_allowDuplicateMessages =
            m_server_limits.m_allow_duplicate_messages.isNull() ||
            m_server_limits.m_allow_duplicate_messages.asBool();
        row.m_allowDuplicateClientIds =
            m_server_limits.m_allow_duplicate_clientids.isNull() ||
            m_server_limits.m_allow_duplicate_clientids.asBool();
        row.m_protocolPolicy = protocolPolicyJson(m_server_limits);
        {
            const auto configuredCertificate = m_connections.m_ssl_keys.m_certfile.asString();
            const auto certFile = configuredCertificate.empty() ? nodeKeyFiles().first : filesystem::path(configuredCertificate.c_str());
            if (error_code ec; filesystem::exists(certFile, ec))
            {
                Buffer pem;
                pem.loadFromFile(certFile);
                row.m_certificate = String(pem.c_str(), pem.size());
            }
        }
        store.insertNode(row);

        // The rows were inserted, and their ids are the database's: the set this node now serves,
        // and the interface with it, is read back from the rows that were just written.
        reloadListenerRows(store, nodeId, m_connections);

        // What was just written to the row, in memory too: the bootstrap file's root database_uri
        // is written from here, and it has to say what the row says.
        if (isClusterDatabase) m_cluster.m_database_uri = uri;
        m_configurationInDatabase = true;
        rewriteConfigurationFromRowUnlocked();

        // Synchronise certificates: every other node's PEM becomes a trusted peer file.
        if (isClusterDatabase) syncPeerCertificates(store, nodeId);
    }
    catch (const Exception& e)
    {
        // Recorded, as an unreachable database is: the configuration loads - tools and tests read
        // one without starting a broker - and the server refuses to start with this reason.
        stringstream message;
        message << "The cluster configuration is kept in the database " << UriSecret::hidden(uri)
            << ", and it cannot be read: " << e.what()
            << ". A node that cannot read whether it belongs to a cluster does not start.";
        m_clusterConfigurationError = message.str();
    }
}


void Settings::syncPeerCertificates(ClusterStore& store, const String& nodeId)
{
    const auto peersDir = peerCertificatesDirectory();
    error_code ec;
    if (!filesystem::exists(peersDir, ec))
    {
        filesystem::create_directories(peersDir, ec);
    }

    size_t written = 0;
    for (const auto& other: store.nodes())
    {
        if (other.m_nodeId == nodeId || other.m_certificate.empty())
        {
            continue;
        }
        const auto peerFile = peersDir / (other.m_name.c_str() + String(".crt"));
        if (filesystem::exists(peerFile, ec))
        {
            Buffer existing;
            existing.loadFromFile(peerFile);
            if (String(existing.c_str(), existing.size()) == other.m_certificate)
            {
                continue;
            }
        }
        Buffer certData(other.m_certificate.c_str(), other.m_certificate.size());
        certData.saveToFile(peerFile);
        ++written;
    }

    if (written > 0)
    {
        (void) buildPeerCertificateBundle();
    }
}

void Settings::refreshPeerCertificates()
{
    const WriteLock lock(m_mutex);
    if (!m_accountsPool || m_configurationPath.empty()) return;
    ClusterStore store(m_accountsPool);
    if (!store.isClusterDatabase()) return;
    const auto uuid = cluster::NodeIdentity::load(
        filesystem::path(m_configurationPath).replace_filename(cluster::NodeIdentity::FileName));
    syncPeerCertificates(store, uuid);
}

String Settings::applyClusterJoin(const String& redisUri, const String& databaseUri)
{
    if (m_persistence.m_ack_after_store.asBool())
    {
        return "ack_after_store does not support cluster membership";
    }
    // The target applies admission to its own configuration in the shared database.
    try
    {
        auto pool = make_shared<DatabaseConnectionPool>(databaseUri, 1);
        ClusterStore store(pool);
        store.createSchema();
        auto row = store.node(nodeIdentity());
        if (!row || row->m_state == "Removed" || row->m_state == "Retired")
        {
            return "The node has no usable configuration in the target database.";
        }
        row->m_redisUri = redisUri;
        row->m_databaseUri = databaseUri;
        row->m_clusterEnabled = true;
        row->m_state = "Joining";
        store.updateNode(*row);
    }
    catch (const Exception& e)
    {
        return e.what();
    }
    {
        const WriteLock lock(m_mutex);

        // The previous configuration is the last-good one: kept beside the new one, so a start
        // that cannot join the cluster has what it was serving to go back to.
        if (const auto kept = keepLastGoodUnlocked(); !kept.empty())
        {
            return String("Cannot keep the previous configuration: ") + kept;
        }

        m_persistence.m_uri = redisUri;
        m_persistence.m_uri = redisUri;
        m_persistence.m_redis_uri = redisUri;
        m_persistence.m_enabled = true;
        m_authentication.m_database_uri = databaseUri;
        m_cluster.m_enabled = true;

        // The bootstrap file is where the SQL URI lives; the next start reads the rest from the
        // shared database, by this node's GUID. Written now, so a crash between here and the
        // restart still leaves the accepted configuration on disk.
        try
        {
            saveConfigurationUnlocked();
        }
        catch (const Exception& e)
        {
            return e.what();
        }
    }
    return "";
}

filesystem::path Settings::lastGoodPath() const
{
    return lastGoodConfigurationPath(m_configurationPath);
}

String Settings::keepLastGoodConfiguration()
{
    const WriteLock lock(m_mutex);
    return keepLastGoodUnlocked();
}

String Settings::keepLastGoodUnlocked()
{
    if (m_configurationPath.empty() || !filesystem::exists(m_configurationPath))
    {
        return {};
    }
    try
    {
        if (m_configurationInDatabase)
        {
            // The file is the trimmed bootstrap; the last-good copy has to carry everything a
            // rollback puts back, the storage URI included, so it is written in full.
            Buffer current;
            saveFullConfigurationUnlocked(current);
            saveAtomically(lastGoodPath(), current);
        }
        else
        {
            // The file is already the full configuration; a byte-for-byte copy is what a rollback
            // puts back, and it keeps the exact text a hand-edited file carried.
            error_code errorCode;
            filesystem::copy_file(m_configurationPath, lastGoodPath(), filesystem::copy_options::overwrite_existing, errorCode);
            if (errorCode)
            {
                return errorCode.message();
            }
        }
        return {};
    }
    catch (const exception& error)
    {
        return error.what();
    }
}

String Settings::rollbackPendingAccept(const String& reason)
{
    {
        const WriteLock lock(m_mutex);

        if (!filesystem::exists(lastGoodPath()))
        {
            return "There is no pending accept to roll back.";
        }

        Buffer previous;
        previous.loadFromFile(lastGoodPath());
        xdoc::Document document;
        document.load(String(previous));
        CServerConfiguration previousSettings;
        loadEitherShape(previousSettings, document.root());
        normalizePersistenceAliases(previousSettings.m_persistence);
        const auto wasClustered = !previousSettings.m_cluster.m_enabled.isNull() &&
                                  previousSettings.m_cluster.m_enabled.asBool();

        // Restore SQL as well as the bootstrap: SQL overrides the file when it is loaded.
        // A failed join remains visible as Failed; a failed leave returns to cluster membership.
        // As best it can be reached:
        // the very failure being handled may be that the database is not.
        if (m_accountsPool)
        {
            try
            {
                ClusterStore store(m_accountsPool);
                store.createSchema();
                const auto nodeId = cluster::NodeIdentity::load(filesystem::path(m_configurationPath).replace_filename(cluster::NodeIdentity::FileName));
                if (const auto row = store.node(nodeId))
                {
                    auto failed = *row;
                    failed.m_state = wasClustered ? "Joining" : "Failed";
                    failed.m_clusterEnabled = wasClustered;
                    failed.m_redisUri = previousSettings.m_persistence.m_redis_uri.asString();
                    failed.m_lastError = reason;
                    store.updateNode(failed);
                }
            }
            catch (const Exception&)
            {
                // The rollback itself must go through; the Failed row is best-effort.
            }
        }

        // The previous configuration, as it was: the last-good copy is written over the failed
        // one, and the marker goes with it. The controller reloads it before recreating MQTT.
        saveAtomically(m_configurationPath, previous);

        error_code errorCode;
        filesystem::remove(lastGoodPath(), errorCode);
    }
    return "";
}

shared_ptr<DatabaseConnectionPool> Settings::accountsPool() const
{
    const ReadLock lock(m_mutex);
    return m_accountsPool;
}

String Settings::nodeIdentity() const
{
    const ReadLock lock(m_mutex);

    if (m_configurationPath.empty())
    {
        return {};
    }

    return cluster::NodeIdentity::load(filesystem::path(m_configurationPath).replace_filename(cluster::NodeIdentity::FileName));
}

shared_ptr<ClusterStore> Settings::clusterStore() const
{
    const ReadLock lock(m_mutex);

    if (!m_accountsPool)
    {
        return {};
    }

    return make_shared<ClusterStore>(m_accountsPool);
}

String Settings::applyClusterEnable(const String& redisUri, const String& databaseUri)
{
    {
        const WriteLock lock(m_mutex);

        // The way back, as after an accept: a start that cannot join - the storage holds another
        // cluster, the Redis is gone - puts the previous configuration back and says why.
        if (const auto kept = keepLastGoodUnlocked(); !kept.empty())
        {
            return String("Cannot keep the previous configuration: ") + kept;
        }

        m_persistence.m_redis_uri = redisUri;
        m_persistence.m_enabled = true;
        m_authentication.m_database_uri = databaseUri;
        m_cluster.m_enabled = true;

        try
        {
            saveConfigurationUnlocked();
        }
        catch (const Exception& e)
        {
            return e.what();
        }
    }

    // The row says the same thing, so that the next start and the screen read it from the shared
    // database like every other cluster setting.
    if (const auto pool = accountsPool(); pool)
    {
        try
        {
            ClusterStore store(pool);
            store.createSchema();
            if (const auto row = store.node(nodeIdentity()))
            {
                auto enabled = *row;
                enabled.m_redisUri = redisUri;
                enabled.m_clusterEnabled = true;
                store.updateNode(enabled);
            }
        }
        catch (const Exception& e)
        {
            return String("The node's row was not updated: ") + e.what();
        }
    }

    return "";
}

String Settings::applyClusterDisable()
{
    {
        const WriteLock lock(m_mutex);

        m_cluster.m_enabled = false;

        try
        {
            saveConfigurationUnlocked();
        }
        catch (const Exception& e)
        {
            return e.what();
        }
    }

    // The row as well as the file: the storage stays as it is, because a node that leaves keeps
    // the storage it knows - only its membership goes.
    if (const auto pool = accountsPool(); pool)
    {
        try
        {
            ClusterStore store(pool);
            store.createSchema();
            if (const auto row = store.node(nodeIdentity()))
            {
                auto disabled = *row;
                disabled.m_clusterEnabled = false;
                disabled.m_state = "Standalone";
                disabled.m_lastError = "";
                store.updateNode(disabled);
            }
        }
        catch (const Exception& e)
        {
            return String("The node's row was not updated: ") + e.what();
        }
    }

    return "";
}

String Settings::clusterConfigurationError() const
{
    const ReadLock lock(m_mutex);
    return m_clusterConfigurationError;
}

String Settings::clusterPassword() const
{
    const ReadLock lock(m_mutex);
    if (m_accountsPool) return UserStore(m_accountsPool).clusterSecret();
    return m_cluster.m_password.asString();
}

bool Settings::loadUsersUnlocked()
{
    const auto usersPath = usersPathUnlocked();
    if (usersPath.empty())
    {
        return true;
    }

    error_code errorCode;
    if (!filesystem::exists(usersPath, errorCode))
    {
        // No users file yet: the accounts the configuration carries are used, and the caller
        // writes them out to the users file.
        m_changed = true;
        return false;
    }

    Buffer usersConfig;
    usersConfig.loadFromFile(usersPath);

    xdoc::Document document;
    document.load(String(usersConfig));

    CUsers users;
    users.load(document.root());

    if (!m_authentication.m_users.empty())
    {
        // Both files carry accounts. The users file is the one that counts, and saying so beats
        // letting someone add an account to the configuration and wonder why it never works.
        CERR("Accounts found in " << m_configurationPath.string() << " are ignored: "
            << usersPath.string() << " is where they are read from.");
    }

    m_authentication.m_users = users.m_users;
    return true;
}

void Settings::saveUsersUnlocked() const
{
    if (m_accountsInDatabase)
    {
        // The database is where the accounts live now, and the manager has already written them
        // there. Writing the file as well would leave two answers to the same question, and which
        // of them a restart believed would come down to the order two lines happen to be in.
        return;
    }

    const auto usersPath = usersPathUnlocked();
    if (usersPath.empty())
    {
        return;
    }

    saveUsersToFileUnlocked(usersPath);
}

void Settings::saveUsersToFileUnlocked(const filesystem::path& usersPath) const
{

    CUsers users;
    users.m_users = m_userManager.getUsers(".*", false);

    xdoc::Document document;
    users.unload(document.root());

    Buffer usersConfig;
    document.exportTo(xdoc::DataFormat::JSON, usersConfig, true);
    saveAtomically(usersPath, usersConfig);
}

void Settings::initialize()
{
    m_logSubjectPriorities.initialize(m_logging);

    if (m_server_limits.m_max_packet_size.asInteger() < 1)
    {
        m_server_limits.m_max_packet_size = 256 * 1024 * 1024;
    }
    // The payload-only publish limit is off unless the configuration turns it on, including for
    // a configuration written before the setting existed.
    if (m_server_limits.m_message_size_limit.isNull())
    {
        m_server_limits.m_message_size_limit = 0;
    }
    // A configuration written before the limit existed says nothing about it, and a limit of
    // nothing is no limit at all: the counter keeps the broker's behaviour until a value is set.
    if (m_server_limits.m_memory_limit.isNull())
    {
        m_server_limits.m_memory_limit = 0;
    }
    if (m_server_limits.m_global_max_clients.isNull())
    {
        m_server_limits.m_global_max_clients = 0;
    }
    if (m_server_limits.m_global_max_connections.isNull())
    {
        m_server_limits.m_global_max_connections = 0;
    }
    if (m_server_limits.m_persistent_client_expiration.isNull())
    {
        m_server_limits.m_persistent_client_expiration = 0;
    }
    if (m_server_limits.m_max_keepalive.isNull())
    {
        m_server_limits.m_max_keepalive = 0;
    }

    // Protocol policy. Filled in here, as with the duplicate policies above, so a configuration
    // written before these options existed keeps the behaviour it had and carries the values in
    // the saved configuration rather than making every reader guess what an absent field means.
    if (m_server_limits.m_max_qos.isNull())
    {
        m_server_limits.m_max_qos = 2;
    }
    if (m_server_limits.m_retain_expiry_interval.isNull())
    {
        m_server_limits.m_retain_expiry_interval = 0;
    }
    // XMQ has always delivered at the QoS the subscriber was granted, so upgrading is on unless
    // the configuration says otherwise; the other three policies keep the old behaviour when off.
    if (m_server_limits.m_upgrade_outgoing_qos.isNull())
    {
        m_server_limits.m_upgrade_outgoing_qos = true;
    }
    if (m_server_limits.m_queue_qos0_messages.isNull())
    {
        m_server_limits.m_queue_qos0_messages = true;
    }
    // Retained messages are what XMQ has always stored, so the switch stays on unless the
    // configuration says otherwise.
    if (m_server_limits.m_retain_available.isNull())
    {
        m_server_limits.m_retain_available = true;
    }
    for (auto* policy: {&m_server_limits.m_check_retain_source,
                        &m_server_limits.m_use_username_as_clientid})
    {
        if (policy->isNull())
        {
            *policy = false;
        }
    }

    // The refused duplicate is logged at Info level unless the configuration says otherwise:
    // a silent refusal is a behaviour change nobody asked for, and a log line is not an error.
    if (m_server_limits.m_duplicate_action.isNull() || m_server_limits.m_duplicate_action.asString().empty())
    {
        m_server_limits.m_duplicate_action = "log";
    }
    // The per-client publish rate limit is off until the configuration says otherwise: zero
    // publishes per second means no limit, and the action is named so the publish path never
    // reads an empty string.
    if (m_server_limits.m_publish_rate_limit.isNull())
    {
        m_server_limits.m_publish_rate_limit = 0;
    }
    if (m_server_limits.m_publish_rate_action.isNull() || m_server_limits.m_publish_rate_action.asString().empty())
    {
        m_server_limits.m_publish_rate_action = "log";
    }

    // Duplicate control and duplicate client ids stay on unless the configuration turns them off,
    // including when it says nothing at all: a file written before the options existed would
    // otherwise come back up with both policies enforced, which is a behaviour change nobody asked
    // for. Filled in here rather than at each read, so the saved configuration carries them and a
    // later start does not have to guess again.
    if (m_server_limits.m_allow_duplicate_messages.isNull())
    {
        m_server_limits.m_allow_duplicate_messages = true;
    }
    if (m_server_limits.m_allow_duplicate_clientids.isNull())
    {
        m_server_limits.m_allow_duplicate_clientids = true;
    }

    // Encrypted unless the configuration says otherwise, including when it says nothing: a
    // configuration written before the interface had TLS should come back up with it, not without.
    if (m_web_service.m_encrypted.isNull())
    {
        m_web_service.m_encrypted = true;
    }
    // Filled in rather than left to the code that reads them, so the paths appear in the saved
    // configuration and can be pointed elsewhere without anyone having to know the default.
    // Both sections default to the same pair - the one issued for this node - because a pair
    // issued here is this server's identity, and it has only one. Pointing them at different
    // files afterwards is supported and is what installing a certificate for one of them does.
    const auto [nodeCertificate, nodeKey] = nodeKeyFiles();

    if (m_web_service.m_certfile.asString().empty())
    {
        m_web_service.m_certfile = nodeCertificate.string();
    }
    if (m_web_service.m_keyfile.asString().empty())
    {
        m_web_service.m_keyfile = nodeKey.string();
    }

    // Left alone when the configuration names something, which is how an installation that
    // already had broker keys keeps them.
    if (m_connections.m_ssl_keys.m_certfile.asString().empty())
    {
        m_connections.m_ssl_keys.m_certfile = nodeCertificate.string();
    }
    if (m_connections.m_ssl_keys.m_keyfile.asString().empty())
    {
        m_connections.m_ssl_keys.m_keyfile = nodeKey.string();
    }

    // Management login is local until an identity provider is configured. The nested defaults are
    // filled by ManagementAuth when it reads the section, so only the mode is materialized here.
    if (m_management_auth.isNull())
    {
        m_management_auth = CManagementAuth{};
    }
    if (m_management_auth.m_mode.isNull() || m_management_auth.m_mode.asString().trim().empty())
    {
        m_management_auth.m_mode = "local";
    }

    // The audit log is on unless the configuration turns it off: an administrator's actions
    // should leave a record on an installation that never asked for one. The path defaults to
    // audit.log in the logs directory, beside the broker log.
    if (m_audit.m_enabled.isNull())
    {
        m_audit.m_enabled = true;
    }
    if (m_audit.m_path.isNull() || m_audit.m_path.asString().trim().empty())
    {
        m_audit.m_path = "audit.log";
    }
    if (m_audit.m_keep_days.isNull())
    {
        m_audit.m_keep_days = 0;
    }

    // The metric history is off unless the configuration turns it on: recording is a standing
    // cost of database writes, so it is an administrator's choice, not a default. When on, the
    // sampler writes one row every five minutes to xmq_metric_history in the configuration
    // database and removes rows older than 24 hours.
    if (m_history.m_enabled.isNull())
    {
        m_history.m_enabled = false;
    }

    // Sparkplug Aware broker behaviour is off by default; the standard namespace is spBv1.0.
    if (m_sparkplug.m_enabled.isNull())
    {
        m_sparkplug.m_enabled = false;
    }
    if (m_sparkplug.m_namespace.isNull() || m_sparkplug.m_namespace.asString().trim().empty())
    {
        m_sparkplug.m_namespace = "spBv1.0";
    }
    if (m_sparkplug.m_rewrite_ndeath_timestamp.isNull())
    {
        m_sparkplug.m_rewrite_ndeath_timestamp = false;
    }
    if (m_sparkplug.m_validate_payloads.isNull())
    {
        m_sparkplug.m_validate_payloads = false;
    }
    if (m_sparkplug.m_invalid_action.isNull() || m_sparkplug.m_invalid_action.asString().trim().empty())
    {
        m_sparkplug.m_invalid_action = "log";
    }
    if (m_sparkplug.m_publish_json.isNull())
    {
        m_sparkplug.m_publish_json = false;
    }
    if (m_sparkplug.m_fanout_metrics.isNull())
    {
        m_sparkplug.m_fanout_metrics = false;
    }

    // MQTT add-ons are disabled until the operator configures them.
    if (m_mqtt_addons.m_expired_enabled.isNull())
    {
        m_mqtt_addons.m_expired_enabled = false;
    }
    if (m_mqtt_addons.m_dropped_enabled.isNull())
    {
        m_mqtt_addons.m_dropped_enabled = false;
    }
    if (m_mqtt_addons.m_dead_enabled.isNull())
    {
        m_mqtt_addons.m_dead_enabled = false;
    }
    if (m_mqtt_addons.m_client_lifecycle_enabled.isNull())
    {
        m_mqtt_addons.m_client_lifecycle_enabled = false;
    }
    if (m_mqtt_addons.m_lifecycle_identifier.isNull() || m_mqtt_addons.m_lifecycle_identifier.asString().trim().empty())
    {
        m_mqtt_addons.m_lifecycle_identifier = "client-id";
    }
    if (m_mqtt_addons.m_client_groups.isNull())
    {
        m_mqtt_addons.m_client_groups = "";
    }
    if (m_mqtt_addons.m_declared_shared_subscriptions.isNull())
    {
        m_mqtt_addons.m_declared_shared_subscriptions = "";
    }

    // The alerts are off until the node's row in the configuration database turns them on: a
    // rule that fires writes to the log, so watching is an administrator's choice, not a default.
    if (m_alerts.m_enabled.isNull())
    {
        m_alerts.m_enabled = false;
    }
}

LogPriority Settings::getLogPriority() const
{
    const ReadLock lock(m_mutex);

    return m_logSubjectPriorities.getLogPriority();
}

void Settings::setLogPriority(const LogPriority logPriority)
{
    m_logSubjectPriorities.setLogPriority(logPriority);
}

void Settings::setLogSubjectPriority(const LogSubject messageSubject, const LogPriority messagePriority)
{
    m_logSubjectPriorities.setLogSubjectPriority(messageSubject, messagePriority);
}

void Settings::setLogSubjectsPriority(const std::initializer_list<LogSubject> messageSubjects, const LogPriority priority)
{
    m_logSubjectPriorities.setLogSubjectsPriority(messageSubjects, priority);
}

void Settings::setLogSubjectsPriority(const vector<LogSubject>& messageSubjects, const LogPriority messagePriority)
{
    m_logSubjectPriorities.setLogSubjectsPriority(messageSubjects, messagePriority);
}

bool Settings::logSubjectEnabled(const LogSubject messageSubject, const LogPriority messagePriority) const
{
    return m_logSubjectPriorities.logSubjectEnabled(messageSubject, messagePriority);
}

uint64_t Settings::listenerControl(const string& action, const CListener& listener)
{
    const WriteLock lock(m_mutex);

    const auto id = m_listenerManager.control(action, listener);
    saveListenersToNodeRow();

    // "add" answers with the id of the row that was written. The value the manager generated is a
    // placeholder: with a database behind it, the id is the row's, and only the database knows it.
    if (action == "add" && !m_connections.m_listener.empty())
    {
        return static_cast<uint64_t>(m_connections.m_listener.back().m_id.asInt64());
    }
    return id;
}

void Settings::saveListenersToNodeRow()
{
    if (!m_accountsPool || m_configurationPath.empty())
    {
        return;
    }

    const auto nodeId = cluster::NodeIdentity::load(
        filesystem::path(m_configurationPath).replace_filename(cluster::NodeIdentity::FileName));
    if (nodeId.empty())
    {
        return;
    }

    ClusterStore store(m_accountsPool);
    if (!store.isLocalSettingsDatabase())
    {
        return;
    }

    const auto row = store.node(nodeId);
    if (!row)
    {
        return;
    }

    auto updated = *row;
    updated.m_listeners = listenersJson(m_connections);
    store.updateNode(updated);

    reloadListenerRows(store, nodeId, m_connections);
}

void Settings::saveWebServiceToNodeRow()
{
    if (!m_accountsPool || m_configurationPath.empty())
    {
        return;
    }

    const auto nodeId = cluster::NodeIdentity::load(
        filesystem::path(m_configurationPath).replace_filename(cluster::NodeIdentity::FileName));
    if (nodeId.empty())
    {
        return;
    }

    ClusterStore store(m_accountsPool);
    if (!store.isLocalSettingsDatabase())
    {
        return;
    }

    const auto row = store.node(nodeId);
    if (!row)
    {
        return;
    }

    auto updated = *row;
    updated.m_webPort = static_cast<int>(m_web_service.m_listener_port.asInteger());
    updated.m_webEncrypted = m_web_service.m_encrypted.isNull() || m_web_service.m_encrypted.asBool();
    updated.m_webWhitelist = m_web_service.m_whitelist.asString();
    updated.m_webSettings = webServiceJson(*this);
    store.updateNode(updated);
}

void Settings::savePersistenceToNodeRow()
{
    if (!m_accountsPool || m_configurationPath.empty())
    {
        return;
    }

    const auto nodeId = cluster::NodeIdentity::load(
        filesystem::path(m_configurationPath).replace_filename(cluster::NodeIdentity::FileName));
    if (nodeId.empty())
    {
        return;
    }

    ClusterStore store(m_accountsPool);
    if (!store.isLocalSettingsDatabase())
    {
        return;
    }

    const auto row = store.node(nodeId);
    if (!row)
    {
        return;
    }

    auto updated = *row;
    updated.m_redisUri = m_persistence.m_redis_uri.asString();
    updated.m_persistEnabled = m_persistence.m_enabled.asBool();
    updated.m_persistAckAfterStore = m_persistence.m_ack_after_store.asBool();
    updated.m_persistCleanStart = m_persistence.m_clean_start.asBool();
    updated.m_persistMaxRedisConnections = static_cast<int>(m_persistence.m_max_redis_connections.asInteger());
    updated.m_persistMaxQueuedWrites = static_cast<int>(m_persistence.m_max_queued_writes.asInteger());
    store.updateNode(updated);
}

void Settings::saveBridgesToNodeRow()
{
    if (!m_accountsPool || m_configurationPath.empty())
    {
        return;
    }

    const auto nodeId = cluster::NodeIdentity::load(
        filesystem::path(m_configurationPath).replace_filename(cluster::NodeIdentity::FileName));
    if (nodeId.empty())
    {
        return;
    }

    ClusterStore store(m_accountsPool);
    if (!store.isLocalSettingsDatabase())
    {
        return;
    }

    const auto row = store.node(nodeId);
    if (!row)
    {
        return;
    }

    auto updated = *row;
    updated.m_bridges = bridgesJson(*this);
    store.updateNode(updated);
}

void Settings::setListenerPort(const String& protocol, const int port)
{
    for (auto& listener: m_connections.m_listener)
    {
        // A Unix-domain listener has no port, and giving it one would leave it with both an
        // address it cannot bind and a path: the legacy setup fields name TCP listeners only.
        if (!listener.m_path.asString().empty())
        {
            continue;
        }
        if (String(listener.m_protocol.asString()).toUpperCase() == protocol)
        {
            listener.m_port = port;
            return;
        }
    }
}

uint64_t Settings::bridgeControl(const string& action, const CBridge& bridge)
{
    const WriteLock lock(m_mutex);
    if (m_persistence.m_ack_after_store.asBool() && action != "get")
    {
        throw Exception("ack_after_store does not support bridge reconfiguration");
    }

    const auto id = m_bridgeManager.control(action, bridge);
    saveBridgesToNodeRow();
    return id;
}

CPersistence Settings::persistenceControl(const string& action, const CPersistence& persistence)
{
    const WriteLock lock(m_mutex);

    if (action == "set")
    {
        const String storedUri(m_persistence.m_redis_uri.asString());
        // The interface may send the canonical field, the legacy alias, or a copy carrying both
        // (a get followed by set). Prefer the field that differs from what is stored, so an edit
        // through either spelling wins over the unchanged copy of the other one.
        const String storedNewUri(m_persistence.m_uri.isNull() ? String() : m_persistence.m_uri.asString());
        const bool inputHasNewUri = !persistence.m_uri.isNull() && !persistence.m_uri.asString().empty();
        const bool inputHasOldUri = !persistence.m_redis_uri.isNull() && !persistence.m_redis_uri.asString().empty();
        const String inputNewUri(inputHasNewUri ? persistence.m_uri.asString() : String());
        const String inputOldUri(inputHasOldUri ? persistence.m_redis_uri.asString() : String());
        if (inputHasNewUri && inputHasOldUri && inputNewUri != inputOldUri &&
            inputNewUri != storedNewUri && inputOldUri != storedUri)
        {
            throw invalid_argument("The request names both 'persistence.uri' and 'persistence.redis_uri' "
                                   "with different values; keep only one storage URI.");
        }
        String desiredUri;
        if (inputHasNewUri && !inputHasOldUri)
        {
            desiredUri = inputNewUri;
        }
        else if (inputHasOldUri && !inputHasNewUri)
        {
            desiredUri = inputOldUri;
        }
        else if (inputHasNewUri && inputNewUri != storedNewUri && inputOldUri == storedUri)
        {
            desiredUri = inputNewUri;
        }
        else if (inputHasOldUri && inputOldUri != storedUri)
        {
            desiredUri = inputOldUri;
        }
        else if (inputHasNewUri)
        {
            desiredUri = inputNewUri;
        }
        else if (inputHasOldUri)
        {
            desiredUri = inputOldUri;
        }
        else
        {
            desiredUri = String();
        }

        const bool inputHasNewConnections = !persistence.m_max_storage_connections.isNull();
        const bool inputHasOldConnections = !persistence.m_max_redis_connections.isNull();
        const int storedNewConnections = !m_persistence.m_max_storage_connections.isNull()
                                             ? static_cast<int>(m_persistence.m_max_storage_connections.asInteger())
                                             : 2;
        const int storedOldConnections = !m_persistence.m_max_redis_connections.isNull()
                                             ? static_cast<int>(m_persistence.m_max_redis_connections.asInteger())
                                             : storedNewConnections;
        const bool newConnectionsChanged = inputHasNewConnections &&
                                           static_cast<int>(persistence.m_max_storage_connections.asInteger()) != storedNewConnections;
        const bool oldConnectionsChanged = inputHasOldConnections &&
                                           static_cast<int>(persistence.m_max_redis_connections.asInteger()) != storedOldConnections;
        int desiredConnections = storedOldConnections;
        if (newConnectionsChanged && oldConnectionsChanged &&
            persistence.m_max_storage_connections.asInteger() != persistence.m_max_redis_connections.asInteger())
        {
            throw invalid_argument("The request names both 'persistence.max_storage_connections' and "
                                   "'persistence.max_redis_connections' with different values; keep only one.");
        }
        if (newConnectionsChanged)
        {
            desiredConnections = static_cast<int>(persistence.m_max_storage_connections.asInteger());
        }
        else if (oldConnectionsChanged)
        {
            desiredConnections = static_cast<int>(persistence.m_max_redis_connections.asInteger());
        }
        else if (inputHasNewConnections)
        {
            desiredConnections = static_cast<int>(persistence.m_max_storage_connections.asInteger());
        }
        else if (inputHasOldConnections)
        {
            desiredConnections = static_cast<int>(persistence.m_max_redis_connections.asInteger());
        }

        // Read before anything is assigned. What came back may still carry the mask this method
        // sent out, meaning "the password is unchanged", and the password to put back is the one
        // on record - which the assignment below is about to overwrite.
        const String restoredUri = UriSecret::restored(String(desiredUri), storedUri);
        CPersistence checked(persistence);
        checked.m_uri = restoredUri;
        checked.m_redis_uri = restoredUri;
        validateDurablePersistence(checked);
        m_persistence = persistence;
        m_persistence.m_uri = restoredUri;
        m_persistence.m_redis_uri = restoredUri;
        m_persistence.m_max_storage_connections = desiredConnections;
        m_persistence.m_max_redis_connections = desiredConnections;
        savePersistenceToNodeRow();
        saveConfigurationUnlocked();
    }

    // The password goes no further than this process. Bridge passwords have always been sent out
    // masked; a URI carrying one was sent out whole, which is the same secret with none of the care.
    CPersistence answer(m_persistence);
    const String hidden = UriSecret::hidden(String(m_persistence.m_redis_uri.asString()));
    answer.m_uri = hidden;
    answer.m_redis_uri = hidden;
    if (answer.m_max_storage_connections.isNull() && !answer.m_max_redis_connections.isNull())
    {
        answer.m_max_storage_connections = answer.m_max_redis_connections;
    }
    if (answer.m_max_redis_connections.isNull() && !answer.m_max_storage_connections.isNull())
    {
        answer.m_max_redis_connections = answer.m_max_storage_connections;
    }
    return answer;
}

namespace {

/// The key bytes of one entry of the shared table: the same hex the file holds, so a device's key
/// looks the same whichever source it came from.
std::string decodePskHex(const String& hexKey, const String& identity)
{
    const std::string text(hexKey.c_str());
    if (text.empty() || text.size() % 2 != 0)
    {
        throw Exception("The pre-shared key stored for '" + identity + "' is not an even number of hexadecimal digits");
    }

    std::string key;
    key.reserve(text.size() / 2);
    for (size_t i = 0; i < text.size(); i += 2)
    {
        const auto digit = [](const char c) -> int
        {
            if (c >= '0' && c <= '9') return c - '0';
            if (c >= 'a' && c <= 'f') return c - 'a' + 10;
            if (c >= 'A' && c <= 'F') return c - 'A' + 10;
            return -1;
        };
        const auto high = digit(text[i]);
        const auto low = digit(text[i + 1]);
        if (high < 0 || low < 0)
        {
            throw Exception("The pre-shared key stored for '" + identity + "' is not hexadecimal");
        }
        key.push_back(static_cast<char>((high << 4) | low));
    }
    return key;
}

/// How long a removed device stays in the table as a tombstone. A node that has been away longer
/// reads the table whole instead, which is why this can expire without breaking anything.
constexpr int pskTombstoneRetentionDays = 7;

} // namespace

Settings::PskKeys Settings::effectivePskKeys()
{
    PskKeys  result;
    String   source;
    String   configuredFile;
    {
        const ReadLock lock(m_mutex);
        source = m_connections.m_ssl_keys.m_psk_source.asString();
        configuredFile = m_connections.m_ssl_keys.m_psk_file.asString();
        m_pskIdentities.clear();
        m_pskCursor = 0;
    }

    if (source.empty() || source == "file")
    {
        result.m_file = configuredFile.c_str();
        return result;
    }

    if (source != "database" && source != "both")
    {
        throw Exception("Unknown psk_source '" + source + "': expected file, database or both");
    }

    const auto pool = accountsPool();
    if (!pool)
    {
        throw Exception("psk_source is '" + source + "', but this node has no accounts database to read pre-shared keys from");
    }

    // The file's keys first, when this node serves one: a database row then replaces a line with
    // the same identity, and says so, because two records of one device that disagree is what an
    // operator has to know about.
    std::map<std::string, std::string> identities;
    if (source == "both" && !configuredFile.empty())
    {
        identities = SSLKeys::readPskIdentities(std::filesystem::path(configuredFile.c_str()));
    }

    ClusterStore store(pool);
    store.prunePskTombstones(pskTombstoneRetentionDays);
    for (const auto& key: store.pskIdentities())
    {
        if (identities.contains(key.m_identity.c_str()))
        {
            CERR("Pre-shared key '" << key.m_identity.c_str()
                 << "' is configured both in the key file and in the shared database; the database is used.");
        }
        identities[key.m_identity.c_str()] = decodePskHex(key.m_keyHex, key.m_identity);
    }

    {
        const WriteLock lock(m_mutex);
        m_pskIdentities = identities;
        m_pskCursor = store.pskCursor();
    }

    result.m_identities = std::move(identities);
    return result;
}

bool Settings::applyPskChanges()
{
    String  source;
    int64_t cursor = 0;
    {
        const ReadLock lock(m_mutex);
        source = m_connections.m_ssl_keys.m_psk_source.asString();
        cursor = m_pskCursor;
    }

    // A node serving a file, or nothing, has nothing to follow.
    if (source.empty() || source == "file")
    {
        return false;
    }

    const auto pool = accountsPool();
    if (!pool)
    {
        return false;
    }

    ClusterStore store(pool);
    const auto   nextCursor = store.pskCursor();

    // No cursor means this set was never read - a fresh start - and one older than the retention
    // means the tombstones that would describe the changes are gone. Both read the table whole.
    const auto   retentionCutoff = nextCursor - static_cast<int64_t>(pskTombstoneRetentionDays) * 24 * 60 * 60 * 1000;
    const auto   wholeTable = cursor == 0 || cursor < retentionCutoff;

    auto changes = wholeTable ? store.pskIdentities() : store.pskChangesSince(cursor);
    if (changes.empty() && !wholeTable)
    {
        const WriteLock lock(m_mutex);
        m_pskCursor = nextCursor;
        return false;
    }

    const WriteLock lock(m_mutex);
    auto            changed = false;

    if (wholeTable)
    {
        std::map<std::string, std::string> fresh;
        for (const auto& key: changes)
        {
            fresh[key.m_identity.c_str()] = decodePskHex(key.m_keyHex, key.m_identity);
        }
        changed = fresh != m_pskIdentities;
        m_pskIdentities = std::move(fresh);
    }
    else
    {
        for (const auto& change: changes)
        {
            const auto identity = change.m_identity.c_str();
            if (change.m_deleted || !change.m_enabled)
            {
                changed = m_pskIdentities.erase(identity) > 0 || changed;
            }
            else
            {
                auto& slot = m_pskIdentities[identity];
                const auto key = decodePskHex(change.m_keyHex, change.m_identity);
                if (slot != key)
                {
                    slot = key;
                    changed = true;
                }
            }
        }
    }

    m_pskCursor = nextCursor;
    return changed;
}

CSSLKeys Settings::sslKeysControl(const string& action, const CSSLKeys& sslKeys)
{
    if (action != "set")
    {
        const ReadLock lock(m_mutex);
        return m_connections.m_ssl_keys;
    }
    const WriteLock lock(m_mutex);

    if (action == "set")
    {
        const auto field = sslKeys.m_identity_field.asString();
        if (!field.empty() && field != "off" && field != "cn" && field != "san_uri" && field != "san_email")
        {
            throw Exception("Unknown client certificate identity field");
        }
        const auto tlsVersion = sslKeys.m_tls_version.asString();
        if (!tlsVersion.empty() && tlsVersion != "1.2" && tlsVersion != "1.3")
        {
            throw Exception("Unknown TLS version floor; accepted values are \"1.2\" and \"1.3\"");
        }
        if (((!field.empty() && field != "off") || !sslKeys.m_crlfile.asString().empty()) &&
            (sslKeys.m_verify_depth.asInteger() <= 0 || sslKeys.m_cafile.asString().empty()))
        {
            throw Exception("Certificate identity and CRL policies require a CA file and positive verify depth");
        }
        // The revocation automation is fetched at run time: a value that is not a supported URL or
        // source is refused here, with the same words the loader and --check-config use, so a
        // value accepted through this page is one the broker will actually attempt.
        validateOcspUrlValue(sslKeys.m_ocsp_responder_url.asString(), "ssl_keys.ocsp_responder_url");
        validateOcspUrlValue(sslKeys.m_ocsp_url.asString(), "ssl_keys.ocsp_url");
        validateCrlUrlValue(sslKeys.m_crl_url.asString(), "ssl_keys.crl_url");
        validateOcspRefreshSecondsValue(sslKeys.m_ocsp_refresh_seconds.asString(), "ssl_keys.ocsp_refresh_seconds");
        m_connections.m_ssl_keys = sslKeys;
        ++m_sslKeysRevision;
        saveConfigurationUnlocked();
    }

    return m_connections.m_ssl_keys;
}

void Settings::limitsControl(const string& action, CServerLimits& serverLimits, CQueueLimits& queueLimits)
{
    const WriteLock lock(m_mutex);

    if (action == "set")
    {
        const bool applyServerLimits = !m_server_limits.isNull();
        const bool applyQueueLimits = !m_queue_limits.isNull();

        // A field the caller left out is not a change, and must not become one. The two duplicate
        // policies are read as booleans, so an absent value would read as "off" and silently turn
        // both policies on - in memory, and, through the row below, on every later start. Filled
        // from what this node has before anything is written, so the row and the running state
        // cannot disagree.
        if (applyServerLimits)
        {
            if (serverLimits.m_allow_duplicate_messages.isNull())
            {
                serverLimits.m_allow_duplicate_messages = m_server_limits.m_allow_duplicate_messages;
            }
            if (serverLimits.m_allow_duplicate_clientids.isNull())
            {
                serverLimits.m_allow_duplicate_clientids = m_server_limits.m_allow_duplicate_clientids;
            }
            if (serverLimits.m_memory_limit.isNull())
            {
                serverLimits.m_memory_limit = m_server_limits.m_memory_limit;
            }
            if (serverLimits.m_global_max_clients.isNull())
            {
                serverLimits.m_global_max_clients = m_server_limits.m_global_max_clients;
            }
            if (serverLimits.m_global_max_connections.isNull())
            {
                serverLimits.m_global_max_connections = m_server_limits.m_global_max_connections;
            }
            if (serverLimits.m_persistent_client_expiration.isNull())
            {
                serverLimits.m_persistent_client_expiration = m_server_limits.m_persistent_client_expiration;
            }
            if (serverLimits.m_max_keepalive.isNull())
            {
                serverLimits.m_max_keepalive = m_server_limits.m_max_keepalive;
            }
            if (serverLimits.m_message_size_limit.isNull())
            {
                serverLimits.m_message_size_limit = m_server_limits.m_message_size_limit;
            }
            // The protocol policies follow the same rule: a caller that sends only the fields it
            // changed must not turn every other policy off by omission.
            if (serverLimits.m_upgrade_outgoing_qos.isNull())
            {
                serverLimits.m_upgrade_outgoing_qos = m_server_limits.m_upgrade_outgoing_qos;
            }
            if (serverLimits.m_max_qos.isNull())
            {
                serverLimits.m_max_qos = m_server_limits.m_max_qos;
            }
            if (serverLimits.m_queue_qos0_messages.isNull())
            {
                serverLimits.m_queue_qos0_messages = m_server_limits.m_queue_qos0_messages;
            }
            if (serverLimits.m_check_retain_source.isNull())
            {
                serverLimits.m_check_retain_source = m_server_limits.m_check_retain_source;
            }
            if (serverLimits.m_retain_expiry_interval.isNull())
            {
                serverLimits.m_retain_expiry_interval = m_server_limits.m_retain_expiry_interval;
            }
            if (serverLimits.m_use_username_as_clientid.isNull())
            {
                serverLimits.m_use_username_as_clientid = m_server_limits.m_use_username_as_clientid;
            }
            if (serverLimits.m_retain_available.isNull())
            {
                serverLimits.m_retain_available = m_server_limits.m_retain_available;
            }
            if (serverLimits.m_duplicate_action.isNull() || serverLimits.m_duplicate_action.asString().empty())
            {
                serverLimits.m_duplicate_action = m_server_limits.m_duplicate_action;
            }
            if (serverLimits.m_publish_rate_limit.isNull())
            {
                serverLimits.m_publish_rate_limit = m_server_limits.m_publish_rate_limit;
            }
            if (serverLimits.m_publish_rate_action.isNull() || serverLimits.m_publish_rate_action.asString().empty())
            {
                serverLimits.m_publish_rate_action = m_server_limits.m_publish_rate_action;
            }
        }

        // A queue limit the caller left out is unchanged, like the server limits above: a client
        // written before max_inflight_bytes existed must not silently clear it.
        if (applyQueueLimits && queueLimits.m_max_inflight_bytes.isNull())
        {
            queueLimits.m_max_inflight_bytes = m_queue_limits.m_max_inflight_bytes;
        }

        // Refuse what the next start would refuse before anything is written: the two rate-limit
        // fields are saved into the row as part of the protocol-policy JSON, and a bad value left
        // there would only fail the configuration save, after the row and the memory already hold
        // it. The file path repeats these checks in validateConfigurationValues().
        if (applyServerLimits)
        {
            const auto& limitNode = serverLimits.m_publish_rate_limit;
            if (!limitNode.isNull())
            {
                const auto limit = limitNode.asInteger();
                if (limit < 0 || limit > numeric_limits<int>::max())
                {
                    throw invalid_argument(
                        "The configuration key 'server_limits.publish_rate_limit' must be between 0 and " +
                        to_string(numeric_limits<int>::max()) + ".");
                }
            }
            const auto& rateAction = serverLimits.m_publish_rate_action;
            if (!rateAction.isNull() && !rateAction.asString().empty() && rateAction.asString() != "log" &&
                rateAction.asString() != "silent" && rateAction.asString() != "disconnect")
            {
                throw invalid_argument(
                    "The configuration key 'server_limits.publish_rate_action' must be 'log', 'silent' or 'disconnect'.");
            }
        }

        // The row first, and the configuration only if it was written: a database that refuses the
        // change must leave the running node on the limits it had, not on a memory state the next
        // start will not reproduce.
        if (applyServerLimits || applyQueueLimits)
        {
            saveLimitsToNodeRow(applyServerLimits ? &serverLimits : nullptr,
                                applyQueueLimits ? &queueLimits : nullptr);
        }

        if (applyServerLimits)
        {
            m_server_limits = serverLimits;
        }
        if (applyQueueLimits)
        {
            m_queue_limits = queueLimits;
        }
        saveConfigurationUnlocked();
    }
    else if (action == "get")
    {
        serverLimits = m_server_limits;
        queueLimits = m_queue_limits;
    }
}

void Settings::saveLimitsToNodeRow(const CServerLimits* serverLimits, const CQueueLimits* queueLimits)
{
    if (!m_accountsPool || m_configurationPath.empty())
    {
        return;
    }

    const auto nodeId = cluster::NodeIdentity::load(
        filesystem::path(m_configurationPath).replace_filename(cluster::NodeIdentity::FileName));
    if (nodeId.empty())
    {
        return;
    }

    ClusterStore store(m_accountsPool);
    if (!store.isLocalSettingsDatabase())
    {
        // A SQLite node is one machine's configuration, and the file is where it lives.
        return;
    }

    const auto row = store.node(nodeId);
    if (!row)
    {
        return;
    }

    auto updated = *row;

    // Only the sections being changed: a section the configuration file does not carry keeps
    // whatever the row already holds, and writes nothing over it.
    if (queueLimits)
    {
        updated.m_queueMaxSize = static_cast<int>(queueLimits->m_max_size.asInteger());
        updated.m_queueMaxInflight = static_cast<int>(queueLimits->m_max_inflight_messages.asInteger());
        updated.m_queueMaxInflightBytes = static_cast<int64_t>(queueLimits->m_max_inflight_bytes.isNull() ? 0 : queueLimits->m_max_inflight_bytes.asInteger());
        updated.m_queueMaxBytes = static_cast<int64_t>(queueLimits->m_max_bytes.isNull() ? 0 : queueLimits->m_max_bytes.asInteger());
    }
    if (serverLimits)
    {
        updated.m_sendThreads = threadCountFrom(serverLimits->m_send_threads.asString());
        updated.m_receiveThreads = threadCountFrom(serverLimits->m_receive_threads.asString());
        updated.m_deliveryThreads = threadCountFrom(serverLimits->m_delivery_threads.asString());
        updated.m_maxTopicAlias = static_cast<int>(serverLimits->m_max_topic_alias.asInteger());
        updated.m_maxPacketSize = static_cast<int64_t>(serverLimits->m_max_packet_size.isNull() ? 0 : serverLimits->m_max_packet_size.asInteger());
        updated.m_messageSizeLimit = static_cast<int64_t>(serverLimits->m_message_size_limit.isNull() ? 0 : serverLimits->m_message_size_limit.asInteger());
        updated.m_memoryLimit = static_cast<int64_t>(serverLimits->m_memory_limit.isNull() ? 0 : serverLimits->m_memory_limit.asInteger());
        updated.m_globalMaxClients = static_cast<int64_t>(serverLimits->m_global_max_clients.isNull() ? 0 : serverLimits->m_global_max_clients.asInteger());
        updated.m_globalMaxConnections = static_cast<int64_t>(serverLimits->m_global_max_connections.isNull() ? 0 : serverLimits->m_global_max_connections.asInteger());
        updated.m_persistentClientExpiration = static_cast<int64_t>(serverLimits->m_persistent_client_expiration.isNull() ? 0 : serverLimits->m_persistent_client_expiration.asInteger());
        updated.m_maxKeepAlive = static_cast<int64_t>(serverLimits->m_max_keepalive.isNull() ? 0 : serverLimits->m_max_keepalive.asInteger());
        updated.m_allowDuplicateMessages =
            serverLimits->m_allow_duplicate_messages.isNull() ||
            serverLimits->m_allow_duplicate_messages.asBool();
        updated.m_allowDuplicateClientIds =
            serverLimits->m_allow_duplicate_clientids.isNull() ||
            serverLimits->m_allow_duplicate_clientids.asBool();
        updated.m_protocolPolicy = protocolPolicyJson(*serverLimits);
    }

    store.updateNode(updated);
}

void Settings::saveLoggingToNodeRow(const CLogging& logging)
{
    if (!m_accountsPool || m_configurationPath.empty())
    {
        return;
    }

    const auto nodeId = cluster::NodeIdentity::load(
        filesystem::path(m_configurationPath).replace_filename(cluster::NodeIdentity::FileName));
    if (nodeId.empty())
    {
        return;
    }

    ClusterStore store(m_accountsPool);
    if (!store.isLocalSettingsDatabase())
    {
        return;
    }

    const auto row = store.node(nodeId);
    if (!row)
    {
        return;
    }

    // Only this column: the row is written by several paths, and each says what it owns.
    store.updateLogging(nodeId, logging.isNull() ? std::nullopt : std::optional<String>(logging.toString(true, false)));
}

void Settings::saveAlertsToNodeRow()
{
    // The configuration database is the only store for the alert rules: a node without it refuses
    // the save with what is missing rather than accepting rules that no start would read back.
    if (!m_accountsPool)
    {
        throw Exception("The alert rules cannot be saved: no configuration database is open for this "
                        "node (authentication.database_uri).");
    }
    if (m_configurationPath.empty())
    {
        throw Exception("The alert rules cannot be saved: the configuration has no file path, so "
                        "the node identity (xmq_node.id) that keys its xmq_node row is not known.");
    }
    const auto identityPath = filesystem::path(m_configurationPath).replace_filename(cluster::NodeIdentity::FileName);
    const auto nodeId = cluster::NodeIdentity::load(identityPath);
    if (nodeId.empty())
    {
        throw Exception("The alert rules cannot be saved: " + identityPath.string() +
                        " is missing or holds no node identity.");
    }

    ClusterStore store(m_accountsPool);
    const auto row = store.node(nodeId);
    if (!row)
    {
        throw Exception("The alert rules cannot be saved: xmq_node has no row for this node (" +
                        String(nodeId) + ").");
    }

    auto updated = *row;
    updated.m_alerts = alertsJson(m_alerts);
    store.updateNode(updated);
}

void Settings::loggingControl(const std::string& action, CLogging& logging)
{
    const WriteLock lock(m_mutex);

    if (action == "set")
    {
        if (!logging.isNull())
        {
            // An older caller sends only the levels. Keep the format it did not mention rather
            // than writing the section without one.
            if (logging.m_format.isNull())
            {
                logging.m_format = m_logging.m_format;
            }
            else
            {
                const auto format = logging.m_format.asString().toLowerCase();
                if (format != "text" && format != "json")
                {
                    throw invalid_argument("The log format should be 'text' or 'json'.");
                }
                logging.m_format = format;
            }

            // The row first, so a database that refuses the change leaves the node on the logging
            // it had rather than on a memory state the next start will not reproduce.
            saveLoggingToNodeRow(logging);
            m_logging = logging;
            saveConfigurationUnlocked();
        }
    }
    else if (action == "get")
    {
        logging = m_logging;
    }
}

CWebService Settings::serviceControl(const std::string& action, const CWebService& webService)
{
    const WriteLock lock(m_mutex);

    if (action == "set")
    {
        if (!webService.isNull())
        {
            // Only what the caller actually sent. A page that edits one field sends that field
            // alone, and taking the element whole would blank the rest - including the
            // certificate paths, which would drop the interface to plain HTTP at the next start.
            if (!webService.m_listener_port.isNull())
            {
                m_web_service.m_listener_port = webService.m_listener_port.asInteger();
            }
            if (!webService.m_encrypted.isNull())
            {
                m_web_service.m_encrypted = webService.m_encrypted.asBool();
            }
            if (!webService.m_certfile.asString().empty())
            {
                m_web_service.m_certfile = webService.m_certfile.asString();
            }
            if (!webService.m_keyfile.asString().empty())
            {
                m_web_service.m_keyfile = webService.m_keyfile.asString();
            }
            if (!webService.m_whitelist.isNull())
            {
                const auto whitelist = webService.m_whitelist.asString();
                if (!IpWhitelist::isValid(whitelist))
                {
                    throw invalid_argument("The interface IP white list is not valid. Enter comma-separated "
                                           "IPv4 addresses, each with an optional /prefix, or leave it empty to allow anyone.");
                }
                m_web_service.m_whitelist = whitelist;
            }
            saveWebServiceToNodeRow();
            saveConfigurationUnlocked();
        }
    }
    return m_web_service;
}

namespace {

constexpr auto mqttProtocol = "MQTT";
constexpr auto mqttSslProtocol = "MQTT+SSL";
constexpr auto defaultRedisPort = 6379;
constexpr auto defaultListenerThreads = 4;
constexpr auto lowestUsablePort = 1024;
constexpr auto highestPort = 65535;

/**
 * @brief Read the configuration template.
 *
 * The text is left as it stands, placeholders and all: what is built from it goes back through
 * the normal load path, which is where ${ProgramCerts} and its like are resolved. Resolving them
 * here would write absolute paths into a configuration that is meant to stay portable.
 *
 * The template is edited as a document rather than through the generated configuration classes.
 * Loading into those and writing them out again is not lossless - an absent optional element with
 * an enumerated type comes back as an empty string, which then fails its own restriction - and a
 * template is exactly the file that should survive being read and written unchanged.
 *
 * @param templateFile      Template to read.
 * @param document          Receives the parsed template.
 */
void loadConfigurationTemplate(const filesystem::path& templateFile, xdoc::Document& document)
{
    error_code errorCode;
    if (!filesystem::exists(templateFile, errorCode))
    {
        throw Exception("The configuration template is missing: " + templateFile.string());
    }

    Buffer templateText;
    templateText.loadFromFile(templateFile);
    document.load(String(templateText));
}

/**
 * @brief A section of the configuration, created empty when the template has no such section.
 */
xdoc::SNode section(const xdoc::SNode& parent, const char* name)
{
    if (auto node = parent->findFirst(name, xdoc::SearchMode::ImmediateChild))
    {
        return node;
    }
    return parent->pushNode(name, xdoc::Node::Type::Object);
}

/**
 * @brief The listener serving a protocol, added when the template defines none.
 *
 * A template without an encrypted listener is unusual but not broken, and the setup screen asks
 * for both ports either way - so the missing one is created rather than silently ignored.
 *
 * @param listeners     Listener array from the template.
 * @param protocol      "MQTT" or "MQTT+SSL".
 * @return the listener to give the port to.
 */
xdoc::SNode listenerFor(const xdoc::SNode& listeners, const char* protocol)
{
    for (const auto& listener: listeners->nodes())
    {
        if (listener->getString("protocol") == protocol)
        {
            return listener;
        }
    }

    const auto listener = listeners->pushNode("listener", xdoc::Node::Type::Object);
    listener->set("name", String(protocol) == mqttProtocol ? "Not Encrypted" : "Encrypted");
    listener->set("protocol", String(protocol));
    listener->set("bind_ip", String("0.0.0.0"));
    listener->set("threads", defaultListenerThreads);
    // The same defaults the template's own listeners carry: a setup that creates a listener here
    // rather than finding it in the template must not produce one that reads the PROXY header off
    // the wire, refuses a client over a protocol version this broker serves, or names a client that
    // arrives without one in a way the interface cannot recognise.
    listener->set("proxy_protocol", String("none"));
    listener->set("protocol_versions", String("3,4,5"));
    listener->set("auto_id_prefix", String("auto-"));
    listener->set("enable", true);
    return listener;
}

/**
 * @brief The port a protocol is served on in the template, or 0 when it defines no such listener.
 */
int templatePort(const xdoc::SNode& listeners, const char* protocol)
{
    for (const auto& listener: listeners->nodes())
    {
        if (listener->getString("protocol") == protocol)
        {
            return static_cast<int>(listener->getInteger("port"));
        }
    }
    return 0;
}

/**
 * @brief Split "host:port" into its parts.
 *
 * Parsed here rather than with Host, which resolves what it is given: a configuration naming a
 * machine that is not up, or not reachable from here, should still show its address.
 *
 * @param address       Address to split; the port may be absent.
 * @param port          Receives the port, left as the caller set it when the address carries none.
 * @return the host name, or empty when the address names none.
 */
String splitHostPort(const String& address, int& port)
{
    if (const auto portStart = address.rfind(':');
        portStart != String::npos)
    {
        if (const auto portNumber = String(address.substr(portStart + 1)).toInt();
            portNumber > 0)
        {
            port = portNumber;
        }
        return address.substr(0, portStart);
    }
    return address;
}

/**
 * @brief Split a Redis URI into the connection fields the setup screen shows.
 *
 * @param redisUri      URI as the configuration writes it, e.g. "redis://localhost:6379".
 * @param host          Receives the host name, or empty when the URI names none.
 * @param port          Receives the port, defaulted when the URI carries none.
 * @param database      Receives the Redis database number, defaulted to zero.
 */
void splitRedisUri(const String& redisUri, String& host, int& port, int& database)
{
    host = "";
    port = defaultRedisPort;
    database = 0;

    String address = redisUri;
    if (const auto schemeEnd = address.find("://");
        schemeEnd != String::npos)
    {
        address = address.substr(schemeEnd + 3);
    }
    // Split credentials away before parsing the host. The username is provided separately below;
    // the password is deliberately never returned to the setup screen.
    if (const auto credentialsEnd = address.rfind('@');
        credentialsEnd != String::npos)
    {
        address = address.substr(credentialsEnd + 1);
    }
    if (const auto pathStart = address.find('/');
        pathStart != String::npos)
    {
        const auto databaseText = address.substr(pathStart + 1);
        if (!databaseText.empty() && databaseText.size() <= 5 &&
            all_of(databaseText.begin(), databaseText.end(), [](const char c) { return isdigit(static_cast<unsigned char>(c)); }))
        {
            database = stoi(databaseText);
        }
        address = address.substr(0, pathStart);
    }

    host = splitHostPort(address, port);
}

String decodePersistenceCredential(const String& value);

struct PersistenceAddress
{
    String type = "redis";
    String host;
    int    port = defaultRedisPort;
    String database;
    String username;
};

/// Parses a persistence URI into the fields the setup screen edits.
PersistenceAddress splitPersistenceUri(const String& uri)
{
    PersistenceAddress result;
    String            address = uri;
    if (const auto schemeEnd = address.find("://"); schemeEnd != String::npos)
    {
        string scheme = address.substr(0, schemeEnd);
        std::transform(scheme.begin(), scheme.end(), scheme.begin(),
                       [](const unsigned char c) { return static_cast<char>(std::tolower(c)); });
        if (scheme == "sqlite") scheme = "sqlite3";
        result.type = scheme;
        address = address.substr(schemeEnd + 3);
    }
    if (result.type == "postgresql") result.port = 5432;
    else if (result.type == "mysql") result.port = 3306;
    else if (result.type == "sqlite3") result.port = 0;
    else result.port = defaultRedisPort;

    // Credentials sit before the last '@' and before the path.
    String credentials;
    const auto pathStart = address.find('/');
    const auto authorityEnd = pathStart == String::npos ? address.length() : pathStart;
    if (const auto at = address.rfind('@', authorityEnd); at != String::npos)
    {
        credentials = address.substr(0, at);
        address = address.substr(at + 1);
    }
    if (!credentials.empty())
    {
        const auto colon = credentials.find(':');
        if (colon == String::npos)
        {
            result.username = decodePersistenceCredential(credentials);
        }
        else
        {
            result.username = decodePersistenceCredential(credentials.substr(0, colon));
        }
    }

    String path;
    if (const auto slash = address.find('/'); slash != String::npos)
    {
        path = address.substr(slash);
        address = address.substr(0, slash);
    }
    if (result.type == "sqlite3")
    {
        String filePath = path;
        if (filePath.starts_with("//")) filePath = filePath.substr(1);
        if (!address.empty() && address != "localhost") filePath = path;
        result.database = decodePersistenceCredential(filePath);
        return result;
    }
    result.host = splitHostPort(address, result.port);
    if (result.type == "redis")
    {
        int database = 0;
        const auto databaseText = path.starts_with("/") ? path.substr(1) : path;
        if (!databaseText.empty() &&
            all_of(databaseText.begin(), databaseText.end(), [](const unsigned char c) { return isdigit(c); }))
        {
            database = stoi(String(databaseText).c_str());
        }
        result.database = String(to_string(database).c_str());
    }
    else
    {
        result.database = decodePersistenceCredential(path.starts_with("/") ? path.substr(1) : path);
    }
    return result;
}

/**
 * @brief The selected persistence database type, defaulting to Redis for older setup clients.
 */
String persistenceTypeOf(const CInitialSetup& setup)
{
    if (!setup.m_persistence_database_type.isNull())
    {
        const auto value = String(setup.m_persistence_database_type.asString()).trim().toLowerCase();
        if (!value.empty())
        {
            if (value == "sqlite") return "sqlite3";
            if (value == "postgres") return "postgresql";
            if (value == "mariadb") return "mysql";
            return value;
        }
    }
    return "redis";
}

bool persistenceEnabledOf(const CInitialSetup& setup);

String persistenceModeOf(const CInitialSetup& setup)
{
    if (!setup.m_persistence_mode.isNull())
    {
        const auto value = String(setup.m_persistence_mode.asString()).trim().toLowerCase();
        if (!value.empty())
        {
            return value;
        }
    }
    return persistenceEnabledOf(setup) ? "persistent" : "none";
}

String persistenceDatabaseOf(const CInitialSetup& setup)
{
    if (!setup.m_persistence_database.isNull() && !setup.m_persistence_database.asString().empty())
    {
        return String(setup.m_persistence_database.asString()).trim();
    }
    if (persistenceTypeOf(setup) == "redis")
    {
        return String(to_string(setup.m_redis_database.asInteger()).c_str());
    }
    return {};
}

bool persistenceEnabledOf(const CInitialSetup& setup)
{
    const auto type = persistenceTypeOf(setup);
    if (type == "sqlite3")
    {
        return !persistenceDatabaseOf(setup).empty();
    }
    return !String(setup.m_redis_host.asString()).trim().empty();
}

String encodePersistenceCredential(const String& value)
{
    String encoded;
    static const char* hex = "0123456789ABCDEF";
    for (const auto c: string(value))
    {
        if (isalnum(static_cast<unsigned char>(c)) || c == '-' || c == '_' || c == '.' || c == '~')
        {
            encoded += c;
        }
        else
        {
            encoded += '%';
            encoded += hex[(static_cast<unsigned char>(c) >> 4) & 0xF];
            encoded += hex[static_cast<unsigned char>(c) & 0xF];
        }
    }
    return encoded;
}

String decodePersistenceCredential(const String& value)
{
    std::string decoded;
    const auto text = string(value);
    for (size_t i = 0; i < text.size(); ++i)
    {
        if (text[i] == '%' && i + 2 < text.size())
        {
            const auto hexValue = [](const char c) -> int
            {
                if (c >= '0' && c <= '9') return c - '0';
                if (c >= 'a' && c <= 'f') return c - 'a' + 10;
                if (c >= 'A' && c <= 'F') return c - 'A' + 10;
                return -1;
            };
            const int hi = hexValue(text[i + 1]), lo = hexValue(text[i + 2]);
            if (hi >= 0 && lo >= 0)
            {
                decoded += static_cast<char>((hi << 4) | lo);
                i += 2;
                continue;
            }
        }
        decoded += text[i];
    }
    return String(decoded.c_str());
}

/**
 * @brief The address other machines reach this node at, as the setup gives it.
 *
 * Empty means this machine's own name: right for a single server, and the thing to correct on
 * anything that other nodes connect to.
 *
 * @param setup         Settings the setup screen sent.
 * @return the address, never empty.
 */
String nodeHostOf(const CInitialSetup& setup)
{
    const auto nodeHost = String(setup.m_node_host.asString()).trim();
    return nodeHost.empty() ? thisHostName() : nodeHost;
}

/**
 * @brief Reject settings that would produce a server that cannot start.
 *
 * Checked before anything is written: a configuration replaced by an unusable one leaves the
 * server refusing to start with the settings it was replacing gone.
 */
void checkInitialSetup(const CInitialSetup& setup)
{
    const auto persistenceType = persistenceTypeOf(setup);
    const auto persistenceDatabase = persistenceDatabaseOf(setup);
    const auto persistenceMode = persistenceModeOf(setup);
    if (persistenceMode != "none" && persistenceMode != "persistent" && persistenceMode != "durable")
    {
        throw Exception("Persistence mode '" + persistenceMode +
                        "' is not supported; use none, persistent or durable.");
    }
    const auto persistenceEnabled = persistenceMode != "none";
    if (persistenceEnabled && !persistenceEnabledOf(setup))
    {
        throw Exception(persistenceType == "sqlite3"
                            ? "Enter the SQLite persistence database name."
                            : "Enter the persistence database host.");
    }
    if (persistenceMode == "durable" && persistenceType != "redis")
    {
        throw Exception("Durable persistence requires Redis; select Redis as the database type or use persistent mode.");
    }
    if (persistenceEnabled && persistenceType == "redis" &&
        !setup.m_redis_username.asString().empty() && setup.m_redis_password.asString().empty())
    {
        throw Exception("Enter a Redis password with the username, or leave both credentials empty.");
    }
    if (persistenceEnabled && persistenceType != "redis" && persistenceType != "postgresql" &&
        persistenceType != "mysql" && persistenceType != "sqlite3")
    {
        throw Exception("Persistence database type '" + persistenceType +
                        "' is not supported; use redis, postgresql, mysql or sqlite3.");
    }
    if (setup.m_admin_password.asString().empty())
    {
        throw Exception("The administrator password is required.");
    }
    PasswordHash::refuseIfWeak(setup.m_admin_password.asString());
    if (setup.m_cluster_password.asString().empty())
    {
        throw Exception("The cluster password is required.");
    }
    PasswordHash::refuseIfWeak(setup.m_cluster_password.asString());

    const auto checkPort = [](const String& name, const int port)
    {
        if (port < lowestUsablePort || port > highestPort)
        {
            throw Exception(name + " must be between " + to_string(lowestUsablePort) + " and " +
                            to_string(highestPort) + ".");
        }
    };

    const auto mqttPort = setup.m_mqtt_port.asInteger();
    const auto mqttSslPort = setup.m_mqtt_ssl_port.asInteger();
    const auto webServicePort = setup.m_web_service_port.asInteger();

    checkPort("The MQTT port", mqttPort);
    checkPort("The MQTT+SSL port", mqttSslPort);
    checkPort("The web interface port", webServicePort);

    if (mqttPort == mqttSslPort || mqttPort == webServicePort || mqttSslPort == webServicePort)
    {
        throw Exception("The MQTT, MQTT+SSL, and web interface ports must all differ.");
    }

    if (persistenceEnabled && persistenceType != "sqlite3" &&
        (setup.m_redis_port.asInteger() < 1 || setup.m_redis_port.asInteger() > highestPort))
    {
        throw Exception("The persistence database port must be between 1 and " + to_string(highestPort) + ".");
    }
    if (persistenceEnabled && persistenceType == "redis")
    {
        const auto text = string(persistenceDatabase);
        if (text.empty() || text.size() > 2 ||
            !all_of(text.begin(), text.end(), [](const unsigned char c) { return isdigit(c); }) ||
            stoi(text) > 15)
        {
            throw Exception("Choose a Redis database number between 0 and 15.");
        }
    }
    if (persistenceEnabled && (persistenceType == "postgresql" || persistenceType == "mysql" || persistenceType == "sqlite3"))
    {
        static const std::regex namePattern(R"(^[\w_]+$)");
        if (!std::regex_match(string(persistenceDatabase), namePattern))
        {
            throw Exception("The persistence database name must contain only letters, digits or underscores.");
        }
    }

    // The accounts database, for users and cluster configuration. Empty means the default
    // SQLite, which is always reachable. A given URI means a shared database that must respond.
    const auto databaseUri = String(setup.m_database_uri.asString()).trim();
    if (!databaseUri.empty() && persistenceMode == "none")
    {
        throw Exception("A shared accounts database needs persistence storage: select persistent or durable persistence mode.");
    }

    // The ports are asked for separately and appended to this, so a host that carries one of its
    // own would produce an address with two. Said plainly rather than quietly stripped: someone
    // who typed a port meant something by it.
    if (const auto nodeHost = String(setup.m_node_host.asString()).trim();
        !nodeHost.empty())
    {
        if (nodeHost.find(':') != String::npos)
        {
            throw Exception("The node address must be a host name or address without a port: the "
                "ports are set above.");
        }
        if (nodeHost.find_first_of(" \t/") != String::npos)
        {
            throw Exception("The node address must be a host name or address, with nothing else "
                "in it.");
        }
    }
}

} // namespace

pair<filesystem::path, filesystem::path> Settings::nodeKeyFiles()
{
    const auto directory = DirectoryNames::certsDirectory();
    return {directory / "node.crt", directory / "node.key"};
}

filesystem::path Settings::peerCertificatesDirectory()
{
    return DirectoryNames::certsDirectory() / "peers";
}

filesystem::path Settings::peerCertificateAuthority(const String& peerName)
{
    const filesystem::path filename(string(peerName) + ".crt");
    if (!peerName.empty() && filename == filename.filename())
    {
        const auto peer = peerCertificatesDirectory() / filename;
        if (filesystem::is_regular_file(peer)) return peer;
    }
    return buildPeerCertificateBundle();
}

filesystem::path Settings::buildPeerCertificateBundle()
{
    const auto directory = peerCertificatesDirectory();

    error_code errorCode;
    if (!filesystem::exists(directory, errorCode))
    {
        return {};
    }

    Buffer bundle;
    for (const auto& entry: filesystem::directory_iterator(directory, errorCode))
    {
        if (!entry.is_regular_file() || entry.path().extension() != ".crt")
        {
            continue;
        }

        Buffer certificate;
        certificate.loadFromFile(entry.path());
        bundle.append(certificate);

        // Certificates concatenated without a separating newline read as one damaged block, and
        // OpenSSL stops at the first thing it cannot parse rather than saying so.
        if (bundle.size() > 0 && bundle.data()[bundle.size() - 1] != '\n')
        {
            bundle.append("\n", 1);
        }
    }

    if (bundle.empty())
    {
        return {};
    }

    // Named after what it holds. SPTK caches an SSL context by the names of its files and looks
    // at the files again only once a second, so a bundle rewritten under the same name could
    // still be checked against the certificates it held before - a peer just removed from the
    // trusted ones trusted a while longer. A new name is a new context, at once.
    const auto contentHash = std::hash<string_view>{}(string_view(bundle.c_str(), bundle.size()));
    const auto bundleName = format("peers-{:016x}.crt", contentHash);
    const auto bundleFile = DirectoryNames::certsDirectory() / bundleName;
    if (!filesystem::exists(bundleFile, errorCode))
    {
        bundle.saveToFile(bundleFile);
    }

    // Bundles of earlier trust sets are of no further use: a context already made from one has
    // read it.
    for (const auto& entry: filesystem::directory_iterator(DirectoryNames::certsDirectory(), errorCode))
    {
        const auto name = entry.path().filename().string();
        if (name != bundleName && name.starts_with("peers") && entry.path().extension() == ".crt")
        {
            filesystem::remove(entry.path(), errorCode);
        }
    }
    return bundleFile;
}

String Settings::nodeHostName() const
{
    const ReadLock lock(m_mutex);

    int        port = 0;
    const auto host = splitHostPort(m_cluster.m_this_node.m_host_port.asString(), port);

    // Whatever the configuration says is deliberate, including "localhost": a server that is only
    // ever reached from its own machine is a real arrangement, not a mistake to correct here.
    return host.empty() ? thisHostName() : host;
}

String Settings::cloneNodes(const filesystem::path& sourceFile, unsigned count)
{
    if (count == 0 || count > 65535) throw Exception("Node count must be between 1 and 65535.");
    const auto requested = DirectoryNames::resolveConfigurationFile(sourceFile);
    const auto oldDirectory = requested.parent_path();
    const auto parent = oldDirectory.parent_path();
    const auto first = parent / "xmq1";
    if ((oldDirectory.filename() != "xmq" && oldDirectory.filename() != "xmq1") ||
        requested.filename() != "xmq_server.conf" || filesystem::is_symlink(oldDirectory) ||
        filesystem::is_symlink(first))
    {
        throw Exception("The source must be xmq or xmq1 in a real configuration directory.");
    }
    const bool moveOriginal = !filesystem::is_regular_file(first / "xmq_server.conf");
    const auto source = moveOriginal ? requested : first / "xmq_server.conf";
    if (!filesystem::is_regular_file(source) || (moveOriginal && oldDirectory == first))
    {
        throw Exception("Source configuration is missing: " + source.string());
    }
    vector<unsigned> missing;
    for (unsigned index = 1; index <= count; ++index)
    {
        const auto destination = parent / ("xmq" + to_string(index));
        if (filesystem::is_regular_file(destination / "xmq_server.conf")) continue;
        if (filesystem::exists(destination))
        {
            throw Exception("Destination directory exists without a configuration: " + destination.string());
        }
        if (index > 1) missing.push_back(index);
    }
    if (!moveOriginal && missing.empty()) return "All requested configurations already exist; nothing changed.";
    Buffer content;
    content.loadFromFile(source);
    xdoc::Document configuration;
    configuration.load(content);
    CServerConfiguration settings;
    settings.load(configuration.root());
    int mqtt = 0, tls = 0;
    for (const auto& listener: settings.m_connections.m_listener)
    {
        const auto protocol = listener.m_protocol.asString();
        // A clone is a copy of the node on another port: a listener with no port has none to
        // offset, and a node served only on a Unix-domain socket cannot be cloned this way. Named
        // rather than left to fail below with "invalid or overlapping port ranges", which says
        // nothing about the listener that caused it.
        if (listener.m_port.asInteger() <= 0 && (listener.m_enable.isNull() || listener.m_enable.asBool()))
        {
            throw Exception("Bulk cloning requires listeners with TCP ports; listener '" +
                            listener.m_name.asString() + "' listens on a socket path, which no clone "
                            "can offset. Remove it before cloning, or clone the node by hand.");
        }
        if (protocol == "MQTT" && !mqtt) mqtt = static_cast<int>(listener.m_port.asInteger());
        else if (protocol == "MQTT+SSL" && !tls) tls = static_cast<int>(listener.m_port.asInteger());
        else if (listener.m_enable.isNull() || listener.m_enable.asBool())
        {
            throw Exception("Bulk cloning requires one MQTT and one MQTT+SSL listener, without additional enabled listeners.");
        }
    }
    const auto web = settings.m_web_service.m_listener_port.asInteger();
    set<int64_t> ports;
    for (unsigned index = 1; index <= count; ++index)
        for (const auto base: {int64_t(mqtt), int64_t(tls), int64_t(web)})
        {
            const auto port = base + index - 1;
            if (base < 1024 || port > 65535 || !ports.insert(port).second)
            {
                throw Exception("The requested node count creates invalid or overlapping port ranges.");
            }
        }
    int ignoredPort = 0;
    const auto host = splitHostPort(settings.m_cluster.m_this_node.m_host_port.asString(), ignoredPort);
    const auto name = settings.m_cluster.m_this_node.m_node_name.asString();
    if (host.empty() || host.find_first_of(" \t\r\n/\\:") != String::npos || name.empty())
    {
        throw Exception("The source must have a usable node name and advertised host.");
    }

    // Rebase only path-valued strings, not arbitrary substrings in passwords or URLs.
    // The original UUID, certificates and database move intact with their directory.
    vector<pair<filesystem::path, Buffer>> originals;
    vector<pair<filesystem::path, Buffer>> rewritten;
    const auto rebase = [&](const auto& self, const xdoc::SNode& node) -> void
    {
        if (node->type() == xdoc::Node::Type::Text)
        {
            const string value(node->getString());
            for (const auto& [from, to]: vector<pair<string, string>> {
                    {oldDirectory.string(), first.string()},
                    {oldDirectory.generic_string(), first.generic_string()},
                    {string(DirectoryNames::sqliteUri(oldDirectory)), string(DirectoryNames::sqliteUri(first))}})
                if (value == from || (value.starts_with(from) && value.size() > from.size() &&
                    (value[from.size()] == '/' || value[from.size()] == '\\')))
                {
                    node->set(to + value.substr(from.size()));
                    break;
                }
            if (node->getString() == value)
            {
                // A path written with one separator and read back with the other - on
                // Windows a native path joined with a "/" literal is exactly that - matches
                // neither spelling above. Compare and rewrite in the generic form instead;
                // Windows accepts forward slashes in every path it is handed here.
                string        normalized = value;
                for (auto& symbol: normalized)
                    if (symbol == '\\') symbol = '/';
                const string from = oldDirectory.generic_string();
                const string to = first.generic_string();
                if (normalized == from ||
                    (normalized.starts_with(from) && normalized.size() > from.size() && normalized[from.size()] == '/'))
                {
                    node->set(to + normalized.substr(from.size()));
                }
            }
        }
        for (const auto& child: node->nodes()) self(self, child);
    };
    if (moveOriginal) for (const auto& entry: filesystem::recursive_directory_iterator(oldDirectory))
    {
        const auto filename = entry.path().filename().string();
        if (!(filename.ends_with(".conf") || filename == "xmq_server.conf.template" ||
              filename == "xmq_server.conf.lastgood")) continue;
        if (entry.is_symlink()) throw Exception("Cannot relocate a symlinked configuration: " + entry.path().string());
        if (!entry.is_regular_file()) continue;
        Buffer original;
        original.loadFromFile(entry.path());
        xdoc::Document document;
        document.load(original);
        rebase(rebase, document.root());
        Buffer changed;
        document.exportTo(xdoc::DataFormat::JSON, changed, true);
        const auto relative = filesystem::relative(entry.path(), oldDirectory);
        originals.emplace_back(relative, original);
        rewritten.emplace_back(relative, changed);
    }
    if (moveOriginal) filesystem::rename(oldDirectory, first);
    vector<unsigned> created;
    try
    {
        for (const auto& [relative, changed]: rewritten) changed.saveToFile(first / relative);
        for (const auto index: missing)
        {
            CNodeSettings node;
            node.m_node_name = name + "-" + to_string(index);
            node.m_node_host = host;
            node.m_mqtt_port = static_cast<int64_t>(mqtt) + index - 1;
            node.m_mqtt_ssl_port = static_cast<int64_t>(tls) + index - 1;
            node.m_web_service_port = static_cast<int64_t>(web) + index - 1;
            const auto result = cloneNode(first / "xmq_server.conf", parent / ("xmq" + to_string(index)) / "xmq_server.conf", node);
            COUT(result);
            created.push_back(index);
        }
    }
    catch (...)
    {
        const auto failure = current_exception();
        // Only directories successfully created by this batch are removed.
        for (const auto index: created)
            filesystem::remove_all(parent / ("xmq" + to_string(index)));
        if (moveOriginal)
        {
            for (const auto& [relative, original]: originals) original.saveToFile(first / relative);
            filesystem::rename(first, oldDirectory);
        }
        rethrow_exception(failure);
    }
    return "Created " + to_string(created.size()) + " clone(s); existing configurations were preserved. "
           "The original is at " + first.string() + ". No servers were started.";
}

String Settings::cloneNode(const filesystem::path& sourceFile,
                           const filesystem::path& destinationFile,
                           const CNodeSettings& node)
{
    const auto source = DirectoryNames::resolveConfigurationFile(sourceFile);
    const auto destination = DirectoryNames::resolveConfigurationFile(destinationFile);
    const auto directory = destination.parent_path();
    const auto name = String(node.m_node_name.asString()).trim();
    const auto host = String(node.m_node_host.asString()).trim();
    if (name.empty() || host.empty() || host.find_first_of(" \t\r\n/\\:") != String::npos)
    {
        throw Exception("A node name and a host without a port are required.");
    }
    const auto mqtt = node.m_mqtt_port.asInteger();
    const auto tls = node.m_mqtt_ssl_port.asInteger();
    const auto web = node.m_web_service_port.asInteger();
    for (const auto value: {mqtt, tls, web})
        if (value < 1024 || value > 65535)
        {
            throw Exception("Clone ports must be between 1024 and 65535.");
        }
    if (mqtt == tls || mqtt == web || tls == web)
    {
        throw Exception("Clone ports must be different.");
    }
    if (!filesystem::is_regular_file(source))
    {
        throw Exception("Source configuration does not exist: " + source.string());
    }
    if (filesystem::exists(directory))
    {
        throw Exception("The clone requires a new configuration directory: " + directory.string());
    }

    // Read the file as a document: loading Settings could register the source in SQL,
    // migrate its users or rewrite it. None of those belongs to cloning.
    xdoc::Document document;
    Buffer content;
    content.loadFromFile(source);
    document.load(content);
    const auto root = document.root();
    CServerConfiguration validation;
    try
    {
        validation.load(root);
    }
    catch (const Exception&)
    {
        // A database-backed node keeps its listeners and web port in xmq_node, so its file is a
        // bootstrap stub. Read the node the way the broker does and clone the complete settings.
        Settings sourceSettings;
        sourceSettings.loadConfiguration(source);
        Buffer full;
        sourceSettings.saveFullConfigurationUnlocked(full);
        document.load(String(full.c_str(), full.bytes()));
    }
    const auto authentication = section(root, "authentication");
    String databaseUri = authentication->getString("database_uri");
    const bool localAccounts = databaseUri.empty() || databaseUri.toLowerCase().starts_with("sqlite");
    const auto newDatabase = directory / "xmq_users.db";
    const auto newDatabaseUri = DirectoryNames::sqliteUri(newDatabase);
    if (localAccounts)
    {
        authentication->set("database_uri", newDatabaseUri);
    }
    else
        authentication->remove("users");
    const auto cluster = section(root, "cluster");
    cluster->set("enabled", false);
    cluster->remove("nodes");
    cluster->remove("password");
    const auto identity = section(cluster, "this_node");
    identity->set("node_name", name);
    identity->set("host_port", host + ":" + to_string(tls));
    identity->set("encrypted", true);
    const auto connections = section(root, "connections");
    auto listeners = connections->findFirst("listener", xdoc::SearchMode::ImmediateChild);
    if (!listeners) listeners = connections->pushNode("listener", xdoc::Node::Type::Array);
    for (const auto& listener: listeners->nodes())
    {
        const auto protocol = listener->getString("protocol");
        if (protocol == mqttProtocol) listener->set("port", mqtt);
        else if (protocol == mqttSslProtocol) listener->set("port", tls);
        else if (listener->getBoolean("enable"))
        {
            throw Exception("Clone requires explicit configuration of additional listener protocols.");
        }
    }
    listenerFor(listeners, mqttProtocol)->set("port", mqtt);
    listenerFor(listeners, mqttSslProtocol)->set("port", tls);
    const auto cert = directory / "certs" / "node.crt";
    const auto key = directory / "certs" / "node.key";
    const auto keys = section(connections, "ssl_keys");
    keys->set("certfile", cert.string());
    keys->set("keyfile", key.string());
    // The source's trust bundle includes its identity and is not the clone's trust store.
    keys->remove("cafile");
    const auto webService = section(root, "web_service");
    webService->set("listener_port", web);
    webService->set("certfile", cert.string());
    webService->set("keyfile", key.string());
    section(root, "logging")->set("log_to", (directory / "xmq_server.log").string());
    section(root, "persistence")->set("clean_start", false);

    // Reserve the destination before writing anything. A failed clone removes only the
    // directory this invocation created; an existing node is never overwritten.
    filesystem::create_directories(directory.parent_path());
    if (!filesystem::create_directory(directory))
    {
        throw Exception("The clone directory already exists: " + directory.string());
    }
    try
    {
        filesystem::permissions(directory, filesystem::perms::owner_all,
                                filesystem::perm_options::replace);
        const auto copyFile = [&](const filesystem::path& from, const filesystem::path& to)
        {
            filesystem::copy_file(from, to);
            restrictToOwnerAndGroup(to);
        };
        if (localAccounts)
        {
            const auto oldDatabase = source.parent_path() / "xmq_users.db";
            if (!databaseUri.empty() || filesystem::is_regular_file(oldDatabase))
            {
                if (databaseUri.empty()) databaseUri = DirectoryNames::sqliteUri(oldDatabase);
                // SQLite's snapshot includes WAL contents; copying a live .db file does not.
                DatabaseConnectionPool pool(databaseUri, 1);
                const AutoDatabaseConnection connection(pool);
                Query snapshot(connection.connection(), "VACUUM INTO :destination");
                snapshot.param("destination") = newDatabase.string();
                snapshot.exec();
                restrictToOwnerAndGroup(newDatabase);
            }
            else if (filesystem::is_regular_file(source.parent_path() / "xmq_users.conf"))
            {
                copyFile(source.parent_path() / "xmq_users.conf", directory / "xmq_users.conf");
            }
        }
        // Extension settings travel with the node, but an explicit local account DB must
        // point to the snapshot. Libraries remain at their installed locations.
        const auto copyExtension = [&](const filesystem::path& from, const filesystem::path& to)
        {
            xdoc::Document extension;
            Buffer input;
            input.loadFromFile(from);
            extension.load(input);
            for (const auto& item: extension.root()->nodes("extensions"))
                if (localAccounts && item->getString("name") == "user-database")
                {
                    const auto settings = section(item, "settings");
                    settings->remove("database");
                    settings->remove("database_uri");
                }
            Buffer output;
            extension.exportTo(xdoc::DataFormat::JSON, output, true);
            output.saveToFile(to);
            restrictToOwnerAndGroup(to);
        };
        const auto extensions = source.parent_path() / "xmq_extensions.conf";
        if (filesystem::is_regular_file(extensions))
        {
            copyExtension(extensions, directory / extensions.filename());
        }
        const auto fragments = source.parent_path() / "xmq_extensions.d";
        if (filesystem::is_directory(fragments))
        {
            filesystem::create_directory(directory / fragments.filename());
            for (const auto& entry: filesystem::directory_iterator(fragments))
                if (entry.is_regular_file() && entry.path().extension() == ".conf")
                {
                    copyExtension(entry.path(), directory / fragments.filename() / entry.path().filename());
                }
        }
        const auto templateFile = source.parent_path() / "xmq_server.conf.template";
        if (filesystem::is_regular_file(templateFile))
        {
            copyFile(templateFile, directory / templateFile.filename());
        }
        const auto uuid = cluster::NodeIdentity::load(directory / cluster::NodeIdentity::FileName);
        restrictToOwnerAndGroup(directory / cluster::NodeIdentity::FileName);
        String description;
        SelfSignedCertificate::reissue(cert, key, host, description);
        Buffer output;
        document.exportTo(xdoc::DataFormat::JSON, output, true);
        output.saveToFile(destination);
        restrictToOwnerAndGroup(destination);
        return "Created standalone node '" + name + "' (" + uuid + ") at " + destination.string();
    }
    catch (...)
    {
        error_code ignored;
        filesystem::remove_all(directory, ignored);
        throw;
    }
}

filesystem::path Settings::configurationTemplatePath()
{
    return DirectoryNames::confDirectory() / "xmq_server.conf.template";
}

void Settings::loadBootstrapTemplate(const filesystem::path& templateFile, xdoc::Document& document) const
{
    loadConfigurationTemplate(templateFile, document);
    if (!m_configurationInDatabase)
    {
        return;
    }

    // The live file is a bootstrap stub: the sections that live in xmq_node are left out of it.
    // Fill only what the template does not say, so an operator who edits the template still wins.
    Buffer full;
    saveFullConfigurationUnlocked(full);
    xdoc::Document running;
    running.load(String(full.c_str(), full.bytes()));
    const auto mergeMissing = [](const xdoc::SNode& into, const xdoc::SNode& from)
    {
        for (const auto& child: from->nodes())
        {
            if (into->findFirst(child->getName(), xdoc::SearchMode::ImmediateChild))
            {
                continue;
            }
            // A template spelling the storage key with the legacy alias still wins over the
            // canonical spelling in the running configuration; merging both would create the one
            // configuration that is refused (both persistence.uri and persistence.redis_uri).
            const auto& name = child->getName();
            if ((name == "uri" && into->findFirst("redis_uri", xdoc::SearchMode::ImmediateChild)) ||
                (name == "redis_uri" && into->findFirst("uri", xdoc::SearchMode::ImmediateChild)) ||
                (name == "max_storage_connections" &&
                 into->findFirst("max_redis_connections", xdoc::SearchMode::ImmediateChild)) ||
                (name == "max_redis_connections" &&
                 into->findFirst("max_storage_connections", xdoc::SearchMode::ImmediateChild)))
            {
                continue;
            }
            into->pushNode(child);
        }
    };
    mergeMissing(document.root(), running.root());
    for (const auto& section: document.root()->nodes())
    {
        if (const auto from = running.root()->findFirst(section->getName(), xdoc::SearchMode::ImmediateChild))
        {
            mergeMissing(section, from);
        }
    }
}

CInitialSetup Settings::initialSetup(const filesystem::path& templateFile) const
{
    xdoc::Document document;
    loadBootstrapTemplate(templateFile, document);

    const auto root = document.root();
    const auto listeners = section(root, "connections")->findFirst("listener", xdoc::SearchMode::ImmediateChild);

    // The address is offered only when the template actually turns persistence on. It always
    // carries one - "redis://localhost:6379" - and the shipped template has persistence off, so
    // reading the address regardless offered "localhost" on a page where an address means "switch
    // persistence on". Anyone who accepted the defaults and pressed Submit got a broker configured
    // against a Redis that is not there: it falls back to memory and says so in the log, which is
    // not where someone setting a server up is looking.
    //
    // The port is still offered, so that typing a host is all it takes to turn persistence on.
    const auto persistence = section(root, "persistence");
    const auto configuredUri = [&persistence]() -> String
    {
        if (const auto uri = persistence->findFirst("uri", xdoc::SearchMode::ImmediateChild); uri)
        {
            return uri->getString();
        }
        return persistence->getString("redis_uri");
    };
    auto address = splitPersistenceUri(configuredUri());
    if (!persistence->getBoolean("enabled"))
    {
        address.host.clear();
        address.username.clear();
        if (address.type != "redis")
        {
            address.database.clear();
        }
        else if (address.database.empty())
        {
            address.database = "0";
        }
    }

    CInitialSetup setup;
    setup.m_node_name = thisHostName();
    setup.m_mqtt_port = listeners ? templatePort(listeners, mqttProtocol) : 0;
    setup.m_mqtt_ssl_port = listeners ? templatePort(listeners, mqttSslProtocol) : 0;
    setup.m_web_service_port = static_cast<int>(section(root, "web_service")->getInteger("listener_port"));
    setup.m_redis_host = address.host;
    setup.m_redis_port = address.port;
    setup.m_redis_database = address.type == "redis" ? address.database.toInt() : 0;
    setup.m_redis_username = address.username;
    setup.m_redis_password.clear();
    setup.m_persistence_mode = !persistence->getBoolean("enabled")
                                  ? "none"
                                  : (persistence->getBoolean("ack_after_store") ? "durable" : "persistent");
    setup.m_persistence_database_type = address.type;
    setup.m_persistence_database = address.database;
    setup.m_database_uri = section(root, "authentication")->getString("database_uri");

    return setup;
}

void Settings::applyInitialSetup(const CInitialSetup& setup, const filesystem::path& templateFile)
{
    checkInitialSetup(setup);

    // Setting up another node against shared accounts must not reset everybody's
    // passwords. Verify the supplied credentials before changing any local settings.
    bool existingSharedAccounts = false;
    bool initializeSharedPasswords = false;
    const auto setupUri = setup.m_database_uri.asString();
    if (!setupUri.empty() && !setupUri.toLowerCase().starts_with("sqlite"))
    {
        auto pool = make_shared<DatabaseConnectionPool>(setupUri, 2);
        UserStore store(pool);
        store.createSchema();
        existingSharedAccounts = !store.users().empty();
        if (existingSharedAccounts)
        {
            initializeSharedPasswords = store.checkSetupPasswords(
                setup.m_admin_password.asString(), setup.m_cluster_password.asString());
        }
    }

    const WriteLock lock(m_mutex);

    xdoc::Document document;
    loadBootstrapTemplate(templateFile, document);

    const auto root = document.root();

    const auto connections = section(root, "connections");
    auto       listeners = connections->findFirst("listener", xdoc::SearchMode::ImmediateChild);
    if (!listeners)
    {
        listeners = connections->pushNode("listener", xdoc::Node::Type::Array);
    }
    listenerFor(listeners, mqttProtocol)->set("port", setup.m_mqtt_port.asInteger());
    listenerFor(listeners, mqttSslProtocol)->set("port", setup.m_mqtt_ssl_port.asInteger());

    section(root, "web_service")->set("listener_port", setup.m_web_service_port.asInteger());

    // The node's own cluster entry has to agree with both the TLS listener port and the
    // address other nodes are told to reach this one at. Taken from the setup rather than from the
    // template, which only ever says "localhost" - an address that resolves on every machine and
    // reaches the wrong server on all but one of them.
    const auto thisNode = section(section(root, "cluster"), "this_node");
    thisNode->set("node_name", setup.m_node_name.asString());
    const auto nodeHost = nodeHostOf(setup);
    thisNode->set("host_port", nodeHost + ":" + to_string(setup.m_mqtt_ssl_port.asInteger()));
    thisNode->set("encrypted", true);

    // No persistence address means memory storage, which is a working configuration rather
    // than a broken one. An explicit mode none disables it regardless of hidden fields.
    const auto persistence = section(root, "persistence");
    const auto persistenceMode = persistenceModeOf(setup);
    persistence->remove("redis_uri");
    if (persistenceMode == "none")
    {
        persistence->set("enabled", false);
        persistence->set("ack_after_store", false);
    }
    else
    {
        const auto type = persistenceTypeOf(setup);
        const auto database = persistenceDatabaseOf(setup);
        const String password = setup.m_redis_password.asString();
        String username = setup.m_redis_username.asString();
        String uri;
        if (type == "redis")
        {
            if (username.empty() && !password.empty()) username = "default";
            const String credentials = username.empty() && password.empty() ? String() :
                String(encodeRedisCredential(username)) + ":" + encodeRedisCredential(password) + "@";
            uri = "redis://" + credentials + String(setup.m_redis_host.asString()) + ":" +
                  to_string(setup.m_redis_port.asInteger()) + "/" + database;
        }
        else if (type == "sqlite3")
        {
            uri = "sqlite3://localhost/" + database;
        }
        else
        {
            const String credentials = username.empty() && password.empty() ? String() :
                encodePersistenceCredential(username) + ":" + encodePersistenceCredential(password) + "@";
            uri = type + "://" + credentials + String(setup.m_redis_host.asString()) + ":" +
                  to_string(setup.m_redis_port.asInteger()) + "/" + database;
        }
        persistence->set("uri", uri);
        persistence->set("enabled", true);
        const bool durable = persistenceMode == "durable";
        persistence->set("ack_after_store", durable);
        if (durable)
        {
            persistence->set("clean_start", false);
            persistence->set("max_queued_writes", 0);
        }
    }

    // A shared accounts database registers a node for discovery, not cluster admission.
    // Start cluster on the first node or Join cluster enables membership.
    section(root, "cluster")->set("enabled", false);
    section(root, "cluster")->remove("password");
    const auto setupDatabaseUri = setup.m_database_uri.asString();
    if (!setupDatabaseUri.empty())
    {
        section(root, "authentication")->set("database_uri", setupDatabaseUri);
        // The shared database is also the one the cluster's settings live in, and the file keeps
        // its address at the root, where a start reads it first.
        root->set("database_uri", setupDatabaseUri);
    }

    // A certificate of this installation's own, made out to the address just given. Issued here
    // rather than left to the next start for two reasons: this is the only moment the address is
    // known - a certificate written at startup can only name the machine - and it is the moment
    // an installation is being made distinct from every other one, which a certificate shipped
    // with the package is not.
    const auto [certificateFile, privateKeyFile] = nodeKeyFiles();
    String     certificateDescription;
    SelfSignedCertificate::reissue(certificateFile, privateKeyFile, nodeHost, certificateDescription);

    const auto webService = section(root, "web_service");
    webService->set("certfile", certificateFile.string());
    webService->set("keyfile", privateKeyFile.string());

    const auto brokerKeys = section(connections, "ssl_keys");
    brokerKeys->set("certfile", certificateFile.string());
    brokerKeys->set("keyfile", privateKeyFile.string());

    Buffer newConfiguration;
    document.exportTo(xdoc::DataFormat::JSON, newConfiguration, true);

    // Through the normal load path, so the new configuration is subject to exactly the checks a
    // configuration read at startup is - and is rejected here, while the old one is still on
    // disk, rather than at the next start.
    loadConfigurationUnlocked(newConfiguration);

    // The ports the setup asked for, in memory: the listeners may have been read back from this
    // node's row, and the setup is the newer of the two - the row is written from this below.
    setListenerPort(mqttProtocol, static_cast<int>(setup.m_mqtt_port.asInteger()));
    setListenerPort(mqttSslProtocol, static_cast<int>(setup.m_mqtt_ssl_port.asInteger()));

    // A new or local accounts store is initialised with the supplied passwords. Existing
    // shared accounts belong to all nodes and must survive another node's setup unchanged.
    if (!existingSharedAccounts)
    {
        resetUsersUnlocked(setup.m_admin_password.asString(), setup.m_cluster_password.asString());
    }
    if (m_accountsPool)
    {
        UserStore store(m_accountsPool);
        if (initializeSharedPasswords)
        {
            store.initializeSetupPasswords(setup.m_admin_password.asString(), setup.m_cluster_password.asString(),
                                          passwordIterationsUnlocked());
            const auto [defaultGroup, administratorsGroup] = store.createStandardGroups();
            const auto admin = store.findUser("admin");
            store.addUserToGroup(admin->m_id, defaultGroup);
            store.addUserToGroup(admin->m_id, administratorsGroup);
            store.addUserToGroup(store.findUser("cluster")->m_id, defaultGroup);
            m_userManager.reload();
        }
        store.setClusterSecret(setup.m_cluster_password.asString());
        m_cluster.m_password = "";
    }

    // Explicit setup replaces this node's settings, including an older SQL row read by load.
    // SQL discovery must not turn a freshly initialised node back into a cluster member.
    m_cluster.m_enabled = false;
    m_cluster.m_this_node.m_node_name = setup.m_node_name.asString();
    m_cluster.m_this_node.m_host_port = nodeHost + ":" + to_string(setup.m_mqtt_ssl_port.asInteger());
    const String configuredUri = persistence->findFirst("uri", xdoc::SearchMode::ImmediateChild)
                                     ? persistence->getString("uri")
                                     : persistence->getString("redis_uri");
    m_persistence.m_enabled = persistence->getBoolean("enabled");
    m_persistence.m_uri = configuredUri;
    m_persistence.m_redis_uri = configuredUri;
    if (m_accountsPool && !m_configurationPath.empty())
    {
        ClusterStore store(m_accountsPool);
        if (store.isClusterDatabase())
        {
            const auto id = cluster::NodeIdentity::load(filesystem::path(m_configurationPath).replace_filename(cluster::NodeIdentity::FileName));
            if (auto row = store.node(id))
            {
                row->m_name = m_cluster.m_this_node.m_node_name.asString();
                row->m_hostPort = m_cluster.m_this_node.m_host_port.asString();
                row->m_redisUri = m_persistence.m_redis_uri.asString();
                row->m_listeners = listenersJson(m_connections);
                row->m_webPort = static_cast<int>(m_web_service.m_listener_port.asInteger());
                row->m_webEncrypted = m_web_service.m_encrypted.isNull() || m_web_service.m_encrypted.asBool();
                row->m_webWhitelist = m_web_service.m_whitelist.asString();
                row->m_persistEnabled = m_persistence.m_enabled.asBool();
                row->m_persistAckAfterStore = m_persistence.m_ack_after_store.asBool();
                row->m_persistCleanStart = m_persistence.m_clean_start.asBool();
                row->m_persistMaxRedisConnections = static_cast<int>(m_persistence.m_max_redis_connections.asInteger());
                row->m_persistMaxQueuedWrites = static_cast<int>(m_persistence.m_max_queued_writes.asInteger());
                row->m_bridges = bridgesJson(*this);
                row->m_clusterEnabled = false;
                row->m_state = "Standalone";
                row->m_lastError = "";
                store.updateNode(*row);
                m_clusterConfigurationError = "";
            }
        }
    }

    // Written unconditionally: loadConfigurationUnlocked() saves only what it had to correct,
    // and here the whole file is the change.
    saveConfigurationUnlocked();
}

CNodeSettings Settings::nodeSettings(const bool hideSecrets) const
{
    const ReadLock lock(m_mutex);
    CNodeSettings values;
    values.m_node_name = m_cluster.m_this_node.m_node_name;
    int port = 0;
    values.m_node_host = splitHostPort(m_cluster.m_this_node.m_host_port.asString(), port);
    if (values.m_node_host.asString().empty()) values.m_node_host = thisHostName();
    values.m_mqtt_port = 1883;
    values.m_mqtt_ssl_port = 8883;
    bool tcp = false, tls = false;
    for (const auto& listener: m_connections.m_listener)
    {
        // Only a port names the node's address here; a Unix-domain listener has none, and would
        // otherwise leave the MQTT port field empty on the setup page.
        if (!tcp && listener.m_protocol.asString() == "MQTT" && listener.m_port.asInteger() > 0)
        {
            values.m_mqtt_port = listener.m_port;
            tcp = true;
        }
        if (!tls && listener.m_protocol.asString() == "MQTT+SSL" && listener.m_port.asInteger() > 0)
        {
            values.m_mqtt_ssl_port = listener.m_port;
            tls = true;
        }
    }
    values.m_web_service_port = m_web_service.m_listener_port;
    const string redis = m_persistence.m_enabled.asBool() ? m_persistence.m_redis_uri.asString() : "";
    const string database = userDatabaseUriUnlocked();
    values.m_redis_uri = hideSecrets ? UriSecret::hidden(redis) : redis;
    values.m_database_uri = hideSecrets ? UriSecret::hidden(database) : database;
    values.m_cluster_enabled = m_cluster.m_enabled.asBool();
    values.m_clean_start = m_persistence.m_clean_start.asBool();
    values.m_persistence_mode = !m_persistence.m_enabled.asBool()
                                    ? "none"
                                    : (m_persistence.m_ack_after_store.asBool() ? "durable" : "persistent");
    return values;
}

pair<bool, String> Settings::nodeSettingsStatus() const
{
    const ReadLock lock(m_mutex);
    return {m_nodeSettingsPending, m_nodeSettingsMessage};
}

void Settings::nodeSettingsStatus(const bool pending, const String& message)
{
    const WriteLock lock(m_mutex);
    m_nodeSettingsPending = pending;
    m_nodeSettingsMessage = message;
}

CPrometheusSettings Settings::prometheusSettings() const
{
    constexpr auto defaultPort = 9184;
    constexpr auto defaultBindAddress = "0.0.0.0";

    const ReadLock lock(m_mutex);

    CPrometheusSettings values;
    values.m_enabled = !m_prometheus.isNull() && !m_prometheus.m_enabled.isNull() &&
                       m_prometheus.m_enabled.asBool();
    values.m_bind_ip = !m_prometheus.isNull() && !m_prometheus.m_bind_ip.isNull() &&
                               !m_prometheus.m_bind_ip.asString().empty()
                           ? m_prometheus.m_bind_ip
                           : String(defaultBindAddress);
    values.m_port = !m_prometheus.isNull() && !m_prometheus.m_port.isNull()
                        ? m_prometheus.m_port.asInteger()
                        : defaultPort;
    values.m_username = !m_prometheus.isNull() && !m_prometheus.m_username.isNull()
                            ? m_prometheus.m_username
                            : String();
    // Never the verifier: the interface only has to know whether one is set.
    values.m_password = !m_prometheus.isNull() && !m_prometheus.m_password.isNull() &&
                                !m_prometheus.m_password.asString().empty()
                            ? String("*****")
                            : String();
    return values;
}

void Settings::setPrometheusSettings(const CPrometheusSettings& values)
{
    const WriteLock lock(m_mutex);

    const CPrometheus previous = m_prometheus;
    m_prometheus.m_enabled = values.m_enabled.asBool();
    m_prometheus.m_bind_ip = values.m_bind_ip.asString();
    m_prometheus.m_port = values.m_port.asInteger();

    const String username = values.m_username.asString();
    const String password = values.m_password.asString();
    m_prometheus.m_username = username;
    if (username.empty())
    {
        // No username is the documented way to have no authentication, and leaving a verifier
        // behind would be a secret nobody can use and nobody remembers setting.
        m_prometheus.m_password = "";
    }
    else if (password == "*****")
    {
        // The mask means "unchanged"; the verifier already in place stays.
    }
    else if (password.empty())
    {
        m_prometheus.m_password = "";
    }
    else
    {
        m_prometheus.m_password = PasswordHash::hash(password.c_str());
    }

    if (!m_prometheus.m_username.asString().empty() && m_prometheus.m_password.asString().empty())
    {
        m_prometheus = previous;
        throw std::invalid_argument("A Prometheus username requires a password.");
    }

    // Written here rather than left to the next start: the endpoint is edited from the interface,
    // and a setting that works until the process ends is not a setting. A write that fails leaves
    // memory as it was, rather than describing a file that still says something else.
    try
    {
        saveConfigurationUnlocked();
    }
    catch (...)
    {
        m_prometheus = previous;
        throw;
    }
}

COtlpSettings Settings::otlpSettings(const bool hideSecrets) const
{
    const ReadLock lock(m_mutex);

    COtlpSettings values;
    values.m_enabled = !m_otlp.isNull() && !m_otlp.m_enabled.isNull() && m_otlp.m_enabled.asBool();
    values.m_endpoint = !m_otlp.isNull() && !m_otlp.m_endpoint.isNull()
                            ? m_otlp.m_endpoint
                            : String();
    values.m_interval_seconds = !m_otlp.isNull() && !m_otlp.m_interval_seconds.isNull()
                                    ? m_otlp.m_interval_seconds.asInteger()
                                    : 60;
    values.m_username = !m_otlp.isNull() && !m_otlp.m_username.isNull()
                            ? m_otlp.m_username
                            : String();
    // The password is sent with every push, so it is kept as text; the mask only says that one
    // is set, never what it is. An internal rollback asks for the stored text instead.
    values.m_password = !m_otlp.isNull() && !m_otlp.m_password.isNull() &&
                                !m_otlp.m_password.asString().empty()
                            ? (hideSecrets ? String("*****") : m_otlp.m_password)
                            : String();
    values.m_logs_enabled = !m_otlp.isNull() && !m_otlp.m_logs_enabled.isNull() &&
                            m_otlp.m_logs_enabled.asBool();
    values.m_log_min_priority = !m_otlp.isNull() && !m_otlp.m_log_min_priority.isNull()
                                    ? m_otlp.m_log_min_priority
                                    : String("info");
    values.m_ca_file = !m_otlp.isNull() && !m_otlp.m_ca_file.isNull()
                           ? m_otlp.m_ca_file
                           : String();
    return values;
}

void Settings::setOtlpSettings(const COtlpSettings& values)
{
    const WriteLock lock(m_mutex);

    const COtlp previous = m_otlp;
    m_otlp.m_enabled = values.m_enabled.asBool();
    m_otlp.m_endpoint = values.m_endpoint.asString();
    m_otlp.m_interval_seconds = values.m_interval_seconds.asInteger();
    m_otlp.m_username = values.m_username.asString();
    m_otlp.m_logs_enabled = values.m_logs_enabled.asBool();
    m_otlp.m_log_min_priority = values.m_log_min_priority.asString();
    m_otlp.m_ca_file = values.m_ca_file.asString();

    const String password = values.m_password.asString();
    if (m_otlp.m_username.asString().empty())
    {
        // No username is the documented way to have no authentication; a password left behind
        // would be a secret nobody can use and nobody remembers setting.
        m_otlp.m_password = "";
    }
    else if (password == "*****")
    {
        // The mask means "unchanged"; the text already in place stays.
    }
    else
    {
        m_otlp.m_password = password;
    }

    if (m_otlp.m_username.asString().empty() && !password.empty() && password != "*****")
    {
        m_otlp = previous;
        throw std::invalid_argument("An OTLP password requires a username.");
    }
    if (!m_otlp.m_username.asString().empty() && m_otlp.m_password.asString().empty())
    {
        m_otlp = previous;
        throw std::invalid_argument("An OTLP username requires a password.");
    }

    const auto interval = m_otlp.m_interval_seconds.asInteger();
    if (interval < 5 || interval > 86400)
    {
        m_otlp = previous;
        throw std::invalid_argument("The OTLP interval should be between 5 and 86400 seconds.");
    }

    // Written here rather than left to the next start, for the reason the Prometheus settings
    // give: a setting that works until the process ends is not a setting.
    try
    {
        saveConfigurationUnlocked();
    }
    catch (...)
    {
        m_otlp = previous;
        throw;
    }
}

namespace {
std::string trimmedPath(const sptk::String& value)
{
    const std::string text(value.c_str());
    const auto first = text.find_first_not_of(" \t\r\n");
    if (first == std::string::npos)
    {
        return {};
    }
    const auto last = text.find_last_not_of(" \t\r\n");
    return text.substr(first, last - first + 1);
}
} // namespace

bool Settings::auditEnabled() const
{
    const ReadLock lock(m_mutex);
    return m_audit.m_enabled.isNull() || m_audit.m_enabled.asBool();
}

int Settings::auditKeepDays() const
{
    const ReadLock lock(m_mutex);
    return m_audit.m_keep_days.isNull() ? 0 : static_cast<int>(m_audit.m_keep_days.asInteger());
}

std::filesystem::path Settings::resolveAuditPath(const std::string& configured)
{
    if (configured.empty())
    {
        return DirectoryNames::logsDirectory() / "audit.log";
    }
    const std::filesystem::path path(configured);
    if (!path.has_parent_path())
    {
        return DirectoryNames::logsDirectory() / (path.filename().empty() ? std::filesystem::path("audit.log") : path.filename());
    }
    return path;
}

std::filesystem::path Settings::auditFilePath() const
{
    const ReadLock lock(m_mutex);
    return resolveAuditPath(m_audit.m_path.isNull() ? std::string() : trimmedPath(m_audit.m_path.asString()));
}

CAudit Settings::auditSettings() const
{
    const ReadLock lock(m_mutex);
    CAudit values;
    values.m_enabled = m_audit.m_enabled.isNull() || m_audit.m_enabled.asBool();
    const auto path = m_audit.m_path.isNull() ? std::string() : trimmedPath(m_audit.m_path.asString());
    values.m_path = path.empty() ? String("audit.log") : String(path.c_str());
    values.m_keep_days = m_audit.m_keep_days.isNull() ? 0 : static_cast<int>(m_audit.m_keep_days.asInteger());
    return values;
}

void Settings::setAuditSettings(const CAudit& values)
{
    const WriteLock lock(m_mutex);

    const bool enabled = values.m_enabled.isNull() || values.m_enabled.asBool();
    const auto keepDays = values.m_keep_days.isNull() ? 0 : static_cast<int>(values.m_keep_days.asInteger());
    if (keepDays < 0)
    {
        throw std::invalid_argument("The configuration key 'audit.keep_days' should not be negative.");
    }
    const auto path = values.m_path.isNull() ? std::string() : trimmedPath(values.m_path.asString());
    if (path.find('\0') != std::string::npos)
    {
        throw std::invalid_argument("The configuration key 'audit.path' cannot contain a NUL character.");
    }
    if (!path.empty() && (path.ends_with("/") || path.ends_with("\\")))
    {
        throw std::invalid_argument("The configuration key 'audit.path' should name a file, not a directory.");
    }
    const auto effectivePath = path.empty() ? std::string("audit.log") : path;
    error_code errorCode;
    if (filesystem::is_directory(resolveAuditPath(effectivePath), errorCode))
    {
        throw std::invalid_argument("The configuration key 'audit.path' names a directory: " +
                                    resolveAuditPath(effectivePath).string());
    }

    const CAudit previous = m_audit;
    m_audit.m_enabled = enabled;
    m_audit.m_path = effectivePath.c_str();
    m_audit.m_keep_days = keepDays;
    try
    {
        saveConfigurationUnlocked();
    }
    catch (...)
    {
        m_audit = previous;
        throw;
    }
}

void Settings::validateSparkplugSettings(const CSparkplug& sparkplug)
{
    if (!sparkplug.m_invalid_action.isNull())
    {
        const std::string action = sparkplug.m_invalid_action.asString().trim().c_str();
        if (!action.empty() && action != "log" && action != "reject" && action != "drop")
        {
            throw std::invalid_argument("The configuration key 'sparkplug.invalid_action' must be "
                                        "'log', 'reject' or 'drop', got '" + action + "'.");
        }
    }
    if (sparkplug.m_namespace.isNull())
    {
        return;
    }
    const std::string raw(sparkplug.m_namespace.asString().c_str());
    const auto first = raw.find_first_not_of(" \t\r\n");
    const auto last = raw.find_last_not_of(" \t\r\n");
    const std::string value = first == std::string::npos ? std::string() : raw.substr(first, last - first + 1);
    if (value.empty())
    {
        throw std::invalid_argument("The configuration key 'sparkplug.namespace' must not be empty.");
    }
    if (value.find_first_of("/+#") != std::string::npos ||
        value.find('\0') != std::string::npos ||
        value.find_first_of(" \t\r\n") != std::string::npos)
    {
        throw std::invalid_argument("The configuration key 'sparkplug.namespace' must be a single MQTT topic level "
                                    "without '/', '+', '#' or whitespace: '" + value + "'.");
    }
}

CSparkplug Settings::sparkplugSettings() const
{
    const ReadLock lock(m_mutex);
    CSparkplug values;
    values.m_enabled = !m_sparkplug.m_enabled.isNull() && m_sparkplug.m_enabled.asBool();
    const std::string raw = m_sparkplug.m_namespace.isNull() ? std::string() : std::string(m_sparkplug.m_namespace.asString().c_str());
    const auto first = raw.find_first_not_of(" \t\r\n");
    const auto last = raw.find_last_not_of(" \t\r\n");
    const std::string ns = first == std::string::npos ? std::string() : raw.substr(first, last - first + 1);
    values.m_namespace = (ns.empty() ? std::string("spBv1.0") : ns).c_str();
    values.m_rewrite_ndeath_timestamp = !m_sparkplug.m_rewrite_ndeath_timestamp.isNull() &&
                                        m_sparkplug.m_rewrite_ndeath_timestamp.asBool();
    values.m_validate_payloads = !m_sparkplug.m_validate_payloads.isNull() && m_sparkplug.m_validate_payloads.asBool();
    std::string invalidAction = m_sparkplug.m_invalid_action.isNull()
                                    ? std::string("log")
                                    : std::string(m_sparkplug.m_invalid_action.asString().trim().c_str());
    if (invalidAction.empty())
        invalidAction = "log";
    values.m_invalid_action = invalidAction.c_str();
    values.m_publish_json = !m_sparkplug.m_publish_json.isNull() && m_sparkplug.m_publish_json.asBool();
    values.m_fanout_metrics = !m_sparkplug.m_fanout_metrics.isNull() && m_sparkplug.m_fanout_metrics.asBool();
    return values;
}

void Settings::setSparkplugSettings(const CSparkplug& values)
{
    const WriteLock lock(m_mutex);
    CSparkplug normalized;
    normalized.m_enabled = !values.m_enabled.isNull() && values.m_enabled.asBool();
    normalized.m_rewrite_ndeath_timestamp = !values.m_rewrite_ndeath_timestamp.isNull() &&
                                           values.m_rewrite_ndeath_timestamp.asBool();
    normalized.m_validate_payloads = !values.m_validate_payloads.isNull() && values.m_validate_payloads.asBool();
    std::string invalidAction = values.m_invalid_action.isNull()
                                    ? std::string("log")
                                    : std::string(values.m_invalid_action.asString().trim().c_str());
    normalized.m_invalid_action = (invalidAction.empty() ? std::string("log") : invalidAction).c_str();
    normalized.m_publish_json = !values.m_publish_json.isNull() && values.m_publish_json.asBool();
    normalized.m_fanout_metrics = !values.m_fanout_metrics.isNull() && values.m_fanout_metrics.asBool();
    std::string ns = values.m_namespace.isNull() ? std::string() : std::string(values.m_namespace.asString().c_str());
    const auto first = ns.find_first_not_of(" \t\r\n");
    const auto last = ns.find_last_not_of(" \t\r\n");
    ns = first == std::string::npos ? std::string() : ns.substr(first, last - first + 1);
    normalized.m_namespace = (ns.empty() ? std::string("spBv1.0") : ns).c_str();
    validateSparkplugSettings(normalized);

    const CSparkplug previous = m_sparkplug;
    m_sparkplug = normalized;
    try
    {
        saveConfigurationUnlocked();
    }
    catch (...)
    {
        m_sparkplug = previous;
        throw;
    }
}

void Settings::validateMqttAddonsSettings(const CMqttAddons& values)
{
    (void) parseMqttAddonsConfig(values);
}

CMqttAddons Settings::mqttAddonsSettings() const
{
    const ReadLock lock(m_mutex);
    CMqttAddons values = m_mqtt_addons;
    values.m_expired_enabled = !values.m_expired_enabled.isNull() && values.m_expired_enabled.asBool();
    values.m_dropped_enabled = !values.m_dropped_enabled.isNull() && values.m_dropped_enabled.asBool();
    values.m_dead_enabled = !values.m_dead_enabled.isNull() && values.m_dead_enabled.asBool();
    values.m_client_lifecycle_enabled = !values.m_client_lifecycle_enabled.isNull() && values.m_client_lifecycle_enabled.asBool();
    if (values.m_lifecycle_identifier.isNull() || values.m_lifecycle_identifier.asString().trim().empty())
    {
        values.m_lifecycle_identifier = "client-id";
    }
    if (values.m_client_groups.isNull())
    {
        values.m_client_groups = "";
    }
    if (values.m_declared_shared_subscriptions.isNull())
    {
        values.m_declared_shared_subscriptions = "";
    }
    const bool hasGroups = !std::string(values.m_client_groups.asString().c_str()).empty();
    if (values.m_lifecycle_all_enabled.isNull())
    {
        values.m_lifecycle_all_enabled = !hasGroups;
    }
    if (values.m_lifecycle_remaining_enabled.isNull())
    {
        values.m_lifecycle_remaining_enabled = hasGroups;
    }
    return values;
}

void Settings::setMqttAddonsSettings(const CMqttAddons& values)
{
    const WriteLock lock(m_mutex);
    CMqttAddons normalized = values;
    normalized.m_expired_enabled = !values.m_expired_enabled.isNull() && values.m_expired_enabled.asBool();
    normalized.m_dropped_enabled = !values.m_dropped_enabled.isNull() && values.m_dropped_enabled.asBool();
    normalized.m_dead_enabled = !values.m_dead_enabled.isNull() && values.m_dead_enabled.asBool();
    normalized.m_client_lifecycle_enabled = !values.m_client_lifecycle_enabled.isNull() && values.m_client_lifecycle_enabled.asBool();
    if (values.m_lifecycle_identifier.isNull() || values.m_lifecycle_identifier.asString().trim().empty())
    {
        normalized.m_lifecycle_identifier = "client-id";
    }
    if (values.m_client_groups.isNull())
    {
        normalized.m_client_groups = "";
    }
    if (values.m_declared_shared_subscriptions.isNull())
    {
        normalized.m_declared_shared_subscriptions = "";
    }
    const bool hasGroups = !std::string(normalized.m_client_groups.asString().c_str()).empty();
    if (normalized.m_lifecycle_all_enabled.isNull())
    {
        normalized.m_lifecycle_all_enabled = !hasGroups;
    }
    if (normalized.m_lifecycle_remaining_enabled.isNull())
    {
        normalized.m_lifecycle_remaining_enabled = hasGroups;
    }
    validateMqttAddonsSettings(normalized);

    const CMqttAddons previous = m_mqtt_addons;
    m_mqtt_addons = normalized;
    try
    {
        saveConfigurationUnlocked();
    }
    catch (...)
    {
        m_mqtt_addons = previous;
        throw;
    }
}

CHistorySettings Settings::historySettings() const
{
    const ReadLock lock(m_mutex);
    CHistorySettings values;
    values.m_enabled = !m_history.m_enabled.isNull() && m_history.m_enabled.asBool();
    return values;
}

void Settings::setHistorySettings(const CHistorySettings& values)
{
    const WriteLock lock(m_mutex);

    const bool enabled = !values.m_enabled.isNull() && values.m_enabled.asBool();

    const CHistory previous = m_history;
    m_history.m_enabled = enabled;
    try
    {
        saveConfigurationUnlocked();
    }
    catch (...)
    {
        m_history = previous;
        throw;
    }
}

CAlerts Settings::alertsSettings() const
{
    const ReadLock lock(m_mutex);
    return m_alerts;
}

void Settings::setAlertsSettings(const CAlerts& values)
{
    const WriteLock lock(m_mutex);
    validateAlertsSettings(values);

    const CAlerts previous = m_alerts;
    m_alerts.m_enabled = values.m_enabled.isNull() ? false : values.m_enabled.asBool();
    m_alerts.m_rules.clear();
    for (const auto& rule: values.m_rules)
    {
        m_alerts.m_rules.push_back(rule);
    }
    try
    {
        // Only the node's row in the configuration database: the configuration file never
        // carries the alert rules. A refused write leaves the previous rules in force.
        saveAlertsToNodeRow();
    }
    catch (...)
    {
        m_alerts = previous;
        throw;
    }
}

void Settings::validateAlertsSettings(const CAlerts& alerts)
{
    static const std::vector<std::string> metrics = {
        "clients_connected", "publish_received_rate", "publish_sent_rate", "publish_dropped_rate",
        "queue_send", "queue_delivery", "cpu_percent_total", "cpu_percent_process",
        "memory_used", "memory_available", "memory_used_by_process"};

    std::set<std::string> names;
    for (size_t i = 0; i < alerts.m_rules.size(); ++i)
    {
        const auto& rule = alerts.m_rules[i];
        const auto name = std::string(rule.m_name.asString().c_str());
        const auto first = name.find_first_not_of(" \t\r\n");
        const auto last = name.find_last_not_of(" \t\r\n");
        const string trimmed = first == string::npos ? string() : name.substr(first, last - first + 1);
        if (trimmed.empty())
        {
            throw std::invalid_argument("The configuration key 'alerts.rules.name' should not be empty.");
        }
        if (trimmed.find('\0') != string::npos)
        {
            throw std::invalid_argument("The configuration key 'alerts.rules.name' cannot contain a NUL character.");
        }
        if (!names.insert(trimmed).second)
        {
            throw std::invalid_argument("The configuration key 'alerts.rules.name' repeats the rule '" +
                                        trimmed + "'.");
        }
        if (std::find(metrics.begin(), metrics.end(), std::string(rule.m_metric.asString().c_str())) ==
            metrics.end())
        {
            throw std::invalid_argument("The configuration key 'alerts.rules.metric' has an unknown metric: " +
                                        std::string(rule.m_metric.asString().c_str()));
        }
        const auto condition = std::string(rule.m_condition.asString().c_str());
        if (condition != "above" && condition != "below")
        {
            throw std::invalid_argument("The configuration key 'alerts.rules.condition' should be 'above' or 'below'.");
        }
        const auto threshold = rule.m_threshold.asFloat();
        if (std::isnan(threshold) || std::isinf(threshold))
        {
            throw std::invalid_argument("The configuration key 'alerts.rules.threshold' should be a finite number.");
        }
        if (rule.m_duration_seconds.isNull() ||
            rule.m_duration_seconds.asInteger() < AlertEngine::IntervalSeconds)
        {
            throw std::invalid_argument("The configuration key 'alerts.rules.duration_seconds' should be at least " +
                                        std::to_string(AlertEngine::IntervalSeconds) +
                                        " seconds (the alert check interval).");
        }
    }
}

std::function<void()> Settings::saveNodeSettings(const CNodeSettings& values)
{
    const WriteLock lock(m_mutex);
    if (m_configurationPath.empty()) throw Exception("This node has no configuration file to update.");
    Buffer original;
    original.loadFromFile(m_configurationPath);
    Buffer current;
    saveConfigurationUnlocked(current);
    xdoc::Document document;
    document.load(String(current));
    const auto root = document.root();
    // The node's name and address are in the row when there is one, and the file does not carry
    // them any more: writing them here would put back what the database decides.
    if (!m_configurationInDatabase)
    {
        const auto node = section(section(root, "cluster"), "this_node");
        node->set("node_name", values.m_node_name.asString());
        node->set("host_port", values.m_node_host.asString() + ":" + to_string(values.m_mqtt_ssl_port.asInteger()));
    }
    if (m_configurationInDatabase)
    {
        // The listeners are the row's now, and the file does not carry them. The ports on this
        // screen belong to those listeners, so they are set where the listeners live.
        setListenerPort(mqttProtocol, static_cast<int>(values.m_mqtt_port.asInteger()));
        setListenerPort(mqttSslProtocol, static_cast<int>(values.m_mqtt_ssl_port.asInteger()));
    }
    else
    {
        const auto listeners = section(root, "connections")->findFirst("listener");
        if (!listeners) throw Exception("The node has no listener configuration.");
        listenerFor(listeners, mqttProtocol)->set("port", values.m_mqtt_port.asInteger());
        listenerFor(listeners, mqttSslProtocol)->set("port", values.m_mqtt_ssl_port.asInteger());
    }
    section(root, "web_service")->set("listener_port", values.m_web_service_port.asInteger());
    m_web_service.m_listener_port = values.m_web_service_port.asInteger();
    const auto persistenceMode = values.m_persistence_mode.isNull() || values.m_persistence_mode.asString().empty()
                                     ? (values.m_redis_uri.asString().empty() ? String("none") : String("persistent"))
                                     : String(values.m_persistence_mode.asString()).trim().toLowerCase();
    if (persistenceMode != "none" && persistenceMode != "persistent" && persistenceMode != "durable")
    {
        throw invalid_argument("Persistence mode '" + persistenceMode + "' is not supported; use none, persistent or durable.");
    }
    const bool persistenceDurable = persistenceMode == "durable";
    const bool persistenceEnabled = persistenceMode != "none" && !values.m_redis_uri.asString().empty();
    const bool cleanStart = persistenceDurable ? false : values.m_clean_start.asBool();
    if (m_configurationInDatabase)
    {
        // Persistence is the row's now, and the file does not carry it: the screen's storage and
        // clean-start are set where they live, and written to the row below.
        m_persistence.m_enabled = persistenceEnabled;
        m_persistence.m_uri = values.m_redis_uri.asString();
        m_persistence.m_redis_uri = values.m_redis_uri.asString();
        m_persistence.m_clean_start = cleanStart;
        m_persistence.m_ack_after_store = persistenceDurable && persistenceEnabled;
        if (persistenceDurable && persistenceEnabled)
        {
            m_persistence.m_max_queued_writes = 0;
        }
        else if (m_persistence.m_max_queued_writes.asInteger() <= 0)
        {
            m_persistence.m_max_queued_writes = 1000;
        }
    }
    else
    {
        const auto persistenceSection = section(root, "persistence");
        persistenceSection->set("enabled", persistenceEnabled);
        persistenceSection->remove("redis_uri");
        persistenceSection->set("uri", values.m_redis_uri.asString());
        persistenceSection->set("ack_after_store", persistenceDurable && persistenceEnabled);
        if (persistenceDurable && persistenceEnabled)
        {
            persistenceSection->set("max_queued_writes", 0);
        }
        // The Settings screen offers it beside the storage it applies to: a clean start is about what
        // that storage holds, and a person looking for it there should not have to find another page.
        persistenceSection->set("clean_start", cleanStart);
    }
    section(root, "authentication")->set("database_uri", values.m_database_uri.asString());
    const auto id = cluster::NodeIdentity::load(filesystem::path(m_configurationPath).replace_filename(cluster::NodeIdentity::FileName));
    auto pool = make_shared<DatabaseConnectionPool>(values.m_database_uri.asString(), 2);
    ClusterStore store(pool);
    const bool localNode = store.isLocalSettingsDatabase();
    optional<ClusterStore::Node> previous;
    if (localNode)
    {
        store.createSchema();
        previous = store.node(id);
        if (previous && (previous->m_state == "Removed" || previous->m_state == "Retired"))
        {
            throw Exception("This node's configuration in the target database was removed or retired.");
        }
    }
    const auto path = m_configurationPath;
    const String oldConfiguration(original);
    const auto rollback = [pool, localNode, previous, id, path, oldConfiguration] {
        // Restore the file even when restoring the database fails.
        saveAtomically(path, Buffer(oldConfiguration));
        if (localNode)
        {
            ClusterStore target(pool);
            if (previous) target.updateNode(*previous);
            else target.removeNode(id);
        }
    };
    try
    {
        if (localNode)
        {
            auto updated = previous.value_or(ClusterStore::Node());
            updated.m_nodeId = id;
            updated.m_name = values.m_node_name.asString();
            updated.m_hostPort = values.m_node_host.asString() + ":" + to_string(values.m_mqtt_ssl_port.asInteger());
            updated.m_databaseUri = values.m_database_uri.asString();
            updated.m_redisUri = values.m_redis_uri.asString();
            updated.m_clusterEnabled = m_cluster.m_enabled.asBool();
            // The screen's MQTT ports are the listeners' and its web port is the interface's -
            // written from what is in memory now, whether or not this save changed them.
            updated.m_listeners = listenersJson(m_connections);
            updated.m_webPort = static_cast<int>(m_web_service.m_listener_port.asInteger());
            updated.m_webEncrypted = m_web_service.m_encrypted.isNull() || m_web_service.m_encrypted.asBool();
            updated.m_webWhitelist = m_web_service.m_whitelist.asString();
            updated.m_webSettings = webServiceJson(*this);
            updated.m_persistEnabled = m_persistence.m_enabled.asBool();
            updated.m_persistAckAfterStore = m_persistence.m_ack_after_store.asBool();
            updated.m_persistCleanStart = m_persistence.m_clean_start.asBool();
            updated.m_persistMaxRedisConnections = static_cast<int>(m_persistence.m_max_redis_connections.asInteger());
            updated.m_persistMaxQueuedWrites = static_cast<int>(m_persistence.m_max_queued_writes.asInteger());
            updated.m_bridges = bridgesJson(*this);
            if (!previous)
            {
                updated.m_state = "Standalone";
                updated.m_leaseSeconds = m_cluster.m_lease_seconds.asInteger();
                updated.m_links = m_cluster.m_links.asInteger();
                // A row created from this screen is still created from the node it runs on.
                updated.m_queueMaxSize = static_cast<int>(m_queue_limits.m_max_size.asInteger());
                updated.m_queueMaxInflight = static_cast<int>(m_queue_limits.m_max_inflight_messages.asInteger());
                updated.m_queueMaxInflightBytes = static_cast<int64_t>(m_queue_limits.m_max_inflight_bytes.isNull() ? 0 : m_queue_limits.m_max_inflight_bytes.asInteger());
                updated.m_queueMaxBytes = static_cast<int64_t>(m_queue_limits.m_max_bytes.isNull() ? 0 : m_queue_limits.m_max_bytes.asInteger());
                updated.m_logging = m_logging.toString(true, false);
                updated.m_sendThreads = threadCountFrom(m_server_limits.m_send_threads.asString());
                updated.m_receiveThreads = threadCountFrom(m_server_limits.m_receive_threads.asString());
                updated.m_deliveryThreads = threadCountFrom(m_server_limits.m_delivery_threads.asString());
                updated.m_maxTopicAlias = static_cast<int>(m_server_limits.m_max_topic_alias.asInteger());
                updated.m_maxPacketSize = static_cast<int64_t>(m_server_limits.m_max_packet_size.isNull() ? 0 : m_server_limits.m_max_packet_size.asInteger());
                updated.m_messageSizeLimit = static_cast<int64_t>(m_server_limits.m_message_size_limit.isNull() ? 0 : m_server_limits.m_message_size_limit.asInteger());
                updated.m_memoryLimit = static_cast<int64_t>(m_server_limits.m_memory_limit.isNull() ? 0 : m_server_limits.m_memory_limit.asInteger());
                updated.m_globalMaxClients = static_cast<int64_t>(m_server_limits.m_global_max_clients.isNull() ? 0 : m_server_limits.m_global_max_clients.asInteger());
                updated.m_globalMaxConnections = static_cast<int64_t>(m_server_limits.m_global_max_connections.isNull() ? 0 : m_server_limits.m_global_max_connections.asInteger());
                updated.m_persistentClientExpiration = static_cast<int64_t>(m_server_limits.m_persistent_client_expiration.isNull() ? 0 : m_server_limits.m_persistent_client_expiration.asInteger());
                updated.m_maxKeepAlive = static_cast<int64_t>(m_server_limits.m_max_keepalive.isNull() ? 0 : m_server_limits.m_max_keepalive.asInteger());
            }
            if (previous) store.updateNode(updated); else store.insertNode(updated);
        }
        Buffer replacement;
        document.exportTo(xdoc::DataFormat::JSON, replacement, true);
        const auto temporary = path.string() + ".settings.tmp";
        replacement.saveToFile(temporary);
        restrictToOwnerAndGroup(temporary);
        filesystem::rename(temporary, path);
    }
    catch (...) { rollback(); throw; }
    return rollback;
}

void Settings::resetUsersUnlocked(const String& administratorPassword, const String& clusterPassword)
{
    // Replaced through the user manager's own load, which clears what it holds and takes the list
    // as given. Going through addUser()/removeUser() instead would fire the change callback for
    // each one, and that callback comes back in here for the lock this is already holding.
    m_authentication.m_users = defaultUsers(administratorPassword, clusterPassword);
    m_cluster.m_password = clusterPassword;
    m_userManager.loadConfiguration(m_authentication, m_changed);
    // Held by the manager now, and written to wherever the accounts live - the database when there
    // is one, the users file otherwise. The database has to be told to drop what it had: this
    // screen replaces the accounts, and what a restart reads is the database.
    m_authentication.m_users.clear();
    m_userManager.replaceStoredAccounts();
    saveUsersUnlocked();
}

const char* Settings::administratorUsername()
{
    return "admin";
}

bool Settings::eventEnabled(const LogSubject subject) const
{
    const ReadLock lock(m_mutex);

    // Publish and ack are the two that happen per message; everything else happens once per session
    // or per subscription. That is the whole of the rule, and it is why the default is not one
    // value for all of them.
    const auto byDefault = subject != LogSubject::Publish && subject != LogSubject::Ack;

    // Found by name rather than by a switch over ten subjects, the way the log levels are read.
    // Not every subject has a field - session_errors and storage_events have none - and getField
    // answers that by throwing, so the absence is caught here rather than assumed away. A subject
    // with no field keeps its default: a missing field means "not said", never "no".
    try
    {
        const auto* field = dynamic_cast<const WSBool*>(m_events.getField(to_string(subject)));
        if (field == nullptr || field->isNull())
        {
            return byDefault;
        }
        return field->asBool();
    }
    catch (const Exception&)
    {
        return byDefault;
    }
}

bool Settings::administratorPasswordSet() const
{
    return m_userManager.hasPassword(administratorUsername());
}

String Settings::checkConfiguration(const filesystem::path& configurationFile, Strings& warnings,
                                    Strings* problems)
{
    try
    {
        error_code errorCode;
        if (!filesystem::exists(configurationFile, errorCode))
        {
            return "The configuration file doesn't exist: " + configurationFile.string();
        }

        Buffer config;
        config.loadFromFile(configurationFile);

        // The same path resolution a start does, so a placeholder cannot make a valid file look
        // invalid or the other way round.
        const auto configString = expandConfigurationText(config, DirectoryNames::logsDirectory() / "xmq_server.log");

        xdoc::Document document;
        document.load(configString);
        // The merged result is what a start would read, so a check that skipped the includes
        // would report on a configuration nobody runs.
        applyConfigurationIncludes(document, configurationFile, DirectoryNames::logsDirectory() / "xmq_server.log");

        CServerConfiguration parsed;
        // Read the way a start reads it. An installed configuration is the trimmed shape - the
        // settings themselves live in the node's row - and validating that file as though it were
        // the whole configuration refused every installation the broker had ever written.
        loadEitherShape(parsed, document.root());
        normalizePersistenceAliases(parsed.m_persistence);

        validateConfigurationValues(parsed, warnings);
        collectUnknownKeys(parsed, document.root(), "", warnings);

        // The TLS material of the global set and of every enabled TLS listener that names files,
        // checked the way a start checks it. Each problem is one line, context and all: an
        // operator greps for a file name, and a joined line hides the second problem behind the
        // first. These are fatal, not warnings: a start does not open a port whose material
        // failed to load, so a configuration carrying one is not usable and --check-config must
        // say so rather than print "is valid" and exit 0.
        Strings tlsProblems;
        const auto tlsProblemsFor = [&tlsProblems](const std::string& context,
                                                   const std::vector<TlsMaterialProblem>& found)
        {
            for (const auto& problem: found)
            {
                tlsProblems.push_back(context + problem);
            }
        };
        tlsProblemsFor("Server TLS material: ", checkGlobalTlsMaterial(parsed.m_connections.m_ssl_keys));
        for (const auto& listener: parsed.m_connections.m_listener)
        {
            if (listener.m_port.asInteger() <= 0 ||
                (!listener.m_enable.isNull() && !listener.m_enable.asBool()))
            {
                continue;
            }
            const auto protocol = listener.m_protocol.asString().toUpperCase();
            if (protocol != "MQTT+SSL" && protocol != "MQTT+WSS")
            {
                continue;
            }
            tlsProblemsFor("Listener '" + listener.m_name.asString() + "' (" + protocol + " port " +
                               to_string(listener.m_port.asInteger()) + "): ",
                           checkTlsMaterial(listener.m_certfile.asString(), listener.m_keyfile.asString(),
                                            listener.m_cafile.asString(), listener.m_crlfile.asString()));
        }

        if (!tlsProblems.empty())
        {
            for (auto& problem: tlsProblems)
            {
                if (problems)
                {
                    problems->push_back(std::move(problem));
                }
                else
                {
                    warnings.push_back(std::move(problem));
                }
            }
            return "The TLS material named in this configuration cannot be loaded.";
        }

        // Extension settings live beside the configuration - in xmq_extensions.conf or in a
        // fragment under xmq_extensions.d - and --check-config cannot load the extensions
        // themselves. The periodic re-check interval is a key the broker itself reads (0 off
        // through 86400, one day) for any extension that opts into the capability, so it is
        // checked here for every extension rather than for one hard-coded name. A malformed
        // extension file is reported the same way, rather than being discovered at load time by a
        // broker that was told it was fine. The same file set the extension loader reads is what
        // is checked: an operator who reads a valid verdict and still gets a refusal at load is
        // exactly who this check exists for.
        vector<filesystem::path> extensionFiles;
        error_code                     extErrorCode;
        const auto extensionsFile = filesystem::path(configurationFile).replace_filename("xmq_extensions.conf");
        if (filesystem::exists(extensionsFile, extErrorCode))
        {
            extensionFiles.push_back(extensionsFile);
        }
        const auto fragmentsDirectory = filesystem::path(configurationFile).replace_filename("xmq_extensions.d");
        if (filesystem::is_directory(fragmentsDirectory, extErrorCode))
        {
            vector<filesystem::path> fragments;
            for (const auto& entry: filesystem::directory_iterator(fragmentsDirectory, extErrorCode))
            {
                if (entry.is_regular_file(extErrorCode) && entry.path().extension() == ".conf")
                {
                    fragments.push_back(entry.path());
                }
            }
            std::ranges::sort(fragments);
            for (const auto& fragment: fragments)
            {
                extensionFiles.push_back(fragment);
            }
        }

        for (const auto& extensionFile: extensionFiles)
        {
            Strings extensionProblems;
            try
            {
                Buffer extConfig;
                extConfig.loadFromFile(extensionFile);
                xdoc::Document extDoc;
                extDoc.load(extConfig);
                for (const auto& node: extDoc.root()->nodes("extensions"))
                {
                    const auto extensionName = std::string(node->getString("name"));
                    const auto settingsNode = node->findFirst("settings", xdoc::SearchMode::Recursive);
                    if (!settingsNode)
                    {
                        continue;
                    }
                    for (const auto& setting: settingsNode->nodes())
                    {
                        if (setting->getName() != "recheck_seconds")
                        {
                            continue;
                        }
                        const auto text = std::string(String(setting->getString()).trim());
                        int value = 0;
                        const auto& [cursor, ec] = std::from_chars(text.data(), text.data() + text.size(), value);
                        if (ec != std::errc {} || cursor != text.data() + text.size() ||
                            value < 0 || value > 86400)
                        {
                            extensionProblems.push_back(
                                "Extension '" + extensionName + "' (" + extensionFile.string() + "): recheck_seconds must be an integer from 0 to 86400 (0 switches the periodic re-check off), got: '" + text + "'");
                        }
                    }
                }
            }
            catch (const std::exception& error)
            {
                extensionProblems.push_back("Extension settings file cannot be read: " + extensionFile.string() + ": " + error.what());
            }

            if (!extensionProblems.empty())
            {
                for (auto& problem: extensionProblems)
                {
                    if (problems)
                    {
                        problems->push_back(std::move(problem));
                    }
                    else
                    {
                        warnings.push_back(std::move(problem));
                    }
                }
                return "Extension settings are not usable.";
            }
        }
    }
    catch (const std::exception& error)
    {
        return error.what();
    }
    return {};
}

filesystem::path Settings::lastGoodConfigurationPath(const filesystem::path& configurationFile)
{
    return filesystem::path(configurationFile.string() + ".lastgood");
}

String Settings::createConfiguration(const filesystem::path& configurationFile, const filesystem::path& fallbackTemplate)
{
    error_code errorCode;
    if (filesystem::exists(configurationFile, errorCode))
    {
        return {};
    }

    if (const auto directory = configurationFile.parent_path();
        !directory.empty())
    {
        filesystem::create_directories(directory, errorCode);
    }

    // A template beside the configuration comes first: an installation that ships one has said
    // what a starting configuration looks like on this machine, which beats anything built in.
    auto templateFile = configurationFile;
    templateFile += ".template";
    if (!filesystem::exists(templateFile, errorCode))
    {
        templateFile = fallbackTemplate;
    }

    if (filesystem::exists(templateFile, errorCode))
    {
        Buffer templateText;
        templateText.loadFromFile(templateFile);
        saveAtomically(configurationFile, templateText);
        return "copied from " + templateFile.string();
    }

    const Buffer defaultConfiguration(defaultConfigurationText());
    saveAtomically(configurationFile, defaultConfiguration);
    return "built-in defaults";
}

namespace {

/// The accounts database the file names, expanded as a start would expand it. Empty when the file
/// is absent, unreadable or names none - a node whose accounts are a local SQLite file.
String accountDatabaseUriFrom(const filesystem::path& configurationFile)
{
    error_code errorCode;
    if (!filesystem::exists(configurationFile, errorCode))
    {
        return {};
    }

    Buffer text;
    text.loadFromFile(configurationFile);
    xdoc::Document document;
    document.load(expandConfigurationText(text, configurationFile.parent_path() / "xmq_server.log"));
    const auto authentication = document.root()->findFirst("authentication");
    if (!authentication)
    {
        return {};
    }
    const auto uri = authentication->findFirst("database_uri");
    return uri ? uri->getText() : String();
}

} // namespace

void Settings::loadConfigurationShape(CServerConfiguration& target, const String& text)
{
    xdoc::Document document;
    document.load(text);
    loadEitherShape(target, document.root());
    normalizePersistenceAliases(target.m_persistence);
}

String Settings::resetConfiguration(const filesystem::path& configurationFile, const filesystem::path& fallbackTemplate)
{
    String replaced;

    error_code errorCode;

    // A node whose accounts live in a shared database keeps part of its configuration there -
    // the storage, the cluster switches, the queue and server limits, the logging. Replacing the
    // file and leaving that row behind makes the reset half a reset: the next start with the same
    // database finds the row and puts all of it back, quietly, while the file says defaults. The row
    // is retired first, so a reset that cannot reach the database stops before it has changed
    // anything, rather than leaving that trap in place.
    String retired;
    if (const auto databaseUri = accountDatabaseUriFrom(configurationFile); !databaseUri.empty())
    {
        try
        {
            ClusterStore store(make_shared<DatabaseConnectionPool>(databaseUri, 1));
            if (store.isClusterDatabase())
            {
                const auto nodeId = cluster::NodeIdentity::load(
                    configurationFile.parent_path() / cluster::NodeIdentity::FileName);
                if (!nodeId.empty() && store.node(nodeId))
                {
                    store.removeConfiguration(nodeId);
                    retired = "this node's configuration in " + UriSecret::hidden(databaseUri) + " was retired, ";
                }
            }
        }
        catch (const Exception& e)
        {
            throw Exception("The configuration could not be reset: this node's settings are also kept in " +
                            UriSecret::hidden(databaseUri) + ", and they could not be retired there: " +
                            String(e.message()) +
                            ". Nothing was changed. Start the broker and remove the node's configuration from "
                            "the cluster screen, or make the database reachable.");
        }
    }

    if (filesystem::exists(configurationFile, errorCode))
    {
        auto previousFile = configurationFile;
        previousFile += ".old";
        filesystem::rename(configurationFile, previousFile, errorCode);
        if (errorCode)
        {
            throw Exception("Can't move " + configurationFile.string() + " aside: " + errorCode.message());
        }
        replaced = "the previous one is now " + previousFile.string() + ", ";
    }

    return retired + replaced + createConfiguration(configurationFile, fallbackTemplate);
}

String Settings::setAccountPassword(const filesystem::path& configurationFile, const filesystem::path& usersFile,
                                    const String&           username, const String&                    password)
{
    AccountAdmin admin(configurationFile, usersFile);
    admin.changePassword(username, password);
    return "password set for '" + username + "' in " + admin.location();
}

String Settings::accountsLocation() const
{
    const ReadLock lock(m_mutex);

    return accountsLocationUnlocked();
}

String Settings::accountsLocationUnlocked() const
{
    // Say where they went. The accounts file is only one of the two places: with a database the
    // password never touches xmq_users.conf, and naming that file anyway sent the operator looking
    // for a change that was not there.
    return m_accountsInDatabase ? String("the database ") + UriSecret::hidden(userDatabaseUriUnlocked())
                                : String(usersPathUnlocked().string());
}

String Settings::reloadAccounts()
{
    const WriteLock lock(m_mutex);

    if (m_accountsInDatabase)
    {
        // Read outside the user manager's own lock, and only then swapped in: a database round trip
        // held against the lock authenticate() needs would stop every CONNECT for its length.
        m_userManager.reload();
        return "Accounts re-read from " + accountsLocationUnlocked() + ".";
    }

    const auto usersPath = usersPathUnlocked();
    if (usersPath.empty())
    {
        return "No accounts file is configured; the accounts already in memory are kept.";
    }

    error_code errorCode;
    if (!filesystem::exists(usersPath, errorCode))
    {
        throw Exception("Accounts file " + usersPath.string() +
                        " does not exist; the accounts already in memory are kept");
    }

    // The file, for an installation that keeps them there: read the same way a start reads it, and
    // applied through the same manager, so the answer does not depend on how the change arrived.
    m_authentication.m_users.clear();
    (void) loadUsersUnlocked();

    auto changed = false;
    m_userManager.loadConfiguration(m_authentication, changed);
    m_authentication.m_users.clear();

    return "Accounts re-read from " + String(usersPath.string()) + ".";
}
