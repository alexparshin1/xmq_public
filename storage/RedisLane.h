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

#include "base/xmq.h"

#include <sptk5/net/RedisConnect.h>

#include <memory>

namespace xmq {

class RedisStorage;

/**
 * @brief An opaque handle on one Redis connection.
 *
 * The handle carries no commands: RedisStorage is the only code that may issue one on a lane, so
 * that affinity - one session on one connection, one serialised writer on its own - is a property
 * of the holder, not of the socket. A lane created from a pool connection does not own it and
 * never closes it; a dedicated lane owns its connection and closes it on destruction.
 */
class XMQ_EXPORT RedisLane final
{
public:
    RedisLane(RedisLane&& other) noexcept
        : m_connection(std::move(other.m_connection))
        , m_ownsConnection(other.m_ownsConnection)
    {
        other.m_ownsConnection = false;
    }

    RedisLane& operator=(RedisLane&& other) noexcept
    {
        if (this != &other)
        {
            m_connection = std::move(other.m_connection);
            m_ownsConnection = other.m_ownsConnection;
            other.m_ownsConnection = false;
        }
        return *this;
    }

    RedisLane(const RedisLane&) = delete;
    RedisLane& operator=(const RedisLane&) = delete;

    ~RedisLane()
    {
        if (m_ownsConnection && m_connection)
        {
            m_connection->disconnect();
        }
    }

private:
    friend class RedisStorage;

    RedisLane(sptk::SRedisConnect connection, const bool ownsConnection)
        : m_connection(std::move(connection))
        , m_ownsConnection(ownsConnection)
    {
    }

    sptk::SRedisConnect m_connection;          ///< The connection; never exposed outside RedisStorage.
    bool                m_ownsConnection {false}; ///< True when the lane closes the connection it holds.
};

using SRedisLane = std::shared_ptr<RedisLane>;

} // namespace xmq