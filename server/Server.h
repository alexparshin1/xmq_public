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

#include "PublishSchemaPolicies.h"
#include "BehaviourPolicies.h"
#include "PublishTransformations.h"
#include "SparkplugAware.h"
#include "CertificateRevocation.h"
#include <atomic>
#include <bitset>
#include <functional>
#include <optional>
#include <shared_mutex>
#include <thread>
#include <unordered_map>
#include <vector>

#include <sptk5/net/ProxyProtocol.h>
#include <sptk5/threads/SynchronizedQueue.h>
#include "AuditLog.h"
#include "ClientControl.h"
#include "ServerData.h"
#include "common/AtomicSharedPtr.h"
#include "common/IpWhitelist.h"
#include "storage/StorageBackend.h"

#include "Cluster/Cluster.h"
#include "Extensions/ExtensionHost.h"

#include "ClientSession/ClientSession.h"
#include "ClientSession/ClientSessionManager.h"
#include "ClientSession/ClientSessionThreadManager.h"
#include "ControlServiceListener.h"
#include "MessageDeliveryThreads.h"
#include "Settings/Settings.h"
#include "MqttAddons.h"
#include "Settings/AclRules.h"
#include "Subscription/SubscriptionManager.h"
#include "Subscription/Subscriptions.h"
#include "SystemStatistics.h"
#include "base/MessageProperties.h"
#include "service/CSSLKeys.h"

namespace xmq {

class RedisStorage;
class ReliableMessageStore;
class DeclaredSharedClient;

class Bridge;
class Ipv6Listener;

/**
 * @brief A listener's resolved policy and settings, from its configuration.
 *
 * Built once when the listener list changes and read once per CONNECT by the listener's port, so
 * nothing is parsed on a message path. Every security field defaults to "inherit": an absent
 * allow_anonymous follows the global setting, an empty version set accepts every version, an empty
 * prefix list places no restriction, and zero-length client ids are refused. A listener that sets
 * none of the new fields therefore behaves exactly as it did before they existed. maxConnections is
 * not inherited: absent or 0 means no limit.
 */
struct ListenerSecurity
{
    /// nullopt inherits the global authentication.allow_anonymous; a value overrides it for this port.
    std::optional<bool>      allowAnonymous;
    /// Bit N set accepts MQTT version N. None set accepts every version (the absent/empty case).
    std::bitset<8>           protocolVersions;
    /// Client id prefixes this port admits; empty admits any id.
    std::vector<std::string> clientIdPrefixes;
    /// Whether an empty client id is accepted (and a name generated for it). False is today's behaviour.
    bool                     allowZeroLengthClientId {false};
    /// Prefix for a generated client id; the broker appends 16 hex characters from a secure source.
    std::string              autoIdPrefix {"auto-"};
    /// Whether the identity a client proved with a pre-shared key becomes its username, and the
    /// PSK is the credential: no password is asked for, and permissions apply to that name.
    bool                     useIdentityAsUsername {false};
    /// Most clients connected on this port at once; 0 (the default) means no limit.
    std::uint32_t            maxConnections {0};
    /// Topic prefix that isolates this listener's clients from the rest, the way Mosquitto's
    /// per_listener mount_point does. The prefix is attached to every topic a client on this
    /// listener uses before the ACL check, and stripped from the messages sent back to it; the
    /// client never sees it. An empty value (the default) mounts nothing.
    std::string              mountPoint;
    /// Highest QoS a client on this listener may publish at; absent inherits server_limits.max_qos.
    std::optional<int>       maxQos;
    /// Whether an empty client id becomes the authenticated username; absent inherits
    /// server_limits.use_username_as_clientid.
    std::optional<bool>      useUsernameAsClientId;
    /// Maximum broker-created outbound topic aliases; absent uses the Mosquitto default 10.
    std::optional<int>       maxTopicAliasBroker;
    /// Empty, "ipv4" or "ipv6": the configured address family of the listener. Kept in the
    /// resolved policy so the effective listener configuration is readable in one place.
    std::string              socketDomain;
};

/**
 * @brief A listener's resolved certificate policy, cached beside its TLS material.
 *
 * Built when the listener list or the global key set changes, so a CONNECT only checks a boolean
 * instead of copying CSSLKeys (and constructing its field index) on the receive worker.
 */
struct ListenerCertificatePolicy
{
    CSSLKeys    keys;
    std::string identityField;
    std::string crlFile;
    std::string ocspUrl;          ///< Per-connection OCSP responder for client certificates; empty disables the check.
    std::string crlUrl;           ///< Fetched CRL source (URL or file path); empty disables the fetch.

    [[nodiscard]] bool requiresIdentityVerification() const
    {
        return (!identityField.empty() && identityField != "off") || !crlFile.empty() || !ocspUrl.empty() ||
               !crlUrl.empty();
    }
};

/**
 * @brief XMQ server class.
 * @remarks Several servers may be created simultaneously, i.e. in the unit tests.
 */
class XMQ_EXPORT Server final : public ServerData
{
    friend class ClientSessionThread;
    friend class ClientSession;

public:
    /**
     * @brief Constructor.
     * @param settings          Server getSettings.
     * @param logEngine         Log engine.
     * @param startupMessagesLogPriority   Startup messages log priority.
     */
    /**
     * @param cleanStart  Whether this start discards the node's stored state, when the caller has
     *                    decided for this start alone - the dashboard's restart dialog asks. Empty
     *                    leaves the decision to persistence.clean_start, which is what a start
     *                    from anywhere else does.
     */
    Server(const std::shared_ptr<Settings>& settings, const std::shared_ptr<sptk::LogEngine>& logEngine,
           sptk::LogPriority startupMessagesLogPriority = sptk::LogPriority::Info,
           std::optional<bool> cleanStart = std::nullopt, TraceManager* trace = nullptr);

    [[nodiscard]] std::shared_ptr<const PublishSchemaPolicies> publishSchemaPolicies() const
    {
        return m_publishSchemaPolicies.load();
    }

    /// Reloads the managed ingress schema policies. Called at start (with importFileOnce=true,
    /// so the legacy file is adopted once when the store is empty) and after every management action.
    /// @param importFileOnce  When true, adopt the legacy file's entries into an empty store.
    void reloadSchemaPolicies(bool importFileOnce = false);

    /// The effective behaviour policies (duplicate handling and per-client rate limit).
    /// The publish path reads only this snapshot, never the store.
    [[nodiscard]] std::shared_ptr<const BehaviourPolicies> behaviourPolicies() const
    {
        return m_behaviourPolicies.load();
    }

    /// Reloads the effective behaviour policies from the shared configuration database.
    /// Called at start and after every management action, or when another node reports a change.
    void reloadBehaviourPolicies();

    /// The compiled payload transformation policies; nullptr when none are enabled or no
    /// configuration database is configured. Read on the publish path, never the store.
    [[nodiscard]] std::shared_ptr<const PublishTransformations> publishTransformations() const
    {
        return m_publishTransformations.load();
    }

    /// Reloads transformation policies from the shared configuration database. Called at
    /// start, after a management action, and when another node reports a change.
    void reloadTransformationPolicies();

