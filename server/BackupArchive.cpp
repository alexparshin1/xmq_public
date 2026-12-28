/*
 * This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at https://mozilla.org/MPL/2.0/.
 */

#include "BackupArchive.h"

#include "Settings/ClusterStore.h"
#include "Settings/ConfigurationStore.h"
#include "Settings/Settings.h"
#include "Settings/UriSecret.h"
#include "Settings/UserStore.h"
#include "MetricsHistory.h"
#include "Cluster/NodeIdentity.h"
#include "common/DirectoryNames.h"
#include "common/ZipArchive.h"
#include "storage/RedisStorage.h"
#include "storage/SQLStorage.h"
#include "storage/StorageBackend.h"

#include "base/xmq-config.h"
#include "base/xmq.h"

#include <sptk5/Base64.h>
#include <sptk5/DateTime.h>
#include <sptk5/Exception.h>
#include <sptk5/cdatabase>
#include <sptk5/xdoc/Document.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <ctime>
#include <cctype>
#include <filesystem>
#include <fstream>
#include <map>
#include <set>
#include <sstream>
#include <string>
#include <string_view>
#include <vector>
#include <unordered_map>

using namespace std;
using namespace sptk;

namespace xmq {

namespace {

namespace fs = std::filesystem;

// ---------------------------------------------------------------------------
// Small text / JSON helpers
// ---------------------------------------------------------------------------

string jsonQuote(const string_view value)
{
    string out = "\"";
    for (const auto character: value)
    {
        const auto byte = static_cast<unsigned char>(character);
        switch (byte)
        {
            case '"': out += "\\\""; break;
            case '\\': out += "\\\\"; break;
            case '\b': out += "\\b"; break;
            case '\f': out += "\\f"; break;
            case '\n': out += "\\n"; break;
            case '\r': out += "\\r"; break;
            case '\t': out += "\\t"; break;
            default:
                if (byte < 0x20)
                {
                    char buffer[7];
                    snprintf(buffer, sizeof(buffer), "\\u%04x", byte);
                    out += buffer;
                }
                else
                {
                    out.push_back(character);
                }
                break;
        }
    }
    out += "\"";
    return out;
}

string lowerAscii(string value)
{
    for (auto& character: value)
    {
        character = static_cast<char>(tolower(static_cast<unsigned char>(character)));
    }
    return value;
}

string toString(const String& value)
{
    return {value.c_str(), value.size()};
}

string nodeString(const xdoc::SNode& node, const char* name)
{
    const auto child = node ? node->findFirst(name, xdoc::SearchMode::ImmediateChild) : nullptr;
    return child ? toString(child->getString()) : string {};
}

xdoc::SNode child(xdoc::SNode node, const char* name)
{
    return node ? node->findFirst(name, xdoc::SearchMode::ImmediateChild) : nullptr;
}

xdoc::SNode objectSection(const xdoc::SNode& parent, const char* name)
{
    auto section = child(parent, name);
    if (!section)
    {
        section = parent->pushNode(name, xdoc::Node::Type::Object);
    }
    return section;
}

string exportJson(const xdoc::Document& document, const bool pretty = true)
{
    Buffer output;
    document.exportTo(xdoc::DataFormat::JSON, output, pretty);
    return {output.c_str(), output.bytes()};
}

string readFile(const fs::path& path)
{
    ifstream input(path, ios::binary);
    if (!input)
    {
        throw Exception("Cannot read file " + path.string());
    }
    input.seekg(0, ios::end);
    const auto size = input.tellg();
    if (size < 0)
    {
        throw Exception("Cannot determine the size of file " + path.string());
    }
    input.seekg(0, ios::beg);
    string content(static_cast<size_t>(size), '\0');
    if (size > 0)
    {
        input.read(content.data(), static_cast<streamsize>(content.size()));
        content.resize(static_cast<size_t>(input.gcount()));
    }
    return content;
}

string nowIso()
{
    return toString(DateTime::Now().isoDateTimeString(DateTime::PrintAccuracy::MILLISECONDS, true));
}

string safeComponent(const string& value)
{
    string result = value.empty() ? "node" : value;
    for (auto& character: result)
    {
        if (!isalnum(static_cast<unsigned char>(character)) && character != '-' && character != '_')
        {
            character = '_';
        }
    }
    return result;
}

string localArchiveStamp()
{
    const auto now = std::time(nullptr);
    tm         local {};
#ifdef _WIN32
    localtime_s(&local, &now);
#else
    localtime_r(&now, &local);
#endif
    char buffer[40];
    strftime(buffer, sizeof(buffer), "%Y-%m-%d-%H-%M", &local);
    return buffer;
}

string base64Encode(const string& bytes)
{
    Buffer buffer(bytes.data(), bytes.size());
    String encoded;
    Base64::encode(encoded, buffer);
    return toString(encoded);
}

fs::path identityPath(const Settings& settings)
{
    const auto configurationPath = settings.configurationPath();
    if (configurationPath.empty())
    {
        return {};
    }
    return fs::path(configurationPath).replace_filename(cluster::NodeIdentity::FileName);
}

string nodeIdentity(const Settings& settings)
{
    const auto path = identityPath(settings);
    if (path.empty())
    {
        return {};
    }
    return cluster::NodeIdentity::load(path);
}

// ---------------------------------------------------------------------------
// Logical configuration database dump
// ---------------------------------------------------------------------------

enum class ColumnType
{
    Text,
    Int,
    Double
};

struct Column
{
    const char* name;
    ColumnType  type;
    bool        nullable {true};
};

struct Table
{
    const char*         name;
    vector<Column>      columns;
};

const vector<Table>& configurationTables()
{
    static const vector<Table> tables {
        {"xmq_cluster_credential", {
            {"id", ColumnType::Int}, {"secret", ColumnType::Text, false}}},
        {"xmq_user_group", {
            {"id", ColumnType::Int}, {"name", ColumnType::Text, false}, {"revision", ColumnType::Int},
            {"updated_at", ColumnType::Text}, {"updated_by", ColumnType::Text}}},
        {"xmq_user", {
            {"id", ColumnType::Int}, {"username", ColumnType::Text, false}, {"password", ColumnType::Text, false},
            {"is_enabled", ColumnType::Int}, {"revision", ColumnType::Int},
            {"updated_at", ColumnType::Text}, {"updated_by", ColumnType::Text}}},
        {"xmq_user_to_user_group", {
            {"user_id", ColumnType::Int}, {"user_group_id", ColumnType::Int}}},
        {"xmq_permissions_policy", {
            {"id", ColumnType::Int}, {"default_deny", ColumnType::Int}}},
        {"xmq_acl_rule", {
            {"id", ColumnType::Int}, {"group_name", ColumnType::Text, false}, {"action", ColumnType::Text, false},
            {"deny", ColumnType::Int}, {"topic_filter", ColumnType::Text, false},
            {"source", ColumnType::Text}, {"source_ref", ColumnType::Text},
            {"check_order", ColumnType::Int}, {"is_pattern", ColumnType::Int},
            {"revision", ColumnType::Int}, {"updated_at", ColumnType::Text},
            {"updated_by", ColumnType::Text}}},
        {"xmq_store_version", {
            {"version", ColumnType::Int}, {"updated_at", ColumnType::Text}}},
        {"xmq_node", {
            {"node_id", ColumnType::Text, false}, {"name", ColumnType::Text, false},
            {"host_port", ColumnType::Text, false}, {"state", ColumnType::Text, false},
            {"last_error", ColumnType::Text}, {"redis_uri", ColumnType::Text},
            {"database_uri", ColumnType::Text}, {"cluster_enabled", ColumnType::Int},
            {"cluster_lease_seconds", ColumnType::Int}, {"cluster_links", ColumnType::Int},
            {"certificate", ColumnType::Text}, {"queue_max_size", ColumnType::Int},
            {"queue_max_inflight", ColumnType::Int}, {"queue_max_inflight_bytes", ColumnType::Int},
            {"queue_max_bytes", ColumnType::Int}, {"logging_json", ColumnType::Text},
            {"limits_send_threads", ColumnType::Int}, {"limits_receive_threads", ColumnType::Int},
            {"limits_delivery_threads", ColumnType::Int},
            {"limits_max_topic_alias", ColumnType::Int},
            {"limits_max_packet_size", ColumnType::Int},
            {"limits_message_size_limit", ColumnType::Int},
            {"limits_memory_limit", ColumnType::Int},
            {"limits_global_max_clients", ColumnType::Int},
            {"limits_global_max_connections", ColumnType::Int},
            {"limits_persistent_client_expiration", ColumnType::Int},
            {"limits_max_keepalive", ColumnType::Int},
            {"limits_allow_duplicate_messages", ColumnType::Int},
            {"limits_allow_duplicate_clientids", ColumnType::Int},
            {"limits_protocol_policy_json", ColumnType::Text},
            {"listeners_json", ColumnType::Text}, {"web_listener_port", ColumnType::Int},
            {"web_encrypted", ColumnType::Int}, {"web_whitelist", ColumnType::Text},
            {"web_settings_json", ColumnType::Text}, {"persist_enabled", ColumnType::Int},
            {"persist_ack_after_store", ColumnType::Int},
            {"persist_clean_start", ColumnType::Int},
            {"persist_max_redis_connections", ColumnType::Int},
            {"persist_max_queued_writes", ColumnType::Int},
            {"bridges_json", ColumnType::Text}, {"alerts_json", ColumnType::Text},
            {"updated_at", ColumnType::Text}}},
        {"xmq_listener", {
            {"listener_id", ColumnType::Int}, {"node_id", ColumnType::Text, false},
            {"name", ColumnType::Text}, {"bind_ip", ColumnType::Text}, {"path", ColumnType::Text},
            {"port", ColumnType::Int}, {"threads", ColumnType::Int},
            {"protocol", ColumnType::Text}, {"enable", ColumnType::Int},
            {"whitelist", ColumnType::Text}, {"proxy_protocol", ColumnType::Text},
            {"allow_anonymous", ColumnType::Int}, {"protocol_versions", ColumnType::Text},
            {"clientid_prefixes", ColumnType::Text},
            {"allow_zero_length_clientid", ColumnType::Int},
            {"auto_id_prefix", ColumnType::Text},
            {"use_identity_as_username", ColumnType::Int},
            {"max_connections", ColumnType::Int}, {"certfile", ColumnType::Text},
            {"keyfile", ColumnType::Text}, {"cafile", ColumnType::Text},
            {"crlfile", ColumnType::Text}, {"verify_depth", ColumnType::Text},
            {"max_qos", ColumnType::Int}, {"use_username_as_clientid", ColumnType::Int},
            {"max_topic_alias_broker", ColumnType::Int}, {"socket_domain", ColumnType::Text}}},
        {"xmq_psk_identity", {
            {"identity", ColumnType::Text, false}, {"key_hex", ColumnType::Text},
            {"enabled", ColumnType::Int}, {"deleted", ColumnType::Int},
            {"updated_at_ms", ColumnType::Int}}},
        {"xmq_extension_instance", {
            {"node_id", ColumnType::Text, false}, {"extension", ColumnType::Text, false},
            {"extension_instance", ColumnType::Text, false}, {"name", ColumnType::Text, false},
            {"enabled", ColumnType::Int}, {"settings_json", ColumnType::Text, false}}},
        {"xmq_metric_history", {
            {"node_id", ColumnType::Text, false}, {"ts", ColumnType::Int},
            {"clients_connected", ColumnType::Int}, {"messages_sent", ColumnType::Int},
            {"publish_received", ColumnType::Int}, {"publish_sent", ColumnType::Int},
            {"publish_dropped", ColumnType::Int}, {"queue_send", ColumnType::Int},
            {"queue_delivery", ColumnType::Int}, {"messages_received", ColumnType::Int},
            {"bytes_received", ColumnType::Int}, {"bytes_sent", ColumnType::Int},
            {"cpu_percent_total", ColumnType::Double},
            {"cpu_percent_process", ColumnType::Double},
            {"memory_used", ColumnType::Int}, {"memory_available", ColumnType::Int},
            {"memory_used_by_process", ColumnType::Int}}}
    };
    return tables;
}

bool tableExists(const AutoDatabaseConnection& connection, const string& table)
{
    try
    {
        Query probe(connection.connection(), String("SELECT count(*) FROM ") + table);
        probe.open();
        probe.close();
        return true;
    }
    catch (const Exception&)
    {
        return false;
    }
}

string dumpConfigurationDatabase(const shared_ptr<DatabaseConnectionPool>& database,
                                 map<string, size_t>&                    counts)
{
    if (!database)
    {
        throw Exception("The configuration database is not available");
    }
    string jsonLines;
    // One connection and one read transaction: all tables are read from the same snapshot, so a
    // concurrent write cannot leave the dump with a user from before it and an ACL rule from
    // after it. The broker is paused during a backup, and this is the second line of defence
    // for a writer that is not the broker's own path.
    const AutoDatabaseConnection connection(*database);
    connection.beginTransaction();
    try
    {
        if (database->driverName().toLowerCase().starts_with("postgres"))
        {
            // Simple-query protocol: PostgreSQL rejects SET TRANSACTION when it is sent as an
            // extended-protocol statement, because Parse/Bind already counts as a query.
            Strings isolation {"SET TRANSACTION ISOLATION LEVEL REPEATABLE READ"};
            connection.executeBatchSQL(isolation);
        }
        for (const auto& table: configurationTables())
        {
            if (!tableExists(connection, table.name))
            {
                counts[table.name] = 0;
                continue;
            }
            string columns;
            for (size_t index = 0; index < table.columns.size(); ++index)
            {
                if (index > 0)
                {
                    columns += ", ";
                }
                columns += table.columns[index].name;
            }
            Query query(connection.connection(),
                        String("SELECT ") + columns + " FROM " + table.name);
            query.open();
            size_t rows = 0;
            while (!query.eof())
            {
                string row = "{\"table\":" + jsonQuote(table.name) + ",\"row\":{";
                for (size_t index = 0; index < table.columns.size(); ++index)
                {
                    const auto& column = table.columns[index];
                    if (index > 0)
                    {
                        row += ",";
                    }
                    row += jsonQuote(column.name) + ":";
                    const auto& field = query[column.name];
                    if (field.isNull())
                    {
                        if (column.type == ColumnType::Text && !column.nullable)
                        {
                            row += jsonQuote("");
                        }
                        else
                        {
                            row += "null";
                        }
                    }
                    else if (column.type == ColumnType::Text)
                    {
                        row += jsonQuote(toString(field.asString()));
                    }
                    else if (column.type == ColumnType::Int)
                    {
                        row += to_string(field.asInt64());
                    }
                    else
                    {
                        char value[64];
                        snprintf(value, sizeof(value), "%.17g", field.asFloat());
                        row += value;
                    }
                }
                row += "}}\n";
                jsonLines += row;
                ++rows;
                query.next();
            }
            query.close();
            counts[table.name] = rows;
        }
        connection.commitTransaction();
    }
    catch (...)
    {
        try
        {
            connection.rollbackTransaction();
        }
        catch (...)
        {
        }
        throw;
    }
    return jsonLines;
}

// ---------------------------------------------------------------------------
// Persistent record dump
// ---------------------------------------------------------------------------

struct StorageRecord
{
    RecordKind         kind {};
    vector<string>     parts;
    string             value;
};

string recordKindName(const RecordKind kind)
{
    switch (kind)
    {
        case RecordKind::Session: return "Session";
        case RecordKind::SessionMessage: return "SessionMessage";
        case RecordKind::SessionQos2: return "SessionQos2";
        case RecordKind::SessionOwner: return "SessionOwner";
        case RecordKind::NodeSession: return "NodeSession";
        case RecordKind::Retained: return "Retained";
        case RecordKind::NodeRecord: return "NodeRecord";
        case RecordKind::RawString: return "RawString";
        case RecordKind::RawHash: return "RawHash";
        case RecordKind::RawSet: return "RawSet";
    }
    return "Unknown";
}

const vector<RecordKind>& backupRecordKinds()
{
    static const vector<RecordKind> kinds {
        RecordKind::Session, RecordKind::SessionMessage, RecordKind::SessionQos2,
        RecordKind::SessionOwner, RecordKind::NodeSession, RecordKind::Retained,
        RecordKind::NodeRecord
    };
    return kinds;
}

vector<StorageRecord> collectStorageRecords(StorageBackend& backend, const bool includeRuntimeRegistry = true)
{
    vector<StorageRecord> records;
    for (const auto kind: backupRecordKinds())
    {
        if (!includeRuntimeRegistry && kind == RecordKind::NodeRecord)
        {
            // A cluster node's connection record is runtime state, rebuilt on rejoin and never
            // part of a consistent cluster snapshot.
            continue;
        }
        backend.forEach(storage::key(kind),
                        [&records, kind](const RecordKey& key, const RecordData& data)
                        {
                            const auto parsed = storage::parseKey(key);
                            if (parsed.kind != kind)
                            {
                                return;
                            }
                            StorageRecord record;
                            record.kind = kind;
                            record.parts = parsed.parts;
                            record.value.assign(data.c_str(), data.bytes());
                            records.push_back(std::move(record));
                        });
    }
    sort(records.begin(), records.end(), [](const StorageRecord& left, const StorageRecord& right)
    {
        if (left.kind != right.kind)
        {
            return static_cast<int>(left.kind) < static_cast<int>(right.kind);
        }
        return left.parts < right.parts;
    });
    return records;
}

string dumpStorageRecords(const vector<StorageRecord>& records)
{
    string jsonLines;
    for (const auto& record: records)
    {
        string line = "{\"kind\":" + jsonQuote(recordKindName(record.kind)) + ",\"parts\":[";
        for (size_t index = 0; index < record.parts.size(); ++index)
        {
            if (index > 0)
            {
                line += ",";
            }
            line += jsonQuote(record.parts[index]);
        }
        line += "],\"value\":" + jsonQuote(base64Encode(record.value)) + "}\n";
        jsonLines += line;
    }
    return jsonLines;
}

// ---------------------------------------------------------------------------
// Configuration JSON transformations
// ---------------------------------------------------------------------------

bool isPathKey(const string& lower)
{
    return lower == "certfile" || lower == "keyfile" || lower == "cafile" ||
           lower == "crlfile" || lower == "psk_file";
}

bool isSecretKey(const string& lower)
{
    return lower.find("password") != string::npos ||
           lower.find("secret") != string::npos ||
           lower.find("token") != string::npos ||
           lower.find("passphrase") != string::npos ||
           lower.find("private_key") != string::npos ||
           lower.find("api_key") != string::npos ||
           lower == "psk" ||
           lower == "psk_key";
}

void sanitizeTemplateValue(const string& name, const xdoc::SNode& node)
{
    const auto lower = lowerAscii(name);
    if (isPathKey(lower) || isSecretKey(lower))
    {
        node->set(String(""));
        return;
    }
    const auto text = toString(node->getString());
    if (text.find("://") != string::npos)
    {
        node->set(String(UriSecret::hidden(text)));
    }
}

void sanitizeTemplateTree(const xdoc::SNode& node, const string& name)
{
    const auto type = node->type();
    if (type == xdoc::Node::Type::Object || type == xdoc::Node::Type::DocumentRoot ||
        type == xdoc::Node::Type::Array)
    {
        for (const auto& item: node->nodes())
        {
            const auto childName = type == xdoc::Node::Type::Array ? name : string(item->getName());
            sanitizeTemplateTree(item, childName);
        }
        return;
    }
    if (type == xdoc::Node::Type::Text || type == xdoc::Node::Type::CData)
    {
        sanitizeTemplateValue(name, node);
    }
}

void sanitizeTemplateConfiguration(xdoc::SNode root)
{
    root->remove("database_uri");
    root->remove("include_dir");

    if (const auto authentication = child(root, "authentication"))
    {
        authentication->remove("database_uri");
        authentication->remove("users");
    }

    if (const auto persistence = objectSection(root, "persistence"))
    {
        persistence->set("enabled", false);
        persistence->set("clean_start", false);
        persistence->set("ack_after_store", false);
        persistence->set("uri", String("redis://localhost:6379"));
        persistence->remove("redis_uri");
    }

    if (const auto cluster = child(root, "cluster"))
    {
        cluster->set("enabled", false);
        cluster->remove("nodes");
        cluster->remove("password");
        cluster->remove("database_uri");
    }

    if (const auto connections = child(root, "connections"))
    {
        if (const auto sslKeys = child(connections, "ssl_keys"))
        {
            sslKeys->set("certfile", String(""));
            sslKeys->set("keyfile", String(""));
            sslKeys->set("cafile", String(""));
            sslKeys->set("verify_depth", 0);
            sslKeys->remove("crlfile");
            sslKeys->remove("psk_file");
            sslKeys->remove("psk_source");
            sslKeys->remove("identity_field");
        }
        for (const auto& listener: connections->nodes("listener"))
        {
            for (const auto* key: {"certfile", "keyfile", "cafile", "crlfile"})
            {
                listener->remove(key);
            }
        }
    }

    if (const auto web = child(root, "web_service"))
    {
        web->set("certfile", String(""));
        web->set("keyfile", String(""));
        web->remove("description");
    }

    if (const auto prometheus = child(root, "prometheus"))
    {
        prometheus->set("enabled", false);
        prometheus->set("username", String(""));
        prometheus->set("password", String(""));
    }

    if (const auto otlp = child(root, "otlp"))
    {
        otlp->set("enabled", false);
        otlp->set("username", String(""));
        otlp->set("password", String(""));
        otlp->set("ca_file", String(""));
    }

    if (const auto bridges = child(root, "bridges"))
    {
        for (const auto& bridge: bridges->nodes())
        {
            bridge->set("enabled", false);
            bridge->set("password", String(""));
        }
    }

    if (const auto logging = child(root, "logging"))
    {
        logging->set("log_to", String("${ProgramData}/xmq_server.log"));
    }

    if (const auto audit = child(root, "audit"))
    {
        audit->set("path", String("${ProgramData}/audit.log"));
    }

    sanitizeTemplateTree(root, "");
}

string templateConfigurationJson(const Settings& settings)
{
    xdoc::Document document;
    document.load(String(settings.fullConfigurationJson()));
    sanitizeTemplateConfiguration(document.root());
    return exportJson(document, true);
}

string sanitizedExtensionFile(const string& content)
{
    xdoc::Document document;
    document.load(String(content));
    sanitizeTemplateTree(document.root(), "");
    return exportJson(document, true);
}

map<string, string> sanitizeSettingsMap(const map<string, string>& settings)
{
    map<string, string> result;
    for (const auto& [name, value]: settings)
    {
        const auto lower = lowerAscii(name);
        if (isPathKey(lower) || isSecretKey(lower))
        {
            result[name] = "";
        }
        else if (value.find("://") != string::npos)
        {
            result[name] = UriSecret::hidden(value);
        }
        else
        {
            result[name] = value;
        }
    }
    return result;
}

// ---------------------------------------------------------------------------
// File material
// ---------------------------------------------------------------------------

void collectPathValues(const xdoc::SNode& node, const string& name, vector<string>& values)
{
    const auto type = node->type();
    if (type == xdoc::Node::Type::Object || type == xdoc::Node::Type::DocumentRoot ||
        type == xdoc::Node::Type::Array)
    {
        for (const auto& item: node->nodes())
        {
            const auto childName = type == xdoc::Node::Type::Array ? name : string(item->getName());
            collectPathValues(item, childName, values);
        }
        return;
    }
    if (type == xdoc::Node::Type::Text || type == xdoc::Node::Type::CData)
    {
        if (isPathKey(lowerAscii(name)))
        {
            const auto text = toString(node->getString());
            if (!text.empty())
            {
                values.push_back(text);
            }
        }
    }
}

vector<string> configurationFileCandidates(const Settings& settings)
{
    xdoc::Document document;
    document.load(String(settings.fullConfigurationJson()));
    vector<string> values;
    collectPathValues(document.root(), "", values);
    vector<string> unique;
    set<string> seen;
    const auto configurationDirectory = settings.configurationPath().empty()
                                            ? fs::path()
                                            : fs::path(settings.configurationPath()).parent_path();
    for (const auto& value: values)
    {
        fs::path path(value);
        if (path.is_relative() && !configurationDirectory.empty())
        {
            path = configurationDirectory / path;
        }
        const auto key = path.lexically_normal().string();
        if (seen.insert(key).second)
        {
            unique.push_back(key);
        }
    }
    return unique;
}

void addExtensionFiles(const fs::path& configurationPath, const bool sanitize, vector<ZipEntry>& files)
{
    if (configurationPath.empty())
    {
        return;
    }
    const auto directory = configurationPath.parent_path();
    const auto addFile = [&](const fs::path& file, const string& archivePath)
    {
        error_code error;
        if (!fs::is_regular_file(file, error))
        {
            return;
        }
        auto content = readFile(file);
        if (sanitize)
        {
            content = sanitizedExtensionFile(content);
        }
        files.push_back({archivePath, std::move(content)});
    };
    addFile(directory / "xmq_extensions.conf", "xmq_extensions.conf");
    error_code error;
    const auto fragments = directory / "xmq_extensions.d";
    if (fs::is_directory(fragments, error))
    {
        vector<fs::path> paths;
        for (const auto& entry: fs::directory_iterator(fragments, error))
        {
            if (!error && entry.is_regular_file(error) && entry.path().extension() == ".conf")
            {
                paths.push_back(entry.path());
            }
        }
        sort(paths.begin(), paths.end());
        for (const auto& path: paths)
        {
            addFile(path, "xmq_extensions.d/" + path.filename().string());
        }
    }
}

// ---------------------------------------------------------------------------
// Cluster persistent data and per-node local artefacts
// ---------------------------------------------------------------------------

string clusterFormName(const RedisStorage::ClusterKeyEntry::Form form)
{
    switch (form)
    {
        case RedisStorage::ClusterKeyEntry::Form::String: return "string";
        case RedisStorage::ClusterKeyEntry::Form::Hash: return "hash";
        case RedisStorage::ClusterKeyEntry::Form::Set: return "set";
        case RedisStorage::ClusterKeyEntry::Form::SortedSet: return "zset";
    }
    return "string";
}

RedisStorage::ClusterKeyEntry::Form clusterFormFromName(const string& name)
{
    if (name == "string") return RedisStorage::ClusterKeyEntry::Form::String;
    if (name == "hash") return RedisStorage::ClusterKeyEntry::Form::Hash;
    if (name == "set") return RedisStorage::ClusterKeyEntry::Form::Set;
    if (name == "zset") return RedisStorage::ClusterKeyEntry::Form::SortedSet;
    throw Exception("Cluster state entry has unknown form '" + name + "'");
}

string dumpClusterKeys(const vector<RedisStorage::ClusterKeyEntry>& entries)
{
    string lines;
    for (const auto& entry: entries)
    {
        xdoc::Document document;
        const auto     root = document.root();
        root->set("key", entry.key);
        root->set("form", clusterFormName(entry.form));
        if (entry.form == RedisStorage::ClusterKeyEntry::Form::String)
        {
            root->set("value", base64Encode(entry.value));
        }
        else if (entry.form == RedisStorage::ClusterKeyEntry::Form::Hash ||
                 entry.form == RedisStorage::ClusterKeyEntry::Form::Set)
        {
            const auto fields = root->pushNode("fields", xdoc::Node::Type::Array);
            for (const auto& [name, value]: entry.fields)
            {
                const auto item = fields->pushNode("", xdoc::Node::Type::Object);
                item->set("name", name);
                if (entry.form == RedisStorage::ClusterKeyEntry::Form::Hash)
                {
                    item->set("value", base64Encode(value));
                }
            }
        }
        else
        {
            const auto scored = root->pushNode("scored", xdoc::Node::Type::Array);
            for (const auto& [member, score]: entry.scored)
            {
                char number[64];
                snprintf(number, sizeof(number), "%.17g", score);
                const auto item = scored->pushNode("", xdoc::Node::Type::Object);
                item->set("member", member);
                item->set("score", string(number));
            }
        }
        lines += exportJson(document, false);
        lines += "\n";
    }
    return lines;
}

vector<RedisStorage::ClusterKeyEntry> parseClusterKeys(const string& text)
{
    vector<RedisStorage::ClusterKeyEntry> entries;
    size_t                                lineStart = 0;
    while (lineStart < text.size())
    {
        auto lineEnd = text.find('\n', lineStart);
        if (lineEnd == string::npos)
        {
            lineEnd = text.size();
        }
        const string line = text.substr(lineStart, lineEnd - lineStart);
        lineStart = lineEnd + 1;
        if (line.find_first_not_of(" \t\r\n") == string::npos)
        {
            continue;
        }
        xdoc::Document document;
        document.load(String(line));
        const auto root = document.root();
        RedisStorage::ClusterKeyEntry entry;
        entry.key = nodeString(root, "key");
        if (entry.key.empty())
        {
            throw Exception("Cluster state entry has no key");
        }
        entry.form = clusterFormFromName(nodeString(root, "form"));
        if (entry.form == RedisStorage::ClusterKeyEntry::Form::String)
        {
            Buffer decoded;
            const auto value = child(root, "value");
            if (value)
            {
                Base64::decode(decoded, value->getString());
                entry.value.assign(decoded.c_str(), decoded.bytes());
            }
        }
        else if (entry.form == RedisStorage::ClusterKeyEntry::Form::Hash ||
                 entry.form == RedisStorage::ClusterKeyEntry::Form::Set)
        {
            if (const auto fields = child(root, "fields"))
            {
                for (const auto& item: fields->nodes())
                {
                    const auto name = nodeString(item, "name");
                    string value;
                    if (entry.form == RedisStorage::ClusterKeyEntry::Form::Hash)
                    {
                        Buffer decoded;
                        if (const auto valueNode = child(item, "value"))
                        {
                            Base64::decode(decoded, valueNode->getString());
                            value.assign(decoded.c_str(), decoded.bytes());
                        }
                    }
                    entry.fields[name] = std::move(value);
                }
            }
        }
        else
        {
            if (const auto scored = child(root, "scored"))
            {
                for (const auto& item: scored->nodes())
                {
                    entry.scored.emplace_back(nodeString(item, "member"),
                                              stod(nodeString(item, "score")));
                }
            }
        }
        entries.push_back(std::move(entry));
    }
    return entries;
}

// ---------------------------------------------------------------------------
// Template database
// ---------------------------------------------------------------------------

class TempDirectory
{
public:
    explicit TempDirectory(const string& label)
    {
        static atomic<unsigned long long> counter {0};
        error_code                        error;
        for (int attempt = 0; attempt < 100; ++attempt)
        {
            const auto suffix = to_string(counter.fetch_add(1)) + "_" + to_string(attempt);
            m_path = DirectoryNames::tempDirectory() / ("xmq_" + label + "_" + suffix);
            if (fs::create_directory(m_path, error))
            {
                return;
            }
        }
        throw Exception("Cannot create a temporary directory for " + label);
    }

