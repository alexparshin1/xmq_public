#pragma once

#include "Options.h"
#include "Writer.h"

#include <sptk5/db/AutoDatabaseConnection.h>
#include <sptk5/db/BulkQuery.h>

#include <memory>

namespace persistence_bench {

/// Writes records as rows of a SQL table: (session_id, seq, record). One batch is one
/// transaction, and therefore one commit - the shape a SQL backend of the broker would use, and
/// the only shape in which a database reaches the tens of thousands of records a second it is
/// capable of.
///
/// The batch is also where the drivers part company: a multi-row statement is built out of
/// UNION ALL terms, and SQLite refuses more than 500 of those ("too many terms in compound
/// SELECT") while PostgreSQL has no such limit. A batch larger than the driver's group size is
/// therefore split across several statements inside the same transaction, so the measured unit
/// stays one commit whatever the driver.
class SqlWriter final : public Writer
{
public:
    SqlWriter(const std::shared_ptr<sptk::DatabaseConnectionPool>& pool,
              Backend backend, const std::string& table, int batch, const std::string& sync);

    void writeBatch(std::span<const Record> batch) override;
    void erase() override;
    [[nodiscard]] std::string describe() const override;
    [[nodiscard]] int64_t verify() override;

    /// Rows one statement may carry, per driver.
    [[nodiscard]] static int groupLimit(Backend backend);

    /// Creates the table if it does not exist.
    static void createTable(const std::shared_ptr<sptk::DatabaseConnectionPool>& pool,
                            Backend backend, const std::string& table);

private:
    void applySync(const std::string& sync);

    Backend                          m_backend;
    std::string                      m_table;
    sptk::DatabaseConnection         m_connection;
    std::unique_ptr<sptk::BulkQuery> m_insert;
};

} // namespace persistence_bench
