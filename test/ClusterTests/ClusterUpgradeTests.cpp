/*
╔══════════════════════════════════════════════════════════════════════════════╗
║                       XMQ Message QUEUE                                      ║
╟──────────────────────────────────────────────────────────────────────────────╢
║  copyright            © 1999-2026 by Alexey Parshin                          ║
║  email                alexeyp@gmail.com                                      ║
╟──────────────────────────────────────────────────────────────────────────────╢
║  This Source Code Form is subject to the terms of the Mozilla Public         ║
║  License, v. 2.0. If a copy of the MPL was not distributed with this         ║
║  file, You can obtain one at https://mozilla.org/MPL/2.0/.                   ║
╚══════════════════════════════════════════════════════════════════════════════╝
*/

#include "test/ClusterTests/ClusterTests.h"
#include "test/ClusterTests/TestCluster.h"
#include "server/Cluster/VersionCompatibility.h"
#include "service/CCluster.h"

#include <sptk5/xdoc/Document.h>

#include <gtest/gtest.h>

using namespace std;
using namespace sptk;
using namespace xmq;

namespace {

} // namespace

TEST(VersionCompatibilityTests, parsesAndAcceptsOneMinorWindow)
{
    using namespace xmq::cluster;
    XmqVersion parsed;
    ASSERT_TRUE(parseXmqVersion("1.2.5", parsed));
    EXPECT_EQ(1, parsed.major);
    EXPECT_EQ(2, parsed.minor);
    EXPECT_EQ(5, parsed.patch);
    EXPECT_FALSE(parseXmqVersion("", parsed));
    EXPECT_FALSE(parseXmqVersion("1", parsed));
    EXPECT_FALSE(parseXmqVersion("x.2.5", parsed));
    EXPECT_FALSE(parseXmqVersion("1.2.5.6", parsed));

    EXPECT_TRUE(versionsCompatible("1.2.5", "1.2.5"));
    EXPECT_TRUE(versionsCompatible("1.2.1", "1.2.9"));
    EXPECT_TRUE(versionsCompatible("1.2.5", "1.3.0"));
    EXPECT_TRUE(versionsCompatible("1.3.0", "1.2.5"));
    EXPECT_FALSE(versionsCompatible("1.2.5", "1.4.0"));
    EXPECT_FALSE(versionsCompatible("1.2.5", "2.2.5"));
    EXPECT_FALSE(versionsCompatible("1.2.5", "not-a-version"));
}