    ~TempDirectory()
    {
        error_code ignored;
        fs::remove_all(m_path, ignored);
    }

    TempDirectory(const TempDirectory&) = delete;
    TempDirectory& operator=(const TempDirectory&) = delete;

    [[nodiscard]] const fs::path& path() const { return m_path; }
    [[nodiscard]] fs::path        file(const string& name) const { return m_path / name; }

private:
    fs::path m_path;
};

string templateAlertsJson(const Settings& settings)
{
    xdoc::Document document;
    document.load(String("{}"));
    settings.m_alerts.exportTo(document.root(), "alerts");
    return exportJson(document, false);
}

string createTemplateDatabase(const Settings& settings, const string& templateNodeId)
{
    const auto sourcePool = settings.accountsPool();
    if (!sourcePool)
    {
        throw Exception("The configuration database is not available for template generation");
    }

    TempDirectory directory("template_db");
    const auto    databaseFile = directory.file("xmq_users.db");
    const auto    snapshotFile = directory.file("snapshot.db");
    string        snapshot;

    const auto package = [&]
    {
        const auto pool = make_shared<DatabaseConnectionPool>(DirectoryNames::sqliteUri(databaseFile), 4);
        {
            UserStore templateUsers(pool);
            templateUsers.createSchema();
            ClusterStore templateCluster(pool);
            templateCluster.createSchema();
            ConfigurationStore templateExtensions(pool, templateNodeId);
            templateExtensions.createSchema();

            UserStore sourceUsers(sourcePool);

            map<string, int64_t> groupIds;
            const auto [defaultId, administratorsId] = templateUsers.createStandardGroups();
            groupIds["Default"] = defaultId;
            groupIds["Administrators"] = administratorsId;
            for (const auto& group: sourceUsers.groups())
            {
                const auto name = toString(group.m_name);
                if (groupIds.contains(name))
                {
                    continue;
                }
                UserStore::Group copy;
                copy.m_name = group.m_name;
                copy.m_updatedAt = group.m_updatedAt;
                copy.m_updatedBy = group.m_updatedBy;
                groupIds[name] = templateUsers.addGroup(copy);
            }

            for (const auto& user: sourceUsers.users())
            {
                const auto username = toString(user.m_username);
                if (username == "cluster")
                {
                    continue; // the cluster account and credential are not part of a template
                }
                vector<int64_t> memberships;
                for (const auto& group: sourceUsers.groupsOfUser(user.m_id))
                {
                    if (const auto found = groupIds.find(toString(group.m_name)); found != groupIds.end())
                    {
                        memberships.push_back(found->second);
                    }
                }
                UserStore::User copy;
                copy.m_username = user.m_username;
                copy.m_password = ""; // empty verifier: the password is set on the new deployment
                copy.m_enabled = user.m_enabled;
                copy.m_updatedAt = user.m_updatedAt;
                copy.m_updatedBy = user.m_updatedBy;
                templateUsers.addUserWithGroups(copy, memberships);
            }
            templateUsers.replaceAclRules(sourceUsers.aclRules());
            templateUsers.setDefaultDeny(sourceUsers.defaultDeny());

            ClusterStore::Node node;
            node.m_nodeId = templateNodeId.c_str();
            node.m_name = settings.m_cluster.m_this_node.m_node_name;
            node.m_hostPort = settings.m_cluster.m_this_node.m_host_port;
            node.m_state = "Standalone";
            node.m_lastError = "";
            node.m_redisUri = "";
            node.m_databaseUri = "";
            node.m_clusterEnabled = false;
            node.m_leaseSeconds = 0;
            node.m_links = 0;
            node.m_certificate = "";
            node.m_alerts = templateAlertsJson(settings).c_str();
            templateCluster.insertNode(node);

            const auto sourceNodeId = nodeIdentity(settings);
            if (!sourceNodeId.empty())
            {
                ConfigurationStore sourceExtensions(sourcePool, sourceNodeId);
                for (auto row: sourceExtensions.list())
                {
                    row.m_settings = sanitizeSettingsMap(row.m_settings);
                    templateExtensions.insert(row);
                }
            }

            const AutoDatabaseConnection connection(*pool);
            Query vacuum(connection.connection(), "VACUUM INTO :destination");
            vacuum.param("destination") = snapshotFile.string();
            vacuum.exec();
        }
    };
    package();
    snapshot = readFile(snapshotFile);
    return snapshot;
}

// ---------------------------------------------------------------------------
// Manifest
// ---------------------------------------------------------------------------

void addContents(xdoc::SNode root, const vector<ZipEntry>& entries)
{
    const auto contents = root->pushNode("contents", xdoc::Node::Type::Array);
    for (const auto& entry: entries)
    {
        const auto item = contents->pushNode("", xdoc::Node::Type::Object);
        item->set("path", entry.path);
        item->set("size_bytes", static_cast<int64_t>(entry.content.size()));
    }
}

// ---------------------------------------------------------------------------
// Backup
// ---------------------------------------------------------------------------

StorageBackend* openOfflineStorage(const Settings& settings, shared_ptr<StorageBackend>& owner)
{
    if (settings.m_persistence.m_enabled.isNull() || !settings.m_persistence.m_enabled.asBool())
    {
        return nullptr;
    }
    const auto uri = toString(settings.m_persistence.m_redis_uri.asString());
    if (uri.empty())
    {
        return nullptr;
    }
    const auto& canonical = settings.m_persistence.m_max_storage_connections;
    const auto& legacy = settings.m_persistence.m_max_redis_connections;
    int connections = !canonical.isNull() ? static_cast<int>(canonical.asInteger())
                                          : static_cast<int>(legacy.asInteger());
    if (connections < 1)
    {
        connections = 2;
    }
    owner = createStorageBackend(uri, nullptr, static_cast<size_t>(connections), false);
    if (const auto redis = dynamic_pointer_cast<RedisStorage>(owner))
    {
        const auto nodeId = nodeIdentity(settings);
        if (!nodeId.empty() &&
            (settings.m_cluster.m_enabled.isNull() || !settings.m_cluster.m_enabled.asBool()) &&
            redis->membershipAt(redis->url(), nodeId) == 0)
        {
            redis->setSessionNamespace(nodeId + ":");
        }
    }
    owner->connect();
    return owner.get();
}

} // namespace

std::string defaultBackupDirectory(const Settings&)
{
    return (DirectoryNames::dataDirectory() / "backups").lexically_normal().string();
}

std::string defaultBackupFileName(const Settings& settings)
{
    const auto nodeName = toString(settings.m_cluster.m_this_node.m_node_name.asString());
    return "xmq-backup-" + safeComponent(nodeName) + "-" + localArchiveStamp() + ".zip";
}

std::string defaultTemplateFileName(const Settings& settings)
{
    const auto nodeName = toString(settings.m_cluster.m_this_node.m_node_name.asString());
    return "xmq-template-" + safeComponent(nodeName) + "-" + localArchiveStamp() + ".zip";
}

BackupArchiveResult createBackupArchive(const Settings& settings, StorageBackend* liveStorage,
                                         const ClusterBackupSnapshot* cluster)
{
    const auto createdAt = nowIso();
    const auto nodeName = toString(settings.m_cluster.m_this_node.m_node_name.asString());
    const auto nodeId = nodeIdentity(settings);
    const auto configurationPath = settings.configurationPath();

    BackupArchiveResult result;
    result.fileName = "xmq-backup-" + safeComponent(nodeName) + "-" + localArchiveStamp() + ".zip";

    vector<ZipEntry> entries;

    const auto fullConfiguration = settings.fullConfigurationJson();
    entries.push_back({"configuration.json", fullConfiguration});
    entries.push_back({cluster::NodeIdentity::FileName, nodeId + "\n"});

    addExtensionFiles(configurationPath, false, entries);

    map<string, size_t> tableCounts;
    const auto          configurationDatabase = dumpConfigurationDatabase(settings.accountsPool(), tableCounts);
    entries.push_back({"configuration-database.jsonl", configurationDatabase});

    vector<ZipEntry>                                     material;
    vector<pair<string, string>>                         materialSources;
    vector<string>                                       missingFiles;
    size_t                                               fileIndex = 0;
    for (const auto& source: configurationFileCandidates(settings))
    {
        error_code error;
        if (!fs::is_regular_file(source, error))
        {
            missingFiles.push_back(source);
            continue;
        }
        const auto path = fs::path(source);
        const auto name = "files/" + to_string(fileIndex++) + "-" + path.filename().string();
        material.push_back({name, readFile(path)});
        materialSources.emplace_back(source, name);
    }
    for (const auto& entry: material)
    {
        entries.push_back(entry);
    }

    shared_ptr<StorageBackend> ownedStorage;
    StorageBackend*            storage = liveStorage;
    if (!storage)
    {
        storage = openOfflineStorage(settings, ownedStorage);
    }
    vector<StorageRecord> records;
    if (storage)
    {
        records = collectStorageRecords(*storage, cluster == nullptr);
    }
    vector<RedisStorage::ClusterKeyEntry> clusterKeys;
    if (cluster != nullptr)
    {
        auto* redis = dynamic_cast<RedisStorage*>(storage);
        if (redis == nullptr)
        {
            if (ownedStorage)
            {
                ownedStorage->disconnect();
            }
            throw Exception("A cluster backup requires the shared Redis storage backend");
        }
        clusterKeys = redis->snapshotClusterData();
        entries.push_back({"cluster-state.jsonl", dumpClusterKeys(clusterKeys)});
    }
    if (ownedStorage)
    {
        ownedStorage->disconnect();
    }
    entries.push_back({"storage-records.jsonl", dumpStorageRecords(records)});

    if (cluster != nullptr)
    {
        for (const auto& node: cluster->nodes)
        {
            if (node.nodeId.empty() || node.bundle.empty())
            {
                throw Exception("Cluster backup node entry has no identity or local artefacts bundle");
            }
            const auto path = "cluster/nodes/" + safeComponent(node.nodeId) + ".zip";
            entries.push_back({path, node.bundle});
        }
    }

    map<string, size_t> recordCounts;
    for (const auto& record: records)
    {
        ++recordCounts[recordKindName(record.kind)];
    }

    {
        xdoc::Document manifest;
        const auto     root = manifest.root();
        root->set("format", "xmq-backup");
        root->set("version", 1);
        root->set("created_at", createdAt);
        root->set("node_name", nodeName);
        root->set("node_id", nodeId);
        root->set("server_version", XMQ_VERSION_NUMBER);
        root->set("configuration_file", configurationPath.string());
        root->set("contains_secrets", true);
        root->set("restore_note",
                  "This archive contains secrets and private keys. Restore it into an empty broker; "
                  "do not share it like a diagnostic archive.");
        const auto tables = root->pushNode("configuration_database", xdoc::Node::Type::Object);
        tables->set("backend", toString(settings.accountsLocation()));
        const auto tableCountsNode = tables->pushNode("rows", xdoc::Node::Type::Object);
        for (const auto& [name, count]: tableCounts)
        {
            tableCountsNode->set(name, static_cast<int64_t>(count));
        }
        tables->set("dump", "configuration-database.jsonl");

        const auto storageNode = root->pushNode("storage", xdoc::Node::Type::Object);
        const auto enabled = !settings.m_persistence.m_enabled.isNull() &&
                             settings.m_persistence.m_enabled.asBool();
        storageNode->set("enabled", enabled);
        storageNode->set("records_file", "storage-records.jsonl");
        storageNode->set("record_count", static_cast<int64_t>(records.size()));
        const auto countsNode = storageNode->pushNode("counts", xdoc::Node::Type::Object);
        for (const auto& [name, count]: recordCounts)
        {
            countsNode->set(name, static_cast<int64_t>(count));
        }

        if (cluster != nullptr)
        {
            const auto clusterNode = root->pushNode("cluster", xdoc::Node::Type::Object);
            clusterNode->set("cluster_id", cluster->clusterId);
            clusterNode->set("term", cluster->term);
            clusterNode->set("captured_at", createdAt);
            clusterNode->set("node_count", static_cast<int64_t>(cluster->nodes.size()));
            clusterNode->set("state_file", "cluster-state.jsonl");
            clusterNode->set("excluded_volatile_state",
                             "leases, liveness, coordinator, term and runtime node registry are rebuilt");
            const auto nodes = clusterNode->pushNode("nodes", xdoc::Node::Type::Array);
            for (const auto& node: cluster->nodes)
            {
                const auto item = nodes->pushNode("", xdoc::Node::Type::Object);
                item->set("node_id", node.nodeId);
                item->set("node_name", node.nodeName);
                item->set("archive_path", "cluster/nodes/" + safeComponent(node.nodeId) + ".zip");
            }
            const auto keys = clusterNode->pushNode("state_keys", xdoc::Node::Type::Object);
            keys->set("count", static_cast<int64_t>(clusterKeys.size()));
            keys->set("file", "cluster-state.jsonl");
        }

        const auto filesNode = root->pushNode("files", xdoc::Node::Type::Array);
        for (size_t index = 0; index < materialSources.size(); ++index)
        {
            const auto item = filesNode->pushNode("", xdoc::Node::Type::Object);
            item->set("source_path", materialSources[index].first);
            item->set("archive_path", materialSources[index].second);
            item->set("size_bytes", static_cast<int64_t>(material[index].content.size()));
        }
        if (!missingFiles.empty())
        {
            const auto missing = root->pushNode("missing_files", xdoc::Node::Type::Array);
            for (const auto& path: missingFiles)
            {
                missing->pushValue(String(path.c_str()));
            }
        }
        addContents(root, entries);
        entries.insert(entries.begin(), {"manifest.json", exportJson(manifest, true)});
    }

    result.content = buildZipArchive(entries, true);
    return result;
}

BackupArchiveResult createTemplateArchive(const Settings& settings)
{
    const auto createdAt = nowIso();
    const auto nodeName = toString(settings.m_cluster.m_this_node.m_node_name.asString());
    const auto templateNodeId = cluster::NodeIdentity::generate();
    const auto configurationPath = settings.configurationPath();

    BackupArchiveResult result;
    result.fileName = "xmq-template-" + safeComponent(nodeName) + "-" + localArchiveStamp() + ".zip";

    vector<ZipEntry> entries;
    entries.push_back({"xmq_server.conf", templateConfigurationJson(settings)});
    entries.push_back({cluster::NodeIdentity::FileName, templateNodeId + "\n"});
    entries.push_back({"xmq_users.db", createTemplateDatabase(settings, templateNodeId)});
    addExtensionFiles(configurationPath, true, entries);

    {
        xdoc::Document manifest;
        const auto     root = manifest.root();
        root->set("format", "xmq-template");
        root->set("version", 1);
        root->set("created_at", createdAt);
        root->set("node_name", nodeName);
        root->set("node_id", templateNodeId);
        root->set("server_version", XMQ_VERSION_NUMBER);
        root->set("contains_secrets", false);
        root->set("usage",
                  "Unpack into an empty directory and run xmq_server -c <directory>/xmq_server.conf. "
                  "The administrator and user accounts have no passwords: set them before exposing the "
                  "broker. Fill in the credentials, database URIs, certificates and destination hosts "
                  "for the new deployment.");
        addContents(root, entries);
        entries.insert(entries.begin(), {"manifest.json", exportJson(manifest, true)});
    }

    result.content = buildZipArchive(entries, true);
    return result;
}

namespace {

string jsonEscapeBody(const string& value)
{
    auto quoted = jsonQuote(value);
    return quoted.substr(1, quoted.size() - 2);
}

string normalizedPathSeparators(string value)
{
#ifdef _WIN32
    replace(value.begin(), value.end(), '\\', '/');
#endif
    return value;
}

void addPathReplacement(map<string, string>& replacements, const string& from, const string& to)
{
    if (from.empty() || to.empty() || from == to)
    {
        return;
    }
#ifdef _WIN32
    const auto forwardFrom = normalizedPathSeparators(from);
    const auto forwardTo = normalizedPathSeparators(to);
    replacements[forwardFrom] = forwardTo;
    if (from != forwardFrom)
    {
        replacements.emplace(from, to);
    }
#else
    replacements[from] = to;
#endif
}

vector<pair<string, string>> orderedReplacements(const map<string, string>& replacements)
{
    vector<pair<string, string>> ordered(replacements.begin(), replacements.end());
    sort(ordered.begin(), ordered.end(), [](const auto& left, const auto& right)
    {
        return left.first.size() > right.first.size();
    });
    return ordered;
}

string replacePathReferences(string text, const map<string, string>& replacements)
{
    for (const auto& [from, to]: orderedReplacements(replacements))
    {
        if (from.empty() || to.empty() || from == to)
        {
            continue;
        }
        const auto fromEscaped = jsonEscapeBody(from);
        const auto toEscaped = jsonEscapeBody(to);
        for (size_t position = 0; (position = text.find(from, position)) != string::npos;
             position += to.size())
        {
            text.replace(position, from.size(), to);
        }
        if (fromEscaped != from)
        {
            for (size_t position = 0; (position = text.find(fromEscaped, position)) != string::npos;
                 position += toEscaped.size())
            {
                text.replace(position, fromEscaped.size(), toEscaped);
            }
        }
    }
    return text;
}

void replaceNodePaths(const xdoc::SNode& node, const vector<pair<string, string>>& replacements)
{
    const auto type = node->type();
    if (type == xdoc::Node::Type::Object || type == xdoc::Node::Type::DocumentRoot ||
        type == xdoc::Node::Type::Array)
    {
        for (const auto& item: node->nodes())
        {
            replaceNodePaths(item, replacements);
        }
        return;
    }
    if (type == xdoc::Node::Type::Text || type == xdoc::Node::Type::CData)
    {
        const auto value = normalizedPathSeparators(toString(node->getString()));
        for (const auto& [from, to]: replacements)
        {
            if (from.empty())
            {
                continue;
            }
            const auto normalizedFrom = normalizedPathSeparators(from);
            if (value.size() < normalizedFrom.size() || !value.starts_with(normalizedFrom))
            {
                continue;
            }
            node->set(String((normalizedPathSeparators(to) + value.substr(normalizedFrom.size())).c_str()));
            break;
        }
    }
}

bool isSqliteUri(const string& uri)
{
    const auto lower = lowerAscii(uri);
    return lower.starts_with("sqlite3://") || lower.starts_with("sqlite://");
}

bool isNonEmptyDatabase(const shared_ptr<DatabaseConnectionPool>& pool)
{
    const AutoDatabaseConnection connection(*pool);
    for (const auto& table: configurationTables())
    {
        if (!tableExists(connection, table.name))
        {
            continue;
        }
        Query query(connection.connection(),
                    String("SELECT count(*) AS count FROM ") + table.name);
        query.open();
        const auto count = query.eof() ? int64_t {0} : query["count"].asInt64();
        query.close();
        if (count > 0)
        {
            return true;
        }
    }
    return false;
}

const Table* tableByName(const string& name)
{
    for (const auto& table: configurationTables())
    {
        if (name == table.name)
        {
            return &table;
        }
    }
    return nullptr;
}

struct ParsedDumpRow
{
    string               table;
    map<string, string>  text;
    map<string, int64_t> integers;
    map<string, double>  doubles;
    set<string>          present;
    set<string>          nulls;
};

ParsedDumpRow parseDumpLine(const string& line)
{
    xdoc::Document document;
    document.load(String(line));
    const auto root = document.root();
    const auto tableNode = root->findFirst("table");
    if (!tableNode)
    {
        throw Exception("Configuration database dump line has no table name");
    }
    ParsedDumpRow result;
    result.table = toString(tableNode->getString());
    const auto table = tableByName(result.table);
    if (!table)
    {
        throw Exception("Configuration database dump names an unknown table '" + result.table + "'");
    }
    const auto rowNode = root->findFirst("row");
    if (!rowNode)
    {
        throw Exception("Configuration database dump line for " + result.table + " has no row");
    }
    for (const auto& column: table->columns)
    {
        const auto cell = rowNode->findFirst(column.name, xdoc::SearchMode::ImmediateChild);
        if (!cell || cell->type() == xdoc::Node::Type::Null)
        {
            result.present.insert(column.name);
            if (column.type == ColumnType::Text && !column.nullable)
            {
                result.text[column.name] = "";
            }
            else
            {
                result.nulls.insert(column.name);
            }
            continue;
        }
        result.present.insert(column.name);
        if (column.type == ColumnType::Text)
        {
            result.text[column.name] = toString(cell->getString());
        }
        else if (column.type == ColumnType::Int)
        {
            result.integers[column.name] = cell->getInteger();
        }
        else
        {
            result.doubles[column.name] = cell->getNumber();
        }
    }
    return result;
}

void restoreConfigurationDatabase(const shared_ptr<DatabaseConnectionPool>& pool,
                                  const string& dump, const bool allowNonEmpty = false)
{
    if (!allowNonEmpty && isNonEmptyDatabase(pool))
    {
        throw Exception("The target configuration database is not empty; restore into an empty database");
    }

    UserStore             users(pool);
    ClusterStore          cluster(pool);
    ConfigurationStore    configuration(pool, "00000000-0000-0000-0000-000000000000");
    users.createSchema();
    cluster.createSchema();
    configuration.createSchema();
    MetricsHistory::createSchema(pool);

    const vector<const char*> clearOrder = {
        "xmq_metric_history", "xmq_extension_instance", "xmq_listener", "xmq_psk_identity",
        "xmq_node", "xmq_acl_rule", "xmq_user_to_user_group", "xmq_user", "xmq_user_group",
        "xmq_permissions_policy", "xmq_store_version", "xmq_cluster_credential"
    };
    for (const auto* table: clearOrder)
    {
        try
        {
            const AutoDatabaseConnection connection(*pool);
            Query                        clear(connection.connection(), String("DELETE FROM ") + table);
            clear.exec();
        }
        catch (const Exception&)
        {
            // A table that does not exist holds no seeded row either.
        }
    }

    size_t rowCount = 0;
    size_t lineStart = 0;
    while (lineStart < dump.size())
    {
        auto lineEnd = dump.find('\n', lineStart);
        if (lineEnd == string::npos)
        {
            lineEnd = dump.size();
        }
        string line = dump.substr(lineStart, lineEnd - lineStart);
        lineStart = lineEnd + 1;
        if (line.find_first_not_of(" \t\r\n") == string::npos)
        {
            continue;
        }
        const auto parsed = parseDumpLine(line);
        const auto* table = tableByName(parsed.table);
        string columns;
        string values;
        for (size_t index = 0; index < table->columns.size(); ++index)
        {
            if (index > 0)
            {
                columns += ", ";
                values += ", ";
            }
            columns += table->columns[index].name;
            values += string(":") + table->columns[index].name;
        }
        const AutoDatabaseConnection connection(*pool);
        Query insert(connection.connection(), String("INSERT INTO ") + parsed.table + " (" +
                       columns + ") VALUES (" + values + ")");
        for (const auto& column: table->columns)
        {
            auto& parameter = insert.param(column.name);
            if (parsed.nulls.contains(column.name))
            {
                switch (column.type)
                {
                    case ColumnType::Text:
                        parameter.setNull(VariantDataType::VAR_TEXT);
                        break;
                    case ColumnType::Int:
                        parameter.setNull(VariantDataType::VAR_INT64);
                        break;
                    case ColumnType::Double:
                        parameter.setNull(VariantDataType::VAR_FLOAT);
                        break;
                }
            }
            else if (column.type == ColumnType::Text)
            {
                parameter = String(parsed.text.at(column.name));
            }
            else if (column.type == ColumnType::Int)
            {
                parameter = parsed.integers.at(column.name);
            }
            else
            {
                parameter = parsed.doubles.at(column.name);
            }
        }
        insert.exec();
        ++rowCount;
    }

    // PostgreSQL sequences do not move when rows are inserted with explicit ids. Move them past
    // the restored maximum so the next account, rule or listener does not collide with a restored id.
    if (pool->driverName().toLowerCase().starts_with("postgres"))
    {
        for (const auto& [table, column]: vector<pair<const char*, const char*>> {
                 {"xmq_user_group", "id"}, {"xmq_user", "id"}, {"xmq_acl_rule", "id"},
                 {"xmq_listener", "listener_id"}})
        {
            try
            {
                const AutoDatabaseConnection connection(*pool);
                Query                        update(connection.connection(),
                    String("SELECT setval(pg_get_serial_sequence('") + table + "','" + column +
                    "'), COALESCE((SELECT MAX(" + column + ") FROM " + table + "), 1))");
                update.exec();
            }
            catch (const Exception&)
            {
                // SQLite and MySQL manage their own keys; a sequence that cannot be moved is not
                // allowed to lose the restored rows.
            }
        }
    }
    (void) rowCount;
}

RecordKind recordKindFromName(const string& name)
{
    for (const auto kind: backupRecordKinds())
    {
        if (recordKindName(kind) == name)
        {
            return kind;
        }
    }
    throw Exception("Backup record has unknown kind '" + name + "'");
}

vector<StorageRecord> parseStorageRecords(const string& text)
{
    vector<StorageRecord> records;
    size_t                lineStart = 0;
    while (lineStart < text.size())
    {
        auto lineEnd = text.find('\n', lineStart);
        if (lineEnd == string::npos)
        {
            lineEnd = text.size();
        }
        const string line = text.substr(lineStart, lineEnd - lineStart);
        lineStart = lineEnd + 1;
        if (line.find_first_not_of(" \t\r\n") == string::npos)
        {
            continue;
        }
        xdoc::Document document;
        document.load(String(line));
        const auto root = document.root();
        const auto kindNode = root->findFirst("kind");
        if (!kindNode)
        {
            throw Exception("Storage record has no kind");
        }
        StorageRecord record;
        record.kind = recordKindFromName(toString(kindNode->getString()));
        if (const auto parts = root->findFirst("parts"))
        {
            if (parts->type() != xdoc::Node::Type::Array)
            {
                throw Exception("Storage record parts is not an array");
            }
            for (const auto& part: parts->nodes())
            {
                record.parts.push_back(toString(part->getString()));
            }
        }
        if (const auto value = root->findFirst("value"))
        {
            Buffer decoded;
            Base64::decode(decoded, value->getString());
            record.value.assign(decoded.c_str(), decoded.bytes());
        }
        records.push_back(std::move(record));
    }
    return records;
}

bool targetStorageEmpty(StorageBackend& backend)
{
    bool any = false;
    for (const auto kind: backupRecordKinds())
    {
        backend.forEach(storage::key(kind), [&any](const RecordKey&, const RecordData&)
        {
            any = true;
        });
        if (any)
        {
            return false;
        }
    }
    return true;
}

void writeStorageRecords(StorageBackend& backend, const vector<StorageRecord>& records)
{
    constexpr size_t batchSize = 512;
    for (size_t offset = 0; offset < records.size(); offset += batchSize)
    {
        vector<BatchItem> batch;
        const auto end = min(records.size(), offset + batchSize);
        batch.reserve(end - offset);
        for (size_t index = offset; index < end; ++index)
        {
            const auto& record = records[index];
            RecordKey key;
            key.push_back(static_cast<char>(record.kind));
            for (const auto& part: record.parts)
            {
                storage::appendPart(key, part);
            }
            batch.push_back({std::move(key), Buffer(record.value.data(), record.value.size())});
        }
        backend.writeBatch(batch);
        if (const auto* redis = dynamic_cast<RedisStorage*>(&backend))
        {
            if (!redis->waitForWrites(chrono::seconds(30)))
            {
                throw Exception("Redis did not finish writing the restored records");
            }
        }
    }
}

void clearStorageRecords(StorageBackend& backend, const bool includeRuntimeRegistry = true)
{
    vector<RecordKey> keys;
    for (const auto kind: backupRecordKinds())
    {
        if (!includeRuntimeRegistry && kind == RecordKind::NodeRecord)
        {
            continue;
        }
        backend.forEach(storage::key(kind), [&keys](const RecordKey& key, const RecordData&)
        {
            keys.push_back(key);
        });
    }
    constexpr size_t batchSize = 512;
    for (size_t offset = 0; offset < keys.size(); offset += batchSize)
    {
        const auto end = min(keys.size(), offset + batchSize);
        span<const RecordKey> batch(keys.data() + offset, end - offset);
        backend.eraseBatch(batch);
        if (const auto* redis = dynamic_cast<RedisStorage*>(&backend))
        {
            if (!redis->waitForWrites(chrono::seconds(30)))
            {
                throw Exception("Redis did not finish clearing the stored records");
            }
        }
    }
}

void writeRestoredFile(const fs::path& destination, const string& content)
{
    if (!destination.parent_path().empty())
    {
        fs::create_directories(destination.parent_path());
    }
    ofstream output(destination, ios::binary | ios::trunc);
    if (!output)
    {
        throw Exception("Cannot write " + destination.string());
    }
    output.write(content.data(), static_cast<streamsize>(content.size()));
    if (!output.flush())
    {
        throw Exception("Cannot write " + destination.string());
    }
#ifndef _WIN32
    error_code ignored;
    fs::permissions(destination,
                    fs::perms::owner_read | fs::perms::owner_write | fs::perms::group_read,
                    fs::perm_options::replace, ignored);
#endif
}

string readOptionalArchiveFile(const map<string, string>& entries, const string& name)
{
    const auto found = entries.find(name);
    return found == entries.end() ? string {} : found->second;
}

map<string, string> archiveEntryMap(const string_view archiveData)
{
    map<string, string> entries;
    for (const auto& entry: extractZipArchive(archiveData))
    {
        entries[entry.path] = entry.content;
    }
    return entries;
}

string cleanNodeId(string nodeId)
{
    while (!nodeId.empty() && (nodeId.back() == '\n' || nodeId.back() == '\r'))
    {
        nodeId.pop_back();
    }
    return nodeId;
}

void overwriteExtensionConfiguration(const map<string, string>& entries, const fs::path& configurationDirectory)
{
    error_code error;
    fs::remove(configurationDirectory / "xmq_extensions.conf", error);
    const auto extensionDirectory = configurationDirectory / "xmq_extensions.d";
    if (fs::is_directory(extensionDirectory, error))
    {
        for (const auto& entry: fs::directory_iterator(extensionDirectory, error))
        {
            if (!error && entry.is_regular_file(error) && entry.path().extension() == ".conf")
            {
                error_code ignored;
                fs::remove(entry.path(), ignored);
            }
        }
    }
    for (const auto& [name, content]: entries)
    {
        if (!(name == "xmq_extensions.conf" || name.starts_with("xmq_extensions.d/")))
        {
            continue;
        }
        fs::path relative(name);
        for (const auto& part: relative)
        {
            if (part == "..")
            {
                throw Exception("Backup archive has an unsafe extension path " + name);
            }
        }
        writeRestoredFile(configurationDirectory / relative, content);
    }
}

void restoreLocalFileEntries(const Settings& settings, const map<string, string>& entries,
                             const xdoc::SNode& manifestRoot)
{
    const auto configurationPath = settings.configurationPath();
    if (configurationPath.empty())
    {
        throw Exception("The node has no configuration file path for restore");
    }
    const auto configurationDirectory = fs::path(configurationPath).parent_path();
    fs::create_directories(configurationDirectory);

    if (const auto filesNode = child(manifestRoot, "files"))
    {
        for (const auto& item: filesNode->nodes())
        {
            const auto source = nodeString(item, "source_path");
            const auto archivePath = nodeString(item, "archive_path");
            if (source.empty() || archivePath.empty())
            {
                continue;
            }
            const auto found = entries.find(archivePath);
            if (found == entries.end())
            {
                throw Exception("Backup archive is missing listed file " + archivePath);
            }
            fs::path destination(source);
            if (destination.is_relative())
            {
                destination = configurationDirectory / destination;
            }
            writeRestoredFile(destination, found->second);
        }
    }
    overwriteExtensionConfiguration(entries, configurationDirectory);
    const auto configurationText = readOptionalArchiveFile(entries, "configuration.json");
    if (configurationText.empty())
    {
        throw Exception("Backup archive has no configuration.json");
    }
    writeRestoredFile(configurationPath, configurationText);
    auto nodeId = cleanNodeId(readOptionalArchiveFile(entries, cluster::NodeIdentity::FileName));
    if (nodeId.empty())
    {
        nodeId = nodeString(manifestRoot, "node_id");
    }
    if (!nodeId.empty())
    {
        writeRestoredFile(configurationDirectory / cluster::NodeIdentity::FileName, nodeId + "\n");
    }
}

void restoreClusterDataToBackend(StorageBackend& backend, const vector<RedisStorage::ClusterKeyEntry>& entries,
                                 const bool includeMetadata)
{
    auto* redis = dynamic_cast<RedisStorage*>(&backend);
    if (redis == nullptr)
    {
        if (!entries.empty())
        {
            throw Exception("Cluster state can only be restored into Redis storage");
        }
        return;
    }
    if (includeMetadata)
    {
        redis->clearClusterData(true);
        redis->restoreClusterData(entries);
    }
    else
    {
        redis->clearClusterRetainedData();
        vector<RedisStorage::ClusterKeyEntry> retained;
        for (const auto& entry: entries)
        {
            if (entry.key.starts_with("cluster:retained:") || entry.key.starts_with("cluster:retained_rev:"))
            {
                retained.push_back(entry);
            }
        }
        redis->restoreClusterData(retained);
    }
}

} // namespace

void restoreBackupArchive(const string_view archiveData, const RestoreOptions& options)
{
    if (options.targetConfigurationFile.empty())
    {
        throw Exception("Restore needs a target configuration file path");
    }
    const auto targetMode = lowerAscii(options.dataMode.empty() ? "restore" : options.dataMode);
    if (targetMode != "preserve" && targetMode != "restore" && targetMode != "clear")
    {
        throw Exception("Unknown restore data mode '" + options.dataMode + "'; use preserve, restore or clear");
    }
    const auto entriesVector = extractZipArchive(archiveData);
    map<string, string> entries;
    for (const auto& entry: entriesVector)
    {
        entries[entry.path] = entry.content;
    }
    const auto manifestText = readOptionalArchiveFile(entries, "manifest.json");
    if (manifestText.empty())
    {
        throw Exception("Backup archive has no manifest.json");
    }
    xdoc::Document manifest;
    manifest.load(String(manifestText));
    const auto manifestRoot = manifest.root();
    if (nodeString(manifestRoot, "format") != "xmq-backup")
    {
        throw Exception("The archive is not a full backup (manifest format is not xmq-backup)");
    }
    if (manifestRoot->findFirst("version") && manifestRoot->findFirst("version")->getInteger() != 1)
    {
        throw Exception("Unsupported backup archive version");
    }

    const auto configurationText = readOptionalArchiveFile(entries, "configuration.json");
    if (configurationText.empty())
    {
        throw Exception("Backup archive has no configuration.json");
    }
    xdoc::Document configuration;
    configuration.load(String(configurationText));
    const auto configRoot = configuration.root();

    const auto targetPath = fs::absolute(options.targetConfigurationFile).lexically_normal();
    const auto targetDirectory = targetPath.parent_path();
    if (targetDirectory.empty())
    {
        throw Exception("Restore target path has no parent directory");
    }
    fs::create_directories(targetDirectory);

    const auto sourceConfiguration = nodeString(manifestRoot, "configuration_file");
    fs::path   sourceDirectory;
    if (!sourceConfiguration.empty())
    {
        sourceDirectory = fs::absolute(sourceConfiguration).lexically_normal().parent_path();
    }
    // Restoring over the same node directory keeps the node's original material paths and SQLite
    // database paths instead of moving them under files/ or renaming the database file.
    const bool inPlace = !sourceDirectory.empty() && sourceDirectory == targetDirectory;
    const auto pathUnderTarget = [&](const fs::path& path)
    {
        const auto relative = path.lexically_normal().lexically_relative(targetDirectory);
        return !relative.empty() && *relative.begin() != "..";
    };

    // Build the material path map and write every TLS/key file. Into a new directory they go
    // under files/ with every reference rewritten; in place they replace the same node files.
    map<string, string> pathMap;
    if (const auto filesNode = manifestRoot->findFirst("files"))
    {
        for (const auto& item: filesNode->nodes())
        {
            const auto source = nodeString(item, "source_path");
            const auto archivePath = nodeString(item, "archive_path");
            if (source.empty() || archivePath.empty())
            {
                continue;
            }
            if (const auto found = entries.find(archivePath); found == entries.end())
            {
                throw Exception("Backup archive is missing listed file " + archivePath);
            }
            fs::path relative(archivePath);
            if (relative.is_absolute())
            {
                throw Exception("Backup archive has an unsafe file path " + archivePath);
            }
            for (const auto& part: relative)
            {
                if (part == "..")
                {
                    throw Exception("Backup archive has an unsafe file path " + archivePath);
                }
            }
            const auto sourcePath = fs::path(source).is_relative()
                                        ? (targetDirectory / source).lexically_normal()
                                        : fs::absolute(source).lexically_normal();
            fs::path destination;
            if (inPlace && pathUnderTarget(sourcePath))
            {
                destination = sourcePath;
            }
            else
            {
                destination = targetDirectory / relative;
            }
            writeRestoredFile(destination, entries.at(archivePath));
            addPathReplacement(pathMap, source, destination.lexically_normal().string());
        }
    }

    auto replacementMap = pathMap;
    if (!sourceDirectory.empty() && sourceDirectory != targetDirectory)
    {
        const auto sep = static_cast<char>(fs::path::preferred_separator);
        addPathReplacement(replacementMap, sourceDirectory.string() + sep, targetDirectory.string() + sep);
    }
    const auto orderedPaths = orderedReplacements(replacementMap);

    string nodeId = readOptionalArchiveFile(entries, cluster::NodeIdentity::FileName);
    while (!nodeId.empty() && (nodeId.back() == '\n' || nodeId.back() == '\r'))
    {
        nodeId.pop_back();
    }
    if (nodeId.empty())
    {
        nodeId = nodeString(manifestRoot, "node_id");
    }
    if (nodeId.empty())
    {
        throw Exception("Backup archive has no node identity");
    }
    writeRestoredFile(targetDirectory / cluster::NodeIdentity::FileName, nodeId + "\n");

    // Extension files are restored beside the target configuration.
    for (const auto& [name, content]: entries)
    {
        if (!(name == "xmq_extensions.conf" || name.starts_with("xmq_extensions.d/")))
        {
            continue;
        }
        fs::path relative(name);
        for (const auto& part: relative)
        {
            if (part == "..")
            {
                throw Exception("Backup archive has an unsafe extension path " + name);
            }
        }
        writeRestoredFile(targetDirectory / relative, replacePathReferences(content, replacementMap));
    }

    replaceNodePaths(configRoot, orderedPaths);

    const auto sourceDatabaseUri = [&]() -> string
    {
        if (const auto rootUri = nodeString(configRoot, "database_uri"); !rootUri.empty())
        {
            return rootUri;
        }
        if (const auto auth = child(configRoot, "authentication"))
        {
            return nodeString(auth, "database_uri");
        }
        return {};
    }();

    string targetDatabaseUri;
    if (options.databaseUri.empty())
    {
        if (!sourceDatabaseUri.empty() && !isSqliteUri(sourceDatabaseUri))
        {
            throw Exception("The backup configuration database is " +
                            UriSecret::hidden(sourceDatabaseUri) +
                            "; pass --restore-database-uri naming an empty target database");
        }
        if (inPlace && !sourceDatabaseUri.empty() && isSqliteUri(sourceDatabaseUri))
        {
            targetDatabaseUri = sourceDatabaseUri;
        }
        else
        {
            targetDatabaseUri = toString(DirectoryNames::sqliteUri(targetDirectory / "xmq_users.db"));
            configRoot->remove("database_uri");
            if (const auto auth = child(configRoot, "authentication"))
            {
                auth->remove("database_uri");
            }
        }
    }
    else
    {
        targetDatabaseUri = options.databaseUri;
        if (const auto auth = child(configRoot, "authentication"))
        {
            auth->set("database_uri", String(targetDatabaseUri));
        }
        if (isSqliteUri(targetDatabaseUri))
        {
            configRoot->remove("database_uri");
        }
        else
        {
            configRoot->set("database_uri", String(targetDatabaseUri));
        }
    }

    string targetStorageUri;
    string sourceStorageUri;
    const auto persistence = child(configRoot, "persistence");
    const bool storageEnabled = persistence &&
                                (!child(persistence, "enabled") || child(persistence, "enabled")->getBoolean());
    if (storageEnabled)
    {
        if (persistence)
        {
            if (const auto uri = child(persistence, "uri"))
            {
                sourceStorageUri = toString(uri->getString());
            }
            if (sourceStorageUri.empty())
            {
                if (const auto uri = child(persistence, "redis_uri"))
                {
                    sourceStorageUri = toString(uri->getString());
                }
            }
        }
        if (!options.storageUri.empty())
        {
            targetStorageUri = options.storageUri;
        }
        else if (inPlace && !sourceStorageUri.empty() && isSqliteUri(sourceStorageUri))
        {
            targetStorageUri = sourceStorageUri;
        }
        else if (sourceStorageUri.empty() || isSqliteUri(sourceStorageUri))
        {
            targetStorageUri = toString(DirectoryNames::sqliteUri(targetDirectory / "xmq_storage.db"));
        }
        else
        {
            targetStorageUri = sourceStorageUri;
        }
        if (persistence)
        {
            persistence->set("uri", String(targetStorageUri));
            persistence->remove("redis_uri");
        }
    }

    // Restore the configuration database dump, replacing material paths and the storage and
    // configuration database URIs in its text columns with the restored targets.
    auto dumpReplacements = replacementMap;
    if (!sourceDatabaseUri.empty() && sourceDatabaseUri != targetDatabaseUri)
    {
        dumpReplacements[sourceDatabaseUri] = targetDatabaseUri;
    }
    if (!sourceStorageUri.empty() && sourceStorageUri != targetStorageUri)
    {
        dumpReplacements[sourceStorageUri] = targetStorageUri;
    }
    const auto dumpText = replacePathReferences(readOptionalArchiveFile(entries, "configuration-database.jsonl"),
                                                dumpReplacements);
    const auto databasePool = make_shared<DatabaseConnectionPool>(String(targetDatabaseUri.c_str()), 4);
    if (!options.overwriteExisting && isNonEmptyDatabase(databasePool))
    {
        throw Exception("The target configuration database is not empty; restore into an empty database");
    }

    const auto configText = exportJson(configuration, true);
    writeRestoredFile(targetPath, configText);
    restoreConfigurationDatabase(databasePool, dumpText, true);

    const auto records = parseStorageRecords(readOptionalArchiveFile(entries, "storage-records.jsonl"));
    if (!records.empty() && !storageEnabled)
    {
        throw Exception("The backup has persistent records but persistence is disabled in the restored configuration");
    }
    if (!records.empty() && targetStorageUri.empty())
    {
        throw Exception("The restored configuration has persistence enabled without a storage URI");
    }
    const auto clusterStateText = readOptionalArchiveFile(entries, "cluster-state.jsonl");
    if (!clusterStateText.empty() && (!storageEnabled || targetStorageUri.empty()))
    {
        throw Exception("The backup carries cluster state but the restored configuration has persistence disabled");
    }
    const auto clusterSection = child(configRoot, "cluster");
    const auto clusterEnabled = clusterSection && child(clusterSection, "enabled") &&
                                child(clusterSection, "enabled")->getBoolean();

    // Stored broker data is handled separately from configuration: Preserve leaves the existing
    // storage untouched, Restore clears it and imports the backup's records, Clear removes the
    // stored records without restoring any from the archive.
    if (storageEnabled && !targetStorageUri.empty() && (targetMode != "preserve" || !options.overwriteExisting))
    {
        try
        {
            auto backend = createStorageBackend(targetStorageUri, nullptr, 2, false);
            if (const auto redis = dynamic_pointer_cast<RedisStorage>(backend))
            {
                if (!clusterEnabled && !nodeId.empty() &&
                    redis->membershipAt(redis->url(), nodeId) == 0)
                {
                    redis->setSessionNamespace(nodeId + ":");
                }
            }
            backend->connect();
            try
            {
                if (targetMode == "preserve")
                {
                    // Strict restore: even when data is to be preserved, a non-empty target is
                    // refused unless the caller explicitly allows overwriting.
                    if (!targetStorageEmpty(*backend))
                    {
                        throw Exception("The target storage is not empty; restore into empty storage");
                    }
                }
                else
                {
                    if (!options.overwriteExisting && !targetStorageEmpty(*backend))
                    {
                        throw Exception("The target storage is not empty; restore into empty storage");
                    }
                    clearStorageRecords(*backend, !clusterEnabled);
                    if (targetMode == "restore")
                    {
                        writeStorageRecords(*backend, records);
                        if (!clusterStateText.empty())
                        {
                            const auto clusterKeys = parseClusterKeys(clusterStateText);
                            restoreClusterDataToBackend(*backend, clusterKeys, true);
                        }
                    }
                    else if (auto* redis = dynamic_cast<RedisStorage*>(backend.get()))
                    {
                        redis->clearClusterRetainedData();
                    }
                }
            }
            catch (...)
            {
                backend->disconnect();
                throw;
            }
            backend->disconnect();
        }
        catch (const Exception& error)
        {
            throw Exception("Cannot " + targetMode + " persistent storage " +
                            UriSecret::hidden(targetStorageUri) + ": " + error.message().c_str());
        }
    }
}

std::string createLocalNodeArtefacts(const Settings& settings)
{
    const auto nodeName = toString(settings.m_cluster.m_this_node.m_node_name.asString());
    const auto nodeId = nodeIdentity(settings);
    const auto configurationPath = settings.configurationPath();

    vector<ZipEntry>                                     entries;
    vector<ZipEntry>                                     material;
    vector<pair<string, string>>                         materialSources;
    vector<string>                                       missingFiles;
    size_t                                               fileIndex = 0;

    entries.push_back({"configuration.json", settings.fullConfigurationJson()});
    entries.push_back({cluster::NodeIdentity::FileName, nodeId + "\n"});
    addExtensionFiles(configurationPath, false, entries);

    for (const auto& source: configurationFileCandidates(settings))
    {
        error_code error;
        if (!fs::is_regular_file(source, error))
        {
            missingFiles.push_back(source);
            continue;
        }
        const auto path = fs::path(source);
        const auto name = "files/" + to_string(fileIndex++) + "-" + path.filename().string();
        material.push_back({name, readFile(path)});
        materialSources.emplace_back(source, name);
    }
    for (const auto& entry: material)
    {
        entries.push_back(entry);
    }

    {
        xdoc::Document manifest;
        const auto     root = manifest.root();
        root->set("format", "xmq-node-artefacts");
        root->set("version", 1);
        root->set("created_at", nowIso());
        root->set("node_name", nodeName);
        root->set("node_id", nodeId);
        root->set("configuration_file", configurationPath.string());
        root->set("contains_secrets", true);
        const auto filesNode = root->pushNode("files", xdoc::Node::Type::Array);
        for (size_t index = 0; index < materialSources.size(); ++index)
        {
            const auto item = filesNode->pushNode("", xdoc::Node::Type::Object);
            item->set("source_path", materialSources[index].first);
            item->set("archive_path", materialSources[index].second);
            item->set("size_bytes", static_cast<int64_t>(material[index].content.size()));
        }
        if (!missingFiles.empty())
        {
            const auto missing = root->pushNode("missing_files", xdoc::Node::Type::Array);
            for (const auto& path: missingFiles)
            {
                missing->pushValue(String(path.c_str()));
            }
        }
        addContents(root, entries);
        entries.insert(entries.begin(), {"manifest.json", exportJson(manifest, true)});
    }
    return buildZipArchive(entries, true);
}

void restoreLocalNodeArtefacts(const Settings& settings, const string_view bundle)
{
    const auto entries = archiveEntryMap(bundle);
    const auto manifestText = readOptionalArchiveFile(entries, "manifest.json");
    if (manifestText.empty())
    {
        throw Exception("Local artefacts bundle has no manifest.json");
    }
    xdoc::Document manifest;
    manifest.load(String(manifestText));
    const auto manifestRoot = manifest.root();
    if (nodeString(manifestRoot, "format") != "xmq-node-artefacts")
    {
        throw Exception("The bundle is not a node artefacts bundle");
    }
    if (manifestRoot->findFirst("version") && manifestRoot->findFirst("version")->getInteger() != 1)
    {
        throw Exception("Unsupported node artefacts bundle version");
    }
    const auto currentNodeId = nodeIdentity(settings);
    const auto bundleNodeId = nodeString(manifestRoot, "node_id");
    if (currentNodeId.empty() || bundleNodeId != currentNodeId)
    {
        throw Exception("The local artefacts bundle belongs to another node (" +
                        (bundleNodeId.empty() ? string("no node identity") : bundleNodeId) + ")");
    }
    restoreLocalFileEntries(settings, entries, manifestRoot);
}

ClusterBackupInfo inspectBackupArchive(const string_view archiveData)
{
    const auto entries = archiveEntryMap(archiveData);
    const auto manifestText = readOptionalArchiveFile(entries, "manifest.json");
    if (manifestText.empty())
    {
        throw Exception("Backup archive has no manifest.json");
    }
    xdoc::Document manifest;
    manifest.load(String(manifestText));
    const auto manifestRoot = manifest.root();
    if (nodeString(manifestRoot, "format") != "xmq-backup")
    {
        throw Exception("The archive is not a full backup (manifest format is not xmq-backup)");
    }
    ClusterBackupInfo info;
    info.initiatorNodeId = nodeString(manifestRoot, "node_id");
    info.initiatorNodeName = nodeString(manifestRoot, "node_name");
    if (const auto clusterNode = child(manifestRoot, "cluster"))
    {
        info.isCluster = true;
        info.clusterId = nodeString(clusterNode, "cluster_id");
        info.term = nodeString(clusterNode, "term");
        if (const auto nodes = child(clusterNode, "nodes"))
        {
            for (const auto& item: nodes->nodes())
            {
                info.nodes.emplace_back(nodeString(item, "node_id"), nodeString(item, "node_name"));
            }
        }
    }
    return info;
}

std::string clusterNodeBundle(const string_view archiveData, const string_view nodeId)
{
    const auto entries = archiveEntryMap(archiveData);
    const auto manifestText = readOptionalArchiveFile(entries, "manifest.json");
    if (manifestText.empty())
    {
        throw Exception("Backup archive has no manifest.json");
    }
    xdoc::Document manifest;
    manifest.load(String(manifestText));
    const auto clusterNode = child(manifest.root(), "cluster");
    if (!clusterNode)
    {
        throw Exception("The backup is not a cluster backup (manifest has no cluster section)");
    }
    if (const auto nodes = child(clusterNode, "nodes"))
    {
        for (const auto& item: nodes->nodes())
        {
            if (nodeString(item, "node_id") == nodeId)
            {
                const auto archivePath = nodeString(item, "archive_path");
                const auto found = entries.find(archivePath);
                if (found == entries.end())
                {
                    throw Exception("Cluster backup is missing node artefacts " + archivePath);
                }
                return found->second;
            }
        }
    }
    throw Exception("Cluster backup has no local artefacts for node " + string(nodeId));
}

void restoreClusterSharedState(const Settings& settings, const string_view archiveData, const string& dataMode)
{
    const auto targetMode = lowerAscii(dataMode);
    if (targetMode != "preserve" && targetMode != "restore" && targetMode != "clear")
    {
        throw Exception("Unknown data mode '" + dataMode + "'; use preserve, restore or clear");
    }
    const auto entries = archiveEntryMap(archiveData);
    const auto manifestText = readOptionalArchiveFile(entries, "manifest.json");
    if (manifestText.empty())
    {
        throw Exception("Backup archive has no manifest.json");
    }
    xdoc::Document manifest;
    manifest.load(String(manifestText));
    const auto manifestRoot = manifest.root();
    if (nodeString(manifestRoot, "format") != "xmq-backup")
    {
        throw Exception("The archive is not a full backup (manifest format is not xmq-backup)");
    }
    if (!child(manifestRoot, "cluster"))
    {
        throw Exception("The backup is not a cluster backup; use the node restore path");
    }

    const auto dumpText = readOptionalArchiveFile(entries, "configuration-database.jsonl");
    const auto pool = settings.accountsPool();
    if (!pool)
    {
        throw Exception("The configuration database is not available for restore");
    }
    restoreConfigurationDatabase(pool, dumpText, true);

    if (targetMode == "preserve")
    {
        return;
    }

    shared_ptr<StorageBackend> ownedStorage;
    StorageBackend*            storage = openOfflineStorage(settings, ownedStorage);
    if (!storage)
    {
        throw Exception("The cluster has no persistent storage to " + targetMode);
    }
    try
    {
        clearStorageRecords(*storage, false);
        if (targetMode == "restore")
        {
            const auto records = parseStorageRecords(readOptionalArchiveFile(entries, "storage-records.jsonl"));
            writeStorageRecords(*storage, records);
            const auto clusterKeys = parseClusterKeys(readOptionalArchiveFile(entries, "cluster-state.jsonl"));
            restoreClusterDataToBackend(*storage, clusterKeys, false);
        }
        else if (auto* redis = dynamic_cast<RedisStorage*>(storage))
        {
            redis->clearClusterRetainedData();
        }
    }
    catch (const Exception& error)
    {
        if (ownedStorage)
        {
            ownedStorage->disconnect();
        }
        throw Exception("Cannot " + targetMode + " cluster persistent storage: " + error.message().c_str());
    }
    if (ownedStorage)
    {
        ownedStorage->disconnect();
    }
}

void restoreBackupToCurrentNode(const Settings& settings, const string_view archiveData, const std::string& dataMode)
{
    const auto targetMode = lowerAscii(dataMode);
    if (targetMode != "preserve" && targetMode != "restore" && targetMode != "clear")
    {
        throw Exception("Unknown data mode '" + dataMode + "'; use preserve, restore or clear");
    }
    const auto entriesVector = extractZipArchive(archiveData);
    map<string, string> entries;
    for (const auto& entry: entriesVector)
    {
        entries[entry.path] = entry.content;
    }
    const auto manifestText = readOptionalArchiveFile(entries, "manifest.json");
    if (manifestText.empty())
    {
        throw Exception("Backup archive has no manifest.json");
    }
    xdoc::Document manifest;
    manifest.load(String(manifestText));
    const auto manifestRoot = manifest.root();
    if (nodeString(manifestRoot, "format") != "xmq-backup")
    {
        throw Exception("The archive is not a full backup (manifest format is not xmq-backup)");
    }
    if (manifestRoot->findFirst("version") && manifestRoot->findFirst("version")->getInteger() != 1)
    {
        throw Exception("Unsupported backup archive version");
    }
    const auto configurationText = readOptionalArchiveFile(entries, "configuration.json");
    if (configurationText.empty())
    {
        throw Exception("Backup archive has no configuration.json");
    }
    const auto currentNodeId = nodeIdentity(settings);
    const auto backupNodeId = nodeString(manifestRoot, "node_id");
    if (currentNodeId.empty() || backupNodeId != currentNodeId)
    {
        throw Exception("The backup belongs to another node (" +
                        (backupNodeId.empty() ? string("no node identity") : backupNodeId) +
                        "); live restore is only for this node's own backup");
    }
    const auto configurationPath = settings.configurationPath();
    if (configurationPath.empty())
    {
        throw Exception("The node has no configuration file path for live restore");
    }
    const auto configurationDirectory = fs::path(configurationPath).parent_path();
    fs::create_directories(configurationDirectory);

    // Material files are restored to the paths the backup configuration names. For the same node
    // these are its own local paths.
    if (const auto filesNode = manifestRoot->findFirst("files"))
    {
        for (const auto& item: filesNode->nodes())
        {
            const auto source = nodeString(item, "source_path");
            const auto archivePath = nodeString(item, "archive_path");
            if (source.empty() || archivePath.empty())
            {
                continue;
            }
            const auto found = entries.find(archivePath);
            if (found == entries.end())
            {
                throw Exception("Backup archive is missing listed file " + archivePath);
            }
            fs::path destination(source);
            if (destination.is_relative())
            {
                destination = configurationDirectory / destination;
            }
            writeRestoredFile(destination, found->second);
        }
    }

    // Extension configuration files are overwritten as a set: remove the current live .conf set
    // first so a backup that had none does not leave stale configuration in force.
    {
        error_code error;
        fs::remove(configurationDirectory / "xmq_extensions.conf", error);
        const auto extensionDirectory = configurationDirectory / "xmq_extensions.d";
        if (fs::is_directory(extensionDirectory, error))
        {
            for (const auto& entry: fs::directory_iterator(extensionDirectory, error))
            {
                if (!error && entry.is_regular_file(error) && entry.path().extension() == ".conf")
                {
                    error_code ignored;
                    fs::remove(entry.path(), ignored);
                }
            }
        }
        for (const auto& [name, content]: entries)
        {
            if (!(name == "xmq_extensions.conf" || name.starts_with("xmq_extensions.d/")))
            {
                continue;
            }
            fs::path relative(name);
            for (const auto& part: relative)
            {
                if (part == "..")
                {
                    throw Exception("Backup archive has an unsafe extension path " + name);
                }
            }
            writeRestoredFile(configurationDirectory / relative, content);
        }
    }

    writeRestoredFile(configurationPath, configurationText);
    writeRestoredFile(configurationDirectory / cluster::NodeIdentity::FileName, currentNodeId + "\n");

    // Overwrite the configuration database tables from the archive dump.
    auto dumpText = readOptionalArchiveFile(entries, "configuration-database.jsonl");
    const auto pool = settings.accountsPool();
    if (!pool)
    {
        throw Exception("The configuration database is not available for restore");
    }
    restoreConfigurationDatabase(pool, dumpText, true);

    if (targetMode != "preserve")
    {
        shared_ptr<StorageBackend> ownedStorage;
        StorageBackend*            storage = openOfflineStorage(settings, ownedStorage);
        if (!storage)
        {
            throw Exception("The current node has no persistent storage to " + targetMode);
        }
        try
        {
            clearStorageRecords(*storage);
            if (targetMode == "restore")
            {
                const auto records = parseStorageRecords(readOptionalArchiveFile(entries, "storage-records.jsonl"));
                writeStorageRecords(*storage, records);
            }
        }
        catch (const Exception& error)
        {
            ownedStorage->disconnect();
            throw Exception("Cannot " + targetMode + " persistent storage: " + error.message().c_str());
        }
        ownedStorage->disconnect();
    }
}

SavedArchiveFile saveArchiveFile(const std::string& bytes, const std::string& directory,
                                    const std::string& fileName, const bool ownerOnly)
{
    const auto trim = [](const std::string& text)
    {
        const auto first = text.find_first_not_of(" \t\r\n");
        if (first == std::string::npos)
        {
            return std::string {};
        }
        const auto last = text.find_last_not_of(" \t\r\n");
        return text.substr(first, last - first + 1);
    };
    const auto directoryText = trim(directory);
    const auto name = trim(fileName);
    if (directoryText.empty())
    {
        throw Exception("A backup archive directory is required");
    }
    if (name.empty() || name == "." || name == ".." ||
        name.find('/') != std::string::npos || name.find('\\') != std::string::npos)
    {
        throw Exception("The archive name must be a single file name without a directory: '" + name + "'");
    }
    const auto targetDirectory = fs::absolute(directoryText).lexically_normal();
    error_code error;
    fs::create_directories(targetDirectory, error);
    if (error || !fs::is_directory(targetDirectory, error))
    {
        throw Exception("Cannot create archive directory " + targetDirectory.string() +
                        (error ? ": " + error.message() : ""));
    }
    const auto filePath = targetDirectory / name;
    {
        ofstream output(filePath, ios::binary | ios::trunc);
        if (!output)
        {
            throw Exception("Cannot write archive file " + filePath.string());
        }
        output.write(bytes.data(), static_cast<streamsize>(bytes.size()));
        if (!output.flush())
        {
            throw Exception("Cannot write archive file " + filePath.string());
        }
    }
#ifndef _WIN32
    error_code permissionError;
    fs::permissions(filePath,
                    ownerOnly ? (fs::perms::owner_read | fs::perms::owner_write)
                              : (fs::perms::owner_read | fs::perms::owner_write | fs::perms::group_read),
                    fs::perm_options::replace, permissionError);
#endif
    return {filePath.string(), name, bytes.size()};
}

} // namespace xmq
