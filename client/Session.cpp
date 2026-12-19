/*
╔══════════════════════════════════════════════════════════════════════════════╗
║                       XMQ Message QUEUE                                      ║
╟──────────────────────────────────────────────────────────────────────────────╢
║  copyright            © 1999-2026 by Alexey Parshin                          ║
║  email                alexeyp@gmail.com                                      ║
║  code review                                                                 ║
╟──────────────────────────────────────────────────────────────────────────────╢
║  This Source Code Form is subject to the terms of the Mozilla Public         ║
║  License, v. 2.0. If a copy of the MPL was not distributed with this         ║
║  file, You can obtain one at https://mozilla.org/MPL/2.0/.                   ║
╚══════════════════════════════════════════════════════════════════════════════╝
*/

#include "Session.h"
#include "base/AckMessage.h"
#include "base/LatencyTrace.h"
#include "base/MessageDispatch.h"
#include "common/ConnectAckMessage.h"
#include "common/DisconnectMessage.h"
#include "common/SessionThreads.h"
#include "common/SocketFactory.h"

#include <algorithm>
#include <cstdlib>
#include <limits>
#include <memory>
#include <tuple>
#include <utility>

#ifdef _WIN32
#include <winsock2.h>
#include <mstcpip.h>
#else
#include <netinet/tcp.h>
#endif

using namespace std;
using namespace sptk;
using namespace xmq;
using namespace xmq::client;

Timer            Session::keepAliveTimer;

namespace {

/**
 * @brief How many client session threads this process shares between its clients.
 *
 * Eight, unchanged since the load generator was written for a hundred thousand connections.
 * XMQ_CLIENT_THREADS overrides it for experiments. Measured on Fan-Out, a thousand subscribers:
 * eight and sixteen within noise of each other, thirty-two worse. The count is not what holds the
 * latency back; the override stays for the day a workload says otherwise.
 */
size_t clientSessionThreadCount()
{
    if (const char* value = getenv("XMQ_CLIENT_THREADS"))
    {
        const auto parsed = strtoul(value, nullptr, 10);
        if (parsed > 0 && parsed <= 256)
        {
            return parsed;
        }
    }
    return 8;
}

/**
 * The Receive Maximum announced when neither the scenario nor the command line asked for one.
 *
 * MessageQueue applies the same 32768 when it is given zero, so a session that says nothing and a
 * session that announces this number hold the same amount; the difference is only that the broker
 * is told which of the two it is looking at.
 */
constexpr uint16_t defaultReceiveMaximum = 32768;

/**
 * @brief Apply the TCP options a connection asked for to its socket.
 *
 * Called after the socket is connected (and, for TLS, after the handshake) because the kernel
 * answers them for a live TCP connection. The bridge options live here rather than in Bridge:
 * the reconnect path reconnects through the same session without passing Bridge again.
 */
void applyTcpOptions(const Socket& socket, const ConnectParameters& parameters)
{
    if (socket.isUnix())
    {
        return;
    }

    if (parameters.m_tcpKeepAliveSeconds > 0)
    {
        try
        {
            const auto seconds = parameters.m_tcpKeepAliveSeconds;
            socket.setOption(SOL_SOCKET, SO_KEEPALIVE, 1);
#ifdef _WIN32
            const auto milliseconds = static_cast<uint64_t>(seconds) * 1000;
            if (milliseconds > numeric_limits<ULONG>::max())
            {
                throw Exception("value does not fit in a Winsock keepalive interval");
            }
            // WSAIoctl(SIO_KEEPALIVE_VALS) takes a writable LPVOID buffer.
            tcp_keepalive keepAlive {1, static_cast<ULONG>(milliseconds),
                                     static_cast<ULONG>(milliseconds)};
            DWORD transferred = 0;
            if (WSAIoctl(static_cast<SOCKET>(socket.fd()), SIO_KEEPALIVE_VALS, &keepAlive,
                         sizeof(keepAlive), nullptr, 0, &transferred, nullptr, nullptr) != 0)
            {
                throw Exception("WSAIoctl(SIO_KEEPALIVE_VALS) failed: " + to_string(WSAGetLastError()));
            }
#else
#if defined(TCP_KEEPIDLE)
            socket.setOption(IPPROTO_TCP, TCP_KEEPIDLE, seconds);
#elif defined(TCP_KEEPALIVE)
            // macOS names the keepalive idle time TCP_KEEPALIVE.
            socket.setOption(IPPROTO_TCP, TCP_KEEPALIVE, seconds);
#endif
#if defined(TCP_KEEPINTVL)
            socket.setOption(IPPROTO_TCP, TCP_KEEPINTVL, seconds);
#endif
#endif
        }
        catch (const Exception& exception)
        {
            throw Exception("Can't set TCP keepalive " + to_string(parameters.m_tcpKeepAliveSeconds) +
                            " s: " + exception.what());
        }
    }

#ifdef TCP_USER_TIMEOUT
    if (parameters.m_tcpUserTimeoutMs >= 0)
    {
        try
        {
            socket.setOption(IPPROTO_TCP, TCP_USER_TIMEOUT, parameters.m_tcpUserTimeoutMs);
        }
        catch (const Exception& exception)
        {
            throw Exception("Can't set TCP user timeout " + to_string(parameters.m_tcpUserTimeoutMs) +
                            " ms: " + exception.what());
        }
    }
#else
    (void) parameters.m_tcpUserTimeoutMs;
#endif
}

} // namespace

