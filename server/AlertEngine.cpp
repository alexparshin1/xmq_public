/*
 * This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at https://mozilla.org/MPL/2.0/.
 */

#include "AlertEngine.h"

#include <sptk5/LogEngine.h>
#include <sptk5/Logger.h>
#include <sptk5/LogPriority.h>

#include <algorithm>
#include <chrono>

using namespace std;
using namespace std::chrono_literals;
using namespace sptk;

namespace xmq {

namespace {

constexpr auto alertPrefix = "[Alerts] ";

/// The interval between two evaluations; also the minimum duration a rule may declare.
constexpr auto interval = chrono::seconds(AlertEngine::IntervalSeconds);

/**
 * @brief Resolves one metric name to the value it carries in this sample.
 *
 * A broker counter that is absent while MQTT is stopped gives no value: the rule stays quiet
 * rather than alerting on a zero it never measured. The same for a rate whose counters are
 * absent, and for host figures this platform could not read.
 */
optional<double> metricValue(const AlertSample& sample, const string& metric)
{
    if (metric == "clients_connected")
    {
        return sample.broker
                   ? std::optional<double>(static_cast<double>(sample.broker->clientsConnected))
                   : nullopt;
    }
    if (metric == "publish_received_rate")
    {
        return sample.publishReceivedRate;
    }
    if (metric == "publish_sent_rate")
    {
        return sample.publishSentRate;
    }
    if (metric == "publish_dropped_rate")
    {
        return sample.publishDroppedRate;
    }
    if (metric == "queue_send")
    {
        return sample.broker
                   ? std::optional<double>(static_cast<double>(sample.broker->queueSend))
                   : nullopt;
    }
    if (metric == "queue_delivery")
    {
        return sample.broker
                   ? std::optional<double>(static_cast<double>(sample.broker->queueDelivery))
                   : nullopt;
    }
    if (metric == "cpu_percent_total")
    {
        return sample.host.m_available
                   ? std::optional<double>(sample.host.m_cpuPercentTotal)
                   : nullopt;
    }
    if (metric == "cpu_percent_process")
    {
        return sample.host.m_available
                   ? std::optional<double>(sample.host.m_cpuPercentProcess)
                   : nullopt;
    }
    if (metric == "memory_used")
    {
        return sample.host.m_available
                   ? std::optional<double>(static_cast<double>(sample.host.m_memoryUsed))
                   : nullopt;
    }
    if (metric == "memory_available")
    {
        return sample.host.m_available
                   ? std::optional<double>(static_cast<double>(sample.host.m_memoryAvailable))
                   : nullopt;
    }
    if (metric == "memory_used_by_process")
    {
        return sample.host.m_available
                   ? std::optional<double>(static_cast<double>(sample.host.m_memoryUsedByProcess))
                   : nullopt;
    }
    return nullopt;
}

/**
 * @brief Whether the value breaches the rule's condition.
 */
bool breaches(double value, const string& condition, double threshold)
{
    return condition == "above" ? value > threshold : value < threshold;
}

/**
 * @brief A number as the log message shows it: the fixed six decimals to_string() writes, with
 * the trailing zeros and a bare decimal point dropped.
 */
string formatNumber(const double value)
{
    string text = to_string(value);
    if (text.find('.') != string::npos)
    {
        while (!text.empty() && text.back() == '0')
        {
            text.pop_back();
        }
        if (!text.empty() && text.back() == '.')
        {
            text.pop_back();
        }
    }
    if (text == "-0")
    {
        text = "0";
    }
    return text;
}

/**
 * @brief A metric name as the log and the interface carry it.
 */
string describe(const AlertRuleConfig& rule)
{
    return rule.metric + " " + rule.condition + " " + formatNumber(rule.threshold);
}

} // namespace

AlertEngine::AlertEngine(BrokerMetricsProvider brokerMetrics, ClockProvider clock)
    : m_brokerMetrics(std::move(brokerMetrics))
    , m_clock(std::move(clock))
{
}

AlertEngine::~AlertEngine()
{
    stopThread();
}

void AlertEngine::setLogEngine(shared_ptr<LogEngine> logEngine)
{
    m_logEngine = std::move(logEngine);
}

void AlertEngine::apply(const AlertsConfig& config)
{
    // The evaluation thread takes m_mutex in evaluate(). Joining it while holding the mutex
    // deadlocks with a thread that has just woken and is waiting for the same lock, so the
    // old thread is stopped first and a new one starts under the lock.
    stopThread();

    const scoped_lock lock(m_mutex);
    m_config = config;
    m_states.clear();
    m_states.reserve(m_config.rules.size());
    for (const auto& rule: m_config.rules)
    {
        m_states.push_back(RuleState {rule, false, std::nullopt, 0, {}, false});
    }
    // The rates and the clock baseline belong to the thread's own readings; a replaced rule
    // set starts measuring fresh rather than against a counter set the last rules never read.
    m_previousBroker.reset();
    m_previousTime = {};

    if (!config.enabled || m_config.rules.empty())
    {
        return;
    }

    m_running = true;
    try
    {
        m_thread = thread([this]
                          { run(); });
    }
    catch (...)
    {
        m_running = false;
        throw;
    }
}

bool AlertEngine::active() const
{
    const scoped_lock lock(m_mutex);
    return m_running.load();
}

vector<AlertStateView> AlertEngine::states() const
{
    const scoped_lock lock(m_mutex);
    vector<AlertStateView> result;
    result.reserve(m_states.size());
    for (const auto& state: m_states)
    {
        result.push_back(AlertStateView {
            state.rule.name,
            state.firing,
            state.since,
            state.value,
            state.rule.metric,
            state.rule.condition,
            state.rule.threshold});
    }
    return result;
}

void AlertEngine::run()
{
    auto next = chrono::steady_clock::now() + interval;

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

void AlertEngine::stopThread()
{
    {
        // The flag is set under the wait mutex: without it a notify_all can land before the
        // thread reaches its wait, the wakeup is lost, and the join waits out the whole
        // interval - a stop that waits for the next check reads like a hang.
        const scoped_lock lock(m_waitMutex);
        m_running = false;
    }
    m_wakeup.notify_all();
    if (m_thread.joinable())
    {
        m_thread.join();
    }
}

void AlertEngine::sample()
{
    auto sampleData = readSample();
    evaluate(sampleData);
}

AlertSample AlertEngine::readSample()
{
    AlertSample sampleData;
    const auto now = chrono::steady_clock::now();
    sampleData.timestamp = static_cast<uint64_t>(
        chrono::duration_cast<chrono::seconds>(chrono::system_clock::now().time_since_epoch()).count());
    sampleData.broker = m_brokerMetrics ? m_brokerMetrics() : std::nullopt;
    sampleData.host = m_hostMetrics.read();

    if (sampleData.broker && m_previousBroker)
    {
        const auto elapsed = chrono::duration_cast<chrono::microseconds>(now - m_previousTime).count();
        if (elapsed > 0)
        {
            const double seconds = static_cast<double>(elapsed) / 1000000.0;
            const auto rate = [seconds](const uint64_t current, const uint64_t previous) -> optional<double>
            {
                // A counter that went backwards means the broker restarted: the difference is
                // not a rate, and a rule on it stays quiet rather than firing on the reset.
                if (current < previous)
                {
                    return nullopt;
                }
                return static_cast<double>(current - previous) / seconds;
            };
            sampleData.publishReceivedRate =
                rate(sampleData.broker->publishReceived, m_previousBroker->publishReceived);
            sampleData.publishSentRate =
                rate(sampleData.broker->publishSent, m_previousBroker->publishSent);
            sampleData.publishDroppedRate =
                rate(sampleData.broker->publishDropped, m_previousBroker->publishDropped);
        }
    }

    m_previousBroker = sampleData.broker;
    m_previousTime = now;
    return sampleData;
}

void AlertEngine::evaluate(const AlertSample& sampleData)
{
    const scoped_lock lock(m_mutex);
    evaluateRules(sampleData);
}

void AlertEngine::evaluateRules(const AlertSample& sampleData)
{
    for (auto& state: m_states)
    {
        const auto value = metricValue(sampleData, state.rule.metric);
        if (!value)
        {
            // Nothing measured this round - MQTT stopped, or the platform has no reading. The
            // breach bookkeeping is reset so a rule does not fire on a stale baseline when the
            // figures come back, and a rule that was firing clears: a state based on a figure
            // that is no longer measured cannot keep claiming the breach still holds.
            state.haveCondition = false;
            if (state.firing)
            {
                state.firing = false;
                state.since.reset();
                logEvent(state, false, state.value);
            }
            continue;
        }

        state.value = *value;

        const auto breachedNow = breaches(*value, state.rule.condition, state.rule.threshold);
        if (!breachedNow)
        {
            state.haveCondition = false;
            if (state.firing)
            {
                state.firing = false;
                state.since.reset();
                logEvent(state, false, *value);
            }
            continue;
        }

        const auto now = m_clock ? m_clock() : chrono::steady_clock::now();
        if (!state.haveCondition)
        {
            state.conditionSince = now;
            state.haveCondition = true;
        }

        const auto heldFor = chrono::duration_cast<chrono::seconds>(now - state.conditionSince).count();
        if (!state.firing && heldFor >= state.rule.durationSeconds)
        {
            state.firing = true;
            state.since = sampleData.timestamp;
            logEvent(state, true, *value);
        }
    }
}

void AlertEngine::logEvent(const RuleState& state, bool firing, double value)
{
    if (!m_logEngine)
    {
        return;
    }
    const Logger logger(*m_logEngine, alertPrefix);
    const auto description = describe(state.rule);
    if (firing)
    {
        const string text = "Rule '" + state.rule.name + "' is firing: " + description +
                            ", measured " + formatNumber(value) + ".";
        logger.warning(text);
    }
    else
    {
        const string text = "Rule '" + state.rule.name + "' cleared: " + description + ".";
        logger.info(text);
    }
}

} // namespace xmq
