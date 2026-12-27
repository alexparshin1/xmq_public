/*
 * This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at https://mozilla.org/MPL/2.0/.
 */

#include "ControlServiceTests.h"
#include "server/ClientControl.h"
#include "storage/StorageBackend.h"
#include "test/SubscribeAndWait.h"
#include "test/TestTimeout.h"

#include <atomic>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <optional>
#include <ranges>
#include <sstream>
#include <thread>

using namespace std;
using namespace sptk;
using namespace xmq;

namespace {

atomic<unsigned long long> testClientSerial {0};

string uniqueClientId(const string& label)
{
    return label + "-" + to_string(::getpid()) + "-" + to_string(++testClientSerial);
}

bool waitFor(const function<bool()>& condition, const chrono::milliseconds timeout = chrono::seconds(5))
{
    const auto deadline = chrono::steady_clock::now() + test::scaledTestTimeout(timeout);
    while (!condition())
    {
        if (chrono::steady_clock::now() >= deadline)
        {
            return condition();
        }
        this_thread::sleep_for(20ms);
    }
    return true;
}

size_t storageRecordCount(const SServer& server, const RecordKind kind, const string& clientId)
{
    size_t                                     count = 0;
    const SStorageBackend                      backend = server->getStorageBackend();
    if (!backend || !backend->persistent())
    {
        return 0;
    }
    backend->forEach(storage::keyPrefix(kind, {clientId}),
                     [&count](const RecordKey&, const RecordData&)
                     {
                         ++count;
                     });
    return count;
}

} // namespace

class XMQ_ClientControlTests : public XMQ_ControlServiceTests
{
protected:
    CAudit            m_savedAudit;
    filesystem::path  m_directory;
    filesystem::path  m_auditPath;

    void SetUp() override
    {
        XMQ_ControlServiceTests::SetUp();
        const auto settings = server()->getSettings();
        m_savedAudit = settings->m_audit;
        m_directory = filesystem::temp_directory_path() /
                      ("xmq_client_control_" + to_string(::getpid()) + "_" + to_string(testClientSerial.load()));
        error_code ignored;
        filesystem::remove_all(m_directory, ignored);
        filesystem::create_directories(m_directory);
        m_auditPath = m_directory / "audit.log";
        settings->m_audit.m_enabled = true;
        settings->m_audit.m_path = m_auditPath.string().c_str();
        settings->m_audit.m_keep_days = 0;
    }

    void TearDown() override
    {
        const auto settings = server()->getSettings();
        settings->m_audit = m_savedAudit;
        error_code ignored;
        filesystem::remove_all(m_directory, ignored);
        XMQ_ControlServiceTests::TearDown();
    }

    HttpAuthentication signIn(const string& address = "127.0.0.1")
    {
        return HttpAuthentication("bearer " + Login("admin", "admin"), address.c_str());
    }

    shared_ptr<client::MqttClient> connectClient(const string& clientId, const bool cleanSession,
                                                 const shared_ptr<LastWillInfo>& lastWill = {})
    {
        auto client = make_shared<client::MqttClient>(logEngine());
        const client::ConnectParameters parameters {.m_lastWillInfo = lastWill, .m_cleanSession = cleanSession};
        const auto              reason = client->connect(Host("localhost", ServerTests_Suite::TestTcpPortNumber),
                                                         ConnectCredentials(clientId, "user", "secret"), parameters,
                                                         ProtocolVersion::MqttV5);
        EXPECT_EQ(ReasonCode::Success, reason) << "client " << clientId << " could not connect";
        return client;
    }

    CClientControlResponse callClientControl(HttpAuthentication& authentication, const char* action,
                                             const string& clientId, const string& topic = {}, int qos = -1,
                                             optional<bool> publishWill = nullopt)
    {
        CClientControl          request;
        CClientControlResponse response;
        request.m_action = action;
        request.m_client_id = clientId.c_str();
        if (!topic.empty())
        {
            request.m_topic = topic.c_str();
        }
        if (qos >= 0)
        {
            request.m_qos = qos;
        }
        if (publishWill)
        {
            request.m_publish_will = *publishWill;
        }
        m_controlService->ClientControl(request, response, &authentication);
        return response;
    }

    string readAuditLog() const
    {
        ifstream input(m_auditPath);
        stringstream text;
        text << input.rdbuf();
        return text.str();
    }
};

