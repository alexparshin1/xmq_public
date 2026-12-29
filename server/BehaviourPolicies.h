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

#pragma once

#include <memory>
#include <string>

namespace xmq {

class Settings;
class BehaviourPolicyStore;

/**
 * @brief The effective behaviour policies for a node, as an immutable snapshot.
 *
 * The publish path reads only this: never the store, never the database. One row of each kind
 * (the enabled one) governs that kind; when no enabled row exists the snapshot holds the
 * server_limits fallback, so a configuration that set only server_limits behaves exactly as
 * before managed policies existed.
 */
class BehaviourPolicies
{
public:
    /// Effective duplicate handling: allow accepts the retransmission (counted as always),
    /// log refuses and writes the Info line, silent refuses without the line.
    enum class DuplicateAction
    {
        Allow,
        Log,
        Silent
    };

    /// Effective rate-limit action: log refuses and writes the line, silent refuses silently,
    /// disconnect drops the session.
    enum class RateAction
    {
        Log,
        Silent,
        Disconnect
    };

    /// 0 means the rate limit is off.
    int                    m_publishRateLimit {0};
    RateAction             m_publishRateAction {RateAction::Log};
    DuplicateAction        m_duplicateAction {DuplicateAction::Log};

    /// Source rows for counters and audit: 0/empty means the server_limits fallback.
    int                    m_duplicatePolicyId {0};
    std::string            m_duplicatePolicyName;
    int                    m_publishRatePolicyId {0};
    std::string            m_publishRatePolicyName;

    [[nodiscard]] int duplicatePolicyId() const { return m_duplicatePolicyId; }
    [[nodiscard]] int publishRatePolicyId() const { return m_publishRatePolicyId; }

    static std::shared_ptr<const BehaviourPolicies> load(const Settings& settings,
                                                          std::shared_ptr<BehaviourPolicyStore> store,
                                                          std::string& warning);
};

} // namespace xmq
