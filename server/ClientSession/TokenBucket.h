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

#include <chrono>
#include <cstdint>

namespace xmq {

/**
 * @brief A token bucket limiting how fast one client session may publish.
 *
 * The bucket refills at the configured rate, one token per interval of 1/limit seconds, and holds
 * at most `limit` tokens: a client may burst to the limit and is then held to the rate. It is not
 * locked: the publish path runs on a session's receive thread alone.
 */
class TokenBucket final
{
public:
    TokenBucket() = default;
    explicit TokenBucket(int64_t limitPerSecond);

    /**
     * @brief Reset to a new rate and a full bucket.
     * @param limitPerSecond  Refill rate and capacity, in publishes per second. Zero disables
     *                         the limit.
     */
    void setLimit(int64_t limitPerSecond);

    /**
     * @brief Consume one token, whether the bucket holds it.
     * @param now  The current steady-clock time.
     * @return True if the publish may proceed; false if the bucket is empty.
     */
    bool tryTake(const std::chrono::steady_clock::time_point& now);

    [[nodiscard]] int64_t limit() const { return m_limit; }

private:
    int64_t                               m_limit {0};
    double                                m_tokens {0.0};
    std::chrono::steady_clock::time_point m_lastRefill {};
};

} // namespace xmq