SessionThreads   Session::m_allClientThreads(clientSessionThreadCount());
STopicManager    Session::m_topicManager = make_shared<TopicManager>();
GenericProtocols Session::m_genericProtocols(m_topicManager);

// EdgeTriggered avoids the per-event re-arm epoll_ctl(MOD) that OneShot needs after every drain.
// At 100k messages a second that was hundreds of thousands of them, from eight receive threads
// onto one epoll, serialising on the kernel's ep->mtx. Windows stays OneShot: wepoll does not
// implement EPOLLET, and SPTK throws on EdgeTriggered there.
#ifdef _WIN32
constexpr auto clientSocketEventsMode = SocketPoolTriggerMode::OneShot;
#else
constexpr auto clientSocketEventsMode = SocketPoolTriggerMode::EdgeTriggered;
#endif

namespace {

/**
 * @brief How many socket-event polls this process runs.
 *
 * One poll thread used to dispatch every socket event of every session, and a fan-out burst is a
 * thousand events, so sharding the polls over four looked like the fix for a fan-out that took a
 * millisecond and a half of dispatch. Measured: 1, 2 and 4 polls were within noise of each other,
 * on Fan-Out, a thousand subscribers. The poll was not the iterator the numbers suggested.
 * XMQ_CLIENT_POLLERS keeps the experiment reachable for when sockets or cores differ; the
 * sessions are spread over the polls as they connect, and one remains the default.
 */
size_t clientEventPollerCount()
{
    if (const char* value = getenv("XMQ_CLIENT_POLLERS"))
    {
        const auto parsed = strtoul(value, nullptr, 10);
        if (parsed > 0 && parsed <= 64)
        {
            return parsed;
        }
    }
    return 1;
}

/// Rotates the polls as sessions are created, so an application's connections are spread over
/// them evenly without the caller having to know how many polls there are.
std::atomic_size_t nextPollerIndex {0};

void onClientSocketEvent(const weak_ptr<Session>& userData, const SocketEventType eventType)
{
    if (const auto session = userData.lock())
    {
        if (!session->isConnected())
        {
            return;
        }
        // Edge-triggered: the registration stands, and the drain below must empty the socket
        // because nothing will report the bytes it leaves behind.
        if (eventType.m_data)
        {
            session->queueReceiveMessages();
        }
        if (eventType.m_hangup || eventType.m_error)
        {
            session->hangup(ReasonCode::ServerUnavailable);
        }
    }
}

} // namespace

size_t Session::socketEventPoolCount()
{
    static const size_t count = clientEventPollerCount();
    return count;
}

SocketEvents<Session>& Session::socketEvents(const size_t index)
{
    static const auto pools = []
    {
        const auto count = socketEventPoolCount();
        vector<unique_ptr<SocketEvents<Session>>> result;
        result.reserve(count);
        for (size_t i = 0; i < count; ++i)
        {
            result.push_back(make_unique<SocketEvents<Session>>("Session" + to_string(i), onClientSocketEvent, 100ms,
                                                                clientSocketEventsMode));
        }
        return result;
    }();
    return *pools[index % pools.size()];
}

Session::Session(const MessageCallback& messageCallback, const shared_ptr<Logger>& logger,
                 shared_ptr<LogEngine> logEngine, const std::string& bindAddress,
                 shared_ptr<SessionThread> sessionThread)
    : BaseClientSession(SessionType::Client)
    , m_bindAddress(bindAddress)
    , m_sessionThread(sessionThread ? std::move(sessionThread) : m_allClientThreads.getNextThread())
    , m_logEngine(std::move(logEngine))
    , m_logger(logger)
{
    m_pollerIndex = nextPollerIndex.fetch_add(1, std::memory_order_relaxed) % socketEventPoolCount();

    constexpr uint16_t maxInflightMessages = 32768;
    setInflightLimit(maxInflightMessages);
    BaseClientSession::onMessage(messageCallback);
}

void Session::logError(const string& message) const
{
    if (m_logger)
    {
        m_logger->error(message);
    }
}

Session::~Session()
{
    const unique_lock lock(m_mutex);
    try
    {
        closeSocketUnlocked();
    }
    catch (...)
    {
        // Block any exceptions in dtor.
    }
}

