/*
 * This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at https://mozilla.org/MPL/2.0/.
 */

#include "server/OtlpExporter.h"
#include "server/OtlpEndpoint.h"

#include "base/xmq-config.h"

#include <gtest/gtest.h>
#include <sptk5/Base64.h>
#include <sptk5/LogPriority.h>
#include <sptk5/Logger.h>
#include <sptk5/net/Host.h>
#include <sptk5/net/TCPSocket.h>

#include <array>
#include <atomic>
#include <chrono>
#include <cstring>
#include <mutex>
#include <stdexcept>
#include <string>
#include <thread>

using namespace std;
using namespace std::chrono_literals;
using namespace sptk;
using namespace xmq;

namespace {

/**
 * @brief An ephemeral port nothing is listening on at the moment the caller gets it.
 *
 * Bound and released rather than guessed from a fixed range: the suite runs beside other
 * processes, and a port taken here fails the test instead of the feature.
 */
uint16_t freePort()
{
    TCPSocket probe;
    probe.host(Host("127.0.0.1", 0));
    probe.listen(0, false);

    sockaddr_in address {};
    socklen_t   length = sizeof(address);
    if (::getsockname(probe.fd(), reinterpret_cast<sockaddr*>(&address), &length) != 0)
    {
        probe.close();
        throw runtime_error("getsockname failed");
    }
    const auto port = ntohs(address.sin_port);
    probe.close();
    return port;
}

/**
 * @brief A protobuf field decoded from the wire format.
 *
 * The hand-written encoder in OtlpExporter.cpp produces a subset of protobuf: varints,
 * 64-bit fixed fields, and length-delimited submessages. This walks the encoded bytes
 * and extracts what the test needs to verify without a protobuf library.
 */
struct ProtoField
{
    uint32_t fieldNumber {0};
    uint32_t wireType {0};
    uint64_t varintValue {0};
    uint64_t fixed64Value {0};
    double   doubleValue {0};
    string   stringOrBytes;
};

/**
 * @brief Decode a varint from the buffer, advancing the position.
 * @return The varint value, or throws if the buffer ends mid-varint.
 */
uint64_t readVarint(const string& data, size_t& pos)
{
    uint64_t value = 0;
    int      shift = 0;
    while (pos < data.size())
    {
        const auto byte = static_cast<uint8_t>(data[pos++]);
        value |= static_cast<uint64_t>(byte & 0x7F) << shift;
        if ((byte & 0x80) == 0)
        {
            return value;
        }
        shift += 7;
        if (shift >= 64)
        {
            throw runtime_error("varint too long");
        }
    }
    throw runtime_error("varint truncated");
}

/**
 * @brief Read one protobuf field from the buffer.
 * @return The decoded field, or throws on malformed input.
 */
ProtoField readField(const string& data, size_t& pos)
{
    ProtoField field;
    const auto tag = readVarint(data, pos);
    field.fieldNumber = static_cast<uint32_t>(tag >> 3);
    field.wireType = static_cast<uint32_t>(tag & 0x7);

    switch (field.wireType)
    {
        case 0: // varint
            field.varintValue = readVarint(data, pos);
            break;
        case 1: // 64-bit
            if (pos + 8 > data.size())
            {
                throw runtime_error("fixed64 truncated");
            }
            field.fixed64Value = 0;
            for (int i = 7; i >= 0; --i)
            {
                field.fixed64Value = (field.fixed64Value << 8) | static_cast<uint8_t>(data[pos + i]);
            }
            pos += 8;
            // Also interpret as double for convenience
            memcpy(&field.doubleValue, &field.fixed64Value, sizeof(double));
            break;
        case 2: // length-delimited
            {
                const auto length = readVarint(data, pos);
                if (pos + length > data.size())
                {
                    throw runtime_error("length-delimited truncated");
                }
                field.stringOrBytes.assign(data, pos, length);
                pos += length;
            }
            break;
        case 5: // 32-bit
            if (pos + 4 > data.size())
            {
                throw runtime_error("fixed32 truncated");
            }
            field.fixed64Value = 0;
            for (int i = 3; i >= 0; --i)
            {
                field.fixed64Value = (field.fixed64Value << 8) | static_cast<uint8_t>(data[pos + i]);
            }
            pos += 4;
            break;
        default:
            throw runtime_error("unsupported wire type");
    }
    return field;
}

/**
 * @brief Read all fields from a buffer until the end.
 */
vector<ProtoField> readAllFields(const string& data)
{
    vector<ProtoField> fields;
    size_t             pos = 0;
    while (pos < data.size())
    {
        fields.push_back(readField(data, pos));
    }
    return fields;
}

/**
 * @brief The payload of the first length-delimited field with this number, or nothing.
 */
optional<string> findSubmessage(const string& data, const uint32_t fieldNumber)
{
    size_t pos = 0;
    while (pos < data.size())
    {
        const auto field = readField(data, pos);
        if (field.fieldNumber == fieldNumber && field.wireType == 2)
        {
            return field.stringOrBytes;
        }
    }
    return nullopt;
}

/**
 * @brief The payloads of every length-delimited field with this number, in wire order.
 */
vector<string> findAllSubmessages(const string& data, const uint32_t fieldNumber)
{
    vector<string> found;
    size_t         pos = 0;
    while (pos < data.size())
    {
        const auto field = readField(data, pos);
        if (field.fieldNumber == fieldNumber && field.wireType == 2)
        {
            found.push_back(field.stringOrBytes);
        }
    }
    return found;
}

/**
 * @brief Decode a KeyValue pair: key at field 1, value at field 2 (AnyValue.string_value at 1).
 */
void decodeKeyValue(const string& data, string& key, string& value)
{
    key.clear();
    value.clear();
    for (const auto& field: readAllFields(data))
    {
        if (field.fieldNumber == 1 && field.wireType == 2)
        {
            key = field.stringOrBytes;
        }
        else if (field.fieldNumber == 2 && field.wireType == 2)
        {
            value = findSubmessage(field.stringOrBytes, 1).value_or("");
        }
    }
}

/**
 * @brief A log engine that records every message for the test to verify.
 */
class RecordingLogEngine final : public LogEngine
{
public:
    explicit RecordingLogEngine()
        : LogEngine("recorder")
    {
    }

