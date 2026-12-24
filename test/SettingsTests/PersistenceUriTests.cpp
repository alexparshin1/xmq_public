/*
 * SPDX-License-Identifier: MPL-2.0
 */
#include "server/Settings/Settings.h"
#include "test/TestTimeout.h"

#include <gtest/gtest.h>

#include <filesystem>

using namespace std;
using namespace sptk;
using namespace xmq;

namespace {

String configurationText(const String& persistence)
{
    String text = R"({
        "connections": {
            "listener": [{"id": 1, "name": "Default", "protocol": "MQTT", "bind_ip": "127.0.0.1",
                          "port": 18889, "threads": 1, "enable": true}],
            "ssl_keys": {"cafile": "", "keyfile": "${ProgramCerts}/node.key",
                         "certfile": "${ProgramCerts}/node.crt", "verify_depth": 0}
        },
        "server_limits": {"send_threads": 1, "receive_threads": 1, "max_topic_alias": 8},
        "queue_limits": {"max_size": 128, "max_inflight_messages": 16},
        "authentication": {"allow_anonymous": false},
        "persistence": __PERSISTENCE__,
        "logging": {"log_to": "xmq_server.log", "min_log_level": "INFO", "log_level": {
            "ack": "INFO", "connect": "INFO", "disconnect": "INFO", "publish": "INFO",
            "subscribe": "INFO", "unsubscribe": "INFO", "server_connections": "INFO",
            "server_events": "INFO", "cluster_connections": "INFO", "cluster_events": "INFO"}},
        "web_service": {"listener_port": 0},
        "bridges": [],
        "cluster": {"this_node": {"node_name": "uri-node", "host_port": "localhost:8883"}}
    })";
    return text.replace("__PERSISTENCE__", persistence);
}

class PersistentConfigFile
{
public:
    PersistentConfigFile()
        : directory(test::uniqueTestPath("xmq_persistence_uri"))
        , path(directory / "xmq_server.conf")
    {
        filesystem::create_directories(directory);
    }
    ~PersistentConfigFile()
    {
        error_code ec;
        filesystem::remove_all(directory, ec);
    }
    filesystem::path directory;
    filesystem::path path;
};

} // namespace

