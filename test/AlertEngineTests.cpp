/*
 * This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at https://mozilla.org/MPL/2.0/.
 */

#include "server/AlertEngine.h"
#include "server/HostMetrics.h"

#include <gtest/gtest.h>
#include <sptk5/Logger.h>
#include <sptk5/LogPriority.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

using namespace std;
using namespace std::chrono_literals;
using namespace sptk;
using namespace xmq;

namespace {

/**
 * @brief Waits until the predicate holds or the deadline passes.
 */
bool waitFor(const function<bool()>& condition, const chrono::seconds timeout = 10s)
{
    const auto deadline = chrono::steady_clock::now() + timeout;
    while (chrono::steady_clock::now() < deadline)
    {
        if (condition())
        {
            return true;
        }
        this_thread::sleep_for(50ms);
    }
    return false;
}

/**
 * @brief A steady clock the tests move by hand, so a duration passes without sleeping.
 */
class TestClock
{
public:
    chrono::steady_clock::time_point now {chrono::steady_clock::now()};

    void advance(const chrono::seconds seconds)
    {
        now += seconds;
    }
};

AlertEngine::ClockProvider clockOf(const shared_ptr<TestClock>& clock)
{
    return [clock]
    {
        return clock->now;
    };
}

/**
 * @brief A host metrics snapshot with all figures available.
 */
HostMetricsSnapshot makeHostSnapshot(const double cpuPercent, const uint64_t memoryUsed)
{
    HostMetricsSnapshot snapshot;
    snapshot.m_available = true;
    snapshot.m_cpuPercentTotal = cpuPercent;
    snapshot.m_cpuPercentProcess = cpuPercent;
    snapshot.m_memoryUsed = memoryUsed;
    snapshot.m_memoryAvailable = 1024 * 1024;
    snapshot.m_memoryUsedByProcess = memoryUsed / 2;
    return snapshot;
}

/**
 * @brief A log engine that records every message for the test to verify.
 */
class RecordingEngine final : public LogEngine
{
public:
    RecordingEngine()
        : LogEngine("AlertEngineTests")
    {
    }

    ~RecordingEngine() override
    {
        shutdown();
    }

    bool saveMessage(const Logger::Message& message) override
    {
        const scoped_lock lock(m_mutex);
        m_messages.push_back(message);
        return true;
    }

    [[nodiscard]] vector<Logger::Message> snapshot() const
    {
        const scoped_lock lock(m_mutex);
        return m_messages;
    }

private:
    mutable mutex               m_mutex;
    vector<Logger::Message>     m_messages;
};

/**
 * @brief Whether a recorded message's text contains a fragment at the given priority.
 */
bool hasMessage(const vector<Logger::Message>& messages, const LogPriority priority, const string& fragment)
{
    return any_of(messages.begin(), messages.end(), [&](const Logger::Message& message)
    {
        return message.priority == priority && message.message.find(fragment) != string::npos;
    });
}

} // namespace

/**
 * @brief The engine stays quiet while the rule's metric is absent.
 */
TEST(AlertEngineTests, AbsentMetricKeepsRuleQuiet)
{
    auto engine = make_unique<AlertEngine>([] { return optional<BrokerMetrics> {}; });

    AlertsConfig config;
    config.enabled = true;
    config.rules.push_back(AlertRuleConfig {"test-rule", "clients_connected", "above", 10, 5});
    engine->apply(config);

    // With no broker metrics, the rule stays quiet.
    AlertSample sample;
    sample.timestamp = 1000;
    sample.broker = nullopt;
    sample.host = makeHostSnapshot(50.0, 1024);
    engine->evaluate(sample);

    const auto states = engine->states();
    ASSERT_EQ(1U, states.size());
    EXPECT_FALSE(states[0].firing);
    EXPECT_FALSE(states[0].since.has_value());
}

/**
 * @brief A rule fires once its duration has held, keeps its measured value, and clears when
 * the metric stops breaching.
 */
