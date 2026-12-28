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
 * @brief The managed ingress JSON Schema policies, in the shared cluster configuration database.
 *
 * Unlike ConfigurationStore (rows per node), schema policies are cluster-wide: every node reads
 * the same policies, so a publish is validated the same way wherever it lands. The publish path
 * never touches this store; it is only read when policies are (re)loaded at start or after a
 * management action.
 */
class SchemaPolicyStore
{
public:
    /// Actions a policy can take when a payload does not validate.
    enum class Action
    {
        Reject = 0,
        Redirect = 1,
        Drop = 2,
        Disconnect = 3
    };

    struct Row
    {
        int                       m_id {0};
        std::string               m_name;
        bool                      m_enabled {true};
        std::string               m_topicFilter;
        std::string               m_schemaJson;
        Action                    m_action {Action::Reject};
        std::string               m_redirectTopic;
        std::string               m_userProperties; ///< Newline-separated key=value pairs added on redirect.
    };

    SchemaPolicyStore(std::shared_ptr<sptk::DatabaseConnectionPool> database);

    /// Creates the table when it is not there yet. Called at every load, like the other stores.
    void createSchema() const;

    [[nodiscard]] std::vector<Row> list() const;
    [[nodiscard]] std::optional<Row> find(int id) const;
    [[nodiscard]] bool nameTaken(const std::string& name, int exceptId = -1) const;

    /// Throws on validation or duplicate name. Returns the new id.
    int insert(const Row& row) const;
    void update(const Row& row) const;
    void setEnabled(int id, bool enabled) const;
    void remove(int id) const;

    [[nodiscard]] static std::string actionName(Action action);
    [[nodiscard]] static Action actionFromName(const std::string& name);

private:
    [[nodiscard]] static Row readRow(sptk::Query& query);

    std::shared_ptr<sptk::DatabaseConnectionPool> m_database;
};

} // namespace xmq
