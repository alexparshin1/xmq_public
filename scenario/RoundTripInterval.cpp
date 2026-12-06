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

#include "RoundTripInterval.h"
#include "ScenarioOutput.h"

#include <algorithm>
#include <bit>
#include <cmath>
#include <cstdio>
#include <iterator>
#include <ranges>

#ifdef _WIN32
#include <io.h>
#else
#include <unistd.h>
#endif

using namespace std;
using namespace chrono;
using namespace sptk;
using namespace xmq;

namespace {

bool stdoutIsTerminal()
{
#ifdef _WIN32
    return _isatty(_fileno(stdout)) != 0;
#else
    return isatty(STDOUT_FILENO) != 0;
#endif
}

std::string repeated(std::string_view unit, const size_t count)
{
    std::string result;
    result.reserve(unit.size() * count);
    for (size_t i = 0; i < count; ++i)
    {
        result += unit;
    }
    return result;
}

constexpr auto bucketsPerPower = uint32_t(128);
static_assert(RoundTripLatency::HistogramBucketLimit % bucketsPerPower == 0,
              "the bucket limit must be a whole number of powers of two");

uint32_t histogramBucket(const int64_t microseconds)
{
    const auto value = static_cast<uint64_t>(max<int64_t>(microseconds, 1));
    const auto power = bit_width(value) - 1; // floor(log2(value))
    const auto base = uint64_t(1) << power;
    return power * bucketsPerPower + static_cast<uint32_t>(((value - base) * bucketsPerPower) / base);
}

microseconds histogramCeiling(const uint32_t bucket)
{
    const auto power = bucket / bucketsPerPower;
    const auto fraction = bucket % bucketsPerPower;
    const auto base = uint64_t(1) << power;
    return microseconds(base + (base * (fraction + 1)) / bucketsPerPower);
}

uint32_t histogramBucketClamped(const int64_t microseconds)
{
    return min(RoundTripLatency::HistogramBucketLimit - 1, histogramBucket(microseconds));
}

void histogramAdd(RoundTripLatency::HistogramCounts& histogram, const microseconds latency)
{
    RoundTripLatency::countHistogram(histogram, histogramBucketClamped(latency.count()));
}

microseconds percentileOf(const RoundTripLatency::HistogramCounts& histogram, const double percent)
{
    // Cheap for the caller, and only ever asked at the end: the buckets are gathered in arrival
    // order, so the rank walk wants them in index order.
    vector<uint16_t> bucketsInIndexOrder(histogram.m_touched.begin(), histogram.m_touched.end());
    ranges::sort(bucketsInIndexOrder);
    uint64_t total = 0;
    for (const auto& bucket: bucketsInIndexOrder)
    {
        total += histogram.m_counts[bucket];
    }
    if (total == 0)
    {
        return {};
    }
    const auto rank = static_cast<uint64_t>(
        clamp(ceil(percent / 100.0 * static_cast<double>(total)), 1.0, static_cast<double>(total)));
    uint64_t seen = 0;
    for (const auto& bucket: bucketsInIndexOrder)
    {
        seen += histogram.m_counts[bucket];
        if (seen >= rank)
        {
            return histogramCeiling(bucket);
        }
    }
    return histogramCeiling(bucketsInIndexOrder.back());
}

microseconds percentileOf(const RoundTripLatency::Histogram& histogram, const double percent)
{
    uint64_t total = 0;
    for (const auto& samples: histogram | views::values)
    {
        total += samples;
    }
    if (total == 0)
    {
        return {};
    }

    const auto rank = static_cast<uint64_t>(
        clamp(ceil(percent / 100.0 * static_cast<double>(total)), 1.0, static_cast<double>(total)));

    uint64_t seen = 0;
    for (const auto& [bucket, samples]: histogram)
    {
        seen += samples;
        if (seen >= rank)
        {
            return histogramCeiling(bucket);
        }
    }
    return histogramCeiling(histogram.rbegin()->first);
}

using LatencyIntervals = map<microseconds, RoundTripLatency::Interval>;

auto reportEnd(const LatencyIntervals& intervals, const bool lastIntervalPartial)
{
    auto end = intervals.end();
    if (!intervals.empty() && (lastIntervalPartial || intervals.rbegin()->second.m_count < 10))
    {
        --end;
    }
    return end;
}

RoundTripLatency::Histogram reportHistogram(const LatencyIntervals& intervals,
                                            LatencyIntervals::const_iterator end)
{
    RoundTripLatency::Histogram histogram;
    for (auto it = intervals.begin(); it != end; ++it)
    {
        // An interval with a handful of deliveries - usually the last one, cut short by the end of
        // the run - is not a second of measurement: its percentile is one slow message, and folded
        // into the run's totals it moves the average for no reason.
        if (it->second.m_count < 10)
        {
            continue;
        }
        for (const auto& [bucket, count]: it->second.m_histogram)
        {
            histogram[bucket] += count;
        }
    }
    return histogram;
}

} // namespace

