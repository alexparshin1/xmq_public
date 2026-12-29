/*
 * This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at https://mozilla.org/MPL/2.0/.
 */

#include "OtlpExporter.h"

#include "OtlpEndpoint.h"
#include "base/xmq-config.h"
#include "common/HostName.h"

#include <sptk5/Base64.h>
#include <sptk5/net/Host.h>
#include <sptk5/net/HttpConnect.h>
#include <sptk5/net/SSLSocket.h>
#include <sptk5/net/TCPSocket.h>

#include <algorithm>
#include <chrono>
#include <cstring>

using namespace std;
using namespace sptk;

namespace xmq {

namespace {

/// The prefix the exporter's own reports carry, so the log bridge does not queue them.
constexpr auto exporterPrefix = "[OTLP] ";

/**
 * @brief The subset of the protobuf wire format the OTLP messages need.
 *
 * Hand written because the build has no protobuf dependency, and the messages exported are
 * small and fixed: varints, 64-bit fixed fields and length-delimited submessages. Field
 * numbers follow opentelemetry-proto v1 - notably NumberDataPoint's renumbered fields
 * (time_unix_nano 3, as_double 4, as_int 6) that current collectors decode.
 */
class ProtoWriter
{
public:
    void varint(uint64_t value)
    {
        while (value > 0x7F)
        {
            m_output.push_back(static_cast<char>((value & 0x7F) | 0x80));
            value >>= 7;
        }
        m_output.push_back(static_cast<char>(value));
    }

    void tag(uint32_t field, uint32_t wireType)
    {
        varint((static_cast<uint64_t>(field) << 3) | wireType);
    }

    void lengthDelimited(uint32_t field, const string& value)
    {
        tag(field, 2);
        varint(value.size());
        m_output.append(value);
    }

    void stringField(uint32_t field, const string& value)
    {
        lengthDelimited(field, value);
    }

    void boolField(uint32_t field, bool value)
    {
        tag(field, 0);
        varint(value ? 1 : 0);
    }

    void int64Field(uint32_t field, uint64_t value)
    {
        tag(field, 0);
        varint(value);
    }

    void fixed64Field(uint32_t field, uint64_t value)
    {
        tag(field, 1);
        // fixed64 is little-endian on the wire, whatever the host is.
        for (int shift = 0; shift < 64; shift += 8)
        {
            m_output.push_back(static_cast<char>((value >> shift) & 0xFF));
        }
    }

    void doubleField(uint32_t field, double value)
    {
        uint64_t bits = 0;
        memcpy(&bits, &value, sizeof(bits));
        fixed64Field(field, bits);
    }

    void sfixed64Field(uint32_t field, int64_t value)
    {
        fixed64Field(field, static_cast<uint64_t>(value));
    }

