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
#include "ScenarioTests.h"
#include "scenario/ConnectProgress.h"

#include <chrono>
#include <cstdlib>
#include <optional>
#include <regex>

using namespace std;
using namespace sptk;
using namespace xmq;
using namespace filesystem;

XMQ_ScenarioTests::ScenarioMap XMQ_ScenarioTests::m_basicTestScenarios;
XMQ_ScenarioTests::ScenarioMap XMQ_ScenarioTests::m_encryptedTestScenarios;

namespace {

// MSVC has no setenv()/unsetenv(); _putenv_s() removes a variable when given an empty string.
#ifdef _WIN32
void setScenarioTestEnvironmentVariable(const string& name, const string& value)
{
    _putenv_s(name.c_str(), value.c_str());
}

void removeScenarioTestEnvironmentVariable(const string& name)
{
    _putenv_s(name.c_str(), "");
}
#else
void setScenarioTestEnvironmentVariable(const string& name, const string& value)
{
    ::setenv(name.c_str(), value.c_str(), 1);
}

void removeScenarioTestEnvironmentVariable(const string& name)
{
    ::unsetenv(name.c_str());
}
#endif

// The shipped scenarios name broker variables (${BROKER_HOST}, ${PUBLISHER_ID_PREFIX}, ...).
// Unit tests load them expecting the defaults written in the files, not the developer's
// environment or ~/.config/xmq/xmq_runner/xmq_scn.settings: a BROKER_PORT set for a real broker would
// otherwise redirect the test clients away from the test listener.
class ScenarioEnvironmentIsolation final
{
public:
    ScenarioEnvironmentIsolation()
    {
        static const char* names[] = {
            "BROKER_HOST", "BROKER_PORT", "BROKER_USERNAME", "BROKER_PASSWORD",
            "BRIDGE_BROKER_HOST", "BRIDGE_BROKER_PORT", "BRIDGE_BROKER_USERNAME", "BRIDGE_BROKER_PASSWORD",
            "PUBLISHER_ID_PREFIX", "SUBSCRIBER_ID_PREFIX", "CLIENT_ID_PREFIX",
            "PRIMARY_BROKER", "PRIMARY_BROKER_TLS", "PROTOCOL_VERSION", "CONNECTION_RATE", "MAX_DURATION_SEC",
            "PAYLOAD_SIZE", "PERSISTENCE_DB_URI", "XDG_CONFIG_HOME",
        };
        for (const char* name: names)
        {
            optional<string> saved;
            if (const char* value = getenv(name); value != nullptr)
            {
                saved = value;
            }
            m_saved.emplace_back(name, saved);
            removeScenarioTestEnvironmentVariable(name);
        }
        const auto unique = to_string(chrono::steady_clock::now().time_since_epoch().count());
        const auto isolatedConfig = std::filesystem::temp_directory_path() / ("xmq_scenario_tests_no_config_" + unique);
        setScenarioTestEnvironmentVariable("XDG_CONFIG_HOME", isolatedConfig.string());
    }

    ~ScenarioEnvironmentIsolation()
    {
        for (const auto& [name, saved]: m_saved)
        {
            if (saved.has_value())
            {
                setScenarioTestEnvironmentVariable(name, *saved);
            }
            else
            {
                removeScenarioTestEnvironmentVariable(name);
            }
        }
    }

    ScenarioEnvironmentIsolation(const ScenarioEnvironmentIsolation&) = delete;
    ScenarioEnvironmentIsolation& operator=(const ScenarioEnvironmentIsolation&) = delete;

private:
    vector<pair<string, optional<string>>> m_saved;
};

void loadIsolatedScenario(ScenarioEngine& engine, const path& file)
{
    const ScenarioEnvironmentIsolation isolation;
    engine.load(file);
}

} // namespace

TEST(PublishPairingTests, fanoutSharesTimestampAndRejectsDuplicateDeliveries)
{
    PublishPairing pairing;
    pairing.sent(1, 65);
    const auto first = pairing.received(1, 64);
    ASSERT_TRUE(first);
    EXPECT_FALSE(pairing.received(1, 64));
    for (size_t subscriber = 0; subscriber < 64; ++subscriber)
    {
        EXPECT_EQ(first, pairing.received(1, subscriber));
    }
    EXPECT_FALSE(pairing.received(1, 0));
}

