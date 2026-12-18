/*
 * Per-listener options: schema round-trip, listeners_json, and validation.
 */

#include "server/Settings/Settings.h"

#include <gtest/gtest.h>
#include <sptk5/xdoc/Document.h>

#include <filesystem>

using namespace std;
using namespace sptk;
using namespace xmq;

namespace {

String listenerOptionsConfig(const String& listenerJson)
{
    return String(R"({
        "connections": {
            "listener": [)") + listenerJson + R"(],
            "ssl_keys": {"cafile": "", "keyfile": "", "certfile": "", "verify_depth": 0}
        },
        "server_limits": {"send_threads": 1, "receive_threads": 1, "max_topic_alias": 8},
        "queue_limits": {"max_size": 128, "max_inflight_messages": 16},
        "authentication": {"allow_anonymous": false},
        "persistence": {"redis_uri": "redis://localhost:6379", "enabled": false},
        "logging": {"log_to": "xmq_server.log", "min_log_level": "INFO", "log_level": {
            "ack": "INFO", "connect": "INFO", "disconnect": "INFO", "publish": "INFO",
            "subscribe": "INFO", "unsubscribe": "INFO", "server_connections": "INFO",
            "server_events": "INFO", "cluster_connections": "INFO", "cluster_events": "INFO"}},
        "web_service": {"listener_port": 0},
        "bridges": [],
        "cluster": {"this_node": {"node_name": "listener-options", "host_port": "localhost:8883"}}
    })";
}

filesystem::path temporaryDirectory(const char* testName)
{
    const auto directory = filesystem::temp_directory_path() /
                           (string("xmq_listener_options_") + testName + "_" + to_string(::getpid()));
    error_code ignored;
    filesystem::remove_all(directory, ignored);
    filesystem::create_directories(directory);
    return directory;
}

CListener listenerA()
{
    CListener listener;
    listener.m_id = 1;
    listener.m_name = "Alpha";
    listener.m_protocol = "MQTT";
    listener.m_bind_ip = "0.0.0.0";
    listener.m_port = 19001;
    listener.m_threads = 1;
    listener.m_enable = true;
    return listener;
}

CListener listenerB()
{
    CListener listener;
    listener.m_id = 2;
    listener.m_name = "Beta";
    listener.m_protocol = "MQTT";
    listener.m_bind_ip = "0.0.0.0";
    listener.m_port = 19002;
    listener.m_threads = 1;
    listener.m_enable = true;
    return listener;
}

} // namespace

TEST(XMQ_ListenerOptionsSettings, ListenerOptionsRoundTripThroughListenersJson)
{
    // All four optional fields survive Settings load/save and the JSON shape stored in the node
    // row, while a listener that omits them keeps every field null (inherit/default).
    auto listener = listenerA();
    listener.m_max_qos = 1;
    listener.m_use_username_as_clientid = true;
    listener.m_max_topic_alias_broker = 7;
    listener.m_socket_domain = "ipv6";

    CConnections connections;
    connections.m_ssl_keys.m_verify_depth = 0;
    connections.m_listener.push_back(listener);
    connections.m_listener.push_back(listenerB());

    xdoc::Document document;
    connections.unload(document.root());
    Buffer serialized;
    document.exportTo(xdoc::DataFormat::JSON, serialized, false);

    CConnections restored;
    xdoc::Document loaded;
    loaded.load(String(serialized.c_str(), serialized.bytes()));
    restored.load(loaded.root());
    ASSERT_EQ(2U, restored.m_listener.size());
    const auto& restoredA = restored.m_listener[0];
    EXPECT_EQ(1, restoredA.m_max_qos.asInteger());
    EXPECT_TRUE(restoredA.m_use_username_as_clientid.asBool());
    EXPECT_EQ(7, restoredA.m_max_topic_alias_broker.asInteger());
    EXPECT_EQ("ipv6", restoredA.m_socket_domain.asString());

    const auto& restoredB = restored.m_listener[1];
    EXPECT_TRUE(restoredB.m_max_qos.isNull());
    EXPECT_TRUE(restoredB.m_use_username_as_clientid.isNull());
    EXPECT_TRUE(restoredB.m_max_topic_alias_broker.isNull());
    EXPECT_TRUE(restoredB.m_socket_domain.isNull());
}

