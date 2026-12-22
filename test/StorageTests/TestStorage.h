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

#include "../../server/ClientSession/ClientSessionThreadManager.h"
#include "common/DirectoryNames.h"
#include "server/Server.h"
#include "storage/RedisStorage.h"
#include "storage/StorageBackend.h"
#include <chrono>
#include <memory>
#include <optional>
#include <vector>
#include <sptk5/cutils>

namespace xmq {

/**
 * @brief Test-only raw Redis connection for the Redis-specific suites.
 *
 * Backend-neutral tests inspect stored state through StorageBackend (storageGet/storageCount/
 * storageKeys). Only the facade, lane and cluster tests, which assert on the physical Redis
 * layout or configure Redis itself, use these raw connections.
 */
[[nodiscard]] sptk::SRedisConnect testRedisConnection(const SRedisStorage& redisStorage);

/// Test-only raw connection to a configured (not yet decoded) URL.
[[nodiscard]] sptk::SRedisConnect testRedisConnection(const sptk::URL& configuredUrl);

/// Synchronous test read through StorageBackend; nullopt when absent or not answered in time.
[[nodiscard]] std::optional<sptk::Buffer> storageGet(const SStorageBackend& backend, const RecordKey& key,
                                                     std::chrono::milliseconds timeout = std::chrono::seconds(5));

/// All logical keys under a prefix, through StorageBackend::forEach.
[[nodiscard]] std::vector<RecordKey> storageKeys(const SStorageBackend& backend, std::string_view prefix);

/// Number of logical records under a prefix, through StorageBackend::forEach.
[[nodiscard]] size_t storageCount(const SStorageBackend& backend, std::string_view prefix);

/// The first field value under a prefix, or nullopt when empty. Convenient for one-record lookups.
[[nodiscard]] std::optional<sptk::Buffer> storageFirst(const SStorageBackend& backend, std::string_view prefix);

/// Key/value pairs under a prefix, in backend order.
[[nodiscard]] std::vector<std::pair<RecordKey, sptk::Buffer>> storageEntries(const SStorageBackend& backend,
                                                                             std::string_view prefix);

class XMQ_EXPORT TestStorage
{
public:
    /**
     * @brief Constructor.
     */
    TestStorage(const SServer& server, bool cleanSession = true);

    TestStorage(const TestStorage&) = delete;
    TestStorage(TestStorage&&) = delete;
    TestStorage& operator=(const TestStorage&) = delete;
    TestStorage& operator=(TestStorage&&) = delete;

    /**
     * @brief Destructor.
     */
    ~TestStorage();

    size_t countSessionSubscriptions(const std::string& topicName, const SClientSession& session = {}) const;

    void createDefaultSession(bool cleanSession);
    void releaseDefaultSession();

    SStorage storage() const
    {
        return m_storage;
    }

    void connect() const;

    void disconnect() const
    {
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
        m_storage->disconnect();
    }

    SClientSession session() const
    {
        return m_session;
    }

private:
    SServer              m_server;
    SStorage             m_storage;
    sptk::FileLogEngine  m_logEngine {"TestStorage.log"};
    ClientSessionThreads m_nullThreads;
    SClientSession       m_session;

    void loadSubscriptions();
};

} // namespace xmq