TEST(PublishPairingTests, boundedTableEvictsOldestUnmatched)
{
    PublishPairing pairing;
    constexpr uint32_t stride = 64; // all sequences map to shard 0
    for (size_t i = 0; i <= PublishPairing::maxEntriesPerShard; ++i)
    {
        pairing.sent(static_cast<uint32_t>(i * stride), 1);
    }

    EXPECT_FALSE(pairing.received(0, 0));
    EXPECT_TRUE(pairing.received(static_cast<uint32_t>(PublishPairing::maxEntriesPerShard * stride), 0));
    // The entry is erased from both the map and its eviction order when delivered.
    EXPECT_FALSE(pairing.received(static_cast<uint32_t>(PublishPairing::maxEntriesPerShard * stride), 0));
}

TEST(PublishPairingTests, singleDeliveryChecksDestinationAndCancellation)
{
    PublishPairing pairing;
    pairing.sent(1, 1, 5);
    pairing.sent(2, 1);
    pairing.cancel(2);
    EXPECT_FALSE(pairing.received(1, 4));
    EXPECT_TRUE(pairing.received(1, 5));
    EXPECT_FALSE(pairing.received(1, 5));
    EXPECT_FALSE(pairing.received(2, 5));
}

TEST(RoundTripLatencyTests, percentilesComeFromTheSamplesNotTheIntervalMeans)
{
    RoundTripLatency latency;
    latency.start(1s);
    for (int64_t microseconds = 100; microseconds <= 10000; microseconds += 100)
    {
        latency.add(std::chrono::microseconds(microseconds));
    }

    // Buckets are a small fraction of a power of two, so the answer is the bucket's upper edge:
    // the point is that it follows the samples, not that it is exact to the microsecond.
    const auto p50 = latency.percentile(50).count();
    const auto p99 = latency.percentile(99).count();
    EXPECT_GE(p50, 5000);
    EXPECT_LE(p50, 5100);
    EXPECT_GE(p99, 9900);
    EXPECT_LE(p99, 10100);
}

TEST(RoundTripLatencyTests, percentilesOfNoSamplesAreZero)
{
    RoundTripLatency latency;
    latency.start(1s);
    EXPECT_EQ(latency.percentile(99).count(), 0);
}

TEST(RoundTripLatencyTests, reportCountsOnlyWindowsOfTenAndDropsTheLastPartialOne)
{
    RoundTripLatency latency;
    latency.start(1s);
    // Five: a window cut short, so neither a row nor part of the totals.
    for (int i = 0; i < 5; ++i)
    {
        latency.add(100us);
    }
    latency.storeCurrentInterval();
    // Ten: a measured second, and the only one the totals are taken from.
    for (int i = 0; i < 10; ++i)
    {
        latency.add(200us);
    }
    latency.storeCurrentInterval();
    // Ten more in the window the run ends in: still partial, so still left out even though its
    // count is enough - the report never shows the window the run stopped in.
    for (int i = 0; i < 10; ++i)
    {
        latency.add(1000us);
    }
    latency.stop();

    testing::internal::CaptureStdout();
    latency.print("report");
    const auto output = testing::internal::GetCapturedStdout();
    EXPECT_TRUE(regex_search(output, regex("Interval +Count +Latency +Rate/s +p50 +p90 +p95 +p99")));
    EXPECT_EQ(output.find("\n0ms "), string::npos);
    EXPECT_EQ(output.find("\n2000ms "), string::npos);
    // The unit spelling is the standard library's: libstdc++ formats a chrono duration as "us",
    // libc++ and MSVC as "µs" (U+00B5). Either is correct output; the figures are what matter.
    EXPECT_TRUE(regex_search(output, regex("\n1000ms +10 +200(?:us|\xC2\xB5s) +10 ")));
    EXPECT_TRUE(regex_search(output, regex("\nTotal +10[ \t]*\n")));
    EXPECT_TRUE(regex_search(output, regex("\nAverage +200(?:us|\xC2\xB5s) +5 ")));
    EXPECT_TRUE(regex_search(output, regex("\np50 +201(?:us|\xC2\xB5s)\n")));
    EXPECT_TRUE(regex_search(output, regex("\nmax +201(?:us|\xC2\xB5s)\n")));
}

