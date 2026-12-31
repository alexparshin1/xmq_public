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

#pragma once

#include "ConnectProgress.h"

#include <set>

#include "ProgressBar.h"
#include "PublishPairing.h"
#include "RoundTripInterval.h"
#include "client/MqttClient.h"
#include "common/PaceMaker.h"
#include "service/CTestScenario.h"

#include <atomic>
#include <functional>
#include <optional>
#include <ranges>
#include <utility>

#include "IntervalData.h"

namespace xmq {

class ScenarioEngine
{
public:
    enum class Type : uint8_t
    {
        FanIn,
        FanOut,
        PointToPoint,
        Connections,
        Subscriptions
    };

    explicit ScenarioEngine() = default;

    explicit ScenarioEngine(CTestScenario scenario)
        : m_scenario(std::move(scenario))
    {
        applyScenarioEncryption();
    }

    // Enable once per xmq_scn process; all client groups share this namespace.
    void enableTopicNamespace();
    const std::string& topicNamespace() const { return m_topicNamespace; }
    static std::string namespaceTopic(std::string_view topic, std::string_view topicNamespace);

    /// Load a scenario file. \`profile\` selects the settings profile; empty uses
    /// XMQ_SCN_PROFILE or the settings file's current_profile.
    void load(const std::filesystem::path& fpath, const std::string& profile = {});

    std::string name() const;
    std::string type() const;

    /// The run's final figures - count, average, rate and the percentiles of every delivery -
    /// once its measured phase has closed; empty until then. A record is written from these.
    [[nodiscard]] std::optional<RoundTripLatency::Totals> runSummary() const
    {
        return m_runSummary;
    }

    /**
     * @brief Replace the loaded scenario, e.g. to swap in a different one before execution.
     * @param scenario The scenario to use in its place.
     */
    void setScenario(CTestScenario scenario)
    {
        m_scenario = std::move(scenario);
        applyScenarioEncryption();
    }

    /**
     * @brief Access the loaded scenario, e.g. to override its parameters before execution.
     */
    CTestScenario& scenario()
    {
        return m_scenario;
    }

    /**
     * @brief Set local interface IP addresses to bind the clients to, using round-robin.
     * When empty (the default), clients don't bind to a particular local interface.
     * @param addresses Local interface IP addresses.
     */
    void bindAddresses(sptk::Strings addresses)
    {
        m_bindAddresses = std::move(addresses);
    }

    /**
     * @brief Connect every client of the scenario over TLS, using these keys.
     * An empty (default-constructed) SSLKeys still means "encrypt": it is what a listener that
     * asks for no client certificate needs. A null pointer, the default, is a plain connection.
     * @param sslKeys SSL keys, or null for plain TCP.
     */
    void sslKeys(std::shared_ptr<sptk::SSLKeys> sslKeys)
    {
        m_sslKeys = std::move(sslKeys);
    }

    /**
     * @brief SSL keys for the subscribers alone, where they connect differently from the publishers -
     * to another broker, or to a node of a cluster that one reaches over TLS and the other does not.
     * @param sslKeys SSL keys, or null for plain TCP.
     */
    void subscriberSslKeys(std::shared_ptr<sptk::SSLKeys> sslKeys)
    {
        m_subscriberSslKeys = std::move(sslKeys);
        m_subscriberSslKeysSet = true;
    }

    /**
     * @brief Enable or disable a live, in-place progress bar for the connect and publish phases.
     * Disabled by default; connectClients() and publish() are silent unless this is called with true.
     * @param show Whether to show the progress bar.
     */
    void showProgress(const bool show)
    {
        m_showProgress = show;
    }

    /**
     * @brief Report the publish phase as machine-readable interval lines instead of a bar.
     *
     * --output runner: one unstyled, flushed line per closed interval, carrying the window's
     * start, sample count, average latency, percentiles, delivered rate and this process's CPU and
     * resident size. Meant for a program that runs the scenario and shows its progress itself; a
     * human gets the bar (showProgress) or nothing. The two are exclusive - a bar and machine
     * lines cannot share one stdout - and the command line refuses both together.
     */
    void runnerOutput(const bool enable)
    {
        m_runnerOutput = enable;
    }

    /**
     * @brief Run the scenario for this long before measurement starts.
     *
     * The same clients, topics and rates, but nothing recorded: no latency sample, no completed
     * message count. It warms the broker, its caches and the client loop so that the measured
     * window does not begin with a cold start. Zero, the default, measures from the first
     * message; xmq_scn sets thirty seconds unless --warmup says otherwise.
     */
    void warmup(const std::chrono::seconds duration)
    {
        m_warmup = duration;
    }

