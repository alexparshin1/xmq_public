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

#include "BridgeSubscriber.h"
#include "client/MqttClient.h"
#include "common/Destination.h"
#include "service/CBridge.h"

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <mutex>
#include <thread>

#include <vector>

namespace xmq {

class Server;
class Subscription;

/**
 * @brief One bridge connection to another MQTT broker.
 *
 * A bridge works the way a Mosquitto bridge does: this server connects out to the remote broker
 * as an ordinary MQTT client. In "in" mode it subscribes there to the configured topic patterns
 * and republishes whatever arrives into its own subscription tree, so local subscribers see
 * remote traffic without knowing a second broker exists.
 *
 * Topics map one to one - the message keeps the name it was published under.
 *
 * Loops are prevented by the same mechanism the cluster uses. The connection carries an
 * "origin-node" user property, so the remote marks the session as a bridge origin, and messages
 * republished here carry the remote's name as their source node. A message that arrived over a
 * bridge is therefore never handed back to a bridge subscription.
 *
 * @remarks The remote broker may be unreachable when this server starts - it commonly is, since
 * brokers that bridge to each other cannot both start first. Connecting therefore runs on its own
 * thread and retries until it succeeds, rather than failing startup.
 */
class Bridge final
{
public:
    /**
     * @brief Constructor. Does not connect; call start().
     * @param server        Owning server.
     * @param settings      Bridge configuration entry.
     */
    Bridge(Server* server, const CBridge& settings);

    Bridge(const Bridge&) = delete;
    Bridge& operator=(const Bridge&) = delete;

    /**
     * @brief Destructor. Stops the connection thread and disconnects.
     */
    ~Bridge();

    /**
     * @brief Begin connecting, and keep reconnecting for as long as the bridge exists.
     */
    void start();

    /**
     * @brief Stop reconnecting and drop the connection.
     */
    void stop();

    /**
     * @brief Whether the bridge is currently connected to the remote broker.
     */
    [[nodiscard]] bool isConnected() const;

    /**
     * @brief The connected client socket, or nullptr when the bridge is not connected.
     */
    [[nodiscard]] sptk::STCPSocket getSocket() const;

    /**
     * @brief How long to wait before the next attempt.
     *
     * Separated from the thread so that the schedule can be checked without waiting for it: a
     * configured restart_timeout fixes the wait, and nothing else does.
     *
     * @param configured    The bridge's restart_timeout, zero when it names none.
     * @param current       The wait the previous failure ended with.
     * @param connected     Whether the last attempt succeeded, which starts the schedule over.
     * @return the wait before the next attempt.
     */
    [[nodiscard]] static std::chrono::milliseconds reconnectInterval(std::chrono::milliseconds configured,
                                                                     std::chrono::milliseconds current,
                                                                     bool                    connected);

    /**
     * @brief Name of the remote node, as configured.
     */
    [[nodiscard]] const std::string& remoteNodeName() const
    {
        return m_remoteNodeName;
    }

private:
    /**
     * @brief Connect and subscribe. Returns false if the remote could not be reached.
     */
    bool connectAndSubscribe();

    /**
     * @brief Republish a message received from the remote broker into the local server.
     */
    void acceptRemoteMessage(const SPublishMessage& message) const;

    /**
     * @brief Subscribe locally to the outbound patterns, so local traffic reaches the remote.
     */
    void subscribeOutboundTopics();

    /**
     * @brief Send a locally published message to the remote broker.
     */
    void forwardToRemote(const SPublishMessage& message);

    void run();

    /**
     * @brief Announce the bridge's connection state to the topics it is announced to.
     *
     * Retained, with the Mosquitto 2.1 payloads: '1' connected, '0' dropped. Written under
     * $SYS/broker/connection/<client id>/state always, and under the bridge's notification topic
     * whenever one is configured - the topic never gates the announcement, only where it goes.
     */
    void publishConnectionState(bool connected);

    mutable std::mutex      m_mutex;              ///< Mutex for thread safety.
    Server*                 m_server;             ///< XMQ server.
    CBridge                 m_settings;           ///< The bridge configuration.
    std::string             m_remoteNodeName;     ///< The name of the remote node, as configured.
    std::string             m_clientId;           ///< Derived; the bridge schema carries no client id.

    /// Every address this bridge may try, host_port first and the configured addresses after it.
    /// One of them is current: a failed attempt moves to the next, and a successful one keeps it.
    std::vector<std::string> m_addresses;
    size_t                   m_addressIndex {0};   ///< Which of m_addresses the next attempt uses.

    ProtocolVersion          m_protocolVersion {ProtocolVersion::MqttV5}; ///< What CONNECT asks for.
    std::chrono::milliseconds m_restartTimeout {0}; ///< Fixed retry wait, zero for the built-in schedule.
    std::string              m_notificationTopic; ///< Where the connection state is announced; empty means no operator topic ($SYS is still written).
    bool                     m_tlsInsecure {false}; ///< Do not verify the remote certificate's host name.
    std::string              m_tlsAlpn;          ///< ALPN protocol offered in the TLS handshake; empty for none.
    bool                     m_requireOcsp {false}; ///< Require a stapled OCSP response from the remote.
    uint16_t                 m_maxTopicAlias {10}; ///< Topic aliases the bridge accepts from the remote.
    bool                     m_outgoingRetain {true}; ///< Send the retain bit on outgoing messages.
    int                      m_tcpKeepAliveSeconds {0}; ///< TCP keepalive idle and interval; zero disables it.
    int                      m_tcpUserTimeoutMs {-1}; ///< TCP_USER_TIMEOUT, milliseconds; negative leaves the system default.
    std::atomic<bool>        m_stateAnnounced {false}; ///< The state last announced, for announcing only on a change.
    /// Set once connectAndSubscribe() has placed its subscriptions, so isConnected() does not
    /// report a bridge connected in the window between CONNACK and its subscriptions being ready.
    std::atomic<bool>        m_ready {false};
    client::MqttClient      m_mqttClient;         ///< The MQTT client to connect to remote node.
    SBridgeSubscriber       m_outboundSubscriber; ///< Local subscription feeding the outbound direction.

    /// The local subscriptions the outbound subscriber was added to. Kept so stop() can take it
    /// out of them again: the subscriber's callback holds this Bridge, so leaving it registered
    /// past the bridge's lifetime would leave the subscription calling into a destroyed object.
    std::vector<std::shared_ptr<Subscription>> m_outboundSubscriptions;

    /// What this bridge subscribed to on the remote broker, so stop() can unsubscribe again.
    Destinations m_remoteSubscriptions;

    std::condition_variable m_wakeup;             ///< Condition variable for waking up the thread.
    bool                    m_stopping {false};   ///< Flag indicating whether the bridge is stopping.
    std::thread             m_thread;             ///< Thread for running the bridge.
};

using SBridge = std::shared_ptr<Bridge>;

} // namespace xmq