RoundTripLatency::RoundTripLatency(const RoundTripLatency& other)
{
    const std::scoped_lock lock(other.m_mutex);
    m_groupIntervalDuration = other.m_groupIntervalDuration;
    m_startTime = other.m_startTime;
    m_nextIntervalTime = other.m_nextIntervalTime;
    m_intervals = other.m_intervals;
    m_summaryLatency = other.m_summaryLatency;
    m_count = other.m_count;
    m_histogram = other.m_histogram;
    m_totalHistogram = other.m_totalHistogram;
    m_startedBySequence = other.m_startedBySequence;
    m_unmatchedReceived = other.m_unmatchedReceived;
}

void RoundTripLatency::start(const microseconds groupInterval, const Clock::time_point startTime)
{
    m_groupIntervalDuration = groupInterval;
    // The observer needs a window closed from the receive path at each boundary. A plain publish
    // phase has none: its samples can go straight into their time-keyed bucket, which keeps window
    // bookkeeping off the delivery callbacks that the latency measurement is timing.
    m_directIntervals = !m_intervalObserver;
    m_slowBuckets.clear();

    m_startTime = startTime;
    m_nextIntervalTime = m_startTime + m_groupIntervalDuration;

    m_summaryLatency = microseconds(0);
    m_count = 0;
    m_histogram.m_touched.clear();
    m_histogram.m_counts.clear();
    m_totalHistogram.m_touched.clear();
    m_totalHistogram.m_counts.clear();
    m_startedBySequence.clear();
    m_unmatchedReceived = 0;
    m_intervals.clear();
    m_closedThrough.store(-1, std::memory_order_relaxed);
}

void RoundTripLatency::stop()
{
    const std::scoped_lock lock(m_mutex);
    // add() (the test and diagnostic path) still uses the current accumulator; received() in
    // direct mode does not, so there is nothing to store for a measured run.
    if (!m_directIntervals || !m_histogram.m_touched.empty())
    {
        storeCurrentInterval();
        // The last interval is the one the run ended in, and it is almost never a full one: the
        // rate it reports is its count divided by the nominal width, and its percentiles describe
        // the part of a second that happened. Marked, so the report leaves it out.
        if (!m_intervals.empty())
        {
            const auto lastStart = m_intervals.rbegin()->first;
            m_lastIntervalPartial = Clock::now() - m_startTime < lastStart + m_groupIntervalDuration;
        }
    }
    else if (!m_intervals.empty())
    {
        m_closedThrough.store(m_intervals.rbegin()->first.count(), std::memory_order_relaxed);
    }
}

void RoundTripLatency::recordDelivery(const optional<Clock::time_point> sentAt)
{
    const scoped_lock lock(m_mutex);
    if (!sentAt)
    {
        ++m_unmatchedReceived;
        return;
    }
    const auto now = Clock::now();
    addDirect(now, duration_cast<microseconds>(now - *sentAt));
}

void RoundTripLatency::sent()
{
    const std::scoped_lock lock(m_mutex);
    m_started.push_back(duration_cast<microseconds>(Clock::now().time_since_epoch()));
}

void RoundTripLatency::sent(const uint32_t sequence)
{
    const std::scoped_lock lock(m_mutex);
    m_startedBySequence[sequence] = duration_cast<microseconds>(Clock::now().time_since_epoch());
}

void RoundTripLatency::cancel(const uint32_t sequence)
{
    const std::scoped_lock lock(m_mutex);
    m_startedBySequence.erase(sequence);
}

