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

#include "base/xmq.h"
#include "HostMetrics.h"
#include "PrometheusExporter.h"

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <vector>

#include <sptk5/Buffer.h>
#include <sptk5/Logger.h>

namespace xmq {

/**
 * @brief What the sampler records, as the controller read it from the configuration.
 */
struct HistoryConfig
{
    bool        enabled {false};
    std::string path;               ///< Empty uses the default in the data directory.
    int         keepHours {72};     ///< Samples older than this are removed at the next start
                                    ///< and on the day's first sample.
    int         intervalSeconds {60}; ///< Fixed; not yet a configuration key.
};

/**
 * @brief One recorded sample, as the interface and the file carry it.
 *
 * The broker counters are absent while MQTT was stopped at the sample's moment; the host
 * figures are always there, because the process itself was running.
 */
struct MetricsSample
{
    uint64_t timestamp {0};         ///< Epoch seconds.
    std::optional<BrokerMetrics> broker;
    HostMetricsSnapshot host;
};

/**
 * @brief The broker's own metric history: samples appended to a local JSON-lines file.
 *
 * Where the Prometheus endpoint answers to whoever scrapes and the OTLP export pushes to a
 * collector, this records the figures on the node itself, so a chart can show the last hours
 * rather than only the last minute, and a stopped node's record survives its stop. One JSON
 * object per sample, appended as it is taken; the file is opened for appending and never
 * rewritten, so the record outlives the process that wrote it.
 *
 * One object for the lifetime of the process, like the OTLP exporter: applying new settings
 * configures it and starts or stops the sampler thread. The figures are the same
 * SystemStatistics and HostMetrics the Prometheus endpoint answers with, so the three cannot
 * disagree. A sample that cannot be written is dropped and reported once, not fatal.
 */
class XMQ_EXPORT MetricsHistory final
{
public:
    /// Returns the broker counters, or nothing while MQTT is stopped.
    using BrokerMetricsProvider = std::function<std::optional<BrokerMetrics>()>;

    /**
     * @brief Constructor.
     * @param brokerMetrics Returns the counters of the running broker, when there is one.
     */
    explicit MetricsHistory(BrokerMetricsProvider brokerMetrics);

    ~MetricsHistory();

    MetricsHistory(const MetricsHistory&) = delete;
    MetricsHistory& operator=(const MetricsHistory&) = delete;

    /**
     * @brief Where the sampler reports failures.
     *
     * Set once after the log engine exists: this object is built before it, because the log
     * engine is built around the OTLP exporter the controller builds beside it.
     */
    void setLogEngine(std::shared_ptr<sptk::LogEngine> logEngine);

    /**
     * @brief Replace what is recorded, and start or stop the thread with it.
     *
     * Safe to call repeatedly: a changed path or interval is applied by restarting the thread,
     * the way the Prometheus endpoint replaces its listener. A path that cannot be opened
     * leaves the history inactive rather than throwing: the caller has already validated what
     * the interface can, and this is the belt-and-braces case of a hand-written file.
     */
    void apply(const HistoryConfig& config);

    /// Whether the history is configured and its sampler thread is running.
    [[nodiscard]] bool active() const;

    /**
     * @brief Read the samples of the last window from the file.
     *
     * Used by the interface to answer GetMetricsHistory. The file is read whole and the window
     * is taken from its tail: the file is bounded by the retention, so this is bounded too.
     *
     * @param path      The history file to read; absent or unreadable gives an empty list.
     * @param hours     How far back to look; the response is capped by what the file keeps.
     * @param samples   Receives the samples, oldest first.
     */
    static void read(const std::filesystem::path& path, int hours, std::vector<MetricsSample>& samples);

private:
    void run();
    void stopThread();
    void sample();
    void prune(const std::vector<MetricsSample>& samples);
    /// Reports a failed sample write, at most once a minute of continued failure.
    void reportWriteFailure(const std::string& reason);

    BrokerMetricsProvider         m_brokerMetrics;
    std::shared_ptr<sptk::LogEngine> m_logEngine;

    mutable std::mutex            m_mutex;        ///< Guards the configuration and the thread.
    HistoryConfig                 m_config;
    std::filesystem::path         m_path;
    std::thread                   m_thread;
    std::atomic<bool>             m_running {false};
    std::mutex                    m_waitMutex;    ///< Guards the condition variable only.
    std::condition_variable       m_wakeup;

    HostMetrics                   m_hostMetrics;  ///< Kept for the interval between two samples.

    uint64_t                      m_failures {0};     ///< Consecutive failed writes; 0 means healthy.
    bool                          m_failureReported {false};
};

} // namespace xmq