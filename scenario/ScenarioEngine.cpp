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

#include "ScenarioEngine.h"
#include "ScenarioOutput.h"
#include "ServerSettings.h"
#include "base/MessageProperties.h"
#include "common/HostName.h"
#include <random>
#include <limits>
#include "client/MqttClient.h"
#include <sptk5/threads/JoiningThread.h>

#include <condition_variable>
#include <cstdlib>
#include <exception>
#include <thread>

#ifdef _WIN32
// WIN32_LEAN_AND_MEAN keeps windows.h from pulling in winsock.h (v1), which would clash with the
// winsock2.h the client headers include. NOMINMAX keeps its min/max macros out of <algorithm>.
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <psapi.h>
#else
#include <sys/resource.h>
#endif

#if defined(__FreeBSD__) || defined(__OpenBSD__) || defined(__NetBSD__) || defined(__APPLE__)
#include <sys/sysctl.h>
#include <sys/types.h>
#endif

#if defined(__FreeBSD__)
#include <sys/user.h>
#include <unistd.h>
#endif

#ifdef __linux__
#include <sys/prctl.h>
#endif

#include <fstream>
#include <optional>

using namespace std;
using namespace chrono;
using namespace sptk;
using namespace xmq;

namespace {
/**
 * @brief Hold the calling thread until the deadline passes.
 *
 * Spins to the deadline but yields the CPU on every pass: the connect path runs on many worker
 * threads at once, and a pure busy-wait on each of them contends for the CPU hard enough to
 * stretch the very intervals this hook measures - the spin-only version produced p50 spikes of
 * tens of milliseconds on the early intervals. Yielding lets the other workers run while still
 * counting down precisely, so the injected wait lands on the requested amount: a sleep, by
 * contrast, overshoots by the scheduler's timer granularity (about 50 microseconds on this host),
 * which is more than the delay the validation check asks to see moved.
 */
void spinWaitUntil(const steady_clock::time_point deadline)
{
    while (steady_clock::now() < deadline)
    {
        this_thread::yield();
    }
}

/**
 * @brief This process's own CPU time, in microseconds.
 *
 * getrusage() is POSIX-only, and the INTERVAL and MEASUREMENT reports carry cpu_pct on every
 * platform the scenario tool is built for. GetProcessTimes() reports the same figure on Windows in
 * 100 ns units, so the two branches differ in the call and not in what they return.
 */
int64_t processCpuMicros()
{
#ifdef _WIN32
    FILETIME creationTime;
    FILETIME exitTime;
    FILETIME kernelTime;
    FILETIME userTime;
    if (GetProcessTimes(GetCurrentProcess(), &creationTime, &exitTime, &kernelTime, &userTime) == 0)
    {
        return 0;
    }
    const auto toMicros = [](const FILETIME& fileTime)
    {
        ULARGE_INTEGER value;
        value.LowPart = fileTime.dwLowDateTime;
        value.HighPart = fileTime.dwHighDateTime;
        return static_cast<int64_t>(value.QuadPart / 10);
    };
    return toMicros(kernelTime) + toMicros(userTime);
#else
    rusage usage {};
    if (getrusage(RUSAGE_SELF, &usage) != 0)
    {
        return 0;
    }
    return (static_cast<int64_t>(usage.ru_utime.tv_sec) + static_cast<int64_t>(usage.ru_stime.tv_sec)) * 1'000'000LL +
           static_cast<int64_t>(usage.ru_utime.tv_usec) + static_cast<int64_t>(usage.ru_stime.tv_usec);
#endif
}

/// This process's resident set size in KiB, or 0 where the platform cannot say.
size_t processResidentKb()
{
#ifdef _WIN32
    PROCESS_MEMORY_COUNTERS_EX counters {};
    counters.cb = sizeof(counters);
    if (GetProcessMemoryInfo(GetCurrentProcess(), reinterpret_cast<PROCESS_MEMORY_COUNTERS*>(&counters), sizeof(counters)))
    {
        return static_cast<size_t>(counters.WorkingSetSize / 1024U);
    }
#elif defined(__linux__)
    ifstream status("/proc/self/status");
    for (string line; getline(status, line);)
    {
        if (line.starts_with("VmRSS:"))
        {
            return static_cast<size_t>(strtoull(line.c_str() + 6, nullptr, 10));
        }
    }
#elif defined(__FreeBSD__)
    const int mib[4] = {CTL_KERN, KERN_PROC, KERN_PROC_PID, getpid()};
    kinfo_proc process {};
    size_t     length = sizeof(process);
    if (sysctl(mib, 4, &process, &length, nullptr, 0) == 0 && length > 0)
    {
        const auto pageSize = sysconf(_SC_PAGESIZE);
        if (pageSize > 0)
        {
            return static_cast<size_t>(process.ki_rssize) * static_cast<size_t>(pageSize) / 1024U;
        }
    }
#endif
    return 0;
}

/// Set on a warm-up message's sequence: the receive side ignores it, even if it arrives after the
/// measurement has started.
constexpr uint32_t warmupSequenceBit = 0x80000000u;

// Opt-in tail sampling for standalone benchmark investigation. Keep only a bounded number
// of slow traces and print them after measurement; never write a log from a receive callback.
constexpr uint64_t slowTraceThresholdUs = 5000;
constexpr size_t slowTraceCapacity = 4096;
struct SlowTraceSample
{
    uint32_t sequence;
    LatencyTrace trace;
};

mutex slowTraceMutex;
vector<SlowTraceSample> slowTraces;
size_t slowTraceCount = 0;

bool slowTraceEnabled()
{
    static const bool enabled = std::getenv("XMQ_LATENCY_TAIL") != nullptr;
    return enabled;
}

void collectSlowTrace(uint32_t sequence, const LatencyTrace& trace)
{
    const auto begin = trace.get(LatencyPhase::ClientSend);
    const auto end = trace.get(LatencyPhase::ClientReceive);
    if (!begin || end <= begin || end - begin <= slowTraceThresholdUs)
    {
        return;
    }
    const scoped_lock lock(slowTraceMutex);
    ++slowTraceCount;
    if (slowTraces.size() < slowTraceCapacity)
    {
        slowTraces.push_back({sequence, trace});
    }
}

void printSlowTraces()
{
    vector<SlowTraceSample> samples;
    size_t total;
    {
        const scoped_lock lock(slowTraceMutex);
        samples.swap(slowTraces);
        total = std::exchange(slowTraceCount, 0);
    }
    COUT("TAIL_TRACE count=" << total << " retained=" << samples.size() << " threshold_us=" << slowTraceThresholdUs);
    COUT("TAIL_TRACE_FIELDS sequence client_send client_connect client_connected client_wire_out server_event_ready "
         "server_wire_in server_before_decode server_decode server_handler server_delivery server_wire_out client_wire_in "
         "client_before_decode client_decode client_receive");
    for (const auto& sample: samples)
    {
        string values = to_string(sample.sequence);
        for (const auto stamp: sample.trace.m_trace)
        {
            values += " " + to_string(stamp);
        }
        COUT("TAIL_TRACE_SAMPLE " << values);
    }
}

/**
 * @brief Distribution of the gaps between consecutive sends of the publish loop.
 *
 * The loop paces itself on a shared schedule (see PaceMaker), one slot per message across every
 * publisher. When something makes it miss a slot - the scheduler, a socket write, a page fault -
 * the schedule catches up only a short lag at once and carries the rest as debt paid back over the
 * following intervals at a capped rate, so a stall does not turn into a run of messages back-to-
 * back at several times the configured rate; the queue such a run leaves behind is what a
 * delivered message waits in. A stall's own wait is still measured from the original slot.
 *
 * The gap measured is the whole loop iteration and not the wait alone: a slot the loop spends
 * writing to a socket is a slot it is late for, and that lateness is the burst.
 *
 * Off unless XMQ_PACE_HISTOGRAM is set: it costs a clock read and a bucket increment per message,
 * which runs that are not asking this question have no reason to pay.
 */
class SendCadence
{
public:
    static bool enabled()
    {
        static const bool value = std::getenv("XMQ_PACE_HISTOGRAM") != nullptr;
        return value;
    }

    /// A gap below this share of the pace is a catch-up slot: the loop did not wait for it.
    static constexpr int64_t burstSharePercent = 25;

    /// Bucket ceiling, microseconds. Anything longer counts as "at least this long".
    static constexpr size_t bucketLimit = 1024;

    /// @brief The pace being kept, in microseconds per loop iteration.
    void paceInterval(const int64_t nominalUs) { m_nominalUs = nominalUs; }

    /// @brief Forget every sample. The pace itself is kept: it is a property of the run, not a sample.
    void clear()
    {
        m_counts = {};
        m_samples = 0;
        m_overflow = 0;
        m_maxUs = 0;
        m_bursts = 0;
        m_burstRun = 0;
        m_longestBurstRun = 0;
        m_haveLast = false;
    }

    void record(const std::chrono::steady_clock::time_point now)
    {
        if (!m_haveLast)
        {
            // The first sample after clear() has nothing to be measured against.
            m_last = now;
            m_haveLast = true;
            return;
        }
        const auto gapUs = std::chrono::duration_cast<std::chrono::microseconds>(now - m_last).count();
        m_last = now;
        ++m_samples;

        if (gapUs >= static_cast<int64_t>(bucketLimit))
        {
            ++m_overflow;
        }
        else
        {
            ++m_counts[static_cast<size_t>(gapUs < 0 ? 0 : gapUs)];
        }
        // count() is chrono::microseconds::rep, which is long long under libc++ and long under
        // libstdc++; int64_t is long on both FreeBSD and Linux, so the cast keeps std::max
        // deducing one type.
        m_maxUs = std::max(m_maxUs, static_cast<int64_t>(gapUs));

        if (m_nominalUs > 0 && gapUs * 100 < m_nominalUs * burstSharePercent)
        {
            ++m_bursts;
            m_longestBurstRun = std::max(m_longestBurstRun, ++m_burstRun);
        }
        else
        {
            m_burstRun = 0;
        }
    }

    void print() const
    {
        if (m_samples == 0)
        {
            return;
        }
        COUT("SEND_CADENCE nominal_us=" << m_nominalUs << " samples=" << m_samples
                                        << " burst_limit_us=" << (m_nominalUs * burstSharePercent / 100)
                                        << " bursts=" << m_bursts
                                        << " bursts_pct=" << std::format("{:.2f}", 100.0 * static_cast<double>(m_bursts) / static_cast<double>(m_samples))
                                        << " longest_burst=" << m_longestBurstRun
                                        << " p50_us=" << percentile(50)
                                        << " p90_us=" << percentile(90)
                                        << " p99_us=" << percentile(99)
                                        << " max_us=" << m_maxUs);
    }

private:
    /// @brief The gap at @p percent of the samples, in whole microseconds.
    uint64_t percentile(const double percent) const
    {
        const auto wanted = static_cast<uint64_t>(static_cast<double>(m_samples) * percent / 100.0);
        uint64_t   seen = 0;
        for (size_t bucket = 0; bucket < bucketLimit; ++bucket)
        {
            seen += m_counts[bucket];
            if (seen >= wanted)
            {
                return bucket;
            }
        }
        return bucketLimit;
    }

    std::array<uint64_t, bucketLimit>     m_counts {};
    size_t                                m_samples {0};
    uint64_t                              m_overflow {0};
    int64_t                               m_maxUs {0};
    size_t                                m_bursts {0};
    size_t                                m_burstRun {0};
    size_t                                m_longestBurstRun {0};
    int64_t                               m_nominalUs {0};
    std::chrono::steady_clock::time_point m_last {};
    bool                                  m_haveLast {false};
};

// The payload's first four bytes, not a message property: the sequence has to survive MQTT 3,
// which has no properties. LatencyTrace, the other per-message metadata, is an MQTT 5 user
// property (see common/mqtt/properties/MessageProperties.cpp), so the two never overlap.
void writeMessageSequence(Buffer& payload, const uint32_t sequence)
{
    auto* data = payload.data();
    data[0] = static_cast<char>((sequence >> 24) & 0xFF);
    data[1] = static_cast<char>((sequence >> 16) & 0xFF);
    data[2] = static_cast<char>((sequence >> 8) & 0xFF);
    data[3] = static_cast<char>(sequence & 0xFF);
}

optional<uint32_t> messageSequence(const PublishMessage& message)
{
    const auto payload = message.payload();
    if (payload.size() < sizeof(uint32_t))
    {
        return nullopt;
    }
    const auto* data = reinterpret_cast<const unsigned char*>(payload.data());
    return (static_cast<uint32_t>(data[0]) << 24) | (static_cast<uint32_t>(data[1]) << 16) |
           (static_cast<uint32_t>(data[2]) << 8) | static_cast<uint32_t>(data[3]);
}

size_t indexStart(const CTestClientGroup& group)
{
    return group.m_client_index_start.isNull() ? 0 : static_cast<size_t>(group.m_client_index_start.asInteger());
}

std::string processTopicNamespace()
{
    static const std::string value = []
    {
        std::random_device random;
        std::string        uuid;
        for (size_t i = 0; i < 16; ++i)
        {
            if (i == 4 || i == 6 || i == 8 || i == 10) uuid += '-';
            auto byte = static_cast<unsigned>(random() & 255);
            if (i == 6) byte = (byte & 15) | 64;
            if (i == 8) byte = (byte & 63) | 128;
            uuid += format("{:02x}", byte);
        }
        return std::string(thisHostName()) + ":" + uuid;
    }();
    return value;
}
}

