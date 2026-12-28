/*
 * This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at https://mozilla.org/MPL/2.0/.
 */

#include "server/BackupArchive.h"
#include "server/Settings/ClusterStore.h"
#include "server/Settings/ConfigurationStore.h"
#include "server/Settings/PasswordHash.h"
#include "server/Settings/Settings.h"
#include "server/Settings/UserStore.h"
#include "common/DirectoryNames.h"
#include "common/ZipArchive.h"
#include "storage/RedisStorage.h"
#include "storage/SQLStorage.h"
#include "storage/StorageBackend.h"
#include "test/TestServers.h"

#include <gtest/gtest.h>

#include <atomic>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <map>
#include <string>
#include <vector>

using namespace std;
using namespace sptk;
using namespace xmq;

namespace {

class BackupTestDirectory
{
public:
    explicit BackupTestDirectory(const string& label)
    {
        static atomic<unsigned long long> counter {0};
        m_path = DirectoryNames::tempDirectory() /
                 ("xmq_backup_test_" + label + "_" + to_string(counter.fetch_add(1)));
        error_code ignored;
        filesystem::remove_all(m_path, ignored);
        filesystem::create_directories(m_path, ignored);
    }

    ~BackupTestDirectory()
    {
        error_code ignored;
        filesystem::remove_all(m_path, ignored);
    }

    [[nodiscard]] const filesystem::path& path() const { return m_path; }
    [[nodiscard]] filesystem::path        file(const string& name) const { return m_path / name; }

private:
    filesystem::path m_path;
};

struct ConfigurationScope
{
    filesystem::path previous;

    explicit ConfigurationScope(const filesystem::path& configurationFile)
        : previous(DirectoryNames::confDirectory() / "xmq_server.conf")
    {
        DirectoryNames::setConfigurationFile(configurationFile);
    }

    ~ConfigurationScope()
    {
        DirectoryNames::setConfigurationFile(previous);
    }
};

string asString(const String& value)
{
    return {value.c_str(), value.size()};
}

string slashPath(const filesystem::path& path)
{
    return path.generic_string();
}

string slashText(string text)
{
#ifdef _WIN32
    for (auto& character: text)
    {
        if (character == '\\')
        {
            character = '/';
        }
    }
#endif
    return text;
}

/// JSON string escaping for values embedded into a config written by this file. A test path on
/// Windows carries backslashes; inserted raw into a JSON string they make the file unparseable
/// ("Unknown escape character").
string jsonQuoteValue(const string& value)
{
    string quoted;
    for (const auto character: value)
    {
        switch (character)
        {
            case '\"': quoted += "\\\""; break;
            case '\\': quoted += "\\\\"; break;
            case '\n': quoted += "\\n"; break;
            case '\r': quoted += "\\r"; break;
            case '\t': quoted += "\\t"; break;
            default: quoted += character; break;
        }
    }
    return quoted;
}

map<string, string> archiveEntries(const string& archive)
{
    map<string, string> entries;
    for (auto& entry: extractZipArchive(archive))
    {
        entries[entry.path] = std::move(entry.content);
    }
    return entries;
}

bool containsText(const string& text, const string& needle)
{
    return text.find(needle) != string::npos;
}

string readFile(const filesystem::path& path)
{
    ifstream input(path, ios::binary);
    return {istreambuf_iterator<char>(input), istreambuf_iterator<char>()};
}

string readNodeIdentityFile(const filesystem::path& path)
{
    ifstream input(path);
    string text;
    getline(input, text);
    return text;
}

string configurationText(const filesystem::path& certFile, const filesystem::path& keyFile,
                         const string& storageUri)
{
    String text = R"({
        "connections": {
            "listener": [{"id": 1, "name": "Default", "protocol": "MQTT", "bind_ip": "127.0.0.1",
                          "port": 18891, "threads": 1, "enable": true},
                         {"id": 2, "name": "TLS", "protocol": "MQTT+SSL", "bind_ip": "127.0.0.1",
                          "port": 18892, "threads": 1, "enable": true}],
            "ssl_keys": {"cafile": "", "keyfile": "__KEY__", "certfile": "__CERT__", "verify_depth": 0}
        },
        "server_limits": {"send_threads": 1, "receive_threads": 1, "max_topic_alias": 8},
        "queue_limits": {"max_size": 128, "max_inflight_messages": 16},
        "authentication": {"allow_anonymous": false},
        "persistence": {"uri": "__STORAGE__", "enabled": true, "clean_start": false,
                        "max_storage_connections": 2},
        "logging": {"log_to": "xmq_server.log", "min_log_level": "INFO", "log_level": {
            "ack": "INFO", "connect": "INFO", "disconnect": "INFO", "publish": "INFO",
            "subscribe": "INFO", "unsubscribe": "INFO", "server_connections": "INFO",
            "server_events": "INFO", "cluster_connections": "INFO", "cluster_events": "INFO"}},
        "web_service": {"listener_port": 18893, "encrypted": false,
                        "certfile": "__CERT__", "keyfile": "__KEY__"},
        "otlp": {"enabled": true, "endpoint": "http://collector.example:4318",
                 "interval_seconds": 60, "username": "collector-user", "password": "collector-secret"},
        "bridges": [{"id": 1, "node_name": "bridge", "enabled": true, "host_port": "bridge.example:1883",
                     "username": "bridge-user", "password": "bridge-secret", "client_id": "bridge-client",
                     "clean_session": true, "topics": ["#"], "mode": "out"}],
        "cluster": {"this_node": {"node_name": "backup-node", "host_port": "backup.example:8883"}}
    })";
    text = text.replace("__CERT__", String(jsonQuoteValue(certFile.string())));
    text = text.replace("__KEY__", String(jsonQuoteValue(keyFile.string())));
    text = text.replace("__STORAGE__", String(jsonQuoteValue(storageUri)));
    return asString(text);
}

