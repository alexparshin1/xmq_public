/*
╔══════════════════════════════════════════════════════════════════════════════╗
║                       XMQ Message QUEUE                                      ║
╟──────────────────────────────────────────────────────────────────────────────╢
║  copyright            © 1999-2026 by Alexey Parshin                          ║
║  email                alexeyp@gmail.com                                      ║
║  code review          2026/02/06                                             ║
╟──────────────────────────────────────────────────────────────────────────────╢
║  This Source Code Form is subject to the terms of the Mozilla Public         ║
║  License, v. 2.0. If a copy of the MPL was not distributed with this         ║
║  file, You can obtain one at https://mozilla.org/MPL/2.0/.                   ║
╚══════════════════════════════════════════════════════════════════════════════╝
*/

#include "ClientSession.h"
#include "server/ReliableMessageStore.h"
#include "Server.h"
#include "SparkplugPayload.h"
#include "base/LatencyTrace.h"
#include "base/MessageProperties.h"
#include "base/ProtocolException.h"
#include "base/ReasonCode.h"
#include "common/ConnectMessage.h"
#include "common/DisconnectMessage.h"
#include "common/SubscribeAckMessage.h"
#include "common/mqtt/FixedHeader.h"
#include "common/mqtt/FrameTypeTests.h"
#include "common/mqtt/PublishMessage.h"
#include "server/MessageDelivery.h"
#include "storage/StorageBackend.h"
#include <algorithm>
#include <cstring>
#include <format>
#include <utility>

using namespace std;
using namespace sptk;
using namespace xmq;

namespace {

/**
 * @brief Whether a topic or filter belongs to the broker itself and is named without a mount
 *        prefix.
 *
 * $SYS and $cluster topics are the broker's own: mounting them would hide the broker's metrics
 * and cluster state from every mounted client. A shared subscription names its filter after
 * "$share/<group>/", so a reserved filter is looked for there as well.
 */
bool isReservedUnmountedFilter(const Topic* topic)
{
    if (topic == nullptr)
    {
        return false;
    }
    if (topic->isSystem() || topic->isCluster())
    {
        return true;
    }
    if (!topic->isShared())
    {
        return false;
    }
    const auto filter = topic->filterName();
    const auto startsWithCI = [filter](const string_view prefix)
    {
        return filter.size() >= prefix.size() &&
               strncasecmp(filter.data(), prefix.data(), prefix.size()) == 0;
    };
    return startsWithCI("$sys/") || startsWithCI("$cluster/");
}

/**
 * @brief The broker-side name of a topic or filter a client on a mounted listener named.
 *
 * The mount prefix is attached to the start of the client's filter, except for the broker's own
 * $SYS/$cluster filters, which keep the name the broker gives them. A shared subscription is
 * "$share/<group>/<filter>": the prefix goes in front of the filter, after the group, so the
 * subscription stays a shared subscription - mounting in front of "$share" would turn it into an
 * ordinary topic under the mount prefix and lose the shared group.
 */
string mountedFilterName(const Topic* topic, const string_view mount)
{
    const auto name = topic->name();
    if (mount.empty() || isReservedUnmountedFilter(topic))
    {
        return string(name);
    }
    if (topic->isShared())
    {
        const auto prefixLength = 7 + topic->shareGroupName().size() + 1; // "$share/" + group + "/"
        if (prefixLength <= name.size())
        {
            return string(name.substr(0, prefixLength)) + string(mount) + string(name.substr(prefixLength));
        }
    }
    return string(mount) + string(name);
}

/**
 * @brief The topic as the client named it: a mounted listener's prefix stripped from the
 *        broker-side topic. Used where the broker reports what a client did - extension events
 *        and message taps - because the client never sees the prefix.
 */
string_view clientFacingTopicName(const Topic* destination, const string_view mount)
{
    if (destination == nullptr)
    {
        return {};
    }
    const string_view name = destination->name();
    if (!mount.empty() && name.size() > mount.size() && name.starts_with(mount))
    {
        return name.substr(mount.size());
    }
    return name;
}
/**
 * @brief The exchange buffer the inline send path flushes through, one for each thread.
 *
 * Threads keep emptying a buffer into their own exchange, the way the send workers do. A thread
 * that flushes through send() twice in a row reuses the one it has.
 */
std::unique_ptr<sptk::Buffer>& inlineSendExchangeBufferPtr()
{
    thread_local std::unique_ptr<sptk::Buffer> buffer = std::make_unique<sptk::Buffer>();
    return buffer;
}

/// What one publication counts against a session's queue limit: its payload and its topic, as
/// MessageQueue counts them, so that the two numbers are the same number.
uint64_t publishedBytes(const SMessage& message)
{
    const auto publish = std::dynamic_pointer_cast<mqtt::PublishMessage>(message);
    if (!publish)
    {
        return 0;
    }
    uint64_t bytes = publish->payload().size();
    if (const auto* destination = publish->destination(); destination != nullptr)
    {
        bytes += destination->name().size();
    }
    return bytes;
}

void failReliableCommit(const SClientSession& session, const shared_ptr<ServerConnectionExt>& connection,
                        const exception_ptr&  failure)
{
    try { rethrow_exception(failure); }
    catch (const exception& e)
    {
        session->server().logMessage(LogSubject::SessionErrors, LogPriority::Error, std::string(e.what()) + ".");
    }
    session->closeSession(connection);
}
} // namespace


#ifdef min
#undef min
#endif

namespace {
// A CONNACK with its properties fits; anything larger grows the buffer, which then keeps what it grew to.
constexpr size_t initialWriteBufferSize = 128;

// A deadline the session is not waiting on. The session's timer is armed at the earliest of the
// deadlines that are not this.
constexpr sptk::DateTime::time_point noDeadline{};
} // namespace

ClientSessionSerial ClientSession::m_serial;

ClientSession::ClientSession(Server*                          server,
                             const SConnectMessageParameters& connectMessageParameters,
                             const SMessageProperties&        connectMessageProperties,
                             const bool                       encrypted)
    : ClientConnection(server, server->getTopicManager(), connectMessageParameters, connectMessageProperties, encrypted)
{
    const auto settings = server->getSettings();
    m_logPublishMessages = settings->logSubjectEnabled(LogSubject::Publish, LogPriority::Debug);

    int64_t maxInflightMessages = 32768;
    if (connectMessageProperties)
    {
        (void) connectMessageProperties->getProperty(Property::ReceiveMaximum, maxInflightMessages);
    }

    // The server's own cap, which the configuration sets: a client may ask for fewer unacknowledged
    // messages than the server allows, never for more. Without it the window was whatever the client
    // sent, 32768 when it sent nothing - so a subscriber that never acknowledged could hold 32768
    // messages of the node's memory before a single one had to wait.
    if (const auto configured = settings->m_queue_limits.m_max_inflight_messages.asInteger();
        configured > 0 && maxInflightMessages > configured)
    {
        maxInflightMessages = configured;
    }
    setInflightLimit(static_cast<uint16_t>(maxInflightMessages));

    // The byte twin of that window: the server cap on payload and topic bytes in flight, which the
    // client cannot raise and is not announced as an MQTT property. Zero means no limit.
    const auto& queueLimits = settings->m_queue_limits;
    setInflightByteLimit(queueLimits.m_max_inflight_bytes.isNull()
                             ? 0
                             : static_cast<uint64_t>(queueLimits.m_max_inflight_bytes.asInteger()));

    // The broker-wide byte counter this session's queue reports to, so the limit the server
    // enforces sees every byte every session holds.
    setBrokerMemory(server->getBrokerMemory());

    // And the queue behind that window, which had no bound at all.
    setQueueLimits(static_cast<uint32_t>(queueLimits.m_max_size.asInteger()),
                   static_cast<uint64_t>(queueLimits.m_max_bytes.isNull() ? 0 : queueLimits.m_max_bytes.asInteger()));

    if (connectMessageProperties)
    {
        int64_t maxPacketSize = 0;
        (void) connectMessageProperties->getProperty(Property::MaximumPacketSize, maxPacketSize);
        setMaximumPacketSize(maxPacketSize);
    }
}

std::shared_ptr<ClientSession> ClientSession::factory(Server*                          server,
                                                      const SConnectMessageParameters& connectMessageParameters,
                                                      const SMessageProperties&        connectMessageProperties,
                                                      const bool                       encrypted)
{
    auto session = make_shared<ClientSession>(server, connectMessageParameters, connectMessageProperties, encrypted);
    if (connectMessageParameters && !connectMessageParameters->getClientId().empty() && connectMessageParameters->m_cleanSession == 0)
    {
        session->persist();
    }
    return session;
}

std::shared_ptr<ClientSession> ClientSession::factory(Server*                          server,
                                                      const SConnectMessageParameters& connectMessageParameters,
                                                      const SMessageProperties&        connectMessageProperties,
                                                      Variant                          sessionRecord,
                                                      RecordFields                     messages,
                                                      std::vector<std::string>         qos2Keys)
{
    auto session = make_shared<ClientSession>(server, connectMessageParameters, connectMessageProperties);
    if (connectMessageParameters && !connectMessageParameters->getClientId().empty() && connectMessageParameters->m_cleanSession == 0)
    {
        session->setPrefetchedSession(std::move(sessionRecord));
        session->setPrefetchedMessages(std::move(messages));
        session->setPrefetchedQos2Keys(std::move(qos2Keys));
        session->persist();
    }
    return session;
}

ClientSession::~ClientSession() noexcept
{
    const unique_lock lock(m_mutex);

    m_sessionState.store(SessionState::Gone, std::memory_order_relaxed);
    // Read without the server lock: a session a caller still holds can outlive its server (tests do
    // exactly that), and calling unwatch on a destroyed server locks a destroyed mutex. Stopping
    // the server has already cleared the flag on every session it watched.
    if (m_connectTimeoutWatched.load(std::memory_order_acquire))
    {
        serverUnlocked().unwatchConnectTimeout(this);
    }
    if (m_sessionTimerEvent)
    {
        if (const auto timer = serverUnlocked().getTimer())
        {
            timer->cancel(m_sessionTimerEvent);
        }
        else
        {
            m_sessionTimerEvent->cancel();
        }
    }

    if (isCleanSession())
    {
        unsubscribeAllUnlocked();
    }
}

void ClientSession::loadSession(const std::string& /*clientId*/)
{
    // Not yet implemented.
}

void ClientSession::clearSession(const SConnectMessage& connectMessage)
{
    const unique_lock lock(m_mutex);

    // TODO: Decide if remove persistent data
    // removePersistentData();

    clearSessionUnlocked();

    // MQTT 5 only: a v3 keep alive is tolerated at 1.5x what the client stated, never shortened,
    // so v3 callers pass 0 for the ceiling.
    const auto& settings = serverUnlocked().getSettings();
    const auto  maxKeepAlive = connectMessage->getParameters()->m_protocolVersion == ProtocolVersion::MqttV5
        ? static_cast<uint16_t>(settings->m_server_limits.m_max_keepalive.asInteger())
        : 0;
    applyConnectParametersUnlocked(connectMessage->getParameters(), maxKeepAlive);
    setConnectPropertiesUnlocked(connectMessage->getProperties());
    // The client is back, so any will left by the connection that ended is not due any more.
    cancelPendingWillUnlocked();
}

void ClientSession::clearSession()
{
    const unique_lock lock(m_mutex);
    clearSessionUnlocked();
}

/**
 * Clears the session without acquiring a lock.
 *
 * This function is used to clear the session when the lock is already held.
 * It cancels any pending session expiration events, removes existing subscriptions,
 * and clears messages queued for delivery.
 */
void ClientSession::clearSessionUnlocked()
{
    // The session is not waiting to expire any more. The timer event stays as it is: it will fire,
    // find nothing due, and arm itself at whatever this session waits on next.
    m_sessionExpirationDeadline = noDeadline;

    // Remove existing subscriptions to prevent further message delivery
    unsubscribeAllUnlocked();

    // Clean messages queued for delivery to prevent stale messages
    if (const auto& queue = getInflightQueueUnlocked())
    {
        queue->clear();
    }
}

void ClientSession::continueSession(const SConnectMessage& connectMessage)
{
    if (const auto isCleanSession = initializeSessionContinuation(connectMessage);
        !isCleanSession)
    {
        // Before anything is sent: a message that expired while the session was away must not be
        // delivered late, and its record should not survive the reconnect either. Nothing queued
        // has gone out yet - what was in flight was put back to waiting when the session closed,
        // and what arrived since was queued to a send that did nothing.
        pruneExpiredMessages(true);

        const unique_lock lock(m_mutex);
        if (const auto& queue = getInflightQueueUnlocked())
        {
            queue->sendWaitingMessages(
                [this](const SMessageDispatch& messageDispatch)
                {
                    sendMessageUnlocked(*messageDispatch);
                });
        }
    }
    // No retained messages here. MQTT sends them in answer to SUBSCRIBE only, and a resumed session
    // has its subscriptions without one. Sending them here also crashed the broker: it ran under
    // m_mutex, and a QoS 1/2 delivery to a persistent session takes that mutex again via server().
    scheduleIdleDisconnect();
}

bool ClientSession::initializeSessionContinuation(const SConnectMessage& connectMessage)
{
    const unique_lock lock(m_mutex);

    // The client is back, so the session no longer expires.
    m_sessionExpirationDeadline = noDeadline;

    // MQTT 5 only: a v3 keep alive is tolerated at 1.5x what the client stated, never shortened,
    // so v3 callers pass 0 for the ceiling.
    const auto& settings = serverUnlocked().getSettings();
    const auto  maxKeepAlive = connectMessage->getParameters()->m_protocolVersion == ProtocolVersion::MqttV5
        ? static_cast<uint16_t>(settings->m_server_limits.m_max_keepalive.asInteger())
        : 0;
    applyConnectParametersUnlocked(connectMessage->getParameters(), maxKeepAlive);
    setConnectPropertiesUnlocked(connectMessage->getProperties());
    // A will waiting out its delay belongs to the connection that ended; this client came back
    // before it was due, which is what the delay is for.
    cancelPendingWillUnlocked();

    return isCleanSession();
}

void ClientSession::closeSession()
{
    (void) closeSession({});
}

void ClientSession::registerConnectedClient(SystemStatistics& statistics, const bool existingSessionIsClean)
{
    const unique_lock accountingLock(m_accountingMutex);
    bool              countConnection = false;
    {
        const unique_lock lock(m_mutex);
        // The peer may have gone away while authentication or CONNACK was in progress.
        if (isConnected())
        {
            m_connectedAt.store(std::time(nullptr), std::memory_order_relaxed);
            if (!m_statisticsRegistered)
            {
                m_statisticsRegistered = true;
                countConnection = true;
            }
        }
    }
    // The metrics scanner publishes while holding its mutex, and publishing can take a
    // session lock. Never enter it while holding this session's lock.
    if (countConnection)
    {
        statistics.registerConnectedClient(false, existingSessionIsClean);
        // The listener count moves with the statistics count: this flip of m_statisticsRegistered
        // is the one place a counted connection begins, and closeSession()'s matching flip is the
        // one place it ends. A session restored by a takeover does not flip here, so it is not
        // counted twice.
        if (const auto connection = getConnection())
        {
            server().registerListenerConnection(connection->listenerKey(), 1);
        }
    }
}

namespace {

/// Thrown from handleMessage() when the handler itself closed the session - the publish rate
/// limit's disconnect action. The receive pass catches it and stops: what is left in the read
/// buffer belongs to a connection the broker has just closed.
struct SessionClosedInHandler final
{
};

vector<pair<weak_ptr<Subscription>, SMessage>> unacknowledgedSharedIn(const MessageQueue& queue)
{
    vector<pair<weak_ptr<Subscription>, SMessage>> messages;
    queue.forEach([&messages](const SMessageDispatch& dispatch)
    {
        const auto delivery = dynamic_pointer_cast<MessageDelivery>(dispatch);
        if (delivery && delivery->m_flags.getQos() == Qos::Qos1)
        {
            for (const auto& sharedSubscription: delivery->sharedSubscriptions())
            {
                messages.emplace_back(sharedSubscription, delivery->message());
            }
        }
    });
    return messages;
}

} // namespace