TEST(RoundTripLatencyTests, directDeliveryKeepsTheLastWindowWithoutCountingTwice)
{
    RoundTripLatency latency;
    const auto start = RoundTripLatency::Clock::now();
    latency.start(1h, start);
    latency.recordDelivery(start);
    latency.recordDelivery({});
    latency.stop();

    EXPECT_EQ(latency.closedThrough(), 0us);
    const auto* window = latency.closedInterval(0us);
    ASSERT_NE(window, nullptr);
    EXPECT_EQ(window->m_count, 1u);
    EXPECT_EQ(latency.unmatchedReceived(), 1u);
}

TEST(RoundTripLatencyTests, closedWindowsRemainStableAndEmptyWindowsAdvanceTheWatermark)
{
    RoundTripLatency latency;
    latency.start(1s);
    EXPECT_EQ(latency.closedThrough(), -1us);
    EXPECT_EQ(latency.closedInterval(0us), nullptr);

    latency.add(250us);
    latency.stop();
    EXPECT_EQ(latency.closedThrough(), 0us);
    const auto* first = latency.closedInterval(0us);
    ASSERT_NE(first, nullptr);

    latency.storeCurrentInterval();
    EXPECT_EQ(latency.closedThrough(), 1s);
    EXPECT_EQ(latency.closedInterval(1s), nullptr);
    latency.add(500us);
    latency.storeCurrentInterval();
    EXPECT_EQ(latency.closedThrough(), 2s);
    ASSERT_NE(latency.closedInterval(2s), nullptr);
    EXPECT_EQ(latency.closedInterval(0us), first);
    EXPECT_EQ(first->m_count, 1u);
    EXPECT_EQ(first->m_summaryLatency, 250us);
}

TEST(RoundTripLatencyTests, combiningHistogramsPreservesSampleWeights)
{
    vector<RoundTripLatency> latencies(2);
    for (auto& latency: latencies)
    {
        latency.start(1s);
    }
    for (int i = 0; i < 1000; ++i)
    {
        latencies[0].add(100us);
        latencies[1].add(200us);
    }
    latencies[0].add(20ms);
    latencies[1].add(30ms);
    for (auto& latency: latencies)
    {
        latency.stop();
    }

    const auto combined = RoundTripLatency::combine(latencies);
    EXPECT_GE(combined.percentile(99), 200us);
    EXPECT_LE(combined.percentile(99), 204us);
    EXPECT_GE(combined.percentile(100), 30ms);
    EXPECT_EQ(combined.averageLatency(), 174us);

    RoundTripLatency::HistogramCounts counts;
    RoundTripLatency::countHistogram(counts, 10, uint64_t(1) << 32);
    RoundTripLatency::countHistogram(counts, 10, 7);
    EXPECT_EQ(counts.m_counts[10], (uint64_t(1) << 32) + 7);
    EXPECT_EQ(counts.m_touched.size(), 1);
}

TEST(RoundTripLatencyTests, sequencesPairOutOfOrderAndLostMessagesDoNotShiftTheRest)
{
    RoundTripLatency latency;
    latency.start(1s);

    // The expected latencies are measured here rather than assumed from the sleeps below: a
    // virtual machine stretches a 10 ms sleep into fifty often enough, and a fixed ceiling turned
    // that into a failure of nothing on the FreeBSD farm. What the test is about is which send a
    // delivery is paired with, and that does not change when the sleeps do.
    const auto sentOne = RoundTripLatency::Clock::now();
    latency.sent(1);
    this_thread::sleep_for(10ms);
    const auto sentTwo = RoundTripLatency::Clock::now();
    latency.sent(2);
    this_thread::sleep_for(10ms);
    latency.sent(3);

    // Two arrives before one: FIFO pairing would give it one's send time.
    const auto receivedAt = RoundTripLatency::Clock::now();
    latency.received(2);
    latency.received(1);
    // Three is lost.
    latency.cancel(3);

    latency.stop();

    EXPECT_EQ(latency.unmatchedReceived(), 0);

    // One waited from its own send, two from a sleep later. Arrival order would swap those two,
    // and the loss of three would shift everything after it in a FIFO pairing.
    const auto oneWaited = std::chrono::duration_cast<std::chrono::microseconds>(receivedAt - sentOne);
    const auto twoWaited = std::chrono::duration_cast<std::chrono::microseconds>(receivedAt - sentTwo);
    const auto expected = (oneWaited + twoWaited) / 2;

    const auto average = latency.averageLatency();
    // Two milliseconds of slack: enough for the microseconds between this timestamp and the
    // clock reading inside received(), and nothing else. A FIFO pairing would have to land
    // within it by accident.
    EXPECT_NEAR(static_cast<double>(average.count()), static_cast<double>(expected.count()), 2000.0);
    EXPECT_GT(average, twoWaited);
}