void ScenarioEngine::enableTopicNamespace()
{
    m_topicNamespace = processTopicNamespace();
}

std::string ScenarioEngine::namespaceTopic(const std::string_view topic, const std::string_view topicNamespace)
{
    if (topicNamespace.empty()) return std::string(topic);
    if (topic.starts_with("$share/"))
    {
        const auto separator = topic.find('/', 7);
        if (separator == std::string_view::npos) throw std::invalid_argument("Invalid shared subscription topic");
        // Isolate shared groups too, so two runs never share delivery ownership.
        return "$share/" + std::string(topicNamespace) + ":" + std::string(topic.substr(7, separator - 7)) +
               "/" + std::string(topicNamespace) + "/" + std::string(topic.substr(separator + 1));
    }
    return std::string(topicNamespace) + "/" + std::string(topic);
}

void ScenarioEngine::load(const std::filesystem::path& fpath, const std::string& profile)
{
    Buffer buffer;
    buffer.loadFromFile(fpath);

    xdoc::Document doc;
    doc.load(buffer);

    // ${VAR} substitution happens on the parsed document, before the WSDL load: the scenario
    // names the variables it needs, the person supplies the values in the environment, in
    // ~/.config/xmq/xmq_runner/xmq_scn.settings, or as ${VAR:-default} in the file itself. The shipped
    // scenario files are never edited for one person's broker.
    auto root = doc.root();
    scn::ServerSettings::apply(root, scn::ServerSettings::loadDefault(profile), fpath.filename().string());

    m_scenario.load(root);
    applyScenarioEncryption();
    verifyScenario();
}

void ScenarioEngine::applyScenarioEncryption()
{
    if (!m_sslKeys && !m_scenario.m_encrypted.isNull() && m_scenario.m_encrypted.asBool())
    {
        m_sslKeys = std::make_shared<SSLKeys>();
    }
}

string ScenarioEngine::name() const
{
    return m_scenario.m_name.asString().c_str();
}

std::string ScenarioEngine::type() const
{
    return m_scenario.m_type.asString().c_str();
}

void ScenarioEngine::printOperationTiming(size_t counter, const std::string& operationName, const double milliseconds)
{
    COUT(format("{} {} for {:0.1f}s ({:0.1f}K/sec)", counter, operationName, milliseconds / 1000.0, counter / milliseconds));
}

ScenarioEngine::Type ScenarioEngine::typeFromString(const std::string& str)
{
    using enum Type;
    static const map<string, Type, less<>> types = {
        {"Fan-In", FanIn},
        {"Fan-Out", FanOut},
        {"Point-To-Point", PointToPoint},
        {"Connections", Connections},
        {"Subscriptions", Subscriptions},
    };
    const auto it = types.find(str);
    if (it == types.end())
    {
        throw std::invalid_argument("Invalid scenario type");
    }
    return it->second;
}

std::string ScenarioEngine::typeToString(const Type type)
{
    using enum Type;
    static const map<Type, string> types = {
        {FanIn, "Fan-In"},
        {FanOut, "Fan-Out"},
        {PointToPoint, "Point-To-Point"},
        {Connections, "Connections"},
        {Subscriptions, "Subscriptions"},
    };
    const auto it = types.find(type);
    if (it == types.end())
    {
        throw std::invalid_argument("Invalid scenario type");
    }
    return it->second;
}

void ScenarioEngine::verifyScenario() const
{
    if (!m_scenario.m_parameters.m_persistence.isNull())
    {
        const auto mode = m_scenario.m_parameters.m_persistence.asString();
        if (mode != "off" && mode != "on" && mode != "durable")
        {
            throw std::invalid_argument("Invalid scenario persistence mode '" + string(mode.c_str()) +
                                        "'; expected off, on or durable");
        }
    }
    for (const auto* group: {&m_scenario.m_publishers, &m_scenario.m_subscribers})
    {
        const auto start = group->m_client_index_start.isNull() ? 0 : group->m_client_index_start.asInteger();
        const auto count = group->m_client_count.asInteger();
        if (start < 0 || count < 0 || static_cast<uint64_t>(start) > std::numeric_limits<size_t>::max() - static_cast<uint64_t>(count))
        {
            throw std::invalid_argument("Invalid client index range");
        }
        for (const auto& server: group->m_servers)
        {
            if (server.m_hostname.asString().empty() || server.m_port.asInteger() < 1 || server.m_port.asInteger() > 65535)
            {
                throw std::invalid_argument("Invalid server in client group servers");
            }
        }
    }
    switch (typeFromString(m_scenario.m_type))
    {
            using enum Type;
        case FanIn:
            if (m_scenario.m_subscribers.m_client_count.asInteger() >= m_scenario.m_publishers.m_client_count.asInteger())
            {
                throw std::invalid_argument(m_scenario.m_name.asString() + ": Should be less subscribers than publishers");
            }
            break;
        case FanOut:
            if (m_scenario.m_subscribers.m_client_count.asInteger() <= m_scenario.m_publishers.m_client_count.asInteger())
            {
                throw std::invalid_argument(m_scenario.m_name.asString() + ": Should be less publishers than subscribers");
            }
            break;
        case PointToPoint:
            if (m_scenario.m_publishers.m_client_count.asInteger() != m_scenario.m_subscribers.m_client_count.asInteger())
            {
                throw std::invalid_argument(m_scenario.m_name.asString() + ": Should be same number of publishers and subscribers");
            }
            break;
        case Connections:
            if (m_scenario.m_subscribers.m_client_count.asInteger() != 0)
            {
                throw std::invalid_argument(m_scenario.m_name.asString() + ": Should be 0 subscribers");
            }
            if (m_scenario.m_parameters.m_message_count.asInteger() != 0)
            {
                throw std::invalid_argument(m_scenario.m_name.asString() + ": Message count should be 0");
            }
            break;
        case Subscriptions:
            if (m_scenario.m_subscribers.m_client_count.asInteger() != 0)
            {
                throw std::invalid_argument(m_scenario.m_name.asString() + ": Should be 0 subscribers");
            }
            if (m_scenario.m_parameters.m_message_count.asInteger() != 0)
            {
                throw std::invalid_argument(m_scenario.m_name.asString() + ": Message count should be 0");
            }
            if (m_scenario.m_publishers.m_topics.isNull() || m_scenario.m_publishers.m_topics.asString().empty())
            {
                throw std::invalid_argument(m_scenario.m_name.asString() + ": Subscriptions requires publishers.topics");
            }
            break;
    }
}

void ScenarioEngine::probeConnection(const Host&                      serverHost, const ConnectCredentials&    serverCredentials,
                                     const client::ConnectParameters& connectParameters, const ProtocolVersion protocolVersion,
                                     const shared_ptr<SSLKeys>&       sslKeys) const
{
    const ConnectCredentials probeCredentials(processTopicNamespace() + "/connect-probe", serverCredentials.getUsername(), serverCredentials.getPassword());

    client::MqttClient probeClient(nullptr, "", "");

    ReasonCode reasonCode;
    try
    {
        reasonCode = probeClient.connect(serverHost, probeCredentials, connectParameters, protocolVersion, {}, sslKeys);
    }
    catch (const std::exception& e)
    {
        throw Exception(format("Can't connect to {}: {}", serverHost.toString(), e.what()));
    }

    if (reasonCode != ReasonCode::Success)
    {
        throw Exception(format("Can't connect to {}: {}", serverHost.toString(), toString(reasonCode)));
    }

    probeClient.disconnect();
}

client::SMqttClient ScenarioEngine::connectClientAsync(const Host&                        serverHost, const client::ConnectParameters& connectParameters,
                                                       const ProtocolVersion              protocolVersion,
                                                       const size_t                       clientIndex, const size_t clientCount,
                                                       const shared_ptr<ConnectProgress>& progress,
                                                       const ConnectCredentials&          connectCredentials,
                                                       const SMessageProperties&          connectProperties,
                                                       const shared_ptr<SSLKeys>&         sslKeys,
                                                       const shared_ptr<atomic_bool>&     counted,
                                                       const Topic*                       subscriptionTopic,
                                                       const Qos                          subscriptionQos) const
{
    String bindAddress;
    if (!m_bindAddresses.empty())
    {
        bindAddress = m_bindAddresses[clientIndex % m_bindAddresses.size()];
    }

    auto client = make_shared<client::MqttClient>(m_logEngine, "", bindAddress);
    const auto key = progress->takeKey();
    const bool measure = static_cast<bool>(m_paceMaker);
    std::function<void(const SMessage&)> connectCompletion;
    if (subscriptionTopic == nullptr)
    {
        progress->latency.sent(key);
        // Own the completion state, rather than capturing the caller's stack. Timeout cleanup and
        // late CONNACKs may race, and reconnects can invoke this same callback again.
        connectCompletion = progress->completion(key, clientCount, measure, counted);
    }
    else
    {
        // A Subscriptions scenario measures CONNECT -> CONNACK -> SUBSCRIBE -> SUBACK. The
        // connect completion starts the subscribe timer and sends SUBSCRIBE; the ack callback
        // stops it. Both are idempotent per client, so reconnect attempts cannot double-count.
        const weak_ptr<client::MqttClient> weakClient = client;
        const auto connectHandled = make_shared<atomic_bool>(false);
        client->onAck([progress, key, clientCount, measure, counted](const SMessage& message)
        {
            if (message && message->is(Message::Type::SubscribeAck))
            {
                progress->complete(key, clientCount, measure, counted);
            }
        });
        connectCompletion = [progress, key, clientCount, measure, counted, weakClient, subscriptionTopic, subscriptionQos,
                             connectHandled](const SMessage&)
        {
            if (connectHandled->exchange(true))
            {
                return;
            }
            const auto client = weakClient.lock();
            if (!client)
            {
                progress->fail("client disappeared before SUBSCRIBE", clientCount, counted);
                return;
            }
            try
            {
                progress->latency.sent(key);
                client->subscribe(Destination(subscriptionTopic, SubscriptionOptions(subscriptionQos)));
            }
            catch (const exception& e)
            {
                progress->latency.cancel(key);
                progress->fail(e.what(), clientCount, counted);
            }
        };
    }
    // Validation hook: hold the connect here so the injected wait lands inside the measured
    // window and the reported percentiles must move by exactly it. Off by default.
    if (m_connectDelay > microseconds(0))
    {
        spinWaitUntil(chrono::steady_clock::now() + m_connectDelay);
    }
    const auto reasonCode = client->connectAsync(serverHost, connectCredentials, connectParameters, protocolVersion, connectProperties, sslKeys,
                                                 connectCompletion);
    if (reasonCode != ReasonCode::Success)
    {
        // A synchronous failure (e.g. socket/DNS error) never calls the completion callback
        // above, so without this check the client would neither count as connected nor as
        // failed - it would just silently stall until the caller's 60s watchdog times out.
        // The start time it left behind must go too: a later completion of another key would
        // otherwise be measured against a connect that was never issued.
        progress->latency.cancel(key);
        throw Exception(toString(reasonCode));
    }
    return client;
}