    /// Sparkplug Aware broker settings (enabled, namespace, NDEATH timestamp rewrite).
    [[nodiscard]] std::shared_ptr<const SparkplugConfig> sparkplugConfig() const
    {
        return m_sparkplugConfig.load();
    }

    /// Reloads the Sparkplug Aware settings from the local configuration.
    void reloadSparkplugConfig();

    /// MQTT add-ons settings (analytical topics, client lifecycle, declared shared subscriptions).
    [[nodiscard]] std::shared_ptr<const MqttAddonsConfig> mqttAddonsConfig() const
    {
        return m_mqttAddonsConfig.load();
    }

    /// Reloads the MQTT add-ons configuration, including declared shared subscriptions.
    void reloadMqttAddonsConfig();

    /// Restores persisted queues of declared shared subscriptions at startup.
    void restoreDeclaredSubscriptions() const;

    /// Reports a dropped message on $dropped/<topic> when the add-on is enabled.
    void reportDroppedMessage(const SMessage& message, Qos qos, std::string_view clientId,
                              std::string_view reason, std::string_view origin = "client",
                              std::string_view sharedSubscription = {});

    /// Reports an expired message on $expired/<topic> when the add-on is enabled.
    void reportExpiredMessage(const SMessage& message, Qos qos, std::string_view clientId,
                              std::string_view origin = "client",
                              std::string_view sharedSubscription = {});

    /// Reports a dead message on $dead/<topic> when the add-on is enabled.
    void reportDeadMessage(const SPublishMessage& message, std::string_view origin,
                           std::string_view clientId);

    /// Publishes a client lifecycle event on $client-events/ when the add-on is enabled.
    void reportClientLifecycleEvent(const MqttAddonLifecycleEvent& event);

    Server(const Server&) = delete;
    Server(Server&&) = delete;
    Server& operator=(const Server&) = delete;
    Server& operator=(Server&&) = delete;

    /**
     * @brief Destructor.
     */
    ~Server() override;

    /**
     * @brief Reload topic permissions from the accounts database.
     *
     * Called when a rule changes through the Permissions API; the broker keeps the rules in
     * memory and does not read the database on the publish path.
     */
    void reloadAclRules();

    /**
     * @brief Accounts or group membership changed: drop the cached groups.
     */
    void accountsChanged();

    /**
     * @brief Re-reads the shared pre-shared key table and reloads the TLS keys if it changed.
     *
     * Reached when another node reports a change, and when a link is attached - which is what
     * repairs whatever a node missed while it was away. The read is a delta from the last cursor,
     * so the cost is the changed rows rather than the table.
     */
    void pskKeysChanged();

    /**
     * @brief Stop the server.
     */
    void stopServer();

    /// Pauses MQTT client service: refuses new client connections with the protocol's server
    /// unavailable code and closes connected client sessions without publishing their wills.
    /// Cluster links stay up. Used for consistent backups and maintenance.
    void pauseMqtt();
    void resumeMqtt();
    [[nodiscard]] bool isMqttPaused() const noexcept
    {
        return m_mqttPaused.load(std::memory_order_acquire);
    }

    /**
     * @brief Drops this node's stored state, after the broker has stopped.
     *
     * Called by a stop that asks for it, when the threads are already joined - clearing while they
     * run would race their own writes - and before the server is destroyed along with its storage.
     */
    void clearStoredState();

    /**
     * @brief Wait until the server is stopped.
     * @param timeout           Timeout.
     * @return true if the server is stopped.
     */
    bool isStopped(std::chrono::milliseconds timeout);

    /**
     * @returns True after shutdown starts. Internal teardown must not publish cluster state.
     */
    [[nodiscard]] bool isStopping() const noexcept
    {
        return static_cast<bool>(m_isStopped);
    }

    /**
     * @return Bridge connections.
     */
    std::shared_ptr<cluster::Cluster> cluster() const
    {
        return m_cluster.load();
    }

    /**
     * @brief Extensions loaded into this broker.
     *
     * Present whether or not anything is configured: with no extensions it costs one atomic load
     * per event site and nothing else.
     */
    [[nodiscard]] ExtensionHost& extensions()
    {
        return m_extensions;
    }

    /**
     * @brief Create a server connection.
     * @remarks Created connection is registered in the server.
     * @param connectionType    Incoming connection type.
     * @param connectionSocket  Incoming connection socket.
     * @param peer              Session peer.
     * @return client connection.
     */
    std::shared_ptr<sptk::ServerConnection> createConnection(sptk::ServerConnection::Type connectionType, SocketType connectionSocket, const sockaddr_in* peer) override;

    /**
     * @brief Creates the connection knowing which listener accepted it, without a side table.
     */
    std::shared_ptr<sptk::ServerConnection> createConnection(sptk::ServerConnection::Type connectionType, SocketType connectionSocket,
                                                             const sockaddr_in* peer, const sptk::Host& listenerHost,
                                                             const std::string& listenerPath) override;

    /**
     * @brief Resolve TLS keys for a listener before an asynchronous handshake starts.
     */
    std::shared_ptr<sptk::SSLKeys> sslKeysForListener(const sptk::Host& listenerHost, const std::string& listenerPath) override;

    ClientSessionThreads getClientSessionThreads(bool encrypted = false);

    /// Queue depth above which an idle session is steered to a shorter send worker.
    [[nodiscard]] size_t sendSteerThreshold() const
    {
        return m_sendSteerThreshold;
    }

    /// The least loaded send worker other than the one the session is on, or nullptr.
    [[nodiscard]] SClientSessionSendThread findLeastLoadedSendThread(const SClientSessionSendThread& current);

    /// Temporary tail diagnostic: empty send-worker count and total queued sessions.
    [[nodiscard]] ClientSessionThreadManager::SendQueueSnapshot sendQueueSnapshot();

    void publishMessage(const SPublishMessage& publishMessage) const;

    /**
     * @brief Close client connection.
     * @remarks In takeover mode, the session is not removed from the client session manager.
     * @param clientSession     Client session.
     * @param takeOver          Session takeover flag.
     * @param closingConnection Connection this close is about, when the caller knows it. A
     *                          reconnect can move the session onto a replacement connection at any
     *                          moment, so a caller acting on a particular connection's failure has
     *                          to name it: without it the session's current connection is closed,
     *                          which after a takeover is the socket the reconnect is using.
     *                          Callers with no particular connection in mind - shutdown, detach,
     *                          a takeover close - leave it empty and mean whatever the session
     *                          holds now.
     */
    void closeSession(const SClientSession& clientSession, bool takeOver = false,
                      const std::shared_ptr<ServerConnectionExt>& closingConnection = {});

    /**
     * @brief Close client connection.
     * @remarks In takeover mode, the session is not removed from the client session manager.
     * @param clientId          Client id.
     * @param takeOver          Session takeover flag.
     */
    void closeSession(const std::string& clientId, bool takeOver = false);

    /**
     * @brief Close all client connections.
     */
    void closeConnections();
    void detachSession(const std::string& clientId);