ReasonCode Session::connect(const Host& host, const ConnectCredentials& credentials, const ProtocolVersion protocolVersion,
                            const ConnectParameters& connectParameters, const SMessageProperties& connectMessageProperties,
                            const shared_ptr<SSLKeys>& sslKeys, const MessageCallback& onConnectCompleted,
                            const shared_ptr<TCPSocket>& preconnected)
{
    {
        const unique_lock lock(m_mutex);

        // Close the session if it is connected:
        closeSocketUnlocked();

        // closeSocketUnlocked() above always leaves the state at Disconnected.
        setStateUnlocked(State::Connecting);

        m_connectProperties = connectParameters;
        // Beside the deadline and outside the lock, so the timer callback and the send path can
        // both read it without touching m_mutex.
        m_keepAlivePeriod.store(connectParameters.m_keepAliveInterval, std::memory_order_relaxed);
        m_clientId = credentials.getClientId();
        m_prefix = m_clientId + " ";
        m_username = credentials.getUsername();
    }

    ReasonCode reasonCode;
    try
    {
        reasonCode = doConnect(host, credentials, protocolVersion, connectParameters,
                               connectMessageProperties, sslKeys, onConnectCompleted, preconnected);
    }
    catch (...)
    {
        // Don't leave the session in the Connecting state (isConnected() == true) on failure.
        const unique_lock lock(m_mutex);
        closeSocketUnlocked();
        throw;
    }

    if (reasonCode == ReasonCode::Success)
    {
        scheduleKeepAlive(true);
    }

    return reasonCode;
}

void Session::sendConnect(const Host& host, const ConnectCredentials& credentials,
                          const ProtocolVersion protocolVersion, const ConnectParameters& connectParameters,
                          const SMessageProperties& connectMessageProperties, const shared_ptr<SSLKeys>& sslKeys,
                          const shared_ptr<TCPSocket>& preconnected)
{
    const unique_lock lock(m_mutex);

    m_protocolVersion = protocolVersion;
    m_isHangup = false;

    shared_ptr<TCPSocket> socket;
    if (preconnected)
    {
        // The reconnect scheduler has already established the TCP connection (and, for TLS,
        // completed the handshake). Opening it again would repeat that work, and the scheduler is
        // the only reason this path exists.
        socket = preconnected;
        socket->blockingMode(false);
    }
    else
    {
        SocketFactory::ClientTlsOptions tlsOptions;
        tlsOptions.m_peerName = host.hostname();
        tlsOptions.m_verifyHostName = connectParameters.m_tlsVerifyHostName;
        tlsOptions.m_insecure = connectParameters.m_tlsInsecure;
        tlsOptions.m_alpn = connectParameters.m_tlsAlpn;
        tlsOptions.m_requireOcsp = connectParameters.m_tlsRequireOcsp;
        socket = SocketFactory::createSocket(sslKeys, tlsOptions);

        Latency::SNAP_LATENCY(connectMessageProperties, LatencyPhase::ServerWireOut);

        socket->open(host, Socket::OpenMode::CONNECT, false,
                     connectParameters.m_connectTimeout, m_bindAddress.data());
    }

    const auto clientConnectedTs = LatencyTrace::now();

    // A Unix-domain socket has no TCP options: asking it for TCP_NODELAY fails, and the answer is
    // not a fault of the connection. Set on Internet sockets only.
    if (!socket->isUnix())
    {
        socket->setOption(IPPROTO_TCP, TCP_NODELAY, 1);
        applyTcpOptions(*socket, connectParameters);
    }

    setInflightLimit(connectParameters.m_maxInflightMessages);
    setTopicAliasMaximum(connectParameters.m_topicAliasMaximum);

    setSocket(socket);

    const auto& newProtocol = m_genericProtocols.getProtocol(protocolVersion);
    setProtocol(newProtocol);

    ConnectMessage connectMessage(credentials, connectParameters.m_lastWillInfo, connectParameters.m_cleanSession,
                                  protocolVersion, static_cast<uint16_t>(connectParameters.m_keepAliveInterval.count()));

    // How many unacknowledged publications this client will take from the broker. Told in the
    // CONNECT rather than kept to itself: the broker has to know the window before it sizes one,
    // and a client that says nothing is given the broker's own limit. The caller's properties are
    // shared with the caller - the latency marks are written into them - so they are copied rather
    // than added to.
    auto connectProperties = connectMessageProperties;
    if (connectParameters.m_maxInflightMessages > 0 ||
        (protocolVersion == ProtocolVersion::MqttV5 &&
         (connectParameters.m_maxPacketSize > 0 || connectParameters.m_topicAliasMaximum > 0)))
    {
        // A copy, not the caller's object: it is shared with the caller, and the latency marks are
        // written into it.
        connectProperties = connectProperties ? connectProperties->clone() : make_shared<MessageProperties>();

        if (connectParameters.m_maxInflightMessages > 0)
        {
            connectProperties->setProperty(Property::ReceiveMaximum, connectParameters.m_maxInflightMessages);
        }

        // The largest packet this client will accept. The broker sizes what it sends to it, which
        // is how a bridge keeps a remote from building a packet the link cannot carry.
        if (connectParameters.m_maxPacketSize > 0 && protocolVersion == ProtocolVersion::MqttV5)
        {
            connectProperties->setProperty(Property::MaximumPacketSize,
                                           static_cast<int64_t>(connectParameters.m_maxPacketSize));
        }

        // How many topic aliases the remote may use when publishing to this client. Zero is what
        // no property says, which is also what disables incoming aliases.
        if (connectParameters.m_topicAliasMaximum > 0 && protocolVersion == ProtocolVersion::MqttV5)
        {
            connectProperties->setProperty(Property::TopicAliasMaximum,
                                           static_cast<int64_t>(connectParameters.m_topicAliasMaximum));
        }
    }

    connectMessage.setProperties(connectProperties);
    if (connectMessageProperties)
    {
        Latency::SET_LATENCY(connectMessageProperties, LatencyPhase::ClientConnected, clientConnectedTs);
        Latency::SNAP_LATENCY(connectMessageProperties, LatencyPhase::ClientWireOut);
    }

    Buffer& messageBuffer = writeBuffer();
    protocol().messageWriter()->writeConnect(messageBuffer, &connectMessage, connectParameters.m_tweakMessage);

    socket->write(messageBuffer);
}