void ScenarioEngine::validateProperties() const
{
    const auto publisherProtocolVersion =
        static_cast<ProtocolVersion>(m_scenario.m_publishers.m_protocol_version.asInteger());

    (void) groupProperties(m_scenario.m_publishers.m_connect_properties, m_connectProperties,
                           publisherProtocolVersion, "connect");
    (void) groupProperties(m_scenario.m_publishers.m_publish_properties, m_publishProperties,
                           publisherProtocolVersion, "publish");

    // Connections and Subscriptions never create the subscriber group, so its version must not
    // refuse a run that would never have used it.
    const auto scenarioType = typeFromString(m_scenario.m_type);
    if (scenarioType != Type::Connections && scenarioType != Type::Subscriptions)
    {
        (void) groupProperties(m_scenario.m_subscribers.m_connect_properties, m_connectProperties,
                               static_cast<ProtocolVersion>(m_scenario.m_subscribers.m_protocol_version.asInteger()),
                               "connect");
    }
}

shared_ptr<MessageProperties> ScenarioEngine::groupProperties(const WSArray<CMessageProperty>&     declared,
                                                              const shared_ptr<MessageProperties>& fromCommandLine,
                                                              const ProtocolVersion                protocolVersion,
                                                              const string_view                    what)
{
    if (declared.empty() && !fromCommandLine)
    {
        return {}; // Nothing asked for: send no property block at all, not an empty one.
    }

    if (protocolVersion != ProtocolVersion::MqttV5)
    {
        throw Exception("This scenario asks for " + string(what) + " properties, which need MQTT 5; "
                        "protocol_version is " +
                        to_string(static_cast<int>(protocolVersion)));
    }

    auto properties = make_shared<MessageProperties>();
    for (const auto& declaration: declared)
    {
        setPropertyFromText(*properties, declaration.m_name.asString().c_str(),
                            declaration.m_value.asString().c_str());
    }

    // The command line last, so it overrides the file rather than the other way round.
    if (fromCommandLine)
    {
        properties->merge(*fromCommandLine);
    }
    return properties;
}

vector<client::SMqttClient> ScenarioEngine::connectClientGroup(const Host&                      serverHost,
                                                               const ConnectCredentials&        serverCredentials,
                                                               const client::ConnectParameters& connectParameters,
                                                               const ProtocolVersion            protocolVersion,
                                                               const CTestClientGroup&          group,
                                                               const size_t                     clientCount,
                                                               const string&                    clientIdPrefix,
                                                               const string&                    scenarioTitle,
                                                               const string_view                progressLabel,
                                                               const SMessageProperties&        connectProperties,
                                                               const shared_ptr<SSLKeys>&       sslKeys) const
{
    mutex                           amutex;
    vector<client::SMqttClient>     clients(clientCount);
    vector<shared_ptr<atomic_bool>> clientCounted(clientCount);
    const auto                      connectProgress = make_shared<ConnectProgress>();
    auto&                           connectedCount = connectProgress->connected;
    auto&                           allConnected = connectProgress->finished;
    atomic_size_t                   failedCount = 0;

    vector<Host> serverHosts;
    if (group.m_servers.empty()) serverHosts.push_back(serverHost);
    else
        for (const auto& endpoint: group.m_servers)
            serverHosts.emplace_back(endpoint.m_hostname.asString().c_str(), static_cast<uint16_t>(endpoint.m_port.asInteger()));
    const auto serverHostsPtr = make_shared<const vector<Host>>(serverHosts);

    SynchronizedQueue<size_t> clientIndices;
    vector<microseconds>      connectionLatency(clientCount);

    for (size_t i = 0; i < clientCount; ++i)
    {
        clientIndices.push_back(i);
    }

    JoiningThreads threads;

    const auto                         scenarioType = typeFromString(m_scenario.m_type);
    optional<steady_clock::time_point> testEndTime;
    if (const auto durationSec = m_scenario.m_parameters.m_duration_sec.asInteger();
        (scenarioType == Type::Connections || scenarioType == Type::Subscriptions) && durationSec > 0)
    {
        testEndTime = steady_clock::now() + seconds(durationSec);
    }

    constexpr size_t threadCount = 128;

    milliseconds statsInterval{0};
    if (m_paceMaker)
    {
        statsInterval = chrono::duration_cast<milliseconds>(
            clientCount * m_paceMaker->interval() / m_connectIntervals);
    }

    auto& roundTripLatency = connectProgress->latency;
    const auto subscriptionScenario = scenarioType == Type::Subscriptions;
    const auto subscriptionTopicTemplate = subscriptionScenario
                                               ? namespaceTopic(m_scenario.m_publishers.m_topics.asString(), m_topicNamespace)
                                               : std::string {};
    const auto subscriptionQos = static_cast<Qos>(m_scenario.m_publishers.m_qos.asInteger());

    // Polls connectedCount while the worker threads below run, redrawing the bar in place. Runs on
    // a thread of its own so it doesn't perturb the connect loop's timing.
    //
    // A plain std::thread and a flag, where this used to be a jthread and a stop_token: the token
    // needs -fexperimental-library on libc++, and this was the only stop_token in the project.
    // What jthread also gave was stopping and joining on the way out, and that is not decoration -
    // the connect timeout below throws, and a joinable std::thread destroyed while unwinding calls
    // std::terminate. Hence the destructor here. stopAndJoin() is idempotent so that the ordinary
    // path can call it early, before the bar is redrawn one last time.
    ProgressBar progressBar(string(progressLabel), m_showProgress);
    struct ProgressThread
    {
        std::atomic_bool stop{false};
        std::thread      thread;

        void stopAndJoin()
        {
            stop = true;
            if (thread.joinable())
            {
                thread.join();
            }
        }

        ~ProgressThread()
        {
            stopAndJoin();
        }
    } progress;

    if (m_showProgress)
    {
        progress.thread = std::thread([this, &connectedCount, clientCount, &progressBar, &progress]
        {
            while (!progress.stop && !m_stopRequested.load() && connectedCount.load() < clientCount)
            {
                progressBar.update(connectedCount.load(), clientCount);
                this_thread::sleep_for(50ms);
            }
        });
    }

    if (m_runnerOutput)
    {
        // The connect phase has one latency object for every thread, so a window that closes is
        // already the whole picture: unlike the publish phase there is nothing to merge across
        // subscribers, and the interval can be printed where it closes.
        //
        // A run without a pace maker has no natural interval width; a second is what a watcher
        // needs to see the run move, and it is the resolution the report line was built for.
        if (statsInterval <= milliseconds(0))
        {
            statsInterval = milliseconds(1000);
        }

        COUT("MEASUREMENT-START duration_seconds=" << m_scenario.m_parameters.m_duration_sec.asInteger());

        struct ConnectFeed
        {
            steady_clock::time_point lastSample {steady_clock::now()};
            int64_t                  cpuMicros {0};
            microseconds             lastInterval {-1us};
            microseconds             intervalWidth {0};
        };
        auto feed = make_shared<ConnectFeed>();
        feed->intervalWidth = duration_cast<microseconds>(statsInterval);
        feed->cpuMicros = processCpuMicros();

        roundTripLatency.intervalObserver([feed, this](const microseconds intervalStart, const size_t count,
                                                 const microseconds summaryLatency,
                                                 const RoundTripLatency::Histogram& histogram)
        {
            const auto now = steady_clock::now();
            const auto cpuUsage = processCpuMicros();
            const auto wallMicros = duration_cast<microseconds>(now - feed->lastSample).count();
            const auto cpuMicros = cpuUsage - feed->cpuMicros;
            feed->cpuMicros = cpuUsage;
            feed->lastSample = now;

            // The width of this window, taken from where the previous one started; the first one
            // has no predecessor and uses the interval the object was started with.
            const auto width = feed->lastInterval.count() >= 0 ? intervalStart - feed->lastInterval
                                                               : feed->intervalWidth;
            feed->lastInterval = intervalStart;

            const auto windowSeconds = duration<double>(width).count();
            const auto average = count ? summaryLatency / static_cast<int64_t>(count) : microseconds(0);
            const auto rate = windowSeconds > 0 ? static_cast<size_t>(count / windowSeconds) : 0;

            const size_t residentKb = processResidentKb();
            // A window with a handful of connections is the tail of the phase, not a second of it:
            // its rate is zero and its percentiles are made of three samples, printed next to rows
            // made of thousands.
            if (count < 10)
            {
                return;
            }

            COUT(format("INTERVAL time_ms={} count={} avg_us={} p90_us={} p50_us={} p95_us={} p99_us={} rate={} cpu_pct={} rss_mb={}",
                        duration_cast<milliseconds>(intervalStart).count(),
                        count,
                        average.count(),
                        RoundTripLatency::intervalPercentile(histogram, 90).count(),
                        RoundTripLatency::intervalPercentile(histogram, 50).count(),
                        RoundTripLatency::intervalPercentile(histogram, 95).count(),
                        RoundTripLatency::intervalPercentile(histogram, 99).count(),
                        rate,
                        wallMicros > 0 ? static_cast<int>(cpuMicros * 100 / wallMicros) : 0,
                        residentKb / 1024)
                 << endl);
            {
                IntervalData data;
                data.time_ms = duration_cast<milliseconds>(intervalStart);
                data.count = count;
                data.avg_us = average;
                data.p50_us = RoundTripLatency::intervalPercentile(histogram, 50);
                data.p90_us = RoundTripLatency::intervalPercentile(histogram, 90);
                data.p95_us = RoundTripLatency::intervalPercentile(histogram, 95);
                data.p99_us = RoundTripLatency::intervalPercentile(histogram, 99);
                data.rate = rate;
                data.cpu_pct = wallMicros > 0 ? static_cast<int>(cpuMicros * 100 / wallMicros) : 0;
                data.rss_mb = residentKb / 1024;
                // Connections and Subscriptions have no publish phase; their connect windows are the result.
                const auto scenarioName = type();
                data.measured = scenarioName == "Connections" || scenarioName == "Subscriptions";
                if (m_intervalCallback)
                {
                    m_intervalCallback(data);
                }
            }
        });
    }

    roundTripLatency.start(statsInterval);
    for (size_t i = 0; i < threadCount; ++i)
    {
        threads.emplace_back([this, &group, serverHostsPtr, &amutex, &clientIndices, &serverCredentials, &clientIdPrefix, &connectParameters, protocolVersion, &connectedCount, &failedCount, &allConnected, &connectProperties,
            clientCount, &clients, &clientCounted, testEndTime, &roundTripLatency, &sslKeys, connectProgress,
            subscriptionScenario, &subscriptionTopicTemplate, subscriptionQos]
        {
            size_t clientIndex = 0;
            while (!m_stopRequested.load() && !clientIndices.empty() && clientIndices.pop_front(clientIndex, 100ms))
            {
                if (m_paceMaker)
                {
                    m_paceMaker->next();
                }

                if (testEndTime && steady_clock::now() > *testEndTime)
                {
                    allConnected.post();
                    break;
                }

                const auto*        endpoint = group.m_servers.empty() ? nullptr : &group.m_servers[clientIndex % group.m_servers.size()];
                const auto&        target = (*serverHostsPtr)[clientIndex % serverHostsPtr->size()];
                ConnectCredentials connectCredentials((m_topicNamespace.empty() ? "" : m_topicNamespace + "/") + clientIdPrefix + to_string(indexStart(group) + clientIndex),
                                                      endpoint && !endpoint->m_username.isNull() ? endpoint->m_username.asString() : serverCredentials.getUsername(),
                                                      endpoint && !endpoint->m_password.isNull() ? endpoint->m_password.asString() : serverCredentials.getPassword());

                // A client whose node goes away moves to the next node in the group's list,
                // rather than asking the node that just failed to take it back. One attempt per
                // node in turn also means a dead node is skipped: the next reconnect attempts
                // the next address. With one server this stays the old behaviour.
                auto clientConnectParameters = connectParameters;
                if (clientConnectParameters.m_autoReconnect && serverHostsPtr->size() > 1)
                {
                    const auto attempt = make_shared<atomic_size_t>(0);
                    clientConnectParameters.m_reconnectDestination =
                        [serverHostsPtr, clientIndex, attempt]
                        {
                            const auto step = attempt->fetch_add(1, memory_order_relaxed) + 1;
                            return (*serverHostsPtr)[(clientIndex + step) % serverHostsPtr->size()];
                        };
                }

                // A failed connect (bad hostname, refused connection, ...) must not escape this
                // thread: an uncaught exception here would call std::terminate and kill the whole
                // process instead of just failing this one client. Account for the failure the
                // same way a successful connect would, so allConnected.wait() below still unblocks.
                try
                {
                    const auto counted = make_shared<atomic_bool>(false);
                    const Topic* subscriptionTopic = nullptr;
                    if (subscriptionScenario)
                    {
                        subscriptionTopic = substituteTopic(subscriptionTopicTemplate,
                                                            indexStart(group) + clientIndex,
                                                            connectCredentials.getClientId());
                    }
                    auto       client = connectClientAsync(target, clientConnectParameters, protocolVersion, clientIndex, clientCount,
                                                           connectProgress, connectCredentials,
                                                           connectProperties, sslKeys, counted, subscriptionTopic, subscriptionQos);

                    const scoped_lock lock(amutex);
                    clients[clientIndex] = std::move(client);
                    clientCounted[clientIndex] = counted;
                }
                catch (const std::exception& e)
                {
                    ++failedCount;
                    CERR(format("Client '{}' connect to {} failed: {}", connectCredentials.getClientId(), target.toString(), e.what()));
                    if (const auto count = ++connectedCount; count == clientCount)
                    {
                        allConnected.post();
                    }
                }
            }
        });
    }
    // Join first: each launcher thread always terminates on its own (queue drained, or
    // testEndTime elapsed for Connections scenarios) independently of whether every dispatched
    // connect has actually completed - completion is signaled separately, from the async I/O
    // callback in connectClientAsync().
    threads.clear();

    // By now every connect attempt has been dispatched (or abandoned via testEndTime). Any
    // client that hasn't reported success or failure at this point is a stalled handshake -
    // e.g. a dropped SYN/ACK or a ConnectAck that never arrived - that will never resolve on
    // its own. Bound the wait so one straggler out of a huge client count can't hang the run
    // forever (see incident: 100K-connection run that never exited).
    constexpr seconds allConnectedTimeout{60};
    bool              allConnectedInTime = false;
    const auto        allConnectedDeadline = steady_clock::now() + allConnectedTimeout;
    while (!m_stopRequested.load() && steady_clock::now() < allConnectedDeadline)
    {
        if (allConnected.wait_for(100ms))
        {
            allConnectedInTime = true;
            break;
        }
    }
    if (m_stopRequested.load())
    {
        // Stopping is not a broker that failed to admit clients: leave the clients to the caller's
        // disconnectClients() and return without waiting out the handshake timeout.
        progress.stopAndJoin();
        return clients;
    }
    if (!allConnectedInTime)
    {
        // A few clients the broker never answered do not change what the others measure: the run
        // goes on without them, and says so. More than one in a hundred is a broker that does not
        // take the load, and the run stops.
        const auto connected = connectedCount.load();
        const auto stalled = clientCount - connected;
        if (stalled * 100 > clientCount)
        {
            throw Exception(format("Only {} of {} client connection(s) completed within {}s; {} connection(s) appear stalled (no response from server).",
                                   connected, clientCount, allConnectedTimeout.count(), stalled));
        }
        CERR(format("{} of {} client connection(s) got no CONNACK within {}s; the scenario goes on without them.",
            stalled, clientCount, allConnectedTimeout.count()));
        const scoped_lock lock(amutex);
        for (size_t i = 0; i < clients.size(); ++i)
        {
            if (clientCounted[i] && !clientCounted[i]->load())
            {
                m_unanswered.insert(clients[i].get());
            }
        }
    }

    progress.stopAndJoin();
    progressBar.update(connectedCount.load(), clientCount);
    progressBar.finish();

    if (const auto failed = failedCount.load(); failed > 0)
    {
        throw Exception(format("{} of {} client connection(s) failed. See errors above for details.", failed, clientCount));
    }
    if (const auto failed = connectProgress->failed.load(); failed > 0)
    {
        throw Exception(format("{} of {} subscription(s) failed: {}", failed, clientCount, connectProgress->firstFailure()));
    }

    if (m_paceMaker)
    {
        roundTripLatency.stop();
        // A Connections scenario has no publish phase; the connect windows are its result, so
        // its record is written from these totals.
        m_runSummary = roundTripLatency.totals();
        roundTripLatency.print(scenarioTitle);
        COUT("PaceMaker re-bases: " << m_paceMaker->reBases()
            << ", catch-up debt: " << m_paceMaker->catchUpDebt().count()
            << "us (the generator fell behind and caught up at a capped rate)");
    }

    if (!group.m_servers.empty())
    {
        for (size_t endpoint = 0; endpoint < group.m_servers.size(); ++endpoint)
        {
            size_t connected = 0;
            size_t assigned = 0;
            for (size_t i = endpoint; i < clients.size(); i += group.m_servers.size())
            {
                ++assigned;
                if (clients[i] && clients[i]->isConnected()) ++connected;
            }
            const auto& server = group.m_servers[endpoint];
            COUT(format("{}: {}:{} - {} connected / {} assigned", progressLabel,
                std::string(server.m_hostname.asString()), server.m_port.asInteger(), connected, assigned));
        }
    }
    return clients;
}

