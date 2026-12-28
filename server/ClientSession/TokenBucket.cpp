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

#include "TokenBucket.h"

#include <algorithm>

namespace xmq {

TokenBucket::TokenBucket(const int64_t limitPerSecond)
{
    setLimit(limitPerSecond);
}

void TokenBucket::setLimit(const int64_t limitPerSecond)
{
    m_limit = limitPerSecond > 0 ? limitPerSecond : 0;
    m_tokens = static_cast<double>(m_limit);
    m_lastRefill = std::chrono::steady_clock::now();
}

bool TokenBucket::tryTake(const std::chrono::steady_clock::time_point& now)
{
    if (m_limit <= 0)
    {
        return true;
    }
    const auto elapsed = std::chrono::duration<double>(now - m_lastRefill).count();
    m_lastRefill = now;
    if (elapsed > 0.0)
    {
        m_tokens = std::min(static_cast<double>(m_limit), m_tokens + elapsed * static_cast<double>(m_limit));
    }
    if (m_tokens < 1.0)
    {
        return false;
    }
    m_tokens -= 1.0;
    return true;
}

} // namespace xmq
