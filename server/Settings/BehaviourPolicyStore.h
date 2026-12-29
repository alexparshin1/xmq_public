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

#include <sptk5/cdatabase>

#include <optional>
#include <string>
#include <vector>

namespace xmq {

/**
 * @brief The managed behaviour policies, in the shared cluster configuration database.
 *
 * Unlike ConfigurationStore (rows per node), behaviour policies are cluster-wide: every node reads
 * the same policies, so a publish is judged the same way wherever it lands. The publish path never
 * touches this store; it is only read when the policies are (re)loaded at start or after a
 * management action.
 *
 * Two kinds exist: `duplicate` (retransmitted-publish handling) and `publish_rate` (per-client
 * publish rate limit). At most one enabled policy per kind; a disabled or absent policy falls
 * back to the server_limits keys, exactly as before managed policies existed.
 */
class BehaviourPolicyStore
{
public:
    /// Kinds of managed policy.
    enum class Kind
    {
        Duplicate,
        PublishRate
    };

    /// What a policy of a given kind does when the policy fires.
    enum class Action
    {
        Allow = 0,   /// duplicate only: accept the retransmission
        Log = 1,     /// duplicate or publish_rate: refuse and log
        Silent = 2,  /// duplicate or publish_rate: refuse without logging
        Disconnect = 3 /// publish_rate only: disconnect the session
    };

    struct Row
    {
        int                    m_id {0};
        std::string            m_name;
        bool                   m_enabled {true};
        Kind                   m_kind {Kind::Duplicate};
        Action                 m_action {Action::Log};
        int                    m_limitPerSecond {0};
    };

    BehaviourPolicyStore(std::shared_ptr<sptk::DatabaseConnectionPool> database);

    /// Creates the table when it is not there yet. Called at every load, like the other stores.
    void createSchema() const;

    [[nodiscard]] std::vector<Row> list() const;
    [[nodiscard]] std::optional<Row> find(int id) const;
    [[nodiscard]] std::optional<Row> findEnabled(Kind kind) const;
    [[nodiscard]] bool nameTaken(const std::string& name, int exceptId = -1) const;

    /// Validates the row (name, kind/action per kind, limit range, at most one enabled
    /// policy per kind) and inserts it. Returns the new id.
    int insert(const Row& row) const;
    void update(const Row& row) const;
    void setEnabled(int id, bool enabled) const;
    void remove(int id) const;

    [[nodiscard]] static std::string kindName(Kind kind);
    [[nodiscard]] static Kind kindFromName(const std::string& name);
    [[nodiscard]] static std::string actionName(Action action);
    [[nodiscard]] static Action actionFromName(const std::string& name);

private:
    [[nodiscard]] static Row readRow(sptk::Query& query);
    /// Throws when the row is invalid; validates against the store's own rows for the
    /// one-enabled-per-kind rule.
    static void validate(const Row& row, const std::vector<Row>& existing);

    std::shared_ptr<sptk::DatabaseConnectionPool> m_database;
};

} // namespace xmq