    ~RecordingLogEngine() override
    {
        shutdown();
    }

    vector<Logger::Message> messages;

    bool saveMessage(const Logger::Message& message) override
    {
        const scoped_lock lock(m_messagesMutex);
        messages.push_back(message);
        return true;
    }

    void clear()
    {
        const scoped_lock lock(m_messagesMutex);
        messages.clear();
    }

    /// Stop the save thread and wait for every queued message to be recorded.
    void stop()
    {
        shutdown();
    }

    /// A copy of the recorded messages, safe to read from another thread.
    [[nodiscard]] vector<Logger::Message> snapshot() const
    {
        const scoped_lock lock(m_messagesMutex);
        return messages;
    }

private:
    mutable mutex m_messagesMutex; ///< Guards messages while the save thread and a test share it.
};

/**
 * @brief A request the fake collector received.
 */
struct CapturedRequest
{
    string requestLine;   ///< e.g. "POST /v1/metrics HTTP/1.1"
    string headers;       ///< the header lines after the request line
    string body;
};

/**
 * @brief A minimal HTTP collector: records what the exporter pushes and answers with a status.
 *
 * The exporter opens one connection per push and expects a status line, headers and a body;
 * Content-Length: 0 with Connection: close is a complete answer HttpReader completes on.
 */
class FakeCollector
{
public:
    explicit FakeCollector(const uint16_t port, const int responseStatus = 200)
        : m_responseStatus(responseStatus)
    {
        m_server.host(Host("127.0.0.1", port));
        m_server.listen(port, true);
        m_thread = thread(&FakeCollector::run, this);
    }

    /// Change the status every following request is answered with, to simulate a failing collector.
    void setResponseStatus(const int status)
    {
        m_responseStatus = status;
    }

    ~FakeCollector()
    {
        m_running = false;
        if (m_thread.joinable())
        {
            m_thread.join();
        }
        m_server.close();
    }

    FakeCollector(const FakeCollector&) = delete;
    FakeCollector& operator=(const FakeCollector&) = delete;

    /// The requests captured so far, oldest first.
    [[nodiscard]] vector<CapturedRequest> requests() const
    {
        const scoped_lock lock(m_mutex);
        return m_requests;
    }

private:
    /// Accept and answer one request at a time, until the destructor stops it.
    void run()
    {
        while (m_running.load())
        {
            SocketType       clientFD {};
            sockaddr_storage clientInfo {};
            socklen_t        clientInfoLength = sizeof(clientInfo);
            if (!m_server.accept(clientFD, clientInfo, clientInfoLength, 200ms))
            {
                continue;
            }

            TCPSocket client;
            client.attachAccepted(clientFD, false);
            const auto request = readRequest(client);
            if (!request.requestLine.empty())
            {
                const scoped_lock lock(m_mutex);
                m_requests.push_back(request);
            }
            answer(client);
        }
    }

    /// The request line, the headers and the body of one request, or what arrived before the peer stopped.
    static CapturedRequest readRequest(TCPSocket& client)
    {
        CapturedRequest request;
        string          text;
        try
        {
            // The headers end at the empty line; the bytes behind it are the body already.
            while (text.find("\r\n\r\n") == string::npos && client.readyToRead(2s))
            {
                array<uint8_t, 4096> buffer {};
                const auto           received = client.read(buffer.data(), buffer.size());
                if (received == 0)
                {
                    break;
                }
                text.append(reinterpret_cast<const char*>(buffer.data()), received);
            }

            const auto end = text.find("\r\n\r\n");
            if (end == string::npos)
            {
                return request; // no complete request arrived
            }

            const string head = text.substr(0, end);
            const auto   lineEnd = head.find("\r\n");
            request.requestLine = head.substr(0, lineEnd);
            request.headers = head.substr(lineEnd + 2);

            // The body follows the empty line; read what Content-Length promises.
            size_t contentLength = 0;
            const auto lengthAt = request.headers.find("Content-Length: ");
            if (lengthAt != string::npos)
            {
                contentLength = static_cast<size_t>(stoull(request.headers.substr(lengthAt + 16)));
            }

            request.body = text.substr(end + 4);
            while (request.body.size() < contentLength && client.readyToRead(2s))
            {
                array<uint8_t, 4096> buffer {};
                const auto           received = client.read(buffer.data(), buffer.size());
                if (received == 0)
                {
                    break;
                }
                request.body.append(reinterpret_cast<const char*>(buffer.data()), received);
            }
            if (request.body.size() > contentLength)
            {
                request.body.resize(contentLength);
            }
        }
        catch (const ConnectionException&)
        {
        }
        return request;
    }

