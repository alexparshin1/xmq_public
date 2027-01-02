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
#include <cstddef>
#include <cstdint>
#include <mutex>

namespace xmq {

/// @brief Sleep until @p deadline with sub-millisecond accuracy.
///
/// Windows' default scheduler timer fires no faster than its 15.6 ms tick, which turns a paced
/// 500 us slot into one message per ~8 ms. This uses a high-resolution waitable timer for longer
/// waits and a yielding spin for the last millisecond; POSIX uses sleep_until as before.
void sleepUntilPrecise(std::chrono::steady_clock::time_point deadline);

/**
 * @brief Rate limiter for load-generating loops.
 *
 * Paces calls to next() so that they occur at a steady eventRate per second.
 * The schedule is drift-free: each tick deadline is advanced by a fixed interval
 * rather than re-based on the wake-up time, so accumulated scheduler jitter does
 * not slow the average rate.
 *
 * next() is thread-safe: it may be called concurrently from any number of worker
 * threads and still emits a single global stream of ticks at eventRate per second.
 * Each call reserves the next time slot under a short lock, then sleeps to that slot
 * outside the lock, so threads do pipeline rather than serialize on the sleep.
 */
class PaceMaker
{
public:
    /**
     * @brief Constructor.
     * @param eventRate Target number of events (next() calls) per second.
     */
    explicit PaceMaker(size_t eventRate);

    /**
     * @brief Block until the next scheduled tick, then return.
     *
     * A short lateness is caught up at once; a longer one is treated as a stall, re-based, and
     * paid back as debt over following intervals at a capped rate rather than fired in a burst.
     * @param lateBy How far past its original slot this call woke up, when the caller asks for it;
     *               a measurement that ignores that wait is optimistic - coordinated omission.
     * @return Always true (kept for call-site compatibility).
     */
    bool next(std::chrono::microseconds* lateBy = nullptr);

    /**
     * @brief Get the interval between ticks.
     * @return Interval between ticks.
     */
    std::chrono::nanoseconds interval() const
    {
        return m_interval;
    }

    /**
     * @brief How many times the schedule was re-based because the callers fell behind.
     *
     * A re-base starts debt recovery: the missed slots are paid back over the following intervals
     * at a capped rate rather than fired as one burst. A non-zero count marks stalls of the
     * generator; catchUpDebt() reports what is still to be recovered.
     */
    size_t reBases()
    {
        const std::lock_guard lock(m_mutex);
        return m_rebases;
    }

    /// How far the schedule is still behind after a re-base, in microseconds.
    ///
    /// The deficit is paid back gradually by shortening future intervals by at most a small
    /// fraction, rather than by firing the missed slots in one burst.
    std::chrono::microseconds catchUpDebt()
    {
        const std::lock_guard lock(m_mutex);
        return std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::nanoseconds(m_catchUpDebtNs));
    }

    /// Forget the re-bases of the warm-up, so the report counts only the measured window.
    void resetReBases()
    {
        const std::lock_guard lock(m_mutex);
        m_rebases = 0;
        m_catchUpDebtNs = 0;
    }

private:
    std::mutex                            m_mutex;           ///< Guards the slot-reservation state below.
    std::chrono::nanoseconds              m_interval;        ///< Spacing between consecutive ticks.
    std::chrono::steady_clock::time_point m_nextDeadline;    ///< Deadline of the next tick to hand out.
    bool                                  m_started {false}; ///< Whether the baseline has been set.
    size_t                                m_rebases {0};     ///< Times the callers fell behind and the schedule was reset.
    int64_t                               m_catchUpDebtNs {0}; ///< Lag to recover gradually at the capped catch-up rate.
};

} // namespace xmq