TEST(AlertEngineTests, RuleFiresAndClears)
{
    BrokerMetrics counters;
    counters.clientsConnected = 15;
    auto clock = make_shared<TestClock>();

    auto engine = make_unique<AlertEngine>([&counters] { return optional<BrokerMetrics> {counters}; },
                                           clockOf(clock));

    AlertsConfig config;
    config.enabled = true;
    config.rules.push_back(AlertRuleConfig {"clients-high", "clients_connected", "above", 10, 5});
    engine->apply(config);

    // First evaluation: the breach starts the duration, the rule does not fire yet.
    AlertSample sample1;
    sample1.timestamp = 1000;
    sample1.broker = counters;
    sample1.host = makeHostSnapshot(50.0, 1024);
    engine->evaluate(sample1);

    const auto states1 = engine->states();
    ASSERT_EQ(1U, states1.size());
    EXPECT_FALSE(states1[0].firing);
    EXPECT_DOUBLE_EQ(15.0, states1[0].value);

    // After the 5-second duration the next evaluation fires with that sample's time.
    clock->advance(5s);
    counters.clientsConnected = 20;
    AlertSample sample2 = sample1;
    sample2.timestamp = 1060;
    sample2.broker = counters;
    engine->evaluate(sample2);

    const auto states2 = engine->states();
    ASSERT_EQ(1U, states2.size());
    EXPECT_TRUE(states2[0].firing);
    EXPECT_TRUE(states2[0].since.has_value());
    EXPECT_EQ(1060U, *states2[0].since);
    EXPECT_DOUBLE_EQ(20.0, states2[0].value);

    // The metric drops below the threshold, the rule clears.
    counters.clientsConnected = 5;
    AlertSample sample3;
    sample3.timestamp = 1120;
    sample3.broker = counters;
    sample3.host = makeHostSnapshot(50.0, 1024);
    engine->evaluate(sample3);

    const auto states3 = engine->states();
    ASSERT_EQ(1U, states3.size());
    EXPECT_FALSE(states3[0].firing);
    EXPECT_FALSE(states3[0].since.has_value());
    EXPECT_DOUBLE_EQ(5.0, states3[0].value);
}

/**
 * @brief A firing rule clears when its metric is no longer measured, and the log carries the
 * clear event.
 */
TEST(AlertEngineTests, RuleClearsWhenItsMetricDisappears)
{
    auto recorder = make_shared<RecordingEngine>();
    BrokerMetrics counters;
    counters.clientsConnected = 15;
    auto available = true;
    auto clock = make_shared<TestClock>();
    auto engine = make_unique<AlertEngine>([&]() -> optional<BrokerMetrics>
    {
        return available ? optional<BrokerMetrics> {counters} : optional<BrokerMetrics> {};
    }, clockOf(clock));
    engine->setLogEngine(recorder);

    AlertsConfig config;
    config.enabled = true;
    config.rules.push_back(AlertRuleConfig {"clients-high", "clients_connected", "above", 10, 5});
    engine->apply(config);

    AlertSample sample;
    sample.timestamp = 1000;
    sample.broker = counters;
    sample.host = makeHostSnapshot(50.0, 1024);
    engine->evaluate(sample);
    clock->advance(5s);
    sample.timestamp = 1005;
    engine->evaluate(sample);
    ASSERT_TRUE(engine->states()[0].firing);

    // The broker stops: the counter is no longer measured, and the alert cannot stay firing.
    available = false;
    sample.timestamp = 1060;
    sample.broker = nullopt;
    engine->evaluate(sample);

    const auto states = engine->states();
    ASSERT_EQ(1U, states.size());
    EXPECT_FALSE(states[0].firing);
    EXPECT_FALSE(states[0].since.has_value());
    // The last value that was measured stays on the state for the interface.
    EXPECT_DOUBLE_EQ(15.0, states[0].value);

    ASSERT_TRUE(waitFor([&]
    {
        return hasMessage(recorder->snapshot(), LogPriority::Info, "Rule 'clients-high' cleared");
    }, 5s)) << "the clear event was not logged";

    engine->setLogEngine(nullptr);
}