void RoundTripLatency::storeCurrentInterval()
{
    // Even an empty interval is observable: the live publisher aggregator uses this as a
    // watermark before it emits a combined window from multiple subscribers.
    const auto interval = duration_cast<microseconds>(m_nextIntervalTime - m_groupIntervalDuration - m_startTime);
    if (m_count)
    {
        // Key the bucket by the wall-clock start of the interval being closed, so buckets stay
        // aligned across objects and across delivery gaps (m_intervals.size() would drift after
        // an interval with no samples).
        auto& [count, summaryLatency, histogram] = m_intervals[interval];
        count += m_count;
        summaryLatency += m_summaryLatency;
        for (const auto& bucket: m_histogram.m_touched)
        {
            histogram[bucket] += m_histogram.m_counts[bucket];
        }
        m_summaryLatency = {};
        m_count = 0;
        m_histogram.m_touched.clear();
        m_histogram.m_counts.clear();
        if (m_intervalObserver)
        {
            // The bucket as accumulated under its key: the whole window, even if it closed in
            // more than one step. Reported before m_nextIntervalTime advances, so the observer
            // and the end-of-run table see the same key.
            m_intervalObserver(interval, count, summaryLatency, histogram);
        }
    }
    else if (m_intervalObserver)
    {
        const Histogram emptyHistogram;
        m_intervalObserver(interval, 0, {}, emptyHistogram);
    }
    m_nextIntervalTime += m_groupIntervalDuration;
    m_closedThrough.store(interval.count(), std::memory_order_relaxed);
}