bool ClientSession::closeSession(const std::shared_ptr<ServerConnectionExt>& expectedConnection)
{
    auto        notifyHangup = false;
    auto        countedConnectionClosed = false;
    auto        countedConnectionWasClean = false;
    unique_lock accountingLock(m_accountingMutex);

    // Taken here rather than after the lock, because clearConnection() below takes the connection -
    // and with it the address - away. Empty client id means there was nothing to disconnect.
    std::string disconnectedClientId;
    std::string disconnectedUsername;
    std::string disconnectedAddress;
    std::string disconnectedListenerKey;
    bool        disconnectedTls = false;
    int         disconnectedProtocolVersion = 0;
    bool        disconnectedClusterSession = false;
    std::time_t disconnectedConnectedAt = 0;
    uint8_t     disconnectedInitiator = 0;
    uint8_t     disconnectedReasonCode = 0;

    // QoS 1 messages shared subscriptions chose this session for and it did not acknowledge: when
    // the session ends with them, they go to other members - MQTT 5, section 4.8.2. A QoS 2 message
    // is bound to the session it was chosen for, and goes with it.
    vector<pair<weak_ptr<Subscription>, SMessage>> unacknowledgedShared;

    {
        const unique_lock lock(m_mutex);

        if (expectedConnection && getConnection() != expectedConnection)
        {
            // Overtaken by a takeover: the session has moved to a connection this close was never
            // about. Tearing it down here would drop the socket the reconnect is using.
            //
            // Said out loud, because the caller has bookkeeping of its own to skip. It used to run
            // that regardless, and a takeover landing between its own check and this one then took
            // the session out of the manager - the session the new connection was already using.
            return false;
        }

        // Nothing to keep alive without a client. The keep-alive deadline is read from the session
        // rather than stored, so there is nothing to clear but the session's connected state, which
        // the close below takes care of.

        if (isConnected())
        {
            // The exchange is over: a late answer arriving after this point must not send AUTH
            // packets or finish a connect nobody will read.
            clearEnhancedExchange();
            clearRecheckCredential();
            {
                const auto lock = std::scoped_lock(m_receiveActionsMutex);
                m_receiveActions.clear();
            }

            if (m_statisticsRegistered)
            {
                m_statisticsRegistered = false;
                countedConnectionClosed = true;
                countedConnectionWasClean = isCleanSession();
            }
            BaseClientSession::closeSession();

            if (isCleanSession())
            {
                if (const auto& queue = getInflightQueueUnlocked())
                {
                    unacknowledgedShared = unacknowledgedSharedIn(*queue);
                    queue->clear();
                }
                clearSessionUnlocked();
            }
            else
            {
                if (const auto& queue = getInflightQueueUnlocked())
                {
                    queue->rescheduleMessagesWaitingForAck();
                }
            }

            // Read before the connection is dropped: the hangup state lives on the connection, and
            // clearConnection() takes the answer with it. Getting this order wrong silently stops
            // the last will from ever being published.
            notifyHangup = isHangup();

            // Every way a session ends passes through here - a DISCONNECT packet, a lost socket, a
            // keep-alive that expired, a takeover, the broker stopping - which is why the event is
            // raised here and not in the handler for one of them. It used to be raised only for the
            // DISCONNECT packet, so an observer saw sessions that began and never ended.
            disconnectedClientId = getClientIdUnlocked();
            disconnectedUsername = getUsername();
            disconnectedProtocolVersion = static_cast<int>(getProtocolVersion());
            disconnectedClusterSession = isClusterSession();
            disconnectedConnectedAt = connectedAt();
            disconnectedInitiator = disconnectInitiator();
            disconnectedReasonCode = disconnectReasonCode();
            if (const auto& connection = getConnection())
            {
                disconnectedAddress = std::string(connection->address());
                disconnectedListenerKey = connection->listenerKey();
                disconnectedTls = connection->isEncrypted();
            }

            m_lastCloseNamedItsConnection.store(expectedConnection != nullptr, std::memory_order_relaxed);
            clearConnection();
        }

        serverUnlocked().unwatchConnectTimeout(this);
        scheduleExpiration();
        setSessionStateUnlocked(isCleanSession() ? SessionState::Gone : SessionState::Detached);
    }

    if (countedConnectionClosed)
    {
        if (auto* statistics = serverUnlocked().systemStatistics())
        {
            statistics->registerDisconnectedClient(countedConnectionWasClean);
        }
        // The same flip that unregistered the session from the statistics decrements the listener
        // count: a connection that was counted when it began is counted out when it ends. Port 0
        // - a connection with no listener - is ignored, as registerListenerConnection() ignores it.
        serverUnlocked().registerListenerConnection(disconnectedListenerKey, -1);
    }
    accountingLock.unlock();

    // server() locks, so this waits for the same release handleConnectionHangup() does.
    if (!disconnectedClientId.empty())
    {
        server().extensions().publishEvent(XMQ_EVENT_CLIENT_DISCONNECTED, disconnectedClientId,
                                           disconnectedUsername, {}, 0, 0, false,
                                           {{ExtensionHost::remoteAddressAttribute, disconnectedAddress}});
        if (!disconnectedClusterSession)
        {
            MqttAddonLifecycleEvent event;
            event.connected = false;
            event.clientId = disconnectedClientId;
            event.username = disconnectedUsername;
            event.sourceIp = disconnectedAddress;
            event.listenerPort = listenerPortFromKey(disconnectedListenerKey);
            event.tlsConnection = disconnectedTls;
            event.mqttVersion = disconnectedProtocolVersion;
            event.disconnectInitiator = disconnectInitiatorName(disconnectedInitiator);
            event.disconnectReasonCode = disconnectReasonName(disconnectedInitiator, disconnectedReasonCode);
            const auto connectedAtSeconds = disconnectedConnectedAt != 0 ? disconnectedConnectedAt : std::time(nullptr);
            event.timeElapsedSinceConnectMs = std::max<int64_t>(0, static_cast<int64_t>(std::time(nullptr) - connectedAtSeconds) * 1000);
            server().reportClientLifecycleEvent(event);
        }
    }

    // handleConnectionHangup() uses the locking accessors (server(), prefix(), getLastWillMessage()),
    // so it must be called after m_mutex is released - shared_mutex is not recursive.
    if (notifyHangup)
    {
        handleConnectionHangup();
    }

    if (!unacknowledgedShared.empty())
    {
        if (const auto subscriptionManager = server().getSubscriptionManager())
        {
            subscriptionManager->reassignShared(unacknowledgedShared, this);
        }
    }

    return true;
}

void ClientSession::postRetainedMessages(const std::shared_ptr<Subscription>& subscription,
                                         SessionSubscription*                 connectionSubscription,
                                         const bool                           subscriptionExisted)
{
    if (connectionSubscription == nullptr)
    {
        return;
    }

    const auto subscriptionOptions = connectionSubscription->options();

    const auto retainHandling = static_cast<SubscribeRetainHandling>(subscriptionOptions.m_retainHandling);
    if (retainHandling == SubscribeRetainHandling::DoNotRetain)
    {
        return;
    }
    // "Only if the subscription does not currently exist" - not "only if nothing retained was sent
    // yet", which is what this checked: a subscription made before anything was retained re-sent it
    // on every repeated SUBSCRIBE.
    if (retainHandling == SubscribeRetainHandling::RetainIfNew && subscriptionExisted)
    {
        return;
    }

    // One retained message per matching topic, and the topic is the one it was published to. A
    // wildcard subscriber used to get a single message named after its own filter, because the
    // payload was kept on the subscription rather than on the topic.
    auto& server = serverUnlocked();
    const bool checkSource = server.getSettings()->m_server_limits.m_check_retain_source.asBool();
    server.getSubscriptionManager()->retainedMessages().forEachMatching(
        subscription->fullName(),
        [this, &server, &subscriptionOptions, checkSource](const std::string& topicName, const RetainedMessages::Record& record)
        {
            // A retained message may be delivered long after its publisher disconnected. With the
            // policy on, its right to publish is checked again now: a permission revoked since the
            // publication hides the message without clearing it, so restoring the permission brings
            // it back.
            if (checkSource && !server.mayRetainSource(record.m_sourceClientId, server.getTopic(topicName)))
            {
                return;
            }
            // The retained message is stored under the topic its publisher mounted it to, but this
            // session is a mounted one: the prefix is stripped for delivery, the way every other
            // message sent to it is. A publisher that mounted nothing (or a message stored without
            // the prefix) is delivered under its own name.
            const auto&  mount = mountPoint();
            const string deliveredName =
                !mount.empty() && topicName.size() > mount.size() &&
                        std::string_view(topicName).substr(0, mount.size()) == mount
                    ? std::string(std::string_view(topicName).substr(mount.size()))
                    : topicName;
            auto retainedMessage = make_shared<mqtt::PublishMessage>(server.getTopic(deliveredName), record.m_payload,
                                                                     static_cast<MessageId>(0), false);
            postMessage(retainedMessage, record.m_qos, {}, subscriptionOptions.m_retainAsPublished);
        });
}

DateTime::time_point ClientSession::keepAliveDeadlineUnlocked() const
{
    const auto keepAliveSeconds = getKeepAliveSeconds();
    if (keepAliveSeconds <= 0)
    {
        // Keep-alive 0 switches the mechanism off, which MQTT allows: the session then waits for
        // nothing while it is connected.
        return noDeadline;
    }
    constexpr auto oneAndHalfMultiplier = 1500;
    return getLastClientMessageTimestamp() + chrono::milliseconds(keepAliveSeconds * oneAndHalfMultiplier);
}

DateTime::time_point ClientSession::deadlineForStateUnlocked() const
{
    switch (m_sessionState.load(std::memory_order_relaxed))
    {
            using enum SessionState;

        case Accepted:
        case Authenticating:
            // The connection has a reasonable amount of time to get as far as an accepted CONNECT,
            // which is what MQTT asks a server to allow before closing it.
            return m_connectDeadline;

        case Active:
            // The client's own deadline, and its next message moves it.
            return keepAliveDeadlineUnlocked();

        case Detached:
            // Nobody is coming back for it, unless somebody does.
            return m_sessionExpirationDeadline;

        case Gone:
            return noDeadline;
    }
    return noDeadline;
}

DateTime::time_point ClientSession::armingDeadlineUnlocked() const
{
    // Two clocks, and only one of them belongs to the session. A queued message expires on its own
    // schedule whatever the session is doing - connected, detached, still being authenticated - so
    // the queue is not a state and does not belong in the switch above. It shares the event because
    // one event costs less than two, and because a session that has nothing queued that can expire
    // - which is nearly all of them - never notices the difference.
    // Three clocks share the one event: what the session state waits for, what the queue waits
    // for, and a last will waiting out its delay. The earliest of them is when the event is due.
    auto earliest = deadlineForStateUnlocked();
    const auto takeEarlier = [&earliest](const DateTime::time_point deadline)
    {
        if (deadline == noDeadline)
        {
            return;
        }
        earliest = earliest == noDeadline ? deadline : std::min(earliest, deadline);
    };
    takeEarlier(m_messageExpirationDeadline);
    takeEarlier(m_willDeadline);
    return earliest;
}

void ClientSession::setSessionStateUnlocked(const SessionState newState)
{
    m_sessionState.store(newState, std::memory_order_relaxed);
    armSessionTimerUnlocked();
}

void ClientSession::armSessionTimerUnlocked()
{
    const auto state = m_sessionState.load(std::memory_order_relaxed);
    if (state == SessionState::Accepted || state == SessionState::Authenticating)
    {
        // Before a CONNECT is accepted the session waits only for the CONNECT timeout: there is
        // no queue and no delayed will yet. The Server owns the deadline in one ordered list
        // with a single timer event, so a CONNECT that arrives in microseconds never creates,
        // inserts or cancels a timer event and never wakes the timer thread.
        if (m_sessionTimerEvent)
        {
            if (const auto timer = serverUnlocked().getTimer())
            {
                timer->cancel(m_sessionTimerEvent);
            }
            else
            {
                m_sessionTimerEvent->cancel();
            }
            m_sessionTimerEvent.reset();
            m_sessionTimerTime = noDeadline;
        }
        if (m_connectDeadline != noDeadline)
        {
            serverUnlocked().watchConnectTimeout(this, m_connectDeadline);
        }
        return;
    }

    const auto deadline = armingDeadlineUnlocked();

    if (deadline == noDeadline)
    {
        if (m_sessionTimerEvent)
        {
            if (const auto timer = serverUnlocked().getTimer())
            {
                timer->cancel(m_sessionTimerEvent);
            }
            else
            {
                m_sessionTimerEvent->cancel();
            }
            m_sessionTimerEvent.reset();
            m_sessionTimerTime = noDeadline;
        }
        return;
    }

    if (m_sessionTimerTime != noDeadline && m_sessionTimerTime <= deadline)
    {
        // Something is armed already and fires no later than this is due, so leave it: when it
        // fires it will find nothing due and arm itself at whatever is next by then. This is the
        // ordinary case - a deadline moving further away, which is what every client message does
        // to the keep-alive - and it costs nothing here at all.
        return;
    }

    const auto timer = serverUnlocked().getTimer();
    if (m_sessionTimerEvent && m_sessionTimerTime != noDeadline)
    {
        // Still in the timer's queue and moving closer, so what is out there would fire too late
        // to be of any use. An event that has already fired is not in the queue and needs nothing.
        if (timer)
        {
            timer->cancel(m_sessionTimerEvent);
        }
        else
        {
            m_sessionTimerEvent->cancel();
        }
    }

    if (timer)
    {
        // The callback captures the weak pointer and nothing besides. That still allocates - a
        // libstdc++ std::function only stores a callable inside itself when it is trivially
        // copyable, which a captured weak_ptr is not, whatever its size - but it allocates 16 bytes
        // where the wait-for-CONNECT callback used to capture 40, and, which is the point, an event
        // left in the queue no longer holds the connection and its socket until its time comes.
        m_sessionTimerEvent = timer->fireAt(deadline,
                                            [weakSessionPtr = weak_from_this()]
                                            {
                                                if (const auto base = weakSessionPtr.lock())
                                                {
                                                    dynamic_pointer_cast<ClientSession>(base)->onSessionTimerEvent();
                                                }
                                            });
        m_sessionTimerTime = deadline;
    }
}

void ClientSession::onSessionTimerEvent()
{
    const auto now = DateTime::clock::now();

    auto connectTimeout = chrono::milliseconds{0};
    bool connectTimedOut = false;
    bool keepAliveTimedOut = false;
    bool sessionExpired = false;
    bool messagesExpired = false;
    bool willDue = false;

    {
        const unique_lock lock(m_mutex);

        // The timer takes an event out of its queue before firing it, so nothing is armed for this
        // session until the lines below arm it again.
        m_sessionTimerTime = noDeadline;

        const auto passed = [&now](const DateTime::time_point& deadline)
        {
            return deadline != noDeadline && deadline <= now;
        };

        switch (m_sessionState.load(std::memory_order_relaxed))
        {
                using enum SessionState;

            case Accepted:
            case Authenticating:
                connectTimedOut = passed(m_connectDeadline);
                connectTimeout = m_waitForConnectTimeout;
                break;

            case Active:
                if (awaitingWriteCapacity())
                {
                    // Nothing has been read from this client because the broker stopped reading
                    // it, so its silence proves nothing. Restarting the interval also moves the
                    // deadline past now, which keeps the re-arm below from firing at once.
                    touchLastClientMessageTimestamp();
                }
                keepAliveTimedOut = passed(keepAliveDeadlineUnlocked());
                break;

            case Detached:
                sessionExpired = passed(m_sessionExpirationDeadline);
                break;

            case Gone:
                break;
        }

        // Outside the switch, because the queue's clock runs whatever the session is doing.
        messagesExpired = passed(m_messageExpirationDeadline);

        // A delayed will is due now unless the session ended first - which the expiry below handles
        // by publishing it there, because MQTT asks for the earlier of the two.
        willDue = passed(m_willDeadline);
        if (willDue)
        {
            m_willDeadline = noDeadline;
        }

        if (!connectTimedOut && !keepAliveTimedOut && !sessionExpired && !messagesExpired && !willDue)
        {
            // Either what this state waits for has not happened yet, or it stopped mattering while
            // the event was on its way here - a CONNECT that arrived in time, a client that came
            // back before its session expired.
            armSessionTimerUnlocked();
            return;
        }

        if (connectTimedOut)
        {
            m_connectDeadline = noDeadline;
        }
        if (sessionExpired)
        {
            m_sessionExpirationDeadline = noDeadline;
        }
        if (messagesExpired)
        {
            m_messageExpirationDeadline = noDeadline;
        }
    }

    // Outside the lock from here: each of these takes locks of its own, and the first three end the
    // session, which takes every lock there is.
    //
    // The will goes out before the session is removed: a session that expires with a delayed will
    // still owed publishes it at that moment, which is what MQTT asks when the session ends sooner
    // than the delay. publishLastWill() forgets the will, so the two paths cannot both deliver it.
    if (willDue || sessionExpired)
    {
        publishLastWill();
    }

    if (connectTimedOut)
    {
        const auto   connection = getConnection();
        const String address = connection ? connection->address() : String("unknown");
        server().logMessage(LogSubject::ServerConnections, LogPriority::Error,
                            [&address, connectTimeout]
                            {
                                return format("Connection from {} didn't send the CONNECT message within {} ms and was terminated.",
                                              address.c_str(),
                                              connectTimeout.count());
                            });
        server().unwatchSession(shared());
        noteCloseSite(4);
        closeSession();
        return;
    }

    if (keepAliveTimedOut)
    {
        server().logMessage(LogSubject::ServerConnections, LogPriority::Debug,
                            [clientId = getClientId()]
                            {
                                return format("{} disconnected as keep alive timeout reached.", clientId);
                            });
        noteCloseSite(2);
        server().closeSession(shared());
        return;
    }

    if (sessionExpired)
    {
        server().logMessage(LogSubject::ServerConnections, LogPriority::Debug,
                            [clientId = getClientId()]
                            {
                                return format("{}: session expired.", clientId);
                            });
        server().removeClientSession(shared());
        return;
    }

    // Drops what has expired, works out when the next message does, and arms the timer again.
    pruneExpiredMessages(!isConnected());
}