void prepareSource(const BackupTestDirectory& directory, const string& storageUri)
{
    const auto cert = directory.file("node.crt");
    const auto key = directory.file("node.key");
    Buffer("CERTIFICATE-DATA").saveToFile(cert);
    Buffer("PRIVATE-KEY-DATA").saveToFile(key);
    Buffer(configurationText(cert, key, storageUri)).saveToFile(directory.file("xmq_server.conf"));
    Buffer(R"({"extensions":[{"name":"webhook","extension_instance":"",
        "library":"/usr/local/lib/xmq-extensions/libxmq_webhook.so","enabled":false,
        "settings":{"url":"https://hooks.example/notify","password":"extension-secret"}}]})")
        .saveToFile(directory.file("xmq_extensions.conf"));
}

void populateAccountsAndStorage(const Settings& settings, const filesystem::path& storageFile)
{
    const auto storageUri = "sqlite3://localhost/" + storageFile.string();
    const auto pool = settings.accountsPool();
    ASSERT_TRUE(pool);
    UserStore store(pool);
    UserStore::User user;
    user.m_username = "alice";
    user.m_password = PasswordHash::hash("alice-secret");
    user.m_enabled = true;
    const auto groups = store.groups();
    vector<int64_t> memberships;
    for (const auto& group: groups)
    {
        if (asString(group.m_name) == "Default")
        {
            memberships.push_back(group.m_id);
        }
    }
    const auto userId = store.addUserWithGroups(user, memberships);
    ASSERT_GT(userId, 0);
    UserStore::AclRule rule;
    rule.m_groupName = "Default";
    rule.m_action = "publish";
    rule.m_deny = false;
    rule.m_filter = "test/#";
    rule.m_source = "manual";
    rule.m_order = 1;
    store.addAclRule(rule);
    const auto sourceNodeId = asString(settings.nodeIdentity());
    ASSERT_FALSE(sourceNodeId.empty());
    ConfigurationStore extensions(pool, sourceNodeId);
    extensions.createSchema();
    ConfigurationStore::Row integration;
    integration.m_extension = "message_export";
    integration.m_extensionInstance = "message_export-1";
    integration.m_name = "Orders";
    integration.m_enabled = true;
    integration.m_settings = {
        {"url", "https://user:integration-secret@db.example/orders"},
        {"password", "integration-password"}
    };
    extensions.insert(integration);

    SQLStorage storage(storageUri, nullptr, 1, false);
    storage.connect();
    storage.put(storage::key(RecordKind::Session, {"client-1"}), Buffer("session-bytes"));
    storage.put(storage::key(RecordKind::SessionMessage, {"client-1", "1"}), Buffer("message-bytes"));
    storage.put(storage::key(RecordKind::Retained, {"backup-node", "sensors/temp"}), Buffer("retained-bytes"));
    storage.disconnect();
}

TEST(XMQ_BackupArchiveTests, ZipCompressedRoundTripAndCrcCheck)
{
    const vector<ZipEntry> entries = {
        {"manifest.json", R"({"format":"test"})"},
        {"long.txt", string(20000, 'a')},
        {"empty.bin", ""}
    };
    const auto archive = buildZipArchive(entries, true);
    const auto extracted = extractZipArchive(archive);
    ASSERT_EQ(entries.size(), extracted.size());
    for (size_t index = 0; index < entries.size(); ++index)
    {
        EXPECT_EQ(entries[index].path, extracted[index].path);
        EXPECT_EQ(entries[index].content, extracted[index].content);
    }
    const auto stored = buildZipArchive({{"a.txt", "hello world"}}, false);
    auto damaged = stored;
    damaged[30 + 5 + 2] ^= 0x5a; // inside the stored payload after the local header and name
    EXPECT_THROW((void) extractZipArchive(damaged), Exception);
}