void ScenarioEngine::subscribeClients(size_t subscriberCount, const size_t totalMessageCount, vector<RoundTripLatency>& clientPublishLatency)
{
    m_latencyTraceTotal.clear();

    Stopwatch stopwatch;
    stopwatch.start();
    SMessageProperties properties{};
    m_receivedMessageCount = 0;
    const auto              subscriberTopicTemplate = namespaceTopic(m_scenario.m_subscribers.m_topics.asString(), m_topicNamespace);
    const RegularExpression matchClientId(R"(\$clientid)");

    const auto subscribedCount = make_shared<atomic_size_t>(0);
    const auto allSubscribed = make_shared<Semaphore>();

    auto nextSubscription = steady_clock::now();
    for (size_t clientIndex = 0; clientIndex < subscriberCount; clientIndex++)
    {
        if (m_stopRequested.load())
        {
            break;
        }
        auto subscriber = m_subscribers[clientIndex];
        if (!answered(subscriber))
        {
            if (subscribedCount->fetch_add(1, std::memory_order_acq_rel) + 1 == subscriberCount)
            {
                allSubscribed->post();
            }
            continue;
        }
        subscriber->onMessage([this, totalMessageCount, &clientPublishLatency, clientIndex,
                               pairing = m_publishPairing](const auto& message)
        {
            if (m_scenarioCompleted.load())
            {
                return;
            }
            if (m_warmingUp.load())
            {
                if (m_autoAckWindow && message->is(Message::Type::Publish))
                {
                    const auto sequence = messageSequence(*message);
                    if (sequence)
                    {
                        if (const auto sentAt = pairing->received(*sequence, clientIndex))
                        {
                            const auto latencyUs = static_cast<uint64_t>(
                                duration_cast<microseconds>(steady_clock::now() - *sentAt).count());
                            m_autoLatencySumUs->fetch_add(latencyUs, memory_order_relaxed);
                            m_autoLatencyCount->fetch_add(1, memory_order_relaxed);
                        }
                    }
                }
                return;
            }
            if (message->is(Message::Type::Publish))
            {
                const auto sequence = messageSequence(*message);
                if (sequence && (*sequence & warmupSequenceBit) == 0)
                {
                    clientPublishLatency[SessionThread::receiveWorkerIndex()].recordDelivery(
                        pairing->received(*sequence, clientIndex));
                }
                else if (sequence && m_autoAckWindow)
                {
                    // Retire a warm-up entry that arrived after the warm-up ended.
                    pairing->received(*sequence, clientIndex);
                }
                // ClientReceive was already snapped in Session::receiveMessages(),
                // right before this callback ran; only present when the publisher
                // attached a trace (see publish()'s latencyTraceEnabled gate).
                if (const auto properties = message->getProperties())
                {
                    if (const auto* latencyTrace = properties->getLatencyTrace())
                    {
                        m_latencyTraceTotal.add(latencyTrace);
                        if (slowTraceEnabled() && sequence && (*sequence & warmupSequenceBit) == 0)
                        {
                            collectSlowTrace(*sequence, *latencyTrace);
                        }
                    }
                }
            }
            const auto count = ++m_receivedMessageCount;
            const auto measurementEndNs = m_measurementEndNs.load();
            if ((totalMessageCount > 0 && count == totalMessageCount) ||
                (measurementEndNs != 0 &&
                 steady_clock::now().time_since_epoch().count() >= measurementEndNs))
            {
                m_scenarioCompleted = true;
                m_allMessagesReceived.post();
            }
        });

        subscriber->onAck([subscribedCount, allSubscribed, subscriberCount](const SMessage& message)
        {
            if (message->is(Message::Type::SubscribeAck) &&
                subscribedCount->fetch_add(1, std::memory_order_acq_rel) + 1 == subscriberCount)
            {
                allSubscribed->post();
            }
        });

        const auto* topic = substituteTopic(subscriberTopicTemplate, indexStart(m_scenario.m_subscribers) + clientIndex, subscriber->getClientId());

        Destination destination(topic, SubscriptionOptions(Qos::Qos1));
        if (m_subscriptionRate > 0)
        {
            sleepUntilPrecise(nextSubscription);
            nextSubscription += microseconds(1000000 / m_subscriptionRate);
        }
        subscriber->subscribe(destination);

        // What a subscriber must take with it when its node goes away and it comes back on another
        // one: the session it left behind does not carry the subscription unless the scenario asked
        // for a persistent session, and taking it again costs one packet. The topic comes from the
        // client's own pool, so it outlives the client; the client itself is held weakly, because
        // the callback lives in the client it refers to and a shared pointer there would keep it
        // alive for as long as it lives.
        const Topic*                       subscriptionTopic = topic;
        const weak_ptr<client::MqttClient> weakSubscriber = subscriber;
        subscriber->onReconnect(
            [this, weakSubscriber, subscriptionTopic]
            {
                m_subscriberReconnects.fetch_add(1, memory_order_relaxed);
                if (const auto client = weakSubscriber.lock())
                {
                    client->subscribe(Destination(subscriptionTopic, SubscriptionOptions(Qos::Qos1)));
                }
            });
    }

    // Wait until every subscription is acknowledged before returning, so the subsequent publish()
    // cannot outrun subscription registration. A stop request ends the wait at once.
    bool       subscribedInTime = false;
    const auto subscribedDeadline = steady_clock::now() + m_subscriptionTimeout;
    while (!m_stopRequested.load() && steady_clock::now() < subscribedDeadline)
    {
        if (allSubscribed->wait_for(100ms))
        {
            subscribedInTime = true;
            break;
        }
    }
    if (!m_stopRequested.load() && !subscribedInTime)
    {
        throw Exception(format("Only {} of {} subscriptions were acknowledged within the timeout",
                               subscribedCount->load(), subscriberCount));
    }
    stopwatch.stop();
}

const CHost& ScenarioEngine::groupServer(const CTestClientGroup& group) const
{
    // An element that is present but empty is treated as absent: a scenario file that carries
    // "server": {} would otherwise send the group to port 0 on no host at all.
    if (group.m_server.isNull() || group.m_server.m_hostname.asString().empty())
    {
        return m_scenario.m_server;
    }
    return group.m_server;
}