    /**
     * @brief Authenticate client.
     * @param clientId              Client ID.
     * @param username              Username.
     * @param password              Password.
     * @param protocolVersion       Protocol version.
     * @param existingClientSession Existing client session.
     * @return Reason code, or Success.
     */
    /**
     * @brief Decide whether a client may connect, and take over its existing session if it may.
     * @param extensionDecision  What the extensions said, or NotHandled when none was asked.
     * @param listenerSecurity   The accepting listener's policy; an absent allow_anonymous inherits
     *                           the global setting.
     * @param listenerKey        The accepting listener's key ("tcp:1883" or "unix:<path>"), for the
     *                           refusal log; empty when unknown.
     */
    ReasonCode authenticate(const std::string& clientId, const std::string& username, const std::string& password,
                            const ServerConnectionExt& pendingConnection, ProtocolVersion protocolVersion,
                            ExtensionHost::AuthDecision           extensionDecision,
                            const ListenerSecurity&               listenerSecurity,
                            const std::string&                    listenerKey);

    /**
     * @brief Get cluster password.
     * @return Cluster password.
     */
    std::string getClusterPassword() const;

    /**
     * @brief Attach this server to the cluster another node belongs to.
     * @param host              Address of a node already in the cluster.
     * @param encrypted         Must be true; unencrypted cluster connections are rejected.
     */
    void attachToCluster(const sptk::Host& host, bool encrypted = true) const;

    /**
     * @brief Detach from the cluster.
     */
    void detachFromCluster() const;

    /**
     * @brief This node went cluster-online or cluster-offline (see cluster::Coordinator).
     *
     * Offline - it lost the shared storage for longer than its lease - it disconnects every client,
     * whose persistent sessions may be taken over by another node meanwhile, and refuses new ones
     * until it is online again. Cluster links stay up.
     *
     * @param online            True when the node may serve clients again.
     */
    void onClusterStateChanged(bool online);

    /**
     * @brief Let another cluster node take a session over: drop it here and leave its state in Redis.
     *
     * The client, if connected, is disconnected. The session stops receiving here - its
     * subscriptions are withdrawn from this node - and nothing more of it is written to Redis. What
     * it had queued is written first, and kept: those messages are the other node's to deliver now.
     * Returns once Redis holds all of it, so the other node finds the session whole.
     *
     * @param clientId          Client id.
     * @return False if Redis did not confirm the writes in time.
     */
    bool releaseSession(const std::string& clientId);

    /**
     * @brief Load a persistent session of another node, which this node now owns, as it loads its own
     *        on start: offline, with its subscriptions and queued messages.
     * @param clientId          Client id.
     */
    void adoptSession(const std::string& clientId);

    /**
     * @brief Perform an administrative action on one client session.
     *
     * In a cluster the request is routed to the node that owns the session, or applied locally
     * after the session has been claimed when its owner is gone. The action itself runs on the
     * node holding the session; see applyClientControl().
     *
     * @param request           Action and its parameters.
     * @return Outcome, with the error naming the client or topic when it failed.
     */
    ClientControlResult clientControl(const ClientControlRequest& request);

    /**
     * @brief Perform an administrative action on a session this node holds, without cluster routing.
     *
     * A missing session is an error except for deleteSession, which reports whether a stored record
     * existed. Disconnect publishes the will immediately when asked and suppresses it otherwise.
     *
     * @param request           Action and its parameters.
     * @return Outcome, with the error naming the client or topic when it failed.
     */
    ClientControlResult applyClientControl(const ClientControlRequest& request);

    /**
     * @brief Whether the shared store holds a saved session record for the client id.
     * @param clientId          Client id.
     * @return True when a session record exists in persistent storage.
     */
    [[nodiscard]] bool hasStoredClientSession(const std::string& clientId) const;

    /**
     * @brief Remove a saved session, its queued messages and its subscription data from storage.
     *
     * Used when the session is not loaded in this node's memory; a local session is deleted through
     * applyClientControl(), which disconnects the client and clears the in-memory state first.
     *
     * @param clientId          Client id.
     * @return Outcome; fails when no stored session or queued data existed.
     */
    ClientControlResult deleteStoredClientSession(const std::string& clientId);

    /**
     * @brief Grant topic subscription to a client ID.
     * @param client            Client ID.
     * @param topic             Destination topic.
     * @return Reason code or Success.
     */
    static ReasonCode grantSubscription(const SClientSession& client, const Topic* topic);

    /**
     * @brief Grant topic publish to a client ID.
     * @param client            Client session.
     * @param topic             Destination topic.
     * @return Reason code or Success.
     */
    /// @param explanation  When given, receives why a refusal happened, in words a log can show.
    static ReasonCode grantPublish(const SClientSession& client, const Topic* topic,
                                   std::string* explanation = nullptr);

    /**
     * @brief Does the client that published a retained message still have permission to do so?
     *
     * Used only by check_retain_source. The rules are re-read if the database changed since they
     * were last loaded, so a permission revoked after the publication takes effect on the next
     * retained replay without a restart.
     */
    bool mayRetainSource(std::string_view clientId, const Topic* topic);

    /**
     * @brief Subscribe client session to destination.
     * @param client            Client session.
     * @param destination       Subscription destination.
     * @param subscriptionId    Subscription ID.
     * @return subscription.
     */
    std::shared_ptr<Subscription> subscribeClient(const SClientSession& client, const Destination& destination, uint32_t subscriptionId = 0) const;

    /**
     * @brief Unsubscribe the client from destination.
     * @param clientSession     Client session.
     * @param destination       Subscription destination.
     */
    void unsubscribeClient(ClientSession* clientSession, const Destination& destination) const;

    /**
     * @brief Register a connection in its receive worker's socket pool.
     */
    void watchConnection(const std::shared_ptr<sptk::ServerConnection>& connection, bool rearmOneShot = false);

    /**
     * @brief Remove a connection from its receive worker's socket pool without closing it.
     */
    void unwatchConnection(const std::shared_ptr<sptk::ServerConnection>& connection);

    /**
     * @brief Remove a connection from its receive worker's socket pool and close its socket.
     */
    void closeConnection(const std::shared_ptr<sptk::ServerConnection>& connection);

    /**
     * @brief Start monitoring incoming data in the client session socket.
     * @param clientSession     Client session.
     * @param rearmOneShot      Re-arm in OneShot socket event trigger mode, otherwise - ignored.
     */
    void watchSession(const SClientSession& clientSession, bool rearmOneShot);

    /**
     * @brief Add an accepted connection to the shared CONNECT-timeout list.
     *
     * Kept in deadline order as an intrusive list on the session, with one timer event for the
     * earliest deadline. A connection accepted and completed in microseconds therefore costs a
     * list append and unlink and never wakes the timer thread or inserts an event that is
     * immediately cancelled.
     *
     * Called with the session's own lock held.
     */
    void watchConnectTimeout(ClientSession* session, sptk::DateTime::time_point deadline);

    /**
     * @brief Remove a session from the CONNECT-timeout list, if it is on it.
     *
     * Called with the session's own lock held, from the CONNECT-complete path, close and destructor.
     */
    void unwatchConnectTimeout(const ClientSession* session);

