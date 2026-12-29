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
 * @brief Managed payload transformation policies in the shared configuration database.
 *
 * A transformation policy matches MQTT topic filters and rewrites the payload of matching
 * publishes with a sandboxed ECMAScript function. Policies are cluster-wide: every node reads
 * the same rows and applies them in creation order. The publish path never touches this store;
 * it reads an immutable compiled snapshot built at start and after a management action.
 */
class TransformationPolicyStore
{
public:
    struct Row
    {
        int         m_id {0};
        std::string m_name;
        bool        m_enabled {true};
        std::string m_topicFilter;
        std::string m_script;
    };

    TransformationPolicyStore(std::shared_ptr<sptk::DatabaseConnectionPool> database);

    /// Creates the table when it is not there yet. Called at every load, like the other stores.
    void createSchema() const;

    [[nodiscard]] std::vector<Row> list() const;
    [[nodiscard]] std::optional<Row> find(int id) const;
    [[nodiscard]] bool nameTaken(const std::string& name, int exceptId = -1) const;

    /// Validates the row and inserts it. Returns the new id.
    int insert(const Row& row) const;
    void update(const Row& row) const;
    void setEnabled(int id, bool enabled) const;
    void remove(int id) const;

private:
    static void validate(const Row& row);

    std::shared_ptr<sptk::DatabaseConnectionPool> m_database;
};

} // namespace xmq