    void answer(TCPSocket& client)
    {
        try
        {
            const auto status = m_responseStatus.load();
            const string reason = status == 200 ? "OK" : "Error";
            client.write(String("HTTP/1.1 " + to_string(status) + " " + reason +
                                "\r\nContent-Length: 0\r\nConnection: close\r\n\r\n"));
        }
        catch (const ConnectionException&)
        {
        }
        client.close();
    }

    TCPSocket             m_server;
    thread                m_thread;
    atomic<bool>          m_running {true};
    atomic<int>           m_responseStatus;
    mutable std::mutex    m_mutex;
    vector<CapturedRequest> m_requests;
};

/**
 * @brief One Metric decoded out of a ScopeMetrics, with the field numbers it was found at.
 */
struct DecodedMetric
{
    string name;           ///< Metric.name, field 1
    string description;    ///< Metric.description, field 2
    string unit;           ///< Metric.unit, field 3
    bool   isGauge {false};        ///< Metric.gauge, field 5
    bool   isSum {false};          ///< Metric.sum, field 7
    uint64_t intValue {0};         ///< NumberDataPoint.as_int, field 6
    double doubleValue {0};        ///< NumberDataPoint.as_double, field 4
    uint64_t timeUnixNanos {0};    ///< NumberDataPoint.time_unix_nano, field 3
    bool   isMonotonic {false};    ///< Sum.is_monotonic, field 3
    uint64_t aggregationTemporality {0}; ///< Sum.aggregation_temporality, field 2
};

/**
 * @brief One LogRecord decoded out of a ScopeLogs.
 */
struct DecodedLogRecord
{
    uint64_t timeUnixNanos {0};   ///< LogRecord.time_unix_nano, field 1
    uint64_t severityNumber {0};  ///< LogRecord.severity_number, field 2
    string   severityText;        ///< LogRecord.severity_text, field 3
    string   body;                ///< LogRecord.body, field 5 (AnyValue.string_value at 1)
    vector<pair<string, string>> attributes; ///< LogRecord.attributes, field 6
};

/// NumberDataPoint: time_unix_nano=3 (fixed64), as_double=4 (fixed64), as_int=6 (sfixed64).
void decodeDataPoint(DecodedMetric& metric, const string& dataPoint)
{
    for (const auto& field: readAllFields(dataPoint))
    {
        if (field.fieldNumber == 3 && field.wireType == 1)
        {
            metric.timeUnixNanos = field.fixed64Value;
        }
        else if (field.fieldNumber == 4 && field.wireType == 1)
        {
            metric.doubleValue = field.doubleValue;
        }
        else if (field.fieldNumber == 6 && field.wireType == 1)
        {
            metric.intValue = static_cast<uint64_t>(static_cast<int64_t>(field.fixed64Value));
        }
    }
}

/// Every Metric one ExportMetricsServiceRequest body carries, oldest first.
vector<DecodedMetric> decodeMetrics(const string& requestBody)
{
    vector<DecodedMetric> metrics;
    for (const auto& resourceMetrics: findAllSubmessages(requestBody, 1)) // ExportMetricsServiceRequest.resource_metrics
    {
        for (const auto& scopeMetrics: findAllSubmessages(resourceMetrics, 2)) // ResourceMetrics.scope_metrics
        {
            for (const auto& metricData: findAllSubmessages(scopeMetrics, 2)) // ScopeMetrics.metrics
            {
                DecodedMetric metric;
                // Metric level: name=1, description=2, unit=3, gauge=5, sum=7
                for (const auto& field: readAllFields(metricData))
                {
                    if (field.fieldNumber == 1 && field.wireType == 2)
                    {
                        metric.name = field.stringOrBytes;
                    }
                    else if (field.fieldNumber == 2 && field.wireType == 2)
                    {
                        metric.description = field.stringOrBytes;
                    }
                    else if (field.fieldNumber == 3 && field.wireType == 2)
                    {
                        metric.unit = field.stringOrBytes;
                    }
                    else if (field.fieldNumber == 5 && field.wireType == 2)
                    {
                        metric.isGauge = true;
                        for (const auto& dataPoint: findAllSubmessages(field.stringOrBytes, 1)) // Gauge.data_points
                        {
                            decodeDataPoint(metric, dataPoint);
                        }
                    }
                    else if (field.fieldNumber == 7 && field.wireType == 2)
                    {
                        metric.isSum = true;
                        for (const auto& sumField: readAllFields(field.stringOrBytes))
                        {
                            if (sumField.fieldNumber == 2 && sumField.wireType == 0)
                            {
                                metric.aggregationTemporality = sumField.varintValue;
                            }
                            else if (sumField.fieldNumber == 3 && sumField.wireType == 0)
                            {
                                metric.isMonotonic = sumField.varintValue != 0;
                            }
                        }
                        for (const auto& dataPoint: findAllSubmessages(field.stringOrBytes, 1)) // Sum.data_points
                        {
                            decodeDataPoint(metric, dataPoint);
                        }
                    }
                }
                metrics.push_back(metric);
            }
        }
    }
    return metrics;
}

/// The Metric with this name, or nothing.
const DecodedMetric* findMetric(const vector<DecodedMetric>& metrics, const string& name)
{
    for (const auto& metric: metrics)
    {
        if (metric.name == name)
        {
            return &metric;
        }
    }
    return nullptr;
}

/// The KeyValue attributes one Resource carries, as key/value pairs.
vector<pair<string, string>> decodeResourceAttributes(const string& requestBody)
{
    vector<pair<string, string>> attributes;
    for (const auto& resourceMetrics: findAllSubmessages(requestBody, 1)) // ExportMetricsServiceRequest.resource_metrics
    {
        const auto resource = findSubmessage(resourceMetrics, 1); // ResourceMetrics.resource
        if (!resource)
        {
            continue;
        }
        for (const auto& keyValue: findAllSubmessages(*resource, 1)) // Resource.attributes
        {
            string key, value;
            decodeKeyValue(keyValue, key, value);
            attributes.emplace_back(key, value);
        }
    }
    return attributes;
}

/// Every LogRecord one ExportLogsServiceRequest body carries, oldest first.
vector<DecodedLogRecord> decodeLogRecords(const string& requestBody)
{
    vector<DecodedLogRecord> records;
    for (const auto& resourceLogs: findAllSubmessages(requestBody, 1)) // ExportLogsServiceRequest.resource_logs
    {
        for (const auto& scopeLogs: findAllSubmessages(resourceLogs, 2)) // ResourceLogs.scope_logs
        {
            for (const auto& logData: findAllSubmessages(scopeLogs, 2)) // ScopeLogs.log_records
            {
                DecodedLogRecord record;
                // LogRecord level: time_unix_nano=1, severity_number=2, severity_text=3, body=5, attributes=6
                for (const auto& field: readAllFields(logData))
                {
                    if (field.fieldNumber == 1 && field.wireType == 1)
                    {
                        record.timeUnixNanos = field.fixed64Value;
                    }
                    else if (field.fieldNumber == 2 && field.wireType == 0)
                    {
                        record.severityNumber = field.varintValue;
                    }
                    else if (field.fieldNumber == 3 && field.wireType == 2)
                    {
                        record.severityText = field.stringOrBytes;
                    }
                    else if (field.fieldNumber == 5 && field.wireType == 2)
                    {
                        record.body = findSubmessage(field.stringOrBytes, 1).value_or("");
                    }
                    else if (field.fieldNumber == 6 && field.wireType == 2)
                    {
                        string key, value;
                        decodeKeyValue(field.stringOrBytes, key, value);
                        record.attributes.emplace_back(key, value);
                    }
                }
                records.push_back(record);
            }
        }
    }
    return records;
}

} // namespace