void RoundTripLatency::addDirect(const Clock::time_point now, const microseconds latency)
{
    const auto width = m_groupIntervalDuration.count();
    if (width <= 0)
    {
        return;
    }
    const auto elapsed = duration_cast<microseconds>(now - m_startTime).count();
    if (m_slowBucketsEnabled && latency > 3ms && elapsed >= 0)
    {
        const auto index = static_cast<size_t>(elapsed / 100'000);
        if (index >= m_slowBuckets.size())
        {
            m_slowBuckets.resize(index + 1);
        }
        ++m_slowBuckets[index];
    }
    const auto key = microseconds(elapsed / width * width);

    auto& bucket = m_intervals[key];
    ++bucket.m_count;
    bucket.m_summaryLatency += latency;
    ++bucket.m_histogram[histogramBucketClamped(latency.count())];

    histogramAdd(m_totalHistogram, latency);
    m_summaryLatency += latency;
    ++m_count;

    // A later sample proves this window is closed; the reporter can emit it without waiting for
    // another delivery to trigger a lazy close on this receive thread.
    const auto closed = key - m_groupIntervalDuration;
    if (closed >= microseconds(0))
    {
        const auto latest = m_closedThrough.load(std::memory_order_relaxed);
        if (closed.count() > latest)
        {
            m_closedThrough.store(closed.count(), std::memory_order_relaxed);
        }
    }
}

const RoundTripLatency::Interval* RoundTripLatency::closedInterval(const microseconds intervalStart) const
{
    const scoped_lock lock(m_mutex);
    // Each close advances the key for a positive group interval. With no interval width the
    // same key could be reused by stop(), so do not expose a reference in that mode.
    if (m_groupIntervalDuration <= 0us)
    {
        return nullptr;
    }
    const auto it = m_intervals.find(intervalStart);
    return it != m_intervals.end() ? &it->second : nullptr;
}

void RoundTripLatency::received()
{
    const std::scoped_lock lock(m_mutex);

    // Non-blocking pop: on paths that never call sent() (e.g. message delivery, where
    // latency is measured via LatencyTrace instead) the queue is empty, and waiting here
    // would stall every delivery callback for the full timeout while holding m_mutex.
    if (microseconds started;
        m_started.pop_front(started, milliseconds(0)))
    {
        const auto now = Clock::now();

        const auto latency = duration_cast<microseconds>(now.time_since_epoch()) - started;
        if (m_directIntervals)
        {
            addDirect(now, latency);
            return;
        }
        while (m_groupIntervalDuration.count() > 0 && now > m_nextIntervalTime)
        {
            storeCurrentInterval();
        }

        m_summaryLatency += latency;
        histogramAdd(m_histogram, latency);
        histogramAdd(m_totalHistogram, latency);
        ++m_count;
    }
}

void RoundTripLatency::received(const uint32_t sequence)
{
    const std::scoped_lock lock(m_mutex);

    const auto started = m_startedBySequence.find(sequence);
    if (started == m_startedBySequence.end())
    {
        ++m_unmatchedReceived;
        return;
    }

    const auto now = Clock::now();
    const auto latency = duration_cast<microseconds>(now.time_since_epoch()) - started->second;
    m_startedBySequence.erase(started);

    if (m_directIntervals)
    {
        addDirect(now, latency);
        return;
    }
    while (m_groupIntervalDuration.count() > 0 && now > m_nextIntervalTime)
    {
        storeCurrentInterval();
    }

    m_summaryLatency += latency;
    histogramAdd(m_histogram, latency);
    histogramAdd(m_totalHistogram, latency);
    ++m_count;
}

void RoundTripLatency::add(const microseconds duration)
{
    const std::scoped_lock lock(m_mutex);
    m_summaryLatency += duration;
    histogramAdd(m_histogram, duration);
    histogramAdd(m_totalHistogram, duration);
    ++m_count;
}

size_t RoundTripLatency::count() const
{
    const std::scoped_lock lock(m_mutex);
    return m_count;
}

microseconds RoundTripLatency::averageLatency() const
{
    const std::scoped_lock lock(m_mutex);
    microseconds           summaryLatency {0};
    size_t                 count {0};
    for (const auto& [_count, _summaryLatency, _histogram]: m_intervals | std::views::values)
    {
        summaryLatency += _summaryLatency;
        count += _count;
    }

    if (count)
    {
        return summaryLatency / count;
    }

    return {};
}

microseconds RoundTripLatency::percentile(const double percent) const
{
    const std::scoped_lock lock(m_mutex);
    return percentileOf(m_totalHistogram, percent);
}

microseconds RoundTripLatency::intervalPercentile(const Histogram& histogram, const double percent)
{
    return percentileOf(histogram, percent);
}

size_t RoundTripLatency::unmatchedReceived() const
{
    const std::scoped_lock lock(m_mutex);
    return m_unmatchedReceived;
}

RoundTripLatency::Totals RoundTripLatency::totals() const
{
    const std::scoped_lock lock(m_mutex);
    return summarise();
}

RoundTripLatency::Totals RoundTripLatency::summarise() const
{
    Totals   result;
    const auto end = reportEnd(m_intervals, m_lastIntervalPartial);
    microseconds totalLatency {0};
    for (auto it = m_intervals.begin(); it != end; ++it)
    {
        const auto& intervalData = it->second;
        if (intervalData.m_count < 10)
        {
            continue;
        }
        result.count += intervalData.m_count;
        totalLatency += intervalData.m_summaryLatency;
    }
    if (result.count == 0)
    {
        return result;
    }
    const auto totalSeconds = duration<double>(prev(end)->first + m_groupIntervalDuration).count();
    result.rate = totalSeconds > 0 ? static_cast<size_t>(result.count / totalSeconds) : 0;
    result.average = totalLatency / static_cast<int64_t>(result.count);
    // p50, not the median of the interval averages: the figure a report is scored by is the
    // 50th percentile of the deliveries themselves, and the median of the averages sits above
    // it by however much each window's tail pulled its average up.
    const auto histogram = reportHistogram(m_intervals, end);
    result.p50 = percentileOf(histogram, 50);
    result.p90 = percentileOf(histogram, 90);
    result.p95 = percentileOf(histogram, 95);
    result.p99 = percentileOf(histogram, 99);
    result.p99_9 = percentileOf(histogram, 99.9);
    result.max = percentileOf(histogram, 100);
    return result;
}

void RoundTripLatency::print(const string& scenarioTitle) const
{
    if (stdoutIsTerminal())
    {
        printBoxed(scenarioTitle);
        return;
    }

    const std::scoped_lock lock(m_mutex);
    COUT("Scenario: " << scenarioTitle);
    constexpr auto columns = "{:<10} {:>10} {:>10} {:>12} {:>10} {:>10} {:>10} {:>10}";
    const auto header = std::format(columns, "Interval", "Count", "Latency", "Rate/s", "p50", "p90", "p95", "p99");
#ifdef _WIN32
    const auto separator = repeated("-", header.size());
#else
    const auto separator = repeated("─", header.size());
#endif
    COUT(header);
    COUT(separator);
    // Rate is count divided by wall-clock bucket width, not tied to any configured publish
    // rate - this is what shows the actual delivered throughput once backpressure (e.g.
    // max_inflight_messages) makes publishers self-throttle below the nominal target rate.
    const auto           intervalSeconds = duration<double>(m_groupIntervalDuration).count();
    vector<microseconds> intervalAverageLatencies;
    const auto end = reportEnd(m_intervals, m_lastIntervalPartial);
    for (auto it = m_intervals.begin(); it != end; ++it)
    {
        const auto& [interval, intervalData] = *it;
        if (intervalData.m_count < 10)
        {
            continue;
        }
        if (intervalData.m_count == 0)
        {
            COUT(format(columns, duration_cast<milliseconds>(interval), intervalData.m_count,
                        "?", "?", "?", "?", "?", "?"));
        }
        else
        {
            const auto rate = intervalSeconds > 0 ? static_cast<size_t>(intervalData.m_count / intervalSeconds) : 0;
            auto       intervalAverageLatency = intervalData.m_summaryLatency / intervalData.m_count;
            const auto p50 = percentileOf(intervalData.m_histogram, 50);
            const auto p90 = percentileOf(intervalData.m_histogram, 90);
            const auto p95 = percentileOf(intervalData.m_histogram, 95);
            const auto p99 = percentileOf(intervalData.m_histogram, 99);
            COUT(format(columns, duration_cast<milliseconds>(interval), intervalData.m_count,
                        intervalAverageLatency, rate, p50, p90, p95, p99));
            intervalAverageLatencies.emplace_back(intervalAverageLatency);
            COUT(format("INTERVAL-PERCENTILES time_ms={} p50_us={} p90_us={} p95_us={} p99_us={}",
                        duration_cast<milliseconds>(interval).count(),
                        p50.count(), p90.count(), p95.count(), p99.count()));
        }
    }
    COUT(separator);

    // The summary rows come from the same totals() a record uses, so the table in the log and the
    // figures in the filed result cannot disagree.
    const auto totals = summarise();
    if (totals.count)
    {
        // Two summary rows, in this order: the count the set delivered, then the averages and the
        // percentiles of the same histogram the block below reports - so that a table copied into a
        // result carries both its volume and its latency, and the p50..p99 here and there cannot
        // disagree.
        COUT(std::format(columns, "Total", totals.count, "", "", "", "", "", ""));
        COUT(std::format(columns, "Average", "", totals.average, totals.rate,
                         totals.p50, totals.p90, totals.p95, totals.p99));
        // Kept for the set script, which takes the scoring figure from this line instead of
        // re-deriving it from the intervals: it is the p50 column of the row above.
        COUT(std::format("{:<21} {:>10}", "p50", totals.p50));
        COUT("");
        COUT("Percentiles");
        COUT(std::format("{:<6} {}", "p50", totals.p50));
        COUT(std::format("{:<6} {}", "p90", totals.p90));
        COUT(std::format("{:<6} {}", "p95", totals.p95));
        COUT(std::format("{:<6} {}", "p99", totals.p99));
        // Below a thousand samples the 99.9th percentile is the maximum: one slow delivery is
        // enough to set it, and calling that a percentile says more about the sample count than
        // about the tail. Print it only when enough deliveries make it a percentile, and always
        // print the maximum so the worst delivery is not hidden.
        if (totals.count >= 1000)
        {
            COUT(std::format("{:<6} {}", "p99.9", totals.p99_9));
        }
        COUT(std::format("{:<6} {}", "max", totals.max));
        if (m_unmatchedReceived > 0)
        {
            COUT("Unmatched deliveries: " << m_unmatchedReceived
                                         << " had a sequence number with no recorded send (duplicate, warm-up or another run)");
        }
    }
    else
    {
        COUT(std::format("{:<10} {:>10} {:>10} {:>12}", "Average", 0, "?", "?"));
    }
    COUT("");
}

void RoundTripLatency::printBoxed(const string& scenarioTitle) const
{
    const std::scoped_lock lock(m_mutex);
    COUT("Scenario: " << scenarioTitle);

#ifdef _WIN32
    constexpr auto v = "|";
    constexpr auto h = "-";
    constexpr auto tl = "+", tm = "+", tr = "+", ml = "+", mm = "+", mr = "+", bl = "+", bm = "+", br = "+";
#else
    constexpr auto v = "│";
    constexpr auto h = "─";
    constexpr auto tl = "┌", tm = "┬", tr = "┐", ml = "├", mm = "┼", mr = "┤", bl = "└", bm = "┴", br = "┘";
#endif

    const auto line4 = [&](const char* left, const char* middle, const char* right)
    {
        COUT(left << repeated(h, 10) << middle << repeated(h, 10) << middle << repeated(h, 10) << middle
                 << repeated(h, 12) << right);
    };
    const auto row4 = [&](const string_view a, const string_view b, const string_view c, const string_view d)
    {
        COUT(v << std::format("{:<10}", a) << v << std::format("{:>10}", b) << v
              << std::format("{:>10}", c) << v << std::format("{:>12}", d) << v);
    };
    const auto line2 = [&](const char* left, const char* middle, const char* right)
    {
        COUT(left << repeated(h, 7) << middle << repeated(h, 12) << right);
    };
    const auto row2 = [&](const string_view label, const string_view value)
    {
        COUT(v << std::format("{:<7}", label) << v << std::format("{:>12}", value) << v);
    };

    line4(tl, tm, tr);
    row4("Interval", "Count", "Latency", "Rate/s");
    line4(ml, mm, mr);

    const auto           intervalSeconds = duration<double>(m_groupIntervalDuration).count();
    size_t               totalCount = 0;
    microseconds         totalLatency {0};
    vector<microseconds> intervalAverageLatencies;

    const auto end = reportEnd(m_intervals, m_lastIntervalPartial);
    for (auto it = m_intervals.begin(); it != end; ++it)
    {
        const auto& [interval, intervalData] = *it;
        totalCount += intervalData.m_count;
        totalLatency += intervalData.m_summaryLatency;
        const auto intervalText = std::format("{}", duration_cast<milliseconds>(interval));
        if (intervalData.m_count == 0)
        {
            row4(intervalText, "0", "?", "?");
            continue;
        }
        const auto rate = intervalSeconds > 0 ? static_cast<size_t>(intervalData.m_count / intervalSeconds) : 0;
        const auto averageLatency = intervalData.m_summaryLatency / intervalData.m_count;
        row4(intervalText, std::to_string(intervalData.m_count), std::format("{}", averageLatency),
             std::to_string(rate));
        intervalAverageLatencies.emplace_back(averageLatency);
    }

    line4(ml, mm, mr);

    if (totalCount)
    {
        const auto totalSeconds = duration<double>(prev(end)->first + m_groupIntervalDuration).count();
        const auto averageRate = totalSeconds > 0 ? static_cast<size_t>(totalCount / totalSeconds) : 0;
        row4("Total", std::to_string(totalCount), "", "");
        row4("Average", "", std::format("{}", totalLatency / totalCount), std::to_string(averageRate));
        row4("p50", "", std::format("{}", percentileOf(reportHistogram(m_intervals, end), 50)), "");
    }
    else
    {
        row4("Average", "0", "?", "?");
    }

    line4(bl, bm, br);

    COUT("");
    COUT("Percentiles");
    line2(tl, tm, tr);
    row2("Metric", "Latency");
    line2(ml, mm, mr);
    const auto histogram = reportHistogram(m_intervals, end);
    row2("p50", std::format("{}", percentileOf(histogram, 50)));
    row2("p90", std::format("{}", percentileOf(histogram, 90)));
    row2("p95", std::format("{}", percentileOf(histogram, 95)));
    row2("p99", std::format("{}", percentileOf(histogram, 99)));
    if (totalCount >= 1000)
    {
        row2("p99.9", std::format("{}", percentileOf(histogram, 99.9)));
    }
    row2("max", std::format("{}", percentileOf(histogram, 100)));
    line2(bl, bm, br);

    if (m_unmatchedReceived > 0)
    {
        COUT("Unmatched deliveries: " << m_unmatchedReceived
                                     << " had a sequence number with no recorded send (duplicate, warm-up or another run)");
    }
    COUT("");
}