void ClientSession::expireConnectTimeout()
{
    auto    connectTimeout = chrono::milliseconds{0};
    const auto now = DateTime::clock::now();
    {
        const unique_lock lock(m_mutex);
        const auto state = m_sessionState.load(std::memory_order_relaxed);
        if ((state != SessionState::Accepted && state != SessionState::Authenticating) ||
            m_connectDeadline == noDeadline || m_connectDeadline > now)
        {
            return;
        }
        connectTimeout = m_waitForConnectTimeout;
        m_connectDeadline = noDeadline;
    }

    const auto   connection = getConnection();
    const String address = connection ? connection->address() : String("unknown");
    server().logMessage(LogSubject::ServerConnections, LogPriority::Error,
                        [&address, connectTimeout]
                        {
                            return format("Connection from {} didn't send the CONNECT message within {} ms and was terminated.",
                                          address.c_str(),
                                          connectTimeout.count());
                        });
    server().unwatchSession(shared());
    noteCloseSite(4);
    closeSession();
}

void ClientSession::resumeAfterWriteCapacity()
{
    touchLastClientMessageTimestamp();
    m_awaitingWriteCapacity.store(false, std::memory_order_release);

    // The bytes it stopped at are still in the read buffer, and the socket may hold more that the
    // reactor has already reported and will not report again.
    enqueueReceive(shared());
}

void ClientSession::scheduleIdleDisconnect()
{
    if (getKeepAliveSeconds() > 0)
    {
        touchLastClientMessageTimestamp();
    }

    // Both ways into this state come through here: a CONNECT that was accepted, and a client that
    // came back to a session that was waiting for it. The state changes even when keep-alive is
    // switched off, and then the session simply waits for nothing.
    const unique_lock lock(m_mutex);

    // A session that was still waiting for its CONNECT is on the Server's shared CONNECT-timeout
    // list, and has no per-session timer event. Unlink it before the Active state arms the
    // keep-alive event that actually applies.
    if (m_connectDeadline != noDeadline)
    {
        serverUnlocked().unwatchConnectTimeout(this);
        if (m_sessionTimerEvent)
        {
            if (const auto timer = serverUnlocked().getTimer())
            {
                timer->cancel(m_sessionTimerEvent);
            }
            else
            {
                m_sessionTimerEvent->cancel();
            }
            m_sessionTimerEvent.reset();
            m_sessionTimerTime = noDeadline;
        }
    }
    m_connectDeadline = noDeadline;
    setSessionStateUnlocked(SessionState::Active);
}

void ClientSession::scheduleExpiration()
{
    if (!isCleanSession())
    {
        // A client-supplied Session Expiry Interval always wins, even a zero that means "discard
        // the session at once". server_limits.persistent_client_expiration is only the default
        // for the sessions that do not ask for one, and zero there means the session waits for
        // nobody and is kept until the broker stops.
        int64_t seconds = 0;
        if (const auto& connectProperties = getConnectPropertiesUnlocked();
            connectProperties && connectProperties->getProperty(Property::SessionExpiryInterval, seconds) && seconds > 0)
        {
            // Only the deadline: the caller moves the session to the state that waits for it, and
            // that is what arms the timer.
            m_sessionExpirationDeadline = DateTime::clock::now() + chrono::seconds(seconds);
        }
        else if (const auto limit = serverUnlocked().getSettings()->m_server_limits
                                                        .m_persistent_client_expiration.asInteger();
                 limit > 0)
        {
            m_sessionExpirationDeadline = DateTime::clock::now() + chrono::seconds(limit);
        }
    }
}

void ClientSession::pruneExpiredMessages(const bool queueIsUnsent)
{
    size_t                   droppedCount = 0;
    vector<SMessageDispatch> expiredMessages;

    {
        uint32_t          secondsUntilNextExpiration = 0;
        const unique_lock lock(m_mutex);

        // What the session was waiting for is about to be recomputed from the queue as it is now.
        m_messageExpirationDeadline = noDeadline;

        const auto inflightQueue = getInflightQueueUnlocked();
        if (!inflightQueue)
        {
            // Arm anyway: this can be reached from the session's own timer event, and leaving
            // without arming would leave the session with no timer at all - no keep-alive, and
            // no expiry either.
            armSessionTimerUnlocked();
            return;
        }

        droppedCount = inflightQueue->removeExpiredMessages(secondsUntilNextExpiration, queueIsUnsent, &expiredMessages);

        if (secondsUntilNextExpiration != 0)
        {
            m_messageExpirationDeadline = DateTime::clock::now() + chrono::seconds(secondsUntilNextExpiration);
        }
        armSessionTimerUnlocked();
    }

    if (droppedCount != 0)
    {
        server().logMessage(LogSubject::ServerConnections, LogPriority::Debug,
                            [clientId = getClientId(), droppedCount]
                            {
                                return format("{}: dropped {} expired message(s).", clientId, droppedCount);
                            });
        const auto clientId = getClientId();
        for (const auto& dispatch: expiredMessages)
        {
            server().reportExpiredMessage(dispatch->m_message, dispatch->m_flags.getQos(), clientId, "client");
        }
    }
}

void ClientSession::sendMessage(SMessageDispatch& messageDispatch)
{
    const unique_lock lock(m_mutex);
    sendMessageUnlocked(*messageDispatch);
}

void ClientSession::sendMessageUnlocked(const MessageDispatch& messageDispatch)
// NOLINTNEXTLINE
{
    if (!isConnected())
    {
        return;
    }

    auto& message = messageDispatch.m_message;

    uint32_t remainingExpirationSeconds = 0;
    if (message->isExpired(remainingExpirationSeconds))
    {
        return;
    }

    if (message->is(Message::Type::Publish))
    {
        Latency::SNAP_LATENCY(message->getProperties(), LatencyPhase::ServerWireOut);
    }

    const auto writeBuffer = socketWriteBuffer();
    // The inline send asks for no send worker: what the append puts in the buffer goes straight to
    // the socket a few lines below, and a wake-up in between would only find the buffer empty.
    const auto appended = writeBuffer->appendMessageToBuffer(*message, messageDispatch.m_flags, messageDispatch.m_deliveryId,
                                                             remainingExpirationSeconds, messageDispatch.m_subscriptionIds,
                                                             getMaximumPacketSize(), !messageDispatch.m_inlineSend);

    if (appended && message->is(Message::Type::Publish))
    {
        incrementPublishSendCount();
    }

    if (messageDispatch.m_inlineSend && appended)
    {
        try
        {
            const auto sent = writeBuffer->send(inlineSendExchangeBufferPtr());
            if (sent.m_bytes && server().systemStatistics())
            {
                server().systemStatistics()->registerSentData(sent.m_bytes, sent.m_messages, sent.m_publishes);
            }
        }
        catch (const ConnectionException& e)
        {
            serverUnlocked().logMessage(LogSubject::SessionErrors, LogPriority::Error,
                                        format("INLINE-SEND FAILED (conn): {}", string(e.message())));
            // The socket cannot carry its bytes. Nothing here closes the session: its own read
            // path is on the same socket and meets the same condition within a few milliseconds,
            // and it goes through the close the way every other peer-loss does.
        }
        catch (const Exception&)
        {
            // Same as above: whatever the failure, a read or a write of the session meets it next
            // and takes the session down through the path that names it.
        }
    }
}


bool ClientSession::divertReleased(const SMessage& message)
{
    const auto cluster = serverUnlocked().getCluster();
    return cluster && cluster->divertToMovedSession(string(getClientIdUnlocked()), message);
}

vector<pair<weak_ptr<Subscription>, SMessage>> ClientSession::unacknowledgedShared() const
{
    const shared_lock lock(m_mutex);
    const auto&       queue = getInflightQueueUnlocked();
    return queue ? unacknowledgedSharedIn(*queue) : vector<pair<weak_ptr<Subscription>, SMessage>>{};
}

size_t ClientSession::detachFromSharedSubscriptions()
{
    const unique_lock lock(m_mutex);
    return unsubscribeFromSharedFiltersUnlocked();
}

vector<pair<weak_ptr<Subscription>, SMessage>> ClientSession::takeUnacknowledgedShared()
{
    vector<pair<weak_ptr<Subscription>, SMessage>> messages;

    const unique_lock lock(m_mutex);
    const auto&       queue = getInflightQueueUnlocked();
    if (!queue)
    {
        return messages;
    }

    for (const auto& dispatch: queue->takeDeliveries(
             [](const SMessageDispatch& candidate)
             {
                 const auto delivery = dynamic_pointer_cast<MessageDelivery>(candidate);
                 return delivery && !delivery->sharedSubscriptions().empty();
             }))
    {
        const auto delivery = dynamic_pointer_cast<MessageDelivery>(dispatch);
        if (!delivery)
        {
            continue;
        }
        for (const auto& sharedSubscription: delivery->sharedSubscriptions())
        {
            messages.emplace_back(sharedSubscription, delivery->message());
        }
    }
    return messages;
}

MessageId ClientSession::postMessage(const SMessage& message, const Qos qos, const SubscriptionIdSet& subscriptionIds, const bool retain)
{
    return postMessage(message, qos, subscriptionIds, retain, {});
}

MessageId ClientSession::postMessage(const SMessage&                       message, const Qos qos, const SubscriptionIdSet& subscriptionIds, const bool retain,
                                     const vector<weak_ptr<Subscription>>& sharedSubscriptions)
{
    return postMessage(message, qos, subscriptionIds, retain, sharedSubscriptions, false);
}

void ClientSession::countDroppedPublish()
{
    // One place counts a publish the queue limits refused, wherever it was refused: the check made
    // before the delivery record is created, and the queue's own refusal when another thread filled
    // the queue in between. Counting one and not the other left $SYS and the control API reporting
    // less than the log did.
    const auto dropped = m_droppedMessages.fetch_add(1, std::memory_order_relaxed) + 1;
    if (dropped == 1 || dropped % 1000 == 0)
    {
        const auto clientId = getClientIdUnlocked();
        server().logMessage(LogSubject::ServerConnections, LogPriority::Warning,
                            [clientId, dropped]
                            {
                                return format("{}: queue full, {} message(s) dropped for a client that does not keep up.",
                                              clientId, dropped);
                            });
    }

    // Nothing is sent from here, so the counter is read from the session rather than from the send
    // path: the operator watching $SYS/broker/messages/publish/dropped is watching this.
    if (auto* statistics = server().systemStatistics())
    {
        statistics->registerPublishDropped();
    }
}