    /**
     * @brief Stop monitoring incoming data in the client session socket.
     * @param clientSession     Client session.
     */
    void unwatchSession(const SClientSession& clientSession);

    /**
     * @brief Set wait for CONNECT message timeout.
     * @return Wait for CONNECT message timeout.
     */
    void setWaitForConnectMessageTimeout(const std::chrono::milliseconds& timeout)
    {
        std::lock_guard lock(m_mutex);
        m_waitForConnectMessageTimeout = timeout;
    }

    /**
     * @brief Get wait for CONNECT message timeout.
     * @return Wait for CONNECT message timeout.
     */
    [[nodiscard]] std::vector<CConnectionInfo> getClientConnectionsInfo(const sptk::RegularExpression& matchClientId) const;

    /**
     * @brief Handle CONNECT message.
     * @param newClientSession     New client session.
     * @param connectMessage       CONNECT message.
     * @return Reason code.
     */
    [[nodiscard]] ReasonCode handleConnectMessage(const SClientSession& newClientSession, const SConnectMessage& connectMessage);
    ReasonCode continueConnectAuthentication(const SClientSession& newClientSession, const SConnectMessage& connectMessage);

    /**
     * @brief Makes the identity a client proved with a pre-shared key its username, where the
     *        listener asks for that.
     *
     * The TLS handshake has already proved the client holds the key named for that identity, so the
     * connection is authenticated: no password is asked for and no authenticator is consulted. The
     * option is per listener and off by default; a certificate client on the same listener is left
     * to the ordinary authentication, and a PSK client on a listener that does not ask for this
     * keeps its own username and password.
     *
     * @param newClientSession      The session carrying the CONNECT.
     * @param connectMessage        The CONNECT, whose username is replaced when the identity applies.
     * @return true when the identity became the username.
     */
    bool applyPskIdentity(const SClientSession& newClientSession, const SConnectMessage& connectMessage) const;

    /**
     * @brief Everything a CONNECT does once it is known whether the client may connect.
     *
     * Split out so that it can run either on the receive thread that read the CONNECT, or later on
     * an authentication thread when an extension was asked and took its time. Nothing in it
     * belongs to a message path, so which of the two runs it does not matter.
     */
    ReasonCode completeConnectMessage(const SClientSession& newClientSession, const SConnectMessage& connectMessage,
                                      ExtensionHost::AuthDecision extensionDecision,
                                      SClientSession*             survivingSession = nullptr);

    /**
     * @brief Get the server version.
     * @return Server version.
     */
    /// Re-reads the extension configuration and applies what can be applied while running.
    ExtensionHost::Report reloadExtensions();

    /// What the Extensions screen shows.
    [[nodiscard]] std::vector<ExtensionHost::Description> describeExtensions() const;

    /// Switches one extension on or off. Enabling re-reads its configuration entry, because it may
    /// have been edited while it was off.
    ExtensionHost::Report switchExtension(const std::string& name, bool on);

    /// Adds one more settings set of an extension and starts it.
    ExtensionHost::Report addExtensionInstance(const std::string& name, const std::string& instance,
                                                const std::string& displayName);
    ExtensionHost::Report renameExtensionInstance(const std::string& name, const std::string& instance,
                                                  const std::string& displayName);
    ExtensionHost::Report removeExtensionInstance(const std::string& name, const std::string& instance);
    ExtensionHost::Report switchExtensionEnabled(const std::string& name, bool on);
    ExtensionHost::Report setConfigurationEnabled(const std::string& identity, bool on);

    /// Writes an extension's settings to the file its entry came from, then applies them.
    ExtensionHost::Report setExtensionSettings(const std::string&                        name,
                                               const std::map<std::string, std::string>& settings);

    static sptk::String getVersion()
    {
        return Version;
    }

    /**
     * @brief Get cluster object.
     * @return cluster.
     */
    cluster::SCluster getCluster() const
    {
        return m_cluster.load();
    }

    /**
     * @brief Get persistent storage.
     * @return Persistent storage.
     */
    [[nodiscard]] ReliableMessageStore* reliableMessageStore() const { return m_reliableMessageStore.get(); }

    SStorage getStorage() const
    {
        return m_storage;
    }

    /**
     * @brief Whether a published message is matched and delivered on the thread that received it.
     *
     * Not when delivery can block: a persistent store, a bridge or a cluster node is written to from the
     * delivery path, and a receive thread that waits on one stops reading every session it serves.
     * Those messages go through the delivery pool. A bridge starting or stopping while the broker runs
     * switches the path, and one message can then overtake another still queued in the pool.
     */
    [[nodiscard]] bool deliversOnReceiveThread() const noexcept;

    /**
     * @brief Get persistent storage.
     * @return Persistent storage.
     */
    std::shared_ptr<RedisStorage> getRedisStorage() const
    {
        return m_redisStorage;
    }

    /// The storage backend behind this server (Redis or a SQL backend), or null in memory mode.
    [[nodiscard]] SStorageBackend getStorageBackend() const
    {
        return m_storageBackend;
    }

    /**
     * @brief XMQ web service listener.
     * @return web service listener.
     */


    /**
     * @brief Get all server instances.
     * @return Set of server instances.
     */
    static const std::set<Server*>& instances();

    /**
     * @brief Get system statistics.
     * @return System statistics.
     */
    SystemStatistics* systemStatistics() const
    {
        return m_systemStatistics.get();
    }

    /**
     * @brief Get the subscription manager.
     * @return Subscription manager.
     */
    std::shared_ptr<SubscriptionManager> getSubscriptionManager() const
    {
        return m_subscriptionManager;
    }

    /**
     * @brief Get the asynchronous message delivery thread pool.
     * @return Message delivery threads.
     */
    MessageDeliveryThreads& getMessageDeliveryThreads()
    {
        return m_messageDeliveryThreads;
    }

    /**
     * @brief Accept the cluster message.
     * @param message           Cluster message.
     */
    void acceptClusterMessage(const SPublishMessage& message) const
    {
        const auto& sender = message->getSourceNode();
        m_cluster.load()->acceptClusterMessage(message, sender.empty() ? "incoming" : sender);
    }

    /**
     * @returns session events timer.
     */
    std::shared_ptr<sptk::Timer> getTimer() const
    {
        // Once stopping, no new session events are armed: a session that is still being closed
        // may ask while the timer's own thread and the events already in its queue are being
        // torn down. The timer object itself outlives stopServer(): destroying it there, while
        // session threads still exist and release their own event handles, is a data race.
        return m_isStopped.get() ? nullptr : m_sessionTimer.load();
    }

protected:
    /**
     * @brief Tunes a freshly accepted socket.
     *
     * The base class always sets TCP_NODELAY and non-blocking. server_limits.set_tcp_nodelay
     * turns the first off: Nagle's algorithm batches small writes, which saves packets on a
     * high-latency link and costs a small delay per message. Non-blocking is not optional - the
     * reactor depends on it - so it is always set.
     */
    void tuneSocket(const sptk::STCPSocket& socket) override;