TEST(XMQ_PersistenceUri, NewKeysLoadAndPopulateLegacyAliases)
{
    PersistentConfigFile file;
    Buffer(configurationText(R"({"uri": "sqlite3://localhost//tmp/example.db", "enabled": false, "max_storage_connections": 5})"))
        .saveToFile(file.path);

    Strings warnings;
    EXPECT_TRUE(Settings::checkConfiguration(file.path, warnings).empty());
    EXPECT_TRUE(warnings.empty());

    Settings settings;
    settings.loadConfiguration(file.path);
    EXPECT_EQ("sqlite3://localhost//tmp/example.db", settings.m_persistence.m_uri.asString());
    EXPECT_EQ("sqlite3://localhost//tmp/example.db", settings.m_persistence.m_redis_uri.asString());
    EXPECT_EQ(5, settings.m_persistence.m_max_storage_connections.asInteger());
    EXPECT_EQ(5, settings.m_persistence.m_max_redis_connections.asInteger());
}

TEST(XMQ_PersistenceUri, LegacyKeysLoadAndPopulateNewAliases)
{
    PersistentConfigFile file;
    Buffer(configurationText(R"({"redis_uri": "redis://cache:6379/1", "enabled": false, "max_redis_connections": 3})"))
        .saveToFile(file.path);

    Strings warnings;
    EXPECT_TRUE(Settings::checkConfiguration(file.path, warnings).empty());

    Settings settings;
    settings.loadConfiguration(file.path);
    EXPECT_EQ("redis://cache:6379/1", settings.m_persistence.m_uri.asString());
    EXPECT_EQ("redis://cache:6379/1", settings.m_persistence.m_redis_uri.asString());
    EXPECT_EQ(3, settings.m_persistence.m_max_storage_connections.asInteger());
    EXPECT_EQ(3, settings.m_persistence.m_max_redis_connections.asInteger());
}

TEST(XMQ_PersistenceUri, BothUriKeysAreRefusedNamingBoth)
{
    PersistentConfigFile file;
    Buffer(configurationText(R"({"uri": "sqlite3://localhost//tmp/a.db", "redis_uri": "redis://localhost:6379", "enabled": false})"))
        .saveToFile(file.path);

    Strings warnings;
    const auto error = Settings::checkConfiguration(file.path, warnings);
    EXPECT_NE(String::npos, error.find("persistence.uri")) << error.c_str();
    EXPECT_NE(String::npos, error.find("persistence.redis_uri")) << error.c_str();

    Settings settings;
    EXPECT_THROW(settings.loadConfiguration(file.path), invalid_argument);
}

TEST(XMQ_PersistenceUri, UnsupportedSchemeIsRefusedByTheKeyName)
{
    PersistentConfigFile file;
    Buffer(configurationText(R"({"uri": "ftp://localhost/file", "enabled": false})")).saveToFile(file.path);
    Strings warnings;
    const auto error = Settings::checkConfiguration(file.path, warnings);
    EXPECT_NE(String::npos, error.find("persistence.uri")) << error.c_str();
    EXPECT_NE(String::npos, error.find("ftp")) << error.c_str();
}

TEST(XMQ_PersistenceUri, ControlSetAcceptsNewSpellingAndSavesCanonicalKeysOnly)
{
    PersistentConfigFile file;
    Buffer(configurationText(R"({"uri": "redis://localhost:6379", "enabled": false})")).saveToFile(file.path);

    Settings settings;
    settings.loadConfiguration(file.path);
    CPersistence request;
    request.m_uri = "sqlite3://localhost//tmp/controlled.db";
    request.m_enabled = true;
    request.m_max_storage_connections = 6;
    request.m_clean_start = false;

    const auto answer = settings.persistenceControl("set", request);
    EXPECT_EQ("sqlite3://localhost//tmp/controlled.db", answer.m_uri.asString());
    EXPECT_EQ("sqlite3://localhost//tmp/controlled.db", answer.m_redis_uri.asString());
    EXPECT_EQ(6, answer.m_max_storage_connections.asInteger());
    EXPECT_EQ(6, answer.m_max_redis_connections.asInteger());

    Strings warnings;
    EXPECT_TRUE(Settings::checkConfiguration(file.path, warnings).empty());

    Settings reloaded;
    reloaded.loadConfiguration(file.path);
    EXPECT_EQ("sqlite3://localhost//tmp/controlled.db", reloaded.m_persistence.m_redis_uri.asString());
    EXPECT_EQ(6, reloaded.m_persistence.m_max_redis_connections.asInteger());
}

TEST(XMQ_PersistenceUri, DurableModeRequiresRedis)
{
    PersistentConfigFile file;
    Buffer(configurationText(R"({
        "uri": "postgresql://user:secret@localhost/xmq",
        "enabled": true,
        "clean_start": false,
        "ack_after_store": true,
        "max_queued_writes": 0
    })")).saveToFile(file.path);

    Strings warnings;
    const auto error = Settings::checkConfiguration(file.path, warnings);
    EXPECT_NE(String::npos, error.find("persistence.ack_after_store")) << error.c_str();
    EXPECT_NE(String::npos, error.find("Redis")) << error.c_str();
    EXPECT_NE(String::npos, error.find("postgresql")) << error.c_str();

    Settings settings;
    EXPECT_THROW(settings.loadConfiguration(file.path), invalid_argument);
}

TEST(XMQ_PersistenceUri, DurableModeIsRefusedByControlSetOnSql)
{
    PersistentConfigFile file;
    Buffer(configurationText(R"({"uri": "redis://localhost:6379", "enabled": false})")).saveToFile(file.path);

    Settings settings;
    settings.loadConfiguration(file.path);

    CPersistence request;
    request.m_uri = "sqlite3://localhost//tmp/controlled.db";
    request.m_enabled = true;
    request.m_clean_start = false;
    request.m_ack_after_store = true;
    request.m_max_queued_writes = 0;

    try
    {
        settings.persistenceControl("set", request);
        FAIL() << "durable persistence was accepted on SQL storage";
    }
    catch (const invalid_argument& error)
    {
        const string message = error.what();
        EXPECT_NE(string::npos, message.find("persistence.ack_after_store")) << message;
        EXPECT_NE(string::npos, message.find("Redis")) << message;
        EXPECT_NE(string::npos, message.find("sqlite3")) << message;
    }

    const auto unchanged = settings.persistenceControl("get", CPersistence{});
    EXPECT_EQ("redis://localhost:6379", unchanged.m_redis_uri.asString());
    EXPECT_FALSE(unchanged.m_ack_after_store.asBool());
}
