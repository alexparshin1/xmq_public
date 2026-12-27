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
#include "HostMetrics.h"
#include "PrometheusExporter.h"

#include <sptk5/cdatabase>
#include <sptk5/cutils>

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <vector>

namespace xmq {

/// How often one sample row is written while the history is enabled.
constexpr int MetricHistorySampleIntervalSeconds = 5 * 60;

/// Rows older than this are removed by their timestamp.
constexpr int MetricHistoryRetentionHours = 24;

/**
 * @brief What the sampler records, as the controller read it from the configuration.
 */
struct HistoryConfig
{
    bool enabled {false};
    /// The configuration database the samples are written to; null while accounts have no database.
    std::shared_ptr<sptk::DatabaseConnectionPool> database;
    /// This node's GUID, the node_id column of each row.
    std::string nodeId;
    /// Sampling cadence; five minutes in a running broker, overridable by tests.
    int intervalSeconds {MetricHistorySampleIntervalSeconds};
};

/**
 * @brief One recorded sample, as the interface and the table carry it.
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
 * @brief The broker's own metric history: samples in the configuration database.
 *
 * The figures are written to one table, `xmq_metric_history`, in the configuration database:
 * one row per node and sample, one column per metric, with the timestamp in `ts`. A committed
 * SQL row survives a broker restart and a system crash, unlike a buffered file tail; the row is
 * written every five minutes and old rows are removed by `ts < now - 24 hours`. The node id is
 * part of the key so a shared PostgreSQL or MySQL configuration database keeps each node's
 * samples apart. The figures are the same SystemStatistics and HostMetrics the Prometheus
 * endpoint answers with, so the two cannot disagree.
 *
 * One object for the lifetime of the process, like the OTLP exporter: applying new settings
 * creates the table, starts or stops the sampler thread. A row that cannot be written is
 * dropped and reported on the first failure and then every 60th, not fatal.
 */
class XMQ_EXPORT MetricsHistory final
{
public:
    /// Name of the table in the configuration database.
    static constexpr const char* TableName = "xmq_metric_history";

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
     * Safe to call repeatedly: a changed database or interval is applied by restarting the
     * thread, the way the Prometheus endpoint replaces its listener. Enabling the history makes
     * sure the table exists; a database that cannot create it leaves the history inactive with
     * the reason available from lastError().
     */
    void apply(const HistoryConfig& config);

    /// Whether the history is enabled and its sampler thread is running.
    [[nodiscard]] bool active() const;

    /// While paused no samples or retention deletes are written, used by consistent backup.
    void setPaused(bool paused) { m_paused.store(paused, std::memory_order_release); }

    /// Why apply() could not start the sampler, or empty when it started or was disabled.
    [[nodiscard]] std::string lastError() const;

    /**
     * @brief Creates the metric history table when it is not there yet.
     *
     * Safe at every start and from every node of a shared database: the schema is created with
     * IF NOT EXISTS, and the one concurrent-create race PostgreSQL reports on its catalog is
     * resolved by checking whether the table appeared before rethrowing.
     */
    static void createSchema(const std::shared_ptr<sptk::DatabaseConnectionPool>& database);

    /**
     * @brief Appends one sample row for @p nodeId.
     *
     * Every broker column is NULL when @p sample has no broker counters, so a sample taken
     * while MQTT was stopped records the host figures without pretending the broker was idle.
     */
    static void append(const std::shared_ptr<sptk::DatabaseConnectionPool>& database,
                       const std::string& nodeId, const MetricsSample& sample);

    /**
     * @brief Removes every sample row with ts < @p cutoff.
     */
    static void prune(const std::shared_ptr<sptk::DatabaseConnectionPool>& database, uint64_t cutoff);

    /**
     * @brief Read the samples of the last window for one node, oldest first.
     *
     * @param database  The configuration database.
     * @param nodeId    The node whose rows are read.
     * @param hours     How far back to look, in hours.
     * @param samples   Receives the samples, oldest first. Empty when the table does not exist.
     */
    static void read(const std::shared_ptr<sptk::DatabaseConnectionPool>& database,
                     const std::string& nodeId, int hours, std::vector<MetricsSample>& samples);

    /// The samples rendered as the JSON-lines text the diagnostic archive carries.
    [[nodiscard]] static std::string jsonLines(const std::vector<MetricsSample>& samples);

private:
    void run();
    void stopThread();
    void sample();
    /// Reports a failed sample write on the first failure and then every 60th.
    void reportWriteFailure(const std::string& reason);

    BrokerMetricsProvider              m_brokerMetrics;
    std::shared_ptr<sptk::LogEngine>   m_logEngine;

    mutable std::mutex                 m_mutex;        ///< Guards the configuration and the thread.
    HistoryConfig                      m_config;
    std::string                        m_lastError;
    std::shared_ptr<sptk::DatabaseConnectionPool> m_database;
    std::string                        m_nodeId;
    std::thread                        m_thread;
    std::atomic<bool>                  m_running {false};
    std::atomic<bool>                  m_paused {false};
    std::mutex                         m_waitMutex;    ///< Guards the condition variable only.
    std::condition_variable            m_wakeup;

    HostMetrics                        m_hostMetrics;  ///< Kept for the interval between two samples.

    uint64_t                           m_failures {0};     ///< Consecutive failed writes; 0 means healthy.
    bool                               m_failureReported {false};
};

} // namespace xmq