TEST_F(XMQ_ClientControlTests, disconnectClosesTheConnectionAndPublishesTheWillOnlyWhenRequested)
{
    auto authentication = signIn();
    const string willTopic = "client-control/will/" + to_string(++testClientSerial);
    const string willPayload = "client vanished";

    auto listener = connectClient(uniqueClientId("will-listener"), true);
    Semaphore willReceived;
    listener->onMessage([&willReceived, &willPayload](const SPublishMessage& message)
                        {
                            if (string(message->payload()) == willPayload)
                            {
                                willReceived.post();
                            }
                        });
    ASSERT_TRUE(test::subscribeAndWait(listener, Destination(client::MqttClient::getTopic(willTopic)),
                                       {}, chrono::seconds(5)));

    {
        const string clientId = uniqueClientId("disconnect-with-will");
        const auto   will = make_shared<LastWillInfo>(willTopic, willPayload, false);
        auto         client = connectClient(clientId, true, will);
        Semaphore    disconnected;
        client->onDisconnect([&disconnected](const SMessage&)
                             {
                                 disconnected.post();
                             });
        ASSERT_TRUE(client->isConnected());

        const auto response = callClientControl(authentication, "disconnect", clientId, {}, -1, true);
        ASSERT_TRUE(response.m_result.m_success.asBool()) << response.m_result.m_description.asString();
        EXPECT_TRUE(disconnected.wait_for(5s)) << "the client connection stayed open after disconnect";
        EXPECT_TRUE(willReceived.wait_for(5s)) << "the last will was not published when requested";
        client->disconnect();
    }

    {
        const string clientId = uniqueClientId("disconnect-without-will");
        const auto   will = make_shared<LastWillInfo>(willTopic, willPayload, false);
        auto         client = connectClient(clientId, true, will);
        Semaphore    disconnected;
        client->onDisconnect([&disconnected](const SMessage&)
                             {
                                 disconnected.post();
                             });
        ASSERT_TRUE(client->isConnected());

        const auto response = callClientControl(authentication, "disconnect", clientId, {}, -1, false);
        ASSERT_TRUE(response.m_result.m_success.asBool()) << response.m_result.m_description.asString();
        EXPECT_TRUE(disconnected.wait_for(5s)) << "the client connection stayed open after disconnect";
        EXPECT_FALSE(willReceived.wait_for(300ms)) << "the last will was published although it was not requested";
        client->disconnect();
    }

    listener->disconnect();
}

TEST_F(XMQ_ClientControlTests, deletePersistentSessionRemovesRecordAndQueuedMessages)
{
    auto         authentication = signIn();
    const string clientId = uniqueClientId("delete-persistent");
    const string topic = "client-control/queued/" + to_string(testClientSerial.load());
    const auto   backend = server()->getStorageBackend();
    ASSERT_TRUE(backend && backend->persistent()) << "this test needs persistent storage";

    {
        auto client = connectClient(clientId, false);
        ASSERT_TRUE(test::subscribeAndWait(client, topic, Qos::Qos1));
        client->disconnect();
    }
    ASSERT_TRUE(waitFor([&]
                        {
                            const auto session = server()->getClientSession(clientId);
                            return session && !session->isConnected();
                        }))
        << "the persistent session was not kept after the client disconnected";

    // Queue a message for the detached session so deletion has both a record and messages to remove.
    {
        auto publisher = connectClient(uniqueClientId("delete-publisher"), true);
        publisher->publish(client::MqttClient::getTopic(topic), Buffer("queued message"), Qos::Qos1);
        publisher->disconnect();
    }
    ASSERT_TRUE(waitFor([&]
                        {
                            return storageRecordCount(server(), RecordKind::SessionMessage, clientId) > 0;
                        }))
        << "the queued message was not stored for the detached session";

    const auto response = callClientControl(authentication, "delete_session", clientId);
    ASSERT_TRUE(response.m_result.m_success.asBool()) << response.m_result.m_description.asString();

    EXPECT_TRUE(waitFor([&]
                        {
                            return storageRecordCount(server(), RecordKind::Session, clientId) == 0 &&
                                   storageRecordCount(server(), RecordKind::SessionMessage, clientId) == 0 &&
                                   storageRecordCount(server(), RecordKind::SessionOwner, clientId) == 0;
                        }))
        << "session=" << storageRecordCount(server(), RecordKind::Session, clientId)
        << ", messages=" << storageRecordCount(server(), RecordKind::SessionMessage, clientId)
        << ", owner=" << storageRecordCount(server(), RecordKind::SessionOwner, clientId);
    EXPECT_EQ(nullptr, server()->getClientSession(clientId)) << "the deleted session is still in memory";

    // A new connection with the same id has a fresh session: no old subscriptions or queued messages.
    {
        auto client = connectClient(clientId, true);
        const auto session = server()->getClientSession(clientId);
        ASSERT_TRUE(session != nullptr);
        EXPECT_EQ(0U, session->subscriptionCount());
        const auto queue = session->getInflightQueue();
        EXPECT_TRUE(!queue || queue->size() == 0);
        client->disconnect();
    }
    EXPECT_TRUE(waitFor([&] { return server()->getClientSession(clientId) == nullptr; }));
}