/**
 * @brief A rule with a duration does not fire until the condition has held that long.
 *
 * The duration is measured on the steady clock; the test moves its own clock rather than
 * sleeping.
 */
TEST(AlertEngineTests, RuleWithDurationWaitsBeforeFiring)
{
    auto clock = make_shared<TestClock>();
    auto engine = make_unique<AlertEngine>([] { return optional<BrokerMetrics> {}; }, clockOf(clock));

    AlertsConfig config;
    config.enabled = true;
    config.rules.push_back(AlertRuleConfig {"sustained", "cpu_percent_total", "above", 80.0, 5});
    engine->apply(config);

    AlertSample sample;
    sample.broker = nullopt;
    sample.host = makeHostSnapshot(90.0, 1024);

    // First evaluation: the condition starts holding.
    sample.timestamp = 1000;
    engine->evaluate(sample);
    EXPECT_FALSE(engine->states()[0].firing);

    // Four seconds later the condition has not held long enough.
    clock->advance(4s);
    sample.timestamp = 1004;
    engine->evaluate(sample);
    EXPECT_FALSE(engine->states()[0].firing);

    // After the 5-second duration the condition has held long enough.
    clock->advance(1s);
    sample.timestamp = 1005;
    engine->evaluate(sample);
    EXPECT_TRUE(engine->states()[0].firing);
}

/**
 * @brief A breach that drops back before the duration passes raises nothing; a later breach
 * starts the duration over.
 */
TEST(AlertEngineTests, RuleWithDurationRestartsOnAConditionThatDrops)
{
    auto clock = make_shared<TestClock>();
    auto engine = make_unique<AlertEngine>([] { return optional<BrokerMetrics> {}; }, clockOf(clock));

    AlertsConfig config;
    config.enabled = true;
    config.rules.push_back(AlertRuleConfig {"sustained", "cpu_percent_total", "above", 80.0, 5});
    engine->apply(config);

    AlertSample sample;
    sample.broker = nullopt;

    // A short breach that clears before the duration passes: nothing fires.
    sample.timestamp = 1000;
    sample.host = makeHostSnapshot(90.0, 1024);
    engine->evaluate(sample);
    clock->advance(3s);
    sample.timestamp = 1003;
    sample.host = makeHostSnapshot(50.0, 1024);
    engine->evaluate(sample);
    EXPECT_FALSE(engine->states()[0].firing);

    // The next breach is measured from its own start, not from the first one.
    clock->advance(7s);
    sample.timestamp = 1010;
    sample.host = makeHostSnapshot(90.0, 1024);
    engine->evaluate(sample);
    clock->advance(4s);
    sample.timestamp = 1014;
    engine->evaluate(sample);
    EXPECT_FALSE(engine->states()[0].firing);

    clock->advance(1s);
    sample.timestamp = 1015;
    engine->evaluate(sample);
    EXPECT_TRUE(engine->states()[0].firing);
}

/**
 * @brief Firing writes a warning, clearing writes an info line, and neither repeats while the
 * state holds.
 */
TEST(AlertEngineTests, LogsFireAndClearEventsOncePerChange)
{
    auto recorder = make_shared<RecordingEngine>();
    auto clock = make_shared<TestClock>();
    auto engine = make_unique<AlertEngine>([] { return optional<BrokerMetrics> {}; }, clockOf(clock));
    engine->setLogEngine(recorder);

    AlertsConfig config;
    config.enabled = true;
    config.rules.push_back(AlertRuleConfig {"cpu-high", "cpu_percent_total", "above", 80.0, 5});
    engine->apply(config);

    AlertSample sample;
    sample.timestamp = 1000;
    sample.broker = nullopt;

    // Breach: the first evaluation starts the duration, the next after 5 seconds fires.
    sample.host = makeHostSnapshot(90.0, 1024);
    engine->evaluate(sample);
    ASSERT_FALSE(engine->states()[0].firing);
    clock->advance(5s);
    sample.timestamp = 1005;
    engine->evaluate(sample);
    ASSERT_TRUE(waitFor([&]
    {
        const auto messages = recorder->snapshot();
        return hasMessage(messages, LogPriority::Warning, "Rule 'cpu-high' is firing") &&
               hasMessage(messages, LogPriority::Warning, "above 80, measured 90");
    }, 5s)) << "the fire event was not logged";

    // A second breach while firing writes nothing more.
    sample.timestamp = 1010;
    engine->evaluate(sample);
    this_thread::sleep_for(300ms);
    const auto messages = recorder->snapshot();
    EXPECT_EQ(1U, count_if(messages.begin(), messages.end(),
                           [](const Logger::Message& message)
                           {
                               return message.message.find("is firing") != string::npos;
                           }));

    // Clearing writes one info line.
    sample.timestamp = 1015;
    sample.host = makeHostSnapshot(40.0, 1024);
    engine->evaluate(sample);
    ASSERT_TRUE(waitFor([&]
    {
        const auto messages = recorder->snapshot();
        return hasMessage(messages, LogPriority::Info, "Rule 'cpu-high' cleared");
    }, 5s)) << "the clear event was not logged";

    engine->setLogEngine(nullptr);
}