TEST(RoundTripLatencyTests, aDeliveryWithoutASendIsUnmatched)
{
    RoundTripLatency latency;
    latency.start(1s);
    latency.received(42);
    EXPECT_EQ(latency.unmatchedReceived(), 1);
    EXPECT_EQ(latency.count(), 0);
}

void XMQ_ScenarioTests::loadScenarioGroup(const path& scenarioDirectory, map<ScenarioEngine::Type, shared_ptr<ScenarioEngine>>& scenarios)
{
    for (auto const& dir_entry: directory_iterator{scenarioDirectory})
    {
        try
        {
            if (dir_entry.path().extension() == ".scn")
            {
                const auto testScenario = make_shared<ScenarioEngine>();
                loadIsolatedScenario(*testScenario, dir_entry.path());
                auto scenario = ScenarioEngine::typeFromString(testScenario->type());
                scenarios[scenario] = testScenario;
            }
        }
        catch (const exception& e)
        {
            CERR("Can't load scenario " << dir_entry.path().string() << ": " << e.what());
        }
    }
}

void XMQ_ScenarioTests::loadScenarios()
{
    // XMQ_TEST_SCENARIO_DIRECTORY is the source directory, passed in by test/CMakeLists.txt. The
    // path is absolute on purpose: a relative one is resolved against the current directory, and
    // the suite is started from a different one on Windows than on the other platforms.
    const path basicScenarios = path(XMQ_TEST_SCENARIO_DIRECTORY) / "Basic";
    // generic_string(), not string(): CMake hands the directory over with forward slashes, and
    // appending "Basic" adds a native separator, so on Windows the printed path would mix the two.
    COUT("Loading scenarios from " << basicScenarios.generic_string() << ".");
    if (m_basicTestScenarios.empty())
    {
        loadScenarioGroup(basicScenarios, m_basicTestScenarios);
    }

    // The same scenarios again, for the encrypted listener. Loaded rather than copied so the
    // plain engines stay exactly as the files describe them, and so a TLS run that leaves a
    // client group behind cannot disturb the plain one.
    if (m_encryptedTestScenarios.empty())
    {
        loadScenarioGroup(basicScenarios, m_encryptedTestScenarios);
        for (const auto& [type, engine]: m_encryptedTestScenarios)
        {
            engine->scenario().m_server.m_port = TestSslPortNumber;
            // Empty keys still mean "encrypt": the listener asks for no client certificate.
            engine->sslKeys(std::make_shared<sptk::SSLKeys>());
        }
    }
}

shared_ptr<ScenarioEngine> XMQ_ScenarioTests::getScenario(const ScenarioEngine::Type scenario)
{
    const auto it = m_basicTestScenarios.find(scenario);
    if (it == m_basicTestScenarios.end())
    {
        throw Exception(format("Scenario {} not found", ScenarioEngine::typeToString(scenario)));
    }
    return it->second;
}

shared_ptr<ScenarioEngine> XMQ_ScenarioTests::getEncryptedScenario(const ScenarioEngine::Type scenario)
{
    const auto it = m_encryptedTestScenarios.find(scenario);
    if (it == m_encryptedTestScenarios.end())
    {
        throw Exception(format("Scenario {} not found", ScenarioEngine::typeToString(scenario)));
    }
    return it->second;
}

TEST_F(XMQ_ScenarioTests, BasicConnectionsScenario)
{
    try
    {
        const auto scenario = getScenario(ScenarioEngine::Type::Connections);

        vector<RoundTripLatency> clientPublishLatencies;
        scenario->connectClients(clientPublishLatencies, scenario->name());
        scenario->disconnectClients();
    }
    catch (const Exception& e)
    {
        FAIL() << e.what();
    }
}