ReasonCode Session::receiveConnect()
{
    const unique_lock lock(m_mutex);
    auto              reasonCode {ReasonCode::UnspecifiedError};

    const auto socket = getSocket();

    try
    {
        // The CONNACK, read the way every later packet is: what the socket holds goes into the
        // read buffer, and a packet is taken from it once it is whole. Asking the socket first how
        // many bytes it holds does not work over TLS, which answers for the record it has
        // decrypted and not for those behind it, and a CONNACK that did not fit the answer was
        // taken for none: under load, "Invalid response from server to CONNECT message" from a
        // server that had answered. What follows the CONNACK stays in the buffer for the receive
        // loop.
        const auto     connackTimeout = m_connectProperties.m_connackTimeout;
        constexpr auto chunkBytes = 16u * 1024u;
        const auto     deadline = chrono::steady_clock::now() + connackTimeout;
        Buffer         chunk(chunkBytes);
        Packet         packet;
        for (;;)
        {
            auto       empty = true;
            auto       offset = m_readConsumed;
            packet = protocol().packetReader()->readPacket(m_readBuffer, empty, offset);
            if (!empty)
            {
                m_readConsumed = offset;
                break;
            }

            const auto received = socket->readAvailable(chunk.data(), chunkBytes);
            if (received == 0)
            {
                throw ConnectionException("The server closed the connection instead of answering CONNECT");
            }
            if (received != Socket::RECV_RETRY)
            {
                m_readBuffer.append(chunk.data(), received);
                continue;
            }

            const auto left = chrono::duration_cast<chrono::milliseconds>(deadline - chrono::steady_clock::now());
            if (left <= 0ms)
            {
                throw ConnectionException("No response from server to CONNECT message");
            }
            // Bytes of a record that has not all arrived wake this at once, and read nothing yet.
            if (!socket->readyToRead(min(left, 100ms)))
            {
                continue;
            }
            this_thread::sleep_for(1ms);
        }
        discardConsumedReadBufferUnlocked();
        const auto packetReceivedTS = LatencyTrace::now();

        const auto packetBeforeDecodeTS = LatencyTrace::now();
        const auto message = protocol().messageReader()->readMessage(std::move(packet), *this, packetReceivedTS);

        if (!message || message->type() != Message::Type::ConnectAck)
        {
            throw ConnectionException("Invalid response from server to CONNECT message");
        }

        const auto messageProperties = message->getProperties();
        if (messageProperties)
        {
            using enum LatencyPhase;
            Latency::SET_LATENCY(messageProperties, LatencyPhase::ClientWireIn, packetReceivedTS);
            Latency::SET_LATENCY(messageProperties, LatencyPhase::ClientBeforeDecode, packetBeforeDecodeTS);
            Latency::SNAP_LATENCY(messageProperties, LatencyPhase::ClientDecode);
        }

        Latency::SNAP_LATENCY(messageProperties, LatencyPhase::ClientReceive);

        executeMessageCallback(message);

        if (const auto connectAckMessage = dynamic_pointer_cast<ConnectAckMessage>(message))
        {
            reasonCode = connectAckMessage->getReasonCode();
            if (reasonCode == ReasonCode::Success)
            {
                applyServerReceiveMaximum(message);
                monitorIncomingDataUnlocked(true);
                setStateUnlocked(State::Connected);
                // What came with the CONNACK - a resumed session's queued messages - is in the read
                // buffer now, not in the socket, and the socket will not announce it again.
                if (m_readConsumed < m_readBuffer.bytes())
                {
                    queueReceiveMessages();
                }
            }
            else
            {
                closeSocketUnlocked();
            }
        }
    }
    catch (...)
    {
        closeSocketUnlocked();
        throw;
    }

    return reasonCode;
}