/**
 * @brief Applying a new rule set while the thread runs replaces the rules and keeps one thread.
 */
TEST(AlertEngineTests, ApplyReplacesTheRuleSetWhileRunning)
{
    auto engine = make_unique<AlertEngine>([] { return optional<BrokerMetrics> {}; });

    AlertsConfig first;
    first.enabled = true;
    first.rules.push_back(AlertRuleConfig {"first", "cpu_percent_total", "above", 50.0, 5});
    engine->apply(first);
    ASSERT_TRUE(engine->active());
    ASSERT_EQ(1U, engine->states().size());
    EXPECT_EQ("first", engine->states()[0].rule);

    AlertsConfig second;
    second.enabled = true;
    second.rules.push_back(AlertRuleConfig {"second", "cpu_percent_total", "below", 10.0, 5});
    engine->apply(second);
    ASSERT_TRUE(engine->active());
    ASSERT_EQ(1U, engine->states().size());
    EXPECT_EQ("second", engine->states()[0].rule);

    engine->apply(AlertsConfig {});
    EXPECT_FALSE(engine->active());
}

/**
 * @brief The thread runs and evaluates on its own; apply() starts and stops it.
 */
TEST(AlertEngineTests, ThreadStartsAndStops)
{
    auto engine = make_unique<AlertEngine>([] { return optional<BrokerMetrics> {}; });

    EXPECT_FALSE(engine->active());

    AlertsConfig config;
    config.enabled = true;
    config.rules.push_back(AlertRuleConfig {"test", "cpu_percent_total", "above", 50.0, 5});
    engine->apply(config);

    ASSERT_TRUE(engine->active());
    ASSERT_TRUE(waitFor([&] { return engine->states().size() == 1; }, 5s));

    engine->apply(AlertsConfig {});
    EXPECT_FALSE(engine->active());
}

/**
 * @brief A rule below the threshold stays quiet.
 */
TEST(AlertEngineTests, BelowConditionStaysQuietWhenValueIsHigh)
{
    auto engine = make_unique<AlertEngine>([] { return optional<BrokerMetrics> {}; });

    AlertsConfig config;
    config.enabled = true;
    config.rules.push_back(AlertRuleConfig {"low-cpu", "cpu_percent_total", "below", 20.0, 5});
    engine->apply(config);

    AlertSample sample;
    sample.broker = nullopt;
    sample.host = makeHostSnapshot(80.0, 1024);

    engine->evaluate(sample);
    engine->evaluate(sample);

    EXPECT_FALSE(engine->states()[0].firing);
}

/**
 * @brief A rule above the threshold fires when the value is high.
 */
