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

#include "ClusterTests/ClusterTests.h"
#include "ClusterTests/TestCluster.h"
#include "server/Settings/TransformationPolicyStore.h"

#include <gtest/gtest.h>

using namespace std;
using namespace sptk;
using namespace xmq;

TEST_F(XMQ_ClusterTests, transformationPolicyNotificationMakesThePeerReload)
{
    const TestCluster cluster(2);
    const auto        primary = cluster[0];
    const auto        secondary = cluster[1];
    ASSERT_TRUE(primary->getCluster());
    ASSERT_TRUE(secondary->getCluster());

    const auto pool = secondary->getSettings()->accountsPool();
    ASSERT_TRUE(pool);
    TransformationPolicyStore store(pool);
    store.createSchema();

    TransformationPolicyStore::Row row;
    row.m_name = "cluster-transformation-policy-" + to_string(chrono::steady_clock::now().time_since_epoch().count());
    row.m_enabled = true;
    row.m_topicFilter = "cluster-transform/" + row.m_name + "/+";
    row.m_script = "return payload + ':peer';";
    const auto id = store.insert(row);

    const auto findRule = [](const shared_ptr<const PublishTransformations>& policies, const string& name)
    {
        if (!policies)
            return false;
        for (const auto& stat: policies->stats())
            if (stat.name == name)
                return true;
        return false;
    };
    EXPECT_FALSE(findRule(secondary->publishTransformations(), row.m_name));
    EXPECT_FALSE(findRule(primary->publishTransformations(), row.m_name));

    primary->getCluster()->notifyTransformationPoliciesChanged();
    EXPECT_TRUE(TestCluster::waitFor([&]
                                    {
                                        return findRule(secondary->publishTransformations(), row.m_name);
                                    }))
        << "the peer did not re-read its transformation store after the notification";

    store.remove(id);
    secondary->reloadTransformationPolicies();
}