TEST(XMQ_ListenerOptionsSettings, ListenerOptionsLoadAndSaveThroughConfigurationFile)
{
    const auto directory = temporaryDirectory("roundtrip");
    const auto path = directory / "xmq_server.conf";
    const auto usersPath = directory / "xmq_users.conf";

    const String a = R"({"id": 1, "name": "Alpha", "protocol": "MQTT", "bind_ip": "0.0.0.0",
        "port": 19001, "threads": 1, "enable": true, "max_qos": 0,
        "use_username_as_clientid": false, "max_topic_alias_broker": 0,
        "socket_domain": "ipv4"})";
    const String b = R"({"id": 2, "name": "Beta", "protocol": "MQTT", "bind_ip": "0.0.0.0",
        "port": 19002, "threads": 1, "enable": true})";
    Buffer(listenerOptionsConfig(a + "," + b)).saveToFile(path);
    Buffer(R"({"users": []})").saveToFile(usersPath);

    Strings warnings;
    EXPECT_TRUE(Settings::checkConfiguration(path, warnings).empty());

    Settings settings;
    settings.loadConfiguration(path, usersPath);
    ASSERT_EQ(2U, settings.m_connections.m_listener.size());
    const auto& loadedA = settings.m_connections.m_listener[0];
    EXPECT_EQ(0, loadedA.m_max_qos.asInteger());
    EXPECT_FALSE(loadedA.m_use_username_as_clientid.asBool());
    EXPECT_EQ(0, loadedA.m_max_topic_alias_broker.asInteger());
    EXPECT_EQ("ipv4", loadedA.m_socket_domain.asString());
    const auto& loadedB = settings.m_connections.m_listener[1];
    EXPECT_TRUE(loadedB.m_max_qos.isNull());
    EXPECT_TRUE(loadedB.m_use_username_as_clientid.isNull());
    EXPECT_TRUE(loadedB.m_max_topic_alias_broker.isNull());
    EXPECT_TRUE(loadedB.m_socket_domain.isNull());

    // Modify listener B through the Settings listener control and read the file back.
    auto modifiedB = loadedB;
    modifiedB.m_max_qos = 2;
    modifiedB.m_use_username_as_clientid = true;
    modifiedB.m_max_topic_alias_broker = 65535;
    modifiedB.m_socket_domain = "ipv6";
    settings.listenerControl("modify", modifiedB);

    Settings reloaded;
    reloaded.loadConfiguration(path, usersPath);
    ASSERT_EQ(2U, reloaded.m_connections.m_listener.size());
    const auto& reloadedB = reloaded.m_connections.m_listener[1];
    EXPECT_EQ(2, reloadedB.m_max_qos.asInteger());
    EXPECT_TRUE(reloadedB.m_use_username_as_clientid.asBool());
    EXPECT_EQ(65535, reloadedB.m_max_topic_alias_broker.asInteger());
    EXPECT_EQ("ipv6", reloadedB.m_socket_domain.asString());

    error_code ignored;
    filesystem::remove_all(directory, ignored);
}

TEST(XMQ_ListenerOptionsSettings, Ipv6BindAddressAcceptedBySchemaAndRoundTrips)
{
    const auto directory = temporaryDirectory("ipv6_bind_address");
    const auto path = directory / "xmq_server.conf";
    const auto usersPath = directory / "xmq_users.conf";

    const String listener = R"({"id": 1, "name": "Alpha", "protocol": "MQTT",
        "bind_ip": "::1", "port": 19001, "threads": 1, "enable": true,
        "socket_domain": "ipv6"})";
    Buffer(listenerOptionsConfig(listener)).saveToFile(path);
    Buffer(R"({"users": []})").saveToFile(usersPath);

    Strings warnings;
    EXPECT_TRUE(Settings::checkConfiguration(path, warnings).empty());

    Settings settings;
    ASSERT_NO_THROW(settings.loadConfiguration(path, usersPath));
    ASSERT_EQ(1U, settings.m_connections.m_listener.size());
    EXPECT_EQ("::1", settings.m_connections.m_listener[0].m_bind_ip.asString());
    EXPECT_EQ("ipv6", settings.m_connections.m_listener[0].m_socket_domain.asString());

    // Saving through the listener control runs the generated WSDL restriction again and writes
    // the IPv6 literal back unchanged.
    auto modified = settings.m_connections.m_listener[0];
    modified.m_bind_ip = "2001:db8::1";
    settings.listenerControl("modify", modified);
    Settings reloaded;
    reloaded.loadConfiguration(path, usersPath);
    ASSERT_EQ(1U, reloaded.m_connections.m_listener.size());
    EXPECT_EQ("2001:db8::1", reloaded.m_connections.m_listener[0].m_bind_ip.asString());

    error_code ignored;
    filesystem::remove_all(directory, ignored);
}

