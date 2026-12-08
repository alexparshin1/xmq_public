#include "SqlWriter.h"

#include <sptk5/db/Query.h>
#include <sptk5/db/Transaction.h>

#include <stdexcept>
#include <vector>

namespace persistence_bench {

namespace {

/// The record column, per driver. PostgreSQL has a byte string type and SQLite calls the same
/// thing a blob; neither is CHAR, which is what a default Variant would become.
const char* recordType(const Backend backend)
{
    return backend == Backend::PostgreSQL ? "bytea" : "blob";
}

std::string createTableSql(const Backend backend, const std::string& table)
{
    return "CREATE TABLE IF NOT EXISTS " + table +
           " (session_id BIGINT NOT NULL, seq BIGINT NOT NULL, record " + recordType(backend) +
           " NOT NULL, PRIMARY KEY (session_id, seq))";
}

} // namespace

int SqlWriter::groupLimit(const Backend backend)
{
    // SQLite builds a compound SELECT out of the rows and caps it at 500 terms; the variable
    // limit (32766 on current builds) would allow far more. PostgreSQL has no compound limit and
    // 65535 parameters, which at three columns is 21845 rows - 5000 keeps the statement sane.
    return backend == Backend::SQLite3 ? 400 : 5000;
}

SqlWriter::SqlWriter(const std::shared_ptr<sptk::DatabaseConnectionPool>& pool,
                     const Backend backend,
                     const std::string& table,
                     const int batch,
                     const std::string& sync)
    : m_backend(backend)
    , m_table(table)
    , m_connection(std::make_shared<sptk::AutoDatabaseConnection>(*pool))
    , m_insert(std::make_unique<sptk::BulkQuery>(
          m_connection->connection(), sptk::String(table), sptk::String(),
          sptk::Strings{"session_id", "seq", "record"},
          static_cast<size_t>(std::min(batch, groupLimit(backend)))))
{
    applySync(sync);
}

void SqlWriter::applySync(const std::string& sync)
{
    if (sync.empty() || sync == "default")
        return;

    std::string sql;
    if (m_backend == Backend::SQLite3)
    {
        // journal_mode is a property of the file, synchronous of the connection: both are set
        // here so that a run states its durability in its own output rather than inheriting it.
        const auto pragma = sync == "off" ? "OFF" : sync == "normal" ? "NORMAL" : "FULL";
        sptk::Query journal(m_connection->connection(), sptk::String("PRAGMA journal_mode = WAL"));
        journal.exec();
        sql = std::string("PRAGMA synchronous = ") + pragma;
    }
    else
    {
        const auto level = sync == "off" ? "off" : sync == "normal" ? "local" : sync == "remote" ? "remote_apply" : "on";
        sql = std::string("SET synchronous_commit = ") + level;
    }

    sptk::Query query(m_connection->connection(), sptk::String(sql));
    query.exec();
}

void SqlWriter::createTable(const std::shared_ptr<sptk::DatabaseConnectionPool>& pool,
                            const Backend backend,
                            const std::string& table)
{
    sptk::AutoDatabaseConnection connection(*pool);
    sptk::Query                  query(connection.connection(), sptk::String(createTableSql(backend, table)));
    query.exec();
}

void SqlWriter::writeBatch(std::span<const Record> batch)
{
    std::vector<std::vector<sptk::Variant>> rows;
    rows.reserve(batch.size());
    for (const auto& record: batch)
    {
        std::vector<sptk::Variant> row;
        row.reserve(3);
        row.emplace_back(record.session);
        row.emplace_back(record.sequence);
        row.emplace_back(sptk::Buffer(record.data));
        rows.push_back(std::move(row));
    }

    // One transaction per batch: BulkQuery splits the rows into statements of groupLimit, and
    // without this each of those statements would commit on its own on an autocommit connection.
    sptk::Transaction transaction(m_connection);
    transaction.begin();
    m_insert->insertRows(rows);
    transaction.commit();
}

void SqlWriter::erase()
{
    sptk::Query query(m_connection->connection(), sptk::String("DELETE FROM " + m_table));
    query.exec();
}

int64_t SqlWriter::verify()
{
    sptk::Query query(m_connection->connection(), sptk::String("SELECT count(*) FROM " + m_table));
    query.open();
    const auto count = query.eof() ? 0 : query[0].asInteger();
    query.close();
    return count;
}

std::string SqlWriter::describe() const
{
    return backendName(m_backend) + ", table " + m_table + ", one transaction per batch, " +
           std::to_string(groupLimit(m_backend)) + " rows per statement";
}

} // namespace persistence_bench
