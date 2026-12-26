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

#include "MetricsHistory.h"

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <fstream>
#include <iterator>
#include <string>

using namespace std;
using namespace sptk;

namespace xmq {

namespace {

constexpr auto historyPrefix = "[History] ";

string jsonKey(const char* key)
{
    return "\"" + string(key) + "\":";
}

/// One sample as the JSON object the file carries: the broker counters when the broker was
/// running at the sample's moment, and the host figures always.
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
    char cpuTotal[32];
    char cpuProcess[32];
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

/// Reads one field of a JSON object line, as the raw text up to the closing delimiter.
string rawField(const string& line, const char* key)
{
    const auto found = line.find(string("\"") + key + "\":");
    if (found == string::npos)
    {
        return {};
    }
    auto start = found + strlen(key) + 3; // "key":
    if (start >= line.size())
    {
        return {};
    }
    if (line[start] == '"')
    {
        const auto end = line.find('"', start + 1);
        return end == string::npos ? string() : line.substr(start + 1, end - start - 1);
    }
    auto end = line.find_first_of(",}", start);
    if (end == string::npos)
    {
        end = line.size();
    }
    return line.substr(start, end - start);
}

int intField(const string& line, const char* key)
{
    const auto text = rawField(line, key);
    if (text.empty())
    {
        return 0;
    }
    return static_cast<int>(strtoll(text.c_str(), nullptr, 10));
}

uint64_t uint64Field(const string& line, const char* key)
{
    const auto text = rawField(line, key);
    if (text.empty())
    {
        return 0;
    }
    return strtoull(text.c_str(), nullptr, 10);
}

double doubleField(const string& line, const char* key)
{
    const auto text = rawField(line, key);
    if (text.empty())
    {
        return 0;
    }
    return strtod(text.c_str(), nullptr);
}

bool hasField(const string& line, const char* key)
{
    return line.find(string("\"") + key + "\":") != string::npos;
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

void MetricsHistory::apply(const HistoryConfig& config)
{
    const scoped_lock lock(m_mutex);

    // A changed target is applied by restarting the thread, the way the Prometheus endpoint
    // replaces its listener. The thread never takes this mutex, so joining under it is safe.
    stopThread();

    m_failures = 0;
    m_failureReported = false;

    m_config = config;
    if (!config.enabled || config.path.empty())
    {
        return;
    }

    m_path = config.path;
    m_running = true;
    try
    {
        m_thread = thread(&MetricsHistory::run, this);
    }
    catch (...)
    {
        m_running = false;
        throw;
    }
}

bool MetricsHistory::active() const
{
    return m_running.load();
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
}

void MetricsHistory::run()
{
    // The retention is applied at the start and then on the hour, so a long-running node does
    // not carry a file that outgrew its keep_hours between restarts.
    const auto pruneNow = [this]
    {
        // The whole file is read for pruning: reading with keepHours would have already cut the
        // samples prune is looking for, so a large window reads everything and prune applies
        // the real window.
        vector<MetricsSample> existing;
        read(m_path, 24 * 365, existing); // A year is plenty; the file is bounded by retention.
        prune(existing);
    };
    pruneNow();

    const auto interval = chrono::seconds(m_config.intervalSeconds);
    auto next = chrono::steady_clock::now() + interval;
    auto nextPrune = chrono::steady_clock::now() + chrono::hours(1);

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
        const auto now = chrono::steady_clock::now();
        if (now >= nextPrune)
        {
            pruneNow();
            nextPrune = now + chrono::hours(1);
        }
        next = now + interval;
        sample();
    }
}

void MetricsHistory::sample()
{
    const auto now = chrono::system_clock::now();
    const auto timestamp = chrono::duration_cast<chrono::seconds>(now.time_since_epoch()).count();

    MetricsSample record;
    record.timestamp = static_cast<uint64_t>(timestamp);
    record.broker = m_brokerMetrics ? m_brokerMetrics() : std::nullopt;
    record.host = m_hostMetrics.read();

    const string line = sampleToJson(record) + "\n";

    error_code errorCode;
    if (const auto parent = m_path.parent_path(); !parent.empty())
    {
        filesystem::create_directories(parent, errorCode);
        if (errorCode)
        {
            reportWriteFailure("The history directory '" + parent.string() +
                               "' cannot be created: " + errorCode.message());
            return;
        }
    }

    ofstream output(m_path, ios::app | ios::binary);
    if (!output)
    {
        reportWriteFailure("The history file '" + m_path.string() + "' cannot be opened.");
        return;
    }
    output << line;
    if (!output)
    {
        reportWriteFailure("The history file '" + m_path.string() + "' cannot be written.");
        return;
    }
    output.close();

    if (m_failures != 0)
    {
        m_failures = 0;
        m_failureReported = false;
        if (m_logEngine)
        {
            Logger(*m_logEngine, historyPrefix).info("The metric history is being recorded again.");
        }
    }
}

void MetricsHistory::reportWriteFailure(const string& reason)
{
    ++m_failures;
    if (m_failureReported || m_failures % 60 != 0)
    {
        // Reported once and then every minute of continued failure, the way the OTLP exporter
        // reports a collector that is not taking records: a history that cannot be written is
        // worth knowing about, and a file on a full disk is not worth a line per minute.
        return;
    }
    m_failureReported = true;
    if (m_logEngine)
    {
        Logger(*m_logEngine, historyPrefix).warning(reason + " Samples are not recorded.");
    }
}

void MetricsHistory::prune(const vector<MetricsSample>& samples)
{
    if (samples.empty() || m_config.keepHours <= 0)
    {
        return;
    }
    const auto cutoff =
        static_cast<uint64_t>(chrono::duration_cast<chrono::seconds>(
                                  chrono::system_clock::now().time_since_epoch()).count()) -
        static_cast<uint64_t>(m_config.keepHours) * 3600;
    // The first sample not older than the cutoff; everything before it is cut.
    const auto first = partition_point(samples.begin(), samples.end(),
                                       [cutoff](const MetricsSample& sample)
                                       {
                                           return sample.timestamp < cutoff;
                                       });
    if (first == samples.begin())
    {
        return;
    }

    // Rewritten only when the window actually cut something: the file is appended to every
    // minute, and a rewrite that changes nothing is a rewrite for nothing.
    vector<MetricsSample> kept(first, samples.end());
    string content;
    for (const auto& sample: kept)
    {
        content += sampleToJson(sample);
        content += "\n";
    }
    // Written beside the target and renamed over it: a reader that asks for a window while the
    // file is pruned sees either the old file or the new one, never a half-rewritten one.
    auto temporary = m_path;
    temporary += ".tmp";
    {
        ofstream output(temporary, ios::trunc | ios::binary);
        if (!output)
        {
            reportWriteFailure("The history file '" + temporary.string() + "' cannot be written.");
            return;
        }
        output << content;
        if (!output)
        {
            reportWriteFailure("The history file '" + temporary.string() + "' cannot be written.");
            return;
        }
    }
    error_code errorCode;
    filesystem::rename(temporary, m_path, errorCode);
    if (errorCode)
    {
        error_code ignored;
        filesystem::remove(temporary, ignored);
        reportWriteFailure("The history file '" + m_path.string() + "' cannot be replaced: " +
                           errorCode.message());
    }
}

void MetricsHistory::read(const filesystem::path& path, const int hours, vector<MetricsSample>& samples)
{
    samples.clear();
    if (path.empty())
    {
        return;
    }

    ifstream input(path, ios::binary);
    if (!input)
    {
        return;
    }

    const auto cutoff =
        static_cast<uint64_t>(chrono::duration_cast<chrono::seconds>(
                                  chrono::system_clock::now().time_since_epoch()).count()) -
        static_cast<uint64_t>(max(hours, 0)) * 3600;

    string line;
    while (getline(input, line))
    {
        if (line.empty())
        {
            continue;
        }
        MetricsSample sample;
        sample.timestamp = uint64Field(line, "timestamp");
        if (sample.timestamp < cutoff)
        {
            continue;
        }
        if (hasField(line, "clients_connected"))
        {
            BrokerMetrics broker;
            broker.clientsConnected = static_cast<uint64_t>(intField(line, "clients_connected"));
            broker.messagesSent = uint64Field(line, "messages_sent");
            broker.publishReceived = uint64Field(line, "publish_received");
            broker.publishSent = uint64Field(line, "publish_sent");
            broker.publishDropped = uint64Field(line, "publish_dropped");
            broker.queueSend = uint64Field(line, "queue_send");
            broker.queueDelivery = uint64Field(line, "queue_delivery");
            broker.messagesReceived = uint64Field(line, "messages_received");
            broker.bytesReceived = uint64Field(line, "bytes_received");
            broker.bytesSent = uint64Field(line, "bytes_sent");
            sample.broker = broker;
        }
        sample.host.m_available = true;
        sample.host.m_cpuPercentTotal = doubleField(line, "cpu_percent_total");
        sample.host.m_cpuPercentProcess = doubleField(line, "cpu_percent_process");
        sample.host.m_memoryUsed = uint64Field(line, "memory_used");
        sample.host.m_memoryAvailable = uint64Field(line, "memory_available");
        sample.host.m_memoryUsedByProcess = uint64Field(line, "memory_used_by_process");
        samples.push_back(std::move(sample));
    }
}

} // namespace xmq