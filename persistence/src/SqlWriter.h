#pragma once

#include "Options.h"
#include "Writer.h"

#include <sptk5/db/AutoDatabaseConnection.h>
#include <sptk5/db/BulkQuery.h>

#include <atomic>
#include <memory>

namespace persistence_bench {

/// Writes records as rows of a SQL table, in the shape a SQL backend of the broker would use:
///
///     record_id   BIGSERIAL PRIMARY KEY      -- the row the broker deletes on acknowledgement
///     session_id  BIGINT NOT NULL            -- indexed: restoring a session reads by it
///     record      BYTEA NOT NULL             -- the packed record
///
/// plus an index on session_id. Both exist for the reason they exist in the broker: without the
/// key a delete cannot find its row, and without the session index restoring a node scans the
/// table. Neither is free, and an insert measured on a table without them is a measurement of a
/// table nobody would run.
///
/// One batch is one transaction, and therefore one commit. The batch is also where the drivers
/// part company: a multi-row statement is built out of UNION ALL terms, and SQLite refuses more
/// than 500 of those ("too many terms in compound SELECT") while PostgreSQL has no such limit. A
/// batch larger than the driver's group size is therefore split across statements inside the same
/// transaction, so the measured unit stays one commit whatever the driver.
class SqlWriter final : public Writer
{
public:
    /// nextId is shared by every writer thread and hands out the record ids. The tool assigns them
    /// itself instead of reading them back with RETURNING: SPTK's BulkQuery loses every batch after
    /// the first when it is asked for inserted ids and the query object is reused, and building a
    /// fresh one per batch costs an order of magnitude. The index a SERIAL primary key maintains is
    /// the same index this insert maintains; what is missing is one sequence call per row.
    SqlWriter(const std::shared_ptr<sptk::DatabaseConnectionPool>& pool,
              Backend backend, const std::string& table, int batch, const std::string& sync,
              std::atomic<int64_t>* nextId = nullptr);

    void writeBatch(std::span<const Record> batch, std::vector<int64_t>* insertedIds) override;
    void deleteBatch(std::span<const int64_t> ids) override;
    [[nodiscard]] bool deletesById() const override
    {
        return true;
    }
    void erase() override;
    [[nodiscard]] std::string describe() const override;
    [[nodiscard]] int64_t verify() override;

    /// The largest record id already in the table, so a run that keeps its rows continues past it.
    [[nodiscard]] static int64_t maxId(const std::shared_ptr<sptk::DatabaseConnectionPool>& pool,
                                       const std::string& table);

    /// Rows one statement may carry, per driver.
    [[nodiscard]] static int groupLimit(Backend backend);

    /// Creates the table and its indexes. With recreate the table is dropped first, which is how
    /// a run starts clean and how a schema change reaches an existing database file.
    static void createTable(const std::shared_ptr<sptk::DatabaseConnectionPool>& pool,
                            Backend backend, const std::string& table, bool recreate);

    /// Drops the table and its indexes.
    static void dropTable(const std::shared_ptr<sptk::DatabaseConnectionPool>& pool,
                          const std::string& table);

private:
    void applySync(const std::string& sync);

    std::atomic<int64_t>*            m_nextId;
    Backend                          m_backend;
    std::string                      m_table;
    sptk::DatabaseConnection         m_connection;
    std::unique_ptr<sptk::BulkQuery> m_insert;
    std::unique_ptr<sptk::BulkQuery> m_delete;
};

} // namespace persistence_bench