TEST_F(XMQ_ScenarioTests, BasicSubscriptionsScenario)
{
    try
    {
        const auto scenario = getScenario(ScenarioEngine::Type::Subscriptions);

        vector<RoundTripLatency> clientPublishLatencies;
        scenario->connectClients(clientPublishLatencies, scenario->name());
        scenario->disconnectClients();
    }
    catch (const Exception& e)
    {
        FAIL() << e.what();
    }
}

TEST_F(XMQ_ScenarioTests, BasicFanInScenario)
{
    try
    {
        const auto scenario = getScenario(ScenarioEngine::Type::FanIn);

        vector<RoundTripLatency> clientPublishLatencies;
        scenario->connectClients(clientPublishLatencies, scenario->name());
        scenario->publish(clientPublishLatencies, scenario->name());
        scenario->disconnectClients();
    }
    catch (const Exception& e)
    {
        FAIL() << e.what();
    }
}

/**
 * Verify that Fan-In resolves publisher topic placeholders separately for each publisher.
 * Create three publishers and one shared subscriber, plus an independent wildcard observer.
 * Send six QoS1 messages and check that the observer receives all three indexed topic names.
 * The old single-topic send loop delivered every message to index zero and fails this check.
 */
TEST_F(XMQ_ScenarioTests, FanInPublishesToEachPublisherTopic)
{
    ScenarioEngine engine;
    loadIsolatedScenario(engine, path(XMQ_TEST_SCENARIO_DIRECTORY) / "Basic" / "Fan-In-1K-5-1K-1K.scn");
    auto&      scenario = engine.scenario();
    const auto [publisherId, observerId, topicRoot] = makeTestNames();
    scenario.m_publishers.m_client_count = 3;
    scenario.m_publishers.m_id_prefix = publisherId;
    scenario.m_publishers.m_topics = topicRoot + "/$clientindex";
    scenario.m_subscribers.m_client_count = 1;
    scenario.m_subscribers.m_topics = "$share/fanin-topic-test/" + topicRoot + "/#";
    scenario.m_parameters.m_duration_sec = 0;
    scenario.m_parameters.m_message_count = 6;
    scenario.m_parameters.m_publish_rate = 10;

    mutex              receivedMutex;
    set<string>        receivedTopics;
    size_t             receivedCount = 0;
    Semaphore          allReceived;
    client::MqttClient observer;
    observer.onMessage([&](const SPublishMessage& message)
    {
        const scoped_lock lock(receivedMutex);
        receivedTopics.emplace(message->destination()->toString());
        if (++receivedCount == 6)
        {
            allReceived.post();
        }
    });
    ASSERT_EQ(ReasonCode::Success,
              observer.connect(Host(scenario.m_server.m_hostname.asString().c_str(), static_cast<uint16_t>(scenario.m_server.m_port.asInteger())),
                  ConnectCredentials(observerId, "user", "secret"),
                  {.m_cleanSession = true}, ProtocolVersion::MqttV5));
    observer.subscribe(topicRoot + "/#");

    vector<RoundTripLatency> latencies;
    engine.connectClients(latencies, engine.name());
    engine.publish(latencies, engine.name());
    EXPECT_TRUE(allReceived.wait_for(1s));
    engine.disconnectClients();
    observer.disconnect();

    const scoped_lock lock(receivedMutex);
    EXPECT_EQ((set<string> {topicRoot + "/0", topicRoot + "/1", topicRoot + "/2"}), receivedTopics);
}