MessageId ClientSession::postMessage(const SMessage&                       message, const Qos              qos, const SubscriptionIdSet& subscriptionIds, const bool retain,
                                     const vector<weak_ptr<Subscription>>& sharedSubscriptions, const bool inlineSend)
{
    // QoS 0 publications to an offline session are held today. With queue_qos0_messages off they
    // are dropped instead, as on the broker this policy came from - holding them was a promise
    // never made to a publisher at that QoS. SUBACK and other control traffic is QoS 0 too, but is
    // not a publication and is never subject to the policy.
    if (message->is(Message::Type::Publish) && message->getQos() == Qos::Qos0 && !isConnected() &&
        !server().getSettings()->m_server_limits.m_queue_qos0_messages.asBool())
    {
        countDroppedPublish();
        server().reportDroppedMessage(message, qos, getClientId(), "qos0_memory_exceeded");
        return 0;
    }

    if (auto* store = server().reliableMessageStore();
        store && message->is(Message::Type::Publish) && !ReliableMessageStore::Transaction::current())
    {
        // Internal publications (e.g. retained replay and LWT) take the store lock before any
        // recipient lock too, avoiding an inversion with publication commit callbacks.
        ReliableMessageStore::Transaction transaction(*store);
        const auto                        id = postMessage(message, qos, subscriptionIds, retain, sharedSubscriptions);
        transaction.commit();
        return id;
    }
    if (auto* transaction = ReliableMessageStore::Transaction::current())
    {
        const auto queue = inflightQueueUnlocked();
        const auto bytes = publishedBytes(message);

        if (!queue || (qos != Qos::Qos0 && !queue->reserve(bytes)))
        {
            throw ProtocolException(getProtocolVersion(), ReasonCode::QuotaExceeded, "Reliable publication: recipient queue is full");
        }

        if (qos != Qos::Qos0)
        {
            transaction->onRollback([queue, bytes] { queue->cancelReservation(bytes); });
        }

        // Discovery membership was fenced before this persistent session's CONNACK.
        // Repeating SADD for every publication only adds work to the durable journal.
        const auto id = qos == Qos::Qos0 ? 0 : queue->nextDeliveryId();
        const auto delivery = MessageDelivery::create(shared(), message, qos, id, subscriptionIds, retain);
        delivery->setSharedSubscriptions(sharedSubscriptions);
        const bool isPublish = message->is(Message::Type::Publish);
        const auto replyConnection = isPublish ? nullptr : (m_readConnection ? m_readConnection : getConnection());
        const auto install = [self = shared(), queue, delivery, qos, isPublish, replyConnection]
        {
            const unique_lock lock(self->m_mutex);
            if (!isPublish && self->getConnection() != replyConnection)
            {
                return;
            }

            if (qos == Qos::Qos0)
            {
                queue->queueCommittedMessage(delivery);
            }
            else
            {
                queue->queueReservedMessage(delivery);
            }

            if (isPublish)
            {
                self->incrementPublishScheduledCount();
            }
        };

        if (message->is(Message::Type::Publish))
        {
            transaction->onCommit(install);
        }
        else
        {
            // SUBACK must never escape after a failed fence.
            transaction->onDurable(install);
        }
        return id;
    }

    // Let go to another node while this was on its way: the session's queue is that node's now, and
    // a delivery put in it would be lost. The message goes after the session, by name.
    if (isReleased() && divertReleased(message))
    {
        return 0;
    }

    // A client that does not keep up: everything this session holds for it - the in-flight window
    // and the queue behind it - is bounded by queue_limits, and when it is full the newest message
    // is dropped. What is already there has waited longest, and dropping it would take away the
    // oldest messages the client never saw.
    // Without this the queue had no bound at all: 3000 subscriptions fanned out took both Windows
    // brokers of a two-node cluster to 16 GB of virtual memory on 8 GB machines, and stopped them.
    if (qos != Qos::Qos0)
    {
        if (const auto& queue = inflightQueueUnlocked(); queue && !queue->canAccept(publishedBytes(message)))
        {
            countDroppedPublish();
            server().reportDroppedMessage(message, qos, getClientId(), "client_queue_full");
            return 0;
        }

        // The broker-wide ceiling on message bytes held in session queues. 0 (the default)
        // means unlimited; per-session queue_limits still bound each queue individually.
        const auto limit = server().getSettings()->m_server_limits.m_memory_limit.asInteger();
        if (limit > 0 && m_brokerMemory && m_brokerMemory->bytes() + publishedBytes(message) > static_cast<uint64_t>(limit))
        {
            countDroppedPublish();
            server().reportDroppedMessage(message, qos, getClientId(), "qos0_memory_exceeded");
            return 0;
        }
    }

    const auto armExpiryIfUnattached = [this, &message]
    {
        // Queued for a session with no client attached, nothing will look at it again until the
        // client returns - which it may never do. Any message that can expire arms the timer that
        // drops it, including one that is already past its interval on arrival.
        if (int64_t expiryInterval = 0;
            !isConnected() && message->getProperties() &&
            message->getProperties()->getProperty(Property::MessageExpiryInterval, expiryInterval) && expiryInterval != 0)
        {
            pruneExpiredMessages(true);
        }
    };

    // A delivery a shared subscription chose for this session must reach a member: MQTT 5, section
    // 4.8.2. The session may have ended between the choice and this call - its close collects the
    // unacknowledged deliveries and clears the queue under m_mutex, and a message queued after that
    // clear would be lost. The state check and the queueing are therefore one step under the same
    // mutex: a message that passes the check is in the queue before the close can clear it, and one
    // that sees the session gone goes to another member, exactly as the deliveries the close
    // collected do. A persistent session is never Gone - it waits for its client, and a message
    // posted to it waits in the queue with the session.
    if (!sharedSubscriptions.empty())
    {
        MessageId deliveryId = 0;
        bool      gone = false;
        bool      stopping = false;
        bool      droppedDelivery = false;
        {
            const unique_lock lock(m_mutex);

            // A node that is stopping hands what its members took to the other nodes once, at the
            // start of the shutdown, and then drops the queues. A delivery that arrives after that
            // handoff - the peers keep forwarding for as long as their links to this node are up,
            // which is most of a second on a slow machine - would sit in a queue nothing sends and
            // die with it. It is offered to another node instead, by the same path the handoff
            // uses. The cluster links keep taking messages (this node still owes the others what
            // was published here), and so do persistent sessions, whose queue moves with them.
            stopping = serverUnlocked().isStopping() && !isClusterLink() && isCleanSession();
            if (sessionState() == SessionState::Gone || stopping)
            {
                gone = true;
            }
            else
            {
                const auto& inflightQueue = inflightQueueUnlocked();
                deliveryId = (qos != Qos::Qos0 && inflightQueue) ? inflightQueue->nextDeliveryId() : 0;

                const auto messageDelivery = MessageDelivery::create(shared(), message, qos, deliveryId, subscriptionIds, retain);
                messageDelivery->setSharedSubscriptions(sharedSubscriptions);

                if (inflightQueue)
                {
                    if (message->is(Message::Type::Publish))
                    {
                        incrementPublishScheduledCount();
                    }

                    // Queued whether or not this can be a drop: a SUBSCRIBE and a QoS 0 publish do
                    // not come back as 0 because they were refused, and gating the call on the drop
                    // test would leave them unqueued altogether.
                    const auto queuedId = inflightQueue->queueMessage(messageDelivery);
                    if (queuedId == 0 && qos != Qos::Qos0 && message->is(Message::Type::Publish))
                    {
                        droppedDelivery = true;
                    }
                }
            }
        }

        // Counted outside the lock: the counter is an atomic, but the warning line it may write
        // takes the server's log lock and publishing can take a session lock.
        if (droppedDelivery)
        {
            countDroppedPublish();
            string sharedName;
            if (!sharedSubscriptions.empty())
            {
                if (const auto shared = sharedSubscriptions.front().lock())
                {
                    sharedName = string(shared->fullName());
                }
            }
            server().reportDroppedMessage(message, qos, getClientId(), "shared_subscription_queue_full",
                                          "shared subscription", sharedName);
        }

        if (gone)
        {
            vector<pair<weak_ptr<Subscription>, SMessage>> messages;
            messages.reserve(sharedSubscriptions.size());
            for (const auto& sharedSubscription: sharedSubscriptions)
            {
                messages.emplace_back(sharedSubscription, message);
            }
            if (stopping)
            {
                serverUnlocked().getSubscriptionManager()->handOffSharedToOtherNodes(messages);
            }
            else
            {
                serverUnlocked().getSubscriptionManager()->reassignShared(messages, this);
            }
        }
        else
        {
            armExpiryIfUnattached();
        }

        return deliveryId;
    }

    const auto& inflightQueue = inflightQueueUnlocked();

    // Allocated up front, from the queue that owns this session's packet id space, because
    // a persistent delivery can be stored before queueing. An ordinary clean-session publish has
    // no record to store or shared subscription to hand back; its queue assigns the wire id.
    const bool isPublish = message->is(Message::Type::Publish);
    const bool cleanPublish = isPublish && isCleanSession();
    const MessageId deliveryId = (qos != Qos::Qos0 && inflightQueue && !cleanPublish) ? inflightQueue->nextDeliveryId() : 0;

    const SMessageDispatch messageDelivery = cleanPublish
        ? make_shared<MessageDispatch>(message, qos, deliveryId, retain, subscriptionIds)
        : MessageDelivery::create(shared(), message, qos, deliveryId, subscriptionIds, retain);
    // The queue does not read this, only the forward path does: this delivery goes straight to the
    // socket in the forward path rather than waking a send worker for it.
    messageDelivery->m_inlineSend = inlineSend;

    if (inflightQueue)
    {
        if (isPublish)
        {
            incrementPublishScheduledCount();
        }

        // Queued before the drop test, never inside it: a message that is not a QoS 1/2 publish
        // still has to reach the queue.
        const auto queuedId = inflightQueue->queueMessage(messageDelivery);

        // The queue refuses a publish of its own accord when another thread filled it between the
        // check at the top of this function and this call - the limits are checked there and here.
        if (queuedId == 0 && qos != Qos::Qos0 && isPublish)
        {
            countDroppedPublish();
            server().reportDroppedMessage(message, qos, getClientId(), "client_queue_full");
        }
    }

    armExpiryIfUnattached();

    return messageDelivery->m_deliveryId;
}

void ClientSession::queueMessageDelivery(SMessageDispatch& messageDispatch) const
{
    inflightQueueUnlocked()->queueMessage(messageDispatch);
}

void ClientSession::restoreMessageDelivery(SMessageDispatch& messageDispatch) const
{
    // A record that outlived its expiry while the server was down is not worth restoring: it can
    // never be delivered. Dropping the delivery here removes its record with it, so an expired
    // message is not reloaded at every subsequent restart.
    if (uint32_t remainingSeconds = 0;
        messageDispatch->m_message->isExpired(remainingSeconds))
    {
        return;
    }

    // Restoring puts a message into the queue, so this is one of the places that makes it: a
    // session read back from storage has messages before it has anything else.
    inflightQueueUnlocked()->restoreMessage(messageDispatch);
}

void ClientSession::receivedAck(const MessageId& messageId, const Message::Type messageType)
{
    if (const auto inflightQueue = getInflightQueueUnlocked())
    {
        inflightQueue->receiveAck(messageId, messageType);
    }
}

SendReceiveResult ClientSession::receiveMessages()
{
    SendReceiveResult result{};

    // Actions queued by authentication threads (AUTH replies, re-auth refusals, periodic recheck
    // disconnects) run here, on the receive worker that owns the connection and write buffer.
    runReceiveActions();

    if (authenticationPending())
    {
        // An extension has not yet said whether this client may connect. Its bytes stay in the
        // socket until it has; the session is queued again from the answer.
        result.noMoreMessages = true;
        return result;
    }

    if (awaitingWriteCapacity())
    {
        // Paused until Redis catches up (see awaitingWriteCapacity()). Nothing is read, so what the
        // client sends waits in the socket and TCP slows it down; MessageDelivery queues the
        // session again when it resumes.
        result.noMoreMessages = true;
        return result;
    }

    // Held for the duration: a raw pointer taken from the returned shared_ptr would outlive
    // it, and a concurrent disconnect could then destroy the socket under this thread.
    // Honoured here rather than where it was requested: this is the only thread that owns
    // m_readBuffer, so a takeover asks for the discard and it happens before the first bytes of
    // the new connection are read.
    if (m_discardReadBuffer.exchange(false, std::memory_order_acquire))
    {
        m_readBuffer.bytes(0);
    }

    // After the discard, never before: these bytes arrived on the connection this session has just
    // been handed, so the discard that comes with a takeover must not eat them. See
    // adoptPendingBytes() for why another session has them to give.
    if (const auto adopted = m_adoptedBytes.exchange(nullptr, std::memory_order_acquire))
    {
        m_readBuffer.append(adopted->data(), adopted->bytes());
    }

    // Whose bytes this pass is reading. A CONNECT in them can hand the connection to a different
    // session part-way through the buffer, and what follows it then belongs to that session.
    const auto connection = getConnection();
    m_readConnection = connection;

    const auto socket = getSocket();
    if (!socket)
    {
        result.noMoreMessages = true;
        return result;
    }

    try
    {
        const auto packetReceivedTS = LatencyTrace::now();

        // Drain the socket into the per-session read buffer with a single recv, then
        // parse every complete packet out of it. The recv is capped, so bytes may remain:
        // in OneShot mode the re-arm re-checks readiness and re-fires the event for them;
        // in EdgeTriggered mode they never re-fire on their own, so the caller must take
        // another pass while noMoreMessages is false.
        //
        // One syscall, not two. This used to ask FIONREAD for the exact size and read only when
        // the answer was above zero - so a pass that found nothing still paid for asking.
        // Measured at 250k messages a second: 112659 ioctls against 91179 reads they sized, while
        // syscall entry and exit alone was a fifth of the broker's profile. readAvailable() reads
        // what is there and says RECV_RETRY when that is nothing, without read()'s 500ms wait.
        //
        // The scratch buffer belongs to the receive thread, not to the session: 100000 sessions
        // cannot each hold a read-sized buffer, and a 256Kb per-session reserve was tried and
        // reverted for exactly that reason.
        constexpr size_t           maxChunkBytes = 256u * 1024uL;
        static thread_local Buffer scratch(maxChunkBytes);
        if (const auto received = socket->readAvailable(scratch.data(), maxChunkBytes);
            received == sptk::Socket::RECV_RETRY || received == 0)
        {
            // Nothing waiting, or the peer closed - the reactor reports the hangup and the
            // teardown happens there. Either way this pass has no more to read.
            result.noMoreMessages = true;
        }
        else
        {
            // A WebSocket connection carries the same MQTT bytes as a TCP one, inside frames and
            // after an HTTP upgrade. The transport turns what arrived into MQTT bytes; whatever it
            // wants to answer - the 101 reply, a pong, the close frame that reports a violation,
            // the echo of the peer's own close - goes out before this pass reads again.
            const auto webSocket = connection ? connection->getWebSocket() : nullptr;
            if (webSocket)
            {
                Buffer     mqttBytes;
                Buffer     reply;
                const auto status = webSocket->receive(scratch.data(), received, mqttBytes, reply);
                if (!reply.empty())
                {
                    socket->write(reply);
                }
                m_readBuffer.append(mqttBytes.data(), mqttBytes.bytes());
                if (status == WebSocketTransport::Status::Closed)
                {
                    // The connection is finished in the framing layer: either the peer sent a close
                    // frame or it broke the protocol and was told so. Nothing after that is MQTT,
                    // so the session ends with it, and it ends naming this connection - a client
                    // that reconnects must not have this close land on its replacement.
                    noteCloseSite(6);
                    server().closeSession(shared(), false, connection);
                    handleConnectionHangup();
                    result.noMoreMessages = true;
                    return result;
                }

                result.noMoreMessages = received < maxChunkBytes && !socket->readsInRecords();
            }
            else
            {
                m_readBuffer.append(scratch.data(), received);
                // A short read means a plain socket is drained: recv() hands over everything the
                // kernel holds. It proves nothing on a TLS one, which returns a single record however
                // large the buffer is, and leaves the rest in the kernel where EdgeTriggered epoll
                // will not announce it again - it only fires on arrival, and those bytes arrived
                // once already. Stopping there deadlocks a client that has filled its send buffer
                // and is waiting for the broker to read, against a broker waiting for an event that
                // cannot come: measured on 2026-09-08 as 4 messages of 500 delivered, with 4404
                // bytes sitting in the socket's receive queue. So a TLS socket is read until it
                // answers RECV_RETRY, which is what the branch above tests.
                result.noMoreMessages = received < maxChunkBytes && !socket->readsInRecords();
            }
        }

        if (m_readBuffer.bytes() == 0)
        {
            result.noMoreMessages = true;
            return result;
        }

        // This session no longer owns the connection, so nothing left in its buffer is addressed to
        // it: a CONNECT it handled took the socket over to another session. What follows belongs
        // there, and parsing it here would act on a session that is about to be discarded.
        //
        // The handover below in the CONNECT branch does this for a synchronous connect, which
        // finishes the takeover inside this very loop. An authenticated one does not: the loop
        // breaks at authenticationPending() long before the takeover happens, and the remainder is
        // still sitting here when the answer finally comes. That is a SUBSCRIBE pipelined behind a
        // CONNECT, and it was never answered.
        size_t offset = 0;
        while (offset < m_readBuffer.bytes())
        {
            auto       empty = true;
            const auto packetStart = offset;
            auto       packet = m_packetReader->readPacket(m_readBuffer, empty, offset);
            if (empty)
            {
                // Only a partial packet remains; keep it for the next read.
                break;
            }

            // A PUBLISH that would add a record while Redis is max_queued_writes behind stays in
            // the buffer, unread, and the session pauses. Left to MessageDelivery::create() it
            // would park this receive thread instead - and with it every session the thread
            // serves, whose PINGREQs then go unread until the broker disconnects them for
            // silence. Asked of the fixed header, so the packet is not decoded twice.
            if (const auto& header = packet.header<mqtt::FixedHeader>();
                static_cast<mqtt::FrameTypeTests>(header.m_type << 4U) == mqtt::FrameTypeTests::Publish &&
                header.m_qos != Qos::Qos0 && MessageDelivery::writeCapacityExhausted(shared()))
            {
                offset = packetStart;
                pauseForWriteCapacity();
                MessageDelivery::pauseUntilWriteCapacity(shared());
                result.noMoreMessages = true;
                break;
            }

            result.bytes += packet.fullSize();
            const auto packetSize = packet.fullSize();
            m_readBufferSizer.packet(packetSize);

            // A takeover on another thread can move this session to a new connection while this
            // pass still holds the old one. Nothing read from the superseded connection may be
            // acted on or answered on the replacement - an old UNSUBACK sent ahead of the new
            // CONNACK makes the client reject a healthy reconnect.
            if (connection && getConnection() != connection)
            {
                m_readBuffer.bytes(0);
                result.noMoreMessages = true;
                return result;
            }
            // The common successful PUBACK consists of just the packet identifier. Once the
            // session is established it can reach the in-flight queue without an AckMessage.
            if (packet.header()[0] == static_cast<uint8_t>(mqtt::FrameTypeTests::PubAck) &&
                packet.bytes() == sizeof(MessageId) && getMaximumPacketSize() >= sizeof(MessageId) &&
                connectMessageReceived() && isConnected() && !authenticationPending())
            {
                ++result.anyMessages;
                const auto packetId = packet.readId();
                if (auto* trace = serverUnlocked().traceManager(); trace && trace->tracing())
                {
                    trace->recordSimple(TraceDirection::Inbound, getClientIdUnlocked(), Message::Type::PublishAck,
                                        "id=" + to_string(static_cast<int>(packetId)));
                }
                receivedAck(packetId, Message::Type::PublishAck);
                if (authenticationPending())
                {
                    break;
                }
                continue;
            }
            if (const auto message = decodePacket(std::move(packet), packetReceivedTS))
            {
                // Carries the reactor's own timestamp into the trace, so the wait between the
                // reactor seeing this session readable and the receive thread reading it becomes
                // visible - it is the one part of the broker's path nothing else measures.
                Latency::SET_LATENCY(message->getProperties(), LatencyPhase::ServerEventReady,
                                     getReactorReadyTimestamp());
                result.anyMessages += 1;
                result.publishMessages += message->is(Message::Type::Publish) ? 1 : 0;
                handleMessage(message);

                // A CONNECT for a client id the broker already knows moves the connection to the
                // session that owns that id, and this session - created when the connection was
                // accepted - is finished with it. MQTT 5, 3.1.4 lets a client send packets without
                // waiting for the CONNACK, so the rest of this buffer can already hold its
                // SUBSCRIBE, and handling it here would register the subscription against a session
                // that is about to be thrown away. Nothing would ever answer it: the bytes are out
                // of the socket, so the edge-triggered reactor has no further event to give.
                if (authenticationPending())
                {
                    // The CONNECT just handled went to an extension and has no answer yet. What
                    // follows it in this buffer belongs to a client nobody has admitted, and is
                    // left where it is - the loop below keeps the unconsumed remainder.
                    break;
                }

                if (message->is(Message::Type::Connect))
                {
                    if (auto owner = connection ? connection->getClientSession() : nullptr;
                        owner && owner.get() != this)
                    {
                        if (offset < m_readBuffer.bytes())
                        {
                            auto pending = std::make_shared<Buffer>();
                            pending->append(m_readBuffer.data() + offset, m_readBuffer.bytes() - offset);
                            owner->adoptPendingBytes(std::move(pending));
                            owner->enqueueReceive(owner);
                        }
                        m_readBuffer.bytes(0);
                        result.noMoreMessages = true;
                        return result;
                    }
                }
            }
            else
            {
                // A packet that was read but did not decode is skipped without a word, so a
                // client that sent something perfectly valid sees it accepted and answered by
                // nothing at all.
                server().logMessage(LogSubject::ServerConnections, LogPriority::Debug,
                                    [this, packetSize]
                                    {
                                        return getClientId() + ": a " + to_string(packetSize) +
                                               " byte packet was read but did not decode - dropped.";
                                    });
            }
        }

        // Whatever followed a CONNECT that is still being authenticated is put aside rather than
        // kept here. Kept here it would be lost: if that CONNECT takes over an existing session the
        // socket goes with it, this session is never read again, and nothing would ever look at
        // this buffer. Whoever completes the authentication hands these bytes to the session that
        // ends up owning the connection - which is this one when nothing was taken over.
        if (authenticationPending() && offset < m_readBuffer.bytes())
        {
            auto awaiting = std::make_shared<Buffer>();
            awaiting->append(m_readBuffer.data() + offset, m_readBuffer.bytes() - offset);
            stashBytesAwaitingAuthentication(std::move(awaiting));
            m_readBuffer.bytes(0);
            return result;
        }

        // Drop consumed bytes; keep any partial-frame remainder for the next call.
        if (offset >= m_readBuffer.bytes())
        {
            m_readBuffer.bytes(0);
            m_readBufferSizer.settle(m_readBuffer);
        }
        else if (offset > 0)
        {
            m_readBuffer.erase(0, offset);
        }

        touchLastClientMessageTimestamp();
    }
    catch (const SessionClosedInHandler&)
    {
        // The handler closed the session itself (the publish rate limit's disconnect action).
        // Nothing in the rest of the buffer is to be read: the connection is gone.
        result.noMoreMessages = true;
    }
    catch (const ConnectionException&)
    {
        // The clientSession hanged up.
        //
        // Named, and it has to be. A graceful DISCONNECT is followed by the socket reaching end of
        // file, so this arrives second, and by then a reconnect on the same client id may already
        // have handed the session its replacement. Closing without saying which connection this is
        // about makes Server::closeSession() ask the session - which answers with the new one, and
        // that is what gets closed. The client is then left holding a connection the broker has
        // stopped reading: its CONNECT was answered, so it believes it is connected, and its
        // SUBSCRIBE is never acknowledged.
        noteCloseSite(1);
        server().closeSession(shared(), false, connection);
        handleConnectionHangup();
        result.noMoreMessages = true;
    }
    catch (const ProtocolException& exception)
    {
        disconnect(exception.getReasonCode(), exception.message());
        result.noMoreMessages = true;
    }
    catch (const Exception& e)
    {
        auto reason = e.what();
        disconnect(ReasonCode::ProtocolError, reason);
        server().logMessage(LogSubject::SessionErrors, LogPriority::Error,
                            [reason]
                            {
                                return std::string(reason) + ".";
                            });
        result.noMoreMessages = true;
    }

    // Can't read more messages
    return result;
}