TEST(XMQ_BackupArchiveTests, BackupCarriesFullRestoreDataAndTemplateCarriesNoSecrets)
{
    BackupTestDirectory directory("backup");
    const auto          storageFile = directory.file("storage.db");
    const auto          storageUri = "sqlite3://localhost/" + storageFile.string();
    prepareSource(directory, storageUri);
    const ConfigurationScope scope(directory.file("xmq_server.conf"));

    Settings settings;
    settings.loadConfiguration(directory.file("xmq_server.conf"));
    populateAccountsAndStorage(settings, storageFile);

    EXPECT_EQ((DirectoryNames::dataDirectory() / "backups").lexically_normal().string(),
              defaultBackupDirectory(settings));
    const auto generatedBackupName = defaultBackupFileName(settings);
    const auto generatedTemplateName = defaultTemplateFileName(settings);
    EXPECT_EQ(string::npos, generatedBackupName.find('T'));
    EXPECT_EQ(string::npos, generatedBackupName.find('Z'));
    EXPECT_EQ(string::npos, generatedTemplateName.find('T'));
    EXPECT_EQ(string::npos, generatedTemplateName.find('Z'));
    EXPECT_TRUE(generatedBackupName.starts_with("xmq-backup-backup-node-"));
    EXPECT_TRUE(generatedBackupName.ends_with(".zip"));
    EXPECT_TRUE(generatedTemplateName.starts_with("xmq-template-backup-node-"));
    EXPECT_TRUE(generatedTemplateName.ends_with(".zip"));

    const auto backup = createBackupArchive(settings, nullptr);
    EXPECT_NE(string::npos, backup.fileName.find("xmq-backup-backup-node-"));
    EXPECT_NE(string::npos, backup.fileName.find(".zip"));
    const auto backupEntries = archiveEntries(backup.content);

    ASSERT_TRUE(backupEntries.contains("manifest.json"));
    EXPECT_TRUE(containsText(backupEntries.at("manifest.json"), "\"format\": \"xmq-backup\""));
    EXPECT_TRUE(containsText(backupEntries.at("manifest.json"), "\"version\": 1"));
    EXPECT_TRUE(backupEntries.contains("configuration.json"));
    EXPECT_TRUE(containsText(backupEntries.at("configuration.json"), "collector-secret"));
    EXPECT_TRUE(containsText(backupEntries.at("configuration.json"), "bridge-secret"));
    EXPECT_TRUE(backupEntries.contains("xmq_node.id"));
    EXPECT_FALSE(backupEntries.contains("xmq_users.db"));
    EXPECT_TRUE(backupEntries.contains("configuration-database.jsonl"));
    EXPECT_TRUE(backupEntries.contains("storage-records.jsonl"));
    EXPECT_TRUE(backupEntries.contains("xmq_extensions.conf"));
    EXPECT_TRUE(containsText(backupEntries.at("xmq_extensions.conf"), "extension-secret"));
    EXPECT_TRUE(containsText(backupEntries.at("configuration-database.jsonl"), "\"xmq_user\""));
    EXPECT_TRUE(containsText(backupEntries.at("configuration-database.jsonl"), "pbkdf2-sha256"));
    EXPECT_TRUE(containsText(backupEntries.at("configuration-database.jsonl"), "\"xmq_acl_rule\""));
    EXPECT_TRUE(containsText(backupEntries.at("configuration-database.jsonl"), "test/#"));
    EXPECT_TRUE(containsText(backupEntries.at("configuration-database.jsonl"), "integration-secret"));

    bool foundCert = false;
    bool foundKey = false;
    for (const auto& [name, content]: backupEntries)
    {
        if (name.starts_with("files/"))
        {
            foundCert = foundCert || content == "CERTIFICATE-DATA";
            foundKey = foundKey || content == "PRIVATE-KEY-DATA";
        }
    }
    EXPECT_TRUE(foundCert);
    EXPECT_TRUE(foundKey);

    // The record values are Base64 encoded and preserve arbitrary bytes.
    EXPECT_TRUE(containsText(backupEntries.at("storage-records.jsonl"), "\"Session\""));
    EXPECT_TRUE(containsText(backupEntries.at("storage-records.jsonl"), "\"Retained\""));
    EXPECT_TRUE(containsText(backupEntries.at("storage-records.jsonl"), "\"client-1\""));

    const auto templated = createTemplateArchive(settings);
    EXPECT_NE(string::npos, templated.fileName.find("xmq-template-backup-node-"));
    const auto templateEntries = archiveEntries(templated.content);
    ASSERT_TRUE(templateEntries.contains("manifest.json"));
    EXPECT_TRUE(containsText(templateEntries.at("manifest.json"), "\"format\": \"xmq-template\""));
    EXPECT_TRUE(containsText(templateEntries.at("manifest.json"), "\"version\": 1"));
    EXPECT_TRUE(templateEntries.contains("xmq_server.conf"));
    EXPECT_TRUE(templateEntries.contains("xmq_node.id"));
    EXPECT_TRUE(templateEntries.contains("xmq_users.db"));
    EXPECT_TRUE(templateEntries.contains("xmq_extensions.conf"));

    const auto templateConfiguration = templateEntries.at("xmq_server.conf");
    for (const auto* secret: {"collector-secret", "bridge-secret", "extension-secret", "alice-secret",
                              "PRIVATE-KEY-DATA", "integration-secret", "integration-password"})
    {
        EXPECT_EQ(string::npos, templateConfiguration.find(secret)) << secret;
        EXPECT_EQ(string::npos, templateEntries.at("manifest.json").find(secret)) << secret;
    }
    EXPECT_TRUE(containsText(templateConfiguration, "\"enabled\": false"));
    EXPECT_TRUE(containsText(templateConfiguration, "redis://localhost:6379"));

    // Extract the template into a fresh directory and make sure it starts from a clean standalone
    // configuration; the accounts database has no password verifiers and no cluster credential.
    BackupTestDirectory unpacked("template");
    const auto          dbFile = unpacked.file("xmq_users.db");
    const auto          confFile = unpacked.file("xmq_server.conf");
    Buffer(templateEntries.at("xmq_users.db")).saveToFile(dbFile);
    Buffer(templateConfiguration).saveToFile(confFile);
    for (const auto& [name, content]: templateEntries)
    {
        if (name == "xmq_extensions.conf")
        {
            Buffer(content).saveToFile(unpacked.file(name));
        }
    }
    const auto templateIdFile = unpacked.file("xmq_node.id");
    Buffer(templateEntries.at("xmq_node.id")).saveToFile(templateIdFile);

    Strings warnings;
    Strings problems;
    const auto configError = Settings::checkConfiguration(confFile, warnings, &problems);
    EXPECT_TRUE(configError.empty()) << asString(configError);

    {
        auto pool = make_shared<DatabaseConnectionPool>(DirectoryNames::sqliteUri(dbFile), 1);
        UserStore templateStore(pool);
        const auto users = templateStore.users();
        ASSERT_EQ(2U, users.size());
        for (const auto& item: users)
        {
            EXPECT_TRUE(item.m_password.empty()) << asString(item.m_username);
        }
        ASSERT_TRUE(templateStore.findUser("admin").has_value());
        EXPECT_TRUE(templateStore.findUser("admin")->m_password.empty());
        EXPECT_TRUE(templateStore.findUser("alice").has_value());
        EXPECT_FALSE(templateStore.findUser("cluster").has_value());
        const auto rules = templateStore.aclRules();
        ASSERT_EQ(1U, rules.size());
        EXPECT_EQ("test/#", asString(rules[0].m_filter));
        {
            const AutoDatabaseConnection connection(*pool);
            Query credential(connection.connection(), "SELECT count(*) AS count FROM xmq_cluster_credential");
            credential.open();
            EXPECT_EQ(0, credential["count"].asInt64());
            Query psk(connection.connection(), "SELECT count(*) AS count FROM xmq_psk_identity");
            psk.open();
            EXPECT_EQ(0, psk["count"].asInt64());
        }
        ClusterStore cluster(pool);
        const auto nodes = cluster.nodes();
        ASSERT_EQ(1U, nodes.size());
        EXPECT_EQ("Standalone", asString(nodes[0].m_state));
        EXPECT_FALSE(nodes[0].m_clusterEnabled);
        EXPECT_NE(asString(settings.nodeIdentity()), asString(nodes[0].m_nodeId));
        EXPECT_EQ(asString(nodes[0].m_nodeId), readNodeIdentityFile(templateIdFile));
        ConfigurationStore integrations(pool, asString(nodes[0].m_nodeId));
        const auto integration = integrations.find("message_export", "message_export-1");
        ASSERT_TRUE(integration.has_value());
        EXPECT_EQ("https://user:*****@db.example/orders", integration->m_settings.at("url"));
        EXPECT_EQ("", integration->m_settings.at("password"));
    }

    {
        const ConfigurationScope templateScope(confFile);
        Settings templateSettings;
        EXPECT_NO_THROW(templateSettings.loadConfiguration(confFile));
        EXPECT_FALSE(templateSettings.m_cluster.m_enabled.asBool());
        EXPECT_FALSE(templateSettings.m_persistence.m_enabled.asBool());
        EXPECT_FALSE(templateSettings.administratorPasswordSet());
        EXPECT_TRUE(templateSettings.m_otlp.m_enabled.isNull() || !templateSettings.m_otlp.m_enabled.asBool());
        EXPECT_EQ(2U, templateSettings.m_connections.m_listener.size());
        EXPECT_TRUE(slashText(asString(templateSettings.m_logging.m_log_to.asString()))
                        .starts_with(slashPath(unpacked.path())));
    }

    {
        BackupTestDirectory rejected("rejected");
        RestoreOptions      rejectedOptions;
        rejectedOptions.targetConfigurationFile = rejected.file("xmq_server.conf").string();
        EXPECT_THROW(restoreBackupArchive(templated.content, rejectedOptions), Exception);
    }

    BackupTestDirectory restored("restored");
    const auto          restoredConfig = restored.file("xmq_server.conf");
    RestoreOptions      options;
    options.targetConfigurationFile = restoredConfig.string();
    ASSERT_NO_THROW(restoreBackupArchive(backup.content, options));
    EXPECT_TRUE(filesystem::is_regular_file(restoredConfig));
    EXPECT_TRUE(filesystem::is_regular_file(restored.file("xmq_node.id")));
    EXPECT_EQ(asString(settings.nodeIdentity()), readNodeIdentityFile(restored.file("xmq_node.id")));
    EXPECT_TRUE(containsText(readFile(restored.file("xmq_extensions.conf")), "extension-secret"));
    EXPECT_TRUE(filesystem::is_regular_file(restored.file("xmq_users.db")));
    EXPECT_TRUE(filesystem::is_regular_file(restored.file("xmq_storage.db")));

    {
        const ConfigurationScope restoredScope(restoredConfig);
        Settings restoredSettings;
        ASSERT_NO_THROW(restoredSettings.loadConfiguration(restoredConfig));
        EXPECT_EQ(asString(settings.nodeIdentity()), asString(restoredSettings.nodeIdentity()));
        EXPECT_EQ("collector-secret", asString(restoredSettings.m_otlp.m_password.asString()));
        ASSERT_EQ(2U, restoredSettings.m_connections.m_listener.size());
        const auto restoredCert = asString(restoredSettings.m_connections.m_ssl_keys.m_certfile.asString());
        EXPECT_TRUE(slashText(restoredCert).starts_with(slashPath(restored.path()))) << restoredCert;
        EXPECT_TRUE(filesystem::is_regular_file(restoredCert));

        const auto pool = restoredSettings.accountsPool();
        ASSERT_TRUE(pool);
        UserStore store(pool);
        const auto alice = store.findUser("alice");
        ASSERT_TRUE(alice.has_value());
        EXPECT_TRUE(PasswordHash::verify("alice-secret", asString(alice->m_password)));
        EXPECT_EQ(1U, store.aclRules().size());
        EXPECT_TRUE(store.findUser("cluster").has_value());

        const auto storageUri = asString(restoredSettings.m_persistence.m_redis_uri.asString());
        EXPECT_TRUE(slashText(storageUri).find(slashPath(restored.path())) != string::npos) << storageUri;
        SQLStorage storage(storageUri, nullptr, 1, false);
        storage.connect();
        optional<RecordData> session;
        storage.get(storage::key(RecordKind::Session, {"client-1"}),
                    [&session](const optional<RecordData>& value) { session = value; });
        ASSERT_TRUE(session.has_value());
        EXPECT_EQ("session-bytes", string(session->c_str(), session->bytes()));
        optional<RecordData> retained;
        storage.get(storage::key(RecordKind::Retained, {"backup-node", "sensors/temp"}),
                    [&retained](const optional<RecordData>& value) { retained = value; });
        ASSERT_TRUE(retained.has_value());
        EXPECT_EQ("retained-bytes", string(retained->c_str(), retained->bytes()));
        storage.disconnect();
    }

    // A second restore into the same non-empty target must be refused, not merged.
    EXPECT_THROW(restoreBackupArchive(backup.content, options), Exception);
}

