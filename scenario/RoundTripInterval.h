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

#include "client/MqttClient.h"
#include "service/CTestScenario.h"

#include <atomic>
#include <cstdint>
#include <functional>
#include <map>
#include <optional>
#include <unordered_map>

namespace xmq {

/**
 * @brief Measures round-trip latency for MQTT messages in microseconds.
 */
class RoundTripLatency
{
public:
    using Clock = std::chrono::steady_clock;
    /// Latency buckets, log-spaced: one hundred twenty-eight per power of two, so an approximate
    /// percentile is within about 0.8% of the value. Kept per interval and merged for the run's
    /// percentiles; the sums and counts alone cannot answer a percentile question.
    ///
    /// Sparse is the shape for what is written once an interval and read a handful of times at
    /// the end. The two histograms written on every delivery use HistogramCounts below instead:
    /// they were this map, and charging one tree walk and a node allocation per delivered message
    /// measured at 2.48% of all samples on the machine - 35% of the load generator's userspace
    /// CPU, taken by the measurement whose latency it reports.
    struct HistogramCounts
    {
        std::vector<uint64_t> m_counts;  ///< Count per bucket index, sized lazily to the range seen.
        std::vector<uint16_t> m_touched; ///< Bucket indices with a non-zero count, in arrival order.
    };

    /// Bucket indices a dense histogram can hold, with HistogramCounts covering two to the
    /// thirty-second power of microseconds and change. A delivery past this counts in the last
    /// bucket, so a stalled message still shows as "at least its top edge".
    static constexpr uint32_t HistogramBucketLimit = 4096;

    /// The same bucket space, sparse: one key per bucket index a range ever saw.
    using Histogram = std::map<uint32_t, uint64_t>;

    /**
     * @brief Add samples to a dense histogram at an already-computed bucket.
     *
     * The place a HistogramCounts grows: resizing here means every user shares one growth
     * pattern, whatever bucket index it was handed.
     */
    static void countHistogram(HistogramCounts& histogram, const uint32_t bucket, const uint64_t samples = 1)
    {
        if (samples == 0)
        {
            return;
        }
        if (bucket >= histogram.m_counts.size())
        {
            const auto target = std::min<size_t>(HistogramBucketLimit,
                                                 std::max<size_t>(bucket + 1, histogram.m_counts.size() * 2));
            histogram.m_counts.resize(target, 0);
        }
        if (histogram.m_counts[bucket] == 0)
        {
            histogram.m_touched.push_back(static_cast<uint16_t>(bucket));
        }
        histogram.m_counts[bucket] += samples;
    }

    struct Interval
    {
        size_t                    m_count {0};
        std::chrono::microseconds m_summaryLatency {0};
        Histogram                 m_histogram;
    };

    RoundTripLatency() = default;
    RoundTripLatency(const RoundTripLatency& other);

    void start(std::chrono::microseconds groupInterval, Clock::time_point startTime = Clock::now());
    void recordDelivery(std::optional<Clock::time_point> sentAt);

    /// Optional diagnostic, configured before measurement; read the counters only after stop().
    void slowBucketsEnabled(bool enabled) { m_slowBucketsEnabled = enabled; }
    const auto& slowBuckets() const { return m_slowBuckets; }

    void stop();

    void sent();

    /**
     * @brief Record the send time of a message by its sequence number.
     *
     * The sequence travels in the payload, so the receive side can pair a delivery with its own
     * send even after losses, duplicates or reordering. FIFO pairing cannot do that: one lost
     * message shifts every later pairing and turns the loss into a constant apparent latency.
     */
    void sent(uint32_t sequence);

    void storeCurrentInterval();

    void received();

    /**
     * @brief Pair a delivery with the send recorded under @p sequence, if there is one.
     *
     * A delivery with no send - a duplicate, a message from another run, or a warm-up message
     * that arrived after the measurement started - is counted as unmatched and changes no
     * percentile.
     */
    void received(uint32_t sequence);

    /// Forget a send that failed, so it cannot be mistaken for a lost delivery.
    void cancel(uint32_t sequence);

    void add(std::chrono::microseconds duration);

    size_t count() const;

    std::chrono::microseconds averageLatency() const;

    /**
     * @brief A percentile of the individual message latencies, or 0 when there are none.
     *
     * Approximate: the histogram has one hundred twenty-eight buckets per power of two, so the
     * answer is the upper edge of the bucket the rank falls in, within about 0.8% of the true
     * value.
     */
    [[nodiscard]] std::chrono::microseconds percentile(double percent) const;

    /// Deliveries whose sequence number had no recorded send.
    [[nodiscard]] size_t unmatchedReceived() const;

    void print(const std::string& scenarioTitle) const;

    /// The same result, with box-drawing borders, for a terminal. Plain text when redirected.
    void printBoxed(const std::string& scenarioTitle) const;

