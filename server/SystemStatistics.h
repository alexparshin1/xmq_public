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

#include "HostMetrics.h"
#include "Subscription/SubscriptionManager.h"
#include "base/xmq.h"

#include <atomic>
#include <string>
#include <functional>

namespace xmq {

class XMQ_EXPORT SystemStatistics final
{
public:
    /// Queue depths, supplied by the broker: the statistics object has no access to the thread
    /// pools, and giving it one would tie it to the server's internals for three numbers.
    struct QueueDepths
    {
        size_t receive{0};
        size_t send{0};
        size_t delivery{0};
    };

    enum class SysTopicKind : uint8_t
    {
        BrokerLoadBytesReceived,
        BrokerLoadBytesSent,
        BrokerClientsConnected,
        BrokerClientsDisconnected,
        BrokerClientsMaximum,
        BrokerClientsTotal,
        BrokerMessagesReceived,
        BrokerMessagesSent,
        BrokerMessagesPublishDropped,
        // Every duplicate publish the server detected - QoS 1 retransmissions by DUP flag and
        // QoS 2 replays by unreleased id - whether or not the duplicate policy refused it. Same
        // shape as BrokerMessagesPublishDropped: read straight from an atomic, so the control
        // API and $SYS report the count as it stands rather than the last scan's value.
        BrokerMessagesDuplicate,
        // Every publish the per-client rate limit refused: the node-local analogue of the duplicate
        // counter, counted on the way out regardless of whether the action was log, silent or
        // disconnect. Node-local, since the bucket it refills from is per client session.
        BrokerMessagesRateLimited,
        // SparkplugB payloads the Sparkplug module found invalid. Node-local.
        BrokerSparkplugInvalidPayloads,
        BrokerMessagesPublishReceived,
        BrokerMessagesPublishSent,
        BrokerMessagesRetainedCount,
        BrokerMessagesStored,
        BrokerSubscriptionsCount,
        // Depth of the broker's own hand-off queues. Unlike the counters above, these say what the
        // broker is doing right now rather than what it has done: a queue that stands full is the
        // first sign it has begun falling behind, and it shows before the delay reaches latency.
        BrokerQueuesReceive,
        BrokerQueuesSend,
        BrokerQueuesDelivery,
        // What the broker process itself costs. The counters above describe traffic and the
        // queues describe backlog; these describe the resource that backlog is being bought with,
        // which is the half of the picture an external watch cannot see without logging in. Read
        // once a second by HostMetrics, the same code the dashboard and Prometheus use.
        BrokerSystemCpuPercent,
        BrokerSystemMemoryRss,
        // Publications other cluster nodes forwarded here: what crossed a cluster link, of what the
        // node received.
        BrokerClusterMessagesReceived,
        BrokerTime,
        BrokerUptime,
        BrokerVersion,
        Max
    };

    class Metric final
    {
    public:
        explicit Metric(const Topic* topic = nullptr);
        Metric(const STopicManager& topic_manager, SysTopicKind sysTopicKind, const std::string& topicPath);

        [[nodiscard]] uint64_t getValue() const
        {
            return m_value;
        }

        void setValue(const uint64_t value)
        {
            m_value = value;
            m_changed = true;
        }

        [[nodiscard]] uint64_t readValue()
        {
            m_changed = false;
            return m_value;
        }

        Metric& operator=(const uint64_t value)
        {
            m_value = value;
            m_changed = true;
            return *this;
        }

        Metric& operator+=(const uint64_t incr)
        {
            if (incr)
            {
                m_changed = true;
                m_value += incr;
            }
            return *this;
        }


        Metric& operator-=(const uint64_t decr)
        {
            if (decr)
            {
                m_changed = true;
                m_value -= decr;
            }
            return *this;
        }

        explicit operator uint64_t() const
        {
            return m_value;
        }

        [[nodiscard]] bool isChanged() const
        {
            return m_changed;
        }

        [[nodiscard]] const Topic* topic() const
        {
            return m_topic;
        }

    private:
        uint64_t     m_value{0};
        const Topic* m_topic{nullptr};
        std::string  m_name;
        bool         m_changed{false};
    };

    SystemStatistics(const std::string& brokerVersion, STopicManager topicManager, SSubscriptionManager subscriptionManager,
                     std::chrono::seconds scanInterval = std::chrono::seconds(1));
    ~SystemStatistics();

    /**
     * @brief Changes how often the $SYS topics are refreshed.
     *
     * The scan thread reads this between passes, so a change through the limits page takes effect
     * without a restart. One second is the floor: the counters are published by a thread that also
     * samples the process's own CPU, and a host metric read more often than that reports a
     * percentage over almost no time.
     */
    void setScanInterval(std::chrono::seconds interval);

    void clear();

    /**
     * Register data size received by the broker
     */
    /// Called once a second by the metrics scan, if set. Reading a queue's size takes the same
    /// mutex its push and pop take, so this must not be called from the message path.
    void setQueueDepthProvider(std::function<QueueDepths()> provider);

    /// Supplies the queued-message count added to the retained count for
    /// $SYS/broker/messages/stored. Called by the metrics scan, if set.
    void setQueuedMessageCountProvider(std::function<uint64_t()> provider);

    void registerReceivedData(size_t dataSize, size_t anyMessages, size_t publishedMessages);

    /**
     * Register data size sent by the broker
     * @param dataSize          Sent data bytes
     * @param anyMessages       Sent any message count
     * @param publishedMessages Sent publish message count
     */
    void registerSentData(size_t dataSize, size_t anyMessages, size_t publishedMessages);

