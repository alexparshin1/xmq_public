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

#include "Storage.h"
#include "server/Server.h"
#include "server/Settings/UriSecret.h"

#include <sptk5/cutils>

using namespace std;
using namespace xmq;
using namespace sptk;

namespace {
// Long enough that the round trip costs nothing in aggregate, short enough that host clock drift
// between samples stays far inside any lease margin built on top of this.
constexpr auto ClockResampleInterval = std::chrono::seconds(30);
} // namespace

DateTime Storage::getCurrentTime() const
{
    return DateTime::Now() + storageClockOffset();
}

chrono::milliseconds Storage::storageClockOffset() const
{
    const scoped_lock lock(m_clockMutex);

    const auto localNow = DateTime::Now();
    if (!m_clockSampledAt.zero() && localNow - m_clockSampledAt < ClockResampleInterval)
    {
        return m_clockOffset;
    }

    // The clock belongs to the storage backend now, and it may not exist yet: Storage is
    // constructed before it (Server's member order), and a node without persistence has none at
    // all. Host time stands in until one appears.
    const SStorageBackend backend = m_server ? m_server->getStorageBackend() : nullptr;
    if (!backend)
    {
        return m_clockOffset;
    }

    const auto before = DateTime::Now();
    const auto storageTime = backend->now();
    const auto after = DateTime::Now();

    if (storageTime.zero())
    {
        // Backend unreachable, or the command failed. Keep the offset already sampled rather than
        // snapping back to host time: a slightly stale offset is much closer to the truth than none,
        // and a clock that jumps whenever storage hiccups would be worse than one that lags.
        return m_clockOffset;
    }

    // The reply was produced at some point inside the round trip. Taking the midpoint cancels the
    // symmetric part of the latency instead of charging all of it to the offset, which would
    // otherwise make the storage clock look consistently later than it is.
    const auto midpoint = before + chrono::duration_cast<chrono::milliseconds>((after - before) / 2);

    m_clockOffset = chrono::duration_cast<chrono::milliseconds>(storageTime - midpoint);
    m_clockSampledAt = localNow;

    return m_clockOffset;
}

shared_ptr<Storage> Storage::create(Server* server, const string& redisConnectString, const bool reset)
{
    auto storage = make_shared<Storage>(server);
    storage->initialize(redisConnectString, reset);
    return storage;
}

void Storage::logError(const std::string& message) const
{
    m_server->logMessage(LogSubject::StorageEvents, LogPriority::Error, [&message]
                         {
                             return message + ".";
                         });
}

Storage::~Storage()
{
    disconnect();
}

void Storage::connect(const string& redisConnectString)
{
    // initialize() drops the connection it replaces, and connects to the whole URL.
    initialize(redisConnectString, false);
}

void Storage::disconnect()
{
    // The Redis connection is RedisStorage's to own; disconnecting here only stops the clock.
    m_persistent = false;
}

void Storage::initialize(const string& redisConnectString, const bool reset)
{
    disconnect();
    (void) reset;

    // The persistence flag stays Storage's own meaning: "this node's state is in Redis and will
    // be restored". The connection itself belongs to RedisStorage, which Server::initializeRedis()
    // builds from the same configured URI; Storage does not create one. The clean start it used to
    // run here happens on the facade instead - RedisStorage::connect() clears this node's state
    // when it was configured for one, on the connections that will serve the restore.
    if (!redisConnectString.empty())
    {
        m_persistent = true;
    }
}

String Storage::toString() const
{
    const auto redisStorage = m_server ? m_server->getRedisStorage() : nullptr;
    if (redisStorage)
    {
        return format("Redis on {}", redisStorage->host().toString());
    }
    if (m_server && m_server->getStorageBackend())
    {
        const auto settings = m_server->getSettings();
        if (settings)
        {
            return format("Storage at {}",
                          UriSecret::hidden(settings->m_persistence.m_redis_uri.asString()).c_str());
        }
        return "persistent storage";
    }
    return "memory";
}

void Storage::clearNodeState()
{
    const SStorageBackend backend = m_server ? m_server->getStorageBackend() : nullptr;
    if (backend)
    {
        backend->clearNode();
    }
}