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

#include "ClusterTests/ClusterTests.h"
#include "ClusterTests/TestCluster.h"
#include "server/Settings/BehaviourPolicyStore.h"

#include <gtest/gtest.h>

using namespace std;
using namespace sptk;
using namespace xmq;

namespace {

} // namespace

/**
 * Confirm that a behaviour-policy change travels down the cluster as an invitation to look, and
 * that the invited node re-reads its own store instead of receiving the row.
 *
 * Setup: Two nodes. One row is inserted directly into the secondary node's store, without any
 * notification. The primary node then broadcasts behaviour_policies_changed.
 * Verification: The secondary's snapshot picks up the row within its wait window, and neither
 * node's behaviour depends on the row arriving on the wire.
 */
TEST_F(XMQ_ClusterTests, behaviourPolicyNotificationMakesThePeerReload)
{
    const TestCluster cluster(2);
    const auto        primary = cluster[0];
    const auto        secondary = cluster[1];
    ASSERT_TRUE(primary->getCluster());
    ASSERT_TRUE(secondary->getCluster());

    const auto pool = secondary->getSettings()->accountsPool();
    ASSERT_TRUE(pool);
    BehaviourPolicyStore store(pool);

    // No other duplicate policy may be enabled: the row below must be the one to observe.
    for (const auto& existing : store.list())
    {
        if (existing.m_enabled)
        {
            store.setEnabled(existing.m_id, false);
        }
    }

    BehaviourPolicyStore::Row row;
    row.m_name = "cluster-behaviour-policy-" + to_string(chrono::steady_clock::now().time_since_epoch().count());
    row.m_enabled = true;
    row.m_kind = BehaviourPolicyStore::Kind::Duplicate;
    row.m_action = BehaviourPolicyStore::Action::Silent;
    row.m_limitPerSecond = 0;
    const auto id = store.insert(row);

    // Neither node has been reloaded yet: the secondary's snapshot is still the startup one.
    EXPECT_NE(row.m_name, std::string(secondary->behaviourPolicies()->m_duplicatePolicyName.c_str()));
    EXPECT_NE(row.m_name, std::string(primary->behaviourPolicies()->m_duplicatePolicyName.c_str()));

    primary->getCluster()->notifyBehaviourPoliciesChanged();

    EXPECT_TRUE(TestCluster::waitFor([&]
                                    {
                                        return std::string(secondary->behaviourPolicies()->m_duplicatePolicyName.c_str()) == row.m_name;
                                    }))
        << "the peer did not re-read its store after the notification";

    store.remove(id);
    secondary->reloadBehaviourPolicies();
}