TEST_F(XMQ_ClientControlTests, deleteConnectedPersistentSessionClosesClientAndRemovesRecord)
{
    auto         authentication = signIn();
    const string clientId = uniqueClientId("delete-connected");
    const string topic = "client-control/connected/" + to_string(testClientSerial.load());

    auto client = connectClient(clientId, false);
    ASSERT_TRUE(test::subscribeAndWait(client, topic, Qos::Qos1));
    Semaphore disconnected;
    client->onDisconnect([&disconnected](const SMessage&)
                         {
                             disconnected.post();
                         });
    ASSERT_TRUE(storageRecordCount(server(), RecordKind::Session, clientId) > 0);

    const auto response = callClientControl(authentication, "delete_session", clientId);
    ASSERT_TRUE(response.m_result.m_success.asBool()) << response.m_result.m_description.asString();
    EXPECT_TRUE(disconnected.wait_for(5s)) << "the connected client was not closed by session deletion";
    EXPECT_TRUE(waitFor([&]
                        {
                            return server()->getClientSession(clientId) == nullptr &&
                                   storageRecordCount(server(), RecordKind::Session, clientId) == 0 &&
                                   storageRecordCount(server(), RecordKind::SessionMessage, clientId) == 0;
                        }))
        << "the connected session or its stored record survived deletion";
    client->disconnect();
}

TEST_F(XMQ_ClientControlTests, subscriptionActionsListAddAndRemove)
{
    auto         authentication = signIn();
    const string clientId = uniqueClientId("subscriptions");
    const string existingTopic = "client-control/existing/" + to_string(testClientSerial.load());
    const string addedTopic = "client-control/added/" + to_string(testClientSerial.load());

    auto client = connectClient(clientId, false);
    ASSERT_TRUE(test::subscribeAndWait(client, existingTopic, Qos::Qos1));

    {
        const auto listed = callClientControl(authentication, "list_subscriptions", clientId);
        ASSERT_TRUE(listed.m_result.m_success.asBool()) << listed.m_result.m_description.asString();
        ASSERT_EQ(1U, listed.m_subscription.size());
        EXPECT_STREQ(existingTopic.c_str(), listed.m_subscription[0].m_topic.asString().c_str());
        EXPECT_EQ(1, listed.m_subscription[0].m_qos.asInteger());
    }

    {
        const auto added = callClientControl(authentication, "subscribe", clientId, addedTopic, 2);
        ASSERT_TRUE(added.m_result.m_success.asBool()) << added.m_result.m_description.asString();
        ASSERT_EQ(2U, added.m_subscription.size());
        ASSERT_EQ(2U, server()->getClientSession(clientId)->subscriptionCount());

        Semaphore messageReceived;
        string   receivedPayload;
        client->onMessage([&](const SPublishMessage& message)
                          {
                              receivedPayload = string(message->payload());
                              messageReceived.post();
                          });
        auto publisher = connectClient(uniqueClientId("subscription-publisher"), true);
        publisher->publish(client::MqttClient::getTopic(addedTopic), Buffer("added subscription works"), Qos::Qos1);
        EXPECT_TRUE(messageReceived.wait_for(5s)) << "the added subscription did not receive a publication";
        EXPECT_EQ("added subscription works", receivedPayload);
        publisher->disconnect();
    }

    {
        const auto removed = callClientControl(authentication, "unsubscribe", clientId, addedTopic);
        ASSERT_TRUE(removed.m_result.m_success.asBool()) << removed.m_result.m_description.asString();
        EXPECT_EQ(1U, server()->getClientSession(clientId)->subscriptionCount());

        const auto listed = callClientControl(authentication, "list_subscriptions", clientId);
        ASSERT_TRUE(listed.m_result.m_success.asBool());
        ASSERT_EQ(1U, listed.m_subscription.size());
        EXPECT_STREQ(existingTopic.c_str(), listed.m_subscription[0].m_topic.asString().c_str());

        const auto missing = callClientControl(authentication, "unsubscribe", clientId, addedTopic);
        EXPECT_FALSE(missing.m_result.m_success.asBool());
        EXPECT_NE(missing.m_result.m_description.asString().find("not subscribed"), string::npos)
            << missing.m_result.m_description.asString();

        const auto invalid = callClientControl(authentication, "subscribe", clientId, "bad/#/filter", 1);
        EXPECT_FALSE(invalid.m_result.m_success.asBool());
        EXPECT_NE(invalid.m_result.m_description.asString().find("invalid"), string::npos)
            << invalid.m_result.m_description.asString();
    }

    client->disconnect();
    ASSERT_TRUE(waitFor([&]
                        {
                            const auto session = server()->getClientSession(clientId);
                            return session && !session->isConnected();
                        }));
    EXPECT_TRUE(callClientControl(authentication, "delete_session", clientId).m_result.m_success.asBool());
}