void Session::applyServerReceiveMaximum(const SMessage& connectAck)
{
    const auto& properties = connectAck->getProperties();
    int64_t     receiveMaximum = 0;
    if (!properties || !properties->getProperty(Property::ReceiveMaximum, receiveMaximum) || receiveMaximum <= 0)
    {
        // Not announced: 65535, which is above any limit of ours.
        return;
    }
    const int64_t     limit = inflightLimit() > 0 ? inflightLimit() : defaultReceiveMaximum;
    if (receiveMaximum < limit)
    {
        setInflightLimit(static_cast<uint16_t>(receiveMaximum));
    }
}

ReasonCode Session::doConnect(const Host& host, const ConnectCredentials& credentials,
                              const ProtocolVersion protocolVersion, const ConnectParameters& connectParameters,
                              const SMessageProperties& connectMessageProperties, const shared_ptr<SSLKeys>& sslKeys,
                              const MessageCallback& onConnectCompleted, const shared_ptr<TCPSocket>& preconnected)
{
    {
        // Set before CONNECT goes on the wire: once monitoring starts, the receiving thread
        // reads this member (under the same lock).
        const unique_lock lock(m_mutex);
        m_onConnectCompleted = onConnectCompleted;
    }

    sendConnect(host, credentials, protocolVersion, connectParameters, connectMessageProperties, sslKeys, preconnected);

    if (onConnectCompleted != nullptr)
    {
        // Async connect
        monitorIncomingData(true);
        return ReasonCode::Success;
    }

    return receiveConnect();
}

void Session::hangup(const ReasonCode serverHangupReason, const bool abortive)
{
    const ReasonCode reasonCode = serverHangupReason;
    MessageCallback  onDisconnect;
    {
        const unique_lock lock(m_mutex);
        m_isHangup = true;
        closeSocketUnlocked(abortive);
        onDisconnect = m_onDisconnect;
    }

    if (onDisconnect)
    {
        onDisconnect(make_shared<DisconnectMessage>(reasonCode));
    }
}

bool Session::hasHangup() const
{
    const shared_lock lock(m_mutex);
    return m_isHangup;
}

void Session::onDisconnect(MessageCallback messageCallback)
{
    const unique_lock lock(m_mutex);
    m_onDisconnect = std::move(messageCallback);
}

bool Session::isConnected() const
{
    const auto state = m_state.load();
    return state == State::Connected || state == State::Connecting;
}

void Session::closeSocketUnlocked(const bool abortive)
{
    using enum State;
    // Teardown is needed from Connecting as well: a failed or aborted 'connect' may leave
    // an open socket already registered for event monitoring.
    if (transitionUnlocked(Connected, Disconnecting) ||
        transitionUnlocked(Connecting, Disconnecting))
    {
        stopKeepAlive();
        monitorIncomingDataUnlocked(false);

        if (const auto socket = getSocket())
        {
            if (abortive)
            {
                // Abrupt termination (hangup/error): close with RST and skip TIME-WAIT. Any
                // in-flight data may be discarded, which is acceptable for an abnormal close.
                static constexpr linger so_linger {.l_onoff = 1, .l_linger = 0};
                setsockopt(socket->fd(), SOL_SOCKET,
                           SO_LINGER, reinterpret_cast<const char*>(&so_linger), sizeof so_linger);
            }
            // Otherwise close in an orderly way (FIN) so a previously sent DISCONNECT is
            // reliably delivered to the server before the connection drops; an RST here would
            // discard it and make the server treat a graceful disconnect as a lost connection
            // (spuriously publishing the Last Will message).

            socket->close();
            setSocket(nullptr);
        }
    }
    setStateUnlocked(Disconnected);
}

void Session::stopKeepAlive()
{
    const lock_guard lock(m_keepAliveMutex);
    if (m_keepAliveEvent)
    {
        m_keepAliveEvent->cancel();
        m_keepAliveEvent.reset();
    }
}

MessageId Session::postMessage(const SMessage& message, Qos qos, const SubscriptionIdSet&, bool retain)
{
    const auto messageId = nextSendMessageId();
    auto       messageDispatch = make_shared<MessageDispatch>(message, qos, messageId, message->isDuplicate(), retain);
    m_sessionThread->sendMessage(shared_from_this(), messageDispatch);

    // MQTT wants a ping only when nothing else was sent. The deadline used to move on the ping
    // alone, so a session publishing twice a second still pinged on schedule - a hundred thousand
    // of them, through one serial timer.
    postponeKeepAlive();
    return messageId;
}