    [[nodiscard]] const string& str() const
    {
        return m_output;
    }

private:
    string m_output;
};

/// The OTel severity numbers of the log priorities, by the syslog numbers LogPriority carries.
int severityNumberFor(LogPriority priority)
{
    using enum LogPriority;
    switch (priority)
    {
        case Debug:
            return 5;    ///< SEVERITY_NUMBER_DEBUG
        case Info:
            return 9;    ///< SEVERITY_NUMBER_INFO
        case Notice:
            return 10;   ///< SEVERITY_NUMBER_INFO2
        case Warning:
            return 13;   ///< SEVERITY_NUMBER_WARN
        case Error:
            return 17;   ///< SEVERITY_NUMBER_ERROR
        case Critical:
            return 20;   ///< SEVERITY_NUMBER_ERROR4
        case Alert:
            return 21;   ///< SEVERITY_NUMBER_FATAL
        case Panic:
            return 24;   ///< SEVERITY_NUMBER_FATAL4
    }
    return 0;
}

uint64_t nowUnixNanos()
{
    return static_cast<uint64_t>(
        chrono::duration_cast<chrono::nanoseconds>(chrono::system_clock::now().time_since_epoch()).count());
}

uint64_t dateTimeToNanos(const DateTime& timestamp)
{
    short hour = 0;
    short minute = 0;
    short second = 0;
    short millisecond = 0;
    timestamp.decodeTime(&hour, &minute, &second, &millisecond);
    const auto seconds = static_cast<uint64_t>(static_cast<time_t>(timestamp));
    return seconds * 1000000000ULL + static_cast<uint64_t>(millisecond) * 1000000ULL;
}

/// Resource.attributes: who these records come from, once per request rather than per record.
void appendResourceAttributes(ProtoWriter& resource, const string& nodeName)
{
    const auto attribute = [&resource](const char* key, const string& value)
    {
        ProtoWriter keyValuePair;
        keyValuePair.stringField(1, key);            // KeyValue.key
        ProtoWriter anyValue;
        anyValue.stringField(1, value);              // AnyValue.string_value
        keyValuePair.lengthDelimited(2, anyValue.str()); // KeyValue.value
        resource.lengthDelimited(1, keyValuePair.str());  // Resource.attributes
    };
    attribute("service.name", "xmq");
    attribute("service.version", XMQ_VERSION_NUMBER);
    attribute("service.instance.id", nodeName);
    attribute("host.name", thisHostName().c_str());
}

/**
 * @brief One metric, its name and type, and the single data point that carries its value.
 *
 * A counter is a monotonic cumulative Sum; anything else is a Gauge. The value is an integer
 * unless isDouble says otherwise - the broker counters are, the host percentages are not.
 */
struct MetricValue
{
    string      name;
    string      description;
    const char* unit {nullptr}; // OTel unit is optional; most broker counters carry none
    bool        counter {false};
    bool        isDouble {false};
    uint64_t    intValue {0};
    double      doubleValue {0};
};

void appendMetric(ProtoWriter& scope, const MetricValue& metric, uint64_t timeUnixNanos)
{
    ProtoWriter dataPoint;
    dataPoint.fixed64Field(3, timeUnixNanos);    // NumberDataPoint.time_unix_nano
    if (metric.isDouble)
    {
        dataPoint.doubleField(4, metric.doubleValue); // NumberDataPoint.as_double
    }
    else
    {
        dataPoint.sfixed64Field(6, static_cast<int64_t>(metric.intValue)); // NumberDataPoint.as_int
    }

    ProtoWriter metricWriter;
    metricWriter.stringField(1, metric.name);
    metricWriter.stringField(2, metric.description);
    if (metric.unit != nullptr && metric.unit[0] != '\0')
    {
        metricWriter.stringField(3, metric.unit);
    }
    if (metric.counter)
    {
        ProtoWriter sum;
        sum.lengthDelimited(1, dataPoint.str()); // Sum.data_points
        sum.int64Field(2, 2);                    // AGGREGATION_TEMPORALITY_CUMULATIVE
        sum.boolField(3, true);                  // is_monotonic
        metricWriter.lengthDelimited(7, sum.str()); // Metric.sum
    }
    else
    {
        ProtoWriter gauge;
        gauge.lengthDelimited(1, dataPoint.str()); // Gauge.data_points
        metricWriter.lengthDelimited(5, gauge.str()); // Metric.gauge
    }
    scope.lengthDelimited(2, metricWriter.str()); // ScopeMetrics.metrics
}

/// Take one prefix of the form &lt;open&gt;value&lt;close&gt; " off the front, as the JSON log does.
bool takePrefix(string& text, const char open, const char close, string& value)
{
    if (text.empty() || text.front() != open)
    {
        return false;
    }

    const auto end = text.find(close, 1);
    if (end == string::npos || end == 1 || end + 1 >= text.size() || text[end + 1] != ' ')
    {
        return false;
    }

    value.assign(text, 1, end - 1);
    text.erase(0, end + 2);
    return true;
}

} // namespace

Buffer buildOtlpMetricsRequest(const optional<BrokerMetrics>& broker, const HostMetricsSnapshot& host,
                               const string& nodeName, uint64_t timeUnixNanos)
{
    ProtoWriter resource;
    appendResourceAttributes(resource, nodeName);

    ProtoWriter scope;

    // xmq_up always, as on the Prometheus endpoint: a stopped broker reports zero rather than
    // disappearing, so the collector sees the gap instead of a stale series.
    appendMetric(scope, MetricValue {"xmq_up", "Whether the MQTT broker is running.", "", false, false,
                                     broker ? uint64_t {1} : uint64_t {0}, uint64_t {0}},
                 timeUnixNanos);

    if (broker)
    {
        // The same figures, names and descriptions the Prometheus endpoint answers with.
        const auto gauges = [&scope, timeUnixNanos](const char* name, const char* description,
                                                    const char* unit, uint64_t value)
        {
            appendMetric(scope, MetricValue {name, description, unit, false, false, value, 0}, timeUnixNanos);
        };
        const auto counters = [&scope, timeUnixNanos](const char* name, const char* description,
                                                      const char* unit, uint64_t value)
        {
            appendMetric(scope, MetricValue {name, description, unit, true, false, value, 0}, timeUnixNanos);
        };

        gauges("xmq_broker_clients_connected", "Clients currently connected.", nullptr, broker->clientsConnected);
        gauges("xmq_broker_clients_maximum", "Most clients connected at one time.", nullptr, broker->clientsMaximum);
        counters("xmq_broker_clients_total", "Clients that have connected since the broker started.", nullptr,
                 broker->clientsTotal);
        counters("xmq_broker_clients_disconnected_total", "Clients that have disconnected since the broker started.",
                 nullptr, broker->clientsDisconnected);
        counters("xmq_broker_messages_received_total", "MQTT messages received.", nullptr, broker->messagesReceived);
        counters("xmq_broker_messages_sent_total", "MQTT messages sent.", nullptr, broker->messagesSent);
        counters("xmq_broker_publish_received_total", "PUBLISH messages received.", nullptr, broker->publishReceived);
        counters("xmq_broker_publish_sent_total", "PUBLISH messages sent.", nullptr, broker->publishSent);
        counters("xmq_broker_publish_dropped_total", "PUBLISH messages dropped because no client could take them.",
                 nullptr, broker->publishDropped);
        counters("xmq_broker_publish_duplicate_total",
                 "PUBLISH messages detected as duplicates of an earlier one from the same client.",
                 nullptr, broker->publishDuplicate);
        counters("xmq_broker_publish_rate_limited_total",
                 "PUBLISH messages refused by the per-client rate limit.",
                 nullptr, broker->publishRateLimited);
        counters("xmq_broker_sparkplug_invalid_payloads_total",
                 "SparkplugB payloads refused by the Sparkplug module as invalid.",
                 nullptr, broker->sparkplugInvalidPayloads);
        gauges("xmq_broker_retained_messages", "Retained messages held.", nullptr, broker->messagesRetained);
        gauges("xmq_broker_stored_messages", "Messages held for later delivery: retained plus queued.", nullptr,
               broker->messagesStored);
        counters("xmq_broker_bytes_received_total", "Bytes received from clients.", "By", broker->bytesReceived);
        counters("xmq_broker_bytes_sent_total", "Bytes sent to clients.", "By", broker->bytesSent);
        gauges("xmq_broker_subscriptions", "Subscriptions held.", nullptr, broker->subscriptions);
        counters("xmq_broker_cluster_messages_received_total", "Messages received from cluster peers.", nullptr,
                 broker->clusterMessagesReceived);
        gauges("xmq_broker_queue_receive", "Messages waiting in the receive queues.", nullptr, broker->queueReceive);
        gauges("xmq_broker_queue_send", "Messages waiting in the send queues.", nullptr, broker->queueSend);
        gauges("xmq_broker_queue_delivery", "Messages waiting in the delivery queues.", nullptr, broker->queueDelivery);
        counters("xmq_broker_write_capacity_pauses_total", "Sessions paused for exceeding the write capacity.",
                 nullptr, broker->writeCapacityPauses);
        gauges("xmq_broker_write_capacity_paused_sessions", "Sessions paused right now.", nullptr,
               broker->writeCapacityPausedSessions);
        gauges("xmq_cluster_enabled", "Whether cluster mode is enabled on this node.", nullptr, broker->clusterEnabled);
        gauges("xmq_cluster_nodes", "Registered nodes in this cluster.", nullptr, broker->clusterNodes);
        gauges("xmq_cluster_connected_peers", "Cluster peers with an open link to this node.", nullptr,
               broker->clusterConnectedPeers);
        gauges("xmq_cluster_links", "Open outgoing links from this node to its peers.", nullptr, broker->clusterLinks);
        gauges("xmq_broker_uptime_seconds", "Seconds since the broker started serving.", "s", broker->uptimeSeconds);
    }

    if (host.m_available)
    {
        const auto hostGauge = [&scope, timeUnixNanos](const char* name, const char* description, const char* unit,
                                                       bool isDouble, double doubleValue, uint64_t intValue)
        {
            appendMetric(scope, MetricValue {name, description, unit, false, isDouble, intValue, doubleValue},
                         timeUnixNanos);
        };
        hostGauge("xmq_host_cpu_percent", "Whole-machine CPU use, percent of all cores.", "%", true,
                  host.m_cpuPercentTotal, 0);
        hostGauge("xmq_host_cpu_cores", "Hardware threads on this machine.", nullptr, false, 0, host.m_cpuCores);
        hostGauge("xmq_host_memory_used_bytes", "Memory in use, excluding reclaimable cache.", "By", false, 0,
                  host.m_memoryUsed);
        hostGauge("xmq_host_memory_available_bytes", "Memory available to start new work.", "By", false, 0,
                  host.m_memoryAvailable);
        hostGauge("xmq_host_memory_total_bytes", "Physical memory installed.", "By", false, 0, host.m_memoryTotal);
        hostGauge("xmq_process_cpu_percent", "This process's CPU use, percent of one core.", "%", true,
                  host.m_cpuPercentProcess, 0);
        hostGauge("xmq_process_resident_memory_bytes", "Resident memory of this process.", "By", false, 0,
                  host.m_memoryUsedByProcess);
        hostGauge("xmq_process_uptime_seconds", "Seconds since this process started.", "s", false, 0,
                  host.m_processUptimeSeconds);
    }

    ProtoWriter resourceMetrics;
    resourceMetrics.lengthDelimited(1, resource.str()); // ResourceMetrics.resource
    resourceMetrics.lengthDelimited(2, scope.str());    // ResourceMetrics.scope_metrics

    ProtoWriter request;
    request.lengthDelimited(1, resourceMetrics.str()); // ExportMetricsServiceRequest.resource_metrics
    return Buffer(request.str());
}

Buffer buildOtlpLogsRequest(const vector<OtlpLogRecord>& records, const string& nodeName,
                            uint64_t observedUnixNanos)
{
    ProtoWriter resource;
    appendResourceAttributes(resource, nodeName);

    ProtoWriter scope;
    for (const auto& record: records)
    {
        ProtoWriter logRecord;
        logRecord.fixed64Field(1, record.timeUnixNanos);          // LogRecord.time_unix_nano
        logRecord.int64Field(2, static_cast<uint64_t>(record.severityNumber)); // severity_number
        logRecord.stringField(3, record.severityText);            // severity_text
        ProtoWriter body;
        body.stringField(1, record.body);                         // AnyValue.string_value
        logRecord.lengthDelimited(5, body.str());                 // LogRecord.body
        for (const auto& [key, value]: record.attributes)
        {
            ProtoWriter attribute;
            attribute.stringField(1, key);
            ProtoWriter anyValue;
            anyValue.stringField(1, value);
            attribute.lengthDelimited(2, anyValue.str());
            logRecord.lengthDelimited(6, attribute.str());        // LogRecord.attributes
        }
        logRecord.fixed64Field(11, observedUnixNanos);            // LogRecord.observed_time_unix_nano
        scope.lengthDelimited(2, logRecord.str());                // ScopeLogs.log_records
    }

    ProtoWriter resourceLogs;
    resourceLogs.lengthDelimited(1, resource.str()); // ResourceLogs.resource
    resourceLogs.lengthDelimited(2, scope.str());    // ResourceLogs.scope_logs

    ProtoWriter request;
    request.lengthDelimited(1, resourceLogs.str()); // ExportLogsServiceRequest.resource_logs
    return Buffer(request.str());
}

OtlpExporter::OtlpExporter(BrokerMetricsProvider brokerMetrics, string nodeName)
    : m_brokerMetrics(std::move(brokerMetrics))
    , m_nodeName(std::move(nodeName))
{
}

OtlpExporter::~OtlpExporter()
{
    stopThread();
}

void OtlpExporter::setLogEngine(shared_ptr<LogEngine> logEngine)
{
    m_logEngine = std::move(logEngine);
}

void OtlpExporter::apply(const OtlpConfig& config)
{
    const scoped_lock lock(m_mutex);

    // A changed target is applied by restarting the thread, the way the Prometheus endpoint
    // replaces its listener. The thread never takes this mutex, so joining under it is safe.
    stopThread();

    m_failures = 0;
    m_failureReported = false;

    m_config = config;
    m_logsActive = false;
    m_logMinPriority = config.logMinPriority;

    if (!config.enabled || config.endpoint.empty())
    {
        return;
    }

    string error;
    const auto endpoint = parseOtlpEndpoint(config.endpoint, error);
    if (!endpoint)
    {
        // The interface and the file loader both validate the endpoint; one that still cannot
        // be used leaves the exporter inactive rather than throwing into the caller.
        return;
    }

    m_encrypted = endpoint->encrypted;
    m_host = endpoint->host;
    m_port = endpoint->port;
    m_caFile = config.caFile;
    m_basePath = endpoint->basePath;

    m_running = true;
    m_logsActive = config.logsEnabled;
    try
    {
        m_thread = thread(&OtlpExporter::run, this);
    }
    catch (...)
    {
        m_running = false;
        m_logsActive = false;
        throw;
    }
}

bool OtlpExporter::active() const
{
    return m_running.load();
}

bool OtlpExporter::acceptsLog(int syslogPriority) const
{
    return m_logsActive.load() && syslogPriority <= m_logMinPriority.load();
}

void OtlpExporter::submitLog(const OtlpLogRecord& record)
{
    const scoped_lock lock(m_logMutex);
    if (m_logQueue.size() >= maxLogQueue)
    {
        // The oldest records go: a burst ahead of a slow collector is worth more than the
        // backlog behind it, and the cap is what keeps a down collector from filling memory.
        m_logQueue.pop_front();
        ++m_droppedLogs;
        if (m_droppedLogs == 1 || m_droppedLogs % 1000 == 0)
        {
            if (m_logEngine)
            {
                Logger(*m_logEngine, exporterPrefix).warning(
                    "The OTLP log queue is full; " + to_string(m_droppedLogs) +
                    (m_droppedLogs == 1 ? " record" : " records") +
                    " dropped. The collector is not taking records fast enough.");
            }
        }
    }
    m_logQueue.push_back(record);
}

void OtlpExporter::stopThread()
{
    m_logsActive = false;
    if (m_thread.joinable())
    {
        {
            const scoped_lock lock(m_waitMutex);
            m_running = false;
        }
        m_wakeup.notify_all();
        m_thread.join();
    }
}

void OtlpExporter::run()
{
    const auto interval = chrono::seconds(m_config.intervalSeconds);
    auto nextMetrics = chrono::steady_clock::now() + interval;
    auto nextLogFlush =
        chrono::steady_clock::now() + chrono::seconds(logFlushIntervalSeconds);

    while (true)
    {
        const auto wakeAt = min(nextMetrics, nextLogFlush);
        {
            unique_lock lock(m_waitMutex);
            m_wakeup.wait_until(lock, wakeAt, [this]
                                { return !m_running.load(); });
            if (!m_running.load())
            {
                break;
            }
        }

        const auto now = chrono::steady_clock::now();
        if (now >= nextMetrics)
        {
            pushMetrics();
            nextMetrics = chrono::steady_clock::now() + interval;
        }
        if (chrono::steady_clock::now() >= nextLogFlush)
        {
            nextLogFlush = chrono::steady_clock::now() + chrono::seconds(logFlushIntervalSeconds);
            flushLogs();
        }
    }
}

void OtlpExporter::pushMetrics()
{
    const auto broker = m_brokerMetrics ? m_brokerMetrics() : optional<BrokerMetrics> {};
    const auto host = m_hostMetrics.read();
    push("/v1/metrics", buildOtlpMetricsRequest(broker, host, m_nodeName, nowUnixNanos()), "metrics");
}

void OtlpExporter::flushLogs()
{
    vector<OtlpLogRecord> records;
    {
        const scoped_lock lock(m_logMutex);
        if (m_logQueue.empty())
        {
            return;
        }
        records.assign(m_logQueue.begin(), m_logQueue.end());
        m_logQueue.clear();
    }
    push("/v1/logs", buildOtlpLogsRequest(records, m_nodeName, nowUnixNanos()), "logs");
}

bool OtlpExporter::push(const string& signal, const Buffer& body, const string& what)
{
    try
    {
        shared_ptr<TCPSocket> socket;
        if (m_encrypted)
        {
            auto tls = make_shared<SSLSocket>();
            // The collector's certificate is verified against the system trust, or against the
            // private authority the configuration names. Verification is never skipped.
            tls->configureClientVerification(String(m_host), String(m_caFile));
            socket = tls;
        }
        else
        {
            socket = make_shared<TCPSocket>();
        }
        socket->open(Host(m_host, m_port), Socket::OpenMode::CONNECT, true, chrono::seconds(10));

        HttpConnect http(socket);
        http.requestHeaders()["Content-Type"] = "application/x-protobuf";
        if (!m_config.username.empty())
        {
            String credentials;
            const string pair = m_config.username + ":" + m_config.password;
            Base64::encode(credentials, Buffer(pair));
            http.requestHeaders()["Authorization"] = "Basic " + credentials;
        }

        Buffer response;
        const auto status = http.cmd_post(m_basePath + signal, HttpParams(), body, response, {}, nullptr,
                                          chrono::seconds(30));
        if (status < 200 || status >= 300)
        {
            reportFailure(what, "the collector answered HTTP " + to_string(status));
            return false;
        }
        reportRecovered(what);
        return true;
    }
    catch (const std::exception& exception)
    {
        reportFailure(what, exception.what());
        return false;
    }
}

void OtlpExporter::reportFailure(const string& what, const string& reason)
{
    ++m_failures;
    if (m_failureReported && m_failures % 100 != 0)
    {
        // A collector that stays down would otherwise log once per interval forever; the first
        // failure of the episode and every hundredth after it say enough.
        return;
    }
    m_failureReported = true;
    if (m_logEngine)
    {
        Logger(*m_logEngine, exporterPrefix).warning("The OTLP " + what + " export failed: " + reason +
                                                     ". Pushes are lost until it answers again.");
    }
}

void OtlpExporter::reportRecovered(const string& what)
{
    if (m_failureReported)
    {
        m_failureReported = false;
        if (m_logEngine)
        {
            Logger(*m_logEngine, exporterPrefix).info("The OTLP " + what + " export is working again.");
        }
    }
    m_failures = 0;
}

OtlpLogBridge::OtlpLogBridge(shared_ptr<LogEngine> inner, shared_ptr<OtlpExporter> exporter, string nodeName)
    : LogEngine("OtlpLogBridge")
    , m_inner(std::move(inner))
    , m_exporter(std::move(exporter))
    , m_nodeName(std::move(nodeName))
{
}

OtlpLogBridge::~OtlpLogBridge()
{
    // Stop the save thread while m_inner is still alive, for the reason the LogEngine
    // documentation gives: the base destructor would run after the members are gone.
    shutdown();
}

bool OtlpLogBridge::saveMessage(const Logger::Message& message)
{
    const bool saved = m_inner->saveMessage(message);

    if (!message.message.starts_with(exporterPrefix))
    {
        if (const auto exporter = m_exporter.lock();
            exporter && exporter->acceptsLog(static_cast<int>(message.priority)))
        {
            OtlpLogRecord record;
            record.timeUnixNanos = dateTimeToNanos(message.timestamp);
            record.severityNumber = severityNumberFor(message.priority);
            record.severityText = LogEngine::priorityName(message.priority).toLowerCase().c_str();

            // The logger prefixes are what the JSON engine parses into fields; the same copy is
            // reported as attributes, and the body carries the message on its own.
            string text = message.message;
            string prefix;
            string subject;
            string scope;
            const bool hasComponentPrefix = takePrefix(text, '(', ')', prefix) && prefix != m_nodeName;
            takePrefix(text, '<', '>', subject);
            takePrefix(text, '[', ']', scope);

            record.body = text;
            if (hasComponentPrefix)
            {
                record.attributes.emplace_back("component", prefix);
            }
            if (!subject.empty())
            {
                record.attributes.emplace_back("subject", subject);
            }
            if (!scope.empty())
            {
                record.attributes.emplace_back("scope", scope);
            }
            exporter->submitLog(record);
        }
    }
    return saved;
}

void OtlpLogBridge::flush()
{
    m_inner->flush();
}

void OtlpLogBridge::reset()
{
    LogEngine::reset();
    m_inner->reset();
}

filesystem::path OtlpLogBridge::rotate(const size_t keepArchives)
{
    return m_inner->rotate(keepArchives);
}

} // namespace xmq