namespace {

/// Descriptors this process needs beyond one per connection: the reactor, the log, the scenario
/// file, and whatever the runtime keeps open. Measured at 17 for the broker; doubled here and
/// rounded, because being wrong in this direction only costs a warning.
constexpr size_t descriptorHeadroom = 64;

/**
 * @brief Widen this process's own descriptor limit towards what the run needs.
 *
 * The soft limit is the process's to raise, up to the hard one, and a load generator that does not
 * bother is the reason a run stops a few connections short of a round number and looks like the
 * broker refusing them - 499,983 of 500,000, once, for a whole afternoon.
 *
 * @return the soft limit in force afterwards, or nothing where it cannot be read.
 */
optional<size_t> raiseDescriptorLimit(const size_t needed)
{
#ifdef _WIN32
    // No per-process descriptor limit to raise: sockets are not descriptors here.
    (void) needed;
    return {};
#else
    rlimit limit = {};
    if (getrlimit(RLIMIT_NOFILE, &limit) != 0)
    {
        return {};
    }

    if (limit.rlim_cur < static_cast<rlim_t>(needed))
    {
        auto wanted = limit;
        wanted.rlim_cur = limit.rlim_max == RLIM_INFINITY
                              ? static_cast<rlim_t>(needed)
                              : min(static_cast<rlim_t>(needed), limit.rlim_max);
        if (setrlimit(RLIMIT_NOFILE, &wanted) == 0)
        {
            limit = wanted;
        }
    }

    return static_cast<size_t>(limit.rlim_cur);
#endif
}

/// How many ephemeral source ports the kernel will hand out, per local address.
optional<size_t> ephemeralPortCount()
{
#if defined(_WIN32)
    return {};
#elif defined(__FreeBSD__) || defined(__OpenBSD__) || defined(__NetBSD__) || defined(__APPLE__)
    const auto readPort = [](const char* name) -> optional<int>
    {
        int    value = 0;
        size_t length = sizeof(value);
        if (sysctlbyname(name, &value, &length, nullptr, 0) != 0)
        {
            return {};
        }
        return value;
    };

    const auto first = readPort("net.inet.ip.portrange.first");
    const auto last = readPort("net.inet.ip.portrange.last");
    if (!first || !last || *last < *first)
    {
        return {};
    }
    return static_cast<size_t>(*last - *first + 1);
#else
    ifstream range("/proc/sys/net/ipv4/ip_local_port_range");
    int      first = 0;
    int      last = 0;
    if (!range || !(range >> first >> last) || last < first)
    {
        return {};
    }
    return static_cast<size_t>(last - first + 1);
#endif
}

/// Where an administrator widens that range, named for the platform this was built for.
constexpr string_view ephemeralPortSetting()
{
#if defined(__FreeBSD__) || defined(__OpenBSD__) || defined(__NetBSD__) || defined(__APPLE__)
    return "net.inet.ip.portrange.first / .last";
#else
    return "net.ipv4.ip_local_port_range";
#endif
}

} // namespace

void ScenarioEngine::checkSystemLimits(const size_t clientCount) const
{
    // Before the first connection rather than after the run: every limit below fails by refusing
    // connections, and a refused connection is reported as the broker being unavailable. The whole
    // point of saying this here is that the message names the setting instead of the broker.
    if (clientCount == 0)
    {
        return;
    }

    const auto needed = clientCount + descriptorHeadroom;
    if (const auto descriptors = raiseDescriptorLimit(needed);
        descriptors.has_value() && *descriptors < needed)
    {
        CERR(format("WARNING: this process may open {} descriptors ({} clients plus {} for its own "
            "use) but is limited to {}. Connections past that limit fail, and the failure "
            "is reported as the server being unavailable. Raise the hard limit for this "
            "user - 'ulimit -n' shows the soft one, which has already been raised as far as "
            "the hard one allows.",
            needed, clientCount, descriptorHeadroom, *descriptors));
    }

    // One source port per connection, per local address: the kernel cannot reuse a port for a
    // second connection to the same destination. Extra addresses multiply the supply, which is
    // what --bind-address is for.
    const auto localAddresses = max<size_t>(1, m_bindAddresses.size());
    if (const auto ports = ephemeralPortCount();
        ports.has_value() && *ports * localAddresses < clientCount)
    {
        CERR(format("WARNING: {} clients need more source ports than this host offers - {} per "
            "local address across {} address(es), {} in all. The connections beyond that "
            "cannot be given a port. Widen {}, or give the run more local addresses.",
            clientCount, *ports, localAddresses, *ports * localAddresses,
            ephemeralPortSetting()));
    }
}

void ScenarioEngine::connectClients(vector<RoundTripLatency>& clientPublishLatencies, const string& scenarioTitle)
{
    m_stopRequested = false;
    m_warmingUp = false;
    m_measuring = false;
    verifyScenario();
    const auto sessionCount = static_cast<size_t>(m_scenario.m_publishers.m_client_count.asInteger()) +
                              static_cast<size_t>(m_scenario.m_subscribers.m_client_count.asInteger());
    checkSystemLimits(sessionCount);

    // The scenario knows exactly how many sessions it is about to open, and the pool that watches
    // their sockets would otherwise rehash its registration map on the way - at 2500 connections a
    // second that lands 140 seconds into the run, and it shows in every Connections result as a
    // step in that interval. Sized once here, it never grows.
    client::Session::reserveSessionPool(sessionCount);

    // A client group may name a broker of its own. Pointing publishers at one server and
    // subscribers at another is how a bridge is exercised: what is published on one has to
    // arrive at subscribers on the other, and the measured latency is then the bridge's.
    const auto& publisherServer = groupServer(m_scenario.m_publishers);
    const auto& subscriberServer = groupServer(m_scenario.m_subscribers);

    Host serverHost(publisherServer.m_hostname.asString().c_str(), static_cast<uint16_t>(publisherServer.m_port.asInteger()));
    Host subscriberHost(subscriberServer.m_hostname.asString().c_str(), static_cast<uint16_t>(subscriberServer.m_port.asInteger()));

    auto connectionRate = m_scenario.m_parameters.m_connection_rate.asInteger();

    m_paceMaker = connectionRate > 0 ? make_shared<PaceMaker>(connectionRate) : nullptr;

    m_latencyTraceTotal.clear();

    ConnectCredentials connectCredentials("", publisherServer.m_username.asString(), publisherServer.m_password.asString());
    ConnectCredentials subscriberCredentials("", subscriberServer.m_username.asString(), subscriberServer.m_password.asString());

    client::ConnectParameters connectParameters{};
    // A late CONNACK is a slow connection, not a failed one: it still gets its place in the test.
    // Under the 60s the engine waits for all the clients to connect.
    connectParameters.m_connackTimeout = 50s;
    if (!m_scenario.m_parameters.m_keep_alive_sec.isNull())
    {
        connectParameters.m_keepAliveInterval = seconds(m_scenario.m_parameters.m_keep_alive_sec.asInteger());
    }
    if (!m_scenario.m_parameters.m_max_inflight_messages.isNull())
    {
        // Bounds each client's own un-acked QoS1 backlog, so a publisher throttles against its
        // own ack round-trip time instead of sending at PaceMaker's fixed rate regardless of
        // whether the broker is keeping up (see incident: sustained 50K-connection runs against
        // an overloaded broker hitting "Not connected" once keep-alives fall behind).
        connectParameters.m_maxInflightMessages = static_cast<uint16_t>(m_scenario.m_parameters.m_max_inflight_messages.asInteger());
    }

    // Publishers and subscribers each carry their own clean_session in the scenario, so they
    // need their own parameters rather than one shared copy. Absent means true - that is what
    // every scenario got while this field was read from the file but never applied.
    const auto groupConnectParameters = [&connectParameters](const CTestClientGroup& group)
    {
        auto parameters = connectParameters;
        parameters.m_cleanSession = group.m_clean_session.isNull() || group.m_clean_session.asBool();
        // Absent or false means the client stays down, which is what a measurement wants by default:
        // a client that comes back on its own would hide a broker that threw it out. A test that
        // changes the cluster under its load asks for the other behaviour, and then a client whose
        // node goes away comes back and the load outlives the node it was connected to.
        parameters.m_autoReconnect = !group.m_auto_reconnect.isNull() && group.m_auto_reconnect.asBool();
        if (!group.m_reconnect_interval.isNull())
        {
            parameters.m_reconnectInterval = seconds(group.m_reconnect_interval.asInteger());
        }
        if (!group.m_reconnect_attempts.isNull())
        {
            parameters.m_reconnectAttempts = static_cast<int>(group.m_reconnect_attempts.asInteger());
        }
        return parameters;
    };

    Stopwatch stopwatch;

    const auto publisherProtocolVersion = static_cast<ProtocolVersion>(m_scenario.m_publishers.m_protocol_version.asInteger());

    // Every property set the scenario asks for is built before the first connection is attempted.
    // A set that MQTT 3 cannot carry has to refuse the run, and the refusal is worth nothing if an
    // unreachable broker reports itself first - which is precisely how the check was missed once.
    validateProperties();

    // Probe the server with a single synchronous connection before launching the (possibly huge) client
    // group, so an unreachable broker fails fast with a clear message instead of every one of thousands
    // of clients failing individually.
    // The probe keeps a clean session regardless of the scenario: it must not leave a
    // persistent session behind for its own client id.
    const auto& subscriberKeys = m_subscriberSslKeysSet ? m_subscriberSslKeys : m_sslKeys;
    const auto  probeGroup = [&](const CTestClientGroup& group, const Host&                  fallback, const ConnectCredentials& credentials,
                                 ProtocolVersion         version, const shared_ptr<SSLKeys>& keys)
    {
        if (group.m_client_count.asInteger() == 0) return;
        if (group.m_servers.empty())
        {
            probeConnection(fallback, credentials, connectParameters, version, keys);
        }
        else
        {
            for (const auto& endpoint: group.m_servers)
            {
                const ConnectCredentials endpointCredentials("", endpoint.m_username.isNull() ? credentials.getUsername() : endpoint.m_username.asString(),
                                                             endpoint.m_password.isNull() ? credentials.getPassword() : endpoint.m_password.asString());
                probeConnection(Host(endpoint.m_hostname.asString().c_str(), static_cast<uint16_t>(endpoint.m_port.asInteger())),
                                endpointCredentials, connectParameters, version, keys);
            }
        }
    };

    if (!m_topicNamespace.empty())
        COUT(format("Topic namespace: {}", m_topicNamespace));

    probeGroup(m_scenario.m_publishers, serverHost, connectCredentials, publisherProtocolVersion, m_sslKeys);
    probeGroup(m_scenario.m_subscribers, subscriberHost, subscriberCredentials,
               static_cast<ProtocolVersion>(m_scenario.m_subscribers.m_protocol_version.asInteger()), subscriberKeys);

    // Create publishers:
    stopwatch.start();
    m_publisherReconnects = 0;
    m_subscriberReconnects = 0;
    size_t     publisherCount = m_scenario.m_publishers.m_client_count.asInteger();
    const auto publisherClientIdPrefix = m_scenario.m_publishers.m_id_prefix.asString();
    m_publishers = connectClientGroup(serverHost, connectCredentials, groupConnectParameters(m_scenario.m_publishers),
                                      publisherProtocolVersion, m_scenario.m_publishers, publisherCount, publisherClientIdPrefix,
                                      scenarioTitle + " (connect clients)", "Connecting publishers",
                                      groupProperties(m_scenario.m_publishers.m_connect_properties,
                                                      m_connectProperties, publisherProtocolVersion, "connect"),
                                      m_sslKeys);
    for (const auto& publisher: m_publishers)
    {
        // A stop during the connect phase returns a partly filled vector: slots not reached by the
        // stopped launcher threads are null. Do not touch them; disconnectClients() skips them too.
        if (!publisher)
        {
            continue;
        }
        publisher->onReconnect([this] { m_publisherReconnects.fetch_add(1, memory_order_relaxed); });
    }
    stopwatch.stop();

    const auto scenarioType = typeFromString(m_scenario.m_type);
    if (m_stopRequested.load() || scenarioType == Type::Connections || scenarioType == Type::Subscriptions)
    {
        return;
    }

    auto   totalMessageCount = static_cast<size_t>(m_scenario.m_parameters.m_message_count.asInteger());
    size_t subscriberCount = m_scenario.m_subscribers.m_client_count.asInteger();
    if (typeFromString(m_scenario.m_type) == Type::FanOut)
    {
        totalMessageCount *= subscriberCount;
    }

    // Create subscribers:
    const auto subscriberClientIdPrefix = m_scenario.m_subscribers.m_id_prefix.asString();
    const auto subscriberProtocolVersion = static_cast<ProtocolVersion>(m_scenario.m_subscribers.m_protocol_version.asInteger());
    m_subscribers = connectClientGroup(subscriberHost, subscriberCredentials, groupConnectParameters(m_scenario.m_subscribers),
                                       subscriberProtocolVersion, m_scenario.m_subscribers, subscriberCount, subscriberClientIdPrefix,
                                       scenarioTitle + " (connect clients)", "Connecting subscribers",
                                       groupProperties(m_scenario.m_subscribers.m_connect_properties,
                                                       m_connectProperties, subscriberProtocolVersion, "connect"),
                                       subscriberKeys);

    if (m_stopRequested.load())
    {
        return;
    }

    m_publishPairing = make_shared<PublishPairing>();
    if (m_autoAckWindow)
    {
        m_autoLatencySumUs = make_shared<atomic<uint64_t>>(0);
        m_autoLatencyCount = make_shared<atomic<uint64_t>>(0);
    }
    m_scenarioCompleted = true;
    clientPublishLatencies.resize(client::Session::receiveWorkerCount());

    subscribeClients(subscriberCount, totalMessageCount, clientPublishLatencies);
}