    /**
     * @brief Called with each interval bucket as it closes, while the run is still going.
     *
     * The end-of-run table describes a run that has already happened, and the progress bar
     * describes only how far along it is. Neither can tell a broker that is falling behind from
     * one that merely has a long run ahead of it, which is the question a run being watched
     * needs answered now. --output runner installs an observer to turn each closed bucket into a
     * line somebody else can read.
     *
     * Invoked while this object's mutex is held: the callback must not call back into this object
     * and must not block. It receives the bucket already accumulated under its interval key, so a
     * window closed twice reports its running totals, not the increment. Empty windows are reported
     * with count zero so aggregators can tell that this object has advanced past that interval.
     */
    using IntervalObserver = std::function<void(std::chrono::microseconds intervalStart,
                                                size_t count,
                                                std::chrono::microseconds summaryLatency,
                                                const Histogram& histogram)>;

    void intervalObserver(IntervalObserver observer) { m_intervalObserver = std::move(observer); }

    /// Latest closed window, including empty windows. Negative until the first close.
    [[nodiscard]] std::chrono::microseconds closedThrough() const
    {
        return std::chrono::microseconds(m_closedThrough.load(std::memory_order_relaxed));
    }

    /// Returns an immutable stored window, or null for an empty/unclosed window. The caller
    /// can read it without the object lock, but must finish before the next start() or destruction.
    [[nodiscard]] const Interval* closedInterval(std::chrono::microseconds intervalStart) const;

    /// A percentile of a sparse interval histogram, for a consumer that reports the buckets itself
    /// instead of waiting for the end-of-run table. Same buckets, same approximation.
    static std::chrono::microseconds intervalPercentile(const Histogram& histogram, double percent);

    /// The figures print() puts under the table: the count the run delivered, its average and
    /// rate, and the percentiles of every delivery rather than of the windows. A record written
    /// without them is a record the comparison and the site cannot read.
    struct Totals
    {
        size_t                    count {0};
        std::chrono::microseconds average {0};
        size_t                    rate {0};
        std::chrono::microseconds p50 {0};
        std::chrono::microseconds p90 {0};
        std::chrono::microseconds p95 {0};
        std::chrono::microseconds p99 {0};
        std::chrono::microseconds p99_9 {0};
        std::chrono::microseconds max {0};
    };

    [[nodiscard]] Totals totals() const;

    static RoundTripLatency combine(const std::vector<RoundTripLatency>& roundTripLatencies)
    {
        RoundTripLatency summaryRoundTripLatency({});
        if (!roundTripLatencies.empty())
        {
            // Every element was start()-ed with the same bucket width (see publish()'s single
            // groupInterval computation), so any one of them gives the summary object the width
            // it needs for print()'s rate column - a default-constructed object has 0 here,
            // which print() would otherwise divide by.
            summaryRoundTripLatency.m_groupIntervalDuration = roundTripLatencies.front().m_groupIntervalDuration;
        }
        for (const auto& roundTripLatency: roundTripLatencies)
        {
            summaryRoundTripLatency.m_unmatchedReceived += roundTripLatency.m_unmatchedReceived;
            for (const auto& bucket: roundTripLatency.m_totalHistogram.m_touched)
            {
                countHistogram(summaryRoundTripLatency.m_totalHistogram, bucket,
                               roundTripLatency.m_totalHistogram.m_counts[bucket]);
            }
            for (const auto& [intervalTime, intervalData]: roundTripLatency.m_intervals)
            {
                auto& [count, summaryLatency, histogram] = summaryRoundTripLatency.m_intervals[intervalTime];
                summaryLatency += intervalData.m_summaryLatency;
                count += intervalData.m_count;
                for (const auto& [bucket, samples]: intervalData.m_histogram)
                {
                    histogram[bucket] += samples;
                }
            }
        }
        return summaryRoundTripLatency;
    }

private:
    /// The summary rows of the table, computed with the lock already held.
    Totals summarise() const;

    void addDirect(Clock::time_point now, std::chrono::microseconds latency);
    mutable std::mutex                                 m_mutex;
    sptk::SynchronizedQueue<std::chrono::microseconds> m_started;
    std::chrono::microseconds                          m_summaryLatency {0};
    size_t                                             m_count {0};
    HistogramCounts                                    m_histogram;    ///< The interval being collected.
    HistogramCounts                                    m_totalHistogram; ///< The whole measured run.
    std::unordered_map<uint32_t, std::chrono::microseconds> m_startedBySequence;
    size_t                                             m_unmatchedReceived {0};
    std::chrono::microseconds                          m_groupIntervalDuration {0};
    bool                                               m_directIntervals {false}; ///< No observer: key samples by time, don't close windows in the receive path.
    bool                                               m_slowBucketsEnabled {false};

    /// Whether the run ended inside its last interval, which the report then leaves out: that
    /// interval reports a rate over a width it did not span, and percentiles over the part of it
    /// the run covered.
    bool                                               m_lastIntervalPartial {false};
    std::vector<uint64_t>                              m_slowBuckets;
    std::map<std::chrono::microseconds, Interval>      m_intervals;
    Clock::time_point                                  m_startTime;
    Clock::time_point                                  m_nextIntervalTime;
    std::atomic<int64_t>                               m_closedThrough {-1};
    /// Deliberately not copied: a copy that emitted into the original's sink would report every
    /// window twice, and combine() builds its summary from copies.
    IntervalObserver                                   m_intervalObserver;
};


} // namespace xmq
