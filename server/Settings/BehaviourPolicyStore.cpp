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

#include "BehaviourPolicyStore.h"

#include <sptk5/Exception.h>

#include <cctype>
#include <stdexcept>

using namespace std;
using namespace sptk;

namespace {

inline string lower(const string& text)
{
    auto result = text;
    for (auto& character: result)
    {
        character = static_cast<char>(tolower(static_cast<unsigned char>(character)));
    }
    return result;
}

} // namespace

namespace xmq {

namespace {

constexpr const char* tableName = "xmq_behaviour_policy";
constexpr const char* columns = "id, name, enabled, kind, action, limit_per_second";

bool tableExists(DatabaseConnectionPool& database)
{
    try
    {
        const AutoDatabaseConnection connection(database);
        Query                        probe(connection.connection(), "SELECT count(*) FROM " + String(tableName));
        probe.open();
        probe.close();
        return true;
    }
    catch (const Exception&)
    {
        return false;
    }
}

} // namespace

BehaviourPolicyStore::BehaviourPolicyStore(shared_ptr<DatabaseConnectionPool> database)
    : m_database(std::move(database))
{
    if (!m_database)
    {
        throw sptk::Exception("BehaviourPolicyStore needs a database");
    }
}

void BehaviourPolicyStore::createSchema() const
{
    if (tableExists(*m_database))
    {
        return;
    }
    const auto driver = m_database->driverName().toLowerCase();
    String     suffix;
    String     idColumn;
    if (driver.starts_with("mysql") || driver.starts_with("mariadb"))
    {
        suffix = " ENGINE=InnoDB";
        idColumn = "id int NOT NULL AUTO_INCREMENT PRIMARY KEY,";
    }
    else if (driver.starts_with("sqlite") || driver.starts_with("sqlite3"))
    {
        idColumn = "id integer PRIMARY KEY AUTOINCREMENT,";
    }
    else
    {
        idColumn = "id serial NOT NULL PRIMARY KEY,";
    }
    const AutoDatabaseConnection connection(*m_database);
    Query                        statement(connection.connection(),
        "CREATE TABLE " + String(tableName) +
        " (" + idColumn +
        "  name varchar(200) NOT NULL,"
        "  enabled int NOT NULL DEFAULT 1,"
        "  kind varchar(20) NOT NULL,"
        "  action varchar(20) NOT NULL,"
        "  limit_per_second int NOT NULL DEFAULT 0,"
        "  CONSTRAINT uq_xmq_behaviour_policy_name UNIQUE (name))" + suffix);
    statement.exec();
}

BehaviourPolicyStore::Row BehaviourPolicyStore::readRow(sptk::Query& query)
{
    Row row;
    row.m_id = query["id"].asInt64();
    row.m_name = query["name"].asString();
    row.m_enabled = query["enabled"].asInt64() != 0;
    try
    {
        row.m_kind = kindFromName(query["kind"].asString());
        row.m_action = actionFromName(query["action"].asString());
    }
    catch (const Exception& error)
    {
        throw sptk::Exception("Behaviour policy with id " + to_string(row.m_id) +
                              " is not readable: " + error.what());
    }
    row.m_limitPerSecond = query["limit_per_second"].asInt64();
    return row;
}

vector<BehaviourPolicyStore::Row> BehaviourPolicyStore::list() const
{
    vector<Row> rows;
    if (!tableExists(*m_database))
    {
        return rows;
    }
    const AutoDatabaseConnection connection(*m_database);
    Query                        query(connection.connection(),
        "SELECT " + String(columns) + " FROM " + String(tableName) + " ORDER BY id");
    query.open();
    while (!query.eof())
    {
        rows.push_back(readRow(query));
        query.next();
    }
    query.close();
    return rows;
}

optional<BehaviourPolicyStore::Row> BehaviourPolicyStore::find(int id) const
{
    if (!tableExists(*m_database))
    {
        return nullopt;
    }
    const AutoDatabaseConnection connection(*m_database);
    Query                        query(connection.connection(),
        "SELECT " + String(columns) + " FROM " + String(tableName) + " WHERE id = :id");
    query.param("id") = id;
    query.open();
    if (query.eof())
    {
        query.close();
        return nullopt;
    }
    auto row = readRow(query);
    query.close();
    return row;
}

optional<BehaviourPolicyStore::Row> BehaviourPolicyStore::findEnabled(Kind kind) const
{
    for (const auto& row: list())
    {
        if (row.m_enabled && row.m_kind == kind)
        {
            return row;
        }
    }
    return nullopt;
}

bool BehaviourPolicyStore::nameTaken(const std::string& name, const int exceptId) const
{
    if (!tableExists(*m_database))
    {
        return false;
    }
    const AutoDatabaseConnection connection(*m_database);
    Query                        query(connection.connection(),
        "SELECT count(*) AS count FROM " + String(tableName) +
        " WHERE lower(name) = lower(:name) AND id != :except_id");
    query.param("name") = name;
    query.param("except_id") = exceptId;
    query.open();
    const auto count = query["count"].asInt64();
    query.close();
    return count > 0;
}

void BehaviourPolicyStore::validate(const Row& row, const std::vector<Row>& existing)
{
    if (row.m_name.empty())
    {
        throw sptk::Exception("A behaviour policy needs a name");
    }
    for (const auto& candidate: existing)
    {
        if (candidate.m_id != row.m_id &&
            lower(candidate.m_name) == lower(row.m_name))
        {
            throw sptk::Exception("A behaviour policy named '" + row.m_name + "' already exists");
        }
    }

    const auto kindTag = kindName(row.m_kind);
    const auto actionTag = actionName(row.m_action);
    if (row.m_kind == Kind::Duplicate)
    {
        if (row.m_action != Action::Allow && row.m_action != Action::Log && row.m_action != Action::Silent)
        {
            throw sptk::Exception("Unknown action '" + actionTag + "' for kind 'duplicate': expected allow, log or silent");
        }
        if (row.m_limitPerSecond != 0)
        {
            throw sptk::Exception("limit_per_second must be 0 for a duplicate policy, got " + to_string(row.m_limitPerSecond));
        }
    }
    else if (row.m_kind == Kind::PublishRate)
    {
        if (row.m_action != Action::Log && row.m_action != Action::Silent && row.m_action != Action::Disconnect)
        {
            throw sptk::Exception("Unknown action '" + actionTag + "' for kind 'publish_rate': expected log, silent or disconnect");
        }
        if (row.m_limitPerSecond < 1 || row.m_limitPerSecond > 2147483647)
        {
            throw sptk::Exception("limit_per_second must be between 1 and 2147483647 for a publish_rate policy, got " +
                                  to_string(row.m_limitPerSecond));
        }
    }

    if (row.m_enabled)
    {
        for (const auto& candidate: existing)
        {
            if (candidate.m_id != row.m_id && candidate.m_enabled && candidate.m_kind == row.m_kind)
            {
                throw sptk::Exception("An enabled " + kindTag + " behaviour policy already exists");
            }
        }
    }
}

int BehaviourPolicyStore::insert(const Row& row) const
{
    createSchema();
    validate(row, list());
    const AutoDatabaseConnection connection(*m_database);
    Query                        statement(connection.connection(),
        "INSERT INTO " + String(tableName) + " (name, enabled, kind, action, limit_per_second) VALUES (:name, :enabled, :kind, :action, :limit_per_second)");
    statement.param("name") = row.m_name;
    statement.param("enabled") = row.m_enabled ? 1 : 0;
    statement.param("kind") = kindName(row.m_kind);
    statement.param("action") = actionName(row.m_action);
    statement.param("limit_per_second") = row.m_limitPerSecond;
    statement.exec();
    // The pool does not expose lastInsertId() for every driver; the name is the canonical key,
    // and it is unique, so the id is asked for by that identity.
    Query added(connection.connection(),
                "SELECT id FROM " + String(tableName) + " WHERE name = :name");
    added.param("name") = row.m_name;
    added.open();
    if (added.eof())
    {
        added.close();
        throw sptk::Exception("Insert into '" + String(tableName) + "' returned no id");
    }
    const int id = added["id"].asInt64();
    added.close();
    return id;
}

void BehaviourPolicyStore::update(const Row& row) const
{
    createSchema();
    if (row.m_id <= 0)
    {
        throw sptk::Exception("A behaviour policy needs an id");
    }
    validate(row, list());
    const AutoDatabaseConnection connection(*m_database);
    Query                        statement(connection.connection(),
        "UPDATE " + String(tableName) + " SET name = :name, enabled = :enabled, kind = :kind, action = :action, limit_per_second = :limit_per_second WHERE id = :id");
    statement.param("name") = row.m_name;
    statement.param("enabled") = row.m_enabled ? 1 : 0;
    statement.param("kind") = kindName(row.m_kind);
    statement.param("action") = actionName(row.m_action);
    statement.param("limit_per_second") = row.m_limitPerSecond;
    statement.param("id") = row.m_id;
    statement.exec();
}

void BehaviourPolicyStore::setEnabled(int id, const bool enabled) const
{
    createSchema();
    auto row = find(id);
    if (!row.has_value())
    {
        throw sptk::Exception("No behaviour policy with id " + to_string(id));
    }
    auto prospective = *row;
    prospective.m_enabled = enabled;
    validate(prospective, list());
    const AutoDatabaseConnection connection(*m_database);
    Query                        statement(connection.connection(),
        "UPDATE " + String(tableName) + " SET enabled = :enabled WHERE id = :id");
    statement.param("enabled") = enabled ? 1 : 0;
    statement.param("id") = id;
    statement.exec();
}

void BehaviourPolicyStore::remove(int id) const
{
    createSchema();
    const AutoDatabaseConnection connection(*m_database);
    Query                        statement(connection.connection(),
        "DELETE FROM " + String(tableName) + " WHERE id = :id");
    statement.param("id") = id;
    statement.exec();
}

std::string BehaviourPolicyStore::kindName(Kind kind)
{
    switch (kind)
    {
        case Kind::Duplicate: return "duplicate";
        case Kind::PublishRate: return "publish_rate";
    }
    throw sptk::Exception("Unknown behaviour policy kind");
}

BehaviourPolicyStore::Kind BehaviourPolicyStore::kindFromName(const std::string& name)
{
    if (name == "duplicate") return Kind::Duplicate;
    if (name == "publish_rate") return Kind::PublishRate;
    throw sptk::Exception("Unknown kind '" + name + "': expected duplicate or publish_rate");
}

std::string BehaviourPolicyStore::actionName(Action action)
{
    switch (action)
    {
        case Action::Allow: return "allow";
        case Action::Log: return "log";
        case Action::Silent: return "silent";
        case Action::Disconnect: return "disconnect";
    }
    throw sptk::Exception("Unknown behaviour policy action");
}

BehaviourPolicyStore::Action BehaviourPolicyStore::actionFromName(const std::string& name)
{
    if (name == "allow") return Action::Allow;
    if (name == "log") return Action::Log;
    if (name == "silent") return Action::Silent;
    if (name == "disconnect") return Action::Disconnect;
    throw sptk::Exception("Unknown action '" + name + "'");
}

} // namespace xmq
