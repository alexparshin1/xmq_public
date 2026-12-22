/*
╔══════════════════════════════════════════════════════════════════════════════╗
║                       XMQ Message QUEUE                                      ║
╟──────────────────────────────────────────────────────────────────────────────╢
║  copyright            © 1999-2026 by Alexey Parshin                          ║
║  email                alexeyp@gmail.com                                      ║
║  code review                                                                 ║
╟──────────────────────────────────────────────────────────────────────────────╢
║  This Source Code Form is subject to the terms of the Mozilla Public         ║
║  License, v. 2.0. If a copy of the MPL was not distributed with this         ║
║  file, You can obtain one at https://mozilla.org/MPL/2.0/.                   ║
╚══════════════════════════════════════════════════════════════════════════════╝
*/

#pragma once

#include "StorageBackend.h"

#include <sptk5/db/AutoDatabaseConnection.h>
#include <sptk5/db/DatabaseConnectionPool.h>

#include <atomic>
#include <memory>
#include <mutex>
#include <string>

namespace xmq {

class Server;

/**
 * @brief SQL storage backend: one implementation over SQLite, PostgreSQL and MySQL.
 *
 * Records are rows of one table keyed by the encoded logical record address (hashed for the
 * unique lookup, with kind/owner/field kept for prefix iteration). The backend is single-node:
 * cluster coordination is not implemented, so capabilities().cluster is false.
 */
class XMQ_EXPORT SQLStorage final
    : public StorageBackend
{
public:
    enum class Dialect
    {
        SQLite,
        PostgreSQL,
        MySQL
    };

    /**
     * @brief Constructor.
     * @param uri              Full SQL connection URI (sqlite3://, postgresql://, mysql://).
     * @param server           XMQ server.
     * @param connectionPoolSize Number of database connections in the pool.
     * @param cleanStart       If true, clear this node's state on connect.
     */
    SQLStorage(std::string uri, Server* server, size_t connectionPoolSize, bool cleanStart);
    ~SQLStorage() override;

    SQLStorage(const SQLStorage&) = delete;
    SQLStorage& operator=(const SQLStorage&) = delete;

    /// The dialect named by a storage URI, or nullopt when the scheme is not SQL.
    [[nodiscard]] static std::optional<Dialect> dialectOf(std::string_view uri);

    void connect() override;
    void disconnect() override;
    void initialize(bool cleanStart) override;
    [[nodiscard]] bool persistent() const override
    {
        return true;
    }
    [[nodiscard]] bool isConnected() const override;

    void get(const RecordKey& key, const RecordCallback& done) override;
    void put(const RecordKey& key, const RecordData& record, const Completion& done = {}) override;
    void erase(const RecordKey& key, const Completion& done = {}) override;
    void writeBatch(std::span<const BatchItem> batch, const Completion& done = {}) override;
    void eraseBatch(std::span<const RecordKey> keys, const Completion& done = {}) override;
    void prepareDurable() override;
    void applyBatch(std::span<const BatchOperation> operations) override;
    void fenceDurable() override;
    void forEach(std::string_view keyPrefix,
                 const std::function<void(const RecordKey&, const RecordData&)>& visit) override;
    void clearNode() override;
    void clearAll() override;
    [[nodiscard]] sptk::DateTime now() const override;
    [[nodiscard]] Capabilities capabilities() const override;

private:
    [[nodiscard]] std::shared_ptr<sptk::DatabaseConnectionPool> pool() const;
    void ensureSchema(sptk::DatabaseConnectionPool& pool) const;
    void clearNode(sptk::DatabaseConnectionPool& pool) const;
    void putRow(const sptk::AutoDatabaseConnection& connection, const RecordKey& key, const RecordData& record) const;
    void eraseRow(const sptk::AutoDatabaseConnection& connection, const RecordKey& key) const;

    std::string m_uri;
    Dialect     m_dialect;
    Server*     m_server {nullptr};
    size_t      m_poolSize {1};
    bool        m_cleanStart {false};
    std::atomic_bool m_connected {false};
    std::atomic_bool m_durable {false};
    mutable std::mutex m_mutex;
    std::shared_ptr<sptk::DatabaseConnectionPool> m_pool;
};

} // namespace xmq