void ClientSession::handleMessage(const SMessage& sharedMessage)
{
    const Message* msg = sharedMessage.get();

    if (!msg)
    {
        // Continue reading messages
        return;
    }

    // While MQTT is paused an ordinary client session processes nothing except CONNECT: the
    // CONNECT path is what answers with the protocol's server-unavailable reason code and closes
    // the socket. Dropping it here would leave the client waiting for a CONNACK until timeout.
    if (server().isMqttPaused() && !isClusterSession() && !msg->is(Message::Type::Connect))
    {
        return;
    }

    // If the session didn't receive Connect yet, ignore any other messages
    if (!connectMessageReceived() && msg->type() != Message::Type::Connect)
    {
        // Logged rather than dropped in silence: a message discarded here has been read off the
        // socket and decoded, so from the client's side it was accepted, and the connection stays
        // open. Without this line the loss leaves no trace anywhere.
        server().logMessage(LogSubject::ServerConnections, LogPriority::Debug,
                            [this, msg]
                            {
                                return getClientId() + ": " + msg->toString() +
                                       " discarded - no CONNECT received on this session yet.";
                            });
        // Continue reading messages
        return;
    }

    // A CONNECT-time enhanced exchange is in flight: the client may only say AUTH, never
    // anything else - the connection is not established, so no other packet can be answered.
    // A re-authentication exchange on a live connection leaves the state Active, so this guard
    // never matches it - only the CONNECT-time exchange is guarded here.
    if (sessionState() == SessionState::Authenticating && enhancedExchange() != nullptr &&
        msg->type() != Message::Type::Auth)
    {
        server().logMessage(LogSubject::ServerConnections, LogPriority::Debug,
                            [this, msg]
                            {
                                return getClientId() + ": " + msg->toString() +
                                       " discarded - CONNECT not authenticated yet.";
                            });
        return;
    }

    if (auto* trace = serverUnlocked().traceManager(); trace && trace->tracing())
    {
        if (const auto* connect = dynamic_cast<const ConnectMessage*>(msg))
        {
            trace->recordMessage(TraceDirection::Inbound, connect->getClientId(), *msg);
        }
        else
        {
            trace->recordMessage(TraceDirection::Inbound, getClientIdUnlocked(), *msg);
        }
    }

    switch (msg->type())
    {
            using enum Message::Type;
        case Connect:
            handleConnectMessage(sharedMessage);
            break;

        case Auth:
            handleAuthPacket(sharedMessage);
            break;

        case Subscribe:
            if (auto* store = server().reliableMessageStore())
            {
                // Fence pending retained updates before replay. Subsequent publications are
                // staged after this metadata on the same journal and cannot outrun its fsync.
                ReliableMessageStore::Transaction transaction(*store, true);
                handleSubscribeMessage(msg);
                const auto self = shared();
                const auto connection = m_readConnection ? m_readConnection : getConnection();
                transaction.commitAsync({}, [self, connection](exception_ptr failure)
                {
                    failReliableCommit(self, connection, failure);
                });
            }
            else
            {
                handleSubscribeMessage(msg);
            }
            break;

        case Unsubscribe:
            handleUnsubscribeMessage(msg);
            break;

        case Publish:
            if (const auto* publishMessage = dynamic_cast<const PublishMessage*>(msg))
            {
                // If message is a trace, update trace.
                if (const auto messageProperties = publishMessage->getProperties())
                {
                    Latency::SNAP_LATENCY(messageProperties, LatencyPhase::ServerHandler);
                }

                // A mounted listener prefixes the destination with its mount point before the ACL
                // check, so the rule sees the topic the message will really be stored under. The
                // destination is reassigned in place: the wire bytes are parse-input only, and the
                // PUBLISH that goes on to delivery carries the new name. A client cannot publish to
                // a system topic ($SYS, $cluster) anyway, so no exemption is needed here.
                const auto mount = mountPoint();
                if (!mount.empty())
                {
                    const_cast<PublishMessage*>(publishMessage)->setDestination(
                        server().getTopic(std::string(mount) + std::string(publishMessage->destination()->name())));
                }

                string     refusal;
                const auto rc = Server::grantPublish(shared(), publishMessage->destination(), &refusal);
                // Cluster links keep their own rule, as they do for the client id policy: everything a
                // node sends another passes over QoS 1 there, and a link that lost a PUBACK would
                // otherwise see its retransmission refused - a retained update or subscription
                // snapshot silently never arriving. The policy is about client publishers; what runs
                // between nodes of one broker is the broker's own bookkeeping.
                if (rc == ReasonCode::Success && !isClusterSession())
                {
                    // Detection, not the refusal: every duplicate the broker recognizes is
                    // counted, whether the duplicate policy refuses it or lets it through. The
                    // counter is the operator's answer to "is a client stuck on retry" without
                    // reading the log, and $SYS/broker/messages/publish/duplicates is the only
                    // place to see it.
                    const bool retransmission = isRetransmittedPublish(*publishMessage);
                    if (retransmission)
                    {
                        if (auto* statistics = server().systemStatistics())
                        {
                            statistics->registerDuplicatePublish();
                        }
                    }
                    const auto policies = server().behaviourPolicies();
                    const auto duplicateAction = policies
                        ? policies->m_duplicateAction
                        : server().getSettings()->m_server_limits.m_allow_duplicate_messages.asBool()
                            ? BehaviourPolicies::DuplicateAction::Allow
                            : (server().getSettings()->m_server_limits.m_duplicate_action.asString() == "silent"
                               ? BehaviourPolicies::DuplicateAction::Silent
                               : BehaviourPolicies::DuplicateAction::Log);
                    if (retransmission && duplicateAction != BehaviourPolicies::DuplicateAction::Allow)
                    {
                        // Refused out loud, like every other publish refusal: on MQTT 5 the reason
                        // code rides the PUBACK/PUBREC, on MQTT 3 the client is told nothing and the
                        // log is the only record that this publisher's retry went nowhere. Info, the
                        // level the other publish refusals are logged at: a client stuck on retry is
                        // one line a retry, and a policy the operator turned on is not an emergency.
                        // duplicate_action = "silent" turns that line off for a client that retries
                        // too often to read; the refusal and the counter are unchanged either way.
                        if (duplicateAction == BehaviourPolicies::DuplicateAction::Log)
                        {
                            const string topic(publishMessage->destination()->fullName());
                            const string publisher =
                                getUsername().empty() ? string(getClientId()) : string(getUsername());
                            server().logMessage(LogSubject::Publish, LogPriority::Info,
                                                [publisher, topic]
                                                {
                                                    return publisher + ": publish to '" + topic +
                                                           "' refused: allow_duplicate_messages is off and this is a "
                                                           "retransmission.";
                                                });
                        }
                        ackPublishMessage(msg, ReasonCode::Success);
                        break;
                    }
                }
                // The retain switch, and the one refusal here that is not an acknowledgement: with
                // retain_available off a client may not publish retained messages, so a PUBLISH
                // carrying the retain bit is a protocol violation the session cannot continue
                // around. Cluster links and bridges are exempt as they are for the policies above:
                // a remote broker may still carry retained messages into this node, and the
                // switch governs what clients may ask for, not what the broker's own links hand
                // over. The check does not wait for the ACL verdict: the retain bit itself is
                // outside what the server supports, whichever topic it names.
                if (publishMessage->isRetain() && !isClusterSession() && bridgeOrigin().empty() &&
                    !server().getSettings()->m_server_limits.m_retain_available.asBool())
                {
                    throw ProtocolException(getProtocolVersion(), ReasonCode::ProtocolError,
                                            "Retained publication refused: server_limits.retain_available is off");
                }
                // A ceiling on the QoS a client may publish at. Cluster links are exempt as they
                // are for the duplicate policy: their state traffic is QoS 1, so a ceiling of
                // zero would stop one node talking to another. MQTT 5 names the reason; MQTT 3
                // gets only the log line, as with every other refusal here.
                if (rc == ReasonCode::Success && !isClusterSession() &&
                    publishMessage->getQos() > static_cast<Qos>(maxPublishQos()))
                {
                    const string topic(publishMessage->destination()->fullName());
                    server().logMessage(LogSubject::Publish, LogPriority::Info,
                                        [topic]
                                        {
                                            return "publish to '" + topic +
                                                   "' refused: server_limits.max_qos is below the message's QoS.";
                                        });
                    ackPublishMessage(msg, ReasonCode::QosNotSupported);
                    break;
                }
                // Payload-only publish ceiling. Unlike max_packet_size, which drops the whole
                // packet at the reader, an oversized payload is decoded and still completes the
                // QoS 1/2 acknowledgement so the publisher hears the refusal. Cluster links and
                // bridge sessions are exempt like the other client publish policies: their
                // traffic is the broker's own bookkeeping, not a client asking to publish. The
                // limit also never applies to broker-generated state or retained delivery, which
                // do not pass through this client PUBLISH path.
                if (rc == ReasonCode::Success && !isClusterSession() && bridgeOrigin().empty())
                {
                    const auto& messageSizeLimit = server().getSettings()->m_server_limits.m_message_size_limit;
                    const auto  limit = messageSizeLimit.isNull() ? int64_t{0} : messageSizeLimit.asInteger();
                    const auto  payloadSize = static_cast<int64_t>(publishMessage->payloadSize());
                    if (limit > 0 && payloadSize > limit)
                    {
                        const string topic(publishMessage->destination()->fullName());
                        const string publisher =
                            getUsername().empty() ? string(getClientId()) : string(getUsername());
                        server().logMessage(LogSubject::Publish, LogPriority::Info,
                                            [publisher, topic, payloadSize, limit]
                                            {
                                                return publisher + ": publish to '" + topic +
                                                       "' refused: payload of " + to_string(payloadSize) +
                                                       " bytes exceeds server_limits.message_size_limit (" +
                                                       to_string(limit) + ").";
                                            });
                        ackPublishMessage(msg, ReasonCode::ImplementationSpecificError);
                        break;
                    }
                }
                // A per-client rate limit, on the same shape as the size limit: a token bucket
                // refilled at the configured publishes per second, capacity the same number of
                // tokens, so a burst of the limit is allowed and the client is then held to it.
                // Node-local and per session, with cluster links and bridge sessions exempt like
                // every other client publish policy. The refusal is always counted; whether it is
                // logged, dropped silently or disconnects the session is the configured action.
                if (rc == ReasonCode::Success && !isClusterSession() && bridgeOrigin().empty())
                {
                    const auto& settings = server().getSettings();
                    const auto policies = server().behaviourPolicies();
                    const auto rateLimit = policies
                        ? policies->m_publishRateLimit
                        : (settings->m_server_limits.m_publish_rate_limit.isNull()
                           ? 0
                           : settings->m_server_limits.m_publish_rate_limit.asInteger());
                    if (rateLimit > 0)
                    {
                        if (m_rateBucket.limit() != rateLimit)
                        {
                            m_rateBucket.setLimit(rateLimit);
                        }
                        if (!m_rateBucket.tryTake(std::chrono::steady_clock::now()))
                        {
                            if (auto* statistics = server().systemStatistics())
                            {
                                statistics->registerRateLimitExceeded();
                            }
                            const auto rateAction =
                                policies ? policies->m_publishRateAction
                                         : (settings->m_server_limits.m_publish_rate_action.asString() == "silent"
                                            ? BehaviourPolicies::RateAction::Silent
                                            : (settings->m_server_limits.m_publish_rate_action.asString() == "disconnect"
                                               ? BehaviourPolicies::RateAction::Disconnect
                                               : BehaviourPolicies::RateAction::Log));
                            const auto action = rateAction == BehaviourPolicies::RateAction::Disconnect
                                ? "disconnect"
                                : rateAction == BehaviourPolicies::RateAction::Silent
                                    ? "silent"
                                    : "log";
                            const string topic(publishMessage->destination()->fullName());
                            const string publisher =
                                getUsername().empty() ? string(getClientId()) : string(getUsername());
                            const auto refusalReason = publisher + ": publish to '" + topic +
                                                       "' refused: server_limits.publish_rate_limit (" +
                                                       to_string(rateLimit) + " per second) exceeded";
                            if (action == "disconnect")
                            {
                                // The connection whose bytes this pass is handling, named before
                                // any close: a takeover may replace the session's connection
                                // between here and the close, and this refusal is about the one
                                // that sent the publish. Same rule as disconnect().
                                const auto disconnectConnection =
                                    m_readConnection ? m_readConnection : getConnection();
                                try
                                {
                                    // Flushed synchronously, as disconnectForPause() does:
                                    // closeSession() below drops whatever still waits in the
                                    // write buffer, and an unsent DISCONNECT would never tell an
                                    // MQTT 5 client why it was closed. MQTT 3 has no server
                                    // DISCONNECT packet, so the close itself is the whole signal.
                                    if (getProtocolVersion() == ProtocolVersion::MqttV5)
                                    {
                                        const auto writeBuffer = socketWriteBuffer();
                                        writeBuffer->appendDisconnectToBuffer(ReasonCode::QuotaExceeded);
                                        auto exchange = std::make_unique<Buffer>();
                                        writeBuffer->send(exchange);
                                    }
                                }
                                catch (const Exception&)
                                {
                                    // The socket is unusable: the close below still takes the
                                    // session down.
                                }
                                server().logMessage(LogSubject::Publish, LogPriority::Info,
                                                    [refusalReason]
                                                    {
                                                        return refusalReason + ".";
                                                    });
                                // Closing as a hangup, not a graceful goodbye: the client did not
                                // say goodbye, and the protocol says the last will goes out for
                                // a connection closed by the server (with its delay, if one was
                                // asked for). clearLastWill() is deliberately not called.
                                if (disconnectConnection)
                                {
                                    disconnectConnection->setHangup(true);
                                }
                                noteDisconnect(DisconnectInitiator::Server, ReasonCode::QuotaExceeded);
                                server().closeSession(shared(), false, disconnectConnection);
                                throw SessionClosedInHandler{};
                            }
                            if (action != "silent")
                            {
                                server().logMessage(LogSubject::Publish, LogPriority::Info,
                                                    [refusalReason]
                                                    {
                                                        return refusalReason + ".";
                                                    });
                            }
                            ackPublishMessage(msg, ReasonCode::QuotaExceeded);
                            break;
                        }
                    }
                }
                if (rc == ReasonCode::Success)
                {
                    if (const auto policies = server().publishSchemaPolicies(); policies &&
                        !publishMessage->destination()->isCluster())
                    {
                        const auto& destination = *publishMessage->destination();
                        const auto topic = destination.fullName();
                        const auto payload = publishMessage->payload();
                        const bool retainedClear = publishMessage->isRetain() && payload.empty();
                        const bool clusterControl = (topic == "cluster/hello" || topic == "cluster/join" ||
                            topic == "cluster/node-action") && getUsername() == "cluster";
                        if (!retainedClear && !clusterControl)
                        {
                            const auto decision = policies->validate(destination.path(), payload);
                            if (!decision.accepted)
                            {
                                // A QoS 2 message accepted before a restart can still be awaiting PUBREL;
                                // its ack must not be re-sent as a refusal.
                                if (publishMessage->getQos() == Qos::Qos2)
                                {
                                    const shared_lock lock(m_mutex);
                                    if (m_unreleasedQos2Ids.contains(publishMessage->getId()))
                                    {
                                        ackPublishMessage(msg, ReasonCode::Success);
                                        break;
                                    }
                                }
                                if (decision.drop && decision.rule)
                                {
                                    // Accept and discard: the publisher sees a successful
                                    // acknowledgement, nothing is delivered or retained.
                                    const std::string topicName(topic);
                                    const auto policyName = decision.rule->name;
                                    server().logMessage(LogSubject::Publish, LogPriority::Info,
                                                        [topicName, policyName]
                                                        {
                                                            return "publish to '" + topicName + "' dropped (policy '" + policyName + "').";
                                                        });
                                    server().reportDroppedMessage(sharedMessage, publishMessage->getQos(), getClientId(),
                                                                  "policy_prevented");
                                    ackPublishMessage(msg, ReasonCode::Success);
                                    break;
                                }
                                if (decision.disconnect && decision.rule)
                                {
                                    // Close the publisher's connection, publishing its last will,
                                    // as the rate-limit disconnect action does. MQTT 5 carries the
                                    // payload-format-invalid reason in DISCONNECT; MQTT 3 has no
                                    // server DISCONNECT and just loses the connection.
                                    const std::string topicName(topic);
                                    const auto policyName = decision.rule->name;
                                    server().logMessage(LogSubject::Publish, LogPriority::Info,
                                                        [topicName, policyName]
                                                        {
                                                            return "publish to '" + topicName + "' refused: policy '" + policyName + "' disconnects the publisher.";
                                                        });
                                    const auto disconnectConnection =
                                        m_readConnection ? m_readConnection : getConnection();
                                    try
                                    {
                                        if (getProtocolVersion() == ProtocolVersion::MqttV5)
                                        {
                                            const auto writeBuffer = socketWriteBuffer();
                                            writeBuffer->appendDisconnectToBuffer(ReasonCode::PayloadFormatInvalid);
                                            auto exchange = std::make_unique<Buffer>();
                                            writeBuffer->send(exchange);
                                        }
                                    }
                                    catch (const Exception&)
                                    {
                                        // The socket is unusable: the close below still takes the
                                        // session down.
                                    }
                                    if (disconnectConnection)
                                    {
                                        disconnectConnection->setHangup(true);
                                    }
                                    noteDisconnect(DisconnectInitiator::Server, ReasonCode::PayloadFormatInvalid);
                                    server().closeSession(shared(), false, disconnectConnection);
                                    throw SessionClosedInHandler{};
                                }
                                if (decision.redirect && decision.rule && !decision.rule->redirectTopic.empty())
                                {
                                    // Route the payload to the configured redirect topic instead of
                                    // refusing the publish. The redirect goes through the ordinary
                                    // delivery path, which never re-enters schema validation, so a
                                    // redirect loop is impossible. The client is told the publish was
                                    // accepted: the payload is delivered, only somewhere else.
                                    const std::string topicName(topic);
                                    const auto redirectTopic = decision.rule->redirectTopic;
                                    const auto policyName = decision.rule->name;
                                    server().logMessage(LogSubject::Publish, LogPriority::Info,
                                                        [topicName, redirectTopic, policyName]
                                                        {
                                                            return "publish to '" + topicName + "' redirected to '" + redirectTopic + "' (policy '" + policyName + "').";
                                                        });
                                    auto redirectMessage = make_shared<mqtt::PublishMessage>(
                                        server().getTopic(redirectTopic), payload);
                                    if (!decision.rule->userProperties.empty())
                                    {
                                        auto properties = publishMessage->getProperties()
                                            ? publishMessage->getProperties()->clone()
                                            : std::static_pointer_cast<IMessageProperties>(make_shared<MessageProperties>());
                                        for (const auto& property: decision.rule->userProperties)
                                        {
                                            properties->setUserProperty(property.first, property.second);
                                        }
                                        redirectMessage->setProperties(properties);
                                    }
                                    // Internal delivery, the same path retained replay and the last
                                    // will take: the payload goes to the configured topic, and the
                                    // client is told the publish was accepted. No validation is
                                    // re-entered here, so a redirect cannot loop.
                                    server().getSubscriptionManager()->publishMessage(redirectMessage);
                                    ackPublishMessage(msg, ReasonCode::Success);
                                    break;
                                }
                                ackPublishMessage(msg, ReasonCode::PayloadFormatInvalid);
                                break;
                            }
                        }
                    }
                    if (const auto transformations = server().publishTransformations();
                        transformations && !publishMessage->destination()->isCluster())
                    {
                        const auto& destination = *publishMessage->destination();
                        const auto  topicName = destination.fullName();
                        const auto  currentPayload = publishMessage->payload();
                        const bool  retainedClear = publishMessage->isRetain() && currentPayload.empty();
                        const bool  clusterControl = (topicName == "cluster/hello" || topicName == "cluster/join" ||
                            topicName == "cluster/node-action") && getUsername() == "cluster";
                        if (!retainedClear && !clusterControl)
                        {
                            const auto decision = transformations->transform(destination.path(), topicName, currentPayload);
                            if (!decision.accepted)
                            {
                                // A QoS 2 message accepted before a restart can still be awaiting PUBREL;
                                // its ack must not be re-sent as a refusal.
                                if (publishMessage->getQos() == Qos::Qos2)
                                {
                                    const shared_lock lock(m_mutex);
                                    if (m_unreleasedQos2Ids.contains(publishMessage->getId()))
                                    {
                                        ackPublishMessage(msg, ReasonCode::Success);
                                        break;
                                    }
                                }
                                const std::string refusedTopic(topicName);
                                const auto        policyName = decision.rule ? decision.rule->name : std::string();
                                const auto        failure = decision.error;
                                server().logMessage(LogSubject::Publish, LogPriority::Info,
                                                    [refusedTopic, policyName, failure]
                                                    {
                                                        return "publish to '" + refusedTopic + "' refused: transformation policy '" +
                                                               policyName + "' failed: " + failure;
                                                    });
                                ackPublishMessage(msg, ReasonCode::ImplementationSpecificError);
                                break;
                            }
                            if (decision.matched && decision.payload != currentPayload)
                            {
                                // The handler receives the message as const, but it is this
                                // session's own parsed PUBLISH and is rewritten in place before
                                // delivery, retain storage and queueing.
                                const_cast<PublishMessage*>(publishMessage)->setPayload(decision.payload);
                            }
                        }
                    }
                    if (const auto sparkplug = server().sparkplugConfig();
                        sparkplug && sparkplug->m_enabled && !publishMessage->destination()->isCluster())
                    {
                        const auto&      destination = *publishMessage->destination();
                        const std::string topicText(destination.fullName());
                        const auto       messageType = sparkplugMessageType(*sparkplug, destination.path());
                        SparkplugPayload decoded;
                        bool             decodedOk = false;

                        if (!messageType.empty() &&
                            (sparkplug->m_validatePayloads || sparkplug->m_publishJson || sparkplug->m_fanoutMetrics))
                        {
                            std::string decodeError;
                            bool valid = decodeSparkplugPayload(publishMessage->payload(), decoded, decodeError);
                            if (valid && sparkplug->m_validatePayloads)
                                valid = validateSparkplugPayload(decoded, messageType, decodeError);
                            if (!valid)
                            {
                                if (auto* statistics = server().systemStatistics())
                                    statistics->registerSparkplugInvalidPayload();
                                const auto invalidAction = sparkplug->m_invalidAction;
                                const auto logTopic = topicText;
                                server().logMessage(LogSubject::Publish, LogPriority::Info,
                                                    [logTopic, decodeError, invalidAction]
                                                    {
                                                        return "publish to '" + logTopic +
                                                               "' SparkplugB payload invalid: " + decodeError +
                                                               (invalidAction == SparkplugInvalidAction::Log
                                                                    ? " (delivered unchanged)."
                                                                    : invalidAction == SparkplugInvalidAction::Reject
                                                                        ? " (publish rejected)."
                                                                        : " (publish dropped).");
                                                    });
                                if (invalidAction == SparkplugInvalidAction::Reject)
                                {
                                    ackPublishMessage(msg, ReasonCode::PayloadFormatInvalid);
                                    break;
                                }
                                if (invalidAction == SparkplugInvalidAction::Drop)
                                {
                                    server().reportDroppedMessage(sharedMessage, publishMessage->getQos(), getClientId(),
                                                                  "policy_prevented");
                                    ackPublishMessage(msg, ReasonCode::Success);
                                    break;
                                }
                            }
                            else
                            {
                                decodedOk = true;
                            }
                        }

                        const auto action = sparkplugActionFor(*sparkplug, destination.path());
                        if (!action.certificateTopic.empty())
                        {
                            // Retain the birth message under its certificate topic through the
                            // internal delivery path: it neither re-enters client policies nor
                            // returns to this publish path, so a certificate copy cannot loop.
                            auto certificate = make_shared<mqtt::PublishMessage>(
                                server().getTopic(action.certificateTopic), publishMessage->payload(),
                                static_cast<MessageId>(0), true);
                            // Broker-originated publication: the certificate topic is a system
                            // topic ($sparkplug/...), which a client-domain publication may not
                            // write or retain.
                            server().getSubscriptionManager()->publishMessage(certificate, MessageDomain::Server);
                        }
                        else if (action.rewriteNdeathTimestamp)
                        {
                            const auto rewritten = rewriteSparkplugTimestamp(publishMessage->payload(),
                                                                           sparkplugTimestampNowMs());
                            const_cast<PublishMessage*>(publishMessage)->setPayload(rewritten);
                            if (decodedOk && (sparkplug->m_publishJson || sparkplug->m_fanoutMetrics))
                            {
                                std::string decodeError;
                                decodedOk = decodeSparkplugPayload(publishMessage->payload(), decoded, decodeError);
                            }
                        }

                        if (decodedOk)
                        {
                            if (sparkplug->m_publishJson)
                            {
                                const auto json = sparkplugPayloadToJson(topicText, decoded);
                                auto jsonMessage = make_shared<mqtt::PublishMessage>(
                                    server().getTopic("$sparkplug/json/" + topicText), json);
                                server().getSubscriptionManager()->publishMessage(jsonMessage, MessageDomain::Server);
                            }
                            if (sparkplug->m_fanoutMetrics)
                            {
                                for (const auto& publication: sparkplugMetricFanout(destination.path(), decoded))
                                {
                                    auto metricMessage = make_shared<mqtt::PublishMessage>(
                                        server().getTopic(publication.topic), publication.payload);
                                    server().getSubscriptionManager()->publishMessage(metricMessage, MessageDomain::Server);
                                }
                            }
                        }
                    }
                    if (auto* store = server().reliableMessageStore(); store && !publishMessage->destination()->isSystem())
                    {
                        if (!server().deliversOnReceiveThread())
                        {
                            throw ProtocolException(getProtocolVersion(), ReasonCode::ServerUnavailable,
                                                    "Reliable publication requires standalone without bridges");
                        }
                        ReliableMessageStore::Transaction transaction(*store);
                        handlePublishMessage(sharedMessage);
                        if (publishMessage->getQos() == Qos::Qos1)
                        {
                            // Keep receive workers free for other clients and keep-alives while
                            // the journal groups publications behind one durable barrier.
                            const auto self = shared();
                            const auto connection = m_readConnection ? m_readConnection : getConnection();
                            const auto buffer = socketWriteBuffer();
                            transaction.commitAsync(
                                [self, connection, buffer, sharedMessage]
                                {
                                    self->incrementPublishReceiveCount();
                                    // A late commit belongs to its original connection, never a
                                    // replacement that has already reused this packet identifier.
                                    if (self->getConnection() == connection)
                                        buffer->appendAckToBuffer(sharedMessage.get(), ReasonCode::Success);
                                },
                                [self, connection](exception_ptr failure)
                                {
                                    failReliableCommit(self, connection, failure);
                                });
                            return;
                        }
                        transaction.commit();
                    }
                    else
                    {
                        handlePublishMessage(sharedMessage);
                    }
                }
                else
                {
                    // Said out loud, because on MQTT 3.1 and 3.1.1 the PUBACK carries no reason
                    // code: the client is told nothing, and a publisher that logs its own sends
                    // records a success that never happened. The topic is named because the same
                    // refusal is what keeps a message out of every tap that would have covered it.
                    const string topic(publishMessage->destination()->fullName());
                    const string publisher =
                        getUsername().empty() ? string(getClientId()) : string(getUsername());
                    server().logMessage(LogSubject::Publish, LogPriority::Info,
                                        [publisher, topic, refusal, rc]
                                        {
                                            return publisher + ": publish to '" + topic +
                                                   "' refused (" + xmq::toString(rc) + ")" +
                                                   (refusal.empty() ? string{} : ": " + refusal) + ".";
                                        });
                }
                ackPublishMessage(msg, rc);
            }
            break;

        case PublishRelease:
            handlePublishReleaseMessage(msg);
            break;

        case Disconnect:
            handleDisconnect(msg);
            break;

        case ConnectAck:
        case SubscribeAck:
            server().logMessage(LogSubject::Ack, LogPriority::Debug,
                                [prefix = prefix(), msg]
                                {
                                    return prefix + msg->toString();
                                });
            break;

        case PublishAck:
        case PublishReceived:
        case PublishComplete:
        case UnsubscribeAck:
        case PingResp:
            if (isConnected())
            {
                receivedAck(msg->getId(), msg->type());
            }
            break;

        case PingReq:
            handlePingReq(msg);
            break;

        case Undefined:
            throw Exception("Unsupported message type " + Message::messageTypeName(msg->type()));
    }
}