    /// Applies a listener's IP allow list before a connection is built, in the accept path.
    /// On a listener behind a proxy, reads the PROXY header first and replaces peer with the
    /// client the proxy advertised, so the list, the log lines and the session all read the
    /// client's own address; a header that cannot be read refuses the connection here.
    /// listenerPath is the path of a Unix-domain listener, empty for a TCP one: it is how the two
    /// kinds are told apart, since a Unix socket has neither a host nor a port.
    bool allowConnection(sockaddr_in* peer, const sptk::Host& listenerHost,
                         const SocketType connectionSocket, const std::string& listenerPath) override;

    /// IPv6 equivalent of allowConnection for the listener accepted by XMQ's own IPv6 path.
    bool allowIpv6Connection(sockaddr_storage* peer, uint16_t listenerPort, SocketType connectionSocket);

    /// Build a session for an accepted IPv6 connection once allowIpv6Connection() accepted it.
    void acceptIpv6Connection(sptk::ServerConnection::Type connectionType, SocketType connectionSocket,
                              sockaddr_storage peer, uint16_t listenerPort);

private:
    /**
     * @brief Delete a session's record, queued messages, QoS 2 ids, owner marker and node link.
     * @param clientId          Client id.
     * @param nodeNameHint      Node name from an in-memory session, or empty to read it from storage.
     * @return True when a session record or owner marker existed.
     */
    bool purgeClientSessionStorage(const std::string& clientId, const std::string& nodeNameHint);

    mutable std::mutex                   m_mutex;        ///< Mutex that protects internal data.
    AtomicSharedPtr<sptk::Timer>         m_sessionTimer; ///< Session events timer; see getTimer().
    sptk::Flag                           m_isStopped;    ///< True if the server is stopped.
    std::atomic_bool                     m_mqttPaused {false}; ///< Client MQTT service is paused.

    /// Sorted intrusive list of accepted sessions waiting for their first CONNECT.
    mutable std::mutex                   m_connectTimeoutsMutex;
    ClientSession*                       m_connectTimeoutsHead {nullptr};
    ClientSession*                       m_connectTimeoutsTail {nullptr};
    sptk::DateTime::time_point           m_connectTimeoutScheduled {};
    sptk::STimerEvent                    m_connectTimeoutEvent;

    /// Periodic re-check of connected clients whose extension opted in (ABI 1.11). The timer
    /// walks the sessions and re-verifies each stored credential; a session whose credential
    /// fails is disconnected with its will published, exactly as closeSession does.
    sptk::Timer                          m_recheckTimer;
    sptk::STimerEvent                    m_recheckEvent;
    std::atomic<int>                     m_recheckIntervalSeconds {0};  ///< Interval the timer was armed with.
    AuditLog                             m_auditLog;                   ///< Shared audit log writer; disabled unless configured.

    void ensurePeriodicRecheckTimer();
    void runPeriodicRecheck();

    /// Write one security audit record when audit logging is enabled. Never throws.
    void writeAudit(const std::string& user, const std::string& operation, const std::string& target,
                    bool success, const std::string& detail, const std::string& sourceAddress);
    std::vector<std::shared_ptr<Bridge>> m_bridges;      ///< Outbound bridge connections to other brokers.
    std::atomic<size_t>                  m_bridgeCount {0}; ///< Bridges started and not yet stopped; read without the lock.

    AtomicSharedPtr<const PublishSchemaPolicies> m_publishSchemaPolicies;         ///< Read on every publish, replaced on reload.
    AtomicSharedPtr<const BehaviourPolicies> m_behaviourPolicies;            ///< Read on every publish, replaced on reload.
    AtomicSharedPtr<const PublishTransformations> m_publishTransformations;  ///< Read on every publish, replaced on reload.
    AtomicSharedPtr<const SparkplugConfig>       m_sparkplugConfig;           ///< Read on every publish, replaced on reload.
    AtomicSharedPtr<const MqttAddonsConfig>      m_mqttAddonsConfig;          ///< MQTT add-ons snapshot; replaced on reload.
    mutable std::mutex                           m_declaredMutex;
    std::map<std::string, std::shared_ptr<DeclaredSharedClient>> m_declaredSubscriptions;
    SStorageBackend                   m_storageBackend;                                          ///< Persistent storage backend (Redis or SQL).
    SStorage                          m_storage;                                                 ///< Optionally persistent storage.
    std::shared_ptr<RedisStorage>     m_redisStorage;                                            ///< Redis view of m_storageBackend, when that is the backend.
    std::unique_ptr<ReliableMessageStore> m_reliableMessageStore;
    SSubscriptionManager              m_subscriptionManager;                                     ///< Subscription manager.
    ClientSessionThreadManager        m_clientSessionThreads;                                    ///< Message session threads.
    size_t                            m_sendSteerThreshold;                                      ///< Session queue depth that triggers send steering.
    MessageDeliveryThreads            m_messageDeliveryThreads;                                  ///< Message delivery threads.
    std::shared_ptr<sptk::SSLKeys>    m_keys;                                                    ///< Server SSL keys.
    /// Lowest TLS version for the MQTT TLS listeners: TLS1_2_VERSION, TLS1_3_VERSION, or 0 for
    /// the library's default. Read on the accept path, written at start and when the key page saves.
    std::atomic<int>                  m_tlsMinVersion {0};
    /// The SSL context the floor was last applied to. The context is SPTK's cached one, and the
    /// cache replaces it when the certificate files change, so the identity is compared rather
    /// than the floor being assumed to have survived.
    std::atomic<const void*>          m_tlsFloorContext {nullptr};
    std::mutex                        m_tlsFloorMutex;
    /// Whether accepted sockets get TCP_NODELAY. Read on the accept path; changed by the limits
    /// page and set from the configuration at start.
    std::atomic_bool                  m_setTcpNoDelay {true};

    /// The OCSP staple to hand a server handshake, keyed by the certificate file path it was
    /// fetched for: a listener's own certificate or the global one. Each refresh pass rebuilds it
    /// from what answered that pass, so a fetch that failed leaves nothing to staple rather than
    /// a stale answer.
    mutable std::mutex                                 m_ocspStapleMutex;
    std::unordered_map<std::string, std::string>       m_ocspStaples;
    /// The last fetched CRL per source, keyed by the configured crl_url (URL or path). The CONNECT
    /// check reads it per connection: the refresh cycle replaces it atomically under this mutex.
    mutable std::mutex                                 m_ocspCrlMutex;
    std::unordered_map<std::string, std::string>       m_ocspCrls;
    /// The one-shot refresh timer. Self-rescheduling: after a pass it re-arms at the full
    /// interval, after a failure at min(interval, 60 s). Cancelled at stop before the listeners
    /// close. Guarded by m_revocationTimerMutex: the timer callback reschedules itself on the
    /// timer thread while setSSLKeys() and stopServer() touch the same handle from other threads.
    sptk::Timer                                        m_revocationTimer;
    mutable std::mutex                                 m_revocationTimerMutex;
    sptk::STimerEvent                                  m_revocationEvent;
    std::atomic<std::chrono::seconds>                  m_revocationInterval {std::chrono::seconds(3600)};
    /// True once the constructor has finished creating listeners: setSSLKeys() runs during that
    /// construction and must not arm a fetch before the server object is complete.
    std::atomic_bool                                   m_revocationReady {false};