TEST(OtlpExporterTests, MetricsRequestContainsExpectedResourceAttributes)
{
    BrokerMetrics broker;
    broker.clientsConnected = 5;
    broker.clientsTotal = 10;

    HostMetricsSnapshot host;
    host.m_available = true;
    host.m_cpuPercentTotal = 25.5;
    host.m_cpuCores = 8;
    host.m_memoryUsed = 4096;
    host.m_memoryAvailable = 8192;
    host.m_memoryTotal = 16384;
    host.m_cpuPercentProcess = 10.2;
    host.m_memoryUsedByProcess = 512;
    host.m_processUptimeSeconds = 120;

    const auto body = buildOtlpMetricsRequest(broker, host, "test-node", 1234567890ULL);
    const auto bodyStr = string(reinterpret_cast<const char*>(body.data()), body.bytes());

    // ExportMetricsServiceRequest.resource_metrics (field 1) -> ResourceMetrics.resource (field 1)
    // -> Resource.attributes (field 1, repeated KeyValue).
    const auto attributes = decodeResourceAttributes(bodyStr);
    ASSERT_GE(attributes.size(), 4U);

    bool foundServiceName = false, foundServiceVersion = false, foundInstanceId = false, foundHostName = false;
    for (const auto& [key, value]: attributes)
    {
        if (key == "service.name")
        {
            EXPECT_EQ("xmq", value);
            foundServiceName = true;
        }
        else if (key == "service.version")
        {
            EXPECT_EQ(XMQ_VERSION_NUMBER, value) << "version was: " << (value.empty() ? "(empty)" : value.c_str());
            foundServiceVersion = true;
        }
        else if (key == "service.instance.id")
        {
            EXPECT_EQ("test-node", value);
            foundInstanceId = true;
        }
        else if (key == "host.name")
        {
            EXPECT_FALSE(value.empty());
            foundHostName = true;
        }
    }
    EXPECT_TRUE(foundServiceName);
    EXPECT_TRUE(foundServiceVersion);
    EXPECT_TRUE(foundInstanceId);
    EXPECT_TRUE(foundHostName);
}