void ClientSession::handleConnectionHangup()
{
    server().logMessage(LogSubject::ServerConnections, LogPriority::Debug,
                        [this]
                        {
                            return prefix() + getClientId() + " hangup.";
                        });

    // MQTT 5 lets the client ask for its will to wait: a device that loses its link for a moment
    // and reconnects has not failed, and announcing it as failed is noise the delay exists to
    // prevent. The session timer publishes it when the delay passes - or when the session ends
    // first, since the will is due at whichever comes earlier. A client that comes back in the
    // meantime cancels it.
    int64_t delaySeconds = 0;
    if (const auto connectProperties = getConnectProperties(); connectProperties)
    {
        (void) connectProperties->getProperty(Property::WillDelayInterval, delaySeconds);
    }

    if (delaySeconds <= 0)
    {
        publishLastWill();
        return;
    }

    {
        const unique_lock lock(m_mutex);
        m_willDeadline = DateTime::clock::now() + chrono::seconds(delaySeconds);
        armSessionTimerUnlocked();
    }

    server().logMessage(LogSubject::ServerConnections, LogPriority::Debug,
                        [this, delaySeconds]
                        {
                            return prefix() + getClientId() + ": last will delayed by " +
                                   to_string(delaySeconds) + " second(s).";
                        });
}

