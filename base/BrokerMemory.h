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

#include <algorithm>
#include <atomic>

namespace xmq {

/**
 * @brief The broker-wide totals of queued messages.
 *
 * A pair of counts and nothing else: every session queue reports the payload and topic bytes and
 * the number of messages it holds to the one instance the server owns. The memory limit itself is
 * read from the settings at the check site, so a screen may change it without the counter having
 * to be told. The counter is a sink the sessions report to - it never decides anything on its own.
 */
class BrokerMemory final
{
public:
    void add(uint64_t bytes)
    {
        m_bytes.fetch_add(bytes, std::memory_order_relaxed);
    }

    /// Saturating: never wraps below zero. A queue may be told to release more than it holds -
    /// the expiry and acknowledgement paths clamp their own session counter, and the broker
    /// counter follows the same rule rather than wrapping to an enormous positive number.
    void remove(uint64_t bytes)
    {
        uint64_t current = m_bytes.load(std::memory_order_relaxed);
        while (current > 0)
        {
            const uint64_t removed = std::min(current, bytes);
            if (m_bytes.compare_exchange_weak(current, current - removed, std::memory_order_relaxed))
            {
                break;
            }
        }
    }

    void addMessage(uint64_t count = 1)
    {
        m_messages.fetch_add(count, std::memory_order_relaxed);
    }

    /// Saturating, like remove(): removing more messages than are counted leaves zero.
    void removeMessage(uint64_t count = 1)
    {
        uint64_t current = m_messages.load(std::memory_order_relaxed);
        while (current > 0)
        {
            const uint64_t removed = std::min(current, count);
            if (m_messages.compare_exchange_weak(current, current - removed, std::memory_order_relaxed))
            {
                break;
            }
        }
    }

    [[nodiscard]] uint64_t bytes() const
    {
        return m_bytes.load(std::memory_order_relaxed);
    }

    /// Messages held across every session queue: in flight and waiting alike.
    [[nodiscard]] uint64_t messages() const
    {
        return m_messages.load(std::memory_order_relaxed);
    }

private:
    std::atomic_uint64_t m_bytes {0};
    std::atomic_uint64_t m_messages {0};
};

} // namespace xmq
