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

#include "TransformationPolicyStore.h"

#include <sptk5/Exception.h>

using namespace std;
using namespace sptk;

namespace {

constexpr const char* tableName = "xmq_transformation_policy";
constexpr const char* columns = "id, name, enabled, topic_filter, script";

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

namespace xmq {

TransformationPolicyStore::TransformationPolicyStore(shared_ptr<DatabaseConnectionPool> database)
    : m_database(std::move(database))
{
    if (!m_database)
    {
        throw sptk::Exception("TransformationPolicyStore needs a database");
    }
}

void TransformationPolicyStore::createSchema() const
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
        "  topic_filter TEXT NOT NULL,"
        "  script TEXT NOT NULL,"
        "  CONSTRAINT uq_xmq_transformation_policy_name UNIQUE (name))" + suffix);
    statement.exec();
}

void TransformationPolicyStore::validate(const Row& row)
{
    if (row.m_name.empty())
    {
        throw sptk::Exception("A transformation policy needs a name");
    }
    if (row.m_topicFilter.empty())
    {
        throw sptk::Exception("A transformation policy needs a topic filter");
    }
    if (row.m_script.empty())
    {
        throw sptk::Exception("A transformation policy needs a script");
    }
}

vector<TransformationPolicyStore::Row> TransformationPolicyStore::list() const
{
    vector<Row> rows;
    if (!tableExists(*m_database))
    {
        return rows;
    }
    const AutoDatabaseConnection connection(*m_database);
    // Creation order is evaluation order, the same rule as the managed ingress schema policies.
    Query                        query(connection.connection(),
        "SELECT " + String(columns) + " FROM " + String(tableName) + " ORDER BY id");
    query.open();
    while (!query.eof())
    {
        Row row;
        row.m_id = query["id"].asInt64();
        row.m_name = query["name"].asString();
        row.m_enabled = query["enabled"].asInt64() != 0;
        row.m_topicFilter = query["topic_filter"].asString();
        row.m_script = query["script"].asString();
        rows.push_back(std::move(row));
        query.next();
    }
    query.close();
    return rows;
}

optional<TransformationPolicyStore::Row> TransformationPolicyStore::find(int id) const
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
    Row row;
    row.m_id = query["id"].asInt64();
    row.m_name = query["name"].asString();
    row.m_enabled = query["enabled"].asInt64() != 0;
    row.m_topicFilter = query["topic_filter"].asString();
    row.m_script = query["script"].asString();
    query.close();
    return row;
}

bool TransformationPolicyStore::nameTaken(const std::string& name, const int exceptId) const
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

int TransformationPolicyStore::insert(const Row& row) const
{
    createSchema();
    validate(row);
    if (nameTaken(row.m_name))
    {
        throw sptk::Exception("A transformation policy named '" + row.m_name + "' already exists");
    }
    const AutoDatabaseConnection connection(*m_database);
    Query                        statement(connection.connection(),
        "INSERT INTO " + String(tableName) + " (name, enabled, topic_filter, script) VALUES (:name, :enabled, :topic_filter, :script)");
    statement.param("name") = row.m_name;
    statement.param("enabled") = row.m_enabled ? 1 : 0;
    statement.param("topic_filter") = row.m_topicFilter;
    statement.param("script") = row.m_script;
    statement.exec();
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

void TransformationPolicyStore::update(const Row& row) const
{
    createSchema();
    if (row.m_id <= 0)
    {
        throw sptk::Exception("A transformation policy needs an id");
    }
    validate(row);
    if (nameTaken(row.m_name, row.m_id))
    {
        throw sptk::Exception("A transformation policy named '" + row.m_name + "' already exists");
    }
    const AutoDatabaseConnection connection(*m_database);
    Query                        statement(connection.connection(),
        "UPDATE " + String(tableName) + " SET name = :name, enabled = :enabled, topic_filter = :topic_filter, script = :script WHERE id = :id");
    statement.param("name") = row.m_name;
    statement.param("enabled") = row.m_enabled ? 1 : 0;
    statement.param("topic_filter") = row.m_topicFilter;
    statement.param("script") = row.m_script;
    statement.param("id") = row.m_id;
    statement.exec();
}

void TransformationPolicyStore::setEnabled(int id, const bool enabled) const
{
    createSchema();
    const AutoDatabaseConnection connection(*m_database);
    Query                        statement(connection.connection(),
        "UPDATE " + String(tableName) + " SET enabled = :enabled WHERE id = :id");
    statement.param("enabled") = enabled ? 1 : 0;
    statement.param("id") = id;
    statement.exec();
}

void TransformationPolicyStore::remove(int id) const
{
    createSchema();
    const AutoDatabaseConnection connection(*m_database);
    Query                        statement(connection.connection(),
        "DELETE FROM " + String(tableName) + " WHERE id = :id");
    statement.param("id") = id;
    statement.exec();
}

} // namespace xmq