TEST(AlertEngineTests, AboveConditionFiresWhenValueIsHigh)
{
    auto clock = make_shared<TestClock>();
    auto engine = make_unique<AlertEngine>([] { return optional<BrokerMetrics> {}; }, clockOf(clock));

    AlertsConfig config;
    config.enabled = true;
    config.rules.push_back(AlertRuleConfig {"high-cpu", "cpu_percent_total", "above", 50.0, 5});
    engine->apply(config);

    AlertSample sample;
    sample.broker = nullopt;
    sample.host = makeHostSnapshot(80.0, 1024);

    engine->evaluate(sample);
    EXPECT_FALSE(engine->states()[0].firing);
    clock->advance(5s);
    engine->evaluate(sample);

    EXPECT_TRUE(engine->states()[0].firing);
}

/**
 * @brief Memory metrics are evaluated.
 */
TEST(AlertEngineTests, MemoryMetricsAreEvaluated)
{
    auto clock = make_shared<TestClock>();
    auto engine = make_unique<AlertEngine>([] { return optional<BrokerMetrics> {}; }, clockOf(clock));

    AlertsConfig config;
    config.enabled = true;
    config.rules.push_back(AlertRuleConfig {"memory", "memory_used", "above", 2048.0, 5});
    engine->apply(config);

    AlertSample sample;
    sample.broker = nullopt;
    sample.host = makeHostSnapshot(50.0, 4096); // 4096 bytes used

    engine->evaluate(sample);
    EXPECT_FALSE(engine->states()[0].firing);
    clock->advance(5s);
    engine->evaluate(sample);

    EXPECT_TRUE(engine->states()[0].firing);
}

/**
 * @brief Rates are absent when the broker metrics are absent.
 */
TEST(AlertEngineTests, RatesAreAbsentWithoutBrokerMetrics)
{
    auto engine = make_unique<AlertEngine>([] { return optional<BrokerMetrics> {}; });

    AlertsConfig config;
    config.enabled = true;
    config.rules.push_back(AlertRuleConfig {"rate", "publish_received_rate", "above", 10.0, 5});
    engine->apply(config);

    AlertSample sample;
    sample.broker = nullopt;
    sample.host = makeHostSnapshot(50.0, 1024);

    engine->evaluate(sample);
    engine->evaluate(sample);

    // The rule stays quiet: the rate was never measured.
    EXPECT_FALSE(engine->states()[0].firing);
}

/**
 * @brief Disabling the engine stops evaluation.
 */
TEST(AlertEngineTests, DisablingStopsEvaluation)
{
    auto clock = make_shared<TestClock>();
    auto engine = make_unique<AlertEngine>([] { return optional<BrokerMetrics> {}; }, clockOf(clock));

    AlertsConfig config;
    config.enabled = true;
    config.rules.push_back(AlertRuleConfig {"test", "cpu_percent_total", "above", 50.0, 5});
    engine->apply(config);

    AlertSample sample;
    sample.broker = nullopt;
    sample.host = makeHostSnapshot(80.0, 1024);

    engine->evaluate(sample);
    clock->advance(5s);
    engine->evaluate(sample);
    EXPECT_TRUE(engine->states()[0].firing);

    // Disabling resets the state.
    engine->apply(AlertsConfig {});
    EXPECT_EQ(0U, engine->states().size());
}

/**
 * @brief Multiple rules are evaluated independently.
 */
TEST(AlertEngineTests, MultipleRulesAreEvaluatedIndependently)
{
    auto clock = make_shared<TestClock>();
    auto engine = make_unique<AlertEngine>([] { return optional<BrokerMetrics> {}; }, clockOf(clock));

    AlertsConfig config;
    config.enabled = true;
    config.rules.push_back(AlertRuleConfig {"rule1", "cpu_percent_total", "above", 50.0, 5});
    config.rules.push_back(AlertRuleConfig {"rule2", "cpu_percent_total", "above", 90.0, 5});
    engine->apply(config);

    AlertSample sample;
    sample.broker = nullopt;
    sample.host = makeHostSnapshot(70.0, 1024); // 70% CPU

    engine->evaluate(sample);
    clock->advance(5s);
    engine->evaluate(sample);

    const auto states = engine->states();
    ASSERT_EQ(2U, states.size());
    EXPECT_TRUE(states[0].firing);  // rule1: 70 > 50
    EXPECT_FALSE(states[1].firing); // rule2: 70 < 90
}