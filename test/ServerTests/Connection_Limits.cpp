/**
 * @file Connection_Limits.cpp
 * @brief Tests for the process-wide limits: global_max_clients, global_max_connections and
 * persistent_client_expiration.
 */

#include "base/MessageProperties.h"
#include "client/MqttClient.h"
#include "test/ServerTests/ServerTests.h"
#include "test/ServerTests_Suite.h"
#include "test/TestTimeout.h"

#include <gtest/gtest.h>
#include <sptk5/cnet>
#include <sptk5/cutils>

using namespace std;
using namespace sptk;
using namespace xmq;

namespace {

class XMQ_ConnectionLimitsTests
    : public ServerTests_Suite
{
};

/// Waits until predicate() holds or the deadline passes; returns whether it held.
template<typename Predicate>
bool waitFor(Predicate predicate, const chrono::milliseconds& timeout)
{
    const auto deadline = chrono::steady_clock::now() + test::scaledTestTimeout(timeout);
    while (chrono::steady_clock::now() < deadline)
    {
        if (predicate())
        {
            return true;
        }
        this_thread::sleep_for(10ms);
    }
    return predicate();
}

/// Restores a server-limit field when the test ends, whatever the assertions did: a failing
/// check must not leak the mutated limit into the suites that run after this one.
class LimitGuard
{
public:
    explicit LimitGuard(WSInteger& field) : m_field(field), m_previous(field.asInteger())
    {
    }

    ~LimitGuard()
    {
        m_field = m_previous;
    }