TEST(XMQ_ListenerOptionsSettings, SocketDomainValidationRefusesFamilyMismatchAndUnixListeners)
{
    const auto directory = temporaryDirectory("socket_domain_validation");
    const auto path = directory / "xmq_server.conf";
    const auto usersPath = directory / "xmq_users.conf";

    const auto expectRefused = [&](const String& listenerJson, const char* expectedField)
    {
        const auto text = listenerOptionsConfig(listenerJson);
        Buffer(text).saveToFile(path);
        Strings warnings;
        const auto error = Settings::checkConfiguration(path, warnings);
        EXPECT_NE(error.find("Alpha"), String::npos) << error.c_str();
        EXPECT_NE(error.find(expectedField), String::npos) << error.c_str();
        Settings settings;
        EXPECT_THROW(settings.loadConfiguration(Buffer(text)), invalid_argument) << expectedField;
    };

    // An IPv4 bind address cannot be honoured by an IPv6-only listener.
    expectRefused(R"({"id": 1, "name": "Alpha", "protocol": "MQTT", "bind_ip": "127.0.0.1",
        "port": 19001, "threads": 1, "enable": true, "socket_domain": "ipv6"})", "bind_ip");

    // A Unix-domain socket has no IP address family.
    const String unixListener = R"({"id": 1, "name": "Alpha", "protocol": "MQTT",
        "path": "/tmp/xmq-listener-options-invalid.sock", "threads": 1, "enable": true,
        "socket_domain": "ipv4"})";
    const auto unixError = [&]
    {
        const auto text = listenerOptionsConfig(unixListener);
        Buffer(text).saveToFile(path);
        Strings warnings;
        const auto error = Settings::checkConfiguration(path, warnings);
        EXPECT_NE(error.find("Alpha"), String::npos) << error.c_str();
        EXPECT_NE(error.find("socket_domain"), String::npos) << error.c_str();
        Settings settings;
        EXPECT_THROW(settings.loadConfiguration(Buffer(text)), invalid_argument);
    };
    unixError();

    error_code ignored;
    filesystem::remove_all(directory, ignored);
}

TEST(XMQ_ListenerOptionsSettings, InvalidListenerOptionsAreRefusedWithListenerContext)
{
    const auto directory = temporaryDirectory("validation");
    const auto path = directory / "xmq_server.conf";
    const auto usersPath = directory / "xmq_users.conf";

    const auto refused = [&](const String& extra, const char* field)
    {
        const String a = String(R"({"id": 1, "name": "Alpha", "protocol": "MQTT",
            "bind_ip": "0.0.0.0", "port": 19001, "threads": 1, "enable": true,)") + extra + "}";
        const auto text = listenerOptionsConfig(a);
        Buffer(text).saveToFile(path);

        Strings warnings;
        const auto error = Settings::checkConfiguration(path, warnings);
        EXPECT_NE(error.find("Alpha"), String::npos) << error.c_str();
        EXPECT_NE(error.find("port 19001"), String::npos) << error.c_str();
        EXPECT_NE(error.find(field), String::npos) << error.c_str();

        Settings settings;
        EXPECT_THROW(settings.loadConfiguration(Buffer(text)), invalid_argument) << field;
    };

    refused(R"("max_qos": 3)", "max_qos");
    refused(R"("max_qos": -1)", "max_qos");
    refused(R"("max_topic_alias_broker": -1)", "max_topic_alias_broker");
    refused(R"("max_topic_alias_broker": 65536)", "max_topic_alias_broker");
    refused(R"("socket_domain": "ipv5")", "socket_domain");
    refused(R"("socket_domain": "ipv6", "whitelist": "127.0.0.1/32")", "whitelist");

    // Defaults stay absent when not configured.
    const String plain = R"({"id": 1, "name": "Alpha", "protocol": "MQTT",
        "bind_ip": "0.0.0.0", "port": 19001, "threads": 1, "enable": true})";
    Buffer(listenerOptionsConfig(plain)).saveToFile(path);
    Strings warnings;
    EXPECT_TRUE(Settings::checkConfiguration(path, warnings).empty());
    Settings settings;
    settings.loadConfiguration(path, usersPath);
    const auto& listener = settings.m_connections.m_listener[0];
    EXPECT_TRUE(listener.m_max_qos.isNull());
    EXPECT_TRUE(listener.m_use_username_as_clientid.isNull());
    EXPECT_TRUE(listener.m_max_topic_alias_broker.isNull());
    EXPECT_TRUE(listener.m_socket_domain.isNull());

    error_code ignored;
    filesystem::remove_all(directory, ignored);
}