TEST_F(XMQ_ScenarioTests, FanInNamespaceAndOffsetWithServerList)
{
    ScenarioEngine engine;
    loadIsolatedScenario(engine, path(XMQ_TEST_SCENARIO_DIRECTORY) / "Basic" / "Fan-In-1K-5-1K-1K.scn");
    engine.enableTopicNamespace();
    auto&      scenario = engine.scenario();
    const auto [publisherId, observerId, topicRoot] = makeTestNames();
    scenario.m_publishers.m_client_count = 3;
    scenario.m_publishers.m_client_index_start = 1000;
    scenario.m_subscribers.m_client_index_start = 2000;
    CTestServer endpoint;
    endpoint.m_hostname = scenario.m_server.m_hostname;
    endpoint.m_port = scenario.m_server.m_port;
    scenario.m_publishers.m_servers.push_back(endpoint);
    scenario.m_subscribers.m_servers.push_back(endpoint);
    // The explicit lists must take precedence over this unreachable fallback.
    scenario.m_server.m_port = 1;
    scenario.m_publishers.m_id_prefix = publisherId;
    scenario.m_publishers.m_topics = topicRoot + "/$clientindex";
    scenario.m_subscribers.m_client_count = 1;
    scenario.m_subscribers.m_topics = "$share/fanin-topic-test/" + topicRoot + "/#";
    scenario.m_parameters.m_duration_sec = 0;
    scenario.m_parameters.m_message_count = 6;
    scenario.m_parameters.m_publish_rate = 10;

    mutex              receivedMutex;
    set<string>        receivedTopics;
    size_t             receivedCount = 0;
    Semaphore          allReceived;
    client::MqttClient observer;
    observer.onMessage([&](const SPublishMessage& message)
    {
        const scoped_lock lock(receivedMutex);
        receivedTopics.emplace(message->destination()->toString());
        if (++receivedCount == 6)
        {
            allReceived.post();
        }
    });
    ASSERT_EQ(ReasonCode::Success,
              observer.connect(Host(scenario.m_server.m_hostname.asString().c_str(), static_cast<uint16_t>(endpoint.m_port.asInteger())),
                  ConnectCredentials(observerId, "user", "secret"),
                  {.m_cleanSession = true}, ProtocolVersion::MqttV5));
    const auto isolatedRoot = engine.topicNamespace() + "/" + topicRoot;
    observer.subscribe(isolatedRoot + "/#");

    vector<RoundTripLatency> latencies;
    engine.connectClients(latencies, engine.name());
    engine.publish(latencies, engine.name());
    EXPECT_TRUE(allReceived.wait_for(1s));
    engine.disconnectClients();
    observer.disconnect();

    const scoped_lock lock(receivedMutex);
    EXPECT_EQ((set<string> {isolatedRoot + "/1000", isolatedRoot + "/1001", isolatedRoot + "/1002"}), receivedTopics);
}

TEST_F(XMQ_ScenarioTests, BasicFanOutScenario)
{
    try
    {
        const auto scenario = getScenario(ScenarioEngine::Type::FanOut);

        vector<RoundTripLatency> clientPublishLatencies;
        scenario->connectClients(clientPublishLatencies, scenario->name());
        EXPECT_EQ(clientPublishLatencies.size(), client::Session::receiveWorkerCount());
        scenario->publish(clientPublishLatencies, scenario->name());
        scenario->disconnectClients();
        size_t deliveries = 0;
        for (const auto& shard: clientPublishLatencies)
        {
            deliveries += shard.count();
        }
        EXPECT_EQ(deliveries, 1000u);
    }
    catch (const Exception& e)
    {
        FAIL() << e.what();
    }
}

TEST_F(XMQ_ScenarioTests, BasicPointToPointScenario)
{
    try
    {
        const auto scenario = getScenario(ScenarioEngine::Type::PointToPoint);

        vector<RoundTripLatency> clientPublishLatencies;
        scenario->connectClients(clientPublishLatencies, scenario->name());
        scenario->publish(clientPublishLatencies, scenario->name());
        scenario->disconnectClients();
    }
    catch (const Exception& e)
    {
        FAIL() << e.what();
    }
}

TEST_F(XMQ_ScenarioTests, WarmupRunsTheSameLoadBeforeMeasurement)
{
    ScenarioEngine engine;
    loadIsolatedScenario(engine, path(XMQ_TEST_SCENARIO_DIRECTORY) / "Basic" / "Point-To-Point-1K-1K-1K-1K.scn");
    auto& scenario = engine.scenario();
    scenario.m_publishers.m_client_count = 1;
    scenario.m_subscribers.m_client_count = 1;
    scenario.m_parameters.m_duration_sec = 1;
    scenario.m_parameters.m_publish_rate = 20;
    engine.warmup(1s);

    vector<RoundTripLatency> latencies;
    engine.connectClients(latencies, engine.name());

    const auto started = std::chrono::steady_clock::now();
    engine.publish(latencies, engine.name());
    const auto elapsed = std::chrono::steady_clock::now() - started;
    engine.disconnectClients();

    // One second of warm-up and one of measurement; the exact time is the loop's business.
    EXPECT_GE(elapsed, 1800ms);
    EXPECT_LE(elapsed, 5000ms);
}

