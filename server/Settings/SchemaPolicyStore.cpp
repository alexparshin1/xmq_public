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

#include "SchemaPolicyStore.h"

#include <sptk5/Exception.h>

#include <stdexcept>

using namespace std;
using namespace sptk;

namespace xmq {

namespace {

constexpr const char* tableName = "xmq_schema_policy";
constexpr const char* columns = "id, name, enabled, topic_filter, schema_json, action, redirect_topic, user_properties";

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

SchemaPolicyStore::SchemaPolicyStore(shared_ptr<DatabaseConnectionPool> database)
    : m_database(std::move(database))
{
    if (!m_database)
    {
        throw sptk::Exception("SchemaPolicyStore needs a database");
    }
}

void SchemaPolicyStore::createSchema() const
{
    if (tableExists(*m_database))
    {
        // Added with the drop/disconnect actions and user properties: an installation from
        // before this needs the column, a fresh table already has it and the ALTER throws.
        try
        {
            const AutoDatabaseConnection connection(*m_database);
            Query alter(connection.connection(),
                        "ALTER TABLE " + String(tableName) + " ADD COLUMN user_properties TEXT");
            alter.exec();
        }
        catch (const Exception&)
        {
            // Column already exists.
        }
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
        "  schema_json TEXT NOT NULL,"
        "  action varchar(20) NOT NULL DEFAULT 'reject',"
        "  redirect_topic TEXT NOT NULL,"
        "  user_properties TEXT NOT NULL,"
        "  CONSTRAINT uq_xmq_schema_policy_name UNIQUE (name))" + suffix);
    statement.exec();
}

SchemaPolicyStore::Row SchemaPolicyStore::readRow(sptk::Query& query)
{
    Row row;
    row.m_id = query["id"].asInt64();
    row.m_name = query["name"].asString();
    row.m_enabled = query["enabled"].asInt64() != 0;
    row.m_topicFilter = query["topic_filter"].asString();
    row.m_schemaJson = query["schema_json"].asString();
    row.m_action = actionFromName(query["action"].asString());
    row.m_redirectTopic = query["redirect_topic"].asString();
    row.m_userProperties = query["user_properties"].isNull() ? std::string() : std::string(query["user_properties"].asString());
    return row;
}

vector<SchemaPolicyStore::Row> SchemaPolicyStore::list() const
{
    vector<Row> rows;
    if (!tableExists(*m_database))
    {
        return rows;
    }
    const AutoDatabaseConnection connection(*m_database);
    // Creation order, which is also the order the publish path evaluates the rules in: the
    // legacy file import keeps the file's order and a policy added later never jumps ahead of
    // one already deciding a payload.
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

optional<SchemaPolicyStore::Row> SchemaPolicyStore::find(int id) const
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

bool SchemaPolicyStore::nameTaken(const std::string& name, const int exceptId) const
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

int SchemaPolicyStore::insert(const Row& row) const
{
    createSchema();
    if (row.m_name.empty())
    {
        throw sptk::Exception("A schema policy needs a name");
    }
    if (nameTaken(row.m_name))
    {
        throw sptk::Exception("A schema policy named '" + row.m_name + "' already exists");
    }
    const AutoDatabaseConnection connection(*m_database);
    Query                        statement(connection.connection(),
        "INSERT INTO " + String(tableName) + " (name, enabled, topic_filter, schema_json, action, redirect_topic, user_properties) VALUES (:name, :enabled, :topic_filter, :schema_json, :action, :redirect_topic, :user_properties)");
    statement.param("name") = row.m_name;
    statement.param("enabled") = row.m_enabled ? 1 : 0;
    statement.param("topic_filter") = row.m_topicFilter;
    statement.param("schema_json") = row.m_schemaJson;
    statement.param("action") = actionName(row.m_action);
    statement.param("redirect_topic") = row.m_redirectTopic;
    statement.param("user_properties") = row.m_userProperties;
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

void SchemaPolicyStore::update(const Row& row) const
{
    createSchema();
    if (row.m_id <= 0)
    {
        throw sptk::Exception("A schema policy needs an id");
    }
    if (row.m_name.empty())
    {
        throw sptk::Exception("A schema policy needs a name");
    }
    if (nameTaken(row.m_name, row.m_id))
    {
        throw sptk::Exception("A schema policy named '" + row.m_name + "' already exists");
    }
    const AutoDatabaseConnection connection(*m_database);
    Query                        statement(connection.connection(),
        "UPDATE " + String(tableName) + " SET name = :name, enabled = :enabled, topic_filter = :topic_filter, schema_json = :schema_json, action = :action, redirect_topic = :redirect_topic, user_properties = :user_properties WHERE id = :id");
    statement.param("name") = row.m_name;
    statement.param("enabled") = row.m_enabled ? 1 : 0;
    statement.param("topic_filter") = row.m_topicFilter;
    statement.param("schema_json") = row.m_schemaJson;
    statement.param("action") = actionName(row.m_action);
    statement.param("redirect_topic") = row.m_redirectTopic;
    statement.param("user_properties") = row.m_userProperties;
    statement.param("id") = row.m_id;
    statement.exec();
}

void SchemaPolicyStore::setEnabled(int id, const bool enabled) const
{
    createSchema();
    const AutoDatabaseConnection connection(*m_database);
    Query                        statement(connection.connection(),
        "UPDATE " + String(tableName) + " SET enabled = :enabled WHERE id = :id");
    statement.param("enabled") = enabled ? 1 : 0;
    statement.param("id") = id;
    statement.exec();
}

void SchemaPolicyStore::remove(int id) const
{
    createSchema();
    const AutoDatabaseConnection connection(*m_database);
    Query                        statement(connection.connection(),
        "DELETE FROM " + String(tableName) + " WHERE id = :id");
    statement.param("id") = id;
    statement.exec();
}

std::string SchemaPolicyStore::actionName(Action action)
{
    switch (action)
    {
    case Action::Redirect:
        return "redirect";
    case Action::Drop:
        return "drop";
    case Action::Disconnect:
        return "disconnect";
    case Action::Reject:
        return "reject";
    }
    return "reject";
}

SchemaPolicyStore::Action SchemaPolicyStore::actionFromName(const std::string& name)
{
    if (name == "redirect")
    {
        return Action::Redirect;
    }
    if (name == "drop")
    {
        return Action::Drop;
    }
    if (name == "disconnect")
    {
        return Action::Disconnect;
    }
    if (name == "reject" || name.empty())
    {
        return Action::Reject;
    }
    throw sptk::Exception("Unknown schema policy action '" + name + "'");
}

} // namespace xmq