void ClientSession::publishLastWill()
{
    const auto lwtMessage = getLastWillMessage(server().getTopicManager());
    if (!lwtMessage)
    {
        return;
    }

    server().logMessage(LogSubject::ServerConnections, LogPriority::Debug,
                        [prefix = prefix(), lwtMessage]
                        {
                            return prefix + "last will message: " + lwtMessage->toString() + ".";
                        });
    server().getSubscriptionManager()->publishMessage(lwtMessage);

    // Forgotten once published: the delay path and the session-expiry path both lead here, and the
    // will must be announced once rather than once per path that noticed it was due.
    discardLastWill();

    const unique_lock lock(m_mutex);
    m_willDeadline = noDeadline;
}

void ClientSession::cancelPendingWillUnlocked()
{
    // The deadline only. The timer event already in the queue fires, finds nothing due, and arms
    // itself at whatever the session waits on next - the same rule clearSessionUnlocked() follows
    // for the expiration deadline. Cancelling the event from here is what hung a pipelined
    // CONNECT: cancel() waits for the timer's own lock while the thread running the event waits
    // for this session's, and the CONNACK was never written.
    m_willDeadline = noDeadline;
}

void ClientSession::setEnhancedExchange(std::shared_ptr<EnhancedExchange> exchange)
{
    // A takeover or a re-CONNECT can replace this session's exchange while an answer from the
    // previous one is still in flight. The atomic swap makes the stale answer fail its own
    // check below rather than acting on the new exchange.
    m_enhancedExchange.store(std::move(exchange));
}

std::shared_ptr<ClientSession::EnhancedExchange> ClientSession::enhancedExchange() const
{
    return m_enhancedExchange.load();
}

void ClientSession::clearEnhancedExchange()
{
    m_enhancedExchange.store(nullptr);
}

void ClientSession::setRecheckCredential(std::string username, std::string password, std::string extensionName,
                                         const std::chrono::seconds interval)
{
    const auto lock = std::scoped_lock(m_recheckCredentialLock);
    m_recheckCredential = RecheckCredential{.username = std::move(username),
                                              .password = std::move(password),
                                              .extensionName = std::move(extensionName),
                                              .interval = interval,
                                              .nextDue = std::chrono::steady_clock::now() + interval};
}

std::optional<ClientSession::RecheckCredential> ClientSession::recheckCredential() const
{
    const auto lock = std::scoped_lock(m_recheckCredentialLock);
    return m_recheckCredential;
}

std::optional<ClientSession::RecheckCredential> ClientSession::takeDueRecheckCredential()
{
    const auto lock = std::scoped_lock(m_recheckCredentialLock);
    if (!m_recheckCredential)
    {
        return std::nullopt;
    }
    const auto now = std::chrono::steady_clock::now();
    if (now < m_recheckCredential->nextDue)
    {
        return std::nullopt;
    }
    m_recheckCredential->nextDue = now + m_recheckCredential->interval;
    return m_recheckCredential;
}

void ClientSession::postReceiveAction(std::function<void()> action)
{
    if (!action)
    {
        return;
    }
    {
        const auto lock = std::scoped_lock(m_receiveActionsMutex);
        m_receiveActions.push_back(std::move(action));
    }
    enqueueReceive(shared());
}

void ClientSession::runReceiveActions()
{
    for (;;)
    {
        vector<std::function<void()>> actions;
        {
            const auto lock = std::scoped_lock(m_receiveActionsMutex);
            actions.swap(m_receiveActions);
        }
        if (actions.empty())
        {
            return;
        }
        for (auto& action: actions)
        {
            try
            {
                action();
            }
            catch (const std::exception& exception)
            {
                server().logMessage(LogSubject::ServerConnections, LogPriority::Error,
                                    [this, message = std::string(exception.what())]
                                    {
                                        return prefix() + "deferred receive action failed: " + message;
                                    });
            }
        }
    }
}

void ClientSession::clearRecheckCredential()
{
    const auto lock = std::scoped_lock(m_recheckCredentialLock);
    m_recheckCredential.reset();
}

void ClientSession::setEnhancedConnectMessage(const SConnectMessage& message)
{
    m_enhancedConnectMessage.store(message);
}

SConnectMessage ClientSession::enhancedConnectMessage() const
{
    return m_enhancedConnectMessage.load();
}

void ClientSession::sendAuthPacket(const ReasonCode reasonCode, const std::string& data)
{
    // Written through the same buffer as every other session message, so the packet goes out in
    // order behind whatever the session already queued. The writer is the protocol writer, so
    // the packet goes out as MQTT 5's AUTH - the caller has already established that.
    const auto exchange = enhancedExchange();
    if (!exchange)
    {
        return;
    }

    auto message = std::make_shared<AuthMessage>(reasonCode);
    message->setAuthenticationMethod(exchange->m_method);
    if (!data.empty())
    {
        message->setAuthenticationData(data);
    }

    const auto writeBuffer = socketWriteBuffer();
    const bool appended = writeBuffer->appendMessageToBuffer(*message, MessageFlags{}, MessageId{0}, 0, {},
                                                             getMaximumPacketSize(), false);
    if (!appended)
    {
        return;
    }

    try
    {
        std::unique_ptr<Buffer> sent = std::make_unique<Buffer>();
        writeBuffer->send(sent);
    }
    catch (const Exception&)
    {
        // The socket is unusable; the close path, not this send, takes the session down.
    }
}

void ClientSession::handleAuthPacket(const SMessage& message)
{
    const auto authMessage = dynamic_pointer_cast<AuthMessage>(message);
    if (!authMessage)
    {
        return;
    }

    auto exchange = enhancedExchange();

    if (!exchange)
    {
        // A re-authentication request may start here: AUTH 0x19 on a live connection is the only
        // way an auth exchange begins outside the CONNECT flow. Everything else with no exchange
        // in flight - a CONNECT-time exchange answered on a session already past the CONNECT, a
        // re-auth during the CONNECT window - is a protocol error.
        if (authMessage->getReasonCode() == ReasonCode::ReAuthenticate)
        {
            if (sessionState() != SessionState::Active)
            {
                disconnect(ReasonCode::ProtocolError, "AUTH 0x19 on a session that has not completed its CONNECT");
                return;
            }
            const auto method = authMessage->getAuthenticationMethod();
            if (method.empty())
            {
                disconnect(ReasonCode::ProtocolError, "AUTH 0x19 with no AuthenticationMethod");
                return;
            }
            if (method != authenticationMethod())
            {
                // Re-authentication must run under the same method it started with - the whole
                // exchange is keyed on it.
                disconnect(ReasonCode::ProtocolError, "AUTH 0x19 method does not match the CONNECT method");
                return;
            }
            auto reauthExchange = std::make_shared<EnhancedExchange>();
            reauthExchange->m_method = method;
            reauthExchange->m_isReauth = true;
            setEnhancedExchange(reauthExchange);

            const auto data = authMessage->getAuthenticationData();
            server().runEnhancedAuthStep(shared(), reauthExchange->m_method, true, data);
            return;
        }

        server().logMessage(LogSubject::ServerConnections, LogPriority::Warning,
                            [prefix = prefix()]
                            {
                                return prefix + "AUTH received with no authentication exchange in flight - protocol error.";
                            });
        disconnect(ReasonCode::ProtocolError, "AUTH with no authentication exchange in flight");
        return;
    }

    // The method must match the exchange it arrived under - an exchange runs under one method
    // from CONNECT to CONNACK, and the client re-states it in every AUTH it sends.
    const auto method = authMessage->getAuthenticationMethod();
    if (method != exchange->m_method)
    {
        disconnect(ReasonCode::ProtocolError, "AUTH method does not match the exchange");
        return;
    }

    if (exchange->m_isReauth)
    {
        // A re-authentication exchange is already running: the client continues it with 0x18, and
        // says what it has left to say. So is 0x19 (it must not start a second one), so mustn't
        // arrive. (The trigger path above already handles the first 0x19.)
        if (authMessage->getReasonCode() != ReasonCode::ContinueAuthentication)
        {
            disconnect(ReasonCode::ProtocolError, "unexpected AUTH reason code during re-authentication");
            return;
        }
    }
    else
    {
        // CONNECT-time exchange: the client must continue with 0x18.
        if (authMessage->getReasonCode() != ReasonCode::ContinueAuthentication)
        {
            disconnect(ReasonCode::ProtocolError, "unexpected AUTH reason code during CONNECT");
            return;
        }
    }

    server().runEnhancedAuthStep(shared(), exchange->m_method, exchange->m_isReauth,
                                 authMessage->getAuthenticationData());
}

void ClientSession::handleConnectMessage(const SMessage& message)
{
    {
        // The packet is here, the verdict is not. The deadline does not move: a CONNECT that is
        // never answered - an authenticator that hangs, a queue that is not draining - leaves the
        // connection to be closed at the same timeout as a CONNECT that never came, which is what
        // MQTT asks of a server that cannot get as far as a CONNACK.
        const unique_lock lock(m_mutex);
        setSessionStateUnlocked(SessionState::Authenticating);
    }

    if (const auto connectMessage = dynamic_pointer_cast<ConnectMessage>(message))
    {
        const auto sharedSession = shared();
        if (const auto reasonCode = server().handleConnectMessage(sharedSession, connectMessage);
            reasonCode == ReasonCode::Success)
        {
            scheduleIdleDisconnect();
            setConnectMessageReceived(true);
        }
        else
        {
            server().logMessage(LogSubject::Connect, LogPriority::Error,
                                format("Session rejected, reason: {}.", xmq::toString(reasonCode)));
        }
    }
}

void ClientSession::ackPublishMessage(const Message* message, const ReasonCode reasonCode)
{
    incrementPublishReceiveCount();

    switch (message->getQos())
    {
            using enum Qos;
        case Qos0:
            break;
        case Qos1:
        case Qos2:
            socketWriteBuffer()->appendAckToBuffer(message, reasonCode);
            break;
        case Invalid:
            break;
    }
}

void ClientSession::handlePublishMessage(const SMessage& message)
{
    const auto publishMessage = dynamic_pointer_cast<PublishMessage>(message);

    publishMessage->setSender(getClientId());

    // A message published by a bridge's own connection is bridged traffic, and has to be marked
    // as such so Subscription::deliverTo() will not hand it to a bridge subscription and send it
    // straight back. Bridge::acceptRemoteMessage() marks the messages this server pulls in; this
    // marks the ones a remote bridge pushes at us, which is the other half. Without it a pair of
    // bridges pointing at each other echoes every message between them without end - each side
    // seeing an unmarked message and dutifully forwarding it on.
    if (const auto origin = bridgeOrigin();
        !origin.empty())
    {
        publishMessage->setSourceNode(origin);
    }

    if (m_logPublishMessages)
    {
        server().logMessage(LogSubject::Publish, LogPriority::Debug,
                            [prefix = prefix(), publishMessage]
                            {
                                stringstream str;
                                str << prefix << "Received: " << *publishMessage << ".";
                                return str.str();
                            });
    }

    if (publishMessage->getQos() == Qos::Qos2 && !beginQos2Receive(publishMessage->getId()))
    {
        // A repeat of a PUBLISH already delivered and still awaiting PUBREL. Delivering again would
        // break exactly-once, so only the PUBREC the caller sends is owed here.
        return;
    }

    const auto notifyExtensions = [](ClientSession& session, const auto& published)
    {
        auto& extensions = session.server().extensions();
        const auto watching = extensions.watching();
        const auto tapping = extensions.tapping();
        if (!watching && !tapping)
        {
            return;
        }

        // Extensions see the topic as the client named it, without the listener's mount prefix -
        // the same view XMQ_EVENT_SUBSCRIBED reports. The prefix is the broker's internal storage
        // detail, not something a plugin should have to know about.
        const auto topicName = clientFacingTopicName(published->destination(), session.mountPoint());
        if (watching)
        {
            // Raised where the broker accepted the message, before delivery: an observer is watching
            // what clients did, not what subscribers received. The payload is not passed on - copying
            // every message body through the queue would make observation cost more than delivery.
            extensions.publishEvent(XMQ_EVENT_PUBLISHED, session.getClientId(), session.getUsername(), topicName,
                                    published->payloadSize(), static_cast<uint8_t>(published->getQos()),
                                    published->isRetain());
        }

        if (tapping)
        {
            // Only the taps that asked for this topic pay for the body; the broker copies it no
            // further than the extensions that have a matching filter.
            extensions.publishMessage(session.getClientId(), session.getUsername(), topicName,
                                      reinterpret_cast<const char*>(published->payloadData()),
                                      published->payloadSize(), static_cast<uint8_t>(published->getQos()),
                                      published->isRetain());
        }
    };
    if (auto* transaction = ReliableMessageStore::Transaction::current())
    {
        transaction->onCommit([self = shared(), publishMessage, notifyExtensions]
        {
            notifyExtensions(*self, publishMessage);
        });
    }
    else
    {
        notifyExtensions(*this, publishMessage);
    }

    if (publishMessage->destination()->fullName() == "cluster/hello" && getUsername() == "cluster")
    {
        // Verify the target's identity before an authenticated remote node action.
        server().getCluster()->answerHello(publishMessage);
    }
    else if ((publishMessage->destination()->fullName() == "cluster/join" ||
              publishMessage->destination()->fullName() == "cluster/node-action") && getUsername() == "cluster")
    {
        server().getCluster()->acceptSharedJoin(publishMessage);
    }
    else if (publishMessage->destination()->isCluster())
    {
        server().acceptClusterMessage(publishMessage);
    }
    else if (server().deliversOnReceiveThread())
    {
        // Delivered here, with no hand-off. The PUBACK that follows waits for it.
        server().getMessageDeliveryThreads().deliverNow(publishMessage);
    }
    else
    {
        // Handed to the delivery pool, so the publisher's PUBACK is not gated by delivery into a slow
        // subscriber, a bridge or the store. The pool preserves per-publisher order.
        server().getMessageDeliveryThreads().publishMessage(publishMessage);
    }
}

void ClientSession::handleSubscribeMessage(const Message* msg)
{
    if (const auto* subscriptionMessage = dynamic_cast<const SubscribeMessage*>(msg))
    {
        server().logMessage(LogSubject::Subscribe, LogPriority::Debug,
                            [msg]
                            {
                                return "Received: " + msg->toString() + ".";
                            });

        if (server().extensions().watching())
        {
            for (const auto& destination: subscriptionMessage->getDestinations())
            {
                if (destination.m_topic == nullptr)
                {
                    continue;
                }
                server().extensions().publishEvent(XMQ_EVENT_SUBSCRIBED, getClientId(), getUsername(),
                                                   destination.m_topic->fullName(), 0,
                                                   destination.m_subscribeOptions.m_maxQos, false);
            }
        }

        // A mounted listener prefixes every filter with its mount point before the ACL check and
        // before the subscription is installed, so the rule and the subscription table see the
        // topic the client's traffic really lives under. The destinations are reassigned in place:
        // the SUBSCRIBE packet is not echoed back, and the subscription the client holds is keyed on
        // the mounted name, which is what a later PUBLISH from a mounted session resolves to.
        // System topics ($SYS, $cluster) are exempt: the broker names them without any prefix, so
        // a mounted client subscribing to $SYS/# keeps seeing the broker's own metrics. A shared
        // subscription is mounted after its "$share/<group>/" part, so it stays shared.
        const auto mount = mountPoint();
        if (!mount.empty())
        {
            // The SUBSCRIBE packet is parse-input only; the destinations are reassigned in place so
            // the subscription is installed under the mounted name.
            auto& destinations = const_cast<Destinations&>(subscriptionMessage->getDestinations());
            for (auto& destination: destinations)
            {
                if (destination.m_topic != nullptr)
                {
                    const auto mountedName = mountedFilterName(destination.m_topic, mount);
                    if (mountedName != destination.m_topic->name())
                    {
                        destination.m_topic = server().getTopic(mountedName);
                    }
                }
            }
        }

        uint32_t subscriptionId = 0;
        if (subscriptionMessage->getProperties())
        {
            subscriptionId = getSubscriptionId(subscriptionMessage);
        }

        const auto  clientSession = dynamic_pointer_cast<ClientSession>(shared());
        const auto& destinations = subscriptionMessage->getDestinations();

        vector<NewSubscription> subscriptions;
        vector<uint8_t>         subscriptionResults;
        subscriptions.reserve(destinations.size());
        for (const auto& destination: destinations)
        {
            auto reasonCode = Server::grantSubscription(clientSession, destination.m_topic);
            auto subscriptionResult = reasonCode == ReasonCode::Success
                                          ? destination.m_subscribeOptions.m_maxQos
                                          : static_cast<uint8_t>(reasonCode);

            subscriptionResults.push_back(subscriptionResult);
            if (reasonCode != ReasonCode::Success)
            {
                // Silent otherwise: a refused filter delivers nothing, and the CLI shows only that
                // SUBSCRIBE "succeeded". Mosquitto-style rules make a wildcard broader than the
                // allowed exact topic a refusal, which is the case an operator most needs to see.
                const string filter(destination.m_topic->filterName());
                const string subscriber =
                    getUsername().empty() ? string(getClientId()) : string(getUsername());
                server().logMessage(LogSubject::Subscribe, LogPriority::Info,
                                    [subscriber, filter, reasonCode]
                                    {
                                        return subscriber + ": subscribe to '" + filter +
                                               "' refused (" + xmq::toString(reasonCode) + ").";
                                    });
                continue; // A refused SUBACK must not install a subscription or deliver retained data.
            }
            const bool existed = isSubscribed(destination.m_topic->name());
            subscriptions.push_back({server().subscribeClient(clientSession, destination, subscriptionId), existed});
        }

        const auto subscriptionAck = make_shared<SubscribeAckMessage>(subscriptionMessage->getId(), subscriptionResults);

        postMessage(subscriptionAck, Qos::Qos0, {}, false);

        sendRetainedMessages(subscriptions);
        for (const auto& [subscription, existed]: subscriptions)
        {
            (void) existed;
            if (subscription && subscription->isShared())
            {
                subscription->drainDeclaredQueue(clientSession);
            }
        }
    }
}