TEST(XMQ_BackupArchiveTests, RestoreToCurrentNodeOverwritesConfigAndHandlesDataModes)
{
    BackupTestDirectory directory("live_restore");
    const auto          storageFile = directory.file("storage.db");
    const auto          storageUri = "sqlite3://localhost/" + storageFile.string();
    prepareSource(directory, storageUri);
    const ConfigurationScope scope(directory.file("xmq_server.conf"));

    Settings settings;
    settings.loadConfiguration(directory.file("xmq_server.conf"));
    populateAccountsAndStorage(settings, storageFile);
    const auto backup = createBackupArchive(settings, nullptr);

    const auto addBob = [&]()
    {
        auto pool = settings.accountsPool();
        ASSERT_TRUE(pool);
        UserStore store(pool);
        UserStore::User bob;
        bob.m_username = "bob";
        bob.m_password = PasswordHash::hash("bob-secret");
        bob.m_enabled = true;
        store.addUser(bob);
        UserStore::AclRule extra;
        extra.m_groupName = "Default";
        extra.m_action = "subscribe";
        extra.m_deny = false;
        extra.m_filter = "extra/#";
        store.addAclRule(extra);
    };
    const auto extraKey = storage::key(RecordKind::Session, {"extra-client"});
    const auto putExtra = [&]()
    {
        SQLStorage storage(storageUri, nullptr, 1, false);
        storage.connect();
        storage.put(extraKey, Buffer("extra-session"));
        storage.disconnect();
    };
    const auto sessionValue = [&](const string& clientId)
    {
        SQLStorage storage(storageUri, nullptr, 1, false);
        storage.connect();
        optional<RecordData> result;
        storage.get(storage::key(RecordKind::Session, {clientId}),
                    [&result](const optional<RecordData>& value) { result = value; });
        storage.disconnect();
        return result ? string(result->c_str(), result->bytes()) : string {};
    };

    // Restore data mode: config is overwritten and storage is replaced with backup records.
    addBob();
    putExtra();
    ASSERT_TRUE(UserStore(settings.accountsPool()).findUser("bob").has_value());
    restoreBackupToCurrentNode(settings, backup.content, "restore");
    {
        UserStore store(settings.accountsPool());
        EXPECT_FALSE(store.findUser("bob").has_value());
        EXPECT_EQ(1U, store.aclRules().size());
    }
    EXPECT_EQ("session-bytes", sessionValue("client-1"));
    EXPECT_TRUE(sessionValue("extra-client").empty());

    // Preserve data mode: configuration is overwritten, storage is left as it is.
    addBob();
    putExtra();
    restoreBackupToCurrentNode(settings, backup.content, "preserve");
    EXPECT_FALSE(UserStore(settings.accountsPool()).findUser("bob").has_value());
    EXPECT_EQ("session-bytes", sessionValue("client-1"));
    EXPECT_EQ("extra-session", sessionValue("extra-client"));

    // Clear data mode: configuration is overwritten, stored records are removed.
    restoreBackupToCurrentNode(settings, backup.content, "clear");
    EXPECT_TRUE(sessionValue("client-1").empty());
    EXPECT_TRUE(sessionValue("extra-client").empty());
}