TEST(OtlpExporterTests, MetricsRequestEncodesMetricWithGaugeAndSum)
{
    BrokerMetrics broker;
    broker.clientsConnected = 7;
    broker.publishReceived = 1234;

    HostMetricsSnapshot host;
    host.m_available = false;

    const auto body = buildOtlpMetricsRequest(broker, host, "node", 999ULL);
    const auto bodyStr = string(reinterpret_cast<const char*>(body.data()), body.bytes());

    const auto metrics = decodeMetrics(bodyStr);

    // xmq_up always, plus the broker counters.
    ASSERT_GE(metrics.size(), 3U);

    // xmq_up: Metric.name at field 1, Gauge at field 5, value at NumberDataPoint.as_int (field 6),
    // time at NumberDataPoint.time_unix_nano (field 3).
    const auto* up = findMetric(metrics, "xmq_up");
    ASSERT_TRUE(up);
    EXPECT_TRUE(up->isGauge);
    EXPECT_FALSE(up->isSum);
    EXPECT_EQ(1ULL, up->intValue);
    EXPECT_EQ(999ULL, up->timeUnixNanos);

    // A broker gauge: name at field 1, gauge at field 5, value at as_int field 6.
    const auto* connected = findMetric(metrics, "xmq_broker_clients_connected");
    ASSERT_TRUE(connected);
    EXPECT_TRUE(connected->isGauge);
    EXPECT_FALSE(connected->isSum);
    EXPECT_EQ(7ULL, connected->intValue);
    EXPECT_EQ(999ULL, connected->timeUnixNanos);

    // A broker counter: sum at field 7, data_points at 1, aggregation_temporality at 2 (2 is
    // AGGREGATION_TEMPORALITY_CUMULATIVE), is_monotonic at 3, value at as_int field 6.
    const auto* publish = findMetric(metrics, "xmq_broker_publish_received_total");
    ASSERT_TRUE(publish);
    EXPECT_TRUE(publish->isSum);
    EXPECT_FALSE(publish->isGauge);
    EXPECT_EQ(2ULL, publish->aggregationTemporality);
    EXPECT_TRUE(publish->isMonotonic);
    EXPECT_EQ(1234ULL, publish->intValue);
}

TEST(OtlpExporterTests, LogsRequestEncodesLogRecord)
{
    vector<OtlpLogRecord> records;
    OtlpLogRecord         record;
    record.timeUnixNanos = 1234567890ULL;
    record.severityNumber = 9;
    record.severityText = "Info";
    record.body = "Test log message";
    record.attributes = {{"component", "Broker"}, {"subject", "connect"}};
    records.push_back(record);

    const auto body = buildOtlpLogsRequest(records, "test-node", 9876543210ULL);
    const auto bodyStr = string(reinterpret_cast<const char*>(body.data()), body.bytes());

    // ExportLogsServiceRequest.resource_logs (field 1) -> ResourceLogs.scope_logs (field 2)
    // -> ScopeLogs.log_records (field 2).
    const auto decoded = decodeLogRecords(bodyStr);
    ASSERT_EQ(1U, decoded.size());

    const auto& log = decoded.front();
    // LogRecord: time_unix_nano=1, severity_number=2, severity_text=3, body=5, attributes=6.
    EXPECT_EQ(1234567890ULL, log.timeUnixNanos);
    EXPECT_EQ(9ULL, log.severityNumber);
    EXPECT_EQ("Info", log.severityText);
    EXPECT_EQ("Test log message", log.body);
    ASSERT_EQ(2U, log.attributes.size());

    bool foundComponent = false, foundSubject = false;
    for (const auto& [key, value]: log.attributes)
    {
        if (key == "component")
        {
            EXPECT_EQ("Broker", value);
            foundComponent = true;
        }
        else if (key == "subject")
        {
            EXPECT_EQ("connect", value);
            foundSubject = true;
        }
    }
    EXPECT_TRUE(foundComponent);
    EXPECT_TRUE(foundSubject);
}

