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

#include "PaceMaker.h"

#include <algorithm>
#include <thread>

using namespace std;
using namespace std::chrono;
using namespace xmq;

PaceMaker::PaceMaker(const size_t eventRate)
    : m_interval(eventRate > 0 ? nanoseconds(seconds(1)) / static_cast<long>(eventRate) : nanoseconds(0))
{
}

bool PaceMaker::next(std::chrono::microseconds* lateBy)
{
    steady_clock::time_point deadline;
    steady_clock::time_point slotDeadline;

    {
        // Reserve this call's time slot under the lock. This is the only critical section; it
        // must be serialised because next() is called concurrently from many worker threads and
        // the schedule is a single global stream of ticks.
        const lock_guard lock(m_mutex);
        const auto       now = steady_clock::now();
        auto             originalDeadline = m_nextDeadline;

        if (!m_started)
        {
            // First tick fires immediately and establishes the baseline schedule.
            m_started = true;
            m_nextDeadline = now;
            originalDeadline = now;
        }
        else
        {
            // A late caller is caught up only over a short lag: up to one interval, or 200us for
            // high rates (20 slots at 100K/s). Anything longer is a stall of the generator - the
            // scheduler, a socket write, page faults - and handing out the missed slots back-to-
            // back would turn that stall into a burst at several times the rate being measured.
            // Re-base off the freshly sampled clock and carry the lag as debt, which the intervals
            // below pay back gradually at a capped rate.
            const auto maxLag = std::max<std::chrono::nanoseconds>(m_interval, microseconds(200));
            if (now - m_nextDeadline > maxLag)
            {
                m_catchUpDebtNs += duration_cast<nanoseconds>(now - m_nextDeadline).count();
                m_nextDeadline = now;
                ++m_rebases;
            }
        }

        // The original slot is kept for the caller's coordinated-omission measurement even when
        // the schedule was re-based; the sleep itself targets the re-based deadline.
        slotDeadline = originalDeadline;
        deadline = m_nextDeadline;

        // While there is debt, shorten each interval by at most 5%. A stalled generator then
        // recovers its missed count smoothly instead of firing a burst; the rate stays within 5%
        // above nominal during the recovery and returns to nominal once the debt is paid.
        auto interval = m_interval;
        if (m_catchUpDebtNs > 0 && m_interval.count() > 0)
        {
            const auto maxStep = std::max<int64_t>(1, m_interval.count() / 20);
            const auto step = std::min(maxStep, m_catchUpDebtNs);
            interval -= nanoseconds(step);
            m_catchUpDebtNs -= step;
        }
        // Advance by a fixed interval (drift-free) so the next caller gets the following slot.
        m_nextDeadline += interval;
    }

    // Sleep outside the lock so concurrent callers pipeline towards their own slots instead of
    // serialising on the sleep.
    this_thread::sleep_until(deadline);

    if (lateBy != nullptr)
    {
        const auto wokeAt = steady_clock::now();
        *lateBy = wokeAt > slotDeadline ? duration_cast<microseconds>(wokeAt - slotDeadline) : microseconds(0);
    }

    return true;
}