TEST(XMQ_BackupArchiveTests, OfflineEmergencyRestoreOverwritesBrokenConfigurationAndHandlesDataModes)
{
    BackupTestDirectory directory("offline_emergency");
    const auto          storageFile = directory.file("storage.db");
    const auto          storageUri = "sqlite3://localhost/" + storageFile.string();
    prepareSource(directory, storageUri);
    const ConfigurationScope scope(directory.file("xmq_server.conf"));

    Settings settings;
    settings.loadConfiguration(directory.file("xmq_server.conf"));
    populateAccountsAndStorage(settings, storageFile);
    const auto backup = createBackupArchive(settings, nullptr);
    const auto configurationFile = directory.file("xmq_server.conf");

    const auto addBob = [&]()
    {
        auto pool = settings.accountsPool();
        ASSERT_TRUE(pool);
        UserStore store(pool);
        UserStore::User bob;
        bob.m_username = "bob";
        bob.m_password = PasswordHash::hash("bob-secret");
        bob.m_enabled = true;
        store.addUser(bob);
    };
    const auto putSession = [&](const string& clientId, const string& value)
    {
        SQLStorage storage(storageUri, nullptr, 1, false);
        storage.connect();
        storage.put(storage::key(RecordKind::Session, {clientId}), Buffer(value));
        storage.disconnect();
    };
    const auto sessionValue = [&](const string& clientId)
    {
        SQLStorage storage(storageUri, nullptr, 1, false);
        storage.connect();
        optional<RecordData> result;
        storage.get(storage::key(RecordKind::Session, {clientId}),
                    [&result](const optional<RecordData>& value) { result = value; });
        storage.disconnect();
        return result ? string(result->c_str(), result->bytes()) : string {};
    };
    const auto options = [&]
    {
        RestoreOptions value;
        value.targetConfigurationFile = configurationFile.string();
        value.overwriteExisting = true;
        return value;
    };

    // Preserve: a broken configuration file is replaced and the configuration database is
    // overwritten, while existing broker data stays untouched.
    addBob();
    putSession("client-1", "changed-bytes");
    putSession("extra-client", "extra-bytes");
    Buffer("{ broken configuration").saveToFile(configurationFile);
    auto preserve = options();
    preserve.dataMode = "preserve";
    ASSERT_NO_THROW(restoreBackupArchive(backup.content, preserve));
    EXPECT_TRUE(containsText(readFile(configurationFile), "backup-node"));
    EXPECT_FALSE(UserStore(settings.accountsPool()).findUser("bob").has_value());
    EXPECT_EQ("changed-bytes", sessionValue("client-1"));
    EXPECT_EQ("extra-bytes", sessionValue("extra-client"));

    // Restore: configuration is replaced, stored records are cleared and backup records restored.
    addBob();
    putSession("extra-client", "extra-again");
    auto restore = options();
    restore.dataMode = "restore";
    ASSERT_NO_THROW(restoreBackupArchive(backup.content, restore));
    EXPECT_FALSE(UserStore(settings.accountsPool()).findUser("bob").has_value());
    EXPECT_EQ("session-bytes", sessionValue("client-1"));
    EXPECT_TRUE(sessionValue("extra-client").empty());

    // Clear: configuration is replaced and stored records are removed without importing backup.
    addBob();
    putSession("extra-client", "extra-clear");
    auto clear = options();
    clear.dataMode = "clear";
    ASSERT_NO_THROW(restoreBackupArchive(backup.content, clear));
    EXPECT_FALSE(UserStore(settings.accountsPool()).findUser("bob").has_value());
    EXPECT_TRUE(sessionValue("client-1").empty());
    EXPECT_TRUE(sessionValue("extra-client").empty());
}