void ClientSession::sendRetainedMessages(const vector<NewSubscription>& subscriptions)
{
    for (const auto& [subscription, existed]: subscriptions)
    {
        postRetainedMessages(subscription, subscription->sessionSubscription(shared()), existed);
    }
}

void ClientSession::handleUnsubscribeMessage(const Message* msg)
{
    const auto* unsubscribeMessage = dynamic_cast<const UnsubscribeMessage*>(msg);
    if (!unsubscribeMessage)
    {
        throw Exception(format("Message is not unsubscribe: {}", msg->toString()));
    }

    server().logMessage(LogSubject::Unsubscribe, LogPriority::Debug, [msg]
    {
        return msg->toString();
    });

    // The same mount the SUBSCRIBE applied, so the filter the client names is the one the session
    // is really subscribed under. The packet is not echoed back, so the destinations are remapped
    // onto a local copy rather than mutated in place. The transform is shared with SUBSCRIBE: a
    // system or cluster filter is exempt, and a shared subscription is mounted after its group.
    const auto mount = mountPoint();
    for (const auto& destination: unsubscribeMessage->destinations())
    {
        const auto mountedName = destination.m_topic != nullptr ? mountedFilterName(destination.m_topic, mount) : string();
        const auto topic = destination.m_topic != nullptr && mountedName != destination.m_topic->name()
                               ? server().getTopic(mountedName)
                               : destination.m_topic;
        const Destination mountedDestination(topic, destination.m_subscribeOptions);
        server().unsubscribeClient(this, mountedDestination);
    }

    autoAck(msg);
}

bool ClientSession::beginQos2Receive(const MessageId& messageId)
{
    {
        const unique_lock lock(m_mutex);
        if (!m_unreleasedQos2Ids.insert(messageId).second)
        {
            return false;
        }
    }

    // In reliable mode the ID and all delivery records commit atomically. On an aborted
    // transaction the in-memory ID is removed too, so a retry is not mistaken for delivery.
    // The legacy path keeps its asynchronous ID write for session takeover.
    if (auto* transaction = ReliableMessageStore::Transaction::current())
    {
        Buffer value;
        value.append('1');
        if (!isCleanSession())
        {
            transaction->put(storage::key(RecordKind::NodeSession, {server().getNodeName(), getClientId()}), Buffer());
            transaction->put(storage::key(RecordKind::SessionQos2, {getClientId(), to_string(messageId)}), value);
        }
        transaction->onRollback([self = shared(), messageId]
        {
            const unique_lock lock(self->m_mutex);
            self->m_unreleasedQos2Ids.erase(messageId);
        });
    }
    else if (hasPersistentSessionStorage())
    {
        if (const auto storage = server().getStorageBackend())
        {
            Buffer value;
            value.append('1');
            storage->put(storage::key(RecordKind::SessionQos2, {getClientId(), to_string(messageId)}), value);
        }
    }

    return true;
}

void ClientSession::endQos2Receive(const MessageId& messageId)
{
    {
        const unique_lock lock(m_mutex);
        if (m_unreleasedQos2Ids.erase(messageId) == 0)
        {
            // Either a repeated PUBREL, or a session that arrived here mid-handshake. Nothing to
            // forget in either case, and the caller still owes the client a PUBCOMP.
            return;
        }
    }

    if (hasPersistentSessionStorage())
    {
        if (const auto storage = server().getStorageBackend())
        {
            storage->erase(storage::key(RecordKind::SessionQos2, {getClientId(), to_string(messageId)}));
        }
    }
}

void ClientSession::restoreQos2ReceiveIds(const vector<MessageId>& messageIds)
{
    const unique_lock lock(m_mutex);
    m_unreleasedQos2Ids.insert(messageIds.begin(), messageIds.end());
}

bool ClientSession::isRetransmittedPublish(const PublishMessage& publishMessage) const
{
    if (publishMessage.getQos() == Qos::Qos0)
    {
        // A QoS 0 publish carries no packet identifier: there is nothing to retransmit against,
        // and the DUP flag on a QoS 0 packet is meaningless, so nothing here can tell a
        // retransmission from a first send. The default setting allows duplicates anyway.
        return false;
    }

    // The DUP flag is the client's own word that this is a retry, and it is the only signal the
    // protocol gives for QoS 1: the packet identifier cannot serve as one, because a client is
    // free to reuse an identifier for a new message once its PUBACK has arrived. A broker that
    // remembered acknowledged identifiers would then refuse a first send.
    if (publishMessage.isDuplicate())
    {
        return true;
    }

    if (publishMessage.getQos() == Qos::Qos2)
    {
        // A QoS 2 publish repeats while it waits for its PUBREL, and that repeat need not carry the
        // DUP flag. The id is already on record from the first delivery, and the PUBREC the caller
        // sends is the whole answer.
        const shared_lock lock(m_mutex);
        return m_unreleasedQos2Ids.contains(publishMessage.getId());
    }

    return false;
}

void ClientSession::handlePublishReleaseMessage(const Message* message)
{
    // PUBCOMP is owed for every PUBREL, including packet ids this node has no record of. After a
    // session moves between nodes the new owner may never have seen the PUBLISH that opened the
    // handshake; withholding PUBCOMP would stall the client on an id it can never retire.
    if (auto* store = server().reliableMessageStore())
    {
        ReliableMessageStore::Transaction transaction(*store);
        transaction.erase(storage::key(RecordKind::SessionQos2, {getClientId(), to_string(message->getId())}));
        transaction.commit();
        const unique_lock lock(m_mutex);
        m_unreleasedQos2Ids.erase(message->getId());
    }
    else
    {
        endQos2Receive(message->getId());
    }
    autoAck(message);
}

void ClientSession::handleDisconnect(const Message* message)
{
    if (message == nullptr)
    {
        return;
    }

    // Whose goodbye this is. The connection the bytes were read from, not the one the session holds
    // now: a client that reconnects sends its DISCONNECT and connects again on a new socket, and the
    // takeover can land while the old connection's DISCONNECT is still in the read buffer. Asking
    // the session then answers with the replacement, and the close below would drop the socket the
    // client is now using - it believes it is connected, and nothing it sends is read again. Every
    // step between here and the close is somebody else's code (logging, an extension's handler,
    // properties), so the answer is taken from the pass that parsed the message, not from here.
    const auto disconnectConnection = m_readConnection ? m_readConnection : getConnection();

    // Before anything else in this function, and that ordering is the whole point.
    //
    // The socket close that follows a DISCONNECT is reported as its own event, and it can be
    // dispatched to a different thread than the one reading the DISCONNECT - so the two run
    // concurrently. That thread asks whether the connection hung up and, if it did, publishes the
    // last will. Everything this function does before recording the graceful disconnect is
    // therefore a window in which the will is still set and still reachable, and on a machine
    // where the close is reported promptly it gets published: a client that said goodbye properly
    // is announced as having vanished. Logging and the extension callback below are not free -
    // an extension's handler is somebody else's code - and they used to sit inside that window.
    //
    // Clearing the will as well as the hangup flag, rather than relying on the flag alone,
    // because the two are read separately and a close reported after this point would find the
    // flag set again.
    // MQTT 5 reason 0x04, "disconnect with will message": the client is leaving on purpose and
    // still wants the will published. It is the one orderly goodbye that does not discard it, and
    // 0x04 shares its number with the 3.x authentication failure, so the check names the packet
    // it is looking at rather than the code alone.
    constexpr auto disconnectWithWill = 0x04;
    const auto     disconnectMessage = dynamic_cast<const DisconnectMessage*>(message);
    noteDisconnect(DisconnectInitiator::Client,
                   disconnectMessage != nullptr ? disconnectMessage->getReasonCode() : ReasonCode::Success);
    const auto     publishesWill =
        getProtocolVersion() == ProtocolVersion::MqttV5 && disconnectMessage != nullptr &&
        static_cast<uint8_t>(disconnectMessage->getReasonCode()) == disconnectWithWill;

    setHangup(false);
    if (!publishesWill)
    {
        discardLastWill();
    }

    server().logMessage(LogSubject::Disconnect, LogPriority::Debug,
                        [prefix = prefix(), message]
                        {
                            return prefix + message->toString();
                        });

    if (message->getProperties())
    {
        // If DISCONNECT overwrites the session expiry interval - set it in session connect properties
        if (int64_t seconds = 0;
            message->getProperties()->getProperty(Property::SessionExpiryInterval, seconds))
        {
            getConnectProperties()->setProperty(Property::SessionExpiryInterval, seconds);
        }
    }

    noteCloseSite(3);
    server().closeSession(shared(), false, disconnectConnection);

    // After the connection is closed, which is when the protocol says the will goes out.
    if (publishesWill)
    {
        publishLastWill();
    }
}

void ClientSession::handlePingReq(const Message* message)
{
    server().logMessage(LogSubject::Ack, LogPriority::Debug,
                        [prefix = prefix(), message]
                        {
                            return prefix + message->toString();
                        });

    autoAck(message);
}

void ClientSession::clearLastWill()
{
    discardLastWill();
    const unique_lock lock(m_mutex);
    cancelPendingWillUnlocked();
}

void ClientSession::disconnectForPause(const ReasonCode reasonCode)
{
    if (!isConnected())
    {
        return;
    }
    noteDisconnect(DisconnectInitiator::Server, reasonCode);
    discardLastWill();
    clearLastWill();
    if (getProtocolVersion() == ProtocolVersion::MqttV5)
    {
        try
        {
            const auto buffer = socketWriteBuffer();
            buffer->appendDisconnectToBuffer(reasonCode);
            std::unique_ptr<Buffer> exchange = std::make_unique<Buffer>();
            buffer->send(exchange);
        }
        catch (...)
        {
            // The socket is unusable: the close below still takes the session down.
        }
    }
    const auto connection = getConnection();
    if (connection)
    {
        connection->setHangup(false);
    }
    server().closeSession(shared(), false);
}

void ClientSession::disconnect(ReasonCode reasonCode, const std::string& reasonString)
{
    noteDisconnect(DisconnectInitiator::Server, reasonCode);
    const auto protocolVersion = getProtocolVersion();

    // The connection this disconnect is being written to. If writing fails, the session must only
    // be closed while it is still holding that same connection: a session that is not clean
    // outlives its connections, and by then the client may have reconnected onto a new one. Closing
    // then drops the replacement's socket, and nothing the client sends on it is ever read. This
    // runs on the receive thread while it parses, so the pass's connection is the one the faulty
    // bytes came from - the same rule handleDisconnect() follows.
    const auto disconnectConnection = m_readConnection ? m_readConnection : getConnection();

    const auto logPriority = reasonCode == ReasonCode::Success ? LogPriority::Debug : LogPriority::Error;
    server().logMessage(LogSubject::Ack, logPriority,
                        [prefix = prefix(), reasonString]
                        {
                            return prefix + reasonString + ".";
                        });

    try
    {
        reasonCode = protocolVersion == ProtocolVersion::MqttV5 ? reasonCode : ReasonCode::Success;
        socketWriteBuffer()->appendDisconnectToBuffer(reasonCode);
    }
    catch (const Exception&)
    {
        // If an exception thrown here, then the connection is already broken. Named rather than
        // compared and then closed unguarded: the comparison and the close have to be one step, or
        // a takeover between them turns the close on the connection that replaced this one.
        closeSession(disconnectConnection);
    }
}

void ClientSession::autoAck(const Message* message)
{
    // Same lock as ClientConnection::setConnection(): either the acknowledgement is queued on the
    // buffer of the connection it was read from, or a takeover has already replaced that
    // connection and the answer is dropped with the old stream.
    const unique_lock lock(m_mutex);
    const auto        readConnection = m_readConnection ? m_readConnection : getConnection();
    if (readConnection && getConnection() != readConnection)
    {
        return;
    }
    socketWriteBuffer()->appendAckToBuffer(message, ReasonCode::Success);
}

void ClientSession::closeSessionIfNoConnectMessageAfter(const std::chrono::milliseconds& timeout)
{
    const unique_lock lock(m_mutex);
    m_waitForConnectTimeout = timeout;
    m_connectDeadline = DateTime::clock::now() + timeout;
    setSessionStateUnlocked(SessionState::Accepted);
}

void ClientSession::setBrokerTopicAliasMaximum(const uint16_t maxAliases)
{
    m_brokerTopicAliasMaximum.store(maxAliases, std::memory_order_release);
    const std::scoped_lock lock(m_socketWriteBufferMutex);
    if (const auto buffer = m_socketWriteBuffer.load(std::memory_order_acquire))
    {
        buffer->setTopicAliasMaximum(maxAliases);
    }
}

void ClientSession::setProtocol(const GenericProtocol& protocol)
{
    BaseClientSession::setProtocol(protocol);
    const std::scoped_lock lock(m_socketWriteBufferMutex);
    m_packetReader = protocol.packetReader().get();
    m_messageReader = protocol.messageReader().get();
    m_messageWriter = protocol.messageWriter().get();
    // Drop the buffer built for the previous protocol; the next write builds one for this writer.
    // A thread already inside the old buffer keeps it alive through its own shared_ptr until it
    // is done with it.
    //
    // Small on purpose. Every connected session holds one of these whether it ever receives a
    // message or not, and 1024 bytes of it was a fifth of an idle session's heap. It does not
    // have to be large: the send thread swaps buffers with the session instead of freeing them,
    // so a buffer that once grew for a busy flow keeps its capacity and travels on, and only a
    // session that has never needed more than a CONNACK stays this small.
    m_socketWriteBuffer.store(SSocketWriteBuffer{}, std::memory_order_release);
}

SSocketWriteBuffer ClientSession::socketWriteBuffer() const
{
    const auto connection = getConnection();
    if (auto buffer = m_socketWriteBuffer.load(std::memory_order_acquire); buffer && buffer->isFor(connection))
    {
        return buffer;
    }
    const std::scoped_lock lock(m_socketWriteBufferMutex);
    if (auto buffer = m_socketWriteBuffer.load(std::memory_order_relaxed); buffer && buffer->isFor(connection))
    {
        return buffer;
    }
    const auto socket = connection ? connection->getSocket() : sptk::STCPSocket {};
    auto buffer = make_shared<SocketWriteBuffer>(const_cast<ClientSession*>(this), connection, socket, m_messageWriter, initialWriteBufferSize);
    buffer->setTopicAliasMaximum(m_brokerTopicAliasMaximum.load(std::memory_order_acquire));
    m_socketWriteBuffer.store(buffer, std::memory_order_release);
    return buffer;
}

void ClientSession::resetSocketWriteBuffer()
{
    const std::scoped_lock lock(m_socketWriteBufferMutex);
    m_socketWriteBuffer.store(SSocketWriteBuffer {}, std::memory_order_release);
}

bool ClientSession::queueSendMessage(const MessageDispatch& messageDispatch)
{
    const auto& message = messageDispatch.m_message;

    uint32_t remainingExpirationSeconds = 0;
    if (message->isExpired(remainingExpirationSeconds))
    {
        return false;
    }

    return socketWriteBuffer()->appendMessageToBuffer(*message, messageDispatch.m_flags, messageDispatch.m_deliveryId,
                                                      remainingExpirationSeconds, messageDispatch.m_subscriptionIds, getMaximumPacketSize());
}