    /// A listener's IP allow list, keyed by its listener key ("tcp:1883" or "unix:<path>"). Read in
    /// the accept path, replaced on change.
    mutable std::shared_mutex                         m_listenerWhitelistsMutex;
    std::unordered_map<std::string, IpWhitelist>      m_listenerWhitelists;
    std::atomic_size_t                                m_listenerWhitelistCount {0};
    /// A listener's PROXY protocol requirement, keyed by its listener key. Same life cycle as the
    /// allow lists: rebuilt whenever the listener list is, read before a header is taken off a
    /// connection.
    mutable std::shared_mutex                         m_listenerProxyProtocolsMutex;
    std::unordered_map<std::string, sptk::ProxyProtocol::Version> m_listenerProxyProtocols;
    std::atomic_size_t                                m_listenerProxyProtocolCount {0};
    /// A listener's security policy, keyed by its listener key. Same life cycle as the allow lists:
    /// rebuilt whenever the listener list is, read once at CONNECT. Absent keys resolve to the
    /// global policy.
    mutable std::shared_mutex                         m_listenerSecurityMutex;
    std::unordered_map<std::string, std::shared_ptr<const ListenerSecurity>> m_listenerSecurity;
    std::shared_ptr<const ListenerSecurity>           m_defaultListenerSecurity {std::make_shared<ListenerSecurity>()};
    /// A listener's resolved TLS material, keyed by its listener key: built when the listener list is
    /// rebuilt, read by the accept path to answer a handshake with the certificate this listener was
    /// configured for rather than the global one. A key with no entry - a listener that names no
    /// certfile/keyfile - answers with the global set, which is the behaviour before this existed.
    mutable std::shared_mutex                         m_listenerKeysMutex;
    std::unordered_map<std::string, std::shared_ptr<sptk::SSLKeys>> m_listenerKeys;
    /// The listeners whose TLS material failed to load, recorded by the same rebuild: they are not
    /// opened, and the accept path never answers them. Fail closed - falling back to the global
    /// certificate would present the wrong identity on the listener configured for another one.
    std::unordered_map<std::string, std::string>      m_listenerTlsFailures;
    /// The certificate identity policy resolved per listener; built with the TLS material and when
    /// the global ssl_keys change, read per CONNECT without copying CSSLKeys.
    mutable std::shared_mutex                         m_listenerCertificatePoliciesMutex;
    mutable std::unordered_map<std::string, std::shared_ptr<const ListenerCertificatePolicy>> m_listenerCertificatePolicies;
    mutable std::shared_ptr<const ListenerCertificatePolicy>  m_defaultCertificatePolicy {std::make_shared<ListenerCertificatePolicy>()};
    /// The ssl_keys revision the policies above were built from: a settings write that did not go
    /// through setSSLKeys() - the tests do write them directly - bumps the revision, and the next
    /// resolve rebuilds instead of trusting a stale cache.
    mutable std::uint64_t                              m_cachedCertificatePolicyKeys {0};
    /// Clients currently connected on each listener, keyed by listener key. Incremented in
    /// ClientSession::registerConnectedClient() and decremented in closeSession(), the exactly-once
    /// places a counted connection begins and ends. Read at CONNECT to enforce max_connections.
    mutable std::mutex                                 m_listenerConnectionsMutex;
    std::unordered_map<std::string, std::size_t>       m_listenerConnections;
    /// IPv6 listeners, keyed by the same listener key as the IPv4 maps. They have their own accept
    /// threads because SPTK's listener only binds AF_INET.
    mutable std::mutex                                 m_ipv6ListenersMutex;
    std::unordered_map<std::string, std::shared_ptr<Ipv6Listener>> m_ipv6Listeners;


    static const sptk::String         Version;                                                   ///< Server version.
    std::chrono::milliseconds         m_waitForConnectMessageTimeout {std::chrono::seconds(30)}; ///< Wait for first CONNECT message timeout.
    AtomicSharedPtr<cluster::Cluster> m_cluster;                                                 ///< Cluster connections.
    ExtensionHost                     m_extensions;                                              ///< Loaded extensions; see ExtensionHost.
    /// Last, so that it is the first member destroyed.
    ///
    /// Its scan thread starts in the constructor and publishes $SYS once a second through the
    /// subscription manager, which reaches the sessions a cluster link brought and the delivery
    /// threads. Declared before the cluster - as it used to be - it outlived it, and a broker whose
    /// constructor threw while joining a cluster destroyed the cluster under the running scan: on
    /// libc++ the next lock in that path reports "mutex lock failed: Invalid argument" and
    /// terminates the process. On Linux the same race is usually silent.
    SSystemStatistics                 m_systemStatistics;                                        ///< System statistics.
    AclRules                          m_aclRules;                                                ///< Topic permissions from the accounts database.
    std::atomic<bool>                 m_aclRulesLoaded {false};
    std::mutex                        m_aclRulesMutex;
    /// Where a CONNECT is finished once Redis has answered its session lookup: see
    /// lookUpSessionThen(). Sized to the machine like the authentication threads, because the work
    /// is on every connection and a fixed handful puts a ceiling on the whole broker.
    static constexpr size_t           MinConnectCompletionThreads = 4;
    static constexpr size_t           MaxConnectCompletionThreads = 16;
    sptk::SynchronizedQueue<std::function<void()>>   m_connectCompletions;
    std::vector<std::thread>                         m_connectCompletionThreads;
    std::once_flag                                   m_connectCompletionsStarted;
    std::atomic_bool                                 m_connectCompletionsStopped {false};

    /// Last, so it is the first member destroyed and joins its thread before the watcher list
    /// and m_isStopped above can go away. Used only for the shared CONNECT-timeout deadline.
    sptk::Timer                                      m_connectTimeoutTimer;

    static std::mutex                 m_instancesMutex;                                          ///< Mutex that protects server instances.
    static std::set<Server*>          m_instancesSet;                                            ///< Server instances.

    void clear();

    SClientSession                initializeNewClientSession(const SClientSession& clientSession, const SConnectMessage& connectMessage, bool& loadedPersistentData) const;

    /// A persistent CONNECT from a client this node does not hold yet: its session record has to
    /// come from Redis before the CONNACK can say whether a session is present.
    [[nodiscard]] bool needsSessionLookup(const SConnectMessage& connectMessage) const;

    /**
     * @brief Finish a CONNECT whose session record may have to come from Redis first.
     *
     * The record is asked for asynchronously and no thread waits for it: with Redis syncing every
     * write to disk its answer can take milliseconds, and a thread per waiting CONNECT caps how fast
     * clients can connect at threads divided by that. The CONNECT is finished on a connect
     * completion thread once the answer arrives. Without a lookup to make it is finished here.
     */
    void lookUpSessionThen(const SClientSession& newClientSession, const SConnectMessage& connectMessage,
                           ExtensionHost::AuthDecision decision);

    /// The end of a CONNECT that was left pending: complete it, and read the session again.
    void completePendingConnect(const SClientSession& newClientSession, const SConnectMessage& connectMessage,
                                ExtensionHost::AuthDecision decision);

