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
#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include <sptk5/Buffer.h>
#include <sptk5/Logger.h>

namespace xmq {

/**
 * @brief One log record waiting for its turn to be pushed.
 *
 * The record carries what the collector needs and nothing of the broker's internals: the text
 * with the logger prefixes taken off, the prefix contents as attributes, and the priority both
 * as the OTel severity number and as the name the file log uses.
 */
struct OtlpLogRecord
{
    uint64_t timeUnixNanos {0};   ///< When the event occurred, epoch nanoseconds.
    int      severityNumber {0};  ///< OTel SeverityNumber value.
    std::string severityText;     ///< Priority name, lower case like the JSON log.
    std::string body;             ///< Message text, logger prefixes removed.
    std::vector<std::pair<std::string, std::string>> attributes;
};

/**
 * @brief What the exporter pushes, as the controller read it from the configuration.
 */
struct OtlpConfig
{
    bool        enabled {false};
    std::string endpoint;            ///< http(s)://host[:port][/path]; 4318 when no port is given.
    int         intervalSeconds {60};
    std::string username;
    std::string password;            ///< Sent with every push; stored as text like the database URI.
    bool        logsEnabled {false};
    int         logMinPriority {6};  ///< LogPriority as a syslog number; lower is more severe.
    std::string caFile;              ///< Private CA for the collector's certificate; empty is the system trust.
};

/**
 * @brief Build an ExportMetricsServiceRequest body from the figures one push reports.
 *
 * Separate from the exporter so a test can check the encoding without a socket, and so the
 * mapping from the Prometheus names to OTLP types lives in one place. The broker figures are
 * optional: a stopped broker still gets xmq_up and the host figures, and nothing else.
 *
 * @param broker          The broker counters, or nothing while MQTT is stopped.
 * @param host            The machine and process figures of the same moment.
 * @param nodeName        This node's name, as the service.instance.id resource attribute.
 * @param timeUnixNanos   The time the data points carry.
 * @return the protobuf body of the request.
 */
XMQ_EXPORT sptk::Buffer buildOtlpMetricsRequest(const std::optional<BrokerMetrics>& broker,
                                                const HostMetricsSnapshot& host,
                                                const std::string& nodeName,
                                                uint64_t timeUnixNanos);

/**
 * @brief Build an ExportLogsServiceRequest body from the records one flush carries.
 *
 * @param records           The log records, oldest first.
 * @param nodeName          This node's name, as the service.instance.id resource attribute.
 * @param observedUnixNanos When the flush happened, the records' observed_time_unix_nano.
 * @return the protobuf body of the request.
 */
XMQ_EXPORT sptk::Buffer buildOtlpLogsRequest(const std::vector<OtlpLogRecord>& records,
                                             const std::string& nodeName,
                                             uint64_t observedUnixNanos);

/**
 * @brief The OpenTelemetry export: the broker as a pusher of metrics and logs.
 *
 * Where the Prometheus endpoint waits to be scraped, this pushes: every interval_seconds it
 * POSTs the metrics to <endpoint>/v1/metrics, and, when log export is on, the accumulated log
 * records to <endpoint>/v1/logs. The figures are the same SystemStatistics and HostMetrics the
 * Prometheus endpoint answers with, so the two exports cannot disagree.
 *
 * One object for the lifetime of the process, like the Prometheus endpoint: applying new
 * settings configures it and starts or stops its thread, and the log bridge holds a weak
 * reference so the two do not keep each other alive. A collector that cannot be reached loses
 * pushes, not the broker.
 */
class XMQ_EXPORT OtlpExporter final
{
public:
    /// Returns the broker counters, or nothing while MQTT is stopped.
    using BrokerMetricsProvider = std::function<std::optional<BrokerMetrics>()>;

    /**
     * @brief Constructor.
     * @param brokerMetrics Returns the counters of the running broker, when there is one.
     * @param nodeName      This node's name, reported as the service.instance.id.
     */
    OtlpExporter(BrokerMetricsProvider brokerMetrics, std::string nodeName);

    ~OtlpExporter();

    OtlpExporter(const OtlpExporter&) = delete;
    OtlpExporter& operator=(const OtlpExporter&) = delete;

    /**
     * @brief Where the push failures are reported.
     *
     * Set once after the log engine exists: the exporter is built before it, because the log
     * engine is built around this object.
     */
    void setLogEngine(std::shared_ptr<sptk::LogEngine> logEngine);

