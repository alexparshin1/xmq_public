/*
╔══════════════════════════════════════════════════════════════════════════════╗
║                       XMQ Message Queue                                          ║
║  copyright            © 1999-2026 by Alexey Parshin                             ║
║  email                alexeyp@gmail.com                                          ║
╟──────────────────────────────────────────────────────────────────────────────╢
║  This Source Code Form is subject to the terms of the Mozilla Public         ║
║  License, v. 2.0. If a copy of the MPL was not distributed with this         ║
║  file, You can obtain one at https://mozilla.org/MPL/2.0/.                   ║
╚══════════════════════════════════════════════════════════════════════════════╝
*/

#pragma once

#include <chrono>
#include <cstddef>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include "client/MqttClient.h"
#include "service/CTestScenario.h"

#include "IntervalData.h"
#include "ScenarioEngine.h"

namespace xmq {
namespace scn {

/**
 * @brief Runs one scenario and reports every closed interval.
 *
 * A thin control surface over the existing ScenarioEngine: load or build the scenario, set its
 * parameters, start the run, and let the callbacks come in on the interval boundary before the
 * old `INTERVAL` line is printed. Not a new runner - xmq_scn's command line, flags and the
 * `INTERVAL` text it emit are unchanged, only how the interval is reached.
 */
class ScenarioRunner
{
public:
    /**
     * @brief Construct with a scenario file loaded from disk.
     * @param filePath Path to the scenario file.
     * @param profile  Settings profile name; empty uses XMQ_SCN_PROFILE or current_profile.
     */
    explicit ScenarioRunner(const std::string& filePath, const std::string& profile = {});

    /**
     * @brief Construct with a scenario passed in already built.
     * @param scenario The scenario to run.
     */
    explicit ScenarioRunner(CTestScenario scenario);

    /**
     * @brief Set the scenario's parameters before running.
     * @param scenario The scenario to run.
     */
    void scenario(CTestScenario scenario);

    /**
     * @brief Attach the callback that receives each closed interval.
     * @param callback Called once per interval, alongside the corresponding `INTERVAL` line.
     */
    void intervalCallback(IntervalCallback callback);

    /// Cooperative stop: ask the engine's own loops to finish; never touch its clients from here.
    void requestStop();

    /**
     * @brief Set the local interface IP addresses to bind the clients to, using round-robin.
     * @param addresses Local interface IP addresses.
     */
    void bindAddresses(sptk::Strings addresses);

    /**
     * @brief Connect every client over TLS with these keys.
     * Null runs plain TCP; an empty (default-constructed) SSLKeys still means encrypt.
     * @param sslKeys SSL keys, or null for plain TCP.
     */
    void sslKeys(std::shared_ptr<sptk::SSLKeys> sslKeys);

    /**
     * @brief Run the scenario for this long before measurement starts.
     * @param duration Warm-up duration; zero means measure from the first message.
     */
    void warmup(std::chrono::seconds duration);

    /**
     * @brief Attach a log engine so client-side connect failures get their real error logged.
     * @param logEngine Log engine, or null.
     */
    void logEngine(std::shared_ptr<sptk::LogEngine> logEngine);

    /**
     * @brief How many rows the connect phase reports, rather than the ten it always had.
     * @param count Number of intervals, at least one.
     */
    void connectIntervals(const size_t count);

    /**
     * @brief How often the publish phase reports a row of results, in seconds.
     * Zero keeps the ten-interval-per-run default.
     * @param interval Seconds, or zero for the default.
     */
    void resultInterval(const std::chrono::microseconds interval);

    /**
     * @brief The MQTT5 properties the command line asked for, by the packet that carries them.
     * @param connectProperties Properties for the CONNECT, or null.
     * @param publishProperties Properties for every PUBLISH, or null.
     */
    void commandProperties(std::shared_ptr<MessageProperties> connectProperties,
                           std::shared_ptr<MessageProperties> publishProperties);

    void subscriptionRate(size_t value);
    void subscriptionTimeout(std::chrono::seconds value);
    void ackWindow(size_t value);
    void autoAckWindow();
    [[nodiscard]] bool warmingUp() const;
    [[nodiscard]] bool measuring() const;
    [[nodiscard]] size_t ackWindowLimit() const;

    /**
     * @brief Hold every connect this long before it is issued.
     *
     * A validation hook: the wait lands inside the measured connect window, so a run with the
     * delay set must report percentiles moved by exactly it. Zero disables it.
     * @param delay Microseconds to hold each connect.
     */
    void connectDelay(std::chrono::microseconds delay);

    void runOutput(const bool enable);

    /**
     * @brief Show or hide the live connect/publish progress bar.
     * @param show Whether to show the progress bar.
     */
    void showProgress(const bool show);

    /**
     * @brief Run the scenario.
     * Starts every client, drives the run to its end, then stops. Every interval reported by the
     * engine gets the attached callback called once.
     * @return Exit status, zero on completion.
     */
    int run();

    /**
     * @brief Drive the run: connect every client, then publish.
     * @param clientPublishLatencies Latencies collected as clients connect and publish.
     * @param scenarioTitle Title printed with the collected latencies.
     */
    void connectClients(std::vector<RoundTripLatency>& clientPublishLatencies, const std::string& scenarioTitle);

    /**
     * @brief Publish the scenario's messages to the server.
     * @param clientPublishLatencies Latencies collected by the publish phase.
     * @param scenarioTitle Title printed with the collected latencies.
     */
    void publish(std::vector<RoundTripLatency>& clientPublishLatencies, const std::string& scenarioTitle);

    /**
     * @brief Disconnect every connected client.
     */
    void disconnectClients();

    /**
     * @brief Stop the run, if it is running.
     */
    void stop();

    /**
     * @brief The scenario the engine was built with, for the command line to override.
     */
    CTestScenario& scenario();

    /**
     * @brief The scenario's name, for the title printed with the run.
     */
    std::string name() const;

    /**
     * @brief The topic namespace, empty until enableTopicNamespace() was called.
     */
    const std::string& topicNamespace() const;

    /**
     * @brief The scenario's type, e.g. "publish".
     */
    std::string type() const;

    /**
     * @brief The run's final figures, available once the run has finished.
     *
     * The same count, average, rate and percentiles the engine prints under the table, as data:
     * a record written from the interval callback alone has the windows but not the run.
     */
    std::optional<RoundTripLatency::Totals> summary() const;

    /**
     * @brief Turn the topic namespace on or off from the command line.
     */
    void enableTopicNamespace();

private:
    // Owned, not borrowed: a leaked engine keeps every client it connected alive, and a run that
    // follows it shares the broker with those sessions (and with their reconnects) forever.
    std::unique_ptr<ScenarioEngine> m_engine;
    IntervalCallback            m_intervalCallback;
};

} // namespace scn
} // namespace xmq