    void onConnectTimeoutTimer();
    void scheduleConnectTimeoutTimerUnlocked();

    void runConnectCompletion(std::function<void()> work);
    void connectCompletionThread();

    /**
     * @brief Run one step of a broker-side MQTT 5 enhanced authentication exchange, on an
     * authentication thread.
     *
     * The caller has already created the session's exchange and the connect message a step runs
     * against (CONNECT-time); this runs the extension and, once the answer arrives, either sends
     * the next AUTH packet (the exchange continues), completes the CONNECT through the ordinary
     * path, or ends a re-authentication on the live connection.
     *
     * @param session           The session carrying the exchange.
     * @param method            The AuthenticationMethod the exchange runs under.
     * @param isReauth          True for an exchange on a live connection.
     * @param data              The AuthenticationData of the last AUTH in the exchange.
     */
    void runEnhancedAuthStep(const SClientSession& session, const std::string& method, const bool isReauth,
                             const std::string& data);

    /**
     * @brief The single-shot extension hop for a CONNECT (the regular path).
     *
     * Extracted so the enhanced exchange can fall back to it when no extension has an opinion
     * for the exchange it is asked about.
     */
    void startRegularExtensionHop(const SClientSession& newClientSession, const SConnectMessage& connectMessage);

    /**
     * @brief The last-will policy checked once the connect decision is known.
     *
     * Returns the decision to finish the CONNECT with: the given one, or Deny when the client's
     * will is not permitted. The check only runs when the session holds an acl group - the same
     * condition the regular path has always used.
     */
    ExtensionHost::AuthDecision applyConnectWillCheck(const SClientSession& newClientSession,
                                                      const SConnectMessage& connectMessage,
                                                      const ExtensionHost::AuthDecision decision);
    void stopConnectCompletions();
    [[nodiscard]] std::shared_ptr<sptk::ServerConnection> createConnectionWithListenerKey(
        sptk::ServerConnection::Type connectionType, SocketType connectionSocket, const sockaddr_in* peer,
        const std::string& listenerKey);
    [[nodiscard]] std::shared_ptr<sptk::ServerConnection> finishConnection(
        sptk::ServerConnection::Type connectionType, const sptk::STCPSocket& socket, const sockaddr_in* peer,
        const std::string& listenerKey);
    SStorageBackend initializeStorageBackend(const Settings& settings, const std::shared_ptr<sptk::LogEngine>& logEngine,
                                             const std::optional<bool>& cleanStart);
    SStorage        initializeStorage(const Settings& settings, const std::optional<bool>& cleanStart);

    /// What this start does about the stored state: the caller's answer when it gave one, the
    /// configured persistence.clean_start otherwise.
    [[nodiscard]] static bool cleanStartFor(const Settings& settings, const std::optional<bool>& cleanStart);
    void                          handleMqtt5ConnectProperties(const SClientSession& clientSession, const SConnectMessage& connectMessage, ReasonCode& reasonCode);
    SClientSession                takeOverExistingClientSession(const SClientSession& newSession, const SClientSession& existingSession) const;
    sptk::Buffer                  sendConnectAckMessage(const SConnectMessage& connectMessage, ReasonCode reasonCode, const SClientSession& existingClientSession, const SClientSession& clientSession);
    void                          createMqttListeners(const std::shared_ptr<Settings>& settings, bool sslKeysLoaded, sptk::LogPriority startupMessagesLogPriority);
    bool                          loadSslKeys(const std::shared_ptr<Settings>& settings);

    /**
     * @brief Applies the TLS version floor to the context a TLS connection is about to use.
     *
     * SPTK builds and caches one SSL context per key set, and that cache replaces the context when
     * the certificate files change. The floor therefore lives on the context, not on a copy kept
     * here: every TLS accept calls this before the handshake, and a context the floor has not been
     * applied to yet - the first connection after start, and the first one after a certificate was
     * replaced - gets it then. No floor configured costs one atomic read and returns.
     */
    void                          enforceTlsFloor();
    void                          restoreServerState() const;

    /**
     * @brief Start the configured outbound bridges.
     *
     * Bridges naming this node are skipped: every node in a deployment normally loads the same
     * bridge list, and a node must not bridge to itself.
     */
    void startBridges();

    /**
     * @brief Stop every running bridge and forget it.
     *
     * Each bridge drops its connection to the remote broker and takes its outbound subscriber
     * out of the local subscriptions, so nothing is left routing to a bridge that no longer
     * exists.
     */
    void stopBridges();

public:
    /**
     * @brief Stop every bridge and start the configured ones again.
     *
     * A bridge is only an outbound MQTT client plus a local subscription, so a configuration
     * change can be applied by rebuilding them rather than restarting the server. Bridges whose
     * configuration did not change are rebuilt too: they reconnect, which is cheap, and it keeps
     * this from having to reason about which entry changed.
     *
     * @remarks Publishing continues throughout; messages that would have crossed a bridge while
     * it is being rebuilt are not carried, exactly as during a reconnect.
     */
    void restartBridges();

    /**
     * @brief Whether every configured outbound bridge has connected.
     *
     * A bridge subscribes on the remote broker only once connected, so nothing published there
     * before that point is carried across. Tests and health checks need to know when a bridge is
     * actually carrying traffic.
     */
    [[nodiscard]] bool bridgesConnected() const;

    /**
     * @brief Start an IPv6-only TCP listener.
     *
     * The SPTK listener path is IPv4 only, so XMQ accepts IPv6 connections itself. The socket is
     * bound synchronously (a bind/option failure throws before the accept thread starts) and has
     * IPV6_V6ONLY set, so it accepts no IPv4 connection. bindAddress empty or "0.0.0.0" means
     * every IPv6 address.
     */
    void addIpv6Listener(sptk::ServerConnection::Type connectionType, const std::string& bindAddress,
                         uint16_t port, uint16_t listenerCount = 1);

    /// Stop and forget the IPv6 listener serving the given port, if any.
    void removeIpv6Listener(uint16_t port);

    /// Stop and forget every IPv6 listener. Safe to call more than once.
    void stopIpv6Listeners();

    /**
     * @brief Rebuilds the per-listener IP allow lists from the current configuration.
     *
     * Called at start-up and whenever a listener is added, changed or removed, so the accept path
     * can look an allow list up by the listener's port without parsing it per connection.
     */
    void rebuildListenerWhitelists();

    /**
     * @brief Rebuilds the per-listener PROXY protocol requirements from the current configuration.
     *
     * Same life cycle as the allow lists: rebuilt whenever the listener list is, read before a
     * header is taken off a connection on a listener that expects one.
     */
    void rebuildListenerProxyProtocols();

    /**
     * @brief Rebuilds the per-listener security policies from the current configuration.
     *
     * Same life cycle as the allow lists: rebuilt whenever the listener list is, read once at
     * CONNECT by the accepting listener's port. A listener that sets none of the security fields
     * gets a policy that inherits everything, which is the behaviour before they existed.
     */
    void rebuildListenerSecurity();