SendReceiveResult Session::receiveMessages()
{
    size_t byteCounter = 0;
    size_t messageCounter = 0;
    size_t publishCounter = 0;

    // Refill the per-session buffer with a single recv up front. A OneShot event precedes
    // every drain, so the socket is known readable and no readiness pre-check is needed;
    // fillReadBufferUnlocked() sizes the read from the socket's pending byte count.
    bool connectionLost = false;
    {
        const unique_lock lock(m_mutex);
        if (const auto socket = getSocket())
        {
            discardConsumedReadBufferUnlocked();
            try
            {
                fillReadBufferUnlocked(socket.get());
            }
            catch (const ConnectionException&)
            {
                connectionLost = true;
            }
            catch (const Exception& e)
            {
                logError(e.what());
                connectionLost = true;
            }
        }
    }
    if (connectionLost)
    {
        // A failed recv must not propagate: the session thread's receive loop has no
        // handler, and an escaped exception would silently kill the shared thread.
        hangup(ReasonCode::ServerUnavailable);
        return {0, 0, 0};
    }

    uint64_t packetReceivedTS = 0;
    uint64_t packetBeforeDecodeTS = 0;

    // Dispatch every complete packet now buffered (the remainder, if any, is a partial frame
    // kept for the next event). One message is dispatched per lock acquisition, and the
    // session is re-checked each iteration so dispatch stops promptly once it is torn down.
    while (true)
    {
        SMessage message;
        {
            const unique_lock lock(m_mutex);

            if (!getSocket())
            {
                break;
            }

            auto empty = true;
            auto offset = m_readConsumed;
            packetReceivedTS = LatencyTrace::now();
            auto packet = protocol().packetReader()->readPacket(m_readBuffer, empty, offset);
            if (empty)
            {
                // Only a partial packet (or nothing) remains.
                break;
            }
            m_readConsumed = offset;

            byteCounter += packet.fullSize();
            m_readBufferSizer.packet(packet.fullSize());
            packetBeforeDecodeTS = LatencyTrace::now();
            message = protocol().messageReader()->readMessage(std::move(packet), *this, packetReceivedTS);
            if (!message)
            {
                continue;
            }

            if (message->is(Message::Type::Publish) && message->getQos() != Qos::Qos0)
            {
                // Acknowledged here and now, under the lock this drain already holds. Deferring
                // the acknowledgement until the batch fills - or even until the drain ends -
                // stalls any broker that waits for it before sending the next publication,
                // and the run then measures nothing at all.
                const auto ackMessage = make_shared<AckMessage>(messageTypeToAckType(message->type(), message->getQos()), message->getId());
                const MessageDispatch messageDispatch(ackMessage, Qos::Qos1, message->getId());
                sendMessageUnlocked(messageDispatch);

                // The acknowledgement just went out, so the ping is not needed yet: a session
                // that only receives still has to say it is alive, and this is where it does.
                postponeKeepAlive();
            }
        }

        const auto messageType = message->type();
        using enum Message::Type;
        switch (messageType)
        {
            case Publish:
                ++publishCounter;
                break;
            case PublishReceived:
            case PublishRelease:
            case PublishAck:
            case PublishComplete:
            case UnsubscribeAck:
            case SubscribeAck:
                if (const auto& queue = getInflightQueueUnlocked())
                {
                    queue->receiveAck(message->getId(), messageType);
                }
                if (messageType == SubscribeAck)
                {
                    m_subscribeAcks.post();
                }
                if (messageType == PublishRelease)
                {
                    ++publishCounter;
                }
                break;
            case Undefined:
            case Connect:
            case Subscribe:
            case Unsubscribe:
            case PingReq:
                break;
            case ConnectAck:
                if (const auto ackProperties = message->getProperties())
                {
                    Latency::SET_LATENCY(ackProperties, LatencyPhase::ClientWireIn, packetReceivedTS);
                    Latency::SET_LATENCY(ackProperties, LatencyPhase::ClientBeforeDecode, packetBeforeDecodeTS);
                    const auto decoded = LatencyTrace::now();
                    Latency::SET_LATENCY(ackProperties, LatencyPhase::ClientDecode, decoded);
                    Latency::SET_LATENCY(ackProperties, LatencyPhase::ClientReceive, decoded);
                }
                {
                    MessageCallback onConnectCompleted;
                    {
                        const shared_lock lock(m_mutex);
                        onConnectCompleted = m_onConnectCompleted;
                    }
                    if (onConnectCompleted)
                    {
                        onConnectCompleted(message);
                    }
                }
                if (const auto connectAckMessage = dynamic_pointer_cast<ConnectAckMessage>(message))
                {
                    if (const auto rc = connectAckMessage->getReasonCode();
                        rc != ReasonCode::Success)
                    {
                        hangup(rc);
                    }
                    else
                    {
                        applyServerReceiveMaximum(message);
                    }
                }
                break;
            case PingResp:
                break;
            case Disconnect:
                if (const auto disconnectMessage = dynamic_pointer_cast<DisconnectMessage>(message))
                {
                    const auto rc = disconnectMessage->getReasonCode();
                    hangup(rc);
                }
                break;
        }

        // ConnectAck's ClientReceive is set explicitly above (it needs to share the ConnectAck's
        // own ClientDecode timestamp); every other traced message type is snapped here, right
        // before the subscriber's callback runs.
        if (messageType != ConnectAck)
        {
            if (const auto messageProperties = message->getProperties())
            {
                Latency::SNAP_LATENCY(messageProperties, LatencyPhase::ClientReceive);
            }
        }

        executeMessageCallback(message);

        ++messageCounter;
    }

    {
        // Drop the consumed prefix so the buffer doesn't retain processed bytes.
        const unique_lock lock(m_mutex);
        discardConsumedReadBufferUnlocked();
    }

    if (!hasHangup())
    {
        monitorIncomingData(true);
    }

    return {byteCounter, messageCounter, publishCounter};
}

