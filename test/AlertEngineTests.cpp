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

#include <atomic>
#include <chrono>
#include <functional>
#include <memory>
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
 * @brief A broker metrics snapshot with the given connected clients count.
 */
BrokerMetrics makeBrokerMetrics(const uint64_t clientsConnected)
{
    BrokerMetrics metrics;
    metrics.clientsConnected = clientsConnected;
    return metrics;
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
    config.rules.push_back(AlertRuleConfig {"test-rule", "clients_connected", "above", 10, 0});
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
 * @brief A rule fires when the metric breaches the threshold and clears when it stops.
 */
TEST(AlertEngineTests, RuleFiresAndClears)
{
    BrokerMetrics counters;
    counters.clientsConnected = 15;

    auto engine = make_unique<AlertEngine>([&counters] { return optional<BrokerMetrics> {counters}; });

    AlertsConfig config;
    config.enabled = true;
    config.rules.push_back(AlertRuleConfig {"cpu-high", "clients_connected", "above", 10, 0});
    engine->apply(config);

    // First evaluation: the metric breaches, but the rule needs the condition to hold first.
    AlertSample sample1;
    sample1.timestamp = 1000;
    sample1.broker = counters;
    sample1.host = makeHostSnapshot(50.0, 1024);
    engine->evaluate(sample1);

    const auto states1 = engine->states();
    ASSERT_EQ(1U, states1.size());
    EXPECT_FALSE(states1[0].firing);

    // Second evaluation: the condition has held, the rule fires.
    AlertSample sample2 = sample1;
    sample2.timestamp = 1060;
    engine->evaluate(sample2);

    const auto states2 = engine->states();
    ASSERT_EQ(1U, states2.size());
    EXPECT_TRUE(states2[0].firing);
    EXPECT_TRUE(states2[0].since.has_value());
    EXPECT_EQ(1060U, *states2[0].since);

    // Third evaluation: the metric drops below the threshold, the rule clears.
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
}

/**
 * @brief A rule with a duration does not fire until the condition has held that long.
 *
 * The duration is measured in steady clock seconds, so the test sleeps between evaluations
 * rather than faking timestamps.
 */
TEST(AlertEngineTests, RuleWithDurationWaitsBeforeFiring)
{
    auto engine = make_unique<AlertEngine>([] { return optional<BrokerMetrics> {}; });

    AlertsConfig config;
    config.enabled = true;
    // The rule needs the condition to hold for 2 seconds before firing.
    config.rules.push_back(AlertRuleConfig {"sustained", "cpu_percent_total", "above", 80.0, 2});
    engine->apply(config);

    AlertSample sample;
    sample.broker = nullopt;
    sample.host = makeHostSnapshot(90.0, 1024);

    // First evaluation: the condition starts holding.
    sample.timestamp = 1000;
    engine->evaluate(sample);
    EXPECT_FALSE(engine->states()[0].firing);

    // Second evaluation immediately after: the condition has not held long enough.
    sample.timestamp = 1001;
    engine->evaluate(sample);
    EXPECT_FALSE(engine->states()[0].firing);

    // Third evaluation after 2 seconds: the condition has held long enough.
    this_thread::sleep_for(2100ms);
    sample.timestamp = 3100;
    engine->evaluate(sample);
    EXPECT_TRUE(engine->states()[0].firing);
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
    config.rules.push_back(AlertRuleConfig {"test", "cpu_percent_total", "above", 50.0, 0});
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
    config.rules.push_back(AlertRuleConfig {"low-cpu", "cpu_percent_total", "below", 20.0, 0});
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
    auto engine = make_unique<AlertEngine>([] { return optional<BrokerMetrics> {}; });

    AlertsConfig config;
    config.enabled = true;
    config.rules.push_back(AlertRuleConfig {"high-cpu", "cpu_percent_total", "above", 50.0, 0});
    engine->apply(config);

    AlertSample sample;
    sample.broker = nullopt;
    sample.host = makeHostSnapshot(80.0, 1024);

    engine->evaluate(sample);
    engine->evaluate(sample);

    EXPECT_TRUE(engine->states()[0].firing);
}

/**
 * @brief Memory metrics are evaluated.
 */
TEST(AlertEngineTests, MemoryMetricsAreEvaluated)
{
    auto engine = make_unique<AlertEngine>([] { return optional<BrokerMetrics> {}; });

    AlertsConfig config;
    config.enabled = true;
    config.rules.push_back(AlertRuleConfig {"memory", "memory_used", "above", 2048.0, 0});
    engine->apply(config);

    AlertSample sample;
    sample.broker = nullopt;
    sample.host = makeHostSnapshot(50.0, 4096); // 4096 bytes used

    engine->evaluate(sample);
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
    config.rules.push_back(AlertRuleConfig {"rate", "publish_received_rate", "above", 10.0, 0});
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
    auto engine = make_unique<AlertEngine>([] { return optional<BrokerMetrics> {}; });

    AlertsConfig config;
    config.enabled = true;
    config.rules.push_back(AlertRuleConfig {"test", "cpu_percent_total", "above", 50.0, 0});
    engine->apply(config);

    AlertSample sample;
    sample.broker = nullopt;
    sample.host = makeHostSnapshot(80.0, 1024);

    engine->evaluate(sample);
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
    auto engine = make_unique<AlertEngine>([] { return optional<BrokerMetrics> {}; });

    AlertsConfig config;
    config.enabled = true;
    config.rules.push_back(AlertRuleConfig {"rule1", "cpu_percent_total", "above", 50.0, 0});
    config.rules.push_back(AlertRuleConfig {"rule2", "cpu_percent_total", "above", 90.0, 0});
    engine->apply(config);

    AlertSample sample;
    sample.broker = nullopt;
    sample.host = makeHostSnapshot(70.0, 1024); // 70% CPU

    engine->evaluate(sample);
    engine->evaluate(sample);

    const auto states = engine->states();
    ASSERT_EQ(2U, states.size());
    EXPECT_TRUE(states[0].firing);  // rule1: 70 > 50
    EXPECT_FALSE(states[1].firing); // rule2: 70 < 90
}