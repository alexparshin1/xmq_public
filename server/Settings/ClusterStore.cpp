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

#include "ClusterStore.h"

#include <sptk5/Exception.h>

#include <string_view>

using namespace std;
using namespace sptk;

namespace xmq {

namespace {

const char* const nodeTable = "xmq_node";
const char* const pskTable = "xmq_psk_identity";

constexpr string_view nodeColumns =
    "node_id, name, host_port, state, last_error, redis_uri, database_uri,"
    " cluster_enabled, cluster_lease_seconds, cluster_links, certificate,"
    " queue_max_size, queue_max_inflight, queue_max_bytes, logging_json,"
    " limits_send_threads, limits_receive_threads, limits_delivery_threads,"
    " limits_max_topic_alias, limits_max_packet_size, limits_memory_limit,"
    " limits_global_max_clients, limits_global_max_connections,"
    " limits_persistent_client_expiration, limits_max_keepalive,"
    " limits_allow_duplicate_messages, limits_allow_duplicate_clientids,"
    " limits_protocol_policy_json, listeners_json,"
    " web_listener_port, web_encrypted, web_whitelist, web_settings_json,"
    " persist_enabled, persist_ack_after_store, persist_clean_start, persist_max_redis_connections, persist_max_queued_writes,"
    " bridges_json";

/// How this driver spells "the current time in milliseconds". Taken from the database, because the
/// pre-shared key cursor is compared against stamps the database writes: one clock, one answer.
String databaseNowExpression(const String& driver)
{
    if (driver.starts_with("sqlite"))
    {
        return "CAST(strftime('%s','now') AS INTEGER) * 1000";
    }
    if (driver.starts_with("mysql") || driver.starts_with("mariadb"))
    {
        return "CAST(UNIX_TIMESTAMP(CURRENT_TIMESTAMP(6)) * 1000 AS SIGNED)";
    }
    return "(EXTRACT(EPOCH FROM CURRENT_TIMESTAMP) * 1000)::bigint";
}

/// How long the cursor trails the database's clock. CURRENT_TIMESTAMP is the transaction's start,
/// not its commit, so a write that began before one already read can land after it; the window has
/// to be wider than the longest such write, and a key change here is one statement from the
/// interface. Applying a row twice is harmless, so the window costs a few rows, not correctness.
constexpr int64_t pskCursorWindowMs = 5000;

String nowUtc()
{
    return DateTime::Now().isoDateTimeString(DateTime::PrintAccuracy::MILLISECONDS, true);
}

ClusterStore::Node readNode(Query& query)
{
    ClusterStore::Node node;
    node.m_nodeId = query["node_id"].asString();
    node.m_name = query["name"].asString();
    node.m_hostPort = query["host_port"].asString();
    node.m_state = query["state"].asString();
    node.m_lastError = query["last_error"].asString();
    node.m_redisUri = query["redis_uri"].asString();
    node.m_databaseUri = query["database_uri"].asString();
    node.m_clusterEnabled = query["cluster_enabled"].asInteger() != 0;
    node.m_leaseSeconds = query["cluster_lease_seconds"].asInteger();
    node.m_links = query["cluster_links"].asInteger();
    node.m_certificate = query["certificate"].asString();
    if (!query["queue_max_size"].isNull()) node.m_queueMaxSize = static_cast<int>(query["queue_max_size"].asInteger());
    if (!query["queue_max_inflight"].isNull()) node.m_queueMaxInflight = static_cast<int>(query["queue_max_inflight"].asInteger());
    if (!query["queue_max_bytes"].isNull()) node.m_queueMaxBytes = query["queue_max_bytes"].asInteger();
    if (!query["logging_json"].isNull()) node.m_logging = query["logging_json"].asString();
    if (!query["limits_send_threads"].isNull()) node.m_sendThreads = static_cast<int>(query["limits_send_threads"].asInteger());
    if (!query["limits_receive_threads"].isNull()) node.m_receiveThreads = static_cast<int>(query["limits_receive_threads"].asInteger());
    if (!query["limits_delivery_threads"].isNull()) node.m_deliveryThreads = static_cast<int>(query["limits_delivery_threads"].asInteger());
    if (!query["limits_max_topic_alias"].isNull()) node.m_maxTopicAlias = static_cast<int>(query["limits_max_topic_alias"].asInteger());
    if (!query["limits_max_packet_size"].isNull()) node.m_maxPacketSize = query["limits_max_packet_size"].asInteger();
    if (!query["limits_memory_limit"].isNull()) node.m_memoryLimit = query["limits_memory_limit"].asInteger();
    if (!query["limits_global_max_clients"].isNull()) node.m_globalMaxClients = query["limits_global_max_clients"].asInteger();
    if (!query["limits_global_max_connections"].isNull()) node.m_globalMaxConnections = query["limits_global_max_connections"].asInteger();
    if (!query["limits_persistent_client_expiration"].isNull()) node.m_persistentClientExpiration = query["limits_persistent_client_expiration"].asInteger();
    if (!query["limits_max_keepalive"].isNull()) node.m_maxKeepAlive = query["limits_max_keepalive"].asInteger();
    if (!query["limits_allow_duplicate_messages"].isNull()) node.m_allowDuplicateMessages = query["limits_allow_duplicate_messages"].asInteger() != 0;
    if (!query["limits_allow_duplicate_clientids"].isNull()) node.m_allowDuplicateClientIds = query["limits_allow_duplicate_clientids"].asInteger() != 0;
    if (!query["limits_protocol_policy_json"].isNull()) node.m_protocolPolicy = query["limits_protocol_policy_json"].asString();
    if (!query["listeners_json"].isNull()) node.m_listeners = query["listeners_json"].asString();
    if (!query["web_listener_port"].isNull()) node.m_webPort = static_cast<int>(query["web_listener_port"].asInteger());
    if (!query["web_encrypted"].isNull()) node.m_webEncrypted = query["web_encrypted"].asInteger() != 0;
    if (!query["web_whitelist"].isNull()) node.m_webWhitelist = query["web_whitelist"].asString();
    if (!query["web_settings_json"].isNull()) node.m_webSettings = query["web_settings_json"].asString();
    if (!query["persist_enabled"].isNull()) node.m_persistEnabled = query["persist_enabled"].asInteger() != 0;
    if (!query["persist_ack_after_store"].isNull()) node.m_persistAckAfterStore = query["persist_ack_after_store"].asInteger() != 0;
    if (!query["persist_clean_start"].isNull()) node.m_persistCleanStart = query["persist_clean_start"].asInteger() != 0;
    if (!query["persist_max_redis_connections"].isNull()) node.m_persistMaxRedisConnections = static_cast<int>(query["persist_max_redis_connections"].asInteger());
    if (!query["persist_max_queued_writes"].isNull()) node.m_persistMaxQueuedWrites = static_cast<int>(query["persist_max_queued_writes"].asInteger());
    if (!query["bridges_json"].isNull()) node.m_bridges = query["bridges_json"].asString();
    return node;
}

/// Binds the queue-limit columns for a write, as SQL NULL when the row has no opinion: the
/// difference between "not stored" and "no limit" is the whole reason the columns are nullable.
/// The null carries the column's own type, because a parameter of no type at all is refused by
/// the PostgreSQL driver - "Unsupported parameter type 0" - rather than bound as NULL.
void bindQueueLimits(Query& query, const ClusterStore::Node& node)
{
    auto& size = query.param("queue_max_size");
    if (node.m_queueMaxSize) size = static_cast<int32_t>(*node.m_queueMaxSize);
    else size.setNull(VariantDataType::VAR_INT);

    auto& inflight = query.param("queue_max_inflight");
    if (node.m_queueMaxInflight) inflight = static_cast<int32_t>(*node.m_queueMaxInflight);
    else inflight.setNull(VariantDataType::VAR_INT);

    auto& bytes = query.param("queue_max_bytes");
    if (node.m_queueMaxBytes) bytes = static_cast<int64_t>(*node.m_queueMaxBytes);
    else bytes.setNull(VariantDataType::VAR_INT64);



    const auto bindInt = [&query](const char* name, const std::optional<int>& value) {
        auto& parameter = query.param(name);
        if (value) parameter = static_cast<int32_t>(*value);
        else parameter.setNull(VariantDataType::VAR_INT);
    };
    bindInt("limits_send_threads", node.m_sendThreads);
    bindInt("limits_receive_threads", node.m_receiveThreads);
    bindInt("limits_delivery_threads", node.m_deliveryThreads);

    auto& alias = query.param("limits_max_topic_alias");
    if (node.m_maxTopicAlias) alias = static_cast<int32_t>(*node.m_maxTopicAlias);
    else alias.setNull(VariantDataType::VAR_INT);

    auto& packet = query.param("limits_max_packet_size");
    if (node.m_maxPacketSize) packet = static_cast<int64_t>(*node.m_maxPacketSize);
    else packet.setNull(VariantDataType::VAR_INT64);

    auto& memoryLimit = query.param("limits_memory_limit");
    if (node.m_memoryLimit) memoryLimit = static_cast<int64_t>(*node.m_memoryLimit);
    else memoryLimit.setNull(VariantDataType::VAR_INT64);

    const auto bindLimit = [&query](const char* name, const std::optional<int64_t>& value) {
        auto& parameter = query.param(name);
        if (value) parameter = static_cast<int32_t>(*value);
        else parameter.setNull(VariantDataType::VAR_INT);
    };
    bindLimit("limits_global_max_clients", node.m_globalMaxClients);
    bindLimit("limits_global_max_connections", node.m_globalMaxConnections);
    bindLimit("limits_persistent_client_expiration", node.m_persistentClientExpiration);
    bindLimit("limits_max_keepalive", node.m_maxKeepAlive);

    auto& duplicateMessages = query.param("limits_allow_duplicate_messages");
    if (node.m_allowDuplicateMessages) duplicateMessages = *node.m_allowDuplicateMessages ? 1 : 0;
    else duplicateMessages.setNull(VariantDataType::VAR_INT);

    auto& duplicateClientIds = query.param("limits_allow_duplicate_clientids");
    if (node.m_allowDuplicateClientIds) duplicateClientIds = *node.m_allowDuplicateClientIds ? 1 : 0;
    else duplicateClientIds.setNull(VariantDataType::VAR_INT);

    auto& protocolPolicy = query.param("limits_protocol_policy_json");
    if (node.m_protocolPolicy) protocolPolicy = *node.m_protocolPolicy;
    else protocolPolicy.setNull(VariantDataType::VAR_TEXT);

    auto& listeners = query.param("listeners_json");
    if (node.m_listeners) listeners = *node.m_listeners;
    else listeners.setNull(VariantDataType::VAR_TEXT);

    auto& webPort = query.param("web_listener_port");
    if (node.m_webPort) webPort = static_cast<int32_t>(*node.m_webPort);
    else webPort.setNull(VariantDataType::VAR_INT);

    auto& webEncrypted = query.param("web_encrypted");
    if (node.m_webEncrypted) webEncrypted = static_cast<int32_t>(*node.m_webEncrypted ? 1 : 0);
    else webEncrypted.setNull(VariantDataType::VAR_INT);

    auto& webWhitelist = query.param("web_whitelist");
    if (node.m_webWhitelist) webWhitelist = *node.m_webWhitelist;
    else webWhitelist.setNull(VariantDataType::VAR_TEXT);

    auto& webSettings = query.param("web_settings_json");
    if (node.m_webSettings) webSettings = *node.m_webSettings;
    else webSettings.setNull(VariantDataType::VAR_TEXT);

    const auto bindBool = [&query](const char* name, const std::optional<bool>& value) {
        auto& parameter = query.param(name);
        if (value) parameter = static_cast<int32_t>(*value ? 1 : 0);
        else parameter.setNull(VariantDataType::VAR_INT);
    };
    bindBool("persist_enabled", node.m_persistEnabled);
    bindBool("persist_ack_after_store", node.m_persistAckAfterStore);
    bindBool("persist_clean_start", node.m_persistCleanStart);

    bindInt("persist_max_redis_connections", node.m_persistMaxRedisConnections);
    bindInt("persist_max_queued_writes", node.m_persistMaxQueuedWrites);

    auto& bridges = query.param("bridges_json");
    if (node.m_bridges) bridges = *node.m_bridges;
    else bridges.setNull(VariantDataType::VAR_TEXT);
}

} // namespace

ClusterStore::ClusterStore(shared_ptr<DatabaseConnectionPool> database)
    : m_database(std::move(database))
{
    if (!m_database)
    {
        throw Exception("ClusterStore needs a database");
    }
}

bool ClusterStore::isClusterDatabase() const
{
    // SQLite is a file on one machine. A cluster shares its configuration, so a SQLite file that
    // every node reads is either a shared disk pretending to be a database - with no locking worth
    // the name - or one node's file, and neither is a cluster.
    const auto driver = m_database->driverName().toLowerCase();
    return !driver.starts_with("sqlite");
}

String ClusterStore::tableSuffix() const
{
    const auto driver = m_database->driverName().toLowerCase();
    if (driver.starts_with("mysql") || driver.starts_with("mariadb"))
    {
        return " ENGINE=InnoDB";
    }
    return "";
}

bool ClusterStore::tableExists(const String& tableName)
{
    try
    {
        const AutoDatabaseConnection connection(*m_database);
        Query                        probe(connection.connection(), "SELECT count(*) FROM " + tableName);
        probe.open();
        probe.close();
        return true;
    }
    catch (const Exception&)
    {
        return false;
    }
}

void ClusterStore::executeStatement(const String& sql)
{
    const AutoDatabaseConnection connection(*m_database);
    Query                        statement(connection.connection(), sql);
    statement.exec();
}

void ClusterStore::createSchema()
{
    if (tableExists(String(nodeTable)))
    {
        // The name xmq_node belonged to the bridge-era node table first, and shared databases
        // still hold it: id, node_state, node_name, settings. Nothing reads it any more, and its
        // shape is not this one's - so it is dropped, asked by its own columns, and the new table
        // takes the name. A probe that fails for any other reason falls through to the same drop:
        // the schema is rebuilt at every start either way.
        try
        {
            const AutoDatabaseConnection connection(*m_database);
            Query                        probe(connection.connection(),
                                               "SELECT node_id, name, host_port, state FROM " + String(nodeTable) + " LIMIT 1");
            probe.open();
            probe.close();
        }
        catch (const Exception&)
        {
            // CASCADE on PostgreSQL: the bridge era left a function taking the table's row type,
            // and a table with dependents is not dropped without it. MySQL drops with neither.
            const auto driver = m_database->driverName().toLowerCase();
            const String cascade = driver.starts_with("postgres") ? " CASCADE" : "";
            executeStatement("DROP TABLE IF EXISTS " + String(nodeTable) + cascade);
            executeStatement(String("DROP TABLE IF EXISTS xmq_node_state") + cascade);
        }
    }
    if (!tableExists(String(nodeTable)))
    {
        // One row per node, one column per setting, the GUID as the key: the shape the interface
        // edits, and the same row a node reads to learn what it is and what it joins.
        executeStatement(
            "CREATE TABLE " + String(nodeTable) + " ("
            "  node_id               varchar(36) NOT NULL,"
            "  name                  varchar(80) NOT NULL,"
            "  host_port             varchar(255) NOT NULL,"
            "  state                 varchar(24) NOT NULL,"
            "  last_error            varchar(1024),"
            "  redis_uri             varchar(1024),"
            "  database_uri          varchar(1024),"
            "  cluster_enabled       int NOT NULL DEFAULT 0,"
            "  cluster_lease_seconds int NOT NULL DEFAULT 0,"
            "  cluster_links         int NOT NULL DEFAULT 0,"
            "  certificate           TEXT,"
            "  queue_max_size        int,"
            "  queue_max_inflight    int,"
            "  queue_max_bytes       bigint,"
            "  logging_json          TEXT,"
            "  limits_send_threads   int,"
            "  limits_receive_threads int,"
            "  limits_delivery_threads int,"
            "  limits_max_topic_alias int,"
            "  limits_max_packet_size bigint,"
            "  limits_memory_limit bigint,"
            "  limits_global_max_clients int,"
            "  limits_global_max_connections int,"
            "  limits_persistent_client_expiration int,"
            "  limits_max_keepalive int,"
            "  limits_allow_duplicate_messages int,"
            "  limits_allow_duplicate_clientids int,"
            "  limits_protocol_policy_json TEXT,"
            "  listeners_json        TEXT,"
            "  web_listener_port     int,"
            "  web_encrypted         int,"
            "  web_whitelist         TEXT,"
            "  web_settings_json     TEXT,"
            "  persist_enabled       int,"
            "  persist_ack_after_store int,"
            "  persist_clean_start   int,"
            "  persist_max_redis_connections int,"
            "  persist_max_queued_writes int,"
            "  bridges_json          TEXT,"
            "  updated_at            varchar(40),"
            "  CONSTRAINT pk_xmq_node PRIMARY KEY (node_id),"
            "  CONSTRAINT uq_xmq_node_name UNIQUE (name))" + tableSuffix());
    }

    // Pre-shared keys shared by the cluster, so a device is added once rather than copied into a
    // file on every node. Their own table rather than a column of the node row: they are not a
    // node's setting but the cluster's, and one device is one row for all of them.
    executeStatement("CREATE TABLE IF NOT EXISTS " + String(pskTable) +
                     " ("
                     "  identity      varchar(255) NOT NULL,"
                     "  key_hex       TEXT,"
                     "  enabled       int,"
                     "  deleted       int,"
                     "  updated_at_ms bigint,"
                     "  CONSTRAINT pk_xmq_psk_identity PRIMARY KEY (identity))" + tableSuffix());

    // Added in XMQ 1.1: each node stores its PEM certificate so other nodes can trust it
    // without a manual upload. A column that already exists makes the ALTER TABLE throw, and
    // the exception is caught here -- the schema is already current.
    try {
        const AutoDatabaseConnection connection(*m_database);
        Query alter(connection.connection(),
                    "ALTER TABLE " + String(nodeTable) + " ADD COLUMN certificate TEXT");
        alter.exec();
    } catch (const Exception&) {
        // Column already exists.
    }

    // Added with the queue limits moving out of the configuration file. Nullable and without a
    // default on purpose: a row written before this holds no opinion, and the file decides for it.
    // A default would silently overwrite the limits of every node that is already installed.
    for (const auto* column: {"queue_max_size int", "queue_max_inflight int", "queue_max_bytes bigint", "logging_json text",
                                    "limits_send_threads int", "limits_receive_threads int",
                                    "limits_delivery_threads int", "limits_max_topic_alias int",
                                    "limits_max_packet_size bigint",
                                    "limits_memory_limit bigint",
                                    "limits_global_max_clients int", "limits_global_max_connections int",
                                    "limits_persistent_client_expiration int", "limits_max_keepalive int",
                                    "limits_allow_duplicate_messages int", "limits_allow_duplicate_clientids int",
                                    "limits_protocol_policy_json text", "listeners_json text",
                                    "web_listener_port int", "web_encrypted int", "web_whitelist text",
                                    "web_settings_json text",
                                    "persist_enabled int", "persist_ack_after_store int", "persist_clean_start int",
                                    "persist_max_redis_connections int", "persist_max_queued_writes int",
                                    "bridges_json text"})
    {
        try {
            const AutoDatabaseConnection connection(*m_database);
            Query alter(connection.connection(), "ALTER TABLE " + String(nodeTable) + " ADD COLUMN " + column);
            alter.exec();
        } catch (const Exception&) {
            // Column already exists.
        }
    }

    // Invitations were replaced by direct admission through the shared accounts database.
    if (tableExists("xmq_cluster_invitation"))
    {
        executeStatement("DROP TABLE IF EXISTS xmq_cluster_invitation");
    }
    // Preserve old node configurations, but an outstanding offer never grants membership.
    executeStatement("UPDATE xmq_node SET state = 'Standalone', cluster_enabled = 0 "
                     "WHERE state IN ('Not Clustered', 'Invited', 'Refused', 'Expired')");
}

optional<ClusterStore::Node> ClusterStore::node(const String& nodeId)
{
    const AutoDatabaseConnection connection(*m_database);
    Query query(connection.connection(),
                "SELECT " + String(string(nodeColumns)) + " FROM " + String(nodeTable) + " WHERE node_id = :node_id");
    query.param("node_id") = nodeId;
    query.open();

    if (query.eof())
    {
        query.close();
        return nullopt;
    }

    auto result = readNode(query);
    query.close();
    return result;
}

optional<ClusterStore::Node> ClusterStore::nodeByName(const String& name)
{
    const AutoDatabaseConnection connection(*m_database);
    Query query(connection.connection(),
                "SELECT " + String(string(nodeColumns)) + " FROM " + String(nodeTable) + " WHERE name = :name");
    query.param("name") = name;
    query.open();

    if (query.eof())
    {
        query.close();
        return nullopt;
    }

    auto result = readNode(query);
    query.close();
    return result;
}

void ClusterStore::updateLogging(const String& nodeId, const std::optional<String>& logging)
{
    const AutoDatabaseConnection connection(*m_database);
    Query update(connection.connection(),
                 "UPDATE " + String(nodeTable) + " SET logging_json = :logging_json WHERE node_id = :node_id");
    auto& parameter = update.param("logging_json");
    if (logging) parameter = *logging;
    else parameter.setNull(VariantDataType::VAR_TEXT);
    update.param("node_id") = nodeId;
    update.exec();
}

void ClusterStore::insertNode(const Node& node)
{
    // A SQLite file belongs to one machine. It may hold that machine's own settings row, but a
    // second node's row in the same file would be a cluster nobody can safely run.
    if (m_database->driverName().toLowerCase().starts_with("sqlite"))
    {
        const AutoDatabaseConnection countConnection(*m_database);
        Query                        count(countConnection.connection(), "SELECT count(*) AS count FROM " + String(nodeTable));
        count.open();
        const auto rows = count["count"].asInt64();
        count.close();
        if (rows > 0)
        {
            const auto current = this->node(node.m_nodeId);
            if (!current)
            {
                throw Exception("A SQLite database can hold only this node's row, not another node's settings");
            }
            updateNode(node);
            return;
        }
    }

    const AutoDatabaseConnection connection(*m_database);
    Query insert(connection.connection(),
                 "INSERT INTO " + String(nodeTable) +
                 " (node_id, name, host_port, state, last_error, redis_uri, database_uri,"
                 "  cluster_enabled, cluster_lease_seconds, cluster_links, certificate,"
                 "  queue_max_size, queue_max_inflight, queue_max_bytes, logging_json,"
                 "  limits_send_threads, limits_receive_threads, limits_delivery_threads,"
                 "  limits_max_topic_alias, limits_max_packet_size, limits_memory_limit,"
                 "  limits_global_max_clients, limits_global_max_connections,"
                 "  limits_persistent_client_expiration, limits_max_keepalive,"
                 "  limits_allow_duplicate_messages, limits_allow_duplicate_clientids,"
                 "  limits_protocol_policy_json, listeners_json,"
                 "  web_listener_port, web_encrypted, web_whitelist, web_settings_json,"
                 "  persist_enabled, persist_ack_after_store, persist_clean_start, persist_max_redis_connections,"
                 "  persist_max_queued_writes, bridges_json, updated_at)"
                 " VALUES (:node_id, :name, :host_port, :state, :last_error, :redis_uri, :database_uri,"
                 "  :cluster_enabled, :cluster_lease_seconds, :cluster_links, :certificate,"
                 "  :queue_max_size, :queue_max_inflight, :queue_max_bytes, :logging_json,"
                 "  :limits_send_threads, :limits_receive_threads, :limits_delivery_threads,"
                 "  :limits_max_topic_alias, :limits_max_packet_size, :limits_memory_limit,"
                 "  :limits_global_max_clients, :limits_global_max_connections,"
                 "  :limits_persistent_client_expiration, :limits_max_keepalive,"
                 "  :limits_allow_duplicate_messages, :limits_allow_duplicate_clientids,"
                 "  :limits_protocol_policy_json, :listeners_json,"
                 "  :web_listener_port, :web_encrypted, :web_whitelist, :web_settings_json,"
                 "  :persist_enabled, :persist_ack_after_store, :persist_clean_start, :persist_max_redis_connections,"
                 "  :persist_max_queued_writes, :bridges_json, :updated_at)");

    insert.param("node_id") = node.m_nodeId;
    insert.param("name") = node.m_name;
    insert.param("host_port") = node.m_hostPort;
    insert.param("state") = node.m_state;
    insert.param("last_error") = node.m_lastError;
    insert.param("redis_uri") = node.m_redisUri;
    insert.param("database_uri") = node.m_databaseUri;
    insert.param("cluster_enabled") = node.m_clusterEnabled ? 1 : 0;
    insert.param("cluster_lease_seconds") = node.m_leaseSeconds;
    insert.param("cluster_links") = node.m_links;
    insert.param("certificate") = node.m_certificate;
    bindQueueLimits(insert, node);
    auto& logging = insert.param("logging_json");
    if (node.m_logging) logging = *node.m_logging;
    else logging.setNull(VariantDataType::VAR_TEXT);
    insert.param("updated_at") = nowUtc();
    insert.exec();
}

void ClusterStore::updateNode(const Node& node)
{
    const AutoDatabaseConnection connection(*m_database);
    Query update(connection.connection(),
                 "UPDATE " + String(nodeTable) +
                 " SET name = :name, host_port = :host_port, state = :state, last_error = :last_error,"
                 "  redis_uri = :redis_uri, database_uri = :database_uri,"
                 "  cluster_enabled = :cluster_enabled, cluster_lease_seconds = :cluster_lease_seconds,"
                 "  cluster_links = :cluster_links, certificate = :certificate,"
                 "  queue_max_size = :queue_max_size, queue_max_inflight = :queue_max_inflight,"
                 "  queue_max_bytes = :queue_max_bytes,"
                 "  limits_send_threads = :limits_send_threads,"
                 "  limits_receive_threads = :limits_receive_threads,"
                 "  limits_delivery_threads = :limits_delivery_threads,"
                 "  limits_max_topic_alias = :limits_max_topic_alias,"
                 "  limits_max_packet_size = :limits_max_packet_size,"
                 "  limits_memory_limit = :limits_memory_limit,"
                 "  limits_global_max_clients = :limits_global_max_clients,"
                 "  limits_global_max_connections = :limits_global_max_connections,"
                 "  limits_persistent_client_expiration = :limits_persistent_client_expiration,"
                 "  limits_max_keepalive = :limits_max_keepalive,"
                 "  limits_allow_duplicate_messages = :limits_allow_duplicate_messages,"
                 "  limits_allow_duplicate_clientids = :limits_allow_duplicate_clientids,"
                 "  limits_protocol_policy_json = :limits_protocol_policy_json,"
                 "  listeners_json = :listeners_json,"
                 "  web_listener_port = :web_listener_port,"
                 "  web_encrypted = :web_encrypted,"
                 "  web_whitelist = :web_whitelist,"
                 "  web_settings_json = :web_settings_json,"
                 "  persist_enabled = :persist_enabled,"
                 "  persist_ack_after_store = :persist_ack_after_store,"
                 "  persist_clean_start = :persist_clean_start,"
                 "  persist_max_redis_connections = :persist_max_redis_connections,"
                 "  persist_max_queued_writes = :persist_max_queued_writes,"
                 "  bridges_json = :bridges_json,"
                 "  updated_at = :updated_at"
                 " WHERE node_id = :node_id");

    update.param("name") = node.m_name;
    update.param("host_port") = node.m_hostPort;
    update.param("state") = node.m_state;
    update.param("last_error") = node.m_lastError;
    update.param("redis_uri") = node.m_redisUri;
    update.param("database_uri") = node.m_databaseUri;
    update.param("cluster_enabled") = node.m_clusterEnabled ? 1 : 0;
    update.param("cluster_lease_seconds") = node.m_leaseSeconds;
    update.param("cluster_links") = node.m_links;
    update.param("certificate") = node.m_certificate;
    bindQueueLimits(update, node);
    update.param("updated_at") = nowUtc();
    update.param("node_id") = node.m_nodeId;
    update.exec();
}

void ClusterStore::removeNode(const String& nodeId)
{
    const AutoDatabaseConnection connection(*m_database);
    Query                        remove(connection.connection(), "DELETE FROM " + String(nodeTable) + " WHERE node_id = :node_id");
    remove.param("node_id") = nodeId;
    remove.exec();
}

std::vector<ClusterStore::PskIdentity> ClusterStore::pskIdentities()
{
    std::vector<PskIdentity> identities;
    if (!tableExists(String(pskTable)))
    {
        return identities;
    }

    const AutoDatabaseConnection connection(*m_database);
    Query query(connection.connection(),
                "SELECT identity, key_hex, enabled, deleted FROM " + String(pskTable) +
                " WHERE deleted IS NULL OR deleted = 0 ORDER BY identity");
    query.open();
    while (!query.eof())
    {
        PskIdentity identity;
        identity.m_identity = query["identity"].asString();
        identity.m_keyHex = query["key_hex"].asString();
        identity.m_enabled = query["enabled"].isNull() || query["enabled"].asInteger() != 0;
        identity.m_deleted = false;
        identities.push_back(std::move(identity));
        query.next();
    }
    query.close();
    return identities;
}

int64_t ClusterStore::databaseNowMs() const
{
    const AutoDatabaseConnection connection(*m_database);
    Query query(connection.connection(),
                "SELECT " + databaseNowExpression(m_database->driverName().toLowerCase()) + " AS now_ms");
    query.open();
    if (query.eof())
    {
        query.close();
        throw Exception("The database did not answer what time it is");
    }
    const auto now = query["now_ms"].asInt64();
    query.close();
    return now;
}

int64_t ClusterStore::pskCursor() const
{
    return databaseNowMs() - pskCursorWindowMs;
}

std::vector<ClusterStore::PskIdentity> ClusterStore::pskChangesSince(const int64_t cursor)
{
    std::vector<PskIdentity> changes;
    if (!tableExists(String(pskTable)))
    {
        return changes;
    }

    const AutoDatabaseConnection connection(*m_database);
    Query query(connection.connection(),
                "SELECT identity, key_hex, enabled, deleted FROM " + String(pskTable) +
                " WHERE updated_at_ms >= :cursor ORDER BY updated_at_ms");
    query.param("cursor") = static_cast<int64_t>(cursor);
    query.open();
    while (!query.eof())
    {
        PskIdentity identity;
        identity.m_identity = query["identity"].asString();
        identity.m_keyHex = query["key_hex"].asString();
        identity.m_enabled = query["enabled"].isNull() || query["enabled"].asInteger() != 0;
        identity.m_deleted = !query["deleted"].isNull() && query["deleted"].asInteger() != 0;
        changes.push_back(std::move(identity));
        query.next();
    }
    query.close();
    return changes;
}

void ClusterStore::prunePskTombstones(const int retentionDays)
{
    if (!tableExists(String(pskTable)))
    {
        return;
    }

    const auto  now = databaseNowMs();
    const auto  cutoff = now - static_cast<int64_t>(retentionDays) * 24 * 60 * 60 * 1000;
    const AutoDatabaseConnection connection(*m_database);
    Query remove(connection.connection(),
                 "DELETE FROM " + String(pskTable) +
                 " WHERE deleted <> 0 AND updated_at_ms < :cutoff");
    remove.param("cutoff") = static_cast<int64_t>(cutoff);
    remove.exec();
}

void ClusterStore::setPskIdentity(const PskIdentity& identity)
{
    // The old row goes for real, not as a tombstone: this write replaces it, and the insert below
    // is the record a node has to read. A leftover tombstone would also block the primary key.
    if (tableExists(String(pskTable)))
    {
        const AutoDatabaseConnection connection(*m_database);
        Query drop(connection.connection(),
                   "DELETE FROM " + String(pskTable) + " WHERE identity = :identity");
        drop.param("identity") = identity.m_identity;
        drop.exec();
    }

    const auto                   now = databaseNowMs();
    const AutoDatabaseConnection connection(*m_database);
    Query insert(connection.connection(),
                 "INSERT INTO " + String(pskTable) + " (identity, key_hex, enabled, deleted, updated_at_ms)"
                 " VALUES (:identity, :key_hex, :enabled, 0, :updated_at_ms)");
    insert.param("identity") = identity.m_identity;
    insert.param("key_hex") = identity.m_keyHex;
    insert.param("enabled") = identity.m_enabled ? 1 : 0;
    insert.param("updated_at_ms") = static_cast<int64_t>(now);
    insert.exec();
}

void ClusterStore::removePskIdentity(const String& identity)
{
    if (!tableExists(String(pskTable)))
    {
        return;
    }

    // A tombstone, not a delete: a node that has not read this row yet has to hear that the device
    // is gone. The row itself is dropped later by prunePskTombstones().
    const auto                   now = databaseNowMs();
    const AutoDatabaseConnection connection(*m_database);
    Query remove(connection.connection(),
                 "UPDATE " + String(pskTable) +
                 " SET deleted = 1, key_hex = '', updated_at_ms = :updated_at_ms"
                 " WHERE identity = :identity");
    remove.param("identity") = identity;
    remove.param("updated_at_ms") = static_cast<int64_t>(now);
    remove.exec();
}

void ClusterStore::removeConfiguration(const String& nodeId)
{
    auto existing = node(nodeId);
    if (!existing)
    {
        throw Exception("No such node configuration.");
    }
    auto removed = *existing;
    removed.m_name = "removed-" + nodeId;
    removed.m_hostPort = "";
    removed.m_state = "Removed";
    removed.m_lastError = "Configuration explicitly removed by an administrator.";
    removed.m_clusterEnabled = false;
    removed.m_leaseSeconds = 0;
    removed.m_links = 0;
    removed.m_redisUri = "";
    removed.m_databaseUri = "";
    removed.m_certificate = "";
    updateNode(removed); // Tombstone first: a failure must not allow silent recreation.
}

vector<ClusterStore::Node> ClusterStore::nodes()
{
    const AutoDatabaseConnection connection(*m_database);
    Query query(connection.connection(),
                "SELECT " + String(string(nodeColumns)) + " FROM " + String(nodeTable) + " WHERE state <> 'Removed' ORDER BY name");
    query.open();

    vector<Node> result;
    while (!query.eof())
    {
        result.push_back(readNode(query));
        query.next();
    }
    query.close();
    return result;
}

pair<String, String> ClusterStore::stateOf(const String& nodeId)
{
    const AutoDatabaseConnection connection(*m_database);
    Query query(connection.connection(),
                "SELECT state, last_error FROM " + String(nodeTable) + " WHERE node_id = :node_id");
    query.param("node_id") = nodeId;
    query.open();

    if (query.eof())
    {
        query.close();
        return {};
    }

    auto result = make_pair(query["state"].asString(), query["last_error"].asString());
    query.close();
    return result;
}

} // namespace xmq