void Session::fillReadBufferUnlocked(sptk::TCPSocket* socket)
{
    // One syscall per pass, not two. Asking FIONREAD for the exact size and then reading it made
    // every pass that found nothing pay for the question: the broker's side of the same change
    // took 203000 read-path syscalls a second down to 131000 and 2.6% off its CPU. The client
    // does more of these than the broker does - it is the load generator's own bottleneck.
    //
    // The scratch buffer is per receive thread, not per session: sessions share threads here, and
    // a read-sized buffer on each of 100000 of them is the allocation that was measured and
    // reverted when a 256Kb per-session reserve was tried.
    constexpr size_t           maxChunkBytes = 256 * 1024;
    static thread_local Buffer scratch(maxChunkBytes);
    for (;;)
    {
        const auto received = socket->readAvailable(scratch.data(), maxChunkBytes);
        if (received == sptk::Socket::RECV_RETRY || received == 0)
        {
            return;
        }
        m_readBuffer.append(scratch.data(), received);
        // Read until the socket says RECV_RETRY, whatever kind it is. A short read used to be
        // taken as proof that a plain socket was empty, which is true at the instant it returns
        // and not a moment later: with an edge-triggered registration, bytes that arrive between
        // the read and this check are reported by nothing, and the session stalls until its next
        // message happens to wake it. TLS sockets were already read this way, hand over one
        // record at a time.
        if constexpr (clientSocketEventsMode == SocketPoolTriggerMode::OneShot)
        {
            if (!socket->readsInRecords() && received < maxChunkBytes)
            {
                return;
            }
        }
    }
}

void Session::discardConsumedReadBufferUnlocked()
{
    if (m_readConsumed == 0)
    {
        return;
    }
    if (m_readConsumed >= m_readBuffer.bytes())
    {
        m_readBuffer.bytes(0);
        m_readBufferSizer.settle(m_readBuffer);
    }
    else
    {
        m_readBuffer.erase(0, m_readConsumed);
    }
    m_readConsumed = 0;
}

void Session::monitorIncomingData(const bool monitor)
{
    const unique_lock lock(m_mutex);
    monitorIncomingDataUnlocked(monitor);
}

void Session::monitorIncomingDataUnlocked(const bool monitor)
{
    const auto socket = getSocket();
    if (!socket || !socket->active())
    {
        return;
    }

    if (monitor)
    {
        if (m_isMonitoring)
        {
            if constexpr (clientSocketEventsMode == SocketPoolTriggerMode::OneShot)
            {
                // OneShot re-arm: the registration is unchanged, only EPOLL_CTL_MOD is issued.
                socketEvents(m_pollerIndex).rearm(socket);
            }
            // Edge-triggered: the socket is still armed, and saying so again costs a syscall
            // under the kernel's epoll mutex for nothing.
        }
        else
        {
            socketEvents(m_pollerIndex).add(socket, shared_from_this());
            m_isMonitoring = true;
        }
    }
    else if (m_isMonitoring)
    {
        socketEvents(m_pollerIndex).remove(socket);
        m_isMonitoring = false;
    }
}

void Session::sendMessage(SMessageDispatch& messageDispatch)
{
    inflightQueueUnlocked()->queueMessage(messageDispatch);
}

void Session::sendMessageUnlocked(const MessageDispatch& messageDispatch)
{
    const auto* message = messageDispatch.m_message.get();

    if (message->is(Message::Type::Publish))
    {
        if (const auto properties = message->getProperties())
        {
            Latency::SNAP_LATENCY(properties, LatencyPhase::ClientWireOut);
        }
    }

    const auto& sendBuffer = writeMessageUnlocked(messageDispatch);

    if (sendBuffer.empty())
    {
        // Includes expired messages: writeMessageUnlocked() returns an empty buffer for them.
        return;
    }

    if (message->is(Message::Type::Publish))
    {
        incrementPublishSendCount();
    }

    if (const auto socket = getSocket();
        socket && socket->active())
    {
        try
        {
            socket->write(sendBuffer);
        }
        catch (const ConnectionException&)
        {
            closeSocketUnlocked();
        }
        catch (const Exception& e)
        {
            logError(e.what());
            closeSocketUnlocked();
        }
    }

    if (messageDispatch.m_message->is(Message::Type::Disconnect))
    {
        m_isDisconnectSent.post();
    }
}