    /**
     * @brief Count a publish the broker dropped because a session's queue was full.
     *
     * Separate from registerReceivedData/registerSentData because it is not traffic: nothing was
     * sent anywhere. The queue limits that produce it came in 1.0.1, and until this counter was
     * filled in, $SYS/broker/messages/publish/dropped and the control API field of the same name
     * both read 0 whatever the broker did - the only trace was a warning line in the log. A limit
     * an operator cannot see is one they cannot tune.
     *
     * @param count Messages dropped, 1 by default.
     */
    void registerPublishDropped(size_t count = 1);

    /**
     * @brief Count a publish the server recognized as a duplicate of an earlier one from the
     * same client: a DUP-flagged QoS 1 retransmission, or a QoS 2 packet whose id is still in
     * the unreleased set. This is detection, not a drop: a duplicate with the duplicate policy
     * on is delivered and logged, not dropped, so it is not counted by registerPublishDropped.
     *
     * @param count Duplicates detected, 1 by default.
     */
    void registerDuplicatePublish(size_t count = 1);

    /**
     * @brief Count a publish the server refused because the session's per-client token bucket was
     * empty. Same shape as registerDuplicatePublish: the count is traffic, read straight from an
     * atomic, and it is not added to any queue-length metric.
     *
     * @param count Publishes refused, 1 by default.
     */
    void registerRateLimitExceeded(size_t count = 1);

    /**
     * @brief Count a SparkplugB payload the Sparkplug module rejected as invalid.
     * @param count Invalid payloads, 1 by default.
     */
    void registerSparkplugInvalidPayload(size_t count = 1);

    void registerConnectedClient(bool existingSessionIsConnected, bool existingSessionIsClean);
    void registerDisconnectedClient(bool isCleanSession);

    /**
     * @brief Live connections right now, from an atomic rather than a Metric.
     *
     * The connect path must not read the Metric values (they are guarded by m_mutex and meant for
     * the $SYS scan), so the same increment and decrement that move BrokerClientsConnected also
     * move this counter: registerConnectedClient() and registerDisconnectedClient() must move
     * together, or the connection limit counts the wrong number.
     */
    [[nodiscard]] uint64_t connectedClients() const;

    SendReceiveResult receivedCounters();
    SendReceiveResult sentCounters();

    uint64_t getValue(SysTopicKind topicKind) const;

    /**
     * @brief How long this server has been serving, in seconds.
     *
     * Computed on demand rather than read from the BrokerUptime metric: that metric carries the
     * formatted "H:MM:SS" text published to $SYS, and giving it a numeric value as well would
     * have the scanning loop publish the raw seconds to the same topic a moment before the
     * formatted form, alternating between the two.
     *
     * @return seconds since this server started.
     */
    [[nodiscard]] uint64_t brokerUptimeSeconds() const;
    void                   setValue(SysTopicKind topicKind, uint64_t value);
    void                   increment(SysTopicKind topicKind, uint64_t value = 1);
    void                   decrement(SysTopicKind topicKind, uint64_t value = 1);

    static std::string sysTopicKindToString(SysTopicKind topicKind);
    static std::string sysTopicKindToTopic(SysTopicKind topicKind);

private:
    struct TrafficCounters
    {
        std::atomic<uint64_t> bytes{0};
        std::atomic<uint64_t> messages{0};
        std::atomic<uint64_t> published{0};
    };

    mutable std::mutex           m_mutex;
    TrafficCounters              m_received;
    TrafficCounters              m_sent;
    /// Publish messages dropped by a session's queue limits. Read straight from the atomic by
    /// getValue(), so an operator asking the control API gets the count as it stands rather than
    /// the value of the last one-second scan.
    std::atomic<uint64_t>        m_publishDropped{0};
    /// Duplicates detected. See registerDuplicatePublish().
    std::atomic<uint64_t>        m_publishDuplicate{0};
    /// Publishes refused by the per-client rate limit. See registerRateLimitExceeded().
    std::atomic<uint64_t>        m_publishRateLimited{0};
    /// Invalid SparkplugB payloads. See registerSparkplugInvalidPayload().
    std::atomic<uint64_t>        m_sparkplugInvalidPayloads{0};
    /// Live connections, moved in lockstep with BrokerClientsConnected; see connectedClients().
    std::atomic<uint64_t>        m_connectedClients{0};
    std::function<QueueDepths()> m_queueDepthProvider; ///< Supplied by the broker; see setQueueDepthProvider().
    std::function<uint64_t()>    m_queuedMessageCountProvider; ///< Supplied by the broker; see setQueuedMessageCountProvider().
    std::vector<Metric>          m_metrics;
    STopicManager                m_topicManager;
    SSubscriptionManager         m_subscriptionManager;
    std::thread                  m_scanMetricsThread;
    sptk::Flag                   m_scanMetricsTerminated;
    std::atomic<std::chrono::seconds> m_scanInterval {std::chrono::seconds(1)}; ///< $SYS refresh period.
    sptk::DateTime               m_brokerStartTime;
    const std::string            m_brokerVersion;
    /// Samples this process's CPU and memory for the system metrics. A value only means something
    /// as a difference from the previous read, so the instance has to live as long as the scan.
    HostMetrics                  m_hostMetrics;

    Metric& metric(SysTopicKind topicKind)
    {
        return m_metrics[static_cast<size_t>(topicKind)];
    }

    const Metric& metric(SysTopicKind topicKind) const
    {
        return m_metrics[static_cast<size_t>(topicKind)];
    }

    std::atomic<uint64_t>*       trafficCounter(SysTopicKind topicKind);
    const std::atomic<uint64_t>* trafficCounter(SysTopicKind topicKind) const;
    void                         syncTrafficMetrics();

    void scanMetricsThreadFunction();
};

using SSystemStatistics = std::shared_ptr<SystemStatistics>;

} // namespace xmq