TEST_F(XMQ_ClusterTests, mixedVersionNodesRouteSubscriptionsAndMoveSessions)
{
    const auto primary = createNode("primary", 1880, true, {}, false, "1.2.5");
    const auto secondary = createNode("secondary", 1886, false, {}, false, "1.3.0");
    primary->getSettings()->m_cluster.m_enabled = true;
    secondary->getSettings()->m_cluster.m_enabled = true;

    secondary->attachToCluster(primary->getCluster()->getNodeHost());
    ASSERT_TRUE(TestCluster::waitFor([&]
                                     {
                                         return primary->cluster()->getConnectedNodeCount("^secondary$") == 1 &&
                                                secondary->cluster()->getConnectedNodeCount("^primary$") == 1;
                                     }, 10s)) << "A compatible mixed-version cluster did not form";

    const string topic = "upgrade/mixed/topic";
    const string clientId = "upgrade-mixed-client";

    auto subscriber = make_shared<client::MqttClient>(logEngine());
    ASSERT_EQ(ReasonCode::Success,
              subscriber->connect(Host("localhost", 1886), ConnectCredentials(clientId, "user", "secret"),
                                  {.m_cleanSession = false}, ProtocolVersion::MqttV5));
    subscriber->subscribe(Destination(client::MqttClient::getTopic(topic), SubscriptionOptions(Qos::Qos1)));
    ASSERT_TRUE(TestCluster::waitFor([&]
                                     {
                                         return primary->cluster()->getNodeSubscriptions("secondary").contains(topic);
                                     }, 5s)) << "The old-version node did not learn the new-version subscription";

    atomic_int received {0};
    subscriber->onMessage([&received](const SPublishMessage&) { ++received; });

    auto publisher = make_shared<client::MqttClient>(logEngine());
    ASSERT_EQ(ReasonCode::Success,
              publisher->connect(Host("localhost", 1880), ConnectCredentials("upgrade-mixed-publisher", "user", "secret"),
                                  {.m_cleanSession = true}, ProtocolVersion::MqttV5));
    publisher->publish(topic, "across-versions", Qos::Qos1);
    ASSERT_TRUE(TestCluster::waitFor([&] { return received >= 1; })) << "Mixed-version publication was not delivered";

    // Leave a queued message for the persistent session, then reconnect it on the other version.
    subscriber->disconnect();
    ASSERT_TRUE(TestCluster::waitFor([&]
                                     {
                                         const auto session = secondary->getClientSession(clientId);
                                         return session && !session->isConnected();
                                     }, 5s)) << "The persistent subscriber did not detach";
    publisher->publish(topic, "queued-while-offline", Qos::Qos1);
    this_thread::sleep_for(200ms);

    auto migrated = make_shared<client::MqttClient>(logEngine());
    atomic_int migratedReceived {0};
    migrated->onMessage([&migratedReceived](const SPublishMessage&) { ++migratedReceived; });
    ASSERT_EQ(ReasonCode::Success,
              migrated->connect(Host("localhost", 1880), ConnectCredentials(clientId, "user", "secret"),
                                {.m_cleanSession = false}, ProtocolVersion::MqttV5));
    ASSERT_TRUE(TestCluster::waitFor([&] { return migratedReceived >= 1; }, 5s))
        << "The session did not migrate from the new version to the old one with its queued message";
    ASSERT_TRUE(TestCluster::waitFor([&]
                                     {
                                         return secondary->cluster()->getNodeSubscriptions("primary").contains(topic);
                                     }, 5s)) << "The new-version node did not learn the migrated subscription";

    migrated->publish(topic, "after-migration", Qos::Qos1);
    ASSERT_TRUE(TestCluster::waitFor([&] { return migratedReceived >= 2; }, 5s));
    migrated->disconnect();
    publisher->disconnect();
}

TEST_F(XMQ_ClusterTests, incompatibleVersionNodeCannotJoin)
{
    const auto primary = createNode("primary", 1880, true, {}, false, "1.2.5");
    const auto future = createNode("future", 1886, false, {}, false, "1.6.0");
    primary->getSettings()->m_cluster.m_enabled = true;
    future->getSettings()->m_cluster.m_enabled = true;

    future->attachToCluster(primary->getCluster()->getNodeHost());
    EXPECT_EQ(0U, primary->cluster()->getConnectedNodeCount("^future$"))
        << "A node outside the compatibility window formed a cluster link";
    EXPECT_EQ(0U, future->cluster()->getConnectedNodeCount("^primary$"));
}

TEST(VersionCompatibilityTests, clusterJsonIgnoresUnknownFields)
{
    sptk::xdoc::Document document;
    document.load(sptk::String(R"({
        "storage_id": "storage-1",
        "cluster_id": "cluster-1",
        "future_top_level": {"anything": true},
        "this_node": {
            "node_name": "node",
            "host_port": "localhost:8883",
            "xmq_version": "1.2.5",
            "future_node_field": 42
        },
        "nodes": [{
            "node_name": "node",
            "host_port": "localhost:8883",
            "xmq_version": "1.3.0",
            "another_future_field": "ignored"
        }]
    })"));
    CCluster message;
    ASSERT_NO_THROW(message.load(document.root()));
    EXPECT_STREQ("node", message.m_this_node.m_node_name.asString().c_str());
    EXPECT_STREQ("1.2.5", message.m_this_node.m_xmq_version.asString().c_str());
    ASSERT_EQ(1U, message.m_nodes.size());
    EXPECT_STREQ("1.3.0", message.m_nodes[0].m_xmq_version.asString().c_str());
}
