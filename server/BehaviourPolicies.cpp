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

#include "BehaviourPolicies.h"

#include "Settings/BehaviourPolicyStore.h"
#include "Settings/Settings.h"

#include <memory>

using namespace std;

namespace xmq {

namespace {

BehaviourPolicies::DuplicateAction duplicateFallback(const Settings& settings)
{
    const auto& limits = settings.m_server_limits;
    if (limits.m_allow_duplicate_messages.asBool())
    {
        return BehaviourPolicies::DuplicateAction::Allow;
    }
    return limits.m_duplicate_action.asString() == "silent"
               ? BehaviourPolicies::DuplicateAction::Silent
               : BehaviourPolicies::DuplicateAction::Log;
}

BehaviourPolicies::RateAction rateFallback(const Settings& settings)
{
    const auto action = settings.m_server_limits.m_publish_rate_action.asString();
    if (action == "silent")
    {
        return BehaviourPolicies::RateAction::Silent;
    }
    if (action == "disconnect")
    {
        return BehaviourPolicies::RateAction::Disconnect;
    }
    return BehaviourPolicies::RateAction::Log;
}

int rateFallbackLimit(const Settings& settings)
{
    const auto& node = settings.m_server_limits.m_publish_rate_limit;
    return node.isNull() ? 0 : node.asInteger();
}

BehaviourPolicies::DuplicateAction duplicateFromRow(const BehaviourPolicyStore::Row& row)
{
    switch (row.m_action)
    {
        case BehaviourPolicyStore::Action::Allow: return BehaviourPolicies::DuplicateAction::Allow;
        case BehaviourPolicyStore::Action::Silent: return BehaviourPolicies::DuplicateAction::Silent;
        case BehaviourPolicyStore::Action::Log:
        default: return BehaviourPolicies::DuplicateAction::Log;
    }
}

BehaviourPolicies::RateAction rateFromRow(const BehaviourPolicyStore::Row& row)
{
    switch (row.m_action)
    {
        case BehaviourPolicyStore::Action::Silent: return BehaviourPolicies::RateAction::Silent;
        case BehaviourPolicyStore::Action::Disconnect: return BehaviourPolicies::RateAction::Disconnect;
        case BehaviourPolicyStore::Action::Log:
        default: return BehaviourPolicies::RateAction::Log;
    }
}

} // namespace

shared_ptr<const BehaviourPolicies> BehaviourPolicies::load(const Settings& settings,
                                                           shared_ptr<BehaviourPolicyStore> store,
                                                           string& warning)
{
    auto policies = make_shared<BehaviourPolicies>();

    // Fallback: server_limits governs each kind that has no enabled row. This is the shape of
    // a configuration that set only server_limits, and it must behave exactly as before.
    policies->m_duplicateAction = duplicateFallback(settings);
    policies->m_publishRateLimit = rateFallbackLimit(settings);
    policies->m_publishRateAction = rateFallback(settings);

    if (!store)
    {
        return policies;
    }

    try
    {
        store->createSchema();
        if (const auto duplicate = store->findEnabled(BehaviourPolicyStore::Kind::Duplicate); duplicate.has_value())
        {
            policies->m_duplicateAction = duplicateFromRow(*duplicate);
            policies->m_duplicatePolicyId = duplicate->m_id;
            policies->m_duplicatePolicyName = duplicate->m_name;
        }
        if (const auto rate = store->findEnabled(BehaviourPolicyStore::Kind::PublishRate); rate.has_value())
        {
            policies->m_publishRateLimit = rate->m_limitPerSecond;
            policies->m_publishRateAction = rateFromRow(*rate);
            policies->m_publishRatePolicyId = rate->m_id;
            policies->m_publishRatePolicyName = rate->m_name;
        }
    }
    catch (const exception& error)
    {
        // An unreadable store must not take the publish path down: fall back to server_limits and
        // announce the problem.
        warning = string("Managed behaviour policies unavailable: ") + error.what() +
                  ". Falling back to the server_limits configuration.";
        auto fallback = make_shared<BehaviourPolicies>();
        fallback->m_duplicateAction = duplicateFallback(settings);
        fallback->m_publishRateLimit = rateFallbackLimit(settings);
        fallback->m_publishRateAction = rateFallback(settings);
        return fallback;
    }
    return policies;
}

} // namespace xmq
