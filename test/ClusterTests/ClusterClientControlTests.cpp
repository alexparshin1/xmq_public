/*
 * This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at https://mozilla.org/MPL/2.0/.
 */

#include "test/ClusterTests/ClusterTests.h"
#include "test/ClusterTests/TestCluster.h"
#include "test/SubscribeAndWait.h"
#include "storage/StorageBackend.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <thread>

using namespace std;
using namespace sptk;
using namespace xmq;

namespace {

atomic<unsigned long long> clusterTestSerial {0};

ClientControlRequest clientRequest(const ClientAction action, const string& clientId,
                                   const string& topic = {}, const int qos = 0,
                                   const bool publishWill = false)
{
    ClientControlRequest request;
    request.action = action;
    request.clientId = clientId;
    request.topic = topic;
    request.qos = qos;
    request.publishWill = publishWill;
    return request;
}

bool hasSubscription(const ClientControlResult& result, const string& topic, const int qos)
{
    return ranges::any_of(result.subscriptions, [&](const ClientSubscriptionDescription& subscription)
                          {
                              return subscription.topic == topic && subscription.qos == qos;
                          });
}

} // namespace

/**
 * Confirm that an administrative action sent to a node that does not hold the session is routed to
 * the owning node and changes the real client session there.
 */
TEST_F(XMQ_ClusterTests, clientActionsRouteToTheOwningNode)
{
    TestCluster        cluster(2);
    const string       clientId = "cluster-client-control-" + to_string(::getpid()) + "-" +
                                  to_string(++clusterTestSerial);
    const string       existingTopic = "cluster/client-control/existing-" + to_string(clusterTestSerial.load());
    const string       addedTopic = "cluster/client-control/added-" + to_string(clusterTestSerial.load());

    auto client = cluster.connect(0, clientId, false);
    ASSERT_TRUE(test::subscribeAndWait(client, existingTopic, Qos::Qos1));
    ASSERT_TRUE(TestCluster::waitFor([&]
                                     {
                                         const auto session = cluster[0]->getClientSession(clientId);
                                         return session && session->subscriptionCount() == 1 &&
                                                cluster[0]->getCluster()->connectedPeerCount() >= 1 &&
                                                cluster[1]->getCluster()->connectedPeerCount() >= 1;
                                     }, chrono::seconds(10)))
        << "the cluster mesh did not finish linking its peers";

    // Node 1 does not hold the session; it must resolve node 0 as the owner and ask it.
    const auto listed = cluster[1]->clientControl(clientRequest(ClientAction::ListSubscriptions, clientId));
    ASSERT_TRUE(listed.success) << listed.error;
    EXPECT_TRUE(hasSubscription(listed, existingTopic, 1)) << "the owner's subscriptions were not listed through node 1";

    const auto added = cluster[1]->clientControl(clientRequest(ClientAction::Subscribe, clientId, addedTopic, 2));
    ASSERT_TRUE(added.success) << added.error;
    EXPECT_TRUE(hasSubscription(added, addedTopic, 2));
    ASSERT_TRUE(TestCluster::waitFor([&]
                                     {
                                         const auto session = cluster[0]->getClientSession(clientId);
                                         return session && session->isSubscribed(addedTopic);
                                     }))
        << "the owner did not install the subscription sent through node 1";

    const auto removed = cluster[1]->clientControl(clientRequest(ClientAction::Unsubscribe, clientId, addedTopic));
    ASSERT_TRUE(removed.success) << removed.error;
    EXPECT_FALSE(hasSubscription(removed, addedTopic, 2));
    ASSERT_TRUE(TestCluster::waitFor([&]
                                     {
                                         const auto session = cluster[0]->getClientSession(clientId);
                                         return session && !session->isSubscribed(addedTopic);
                                     }))
        << "the owner did not remove the subscription sent through node 1";

    const auto disconnected = cluster[1]->clientControl(clientRequest(ClientAction::Disconnect, clientId));
    ASSERT_TRUE(disconnected.success) << disconnected.error;
    ASSERT_TRUE(TestCluster::waitFor([&] { return !client->isConnected(); }))
        << "the client stayed connected although the owner was asked through node 1 to disconnect it";

    // The session is persistent, so it remains detached on node 0 until deleted through node 1.
    ASSERT_TRUE(cluster[0]->getClientSession(clientId) != nullptr);
    const auto deleted = cluster[1]->clientControl(clientRequest(ClientAction::DeleteSession, clientId));
    ASSERT_TRUE(deleted.success) << deleted.error;
    ASSERT_TRUE(TestCluster::waitFor([&] { return cluster[0]->getClientSession(clientId) == nullptr; }))
        << "the owner kept the session after it was deleted through node 1";

    const auto backend = cluster[0]->getStorageBackend();
    if (backend && backend->persistent())
    {
        auto countRecords = [&](const RecordKind kind)
        {
            size_t count = 0;
            backend->forEach(storage::keyPrefix(kind, {clientId}),
                             [&count](const RecordKey&, const RecordData&)
                             {
                                 ++count;
                             });
            return count;
        };
        EXPECT_TRUE(TestCluster::waitFor([&]
                                         {
                                             return countRecords(RecordKind::Session) == 0 &&
                                                    countRecords(RecordKind::SessionMessage) == 0 &&
                                                    countRecords(RecordKind::SessionOwner) == 0;
                                         }))
            << "the stored session survived deletion through node 1";
    }
}