    /**
     * @brief Replace what is pushed, and start or stop the thread with it.
     *
     * Safe to call repeatedly: a changed endpoint, interval or credentials is applied by
     * restarting the thread, the way the Prometheus endpoint replaces its listener. An endpoint
     * that cannot be used leaves the exporter inactive rather than throwing: metrics are
     * auxiliary, and the caller has already validated what the interface can.
     */
    void apply(const OtlpConfig& config);

    /// Whether the exporter is configured and its thread is running.
    [[nodiscard]] bool active() const;

    /**
     * @brief Queue one log record for export.
     *
     * Called from whatever thread logged the message, so it takes the queue lock and nothing
     * else. Records beyond the queue's size are dropped oldest first, and the drop is counted
     * and reported once per overflow.
     */
    void submitLog(const OtlpLogRecord& record);

    /**
     * @brief Whether a record at this priority should be queued right now.
     *
     * The log bridge asks this per message: one atomic pair of reads, no lock.
     */
    [[nodiscard]] bool acceptsLog(int syslogPriority) const;

private:
    void run();
    void stopThread();
    void pushMetrics();
    void flushLogs();
    /// One push to the collector. Returns false and reports the reason when it failed.
    bool push(const std::string& signal, const sptk::Buffer& body, const std::string& what);
    void reportFailure(const std::string& what, const std::string& reason);
    void reportRecovered(const std::string& what);

    BrokerMetricsProvider         m_brokerMetrics;
    std::string                   m_nodeName;
    std::shared_ptr<sptk::LogEngine> m_logEngine;

    mutable std::mutex            m_mutex;        ///< Guards the configuration and the thread.
    OtlpConfig                    m_config;
    std::string                   m_basePath;    ///< The endpoint's path the signals append to.
    std::string                   m_host;
    uint16_t                      m_port {0};
    std::string                   m_caFile;      ///< Copied from the configuration for the TLS client.
    bool                          m_encrypted {false};

    std::thread                   m_thread;
    std::atomic<bool>             m_running {false};
    std::mutex                    m_waitMutex;    ///< Guards the condition variable only.
    std::condition_variable       m_wakeup;

    std::atomic<bool>             m_logsActive {false};
    std::atomic<int>              m_logMinPriority {6};

    HostMetrics                   m_hostMetrics;  ///< Kept for the interval between two pushes.

    std::mutex                    m_logMutex;     ///< Guards the queue and the drop count.
    std::deque<OtlpLogRecord>     m_logQueue;
    uint64_t                      m_droppedLogs {0};

    uint64_t                      m_failures {0};     ///< Consecutive failed pushes; 0 means healthy.
    bool                          m_failureReported {false};

    static constexpr size_t       maxLogQueue = 4096;
    static constexpr size_t       logFlushIntervalSeconds = 5;
};

/**
 * @brief Sends the log records to the OpenTelemetry export beside the file.
 *
 * Wraps the engine the controller built - the file engine, or the JSON one - and forwards every
 * message to it unchanged. What it adds is a copy of the message into the exporter's queue,
 * with the logger prefixes the JSON engine parses taken off and reported as attributes instead.
 *
 * The exporter's own reports are not queued: they come back through this engine when the
 * exporter reports a push failure, and queueing them would feed the failure that caused them.
 */
class XMQ_EXPORT OtlpLogBridge final : public sptk::LogEngine
{
public:
    /**
     * @brief Constructor.
     * @param inner     The engine the messages are written to, unchanged.
     * @param exporter  The export the records are queued to; held weakly so the exporter and
     *                  the bridge do not own each other.
     * @param nodeName  This node's name, so a "(name) " prefix is not a component.
     */
    OtlpLogBridge(std::shared_ptr<sptk::LogEngine> inner, std::shared_ptr<OtlpExporter> exporter,
                  std::string nodeName);

    ~OtlpLogBridge() override;

    bool saveMessage(const sptk::Logger::Message& message) override;

    void flush() override;

    void reset() override;

    std::filesystem::path rotate(size_t keepArchives) override;

private:
    std::shared_ptr<sptk::LogEngine> m_inner;
    std::weak_ptr<OtlpExporter>      m_exporter;
    std::string                      m_nodeName;
};

} // namespace xmq