TEST(XMQ_BackupArchiveTests, LocalNodeArtefactsRoundTripOverwritesNodeFiles)
{
    BackupTestDirectory directory("local_artefacts");
    const auto          storageFile = directory.file("storage.db");
    const auto          storageUri = "sqlite3://localhost/" + storageFile.string();
    prepareSource(directory, storageUri);
    const ConfigurationScope scope(directory.file("xmq_server.conf"));

    Settings settings;
    settings.loadConfiguration(directory.file("xmq_server.conf"));
    const auto configurationFile = directory.file("xmq_server.conf");
    const auto bundle = createLocalNodeArtefacts(settings);
    ASSERT_FALSE(bundle.empty());

    Buffer("CHANGED-CONFIGURATION").saveToFile(configurationFile);
    Buffer("CHANGED-CERTIFICATE").saveToFile(directory.file("node.crt"));
    Buffer("CHANGED-KEY").saveToFile(directory.file("node.key"));
    Buffer(R"({"extensions":[]})").saveToFile(directory.file("xmq_extensions.conf"));

    restoreLocalNodeArtefacts(settings, bundle);
    EXPECT_TRUE(containsText(readFile(configurationFile), "bridge-secret"));
    EXPECT_TRUE(containsText(readFile(configurationFile), "backup-node"));
    EXPECT_EQ("CERTIFICATE-DATA", readFile(directory.file("node.crt")));
    EXPECT_EQ("PRIVATE-KEY-DATA", readFile(directory.file("node.key")));
    EXPECT_TRUE(containsText(readFile(directory.file("xmq_extensions.conf")), "extension-secret"));
    EXPECT_EQ(asString(settings.nodeIdentity()), readNodeIdentityFile(directory.file("xmq_node.id")));

    // A bundle of another node is refused rather than written over this node.
    BackupTestDirectory otherDirectory("local_artefacts_other");
    prepareSource(otherDirectory, "sqlite3://localhost/" + otherDirectory.file("storage.db").string());
    Settings otherSettings;
    otherSettings.loadConfiguration(otherDirectory.file("xmq_server.conf"));
    Buffer(createLocalNodeArtefacts(otherSettings)).saveToFile(otherDirectory.file("other.zip"));
    EXPECT_THROW(restoreLocalNodeArtefacts(settings, readFile(otherDirectory.file("other.zip"))), Exception);
}

