/*
╔══════════════════════════════════════════════════════════════════════════════╗
║                       XMQ Message Queue                                          ║
║  copyright            © 1999-2026 by Alexey Parshin                             ║
║  email                alexeyp@gmail.com                                          ║
╟──────────────────────────────────────────────────────────────────────────────╢
║  This Source Code Form is subject to the terms of the Mozilla Public         ║
║  License, v. 2.0. If a copy of the MPL was not distributed with this         ║
║  file, You can obtain one at https://mozilla.org/MPL/2.0/.                   ║
╚══════════════════════════════════════════════════════════════════════════════╝
*/

#pragma once

#include <chrono>
#include <cstddef>
#include <functional>
#include <vector>

namespace xmq {

/**
 * @brief One closed measurement interval as reported by xmq_scn.
 *
 * The typed counterpart of the old `INTERVAL time_ms=...` line: every field here used to be a
 * `%` placeholder in one format string, and this is what it replaces on the wire. Time_ms is the
 * start of the window since the run began; count the messages delivered in it; avg_us the mean
 * end-to-end round-trip latency; pNN_us the requested percentiles; rate messages per second;
 * cpu_pct the process CPU for the window; rss_mb the resident set at the report.
 */
struct IntervalData
{
    std::chrono::milliseconds   time_ms;   ///< Start of the window, since the run began.
    size_t                      count {0}; ///< Messages delivered within the window.
    std::chrono::microseconds   avg_us;    ///< Mean round-trip latency, microseconds.
    std::chrono::microseconds   p50_us;    ///< 50th percentile latency.
    std::chrono::microseconds   p90_us;    ///< 90th percentile latency.
    std::chrono::microseconds   p95_us;    ///< 95th percentile latency.
    std::chrono::microseconds   p99_us;    ///< 99th percentile latency.
    std::size_t                 rate {0};    ///< Messages per second over the window.
    int                         cpu_pct {0}; ///< Process CPU used over the window.
    std::size_t                 rss_mb {0};  ///< Resident set size, mebibytes.
    bool                        measured {false}; ///< Publish-phase window; connect-phase setup is not a result.
};

/**
 * @brief Called once per closed measurement interval.
 *
 * Invoked at the two places in ScenarioEngine.cpp that used to print `COUT(format("INTERVAL ..."))`
 * (the connect phase and the publish phase), with the already-structured data above: no string
 * parsing or reformatting on the caller's side, the data arrives ready to hand.
 */
using IntervalCallback = std::function<void(const IntervalData&)>;

} // namespace xmq

// Re-export under scn so the public worker API keeps its xmq::scn:: scope.
namespace scn {
using IntervalData = ::xmq::IntervalData;
using IntervalCallback = ::xmq::IntervalCallback;
} // namespace scn
