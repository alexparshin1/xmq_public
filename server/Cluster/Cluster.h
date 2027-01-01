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

#include "../ClientControl.h"
#include "../Settings/Settings.h"
#include "../Subscription/RetainedMessages.h"
#include "RetainedSync.h"
#include "../Subscription/Subscription.h"

#include "ClusterTopics.h"
#include "Coordinator.h"
#include "ServerNodes.h"
#include "SubscriptionClient.h"
#include "base/xmq.h"

#include <atomic>
#include <condition_variable>
#include <deque>
#include <map>
#include <set>
#include <shared_mutex>
#include <string_view>
#include <thread>
#include <unordered_set>
#include <vector>
#include <sptk5/threads/Semaphore.h>

namespace xmq {
class SubscriptionManager;
class ClientSession;

class Server;

namespace cluster {
class ServerNode;

struct ClusterStringHash
{
    using is_transparent = void;

    size_t operator()(const std::string_view value) const noexcept
    {
        return std::hash<std::string_view>{}(value);
    }
};

struct ClusterStringEqual
{
    using is_transparent = void;

    bool operator()(const std::string_view left, const std::string_view right) const noexcept
    {
        return left == right;
    }
};

using ClusterFilterSet = std::unordered_set<std::string, ClusterStringHash, ClusterStringEqual>;
/// Result of one cluster maintenance request. The handler in ServerController performs pause,
/// resume and local restore; local_artefacts is built by the cluster from the node settings.
struct MaintenanceReply
{
    bool        success {false};
    std::string error;
    std::string data;     ///< Action payload returned by the peer (local artefacts zip, etc).
    std::string nodeId;
    std::string nodeName;
    int64_t     term {0};
};

/**
 * @brief Server nodes connected to this server.
 */
class XMQ_EXPORT Cluster final
    : public std::enable_shared_from_this<Cluster>
{
public:
    /**
     * @brief Constructor.
     * @param server            XMQ server.
     */
    explicit Cluster(Server* server);

    /**
     * @brief Destructor: stops the subscription sender.
     */
    ~Cluster();

    Cluster(const Cluster&) = delete;
    Cluster& operator=(const Cluster&) = delete;

    /**
     * @brief Get the cluster time.
     * @return The cluster time.
     */
    sptk::DateTime getClusterTime() const;

    /**
     * @brief Attach this node to the cluster another node belongs to.
     * @param clusterNodeHost   Address of a node already in the cluster.
     * @param encrypted         Must be true: cluster links require TLS and use this node's
     *                          own keys and trust settings. False is rejected.
     * @throws sptk::Exception  When TLS is disabled or the initial connection fails.
     */
    void joinCluster(const sptk::Host& clusterNodeHost, bool encrypted = true);

    /**
     * @brief Take this node's place in the cluster on start, when it has one.
     *
     * Called before the listeners open. A member - by its GUID, in the shared storage - or a node
     * with cluster.enabled starts taking part. A node that is neither, on a database a cluster uses,
     * is refused: its sessions would be written over the cluster's.
     *
     * @throws sptk::Exception  The node may not start: see above, and Coordinator::start().
     */
    void startup();

    /**
     * @brief Link to the other members that are running, found in the storage, in the background.
     *
     * Called once the listeners are open: the members link back to this node.
     */
    void rejoinInBackground();

    /**
     * @brief Make a client's session this node's before its CONNECT is completed here.
     *
     * A session is served by one node at a time (see Coordinator::claimSession()). When another node
     * that is running holds it, that node is asked to let it go - it disconnects the client, writes
     * out what the session holds and hands it over - and this waits for it. Nothing to do for a node
     * that is not in a cluster.
     *
     * @param clientId          Client id.
     * @return False when the session could not be had in time: the CONNECT is refused, and the
     *         client may try again.
     */
    [[nodiscard]] bool claimSession(const std::string& clientId);

    /**
     * @brief Give up this node's ownership marker for a session that is gone.
     *
     * The counterpart of claimSession(): a clean session ends at DISCONNECT and nothing else
     * removes the marker the claim script wrote. Nothing to do for a node that is not in a
     * cluster, or when another node owns the session.
     *
     * @param clientId          Client id.
     */
    void releaseSessionOwnership(const std::string& clientId);

    /**
     * @brief Perform an administrative action on a client session, routing it to its owner.
     *
     * The session ownership key names the node that serves the session. A request for another
     * node is sent over the cluster link as a client control request and waits for that node's
     * reply. When the named owner is not a live member, the session is claimed as an orphan and
     * the action is applied here to the stored session or its shared record.
     *
     * @param request           Action and parameters.
     * @return Outcome of the action, or an error naming the unreachable owner.
     */
    ClientControlResult clientControl(const ClientControlRequest& request);

    /**
     * @return This node's GUID.
     */
    [[nodiscard]] const std::string& nodeId() const
    {
        return m_nodeId;
    }

    /**
     * @brief Initiates the connection of this server to the cluster.
     *
     * This method performs the handshake process required to connect this server
     * to the cluster. It sets the current server mode to "Connecting", establishes
     * MQTT-level connections to all cluster nodes, and notifies all nodes about
     * the attachment of this server.
     */
    static void connectToCluster();

    /**
     * @brief Disconnects this server from the connected cluster.
     *
     * This method notifies all nodes within the cluster about the detachment
     * of this server by sending a DetachNode command. It is used to cleanly
     * deregister the server from the cluster and to update the state of all
     * nodes accordingly.
     */
    void detachCluster();

    /**
     * @brief Leave the cluster and close every link to the other nodes, before the server stops.
     *
     * The links this node opened keep receiving what the other nodes publish for as long as they
     * are open. Once the server has stopped delivering, a message arriving on one has nowhere to go.
     */
    void stop();

    /**
     * @brief Log a message
     * @param logPriority Log priority
     * @param output Callback returning log message
     */
    void logMessage(sptk::LogPriority logPriority, const sptk::Logger::OutputString& output) const;

    /**
     * @brief Count nodes matching the node name filter.
     * @param nodeNameFilter Regular expression to match node names, or empty string to match all nodes.
     * @return Number of matched nodes.
     */
    size_t   getConnectedNodeCount(const std::string& nodeNameFilter = {}) const;

    /**
     * @brief Check whether the node registry contains any nodes without taking a lock.
     * @return True when the node registry is not empty.
     */
    bool hasNodes() const noexcept
    {
        return m_connectedNodes.anyNodes();
    }
    /**
     * @brief Count registered cluster nodes matching the node name filter.
     * @param nodeNameFilter    Regular expression for node names, or empty to match all nodes.
     * @return Number of matching nodes in the node registry.
     */
    size_t   getClusterNodeCount(const std::string& nodeNameFilter = {}) const;

    /**
     * @brief Get a copy of the cluster configuration.
     * @return Cluster settings, including this node and its known peers.
     */
    CCluster getClusterSettings() const;

    /// Result of an authenticated remote node action.
    struct NodeActionResult
    {
        bool          m_success {false};
        sptk::String  m_error;
    };

    /**
     * @brief Answer a `cluster/hello` from the cluster user with this node's identity.
     *
     * The reply goes to the topic the request's Response Topic names, as a server publication:
     * the caller subscribes before asking, then verifies the GUID and shared database.
     */
    void answerHello(const std::shared_ptr<PublishMessage>& message) const;

    /// Execute an authenticated node action in the same accounts database (join, leave, retire).
    void acceptSharedJoin(const std::shared_ptr<PublishMessage>& message);

    /**
     * @brief Verify the target UUID and shared database, send a node action, and await its reply.
     *
     * The connection is made as the `cluster` user over TLS with the local node's keys, against
     * the peer certificate bundle - an address whose certificate is not trusted is refused here,
     * not at the target end.
     */
    NodeActionResult sendNodeAction(const sptk::String& hostPort, const sptk::String& targetNodeName,
                                    const sptk::String& expectedNodeId, const sptk::String& nodeAction = "join",
                                    const sptk::String& leaderNodeId = {});

    /**
     * @brief Request a connection to a named cluster node.
     * @param nodeName          Name of the node to connect.
     * @note This method is not implemented yet.
     */
    void connectClusterNode(std::string_view nodeName);

    /**
     * @brief Request disconnection from a named cluster node.
     * @param nodeName          Name of the node to disconnect.
     * @note This method is not implemented yet.
     */
    void disconnectClusterNode(std::string_view nodeName);

    /**
     * @brief Get the host of this cluster node.
     * @return Get the host of this cluster node.
     */
    sptk::Host getNodeHost() const;

    /**
     * @brief Get the manager of cluster-specific topics.
     * @return The manager of the cluster-specific topic.
     */
    const Topics& getClusterTopics() const
    {
        return m_clusterTopics;
    }

    /**
     * @brief Send a cluster command to each connected cluster node.
     * @param clusterCommand    Cluster command.
     * @param content           Optional message content.
     */
    void notifyAllNodes(Command clusterCommand, const std::string& content = {}) const;
    void notifyAccountsChanged() const;

    /// Tells the other nodes that the shared pre-shared key table changed, carrying the database
    /// clock of the change so a node already at that stamp can skip the read.
    void notifyPskKeysChanged(const std::string& cursor) const;

    /// Invites every connected node to re-read the managed behaviour policies.
    void notifyBehaviourPoliciesChanged() const;

    /// Invites every connected node to re-read the managed transformation policies.
    void notifyTransformationPoliciesChanged() const;
    void notifyUserChanged(char action, int64_t id, const std::string& username, const std::string& timestamp) const;

    /**
     * @brief Accepts and processes an incoming cluster message.
     *
     * @param publishMessage    The incoming message to be processed.
     * @param sender            The sender of the message.
     */
    void acceptClusterMessage(const SPublishMessage& publishMessage, const std::string& sender);

    /**
     * @brief Update a local effective topic filter and advertise the change to connected peers.
     * @param topicFilter       MQTT topic filter used by local client sessions.
     * @param subscribed        True to add the filter, false to remove it.
     */
    void updateLocalSubscription(std::string_view topicFilter, bool subscribed);

    /**
     * @brief Send a committed retained message change to every other node.
     *
     * Every node holds every retained message, whether or not anyone there is subscribed, so this
     * goes to all of them, apart from the subscriptions that route ordinary publications.
     *
     * @param topicName         Topic that changed.
     * @param record            The change, with its revision; an empty payload clears.
     */
    void publishRetained(const std::string& topicName, const RetainedMessages::Record& record) const;

    /**
     * @brief Queue a publication for another node into the link's outgoing envelope batch.
     *
     * A plain forwarded publication is packed together with whatever else is ready for the same
     * cluster link into one batch PUBLISH; a batch is not delayed waiting for more work.
     */
    void forwardPublish(const std::shared_ptr<ClientSession>& linkSession, const SPublishMessage& message, Qos qos, bool retain);

    /**
     * @brief The sessions that moved from this node whose subscriptions match the topic, and the
     *        nodes they moved to: a publication matching them goes there, naming them, until those
     *        nodes have subscribed for them. Each is (node name, client id).
     * @param topicName         Concrete topic.
     */
    [[nodiscard]] std::vector<std::pair<std::string, std::string>> movedSessionsMatching(std::string_view topicName);

    /**
     * @brief A message for a session this node has let go: send it on, naming the session, to the node
     *        it moved to. A delivery already chosen when the session was let go reaches it after.
     * @return False when the session has not moved from here, or the node it moved to is not linked.
     */
    [[nodiscard]] bool divertToMovedSession(const std::string& clientId, const SMessage& message);

    /**
     * @param topicName The topic of what is to be sent: the node has several links, and one carries it.
     * @return The session of the link the named node has to this one, which carries what it
     *         subscribed for; nullptr when there is none.
     */
    /**
     * @brief Open again, once a second, a link to a running member that this node has none to.
     *
     * Runs on the rejoin thread, after rejoin(), until stop().
     */
    void keepLinks();

    /**
     * @return How many connections this node has open to the named one; 0 when it has none. What
     * the Cluster Configuration screen shows beside a node: the links carry what this node
     * publishes for that node's subscribers.
     */
    [[nodiscard]] size_t linkCountOf(const std::string& nodeName) const;

    /**
     * @return How many cluster peers this node is connected to: the nodes that have at least one
     * open link to it. The Cluster Configuration screen shows this beside this node itself.
     */
    [[nodiscard]] size_t connectedPeerCount() const;

    [[nodiscard]] std::shared_ptr<ISubscriptionClient> linkFrom(const std::string& nodeName, std::string_view topicName) const;

    /**
     * @brief Keep a message sent here for a session that moved here, until its CONNECT has completed:
     *        until then it may not be sent anything - the CONNACK goes first.
     * @return False when the session has arrived already, and is to be delivered to at once.
     */
    bool holdForSession(const std::string& clientId, const SPublishMessage& message);

    /**
     * @brief A session's CONNECT has completed here: deliver what was kept for it.
     */
    void sessionArrived(const std::string& clientId, const std::shared_ptr<ISubscriptionClient>& session);

    /**
     * @return What keeps this node's retained messages in line with the cluster's, or nullptr when
     *         the node is not in a cluster.
     */
    [[nodiscard]] RetainedSync* retainedSync() const
    {
        return m_retainedSyncView.load();
    }

    /**
     * @brief Get a copy of a node's effective subscription filters.
     * @param nodeName          Name of the local node or a peer.
     * @return Local filters or the latest peer snapshot; an empty set for an unknown node.
     */
    /**
     * @brief Add exact-topic subscriptions advertised by peer nodes to a delivery match.
     *
     * Exact filters are not installed in the peer broker's Subscription tree: the advertised
     * filter sets are the routing table for them, and a match goes straight to the link that
     * carries the topic. Wildcard and shared filters still use the subscription tree.
     */
    void matchExactSubscriptions(std::string_view topicName, const PublishMessage& message, mqtt::SubscriptionIds& deliverToSessions) const;

    [[nodiscard]] std::set<std::string> getNodeSubscriptions(std::string_view nodeName) const;

    /**
     * @brief Get the names of nodes in the cluster node registry.
     * @return Registered node names.
     */
    [[nodiscard]] sptk::Strings getClusterNodesNames() const;
    /**
     * @brief Get the server that owns this cluster instance.
     * @return Owning server.
     */
    [[nodiscard]] Server*       getServer() const;

    /**
     * @return True while this node may serve clients: always for a node that is not in a cluster;
     *         for a cluster member, while it holds its client-service lease - while it can reach the
     *         shared storage (see Coordinator).
     */
    [[nodiscard]] bool isOnline() const
    {
        const auto* coordinator = m_coordinatorView.load();
        return coordinator == nullptr || coordinator->isOnline();
    }

    /**
     * @return This node's coordinator, or null while the node is not in a cluster.
     */
    [[nodiscard]] Coordinator* coordinator() const
    {
        return m_coordinatorView.load();
    }

    /**
     * @return How many publications other nodes have forwarded to this one. A node is sent only
     *         what its own clients subscribe to, so with no local subscriber this stays put.
     */
    [[nodiscard]] uint64_t forwardedMessagesReceived() const
    {
        return m_forwardedMessagesReceived.load(std::memory_order_relaxed);
    }

    /// Install the node-local handler for maintenance requests (pause, resume, local restore).
    void setMaintenanceHandler(std::function<MaintenanceReply(const std::string& action,
                                                               const std::string& payload)> handler);

    /**
     * @brief Send one maintenance request to another node and wait for its reply.
     *
     * Used by the backup/restore barrier for pause, resume and collection of local artefacts.
     * A node that is not linked fails immediately; a node that does not answer within timeout
     * fails with a message naming it.
     */
    [[nodiscard]] MaintenanceReply sendMaintenanceRequest(const std::string& nodeName,
                                                          const std::string& action,
                                                          const std::string& payload,
                                                          std::chrono::milliseconds timeout);

    /// Wait until retained-message commits queued before now have reached the shared storage.
    void flushRetained(std::chrono::milliseconds timeout);

private:
    mutable std::shared_mutex            m_mutex;                  ///< Mutex that protects access to internal data
    mutable std::shared_mutex            m_subscriptionMutex;      ///< Protects effective subscription snapshots.
    std::map<std::string, ClusterFilterSet> m_nodeSubscriptions;   ///< Effective filters advertised by each node.

    /// A session that moved from this node, until the node it went to has subscribed for it.
    struct MovedSession
    {
        std::string                           m_nodeName; ///< Where it went.
        std::vector<std::string>              m_filters;  ///< Its subscriptions, shared ones aside.
        std::chrono::steady_clock::time_point m_movedAt;
    };

    /// A message kept for a session that moved here, until its CONNECT completes.
    struct HeldMessage
    {
        SPublishMessage                       m_message;
        std::chrono::steady_clock::time_point m_heldAt;
    };

    std::mutex                                           m_movedMutex;    ///< Guards m_movedSessions and m_heldMessages.
    std::atomic_bool                                     m_hasMovedSessions {false}; ///< Updated under m_movedMutex.
    std::map<std::string, MovedSession>                  m_movedSessions; ///< By client id.
    std::map<std::string, std::vector<HeldMessage>>      m_heldMessages;  ///< By client id.
    std::map<std::string, std::chrono::steady_clock::time_point> m_arrivedSessions; ///< Moved here and connected, by client id.

    /// Forget the moved sessions the node has now subscribed for, all of whose filters it advertises.
    void forgetCoveredMoves(const std::string& nodeName);

    /// Apply advertised filter changes to the cluster link sessions from a peer.
    void applyNodeSubscriptions(const std::string& sender, const std::vector<std::pair<bool, std::string>>& changes);

    /// A forwarded publication waiting for the link's next outgoing batch.
    struct OutgoingPublish
    {
        SPublishMessage m_message;
        Qos             m_qos {Qos::Qos1};
        bool            m_retain {false};
    };

    /// Work for one cluster link session, and the batch sender that drains it.
    struct OutgoingBatch
    {
        std::shared_ptr<ClientSession> m_session;
        std::deque<OutgoingPublish>    m_items;
    };

    /// Pack ready publications into envelopes and post them to their cluster link sessions.
    void sendBatches();

    /// Build and post the envelopes for one link's ready items.
    void sendPublishBatch(const std::shared_ptr<ClientSession>& session, std::deque<OutgoingPublish>& items);

    /// Stop the envelope sender and wait for it.
    void stopBatchSender();

    /// Accept one forwarded publication on this node, as a direct linked message would.
    void acceptForwardedPublish(const SPublishMessage& publishMessage, const std::string& sender);

    /// Decode and dispatch an incoming envelope from another node.
    void processEnvelope(const SPublishMessage& message, const std::string& sender);

    mutable std::mutex                   m_batchMutex;              ///< Guards outgoing envelope queues.
    std::condition_variable              m_batchWorkAdded;          ///< Wakes the envelope sender.
    std::map<ClientSession*, OutgoingBatch> m_batchQueues;          ///< Per-link ready items.
    std::atomic<uint32_t>                m_envelopeSequence {0};    ///< Last envelope sequence number assigned.
    bool                                 m_stopBatchSender {false}; ///< Guarded by m_batchMutex.
    std::thread                          m_batchSender;             ///< Sends outgoing envelopes.

    ClusterFilterSet                     m_localSubscriptions;      ///< Effective local client filters.

    /// A change of this node's effective filters, waiting to be sent to the other nodes.
    struct SubscriptionChange
    {
        bool        m_subscribed;
        std::string m_filter;
    };
    std::vector<SubscriptionChange> m_pendingSubscriptionChanges; ///< Guarded by m_subscriptionMutex.
    std::vector<SNode>              m_pendingSnapshots;           ///< Nodes owed a full snapshot; guarded by m_subscriptionMutex.
    std::condition_variable_any       m_subscriptionWorkAdded;      ///< Wakes the subscription sender.
    bool                            m_stopSubscriptionSender {false}; ///< Guarded by m_subscriptionMutex.
    std::thread                     m_subscriptionSender;         ///< Sends snapshots and changes to the other nodes.
    std::atomic<uint64_t>           m_forwardedMessagesReceived {0}; ///< Publications other nodes forwarded here.
    Server*                              m_server;                 ///< Server.
    std::shared_ptr<Settings>            m_settings;               ///< Server settings.
    std::shared_ptr<SubscriptionManager> m_subscriptionManager;    ///< Subscription manager.
    std::shared_ptr<sptk::LogEngine>     m_logEngine;              ///< Log engine.
    SServerNode                          m_thisNode;               ///< This node settings.
    ServerNodes                          m_connectedNodes;         ///< Connected nodes
    Topics                               m_clusterTopics;          ///< Cluster topics.
    SSubscriptionClient                  m_subscriptionClient;     ///< Cluster subscription client.
    sptk::Flag                           m_attachResponseReceived; ///< Flag: Attach request response received.
    std::mutex                           m_coordinatorMutex;       ///< Guards creating m_coordinator.
    std::unique_ptr<Coordinator>         m_coordinator;            ///< Created when the node first joins a cluster.
    std::atomic<Coordinator*>            m_coordinatorView {nullptr}; ///< m_coordinator, read without the lock.
    std::unique_ptr<RetainedSync>        m_retainedSync;           ///< Created with m_coordinator.
    std::atomic<RetainedSync*>           m_retainedSyncView {nullptr}; ///< m_retainedSync, read without the lock.
    std::string                          m_nodeId;                 ///< This node's GUID.
    std::string                          m_reportedVersion;        ///< XMQ version this node reports in cluster handshakes.
    std::thread                          m_rejoinThread;           ///< Links to the other members after startup(), then keeps the links.
    std::atomic<bool>                    m_stopping {false};       ///< Set by stop(): rejoining gives up.
    std::atomic<bool>                    m_detaching {false};      ///< Set by detachCluster(): keepLinks() must not open links.
    std::mutex                           m_linkMutex;              ///< Guards opening links against a detach in progress.
    std::mutex                           m_connectMutex;           ///< Serialises link opening, so two paths do not both connect the same peer.
    std::atomic_size_t                   m_activeLinkCallbacks {0}; ///< Link messages being dispatched into this cluster.

    /// A session another node asked for, to be let go of: client id and the asking node's GUID.
    using ReleaseRequest = std::pair<std::string, std::string>;
    /// One outstanding cluster client control request.
    struct PendingClientControl
    {
        sptk::Semaphore    ready;
        ClientControlResult result;
    };
    mutable std::mutex                                         m_clientControlMutex;
    std::map<std::string, std::shared_ptr<PendingClientControl>> m_clientControlPending; ///< Guarded by m_clientControlMutex.
    std::atomic_uint64_t                                       m_clientControlSerial {0}; ///< Request id serial.

    /// One outstanding cluster maintenance request.
    struct PendingMaintenance
    {
        sptk::Semaphore ready;
        MaintenanceReply reply;
    };
    mutable std::mutex                                            m_maintenanceMutex;
    std::function<MaintenanceReply(const std::string&, const std::string&)> m_maintenanceHandler; ///< Guarded by m_maintenanceMutex.
    std::map<std::string, std::shared_ptr<PendingMaintenance>>    m_maintenancePending; ///< Guarded by m_maintenanceMutex.
    std::atomic_uint64_t                                          m_maintenanceSerial {0};

    std::mutex                    m_barrierMutex;
    std::condition_variable       m_barrierWake;
    bool                          m_barrierStopping {false};
    bool                          m_barrierPaused {false};
    std::chrono::steady_clock::time_point m_barrierDeadline;
    std::thread                   m_barrierWatch;
    std::mutex                           m_releaseMutex;           ///< Guards the release queue.
    std::condition_variable              m_releaseAdded;           ///< Wakes the release worker.
    std::deque<ReleaseRequest>           m_releaseRequests;        ///< Guarded by m_releaseMutex.
    std::deque<std::function<void()>>    m_sessionTasks;           ///< Adoption and the like; guarded by m_releaseMutex.

    /**
     * @brief Run work on the release worker, after what is queued there.
     * @param task              The work.
     */
    void queueSessionTask(std::function<void()> task);

    /**
     * @brief Adopt sessions of nodes that are gone, which the coordinator gave this node: each one
     *        nobody running holds is loaded here, offline, its subscriptions advertised, so that it
     *        goes on receiving until its client returns.
     * @param clientIds         Client ids.
     */
    void adoptSessions(const std::vector<std::string>& clientIds);

    /**
     * @brief Let go of every session this node holds that the storage says another node serves now.
     *
     * After this node was offline longer than its lease: its sessions were handed out meanwhile, and
     * holding them too would give each two owners.
     */
    void dropSessionsOwnedElsewhere();
    std::thread                          m_releaseWorker;          ///< Lets sessions go, off the link's thread.

    /**
     * @brief The release worker: lets each requested session go and hands it over.
     */
    void releaseSessions();

    /**
     * @brief Stop the release worker and wait for it.
     */
    void stopReleaseWorker();

    /**
     * @brief Link to a member that is running, which links this node to the rest.
     */
    void rejoin();

    /**
     * @return True when the shared storage holds a cluster, with or without this node.
     */
    [[nodiscard]] bool clusterExists() const;

    /**
     * @brief Create the coordinator if there is none yet: the node has just become part of a cluster.
     * @return The coordinator.
     * @throws sptk::Exception  The node has no shared storage: a cluster is not possible without it.
     */
    Coordinator& coordinatorForCluster();

    /**
     * @brief Start taking part in coordination: admit this node, if it is not a member, and run.
     *
     * Called on both sides of a join, and again by every later one; only the first does anything.
     */
    void startCoordinator();

    /**
     * @brief Connect to all nodes on the MQTT level
     */
    void mqttConnectAllNodes();

    /**
     * @brief Establish a peer connection and send the local subscription snapshot.
     * @param nodeSettings      Configuration of the peer to connect.
     * @return Connected peer, or null for this node or a failed connection.
     */
    SNode connectNode(const CServerNode& nodeSettings);
    /**
     * @brief Find a node in the cluster node registry.
     * @param nodeName          Name of the node to find.
     * @return Registered node, or null when no node matches.
     */
    SNode findClusterNode(const std::string& nodeName) const;
    /**
     * @brief Update cluster settings from the current node registry.
     * @note The caller must protect the registry with m_mutex.
     */
    void  updateClusterInfo() const;
    /**
     * @brief Register a connected peer and update the cluster settings.
     * @param node              Peer to register; disconnected peers are ignored.
     */
    void  registerConnectedNode(const SNode& node);
    /**
     * @brief Mark a registered peer offline and update the cluster settings.
     * @param node              Peer that is no longer connected.
     */
    void  deregisterConnectedNode(const SNode& node);
    /**
     * @brief Disconnect a peer and discard its advertised subscription snapshot.
     * @param node              Peer to disconnect and mark offline.
     */
    void  disconnectNode(const SNode& node);
    /**
     * @brief Subscribe to local effective filters on a peer and send their full snapshot.
     * @param node              Connected peer receiving the filters and snapshot.
     */
    void publishSubscriptionSnapshot(const SNode& node);

    /**
     * @brief The subscription sender: sends queued snapshots and changes, in the order they were made.
     *
     * One thread for both, so that a snapshot and the changes after it reach a node in that order:
     * a change sent ahead of an older snapshot would be wiped out by it. It also takes the network
     * out of the path of a client's SUBSCRIBE, and turns a burst of subscriptions into a few
     * messages rather than one per filter.
     */
    void sendSubscriptions();

    /**
     * @brief Stop the subscription sender and wait for it.
     */
    void stopSubscriptionSender();

    /**
     * @brief A cluster message carrying encoded retained records.
     * @param payload           Records, as RetainedMessages::encode() writes them.
     * @return the message.
     */
    [[nodiscard]] SPublishMessage retainedMessage(const sptk::Buffer& payload) const;

    /**
     * @brief Process the received join request message.
     * @param message The join request message.
     */
    void onAttachNodeRequest(const SPublishMessage& message);

    /**
     * @brief Process the received join response message.
     * @param message The join response message.
     */
    void onAttachNodeResponse(const SPublishMessage& message);

    /**
     * @brief Process the received detach request message.
     * @param message The detach request message.
     */
    void onDetachNodeRequest(const SPublishMessage& message);

    /**
     * @brief Process the received detach response message.
     * @param message The detach request message.
     */
    void onDetachNodeResponse(const SPublishMessage& message);

    /**
     * @brief Request to disconnect the client from the broker.
     * @param message           Contains the client name.
     * @param sender            Message sender.
     */
    void onDisconnectClientRequest(const SPublishMessage& message, const std::string& sender) const;

    /**
     * @brief Send a client control request to another node and wait for its reply.
     * @param nodeName          Owner node name.
     * @param request           Action and parameters.
     * @return Reply from the owner, or an error when the node is unreachable or silent.
     */
    ClientControlResult sendClientControl(const std::string& nodeName, const ClientControlRequest& request);

    /// Incoming client control request from another node; executed on the owner and answered.
    void onClientControlRequest(const SPublishMessage& message, const std::string& sender);

    /// Incoming maintenance request from another node.
    void onMaintenanceRequest(const SPublishMessage& message, const std::string& sender);

    /// Reply to an outstanding sendMaintenanceRequest().
    void onMaintenanceResponse(const SPublishMessage& message);

    /// Watchdog that resumes a node whose barrier pause was not released in time.
    void watchMaintenancePause();

    void setBarrierPauseDeadline(std::chrono::milliseconds timeout);
    void clearBarrierPause();

    /// Reply to an outstanding sendClientControl() request.
    void onClientControlReply(const SPublishMessage& message);

    /**
     * @brief Accept the incoming cluster message.
     * @param message           Cluster message.
     * @param sender            Sender of the message.
     */
    void   processClusterMessage(const SPublishMessage& message, const std::string& sender);
    /**
     * @brief Count nodes matching a name filter without acquiring the cluster mutex.
     * @param nodes             Node registry to filter.
     * @param nodeNameFilter    Regular expression for node names, or empty to count the cluster registry.
     * @return Number of matching nodes.
     * @note The caller must protect the registry with m_mutex.
     */
    size_t getNodeCountUnlocked(const ServerNodes& nodes, const std::string& nodeNameFilter) const;

    /**
     * @brief Deserialize a cluster message payload into a configuration object.
     * @tparam T                Object type providing a load method for a document root.
     * @param message           Message containing the serialized object.
     * @return Object loaded from the message payload.
     */
    template<typename T>
    T deserializeMessage(const SPublishMessage& message)
    {
        sptk::xdoc::Document document;
        document.load(message->payload());
        T result;
        result.load(document.root());
        return result;
    }
};


using SCluster = std::shared_ptr<Cluster>;

} // namespace cluster
} // namespace xmq