void ScenarioEngine::disconnectClients()
{
    m_measuring = false;
    // A stopped run can have thousands of clients whose broker is no longer answering. Destroying
    // them one by one would call MqttClient::disconnect() and wait 100ms per client in the worst
    // case, which is minutes for Fan-In and leaves the UI on "stopping". Hang the sockets up
    // abortively first when a stop was requested; the destructors then find them already
    // disconnected and return immediately. A normal end keeps the orderly DISCONNECT teardown.
    if (m_stopRequested.load())
    {
        for (const auto& publisher: m_publishers)
        {
            if (publisher)
            {
                publisher->hangup();
            }
        }
        for (const auto& subscriber: m_subscribers)
        {
            if (subscriber)
            {
                subscriber->hangup();
            }
        }
    }

    // subscribeClients() registers onMessage callbacks that capture clientPublishLatency by
    // reference (owned by the caller, Scenario::executeScenario's clientPublishLatencies).
    // MqttClient::onMessage({}) drains any already-in-flight callback before returning, so by
    // the time this loop finishes, no callback can touch that vector after it's destroyed.
    for (const auto& subscriber: m_subscribers)
    {
        if (subscriber)
        {
            subscriber->onMessage({});
        }
    }

    m_publishers.clear();
    m_subscribers.clear();
    m_unanswered.clear();
}

const Topic* ScenarioEngine::substituteTopic(const String& topicTemplate, const size_t clientIndex, const string_view clientId)
{
    static const RegularExpression matchClientId("\\$clientid", "i");
    static const RegularExpression matchClientIndex("\\$clientindex", "i");

    auto replaced = false;
    auto topicName = matchClientId.replaceAll(topicTemplate, string(clientId), replaced);
    topicName = matchClientIndex.replaceAll(topicName, to_string(clientIndex), replaced);

    return client::MqttClient::getTopic(topicName);
}

vector<const Topic*> ScenarioEngine::makeTopicList(const int publisherCount, size_t topicCount, const String& publisherTopicTemplate) const
{
    vector<const Topic*> topics;
    auto                 publisherIndex = 0;
    for (size_t i = 0; i < topicCount; i++)
    {
        const auto  publisher = m_publishers[publisherIndex];
        const auto* topic = substituteTopic(publisherTopicTemplate, indexStart(m_scenario.m_publishers) + publisherIndex, publisher->getClientId());
        topics.push_back(topic);
        publisherIndex = (publisherIndex + 1) % publisherCount;
    }
    return topics;
}