TEST(XMQ_BackupArchiveTests, ClusterBackupCarriesEveryNodeAndPersistentClusterState)
{
    struct RedisReset
    {
        ~RedisReset()
        {
            try
            {
                TestServers::resetStorage();
            }
            catch (...)
            {
            }
        }
    } reset;
    TestServers::resetStorage();

    BackupTestDirectory directory("cluster_backup");
    const auto          redisUri = asString(TestServers::redisUri());
    const auto          cert = directory.file("node.crt");
    const auto          key = directory.file("node.key");
    Buffer("CERTIFICATE-DATA").saveToFile(cert);
    Buffer("PRIVATE-KEY-DATA").saveToFile(key);
    Buffer(configurationText(cert, key, redisUri)).saveToFile(directory.file("xmq_server.conf"));
    Buffer(R"({"extensions":[{"name":"webhook","extension_instance":"","enabled":false}]})")
        .saveToFile(directory.file("xmq_extensions.conf"));
    const ConfigurationScope scope(directory.file("xmq_server.conf"));
    Settings settings;
    settings.loadConfiguration(directory.file("xmq_server.conf"));
    const auto nodeId = asString(settings.nodeIdentity());
    ASSERT_FALSE(nodeId.empty());
    const auto localBundle = createLocalNodeArtefacts(settings);
    ASSERT_FALSE(localBundle.empty());

    auto storage = make_shared<RedisStorage>(URL(TestServers::redisUri()), nullptr, 2, false);
    storage->connect();
    storage->put(storage::key(RecordKind::Session, {"cluster-client"}), Buffer("session-value"));
    storage->put(storage::key(RecordKind::NodeRecord, {"node-a"}), Buffer("{}"));
    vector<RedisStorage::ClusterKeyEntry> seed;
    {
        RedisStorage::ClusterKeyEntry entry;
        entry.key = "cluster:id";
        entry.form = RedisStorage::ClusterKeyEntry::Form::String;
        entry.value = "cluster-id";
        seed.push_back(entry);
    }
    {
        RedisStorage::ClusterKeyEntry entry;
        entry.key = "cluster:retained:3";
        entry.form = RedisStorage::ClusterKeyEntry::Form::Hash;
        entry.fields["sensors/temp"] = "1:0:retained-value";
        seed.push_back(entry);
    }
    {
        RedisStorage::ClusterKeyEntry entry;
        entry.key = "cluster:retained_rev:3";
        entry.form = RedisStorage::ClusterKeyEntry::Form::String;
        entry.value = "1";
        seed.push_back(entry);
    }
    {
        RedisStorage::ClusterKeyEntry entry;
        entry.key = "cluster:members";
        entry.form = RedisStorage::ClusterKeyEntry::Form::SortedSet;
        entry.scored.emplace_back("guid-a", 1.0);
        seed.push_back(entry);
    }
    {
        RedisStorage::ClusterKeyEntry entry;
        entry.key = "cluster:coordinator";
        entry.form = RedisStorage::ClusterKeyEntry::Form::String;
        entry.value = "1 guid-a";
        seed.push_back(entry);
    }
    {
        RedisStorage::ClusterKeyEntry entry;
        entry.key = "cluster:alive:guid-a";
        entry.form = RedisStorage::ClusterKeyEntry::Form::String;
        entry.value = "run-id";
        seed.push_back(entry);
    }
    storage->restoreClusterData(seed);
    const auto seeded = storage->snapshotClusterData();
    ASSERT_GE(seeded.size(), 5U);

    ClusterBackupSnapshot snapshot;
    snapshot.clusterId = "cluster-id";
    snapshot.term = "7";
    snapshot.nodes.push_back({nodeId, "node-a", localBundle});
    snapshot.nodes.push_back({"guid-b", "node-b", localBundle});
    const auto result = createBackupArchive(settings, storage.get(), &snapshot);
    const auto entries = archiveEntries(result.content);

    ASSERT_TRUE(entries.contains("manifest.json"));
    ASSERT_TRUE(entries.contains("cluster-state.jsonl"));
    const auto state = entries.at("cluster-state.jsonl");
    EXPECT_TRUE(containsText(state, "cluster:id")) << state;
    EXPECT_TRUE(containsText(state, "cluster:retained:3")) << state;
    EXPECT_TRUE(containsText(state, "cluster:retained_rev:3")) << state;
    EXPECT_TRUE(containsText(state, "cluster:members")) << state;
    EXPECT_FALSE(containsText(state, "cluster:coordinator"));
    EXPECT_FALSE(containsText(state, "cluster:alive:"));
    EXPECT_TRUE(entries.contains("cluster/nodes/" + nodeId + ".zip"));
    EXPECT_TRUE(entries.contains("cluster/nodes/guid-b.zip"));
    EXPECT_FALSE(containsText(entries.at("storage-records.jsonl"), "NodeRecord"));
    EXPECT_TRUE(containsText(entries.at("storage-records.jsonl"), "Session"));

    const auto info = inspectBackupArchive(result.content);
    EXPECT_TRUE(info.isCluster);
    EXPECT_EQ("cluster-id", info.clusterId);
    EXPECT_EQ("7", info.term);
    EXPECT_EQ(nodeId, info.initiatorNodeId);
    ASSERT_EQ(2U, info.nodes.size());
    EXPECT_EQ(localBundle, clusterNodeBundle(result.content, nodeId));
    EXPECT_EQ(localBundle, clusterNodeBundle(result.content, "guid-b"));

    storage->disconnect();
}
} // namespace