    LimitGuard(const LimitGuard&) = delete;
    LimitGuard& operator=(const LimitGuard&) = delete;

private:
    WSInteger& m_field;
    int m_previous;
};

/**
 * A client's own Session Expiry Interval wins over persistent_client_expiration, including 0xFFFFFFFF.
 */
TEST_F(XMQ_ConnectionLimitsTests, ClientSessionExpiryIntervalWins)
{
    auto& limit = server()->getSettings()->m_server_limits.m_persistent_client_expiration;
    LimitGuard guard(limit);
    limit = 1;

    const string clientId = XMQ_ServerTests::makeTestNames().m_publisherClientId;
    auto properties = make_shared<MessageProperties>();
    properties->setProperty(Property::SessionExpiryInterval, 0xFFFFFFFFu);

    auto client = make_shared<client::MqttClient>(logEngine());
    EXPECT_EQ(ReasonCode::Success,
              client->connect(Host("localhost", TestTcpPortNumber), ConnectCredentials(clientId, "user", "secret"),
                              {.m_cleanSession = false}, ProtocolVersion::MqttV5, properties));
    ASSERT_TRUE(server()->getClientSession(clientId) != nullptr);

    client->disconnect();
    // The server limit would have removed it after 1 second; the client's own value keeps it.
    this_thread::sleep_for(1300ms);
    EXPECT_TRUE(server()->getClientSession(clientId) != nullptr) << "the client's Session Expiry Interval did not win";

    // Clean it up: the session is kept alive by its own expiry, so remove it through the manager.
    if (const auto session = server()->getClientSession(clientId))
    {
        server()->removeClientSession(session);
    }
}

/**
 * At the connection limit a new client is refused with ServerBusy (v5) and ErrorServerNotAvailable
 * (v3.1.1); after a disconnect the next one is allowed through.
 */
TEST_F(XMQ_ConnectionLimitsTests, ConnectionLimitRefusesNewClients)
{
    auto& limit = server()->getSettings()->m_server_limits.m_global_max_connections;
    LimitGuard guard(limit);
    limit = 1;

    // Each call hands out a fresh name; the sessions to clean up are named once and kept.
    const string firstClientId = XMQ_ServerTests::makeTestNames().m_publisherClientId;
    const string secondClientId = XMQ_ServerTests::makeTestNames().m_publisherClientId;
    const string thirdClientId = XMQ_ServerTests::makeTestNames().m_publisherClientId;

    auto first = make_shared<client::MqttClient>(logEngine());
    EXPECT_EQ(ReasonCode::Success,
              first->connect(Host("localhost", TestTcpPortNumber), ConnectCredentials(firstClientId, "user", "secret"),
                             {.m_cleanSession = false}, ProtocolVersion::MqttV5));

    // At the limit, a new client is refused - with ServerBusy on v5 and ErrorServerNotAvailable
    // on v3.1.1.
    auto second = make_shared<client::MqttClient>(logEngine());
    EXPECT_EQ(ReasonCode::ServerBusy,
              second->connect(Host("localhost", TestTcpPortNumber), ConnectCredentials(secondClientId, "user", "secret"),
                              {.m_cleanSession = false}, ProtocolVersion::MqttV5));

    auto third = make_shared<client::MqttClient>(logEngine());
    EXPECT_EQ(ReasonCode::ErrorServerNotAvailable,
              third->connect(Host("localhost", TestTcpPortNumber), ConnectCredentials(thirdClientId, "user", "secret"),
                             {.m_cleanSession = false}, ProtocolVersion::MqttV311));

    // Once the counted session is gone, the next client is allowed through.
    first->disconnect();
    EXPECT_TRUE(waitFor([this] { return server()->systemStatistics()->connectedClients() == 0; }, 2s));

    EXPECT_EQ(ReasonCode::Success,
              second->connect(Host("localhost", TestTcpPortNumber), ConnectCredentials(secondClientId, "user", "secret"),
                              {.m_cleanSession = false}, ProtocolVersion::MqttV5));

    second->disconnect();
    EXPECT_TRUE(waitFor([this] { return server()->systemStatistics()->connectedClients() == 0; }, 2s));
    if (const auto session = server()->getClientSessionManager()->find(firstClientId))
    {
        server()->removeClientSession(session);
    }
    if (const auto session = server()->getClientSessionManager()->find(secondClientId))
    {
        server()->removeClientSession(session);
    }
}

/**
 * A takeover of an already-counted session is not a new connection: at the limit it succeeds.
 */
TEST_F(XMQ_ConnectionLimitsTests, TakeoverAtLimitSucceeds)
{
    auto& limit = server()->getSettings()->m_server_limits.m_global_max_connections;
    LimitGuard guard(limit);
    limit = 1;

    const string clientId = XMQ_ServerTests::makeTestNames().m_publisherClientId;
    auto first = make_shared<client::MqttClient>(logEngine());
    EXPECT_EQ(ReasonCode::Success,
              first->connect(Host("localhost", TestTcpPortNumber), ConnectCredentials(clientId, "user", "secret"),
                             {.m_cleanSession = false}, ProtocolVersion::MqttV5));

    auto second = make_shared<client::MqttClient>(logEngine());
    EXPECT_EQ(ReasonCode::Success,
              second->connect(Host("localhost", TestTcpPortNumber), ConnectCredentials(clientId, "user", "secret"),
                              {.m_cleanSession = false}, ProtocolVersion::MqttV5));

    // One session, one live connection: the takeover swapped connections, it did not add one.
    EXPECT_EQ(1, server()->systemStatistics()->connectedClients());

    second->disconnect();
    EXPECT_TRUE(waitFor([this] { return server()->systemStatistics()->connectedClients() == 0; }, 2s));
    if (const auto session = server()->getClientSession(clientId))
    {
        server()->removeClientSession(session);
    }
}

/**
 * At the client limit a new client id is refused, while a reconnect of an existing session is not.
 */
TEST_F(XMQ_ConnectionLimitsTests, ClientLimitRefusesNewClients)
{
    auto& limit = server()->getSettings()->m_server_limits.m_global_max_clients;
    LimitGuard guard(limit);
    limit = 1;

    const string clientIdA = XMQ_ServerTests::makeTestNames().m_publisherClientId;
    const string clientIdB = XMQ_ServerTests::makeTestNames().m_publisherClientId;

    auto clientA = make_shared<client::MqttClient>(logEngine());
    EXPECT_EQ(ReasonCode::Success,
              clientA->connect(Host("localhost", TestTcpPortNumber), ConnectCredentials(clientIdA, "user", "secret"),
                               {.m_cleanSession = false}, ProtocolVersion::MqttV5));

    // The session is kept when A disconnects: it is now a detached session, and still counted.
    clientA->disconnect();
    EXPECT_TRUE(waitFor([this] { return server()->systemStatistics()->connectedClients() == 0; }, 2s));

    // A new client id at the limit is refused, seeing A's kept session as the count it is up
    // against.
    auto clientB = make_shared<client::MqttClient>(logEngine());
    EXPECT_EQ(ReasonCode::ServerBusy,
              clientB->connect(Host("localhost", TestTcpPortNumber), ConnectCredentials(clientIdB, "user", "secret"),
                               {.m_cleanSession = false}, ProtocolVersion::MqttV5));
    EXPECT_EQ(1, server()->getClientSessionManager()->clientCount())
        << "the refused client must see the kept session of A as the count it is up against";

    // Reconnecting the session that is already counted is not a new client.
    auto clientA2 = make_shared<client::MqttClient>(logEngine());
    EXPECT_EQ(ReasonCode::Success,
              clientA2->connect(Host("localhost", TestTcpPortNumber), ConnectCredentials(clientIdA, "user", "secret"),
                                {.m_cleanSession = false}, ProtocolVersion::MqttV5));

    clientA2->disconnect();
    EXPECT_TRUE(waitFor([this] { return server()->systemStatistics()->connectedClients() == 0; }, 2s));
    if (const auto session = server()->getClientSession(clientIdA))
    {
        server()->removeClientSession(session);
    }
}

/**
 * A limit of 0 means unlimited.
 */
TEST_F(XMQ_ConnectionLimitsTests, ZeroLimitIsUnlimited)
{
    auto& clientLimit = server()->getSettings()->m_server_limits.m_global_max_clients;
    auto& connectionLimit = server()->getSettings()->m_server_limits.m_global_max_connections;
    LimitGuard guardClients(clientLimit);
    LimitGuard guardConnections(connectionLimit);
    clientLimit = 0;
    connectionLimit = 0;

    // Several sessions connect at once without refusal: 0 means no limit, not refusal.
    const string firstClientId = XMQ_ServerTests::makeTestNames().m_publisherClientId;
    const string secondClientId = XMQ_ServerTests::makeTestNames().m_publisherClientId;
    auto first = make_shared<client::MqttClient>(logEngine());
    EXPECT_EQ(ReasonCode::Success,
              first->connect(Host("localhost", TestTcpPortNumber), ConnectCredentials(firstClientId, "user", "secret"),
                             {.m_cleanSession = false}, ProtocolVersion::MqttV5));

    auto second = make_shared<client::MqttClient>(logEngine());
    EXPECT_EQ(ReasonCode::Success,
              second->connect(Host("localhost", TestTcpPortNumber), ConnectCredentials(secondClientId, "user", "secret"),
                              {.m_cleanSession = false}, ProtocolVersion::MqttV5));

    first->disconnect();
    second->disconnect();
    EXPECT_TRUE(waitFor([this] { return server()->systemStatistics()->connectedClients() == 0; }, 2s));
    if (const auto session = server()->getClientSessionManager()->find(firstClientId))
    {
        server()->removeClientSession(session);
    }
    if (const auto session = server()->getClientSessionManager()->find(secondClientId))
    {
        server()->removeClientSession(session);
    }
}

/**
 * persistent_client_expiration removes a detached session after the deadline.
 */
TEST_F(XMQ_ConnectionLimitsTests, PersistentClientExpirationRemovesDetachedSession)
{
    auto& limit = server()->getSettings()->m_server_limits.m_persistent_client_expiration;
    LimitGuard guard(limit);
    limit = 1;

    const string clientId = XMQ_ServerTests::makeTestNames().m_publisherClientId;
    auto client = make_shared<client::MqttClient>(logEngine());
    EXPECT_EQ(ReasonCode::Success,
              client->connect(Host("localhost", TestTcpPortNumber), ConnectCredentials(clientId, "user", "secret"),
                              {.m_cleanSession = false}, ProtocolVersion::MqttV5));
    ASSERT_TRUE(server()->getClientSession(clientId) != nullptr);

    client->disconnect();
    // The session is kept when the client leaves: detached, and still there until its deadline.
    EXPECT_TRUE(waitFor([this] { return server()->systemStatistics()->connectedClients() == 0; }, 2s));
    ASSERT_TRUE(server()->getClientSession(clientId) != nullptr)
        << "the detached session must be kept until persistent_client_expiration runs out";
    EXPECT_TRUE(waitFor([this, clientId] { return server()->getClientSession(clientId) == nullptr; }, 5s));
}

/**
 * A clean-start session is not subject to persistent_client_expiration.
 */
TEST_F(XMQ_ConnectionLimitsTests, CleanStartSessionIsUnaffected)
{
    auto& limit = server()->getSettings()->m_server_limits.m_persistent_client_expiration;
    LimitGuard guard(limit);
    limit = 1;

    const string clientId = XMQ_ServerTests::makeTestNames().m_publisherClientId;
    auto client = make_shared<client::MqttClient>(logEngine());
    EXPECT_EQ(ReasonCode::Success,
              client->connect(Host("localhost", TestTcpPortNumber), ConnectCredentials(clientId, "user", "secret"),
                              {.m_cleanSession = true}, ProtocolVersion::MqttV5));
    ASSERT_TRUE(server()->getClientSession(clientId) != nullptr);

    client->disconnect();
    this_thread::sleep_for(1300ms);
    // Gone, not expired: a clean-start session leaves no session behind at all.
    EXPECT_TRUE(server()->getClientSession(clientId) == nullptr);
}

} // namespace