TEST(OtlpExporterTests, OtlpLogBridgeForwardsPrefixedMessagesAndSkipsOwnReports)
{
    const auto port = freePort();
    FakeCollector collector(port);

    auto      exporter = make_shared<OtlpExporter>([] { return optional<BrokerMetrics> {}; }, "node");
    auto      recorder = make_shared<RecordingLogEngine>();
    OtlpLogBridge bridge(recorder, exporter, "node");

    OtlpConfig config;
    config.enabled = true;
    config.endpoint = "http://127.0.0.1:" + to_string(port);
    config.intervalSeconds = 3600; // metrics would take an hour; only the log flush matters
    config.logsEnabled = true;
    config.logMinPriority = static_cast<int>(LogPriority::Info);
    exporter->apply(config);

    // A message with the [Startup] prefix: forwarded with the scope parsed out.
    Logger::Message startupMsg(LogPriority::Info, "[Startup] Server started");
    bridge.saveMessage(startupMsg);

    // A message with a (component) prefix: forwarded with the component parsed out.
    Logger::Message componentMsg(LogPriority::Warning, "(Broker) Connection lost");
    bridge.saveMessage(componentMsg);

    // A message the exporter itself would write: not forwarded, or queueing it would feed the
    // failure that caused it.
    Logger::Message otlpMsg(LogPriority::Info, "[OTLP] The OTLP metrics export failed: test");
    bridge.saveMessage(otlpMsg);

    // Everything still reaches the file log unchanged.
    EXPECT_EQ(3U, recorder->messages.size());

    this_thread::sleep_for(6500ms); // the queue flushes every 5 seconds
    exporter->apply(OtlpConfig {}); // stop the exporter

    const auto requests = collector.requests();
    ASSERT_EQ(1U, requests.size());

    // The flush carried the two forwarded messages, with the prefixes taken off and reported as
    // attributes, and not the exporter's own report.
    const auto bodyStr = requests.front().body;
    const auto records = decodeLogRecords(bodyStr);
    ASSERT_EQ(2U, records.size());

    EXPECT_EQ("Server started", records[0].body);
    ASSERT_EQ(1U, records[0].attributes.size());
    EXPECT_EQ("scope", records[0].attributes[0].first);
    EXPECT_EQ("Startup", records[0].attributes[0].second);

    EXPECT_EQ("Connection lost", records[1].body);
    ASSERT_EQ(1U, records[1].attributes.size());
    EXPECT_EQ("component", records[1].attributes[0].first);
    EXPECT_EQ("Broker", records[1].attributes[0].second);

    // The [OTLP] text is nowhere in the pushed body.
    EXPECT_EQ(string::npos, bodyStr.find("[OTLP]"));
}

TEST(OtlpExporterTests, OtlpLogBridgePrintsTheConsoleCopyWhenTheConsoleOptionsAreOnIt)
{
    // A plain engine prints to stdout from its own queue processing, which the bridge does not
    // run: it calls saveMessage() on the inner engine directly. makeLogEngine therefore puts
    // the STDOUT and prefix options on the bridge (the outer engine), and this proves the
    // console copy comes out that way. Without it the broker went silent on stdout and journald
    // lost "Server started." while the file log kept filling.
    auto exporter = make_shared<OtlpExporter>([] { return optional<BrokerMetrics> {}; }, "node");
    auto recorder = make_shared<RecordingLogEngine>();
    auto bridge = make_shared<OtlpLogBridge>(recorder, exporter, "node");
    bridge->options({LogEngine::Option::STDOUT, LogEngine::Option::DATE,
                     LogEngine::Option::TIME, LogEngine::Option::MILLISECONDS});

    testing::internal::CaptureStdout();
    Logger logger(*bridge);
    logger.info("console copy");
    bridge.reset(); // destructor drains the queue, as the server's shutdown does
    const auto output = testing::internal::GetCapturedStdout();

    EXPECT_NE(output.find("console copy"), string::npos)
        << "the console copy never reached stdout; journald would see no broker messages";
    EXPECT_EQ(1U, recorder->messages.size());
}

TEST(OtlpExporterTests, OtlpLogBridgeGatesByPriorityAndKeepsWritingTheFileLog)
{
    auto      exporter = make_shared<OtlpExporter>([] { return optional<BrokerMetrics> {}; }, "node");
    auto      recorder = make_shared<RecordingLogEngine>();
    OtlpLogBridge bridge(recorder, exporter, "node");

    OtlpConfig config;
    config.enabled = true;
    config.endpoint = "http://127.0.0.1:" + to_string(freePort());
    config.logsEnabled = true;
    config.logMinPriority = static_cast<int>(LogPriority::Info);
    exporter->apply(config);

    // The gate is the syslog number: Info (6) is at the threshold, Debug (7) is below it.
    EXPECT_TRUE(exporter->acceptsLog(static_cast<int>(LogPriority::Info)));
    EXPECT_FALSE(exporter->acceptsLog(static_cast<int>(LogPriority::Debug)));

    // Every message reaches the file log, whatever the exporter's gate says.
    Logger::Message debugMsg(LogPriority::Debug, "Debug message");
    EXPECT_TRUE(bridge.saveMessage(debugMsg));
    EXPECT_EQ(1U, recorder->messages.size());

    Logger::Message infoMsg(LogPriority::Info, "Info message");
    EXPECT_TRUE(bridge.saveMessage(infoMsg));
    EXPECT_EQ(2U, recorder->messages.size());

    exporter->apply(OtlpConfig {});
}

TEST(OtlpExporterTests, PushesMetricsToTheEndpointWithBasicAuth)
{
    const auto port = freePort();
    FakeCollector collector(port);

    auto exporter = make_shared<OtlpExporter>([]
                                              {
                                                  BrokerMetrics broker;
                                                  broker.clientsConnected = 3;
                                                  return optional<BrokerMetrics> {broker};
                                              },
                                              "node");
    OtlpConfig config;
    config.enabled = true;
    config.endpoint = "http://127.0.0.1:" + to_string(port);
    config.intervalSeconds = 1;
    config.username = "testuser";
    config.password = "testpass";
    exporter->apply(config);

    // The first push lands one interval after the exporter starts.
    this_thread::sleep_for(2500ms);

    exporter->apply(OtlpConfig {});

    const auto requests = collector.requests();
    ASSERT_FALSE(requests.empty());
    const auto& request = requests.front();

    // The request arrives at the signals path, with the protobuf content type and Basic auth.
    EXPECT_EQ("POST /v1/metrics HTTP/1.1", request.requestLine);
    EXPECT_NE(string::npos, request.headers.find("Content-Type: application/x-protobuf"));

    String expectedCredentials;
    Base64::encode(expectedCredentials, Buffer(string("testuser:testpass")));
    EXPECT_NE(string::npos, request.headers.find("Authorization: Basic " + string(expectedCredentials)));

    // The body is a real metrics request: the broker figures are inside it.
    const auto bodyStr = request.body;
    const auto metrics = decodeMetrics(bodyStr);
    const auto* connected = findMetric(metrics, "xmq_broker_clients_connected");
    ASSERT_TRUE(connected);
    EXPECT_TRUE(connected->isGauge);
    EXPECT_EQ(3ULL, connected->intValue);
}