    /**
     * @brief Sets how often the publish phase reports a row of results.
     *
     * By default the run is divided into ten intervals, which makes the resolution depend on the
     * run's length: five minutes gives 30-second rows, half an hour gives three-minute ones. That
     * is the wrong way round for watching when a queue starts to grow - the longer the run, the
     * coarser the view of it. A fixed interval decouples the two.
     *
     * @param interval How long each reported interval covers; zero keeps the ten-interval default.
     */
    /**
     * @brief How many rows the connect phase reports, rather than the ten it always had.
     *
     * The publish phase takes a width (--result-interval); the connect phase cannot, because it
     * ends when the last client is connected and nobody knows in advance how long that takes. It
     * takes a count instead, and divides the run it turns out to have made.
     * @param count Number of intervals, at least one.
     */
    /**
     * @brief The MQTT5 properties the command line asked for, by the packet that carries them.
     *
     * Kept as concrete objects because the publish set is copied into a fresh object for every
     * message: MqttClient stores what it is given by alias rather than by copy, and a set shared
     * across messages would be mutated by every send thread at once - the same reason the latency
     * trace already gets one of its own.
     *
     * @param connectProperties Properties for the CONNECT, or null.
     * @param publishProperties Properties for every PUBLISH, or null.
     */
    void commandProperties(std::shared_ptr<MessageProperties> connectProperties,
                           std::shared_ptr<MessageProperties> publishProperties)
    {
        m_connectProperties = std::move(connectProperties);
        m_publishProperties = std::move(publishProperties);
    }

    void connectIntervals(const size_t count)
    {
        m_connectIntervals = count > 0 ? count : 1;
    }

    /**
     * @brief Hold every connect this long before it is issued.
     *
     * A validation hook: the wait lands inside the measured connect window, so a run with the
     * delay set must report percentiles moved by exactly it. Off by default.
     */
    void connectDelay(std::chrono::microseconds delay)
    {
        m_connectDelay = delay;
    }

    void subscriptionRate(size_t value) { m_subscriptionRate = value; }
    void subscriptionTimeout(std::chrono::seconds value) { m_subscriptionTimeout = value; }

    void reportInterval(const std::chrono::microseconds interval)
    {
        m_reportInterval = interval;
    }

    /**
     * @brief Cap the total number of unacknowledged QoS 1/2 publications across every publisher.
     *
     * Zero, the default, keeps the open-loop behaviour: PaceMaker decides when the next publish
     * is sent and PUBACKs do not hold it back. A positive value makes the publish loop skip a
     * scheduled turn while that many PUBLISHes are still awaiting a broker PUBACK, so a slow
     * broker throttles the offered load instead of letting the generator pile up messages faster
     * than the broker can accept them.
     *
     * Only applies to QoS 1/2 publishes: QoS 0 has no acknowledgement to wait for. The cap is
     * applied during warm-up as well, because a warm-up that fills the broker's queue leaves the
     * measured window starting in the same saturated state.
     */
    void ackWindow(const size_t window)
    {
        m_autoAckWindow = false;
        m_ackWindow = window;
        m_currentAckWindow.store(window, std::memory_order_relaxed);
    }

    /**
     * @brief Auto-tune the global ACK window during warm-up.
     *
     * Starts at 1024 and sweeps down to 16 through the candidate ladder during the first warm-up
     * intervals, then doubles the window when more than 5% of slots are skipped while latency
     * stays flat (the window itself is limiting a faster broker) and halves it when latency rises
     * above twice the best interval seen (the broker is building a queue). A broker that keeps its
     * latency flat and never fills the window is never throttled.
     */
    void autoAckWindow()
    {
        m_autoAckWindow = true;
        m_ackWindow = 0;
        m_currentAckWindow.store(1024, std::memory_order_relaxed);
    }

    /// True while the publish loop is in its pre-measurement warm-up.
    [[nodiscard]] bool warmingUp() const
    {
        return m_warmingUp.load();
    }

    /// True once the measured window has started and before the clients are disconnected.
    [[nodiscard]] bool measuring() const
    {
        return m_measuring.load();
    }

    /// The ACK window currently in force (or 0 when ACK pacing is off).
    [[nodiscard]] size_t ackWindowLimit() const
    {
        return m_currentAckWindow.load(std::memory_order_relaxed);
    }

