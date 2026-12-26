/*
 * This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at https://mozilla.org/MPL/2.0/.
 */

#pragma once

#include "base/xmq.h"
#include "BrokerMetrics.h"
#include "server/HostMetrics.h"

#include <sptk5/LogEngine.h>
#include <sptk5/Logger.h>
#include <sptk5/LogPriority.h>

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <vector>

namespace xmq {

/**
 * @brief What the alert engine evaluates each rule against.
 *
 * The figures the history records and the Prometheus endpoint answers with, in the units the
 * configuration keys use: counts for the broker counters, percent for the CPU figures, bytes
 * for the memory figures. The rates are measured over the sampling interval between two
 * samples; a rate whose counters are absent - MQTT was stopped - is absent here too, and a
 * rule on it stays quiet rather than alerting on a zero it never measured.
 */
struct AlertSample
{
    uint64_t timestamp {0};                        ///< Epoch seconds.
    std::optional<BrokerMetrics> broker;          ///< Absent while MQTT is stopped.
    HostMetricsSnapshot host;                     ///< Always there: the process was running.

    std::optional<double> publishReceivedRate;    ///< Publishes received per second.
    std::optional<double> publishSentRate;        ///< Publishes sent per second.
    std::optional<double> publishDroppedRate;     ///< Publishes dropped per second.
};

/**
 * @brief One configured alert rule, resolved from its WSDL type.
 */
struct AlertRuleConfig
{
    std::string     name;                 ///< Rule name; unique within the node's rules.
    std::string     metric;               ///< One of the metric names AlertSample carries.
    std::string     condition;            ///< "above" or "below".
    double          threshold {0};        ///< In the metric's own unit.
    int             durationSeconds {0};  ///< Seconds the condition must hold before firing; at least IntervalSeconds.
};

/**
 * @brief The state of one rule as the engine last evaluated it.
 */
struct AlertStateView
{
    std::string     rule;
    bool            firing {false};
    std::optional<uint64_t> since;       ///< Epoch seconds when the rule began firing.
    double          value {0};           ///< The metric's value at the last evaluation.
    std::string     metric;
    std::string     condition;
    double          threshold {0};
};

/**
 * @brief What the alerts section configures.
 */
struct AlertsConfig
{
    bool                        enabled {false};
    std::vector<AlertRuleConfig> rules;
};

/**
 * @brief The broker's alert rules, evaluated on this node.
 *
 * Where the Prometheus endpoint answers for a scraper and the OTLP export pushes to a
 * collector, this keeps the node's own watch: a rule on a figure the history records, evaluated
 * against the same figures, with the events they raise entering the log. The figures are
 * checked every 5 seconds, and a rule's duration is at least that interval. A rule fires once
 * the condition holds for its duration and clears once it stops holding or its figure is no
 * longer measured - MQTT stopped for a broker counter - with the log carrying the fire and the
 * clear as one event each, the way the audit does.
 *
 * One object for the lifetime of the process, like the OTLP exporter and the history: applying
 * new settings configures it and starts or stops the evaluation thread. The thread reads the
 * figures itself - the same broker counters and host metrics the history records - so an alert
 * and a chart of the same window cannot disagree.
 */
class XMQ_EXPORT AlertEngine final
{
public:
    /// Seconds between two evaluations. Also the minimum a rule's duration_seconds may be: a
    /// duration shorter than the interval cannot be measured, so it is refused by Settings and
    /// by the interface.
    static constexpr int IntervalSeconds = 5;

    /// Returns the broker counters, or nothing while MQTT is stopped.
    using BrokerMetricsProvider = std::function<std::optional<BrokerMetrics>()>;
    /// Returns the steady-clock time used for duration bookkeeping; the tests inject it.
    using ClockProvider = std::function<std::chrono::steady_clock::time_point()>;

    /**
     * @brief Constructor.
     * @param brokerMetrics Returns the counters of the running broker, when there is one.
     * @param clock         Time source for duration bookkeeping; steady_clock::now when empty.
     */
    explicit AlertEngine(BrokerMetricsProvider brokerMetrics, ClockProvider clock = {});

    ~AlertEngine();

    AlertEngine(const AlertEngine&) = delete;
    AlertEngine& operator=(const AlertEngine&) = delete;

    /**
     * @brief Where the engine reports its evaluations.
     *
     * Set once after the log engine exists: this object is built before it, because the log
     * engine is built around the OTLP exporter the controller builds beside it.
     */
    void setLogEngine(std::shared_ptr<sptk::LogEngine> logEngine);

    /**
     * @brief Replace what is watched, and start or stop the evaluation thread with it.
     *
     * Safe to call repeatedly: a changed rule set restarts the thread, the way the history
     * replaces its sampler. Rules are replaced wholesale, so an edit through the interface
     * takes effect without a broker restart.
     */
    void apply(const AlertsConfig& config);

    /// Whether the alerts are configured and the evaluation thread is running.
    [[nodiscard]] bool active() const;

    /**
     * @brief The state of every rule, firing or not.
     *
     * What the interface and the Prometheus endpoint answer with: one entry per configured
     * rule, in the order the rules were configured.
     */
    [[nodiscard]] std::vector<AlertStateView> states() const;

    /**
     * @brief Evaluate one sample against the rules, outside the thread.
     *
     * Used by the tests and by anything that has a sample in hand: the thread reads the
     * figures itself, but an evaluation of a given sample must not depend on the clock.
     */
    void evaluate(const AlertSample& sample);

private:
    void run();
    void stopThread();
    void sample();
    /// Reads the figures and evaluates them; the thread's body and evaluate()'s source.
    AlertSample readSample();

    /// One rule's runtime state: whether it is firing, since when, and the last measured value.
    struct RuleState
    {
        AlertRuleConfig           rule;
        bool                      firing {false};
        std::optional<uint64_t>   since;        ///< When the rule began firing, epoch seconds.
        double                    value {0};    ///< The metric's value at the last evaluation.
        std::chrono::steady_clock::time_point conditionSince {}; ///< Steady time of the first breach.
        bool                      haveCondition {false};         ///< Whether conditionSince is set.
    };

    /// Evaluates the sample against every rule and writes the events.
    void evaluateRules(const AlertSample& sample);

    /// Writes one fire or clear event to the log.
    void logEvent(const RuleState& state, bool firing, double value);

    BrokerMetricsProvider         m_brokerMetrics;
    ClockProvider                 m_clock;
    std::shared_ptr<sptk::LogEngine> m_logEngine;

    mutable std::mutex            m_mutex;        ///< Guards the configuration and the thread.
    AlertsConfig                  m_config;
    std::vector<RuleState>        m_states;       ///< One per configured rule.
    HostMetrics                   m_hostMetrics;  ///< Kept for the interval between two samples.
    std::optional<BrokerMetrics>  m_previousBroker; ///< The last broker counters, for the rates.
    std::chrono::steady_clock::time_point m_previousTime {};
    std::thread                   m_thread;
    std::atomic<bool>             m_running {false};
    std::mutex                    m_waitMutex;
    std::condition_variable       m_wakeup;
};

} // namespace xmq