// The same four scenarios over TLS. The encrypted listener used to carry a connect test and a
// single external-client publish and nothing else, which is how a broker that stopped reading a
// TLS socket while data was still in it - see Connection_SSL.cpp - went unnoticed until
// 2026-09-08. Traffic, not a handshake, is what finds those.
TEST_F(XMQ_ScenarioTests, EncryptedConnectionsScenario)
{
    try
    {
        const auto scenario = getEncryptedScenario(ScenarioEngine::Type::Connections);

        vector<RoundTripLatency> clientPublishLatencies;
        scenario->connectClients(clientPublishLatencies, scenario->name());
        scenario->disconnectClients();
    }
    catch (const Exception& e)
    {
        FAIL() << e.what();
    }
}

TEST_F(XMQ_ScenarioTests, EncryptedFanInScenario)
{
    try
    {
        const auto scenario = getEncryptedScenario(ScenarioEngine::Type::FanIn);

        vector<RoundTripLatency> clientPublishLatencies;
        scenario->connectClients(clientPublishLatencies, scenario->name());
        scenario->publish(clientPublishLatencies, scenario->name());
        scenario->disconnectClients();
    }
    catch (const Exception& e)
    {
        FAIL() << e.what();
    }
}

TEST_F(XMQ_ScenarioTests, EncryptedFanOutScenario)
{
    try
    {
        const auto scenario = getEncryptedScenario(ScenarioEngine::Type::FanOut);

        vector<RoundTripLatency> clientPublishLatencies;
        scenario->connectClients(clientPublishLatencies, scenario->name());
        scenario->publish(clientPublishLatencies, scenario->name());
        scenario->disconnectClients();
    }
    catch (const Exception& e)
    {
        FAIL() << e.what();
    }
}

TEST_F(XMQ_ScenarioTests, EncryptedPointToPointScenario)
{
    try
    {
        const auto scenario = getEncryptedScenario(ScenarioEngine::Type::PointToPoint);

        vector<RoundTripLatency> clientPublishLatencies;
        scenario->connectClients(clientPublishLatencies, scenario->name());
        scenario->publish(clientPublishLatencies, scenario->name());
        scenario->disconnectClients();
    }
    catch (const Exception& e)
    {
        FAIL() << e.what();
    }
}
TEST(ScenarioConnectProgress, lateCompletionOutlivesTheGroupAndRemainsIdempotent)
{
    auto progress = make_shared<ConnectProgress>();
    progress->latency.start(1s);
    const auto key = progress->takeKey();
    progress->latency.sent(key);
    const weak_ptr<ConnectProgress> weak = progress;
    auto completed = progress->completion(key, 1, true, make_shared<atomic_bool>(false));
    progress.reset(); // The connect group timed out and its stack has been unwound.
    ASSERT_FALSE(weak.expired());
    completed({});
    completed({}); // A reconnect must not complete/count this client twice.
    {
        const auto saved = weak.lock();
        ASSERT_TRUE(saved);
        EXPECT_EQ(1U, saved->connected.load());
        EXPECT_EQ(1U, saved->latency.count());
        EXPECT_TRUE(saved->finished.wait_for(1ms));
        EXPECT_FALSE(saved->finished.wait_for(1ms));
    }
    completed = {};
    EXPECT_TRUE(weak.expired());
}

TEST(ScenarioConnectProgress, aCompletionForAnUnsentKeyIsUnmatched)
{
    // The old FIFO pairing would have popped the start recorded above and counted the
    // completion: the key says the completion belongs to a connect that was never issued.
    auto progress = make_shared<ConnectProgress>();
    progress->latency.start(1s);
    const auto sentKey = progress->takeKey();
    progress->latency.sent(sentKey);
    const auto lostKey = progress->takeKey(); // Never sent: no connect was started under it.

    auto completion = progress->completion(lostKey, 1, true, make_shared<atomic_bool>(false));
    completion({});

    EXPECT_EQ(1U, progress->latency.unmatchedReceived());
    EXPECT_EQ(0U, progress->latency.count());
    // The completion still closed the phase - it counted, it just measured nothing.
    EXPECT_EQ(1U, progress->connected.load());
}