TEST_F(XMQ_ClientControlTests, clientActionsAreAudited)
{
    auto         authentication = signIn("198.51.100.20");
    const string clientId = uniqueClientId("audited");
    const string topic = "client-control/audited/" + to_string(testClientSerial.load());

    auto client = connectClient(clientId, true);
    ASSERT_TRUE(callClientControl(authentication, "subscribe", clientId, topic, 1).m_result.m_success.asBool());
    ASSERT_TRUE(callClientControl(authentication, "unsubscribe", clientId, topic).m_result.m_success.asBool());
    ASSERT_TRUE(callClientControl(authentication, "disconnect", clientId).m_result.m_success.asBool());
    client->disconnect();

    const string deletedClientId = uniqueClientId("audited-delete");
    auto         deletedClient = connectClient(deletedClientId, false);
    ASSERT_TRUE(callClientControl(authentication, "delete_session", deletedClientId).m_result.m_success.asBool());
    deletedClient->disconnect();

    const auto log = readAuditLog();
    const auto expectRecord = [&](const string& operation, const string& target)
    {
        const auto needle = "\"operation\":\"client." + operation + "\"";
        const auto at = log.find(needle);
        ASSERT_NE(string::npos, at) << "missing audit operation " << needle << " in:\n" << log;
        const auto lineStart = log.rfind('\n', at);
        const auto lineEnd = log.find('\n', at);
        const auto line = log.substr(lineStart == string::npos ? 0 : lineStart + 1,
                                     lineEnd == string::npos ? string::npos
                                                             : lineEnd - (lineStart == string::npos ? 0 : lineStart + 1));
        EXPECT_NE(string::npos, line.find("\"user\":\"admin\"")) << line;
        EXPECT_NE(string::npos, line.find("\"source_address\":\"198.51.100.20\"")) << line;
        EXPECT_NE(string::npos, line.find("\"target\":\"" + target + "\"")) << line;
        EXPECT_NE(string::npos, line.find("\"result\":\"success\"")) << line;
    };
    expectRecord("subscribe", clientId + " " + topic);
    expectRecord("unsubscribe", clientId + " " + topic);
    expectRecord("disconnect", clientId);
    expectRecord("delete_session", deletedClientId);
}

TEST_F(XMQ_ClientControlTests, clientActionsAreRefusedWithoutManageSessionsPermission)
{
    auto& users = server()->getSettings()->userManager();
    const string username = uniqueClientId("non-admin");
    CUser        account;
    account.m_username = username.c_str();
    account.m_password = "Another-Pass1";
    account.m_is_enabled = true;
    users.addUser(account);
    users.setGroupsOf(username, Strings {"Default", "Administrators"});
    ASSERT_TRUE(users.isAdministrator(username));

    string token;
    ASSERT_NO_THROW({ token = Login(username, "Another-Pass1"); });
    // Demote the signed-in account after its token was issued: the token still validates the
    // password, but the control API must refuse every administrative action by a non-administrator.
    users.setGroupsOf(username, Strings {"Default"});
    ASSERT_FALSE(users.isAdministrator(username));

    HttpAuthentication authentication("bearer " + token);
    try
    {
        callClientControl(authentication, "disconnect", uniqueClientId("not-connected"));
        FAIL() << "a call missing the needed permission answered with a success";
    }
    catch (const sptk::HTTPException& e)
    {
        EXPECT_EQ(403U, e.statusCode()) << e.what();
        EXPECT_NE(string::npos, string(e.message()).find("Permission denied")) << e.what();
        EXPECT_NE(string::npos, string(e.message()).find("manage_sessions")) << e.what();
    }

    // Remove the temporary account; the suite's admin remains.
    users.removeUser(users.findUser(username));
}