TEST(OtlpExporterTests, PushesLogsToTheEndpoint)
{
    const auto port = freePort();
    FakeCollector collector(port);

    auto exporter = make_shared<OtlpExporter>([] { return optional<BrokerMetrics> {}; }, "node");
    OtlpConfig config;
    config.enabled = true;
    config.endpoint = "http://127.0.0.1:" + to_string(port);
    config.intervalSeconds = 3600; // metrics would take an hour; only the log flush matters
    config.logsEnabled = true;
    exporter->apply(config);

    OtlpLogRecord record;
    record.timeUnixNanos = 1234567890ULL;
    record.severityNumber = 9;
    record.severityText = "Info";
    record.body = "Test log message";
    exporter->submitLog(record);

    this_thread::sleep_for(6500ms); // the queue flushes every 5 seconds

    exporter->apply(OtlpConfig {});

    const auto requests = collector.requests();
    ASSERT_FALSE(requests.empty());
    const auto& request = requests.front();

    // The request arrives at the logs path with the protobuf content type.
    EXPECT_EQ("POST /v1/logs HTTP/1.1", request.requestLine);
    EXPECT_NE(string::npos, request.headers.find("Content-Type: application/x-protobuf"));

    // The record submitted to the queue is inside the pushed body.
    const auto bodyStr = request.body;
    const auto records = decodeLogRecords(bodyStr);
    ASSERT_EQ(1U, records.size());
    EXPECT_EQ("Test log message", records.front().body);
    EXPECT_EQ(1234567890ULL, records.front().timeUnixNanos);
}

TEST(OtlpExporterTests, ParsesEndpointsWithIpv6DefaultPortAndPath)
{
    string error;
    const auto plain = parseOtlpEndpoint(" http://collector.example/ ", error);
    ASSERT_TRUE(plain.has_value()) << error;
    EXPECT_FALSE(plain->encrypted);
    EXPECT_EQ("collector.example", plain->host);
    EXPECT_EQ(4318, plain->port);
    EXPECT_EQ("", plain->basePath);

    const auto ipv6 = parseOtlpEndpoint("https://[2001:db8::1]:8443/otel/", error);
    ASSERT_TRUE(ipv6.has_value()) << error;
    EXPECT_TRUE(ipv6->encrypted);
    EXPECT_EQ("2001:db8::1", ipv6->host);
    EXPECT_EQ(8443, ipv6->port);
    EXPECT_EQ("/otel", ipv6->basePath);

    EXPECT_FALSE(parseOtlpEndpoint("http://[2001:db8::1", error));
    EXPECT_NE(string::npos, error.find("bracketed")) << error;
    EXPECT_FALSE(parseOtlpEndpoint("http://collector.example:70000", error));
    EXPECT_NE(string::npos, error.find("port")) << error;
    EXPECT_FALSE(parseOtlpEndpoint("http://collector.example/path with space", error));
    EXPECT_NE(string::npos, error.find("whitespace")) << error;
    EXPECT_FALSE(parseOtlpEndpoint("ftp://collector.example", error));
    EXPECT_NE(string::npos, error.find("http:// or https://")) << error;
}

TEST(OtlpExporterTests, ApplyUsesBasePathAndStaysInactiveForUnusableEndpoint)
{
    const auto port = freePort();
    FakeCollector collector(port);

    auto exporter = make_shared<OtlpExporter>([] { return optional<BrokerMetrics> {}; }, "node");
    OtlpConfig config;
    config.enabled = true;
    config.endpoint = "http://127.0.0.1:" + to_string(port) + "/otel/";
    config.intervalSeconds = 1;
    config.logsEnabled = true;
    exporter->apply(config);
    ASSERT_TRUE(exporter->active());
    EXPECT_TRUE(exporter->acceptsLog(static_cast<int>(LogPriority::Info)));

    this_thread::sleep_for(2500ms);
    exporter->apply(OtlpConfig {});
    EXPECT_FALSE(exporter->active());
    EXPECT_FALSE(exporter->acceptsLog(static_cast<int>(LogPriority::Info)));

    const auto requests = collector.requests();
    ASSERT_FALSE(requests.empty());
    EXPECT_EQ("POST /otel/v1/metrics HTTP/1.1", requests.front().requestLine);

    // An endpoint the interface and loader both refuse still leaves the object inactive and
    // stops the log bridge from queueing records nobody will flush.
    OtlpConfig invalid = config;
    invalid.endpoint = "http://127.0.0.1:70000";
    invalid.logsEnabled = true;
    exporter->apply(invalid);
    EXPECT_FALSE(exporter->active());
    EXPECT_FALSE(exporter->acceptsLog(static_cast<int>(LogPriority::Info)));

    // Restarting after a stop works, including an endpoint that relies on the default port.
    config.endpoint = "http://127.0.0.1";
    config.intervalSeconds = 3600;
    exporter->apply(config);
    EXPECT_TRUE(exporter->active());
    EXPECT_TRUE(exporter->acceptsLog(static_cast<int>(LogPriority::Info)));
    exporter->apply(OtlpConfig {});
    EXPECT_FALSE(exporter->active());
    EXPECT_FALSE(exporter->acceptsLog(static_cast<int>(LogPriority::Info)));
}