#ifdef min
#undef min
#endif

tuple<DateTime::time_point, bool> Session::nextKeepAlive()
{
    // No lock: this runs on the one timer thread that serves every session in the process, and
    // taking m_mutex here put it behind the receive path of whichever session was busiest.
    const auto period = m_keepAlivePeriod.load(std::memory_order_relaxed);
    if (period <= 0s)
    {
        return {DateTime::time_point::min(), false};
    }

    const auto now = DateTime::clock::now();
    if (const auto deadline = m_nextKeepAliveTime.load(std::memory_order_relaxed);
        now < deadline)
    {
        // Something else went out since the last ping was due, which is what MQTT asks a ping to
        // stand in for. Nothing to send; come back when the traffic stops.
        return {deadline, false};
    }

    const auto deadline = now + period;
    m_nextKeepAliveTime.store(deadline, std::memory_order_relaxed);
    return {deadline, true};
}

void Session::postponeKeepAlive() noexcept
{
    if (const auto period = m_keepAlivePeriod.load(std::memory_order_relaxed); period > 0s)
    {
        m_nextKeepAliveTime.store(DateTime::clock::now() + period, std::memory_order_relaxed);
    }
}

void Session::scheduleKeepAlive(const bool init)
{
    if (auto [nextKeepAliveTime, sendKeepAlive] = nextKeepAlive();
        nextKeepAliveTime != DateTime::time_point::min())
    {
        if (sendKeepAlive && !init)
        {
            const auto ping = make_shared<AckMessage>(Message::Type::PingReq, static_cast<MessageId>(0));
            postMessage(ping, false);
        }

        auto weakSelf = weak_from_this();
        auto keepAliveEvent = keepAliveTimer.fireAt(nextKeepAliveTime,
                                                    [weakSelf]
                                                    {
                                                        if (const auto self = weakSelf.lock())
                                                        {
                                                            self->scheduleKeepAlive();
                                                        }
                                                    });

        // m_state is atomic, and the event has a lock of its own, so re-arming never waits on the
        // receive path.
        const lock_guard lock(m_keepAliveMutex);
        if (m_state == State::Disconnected)
        {
            // The session was torn down while the event was being created: don't resurrect
            // the keep-alive cycle that stopKeepAlive() has already cancelled.
            keepAliveEvent->cancel();
        }
        else
        {
            m_keepAliveEvent = std::move(keepAliveEvent);
        }
    }
}

void Session::enableKeepAlive(const bool enable)
{
    {
        if (!enable)
        {
            stopKeepAlive();
            return;
        }
        const lock_guard lock(m_keepAliveMutex);
        if (m_keepAliveEvent)
        {
            // Already scheduled.
            return;
        }
    }
    // Called without the lock: scheduleKeepAlive() acquires it internally.
    scheduleKeepAlive(true);
}

bool Session::waitForDisconnectSent(const chrono::milliseconds& timeout)
{
    return m_isDisconnectSent.wait_for(timeout);
}

bool Session::waitForSubscribeAck(const chrono::milliseconds& timeout)
{
    return m_subscribeAcks.wait_for(timeout);
}

void Session::queueReceiveMessages()
{
    // The receive queue stores a weak_ptr, so hand it one directly: weak_from_this()
    // skips the shared_ptr round trip (two refcount updates per event) that
    // shared_from_this() plus the queue's downgrade would cost.
    m_sessionThread->queueReceiveMessages(weak_from_this());
}

bool Session::isCleanSession() const
{
    const shared_lock lock(m_mutex);
    return m_connectProperties.m_cleanSession;
}

void Session::autoAck(const Message* message)
{
    const auto            ackMessage = make_shared<AckMessage>(messageTypeToAckType(message->type(), message->getQos()), message->getId());
    const MessageDispatch messageDispatch(ackMessage, Qos::Qos1, message->getId());

    const unique_lock lock(m_mutex);
    sendMessageUnlocked(messageDispatch);

    // The acknowledgement just went out, so the ping is not needed yet - see postponeKeepAlive().
    postponeKeepAlive();
}

const string& Session::getClientId() const
{
    const shared_lock lock(m_mutex);
    return m_clientId;
}

string_view Session::getClientIdUnlocked() const
{
    return m_clientId;
}

string_view Session::getUsername() const
{
    const shared_lock lock(m_mutex);
    return m_username;
}

string Session::prefix() const
{
    const shared_lock lock(m_mutex);
    return m_prefix;
}

int64_t Session::recordId() const
{
    return 0;
}

SStorage Session::storage() const
{
    return nullptr;
}

bool Session::isSendQueueEmpty() const
{
    if (m_sessionThread)
    {
        return m_sessionThread->sendQueueIsEmpty();
    }
    return true;
}
