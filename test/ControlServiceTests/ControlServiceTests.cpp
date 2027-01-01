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

#include "ControlServiceTests.h"

#include "server/ServerController.h"
#include "server/Settings/UserStore.h"
#include "server/Settings/AdminPermissions.h"
#include "server/Settings/BehaviourPolicyStore.h"
#include "server/Settings/PasswordHash.h"
#include "test/TestServers.h"
#include "test/TestMqttClient.h"
#include "test/SubscribeAndWait.h"
#include "server/OSService.h"
#include <sptk5/net/TCPSocket.h>
#include "test/ClusterTests/TestCluster.h"
#include "common/RedisCredentials.h"
#include <sptk5/xdoc/Document.h>
#ifdef XMQ_SPTK_JSON_SCHEMA
#include <sptk5/xdoc/JsonSchema.h>
#endif
#include <set>

#include <cstdlib>
#include <filesystem>
#include "common/DirectoryNames.h"

#ifndef _WIN32
#include <arpa/inet.h>
#include <cerrno>
#include <fcntl.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>
#endif

using namespace std;
using namespace sptk;

namespace xmq {

void XMQ_ControlServiceTests::SetUp()
{
    XMQ_ServerTests::SetUp();
    m_controller = make_shared<TestServerController>(server().get(), server()->getSettings());
    m_controlService = make_shared<ControlService>(m_controller.get());
}

void XMQ_ControlServiceTests::TearDown()
{
    // One accounts database serves the whole suite, and importing ACL rules puts the broker under
    // ACL control - default deny - until something turns it back. Each test that imports restores
    // the policy itself, but a failed assertion skips the rest of that test, cleanup included, and
    // then every later test in the suite has its subscriptions refused for a rule set it never
    // made: the 2026-12-13 farm run failed countStateCountsSubscriptionRecordsPerClientAndFilter
    // exactly that way, because permissionsImportPlansAppliesAndRefusesConflicts ran an import
    // and left default deny on. Restoring here covers the failed-cleanup case as well.
    try
    {
        if (const auto running = server())
        {
            const auto store = running->getSettings()->userManager().store();
            if (store)
            {
                store->setDefaultDeny(false);
                // Unconditionally: the rule set is also held in the server's memory, and only a
                // reload takes the change below into it.
                running->accountsChanged();
            }
        }
    }
    catch (const Exception&)
    {
        // A stopped server or a database that is already gone: there is nothing left to restore.
    }
    XMQ_ServerTests::TearDown();
}

namespace {
#ifndef _WIN32
bool ipv6LoopbackAvailable()
{
    const auto fd = ::socket(AF_INET6, SOCK_STREAM, 0);
    if (fd < 0)
    {
        return false;
    }
    sockaddr_in6 address {};
    address.sin6_family = AF_INET6;
    address.sin6_addr = in6addr_loopback;
    const auto bound = ::bind(fd, reinterpret_cast<const sockaddr*>(&address), sizeof(address)) == 0;
    ::close(fd);
    return bound;
}

bool canConnectIPv6Loopback(const uint16_t port)
{
    const auto fd = ::socket(AF_INET6, SOCK_STREAM, 0);
    if (fd < 0)
    {
        return false;
    }
    sockaddr_in6 address {};
    address.sin6_family = AF_INET6;
    address.sin6_port = htons(port);
    address.sin6_addr = in6addr_loopback;

    const auto flags = ::fcntl(fd, F_GETFL, 0);
    ::fcntl(fd, F_SETFL, flags | O_NONBLOCK);
    const auto result = ::connect(fd, reinterpret_cast<const sockaddr*>(&address), sizeof(address));
    if (result != 0 && errno != EINPROGRESS)
    {
        ::close(fd);
        return false;
    }
    if (result != 0)
    {
        pollfd descriptor {fd, POLLOUT, 0};
        if (::poll(&descriptor, 1, 1000) <= 0)
        {
            ::close(fd);
            return false;
        }
        int error = 0;
        socklen_t errorLength = sizeof(error);
        if (::getsockopt(fd, SOL_SOCKET, SO_ERROR, &error, &errorLength) != 0 || error != 0)
        {
            ::close(fd);
            return false;
        }
    }
    ::fcntl(fd, F_SETFL, flags);
    ::close(fd);
    return true;
}
#endif

uint16_t freePrometheusPort()
{
    TCPSocket probe;
    probe.host(Host("127.0.0.1", 0));
    probe.listen(0, false);

    sockaddr_in address {};
    socklen_t   length = sizeof(address);
    if (::getsockname(probe.fd(), reinterpret_cast<sockaddr*>(&address), &length) != 0)
    {
        probe.close();
        throw runtime_error("getsockname failed");
    }
    const auto port = ntohs(address.sin_port);
    probe.close();
    return port;
}

void verifyResult(const CResult& result)
{
    if (result.m_success != true)
    {
        FAIL() << result.m_description.asString().c_str();
    }
}
} // namespace

std::string XMQ_ControlServiceTests::Login(const string& username, const string& password) const
{
    CLogin login;
    login.m_username = username;
    login.m_password = password;

    CLoginResponse output;
    m_controlService->Login(login, output, nullptr);

    if (output.m_result.m_success != true)
    {
        throw Exception(format("Login failed: {}", output.m_result.m_description.asString().c_str()));
    }
    return output.m_token.asString().c_str();
}

TEST_F(XMQ_ControlServiceTests, testsWebhookSqlWithoutAnExtensionDestination)
{
    HttpAuthentication authentication("bearer " + Login("admin", "admin"));
    CExtensionControl input;
    input.m_action = "test_sql";
    for (const auto& [name, value]: {
             std::pair{"source", "mqtt"}, {"topic", "sensors/1"}, {"payload", R"({"temp":95})"},
             {"client_id", "sensor1"}, {"username", "user"}, {"qos", "1"}, {"retain", "false"},
             {"timestamp", "2026-11-21T00:00:00Z"},
             {"sql", R"(SELECT payload.temp FROM "other/#"; SELECT payload.temp, client_id FROM "sensors/#" WHERE qos = 1)"}})
    {
        CExtensionSettingValue field;
        field.m_name = name;
        field.m_value = value;
        input.m_settings.push_back(field);
    }
    CExtensionControlResponse output;
    m_controlService->ExtensionControl(input, output, &authentication);
    EXPECT_TRUE(output.m_result.m_success.asBool()) << output.m_result.m_description.asString();
    EXPECT_EQ(output.m_message.asString(),
              R"({"matched":true,"rule":2,"invalid_json":false,"fields":{"temp":95,"client_id":"sensor1"}})");
}

TEST_F(XMQ_ControlServiceTests, rejectsInvalidSqlFieldAndTopic)
{
    HttpAuthentication authentication("bearer " + Login("admin", "admin"));
    for (const auto* sql: {R"(SELECT x FROM "test/topic")", R"(SELECT topic FROM "/topic/1")",
                           R"(FROM "test/topic")", R"(SELECT topic)",
                           R"(SELECT topic FROM "test//topic")"})
    {
        CExtensionControl input;
        input.m_action = "test_sql";
        for (const auto& [name, value]: {
                 std::pair{"source", "mqtt"}, {"topic", "test/topic"}, {"payload", ""},
                 {"client_id", ""}, {"username", ""}, {"qos", "1"}, {"retain", "false"},
                 {"timestamp", "2026-11-21T00:00:00Z"}, {"sql", sql}})
        {
            CExtensionSettingValue field;
            field.m_name = name;
            field.m_value = value;
            input.m_settings.push_back(field);
        }
        CExtensionControlResponse output;
        m_controlService->ExtensionControl(input, output, &authentication);
        EXPECT_FALSE(output.m_result.m_success.asBool()) << sql;
        EXPECT_FALSE(output.m_result.m_description.asString().empty()) << sql;
    }
}

TEST_F(XMQ_ControlServiceTests, refusesToSaveAnInvalidSqlRule)
{
    HttpAuthentication authentication("bearer " + Login("admin", "admin"));
    CExtensionControl input;
    input.m_action = "set";
    input.m_name = "webhook";
    CExtensionSettingValue setting;
    setting.m_name = "sql_rule";
    setting.m_value = R"(SELECT unknown_field FROM "/topic/1")";
    input.m_settings.push_back(setting);
    CExtensionControlResponse output;
    m_controlService->ExtensionControl(input, output, &authentication);
    EXPECT_FALSE(output.m_result.m_success.asBool());
    EXPECT_NE(string::npos, output.m_result.m_description.asString().find("sql_rule:"));
}

TEST_F(XMQ_ControlServiceTests, login)
{
    const auto login = [this](const string& username, const string& password)
    {
        CLogin request;
        request.m_username = username;
        request.m_password = password;
        CLoginResponse response;
        m_controlService->Login(request, response, nullptr);
        return response;
    };

    // As admin: sign-in carries every permission.
    const auto admin = login("admin", "admin");
    ASSERT_TRUE(admin.m_result.m_success.asBool()) << admin.m_result.m_description.asString();
    EXPECT_FALSE(admin.m_token.asString().empty());
    EXPECT_EQ(admin_permissions::all().size(), admin.m_permissions.size());

    // A regular account signs in too; what it may do is decided by its groups, not by sign-in.
    // This one is only in Default, which grants no administrative permission.
    const auto user = login("user", "secret");
    ASSERT_TRUE(user.m_result.m_success.asBool()) << user.m_result.m_description.asString();
    EXPECT_FALSE(user.m_token.asString().empty());
    EXPECT_TRUE(user.m_permissions.empty());
}

TEST_F(XMQ_ControlServiceTests, startServiceRefusesListenerHeldByAnotherBroker)
{
    const auto running = server();
    ASSERT_NE(nullptr, running);

    // Another broker, differing only in its node name, and pointing at the listeners the running
    // one already holds. It used to bind them too: the listener sockets are SO_REUSEPORT, so the
    // kernel accepted the second bind and split the clients between the two processes.
    auto settings = make_shared<Settings>();
    settings->loadConfiguration(running->getSettings()->configurationPath());
    settings->m_cluster.m_this_node.m_node_name = "second";
    settings->m_connections = running->getSettings()->m_connections;
    settings->m_web_service = running->getSettings()->m_web_service;
    // The controller builds a log engine before it tries to bind, and the loaded configuration
    // names the installed log path - which a test has no business writing to, and on a machine
    // where the broker is installed is a file owned by its service account. What this test is
    // about is the listener.
    settings->m_logging.m_log_to = (DirectoryNames::tempDirectory() / "xmq_second_broker.log").string();

    ServerController second(settings);
    try
    {
        second.startService();
        FAIL() << "A second broker started on the first broker's listener ports.";
    }
    catch (const Exception& exception)
    {
        const string message = exception.message().c_str();
        EXPECT_NE(string::npos, message.find("already in use")) << message;
        EXPECT_NE(string::npos, message.find(to_string(TestTcpPortNumber))) << message;
    }
}

TEST_F(XMQ_ControlServiceTests, prometheusSettingsAreReadAndAppliedThroughTheInterface)
{
    HttpAuthentication authentication("bearer " + Login("admin", "admin"));
    const auto settings = server()->getSettings();
    const auto saved = settings->m_prometheus;

    CPrometheusControl get;
    get.m_action = "get";
    CPrometheusControlResponse current;
    m_controlService->PrometheusControl(get, current, &authentication);
    ASSERT_TRUE(current.m_result.m_success.asBool()) << current.m_result.m_description.asString();
    ASSERT_FALSE(current.m_settings.m_enabled.asBool());
    EXPECT_EQ(9184, current.m_settings.m_port.asInteger());
    EXPECT_FALSE(current.m_listening.asBool());

    CPrometheusControl set;
    set.m_action = "set";
    set.m_settings.m_enabled = true;
    set.m_settings.m_bind_ip = "127.0.0.1";
    set.m_settings.m_port = 29185;
    set.m_settings.m_username = "metrics";
    set.m_settings.m_password = "Secret1!";
    CPrometheusControlResponse applied;
    m_controlService->PrometheusControl(set, applied, &authentication);
    ASSERT_TRUE(applied.m_result.m_success.asBool()) << applied.m_result.m_description.asString();
    EXPECT_TRUE(applied.m_settings.m_enabled.asBool());
    EXPECT_EQ(29185, applied.m_settings.m_port.asInteger());
    EXPECT_TRUE(applied.m_listening.asBool());
    EXPECT_STREQ("metrics", applied.m_settings.m_username.asString().c_str());
    // The verifier is never sent back; a set password reads as a mask.
    EXPECT_STREQ("*****", applied.m_settings.m_password.asString().c_str());
    // Written, not only held: the next start has to come up with the same endpoint.
    EXPECT_TRUE(settings->prometheusSettings().m_enabled.asBool());
    EXPECT_EQ(29185, settings->prometheusSettings().m_port.asInteger());
    EXPECT_STREQ("metrics", settings->prometheusSettings().m_username.asString().c_str());
    EXPECT_TRUE(PasswordHash::isHashed(settings->m_prometheus.m_password.asString().c_str()));

    // Back to what this fixture started with; the server is shared by the tests that follow.
    settings->m_prometheus = saved;
}

TEST_F(XMQ_ControlServiceTests, otlpSettingsAreReadAndAppliedThroughTheInterface)
{
    HttpAuthentication authentication("bearer " + Login("admin", "admin"));
    const auto settings = server()->getSettings();
    const auto saved = settings->m_otlp;

    COtlpControl otlpGet;
    otlpGet.m_action = "get";
    COtlpControlResponse otlpCurrent;
    m_controlService->OtlpControl(otlpGet, otlpCurrent, &authentication);
    ASSERT_TRUE(otlpCurrent.m_result.m_success.asBool()) << otlpCurrent.m_result.m_description.asString();
    EXPECT_FALSE(otlpCurrent.m_settings.m_enabled.asBool());
    EXPECT_EQ(60, otlpCurrent.m_settings.m_interval_seconds.asInteger());
    EXPECT_FALSE(otlpCurrent.m_settings.m_logs_enabled.asBool());
    EXPECT_FALSE(otlpCurrent.m_active.asBool());

    COtlpControl otlpSet;
    otlpSet.m_action = "set";
    otlpSet.m_settings.m_enabled = true;
    otlpSet.m_settings.m_endpoint = "http://127.0.0.1:4318";
    otlpSet.m_settings.m_interval_seconds = 15;
    otlpSet.m_settings.m_username = "collector";
    otlpSet.m_settings.m_password = "secret";
    otlpSet.m_settings.m_logs_enabled = true;
    otlpSet.m_settings.m_log_min_priority = "notice";
    otlpSet.m_settings.m_ca_file = "/etc/xmq/collector.pem";
    COtlpControlResponse applied;
    m_controlService->OtlpControl(otlpSet, applied, &authentication);
    ASSERT_TRUE(applied.m_result.m_success.asBool()) << applied.m_result.m_description.asString();
    EXPECT_TRUE(applied.m_settings.m_enabled.asBool());
    EXPECT_EQ(15, applied.m_settings.m_interval_seconds.asInteger());
    EXPECT_TRUE(applied.m_settings.m_logs_enabled.asBool());
    EXPECT_STREQ("notice", applied.m_settings.m_log_min_priority.asString().c_str());
    EXPECT_TRUE(applied.m_active.asBool());
    EXPECT_STREQ("*****", applied.m_settings.m_password.asString().c_str());
    EXPECT_STREQ("secret", settings->otlpSettings(false).m_password.asString().c_str());

    // A username without a password authenticates nobody; a password alone has nobody to be for.
    otlpSet.m_settings.m_username = "";
    otlpSet.m_settings.m_password = "secret";
    COtlpControlResponse noUsername;
    m_controlService->OtlpControl(otlpSet, noUsername, &authentication);
    EXPECT_FALSE(noUsername.m_result.m_success.asBool());
    EXPECT_NE(string::npos, string(noUsername.m_result.m_description.asString().c_str()).find("requires a username"))
        << noUsername.m_result.m_description.asString().c_str();

    otlpSet.m_settings.m_username = "collector";
    otlpSet.m_settings.m_password = "";
    COtlpControlResponse noPassword;
    m_controlService->OtlpControl(otlpSet, noPassword, &authentication);
    EXPECT_FALSE(noPassword.m_result.m_success.asBool());
    EXPECT_NE(string::npos, string(noPassword.m_result.m_description.asString().c_str()).find("requires a password"))
        << noPassword.m_result.m_description.asString().c_str();

    otlpSet.m_settings.m_password = "secret";
    otlpSet.m_settings.m_username = "bad:name";
    COtlpControlResponse badUsername;
    m_controlService->OtlpControl(otlpSet, badUsername, &authentication);
    EXPECT_FALSE(badUsername.m_result.m_success.asBool());
    EXPECT_NE(string::npos, string(badUsername.m_result.m_description.asString().c_str()).find("colon"))
        << badUsername.m_result.m_description.asString().c_str();

    // The interface repeats the checks the configuration file carries, in the sentence the
    // operator needs.
    otlpSet.m_settings.m_username = "";
    otlpSet.m_settings.m_password = "";
    otlpSet.m_settings.m_endpoint = "ftp://collector.example";
    COtlpControlResponse badEndpoint;
    m_controlService->OtlpControl(otlpSet, badEndpoint, &authentication);
    EXPECT_FALSE(badEndpoint.m_result.m_success.asBool());
    EXPECT_NE(string::npos, string(badEndpoint.m_result.m_description.asString().c_str()).find("http:// or https://"))
        << badEndpoint.m_result.m_description.asString().c_str();

    otlpSet.m_settings.m_endpoint = "http://127.0.0.1:4318";
    otlpSet.m_settings.m_interval_seconds = 1;
    COtlpControlResponse badInterval;
    m_controlService->OtlpControl(otlpSet, badInterval, &authentication);
    EXPECT_FALSE(badInterval.m_result.m_success.asBool());
    EXPECT_NE(string::npos, string(badInterval.m_result.m_description.asString().c_str()).find("between 5 and 86400"))
        << badInterval.m_result.m_description.asString().c_str();

    otlpSet.m_settings.m_interval_seconds = 15;
    otlpSet.m_settings.m_log_min_priority = "silly";
    COtlpControlResponse badPriority;
    m_controlService->OtlpControl(otlpSet, badPriority, &authentication);
    EXPECT_FALSE(badPriority.m_result.m_success.asBool());
    EXPECT_NE(string::npos, string(badPriority.m_result.m_description.asString().c_str()).find("log priority"))
        << badPriority.m_result.m_description.asString().c_str();

    // The failure path of a start that does not take: the stored values must come back, the
    // password included - the mask must not leave the new one in place while restoring the rest.
    otlpSet.m_settings.m_log_min_priority = "info";
    otlpSet.m_settings.m_endpoint = "";
    otlpSet.m_settings.m_username = "collector";
    otlpSet.m_settings.m_password = "newsecret";
    COtlpControlResponse failedStart;
    m_controlService->OtlpControl(otlpSet, failedStart, &authentication);
    EXPECT_FALSE(failedStart.m_result.m_success.asBool());
    EXPECT_NE(string::npos, string(failedStart.m_result.m_description.asString().c_str()).find("did not start"))
        << failedStart.m_result.m_description.asString().c_str();
    EXPECT_STREQ("http://127.0.0.1:4318", settings->otlpSettings(false).m_endpoint.asString().c_str());
    EXPECT_STREQ("secret", settings->otlpSettings(false).m_password.asString().c_str());
    EXPECT_TRUE(m_controller->otlpActive());

    // A bracketed IPv6 literal is accepted and stored as sent.
    otlpSet.m_settings.m_endpoint = "http://[::1]:4318";
    COtlpControlResponse ipv6;
    m_controlService->OtlpControl(otlpSet, ipv6, &authentication);
    ASSERT_TRUE(ipv6.m_result.m_success.asBool()) << ipv6.m_result.m_description.asString();
    EXPECT_STREQ("http://[::1]:4318", ipv6.m_settings.m_endpoint.asString().c_str());
    EXPECT_TRUE(ipv6.m_active.asBool());

    settings->m_otlp = saved;
    string ignored;
    m_controller->applyOtlpSettings(ignored);
    EXPECT_FALSE(server()->getSettings()->otlpSettings().m_enabled.asBool());
}

TEST_F(XMQ_ControlServiceTests, otlpEnabledWithoutEndpointIsReportedInTheLog)
{
    const auto settings = server()->getSettings();
    const auto saved = settings->m_otlp;
    const auto savedLogTo = settings->m_logging.m_log_to;
    const auto logPath = DirectoryNames::tempDirectory() / "xmq_otlp_empty_endpoint.log";
    error_code ignoredError;
    filesystem::remove(logPath, ignoredError);

    COtlp values;
    values.m_enabled = true;
    values.m_endpoint = "";
    settings->m_otlp = values;
    settings->m_logging.m_log_to = logPath.string();

    string reason;
    {
        ServerController controller(settings);
        controller.applyOtlpSettings(reason);
        EXPECT_FALSE(reason.empty());
        EXPECT_FALSE(controller.otlpActive());
    }

    settings->m_otlp = saved;
    settings->m_logging.m_log_to = savedLogTo;

    // The controller's log engine drains and closes in its destructor, so the file is complete
    // by the time the scope has ended.
    Buffer logBuffer;
    logBuffer.loadFromFile(logPath);
    const String logged(logBuffer);
    EXPECT_NE(logged.find("The OpenTelemetry export did not start: otlp.enabled is set without an endpoint."),
              String::npos)
        << logged.c_str();
}

TEST_F(XMQ_ControlServiceTests, prometheusEndpointStartsAndStopsWithoutRestartingTheBroker)
{
    const auto settings = server()->getSettings();
    const auto saved = settings->m_prometheus;
    const auto port = freePrometheusPort();

    CPrometheusSettings values;
    values.m_enabled = true;
    values.m_bind_ip = "127.0.0.1";
    values.m_port = port;
    settings->setPrometheusSettings(values);

    // The controller's constructor builds the log engine from these settings, and the running
    // server's log path is the installed one. Point it at the temp directory while the controller
    // is being built and put it back: the endpoint is what this test is about, not the log file.
    const auto savedLogTo = settings->m_logging.m_log_to;
    settings->m_logging.m_log_to = (DirectoryNames::tempDirectory() / "xmq_prometheus_controller.log").string();
    ServerController controller(settings);
    settings->m_logging.m_log_to = savedLogTo;
    string reason;
    ASSERT_TRUE(controller.applyPrometheusSettings(reason)) << reason;
    ASSERT_TRUE(controller.prometheusListening());

    TCPSocket client;
    client.open(Host("127.0.0.1", port), Socket::OpenMode::CONNECT, true, chrono::seconds(2));
    client.write(String("GET /metrics HTTP/1.1\r\nHost: localhost\r\nConnection: close\r\n\r\n"));
    // As in PrometheusExporterTests::request: on Windows the close after the reply makes
    // readyToRead throw instead of returning false, and that close is the end of the reply.
    string reply;
    array<uint8_t, 4096> buffer {};
    try
    {
        while (client.readyToRead(chrono::seconds(2)))
        {
            const auto received = client.read(buffer.data(), buffer.size());
            if (received == 0) break;
            reply.append(reinterpret_cast<const char*>(buffer.data()), received);
        }
    }
    catch (const ConnectionException&)
    {
    }
    EXPECT_NE(string::npos, reply.find("HTTP/1.1 200 OK")) << reply;
    // The controller owns no MQTT server here, so the endpoint says so rather than disappearing.
    EXPECT_NE(string::npos, reply.find("xmq_up 0")) << reply;

    values.m_enabled = false;
    settings->setPrometheusSettings(values);
    ASSERT_TRUE(controller.applyPrometheusSettings(reason)) << reason;
    EXPECT_FALSE(controller.prometheusListening());

    // The raw section, not prometheusSettings(): the latter masks the verifier, and restoring a
    // mask after the hash was cleared would be a username without a password.
    settings->m_prometheus = saved;
}

TEST_F(XMQ_ControlServiceTests, prometheusRejectsAPortAnotherListenerUses)
{
    HttpAuthentication authentication("bearer " + Login("admin", "admin"));
    const auto settings = server()->getSettings();
    const auto mqttPort = settings->m_connections.m_listener.front().m_port.asInteger();

    CPrometheusControl set;
    set.m_action = "set";
    set.m_settings.m_enabled = true;
    set.m_settings.m_bind_ip = "127.0.0.1";
    set.m_settings.m_port = mqttPort;
    CPrometheusControlResponse refused;
    m_controlService->PrometheusControl(set, refused, &authentication);
    EXPECT_FALSE(refused.m_result.m_success.asBool());
    EXPECT_NE(string::npos, string(refused.m_result.m_description.asString().c_str()).find("already used"))
        << refused.m_result.m_description.asString().c_str();

    set.m_settings.m_port = 80;
    CPrometheusControlResponse tooLow;
    m_controlService->PrometheusControl(set, tooLow, &authentication);
    EXPECT_FALSE(tooLow.m_result.m_success.asBool());
    EXPECT_NE(string::npos, string(tooLow.m_result.m_description.asString().c_str()).find("1025"))
        << tooLow.m_result.m_description.asString().c_str();

    set.m_settings.m_port = 29186;
    set.m_settings.m_username = "metrics";
    set.m_settings.m_password = "";
    CPrometheusControlResponse noPassword;
    m_controlService->PrometheusControl(set, noPassword, &authentication);
    EXPECT_FALSE(noPassword.m_result.m_success.asBool());
    EXPECT_NE(string::npos, string(noPassword.m_result.m_description.asString().c_str()).find("requires a password"))
        << noPassword.m_result.m_description.asString().c_str();

    set.m_settings.m_password = "short";
    CPrometheusControlResponse weakPassword;
    m_controlService->PrometheusControl(set, weakPassword, &authentication);
    EXPECT_FALSE(weakPassword.m_result.m_success.asBool());
    EXPECT_NE(string::npos, string(weakPassword.m_result.m_description.asString().c_str()).find("8 characters"))
        << weakPassword.m_result.m_description.asString().c_str();
}

TEST_F(XMQ_ControlServiceTests, settingsTestsConnectionsWithoutSavingAndMasksPasswords)
{
    HttpAuthentication authentication("bearer " + Login("admin", "admin"));
    const auto settings = server()->getSettings();
    Buffer before;
    before.loadFromFile(settings->configurationPath());
    CSettingsControl request;
    request.m_action = "test";
    request.m_settings = settings->nodeSettings();
    CSettingsControlResponse tested;
    m_controlService->SettingsControl(request, tested, &authentication);
    ASSERT_TRUE(tested.m_result.m_success.asBool()) << tested.m_result.m_description.asString();
    EXPECT_FALSE(tested.m_pending.asBool());
    request.m_settings.m_database_uri = "postgresql://probe:Secret7@127.0.0.1:1/unavailable";
    CSettingsControlResponse refused;
    m_controlService->SettingsControl(request, refused, &authentication);
    EXPECT_FALSE(refused.m_result.m_success.asBool());
    Buffer after;
    after.loadFromFile(settings->configurationPath());
    EXPECT_EQ(String(before), String(after));
    const auto oldDatabase = settings->m_authentication.m_database_uri.asString();
    const auto oldRedis = settings->m_persistence.m_redis_uri.asString();
    settings->m_authentication.m_database_uri = "postgresql://xmq:db-secret@theater/xmq";
    settings->m_persistence.m_redis_uri = "redis://cache:redis-secret@theater:6379";
    request.m_action = "get";
    CSettingsControlResponse masked;
    m_controlService->SettingsControl(request, masked, &authentication);
    settings->m_authentication.m_database_uri = oldDatabase;
    settings->m_persistence.m_redis_uri = oldRedis;
    ASSERT_TRUE(masked.m_result.m_success.asBool());
    EXPECT_EQ("postgresql://xmq:*****@theater/xmq", masked.m_settings.m_database_uri.asString());
    EXPECT_EQ("redis://cache:*****@theater:6379", masked.m_settings.m_redis_uri.asString());
}

TEST_F(XMQ_ControlServiceTests, settingsApplyOnControllerThreadAndRecoverFromFailedPortChange)
{
    auto initial = server();
    const auto settings = initial->getSettings();
    stopServers();
    initial.reset();
    CWebService webService = settings->m_web_service;
    webService.m_listener_port = 18889;
    webService.m_encrypted = false;
    settings->m_persistence.m_clean_start = false;
    settings->serviceControl("set", webService);
    CLogging controllerLogging = settings->m_logging;
    controllerLogging.m_log_to = (settings->configurationPath().parent_path() / "controller.log").string();
    settings->loggingControl("set", controllerLogging);
    ServerController controller(settings);
    struct Cleanup { ServerController& controller; ~Cleanup() { controller.stopService(); } } cleanup {controller};
    controller.startService();
    ASSERT_TRUE(controller.isServing());
    ControlService service(&controller);
    CLogin login;
    login.m_username = "admin"; login.m_password = "admin";
    CLoginResponse loggedIn;
    service.Login(login, loggedIn, nullptr);
    ASSERT_TRUE(loggedIn.m_result.m_success.asBool());
    HttpAuthentication authentication("bearer " + loggedIn.m_token.asString());
    UserStore users(settings->accountsPool());
    const auto adminHash = users.findUser("admin")->m_password;
    client::MqttClient persistent(logEngine());
    ASSERT_EQ(ReasonCode::Success, persistent.connect(Host("localhost", 1880),
        ConnectCredentials("settings-persist-client", "user", "secret"), {.m_cleanSession = false}));
    persistent.disconnect();
    ASSERT_TRUE(TestCluster::waitFor([&] {
        const auto session = controller.getServer()->getClientSession("settings-persist-client");
        return session && !session->isConnected();
    }));
    CSettingsControl request;
    request.m_action = "set";
    request.m_settings = settings->nodeSettings();
    request.m_settings.m_node_name = "settings-renamed";
    request.m_settings.m_mqtt_port = 1885;
    request.m_settings.m_mqtt_ssl_port = 8885;
    CSettingsControlResponse queued;
    const auto oldPort = settings->nodeSettings().m_mqtt_port.asInteger();
    service.SettingsControl(request, queued, &authentication);
    ASSERT_TRUE(queued.m_result.m_success.asBool()) << queued.m_result.m_description.asString();
    EXPECT_TRUE(queued.m_pending.asBool());
    EXPECT_EQ(oldPort, settings->nodeSettings().m_mqtt_port.asInteger());
    OSService::processNodeActions(controller);
    EXPECT_FALSE(settings->nodeSettingsStatus().first);
    EXPECT_NE(String::npos, settings->nodeSettingsStatus().second.find("Settings applied"))
        << settings->nodeSettingsStatus().second;
    ASSERT_TRUE(controller.isServing());
    EXPECT_EQ(1885, settings->nodeSettings().m_mqtt_port.asInteger());
    EXPECT_EQ("settings-renamed", settings->nodeSettings().m_node_name.asString());
    // The restored session is registered by the restarted server's own thread, not by
    // the apply that restarted it: wait for it instead of reading it straight back.
    EXPECT_TRUE(TestCluster::waitFor(
        [&] { return controller.getServer()->getClientSession("settings-persist-client") != nullptr; }));
    EXPECT_EQ(adminHash, users.findUser("admin")->m_password);
    request.m_settings = settings->nodeSettings();
    // Below the ephemeral range of every platform (FreeBSD starts it at 10000, Linux at 32768),
    // because the port has to stay taken for the length of the test and a port inside that range
    // can be taken by an outgoing connection of the test itself: on FreeBSD this listen() then
    // failed with EADDRINUSE before the settings change it exists to make fail.
    constexpr uint16_t occupiedPort = 9889;
    TCPSocket occupied;
    occupied.host(Host("0.0.0.0", occupiedPort));
    occupied.listen(occupiedPort, false);
    request.m_settings.m_web_service_port = occupiedPort;
    request.m_settings.m_mqtt_port = 1887;
    CSettingsControlResponse failing;
    service.SettingsControl(request, failing, &authentication);
    ASSERT_TRUE(failing.m_result.m_success.asBool()) << failing.m_result.m_description.asString();
    OSService::processNodeActions(controller);
    EXPECT_FALSE(settings->nodeSettingsStatus().first);
    EXPECT_NE(String::npos, settings->nodeSettingsStatus().second.find("Previous settings restored"));
    ASSERT_TRUE(controller.isServing());
    EXPECT_EQ(1885, settings->nodeSettings().m_mqtt_port.asInteger());
    EXPECT_EQ(18889, settings->nodeSettings().m_web_service_port.asInteger());
    EXPECT_EQ(adminHash, users.findUser("admin")->m_password);
}

TEST_F(XMQ_ControlServiceTests, initialSetupChecksRedisAuthentication)
{
    const auto configured = std::getenv("XMQ_TEST_REDIS_AUTH_URI");
    if (!configured || !*configured) GTEST_SKIP() << "An isolated authenticated Redis is required";
    const auto connection = redisConnectionUrl(string(configured));
    const auto& [host, port] = connection.hostAndPort();
    HttpAuthentication authentication("bearer " + Login("admin", "admin"));
    CInitialSetupControl request;
    request.m_action = "check-redis";
    request.m_redis_host = host;
    request.m_redis_port = port;
    request.m_redis_username = connection.username();
    request.m_redis_password = connection.password();
    CInitialSetupControlResponse accepted;
    m_controlService->InitialSetupControl(request, accepted, &authentication);
    ASSERT_TRUE(accepted.m_result.m_success.asBool()) << accepted.m_result.m_description.asString();
    request.m_redis_username = ""; // password-only must authenticate as default
    CInitialSetupControlResponse passwordOnly;
    m_controlService->InitialSetupControl(request, passwordOnly, &authentication);
    EXPECT_TRUE(passwordOnly.m_result.m_success.asBool()) << passwordOnly.m_result.m_description.asString();
    request.m_redis_password = "Incorrect-Secret7!";
    CInitialSetupControlResponse refused;
    m_controlService->InitialSetupControl(request, refused, &authentication);
    EXPECT_FALSE(refused.m_result.m_success.asBool());
    request.m_redis_username = "missing-user";
    request.m_redis_password = connection.password();
    CInitialSetupControlResponse wrongUser;
    m_controlService->InitialSetupControl(request, wrongUser, &authentication);
    EXPECT_FALSE(wrongUser.m_result.m_success.asBool());
}

TEST_F(XMQ_ControlServiceTests, initialSetupChecksRedisWithoutApplyingConfiguration)
{
    const auto settings = server()->getSettings();
    Buffer before;
    before.loadFromFile(settings->configurationPath());
    const auto serving = m_controller->isServing();
    HttpAuthentication authentication("bearer " + Login("admin", "admin"));
    const URL redis(TestServers::redisUri());
    const auto& [host, port] = redis.hostAndPort();
    CInitialSetupControl request;
    request.m_action = "check-redis";
    request.m_redis_host = host;
    request.m_redis_port = port;
    CInitialSetupControlResponse response;
    m_controlService->InitialSetupControl(request, response, &authentication);
    ASSERT_TRUE(response.m_result.m_success.asBool()) << response.m_result.m_description.asString();
    request.m_redis_host = "127.0.0.1";
    request.m_redis_port = 1;
    CInitialSetupControlResponse unavailable;
    m_controlService->InitialSetupControl(request, unavailable, &authentication);
    EXPECT_FALSE(unavailable.m_result.m_success.asBool());
    EXPECT_NE(String::npos, unavailable.m_result.m_description.asString().find("cannot be reached"));
    request.m_redis_port = 65536;
    CInitialSetupControlResponse invalid;
    m_controlService->InitialSetupControl(request, invalid, &authentication);
    EXPECT_FALSE(invalid.m_result.m_success.asBool());
    Buffer after;
    after.loadFromFile(settings->configurationPath());
    EXPECT_EQ(String(before), String(after));
    EXPECT_EQ(serving, m_controller->isServing());
}

TEST_F(XMQ_ControlServiceTests, initialSetupRefusesUnavailablePostgresOrMysqlBeforeApplying)
{
    const auto settings = server()->getSettings();
    Buffer before;
    before.loadFromFile(settings->configurationPath());
    const auto serving = m_controller->isServing();
    const auto listenerPort = settings->m_web_service.m_listener_port.asInteger();
    HttpAuthentication authentication("bearer " + Login("admin", "admin"));
    for (const auto* type: {"postgresql", "mysql"})
    {
        SCOPED_TRACE(type);
        CInitialSetupControl request;
        request.m_action = "set";
        request.m_setup.m_admin_password = "Sunflower7!";
        request.m_setup.m_cluster_password = "Cluster-Secret1";
        request.m_setup.m_database_uri = String(type) + "://probe:Secret7@127.0.0.1:1/unavailable";
        CInitialSetupControlResponse response;
        m_controlService->InitialSetupControl(request, response, &authentication);
        EXPECT_FALSE(response.m_result.m_success.asBool());
        EXPECT_NE(String::npos, response.m_result.m_description.asString().find("127.0.0.1"))
            << response.m_result.m_description.asString();
        Buffer after;
        after.loadFromFile(settings->configurationPath());
        EXPECT_EQ(String(before), String(after));
        EXPECT_EQ(serving, m_controller->isServing());
        EXPECT_EQ(listenerPort, settings->m_web_service.m_listener_port.asInteger());
    }
}

TEST_F(XMQ_ControlServiceTests, initialSetupInitialisesAnEmptySharedUserDatabase)
{
    const auto* uri = std::getenv("XMQ_TEST_SETUP_DATABASE_URI");
    if (uri == nullptr || *uri == '\0')
    {
        GTEST_SKIP() << "Set XMQ_TEST_SETUP_DATABASE_URI to an empty PostgreSQL/MySQL test database";
    }

    const auto pool = make_shared<DatabaseConnectionPool>(uri, 2);
    {
        const AutoDatabaseConnection connection(*pool);
        const auto schema = pool->driverName().toLowerCase().starts_with("postgres")
                                ? "current_schema()" : "DATABASE()";
        Query tables(connection.connection(),
                     String("SELECT count(*) AS table_count FROM information_schema.tables ") +
                     "WHERE table_name = 'xmq_user' AND table_schema = " + schema);
        // The test database is dedicated to this test. UserStore must not be initialised here:
        // the setup preflight is the operation whose handling of a fresh database is under test.
        tables.open();
        ASSERT_EQ(0, tables["table_count"].asInteger());
        tables.close();
    }

    HttpAuthentication authentication("bearer " + Login("admin", "admin"));
    CInitialSetupControl request;
    request.m_action = "set";
    request.m_setup.m_admin_password = "Sunflower7!";
    request.m_setup.m_cluster_password = "Cluster-Secret1";
    request.m_setup.m_database_uri = uri;
    // Stop after the database preflight, before applying any configuration or certificate changes.
    request.m_setup.m_mqtt_port = 0;
    CInitialSetupControlResponse response;
    m_controlService->InitialSetupControl(request, response, &authentication);
    EXPECT_FALSE(response.m_result.m_success.asBool());
    EXPECT_NE(String::npos, response.m_result.m_description.asString().find("MQTT port"))
        << response.m_result.m_description.asString();

    UserStore users(pool);
    EXPECT_FALSE(users.findUser("admin").has_value());
    users.addUser({.m_username = "admin", .m_password = PasswordHash::hash("Marigold3?", 1000)});

    CInitialSetupControlResponse mismatch;
    m_controlService->InitialSetupControl(request, mismatch, &authentication);
    EXPECT_FALSE(mismatch.m_result.m_success.asBool());
    EXPECT_NE(String::npos, mismatch.m_result.m_description.asString().find("does not match"))
        << mismatch.m_result.m_description.asString();
    const auto admin = users.findUser("admin");
    ASSERT_TRUE(admin.has_value());
    EXPECT_TRUE(PasswordHash::verify("Marigold3?", admin->m_password));
}

TEST_F(XMQ_ControlServiceTests, adminWithoutAPasswordIsAdmittedByTheInterfaceOnly)
{
    const auto settings = server()->getSettings();
    auto&      users = settings->userManager();

    // A freshly installed server, made here by taking the password off the account the rest of
    // the suite signs in with. Put back at the end: the settings are shared by every test.
    //
    // The record is kept and handed back whole. What it holds is a verifier, which modifyUser()
    // stores as it is - so the password comes back exactly as it was, without this test having to
    // know it. Writing the password back as text would not work anyway: the suite's is 'admin',
    // and passwords chosen now have to be stronger than that.
    const auto original = users.findUser("admin");

    auto administrator = original;
    administrator.m_password = "";
    users.modifyUser(administrator);
    EXPECT_FALSE(settings->administratorPasswordSet());

    // A password that was never set matches nothing - including the empty one, which is what a
    // client that sent no password at all arrives with. This is the answer the MQTT listeners
    // get, and it is why the account cannot be used to connect to the broker.
    EXPECT_FALSE(users.authenticate("admin", ""));
    EXPECT_FALSE(users.authenticate("admin", "admin"));

    // The interface admits it regardless, and says what has to be done about it.
    CLogin login;
    login.m_username = "admin";
    login.m_password = "";
    CLoginResponse response;
    m_controlService->Login(login, response, nullptr);
    verifyResult(response.m_result);
    EXPECT_TRUE(response.m_setup_required.asBool());
    ASSERT_FALSE(response.m_token.asString().empty());

    // The token it issued has to work too: every other operation re-checks the credentials the
    // token carries, and would refuse them for the same reason authenticate() does.
    HttpAuthentication         authentication("bearer " + response.m_token.asString());
    CGetClientSessions         request;
    request.m_limit = 100;
    CGetClientSessionsResponse sessions;
    m_controlService->GetClientSessions(request, sessions, &authentication);
    verifyResult(sessions.m_result);

    // It is the administrator with no password that is admitted, not every account and not
    // every password.
    EXPECT_ANY_THROW({ (void) Login("admin", "wrong"); });
    EXPECT_ANY_THROW({ (void) Login("user", ""); });

    users.modifyUser(original);
    EXPECT_TRUE(settings->administratorPasswordSet());
    EXPECT_NO_THROW({ (void) Login("admin", "admin"); });
}

// The dashboard asks before a start or a stop whether this node's stored state should go, and sends
// the answer with the request. What matters here is that the answer arrives at the controller and
// that a request without it says nothing - other callers must keep the configured behaviour.
TEST_F(XMQ_ControlServiceTests, serverControlCarriesTheCleanStateAnswer)
{
    string token;
    ASSERT_NO_THROW(token = Login("admin", "admin"));
    ASSERT_FALSE(token.empty());
    HttpAuthentication authentication("bearer " + token);

    const auto call = [this, &authentication](const String& action, const std::optional<bool>& cleanState)
    {
        CServerControl         request;
        CServerControlResponse response;
        request.m_action = action;
        if (cleanState)
        {
            request.m_clean_state = *cleanState;
        }
        m_controlService->ServerControl(request, response, &authentication);
        verifyResult(response.m_result);
    };

    call("start", true);
    ASSERT_TRUE(m_controller->cleanStateOnStart().has_value());
    EXPECT_TRUE(*m_controller->cleanStateOnStart());

    call("stop", false);
    ASSERT_TRUE(m_controller->cleanStateOnStop().has_value());
    EXPECT_FALSE(*m_controller->cleanStateOnStop());

    // Absent: the controller is told nothing, and a start or a stop keeps its configured meaning.
    m_controller->forgetCleanState();
    call("start", std::nullopt);
    call("stop", std::nullopt);
    EXPECT_FALSE(m_controller->cleanStateOnStart().has_value());
    EXPECT_FALSE(m_controller->cleanStateOnStop().has_value());
}

TEST_F(XMQ_ControlServiceTests, loggingControl)
{
    CLoggingControl         input;
    CLoggingControlResponse output;

    string token;
    EXPECT_NO_THROW({ token = Login("admin", "admin"); });
    EXPECT_FALSE(token.empty());
    HttpAuthentication authentication("bearer " + token);

    // Start from what is in force: a CLogging sent whole replaces every field, and the subjects
    // this test does not name would otherwise become empty - which the next Settings apply then
    // refuses, with a message about SubjectLogLevels.disconnect rather than about this test.
    input.m_action = "get";
    m_controlService->LoggingControl(input, output, &authentication);
    verifyResult(output.m_result);
    const auto originalLogging = output.m_logging;

    struct RestoreLogging
    {
        ControlService&     service;
        HttpAuthentication& authentication;
        CLogging            logging;
        ~RestoreLogging()
        {
            CLoggingControl request;
            request.m_action = "set";
            request.m_logging = logging;
            CLoggingControlResponse ignored;
            service.LoggingControl(request, ignored, &authentication);
        }
    } restoreLogging {*m_controlService, authentication, originalLogging};

    input.m_action = "set";
    input.m_logging = originalLogging;
    input.m_logging.m_min_log_level = "WARNING";
    input.m_logging.m_log_to = (DirectoryNames::tempDirectory() / "test.log").string();
    input.m_logging.m_log_level.m_connect = "INFO";
    input.m_logging.m_log_level.m_publish = "DEBUG";
    m_controlService->LoggingControl(input, output, &authentication);
    verifyResult(output.m_result);

    input.m_action = "get";
    m_controlService->LoggingControl(input, output, &authentication);
    verifyResult(output.m_result);
    EXPECT_STREQ("WARNING", output.m_logging.m_min_log_level.getString());
    const auto expectedLogPath = (DirectoryNames::tempDirectory() / "test.log").string();
    EXPECT_STREQ(expectedLogPath.c_str(), output.m_logging.m_log_to.getString());
    EXPECT_STREQ("INFO", output.m_logging.m_log_level.m_connect.getString());
    EXPECT_STREQ("DEBUG", output.m_logging.m_log_level.m_publish.getString());
}

TEST_F(XMQ_ControlServiceTests, userControl)
{
    CUserControl         input;
    CUserControlResponse output;

    string token;
    EXPECT_NO_THROW({ token = Login("admin", "admin"); });
    EXPECT_FALSE(token.empty());
    HttpAuthentication authentication("bearer " + token);

    // Count existing users:
    input.m_action = "list";
    m_controlService->UserControl(input, output, &authentication);
    verifyResult(output.m_result);
    EXPECT_LE(2U, output.m_list.size());
    auto originalUserCount = output.m_list.size();

    CUser user;
    user.m_id = 10;
    user.m_username = "user1";
    user.m_password = "Password-1!";
    user.m_is_enabled = true;

    // Add new user:
    input.m_action = "add";
    input.m_user = user;
    m_controlService->UserControl(input, output, &authentication);
    verifyResult(output.m_result);
    // SQL assigns the persistent ID; edits use the ID the list will return.
    user.m_id = server()->getSettings()->userManager().findUser("user1").m_id;
    // The password is checked directly here: this test is about the account's password, not
    // about the groups that decide what the account may do.
    EXPECT_TRUE(server()->getSettings()->userManager().authenticate(user.m_username, "Password-1!"));

    // Count users:
    input.m_action = "list";
    input.m_user.clear();
    m_controlService->UserControl(input, output, &authentication);
    verifyResult(output.m_result);
    EXPECT_EQ(originalUserCount + 1, output.m_list.size());

    // Modify the new user's password:
    input.m_action = "modify";
    input.m_user = user;
    input.m_user.m_password = "Password-2!";
    m_controlService->UserControl(input, output, &authentication);
    verifyResult(output.m_result);
    EXPECT_FALSE(server()->getSettings()->userManager().authenticate(user.m_username, "Password-1!"));
    EXPECT_TRUE(server()->getSettings()->userManager().authenticate(user.m_username, "Password-2!"));

    // Remove the new user:
    input.m_action = "remove";
    input.m_user = user;
    m_controlService->UserControl(input, output, &authentication);
    verifyResult(output.m_result);
    EXPECT_ANY_THROW(Login(user.m_username, "Password-2!"));

    // Count users:
    input.m_action = "list";
    input.m_user.clear();
    m_controlService->UserControl(input, output, &authentication);
    verifyResult(output.m_result);
    EXPECT_EQ(originalUserCount, output.m_list.size());
}

/**
 * @brief Changing anonymous access through UserControl does not require a user record.
 */
TEST_F(XMQ_ControlServiceTests, userControlChangesAnonymousAccessWithoutAUserRecord)
{
    const auto token = Login("admin", "admin");
    HttpAuthentication authentication("bearer " + token);
    const auto& users = server()->getSettings()->userManager();
    const auto original = users.isAllowAnonymous();

    CUserControl input;
    CUserControlResponse output;
    input.m_action = "modify";
    input.m_allow_anonymous = !original;
    m_controlService->UserControl(input, output, &authentication);
    verifyResult(output.m_result);
    EXPECT_EQ(!original, users.isAllowAnonymous());

    input.m_allow_anonymous = original;
    m_controlService->UserControl(input, output, &authentication);
    verifyResult(output.m_result);
    EXPECT_EQ(original, users.isAllowAnonymous());
}

TEST_F(XMQ_ControlServiceTests, listenerControl)
{
    string token;
    EXPECT_NO_THROW({ token = Login("admin", "admin"); });
    EXPECT_FALSE(token.empty());
    HttpAuthentication authentication("bearer " + token);

    // List existing listeners
    {
        CListenerControl         input;
        CListenerControlResponse output;

        input.m_action = "list";
        m_controlService->ListenerControl(input, output, &authentication);
        verifyResult(output.m_result);
        EXPECT_GE(output.m_list.size(), 1U);
    }

    // Add a new listener, then list, then remove.
    // Deliberately below the ephemeral port range floor (net.ipv4.ip_local_port_range,
    // 10000 on the tuned hosts): a listener port inside that range is occasionally taken
    // as the source port of one of the suite's own client connections, and the bind then
    // fails with "address already in use" in whichever test loses the race.
    constexpr uint16_t testPort = 9884;

    {
        CListenerControl         input;
        CListenerControlResponse output;

        input.m_action = "add";
        input.m_listener.m_port = testPort;
        input.m_listener.m_threads = 1;
        input.m_listener.m_protocol = "mqtt";

        m_controlService->ListenerControl(input, output, &authentication);
        verifyResult(output.m_result);
    }

    // The port is served by the running broker, without a restart: the control adds and removes
    // listeners on the server it is talking to, and a listener that is only written to the
    // configuration would leave the interface reporting something the broker is not doing.
    const auto acceptsConnections = [](const uint16_t port)
    {
        try
        {
            TCPSocket socket;
            socket.open(Host("127.0.0.1", port), Socket::OpenMode::CONNECT, true, chrono::milliseconds(2000));
            return true;
        }
        catch (const Exception&)
        {
            return false;
        }
    };
    EXPECT_TRUE(acceptsConnections(testPort))
        << "the listener was added to the configuration but nothing serves the port";

    int listenerId = 0;

    {
        CListenerControl         input;
        CListenerControlResponse output;

        input.m_action = "list";
        m_controlService->ListenerControl(input, output, &authentication);
        verifyResult(output.m_result);

        const bool found = std::ranges::any_of(
            output.m_list,
            [&listenerId](const auto& l)
            {
                if (static_cast<uint16_t>(l.m_port.asInteger()) == testPort)
                {
                    listenerId = l.m_id.asInteger();
                    return true;
                }
                return false;
            });

        EXPECT_TRUE(found);
    }

    // An allow list wider than one address, written through the interface and listed back: the
    // listener is the record of it, and the button that edits it reads what the server holds.
    {
        CListenerControl         input;
        CListenerControlResponse output;

        input.m_action = "modify";
        input.m_listener.m_id = listenerId;
        input.m_listener.m_port = testPort;
        input.m_listener.m_name = "Allow listed";
        input.m_listener.m_protocol = "mqtt";
        input.m_listener.m_threads = 1;
        input.m_listener.m_whitelist = "127.0.0.1/32, 10.1.1.0/24,10.1.2.123";

        m_controlService->ListenerControl(input, output, &authentication);
        verifyResult(output.m_result);

        input.m_action = "list";
        m_controlService->ListenerControl(input, output, &authentication);
        verifyResult(output.m_result);

        const bool found = std::ranges::any_of(
            output.m_list,
            [&listenerId](const auto& l)
            {
                return l.m_id.asInteger() == listenerId;
            });
        EXPECT_TRUE(found);
        const auto listed = std::ranges::find_if(
            output.m_list,
            [&listenerId](const auto& l)
            {
                return l.m_id.asInteger() == listenerId;
            });
        ASSERT_NE(listed, output.m_list.end());
        EXPECT_EQ("127.0.0.1/32, 10.1.1.0/24,10.1.2.123", listed->m_whitelist.asString())
            << "the allow list did not come back from the listener it was written to";
    }

    // Refused before anything is changed: an allow list that does not parse would otherwise admit
    // nobody, and its author would not learn that until the ports went quiet.
    {
        CListenerControl         input;
        CListenerControlResponse output;

        input.m_action = "modify";
        input.m_listener.m_id = listenerId;
        input.m_listener.m_port = testPort;
        input.m_listener.m_name = "Allow listed";
        input.m_listener.m_protocol = "mqtt";
        input.m_listener.m_threads = 1;
        input.m_listener.m_whitelist = "10.1.1.999";

        m_controlService->ListenerControl(input, output, &authentication);
        EXPECT_FALSE(output.m_result.m_success) << "an impossible allow list was accepted";
    }

    {
        CListenerControl         input;
        CListenerControlResponse output;

        input.m_action = "remove";
        input.m_listener.m_id = listenerId;
        input.m_listener.m_port = testPort;
        input.m_listener.m_protocol = "mqtt";
        input.m_listener.m_threads = 1;

        m_controlService->ListenerControl(input, output, &authentication);
        verifyResult(output.m_result);
    }

    for (int attempt = 0; attempt < 20 && acceptsConnections(testPort); ++attempt)
    {
        this_thread::sleep_for(chrono::milliseconds(50));
    }
    EXPECT_FALSE(acceptsConnections(testPort)) << "the removed listener still serves its port";
}

TEST_F(XMQ_ControlServiceTests, ListenerOptionsControlApiRoundTrip)
{
    const auto token = Login("admin", "admin");
    HttpAuthentication authentication("bearer " + token);

    constexpr uint16_t testPort = 9885;
    CListenerControl         add;
    CListenerControlResponse added;
    add.m_action = "add";
    add.m_listener.m_name = "Per-listener options";
    add.m_listener.m_protocol = "MQTT";
    add.m_listener.m_bind_ip = "0.0.0.0";
    add.m_listener.m_port = testPort;
    add.m_listener.m_threads = 1;
    add.m_listener.m_enable = false;
    add.m_listener.m_max_qos = 1;
    add.m_listener.m_use_username_as_clientid = true;
    add.m_listener.m_max_topic_alias_broker = 7;
    add.m_listener.m_socket_domain = "ipv6";
    m_controlService->ListenerControl(add, added, &authentication);
    verifyResult(added.m_result);

    CListenerControl         list;
    CListenerControlResponse listed;
    list.m_action = "list";
    m_controlService->ListenerControl(list, listed, &authentication);
    verifyResult(listed.m_result);

    auto found = ranges::find_if(listed.m_list, [testPort](const auto& listener)
    {
        return listener.m_port.asInteger() == testPort;
    });
    ASSERT_NE(found, listed.m_list.end()) << "the listener added through the control API is missing";
    const auto addedId = found->m_id.asInteger();
    EXPECT_EQ(1, found->m_max_qos.asInteger());
    EXPECT_TRUE(found->m_use_username_as_clientid.asBool());
    EXPECT_EQ(7, found->m_max_topic_alias_broker.asInteger());
    EXPECT_EQ("ipv6", found->m_socket_domain.asString());

    // A listener that never set these fields reports them absent, not as defaults materialised by
    // the control API or by the saved configuration.
    const auto defaultListener = ranges::find_if(listed.m_list, [addedId](const auto& listener)
    {
        return listener.m_id.asInteger() != addedId;
    });
    ASSERT_NE(defaultListener, listed.m_list.end());
    EXPECT_TRUE(defaultListener->m_max_qos.isNull());
    EXPECT_TRUE(defaultListener->m_use_username_as_clientid.isNull());
    EXPECT_TRUE(defaultListener->m_max_topic_alias_broker.isNull());
    EXPECT_TRUE(defaultListener->m_socket_domain.isNull());

    // Modify, then read back: every value changed and survived the control API.
    CListenerControl modify;
    CListenerControlResponse modified;
    modify.m_action = "modify";
    modify.m_listener = *found;
    modify.m_listener.m_max_qos = 0;
    modify.m_listener.m_use_username_as_clientid = false;
    modify.m_listener.m_max_topic_alias_broker = 0;
    modify.m_listener.m_socket_domain = "ipv4";
    m_controlService->ListenerControl(modify, modified, &authentication);
    verifyResult(modified.m_result);

    CListenerControlResponse reread;
    list.m_action = "list";
    m_controlService->ListenerControl(list, reread, &authentication);
    verifyResult(reread.m_result);
    found = ranges::find_if(reread.m_list, [addedId](const auto& listener)
    {
        return listener.m_id.asInteger() == addedId;
    });
    ASSERT_NE(found, reread.m_list.end());
    EXPECT_EQ(0, found->m_max_qos.asInteger());
    EXPECT_FALSE(found->m_use_username_as_clientid.asBool());
    EXPECT_EQ(0, found->m_max_topic_alias_broker.asInteger());
    EXPECT_EQ("ipv4", found->m_socket_domain.asString());

    CListenerControl         remove;
    CListenerControlResponse removed;
    remove.m_action = "remove";
    remove.m_listener = *found;
    m_controlService->ListenerControl(remove, removed, &authentication);
    verifyResult(removed.m_result);
}

TEST_F(XMQ_ControlServiceTests, ListenerOptionsControlApiLiveIpv6Listener)
{
#ifdef _WIN32
    GTEST_SKIP() << "IPv6 listeners are not available on Windows";
#else
    if (!ipv6LoopbackAvailable())
    {
        GTEST_SKIP() << "IPv6 loopback is not available on this host";
    }

    const auto token = Login("admin", "admin");
    HttpAuthentication authentication("bearer " + token);
    constexpr uint16_t testPort = 9886;

    CListenerControl add;
    CListenerControlResponse added;
    add.m_action = "add";
    add.m_listener.m_name = "Live IPv6";
    add.m_listener.m_protocol = "MQTT";
    add.m_listener.m_bind_ip = "::1";
    add.m_listener.m_port = testPort;
    add.m_listener.m_threads = 1;
    add.m_listener.m_enable = true;
    add.m_listener.m_socket_domain = "ipv6";
    m_controlService->ListenerControl(add, added, &authentication);
    verifyResult(added.m_result);
    EXPECT_TRUE(canConnectIPv6Loopback(testPort))
        << "the control API added an enabled IPv6 listener but nothing accepts on it";

    CListenerControl list;
    CListenerControlResponse listed;
    list.m_action = "list";
    m_controlService->ListenerControl(list, listed, &authentication);
    verifyResult(listed.m_result);
    const auto found = ranges::find_if(listed.m_list, [testPort](const auto& listener)
    {
        return listener.m_port.asInteger() == testPort;
    });
    ASSERT_NE(found, listed.m_list.end());

    // Live rebind from IPv6-only to IPv4-only: the old IPv6 address closes and the IPv4 one opens.
    CListenerControl modify;
    CListenerControlResponse modified;
    modify.m_action = "modify";
    modify.m_listener = *found;
    modify.m_listener.m_bind_ip = "127.0.0.1";
    modify.m_listener.m_socket_domain = "ipv4";
    m_controlService->ListenerControl(modify, modified, &authentication);
    verifyResult(modified.m_result);
    EXPECT_FALSE(canConnectIPv6Loopback(testPort))
        << "the IPv6 socket remained open after the listener was changed to ipv4";
    {
        TCPSocket ipv4;
        bool connected = false;
        try
        {
            ipv4.open(Host("127.0.0.1", testPort), Socket::OpenMode::CONNECT, true, 1000ms);
            connected = true;
        }
        catch (const Exception&)
        {
        }
        EXPECT_TRUE(connected) << "the IPv4 socket did not open after the live listener modify";
    }

    CListenerControl remove;
    CListenerControlResponse removed;
    remove.m_action = "remove";
    remove.m_listener = *found;
    remove.m_listener.m_bind_ip = "127.0.0.1";
    remove.m_listener.m_socket_domain = "ipv4";
    m_controlService->ListenerControl(remove, removed, &authentication);
    verifyResult(removed.m_result);
    for (int attempt = 0; attempt < 20; ++attempt)
    {
        TCPSocket ipv4;
        try
        {
            ipv4.open(Host("127.0.0.1", testPort), Socket::OpenMode::CONNECT, true, 200ms);
        }
        catch (const Exception&)
        {
            break;
        }
        if (attempt == 19)
        {
            FAIL() << "the live-removed IPv4 listener still accepts connections";
        }
        this_thread::sleep_for(50ms);
    }
#endif
}

TEST_F(XMQ_ControlServiceTests, listenerControlRefusesTlsMaterialThatCannotBeLoaded)
{
    const auto token = Login("admin", "admin");
    HttpAuthentication authentication("bearer " + token);

    CListenerControl listInput;
    listInput.m_action = "list";
    CListenerControlResponse listed;
    m_controlService->ListenerControl(listInput, listed, &authentication);
    verifyResult(listed.m_result);
    ASSERT_FALSE(listed.m_list.empty());

    const auto original = listed.m_list[0];
    const auto port = static_cast<uint16_t>(original.m_port.asInteger());

    CListenerControl broken;
    broken.m_action = "modify";
    broken.m_listener = original;
    broken.m_listener.m_protocol = "MQTT+SSL";
    broken.m_listener.m_certfile = "/tmp/xmq-control-test/no-such-certificate.pem";
    broken.m_listener.m_keyfile = "/tmp/xmq-control-test/no-such-key.pem";

    CListenerControlResponse refused;
    m_controlService->ListenerControl(broken, refused, &authentication);
    EXPECT_FALSE(refused.m_result.m_success.asBool()) << "a listener with unusable TLS material was saved";
    const std::string description = refused.m_result.m_description.asString().c_str();
    EXPECT_NE(description.find("Listener '" + original.m_name.asString() + "' (MQTT+SSL port " +
                               to_string(port) + ")"),
              string::npos) << description;
    EXPECT_NE(description.find("file not found"), string::npos) << description;

    // Nothing was applied: the listener still has the protocol and the fields it had.
    CListenerControlResponse after;
    m_controlService->ListenerControl(listInput, after, &authentication);
    verifyResult(after.m_result);
    const auto unchanged = std::ranges::find_if(after.m_list,
                                                [&original](const auto& listener)
                                                {
                                                    return listener.m_id.asInteger() == original.m_id.asInteger();
                                                });
    ASSERT_NE(unchanged, after.m_list.end());
    EXPECT_EQ(original.m_protocol.asString(), unchanged->m_protocol.asString())
        << "a refused save changed the listener";
    EXPECT_TRUE(unchanged->m_certfile.asString().empty()) << "a refused save changed the listener";
}

TEST_F(XMQ_ControlServiceTests, persistenceControl)
{
    string token;
    EXPECT_NO_THROW({ token = Login("admin", "admin"); });
    EXPECT_FALSE(token.empty());
    HttpAuthentication authentication("bearer " + token);

    CPersistenceControl         input;
    CPersistenceControlResponse output;

    // Baseline
    input.m_action = "get";
    m_controlService->PersistenceControl(input, output, &authentication);
    verifyResult(output.m_result);
    const auto original = output.m_persistence;

    // This is the fixture's own Settings object, shared by every test in the suite. Put the
    // persistence settings back on every exit path, or the next test finds Redis at
    // localhost:6379 - a stopped server on that port, and a failure that depends on the seed.
    struct RestorePersistence
    {
        ControlService&     service;
        HttpAuthentication& authentication;
        CPersistence        persistence;
        ~RestorePersistence()
        {
            CPersistenceControl request;
            request.m_action = "set";
            request.m_persistence = persistence;
            CPersistenceControlResponse ignored;
            service.PersistenceControl(request, ignored, &authentication);
        }
    } restorePersistence {*m_controlService, authentication, original};

    // Set (reuse whatever was returned but change one field if possible)
    input.m_action = "set";
    input.m_persistence = original;
    input.m_persistence.m_redis_uri = "redis://localhost:6379";
    m_controlService->PersistenceControl(input, output, &authentication);
    verifyResult(output.m_result);

    // Get again - should succeed and be consistent
    input.m_action = "get";
    input.m_persistence.clear();
    m_controlService->PersistenceControl(input, output, &authentication);
    verifyResult(output.m_result);
    EXPECT_STREQ("redis://localhost:6379", output.m_persistence.m_redis_uri.getString());
}

TEST_F(XMQ_ControlServiceTests, durablePersistenceOnSqlIsRefusedByRest)
{
    string token;
    EXPECT_NO_THROW({ token = Login("admin", "admin"); });
    ASSERT_FALSE(token.empty());
    HttpAuthentication authentication("bearer " + token);

    CPersistenceControl getRequest;
    getRequest.m_action = "get";
    CPersistenceControlResponse before;
    m_controlService->PersistenceControl(getRequest, before, &authentication);
    verifyResult(before.m_result);

    struct Case { const char* action; bool canonical; };
    for (const auto& item: {Case{"apply", true}, Case{"apply", false}, Case{"set", true}})
    {
        const string action = item.action;
        CPersistenceControl request;
        request.m_action = action;
        request.m_persistence = before.m_persistence;
        if (item.canonical)
        {
            request.m_persistence.m_uri = "sqlite3://localhost//tmp/sql-durable.db";
        }
        else
        {
            request.m_persistence.m_redis_uri = "sqlite3://localhost//tmp/sql-durable.db";
        }
        request.m_persistence.m_enabled = true;
        request.m_persistence.m_clean_start = false;
        request.m_persistence.m_ack_after_store = true;
        request.m_persistence.m_max_queued_writes = 0;

        CPersistenceControlResponse refused;
        m_controlService->PersistenceControl(request, refused, &authentication);
        EXPECT_FALSE(refused.m_result.m_success.asBool()) << action;
        const string description = refused.m_result.m_description.asString().c_str();
        EXPECT_NE(string::npos, description.find("persistence.ack_after_store")) << description;
        EXPECT_NE(string::npos, description.find("Redis")) << description;
        EXPECT_NE(string::npos, description.find("sqlite3")) << description;
    }

    CPersistenceControlResponse after;
    m_controlService->PersistenceControl(getRequest, after, &authentication);
    verifyResult(after.m_result);
    EXPECT_EQ(before.m_persistence.m_redis_uri.asString(), after.m_persistence.m_redis_uri.asString());
    EXPECT_FALSE(after.m_persistence.m_ack_after_store.asBool());
}

TEST_F(XMQ_ControlServiceTests, persistentSqlPersistenceCanBeAppliedWithoutRedis)
{
    string token;
    ASSERT_NO_THROW({ token = Login("admin", "admin"); });
    ASSERT_FALSE(token.empty());
    HttpAuthentication authentication("bearer " + token);

    CPersistenceControl getRequest;
    getRequest.m_action = "get";
    CPersistenceControlResponse before;
    m_controlService->PersistenceControl(getRequest, before, &authentication);
    verifyResult(before.m_result);

    static unsigned counter = 0;
    const string sqliteUri = "sqlite3://localhost/" +
        (filesystem::temp_directory_path() / format("xmq_control_sql_apply_{}_{}.db", getpid(), ++counter)).string();
    struct RestorePersistenceAndServing
    {
        ControlService&      service;
        TestServerController& controller;
        HttpAuthentication&  authentication;
        CPersistence         previous;
        ~RestorePersistenceAndServing()
        {
            CPersistenceControl request;
            request.m_action = "set";
            request.m_persistence = previous;
            CPersistenceControlResponse ignored;
            service.PersistenceControl(request, ignored, &authentication);
            string reason;
            controller.startServing(reason);
        }
    } restore {*m_controlService, *m_controller, authentication, before.m_persistence};

    m_controller->stopServing();
    CPersistenceControl request;
    request.m_action = "apply";
    request.m_persistence = before.m_persistence;
    request.m_persistence.m_uri = sqliteUri;
    request.m_persistence.m_enabled = true;
    request.m_persistence.m_clean_start = false;
    request.m_persistence.m_ack_after_store = false;
    request.m_persistence.m_max_queued_writes = 1000;
    request.m_persistence.m_max_storage_connections = 2;

    CPersistenceControlResponse applied;
    m_controlService->PersistenceControl(request, applied, &authentication);
    verifyResult(applied.m_result);
    EXPECT_FALSE(applied.m_pending.asBool());
    EXPECT_EQ(sqliteUri, applied.m_persistence.m_uri.asString().c_str());
    EXPECT_FALSE(applied.m_persistence.m_ack_after_store.asBool());
    const string message = applied.m_message.asString().c_str();
    EXPECT_NE(string::npos, message.find("Persistence settings saved")) << message;
}

TEST_F(XMQ_ControlServiceTests, limitsControl)
{
    string token;
    EXPECT_NO_THROW({ token = Login("admin", "admin"); });
    EXPECT_FALSE(token.empty());
    HttpAuthentication authentication("bearer " + token);

    CLimitsControl         input;
    CLimitsControlResponse output;

    input.m_action = "get";
    m_controlService->LimitsControl(input, output, &authentication);
    verifyResult(output.m_result);

    // Round-trip: set what we got, then get again
    input.m_action = "set";
    input.m_server_limits = output.m_server_limits;
    input.m_queue_limits = output.m_queue_limits;

    CLimitsControlResponse setOutput;
    m_controlService->LimitsControl(input, setOutput, &authentication);
    verifyResult(setOutput.m_result);

    input.m_action = "get";
    input.m_server_limits.clear();
    input.m_queue_limits.clear();
    m_controlService->LimitsControl(input, output, &authentication);
    verifyResult(output.m_result);
}

TEST_F(XMQ_ControlServiceTests, limitsControlMessageSizeLimit)
{
    string token;
    EXPECT_NO_THROW({ token = Login("admin", "admin"); });
    EXPECT_FALSE(token.empty());
    HttpAuthentication authentication("bearer " + token);

    CLimitsControl         input;
    CLimitsControlResponse output;

    input.m_action = "get";
    m_controlService->LimitsControl(input, output, &authentication);
    verifyResult(output.m_result);
    ASSERT_FALSE(output.m_server_limits.m_message_size_limit.isNull());
    EXPECT_EQ(0, output.m_server_limits.m_message_size_limit.asInteger())
        << "the Server Limits response did not carry the default message_size_limit";
    const auto original = output.m_server_limits.m_message_size_limit.asInteger();
    const auto queueLimits = output.m_queue_limits;

    input.m_action = "set";
    input.m_server_limits = output.m_server_limits;
    input.m_server_limits.m_message_size_limit = 2048;
    input.m_queue_limits = queueLimits;
    CLimitsControlResponse setOutput;
    m_controlService->LimitsControl(input, setOutput, &authentication);
    verifyResult(setOutput.m_result);

    input.m_action = "get";
    input.m_server_limits.clear();
    input.m_queue_limits.clear();
    m_controlService->LimitsControl(input, output, &authentication);
    verifyResult(output.m_result);
    ASSERT_FALSE(output.m_server_limits.m_message_size_limit.isNull());
    EXPECT_EQ(2048, output.m_server_limits.m_message_size_limit.asInteger())
        << "the Server Limits response did not return the saved message_size_limit";

    // Put the shared fixture back as it was.
    input.m_action = "set";
    input.m_server_limits = output.m_server_limits;
    input.m_server_limits.m_message_size_limit = original;
    input.m_queue_limits = queueLimits;
    CLimitsControlResponse restoreOutput;
    m_controlService->LimitsControl(input, restoreOutput, &authentication);
    verifyResult(restoreOutput.m_result);
}

TEST_F(XMQ_ControlServiceTests, limitsControlRefreshesTheBehaviourPolicyFallback)
{
    HttpAuthentication authentication("bearer " + Login("admin", "admin"));
    auto liveServer = server();
    ASSERT_TRUE(liveServer);

    // An enabled managed publish_rate row would override server_limits; set it aside for this
    // test and restore it afterwards.
    std::optional<BehaviourPolicyStore::Row> managedRate;
    if (const auto pool = liveServer->getSettings()->accountsPool())
    {
        BehaviourPolicyStore store(pool);
        store.createSchema();
        managedRate = store.findEnabled(BehaviourPolicyStore::Kind::PublishRate);
        if (managedRate.has_value())
        {
            store.setEnabled(managedRate->m_id, false);
            liveServer->reloadBehaviourPolicies();
        }
    }

    CLimitsControl getInput;
    CLimitsControlResponse current;
    getInput.m_action = "get";
    m_controlService->LimitsControl(getInput, current, &authentication);
    verifyResult(current.m_result);
    const auto originalLimit = current.m_server_limits.m_publish_rate_limit;
    const auto originalAction = current.m_server_limits.m_publish_rate_action;
    const auto queueLimits = current.m_queue_limits;

    CLimitsControl setInput;
    setInput.m_action = "set";
    setInput.m_server_limits = current.m_server_limits;
    setInput.m_server_limits.m_publish_rate_limit = 17;
    setInput.m_server_limits.m_publish_rate_action = "silent";
    setInput.m_queue_limits = queueLimits;
    CLimitsControlResponse setOutput;
    m_controlService->LimitsControl(setInput, setOutput, &authentication);
    verifyResult(setOutput.m_result);

    // No restart and no explicit reload: the snapshot the publish path reads already carries
    // the server_limits values the screen just saved.
    auto snapshot = liveServer->behaviourPolicies();
    ASSERT_TRUE(snapshot);
    EXPECT_EQ(17, snapshot->m_publishRateLimit);
    EXPECT_EQ(BehaviourPolicies::RateAction::Silent, snapshot->m_publishRateAction);

    // Put the shared fixture back as it was.
    CLimitsControl restoreInput;
    restoreInput.m_action = "set";
    restoreInput.m_server_limits = current.m_server_limits;
    restoreInput.m_server_limits.m_publish_rate_limit = originalLimit;
    restoreInput.m_server_limits.m_publish_rate_action = originalAction;
    restoreInput.m_queue_limits = queueLimits;
    CLimitsControlResponse restoreOutput;
    m_controlService->LimitsControl(restoreInput, restoreOutput, &authentication);
    verifyResult(restoreOutput.m_result);

    if (managedRate.has_value())
    {
        if (const auto pool = liveServer->getSettings()->accountsPool())
        {
            BehaviourPolicyStore store(pool);
            store.setEnabled(managedRate->m_id, true);
            liveServer->reloadBehaviourPolicies();
        }
    }
}

TEST_F(XMQ_ControlServiceTests, serviceControl)
{
    string token;
    EXPECT_NO_THROW({ token = Login("admin", "admin"); });
    EXPECT_FALSE(token.empty());
    HttpAuthentication authentication("bearer " + token);

    CServiceControl         input;
    CServiceControlResponse output;

    input.m_action = "get";
    m_controlService->ServiceControl(input, output, &authentication);
    verifyResult(output.m_result);
}

TEST_F(XMQ_ControlServiceTests, getSubscriptions)
{
    string token;
    EXPECT_NO_THROW({ token = Login("admin", "admin"); });
    EXPECT_FALSE(token.empty());
    HttpAuthentication authentication("bearer " + token);

    CGetSubscriptions         input;
    CGetSubscriptionsResponse output;
    m_controlService->GetSubscriptions(input, output, &authentication);
    verifyResult(output.m_result);
    // Content depends on the server state; at least ensure the call succeeds.
}

TEST_F(XMQ_ControlServiceTests, getClientSessions)
{
    string token;
    EXPECT_NO_THROW({ token = Login("admin", "admin"); });
    EXPECT_FALSE(token.empty());
    HttpAuthentication authentication("bearer " + token);

    const auto manager = server()->getClientSessionManager();
    const auto addSession = [&](const string& id, const bool clean) {
        auto parameters = make_shared<ConnectMessageParameters>();
        parameters->setClientId(id);
        parameters->m_cleanSession = clean;
        auto session = ClientSession::factory(server().get(), parameters);
        manager->add(session);
        return session;
    };
    const auto first = addSession("sessions-test-one", false);
    const auto second = addSession("sessions-test-two", true);
    const auto outside = addSession("other-sessions-test-one", false);

    CGetClientSessions input;
    input.m_prefix = "sessions-test-";
    input.m_limit = 1;
    CGetClientSessionsResponse output;
    m_controlService->GetClientSessions(input, output, &authentication);
    verifyResult(output.m_result);
    ASSERT_EQ(output.m_client_sessions.size(), 1U);
    EXPECT_EQ(output.m_client_sessions[0].m_client_id.asString(), "sessions-test-one");
    EXPECT_TRUE(output.m_has_more.asBool());
    EXPECT_EQ(output.m_client_sessions[0].m_queued_messages.asInteger(), 0);
    EXPECT_EQ(output.m_client_sessions[0].m_subscription_count.asInteger(), 0);
    EXPECT_FALSE(output.m_client_sessions[0].m_online.asBool());

    input.m_limit = 2;
    output = CGetClientSessionsResponse();
    m_controlService->GetClientSessions(input, output, &authentication);
    verifyResult(output.m_result);
    EXPECT_EQ(output.m_client_sessions.size(), 2U);
    EXPECT_FALSE(output.m_has_more.asBool());
    EXPECT_EQ(output.m_client_sessions[0].m_client_id.asString(), "sessions-test-one");
    EXPECT_EQ(output.m_client_sessions[1].m_client_id.asString(), "sessions-test-two");
    for (const auto& session: output.m_client_sessions)
    {
        EXPECT_EQ(session.m_persistent.asBool(), session.m_client_id.asString() == "sessions-test-one");
    }

    input.m_limit = 501;
    output = CGetClientSessionsResponse();
    m_controlService->GetClientSessions(input, output, &authentication);
    EXPECT_FALSE(output.m_result.m_success.asBool());

    input.m_limit = 10;
    input.m_prefix = "sessions-test-(";
    output = CGetClientSessionsResponse();
    m_controlService->GetClientSessions(input, output, &authentication);
    verifyResult(output.m_result);
    EXPECT_TRUE(output.m_client_sessions.empty());
    EXPECT_FALSE(output.m_has_more.asBool());

    manager->remove(first);
    manager->remove(second);
    manager->remove(outside);
}


namespace {

/**
 * @brief Puts this suite's accounts into a database of their own, so groups can be exercised.
 *
 * The suite builds its configuration from a buffer rather than a file, and a configuration that
 * came from nowhere has nowhere to put a default database - so these tests have to say where.
 * The accounts move across first: adopting an empty database would take them away, and the login
 * every one of these tests starts with would go with them.
 */
filesystem::path giveTheAccountsADatabase(const std::shared_ptr<Settings>& settings)
{
    // Unique per call: the previous test's store still holds its database open (see
    // ConfigurationFileTests::testDirectory), and on Windows removing an open file throws
    // where deleting it under a live process is a no-op everywhere else.
    static unsigned long long counter = 0;
    const auto file =
        filesystem::temp_directory_path() / format("xmq_control_groups_{}_{}.db", getpid(), ++counter);
    error_code ignored;
    filesystem::remove(file, ignored);

    auto store = make_shared<UserStore>(
        make_shared<DatabaseConnectionPool>(DirectoryNames::sqliteUri(file), 2));
    store->createSchema();

    for (const auto& user: settings->userManager().getUsers(".*", false))
    {
        store->addUser({.m_username = user.m_username.asString(),
                        .m_password = user.m_password.asString(),
                        .m_enabled = user.m_is_enabled.asBool()});
    }

    settings->userManager().useStore(store);

    // Being an administrator is a membership now, so the account this suite signs in as has to be
    // in the group - it was a field on the account before, and the accounts were copied above.
    const auto [defaultGroup, administratorsGroup] = store->createStandardGroups();
    if (const auto administrator = store->findUser("admin"))
    {
        store->addUserToGroup(administrator->m_id, defaultGroup);
        store->addUserToGroup(administrator->m_id, administratorsGroup);
    }
    return file;
}

} // namespace

// Asked before anyone has signed in, by a page deciding whether to offer a sign-in form. A server
// that has never been set up has an administrator with no password and no other way in, so the
// form would have to be explained rather than used.
TEST_F(XMQ_ControlServiceTests, setupStateAnswersWithoutASignIn)
{
    CSetupState         input;
    CSetupStateResponse output;

    // No authentication of any kind, which is the whole point of this operation.
    m_controlService->SetupState(input, output, nullptr);
    verifyResult(output.m_result);

    // This suite's administrator has a password, so there is nothing to set up.
    EXPECT_FALSE(output.m_setup_required.asBool())
        << "a server whose administrator has a password asked to be set up";

    // And with the password taken away it says so - the state a fresh installation is in.
    //
    // Put back by a destructor rather than at the end of the test: every other test in this suite
    // begins by signing in as this account, and leaving it without a password would fail all of
    // them for a reason that has nothing to do with what they measure.
    struct RestoreThePassword
    {
        UserManager& m_users;
        CUser        m_administrator {m_users.findUser("admin")};

        explicit RestoreThePassword(UserManager& users)
            : m_users(users)
        {}

        ~RestoreThePassword()
        {
            m_users.modifyUser(m_administrator);
        }
    };

    RestoreThePassword restore {server()->getSettings()->userManager()};

    CUser withoutAPassword(restore.m_administrator);
    withoutAPassword.m_password = "";
    server()->getSettings()->userManager().modifyUser(withoutAPassword);

    m_controlService->SetupState(input, output, nullptr);
    verifyResult(output.m_result);
    EXPECT_TRUE(output.m_setup_required.asBool())
        << "an administrator with no password did not ask to be set up";
}

// Groups and membership, as the users screen will use them: the screen shows an account with its
// groups and sends both back together.
TEST_F(XMQ_ControlServiceTests, groupsAndMembershipThroughTheInterface)
{
    giveTheAccountsADatabase(server()->getSettings());

    string token;
    ASSERT_NO_THROW({ token = Login("admin", "admin"); });
    HttpAuthentication authentication("bearer " + token);

    const auto makeGroup = [&](const String& name)
    {
        CUserGroupControl         input;
        CUserGroupControlResponse output;
        input.m_action = "add";
        input.m_group.m_name = name;
        m_controlService->UserGroupControl(input, output, &authentication);
        verifyResult(output.m_result);
    };

    const auto listGroups = [&]
    {
        CUserGroupControl         input;
        CUserGroupControlResponse output;
        input.m_action = "list";
        m_controlService->UserGroupControl(input, output, &authentication);
        verifyResult(output.m_result);

        Strings names;
        for (const auto& group: output.m_list)
        {
            names.push_back(String(group.m_name.asString()));
        }
        return names;
    };

    const auto groupsOfUser = [&](const String& username)
    {
        CUserControl         input;
        CUserControlResponse output;
        input.m_action = "list";
        m_controlService->UserControl(input, output, &authentication);
        verifyResult(output.m_result);

        Strings names;
        for (const auto& listed: output.m_list)
        {
            if (String(listed.m_username.asString()) == username)
            {
                for (const auto& group: listed.m_groups)
                {
                    names.push_back(String(group.asString()));
                }
            }
        }
        return names;
    };

    makeGroup("operators");
    makeGroup("auditors");

    const auto groups = listGroups();
    EXPECT_NE(groups.end(), ranges::find(groups, "operators"));
    EXPECT_NE(groups.end(), ranges::find(groups, "auditors"));

    // An account arrives with its whole membership, and that is what it ends up with.
    CUserControl         addUser;
    CUserControlResponse addResponse;
    addUser.m_action = "add";
    addUser.m_user.m_username = "grouped-user";
    addUser.m_user.m_password = "Some-Password1";
    WSString groupName;
    groupName = "operators";
    addUser.m_user.m_groups.push_back(groupName);
    m_controlService->UserControl(addUser, addResponse, &authentication);
    verifyResult(addResponse.m_result);

    EXPECT_EQ(Strings {"operators"}, groupsOfUser("grouped-user"));

    // Saving it again with both groups adds the second and keeps the first: the screen sends the
    // whole membership every time and does not work out what changed.
    CUserControl         modifyUser;
    CUserControlResponse modifyResponse;
    modifyUser.m_action = "modify";
    modifyUser.m_user.m_username = "grouped-user";
    modifyUser.m_user.m_password = "*****";
    for (const auto* name: {"operators", "auditors"})
    {
        WSString entry;
        entry = name;
        modifyUser.m_user.m_groups.push_back(entry);
    }
    m_controlService->UserControl(modifyUser, modifyResponse, &authentication);
    verifyResult(modifyResponse.m_result);

    const auto both = groupsOfUser("grouped-user");
    EXPECT_EQ(2U, both.size()) << both.join(", ");

    // Removing a group takes the membership of it with it, and leaves the account alone.
    CUserGroupControl         removeGroup;
    CUserGroupControlResponse removeResponse;
    removeGroup.m_action = "remove";
    removeGroup.m_group.m_name = "auditors";
    m_controlService->UserGroupControl(removeGroup, removeResponse, &authentication);
    verifyResult(removeResponse.m_result);

    EXPECT_EQ(Strings {"operators"}, groupsOfUser("grouped-user"))
        << "removing a group did not take its memberships with it";
}

// A group that is not there is named as an error rather than created, or a name typed wrongly on
// the screen would quietly become a group of its own.
TEST_F(XMQ_ControlServiceTests, anUnknownGroupIsRefusedRatherThanCreated)
{
    giveTheAccountsADatabase(server()->getSettings());

    string token;
    ASSERT_NO_THROW({ token = Login("admin", "admin"); });
    HttpAuthentication authentication("bearer " + token);

    CUserControl         input;
    CUserControlResponse output;
    input.m_action = "add";
    input.m_user.m_username = "hopeful-user";
    input.m_user.m_password = "Some-Password1";
    WSString mistyped;
    mistyped = "operatrs";
    input.m_user.m_groups.push_back(mistyped);
    m_controlService->UserControl(input, output, &authentication);

    EXPECT_FALSE(output.m_result.m_success.asBool())
        << "an account was saved into a group nobody created";
    EXPECT_NE(String::npos, String(output.m_result.m_description.asString()).find("operatrs"))
        << "the answer does not say which group was not found";
    EXPECT_FALSE(server()->getSettings()->userManager().hasUser("hopeful-user"))
        << "a refused add left the account in memory";
    EXPECT_FALSE(server()->getSettings()->userManager().store()->findUser("hopeful-user"))
        << "a refused add left the account in the database";
}

// A rejected save must leave the account and its existing membership exactly as they were, not
// only keep the bad request out of the group.
TEST_F(XMQ_ControlServiceTests, aFailedModifyWithAnUnknownGroupLeavesTheAccountUnchanged)
{
    giveTheAccountsADatabase(server()->getSettings());

    string token;
    ASSERT_NO_THROW({ token = Login("admin", "admin"); });
    HttpAuthentication authentication("bearer " + token);

    CUserGroupControl         groupRequest;
    CUserGroupControlResponse groupReply;
    groupRequest.m_action = "add";
    groupRequest.m_group.m_name = "operators";
    m_controlService->UserGroupControl(groupRequest, groupReply, &authentication);
    verifyResult(groupReply.m_result);

    CUserControl         createRequest;
    CUserControlResponse createReply;
    createRequest.m_action = "add";
    createRequest.m_user.m_username = "atomic-user";
    createRequest.m_user.m_password = "Some-Password1";
    createRequest.m_user.m_is_enabled = true;
    WSString operators;
    operators = "operators";
    createRequest.m_user.m_groups.push_back(operators);
    m_controlService->UserControl(createRequest, createReply, &authentication);
    verifyResult(createReply.m_result);

    auto& users = server()->getSettings()->userManager();
    const auto before = users.findUser("atomic-user");

    CUserControl         modifyRequest;
    CUserControlResponse modifyReply;
    modifyRequest.m_action = "modify";
    modifyRequest.m_user = before;
    modifyRequest.m_user.m_password = "Other-Password2";
    modifyRequest.m_user.m_is_enabled = false;
    WSString missing;
    missing = "missing-group";
    modifyRequest.m_user.m_groups.push_back(missing);
    m_controlService->UserControl(modifyRequest, modifyReply, &authentication);

    EXPECT_FALSE(modifyReply.m_result.m_success.asBool())
        << "a modify naming an unknown group was accepted";
    const auto after = users.findUser("atomic-user");
    EXPECT_EQ(before.m_password.asString(), after.m_password.asString())
        << "a rejected modify changed the password";
    EXPECT_TRUE(after.m_is_enabled.asBool()) << "a rejected modify disabled the account";
    EXPECT_EQ((Strings {"operators"}), users.groupsOf("atomic-user"))
        << "a rejected modify changed the membership";
}

// The account save and its membership saves are one database transaction: an error from the
// membership write rolls the account change back instead of leaving half the request applied.
TEST_F(XMQ_ControlServiceTests, aMembershipFailureRollsBackTheAccountWrite)
{
    const auto databaseFile = giveTheAccountsADatabase(server()->getSettings());

    string token;
    ASSERT_NO_THROW({ token = Login("admin", "admin"); });
    HttpAuthentication authentication("bearer " + token);

    CUserGroupControl         groupRequest;
    CUserGroupControlResponse groupReply;
    groupRequest.m_action = "add";
    groupRequest.m_group.m_name = "operators";
    m_controlService->UserGroupControl(groupRequest, groupReply, &authentication);
    verifyResult(groupReply.m_result);

    CUserControl         createRequest;
    CUserControlResponse createReply;
    createRequest.m_action = "add";
    createRequest.m_user.m_username = "kept-user";
    createRequest.m_user.m_password = "Some-Password1";
    createRequest.m_user.m_is_enabled = true;
    WSString operators;
    operators = "operators";
    createRequest.m_user.m_groups.push_back(operators);
    m_controlService->UserControl(createRequest, createReply, &authentication);
    verifyResult(createReply.m_result);

    auto& users = server()->getSettings()->userManager();
    const auto before = users.findUser("kept-user");

    DatabaseConnectionPool  pool(DirectoryNames::sqliteUri(databaseFile), 1);
    AutoDatabaseConnection connection(pool);
    // The server keeps this test's store after the test, so a surviving trigger would make every
    // later account write in the suite fail. Drop it even when an assertion aborts the body.
    struct TriggerCleanup
    {
        AutoDatabaseConnection& connection;

        ~TriggerCleanup()
        {
            try
            {
                Query drop(connection.connection(), "DROP TRIGGER IF EXISTS fail_membership");
                drop.exec();
            }
            catch (const std::exception&)
            {
            }
        }
    } cleanup {connection};
    Query trigger(connection.connection(),
                  "CREATE TRIGGER fail_membership BEFORE INSERT ON xmq_user_to_user_group "
                  "BEGIN SELECT RAISE(ABORT, 'injected membership failure'); END");
    trigger.exec();

    CUserControl         addRequest;
    CUserControlResponse addReply;
    addRequest.m_action = "add";
    addRequest.m_user.m_username = "rolled-back-user";
    addRequest.m_user.m_password = "Some-Password1";
    addRequest.m_user.m_is_enabled = true;
    addRequest.m_user.m_groups.push_back(operators);
    m_controlService->UserControl(addRequest, addReply, &authentication);
    EXPECT_FALSE(addReply.m_result.m_success.asBool());
    EXPECT_FALSE(users.hasUser("rolled-back-user")) << "a rolled-back add remained in memory";
    EXPECT_FALSE(users.store()->findUser("rolled-back-user"))
        << "a rolled-back add left its account row in the database";

    CUserControl         modifyRequest;
    CUserControlResponse modifyReply;
    modifyRequest.m_action = "modify";
    modifyRequest.m_user = before;
    modifyRequest.m_user.m_password = "Other-Password2";
    modifyRequest.m_user.m_groups.push_back(operators);
    m_controlService->UserControl(modifyRequest, modifyReply, &authentication);
    EXPECT_FALSE(modifyReply.m_result.m_success.asBool());
    const auto after = users.findUser("kept-user");
    EXPECT_EQ(before.m_password.asString(), after.m_password.asString())
        << "a rolled-back membership write left the changed password";
    EXPECT_EQ((Strings {"operators"}), users.groupsOf("kept-user"))
        << "a rolled-back membership write left the membership cleared";
}


// A broker nobody can administer cannot be undone from the interface - the only way back is the
// setup path, and only while the administrator has no password. So the last enabled administrator
// is held in place, by whichever of the four routes leads there.
TEST_F(XMQ_ControlServiceTests, theLastAdministratorCannotBeRemovedDisabledOrMovedOut)
{
    giveTheAccountsADatabase(server()->getSettings());
    auto& users = server()->getSettings()->userManager();

    ASSERT_TRUE(users.isAdministrator("admin")) << "the suite's administrator is not one";

    CUser administrator = users.findUser("admin");

    // Deleted.
    EXPECT_THROW(users.removeUser(administrator), Exception)
        << "the only administrator was deleted";

    // Disabled.
    CUser disabled(administrator);
    disabled.m_is_enabled = false;
    EXPECT_THROW(users.modifyUser(disabled), Exception)
        << "the only administrator was disabled";

    // Taken out of the group.
    EXPECT_THROW(users.setGroupsOf("admin", Strings {"Default"}), Exception)
        << "the only administrator was moved out of Administrators";

    // And the group itself, which empties it in one step.
    EXPECT_THROW(users.removeGroup("Administrators"), Exception)
        << "the group holding the only administrator was removed";

    EXPECT_TRUE(users.isAdministrator("admin")) << "the account did not survive the attempts";
}

// The rule is about the last one standing, not about a particular name: with somebody else able to
// administer, every account can be removed, disabled or moved - including the one called admin.
TEST_F(XMQ_ControlServiceTests, anAdministratorCanBeRemovedWhileAnotherRemains)
{
    giveTheAccountsADatabase(server()->getSettings());
    auto& users = server()->getSettings()->userManager();

    CUser second;
    second.m_username = "second-administrator";
    second.m_password = "Another-Pass1";
    second.m_is_enabled = true;
    users.addUser(second);
    users.setGroupsOf("second-administrator", Strings {"Default", "Administrators"});
    ASSERT_TRUE(users.isAdministrator("second-administrator"));

    // Now the stock account is no longer the only one, so it may go.
    const CUser administrator = users.findUser("admin");
    EXPECT_NO_THROW(users.setGroupsOf("admin", Strings {"Default"}))
        << "an administrator was held in place while another one existed";
    EXPECT_FALSE(users.isAdministrator("admin"));

    // Put back, since every other test in this suite signs in as it.
    users.setGroupsOf("admin", Strings {"Default", "Administrators"});
    users.setGroupsOf("second-administrator", Strings {"Default"});
    users.removeUser(users.findUser("second-administrator"));
}

TEST_F(XMQ_ControlServiceTests, permissionsControlListsAddsTestsAndRemoves)
{
    giveTheAccountsADatabase(server()->getSettings());

    string token;
    ASSERT_NO_THROW({ token = Login("admin", "admin"); });
    HttpAuthentication authentication("bearer " + token);

    CPermissionsControl         input;
    CPermissionsControlResponse output;

    // A group of its own per run: the accounts database outlives a failed run, and a test that
    // counts its own rules must not inherit somebody else's.
    const String suffix = to_string(::getpid());
    const String group = "user:test-permissions-" + suffix;
    const String username = "test-permissions-" + suffix;

    const auto add = [&](const String& action, const bool deny, const String& filter)
    {
        input.m_action = "add";
        input.m_rule.m_group = group;
        input.m_rule.m_action = action;
        input.m_rule.m_deny = deny;
        input.m_rule.m_filter = filter;
        m_controlService->PermissionsControl(input, output, &authentication);
        verifyResult(output.m_result);
    };

    // The deny comes first: order is the policy now, so an allow covering the secret ahead of it
    // would win.
    add("publish", true, "sensors/secret/#");
    add("publish", false, "sensors/#");

    // The list is canonical and reading it back does not duplicate anything.
    input.m_action = "list";
    m_controlService->PermissionsControl(input, output, &authentication);
    verifyResult(output.m_result);
    size_t ownRules = 0;
    for (const auto& rule: output.m_rules)
    {
        ownRules += rule.m_group.asString() == group ? 1 : 0;
    }
    EXPECT_EQ(2U, ownRules);

    const auto test = [&](const String& topic)
    {
        input.m_action = "test";
        input.m_username = username;
        input.m_topic = topic;
        input.m_acl_action = "publish";
        m_controlService->PermissionsControl(input, output, &authentication);
        verifyResult(output.m_result);
        return String(output.m_decision.asString());
    };

    EXPECT_EQ("allow", test("sensors/temp"));
    EXPECT_EQ("deny", test("sensors/secret/key"));
    // The rules know this client, so a topic none of them covers is denied: Mosquitto's default.
    EXPECT_EQ("deny", test("somewhere/else"));

    // Remove both, so the shared accounts database is left as it was found.
    input.m_action = "list";
    m_controlService->PermissionsControl(input, output, &authentication);
    for (const auto& rule: output.m_rules)
    {
        if (rule.m_group.asString() != group)
        {
            continue;
        }
        CPermissionsControl         remove;
        CPermissionsControlResponse removed;
        remove.m_action = "remove";
        remove.m_rule_id = rule.m_id.asInteger();
        m_controlService->PermissionsControl(remove, removed, &authentication);
        verifyResult(removed.m_result);
    }
}


TEST_F(XMQ_ControlServiceTests, permissionsImportPlansAppliesAndRefusesConflicts)
{
    giveTheAccountsADatabase(server()->getSettings());

    string token;
    ASSERT_NO_THROW({ token = Login("admin", "admin"); });
    HttpAuthentication authentication("bearer " + token);

    const String suffix = to_string(::getpid());
    const String group = "user:import-" + suffix;
    const String username = "import-" + suffix;
    const auto   acl = "user " + string(username.c_str()) + "\ntopic readwrite sensors/#\n";
    const auto   denied = "user " + string(username.c_str()) + "\ntopic deny sensors/secret/#\n";

    CPermissionsControl         input;
    CPermissionsControlResponse output;

    const auto run = [&](const String& action, const String& content, const String& resolution = "")
    {
        input.m_action = action;
        input.m_format = "acl";
        input.m_content = content;
        input.m_resolution = resolution;
        m_controlService->PermissionsControl(input, output, &authentication);
        return output.m_result.m_success.asBool();
    };

    ASSERT_TRUE(run("import-plan", acl.c_str()));
    EXPECT_EQ(2, output.m_new_count.asInteger()) << "readwrite is a publish and a subscribe rule";
    EXPECT_FALSE(output.m_plan.asString().empty());

    ASSERT_TRUE(run("import-apply", acl.c_str()));
    ASSERT_TRUE(run("import-plan", acl.c_str()));
    EXPECT_EQ(0, output.m_new_count.asInteger());
    EXPECT_EQ(2, output.m_unchanged_count.asInteger()) << "a second import must not duplicate";

    // A deny on a topic the existing allow covers is a conflict. Applying without a decision fails.
    ASSERT_TRUE(run("import-plan", denied.c_str()));
    EXPECT_GE(output.m_conflict_count.asInteger(), 1);
    EXPECT_FALSE(run("import-apply", denied.c_str())) << "a conflict was applied without a decision";

    // Choosing the imported rule replaces the conflicting allow.
    ASSERT_TRUE(run("import-apply", denied.c_str(), "imported"));
    ASSERT_TRUE(run("import-plan", denied.c_str()));
    EXPECT_EQ(0, output.m_conflict_count.asInteger()) << "the conflicting allow is gone";

    // Leave the shared accounts database as it was found. An apply that carries rules turns the
    // broker under ACL control - default deny - and this suite's server keeps that database for
    // every test that follows: without this the next test's own subscriptions are refused
    // (countStateCountsSubscriptionRecordsPerClientAndFilter failed exactly that way).
    server()->getSettings()->userManager().store()->setDefaultDeny(false);
    input.m_action = "list";
    m_controlService->PermissionsControl(input, output, &authentication);
    for (const auto& rule: output.m_rules)
    {
        if (rule.m_group.asString() != group)
        {
            continue;
        }
        CPermissionsControl         remove;
        CPermissionsControlResponse removed;
        remove.m_action = "remove";
        remove.m_rule_id = rule.m_id.asInteger();
        m_controlService->PermissionsControl(remove, removed, &authentication);
    }
}


TEST_F(XMQ_ControlServiceTests, permissionsRejectInvalidTopicFilters)
{
    giveTheAccountsADatabase(server()->getSettings());

    string token;
    ASSERT_NO_THROW({ token = Login("admin", "admin"); });
    HttpAuthentication authentication("bearer " + token);

    CPermissionsControl         input;
    CPermissionsControlResponse output;
    const String group = "user:filter-" + to_string(::getpid());

    const auto add = [&](const String& filter)
    {
        input.m_action = "add";
        input.m_rule.m_group = group;
        input.m_rule.m_action = "subscribe";
        input.m_rule.m_deny = false;
        input.m_rule.m_filter = filter;
        output.m_result.m_success = false;
        m_controlService->PermissionsControl(input, output, &authentication);
        return output.m_result.m_success.asBool();
    };

    EXPECT_FALSE(add("//s/#")) << "an empty level is refused as a typo";
    EXPECT_FALSE(add("s//temp")) << "an empty level is refused in the middle too";
    EXPECT_FALSE(add("s/")) << "a trailing empty level is refused";
    EXPECT_FALSE(add("s/##")) << "# is a whole level and the last one";
    EXPECT_FALSE(add("s/+x")) << "+ is a whole level";
    EXPECT_TRUE(add("s/+/temp")) << "+ as a whole level is valid";
    EXPECT_TRUE(add("s/#")) << "# as the last whole level is valid";

    // Leave the shared accounts database as it was found.
    input.m_action = "list";
    m_controlService->PermissionsControl(input, output, &authentication);
    for (const auto& rule: output.m_rules)
    {
        if (rule.m_group.asString() != group)
        {
            continue;
        }
        CPermissionsControl         remove;
        CPermissionsControlResponse removed;
        remove.m_action = "remove";
        remove.m_rule_id = rule.m_id.asInteger();
        m_controlService->PermissionsControl(remove, removed, &authentication);
    }
}


TEST_F(XMQ_ControlServiceTests, permissionsPatternRulesUseTheClientId)
{
    giveTheAccountsADatabase(server()->getSettings());

    string token;
    ASSERT_NO_THROW({ token = Login("admin", "admin"); });
    HttpAuthentication authentication("bearer " + token);

    CPermissionsControl         input;
    CPermissionsControlResponse output;

    input.m_action = "add";
    input.m_rule.m_group = "*";
    input.m_rule.m_action = "subscribe";
    input.m_rule.m_deny = false;
    input.m_rule.m_filter = "devices/%c/#";
    input.m_rule.m_pattern = true;
    input.m_rule.m_source = "mosquitto";
    m_controlService->PermissionsControl(input, output, &authentication);
    verifyResult(output.m_result);

    const auto test = [&](const String& clientId, const String& topic)
    {
        input.m_action = "test";
        input.m_username = "";
        input.m_client_id = clientId;
        input.m_topic = topic;
        input.m_acl_action = "subscribe";
        m_controlService->PermissionsControl(input, output, &authentication);
        verifyResult(output.m_result);
        return String(output.m_decision.asString());
    };

    EXPECT_EQ("allow", test("device-7", "devices/device-7/temp"));
    EXPECT_EQ("deny", test("device-8", "devices/device-7/temp"));
    EXPECT_EQ("deny", test("+", "devices/+/temp")) << "a wildcard client id cannot widen a pattern";

    // Leave the shared accounts database as it was found.
    input.m_action = "list";
    m_controlService->PermissionsControl(input, output, &authentication);
    for (const auto& rule: output.m_rules)
    {
        if (!rule.m_pattern.asBool())
        {
            continue;
        }
        CPermissionsControl         remove;
        CPermissionsControlResponse removed;
        remove.m_action = "remove";
        remove.m_rule_id = rule.m_id.asInteger();
        m_controlService->PermissionsControl(remove, removed, &authentication);
    }
}


TEST_F(XMQ_ControlServiceTests, userImportPlansAndAppliesMosquittoPasswords)
{
    giveTheAccountsADatabase(server()->getSettings());

    string token;
    ASSERT_NO_THROW({ token = Login("admin", "admin"); });
    HttpAuthentication authentication("bearer " + token);

    const String suffix = to_string(::getpid());
    const String hashedUser = "mosq-hashed-" + suffix;
    const String plainUser = "mosq-plain-" + suffix;
    const String oldUser = "mosq-old-" + suffix;

    const string content =
        string(hashedUser.c_str()) +
        ":$7$1000$h0tqVxBwkB9rKAXukTtffzdbBQtNy1q5FBTDwSW4hucfjpqunBbxW10NVnRk7Cfh0lQndnOv2+k4wJavgz1JNw=="
        "$02ujkUXlKkJGFzlQHNjUgXwG3XRB1mr3vs8NX5teGCJGbN4hdgSpHNHuj47j8r5SHXsO7GeHpmkpPNhLraVVcQ==\n" +
        string(plainUser.c_str()) + ":Secret12!\n" +
        string(oldUser.c_str()) +
        ":$6$vZY4TS+/HBxHw38S$vvjVFECzb8dyuu/mruD2QKTfdFn0WmKxbc+1TsdB0L8EdHk3v9JRmfjHd56+VaTnUcSZOZ/hzkdvWCtxlX7AUQ==\n";

    CUserControl         input;
    CUserControlResponse output;
    input.m_action = "import-plan";
    input.m_content = content.c_str();
    m_controlService->UserControl(input, output, &authentication);
    verifyResult(output.m_result);
    const int checkable = PasswordHash::supportsSha512Crypt() ? 1 : 0;
    EXPECT_EQ(2 + checkable, output.m_new_count.asInteger());
    EXPECT_EQ(1 - checkable, output.m_unsupported_count.asInteger());
    EXPECT_EQ(String::npos, output.m_plan.asString().find("$7$")) << "the plan leaked a verifier";
    EXPECT_EQ(String::npos, output.m_plan.asString().find("Secret12!")) << "the plan leaked a password";

    input.m_action = "import-apply";
    m_controlService->UserControl(input, output, &authentication);
    verifyResult(output.m_result);
    EXPECT_EQ(2 + checkable, output.m_new_count.asInteger());

    auto& users = server()->getSettings()->userManager();
    EXPECT_TRUE(PasswordHash::verify("password", users.findUser(hashedUser.c_str()).m_password.asString()));
    EXPECT_TRUE(PasswordHash::verify("Secret12!", users.findUser(plainUser.c_str()).m_password.asString()));

    // The first successful login replaces Mosquitto's verifier with this broker's own.
    EXPECT_TRUE(users.authenticate(hashedUser.c_str(), "password"));
    EXPECT_TRUE(users.findUser(hashedUser.c_str()).m_password.asString().starts_with("pbkdf2-sha256$"))
        << "the Mosquitto verifier was not rehashed at login";
    EXPECT_TRUE(PasswordHash::verify("password", users.findUser(hashedUser.c_str()).m_password.asString()));
    if (PasswordHash::supportsSha512Crypt())
    {
        EXPECT_FALSE(users.findUser(oldUser.c_str()).m_password.asString().empty());
    }
    else
    {
        EXPECT_THROW(users.findUser(oldUser.c_str()), Exception)
            << "an unsupported verifier must not become an account nobody can use";
    }

    // A second import recognises both accounts and adds no duplicate.
    input.m_action = "import-plan";
    m_controlService->UserControl(input, output, &authentication);
    verifyResult(output.m_result);
    EXPECT_EQ(0, output.m_new_count.asInteger());
    EXPECT_EQ(2 + checkable, output.m_existing_count.asInteger());

    // Leave the shared accounts database as it was found.
    for (const auto& name: {hashedUser, plainUser, oldUser})
    {
        try
        {
            users.removeUser(users.findUser(name.c_str()));
        }
        catch (const Exception&)
        {
        }
    }
}


TEST_F(XMQ_ControlServiceTests, permissionsPolicyAndTheImportTurnOnDefaultDeny)
{
    giveTheAccountsADatabase(server()->getSettings());

    string token;
    ASSERT_NO_THROW({ token = Login("admin", "admin"); });
    HttpAuthentication authentication("bearer " + token);

    CPermissionsControl         input;
    CPermissionsControlResponse output;

    const auto policy = [&](const bool deny)
    {
        input.m_action = "set-policy";
        input.m_default_deny = deny;
        m_controlService->PermissionsControl(input, output, &authentication);
        verifyResult(output.m_result);
        return output.m_default_deny.asBool();
    };

    EXPECT_TRUE(policy(true));
    EXPECT_TRUE(output.m_default_deny.asBool());

    input.m_action = "test";
    input.m_username = "nobody-" + to_string(::getpid());
    input.m_topic = "some/topic";
    input.m_acl_action = "publish";
    m_controlService->PermissionsControl(input, output, &authentication);
    verifyResult(output.m_result);
    EXPECT_EQ("deny", output.m_decision.asString())
        << "default deny covers a client the rules do not know";

    EXPECT_FALSE(policy(false));

    // An empty ACL changes nothing: opening or locking the broker on no evidence is worse than
    // leaving the current answer alone.
    input.m_action = "import-apply";
    input.m_format = "acl";
    input.m_content = "# nothing here\n";
    input.m_resolution = "reject";
    m_controlService->PermissionsControl(input, output, &authentication);
    verifyResult(output.m_result);
    EXPECT_FALSE(output.m_default_deny.asBool());

    // A file with a rule is a broker under ACL control.
    const String group = "user:policy-" + to_string(::getpid());
    const auto   acl = "user " + string(group.c_str()) + "\ntopic read sensors/#\n";
    input.m_content = acl.c_str();
    m_controlService->PermissionsControl(input, output, &authentication);
    verifyResult(output.m_result);
    EXPECT_TRUE(output.m_default_deny.asBool());

    // Leave the shared accounts database as it was found.
    EXPECT_FALSE(policy(false));
    input.m_action = "list";
    m_controlService->PermissionsControl(input, output, &authentication);
    for (const auto& rule: output.m_rules)
    {
        if (rule.m_group.asString() != group)
        {
            continue;
        }
        CPermissionsControl         remove;
        CPermissionsControlResponse removed;
        remove.m_action = "remove";
        remove.m_rule_id = rule.m_id.asInteger();
        m_controlService->PermissionsControl(remove, removed, &authentication);
    }
}


TEST_F(XMQ_ControlServiceTests, mosquittoImportAppliesAccountsAndRulesInOneTransaction)
{
    giveTheAccountsADatabase(server()->getSettings());

    string token;
    ASSERT_NO_THROW({ token = Login("admin", "admin"); });
    HttpAuthentication authentication("bearer " + token);

    const String suffix = to_string(::getpid());
    const String hashedUser = "atomic-hashed-" + suffix;
    const String plainUser = "atomic-plain-" + suffix;
    const String group = "user:atomic-rules-" + suffix;

    const string passwordContent =
        string(hashedUser.c_str()) +
        ":$7$1000$h0tqVxBwkB9rKAXukTtffzdbBQtNy1q5FBTDwSW4hucfjpqunBbxW10NVnRk7Cfh0lQndnOv2+k4wJavgz1JNw=="
        "$02ujkUXlKkJGFzlQHNjUgXwG3XRB1mr3vs8NX5teGCJGbN4hdgSpHNHuj47j8r5SHXsO7GeHpmkpPNhLraVVcQ==\n" +
        string(plainUser.c_str()) + ":Secret12!\n";
    const string aclContent = "user " + string(group.c_str()) + "\ntopic read sensors/#\n";

    CMosquittoImportControl         input;
    CMosquittoImportControlResponse output;
    input.m_action = "plan";
    input.m_password_content = passwordContent.c_str();
    input.m_acl_format = "acl";
    input.m_acl_content = aclContent.c_str();
    m_controlService->MosquittoImportControl(input, output, &authentication);
    verifyResult(output.m_result);
    EXPECT_EQ(2, output.m_new_accounts.asInteger());
    EXPECT_EQ(1, output.m_new_rules.asInteger());
    EXPECT_EQ(0, output.m_conflicts.asInteger());
    EXPECT_FALSE(output.m_default_deny.asBool());

    input.m_action = "apply";
    input.m_resolution = "reject";
    m_controlService->MosquittoImportControl(input, output, &authentication);
    verifyResult(output.m_result);
    EXPECT_EQ(2, output.m_new_accounts.asInteger());
    EXPECT_EQ(1, output.m_new_rules.asInteger());
    EXPECT_TRUE(output.m_default_deny.asBool());

    auto& users = server()->getSettings()->userManager();
    EXPECT_TRUE(PasswordHash::verify("password", users.findUser(hashedUser.c_str()).m_password.asString()));
    EXPECT_TRUE(PasswordHash::verify("Secret12!", users.findUser(plainUser.c_str()).m_password.asString()));
    EXPECT_EQ(String::npos, output.m_password_plan.asString().find("$7$"));
    EXPECT_EQ(String::npos, output.m_password_plan.asString().find("Secret12!"));

    // A conflict stops the whole apply: the account proposed beside it must not appear either.
    const String conflictUser = "atomic-conflict-" + suffix;
    const string conflictingPassword = string(conflictUser.c_str()) + ":Secret12!\n";
    const string conflictingAcl =
        "user atomic-conflict\ntopic read atomic/#\ntopic deny atomic/#\n";
    input.m_action = "apply";
    input.m_password_content = conflictingPassword.c_str();
    input.m_acl_content = conflictingAcl.c_str();
    m_controlService->MosquittoImportControl(input, output, &authentication);
    EXPECT_FALSE(output.m_result.m_success.asBool());
    EXPECT_THROW(users.findUser(conflictUser.c_str()), Exception)
        << "the account was written although the import was refused";

    // Leave the shared accounts database as it was found.
    for (const auto& name: {hashedUser, plainUser})
    {
        try
        {
            users.removeUser(users.findUser(name.c_str()));
        }
        catch (const Exception&)
        {
        }
    }
    const auto stored = server()->getSettings()->userManager().store();
    stored->setDefaultDeny(false);
    for (const auto& rule: stored->aclRules())
    {
        if (rule.m_groupName == group)
        {
            stored->removeAclRule(rule.m_id);
        }
    }
}


TEST_F(XMQ_ControlServiceTests, permissionsReplacePolicyKeepsTheOrderItIsGiven)
{
    giveTheAccountsADatabase(server()->getSettings());

    string token;
    ASSERT_NO_THROW({ token = Login("admin", "admin"); });
    HttpAuthentication authentication("bearer " + token);

    const String subject = "user:policy-order-" + to_string(::getpid());
    CPermissionsControl         input;
    CPermissionsControlResponse output;

    const auto replace = [&](const vector<pair<bool, String>>& entries)
    {
        input.m_action = "replace-policy";
        input.m_subject = subject;
        input.m_policy_rules.clear();
        for (const auto& [deny, filter]: entries)
        {
            CAclRule rule;
            rule.m_group = subject;
            rule.m_action = "subscribe";
            rule.m_deny = deny;
            rule.m_filter = filter;
            input.m_policy_rules.push_back(rule);
        }
        m_controlService->PermissionsControl(input, output, &authentication);
        return output.m_result.m_success.asBool();
    };

    const auto test = [&](const String& topic)
    {
        input.m_action = "test";
        input.m_username = "policy-order-" + to_string(::getpid());
        input.m_topic = topic;
        input.m_acl_action = "subscribe";
        m_controlService->PermissionsControl(input, output, &authentication);
        verifyResult(output.m_result);
        return String(output.m_decision.asString());
    };

    ASSERT_TRUE(replace({{false, "sensors/#"}, {true, "sensors/secret/#"}}));
    // The allow is first, so it covers the secret too: that is what first-match means.
    EXPECT_EQ("allow", test("sensors/secret/key"));

    ASSERT_TRUE(replace({{true, "sensors/secret/#"}, {false, "sensors/#"}}));
    EXPECT_EQ("deny", test("sensors/secret/key"));
    EXPECT_EQ("allow", test("sensors/temp"));

    // The list is the policy: emptying it removes the subject's rules.
    ASSERT_TRUE(replace({}));
    input.m_action = "list";
    m_controlService->PermissionsControl(input, output, &authentication);
    verifyResult(output.m_result);
    EXPECT_FALSE(ranges::any_of(output.m_rules, [&](const auto& rule)
                               { return rule.m_group.asString() == subject; }));

    // A repeated rule in one policy is refused rather than stored twice.
    EXPECT_FALSE(replace({{false, "sensors/#"}, {false, "sensors/#"}}));
}

namespace {

/**
 * @brief Ask for one count, and fail the test with the broker's own words when it refuses.
 */
int countState(ControlService& service, HttpAuthentication& authentication, const string& query)
{
    CCountState         input;
    CCountStateResponse output;
    input.m_query = query;
    service.CountState(input, output, &authentication);
    if (output.m_result.m_success.asBool() != true)
    {
        throw Exception(output.m_result.m_description.asString().c_str());
    }
    if (output.m_count.isNull())
    {
        throw Exception("the broker answered without a count");
    }
    return output.m_count.asInteger();
}

} // namespace

TEST_F(XMQ_ControlServiceTests, countStateCountsClientsAndAcceptsEveryCriterion)
{
    string token;
    ASSERT_NO_THROW(token = Login("admin", "admin"));
    HttpAuthentication authentication("bearer " + token);

    // One client that really connects, so its listener and connection state are the broker's and
    // not a test double's; one restored session that has neither, which is the other half of what
    // the criteria have to tell apart.
    const auto names = makeTestNames();
    const auto onlineId = "state-query-online-" + names.m_publisherClientId;
    const auto offlineId = "state-query-offline-" + names.m_publisherClientId;
    TestMqttClient client(logEngine(), onlineId, true);  // the connection is what is being counted

    const auto manager = server()->getClientSessionManager();
    auto       parameters = make_shared<ConnectMessageParameters>();
    parameters->setClientId(offlineId);
    parameters->m_cleanSession = true;
    const auto offline = ClientSession::factory(server().get(), parameters);
    manager->add(offline);

    // Both ids share this prefix; the online and offline suffixes say which is which.
    const string prefix = "state-query-";

    EXPECT_EQ(countState(*m_controlService, authentication,
                         "SELECT COUNT(clients) WHERE client_id LIKE '" + prefix + "%'"),
              2);
    EXPECT_EQ(countState(*m_controlService, authentication,
                         "SELECT COUNT(clients) WHERE client_id = '" + onlineId + "' AND connected = true"),
              1);
    EXPECT_EQ(countState(*m_controlService, authentication,
                         "SELECT COUNT(clients) WHERE client_id = '" + offlineId + "' AND connected = false"),
              1);
    EXPECT_EQ(countState(*m_controlService, authentication,
                         "SELECT COUNT(clients) WHERE client_id LIKE '" + prefix + "%' AND clean_session = true"),
              2);

    // The listener is the connection's, so only the connected client has one. Both the key and
    // the bare port name it, which is what an operator writes.
    const auto port = to_string(TestTcpPortNumber);
    EXPECT_EQ(countState(*m_controlService, authentication,
                         "SELECT COUNT(clients) WHERE client_id LIKE '" + prefix +
                             "%' AND listener = 'tcp:" + port + "'"),
              1);
    EXPECT_EQ(countState(*m_controlService, authentication,
                         "SELECT COUNT(clients) WHERE client_id LIKE '" + prefix + "%' AND listener = '" + port + "'"),
              1);
    EXPECT_EQ(countState(*m_controlService, authentication,
                         "SELECT COUNT(clients) WHERE client_id LIKE '" + prefix + "%' AND queue_depth >= 0"),
              2);

    // A count of everything proves the walk reaches beyond the predicate: both records are in it.
    EXPECT_GE(countState(*m_controlService, authentication, "SELECT COUNT(clients)"), 2);

    manager->remove(offline);
}

TEST_F(XMQ_ControlServiceTests, countStateCountsSubscriptionRecordsPerClientAndFilter)
{
    string token;
    ASSERT_NO_THROW(token = Login("admin", "admin"));
    HttpAuthentication authentication("bearer " + token);

    const auto names = makeTestNames();
    const auto clientId = "state-query-sub-" + names.m_publisherClientId;
    const auto tree = "state-query/" + names.m_topicName;

    const auto client = make_shared<TestMqttClient>(logEngine(), clientId, true);
    Destination destination(client::MqttClient::getTopic(tree + "/#"), SubscriptionOptions(Qos::Qos0));
    ASSERT_TRUE(test::subscribeAndWait(client, destination));

    // An offline session holding its own filter, so the count is over records rather than over
    // connected clients.
    const auto subscriptionManager = server()->getSubscriptionManager();
    auto       parameters = make_shared<ConnectMessageParameters>();
    parameters->setClientId(clientId + "-offline");
    parameters->m_cleanSession = false;
    const auto offline = ClientSession::factory(server().get(), parameters);
    const auto* otherTopic = server()->getTopic(tree + "/restored");
    subscriptionManager->subscribe(otherTopic, offline, Qos::Qos0, 0, SubscriptionOptions());

    const auto count = [&](const string& query)
    {
        return countState(*m_controlService, authentication, query);
    };

    EXPECT_EQ(count("SELECT COUNT(subscriptions) WHERE filter = '" + tree + "/#'"), 1);
    EXPECT_EQ(count("SELECT COUNT(subscriptions) WHERE client_id = '" + clientId + "'"), 1);
    EXPECT_EQ(count("SELECT COUNT(subscriptions) WHERE client_id = '" + clientId + "-offline'"), 1);
    EXPECT_EQ(count("SELECT COUNT(subscriptions) WHERE filter LIKE '" + tree + "/%'"), 2);

    // The filter is compared as text, so a subscription to a subtree is not the same record as a
    // subscription to one topic in it - the reading the manual states.
    EXPECT_EQ(count("SELECT COUNT(subscriptions) WHERE filter = '" + tree + "/restored'"), 1);

    subscriptionManager->unsubscribe(otherTopic, offline.get());
}

TEST_F(XMQ_ControlServiceTests, countStateCountsConcreteTopicsAndNotFilters)
{
    string token;
    ASSERT_NO_THROW(token = Login("admin", "admin"));
    HttpAuthentication authentication("bearer " + token);

    const auto names = makeTestNames();
    const auto tree = "state-query-topics/" + names.m_topicName;

    // The server's own topic factory is where a topic is created, whether by a publish or by a
    // subscription; counting what it holds needs no client at all.
    const auto count = [&](const string& query)
    {
        return countState(*m_controlService, authentication, query);
    };

    const auto before = count("SELECT COUNT(topics) WHERE topic = '" + tree + "/#'");
    (void) server()->getTopic(tree + "/one");
    (void) server()->getTopic(tree + "/two");
    (void) server()->getTopic(tree + "/two/deep");
    EXPECT_EQ(count("SELECT COUNT(topics) WHERE topic = '" + tree + "/#'"), before + 3);
    EXPECT_EQ(count("SELECT COUNT(topics) WHERE topic = '" + tree + "/+'"), before + 2)
        << "'+' takes one level, so the deeper topic is not counted";
    EXPECT_EQ(count("SELECT COUNT(topics) WHERE topic = '" + tree + "/two/+'"), 1);

    // A subscription filter is cached by the same factory but is not a topic: asking for it by
    // name counts nothing, and it is not part of a bare count either.
    const auto* filter = server()->getTopic(tree + "/+/leaf");
    EXPECT_TRUE(filter->isWildcard());
    EXPECT_EQ(count("SELECT COUNT(topics) WHERE topic = '" + tree + "/+/leaf'"), 0);

    // The broker's own namespaces are outside the tree an operator counts.
    EXPECT_EQ(count("SELECT COUNT(topics) WHERE topic = '$SYS/#'"), 0);
    EXPECT_EQ(count("SELECT COUNT(topics) WHERE topic = '$cluster/#'"), 0);
}

TEST_F(XMQ_ControlServiceTests, countStateRefusesRowsAndWritesAndReportsAStoppedBroker)
{
    string token;
    ASSERT_NO_THROW(token = Login("admin", "admin"));
    HttpAuthentication authentication("bearer " + token);

    const auto refusal = [&](const string& query)
    {
        CCountState         input;
        CCountStateResponse output;
        input.m_query = query;
        m_controlService->CountState(input, output, &authentication);
        EXPECT_FALSE(output.m_result.m_success.asBool()) << query;
        return string(output.m_result.m_description.asString().c_str());
    };

    EXPECT_NE(refusal("SELECT client_id FROM clients").find("only a count can be read"), string::npos);
    EXPECT_NE(refusal("DELETE FROM clients").find("read-only"), string::npos);
    EXPECT_NE(refusal("SELECT COUNT(nothing)").find("not a count target"), string::npos);

    // Without credentials the interface answers with a real status, not a body the caller must
    // parse to notice.
    CCountState         input;
    CCountStateResponse output;
    input.m_query = "SELECT COUNT(clients)";
    try
    {
        m_controlService->CountState(input, output, nullptr);
        FAIL() << "an unauthenticated call answered with a success";
    }
    catch (const sptk::HTTPException& e)
    {
        EXPECT_EQ(401U, e.statusCode()) << e.what();
        EXPECT_NE(string::npos, string(e.message()).find("Not authenticated")) << e.what();
    }

    // A stopped broker holds no state, and zero would read as "nothing matched" - the one thing
    // the answer must not say when there is nothing to count.
    m_controller->stopServing();
    const auto stopped = refusal("SELECT COUNT(clients)");
    EXPECT_NE(stopped.find("The broker is not running"), string::npos) << stopped;
    EXPECT_NE(stopped.find("clients"), string::npos) << stopped;

    // A refused query says so before the broker is asked anything: the same message either way.
    EXPECT_NE(refusal("SELECT * FROM clients").find("only a count can be read"), string::npos);

    string reason;
    EXPECT_TRUE(m_controller->startServing(reason)) << reason;
}

TEST_F(XMQ_ControlServiceTests, historySettingsAreReadAndSetThroughTheInterface)
{
    HttpAuthentication authentication("bearer " + Login("admin", "admin"));
    const auto settings = server()->getSettings();
    const auto saved = settings->m_history;

    // Absent section: off, keeping the defaults the loader fills in.
    CHistoryControl get;
    get.m_action = "get";
    CHistoryControlResponse current;
    m_controlService->HistoryControl(get, current, &authentication);
    ASSERT_TRUE(current.m_result.m_success.asBool()) << current.m_result.m_description.asString();
    EXPECT_FALSE(current.m_settings.m_enabled.asBool());
    EXPECT_FALSE(current.m_active.asBool());

    // Setting: on. The double has no sampler of its own, so "active" is what the double reports
    // back - what was asked for.
    CHistoryControl set;
    set.m_action = "set";
    set.m_settings.m_enabled = true;
    CHistoryControlResponse applied;
    m_controlService->HistoryControl(set, applied, &authentication);
    ASSERT_TRUE(applied.m_result.m_success.asBool()) << applied.m_result.m_description.asString();
    EXPECT_TRUE(applied.m_settings.m_enabled.asBool());
    EXPECT_TRUE(applied.m_active.asBool());
    EXPECT_TRUE(settings->historySettings().m_enabled.asBool());

    // An omitted enabled means off, the same as a configuration file without the key.
    CHistoryControl omitted;
    omitted.m_action = "set";
    CHistoryControlResponse omittedResponse;
    m_controlService->HistoryControl(omitted, omittedResponse, &authentication);
    ASSERT_TRUE(omittedResponse.m_result.m_success.asBool()) << omittedResponse.m_result.m_description.asString();
    EXPECT_FALSE(omittedResponse.m_settings.m_enabled.asBool());
    EXPECT_FALSE(omittedResponse.m_active.asBool());

    settings->m_history = saved;
    string ignored;
    m_controller->applyHistorySettings(ignored);
    EXPECT_FALSE(server()->getSettings()->historySettings().m_enabled.asBool());
}

TEST_F(XMQ_ControlServiceTests, getMetricsHistoryReadsWhatTheDatabaseKeeps)
{
    HttpAuthentication authentication("bearer " + Login("admin", "admin"));
    const auto settings = server()->getSettings();
    const auto saved = settings->m_history;
    const auto pool = settings->accountsPool();
    ASSERT_TRUE(pool);
    const string nodeId(settings->nodeIdentity().c_str());
    MetricsHistory::createSchema(pool);

    const auto removeRows = [&]
    {
        const AutoDatabaseConnection connection(*pool);
        Query                        remove(connection.connection(),
                                           "DELETE FROM xmq_metric_history WHERE node_id = :node_id");
        remove.param("node_id") = String(nodeId.c_str());
        remove.exec();
    };
    removeRows();

    // Two rows in the configuration database: two hours old and thirty minutes old. The window
    // of three hours must answer with both of them, oldest first.
    const auto nowSeconds = static_cast<uint64_t>(chrono::duration_cast<chrono::seconds>(
                                  chrono::system_clock::now().time_since_epoch()).count());
    MetricsSample earlier;
    earlier.timestamp = nowSeconds - 2 * 3600;
    earlier.broker = BrokerMetrics {};
    earlier.broker->clientsConnected = 1;
    earlier.broker->messagesSent = 2;
    earlier.host.m_available = true;
    earlier.host.m_cpuPercentTotal = 1.0;
    earlier.host.m_cpuPercentProcess = 0.5;
    earlier.host.m_memoryUsed = 11952214016ULL;
    earlier.host.m_memoryAvailable = 21088518144ULL;
    earlier.host.m_memoryUsedByProcess = 5;
    MetricsHistory::append(pool, nodeId, earlier);

    MetricsSample newer = earlier;
    newer.timestamp = nowSeconds - 30 * 60;
    newer.broker->clientsConnected = 6;
    newer.broker->messagesSent = 7;
    MetricsHistory::append(pool, nodeId, newer);

    CGetMetricsHistory input;
    input.m_hours = 3;
    CGetMetricsHistoryResponse output3;
    m_controlService->GetMetricsHistory(input, output3, &authentication);
    ASSERT_TRUE(output3.m_result.m_success.asBool()) << output3.m_result.m_description.asString();
    ASSERT_EQ(2U, output3.m_samples.size());
    EXPECT_EQ(1, output3.m_samples[0].m_clients_connected.asInteger());
    EXPECT_EQ(6, output3.m_samples[1].m_clients_connected.asInteger());
    EXPECT_EQ(11952214016LL, output3.m_samples[0].m_memory_used.asInt64());
    EXPECT_EQ(21088518144LL, output3.m_samples[0].m_memory_available.asInt64());

    // The default window is a day; both samples are inside it.
    CGetMetricsHistory all;
    CGetMetricsHistoryResponse outputAll;
    m_controlService->GetMetricsHistory(all, outputAll, &authentication);
    ASSERT_TRUE(outputAll.m_result.m_success.asBool()) << outputAll.m_result.m_description.asString();
    EXPECT_EQ(2U, outputAll.m_samples.size());

    // An hour of zero is refused with the key named.
    CGetMetricsHistory zero;
    zero.m_hours = 0;
    CGetMetricsHistoryResponse zeroResponse;
    m_controlService->GetMetricsHistory(zero, zeroResponse, &authentication);
    EXPECT_FALSE(zeroResponse.m_result.m_success.asBool());
    EXPECT_NE(string::npos, string(zeroResponse.m_result.m_description.asString().c_str()).find("hours"))
        << zeroResponse.m_result.m_description.asString().c_str();

    removeRows();
    settings->m_history = saved;
}

TEST_F(XMQ_ControlServiceTests, alertSettingsAreReadAndSetThroughTheInterface)
{
    HttpAuthentication authentication("bearer " + Login("admin", "admin"));
    const auto settings = server()->getSettings();
    const auto saved = settings->m_alerts;

    // Absent section: off, no rules.
    CAlertControl get;
    get.m_action = "get";
    CAlertControlResponse current;
    m_controlService->AlertControl(get, current, &authentication);
    ASSERT_TRUE(current.m_result.m_success.asBool()) << current.m_result.m_description.asString();
    EXPECT_FALSE(current.m_settings.m_enabled.asBool());
    EXPECT_EQ(0U, current.m_settings.m_rules.size());
    EXPECT_FALSE(current.m_active.asBool());
    EXPECT_FALSE(m_controller->alertsActive());

    // Setting: on, with one rule. The double has no engine of its own, so "active" is what the
    // double reports back - what was asked for.
    CAlertControl set;
    set.m_action = "set";
    set.m_settings.m_enabled = true;
    CAlertRule rule;
    rule.m_name = "cpu-high";
    rule.m_metric = "cpu_percent_total";
    rule.m_condition = "above";
    rule.m_threshold = 80.0;
    rule.m_duration_seconds = 60;
    set.m_settings.m_rules.push_back(rule);
    CAlertControlResponse applied;
    m_controlService->AlertControl(set, applied, &authentication);
    ASSERT_TRUE(applied.m_result.m_success.asBool()) << applied.m_result.m_description.asString();
    EXPECT_TRUE(applied.m_settings.m_enabled.asBool());
    ASSERT_EQ(1U, applied.m_settings.m_rules.size());
    EXPECT_STREQ("cpu-high", applied.m_settings.m_rules[0].m_name.asString().c_str());
    EXPECT_STREQ("cpu_percent_total", applied.m_settings.m_rules[0].m_metric.asString().c_str());
    EXPECT_STREQ("above", applied.m_settings.m_rules[0].m_condition.asString().c_str());
    EXPECT_EQ(80.0, applied.m_settings.m_rules[0].m_threshold.asFloat());
    EXPECT_EQ(60, applied.m_settings.m_rules[0].m_duration_seconds.asInteger());
    EXPECT_TRUE(m_controller->alertsActive());
    EXPECT_TRUE(applied.m_active.asBool());
    EXPECT_TRUE(settings->alertsSettings().m_enabled.asBool());
    ASSERT_EQ(1U, settings->alertsSettings().m_rules.size());
    EXPECT_STREQ("cpu-high", settings->alertsSettings().m_rules[0].m_name.asString().c_str());

    // An empty name is refused with the key named, and nothing is written.
    CAlertControl invalid;
    invalid.m_action = "set";
    invalid.m_settings.m_enabled = true;
    CAlertRule badRule;
    badRule.m_name = "";
    badRule.m_metric = "cpu_percent_total";
    badRule.m_condition = "above";
    badRule.m_threshold = 80.0;
    invalid.m_settings.m_rules.push_back(badRule);
    CAlertControlResponse refused;
    m_controlService->AlertControl(invalid, refused, &authentication);
    EXPECT_FALSE(refused.m_result.m_success.asBool());
    EXPECT_NE(string::npos, string(refused.m_result.m_description.asString().c_str()).find("alerts.rules.name"))
        << refused.m_result.m_description.asString().c_str();
    EXPECT_TRUE(settings->alertsSettings().m_enabled.asBool());
    ASSERT_EQ(1U, settings->alertsSettings().m_rules.size());

    // An unknown metric is refused with the key named, and nothing is written.
    CAlertControl unknownMetric;
    unknownMetric.m_action = "set";
    unknownMetric.m_settings.m_enabled = true;
    CAlertRule badMetricRule;
    badMetricRule.m_name = "bad-metric";
    badMetricRule.m_metric = "unknown_metric";
    badMetricRule.m_condition = "above";
    badMetricRule.m_threshold = 80.0;
    unknownMetric.m_settings.m_rules.push_back(badMetricRule);
    CAlertControlResponse metricRefused;
    m_controlService->AlertControl(unknownMetric, metricRefused, &authentication);
    EXPECT_FALSE(metricRefused.m_result.m_success.asBool());
    EXPECT_NE(string::npos, string(metricRefused.m_result.m_description.asString().c_str()).find("alerts.rules.metric"))
        << metricRefused.m_result.m_description.asString().c_str();

    // A duration below the 5-second check interval is refused, and nothing is written.
    CAlertControl shortDuration;
    shortDuration.m_action = "set";
    shortDuration.m_settings.m_enabled = true;
    CAlertRule tooFastRule;
    tooFastRule.m_name = "too-fast";
    tooFastRule.m_metric = "cpu_percent_total";
    tooFastRule.m_condition = "above";
    tooFastRule.m_threshold = 80.0;
    tooFastRule.m_duration_seconds = 4;
    shortDuration.m_settings.m_rules.push_back(tooFastRule);
    CAlertControlResponse durationRefused;
    m_controlService->AlertControl(shortDuration, durationRefused, &authentication);
    EXPECT_FALSE(durationRefused.m_result.m_success.asBool());
    const string durationMessage(durationRefused.m_result.m_description.asString().c_str());
    EXPECT_NE(string::npos, durationMessage.find("alerts.rules.duration_seconds")) << durationMessage;
    EXPECT_NE(string::npos, durationMessage.find("5")) << durationMessage;
    EXPECT_TRUE(settings->alertsSettings().m_enabled.asBool());
    ASSERT_EQ(1U, settings->alertsSettings().m_rules.size());

    // Enabled with no rules is a resting state: nothing to evaluate, and the save is not
    // refused as a rule set that failed to start.
    CAlertControl noRules;
    noRules.m_action = "set";
    noRules.m_settings.m_enabled = true;
    CAlertControlResponse noRulesResponse;
    m_controlService->AlertControl(noRules, noRulesResponse, &authentication);
    ASSERT_TRUE(noRulesResponse.m_result.m_success.asBool()) << noRulesResponse.m_result.m_description.asString();
    EXPECT_TRUE(noRulesResponse.m_settings.m_enabled.asBool());
    EXPECT_FALSE(noRulesResponse.m_active.asBool());
    EXPECT_FALSE(m_controller->alertsActive());

    // An omitted enabled means off, the same as a configuration file without the key.
    CAlertControl omitted;
    omitted.m_action = "set";
    omitted.m_settings.m_enabled = false;
    CAlertControlResponse omittedResponse;
    m_controlService->AlertControl(omitted, omittedResponse, &authentication);
    ASSERT_TRUE(omittedResponse.m_result.m_success.asBool()) << omittedResponse.m_result.m_description.asString();
    EXPECT_FALSE(omittedResponse.m_settings.m_enabled.asBool());
    EXPECT_FALSE(omittedResponse.m_active.asBool());
    EXPECT_FALSE(m_controller->alertsActive());

    settings->m_alerts = saved;
    m_controller->applyAlertsSettings();
    EXPECT_FALSE(server()->getSettings()->alertsSettings().m_enabled.asBool());
}

TEST_F(XMQ_ControlServiceTests, getAlertsAnswersWithTheEngineStates)
{
    HttpAuthentication authentication("bearer " + Login("admin", "admin"));

    // An empty state list answers with no entries; the interface must not invent them.
    CGetAlerts input;
    CGetAlertsResponse output;
    m_controlService->GetAlerts(input, output, &authentication);
    ASSERT_TRUE(output.m_result.m_success.asBool()) << output.m_result.m_description.asString();
    EXPECT_EQ(0U, output.m_alerts.size());

    // A firing rule carries its start time and measured value; a quiet rule has neither set.
    m_controller->setAlertStates({
        AlertStateView {"cpu-high", true, 1700000000ULL, 85.5, "cpu_percent_total", "above", 80.0},
        AlertStateView {"memory-low", false, std::nullopt, 1024.0, "memory_available", "below", 512.0}
    });
    CGetAlertsResponse states;
    m_controlService->GetAlerts(input, states, &authentication);
    ASSERT_TRUE(states.m_result.m_success.asBool()) << states.m_result.m_description.asString();
    ASSERT_EQ(2U, states.m_alerts.size());

    EXPECT_STREQ("cpu-high", states.m_alerts[0].m_rule.asString().c_str());
    EXPECT_TRUE(states.m_alerts[0].m_firing.asBool());
    EXPECT_FALSE(states.m_alerts[0].m_since.isNull());
    EXPECT_EQ(1700000000, states.m_alerts[0].m_since.asInteger());
    EXPECT_DOUBLE_EQ(85.5, states.m_alerts[0].m_value.asFloat());
    EXPECT_STREQ("cpu_percent_total", states.m_alerts[0].m_metric.asString().c_str());
    EXPECT_STREQ("above", states.m_alerts[0].m_condition.asString().c_str());
    EXPECT_DOUBLE_EQ(80.0, states.m_alerts[0].m_threshold.asFloat());

    EXPECT_STREQ("memory-low", states.m_alerts[1].m_rule.asString().c_str());
    EXPECT_FALSE(states.m_alerts[1].m_firing.asBool());
    EXPECT_TRUE(states.m_alerts[1].m_since.isNull());
    EXPECT_DOUBLE_EQ(1024.0, states.m_alerts[1].m_value.asFloat());

    m_controller->setAlertStates({});
}

TEST_F(XMQ_ControlServiceTests, openApiDocumentDescribesTheOperationsTheServiceImplements)
{
    // The operations the service implements, as the generated service declares them: every one
    // of these must appear exactly once in the document, and no other path may appear.
    const std::vector<std::string> implementedOperations {
        "AlertControl", "AuditControl", "BridgeControl", "ClientControl", "ClusterControl",
        "CountState", "ExportUsers", "ExtensionControl", "GetAlerts", "GetBackupArchive",
        "GetBackupDefaults", "GetClientSessions", "GetDiagnosticArchive", "GetMetricsHistory",
        "GetStatistics", "GetSubscriptions", "GetTemplateArchive", "HistoryControl",
        "InitialSetupControl", "ListenerControl", "LimitsControl", "LoggingControl",
        "Login", "MosquittoImportControl", "OtlpControl", "PermissionsControl",
        "BehaviourPolicyControl", "PersistenceControl", "PrometheusControl", "RestoreBackup", "SchemaPolicyControl",
        "SSLKeysControl", "ServerControl", "ServiceControl", "SettingsControl", "SetupState",
        "MqttAddonsControl", "SparkplugControl", "TraceControl", "TransformationPolicyControl", "UserControl", "UserGroupControl"
    };
    const std::set<std::string> permissionChecked {
        "AlertControl", "AuditControl", "BridgeControl", "ClientControl", "ClusterControl",
        "CountState", "ExtensionControl", "ExportUsers", "GetAlerts", "GetBackupArchive",
        "GetBackupDefaults", "GetClientSessions", "GetDiagnosticArchive", "GetMetricsHistory",
        "GetStatistics", "GetSubscriptions", "GetTemplateArchive", "HistoryControl",
        "InitialSetupControl", "ListenerControl", "LimitsControl", "LoggingControl",
        "BehaviourPolicyControl", "MqttAddonsControl", "MosquittoImportControl", "OtlpControl", "PermissionsControl",
        "PersistenceControl", "PrometheusControl", "RestoreBackup", "SchemaPolicyControl", "ServerControl",
        "ServiceControl", "SettingsControl", "SSLKeysControl", "SparkplugControl", "TraceControl",
        "TransformationPolicyControl", "UserControl", "UserGroupControl"
    };
    EXPECT_EQ(42U, implementedOperations.size()) << "the test's list is out of date with the service";
    EXPECT_EQ(40U, permissionChecked.size()) << "the test's list is out of date with the service";

    xdoc::Document document;
    document.root()->load(xdoc::DataFormat::JSON, m_controlService->openapi());

    EXPECT_STREQ("3.0.0", document.root()->getString("openapi").c_str());

    // The shared fault schema the document points at.
    const auto schemas = document.root()->findFirst("components")->findFirst("schemas", xdoc::SearchMode::ImmediateChild);
    ASSERT_TRUE(schemas);
    const auto& errorSchema = schemas->findFirst("Error", xdoc::SearchMode::ImmediateChild);
    ASSERT_TRUE(errorSchema);
    EXPECT_STREQ("object", errorSchema->getString("type").c_str());
    for (const auto& property: {"error", "status_code", "status_text"})
    {
        EXPECT_TRUE(errorSchema->findFirst("properties", xdoc::SearchMode::ImmediateChild)->findFirst(property, xdoc::SearchMode::ImmediateChild))
            << "Error schema is missing " << property;
    }

    const auto paths = document.root()->findFirst("paths");
    ASSERT_TRUE(paths);
    EXPECT_EQ(implementedOperations.size(), static_cast<size_t>(paths->nodes().size()))
        << "the document promises an operation the service does not implement, or misses one it does";

    for (const auto& pathNode: paths->nodes())
    {
        const auto pathName = std::string(pathNode->getName());
        const auto operationName = pathName.starts_with("/") ? pathName.substr(1) : pathName;
        const auto& post = pathNode->findFirst("post", xdoc::SearchMode::ImmediateChild);
        ASSERT_TRUE(post) << "path " << pathName << " has no post operation";
        EXPECT_STREQ(operationName.c_str(), post->findFirst("operationId", xdoc::SearchMode::ImmediateChild)->getString().c_str());

        // No other HTTP method is served; the operation is post-only.
        for (const auto& method: {"get", "put", "patch", "delete", "head", "options"})
        {
            EXPECT_FALSE(pathNode->findFirst(method, xdoc::SearchMode::ImmediateChild)) << method << " on " << pathName;
        }

        const bool unauthenticated = operationName == "Login" || operationName == "SetupState";
        const auto& security = post->findFirst("security", xdoc::SearchMode::ImmediateChild);
        if (unauthenticated)
        {
            EXPECT_FALSE(security) << pathName << " must not require a token";
        }
        else
        {
            ASSERT_TRUE(security) << pathName << " must require a token";
            const auto securedBy = ranges::any_of(security->nodes(), [](const auto& entry) {
                return entry && entry->findFirst("bearerAuth", xdoc::SearchMode::ImmediateChild) != nullptr;
            });
            EXPECT_TRUE(securedBy) << pathName << " must be secured with bearerAuth";
        }

        const auto responses = post->findFirst("responses", xdoc::SearchMode::ImmediateChild);
        ASSERT_TRUE(responses) << pathName;
        auto hasCode = [&responses](const char* code) {
            return responses->findFirst(code, xdoc::SearchMode::ImmediateChild) != nullptr;
        };
        EXPECT_TRUE(hasCode("200")) << pathName << " must document 200";
        EXPECT_TRUE(hasCode("400")) << pathName << " must document 400";
        EXPECT_TRUE(hasCode("404")) << pathName << " must document 404";
        EXPECT_TRUE(hasCode("406")) << pathName << " must document 406";
        EXPECT_TRUE(hasCode("500")) << pathName << " must document 500";
        if (operationName == "SetupState")
        {
            EXPECT_FALSE(hasCode("401")) << pathName << " must not document 401";
        }
        else
        {
            EXPECT_TRUE(hasCode("401")) << pathName << " must document 401";
        }
        EXPECT_EQ(permissionChecked.count(operationName) == 1U, hasCode("403"))
            << pathName << " 403 must be documented exactly for the permission-checked operations";

        for (const auto& code: {"400", "401", "403", "404", "406", "500"})
        {
            const auto& response = responses->findFirst(code, xdoc::SearchMode::ImmediateChild);
            if (!response)
            {
                continue;
            }
            const auto& content = response->findFirst("content", xdoc::SearchMode::ImmediateChild);
            ASSERT_TRUE(content) << code << " on " << pathName;
            const auto& appJson = content->findFirst("application/json", xdoc::SearchMode::ImmediateChild);
            ASSERT_TRUE(appJson) << code << " on " << pathName;
            const auto& schema = appJson->findFirst("schema", xdoc::SearchMode::ImmediateChild);
            ASSERT_TRUE(schema) << code << " on " << pathName;
            EXPECT_STREQ("#/components/schemas/Error", schema->getString("$ref").c_str()) << code << " on " << pathName;
        }
    }

    // The security schemes the document offers: bearerAuth for callers, no basicAuth scheme left.
    const auto securitySchemes = document.root()->findFirst("components")->findFirst("securitySchemes", xdoc::SearchMode::ImmediateChild);
    ASSERT_TRUE(securitySchemes);
    EXPECT_FALSE(securitySchemes->findFirst("basicAuth", xdoc::SearchMode::ImmediateChild));
    EXPECT_TRUE(securitySchemes->findFirst("bearerAuth", xdoc::SearchMode::ImmediateChild));
}


TEST_F(XMQ_ControlServiceTests, schemaPolicyControlListsAndRefusesAnUnknownAction)
{
    HttpAuthentication authentication("bearer " + Login("admin", "admin"));

    CSchemaPolicyControl listRequest;
    listRequest.m_action = "list";
    CSchemaPolicyControlResponse listResponse;
    m_controlService->SchemaPolicyControl(listRequest, listResponse, &authentication);
    ASSERT_TRUE(listResponse.m_result.m_success.asBool()) << listResponse.m_result.m_description.asString();

    CSchemaPolicyControl bad;
    bad.m_action = "create";
    bad.m_name = "test-unknown-action-" + std::to_string(::getpid());
    bad.m_topic_filter = "sensors/+";
    bad.m_schema_json = R"({"type":"number"})";
    bad.m_policy_action = "explode";
    CSchemaPolicyControlResponse badResponse;
    m_controlService->SchemaPolicyControl(bad, badResponse, &authentication);
    EXPECT_FALSE(badResponse.m_result.m_success.asBool());
    const std::string message(badResponse.m_result.m_description.asString().c_str());
    EXPECT_NE(std::string::npos, message.find("Unknown policy action")) << message;

    // A get for a row that is not there names the id it looked for.
    CSchemaPolicyControl missing;
    missing.m_action = "get";
    missing.m_id = 987654321;
    CSchemaPolicyControlResponse missingResponse;
    m_controlService->SchemaPolicyControl(missing, missingResponse, &authentication);
    EXPECT_FALSE(missingResponse.m_result.m_success.asBool());
    const std::string missingMessage(missingResponse.m_result.m_description.asString().c_str());
    EXPECT_NE(std::string::npos, missingMessage.find("987654321")) << missingMessage;
}

TEST_F(XMQ_ControlServiceTests, schemaPolicyControlCreatesEditsDisablesAndDeletes)
{
#ifdef XMQ_SPTK_JSON_SCHEMA
    if (!sptk::xdoc::JsonSchema::available())
    {
        GTEST_SKIP() << "SPTK schema validation is disabled";
    }
    HttpAuthentication authentication("bearer " + Login("admin", "admin"));
    const std::string name = "test-policy-" + std::to_string(::getpid());

    CSchemaPolicyControl create;
    create.m_action = "create";
    create.m_name = name;
    create.m_topic_filter = "sensors/+";
    create.m_schema_json = R"({"type":"number"})";
    create.m_policy_action = "reject";
    CSchemaPolicyControlResponse created;
    m_controlService->SchemaPolicyControl(create, created, &authentication);
    ASSERT_TRUE(created.m_result.m_success.asBool()) << created.m_result.m_description.asString();
    ASSERT_EQ(1U, created.m_list.size());
    const auto id = created.m_list[0].m_id.asInt64();
    EXPECT_GT(id, 0);
    EXPECT_EQ(name, std::string(created.m_list[0].m_name.asString().c_str()));

    // get by id and by name each answer with that one policy.
    CSchemaPolicyControl getById;
    getById.m_action = "get";
    getById.m_id = id;
    CSchemaPolicyControlResponse got;
    m_controlService->SchemaPolicyControl(getById, got, &authentication);
    ASSERT_TRUE(got.m_result.m_success.asBool()) << got.m_result.m_description.asString();
    ASSERT_EQ(1U, got.m_list.size());
    EXPECT_EQ(name, std::string(got.m_list[0].m_name.asString().c_str()));

    CSchemaPolicyControl getByName;
    getByName.m_action = "get";
    getByName.m_name = name;
    CSchemaPolicyControlResponse gotByName;
    m_controlService->SchemaPolicyControl(getByName, gotByName, &authentication);
    ASSERT_TRUE(gotByName.m_result.m_success.asBool()) << gotByName.m_result.m_description.asString();
    ASSERT_EQ(1U, gotByName.m_list.size());
    EXPECT_EQ(id, gotByName.m_list[0].m_id.asInt64());

    // The same name again is refused.
    CSchemaPolicyControl duplicate = create;
    CSchemaPolicyControlResponse duplicateResponse;
    m_controlService->SchemaPolicyControl(duplicate, duplicateResponse, &authentication);
    EXPECT_FALSE(duplicateResponse.m_result.m_success.asBool());

    // Update turns it into a redirect policy.
    CSchemaPolicyControl update;
    update.m_action = "update";
    update.m_id = id;
    update.m_topic_filter = "sensors/temperature/#";
    update.m_schema_json = R"({"type":"number"})";
    update.m_policy_action = "redirect";
    update.m_redirect_topic = "redirect/reading";
    CSchemaPolicyControlResponse updated;
    m_controlService->SchemaPolicyControl(update, updated, &authentication);
    ASSERT_TRUE(updated.m_result.m_success.asBool()) << updated.m_result.m_description.asString();
    ASSERT_EQ(1U, updated.m_list.size());
    EXPECT_EQ("redirect", std::string(updated.m_list[0].m_action.asString().c_str()));
    EXPECT_EQ("redirect/reading", std::string(updated.m_list[0].m_redirect_topic.asString().c_str()));

    // Disable keeps the row, marked disabled.
    CSchemaPolicyControl disable;
    disable.m_action = "set_enabled";
    disable.m_id = id;
    disable.m_enabled = false;
    CSchemaPolicyControlResponse disabled;
    m_controlService->SchemaPolicyControl(disable, disabled, &authentication);
    ASSERT_TRUE(disabled.m_result.m_success.asBool()) << disabled.m_result.m_description.asString();
    ASSERT_EQ(1U, disabled.m_list.size());
    EXPECT_FALSE(disabled.m_list[0].m_enabled.asBool());

    // Delete removes it.
    CSchemaPolicyControl remove;
    remove.m_action = "delete";
    remove.m_id = id;
    CSchemaPolicyControlResponse removed;
    m_controlService->SchemaPolicyControl(remove, removed, &authentication);
    ASSERT_TRUE(removed.m_result.m_success.asBool()) << removed.m_result.m_description.asString();
    EXPECT_EQ(0U, removed.m_list.size());
#else
    GTEST_SKIP() << "SPTK schema validation is disabled";
#endif
}

TEST_F(XMQ_ControlServiceTests, behaviourPolicyControlListsAndRefusesAnUnknownActionAndAMissingGet)
{
    HttpAuthentication authentication("bearer " + Login("admin", "admin"));

    CBehaviourPolicyControl listRequest;
    listRequest.m_action = "list";
    CBehaviourPolicyControlResponse listResponse;
    m_controlService->BehaviourPolicyControl(listRequest, listResponse, &authentication);
    ASSERT_TRUE(listResponse.m_result.m_success.asBool()) << listResponse.m_result.m_description.asString();

    CBehaviourPolicyControl bad;
    bad.m_action = "create";
    bad.m_name = "test-unknown-action-" + std::to_string(::getpid());
    bad.m_kind = "duplicate";
    bad.m_policy_action = "explode";
    CBehaviourPolicyControlResponse badResponse;
    m_controlService->BehaviourPolicyControl(bad, badResponse, &authentication);
    EXPECT_FALSE(badResponse.m_result.m_success.asBool());
    const std::string message(badResponse.m_result.m_description.asString().c_str());
    EXPECT_NE(std::string::npos, message.find("Unknown action")) << message;

    // A get for a row that is not there names the id it looked for.
    CBehaviourPolicyControl missing;
    missing.m_action = "get";
    missing.m_id = 987654321;
    CBehaviourPolicyControlResponse missingResponse;
    m_controlService->BehaviourPolicyControl(missing, missingResponse, &authentication);
    EXPECT_FALSE(missingResponse.m_result.m_success.asBool());
    const std::string missingMessage(missingResponse.m_result.m_description.asString().c_str());
    EXPECT_NE(std::string::npos, missingMessage.find("987654321")) << missingMessage;
}

TEST_F(XMQ_ControlServiceTests, behaviourPolicyControlCreatesEditsDisablesAndDeletes)
{
    HttpAuthentication authentication("bearer " + Login("admin", "admin"));
    const std::string name = "test-behaviour-policy-" + std::to_string(::getpid());

    // A publish_rate policy.
    CBehaviourPolicyControl create;
    create.m_action = "create";
    create.m_name = name;
    create.m_kind = "publish_rate";
    create.m_policy_action = "disconnect";
    create.m_limit_per_second = 7;
    CBehaviourPolicyControlResponse created;
    m_controlService->BehaviourPolicyControl(create, created, &authentication);
    ASSERT_TRUE(created.m_result.m_success.asBool()) << created.m_result.m_description.asString();
    ASSERT_EQ(1U, created.m_list.size());
    const auto id = created.m_list[0].m_id.asInt64();
    EXPECT_GT(id, 0);
    EXPECT_EQ(name, std::string(created.m_list[0].m_name.asString().c_str()));
    EXPECT_EQ("publish_rate", std::string(created.m_list[0].m_kind.asString().c_str()));
    EXPECT_EQ("disconnect", std::string(created.m_list[0].m_policy_action.asString().c_str()));
    EXPECT_EQ(7, created.m_list[0].m_limit_per_second.asInteger());

    // get by id and by name each answer with that one policy.
    CBehaviourPolicyControl getById;
    getById.m_action = "get";
    getById.m_id = id;
    CBehaviourPolicyControlResponse got;
    m_controlService->BehaviourPolicyControl(getById, got, &authentication);
    ASSERT_TRUE(got.m_result.m_success.asBool()) << got.m_result.m_description.asString();
    ASSERT_EQ(1U, got.m_list.size());
    EXPECT_EQ(name, std::string(got.m_list[0].m_name.asString().c_str()));

    CBehaviourPolicyControl getByName;
    getByName.m_action = "get";
    getByName.m_name = name;
    CBehaviourPolicyControlResponse gotByName;
    m_controlService->BehaviourPolicyControl(getByName, gotByName, &authentication);
    ASSERT_TRUE(gotByName.m_result.m_success.asBool()) << gotByName.m_result.m_description.asString();
    ASSERT_EQ(1U, gotByName.m_list.size());
    EXPECT_EQ(id, gotByName.m_list[0].m_id.asInt64());

    // The same name again is refused.
    CBehaviourPolicyControl duplicate = create;
    CBehaviourPolicyControlResponse duplicateResponse;
    m_controlService->BehaviourPolicyControl(duplicate, duplicateResponse, &authentication);
    EXPECT_FALSE(duplicateResponse.m_result.m_success.asBool());

    // Update narrows the limit.
    CBehaviourPolicyControl update;
    update.m_action = "update";
    update.m_id = id;
    update.m_limit_per_second = 3;
    CBehaviourPolicyControlResponse updated;
    m_controlService->BehaviourPolicyControl(update, updated, &authentication);
    ASSERT_TRUE(updated.m_result.m_success.asBool()) << updated.m_result.m_description.asString();
    ASSERT_EQ(1U, updated.m_list.size());
    EXPECT_EQ(3, updated.m_list[0].m_limit_per_second.asInteger());

    // Disable keeps the row, marked disabled.
    CBehaviourPolicyControl disable;
    disable.m_action = "set_enabled";
    disable.m_id = id;
    disable.m_enabled = false;
    CBehaviourPolicyControlResponse disabled;
    m_controlService->BehaviourPolicyControl(disable, disabled, &authentication);
    ASSERT_TRUE(disabled.m_result.m_success.asBool()) << disabled.m_result.m_description.asString();
    ASSERT_EQ(1U, disabled.m_list.size());
    EXPECT_FALSE(disabled.m_list[0].m_enabled.asBool());

    // Delete removes it.
    CBehaviourPolicyControl remove;
    remove.m_action = "delete";
    remove.m_id = id;
    CBehaviourPolicyControlResponse removed;
    m_controlService->BehaviourPolicyControl(remove, removed, &authentication);
    ASSERT_TRUE(removed.m_result.m_success.asBool()) << removed.m_result.m_description.asString();
    EXPECT_EQ(0U, removed.m_list.size());
}

TEST_F(XMQ_ControlServiceTests, behaviourPolicyControlRefusesANonAdminCaller)
{
    // A plain user has no edit_config right.
    CUserControl createUser;
    createUser.m_action = "add";
    CUser user;
    user.m_id = 0;
    user.m_username = "behaviour-policy-refuser-" + std::to_string(::getpid());
    user.m_password = "Refuser-1!";
    user.m_is_enabled = true;
    createUser.m_user = user;

    HttpAuthentication adminAuthentication("bearer " + Login("admin", "admin"));
    CUserControlResponse created;
    m_controlService->UserControl(createUser, created, &adminAuthentication);
    ASSERT_TRUE(created.m_result.m_success.asBool()) << created.m_result.m_description.asString();

    HttpAuthentication plainAuthentication("bearer " + Login(user.m_username.asString().c_str(), "Refuser-1!"));

    CBehaviourPolicyControl create;
    create.m_action = "create";
    create.m_name = "should-not-exist-" + std::to_string(::getpid());
    create.m_kind = "duplicate";
    create.m_policy_action = "silent";
    CBehaviourPolicyControlResponse response;
    EXPECT_THROW(m_controlService->BehaviourPolicyControl(create, response, &plainAuthentication), sptk::HTTPException);
}

TEST_F(XMQ_ControlServiceTests, behaviourPolicyControlLiveTriggeredCountIsReported)
{
    // With the live broker up, the enabled duplicate policy reports the node's live counter.
    auto liveServer = server();
    const auto server = liveServer;
    ASSERT_TRUE(server);
    const auto pool = server->getSettings()->accountsPool();
    ASSERT_TRUE(pool);

    BehaviourPolicyStore store(pool);
    BehaviourPolicyStore::Row row;
    row.m_name = "live-triggered-" + std::to_string(::getpid());
    row.m_enabled = true;
    row.m_kind = BehaviourPolicyStore::Kind::Duplicate;
    row.m_action = BehaviourPolicyStore::Action::Silent;
    row.m_limitPerSecond = 0;

    // Clean up whatever a previous run left, so the enabled duplicate is this one.
    if (const auto existing = store.findEnabled(BehaviourPolicyStore::Kind::Duplicate))
    {
        if (existing->m_name != row.m_name)
        {
            store.setEnabled(existing->m_id, false);
        }
    }
    const auto id = store.insert(row);
    server->reloadBehaviourPolicies();

    HttpAuthentication authentication("bearer " + Login("admin", "admin"));
    CBehaviourPolicyControl list;
    list.m_action = "list";
    CBehaviourPolicyControlResponse listResponse;
    m_controlService->BehaviourPolicyControl(list, listResponse, &authentication);
    ASSERT_TRUE(listResponse.m_result.m_success.asBool()) << listResponse.m_result.m_description.asString();

    int triggered = -1;
    for (const auto& policy: listResponse.m_list)
    {
        if (policy.m_id.asInt64() == id)
        {
            triggered = policy.m_triggered.asInteger();
            break;
        }
    }
    EXPECT_GE(triggered, 0) << "the enabled policy must report a live count, not nothing";

    // The suite shares one database: leaving the row behind breaks the absolute-size
    // expectations in behaviourPolicyControlCreatesEditsDisablesAndDeletes when the
    // seed orders this test first.
    store.remove(id);
    server->reloadBehaviourPolicies();
}

} // namespace xmq