TEST(ScenarioConnectProgress, completionsPairWithTheirOwnSendTimes)
{
    // Two connects started 20 ms apart; the second one completes right away, the first one
    // 20 ms later. Correct pairing reports one near-zero sample and one of about 40 ms; FIFO
    // pairing would hand both completions a ~20 ms sample. The average is the same either way
    // (it is the same sum of starts and completions), so the spread is what tells them apart.
    auto progress = make_shared<ConnectProgress>();
    progress->latency.start(1s);

    const auto firstKey = progress->takeKey();
    progress->latency.sent(firstKey);
    std::this_thread::sleep_for(20ms);
    const auto secondKey = progress->takeKey();
    progress->latency.sent(secondKey);

    auto first = progress->completion(firstKey, 2, true, make_shared<atomic_bool>(false));
    auto second = progress->completion(secondKey, 2, true, make_shared<atomic_bool>(false));
    second({}); // The last connect completes first, right after its send.
    std::this_thread::sleep_for(20ms);
    first({});

    EXPECT_EQ(2U, progress->latency.count());
    EXPECT_EQ(0U, progress->latency.unmatchedReceived());
    EXPECT_GT((progress->latency.percentile(99) - progress->latency.percentile(50)).count(), 10000);
}

TEST_F(XMQ_ScenarioTests, PublishFailureKeepsPartialMeasuredIntervalsAndStillThrows)
{
    ScenarioEngine engine;
    loadIsolatedScenario(engine, path(XMQ_TEST_SCENARIO_DIRECTORY) / "Basic" / "Point-To-Point-1K-1K-1K-1K.scn");
    auto& scenario = engine.scenario();
    scenario.m_publishers.m_client_count = 1;
    scenario.m_subscribers.m_client_count = 1;
    scenario.m_publishers.m_id_prefix = "partial-publisher-";
    scenario.m_subscribers.m_id_prefix = "partial-subscriber-";
    scenario.m_publishers.m_client_index_start = 0;
    scenario.m_subscribers.m_client_index_start = 0;
    scenario.m_publishers.m_auto_reconnect = false;
    scenario.m_parameters.m_message_count = 0;
    scenario.m_parameters.m_duration_sec = 3;
    scenario.m_parameters.m_publish_rate = 20;
    engine.reportInterval(1s);
    vector<RoundTripLatency> latencies;
    engine.connectClients(latencies, engine.name());
    const auto publisher = server()->getClientSession("partial-publisher-0");
    ASSERT_NE(nullptr, publisher);
    // Samples are attributed to the receive worker that delivered them, not to latencies[0].
    // The test must observe all the latency objects, or it waits for a sample on an arbitrary
    // worker and reports the failure as a missing measurement.
    const auto sampleCount = [&]
    {
        size_t total = 0;
        for (const auto& latency: latencies)
        {
            total += latency.count();
        }
        return total;
    };
    atomic_bool hadReportableInterval {false};
    // A plain thread, not a jthread: FreeBSD's libc++ has no jthread/stop_token. This one is
    // joined explicitly below, so there is no cleanup for jthread to add.
    thread disruptor([&]
    {
        const auto deadline = chrono::steady_clock::now() + 2s;
        while (sampleCount() < 10 && chrono::steady_clock::now() < deadline)
            this_thread::sleep_for(5ms);
        hadReportableInterval = sampleCount() >= 10;
        publisher->closeSession();
    });
    testing::internal::CaptureStdout();
    bool failed = false;
    try { engine.publish(latencies, engine.name()); }
    catch (...) { failed = true; }
    disruptor.join();
    const auto output = testing::internal::GetCapturedStdout();
    engine.disconnectClients();
    EXPECT_TRUE(hadReportableInterval.load());
    EXPECT_TRUE(failed);
    EXPECT_NE(string::npos, output.find("MEASUREMENT-PARTIAL elapsed_ms="));
    EXPECT_NE(string::npos, output.find("[PARTIAL]"));
    EXPECT_NE(string::npos, output.find("INTERVAL-PERCENTILES"));
}