    /**
     * @brief Rebuilds the per-listener TLS material from the current configuration.
     *
     * Same life cycle as the allow lists and the security policies: rebuilt at start and whenever
     * the listener list changes. A listener that names no certfile/keyfile gets no entry and
     * answers with the global set; one that names a pair gets a set of its own, with cafile,
     * crlfile and verify_depth inherited from ssl_keys where it sets none. A set that cannot be
     * built is recorded as a failure and its port is not opened - the diagnostics are the same
     * words the start logs and --check-config prints.
     */
    void rebuildListenerTls();

    /**
     * @brief Rebuilds the per-listener certificate identity policies from the current settings.
     *
     * Called with the TLS material and whenever the global ssl_keys change, so a CONNECT reads the
     * resolved policy by reference instead of copying CSSLKeys for every connection.
     */
    void rebuildListenerCertificatePolicies() const;

    /// The OCSP cache validity window in seconds: ssl_keys.ocsp_refresh_seconds, absent or 0 meaning
    /// 3600. Read by the per-connection check so a CONNECT and the refresh cycle agree on the TTL.
    [[nodiscard]] std::chrono::seconds m_ocspCacheValidFor() const;

    /**
     * @brief Answer a TLS handshake with the listener's cached OCSP staple, if one exists.
     *
     * Called by SPTK for every server handshake, right after the keys are loaded and before the
     * socket is attached: the cached DER response for this listener's certificate (keyed by the
     * certificate file path) is handed to the socket, and the configured TLS floor is applied to
     * the private context the staple forces. No staple means no override - the socket keeps
     * using the shared context - and a listener without an OCSP responder is not stapled.
     */
    void configureServerTlsHandshake(const std::shared_ptr<sptk::SSLKeys>& keys, sptk::SSLSocket& socket,
                                     const sptk::Host& listenerHost, const std::string& listenerPath) const override;

    /**
     * @brief The revocation refresh cycle: fetch OCSP staples and CRLs, replace the caches.
     *
     * A one-shot timer that reschedules itself: after a successful pass the next attempt comes at
     * the full interval, after a failed one at min(interval, 60 s) so a responder that is down is
     * retried without waiting the whole interval. Never throws - a failure is logged and the next
     * attempt is scheduled. Active only while some listener or the global ssl_keys configures an
     * OCSP responder or a CRL source.
     */
    void refreshRevocationState();

    /// Arm the one-shot revocation refresh timer for the delay given; cancels any pending one.
    void scheduleRevocationRefresh(std::chrono::seconds delay);

    /// Cancel the revocation refresh timer. Called at stop, before the listeners close.
    void cancelRevocationRefresh();

    /// Read the refresh interval from the settings: absent or 0 means 3600. Called at start and
    /// before every refresh pass, so a settings page save is honoured without a restart.
    void updateRevocationInterval();

    /**
     * @brief Set SSL keys for SSL connections, updating the cached listener certificate policies.
     */
    void setSSLKeys(std::shared_ptr<sptk::SSLKeys> sslKeys);

    /**
     * @brief The TLS material for a listener key, or null when the listener has none.
     *
     * A key with no entry - a listener that names no certfile/keyfile, or a connection that came
     * from no listener at all - resolves to null, which the accept path reads as the global set.
     */
    [[nodiscard]] std::shared_ptr<sptk::SSLKeys> listenerKeysFor(const std::string& listenerKey) const;

    /**
     * @brief Whether a listener's TLS material failed to load, so it must not open.
     *
     * A recorded failure is a fail-closed answer: the listener that was configured for a certificate
     * that cannot be used is not opened with the global one instead. Read at start, after the
     * rebuild that recorded it.
     */
    [[nodiscard]] bool listenerTlsFailed(const std::string& listenerKey) const;

    /**
     * @brief Resolve the certificate policy for a listener key.
     *
     * Returns the policy fields (cafile, crlfile, identity_field, verify_depth) that
     * verifyCertificateIdentity reads. A listener that names a certfile/keyfile pair, or sets a
     * policy field of its own, uses its own fields with inheritance from ssl_keys where it sets
     * none; a key with no entry or a listener that sets none resolves to the global policy. The
     * certificate and key themselves are resolved by the accept path, not here.
     */
    [[nodiscard]] std::shared_ptr<const ListenerCertificatePolicy> resolveListenerCertificatePolicy(const std::string& listenerKey) const;

    /**
     * @brief The security policy for a listener key, or the inherit-everything default.
     *
     * A key with no entry - a listener that sets nothing, or a connection that came from no
     * listener at all - resolves to the default, which is exactly the global behaviour.
     */
    [[nodiscard]] std::shared_ptr<const ListenerSecurity> listenerSecurityFor(const std::string& listenerKey) const;

    /**
     * @brief Takes the lowest accepted TLS version from the configuration.
     *
     * "1.2" and "1.3" name a floor; an empty value means the library's default, which is what a
     * broker that never set this has. A value the schema does not know is refused rather than
     * read as "no floor": silently accepting more than the operator asked for is the one failure
     * a security setting must not have. Called at start and whenever the key page saves.
     */
    void applyTlsFloor(const std::string& tlsVersion);

    /**
     * @brief Applies server_limits.set_tcp_nodelay to connections accepted from now on.
     *
     * A no-op for sockets already accepted: the option belongs to the socket, and the reactor
     * does not revisit one that is already open.
     */
    void setTcpNoDelay(bool enabled)
    {
        m_setTcpNoDelay.store(enabled, std::memory_order_relaxed);
    }

    /**
     * @brief Count a connection against its listener's max_connections.
     *
     * delta is +1 when a counted connection begins (ClientSession::registerConnectedClient()) and
     * -1 when it ends (closeSession()). An unknown listener key, or a count that would fall below
     * zero, is ignored: the map exists to answer the CONNECT check, not to track listeners.
     */
    void registerListenerConnection(const std::string& listenerKey, int delta);

    /**
     * @brief How many clients are currently connected on a listener.
     */
    [[nodiscard]] std::size_t listenerConnectionCount(const std::string& listenerKey) const;

    /**
     * @brief Read the PROXY protocol header a listener expects.
     *
     * Reads exactly one header from the connection before the TLS handshake or the MQTT protocol
     * starts, and returns the addresses the proxy advertised for the client. A header that does
     * not parse, or one of a version the listener did not ask for, is an error: the connection is
     * refused rather than let through with an address it cannot be trusted to carry.
     *
     * The descriptor stays open on every path, including a failed read: the caller closes it once,
     * and the MQTT session attaches it afterwards. A socket object left to close it here would
     * close a number the accept path then closes a second time, which on Linux is a number another
     * connection may have been given in between.
     *
     * @param connectionSocket  The accepted socket, before it is wrapped in TLS.
     * @param expect            Which version the listener expects; must not be None.
     * @return the parsed header.
     * @throws sptk::Exception for a header that is malformed, of the wrong version, or too slow.
     */
    sptk::ProxyHeader readProxyHeader(const SocketType connectionSocket,
                                      sptk::ProxyProtocol::Version expect) const;
};

using SServer = std::shared_ptr<Server>;

} // namespace xmq