TEST(OtlpExporterTests, LogBridgeDoesNotOwnTheExporter)
{
    auto exporter = make_shared<OtlpExporter>([] { return optional<BrokerMetrics> {}; }, "node");
    weak_ptr<OtlpExporter> weak = exporter;
    auto recorder = make_shared<RecordingLogEngine>();
    OtlpLogBridge bridge(recorder, exporter, "node");

    exporter.reset();
    EXPECT_TRUE(weak.expired());

    Logger::Message message(LogPriority::Info, "Still written to the file log");
    EXPECT_TRUE(bridge.saveMessage(message));
    EXPECT_EQ(1U, recorder->messages.size());
    EXPECT_EQ("Still written to the file log", recorder->messages.front().message);
}

TEST(OtlpExporterTests, LogQueueDropsOldestRecordsAndReportsTheOverflow)
{
    const auto port = freePort();
    FakeCollector collector(port);

    auto recorder = make_shared<RecordingLogEngine>();
    auto exporter = make_shared<OtlpExporter>([] { return optional<BrokerMetrics> {}; }, "node");
    exporter->setLogEngine(recorder);

    OtlpConfig config;
    config.enabled = true;
    config.endpoint = "http://127.0.0.1:" + to_string(port);
    config.intervalSeconds = 3600;
    config.logsEnabled = true;
    config.logMinPriority = static_cast<int>(LogPriority::Info);
    exporter->apply(config);
    ASSERT_TRUE(exporter->active());

    for (int i = 0; i < 4100; ++i)
    {
        OtlpLogRecord record;
        record.timeUnixNanos = static_cast<uint64_t>(i);
        record.severityNumber = 9;
        record.severityText = "info";
        record.body = "message " + to_string(i);
        exporter->submitLog(record);
    }

    this_thread::sleep_for(6500ms);
    exporter->apply(OtlpConfig {});
    recorder->stop();

    const auto requests = collector.requests();
    ASSERT_EQ(1U, requests.size());
    EXPECT_EQ("POST /v1/logs HTTP/1.1", requests.front().requestLine);

    const auto records = decodeLogRecords(requests.front().body);
    ASSERT_EQ(4096U, records.size());
    EXPECT_EQ("message 4", records.front().body);
    EXPECT_EQ(4099ULL, records.back().timeUnixNanos);

    bool overflowReported = false;
    int  overflowReports = 0;
    for (const auto& message: recorder->snapshot())
    {
        if (message.message.find("The OTLP log queue is full; 1 record dropped.") != string::npos)
        {
            overflowReported = true;
            ++overflowReports;
        }
    }
    EXPECT_TRUE(overflowReported);
    EXPECT_EQ(1, overflowReports);
}

TEST(OtlpExporterTests, ReportsFailedPushAndRecoveryToTheLogEngine)
{
    const auto port = freePort();
    // A collector that refuses the push with HTTP 500, rather than an empty port: a connection
    // attempt to a closed port can stay pending for seconds on Windows and be accepted when a
    // listener appears, so "nothing listens" is not a portable way to provoke a failed push.
    FakeCollector collector(port, 500);
    auto recorder = make_shared<RecordingLogEngine>();
    auto exporter = make_shared<OtlpExporter>([] { return optional<BrokerMetrics> {}; }, "node");
    exporter->setLogEngine(recorder);

    OtlpConfig config;
    config.enabled = true;
    config.endpoint = "http://127.0.0.1:" + to_string(port);
    config.intervalSeconds = 1;
    exporter->apply(config);
    ASSERT_TRUE(exporter->active());

    // The collector answers 500, so the first push fails and is reported.
    this_thread::sleep_for(2500ms);
    collector.setResponseStatus(200);
    this_thread::sleep_for(2500ms);

    exporter->apply(OtlpConfig {});
    recorder->stop();

    bool failureReported = false;
    bool recoveryReported = false;
    for (const auto& message: recorder->snapshot())
    {
        if (message.priority == LogPriority::Warning &&
            message.message.find("The OTLP metrics export failed:") != string::npos)
        {
            failureReported = true;
        }
        if (message.priority == LogPriority::Info &&
            message.message.find("The OTLP metrics export is working again.") != string::npos)
        {
            recoveryReported = true;
        }
    }
    EXPECT_TRUE(failureReported);
    EXPECT_TRUE(recoveryReported);
    EXPECT_FALSE(collector.requests().empty());
}