    /**
     * @brief Attach a log engine so client-side connect failures (caught and reduced to a
     * ReasonCode inside MqttClient) get their real error message logged instead of discarded.
     */
    void logEngine(std::shared_ptr<sptk::LogEngine> logEngine)
    {
        m_logEngine = std::move(logEngine);
    }

    /**
     * @brief Set the callback invoked once per closed measurement interval.
     * @param callback Called with the typed interval data, at both the connect and publish reports,
     * next to the corresponding `INTERVAL` line. Empty by default disables the call.
     */
    void intervalCallback(std::function<void(const IntervalData&)> callback)
    {
        m_intervalCallback = std::move(callback);
    }

    /// Ask the running loops to finish. Safe to call from another thread: it only sets a flag;
    /// the clients are disconnected by the thread that owns the run.
    void requestStop()
    {
        // A separate latch: the phases reset m_scenarioCompleted when they start, which would
        // silently undo a stop requested during connect or warm-up.
        m_stopRequested = true;
        m_scenarioCompleted = true;
    }

    /// Whether a stop has been requested; callers about to start another phase check before it.
    [[nodiscard]] bool stopRequested() const { return m_stopRequested.load(); }

    void                      connectClients(std::vector<RoundTripLatency>& clientPublishLatencies, const std::string& scenarioTitle);
    void                      disconnectClients();
    static const Topic*       substituteTopic(const sptk::String& topicTemplate, size_t clientIndex, std::string_view clientId);
    std::vector<const Topic*> makeTopicList(int publisherCount, size_t topicCount, const sptk::String& publisherTopicTemplate) const;
    void                      publish(std::vector<RoundTripLatency>& clientPublishLatencies, const std::string& scenarioTitle);

    const LatencyTraceTotal& getLatencyTraceTotal() const
    {
        return m_latencyTraceTotal;
    }

    static void printOperationTiming(size_t counter, const std::string& operationName, double milliseconds);

    static Type        typeFromString(const std::string& str);
    static std::string typeToString(Type type);

private:
    std::chrono::seconds m_subscriptionTimeout {30};
    size_t m_subscriptionRate {0};
    CTestScenario                    m_scenario;
    sptk::Strings                    m_bindAddresses;
    std::string                      m_topicNamespace;
    std::vector<client::SMqttClient> m_publishers;
    std::vector<client::SMqttClient> m_subscribers;
    /// Publishers and subscribers the broker dropped and that came back on their own. Counted so
    /// that a run which needed auto-reconnect to finish says so instead of looking clean.
    std::atomic_size_t m_publisherReconnects {0};
    std::atomic_size_t m_subscriberReconnects {0};
    /// The clients the broker never answered CONNECT for: the run goes on without them (see
    /// connectClientGroup()), so nothing is published from them, or, Point-To-Point, to them.
    mutable std::set<const client::MqttClient*> m_unanswered;
    bool answered(const client::SMqttClient& client) const
    {
        return !m_unanswered.contains(client.get());
    }
    LatencyTraceTotal                m_latencyTraceTotal;
    std::shared_ptr<PublishPairing>  m_publishPairing;
    std::atomic_bool                 m_scenarioCompleted;
    /// Filled as the measured phase closes, so a record can be written from data.
    mutable std::optional<RoundTripLatency::Totals> m_runSummary;
    std::atomic_bool                 m_stopRequested {false};
    std::atomic_bool                 m_warmingUp {false};
    std::atomic_bool                 m_measuring {false};
    std::atomic<int64_t>             m_measurementEndNs {0};
    std::atomic_size_t               m_receivedMessageCount {0};
    std::chrono::seconds             m_warmup {0};
    sptk::Semaphore                  m_allMessagesReceived;
    std::shared_ptr<PaceMaker>       m_paceMaker;
    bool                             m_showProgress {false};
    bool                             m_runnerOutput {false}; ///< --output runner: interval lines, no bar.
    std::chrono::microseconds        m_reportInterval {0};   ///< 0 = ten intervals per run.
    size_t                           m_ackWindow {0};        ///< 0 = open-loop; >0 = cap total pending PUBACKs.
    bool                             m_autoAckWindow {false}; ///< Auto-tune the window during warm-up.
    std::atomic<size_t>              m_currentAckWindow {0};  ///< Limit currently shown/used by the run.
    /// Auto-window warm-up sample accumulator (non-null only while auto-tuning).
    std::shared_ptr<std::atomic<uint64_t>> m_autoLatencySumUs;
    std::shared_ptr<std::atomic<uint64_t>> m_autoLatencyCount;
    size_t                           m_connectIntervals {10}; ///< Rows the connect phase reports.
    std::chrono::microseconds        m_connectDelay {0};      ///< Validation hook: hold every connect this long.
    std::shared_ptr<sptk::LogEngine> m_logEngine;
    std::shared_ptr<sptk::SSLKeys>   m_sslKeys; ///< Non-null connects every client over TLS.
    std::shared_ptr<sptk::SSLKeys>   m_subscriberSslKeys;           ///< The subscribers' own, when set.
    bool                             m_subscriberSslKeysSet {false}; ///< The subscribers use m_subscriberSslKeys.
    std::shared_ptr<MessageProperties> m_connectProperties; ///< Properties for the CONNECT, from the command line.
    std::shared_ptr<MessageProperties> m_publishProperties; ///< Properties for every PUBLISH, from the command line.
    std::function<void(const IntervalData&)> m_intervalCallback; ///< Invoked once per closed interval, next to the INTERVAL line.