void ScenarioEngine::publish(vector<RoundTripLatency>& clientPublishLatencies, const string& scenarioTitle)
{
    m_latencyTraceTotal.clear();
    m_scenarioCompleted = false;
    m_receivedMessageCount = 0;
    m_warmingUp = false;
    m_measuring = false;

    const auto publishMessageCount = m_scenario.m_parameters.m_message_count.asInteger();
    const auto publisherCount = m_scenario.m_publishers.m_client_count.asInteger();

    // publish_rate is per publisher. The send loop below round-robins evenly across all
    // publishers (one send per publisher per full cycle), so pacing that single shared loop
    // at publishRate * publisherCount yields exactly publishRate msg/s from each publisher.
    const auto publishRate = m_scenario.m_parameters.m_publish_rate.asInteger();
    m_paceMaker = publishRate > 0 ? make_shared<PaceMaker>(publishRate * publisherCount) : nullptr;

    // The cadence of the shared send loop, kept only when somebody asked: it is what turns "the
    // broker saw a rate spike" into a number, and it is the loop's own view of the pace it kept.
    SendCadence sendCadence;
    const bool  measureCadence = SendCadence::enabled() && m_paceMaker != nullptr;
    if (measureCadence)
    {
        sendCadence.paceInterval(duration_cast<microseconds>(m_paceMaker->interval()).count());
    }

    if (m_paceMaker)
    {
        // The loop sleeps until its next slot, and the kernel rounds a timer wake-up up by the
        // thread's timer slack: 50 us by default, five slots at 100K/s. A late wake leaves the
        // schedule behind, next() then hands out the missed slots at once, and the loop fires a
        // catch-up burst at a multiple of the rate this run is measuring. Ask for a nanosecond of
        // slack instead; the price is a few more wake-ups on the machine generating the load.
#ifdef __linux__
        prctl(PR_SET_TIMERSLACK, 1UL);
#endif
    }

    size_t     topicCount{0};
    const auto testType = typeFromString(m_scenario.m_type);
    switch (testType)
    {
            using enum Type;
        case FanIn:
            // Resolve the topic template for each publisher. A literal template still gives
            // one logical topic; $clientindex/$clientid must produce distinct publisher topics.
            topicCount = publisherCount;
            break;
        case FanOut:
        case PointToPoint:
            topicCount = m_scenario.m_subscribers.m_client_count.asInteger();
            break;
        case Connections:
        case Subscriptions:
            topicCount = 0;
            break;
    }

    if (topicCount == 0)
    {
        // Nowhere to send.
        return;
    }

    const auto              publisherTopicTemplate = namespaceTopic(m_scenario.m_publishers.m_topics.asString(), m_topicNamespace);
    const RegularExpression matchClientId("\\$clientid", "i");
    const RegularExpression matchClientIndex("\\$clientindex", "i");

    // topics[i] must resolve $clientindex to the same index the publish loop uses for
    // message i (sendMessageCount % publisherCount), so the subscriber with that index
    // receives it and pops the matching latency sample.
    vector<const Topic*> topics = makeTopicList(publisherCount, topicCount, publisherTopicTemplate);

    const auto payloadSize = static_cast<size_t>(m_scenario.m_parameters.m_payload_size.asInteger());
    if (payloadSize < sizeof(uint32_t))
    {
        throw Exception("The payload must be at least 4 bytes: the first four carry the message "
            "sequence number that pairs a delivery with its send.");
    }
    Buffer payload;
    payload.fill('#', payloadSize);

    // The per-hop phase breakdown (LatencyPhase::ServerWireIn..ClientReceive) travels as an MQTT5
    // user property, so it only carries any signal over an MQTT5 connection; on MQTT3/3.1.1 the
    // properties never reach the wire, and diff()/print() would be reading all-zero fields past
    // ClientWireOut. Gate trace creation on protocol version so MQTT3 runs (e.g. the primary
    // Mosquitto-comparable benchmarks) pay no allocation cost and report nothing misleading.
    // Off unless asked for: the latency trace is XMQ-only debugging instrumentation. It takes
    // per-hop measurements inside the server that no other broker implements, and travels as an
    // MQTT5 user property costing an allocation and extra wire bytes on every message. Leaving it
    // on for MQTT5 runs therefore charges XMQ for work its competitors never do, understating it
    // in any cross-broker comparison - and the published benchmarks are exactly that.
    //
    // To investigate XMQ's own latency breakdown, run an MQTT5 scenario (or any scenario with
    // -V 5) with XMQ_LATENCY_TRACE=1 in the environment. Nothing else needs changing; the receive
    // side already ignores messages that carry no trace.
    const auto latencyTraceEnabled =
        std::getenv("XMQ_LATENCY_TRACE") != nullptr &&
        static_cast<ProtocolVersion>(m_scenario.m_publishers.m_protocol_version.asInteger()) == ProtocolVersion::MqttV5;

    // Computed once, copied per message below: what the publishers' group declared, merged with
    // anything -D asked for.
    const auto publishProperties =
        groupProperties(m_scenario.m_publishers.m_publish_properties, m_publishProperties,
                        static_cast<ProtocolVersion>(m_scenario.m_publishers.m_protocol_version.asInteger()),
                        "publish");

    const auto qos = static_cast<Qos>(m_scenario.m_subscribers.m_qos.asInteger());

    // A global ACK window across every publisher: the loop may skip a scheduled turn while the
    // broker still has this many QoS1/2 PUBLISHes unacknowledged. Per-publisher --max-inflight
    // bounds only what one client queues locally; in Fan-In each publisher sends once a second, so
    // that per-client window never binds and an overloaded broker receives the full offered rate
    // until its own queue collapses. Applying the cap here, including during warm-up, lets the
    // broker's PUBACKs (which on HiveMQ wait for the shared-queue insert) throttle the generator.
    const bool  ackPaced = (m_autoAckWindow || m_ackWindow > 0) && qos != Qos::Qos0;
    size_t      ackWindow = m_autoAckWindow ? 1024 : m_ackWindow;
    m_currentAckWindow.store(ackPaced ? ackWindow : 0, memory_order_relaxed);
    constexpr size_t ackWindowMin = 16;
    string      autoWindowPath = to_string(ackWindow);
    shared_ptr<atomic_size_t> unackedPublishes;
    if (ackPaced)
    {
        unackedPublishes = make_shared<atomic_size_t>(0);
        for (const auto& publisher: m_publishers)
        {
            publisher->onAck([unackedPublishes](const SMessage& ack)
            {
                if (ack->isOneOf({Message::Type::PublishAck, Message::Type::PublishComplete}))
                {
                    auto current = unackedPublishes->load(memory_order_relaxed);
                    while (current > 0 &&
                           !unackedPublishes->compare_exchange_weak(current, current - 1, memory_order_relaxed))
                    {
                    }
                }
            });
        }
    }

    // A scenario that asks its clients to reconnect can outlive a broker: a chaos run takes a node
    // away under the load, and the clients on it spend the outage reconnecting. Their turn is
    // skipped while they are away - the survivor keeps carrying what it can - instead of the first
    // publish ending the whole run. Without auto-reconnect a disconnect still ends it, as it should:
    // there is nothing that would bring the client back.
    const auto publishersReconnect = !m_scenario.m_publishers.m_auto_reconnect.isNull() &&
                                     m_scenario.m_publishers.m_auto_reconnect.asBool();

    size_t   sendMessageCount = 0;
    uint64_t messageIndex = 0;
    uint32_t sequenceCounter = 0;
    size_t   ackWindowSkips = 0;
    size_t   warmupAckWindowSkips = 0;
    auto     autoNextEval = steady_clock::now() + 100ms;
    size_t   autoSlots = 0;
    size_t   autoSkips = 0;
    double   autoMinAvgLatencyUs = 0;
    bool     autoSweeping = m_autoAckWindow;
    size_t   autoSkipStrikes = 0;
    // Windows are powers of two. Once latency has risen at a window, halving and later
    // doubling straight back into it produced a 64-32-64-32 flutter across warm-up. The
    // ceiling makes that window a known-bad upper bound: seek down freely, grow only up to
    // the ceiling, and settle at the largest window that has not raised latency.
    size_t   autoWindowCeiling = m_autoAckWindow ? size_t {1024} : 0;

    // Duration-based scenarios carry no message_count to stop on: completion is only ever observed
    // on the receiving side (onMessage flips m_scenarioCompleted for the measurement window). Bound
    // the sending loop on the wall clock too, so a delivery stall - which keeps that callback from
    // ever firing - cannot spin here forever.
    const auto durationSeconds = static_cast<size_t>(m_scenario.m_parameters.m_duration_sec.asInteger());
    auto       publishStartTime = steady_clock::now();
    auto       publishDeadline = durationSeconds > 0
                                     ? std::optional{publishStartTime + seconds(durationSeconds)}
                                     : std::nullopt;

    Stopwatch stopwatch;
    stopwatch.start();

    // Progress is tracked against whichever bound the loop below actually stops on: sent message
    // count when publishMessageCount is set, elapsed milliseconds against the duration otherwise.
    // A total of 0 (neither bound set) means progress can't be shown; ProgressBar::update() is a
    // no-op in that case, so the call sites below don't need to special-case it.
    const auto progressTotal = publishMessageCount > 0
                                   ? static_cast<size_t>(publishMessageCount)
                                   : (durationSeconds > 0 ? durationSeconds * 1000 : 0);
    ProgressBar progressBar("Publishing", m_showProgress);

    // How many messages to publish between asking the progress bar anything. The bar rate-limits
    // its own redraws to one per 100ms, but it can only do that after being called, and each call
    // reads the clock: at 100k messages a second that was a hundred thousand clock reads a second
    // spent deciding not to draw, on a client that is itself the bottleneck of the heaviest
    // scenarios. The step follows the run's own size - a thousand checks over the whole run, and
    // never coarser than every thousand messages - so a four-second burst still animates while a
    // half-hour run stops paying per message.
    const auto progressStep = max<size_t>(1, min<size_t>(progressTotal / 1000, 1000));

    // Group latency samples into ~10 buckets over the expected run. Without a pace maker, the
    // publish rate is unknown, so fall back to fixed 100ms buckets; clamp to at least 1ms so
    // a tiny message count cannot produce a zero-width bucket (which would make every interval
    // key collapse to 0 and overwrite the previous one).
    auto groupInterval = microseconds(100000);
    if (m_reportInterval > microseconds(0))
    {
        // Asked for explicitly (--result-interval): the resolution then no longer depends on how
        // long the run is, which is what watching a queue build up requires.
        groupInterval = m_reportInterval;
    }
    else if (publishMessageCount > 0 && m_paceMaker)
    {
        groupInterval = max(duration_cast<microseconds>(publishMessageCount / 10 * m_paceMaker->interval()),
                            microseconds(1000));
    }
    else if (durationSeconds > 0)
    {
        groupInterval = microseconds(durationSeconds * 100000);
    }

    const auto liveLatencyCount = clientPublishLatencies.size();

    // This process's own CPU and memory, not the broker's: xmq_scn runs on the load generator and
    // cannot read the broker's /proc without asking that host, which is the polling this mode
    // exists to avoid. The broker's numbers stay in the sampler's per-scenario block.
    int64_t                  lastRunnerUsage {0};
    steady_clock::time_point lastRunnerUsageTime = steady_clock::now();

    const auto processUsage = [&]() -> pair<int, size_t>
    {
        const auto   sampledAt = steady_clock::now();
        const auto   cpuUsage = processCpuMicros();
        const auto   wallMicros = duration_cast<microseconds>(sampledAt - lastRunnerUsageTime).count();
        const auto   cpuMicros = cpuUsage - lastRunnerUsage;
        lastRunnerUsage = cpuUsage;
        lastRunnerUsageTime = sampledAt;
        const size_t residentKb = processResidentKb();
        return {wallMicros > 0 ? static_cast<int>(cpuMicros * 100 / wallMicros) : 0, residentKb};
    };

    microseconds nextWindow {0};
    size_t       emittedCount {0};
    const auto   durationLimit = durationSeconds > 0 ? seconds(durationSeconds) : microseconds(0);
    const auto emitClosedWindows = [&](const bool final)
    {
        // All workers share the same monotonic epoch. Taking each shard lock in
        // closedInterval() waits for any writer that timestamped a sample before the boundary.
        const auto elapsed = duration_cast<microseconds>(steady_clock::now() - publishStartTime);
        auto through = groupInterval * (elapsed / groupInterval - 1);
        if (final)
        {
            through = -1us;
            for (const auto& latency: clientPublishLatencies)
            {
                through = max(through, latency.closedThrough());
            }
        }

        // Messages that arrive during the delivery grace are real, but they are outside the
        // measured window: a 300-second run must not report an interval at 330 seconds. Both
        // bounds are the same ones the publish loop stops on - sent count when set, else time.
        if (publishMessageCount > 0 && emittedCount >= static_cast<size_t>(publishMessageCount))
        {
            return;
        }
        if (durationLimit > microseconds(0) && nextWindow >= durationLimit)
        {
            return;
        }

        const auto windowSeconds = duration<double>(groupInterval).count();
        for (; nextWindow <= through; nextWindow += groupInterval)
        {
            if (publishMessageCount > 0 && emittedCount >= static_cast<size_t>(publishMessageCount))
            {
                break;
            }
            if (durationLimit > microseconds(0) && nextWindow >= durationLimit)
            {
                break;
            }
            RoundTripLatency::Interval window;
            for (size_t index = 0; index < liveLatencyCount; ++index)
            {
                // Only the lookup takes a receiver's mutex. The stored window is immutable,
                // so merging and printing never hold a receive-side lock.
                if (const auto* part = clientPublishLatencies[index].closedInterval(nextWindow))
                {
                    window.m_count += part->m_count;
                    window.m_summaryLatency += part->m_summaryLatency;
                    for (const auto& [bucket, samples]: part->m_histogram)
                    {
                        window.m_histogram[bucket] += samples;
                    }
                }
            }
            // A window with a handful of deliveries is the ramp-up or the tail of the run, not a
            // second of measurement: printing it puts a percentile made of three messages next to
            // the ones made of a hundred thousand.
            if (window.m_count < 10)
            {
                continue;
            }
            emittedCount += window.m_count;
            const auto average = window.m_summaryLatency / static_cast<int64_t>(window.m_count);
            const auto rate = windowSeconds > 0 ? static_cast<size_t>(window.m_count / windowSeconds) : 0;
            const auto [cpuPercent, residentKb] = processUsage();
            COUT(format("INTERVAL time_ms={} count={} avg_us={} p90_us={} p50_us={} p95_us={} p99_us={} rate={} cpu_pct={} rss_mb={}",
                        duration_cast<milliseconds>(nextWindow).count(),
                        window.m_count,
                        average.count(),
                        RoundTripLatency::intervalPercentile(window.m_histogram, 90).count(),
                        RoundTripLatency::intervalPercentile(window.m_histogram, 50).count(),
                        RoundTripLatency::intervalPercentile(window.m_histogram, 95).count(),
                        RoundTripLatency::intervalPercentile(window.m_histogram, 99).count(),
                        rate,
                        cpuPercent,
                        residentKb / 1024)
                 << endl);
            {
                IntervalData data;
                data.time_ms = duration_cast<milliseconds>(nextWindow);
                data.count = window.m_count;
                data.avg_us = average;
                data.p50_us = RoundTripLatency::intervalPercentile(window.m_histogram, 50);
                data.p90_us = RoundTripLatency::intervalPercentile(window.m_histogram, 90);
                data.p95_us = RoundTripLatency::intervalPercentile(window.m_histogram, 95);
                data.p99_us = RoundTripLatency::intervalPercentile(window.m_histogram, 99);
                data.rate = rate;
                data.cpu_pct = cpuPercent;
                data.rss_mb = residentKb / 1024;
                data.measured = true;
                if (m_intervalCallback)
                {
                    m_intervalCallback(data);
                }
            }
        }
    };

    struct LiveReporter
    {
        mutex              mutex_;
        condition_variable wake;
        bool               stopped {false};
        exception_ptr      failure;
        std::thread        worker;

        void stopAndJoin()
        {
            if (worker.joinable())
            {
                {
                    const scoped_lock lock(mutex_);
                    stopped = true;
                }
                wake.notify_one();
                worker.join();
            }
        }

        ~LiveReporter() { stopAndJoin(); }
    } reporter;

    const auto* slowBucketsOption = std::getenv("XMQ_SCN_SLOW_BUCKETS");
    const bool slowBucketsEnabled = slowBucketsOption && string_view(slowBucketsOption) == "1";
    bool       measurementStarted = false;
    const auto beginMeasurement = [&]
    {
        measurementStarted = true;
        m_measuring = true;
        publishStartTime = steady_clock::now();
        publishDeadline = durationSeconds > 0
                              ? std::optional{publishStartTime + seconds(durationSeconds)}
                              : std::nullopt;
        m_measurementEndNs = durationSeconds > 0
                                 ? (publishStartTime + seconds(durationSeconds)).time_since_epoch().count()
                                 : 0;
        for (auto& clientPublishLatency: clientPublishLatencies)
        {
            clientPublishLatency.slowBucketsEnabled(slowBucketsEnabled);
            clientPublishLatency.start(groupInterval, publishStartTime);
        }

        // The first reported window covers the first window only, not the ramp before it.
        lastRunnerUsage = processCpuMicros();
        lastRunnerUsageTime = publishStartTime;
        m_receivedMessageCount = 0;
        m_scenarioCompleted = false;
        if (m_paceMaker)
        {
            m_paceMaker->resetReBases();
        }
        sendCadence.clear();
        stopwatch.start();
        COUT("MEASUREMENT-START duration_seconds=" << durationSeconds);
        if (m_runnerOutput && liveLatencyCount && groupInterval > 0us)
        {
            const auto firstWindowEnd = publishStartTime + groupInterval;
            reporter.worker = std::thread([&, firstWindowEnd]
            {
                try
                {
                    unique_lock lock(reporter.mutex_);
                    reporter.wake.wait_until(lock, firstWindowEnd, [&] { return reporter.stopped; });
                    while (!reporter.stopped)
                    {
                        lock.unlock();
                        emitClosedWindows(false);
                        lock.lock();
                        reporter.wake.wait_for(lock, 100ms, [&] { return reporter.stopped; });
                    }
                }
                catch (...)
                {
                    reporter.failure = current_exception();
                }
            });
        }
    };

    auto warmupDeadline = m_warmup > seconds(0) ? std::optional{steady_clock::now() + m_warmup} : std::nullopt;
    m_warmingUp = warmupDeadline.has_value();
    if (!m_warmingUp.load())
    {
        beginMeasurement();
    }

    // What the coordinated-omission correction added, so the report can say the figures include
    // it rather than leaving a reader to guess.
    size_t       behindSlots {0};
    microseconds behindMax {0};
    microseconds slotLate {0};

    exception_ptr publishFailure;
    try
    {
        while (true)
        {
            if (m_stopRequested.load())
            {
                break;
            }
            const auto now = steady_clock::now();
            slotLate = microseconds(0);

            // Sampled from the timestamp the loop already took, so the measurement costs a branch
            // and a bucket increment and no clock of its own. beginMeasurement() clears it, so a
            // warm-up's cadence does not mix into the measured run's.
            if (measureCadence)
            {
                sendCadence.record(now);
            }

            if (m_warmingUp.load() && warmupDeadline && now >= *warmupDeadline)
            {
                m_warmingUp = false;
                warmupDeadline.reset();
                beginMeasurement();
            }

            if (ackPaced && m_autoAckWindow && m_warmingUp.load())
            {
                if (now >= autoNextEval)
                {
                    const auto latencyCount = m_autoLatencyCount->exchange(0, memory_order_relaxed);
                    const auto latencySum = m_autoLatencySumUs->exchange(0, memory_order_relaxed);
                    const auto avgLatency = latencyCount > 0
                                                ? static_cast<double>(latencySum) / static_cast<double>(latencyCount)
                                                : 0.0;
                    if (latencyCount > 0)
                    {
                        if (autoMinAvgLatencyUs == 0 || avgLatency < autoMinAvgLatencyUs)
                        {
                            autoMinAvgLatencyUs = avgLatency;
                        }
                    }
                    const bool latencyRose = latencyCount > 0 && autoMinAvgLatencyUs > 0 &&
                                             avgLatency > autoMinAvgLatencyUs * 3.0 &&
                                             avgLatency > autoMinAvgLatencyUs + 1000.0;
                    const bool skippedTooMuch = autoSlots > 0 && autoSkips * 100 > autoSlots * 5;
                    const auto recordStep = [&](const size_t next, const char* note)
                    {
                        autoWindowPath += "->" + to_string(next) + "@" +
                                          to_string(duration_cast<milliseconds>(now - publishStartTime).count()) + "ms" +
                                          "(skip=" + to_string(autoSkips) + "/" + to_string(autoSlots) +
                                          ",avg=" + to_string(static_cast<int64_t>(avgLatency)) + "us" + note + ")";
                        ackWindow = next;
                        m_currentAckWindow.store(ackWindow, memory_order_relaxed);
                    };
                    if (autoSweeping)
                    {
                        // First 700ms of warm-up: try the published candidate ladder from 1024
                        // down to 16, briefly, so a slow broker is never given a high window long
                        // enough to build an irrecoverable shared-queue backlog.
                        const auto next = max(ackWindowMin, ackWindow / 2);
                        if (next < ackWindow)
                        {
                            recordStep(next, "");
                        }
                        if (ackWindow == ackWindowMin)
                        {
                            autoSweeping = false;
                        }
                    }
                    else if (latencyRose)
                    {
                        // Delivery latency rising above twice the best interval seen is the queue
                        // building up: go back down, and do not grow back into the window that
                        // raised it.
                        const auto next = max(ackWindowMin, ackWindow / 2);
                        if (next < ackWindow)
                        {
                            recordStep(next, ",latency");
                            autoWindowCeiling = min(autoWindowCeiling, next);
                        }
                        autoSkipStrikes = 0;
                    }
                    else if (skippedTooMuch)
                    {
                        // More than 5% of slots left unused while latency is flat means the window
                        // itself is the limit (a faster broker/connection): let it grow after two
                        // consecutive intervals rather than making a full test wait through a
                        // low window for several warm-up steps. Growth stops at the ceiling so a
                        // window that already raised latency is not retried in a loop.
                        if (ackWindow < autoWindowCeiling && ++autoSkipStrikes >= 2)
                        {
                            const auto next = min(autoWindowCeiling, ackWindow * 2);
                            if (next > ackWindow)
                            {
                                recordStep(next, ",up");
                            }
                            autoSkipStrikes = 0;
                        }
                        else if (ackWindow >= autoWindowCeiling)
                        {
                            autoSkipStrikes = 0;
                        }
                    }
                    else
                    {
                        autoSkipStrikes = 0;
                    }
                    autoSlots = 0;
                    autoSkips = 0;
                    autoNextEval = now + 100ms;
                }
                ++autoSlots;
            }

            if (!m_warmingUp.load())
            {
                if ((publishMessageCount && sendMessageCount == static_cast<size_t>(publishMessageCount)) ||
                    m_scenarioCompleted.load() || m_stopRequested.load())
                {
                    break;
                }

                if (publishDeadline && now > *publishDeadline)
                {
                    break;
                }
            }

            const auto  publisherIndex = messageIndex % publisherCount;
            const auto  publisher = m_publishers[publisherIndex];
            const auto* topic = topics[messageIndex % topicCount];
            ++messageIndex;

            // Nothing from a client the broker never answered, nor to one: its turn is skipped, and
            // the pace stays that of the others.
            if (!m_unanswered.empty() &&
                (!answered(publisher) ||
                 (testType == Type::PointToPoint && static_cast<size_t>(publisherIndex) < m_subscribers.size() &&
                  !answered(m_subscribers[publisherIndex]))))
            {
                if (!m_warmingUp.load())
                {
                    ++sendMessageCount;
                }
                continue;
            }

            if (m_paceMaker)
            {
                m_paceMaker->next(&slotLate);

                // Coordinated omission: the schedule hands out a slot whether or not the generator
                // was there to use it. A message sent late is measured from its slot below, not
                // from the moment it went out, so the wait a client keeping the rate would have
                // seen is part of its latency instead of disappearing.
                const auto slot = duration_cast<microseconds>(m_paceMaker->interval());
                if (!m_warmingUp.load() && slot.count() > 0 && slotLate > slot)
                {
                    ++behindSlots;
                    behindMax = max(behindMax, slotLate);
                }
            }

            // A reconnecting client is not there to publish: its turn goes by at the pace the others
            // keep, rather than the loop spinning through every turn of the outage, and the next client
            // takes the next message.
            if (publishersReconnect && !publisher->isConnected())
            {
                if (!m_warmingUp.load())
                {
                    ++sendMessageCount;
                }
                continue;
            }

            if (ackPaced && unackedPublishes->load(memory_order_relaxed) >= ackWindow)
            {
                // The slot was already paced by PaceMaker: leave it unused, keeping the round-robin
                // order intact, rather than queueing more work for a broker that is not keeping up.
                if (m_warmingUp.load())
                {
                    ++warmupAckWindowSkips;
                    ++autoSkips;
                }
                else
                {
                    ++ackWindowSkips;
                }
                continue;
            }

            const auto sequence = sequenceCounter++ | (m_warmingUp.load() ? warmupSequenceBit : 0);

            if (!m_warmingUp.load() || m_autoAckWindow)
            {
                switch (testType)
                {
                        using enum Type;
                    case FanIn:
                        // Shared subscription: each message is delivered to exactly one subscriber,
                        // so record the send once in the shared latency object.
                        m_publishPairing->sent(sequence, 1, {}, steady_clock::now() - slotLate);
                        break;
                    case FanOut:
                        m_publishPairing->sent(sequence, m_subscribers.size(), {}, steady_clock::now() - slotLate);
                        break;
                    case PointToPoint:
                        m_publishPairing->sent(sequence, 1, publisherIndex, steady_clock::now() - slotLate);
                        break;
                    default:
                        throw Exception("Unknown test type");
                }
            }

            // MqttClient::publish copies the payload into its owned PUBLISH before enqueueing it.
            writeMessageSequence(payload, sequence);

            if (ackPaced)
            {
                unackedPublishes->fetch_add(1, memory_order_relaxed);
            }
            try
            {
                const bool traceThisMessage = latencyTraceEnabled &&
                    (!slowTraceEnabled() || ((sequence & warmupSequenceBit) == 0 &&
                                             (uint32_t(sequence * 0x9e3779b9u) >> 25) == 0));
                if (traceThisMessage || publishProperties)
                {
                    // A fresh properties object per message, not one reused across the loop: MqttClient's
                    // publish() stores the shared_ptr as-is (Message::setProperties() is an alias, not a
                    // copy), so a shared instance here would let every in-flight message's send thread
                    // mutate the same LatencyTrace concurrently. Whatever "-D publish ..." asked for is
                    // copied into that fresh object, which is also what a real client would pay.
                    auto messageProperties = publishProperties
                                                 ? make_shared<MessageProperties>(*publishProperties)
                                                 : make_shared<MessageProperties>();
                    if (traceThisMessage)
                    {
                        messageProperties->getLatencyTrace(true)->snap(LatencyPhase::ClientSend);
                    }
                    publisher->publish(topic, payload, qos, messageProperties);
                }
                else
                {
                    publisher->publish(topic, payload, qos);
                }
            }
            catch (const exception& e)
            {
                if (ackPaced)
                {
                    auto current = unackedPublishes->load(memory_order_relaxed);
                    while (current > 0 &&
                           !unackedPublishes->compare_exchange_weak(current, current - 1, memory_order_relaxed))
                    {
                    }
                }
                if (!m_warmingUp.load())
                {
                    m_publishPairing->cancel(sequence);
                }
                // The connection can go between the check above and the send: a node taken away under the
                // load is exactly that race. The client is reconnecting, so the message is lost, not the
                // run; any other error, and a client that cannot come back, still ends it.
                if (!publishersReconnect || !string_view(e.what()).starts_with("Not connected"))
                {
                    throw;
                }
            }
            if (!m_warmingUp.load())
            {
                ++sendMessageCount;
            }

            if (m_showProgress && static_cast<size_t>(sendMessageCount) % progressStep == 0)
            {
                const auto progressCurrent = publishMessageCount > 0
                                                 ? static_cast<size_t>(sendMessageCount)
                                                 : static_cast<size_t>(duration_cast<milliseconds>(steady_clock::now() - publishStartTime).count());
                progressBar.update(progressCurrent, progressTotal);
            }
        }
    }
    catch (...) { publishFailure = current_exception(); }

    m_warmingUp = false;

    if (publishFailure)
    {
        m_scenarioCompleted = true;
        if (!measurementStarted) rethrow_exception(publishFailure);
        // Stop and drain callbacks before combining the partial histogram. Do not count the
        // disconnect/cleanup grace as more measurement, or turn the failed run into success.
        for (const auto& subscriber: m_subscribers) subscriber->onMessage({});
        const auto elapsedMs = duration_cast<milliseconds>(steady_clock::now() - publishStartTime).count();
        COUT("MEASUREMENT-PARTIAL elapsed_ms=" << elapsedMs
            << " target_duration_seconds=" << durationSeconds << " sent=" << sendMessageCount);
        const auto current = publishMessageCount > 0 ? sendMessageCount : static_cast<size_t>(elapsedMs);
        progressBar.update(current, progressTotal);
        progressBar.finish();
    }
    else if (!m_stopRequested.load())
    {
        // Never block indefinitely waiting for the receiving side to signal completion. If delivery stalls
        // (or a duration-based run publishes its whole window without a message arriving past testEndTime),
        // fall back to a bounded grace period so the test returns and reports what it received instead of
        // hanging. A duration-based run has already spent its window publishing, so its grace is short.
        // A stopped run has nothing left to wait for: the caller asked to stop, and the delivery grace
        // was 5-30 seconds of the screen still saying "running".
        const auto deliveryGrace = publishDeadline ? seconds(5) : seconds(30);
        m_allMessagesReceived.wait_for(deliveryGrace);

        progressBar.update(progressTotal, progressTotal);
        progressBar.finish();
    }
    else
    {
        progressBar.finish();
    }

    stopwatch.stop();
    const auto measurementStoppedAt = steady_clock::now();
    m_scenarioCompleted = true;
    for (const auto& subscriber: m_subscribers)
    {
        subscriber->onMessage({});
    }
    reporter.stopAndJoin();
    for (auto& clientPublishLatency: clientPublishLatencies)
    {
        clientPublishLatency.stop();
    }

    // Include the last partial window after receiving and the reporter have stopped.
    if (m_runnerOutput && measurementStarted && liveLatencyCount && groupInterval > 0us && !reporter.failure)
    {
        emitClosedWindows(true);
    }

    auto summaryPublishLatency = RoundTripLatency::combine(clientPublishLatencies);

    // The same figures the table below reports, kept for whoever writes the record.
    m_runSummary = summaryPublishLatency.totals();

    summaryPublishLatency.print(scenarioTitle + (publishFailure ? " [PARTIAL]" : ""));

    if (publishersReconnect || !m_scenario.m_subscribers.m_auto_reconnect.isNull() ||
        m_publisherReconnects.load() != 0 || m_subscriberReconnects.load() != 0)
    {
        // A run that needed reconnects still finished, but it did not run undisturbed: say so in
        // the log and in the record, where 0/0 is as meaningful as a large number.
        COUT("Reconnects: publishers=" << m_publisherReconnects.load()
                                       << " subscribers=" << m_subscriberReconnects.load());
    }

    if (slowBucketsEnabled && measurementStarted)
    {
        vector<uint64_t> totals;
        for (const auto& latency: clientPublishLatencies)
        {
            const auto& buckets = latency.slowBuckets();
            totals.resize(max(totals.size(), buckets.size()));
            for (size_t index = 0; index < buckets.size(); ++index)
            {
                totals[index] += buckets[index];
            }
        }
        const auto measuredMs = ceil<milliseconds>(measurementStoppedAt - publishStartTime).count();
        const auto limitMs = durationSeconds > 0
                                 ? min(measuredMs, static_cast<decltype(measuredMs)>(durationSeconds * 1000))
                                 : measuredMs;
        COUT(format("SLOW-BUCKETS threshold_us=3000 width_ms=100 report_interval_ms={}",
                    duration_cast<milliseconds>(groupInterval).count()));
        for (size_t index = 0; index * 100 < static_cast<size_t>(limitMs); ++index)
        {
            COUT(format("SLOW-BUCKET time_ms={} count={}", index * 100,
                        index < totals.size() ? totals[index] : 0));
        }
    }

    if (behindSlots != 0)
    {
        const auto slotUs = m_paceMaker
                                ? duration_cast<microseconds>(m_paceMaker->interval()).count()
                                : static_cast<int64_t>(0);
        COUT("Coordinated omission: " << behindSlots << " of " << sendMessageCount
                                      << " send(s) left their slot unused (slot " << slotUs
                                      << "us), longest " << behindMax.count()
                                      << "us; their latencies are measured from the slot, not the send");
    }

    if (m_paceMaker)
    {
        COUT("PaceMaker re-bases: " << m_paceMaker->reBases()
            << ", catch-up debt: " << m_paceMaker->catchUpDebt().count()
            << "us (the generator fell behind and caught up at a capped rate)");
    }

    if (m_autoAckWindow)
    {
        COUT("ACK window: auto -> " << ackWindow << " pending PUBACK(s), path " << autoWindowPath
            << ", warm-up skipped slots: " << warmupAckWindowSkips
            << ", skipped slots: " << ackWindowSkips);
    }
    else if (m_ackWindow > 0)
    {
        COUT("ACK window: " << m_ackWindow << " pending PUBACK(s), skipped slots: " << ackWindowSkips);
    }

    if (measureCadence)
    {
        sendCadence.print();
    }

    if (latencyTraceEnabled)
    {
        m_latencyTraceTotal.print(scenarioTitle);
        if (slowTraceEnabled())
        {
            printSlowTraces();
        }
    }
    if (publishFailure) rethrow_exception(publishFailure);
    if (reporter.failure) rethrow_exception(reporter.failure);

}
