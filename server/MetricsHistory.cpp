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

#include "MetricsHistory.h"

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <string>

using namespace std;
using namespace sptk;

namespace xmq {

namespace {

constexpr auto historyPrefix = "[History] ";

uint64_t nowSeconds()
{
    return static_cast<uint64_t>(chrono::duration_cast<chrono::seconds>(
                                     chrono::system_clock::now().time_since_epoch()).count());
}

uint64_t retentionCutoff(const uint64_t now)
{
    constexpr uint64_t retentionSeconds =
        static_cast<uint64_t>(MetricHistoryRetentionHours) * 3600;
    return now > retentionSeconds ? now - retentionSeconds : 0;
}

bool tableExists(const shared_ptr<DatabaseConnectionPool>& database)
{
    if (!database)
    {
        return false;
    }
    try
    {
        const AutoDatabaseConnection connection(*database);
        Query                        probe(connection.connection(),
                                           String("SELECT count(*) FROM ") + String(MetricsHistory::TableName));
        probe.open();
        probe.close();
        return true;
    }
    catch (const Exception&)
    {
        return false;
    }
}

constexpr const char* metricColumns =
    "node_id, ts, clients_connected, messages_sent, publish_received, publish_sent,"
    " publish_dropped, queue_send, queue_delivery, messages_received, bytes_received, bytes_sent,"
    " cpu_percent_total, cpu_percent_process, memory_used, memory_available, memory_used_by_process";

string jsonKey(const char* key)
{
    return "\"" + string(key) + "\":";
}

/// One sample as the JSON object the diagnostic archive carries: the broker counters when the
/// broker was running at the sample's moment, and the host figures always.
string sampleToJson(const MetricsSample& sample)
{
    string line = "{" + jsonKey("timestamp") + to_string(sample.timestamp);

    if (sample.broker)
    {
        const auto& broker = *sample.broker;
        line += "," + jsonKey("clients_connected") + to_string(broker.clientsConnected);
        line += "," + jsonKey("messages_sent") + to_string(broker.messagesSent);
        line += "," + jsonKey("publish_received") + to_string(broker.publishReceived);
        line += "," + jsonKey("publish_sent") + to_string(broker.publishSent);
        line += "," + jsonKey("publish_dropped") + to_string(broker.publishDropped);
        line += "," + jsonKey("queue_send") + to_string(broker.queueSend);
        line += "," + jsonKey("queue_delivery") + to_string(broker.queueDelivery);
        line += "," + jsonKey("messages_received") + to_string(broker.messagesReceived);
        line += "," + jsonKey("bytes_received") + to_string(broker.bytesReceived);
        line += "," + jsonKey("bytes_sent") + to_string(broker.bytesSent);
    }

    const auto& host = sample.host;
    char        cpuTotal[32];
    char        cpuProcess[32];
    snprintf(cpuTotal, sizeof(cpuTotal), "%.2f", host.m_cpuPercentTotal);
    snprintf(cpuProcess, sizeof(cpuProcess), "%.2f", host.m_cpuPercentProcess);
    line += "," + jsonKey("cpu_percent_total") + cpuTotal;
    line += "," + jsonKey("cpu_percent_process") + cpuProcess;
    line += "," + jsonKey("memory_used") + to_string(host.m_memoryUsed);
    line += "," + jsonKey("memory_available") + to_string(host.m_memoryAvailable);
    line += "," + jsonKey("memory_used_by_process") + to_string(host.m_memoryUsedByProcess);
    line += "}";
    return line;
}

} // namespace

MetricsHistory::MetricsHistory(BrokerMetricsProvider brokerMetrics)
    : m_brokerMetrics(std::move(brokerMetrics))
{
}

MetricsHistory::~MetricsHistory()
{
    stopThread();
}

void MetricsHistory::setLogEngine(shared_ptr<LogEngine> logEngine)
{
    m_logEngine = std::move(logEngine);
}

void MetricsHistory::createSchema(const shared_ptr<DatabaseConnectionPool>& database)
{
    if (!database)
    {
        throw Exception("The configuration database is not available.");
    }

    // One schema writer at a time inside this process; across processes the IF NOT EXISTS is
    // enough except for PostgreSQL's own catalogue race, handled below like ClusterStore's.
    static mutex schemaMutex;
    const lock_guard<std::mutex> processLock(schemaMutex);

    const auto driver = database->driverName().toLowerCase();
    const String suffix = (driver.starts_with("mysql") || driver.starts_with("mariadb"))
                              ? " ENGINE=InnoDB" : "";
    try
    {
        const AutoDatabaseConnection connection(*database);
        Query                        statement(connection.connection(),
            String("CREATE TABLE IF NOT EXISTS ") + String(TableName) + " ("
            "  node_id varchar(36) NOT NULL,"
            "  ts bigint NOT NULL,"
            "  clients_connected bigint,"
            "  messages_sent bigint,"
            "  publish_received bigint,"
            "  publish_sent bigint,"
            "  publish_dropped bigint,"
            "  queue_send bigint,"
            "  queue_delivery bigint,"
            "  messages_received bigint,"
            "  bytes_received bigint,"
            "  bytes_sent bigint,"
            "  cpu_percent_total double precision,"
            "  cpu_percent_process double precision,"
            "  memory_used bigint,"
            "  memory_available bigint,"
            "  memory_used_by_process bigint,"
            "  CONSTRAINT pk_xmq_metric_history PRIMARY KEY (node_id, ts))" + suffix);
        statement.exec();
    }
    catch (const Exception&)
    {
        // Another node's start may have won the CREATE race: if the table is there now, it is
        // the table this call wanted; otherwise the failure is real.
        if (!tableExists(database))
        {
            throw;
        }
    }
}

void MetricsHistory::append(const shared_ptr<DatabaseConnectionPool>& database,
                            const string& nodeId, const MetricsSample& sample)
{
    if (!database)
    {
        throw Exception("The configuration database is not available.");
    }

    const AutoDatabaseConnection connection(*database);
    Query                        statement(connection.connection(),
        String("INSERT INTO ") + String(TableName) + " (" + String(metricColumns) + ") VALUES"
        " (:node_id, :ts, :clients_connected, :messages_sent, :publish_received, :publish_sent,"
        "  :publish_dropped, :queue_send, :queue_delivery, :messages_received, :bytes_received,"
        "  :bytes_sent, :cpu_percent_total, :cpu_percent_process, :memory_used,"
        "  :memory_available, :memory_used_by_process)");
    statement.param("node_id") = String(nodeId.c_str());
    statement.param("ts") = static_cast<int64_t>(sample.timestamp);

    if (sample.broker)
    {
        const auto& broker = *sample.broker;
        statement.param("clients_connected") = static_cast<int64_t>(broker.clientsConnected);
        statement.param("messages_sent") = static_cast<int64_t>(broker.messagesSent);
        statement.param("publish_received") = static_cast<int64_t>(broker.publishReceived);
        statement.param("publish_sent") = static_cast<int64_t>(broker.publishSent);
        statement.param("publish_dropped") = static_cast<int64_t>(broker.publishDropped);
        statement.param("queue_send") = static_cast<int64_t>(broker.queueSend);
        statement.param("queue_delivery") = static_cast<int64_t>(broker.queueDelivery);
        statement.param("messages_received") = static_cast<int64_t>(broker.messagesReceived);
        statement.param("bytes_received") = static_cast<int64_t>(broker.bytesReceived);
        statement.param("bytes_sent") = static_cast<int64_t>(broker.bytesSent);
    }
    else
    {
        for (const auto* name: {"clients_connected", "messages_sent", "publish_received",
                                "publish_sent", "publish_dropped", "queue_send", "queue_delivery",
                                "messages_received", "bytes_received", "bytes_sent"})
        {
            statement.param(name).setNull(VariantDataType::VAR_INT64);
        }
    }

    const auto& host = sample.host;
    statement.param("cpu_percent_total") = host.m_cpuPercentTotal;
    statement.param("cpu_percent_process") = host.m_cpuPercentProcess;
    statement.param("memory_used") = static_cast<int64_t>(host.m_memoryUsed);
    statement.param("memory_available") = static_cast<int64_t>(host.m_memoryAvailable);
    statement.param("memory_used_by_process") = static_cast<int64_t>(host.m_memoryUsedByProcess);
    statement.exec();
}

void MetricsHistory::prune(const shared_ptr<DatabaseConnectionPool>& database, const uint64_t cutoff)
{
    if (!database)
    {
        return;
    }

    const AutoDatabaseConnection connection(*database);
    Query                        statement(connection.connection(),
                                           String("DELETE FROM ") + String(TableName) + " WHERE ts < :cutoff");
    statement.param("cutoff") = static_cast<int64_t>(cutoff);
    statement.exec();
}

void MetricsHistory::read(const shared_ptr<DatabaseConnectionPool>& database,
                          const string& nodeId, const int hours, vector<MetricsSample>& samples)
{
    samples.clear();
    if (!database || !tableExists(database))
    {
        return;
    }

    const uint64_t windowSeconds = static_cast<uint64_t>(max(hours, 0)) * 3600;
    const uint64_t now = nowSeconds();
    const uint64_t cutoff = now > windowSeconds ? now - windowSeconds : 0;

    const AutoDatabaseConnection connection(*database);
    Query                        query(connection.connection(),
        String("SELECT ") + String(metricColumns) + " FROM " + String(TableName) +
        " WHERE node_id = :node_id AND ts >= :cutoff ORDER BY ts");
    query.param("node_id") = String(nodeId.c_str());
    query.param("cutoff") = static_cast<int64_t>(cutoff);
    query.open();

    while (!query.eof())
    {
        MetricsSample sample;
        sample.timestamp = static_cast<uint64_t>(query["ts"].asInt64());
        if (!query["clients_connected"].isNull())
        {
            BrokerMetrics broker;
            broker.clientsConnected = static_cast<uint64_t>(query["clients_connected"].asInt64());
            broker.messagesSent = static_cast<uint64_t>(query["messages_sent"].asInt64());
            broker.publishReceived = static_cast<uint64_t>(query["publish_received"].asInt64());
            broker.publishSent = static_cast<uint64_t>(query["publish_sent"].asInt64());
            broker.publishDropped = static_cast<uint64_t>(query["publish_dropped"].asInt64());
            broker.queueSend = static_cast<uint64_t>(query["queue_send"].asInt64());
            broker.queueDelivery = static_cast<uint64_t>(query["queue_delivery"].asInt64());
            broker.messagesReceived = static_cast<uint64_t>(query["messages_received"].asInt64());
            broker.bytesReceived = static_cast<uint64_t>(query["bytes_received"].asInt64());
            broker.bytesSent = static_cast<uint64_t>(query["bytes_sent"].asInt64());
            sample.broker = broker;
        }
        sample.host.m_available = true;
        sample.host.m_cpuPercentTotal = query["cpu_percent_total"].asFloat();
        sample.host.m_cpuPercentProcess = query["cpu_percent_process"].asFloat();
        sample.host.m_memoryUsed = static_cast<uint64_t>(query["memory_used"].asInt64());
        sample.host.m_memoryAvailable = static_cast<uint64_t>(query["memory_available"].asInt64());
        sample.host.m_memoryUsedByProcess = static_cast<uint64_t>(query["memory_used_by_process"].asInt64());
        samples.push_back(std::move(sample));
        query.next();
    }
    query.close();
}

string MetricsHistory::jsonLines(const vector<MetricsSample>& samples)
{
    string text;
    for (const auto& sample: samples)
    {
        text += sampleToJson(sample);
        text += "\n";
    }
    return text;
}

void MetricsHistory::apply(const HistoryConfig& config)
{
    const scoped_lock lock(m_mutex);

    // A changed target is applied by restarting the thread, the way the Prometheus endpoint
    // replaces its listener. The thread never takes this mutex, so joining under it is safe.
    stopThread();

    m_failures = 0;
    m_failureReported = false;
    m_lastError.clear();
    m_config = config;
    m_database = config.database;
    m_nodeId = config.nodeId;

    if (!config.enabled)
    {
        return;
    }
    if (!m_database)
    {
        m_lastError = "the configuration database is not available.";
        return;
    }
    if (m_nodeId.empty())
    {
        m_lastError = "the node identity is not available.";
        return;
    }

    try
    {
        createSchema(m_database);
    }
    catch (const Exception& e)
    {
        m_lastError = "the table '" + string(TableName) +
                      "' could not be created in the configuration database: " + e.what();
        return;
    }
    catch (const std::exception& e)
    {
        m_lastError = "the table '" + string(TableName) +
                      "' could not be created in the configuration database: " + e.what();
        return;
    }

    m_running = true;
    try
    {
        m_thread = thread(&MetricsHistory::run, this);
    }
    catch (const Exception& e)
    {
        m_running = false;
        m_lastError = "the sampler thread could not be started: " + string(e.what());
    }
    catch (const std::exception& e)
    {
        m_running = false;
        m_lastError = "the sampler thread could not be started: " + string(e.what());
    }
}

bool MetricsHistory::active() const
{
    return m_running.load();
}

string MetricsHistory::lastError() const
{
    const scoped_lock lock(m_mutex);
    return m_lastError;
}

void MetricsHistory::stopThread()
{
    if (m_thread.joinable())
    {
        {
            const scoped_lock lock(m_waitMutex);
            m_running = false;
        }
        m_wakeup.notify_all();
        m_thread.join();
    }
    m_running = false;
}

void MetricsHistory::run()
{
    // Expired rows are removed at the start and after every sample, so a restart does not keep
    // rows past their 24-hour window even before the next sample is due.
    const auto pruneNow = [this]
    {
        if (m_paused.load(std::memory_order_acquire))
        {
            return;
        }
        try
        {
            prune(m_database, retentionCutoff(nowSeconds()));
        }
        catch (const std::exception& e)
        {
            if (m_logEngine)
            {
                Logger(*m_logEngine, historyPrefix).warning(
                    string("The metric history retention could not be applied: ") + e.what());
            }
        }
    };
    pruneNow();

    const auto interval = chrono::seconds(max(1, m_config.intervalSeconds));
    auto       next = chrono::steady_clock::now() + interval;

    while (true)
    {
        {
            unique_lock lock(m_waitMutex);
            m_wakeup.wait_until(lock, next, [this]
                                { return !m_running.load(); });
            if (!m_running.load())
            {
                break;
            }
        }
        next = chrono::steady_clock::now() + interval;
        sample();
    }
}

void MetricsHistory::sample()
{
    if (m_paused.load(std::memory_order_acquire))
    {
        return;
    }
    MetricsSample record;
    record.timestamp = nowSeconds();
    record.broker = m_brokerMetrics ? m_brokerMetrics() : std::nullopt;
    record.host = m_hostMetrics.read();

    try
    {
        append(m_database, m_nodeId, record);
    }
    catch (const Exception& e)
    {
        reportWriteFailure("The metric history row could not be written to '" +
                           string(TableName) + "': " + e.what());
        return;
    }
    catch (const std::exception& e)
    {
        reportWriteFailure("The metric history row could not be written to '" +
                           string(TableName) + "': " + e.what());
        return;
    }

    if (m_failures != 0)
    {
        m_failures = 0;
        m_failureReported = false;
        if (m_logEngine)
        {
            Logger(*m_logEngine, historyPrefix).info("The metric history is being recorded again.");
        }
    }

    try
    {
        prune(m_database, retentionCutoff(nowSeconds()));
    }
    catch (const std::exception& e)
    {
        if (m_logEngine)
        {
            Logger(*m_logEngine, historyPrefix).warning(
                string("The metric history retention could not be applied: ") + e.what());
        }
    }
}

void MetricsHistory::reportWriteFailure(const string& reason)
{
    ++m_failures;
    if (m_failureReported || m_failures % 60 != 0)
    {
        // Reported once and then every 60 failures, the way the OTLP exporter reports a collector
        // that is not taking records: a history that cannot be stored is worth knowing about, and
        // a database that is down is not worth a line per interval.
        return;
    }
    m_failureReported = true;
    if (m_logEngine)
    {
        Logger(*m_logEngine, historyPrefix).warning(reason + " Samples are not recorded.");
    }
}

} // namespace xmq