    void                             verifyScenario() const;

    /**
     * @brief The broker a client group connects to.
     *
     * A group may name its own server, which is what lets one scenario publish to one broker
     * and subscribe on another - the arrangement that exercises a bridge. A group without one
     * uses the scenario's server, so scenarios written before this existed are unaffected.
     * @param group             Publisher or subscriber group.
     * @return the group's server settings, or the scenario's.
     */
    [[nodiscard]] const CHost&       groupServer(const CTestClientGroup& group) const;

    void                             applyScenarioEncryption();
    void                             probeConnection(const sptk::Host& serverHost, const ConnectCredentials& serverCredentials, const client::ConnectParameters& connectParameters, ProtocolVersion protocolVersion, const std::shared_ptr<sptk::SSLKeys>& sslKeys) const;
    client::SMqttClient              connectClientAsync(const sptk::Host& serverHost, const client::ConnectParameters& connectParameters, ProtocolVersion protocolVersion, size_t clientIndex, size_t clientCount, const std::shared_ptr<ConnectProgress>& progress, const ConnectCredentials& connectCredentials, const SMessageProperties& connectProperties, const std::shared_ptr<sptk::SSLKeys>& sslKeys, const std::shared_ptr<std::atomic_bool>& counted, const Topic* subscriptionTopic = nullptr, Qos subscriptionQos = Qos::Qos1) const;
    std::vector<client::SMqttClient> connectClientGroup(const sptk::Host& serverHost, const ConnectCredentials& serverCredentials, const client::ConnectParameters& connectParameters, ProtocolVersion protocolVersion, const CTestClientGroup& group, size_t clientCount, const std::string& clientIdPrefix, const std::string& scenarioTitle, std::string_view progressLabel, const SMessageProperties& connectProperties, const std::shared_ptr<sptk::SSLKeys>& sslKeys) const;

    /**
     * @brief The properties a group sends, from the scenario file and the command line together.
     *
     * The command line wins where both name the same property, which is how a standing scenario is
     * varied for one run without editing it.
     *
     * @param declared          The scenario's list for this packet.
     * @param fromCommandLine   What -D asked for, or null.
     * @param protocolVersion   Refused unless MQTT5, which is the only version with properties.
     * @param what              "connect" or "publish", for the message when it is refused.
     */
    [[nodiscard]] static std::shared_ptr<MessageProperties> groupProperties(
        const sptk::WSArray<CMessageProperty>& declared,
        const std::shared_ptr<MessageProperties>& fromCommandLine,
        ProtocolVersion protocolVersion, std::string_view what);
    /**
     * @brief Build every property set the scenario asks for, and throw if any of them is refused.
     *
     * Called before the first connection is attempted. A scenario asking for properties on MQTT 3
     * must be refused by the refusal itself, not by whatever the broker happens to answer first.
     */
    void validateProperties() const;
    /**
     * @brief Warn about host limits that would refuse connections this run intends to open.
     *
     * Checked once, before the first connection: each of these limits fails by refusing a
     * connection, which reaches the caller as the server being unavailable and says nothing about
     * the setting behind it. Raises this process's own descriptor limit where it can.
     *
     * @param clientCount       Connections this run will open in total.
     */
    void                             checkSystemLimits(size_t clientCount) const;

    void                             subscribeClients(size_t subscriberCount, size_t totalMessageCount, std::vector<RoundTripLatency>& clientPublishLatency);
};

} // namespace xmq
