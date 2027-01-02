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

#include "Server.h"
#include "ListenerKey.h"
#include "extension/webhook/SqlEngine.h"
#ifdef XMQ_SPTK_JSON_SCHEMA
#include <sptk5/xdoc/JsonSchema.h>
#endif
#include "ReliableMessageStore.h"
#include "Cluster/ClusterRegistry.h"
#include "common/RedisCredentials.h"
#include "Settings/UriSecret.h"
#include "Settings/ConfigurationStore.h"
#include "SchemaPolicyLoading.h"
#include "BehaviourPolicies.h"
#include "Settings/BehaviourPolicyStore.h"
#include "Settings/TransformationPolicyStore.h"
#include "PublishSchemaPolicies.h"
#include "PublishTransformations.h"
#include "SparkplugAware.h"

#include <sptk5/net/CachedSSLContext.h>
#include <sptk5/net/SSLSocket.h>
#include "CertificateIdentity.h"
#include "CertificateRevocation.h"
#include "TlsMaterial.h"

#include "Bridge/Bridge.h"
#include "ClientSession/ClientSession.h"
#include "SelfSignedCertificate.h"
#include "ServerConnectionExt.h"
#include "base/ReceiveSteering.h"
#include "base/ThreadCount.h"
#include "base/xmq-config.h"
#include "common/ConnectAckMessage.h"
#include "common/ConnectMessage.h"
#include "common/ListenerPort.h"
#include "common/SocketFactory.h"
#include "storage/RedisStorage.h"
#include "storage/SQLStorage.h"

#ifdef _WIN32
#include <io.h>
#else
#include <arpa/inet.h>
#include <cerrno>
#include <fcntl.h>
#include <ifaddrs.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>
#endif

#if defined(__FreeBSD__) || defined(__OpenBSD__) || defined(__NetBSD__) || defined(__APPLE__)
#include <sys/sysctl.h>
#include <sys/types.h>
#include <sys/un.h>
#endif

#include <array>
#include <atomic>
#include <cstring>
#include <format>
#include <fstream>
#include <iterator>
#include <optional>
#include <thread>

#include <openssl/rand.h>

using namespace std;
using namespace sptk;
using namespace chrono;
using namespace xmq;

namespace xmq {

/**
 * @brief An IPv6-only TCP listener with its own accept thread(s).
 *
 * SPTK's FastTCPServer listener path is AF_INET only, so an IPv6 listener needs its own socket
 * and accept loop. Accepted sockets are handed to the same Server connection path as IPv4 ones;
 * only the bind/accept side is different. The listening socket sets IPV6_V6ONLY, so IPv4-mapped
 * peers are refused by the kernel and the listener really is IPv6-only.
 */
class Ipv6Listener
{
public:
    using AcceptCallback = std::function<void(SocketType, const sockaddr_storage&)>;

    Ipv6Listener(Server& server, ServerConnection::Type connectionType, std::string bindAddress,
                 uint16_t port, uint16_t threadCount, AcceptCallback acceptCallback)
        : m_server(server)
        , m_connectionType(connectionType)
        , m_bindAddress(std::move(bindAddress))
        , m_port(port)
        , m_threadCount(threadCount == 0 ? 1 : threadCount)
        , m_acceptCallback(std::move(acceptCallback))
    {
    }

    ~Ipv6Listener()
    {
        stop();
    }

    Ipv6Listener(const Ipv6Listener&) = delete;
    Ipv6Listener& operator=(const Ipv6Listener&) = delete;

    void start();
    void stop();

    [[nodiscard]] uint16_t port() const noexcept
    {
        return m_port;
    }

private:
    void acceptLoop();

    Server&                    m_server;
    ServerConnection::Type     m_connectionType;
    std::string                m_bindAddress;
    uint16_t                   m_port;
    uint16_t                   m_threadCount;
    AcceptCallback             m_acceptCallback;
    SocketType                 m_fd {INVALID_SOCKET};
    int                        m_wakeRead {-1};
    int                        m_wakeWrite {-1};
    std::atomic_bool           m_stopping {false};
    std::vector<std::thread>   m_threads;
};

void Ipv6Listener::start()
{
#ifdef _WIN32
    throw Exception("IPv6 listeners are not available on Windows.");
#else
    auto bindAddress = m_bindAddress;
    if (bindAddress.empty() || bindAddress == "0.0.0.0")
    {
        bindAddress = "::";
    }

    sockaddr_in6 address {};
    address.sin6_family = AF_INET6;
    address.sin6_port = htons(m_port);
    if (inet_pton(AF_INET6, bindAddress.c_str(), &address.sin6_addr) != 1)
    {
        throw Exception("Listener IPv6 address '" + bindAddress + "' is not a valid IPv6 address.");
    }

    m_fd = ::socket(AF_INET6, SOCK_STREAM, 0);
    if (m_fd == INVALID_SOCKET)
    {
        throw Exception("Can't create IPv6 listener on [" + bindAddress + "]:" + to_string(m_port) + ": " +
                        strerror(errno) + ".");
    }
#ifdef SOCK_CLOEXEC
    (void) ::fcntl(m_fd, F_SETFD, ::fcntl(m_fd, F_GETFD, 0) | FD_CLOEXEC);
#endif
    // Non-blocking: several accept threads share this descriptor, and after one of them accepts a
    // connection another that woke for the same poll must get EAGAIN rather than block in accept().
    (void) ::fcntl(m_fd, F_SETFL, ::fcntl(m_fd, F_GETFL, 0) | O_NONBLOCK);
    const auto fail = [this, &bindAddress](const std::string& operation)
    {
        const auto error = errno;
        if (m_fd != INVALID_SOCKET)
        {
            ::close(m_fd);
            m_fd = INVALID_SOCKET;
        }
        throw Exception("Can't " + operation + " IPv6 listener on [" + bindAddress + "]:" +
                        to_string(m_port) + ": " + strerror(error) + ".");
    };

    const int one = 1;
    if (::setsockopt(m_fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one)) != 0)
    {
        fail("configure");
    }
#ifdef SO_REUSEPORT
    if (::setsockopt(m_fd, SOL_SOCKET, SO_REUSEPORT, &one, sizeof(one)) != 0)
    {
        fail("configure");
    }
#endif
    // The whole point of the family option: an IPv6 listener must not accept IPv4 clients.
    if (::setsockopt(m_fd, IPPROTO_IPV6, IPV6_V6ONLY, &one, sizeof(one)) != 0)
    {
        fail("configure IPv6-only");
    }
    if (::bind(m_fd, reinterpret_cast<const sockaddr*>(&address), sizeof(address)) != 0)
    {
        fail("bind");
    }
    if (::listen(m_fd, DEFAULT_LISTEN_BACKLOG) != 0)
    {
        fail("listen on");
    }

    int wake[2] = {-1, -1};
    if (::pipe(wake) != 0)
    {
        fail("create wake pipe for");
    }
    m_wakeRead = wake[0];
    m_wakeWrite = wake[1];
    for (const auto fd: {m_wakeRead, m_wakeWrite})
    {
        (void) ::fcntl(fd, F_SETFD, ::fcntl(fd, F_GETFD, 0) | FD_CLOEXEC);
        (void) ::fcntl(fd, F_SETFL, ::fcntl(fd, F_GETFL, 0) | O_NONBLOCK);
    }

    m_threads.reserve(m_threadCount);
    for (uint16_t i = 0; i < m_threadCount; ++i)
    {
        m_threads.emplace_back(
            [this]
            {
                acceptLoop();
            });
    }
#endif
}

void Ipv6Listener::stop()
{
    if (m_stopping.exchange(true))
    {
        return;
    }
#ifndef _WIN32
    if (m_wakeWrite >= 0)
    {
        const char wake = 1;
        for (size_t i = 0; i < m_threads.size(); ++i)
        {
            (void) ::write(m_wakeWrite, &wake, 1);
        }
    }
    for (auto& thread: m_threads)
    {
        if (thread.joinable())
        {
            thread.join();
        }
    }
    m_threads.clear();
    if (m_fd != INVALID_SOCKET)
    {
        ::close(m_fd);
        m_fd = INVALID_SOCKET;
    }
    if (m_wakeRead >= 0)
    {
        ::close(m_wakeRead);
        m_wakeRead = -1;
    }
    if (m_wakeWrite >= 0)
    {
        ::close(m_wakeWrite);
        m_wakeWrite = -1;
    }
#endif
}

void Ipv6Listener::acceptLoop()
{
#ifndef _WIN32
    while (!m_stopping.load(std::memory_order_relaxed))
    {
        pollfd descriptors[2] = {{m_fd, POLLIN, 0}, {m_wakeRead, POLLIN, 0}};
        const auto ready = ::poll(descriptors, 2, 100);
        if (ready < 0)
        {
            if (errno == EINTR)
            {
                continue;
            }
            break;
        }
        if (m_stopping.load(std::memory_order_relaxed))
        {
            break;
        }
        if (ready == 0)
        {
            continue;
        }
        if (descriptors[1].revents & POLLIN)
        {
            char byte = 0;
            (void) ::read(m_wakeRead, &byte, 1);
            break;
        }
        if (descriptors[0].revents & (POLLERR | POLLHUP | POLLNVAL))
        {
            break;
        }
        if (!(descriptors[0].revents & POLLIN))
        {
            continue;
        }

        for (;;)
        {
            if (m_stopping.load(std::memory_order_relaxed))
            {
                break;
            }
            sockaddr_storage peer {};
            socklen_t        peerLength = sizeof(peer);
#if defined(__linux__)
            const auto acceptFlags = SOCK_CLOEXEC | (ServerConnection::isEncrypted(m_connectionType) ? 0 : SOCK_NONBLOCK);
            const auto connection = ::accept4(m_fd, reinterpret_cast<sockaddr*>(&peer), &peerLength, acceptFlags);
#else
            const auto connection = ::accept(m_fd, reinterpret_cast<sockaddr*>(&peer), &peerLength);
#endif
            if (connection == INVALID_SOCKET)
            {
                if (errno == EINTR)
                {
                    continue;
                }
                if (errno == EAGAIN || errno == EWOULDBLOCK || m_stopping.load(std::memory_order_relaxed))
                {
                    break;
                }
                m_server.logMessage(LogSubject::ServerConnections, LogPriority::Error,
                                    format("IPv6 listener on port {}: accept failed: {}.", m_port, strerror(errno)));
                break;
            }
#if !defined(__linux__)
            if (!ServerConnection::isEncrypted(m_connectionType))
            {
                (void) ::fcntl(connection, F_SETFL, ::fcntl(connection, F_GETFL, 0) | O_NONBLOCK);
            }
#endif
            m_acceptCallback(connection, peer);
        }
    }
#endif
}

} // namespace xmq

const String Server::Version{XMQ_VERSION_NUMBER};

mutex        Server::m_instancesMutex;
set<Server*> Server::m_instancesSet;
// EdgeTriggered avoids the per-event re-arm epoll_ctl(MOD) on the latency path.
// wepoll does not implement EPOLLET, so Windows uses LevelTriggered instead: wepoll
// re-arms each socket itself after delivering an event, without a user-space
// epoll_ctl(MOD) per event.
#ifdef _WIN32
constexpr auto socketEventsMode = SocketPoolTriggerMode::LevelTriggered;
#else
constexpr auto socketEventsMode = SocketPoolTriggerMode::EdgeTriggered;
#endif

bool Server::cleanStartFor(const Settings& settings, const std::optional<bool>& cleanStart)
{
    if (cleanStart)
    {
        return *cleanStart;
    }
    return !settings.m_persistence.m_clean_start.isNull() && settings.m_persistence.m_clean_start.asBool();
}

SStorageBackend Server::initializeStorageBackend(const Settings&            settings, const shared_ptr<LogEngine>& logEngine,
                                                 const optional<bool>& cleanStart)
{
    try
    {
        if (!settings.m_persistence.m_enabled.asBool())
        {
            return nullptr;
        }
        const string configuredUri = settings.m_persistence.m_redis_uri.asString();
        if (configuredUri.empty())
        {
            return nullptr;
        }
        const auto& canonical = settings.m_persistence.m_max_storage_connections;
        const auto& legacy = settings.m_persistence.m_max_redis_connections;
        auto        connections = !canonical.isNull() ? canonical.asInteger() : legacy.asInteger();
        if (connections < 1)
        {
            connections = 2;
        }
        auto backend = createStorageBackend(configuredUri, this, static_cast<size_t>(connections),
                                            cleanStartFor(settings, cleanStart));
        if (dynamic_pointer_cast<SQLStorage>(backend))
        {
            // Connect before the cluster object is built: its constructor writes this node's
            // record through the backend. A failure is reported by the caller as a fallback to
            // memory storage (or a refused start with ack_after_store).
            backend->connect();
        }
        return backend;
    }
    catch (const exception& e)
    {
        const Logger logger(*logEngine, "[Storage Initialization] ");
        logger.error(std::string(e.what()) + ".");
        return nullptr;
    }
}

SStorage Server::initializeStorage(const Settings& settings, const std::optional<bool>& cleanStart)
{
    SStorage   storage;
    const auto redisConnectString = settings.m_persistence.m_redis_uri.asString();
    if (const auto storageEnabled = settings.m_persistence.m_enabled.asBool() && !redisConnectString.empty();
        storageEnabled)
    {
        try
        {
            storage = Storage::create(this, redisConnectString, cleanStartFor(settings, cleanStart));
            return storage;
        }
        catch (const Exception& exception)
        {
            logMessage(LogSubject::ServerEvents, LogPriority::Error,
                       format("Failed to initialize storage for {}: {}.", UriSecret::hidden(redisConnectString).c_str(), exception.what()));
        }
    }
    storage = Storage::create(this, "", false);
    return storage;
}


void Server::reloadBehaviourPolicies()
{
    const auto settings = getSettings();
    if (!settings)
    {
        return; // keep the previous snapshot
    }
    const auto pool = settings->accountsPool();
    auto store = pool ? std::make_shared<BehaviourPolicyStore>(pool) : nullptr;
    std::string warning;
    m_behaviourPolicies.store(BehaviourPolicies::load(*settings, store, warning));
    if (!warning.empty())
    {
        logMessage(LogSubject::ServerEvents, LogPriority::Warning, warning);
    }
}

void Server::reloadTransformationPolicies()
{
    const auto settings = getSettings();
    if (!settings)
    {
        m_publishTransformations.store(nullptr);
        return;
    }
    std::vector<PublishTransformations::RuleInput> inputs;
    try
    {
        if (const auto pool = settings->accountsPool())
        {
            TransformationPolicyStore store(pool);
            store.createSchema();
            for (const auto& row: store.list())
            {
                if (row.m_enabled)
                {
                    inputs.push_back({row.m_name, row.m_topicFilter, row.m_script});
                }
            }
        }
    }
    catch (const std::exception& error)
    {
        // An unreadable store must not take the publish path or the broker down; no policies
        // apply until it is readable again.
        logMessage(LogSubject::ServerEvents, LogPriority::Warning,
                   std::string("Managed transformation policies unavailable: ") + error.what());
        m_publishTransformations.store(nullptr);
        return;
    }
    // A script that does not compile is a hard error: ControlService validates before writing,
    // so this is only reachable from a corrupted store, and silently skipping transformations
    // would deliver untransformed payloads.
    m_publishTransformations.store(PublishTransformations::fromInputs(inputs));
}

void Server::reloadSparkplugConfig()
{
    if (const auto settings = getSettings())
    {
        const auto values = settings->sparkplugSettings();
        auto config = make_shared<SparkplugConfig>();
        config->m_enabled = !values.m_enabled.isNull() && values.m_enabled.asBool();
        config->m_namespace = values.m_namespace.isNull() ? "spBv1.0" : std::string(values.m_namespace.asString().c_str());
        if (config->m_namespace.empty())
            config->m_namespace = "spBv1.0";
        config->m_rewriteNdeathTimestamp = !values.m_rewrite_ndeath_timestamp.isNull() &&
                                           values.m_rewrite_ndeath_timestamp.asBool();
        config->m_validatePayloads = !values.m_validate_payloads.isNull() && values.m_validate_payloads.asBool();
        const std::string invalidAction = values.m_invalid_action.isNull()
                                              ? std::string("log")
                                              : std::string(values.m_invalid_action.asString().trim().c_str());
        if (invalidAction == "reject")
            config->m_invalidAction = SparkplugInvalidAction::Reject;
        else if (invalidAction == "drop")
            config->m_invalidAction = SparkplugInvalidAction::Drop;
        else
            config->m_invalidAction = SparkplugInvalidAction::Log;
        config->m_publishJson = !values.m_publish_json.isNull() && values.m_publish_json.asBool();
        config->m_fanoutMetrics = !values.m_fanout_metrics.isNull() && values.m_fanout_metrics.asBool();
        m_sparkplugConfig.store(config);
    }
}

void Server::reloadSchemaPolicies(bool importFileOnce)
{
    const auto init = loadSchemaPolicies(*getSettings(), importFileOnce);
    m_publishSchemaPolicies.store(init.policies);
    if (!init.notice.empty())
    {
        logMessage(LogSubject::ServerEvents, LogPriority::Info, init.notice);
    }
    if (!init.warning.empty())
    {
        logMessage(LogSubject::ServerEvents, LogPriority::Warning, init.warning);
    }
}

Server::Server(const std::shared_ptr<Settings>& settings, const shared_ptr<LogEngine>& logEngine, const LogPriority startupMessagesLogPriority,
               const std::optional<bool>        cleanStart, TraceManager* trace)
    : ServerData(settings, logEngine, socketEventsMode, trace)
      , m_sessionTimer(make_shared<Timer>())
      , m_publishSchemaPolicies(static_cast<std::shared_ptr<const PublishSchemaPolicies>>(nullptr))
      , m_behaviourPolicies(static_cast<std::shared_ptr<const BehaviourPolicies>>(nullptr))
      , m_publishTransformations(static_cast<std::shared_ptr<const PublishTransformations>>(nullptr))
      , m_sparkplugConfig(static_cast<std::shared_ptr<const SparkplugConfig>>(nullptr))
      , m_mqttAddonsConfig(static_cast<std::shared_ptr<const MqttAddonsConfig>>(nullptr))
      , m_storageBackend(initializeStorageBackend(*settings, logEngine, cleanStart))
      , m_storage(initializeStorage(*settings, cleanStart))
      , m_redisStorage(dynamic_pointer_cast<RedisStorage>(m_storageBackend))
      , m_subscriptionManager(make_shared<SubscriptionManager>(this, getTopicManager(), *logEngine))
      , m_clientSessionThreads(this,
                               resolveThreadCount(settings->m_server_limits.m_send_threads.asString()),
                               resolveReceiveThreadCount(settings->m_server_limits.m_receive_threads.asString()),
                               *logEngine)
      , m_sendSteerThreshold(xmq::sendSteerThreshold())
      , m_messageDeliveryThreads(*m_subscriptionManager,
                                 resolveDeliveryThreadCount(settings->m_server_limits.m_delivery_threads.asString()))
      , m_cluster(make_shared<cluster::Cluster>(this))
      , m_extensions(*logEngine, getVersion(),
          [this](string_view source, string_view topic, string_view payload)
          {
              if (isStopping() || m_messageDeliveryThreads.queueLength() >= 1024)
                  return false;
              auto message = make_shared<mqtt::PublishMessage>(getTopic(topic), payload);
              message->setSender(source);
              publishMessage(message);
              return true;
          })
      , m_setTcpNoDelay(settings->m_server_limits.m_set_tcp_nodelay.isNull()
                            ? true
                            : settings->m_server_limits.m_set_tcp_nodelay.asBool())
      , m_systemStatistics(make_shared<SystemStatistics>(
            Version, getTopicManager(), m_subscriptionManager,
            chrono::seconds(settings->m_server_limits.m_sys_interval.isNull()
                                ? 1
                                : settings->m_server_limits.m_sys_interval.asInteger())))
{
    reloadSchemaPolicies(true);
    reloadBehaviourPolicies();
    reloadTransformationPolicies();
    reloadSparkplugConfig();
    reloadMqttAddonsConfig();

    // Before anything serves: a node that could not read the cluster's configuration does not know
    // whether it belongs to a cluster, and serving on a guess risks writing over the sessions of a
    // node that owns them. Thrown here rather than while loading the configuration, because tools
    // and tests read a configuration without starting a broker.
    if (const auto clusterError = settings->clusterConfigurationError(); !clusterError.empty())
    {
        throw Exception(clusterError);
    }

    const auto storageCapabilities = m_storageBackend ? m_storageBackend->capabilities()
                                                      : StorageBackend::Capabilities {};
    if (!settings->m_cluster.m_enabled.isNull() && settings->m_cluster.m_enabled.asBool() &&
        (!m_storageBackend || !storageCapabilities.cluster))
    {
        throw Exception("Cluster mode requires a storage backend with the cluster capability; "
                        "the configured backend reports cluster=false.");
    }

    if (settings->m_persistence.m_ack_after_store.asBool())
    {
        if (!settings->m_persistence.m_enabled.asBool() || !m_storage->isPersistent() ||
            !m_storageBackend || !storageCapabilities.durable)
        {
            throw Exception("Durable persistence (ack_after_store) requires Redis storage; "
                            "the configured backend reports durable=false.");
        }
        if (cleanStartFor(*settings, cleanStart) || settings->m_persistence.m_max_queued_writes.asInteger() != 0)
        {
            throw Exception("ack_after_store requires clean_start=false and max_queued_writes=0");
        }
        if (settings->m_cluster.m_enabled.asBool() ||
            any_of(settings->m_bridges.begin(), settings->m_bridges.end(),
                   [](const auto& bridge) { return bridge.m_enabled.asBool(); }))
        {
            throw Exception("ack_after_store currently supports standalone without bridges only");
        }
        m_reliableMessageStore = make_unique<ReliableMessageStore>(m_storageBackend);
        logMessage(LogSubject::ServerEvents, LogPriority::Info,
                   "Reliable message store enabled: publication ACK waits for the storage backend's durable commit.");
    }

    // The statistics object has no way to reach the thread pools, so the broker hands it the
    // queue depths instead. Called once a second by the metrics scan, never from the message path:
    // reading a queue's size takes the same mutex its push and pop take.
    // TEMPORARY 2026-11-08: the send-path diagnosis rides on this once-a-second scan; it reads
    // and clears a handful of buckets and prints one line, and leaves with the rest of the work.
    m_systemStatistics->setQueueDepthProvider(
        [this]
        {
            sendpathdiagnostics::reportSendWait();
            return SystemStatistics::QueueDepths{.receive = 0,
                                                 .send = m_clientSessionThreads.sendQueueLength(),
                                                 .delivery = m_messageDeliveryThreads.queueLength()};
        });
    // The retained part is added by the statistics scan from its own metric; this supplies the
    // queued part from the counter every session queue reports to.
    const auto brokerMemory = getBrokerMemory();
    m_systemStatistics->setQueuedMessageCountProvider(
        [brokerMemory]
        {
            return brokerMemory->messages();
        });

    bool sslKeysLoaded;
    try
    {
        sslKeysLoaded = loadSslKeys(settings);
    }
    catch (const exception& e)
    {
        logMessage(LogSubject::ServerEvents, LogPriority::Error, [message = e.what()]
        {
            return "Can't load SSL keys: " + string(message) + ".";
        });
        sslKeysLoaded = false;
    }

    // Which subjects produce events, decided before anything can raise one. By subject, not by
    // event type, because an error is an event of whichever subject it happened in - so one switch
    // governs both what a subject does and what it fails to do, and an installation turns events
    // off with the same names it already uses for the log.
    //
    // Every subject, not only the five with an event type of their own: an error can be raised in
    // any of them.
    uint32_t enabledEvents = 0;
    Strings  disabledSubjects;
    for (auto value = 0U; value <= static_cast<unsigned>(LogSubject::StorageEvents); ++value)
    {
        const auto subject = static_cast<LogSubject>(value);
        if (settings->eventEnabled(subject))
        {
            enabledEvents |= ExtensionHost::subjectBit(subject);
        }
        else
        {
            disabledSubjects.push_back(to_string(subject));
        }
    }
    m_extensions.enableEvents(enabledEvents);

    // Data integrations are rows in xmq_extension_instance, beside this node's xmq_node row in the
    // configuration database. Every SQL database holds one node's settings; only PostgreSQL/MySQL
    // may hold several. With no database at all the old configuration entries remain the fallback.
    if (auto pool = settings->accountsPool())
    {
        try
        {
            auto store = make_shared<ConfigurationStore>(pool, settings->nodeIdentity().c_str());
            store->createSchema();
            m_extensions.dataIntegrationStore(std::move(store));
        }
        catch (const std::exception& error)
        {
            logMessage(LogSubject::ServerEvents, LogPriority::Warning,
                       format("Cannot open the data integrations table: {}. Configured exports keep working.",
                              error.what()));
        }
    }

    // Before start(), because an authenticator asks for it there: an extension that answers out of
    // the broker's own accounts is told where they are rather than configured with the address a
    // second time. Two addresses, set in two places, is how the interface and the authenticator
    // end up on different databases with nothing to notice it.
    m_extensions.userDatabaseUri(settings->userDatabaseUri());

    // After the broker exists and before it listens: an extension may want to be running when the
    // first client arrives, and none of them may keep the broker from starting.
    m_extensions.start(ExtensionHost::readConfiguration(settings->configurationPath(), *logEngine),
                       settings->configurationPath());

    // Everything that reaches the log file is offered to the extension host from here: a connector
    // that reports faults is useless if it only sees the messages clients publish, since the
    // faults that matter are the ones that stop those messages from existing.
    setLogSink([this](const LogSubject subject, const LogPriority priority, const string_view text)
    {
        m_extensions.publishLog(priority, subject, text);
    });

    // A broker with no authenticator admits no named client at all, because there is no longer a
    // fallback to its own accounts. That is the intended shape - authentication belongs to an
    // extension - but it is indistinguishable from a broken broker unless it is said, and the log
    // at start-up is the only place anybody looks before the first refused CONNECT.
    if (!m_extensions.authenticating())
    {
        logMessage(LogSubject::ServerEvents, LogPriority::Error, [&settings]
        {
            return settings->userManager().isAllowAnonymous()
                       ? "No extension authenticates, so only anonymous clients can connect. "
                       "Configure an authenticator in xmq_extensions.d."
                       : "No extension authenticates and anonymous connections are not allowed, so "
                       "nobody can connect. Configure an authenticator in xmq_extensions.d.";
        });
    }

    // Said once, and only when somebody is watching: an observer that receives nothing looks
    // exactly like one that works, and the reason is in a configuration file rather than in the
    // extension. Publish is off unless asked for, which is the case most likely to puzzle whoever
    // wrote an extension that counts messages.
    if (m_extensions.watching() && !disabledSubjects.empty())
    {
        logMessage(LogSubject::ServerEvents, LogPriority::Info, [&disabledSubjects]
        {
            return "Extension events are switched off for: " + disabledSubjects.join(", ") +
                   ". See 'events' in the configuration.";
        });
    }

    logMessage(LogSubject::ServerEvents, startupMessagesLogPriority, []
    {
        return "XMQ server version " + getVersion() + ".";
    });

    if (m_storageBackend)
    {
        try
        {
            if (m_redisStorage)
            {
                logMessage(LogSubject::ServerEvents, LogPriority::Info,
                           format("Using Redis at {}.", m_redisStorage->host().toString()));
            }
            else
            {
                logMessage(LogSubject::ServerEvents, LogPriority::Info,
                           format("Using storage at {}.",
                                  UriSecret::hidden(settings->m_persistence.m_redis_uri.asString()).c_str()));
            }
            m_storageBackend->connect();
        }
        catch (const exception& e)
        {
            logMessage(LogSubject::ServerEvents, LogPriority::Error, [message = e.what()]
            {
                return "Storage connection failed: " + string(message) + ".";
            });
            if (settings->m_persistence.m_ack_after_store.asBool())
            {
                throw;
            }
            logMessage(LogSubject::ServerEvents, LogPriority::Warning,
                       "Persistence is unavailable; serving without persistent storage.");
            m_storage = Storage::create(this, "", false);
            m_storageBackend.reset();
            m_redisStorage.reset();
        }
    }
    else if (settings->m_persistence.m_enabled.asBool() &&
             !settings->m_persistence.m_redis_uri.asString().empty())
    {
        if (settings->m_persistence.m_ack_after_store.asBool())
        {
            throw Exception("Durable persistence (ack_after_store) requires Redis storage; "
                            "the configured backend is unavailable.");
        }
        logMessage(LogSubject::ServerEvents, LogPriority::Warning,
                   format("Failed to initialize storage for {}; serving without persistent storage.",
                          UriSecret::hidden(settings->m_persistence.m_redis_uri.asString()).c_str()));
        m_storage = Storage::create(this, "", false);
    }

    // Restore before any listener exists. The restore rebuilds subscriptions, and a
    // subscription that has not been rebuilt yet cannot be matched: a message published
    // in that window is silently dropped for the sessions still queued for restore.
    // Reconnecting clients are safe either way - ClientSession::factory() loads a session
    // from Redis on demand - but publishers are not, so the port must stay closed until
    // the whole state is back.
    logMessage(LogSubject::ServerEvents, startupMessagesLogPriority,
               [storage = m_storage ? std::string(m_storage->toString()) : std::string("memory")]
               {
                   return format("Using storage at {}.", storage);
               });
    // A node leaving a cluster must select its private session namespace before restoring any
    // subscriptions or queued messages. Otherwise the new standalone server reads cluster state.
    if (!settings->m_cluster.m_enabled.isNull() && !settings->m_cluster.m_enabled.asBool() &&
        m_storage && m_storage->isPersistent() && m_redisStorage &&
        m_storageBackend && m_storageBackend->capabilities().cluster)
    {
        const auto registry = cluster::createClusterRegistry(m_redisStorage);
        if (registry->membership(m_cluster.load()->nodeId()) >= 0)
        {
            m_storage->setSessionNamespace(m_cluster.load()->nodeId() + ":");
        }
    }
    restoreServerState();

#ifndef _WIN32
    signal(SIGPIPE, SIG_IGN);
    signal(SIGABRT, SIG_IGN);

    constexpr auto maxRandom = 0xFFFFFFFF;
    srandom(static_cast<unsigned>(chrono::duration_cast<seconds>(steady_clock::now().time_since_epoch()).count() % maxRandom));
#endif

    if (m_waitForConnectMessageTimeout.count() == 0)
    {
        m_waitForConnectMessageTimeout = 10s;
    }

    cluster::Cluster::connectToCluster();

    // Before the listeners: a node the cluster refuses does not start at all.
    m_cluster.load()->startup();

    // addListener() starts accepting immediately, before FastTCPServer::start(). A refused
    // lease must therefore be detected before creating listeners: otherwise incoming cluster
    // links leave sessions running against a Server whose constructor has thrown.
    createMqttListeners(settings, sslKeysLoaded, startupMessagesLogPriority);

    // The revocation refresh cycle arms itself here: the first pass fetches the staples and CRLs
    // the configuration names, so a handshake that arrives seconds after start is not left
    // unstapled while the operator waits for the interval. Ready only now: setSSLKeys() runs from
    // createMqttListeners() above, while the constructor is still initializing.
    m_revocationReady.store(true, std::memory_order_release);
    updateRevocationInterval();
    scheduleRevocationRefresh(std::chrono::seconds(0));

    FastTCPServer::start();

    // After the listeners, not before: the other members link back to this node as it rejoins.
    m_cluster.load()->rejoinInBackground();

    // After the server is started, not before: a bridge connects out as an MQTT client and
    // immediately sends its SUBSCRIBE. Started earlier, the connection is accepted by the remote
    // but everything written after the CONNECT is lost, leaving a bridge that logs itself as
    // connected and carries nothing until it happens to reconnect.
    startBridges();

    logMessage(LogSubject::ServerEvents, startupMessagesLogPriority, "Server started.");

    // Register server instance
    scoped_lock lock(m_instancesMutex);
    m_instancesSet.insert(this);
}

void Server::startBridges()
{
    const auto& settings = getSettings();
    if (!settings)
    {
        return;
    }

    for (const auto& bridgeSettings: settings->m_bridges)
    {
        if (bridgeSettings.m_enabled.isNull() || !bridgeSettings.m_enabled.asBool())
        {
            continue;
        }

        if (reliableMessageStore())
        {
            throw Exception("ack_after_store does not support bridges");
        }
        // "cluster" entries are handled by the cluster, not here. Every other configured mode is
        // started, "out" included: an outbound-only bridge subscribes locally and forwards, which
        // Bridge::subscribeOutboundTopics() implements. Leaving it out of this list made such a
        // bridge silently never exist - no connection, no error, and nothing in the log.
        if (const auto mode = bridgeSettings.m_mode.asString();
            mode != "in" && mode != "out" && mode != "inout")
        {
            continue;
        }

        // Every node normally loads the same bridge list, so the entry describing this node is
        // the one it must not act on.
        if (bridgeSettings.m_node_name.asString() == getNodeName())
        {
            continue;
        }

        // Counted before it starts: it can forward as soon as it does.
        m_bridgeCount.fetch_add(1, memory_order_relaxed);
        auto bridge = make_shared<Bridge>(this, bridgeSettings);
        bridge->start();

        const scoped_lock lock(m_mutex);
        m_bridges.push_back(std::move(bridge));
    }
}

void Server::stopBridges()
{
    // Taken out of the member first, so the stopping - which joins each bridge's thread, and can
    // take a moment for one that is mid-connect - happens outside the server mutex. A bridge
    // thread reaches back into the server, so holding it here would invite a deadlock.
    vector<shared_ptr<Bridge>> bridges;
    {
        const scoped_lock lock(m_mutex);
        bridges.swap(m_bridges);
    }

    for (const auto& bridge: bridges)
    {
        bridge->stop();
    }
    m_bridgeCount.fetch_sub(bridges.size(), memory_order_relaxed);
}

bool Server::deliversOnReceiveThread() const noexcept
{
    // Persistence no longer rules it out. A delivery's record is queued, not waited for, and a
    // full max_queued_writes window pauses the publisher's session rather than the thread - so a
    // slow Redis slows the publisher, instead of growing the delivery pool's queue while the
    // publisher's PUBACK has already told it the messages are safe.
    if (m_bridgeCount.load(memory_order_relaxed) != 0)
    {
        return false;
    }
    const auto cluster = getCluster();
    return !cluster || !cluster->hasNodes();
}

void Server::restartBridges()
{
    logMessage(LogSubject::ServerConnections, LogPriority::Info, "Restarting bridges.");
    stopBridges();
    startBridges();
}

bool Server::bridgesConnected() const
{
    const scoped_lock lock(m_mutex);
    return std::ranges::all_of(m_bridges, [](const auto& bridge)
    {
        return bridge->isConnected();
    });
}

void Server::restoreServerState() const
{
    if (m_storage->isPersistent())
    {
        logMessage(LogSubject::ServerEvents, LogPriority::Info, "Restore server state started.");

        // Retained messages first: a session restored below may hold a subscription, and the
        // retained message matching it has to be there by the time anything can be delivered.
        getSubscriptionManager()->retainedMessages().load(m_storage, getNodeName());

        // The counter has to be told what was just restored. Left at zero, the first client to
        // clear a restored retained message makes the decrement throw, and the throw happens
        // before the store is updated - so the cleared message comes back on the next restart.
        if (auto* statistics = systemStatistics(); statistics != nullptr)
        {
            statistics->setValue(SystemStatistics::SysTopicKind::BrokerMessagesRetainedCount,
                                 getSubscriptionManager()->retainedMessages().size());
        }

        getClientSessionManager()->load(m_storage, getNodeName());
        restoreDeclaredSubscriptions();
        // Restored persistent sessions start offline. Reconnecting one moves it from
        // "disconnected" to "connected", so seed both counters before listeners open.
        if (auto* statistics = systemStatistics(); statistics != nullptr)
        {
            const auto restored = getClientSessionManager()->clientCount();
            statistics->setValue(SystemStatistics::SysTopicKind::BrokerClientsDisconnected, restored);
            statistics->setValue(SystemStatistics::SysTopicKind::BrokerClientsTotal, restored);
        }
        logMessage(LogSubject::ServerEvents, LogPriority::Info, "Restore server state completed.");
    }
}

void Server::applyTlsFloor(const std::string& tlsVersion)
{
    auto version = 0;
    if (tlsVersion == "1.2")
    {
        version = TLS1_2_VERSION;
    }
    else if (tlsVersion == "1.3")
    {
        version = TLS1_3_VERSION;
    }
    else if (!tlsVersion.empty())
    {
        // The schema refuses this value too. Throwing here would take the broker down over a
        // setting, which is worse than serving at the library's default: the operator finds it in
        // the log and in the configuration check.
        logMessage(LogSubject::ServerEvents, LogPriority::Error,
                   format("Unknown TLS version floor '{}'; accepted values are \"1.2\" and \"1.3\".", tlsVersion));
    }

    // A context already carrying a floor has to be told again when the floor changes: lowering it
    // is as much a change as raising it, and an SSL_CTX_set_min_proto_version() is not undoable by
    // comparing values. Forgetting the context makes the next accept set the new one.
    if (m_tlsMinVersion.exchange(version, std::memory_order_acq_rel) != version)
    {
        m_tlsFloorContext.store(nullptr, std::memory_order_release);
    }
}

void Server::enforceTlsFloor()
{
    const auto version = m_tlsMinVersion.load(std::memory_order_acquire);
    if (version == 0)
    {
        return;
    }

    const auto keys = getSSLKeys();
    if (!keys)
    {
        return;
    }

    // The same context the handshake will use: SPTK caches it by key set, and SSLSocket::loadKeys()
    // asks for it with these two arguments. Asking for it here re-stamps the certificate files, so
    // a renewed certificate has already replaced the context by the time this returns.
    const auto context = sptk::CachedSSLContext::get(*keys, sptk::SSLSocket::DefaultCipherList, false);
    if (const void* handle = context->handle(); m_tlsFloorContext.load(std::memory_order_acquire) != handle)
    {
        const std::scoped_lock lock(m_tlsFloorMutex);
        if (const void* current = context->handle(); m_tlsFloorContext.load(std::memory_order_relaxed) != current)
        {
            if (SSL_CTX_set_min_proto_version(context->handle(), version) != 1)
            {
                logMessage(LogSubject::ServerEvents, LogPriority::Error,
                           "Can't apply the TLS version floor to the server's SSL context.");
            }
            else
            {
                // Only a context that took the floor is remembered. A failure leaves the identity
                // unset, so the next connection tries again instead of serving without it.
                m_tlsFloorContext.store(current, std::memory_order_release);
            }
        }
    }
}

bool Server::loadSslKeys(const shared_ptr<Settings>& settings)
{
    logMessage(LogSubject::ServerEvents, LogPriority::Debug, []
    {
        return "Initializing SSL keys..";
    });

    // Before the listeners open: a TLS listener that exists while the floor is not yet in force
    // would admit one connection at a version the operator refused.
    applyTlsFloor(settings->m_connections.m_ssl_keys.m_tls_version.asString());
    auto sslKeysLoaded = false;
    const auto& settingsKeys = settings->m_connections.m_ssl_keys;
    // Keys can come from a file, from the shared table, or both; a node that names the table has
    // pre-shared keys to load even when it names no file at all.
    const auto pskSource = settingsKeys.m_psk_source.asString();
    if (const auto pskConfigured = !settingsKeys.m_psk_file.asString().empty() ||
                                  (!pskSource.empty() && pskSource != "file");
        !settingsKeys.m_certfile.asString().empty() || pskConfigured)
    {
        auto verifyDepth = settingsKeys.m_verify_depth.asInteger();
        auto verifyMode = verifyDepth ? SSL_VERIFY_PEER | SSL_VERIFY_CLIENT_ONCE : SSL_VERIFY_NONE;
        try
        {
            // Issued here when there is nothing at those paths, the same way the configuration
            // interface gets its own. An installation that was never given a certificate still
            // serves MQTT+SSL, and does it with a key of its own rather than one every other
            // installation of XMQ also holds. A pair already in place is left untouched.
            //
            // Only asked for when a certificate is configured: a listener that admits pre-shared
            // key clients only has no name to certify, and inventing a certificate it never uses
            // would still put a private key on disk.
            if (!settingsKeys.m_certfile.asString().empty())
            {
                if (String description;
                    SelfSignedCertificate::create(settingsKeys.m_certfile.asString().c_str(),
                                                  settingsKeys.m_keyfile.asString().c_str(),
                                                  settings->nodeHostName(), description))
                {
                    logMessage(LogSubject::ServerEvents, LogPriority::Info, "Created a " + description + ".");
                }
            }

            // The source the configuration names: the file, the shared table, or both. Read here,
            // once, because loading keys is work a node does at start rather than per handshake.
            auto psk = settings->effectivePskKeys();

            m_keys = make_shared<SSLKeys>(settingsKeys.m_keyfile.asString().c_str(),
                                          settingsKeys.m_certfile.asString().c_str(), "",
                                          settingsKeys.m_cafile.asString().c_str(), verifyMode, verifyDepth,
                                          psk.m_file);
            if (!psk.m_identities.empty())
            {
                m_keys->setPskIdentities(std::move(psk.m_identities));
            }
            if (m_keys)
            {
                setSSLKeys(m_keys);
                sslKeysLoaded = true;
            }
        }
        catch (const Exception& exception)
        {
            logMessage(LogSubject::ServerEvents, LogPriority::Error,
                       format("Initializing SSL keys: {}.", exception.message().c_str()));
        }
    }
    return sslKeysLoaded;
}

namespace {

/**
 * @brief The kernel's own ceiling on the listen() backlog, where it can be read.
 *
 * listen() takes the backlog as a request, not an instruction: the kernel silently clamps it to a
 * system-wide maximum. When that maximum is the smaller number, a burst of connections overflows
 * the accept queue and is refused *by the kernel*, before this process is involved at all - no
 * failed accept(), no error, nothing the broker can observe. Reading the ceiling at start-up is
 * therefore the only chance to say anything about it.
 */
optional<int> listenBacklogLimit()
{
#if defined(_WIN32)
    // Nothing to query: Windows reads SOMAXCONN as "choose a reasonable maximum" and does not
    // publish what it chose.
    return {};
#elif defined(__FreeBSD__) || defined(__OpenBSD__) || defined(__NetBSD__) || defined(__APPLE__)
    int    limit = 0;
    size_t length = sizeof(limit);
    if (sysctlbyname("kern.ipc.somaxconn", &limit, &length, nullptr, 0) != 0 || limit <= 0)
    {
        return {};
    }
    return limit;
#else
    ifstream somaxconn("/proc/sys/net/core/somaxconn");
    int      limit = 0;
    if (!somaxconn || !(somaxconn >> limit) || limit <= 0)
    {
        return {};
    }
    return limit;
#endif
}

/**
 * @brief The IPv4 address of a named network interface.
 *
 * A listener configured by interface name binds to the address the host has on it, resolved once
 * at start. An interface with no IPv4 address is refused by name rather than silently bound to the
 * wildcard: a broker that listens everywhere when it was told to listen on one link is open where
 * the operator did not ask for it.
 */
#if defined(_WIN32)
String interfaceAddress(const String& interfaceName)
{
    throw Exception("The configuration key 'server_limits.bind_interface' is not supported on Windows; "
                    "use a listener's bind_ip instead (named interface: " + interfaceName + ")");
}
#else
String interfaceAddress(const String& interfaceName)
{
    ifaddrs* interfaces = nullptr;
    if (getifaddrs(&interfaces) != 0)
    {
        throw Exception("Can't list the network interfaces to resolve bind_interface '" + interfaceName + "'");
    }

    String address;
    for (const auto* entry = interfaces; entry != nullptr; entry = entry->ifa_next)
    {
        if (entry->ifa_addr == nullptr || entry->ifa_addr->sa_family != AF_INET || entry->ifa_name == nullptr ||
            interfaceName != entry->ifa_name)
        {
            continue;
        }
        char text[INET_ADDRSTRLEN] = {};
        if (inet_ntop(AF_INET, &bit_cast<const sockaddr_in*>(entry->ifa_addr)->sin_addr, text, sizeof(text)) != nullptr)
        {
            address = text;
            break;
        }
    }
    freeifaddrs(interfaces);

    if (address.empty())
    {
        throw Exception("The configuration key 'server_limits.bind_interface' names interface '" + interfaceName +
                        "', which has no IPv4 address");
    }
    return address;
}
#endif

/// The name an administrator would raise, and what a client sees when the queue overflows. The two
/// go together: the symptom is what somebody arrives with, and it does not name the cause on either
/// platform - FreeBSD answers the overflowing connection with an RST, which reaches the client as
/// "connection refused", exactly as if nothing were listening on the port at all, while Linux drops
/// the SYN and leaves the client to time out.
struct ListenBacklogAdvice
{
    string_view setting;
    string_view persistIn;
    string_view symptom;
};

constexpr ListenBacklogAdvice listenBacklogAdvice()
{
#if defined(__FreeBSD__) || defined(__OpenBSD__) || defined(__NetBSD__) || defined(__APPLE__)
    return {.setting = "kern.ipc.somaxconn",
            .persistIn = "/etc/sysctl.conf",
            .symptom = "clients are refused as if nothing were listening on the port"};
#else
    return {.setting = "net.core.somaxconn",
            .persistIn = "/etc/sysctl.d/",
            .symptom = "clients time out with no answer at all"};
#endif
}

/// Where the user manual explains receive packet steering: when it helps and how to turn it on.
constexpr string_view receiveSteeringDocumentation = "https://xmq.sptk.net/xmq_documentation#receive-steering";

/**
 * @brief The peer's own credentials on a Unix-domain connection, for the log line.
 *
 * A Unix-domain socket has no peer address to log, and "unix" alone does not say who connected.
 * The kernel knows: SO_PEERCRED on Linux, getpeereid() on the BSDs and macOS. The answer is what
 * the socket file's permissions were checked against, so it is exactly the identity an operator
 * needs when deciding whether a connection was the one they meant to allow.
 *
 * Returned for the log only. Authorization stays with the socket file's owner and mode, which the
 * kernel enforces before accept(), and with the listener's ordinary MQTT authentication: a second
 * UID-to-account policy would be an authorization path invisible in the file's permissions.
 */
string unixPeerIdentity(const SocketType connectionSocket)
{
#if defined(SO_PEERCRED)
    struct ucred credentials = {};
    socklen_t    length = sizeof(credentials);
    if (::getsockopt(connectionSocket, SOL_SOCKET, SO_PEERCRED, &credentials, &length) == 0)
    {
        return format("uid {} gid {} pid {}", credentials.uid, credentials.gid, credentials.pid);
    }
#elif defined(__APPLE__) || defined(__FreeBSD__) || defined(__OpenBSD__) || defined(__NetBSD__)
    uid_t uid = 0;
    gid_t gid = 0;
    if (::getpeereid(connectionSocket, &uid, &gid) == 0)
    {
        return format("uid {} gid {}", uid, gid);
    }
#else
    (void) connectionSocket;
#endif
    return {};
}

} // namespace

void Server::addIpv6Listener(const ServerConnection::Type connectionType, const std::string& bindAddress,
                             const uint16_t port, const uint16_t listenerCount)
{
    if (ServerConnection::isEncrypted(connectionType) && !getSSLKeys())
    {
        throw Exception("Cannot add SSL listener: server SSL keys are not set");
    }

    const auto key = tcpListenerKey(port);
    {
        const std::scoped_lock lock(m_ipv6ListenersMutex);
        if (m_ipv6Listeners.contains(key))
        {
            throw Exception("Port is already used");
        }
    }

    auto listener = std::make_shared<Ipv6Listener>(
        *this, connectionType, bindAddress, port, listenerCount,
        [this, connectionType, port](const SocketType connectionSocket, const sockaddr_storage& peer)
        {
            acceptIpv6Connection(connectionType, connectionSocket, peer, port);
        });
    listener->start();

    {
        const std::scoped_lock lock(m_ipv6ListenersMutex);
        if (!m_ipv6Listeners.emplace(key, listener).second)
        {
            listener->stop();
            throw Exception("Port is already used");
        }
    }
}

void Server::removeIpv6Listener(const uint16_t port)
{
    std::shared_ptr<Ipv6Listener> listener;
    {
        const std::scoped_lock lock(m_ipv6ListenersMutex);
        if (const auto iterator = m_ipv6Listeners.find(tcpListenerKey(port)); iterator != m_ipv6Listeners.end())
        {
            listener = std::move(iterator->second);
            m_ipv6Listeners.erase(iterator);
        }
    }
    if (listener)
    {
        listener->stop();
    }
}

void Server::stopIpv6Listeners()
{
    std::unordered_map<std::string, std::shared_ptr<Ipv6Listener>> listeners;
    {
        const std::scoped_lock lock(m_ipv6ListenersMutex);
        listeners.swap(m_ipv6Listeners);
    }
    for (const auto& entry: listeners)
    {
        if (entry.second)
        {
            entry.second->stop();
        }
    }
}

void Server::acceptIpv6Connection(const ServerConnection::Type connectionType, const SocketType connectionSocket,
                                  const sockaddr_storage peer, const uint16_t listenerPort)
{
    sockaddr_storage admitted = peer;
    if (!allowIpv6Connection(&admitted, listenerPort, connectionSocket))
    {
#ifndef _WIN32
        ::close(connectionSocket);
#else
        closesocket(connectionSocket);
#endif
        return;
    }
    (void) createConnectionWithListenerKey(connectionType, connectionSocket,
                                           reinterpret_cast<const sockaddr_in*>(&admitted),
                                           tcpListenerKey(listenerPort));
}

bool Server::allowIpv6Connection(sockaddr_storage* peer, const uint16_t listenerPort,
                                 const SocketType connectionSocket)
{
    if (!peer)
    {
        return false;
    }
    const auto listenerKey = tcpListenerKey(listenerPort);

    std::optional<ProxyHeader> proxy;
    if (m_listenerProxyProtocolCount.load(std::memory_order_relaxed) != 0)
    {
        std::shared_lock lock(m_listenerProxyProtocolsMutex);
        const auto       iterator = m_listenerProxyProtocols.find(listenerKey);
        const ProxyProtocol::Version version = iterator != m_listenerProxyProtocols.end()
                                               ? iterator->second
                                               : ProxyProtocol::Version::None;
        if (version != ProxyProtocol::Version::None)
        {
            try
            {
                proxy = readProxyHeader(connectionSocket, version);
            }
            catch (const Exception& e)
            {
                logMessage(LogSubject::ServerConnections, LogPriority::Error,
                           std::string("A PROXY protocol header was refused: ") + e.what() +
                           ". The connection was closed.");
                return false;
            }
        }
    }

    if (proxy && !proxy->useLocalAddresses())
    {
        // Replace the accepted peer with the client the proxy advertised. Both families are
        // accepted here; the listener's own family limits the socket, not the address the proxy
        // reports for the client behind it.
        sockaddr_storage advertised {};
        bool             parsed = false;
        if (inet_pton(AF_INET6, proxy->sourceAddress().c_str(),
                      &reinterpret_cast<sockaddr_in6&>(advertised).sin6_addr) == 1)
        {
            auto& address = reinterpret_cast<sockaddr_in6&>(advertised);
            address.sin6_family = AF_INET6;
            address.sin6_port = htons(proxy->sourcePort());
            parsed = true;
        }
        else if (const auto ipv4 = proxy->sourceIPv4(); ipv4)
        {
            auto& address = reinterpret_cast<sockaddr_in&>(advertised);
            address.sin_family = AF_INET;
            address.sin_addr.s_addr = *ipv4;
            address.sin_port = htons(proxy->sourcePort());
            parsed = true;
        }
        if (!parsed)
        {
            logMessage(LogSubject::ServerConnections, LogPriority::Error,
                       std::string("A PROXY protocol header advertised '") + proxy->sourceAddress() +
                       "', which is not an IP address; the connection was refused.");
            return false;
        }
        *peer = advertised;
        logMessage(LogSubject::ServerConnections, LogPriority::Debug,
                   [clientAddress = proxy->sourceAddress(), clientPort = proxy->sourcePort()]
                   {
                       return format("PROXY protocol: connection claims client {}:{}.", clientAddress, clientPort);
                   });
    }

    if (m_listenerWhitelistCount.load(std::memory_order_relaxed) != 0)
    {
        std::shared_lock lock(m_listenerWhitelistsMutex);
        const auto       iterator = m_listenerWhitelists.find(listenerKey);
        if (iterator != m_listenerWhitelists.end() && !iterator->second.empty())
        {
            // The allow list is IPv4-only and Settings refuses a non-empty one on an IPv6
            // listener. Fail closed if a configuration bypassed that validation.
            logMessage(LogSubject::ServerConnections, LogPriority::Error,
                       format("IPv6 listener on port {}: IPv4 whitelist cannot admit an IPv6 connection.",
                              listenerPort));
            return false;
        }
    }
    return true;
}

void Server::createMqttListeners(const shared_ptr<Settings>& settings, const bool sslKeysLoaded, LogPriority startupMessagesLogPriority)
{
    // An interface name is resolved once, before the ports are checked, so a name that does not
    // resolve stops the start with that name in the message instead of binding somewhere else.
    const auto bindInterface = settings->m_server_limits.m_bind_interface.isNull()
                                   ? String{}
                                   : settings->m_server_limits.m_bind_interface.asString();
    const auto interfaceBindAddress = bindInterface.empty() ? String{} : interfaceAddress(bindInterface);
    const auto isIpv6Listener = [](const CListener& listener)
    {
        return !listener.m_socket_domain.isNull() && listener.m_socket_domain.asString() == "ipv6";
    };
    const auto bindIpFor = [&interfaceBindAddress, &isIpv6Listener](const CListener& listener) -> String
    {
        const auto configured = listener.m_bind_ip.asString();
        if (isIpv6Listener(listener))
        {
            return configured.empty() || configured == "0.0.0.0" ? String("::") : String(configured);
        }
        if (!interfaceBindAddress.empty() && (configured.empty() || configured == "0.0.0.0"))
        {
            return interfaceBindAddress;
        }
        return configured.empty() ? String("0.0.0.0") : String(configured);
    };

    // The per-listener TLS material is rebuilt first: a listener whose material failed is recorded
    // here, and both loops below skip its port. The failure lines are logged by the rebuild
    // itself, one per problem, before the port is skipped.
    rebuildListenerTls();

    // Two listeners on one address cannot both open it, and the settings may not have been through
    // the loader - a test or a programmatic configuration can hold such a list. Refused here, by
    // the same check the loader and --check-config use, so the message names both listeners rather
    // than leaving it to bind().
    validateListenersAreDistinct(settings->m_connections.m_listener);

    // Every port first, before one socket opens. A listener is created with SO_REUSEPORT, so once
    // the first one is up it can be shared by a second broker without an error - and a broker that
    // shares its listeners with another loses messages while both logs look healthy. Checking the
    // whole set up front also means a refusal leaves nothing of this broker listening.
    for (const auto& listener: settings->m_connections.m_listener)
    {
        if (listener.m_protocol.asString().empty() ||
            (listener.m_port.asInteger() <= 0 && listener.m_path.asString().empty()))
        {
            continue;
        }
        if (!listener.m_enable.isNull() && !listener.m_enable.asBool())
        {
            continue;
        }

        // A Unix-domain listener has no port to check. Its socket file is created by bind(), which
        // refuses a path that already exists; the check here turns that refusal into a message
        // naming the owner, before anything of this process has opened the path.
        if (!listener.m_path.asString().empty())
        {
            checkUnixSocketPathFree("Listener " + listener.m_name.asString() + " (" +
                                        listener.m_protocol.asString().toUpperCase() + ")",
                                    listener.m_path.asString());
            continue;
        }

        const auto connectionType = connectionTypeForProtocol(listener.m_protocol.asString());
        if (!sslKeysLoaded && ServerConnection::isEncrypted(connectionType))
        {
            // This listener will not be opened, so its port is not required for this start.
            continue;
        }
        if (ServerConnection::isEncrypted(connectionType) &&
            listenerTlsFailed(tcpListenerKey(static_cast<uint16_t>(listener.m_port.asInteger()))))
        {
            // The port will not be opened - its material failed to load and the failure was
            // logged by the rebuild above - so its port is not required for this start either.
            continue;
        }

        const auto bindIP = bindIpFor(listener);
        checkListenerPortAvailable("Listener " + listener.m_name.asString() + " (" +
                                   listener.m_protocol.asString().toUpperCase() + ")",
                                   bindIP.c_str(), static_cast<uint16_t>(listener.m_port.asInteger()),
                                   isIpv6Listener(listener));
    }

    // Once, before any port opens, and only when the kernel is the one imposing the smaller number.
    if (const auto limit = listenBacklogLimit();
        limit.has_value() && *limit < DEFAULT_LISTEN_BACKLOG)
    {
        constexpr auto advice = listenBacklogAdvice();
        logMessage(LogSubject::ServerEvents, LogPriority::Warning,
                   format("Listen backlog is capped at {} by {}, below the {} this broker asks for. "
                          "Connections arriving faster than they are accepted are then discarded by "
                          "the kernel before the broker sees them - it cannot report them, and {}. "
                          "Raise it with 'sysctl -w {}={}', and keep it in {}.",
                          *limit, advice.setting, DEFAULT_LISTEN_BACKLOG, advice.symptom,
                          advice.setting, DEFAULT_LISTEN_BACKLOG, advice.persistIn));
    }

    // Also once, and also something only the host can fix. A network card with one receive queue,
    // and nothing steering it, runs the receive path of every client on a single CPU. That CPU is
    // the ceiling nobody looks at: it saturates in softirq while the broker's own threads have room,
    // the card drops frames, and clients in retransmit backoff go silent long enough to be closed
    // for keep-alive - which reads as a broker fault. On the bench it was 255 891 frames a second
    // and a 100k msg/s scenario that never finished. Only the enabled listeners' addresses count.
    {
        vector<string> bindAddresses;
        for (const auto& listener: settings->m_connections.m_listener)
        {
            // A Unix-domain listener has no network interface and no receive queue of its own.
            // The steering scan reads IPv4 interface addresses; an IPv6 listener is left to the
            // host's own IPv6 receive steering.
            if (!listener.m_path.asString().empty() || isIpv6Listener(listener))
            {
                continue;
            }
            if (listener.m_protocol.asString().empty() || listener.m_port.asInteger() == 0 ||
                (!listener.m_enable.isNull() && !listener.m_enable.asBool()))
            {
                continue;
            }
            bindAddresses.push_back(listener.m_bind_ip.asString());
        }

        for (const auto& gap: ReceiveSteering::findGaps(bindAddresses, thread::hardware_concurrency()))
        {
            logMessage(LogSubject::ServerEvents, LogPriority::Warning,
                       format("Network interface {} has a single receive queue and no receive packet steering, "
                              "so the kernel processes every client's packets on one CPU. Under heavy load that "
                              "CPU saturates, the card drops frames, and clients are disconnected for keep-alive "
                              "timeouts although they are sending. Consider enabling RPS: {}.",
                              gap.interfaceName, receiveSteeringDocumentation));
        }
    }

    for (const auto& listener: settings->m_connections.m_listener)
    {
        const auto unixPath = listener.m_path.asString();
        if (listener.m_protocol.asString().empty() ||
            (unixPath.empty() && listener.m_port.asInteger() == 0))
        {
            continue;
        }

        // How this listener is named in the start log: a port for TCP, a socket path for a Unix
        // socket, which has neither host nor port.
        const auto listenerText = unixPath.empty()
                                      ? "port " + to_string(listener.m_port.asInteger())
                                      : "socket " + unixPath;

        // A listener the configuration disables must not open its port.
        if (!listener.m_enable.isNull() && !listener.m_enable.asBool())
        {
            logMessage(LogSubject::ServerEvents, startupMessagesLogPriority,
                       "Listener " + listener.m_name.asString() + " on " + listenerText + " is disabled.");
            continue;
        }

        stringstream message;
        // A Unix-domain socket path can be bound by one socket only, so it always has one listener
        // thread whatever the configuration says.
        const auto listenerThreads = unixPath.empty()
                                         ? (listener.m_threads.isNull() ? 1 : listener.m_threads.asInteger())
                                         : 1;
        message << "Listening " << listener.m_protocol.asString().toUpperCase()
            << " on " << listenerText
            << " (" << listenerThreads << " thread";
        if (listenerThreads > 1)
        {
            message << "s";
        }
        message << ").";
        logMessage(LogSubject::ServerEvents, startupMessagesLogPriority, message.str() + ".");
        const auto connectionType = connectionTypeForProtocol(listener.m_protocol.asString());
        if (!sslKeysLoaded && ServerConnection::isEncrypted(connectionType))
        {
            logMessage(LogSubject::ServerEvents, LogPriority::Error,
                       listener.m_protocol.asString().toUpperCase() + " listener is not created.");
        }
        else if (ServerConnection::isEncrypted(connectionType) &&
                 listenerTlsFailed(tcpListenerKey(static_cast<uint16_t>(listener.m_port.asInteger()))))
        {
            // Fail closed: the material this listener was configured for could not be loaded - the
            // problem lines are above, one per problem - and the listener is not opened. Falling
            // back to the global certificate would present the wrong identity on the listener that
            // was configured for another one.
            logMessage(LogSubject::ServerEvents, LogPriority::Error,
                       listener.m_protocol.asString().toUpperCase() + " listener on " + listenerText +
                       " is not created: Listener '" + listener.m_name.asString() +
                       "' has TLS material that failed to load.");
        }
        else if (!unixPath.empty())
        {
            // The socket file is bound here; a path that already exists is refused by bind() with
            // the path in the message, and is never removed - it may belong to a running broker.
            addUnixListener(connectionType, unixPath);
        }
        else if (isIpv6Listener(listener))
        {
            addIpv6Listener(connectionType, bindIpFor(listener).c_str(),
                            static_cast<uint16_t>(listener.m_port.asInteger()),
                            static_cast<uint16_t>(listenerThreads));
        }
        else
        {
            const auto bindIP = bindIpFor(listener);
            Host       host{bindIP, static_cast<uint16_t>(listener.m_port.asInteger())};
            addListener(connectionType, host, static_cast<uint16_t>(listenerThreads));
        }
    }

    rebuildListenerWhitelists();
    rebuildListenerProxyProtocols();
    rebuildListenerSecurity();
}

void Server::rebuildListenerWhitelists()
{
    const auto                                     settings = getSettings();
    std::unordered_map<std::string, IpWhitelist>   rebuilt;
    if (settings)
    {
        for (const auto& listener: settings->m_connections.m_listener)
        {
            if (listener.m_path.asString().empty() && listener.m_port.asInteger() <= 0)
            {
                continue;
            }
            const auto key = listener.m_path.asString().empty()
                                 ? tcpListenerKey(static_cast<std::uint16_t>(listener.m_port.asInteger()))
                                 : unixListenerKey(listener.m_path.asString());
            try
            {
                rebuilt.emplace(key, IpWhitelist(listener.m_whitelist.asString()));
            }
            catch (const std::exception& e)
            {
                // A listener whose allow list does not parse is refused at the interface, but a
                // hand-edited file or a row written by another release may carry one. Rejecting it
                // here would stop the broker over a setting; leaving it out admits nobody instead,
                // which is the safe side for an allow list.
                logMessage(LogSubject::ServerEvents, LogPriority::Error,
                           std::string("Listener ") + listener.m_name.asString() +
                           " has an invalid IP white list, so it admits no connection: " + e.what() + ".");
            }
        }
    }
    {
        std::unique_lock lock(m_listenerWhitelistsMutex);
        m_listenerWhitelists = std::move(rebuilt);
        m_listenerWhitelistCount.store(m_listenerWhitelists.size(), std::memory_order_release);
    }
}

void Server::rebuildListenerProxyProtocols()
{
    const auto settings = getSettings();
    std::unordered_map<std::string, ProxyProtocol::Version> rebuilt;
    if (settings)
    {
        for (const auto& listener: settings->m_connections.m_listener)
        {
            // A Unix-domain listener never reads a header: Settings refuses proxy_protocol there,
            // because a header carries an Internet address and a Unix socket has none.
            if (!listener.m_path.asString().empty())
            {
                continue;
            }
            if (listener.m_port.asInteger() <= 0 || listener.m_proxy_protocol.isNull())
            {
                continue;
            }
            const auto key = tcpListenerKey(static_cast<std::uint16_t>(listener.m_port.asInteger()));
            // The value is validated case-insensitively when the settings are read, so it is
            // matched the same way here: a configuration that says "V2" reads a header.
            const auto text = listener.m_proxy_protocol.asString().toLowerCase();
            if (text == "v1")
            {
                rebuilt.emplace(key, ProxyProtocol::Version::V1);
            }
            else if (text == "v2")
            {
                rebuilt.emplace(key, ProxyProtocol::Version::V2);
            }
            else if (text == "none")
            {
                // Explicitly off; no entry is the same as none, but this says so in the map too.
                rebuilt.emplace(key, ProxyProtocol::Version::None);
            }
            else
            {
                logMessage(LogSubject::ServerEvents, LogPriority::Error,
                           std::string("Listener ") + listener.m_name.asString() +
                           " has an invalid proxy_protocol value '" + text +
                           "' (expected none, v1 or v2), so it reads no header.");
            }
        }
    }
    {
        std::unique_lock lock(m_listenerProxyProtocolsMutex);
        m_listenerProxyProtocols = std::move(rebuilt);
        m_listenerProxyProtocolCount.store(m_listenerProxyProtocols.size(), std::memory_order_release);
    }
}

void Server::rebuildListenerSecurity()
{
    const auto settings = getSettings();
    std::unordered_map<std::string, std::shared_ptr<const ListenerSecurity>> rebuilt;
    if (settings)
    {
        for (const auto& listener: settings->m_connections.m_listener)
        {
            if (listener.m_path.asString().empty() && listener.m_port.asInteger() <= 0)
            {
                continue;
            }
            const auto key = listener.m_path.asString().empty()
                                 ? tcpListenerKey(static_cast<std::uint16_t>(listener.m_port.asInteger()))
                                 : unixListenerKey(listener.m_path.asString());
            auto policy = std::make_shared<ListenerSecurity>();
            try
            {
                if (!listener.m_allow_anonymous.isNull())
                {
                    policy->allowAnonymous = listener.m_allow_anonymous.asBool();
                }
                if (!listener.m_protocol_versions.isNull())
                {
                    const string text = listener.m_protocol_versions.asString();
                    size_t       begin = 0;
                    while (begin <= text.size())
                    {
                        const auto comma = text.find(',', begin);
                        const auto token = text.substr(begin, comma == string::npos ? string::npos : comma - begin);
                        if (!token.empty())
                        {
                            policy->protocolVersions.set(static_cast<size_t>(stoul(token)));
                        }
                        if (comma == string::npos)
                        {
                            break;
                        }
                        begin = comma + 1;
                    }
                }
                if (!listener.m_clientid_prefixes.isNull())
                {
                    const string text = listener.m_clientid_prefixes.asString();
                    size_t       begin = 0;
                    while (begin <= text.size())
                    {
                        const auto comma = text.find(',', begin);
                        auto       token = text.substr(begin, comma == string::npos ? string::npos : comma - begin);
                        const auto first = token.find_first_not_of(" \t\r\n");
                        const auto last = token.find_last_not_of(" \t\r\n");
                        token = first == string::npos ? string() : token.substr(first, last - first + 1);
                        if (!token.empty())
                        {
                            policy->clientIdPrefixes.push_back(token);
                        }
                        if (comma == string::npos)
                        {
                            break;
                        }
                        begin = comma + 1;
                    }
                }
                if (!listener.m_allow_zero_length_clientid.isNull())
                {
                    policy->allowZeroLengthClientId = listener.m_allow_zero_length_clientid.asBool();
                }
                if (!listener.m_auto_id_prefix.isNull())
                {
                    policy->autoIdPrefix = listener.m_auto_id_prefix.asString();
                }
                if (!listener.m_use_identity_as_username.isNull())
                {
                    policy->useIdentityAsUsername = listener.m_use_identity_as_username.asBool();
                }
                if (!listener.m_max_connections.isNull())
                {
                    policy->maxConnections = static_cast<std::uint32_t>(listener.m_max_connections.asInteger());
                }
                if (!listener.m_mount_point.isNull())
                {
                    policy->mountPoint = listener.m_mount_point.asString();
                }
                if (!listener.m_max_qos.isNull())
                {
                    const auto value = listener.m_max_qos.asInteger();
                    if (value < 0 || value > 2)
                    {
                        throw std::invalid_argument("max_qos must be between 0 and 2");
                    }
                    policy->maxQos = static_cast<int>(value);
                }
                if (!listener.m_use_username_as_clientid.isNull())
                {
                    policy->useUsernameAsClientId = listener.m_use_username_as_clientid.asBool();
                }
                if (!listener.m_max_topic_alias_broker.isNull())
                {
                    const auto value = listener.m_max_topic_alias_broker.asInteger();
                    if (value < 0 || value > 65535)
                    {
                        throw std::invalid_argument("max_topic_alias_broker must be between 0 and 65535");
                    }
                    policy->maxTopicAliasBroker = static_cast<int>(value);
                }
                if (!listener.m_socket_domain.isNull())
                {
                    const auto domain = string(listener.m_socket_domain.asString());
                    if (!domain.empty() && domain != "ipv4" && domain != "ipv6")
                    {
                        throw std::invalid_argument("socket_domain must be empty, ipv4 or ipv6");
                    }
                    policy->socketDomain = domain;
                }
            }
            catch (const std::exception& e)
            {
                // A hand-edited file or a row written by another release may carry a value the
                // interface would refuse. Rather than stop the broker over it, or guess at a
                // restriction, the listener inherits the global policy and the error is logged.
                logMessage(LogSubject::ServerEvents, LogPriority::Error,
                           std::string("Listener ") + listener.m_name.asString() +
                           " has an invalid security setting, so it inherits the global policy: " + e.what() + ".");
                policy = std::make_shared<ListenerSecurity>();
            }
            rebuilt.emplace(key, std::move(policy));
        }
    }
    std::unique_lock lock(m_listenerSecurityMutex);
    m_listenerSecurity = std::move(rebuilt);
}

std::shared_ptr<const ListenerSecurity> Server::listenerSecurityFor(const std::string& listenerKey) const
{
    std::shared_lock lock(m_listenerSecurityMutex);
    const auto       entry = m_listenerSecurity.find(listenerKey);
    if (entry != m_listenerSecurity.end())
    {
        return entry->second;
    }
    // No entry: a listener that sets nothing, or a connection that came from no listener at all.
    // The default inherits everything, which is the behaviour before per-listener security existed.
    return m_defaultListenerSecurity;
}

void Server::rebuildListenerTls()
{
    const auto                                                settings = getSettings();
    std::unordered_map<std::string, std::shared_ptr<sptk::SSLKeys>> rebuilt;
    std::unordered_map<std::string, std::string>              failed;
    if (settings)
    {
        const auto& globalKeys = settings->m_connections.m_ssl_keys;
        for (const auto& listener: settings->m_connections.m_listener)
        {
            // TLS is refused on a Unix-domain listener by Settings: the socket is already confined
            // to this machine and carries no certificate identity. Nothing to build here.
            if (!listener.m_path.asString().empty())
            {
                continue;
            }
            if (listener.m_port.asInteger() <= 0)
            {
                continue;
            }
            const auto certfile = listener.m_certfile.asString();
            const auto keyfile = listener.m_keyfile.asString();
            // A policy field (cafile, crlfile, verify_depth) on its own is meaningful too: the
            // listener uses the global certificate but asks for and verifies client certificates
            // its own way. Only a listener that sets none of these keeps the old byte-identical
            // behaviour with no entry, so the accept path resolves the global set.
            const auto hasPolicy = !listener.m_cafile.isNull() || !listener.m_crlfile.isNull() ||
                                   !listener.m_verify_depth.isNull();
            if (certfile.empty() && keyfile.empty() && !hasPolicy)
            {
                continue;
            }
            const auto key = tcpListenerKey(static_cast<std::uint16_t>(listener.m_port.asInteger()));
            // Half a pair never reaches here through a load or the control API, which refuse it,
            // but a settings object built another way must not fall back to the global
            // certificate on a listener configured for another one: that is the same fail-open this
            // map exists to prevent.
            if (certfile.empty() != keyfile.empty())
            {
                const auto detail = std::string(certfile.empty() ? "keyfile" : "certfile") +
                                    " without " + (certfile.empty() ? "certfile" : "keyfile");
                logMessage(LogSubject::ServerEvents, LogPriority::Error,
                           "Listener '" + listener.m_name.asString() + "' (" +
                           listener.m_protocol.asString().toUpperCase() + " port " + to_string(listener.m_port.asInteger()) +
                           "): " + detail + "; a listener needs both its certificate and its private key, or neither.");
                failed.emplace(key, detail);
                continue;
            }

            // cafile, crlfile and verify_depth: the listener's own when it sets them, the global
            // ssl_keys otherwise. A listener that sets no certfile/keyfile pair inherits the
            // global pair as well, so for example its own CA still takes effect on this port.
            const auto effectiveCertfile = certfile.empty() ? globalKeys.m_certfile.asString() : certfile;
            const auto effectiveKeyfile = keyfile.empty() ? globalKeys.m_keyfile.asString() : keyfile;
            if (effectiveCertfile.empty() || effectiveKeyfile.empty())
            {
                // No certificate anywhere: there is no TLS set to build, and the global accept
                // path has none either.
                continue;
            }
            const auto cafile = listener.m_cafile.isNull() ? globalKeys.m_cafile.asString()
                                                           : listener.m_cafile.asString();
            const auto crlfile = listener.m_crlfile.isNull() ? globalKeys.m_crlfile.asString()
                                                             : listener.m_crlfile.asString();
            const auto verifyDepth =
                listener.m_verify_depth.isNull() ? globalKeys.m_verify_depth.asInteger()
                                                 : listener.m_verify_depth.asInteger();
            const auto verifyMode =
                verifyDepth ? SSL_VERIFY_PEER | SSL_VERIFY_CLIENT_ONCE : SSL_VERIFY_NONE;

            // Fail closed: the material is checked before a context is built, and the problem
            // lines are the same words the start logs and --check-config prints. The port is
            // recorded as failed, so createMqttListeners() skips it and nothing else answers on
            // it - falling back to the global certificate would present the wrong identity on the
            // port that was configured for another one.
            const auto problems = checkTlsMaterial(effectiveCertfile, effectiveKeyfile, cafile, crlfile);
            if (!problems.empty())
            {
                for (const auto& problem: problems)
                {
                    logMessage(LogSubject::ServerEvents, LogPriority::Error,
                               "Listener '" + listener.m_name.asString() + "' (" +
                               listener.m_protocol.asString().toUpperCase() + " port " +
                               to_string(listener.m_port.asInteger()) + "): " + problem);
                }
                failed.emplace(key, problems.front());
                continue;
            }

            try
            {
                // The set is built the way the global one is - private key first, certificate
                // second - and the context is built here too, so a set that fails is found now
                // rather than by the first client to connect.
                auto keys = make_shared<SSLKeys>(effectiveKeyfile.c_str(), effectiveCertfile.c_str(), "",
                                                 cafile.c_str(), verifyMode, verifyDepth);
                // Build the context now, so a set that cannot be loaded is found here rather
                // than by the first client to connect.
                (void)CachedSSLContext::get(*keys, SSLSocket::DefaultCipherList, false);
                rebuilt.emplace(key, std::move(keys));
            }
            catch (const Exception& exception)
            {
                logMessage(LogSubject::ServerEvents, LogPriority::Error,
                           std::string("Listener '") + listener.m_name.asString() + "' (" +
                           listener.m_protocol.asString().toUpperCase() + " port " +
                           to_string(listener.m_port.asInteger()) + "): " + exception.message().c_str());
                failed.emplace(key, exception.message().c_str());
            }
        }
    }
    {
        std::unique_lock lock(m_listenerKeysMutex);
        m_listenerKeys = std::move(rebuilt);
        m_listenerTlsFailures = std::move(failed);
    }
    rebuildListenerCertificatePolicies();
}

std::shared_ptr<sptk::SSLKeys> Server::listenerKeysFor(const std::string& listenerKey) const
{
    std::shared_lock lock(m_listenerKeysMutex);
    const auto       entry = m_listenerKeys.find(listenerKey);
    return entry != m_listenerKeys.end() ? entry->second : nullptr;
}

/// Whether a listener's TLS material failed to load, so it must not open.
bool Server::listenerTlsFailed(const std::string& listenerKey) const
{
    std::shared_lock lock(m_listenerKeysMutex);
    return m_listenerTlsFailures.count(listenerKey) > 0;
}

/// Rebuild the resolved certificate identity policies: cafile, crlfile, identity_field and
/// verify_depth from the listener's own configuration when it names a certfile/keyfile pair,
/// and from the global ssl_keys otherwise. The TLS material itself (certificate + private key)
/// is resolved by the accept path; this keeps only the policy fields that verifyCertificateIdentity
/// reads. A listener that sets a policy field but no pair uses its own policy with the global
/// certificate. A key with no entry (a listener that sets nothing, or a connection from no listener)
/// resolves to the global policy.
void Server::rebuildListenerCertificatePolicies() const
{
    const auto settings = getSettings();
    std::unordered_map<std::string, std::shared_ptr<const ListenerCertificatePolicy>> rebuilt;
    const auto makePolicy = [](CSSLKeys keys) -> std::shared_ptr<const ListenerCertificatePolicy>
    {
        auto policy = std::make_shared<ListenerCertificatePolicy>();
        policy->identityField = keys.m_identity_field.asString();
        policy->crlFile = keys.m_crlfile.asString();
        policy->ocspUrl = keys.m_ocsp_url.asString();
        policy->crlUrl = keys.m_crl_url.asString();
        policy->keys = std::move(keys);
        return policy;
    };
    std::shared_ptr<const ListenerCertificatePolicy> defaultPolicy;
    if (settings)
    {
        defaultPolicy = makePolicy(settings->sslKeysControl("get", CSSLKeys {}));
        const auto& globalKeys = settings->m_connections.m_ssl_keys;
        for (const auto& listener: settings->m_connections.m_listener)
        {
            if (!listener.m_path.asString().empty() || listener.m_port.asInteger() <= 0)
            {
                continue;
            }
            const auto certfile = listener.m_certfile.asString();
            const auto keyfile = listener.m_keyfile.asString();
            const auto hasPolicy = !listener.m_cafile.isNull() || !listener.m_crlfile.isNull() ||
                                   !listener.m_verify_depth.isNull() || !listener.m_ocsp_url.isNull() ||
                                   !listener.m_crl_url.isNull();
            if ((!certfile.empty() && !keyfile.empty()) || hasPolicy)
            {
                // The identity_field is always the global one - listeners do not have their own.
                CSSLKeys keys;
                keys.m_cafile = listener.m_cafile.isNull() ? globalKeys.m_cafile : listener.m_cafile;
                keys.m_crlfile = listener.m_crlfile.isNull() ? globalKeys.m_crlfile : listener.m_crlfile;
                keys.m_identity_field = globalKeys.m_identity_field;
                keys.m_verify_depth = listener.m_verify_depth.isNull() ? globalKeys.m_verify_depth : listener.m_verify_depth;
                keys.m_ocsp_url = listener.m_ocsp_url.isNull() ? globalKeys.m_ocsp_url : listener.m_ocsp_url;
                keys.m_crl_url = listener.m_crl_url.isNull() ? globalKeys.m_crl_url : listener.m_crl_url;
                rebuilt.emplace(tcpListenerKey(static_cast<std::uint16_t>(listener.m_port.asInteger())),
                                makePolicy(std::move(keys)));
            }
        }
    }
    else
    {
        defaultPolicy = makePolicy(CSSLKeys());
    }
    const std::unique_lock lock(m_listenerCertificatePoliciesMutex);
    m_listenerCertificatePolicies = std::move(rebuilt);
    m_defaultCertificatePolicy = std::move(defaultPolicy);
    m_cachedCertificatePolicyKeys = settings ? settings->sslKeysRevision() : 0;
}

std::shared_ptr<const ListenerCertificatePolicy> Server::resolveListenerCertificatePolicy(const std::string& listenerKey) const
{
    {
        const std::shared_lock lock(m_listenerCertificatePoliciesMutex);
        const auto             settings = getSettings();
        // The settings may have changed without setSSLKeys() being called - a test writes them
        // through Settings::sslKeysControl() directly - so compare the revision the policies were
        // built from before trusting them. A rebuild under the write lock is rare: the revision
        // only moves on a key page save.
        if (settings && settings->sslKeysRevision() == m_cachedCertificatePolicyKeys)
        {
            if (const auto entry = m_listenerCertificatePolicies.find(listenerKey);
                entry != m_listenerCertificatePolicies.end())
            {
                return entry->second;
            }
            return m_defaultCertificatePolicy;
        }
    }
    rebuildListenerCertificatePolicies();
    const std::shared_lock lock(m_listenerCertificatePoliciesMutex);
    if (const auto entry = m_listenerCertificatePolicies.find(listenerKey);
        entry != m_listenerCertificatePolicies.end())
    {
        return entry->second;
    }
    return m_defaultCertificatePolicy;
}

void Server::setSSLKeys(std::shared_ptr<sptk::SSLKeys> sslKeys)
{
    FastTCPServer::setSSLKeys(std::move(sslKeys));
    rebuildListenerCertificatePolicies();
    // The key set changed: the staple cache may name a certificate that is no longer configured,
    // the fetch plan may have gained or lost a responder, and a settings page save may have
    // enabled automation on a broker that started with none. Refresh now rather than at the next
    // tick; the timer was stopped while nothing was configured, so an already-active broker
    // would otherwise wait for an interval it is no longer counting.
    if (m_revocationReady.load(std::memory_order_acquire))
    {
        scheduleRevocationRefresh(std::chrono::seconds(0));
    }
}

void Server::scheduleRevocationRefresh(const std::chrono::seconds delay)
{
    if (m_isStopped.get())
    {
        return;
    }
    const std::scoped_lock lock(m_revocationTimerMutex);
    if (m_revocationEvent)
    {
        m_revocationTimer.cancel(m_revocationEvent);
        m_revocationEvent.reset();
    }
    const auto when = sptk::DateTime::Now().timePoint() + delay;
    m_revocationEvent = m_revocationTimer.fireAt(when, [this]
    {
        refreshRevocationState();
    });
}

void Server::cancelRevocationRefresh()
{
    const std::scoped_lock lock(m_revocationTimerMutex);
    if (m_revocationEvent)
    {
        m_revocationTimer.cancel(m_revocationEvent);
        m_revocationEvent.reset();
    }
}

/// Read the refresh interval from the settings: absent or 0 means 3600. Called at start and before
/// every refresh pass, so a settings page save is honoured without a restart.
void Server::updateRevocationInterval()
{
    auto seconds = 3600;
    if (const auto settings = getSettings())
    {
        const sptk::ReadLock lock(settings->m_mutex);
        const auto configured = settings->m_connections.m_ssl_keys.m_ocsp_refresh_seconds.asInteger();
        if (configured > 0)
        {
            seconds = configured;
        }
    }
    m_revocationInterval.store(std::chrono::seconds(seconds), std::memory_order_release);
}

/// The interval the refresh cycle runs at, from the configured ssl_keys.ocsp_refresh_seconds.
/// Absent or 0 means 3600: the same default the staple cache TTL reads.
std::chrono::seconds Server::m_ocspCacheValidFor() const
{
    auto seconds = 3600;
    if (const auto settings = getSettings())
    {
        const sptk::ReadLock lock(settings->m_mutex);
        const auto configured = settings->m_connections.m_ssl_keys.m_ocsp_refresh_seconds.asInteger();
        if (configured > 0)
        {
            seconds = configured;
        }
    }
    return std::chrono::seconds(seconds);
}

void Server::configureServerTlsHandshake(const shared_ptr<SSLKeys>& keys, SSLSocket& socket,
                                         const Host& listenerHost, const std::string& listenerPath) const
{
    (void) listenerHost;
    (void) listenerPath;
    // The staple is keyed by the certificate file path: a listener that answers with the global
    // certificate and one that answers with its own both find the response their certificate was
    // fetched for, and a listener that names no responder at all finds nothing here.
    if (keys && !keys->certificateFileName().empty())
    {
        const auto certfile = keys->certificateFileName().string();
        const std::scoped_lock lock(m_ocspStapleMutex);
        if (const auto entry = m_ocspStaples.find(certfile); entry != m_ocspStaples.end())
        {
            socket.provideOCSPStatus(entry->second);
        }
    }
    // A staple forces a private SSL context, which the shared-context floor stamping does not
    // reach: apply the configured floor here too, so a stapled listener speaks no version below it.
    if (const auto version = m_tlsMinVersion.load(std::memory_order_acquire); version != 0)
    {
        socket.setTlsMinVersion(version);
    }
}

void Server::refreshRevocationState()
{
    const auto settings = getSettings();
    if (!settings || m_isStopped.get())
    {
        return;
    }
    // The interval may have changed since the last pass - a settings page save - so it is read
    // again here, before the plan is built and before the rescheduling below reads it.
    updateRevocationInterval();
    const auto interval = m_revocationInterval.load(std::memory_order_acquire);

    // The certificate whose staple is fetched: the global one, or a listener's own.
    struct StaplePlan
    {
        std::string certificatePem;   ///< The certificate's PEM, read once per cycle.
        std::string certificateFile;  ///< Its path: the staple cache key.
        std::string responderUrl;     ///< The responder URL for it.
        std::string caFile;           ///< Additional issuer source when the PEM alone has no chain.
    };
    vector<StaplePlan> staples;
    vector<std::string> crlUrls;

    // The plan: every (certificate file, responder URL) pair the configuration asks to staple,
    // plus every CRL source to fetch. The global ssl_keys and each listener's overrides are the
    // two sources; a listener that sets no override uses the global value. The settings are read
    // under the read lock: a page save writes them under the write lock while this runs on the
    // timer thread. A certificate file that cannot be read is a failed pass, not a crash: the
    // timer callback runs outside any catch, so a plan failure is caught here and retried.
    try
    {
        const sptk::ReadLock lock(settings->m_mutex);
        const auto& globalKeys = settings->m_connections.m_ssl_keys;
        const auto  globalResponder = globalKeys.m_ocsp_responder_url.asString();
        const auto  globalCrlUrl = globalKeys.m_crl_url.asString();

        const auto readCertificatePem = [](const std::string& certificateFile) -> std::string
        {
            ifstream file(certificateFile, std::ios::binary);
            if (!file)
            {
                throw std::runtime_error(certificateFile + ": file not found");
            }
            return std::string(istreambuf_iterator<char>(file), istreambuf_iterator<char>());
        };

        const auto globalCertfile = globalKeys.m_certfile.asString();
        const auto globalCaFile = globalKeys.m_cafile.asString();
        if (!globalResponder.empty() && !globalCertfile.empty())
        {
            staples.push_back({readCertificatePem(globalCertfile), globalCertfile, globalResponder, globalCaFile});
        }
        for (const auto& listener: settings->m_connections.m_listener)
        {
            if (!listener.m_path.asString().empty() || listener.m_port.asInteger() <= 0)
            {
                continue;
            }
            const auto responder = listener.m_ocsp_responder_url.isNull() ? globalResponder
                                                                          : listener.m_ocsp_responder_url.asString();
            if (responder.empty())
            {
                continue;
            }
            const auto certfile = listener.m_certfile.asString();
            const auto effective = certfile.empty() ? globalCertfile : certfile;
            if (effective.empty())
            {
                continue;
            }
            const auto caFile = listener.m_cafile.isNull() ? globalCaFile : listener.m_cafile.asString();
            // The same (certfile, url, CA file) triple is only fetched once: a listener that names
            // the global certificate and the same responder as the global configuration is the
            // same fetch.
            const auto found = std::find_if(staples.begin(), staples.end(),
                                            [&](const StaplePlan& plan)
                                            {
                                                return plan.certificateFile == effective &&
                                                       plan.responderUrl == responder &&
                                                       plan.caFile == caFile;
                                            });
            if (found == staples.end())
            {
                staples.push_back({readCertificatePem(effective), effective, responder, caFile});
            }
        }

        // The CRL sources: the global one plus each listener's override, deduplicated by URL.
        if (!globalCrlUrl.empty())
        {
            crlUrls.push_back(globalCrlUrl);
        }
        for (const auto& listener: settings->m_connections.m_listener)
        {
            const auto crlUrl = listener.m_crl_url.isNull() ? globalCrlUrl : listener.m_crl_url.asString();
            if (crlUrl.empty())
            {
                continue;
            }
            if (std::find(crlUrls.begin(), crlUrls.end(), crlUrl) == crlUrls.end())
            {
                crlUrls.push_back(crlUrl);
            }
        }
    }
    catch (const std::exception& error)
    {
        // The plan could not be built (a certificate file is gone or unreadable). Drop the staple
        // cache - a staple that can no longer be fetched is stapling nothing - and retry early.
        {
            const std::scoped_lock lock(m_ocspStapleMutex);
            m_ocspStaples.clear();
        }
        logMessage(LogSubject::ServerEvents, LogPriority::Warning,
                   std::string("Revocation refresh plan failed: ") + error.what());
        scheduleRevocationRefresh(std::min(interval, std::chrono::seconds(60)));
        return;
    }

    if (staples.empty() && crlUrls.empty())
    {
        // Nothing to refresh any more: the caches are dropped with the plan.
        {
            const std::scoped_lock lock(m_ocspStapleMutex);
            m_ocspStaples.clear();
        }
        {
            const std::scoped_lock lock(m_ocspCrlMutex);
            m_ocspCrls.clear();
        }
        return;
    }

    // Fetch everything the plan names. One failure is logged and the cycle continues: a responder
    // that is down does not stop the CRL from being refreshed, and the next attempt is scheduled
    // early so the failure is retried before the whole interval passes.
    bool failed = false;
    std::unordered_map<std::string, std::string> newStaples;
    for (const auto& plan: staples)
    {
        try
        {
            newStaples[plan.certificateFile] = fetchOcspResponseDer(plan.responderUrl, plan.certificatePem, {},
                                                                    plan.caFile);
        }
        catch (const std::exception& error)
        {
            failed = true;
            logMessage(LogSubject::ServerEvents, LogPriority::Warning,
                       "OCSP staple fetch failed for " + plan.responderUrl + " (" + plan.certificateFile +
                           "): " + error.what());
        }
    }
    // An entry is kept for each planned certificate that answered this pass and dropped otherwise,
    // so a fetch that failed degrades to stapling nothing rather than leaving an expired answer
    // installed. A listener with no responder is removed by the swap in the same way.
    {
        const std::scoped_lock lock(m_ocspStapleMutex);
        m_ocspStaples = std::move(newStaples);
    }

    // A CRL that failed to refresh leaves the previous list for that source in place, still
    // date-checked at CONNECT: an unexpired list keeps working, an expired one refuses. Sources
    // no longer in the plan are dropped.
    std::unordered_map<std::string, std::string> previousCrls;
    {
        const std::scoped_lock lock(m_ocspCrlMutex);
        previousCrls = m_ocspCrls;
    }
    std::unordered_map<std::string, std::string> newCrls;
    for (const auto& crlUrl: crlUrls)
    {
        try
        {
            newCrls[crlUrl] = fetchCrlPem(crlUrl);
        }
        catch (const std::exception& error)
        {
            failed = true;
            if (const auto previous = previousCrls.find(crlUrl); previous != previousCrls.end())
            {
                newCrls[crlUrl] = previous->second;
            }
            logMessage(LogSubject::ServerEvents, LogPriority::Warning,
                       "CRL fetch failed for " + crlUrl + ": " + error.what());
        }
    }
    {
        const std::scoped_lock lock(m_ocspCrlMutex);
        m_ocspCrls = std::move(newCrls);
    }

    scheduleRevocationRefresh(failed ? std::min(interval, std::chrono::seconds(60)) : interval);
}

void Server::registerListenerConnection(const std::string& listenerKey, const int delta)
{
    if (listenerKey.empty())
    {
        // A connection that arrived at no listener - none such can be refused by a per-listener
        // limit, so it is not counted either.
        return;
    }
    const std::scoped_lock lock(m_listenerConnectionsMutex);
    if (delta > 0)
    {
        ++m_listenerConnections[listenerKey];
        return;
    }

    const auto entry = m_listenerConnections.find(listenerKey);
    if (entry != m_listenerConnections.end())
    {
        if (entry->second > 0)
        {
            --entry->second;
        }
        if (entry->second == 0)
        {
            m_listenerConnections.erase(entry);
        }
    }
}

std::size_t Server::listenerConnectionCount(const std::string& listenerKey) const
{
    const std::scoped_lock lock(m_listenerConnectionsMutex);
    const auto             entry = m_listenerConnections.find(listenerKey);
    return entry != m_listenerConnections.end() ? entry->second : 0;
}

ProxyHeader Server::readProxyHeader(const SocketType connectionSocket,
                                    const ProxyProtocol::Version expect) const
{
    if (expect == ProxyProtocol::Version::None)
    {
        throw Exception("A listener that reads no PROXY protocol header cannot have one read.");
    }

    // A header is read off the raw socket before it is wrapped in TLS, so the proxy's bytes are
    // never handed to the handshake. The socket object is detached on every path out of this
    // function: the session attaches the descriptor afterwards, and a destructor that closed it
    // here would close a number the accept path then closes a second time.
    TCPSocket socket;
    socket.attach(connectionSocket, false);

    ProxyHeader header;
    try
    {
        // The protocol recommends a receiver allow at least 3 seconds for a header to arrive: a
        // slow path or a distant proxy must not hang the accept loop, but a healthy client is not
        // rushed. The wait is for the whole header, so a trickling client cannot extend it.
        ProxyProtocol::read(socket, header, expect, std::chrono::milliseconds(3000));
    }
    catch (...)
    {
        socket.detach();
        throw;
    }
    socket.detach();
    return header;
}

bool Server::allowConnection(sockaddr_in* peer, const sptk::Host& listenerHost,
                             const SocketType connectionSocket, const std::string& listenerPath)
{
    if (!peer)
    {
        return false;
    }

    // A Unix-domain listener has no host and no port: its path is its identity, and a per-listener
    // policy is looked up by the key built from that path instead.
    const auto listenerKey = listenerPath.empty() ? tcpListenerKey(listenerHost.port())
                                                  : unixListenerKey(listenerPath);

    if (!listenerPath.empty())
    {
        // The peer has no address to log, and the socket file's owner and mode are what admitted it;
        // the peer's own uid, gid and pid are the identity the kernel checked. Logged for the
        // operator, not used for authorization - see unixPeerIdentity().
        const auto identity = unixPeerIdentity(connectionSocket);
        logMessage(LogSubject::ServerConnections, LogPriority::Debug,
                   format("Unix-domain listener {}: connection from {}.", listenerPath,
                          identity.empty() ? "a peer whose credentials are unavailable" : identity));
    }

    // A PROXY header is read here, on the raw accepted socket, before anything else looks at the
    // connection: the allow list below must see the client's real address, not the proxy's, and a
    // listener that expects a header must never let an MQTT or TLS handshake start over the header
    // bytes. A header that cannot be read refuses the connection right here. A Unix-domain listener
    // has no entry: the PROXY protocol is refused for it by Settings, because a header carries an
    // Internet address and a Unix socket has none.
    std::optional<ProxyHeader> proxy;
    if (m_listenerProxyProtocolCount.load(std::memory_order_relaxed) != 0)
    {
        std::shared_lock lock(m_listenerProxyProtocolsMutex);
        const auto       iterator = m_listenerProxyProtocols.find(listenerKey);
        const ProxyProtocol::Version version = iterator != m_listenerProxyProtocols.end()
                                               ? iterator->second
                                               : ProxyProtocol::Version::None;
        if (version != ProxyProtocol::Version::None)
        {
            try
            {
                proxy = readProxyHeader(connectionSocket, version);
            }
            catch (const Exception& e)
            {
                logMessage(LogSubject::ServerConnections, LogPriority::Error,
                           std::string("A PROXY protocol header was refused: ") + e.what() +
                           ". The connection was closed.");
                return false;
            }
        }
    }

    if (proxy && !proxy->useLocalAddresses())
    {
        // The proxy advertised a client. The address replaces the socket's own in peer itself,
        // which is the copy the caller owns: the allow list below, the log lines and the session
        // built later read it from there. v2 LOCAL and UNKNOWN keep the socket's own peer: the
        // proxy says it knows nothing about the client, and its own address is the only one there
        // is.
        const auto address = proxy->sourceIPv4();
        if (!address)
        {
            // The advertised client is not IPv4. A sockaddr_in cannot carry it, and the allow list
            // cannot judge it, so the connection is refused rather than admitted under the proxy's
            // address as though it were the client's.
            logMessage(LogSubject::ServerConnections, LogPriority::Error,
                       std::string("A PROXY protocol header advertised '") +
                       proxy->sourceAddress() + "', which is not an IPv4 address; this listener "
                       "is IPv4 only, so the connection was refused.");
            return false;
        }

        const auto [proxyAddress, proxyPort] = ServerConnection::parseAddress(peer);
        *peer = sockaddr_in {};
        peer->sin_family = AF_INET;
        peer->sin_addr.s_addr = *address;
        peer->sin_port = htons(proxy->sourcePort());

        logMessage(LogSubject::ServerConnections, LogPriority::Debug,
                   [proxyAddress, proxyPort, clientAddress = proxy->sourceAddress(),
                    clientPort = proxy->sourcePort()]
                   {
                       return format("PROXY protocol: connection from {}:{} claims client {}:{}.",
                                     proxyAddress, proxyPort, clientAddress, clientPort);
                   });
    }

    bool allowed = true;
    if (m_listenerWhitelistCount.load(std::memory_order_relaxed) != 0)
    {
        std::shared_lock lock(m_listenerWhitelistsMutex);
        const auto       iterator = m_listenerWhitelists.find(listenerKey);
        // No allow list for this listener: anyone may connect. Peer is the client's own address by
        // now on a listener behind a proxy, and the socket's otherwise: the list judges the device
        // whose connection it is, not the proxy that relayed it. A Unix-domain listener has an
        // empty list - who may connect there is decided by the permissions on the socket file.
        allowed = iterator == m_listenerWhitelists.end() || iterator->second.allows(peer->sin_addr.s_addr);
    }
    return allowed;
}

Server::~Server()
{
    try
    {
        stopServer();
    }
    catch (const Exception& e)
    {
        logMessage(LogSubject::ServerEvents, LogPriority::Error,
                   std::string("Server::stopServer() failed: ") + e.what() + ".");
    }
    // Join before member destruction: callbacks can refer to the subscription manager,
    // which would otherwise be destroyed before the journal member.
    if (m_reliableMessageStore) m_reliableMessageStore->shutdown();
}

void Server::clearStoredState()
{
    if (m_storage)
    {
        m_storage->clearNodeState();
    }
}

void Server::stopServer()
{
    if (!m_isStopped)
    {
        m_isStopped = true;

        // First: a running bridge thread publishes its connection state through this server's
        // subscription manager, and stopServer() used to leave bridges running. In the destructor
        // the subscription manager (declared after m_bridges) is then destroyed while the bridge
        // threads are still alive, and a bridge reporting its state crashed the process.
        stopBridges();

        // The session timer is not released here: getTimer() already refuses once m_isStopped
        // is set, and destroying the timer while session threads are still releasing their own
        // event handles is a data race (TimerEvents::clear() against a shared_ptr<TimerEvent>
        // release). It is destroyed with the server, after those threads have stopped.

        // While the links are up: what this node's members took from shared subscriptions and have
        // not acknowledged goes to the members on other nodes - stopping, this node delivers it to
        // nobody. A clean session's messages only: a persistent session's stay in its queue, which the
        // cluster hands to another node with it. The links' own queues carry deliveries this node
        // took for members on the other nodes and has not handed over yet: a link that closes in
        // the shutdown takes them with it, and the peer's disconnect takes what is left of them
        // only to find no link to send on, so they are taken out here with the rest.
        if (const auto cluster = m_cluster.load(); cluster && cluster->hasNodes())
        {
            vector<pair<weak_ptr<Subscription>, SMessage>> unacknowledged;
            getClientSessionManager()->forEach([&unacknowledged](const SClientSession& session)
            {
                if (session->isClusterLink())
                {
                    auto messages = session->takeUnacknowledgedShared();
                    unacknowledged.insert(unacknowledged.end(), messages.begin(), messages.end());
                }
                else if (session->isCleanSession())
                {
                    auto messages = session->unacknowledgedShared();
                    unacknowledged.insert(unacknowledged.end(), messages.begin(), messages.end());
                }
            });
            if (!unacknowledged.empty())
            {
                logMessage(LogSubject::ClusterEvents, LogPriority::Info,
                           format("Stopping: {} shared message(s) not yet delivered go to other nodes.",
                                  unacknowledged.size()));
            }
            if (!unacknowledged.empty())
            {
                getSubscriptionManager()->handOffSharedToOtherNodes(unacknowledged);
                // The links send what was queued for them before they close: for as long as the
                // other nodes keep acknowledging, up to a limit, and a second more without. A fixed
                // second was not always enough - acknowledgements that came at the pace of a slow
                // member still being served here took 2.4 s for 49 messages, and the rest were lost.
                const auto unsent = [this]
                {
                    size_t queued = 0;
                    getClientSessionManager()->forEach([&queued](const SClientSession& session)
                    {
                        if (const auto queue = session->isClusterLink() ? session->getInflightQueue() : nullptr)
                        {
                            queued += queue->size();
                        }
                    });
                    return queued;
                };
                constexpr auto patience = 1s;
                constexpr auto limit = 10s;
                const auto     started = chrono::steady_clock::now();
                auto           lastProgress = started;
                auto           left = unsent();
                while (left > 0 && chrono::steady_clock::now() - lastProgress < patience && chrono::steady_clock::now() - started < limit)
                {
                    this_thread::sleep_for(50ms);
                    if (const auto now = unsent(); now < left)
                    {
                        left = now;
                        lastProgress = chrono::steady_clock::now();
                    }
                }
                if (left > 0)
                {
                    logMessage(LogSubject::ClusterEvents, LogPriority::Warning,
                               format("Stopping: {} shared message(s) handed to other nodes were not acknowledged in time.", left));
                }
            }
        }

        // First, while delivery still runs: the links to the other nodes bring in messages until
        // they are closed, and one arriving after delivery has stopped crashed the server.
        m_cluster.load()->stop();

        m_messageDeliveryThreads.terminateThreads();

        m_clientSessionThreads.stop();

        // The revocation refresh timer is one-shot and self-rescheduling: stop it before the
        // listeners close, so no fetch fires into a server that is going away.
        cancelRevocationRefresh();

        stopIpv6Listeners();
        FastTCPServer::stop();

        // No new receive/authentication work can submit records after this fence. Complete
        // durable callbacks while sessions, subscriptions and extension handlers still exist.
        stopConnectCompletions();
        if (m_reliableMessageStore)
        {
            m_reliableMessageStore->drain();
            const auto stats = m_reliableMessageStore->statistics();
            logMessage(LogSubject::ServerEvents, LogPriority::Info,
                       format("Reliable message store: {} transactions in {} durable batches (largest {}).",
                              stats.transactions, stats.batches, stats.largestBatch));
            logMessage(LogSubject::ServerEvents, LogPriority::Info,
                       format("Reliable data profile: {} requests / {} batches; ms serialize={} eval={} fence={} install={} complete={} recycle={}.",
                              stats.profiledRequests, stats.profiledBatches, stats.phaseNs[0] / 1000000,
                              stats.phaseNs[1] / 1000000, stats.phaseNs[2] / 1000000, stats.phaseNs[3] / 1000000,
                              stats.phaseNs[4] / 1000000, stats.phaseNs[5] / 1000000));
        }

        // After the listeners, so nothing is still raising events into a host that is unloading
        // the libraries the handlers live in.
        m_extensions.stop();

        // Records still waiting out the write-behind delay go to Redis while it is connected.
        MessageDelivery::flushPendingWrites();

        if (m_storage)
        {
            m_storage->disconnect();
        }

        closeConnections();

        clear();

        {
            const scoped_lock lock(m_connectTimeoutsMutex);
            for (auto* session = m_connectTimeoutsHead; session;)
            {
                auto* next = session->m_connectTimeoutNext;
                session->m_connectTimeoutPrev = nullptr;
                session->m_connectTimeoutNext = nullptr;
                session->m_connectTimeoutWatched = false;
                session = next;
            }
            m_connectTimeoutsHead = nullptr;
            m_connectTimeoutsTail = nullptr;
            if (m_connectTimeoutEvent)
            {
                m_connectTimeoutTimer.cancel(m_connectTimeoutEvent);
                m_connectTimeoutEvent.reset();
            }
            m_connectTimeoutScheduled = {};
        }

        if (m_reliableMessageStore) m_reliableMessageStore->drain();

        if (m_systemStatistics)
        {
            m_systemStatistics.reset();
        }

        logMessage(LogSubject::ServerEvents, LogPriority::Info,
                   []
                   {
                       return "Server stopped.";
                   });

        scoped_lock lock(m_instancesMutex);
        m_instancesSet.erase(this);
    }
}

bool Server::isStopped(const milliseconds timeout)
{
    return m_isStopped.wait_for(true, timeout);
}

void Server::tuneSocket(const STCPSocket& socket)
{
    // The base class's version, with the Nagle decision made by the configuration rather than
    // always made the same way. Both calls are best-effort for the same reason: a socket that
    // refuses an option still serves, and refusing the connection over it would be worse.
    // A Unix-domain socket has no TCP options at all, so asking costs a failed syscall per
    // connection and says nothing.
    if (m_setTcpNoDelay.load(std::memory_order_relaxed) && !socket->isUnix())
    {
        try
        {
            socket->setOption(IPPROTO_TCP, TCP_NODELAY, 1);
        }
        catch (const Exception&)
        {
        }
    }
    socket->blockingMode(false);
}

shared_ptr<ServerConnection> Server::createConnection(const ServerConnection::Type connectionType, const SocketType connectionSocket, const sockaddr_in* peer)
{
    return createConnectionWithListenerKey(connectionType, connectionSocket, peer, std::string());
}

shared_ptr<ServerConnection> Server::createConnection(const ServerConnection::Type connectionType, const SocketType connectionSocket,
                                                      const sockaddr_in* peer, const Host& listenerHost,
                                                      const std::string& listenerPath)
{
    const auto listenerKey = !listenerPath.empty()
                                 ? unixListenerKey(listenerPath)
                                 : (listenerHost.port() != 0 ? tcpListenerKey(listenerHost.port()) : std::string());
    return createConnectionWithListenerKey(connectionType, connectionSocket, peer, listenerKey);
}

shared_ptr<ServerConnection> Server::createConnectionWithListenerKey(const ServerConnection::Type connectionType,
                                                                     const SocketType connectionSocket, const sockaddr_in* peer,
                                                                     const std::string& listenerKey)
{
    try
    {
        // The peer is what the accept path decided the connection's address is: the socket's own,
        // or the client a PROXY header advertised, already in place when allowConnection() saw it.
        logMessage(LogSubject::ServerConnections, LogPriority::Debug,
                   [peer]
                   {
                       auto [address, port] = ServerConnection::parseAddress(peer);
                       return format("Connection from {}:{}.", address, port);
                   });

        // A TLS handshake is about to run in createConnectionSocket(); the floor has to be on the
        // context before it does. For a plain connection this is an atomic read and nothing more.
        if (ServerConnection::isEncrypted(connectionType))
        {
            enforceTlsFloor();
        }

        // The key set this connection answers with: the listener's own when the accepted listener was
        // configured for one, the global set otherwise. The global set is the null the SPTK
        // two-argument overload reads as getSSLKeys(); passing it to the three-argument one would
        // be read as "no keys at all" and refused.
        const auto keys = ServerConnection::isEncrypted(connectionType) ? listenerKeysFor(listenerKey) : nullptr;
        const STCPSocket socket = keys
                                      ? createConnectionSocket(connectionType, connectionSocket, keys)
                                      : createConnectionSocket(connectionType, connectionSocket);
        return finishConnection(connectionType, socket, peer, listenerKey);
    }
    catch (const Exception& exception)
    {
        logMessage(LogSubject::ServerConnections, LogPriority::Error,
                   [&exception]
                   {
                       return std::string(exception.what()) + ".";
                   });

        // The socket is not closed here: createConnectionSocket() closes it when it fails, and
        // after that the socket objects own it. Closing it here as well was a second close - on
        // Linux of a number another connection may have been given since, and on Windows a CRT
        // _close() of a socket, which ended the process at the first refused TLS handshake.
    }

    return nullptr;
}

std::shared_ptr<sptk::SSLKeys> Server::sslKeysForListener(const sptk::Host& listenerHost, const std::string& listenerPath)
{
    enforceTlsFloor();
    const auto listenerKey = listenerPath.empty()
                                 ? tcpListenerKey(listenerHost.port())
                                 : unixListenerKey(listenerPath);
    if (const auto keys = listenerKeysFor(listenerKey))
    {
        return keys;
    }
    return getSSLKeys();
}

std::shared_ptr<ServerConnection> Server::finishConnection(const ServerConnection::Type connectionType,
                                                           const STCPSocket& socket, const sockaddr_in* peer,
                                                           const std::string& listenerKey)
{
    tuneSocket(socket);

    auto connection = std::make_shared<ServerConnectionExt>(connectionType, peer);
    connection->setListenerKey(listenerKey);
    connection->setSocket(socket);

    const auto newSession = ClientSession::factory(this, {}, {}, ServerConnection::isEncrypted(connectionType));
    newSession->setConnection(connection, *getGenericProtocols());

    newSession->closeSessionIfNoConnectMessageAfter(m_waitForConnectMessageTimeout);

    const auto receiveThread = newSession->clientSessionReceiveThread();
    connection->setReceiveThread(receiveThread);
    if (!receiveThread || !receiveThread->watchConnection(connection))
    {
        newSession->clearConnection();
        connection->setClientSession(nullptr);
        return nullptr;
    }

    // Returning nullptr tells FastTCPServer's buildConnection() that createConnection() has
    // taken ownership of the accepted socket: this connection is owned by the receive worker's
    // pool, not by FastTCPServer's single reactor or its m_connections map.
    return nullptr;
}

void Server::closeConnections()
{
    FastTCPServer::closeAllConnections();
    m_clientSessionThreads.closeAllConnections();

    m_storage->disconnect();
    getClientSessionManager()->clear();

    stopIpv6Listeners();
    FastTCPServer::stop();
}

void Server::detachSession(const string& clientId)
{
    if (const auto clientSession = getClientSessionManager()->find(clientId))
    {
        clientSession->unsubscribeAll();
        closeSession(clientSession, false);
    }
}

void Server::pauseMqtt()
{
    m_mqttPaused.store(true, std::memory_order_release);
    vector<SClientSession> clients;
    getClientSessionManager()->forEach([&clients](const SClientSession& session)
    {
        if (!session->isClusterSession() && session->getConnection())
        {
            clients.push_back(session);
        }
    });
    for (const auto& session: clients)
    {
        session->disconnectForPause(ReasonCode::ServerUnavailable);
    }
    // Quiesce: wait for client sockets/workers to settle and flush pending session writes before
    // the caller takes a snapshot or rewrites storage.
    for (int attempt = 0; attempt < 200; ++attempt)
    {
        bool connected = false;
        getClientSessionManager()->forEach([&connected](const SClientSession& session)
        {
            if (!session->isClusterSession() && session->isConnected())
            {
                connected = true;
            }
        });
        if (!connected)
        {
            break;
        }
        this_thread::sleep_for(chrono::milliseconds(25));
    }
    MessageDelivery::flushPendingWrites();
    if (m_redisStorage && !m_redisStorage->waitForWrites(chrono::seconds(30)))
    {
        throw Exception("Redis did not finish pending writes before the maintenance pause.");
    }
    if (const auto cluster = m_cluster.load())
    {
        cluster->flushRetained(chrono::seconds(30));
    }
}

void Server::resumeMqtt()
{
    m_mqttPaused.store(false, std::memory_order_release);
}

void Server::closeSession(const string& clientId, const bool takeOver)
{
    if (const auto clientSession = getClientSessionManager()->find(clientId))
    {
        closeSession(clientSession, takeOver);
    }
}

void Server::closeSession(const SClientSession&                  clientSession, const bool takeOver,
                          const shared_ptr<ServerConnectionExt>& closingConnection)
{
    if (closingConnection && clientSession->getConnection() != closingConnection)
    {
        // Overtaken: the connection whose failure brought us here is not the one the session is
        // serving any more, so nothing below is about this session. Unwatching or closing here
        // would act on the replacement - the socket the reconnect is using - and the client would
        // be left holding a connection the broker never reads again, its CONNECT unanswered.
        //
        // Asking the session which connection to close cannot catch this: by the time the question
        // is put, the takeover has already answered it with the replacement. Only the caller knows
        // which connection the event was for.
        if (closingConnection->claimForClose())
        {
            closeConnection(closingConnection);
        }
        return;
    }

    if (clientSession->isClusterSession() && clientSession->isConnected())
    {
        logMessage(LogSubject::ClusterConnections, LogPriority::Info,
                   format("Link {} from node '{}' closed{}.", clientSession->getClientId(), clientSession->bridgeOrigin(),
                          takeOver ? ": the node opened it again" : ""));
    }

    if (clientSession->isConnected())
    {
        // The connection this close is about, for callers that had no particular one in mind.
        // Nothing holds a lock across the steps below, so a reconnect can hand the session a
        // different connection between them, and ClientSession::closeSession() compares against
        // this one before dropping anything.
        const auto connection = closingConnection ? closingConnection : clientSession->getConnection();

        // One thread takes this connection down, and the rest leave it alone. Two closes for the
        // same connection arrive routinely - the reactor sees the hangup, a worker sees its write
        // fail - and the steps below are not atomic between calls: the second would reach
        // unwatchConnection() while the first was already closing the descriptor. See
        // ServerConnectionExt::claimForClose() for what that costs.
        if (connection && !connection->claimForClose())
        {
            return;
        }

        // Named, not asked for again. unwatchSession() would take the session's connection as it
        // stands at this instant, and a takeover between the check above and here would make that
        // the replacement - leaving the reconnect's socket out of the reactor, so the SUBSCRIBE
        // that follows its CONNECT is never read and never answered.
        if (connection)
        {
            unwatchConnection(connection);
        }

        // The connection check lives inside closeSession(), under the session's own lock, so that
        // an overtaken close cannot drop the replacement's socket. The check above is the same one,
        // made earlier and without that lock, and a takeover can land between the two - so this is
        // the answer that counts.
        //
        // The teardown below used to run either way. When the close had been overtaken it then
        // took a live session out of the manager: the broker had answered a CONNECT and forgotten
        // the client in the same breath, so the client believed itself connected and its SUBSCRIBE
        // was never answered. That is the shape a bridge shows when it reconnects and then carries
        // nothing at all.
        if (takeOver)
        {
            clientSession->noteDisconnect(ClientSession::DisconnectInitiator::SessionTakenOver, ReasonCode::Success);
        }
        const auto closed = clientSession->closeSession(connection);

        const auto& clientId = clientSession->getClientId();

        if (closed && clientSession->isCleanSession())
        {
            if (!takeOver)
            {
                getClientSessionManager()->remove(clientSession);
            }
            // A clean CONNECT may take over an in-memory persistent session. Removing its
            // persisted record here also covers that path, which does not load a new session.
            clientSession->unpersist();
            clientSession->clearProtocol();
            clientSession->clearSession();
            // The claim script wrote session_<id>_owner on CONNECT; a clean session that is
            // gone has nothing left to own, and nothing else removes the marker. Only this
            // node's own marker goes - see Coordinator::releaseSessionOwnership().
            m_cluster.load()->releaseSessionOwnership(clientId);
        }

        logMessage(LogSubject::ServerConnections, LogPriority::Debug,
                   [&clientId]
                   {
                       return clientId + " disconnected.";
                   });
    }
}

SClientSession Server::initializeNewClientSession(const SClientSession& clientSession, const SConnectMessage& connectMessage, bool& loadedPersistentData) const
{
    clientSession->setHangup(false);
    clientSession->clearSession(connectMessage);
    loadedPersistentData = clientSession->load();

    {
        const std::scoped_lock lock(m_mutex);
        getClientSessionManager()->add(clientSession);
    }
    // Only ordinary clients are announced. A cluster session is the link between two nodes, and
    // every node names its own end the same way, so announcing one asks the other nodes to tear
    // down their own links. The receiver used to guess this from the client id starting with
    // "node", which both missed the SubscriptionClient's id of "cluster" and exempted any real
    // client whose id happened to begin with those four letters.
    if (!clientSession->isClusterSession())
    {
        m_cluster.load()->notifyAllNodes(cluster::Command::DisconnectClient, clientSession->getClientId());
    }

    return clientSession;
}

SClientSession Server::takeOverExistingClientSession(const SClientSession& newSession, const SClientSession& existingSession) const
{
    const std::scoped_lock lock(m_mutex);

    // Authentication may have finished after this peer disconnected. Take one
    // owning snapshot: a second getConnection() can already return nullptr.
    const auto connection = newSession->getConnection();
    if (!connection)
    {
        return {};
    }
    const auto socket = connection->getSocket();
    if (!socket || !socket->active())
    {
        return {};
    }

    existingSession->setHangup(false);
    existingSession->setConnection(connection, *getGenericProtocols());
    newSession->clearConnection();

    // The connection is read by the surviving session's receive worker, not the worker of the
    // discarded newSession. Move the socket registration to that pool.
    if (const auto targetWorker = existingSession->clientSessionReceiveThread())
    {
        const auto currentWorker = connection->getReceiveThread().lock();
        if (currentWorker != targetWorker)
        {
            if (currentWorker)
            {
                currentWorker->unwatchConnection(connection);
            }
            connection->setReceiveThread(targetWorker);
            if (!targetWorker->watchConnection(connection))
            {
                return {};
            }
        }
    }

    // The CONNECT this connection carried has been processed, and the session that takes the
    // socket over has to know it. A session restored at startup has never seen one in this
    // process, so without this flag every packet the client sends next - the PUBACK for a
    // message restored from Redis, a SUBSCRIBE, the DISCONNECT - was discarded as arriving
    // before CONNECT. The acknowledged message then stayed in Redis and was delivered again
    // after the next restart.
    existingSession->setConnectMessageReceived(newSession->connectMessageReceived());

    return existingSession;
}

namespace {

/**
 * @brief Everything the CONNACK tells a client about this server, built in one place.
 *
 * One place, because there used to be two: these values, and then a loop that copied the client's
 * own CONNECT properties over the top of them. Every one of these fields describes the server -
 * how many unacknowledged publications it will take, how large a packet it will accept, how high a
 * topic alias it understands - so a value that came from the client is never the right answer.
 */
void fillConnectAckProperties(MessageProperties& properties, const Settings& settings)
{
    using enum Property;

    properties.setProperty(ReceiveMaximum, settings.m_queue_limits.m_max_inflight_messages.asInteger());
    properties.setProperty(MaximumPacketSize, settings.m_server_limits.m_max_packet_size.asInteger());
    properties.setProperty(TopicAliasMaximum, settings.m_server_limits.m_max_topic_alias.asInteger());
    // Retain is on the wire exactly when the server stores retained messages: with the switch off a
    // PUBLISH carrying the retain bit closes the session, so saying "available" would be a lie.
    properties.setProperty(RetainAvailable, settings.m_server_limits.m_retain_available.asBool() ? 1 : 0);
    properties.setProperty(WildcardSubscriptionAvailable, 1);
    properties.setProperty(SubscriptionIdentifierAvailable, 1);

    // A durable broker keeps every QoS 1 publication until its subscriber acknowledges it, so the
    // client's acknowledgement batch is a flow-control window here, not a syscall optimisation.
    // Told here, at CONNECT, because this is the only point where the broker and the client agree
    // on anything: the client cannot see what storage the messages are going into.
    if (settings.m_persistence.m_enabled.asBool())
    {
        properties.setUserProperty(ConnectAckMessage::PersistenceProperty, "durable");
    }
}

/**
 * @brief A client id for a client that sent none: the listener's prefix plus 16 hex characters.
 *
 * The suffix comes from OpenSSL's CSPRNG in thread-local batches: a single RAND_bytes call fills
 * 256 bytes once per 32 generated ids, so a connection does not pay for a CSPRNG call (or a
 * random_device read) of its own. The eight bytes are formatted directly into the reserved id.
 * 8 random bytes rendered as 16 hex characters keep the generated id short enough to be a client
 * id and unlikely to collide.
 */
std::string generateClientId(const std::string& prefix)
{
    struct SBatch
    {
        std::array<uint8_t, 256> bytes {};
        size_t                   offset = 256;
    };
    static thread_local SBatch batch;
    if (batch.offset + 8 > batch.bytes.size())
    {
        if (RAND_bytes(batch.bytes.data(), static_cast<int>(batch.bytes.size())) != 1)
        {
            throw Exception("Can't generate an automatic client id: OpenSSL has no entropy");
        }
        batch.offset = 0;
    }
    const uint8_t* bytes = batch.bytes.data() + batch.offset;
    batch.offset += 8;
    std::string id;
    id.reserve(prefix.size() + 16);
    id += prefix;
    format_to(std::back_inserter(id), "{:02x}{:02x}{:02x}{:02x}{:02x}{:02x}{:02x}{:02x}",
        bytes[0], bytes[1], bytes[2], bytes[3], bytes[4], bytes[5], bytes[6], bytes[7]);
    return id;
}

} // namespace

Buffer Server::sendConnectAckMessage(const SConnectMessage& connectMessage, ReasonCode reasonCode, const SClientSession& existingClientSession, const SClientSession& clientSession)
{
    // A CONNACK is small and only the thread completing this CONNECT touches this buffer. Keeping
    // one per completion worker avoids a 256-byte allocation for every connection while preserving
    // the buffer's lifetime through the synchronous socket write below.
    static thread_local Buffer messageBuffer(256);
    messageBuffer.bytes(0);

    const auto& protocol = clientSession->protocol();
    const auto& messageWriter = protocol.messageWriter();

    // A new connection starts with no outbound topic aliases until its CONNECT properties and the
    // listener's limit say which aliases the client accepts. The mapping is per network connection
    // and must not survive into the next one.
    if (clientSession)
    {
        clientSession->setBrokerTopicAliasMaximum(0);
    }

    SMessageProperties ackProperties;
    if (reasonCode == ReasonCode::Success && protocol.version() == ProtocolVersion::MqttV5)
    {
        // One properties block per worker thread, cleared before every use: the CONNACK is
        // encoded into the message buffer before the next connection on this thread can touch it,
        // and a thread-local instance never shares a block between two clients.
        static thread_local auto connectAckPropertiesBuffer = make_shared<MessageProperties>();
        connectAckPropertiesBuffer->clear();
        fillConnectAckProperties(*connectAckPropertiesBuffer, *getSettings());
        ackProperties = connectAckPropertiesBuffer;

        // The broker generated this client's id because it sent an empty one with Clean Start=1.
        // MQTT 5 requires the assigned name back in the CONNACK so the client knows what to use on
        // its next connect; the marker tells a generated id from one the client supplied itself.
        if (connectMessage->getParameters()->m_clientIdAssigned)
        {
            ackProperties->setProperty(Property::AssignedClientIdentifier, connectMessage->getClientId());
        }

        handleMqtt5ConnectProperties(clientSession, connectMessage, reasonCode);

        // The server's ceiling on the keep alive, MQTT 5 only (section 3.2.2.3.4): a client that
        // asked for more is told the value the broker will enforce, and the session is stored with
        // it. Said after the other properties, so the order stays compatible with the tests that
        // read the block. The value is what the session ended up keeping, so the client is told
        // the truth whatever the cap decided.
        const auto maxKeepAlive = static_cast<uint16_t>(getSettings()->m_server_limits.m_max_keepalive.asInteger());
        if (maxKeepAlive > 0)
        {
            const auto requestedKeepAlive = connectMessage->getParameters()->m_keepAliveSec;
            const auto effectiveKeepAlive = clientSession->getKeepAliveSeconds();
            // A requested 0 is MQTT's "no keep alive", which the ceiling overrides: the client
            // cannot know that without the property, so it is announced there too. Announcing
            // only when the cap is below the request would leave that client believing it owes
            // no traffic while the broker closes it at 1.5 x the cap.
            if (effectiveKeepAlive > 0 &&
                (requestedKeepAlive == 0 || effectiveKeepAlive < requestedKeepAlive))
            {
                ackProperties->setProperty(Property::ServerKeepAlive, effectiveKeepAlive);
            }
        }

        const auto connectProperties = connectMessage->getProperties();
        Latency::SNAP_LATENCY(connectProperties, LatencyPhase::ServerWireOut);
        Latency::COPY_LATENCY(connectProperties, ackProperties);
    }

    messageWriter->appendConnectAckToBuffer(messageBuffer, ackProperties, reasonCode, existingClientSession != nullptr);
    if (auto* trace = traceManager(); trace && trace->tracing())
    {
        trace->recordSimple(TraceDirection::Outbound, connectMessage->getClientId(), Message::Type::ConnectAck,
                            "reason=" + xmq::toString(reasonCode) +
                                " session_present=" + (existingClientSession != nullptr ? "1" : "0"));
    }
    // The client may already be gone (e.g. concurrent disconnect cleared the socket) by the time
    // the CONNACK is ready to go out.
    if (const auto& socket = clientSession->getSocket())
    {
        // On a WebSocket listener the CONNACK travels inside a frame. It is written here rather
        // than queued because the CONNACK has to precede everything the client subscribes to, and
        // the session is not yet being read for publishes.
        const auto connection = clientSession->getConnection();
        const auto webSocket = connection ? connection->getWebSocket() : nullptr;

        // Bound the write by a deadline so a client that stops reading cannot park this thread
        // forever. The CONNACK is small (a few dozen bytes); five seconds is generous.
        constexpr auto writeDeadline = std::chrono::seconds(5);
        socket->setWriteDeadline(std::chrono::steady_clock::now() + writeDeadline);

        try
        {
            if (webSocket)
            {
                Buffer wire;
                webSocket->send(messageBuffer.data(), messageBuffer.bytes(), wire);
                if (!wire.empty())
                {
                    socket->write(wire);
                }
            }
            else
            {
                socket->write(messageBuffer);
            }
        }
        catch (const TimeoutException& e)
        {
            // The client's receive window is full and stayed that way for the whole deadline.
            // Log the reason and close; the connect-completion thread is freed.
            const auto& clientId = connectMessage->getParameters()->getClientId();
            logMessage(LogSubject::Connect, LogPriority::Warning,
                       [&clientId]
                       {
                           return format("Client '{}': CONNACK write timeout, closing connection.", clientId);
                       });
            socket->setWriteDeadline(std::nullopt);
            closeSession(clientSession);
            // Return an empty buffer to signal the write failed; the caller will not use it.
            return Buffer();
        }

        socket->setWriteDeadline(std::nullopt);
    }
    return messageBuffer;
}

ReasonCode Server::handleConnectMessage(const SClientSession& newClientSession, const SConnectMessage& connectMessage)
{
    logMessage(LogSubject::Connect, LogPriority::Debug,
               [&connectMessage]
               {
                   return "Received: " + connectMessage->toString() + ".";
               });

    // The socket was tuned when it was accepted: tuneSocket() set TCP_NODELAY according to
    // server_limits.set_tcp_nodelay and switched it to non-blocking. Setting either again here
    // was two syscalls per connection that changed nothing, and a second place for the Nagle
    // decision that could disagree with the first.
    const auto socket = newClientSession->getSocket();

    if (newClientSession->connectMessageReceived())
    {
        // If the Connect message was already received, terminate the connection
        closeSession(newClientSession);
        return ReasonCode::ProtocolError;
    }

    newClientSession->setConnectMessageReceived(true);

    auto reasonCode = connectMessage->getReasonCode();

    const auto& connectMessageParameters = connectMessage->getParameters();
    const auto  protocolVersion = connectMessageParameters->m_protocolVersion;
    if (newClientSession->protocol().version() != protocolVersion)
    {
        const auto& newProtocol = getGenericProtocols()->getProtocol(protocolVersion);
        newClientSession->setProtocol(newProtocol);
    }

    // A policy refusal must never fall through to another authenticator or take over a session.
    // The policy fields (cafile, crlfile, identity_field, verify_depth) are resolved from the
    // connecting listener's configuration when it names a certfile/keyfile pair, and from the
    // global ssl_keys otherwise. The TLS material itself is resolved by the accept path and passed
    // to createConnectionSocket(), not here.
    std::string listenerKey;
    if (const auto connection = newClientSession->getConnection())
    {
        listenerKey = connection->listenerKey();
    }
    const auto keys = resolveListenerCertificatePolicy(listenerKey);
    if (reasonCode == ReasonCode::Success && keys && keys->requiresIdentityVerification())
    {
        newClientSession->setAuthenticationPending(true);
        // Reading trust files, talking to a responder and verifying signatures must not stall a
        // receive worker, so the whole check runs on the completion worker.
        runConnectCompletion([this, newClientSession, connectMessage, socket, keys, listenerKey]
        {
            try
            {
                const auto tls = dynamic_pointer_cast<SSLSocket>(socket);
                const auto chainPem = tls ? std::string(tls->peerCertificateChainPem()) : std::string{};
                // The fetched CRL comes from the refresh cycle's cache when the cycle has already
                // fetched this source; a source the cycle has not seen yet is fetched here, once,
                // on this worker. Either way it is an addition to the trust store the configured
                // crlfile feeds, never a replacement for it.
                std::string fetchedCrlPem;
                if (!keys->crlUrl.empty())
                {
                    {
                        const std::scoped_lock lock(m_ocspCrlMutex);
                        if (const auto entry = m_ocspCrls.find(keys->crlUrl); entry != m_ocspCrls.end())
                        {
                            fetchedCrlPem = entry->second;
                        }
                    }
                    if (fetchedCrlPem.empty())
                    {
                        fetchedCrlPem = fetchCrlPem(keys->crlUrl);
                    }
                }
                verifyCertificateIdentity(chainPem, keys->keys.m_cafile.asString(), keys->crlFile,
                                          keys->identityField, connectMessage->getUsername(),
                                          keys->keys.m_verify_depth.asInteger(), fetchedCrlPem);
                // The per-connection OCSP check decides on the certificate itself: the responder
                // must answer, and anything but a GOOD answer is a refusal. The refusal names the
                // responder and the problem on one line.
                if (!keys->ocspUrl.empty())
                {
                    try
                    {
                        checkCertificateOcsp(keys->ocspUrl, chainPem, keys->keys.m_cafile.asString(),
                                             m_ocspCacheValidFor());
                    }
                    catch (const std::exception& error)
                    {
                        const std::string detail = error.what();
                        if (detail.find(keys->ocspUrl) != std::string::npos)
                        {
                            throw;
                        }
                        throw std::runtime_error("OCSP check (" + keys->ocspUrl + "): " + detail);
                    }
                }
            }
            catch (const std::exception& error)
            {
                logMessage(LogSubject::Connect, LogPriority::Warning,
                           std::string("Certificate policy refused CONNECT on listener ") +
                           listenerKeyName(listenerKey) + ": " + error.what());
                m_extensions.publishError(LogSubject::Connect, "certificate_refused", error.what(),
                                          connectMessage->getParameters()->getClientId(), connectMessage->getUsername());
                connectMessage->setReasonCode(connectMessage->getParameters()->m_protocolVersion == ProtocolVersion::MqttV5
                                                  ? ReasonCode::AuthenticationFailed : ReasonCode::ErrorAuthenticationFailed);
                completePendingConnect(newClientSession, connectMessage, ExtensionHost::AuthDecision::NotHandled);
                return;
            }
            continueConnectAuthentication(newClientSession, connectMessage);
        });
        return ReasonCode::Success;
    }
    return continueConnectAuthentication(newClientSession, connectMessage);
}

ReasonCode Server::continueConnectAuthentication(const SClientSession& newClientSession, const SConnectMessage& connectMessage)
{
    const auto reasonCode = connectMessage->getReasonCode();
    const auto& parameters = connectMessage->getParameters();
    const auto protocolVersion = parameters->m_protocolVersion;

    // A listener that takes the pre-shared key identity as the username has already authenticated
    // this client at the TLS layer: the handshake proved it holds the key the file names. Asking an
    // extension for a password would ask for a second credential the client does not have, so the
    // connection goes to admission with "allowed" - the same answer an extension would give - and
    // topic permissions are then judged against the identity's name.
    const auto pskAuthenticated = applyPskIdentity(newClientSession, connectMessage);
    const auto authenticationDecision =
        pskAuthenticated ? ExtensionHost::AuthDecision::Allow : ExtensionHost::AuthDecision::NotHandled;

    // An enhanced authenticator can run an MQTT 5 AUTH exchange for this CONNECT: the client
    // named an AuthenticationMethod and some loaded extension understands the exchange. This
    // is not the regular path - the session is not parked on authenticationPending, because the
    // client's AUTH packets must be read while the exchange runs - so the exchange is created
    // here and the first step is asked of the extension; the answer continues it (see
    // runEnhancedAuthStep). The CONNACK still comes from the ordinary completion path once the
    // exchange decides.
    if (reasonCode == ReasonCode::Success && !pskAuthenticated && protocolVersion == ProtocolVersion::MqttV5)
    {
        std::string_view authMethod;
        if (const auto properties = connectMessage->getProperties();
            properties && properties->getProperty(Property::AuthenticationMethod, authMethod) &&
            !authMethod.empty())
        {
            if (!m_extensions.enhancedAuthenticating())
            {
                // MQTT 5: a CONNECT naming an Authentication Method the server does not support is
                // answered with Bad authentication method (0x8C), not with a generic failure.
                connectMessage->setReasonCode(ReasonCode::BadAuthenticationMethod);
                logMessage(LogSubject::ServerConnections, LogPriority::Error,
                           format("Client '{}': refused, AuthenticationMethod '{}' is not supported by any enhanced authenticator.",
                                  parameters->getClientId(), std::string(authMethod)));
                const auto connection = newClientSession->getConnection();
                writeAudit(connectMessage->getUsername(), "auth.connect", parameters->getClientId(), false,
                           "unsupported AuthenticationMethod '" + std::string(authMethod) + "'",
                           connection ? std::string(connection->address()) : std::string{});
                return completeConnectMessage(newClientSession, connectMessage, authenticationDecision);
            }
            // The CONNECT may already carry the first exchange payload (SCRAM's client-first
            // message, for example); hand it to the extension as step one's method data.
            std::string initialData;
            if (std::string_view initial; properties->getProperty(Property::AuthenticationData, initial))
            {
                initialData.assign(initial);
            }
            newClientSession->setEnhancedConnectMessage(connectMessage);
            auto exchange = std::make_shared<ClientSession::EnhancedExchange>();
            exchange->m_method = authMethod;
            exchange->m_isReauth = false;
            newClientSession->setEnhancedExchange(exchange);
            runEnhancedAuthStep(newClientSession, exchange->m_method, false, initialData);
            return ReasonCode::Success;
        }
    }

    if (reasonCode == ReasonCode::Success && !pskAuthenticated &&
        (m_extensions.authenticating() || m_extensions.authorizing()))
    {
        // The extensions are asked on a thread of their own and the answer arrives later, so this
        // receive worker is released here rather than held for the length of somebody else's
        // directory lookup. Until the answer comes, nothing more is read from this client.
        startRegularExtensionHop(newClientSession, connectMessage);
        return ReasonCode::Success;
    }

    if (reasonCode == ReasonCode::Success &&
        (needsSessionLookup(connectMessage) || newClientSession->authenticationPending()))
    {
        // Left pending the same way as for an extension: nothing more is read from this client
        // until the CONNECT is finished, and this receive thread does not wait for Redis.
        newClientSession->setAuthenticationPending(true);
        lookUpSessionThen(newClientSession, connectMessage, authenticationDecision);
        return ReasonCode::Success;
    }

    return completeConnectMessage(newClientSession, connectMessage, authenticationDecision);
}

void Server::writeAudit(const std::string& user, const std::string& operation, const std::string& target,
                        const bool success, const std::string& detail, const std::string& sourceAddress)
{
    const auto settings = getSettings();
    if (!settings || !settings->auditEnabled())
    {
        return;
    }
    try
    {
        const auto& node = settings->m_cluster.m_this_node;
        m_auditLog.write(settings->auditFilePath(), settings->auditKeepDays(), user, operation, target,
                         success, detail, std::string(node.m_node_name.asString().c_str()),
                         std::string(node.m_host_port.asString().c_str()), "mqtt", sourceAddress);
    }
    catch (const std::exception& error)
    {
        logMessage(LogSubject::ServerEvents, LogPriority::Error,
                   format("Audit log write failed: {}.", error.what()));
    }
}

void Server::ensurePeriodicRecheckTimer()
{
    const auto interval = m_extensions.periodicRecheckIntervalSeconds();
    if (interval == m_recheckIntervalSeconds.load())
    {
        return;
    }
    if (m_recheckEvent)
    {
        m_recheckTimer.cancel(m_recheckEvent);
        m_recheckEvent.reset();
    }
    m_recheckIntervalSeconds.store(interval);
    if (interval <= 0)
    {
        return;
    }
    m_recheckEvent = m_recheckTimer.repeat(std::chrono::seconds(interval), [this]
    {
        runPeriodicRecheck();
    });
}

void Server::runPeriodicRecheck()
{
    const auto manager = getClientSessionManager();
    if (manager == nullptr)
    {
        return;
    }
    manager->forEach([this](const SClientSession& session)
    {
        const auto credential = session->takeDueRecheckCredential();
        if (!credential)
        {
            return;
        }
        m_extensions.recheck(credential->extensionName,
                             ExtensionHost::AuthRequest{.m_clientId = session->getClientId(),
                                                        .m_username = credential->username,
                                                        .m_password = credential->password,
                                                        .m_remoteAddress = {},
                                                        .m_protocolVersion = 0,
                                                        .m_encrypted = false},
                             [session, credential](const ExtensionHost::AuthDecision decision, std::string)
                             {
                                 // A takeover or a re-CONNECT can replace this session's credential
                                 // (or clear it entirely) while the request was in flight. Answering
                                 // an answered session for the wrong credential is how a stale DENY
                                 // disconnects a client that reconnected.
                                 const auto current = session->recheckCredential();
                                 if (!current || current->username != credential->username ||
                                     current->password != credential->password ||
                                     current->extensionName != credential->extensionName)
                                 {
                                     return;
                                 }

                                 const auto clientId = session->getClientId();
                                 const auto connection = session->getConnection();
                                 const auto sourceAddress = connection ? std::string(connection->address()) : std::string{};
                                 switch (decision)
                                 {
                                 case ExtensionHost::AuthDecision::Allow:
                                 case ExtensionHost::AuthDecision::NotHandled:
                                     session->server().writeAudit(credential->username, "auth.recheck", clientId,
                                                                  true, "allowed by " + credential->extensionName,
                                                                  sourceAddress);
                                     return;
                                 default:
                                     break;
                                 }

                                 session->server().logMessage(LogSubject::Connect, LogPriority::Error,
                                                              [clientId, username = credential->username]
                                                              {
                                                                  return "Periodic re-check refused token for client '" + clientId +
                                                                         "' (user '" + username + "'): disconnecting.";
                                                              });
                                 session->server().writeAudit(credential->username, "auth.recheck", clientId, false,
                                                              "refused by " + credential->extensionName, sourceAddress);
                                 // The broker refuses the client the same way the re-authentication
                                 // path does: a DISCONNECT the client must close on, followed by the
                                 // usual will handling when the connection ends. Posted to the
                                 // receive worker because the authentication thread must not touch
                                 // the connection or the write buffer.
                                 session->postReceiveAction([session, credential]
                                 {
                                     const auto latest = session->recheckCredential();
                                     if (!latest || latest->username != credential->username ||
                                         latest->password != credential->password ||
                                         latest->extensionName != credential->extensionName)
                                     {
                                         return;
                                     }
                                     session->disconnect(ReasonCode::AuthenticationFailed, "token recheck failed");
                                 });
                             });
    });
}

ExtensionHost::AuthDecision Server::applyConnectWillCheck(const SClientSession& newClientSession,
                                   const SConnectMessage& connectMessage,
                                   const ExtensionHost::AuthDecision decision)
{
    // The will is a publish the client asked the broker to make later, and it is checked now, at
    // CONNECT: accepted here and refused at delivery would leave an unauthorized will in memory
    // for the life of the connection (mosquitto#3552), and the client would learn nothing. The
    // check only runs for a session that holds an acl group: the same condition the single-shot
    // hop always used.
    if (decision == ExtensionHost::AuthDecision::Deny || !newClientSession->aclGroup())
    {
        return decision;
    }
    const auto lastWill = connectMessage->getParameters()->m_lastWill;
    if (!lastWill)
    {
        return decision;
    }
    // The will is a publish the client asked the broker to make on its behalf, so it is judged
    // the same way a publish from this client would be: against the topic the listener mounts it
    // to. Resolve the accepting listener's policy here (the session has no mount yet - it is set
    // only when the CONNECT completes) and prefix the will topic with it before the check.
    const auto connection = newClientSession->getConnection();
    const auto listenerSecurity = connection ? listenerSecurityFor(connection->listenerKey()) : nullptr;
    const string mountedTopic = listenerSecurity && !listenerSecurity->mountPoint.empty()
                                    ? listenerSecurity->mountPoint + lastWill->m_topic
                                    : lastWill->m_topic;
    const auto willTopic = getTopicManager()->getTopic(mountedTopic);
    if (grantPublish(newClientSession, willTopic) != ReasonCode::Success)
    {
        logMessage(LogSubject::Connect, LogPriority::Warning,
                   [&lastWill, &connectMessage]
                   {
                       return "Refusing connection '" + connectMessage->getParameters()->getClientId() +
                              "': the last will topic '" + lastWill->m_topic + "' is not permitted.";
                   });
        return ExtensionHost::AuthDecision::Deny;
    }
    return decision;
}

void Server::startRegularExtensionHop(const SClientSession& newClientSession, const SConnectMessage& connectMessage)
{
    const auto connection = newClientSession->getConnection();
    const auto socketAddress = connection ? std::string(connection->address()) : std::string{};
    const auto& parameters = connectMessage->getParameters();

    // Asked of the socket, because that is what knows. A rule of the form "this client may
    // connect, but only over TLS" is one of the first an authentication extension is asked
    // for, and it can only be written if this is true when it should be.
    const auto encrypted = dynamic_pointer_cast<SSLSocket>(newClientSession->getSocket()) != nullptr;

    newClientSession->setAuthenticationPending(true);

    m_extensions.authenticate(
        ExtensionHost::AuthRequest{.m_clientId = parameters->getClientId(),
                                   .m_username = connectMessage->getUsername(),
                                   .m_password = connectMessage->getPassword(),
                                   .m_remoteAddress = socketAddress,
                                   .m_protocolVersion = static_cast<uint8_t>(parameters->m_protocolVersion),
                                   .m_encrypted = encrypted},
        [this, newClientSession, connectMessage](const ExtensionHost::AuthDecision decision,
                                                 std::shared_ptr<AclGroup>         aclGroup,
                                                 std::string                      answeringExtension)
        {
            // Set before the session is let go, so the first PUBLISH it sends is already
            // checked against the right group; after this the pointer is only ever read.
            newClientSession->setAclGroup(std::move(aclGroup));
            const auto effectiveDecision =
                applyConnectWillCheck(newClientSession, connectMessage, decision);
            if (effectiveDecision == ExtensionHost::AuthDecision::Allow && !answeringExtension.empty())
            {
                // The session keeps the credential only when the extension that answered advertised
                // the periodic re-check capability AND has it switched on. That is the one exception
                // to "the session keeps no password": the credential is what the timer re-verifies.
                const auto interval = m_extensions.periodicRecheckIntervalSeconds(answeringExtension);
                if (interval > 0)
                {
                    newClientSession->setRecheckCredential(connectMessage->getUsername(),
                                                           connectMessage->getPassword(),
                                                           answeringExtension,
                                                           std::chrono::seconds(interval));
                    ensurePeriodicRecheckTimer();
                }
            }
            lookUpSessionThen(newClientSession, connectMessage, effectiveDecision);
        });
}

void Server::runEnhancedAuthStep(const SClientSession& session, const std::string& method, const bool isReauth,
                                 const std::string& data)
{
    const auto exchange = session->enhancedExchange();
    if (!exchange || exchange->m_method != method || exchange->m_isReauth != isReauth)
    {
        return;
    }
    const auto connectMessage = session->enhancedConnectMessage();
    if (!connectMessage)
    {
        return;
    }

    const auto connection = session->getConnection();
    const auto socketAddress = connection ? std::string(connection->address()) : std::string{};
    const auto socket = session->getSocket();
    const auto encrypted = dynamic_pointer_cast<SSLSocket>(socket) != nullptr;
    const auto username = !session->getUsername().empty() ? std::string(session->getUsername())
                                                          : connectMessage->getUsername();
    const auto parameters = connectMessage->getParameters();
    const auto clientId = parameters->getClientId();

    m_extensions.authenticateEnhanced(
        ExtensionHost::EnhancedRequest{.m_clientId = clientId,
                                       .m_username = username,
                                       .m_password = connectMessage->getPassword(),
                                       .m_remoteAddress = socketAddress,
                                       .m_protocolVersion = static_cast<uint8_t>(parameters->m_protocolVersion),
                                       .m_encrypted = encrypted,
                                       .m_isReauth = isReauth,
                                       .m_method = method,
                                       .m_methodData = data},
        [this, session, exchange, connectMessage, isReauth, username, method, socketAddress]
        (const ExtensionHost::EnhancedDecision decision, const std::string& challenge,
         std::shared_ptr<AclGroup> group)
        {
            [[maybe_unused]] const auto clientId = connectMessage->getParameters()->getClientId();
            // Only the exchange this step ran against may act: a stale answer arriving after the
            // exchange ended (or after a takeover replaced the session) is dropped.
            if (session->enhancedExchange() != exchange)
            {
                return;
            }

            using enum ExtensionHost::EnhancedDecision;
            const auto operation = isReauth ? "auth.reauth" : "auth.enhanced";
            switch (decision)
            {
            case Continue:
            {
                // The exchange continues: the next AUTH packet carries the broker's challenge.
                // Posted to the receive worker: the callback runs on the authentication thread,
                // which must not write through the session's connection or write buffer.
                writeAudit(username, operation, clientId, true, "continue", socketAddress);
                session->postReceiveAction([session, exchange, challenge]
                {
                    if (session->enhancedExchange() != exchange)
                    {
                        return;
                    }
                    session->sendAuthPacket(ReasonCode::ContinueAuthentication, challenge);
                });
                break;
            }
            case Allow:
            {
                if (isReauth)
                {
                    // The re-authentication is complete: the broker says so with an AUTH 0x00
                    // (the server's answer, not a CONNACK) and the connection keeps flowing.
                    writeAudit(username, operation, clientId, true, "allowed", socketAddress);
                    session->postReceiveAction([session, exchange]
                    {
                        if (session->enhancedExchange() != exchange)
                        {
                            return;
                        }
                        session->sendAuthPacket(ReasonCode::Success, std::string{});
                        session->clearEnhancedExchange();
                    });
                }
                else
                {
                    // The CONNECT-time exchange is complete: the ordinary completion path
                    // finishes it, and the CONNACK follows from there. The group resolved with
                    // the Allow decision makes the will and the first publish checks use the
                    // same ACL rules as the regular extension path.
                    writeAudit(username, operation, clientId, true, "allowed", socketAddress);
                    session->clearEnhancedExchange();
                    session->setAclGroup(std::move(group));
                    const auto effectiveDecision =
                        applyConnectWillCheck(session, connectMessage, ExtensionHost::AuthDecision::Allow);
                    lookUpSessionThen(session, connectMessage, effectiveDecision);
                }
                break;
            }
            case Deny:
            {
                writeAudit(username, operation, clientId, false, "denied", socketAddress);
                if (isReauth)
                {
                    // The re-authentication is refused: the spec has the server disconnect the
                    // client with an appropriate reason code and MUST close the connection -
                    // closeSession() publishes the last will per the usual rules.
                    session->postReceiveAction([session, exchange]
                    {
                        if (session->enhancedExchange() != exchange)
                        {
                            return;
                        }
                        session->clearEnhancedExchange();
                        session->disconnect(ReasonCode::AuthenticationFailed, "re-authentication refused");
                    });
                }
                else
                {
                    session->clearEnhancedExchange();
                    lookUpSessionThen(session, connectMessage, ExtensionHost::AuthDecision::Deny);
                }
                break;
            }
            case Unavailable:
            case SubsystemError:
            {
                writeAudit(username, operation, clientId, false,
                           decision == Unavailable ? "unavailable" : "subsystem_error", socketAddress);
                if (isReauth)
                {
                    session->postReceiveAction([session, exchange]
                    {
                        if (session->enhancedExchange() != exchange)
                        {
                            return;
                        }
                        session->clearEnhancedExchange();
                        session->disconnect(ReasonCode::AuthenticationFailed, "re-authentication refused");
                    });
                }
                else
                {
                    session->clearEnhancedExchange();
                    lookUpSessionThen(session, connectMessage,
                                      decision == Unavailable ? ExtensionHost::AuthDecision::Unavailable
                                                               : ExtensionHost::AuthDecision::SubsystemError);
                }
                break;
            }
            case NotHandled:
            {
                if (isReauth)
                {
                    // Nothing asked the broker to authenticate this session: the re-authentication
                    // is complete with the broker's own view.
                    writeAudit(username, operation, clientId, true, "allowed (no enhanced authenticator)", socketAddress);
                    session->postReceiveAction([session, exchange]
                    {
                        if (session->enhancedExchange() != exchange)
                        {
                            return;
                        }
                        session->sendAuthPacket(ReasonCode::Success, std::string{});
                        session->clearEnhancedExchange();
                    });
                }
                else
                {
                    // No enhanced authenticator handles the method the CONNECT named.
                    writeAudit(username, operation, clientId, false,
                               "unsupported AuthenticationMethod '" + method + "'", socketAddress);
                    session->clearEnhancedExchange();
                    connectMessage->setReasonCode(ReasonCode::BadAuthenticationMethod);
                    lookUpSessionThen(session, connectMessage, ExtensionHost::AuthDecision::Deny);
                }
                break;
            }
            }
        });
}

bool Server::applyPskIdentity(const SClientSession& newClientSession, const SConnectMessage& connectMessage) const
{
    const auto connection = newClientSession->getConnection();
    if (!connection)
    {
        return false;
    }
    if (!listenerSecurityFor(connection->listenerKey())->useIdentityAsUsername)
    {
        return false;
    }

    const auto socket = dynamic_pointer_cast<SSLSocket>(newClientSession->getSocket());
    if (!socket)
    {
        return false;
    }

    // Empty for a certificate client, and for a PSK client the name it proved with the key. A
    // listener that asks for identity-as-username leaves a certificate client to the ordinary
    // authentication rather than refusing it: the option says where a username may come from, not
    // that every client must arrive with a key.
    const auto identity = socket->pskIdentity().trim();
    if (identity.empty())
    {
        return false;
    }

    connectMessage->setUsername(identity);
    logMessage(LogSubject::ServerConnections, LogPriority::Debug,
               [identity, &connectMessage]
               {
                   return "Client '" + connectMessage->getParameters()->getClientId() +
                          "' authenticated with the pre-shared key identity '" + identity.c_str() + "'.";
               });
    return true;
}

bool Server::needsSessionLookup(const SConnectMessage& connectMessage) const
{
    // A clean session loads nothing - its old record is removed asynchronously - and a client this
    // node already holds is taken over rather than looked up.
    const auto& parameters = connectMessage->getParameters();
    return getStorageBackend() != nullptr && !parameters->m_cleanSession && !getClientSession(parameters->getClientId());
}

void Server::lookUpSessionThen(const SClientSession&             newClientSession, const SConnectMessage& connectMessage,
                               const ExtensionHost::AuthDecision decision)
{
    // A client an extension has already refused is not looked up: nothing will be done with the
    // answer, and it would be Redis work done for somebody nobody admitted.
    using enum ExtensionHost::AuthDecision;
    const auto refused = decision == Deny || decision == Unavailable || decision == SubsystemError;

    // In a cluster the session has to be this node's first: another node may be serving it, and is
    // asked to let it go. That can take a moment, so it is waited for on a completion thread.
    if (const auto cluster = m_cluster.load();
        !refused && cluster && cluster->coordinator() && cluster->coordinator()->isParticipating() &&
        connectMessage->getUsername() != "cluster" && !newClientSession->isClaimedForCluster())
    {
        runConnectCompletion([this, cluster, newClientSession, connectMessage, decision]
        {
            newClientSession->setClaimedForCluster();
            if (!cluster->claimSession(connectMessage->getParameters()->getClientId()))
            {
                const auto protocolVersion = connectMessage->getParameters()->m_protocolVersion;
                connectMessage->setReasonCode(protocolVersion == ProtocolVersion::MqttV5
                                                  ? ReasonCode::ServerUnavailable
                                                  : ReasonCode::ErrorServerNotAvailable);
                completePendingConnect(newClientSession, connectMessage, decision);
                return;
            }
            lookUpSessionThen(newClientSession, connectMessage, decision);
        });
        return;
    }

    const auto storage = getStorageBackend();
    if (refused || !storage || !needsSessionLookup(connectMessage))
    {
        completePendingConnect(newClientSession, connectMessage, decision);
        return;
    }

    // The lookups of every CONNECT in flight share the storage's read path. If the storage never
    // answers, the connection is closed by its own timer, as a CONNECT that gets no answer from
    // an extension is.
    const auto& clientId = connectMessage->getParameters()->getClientId();
    storage->get(storage::key(RecordKind::Session, {clientId}),
                 [this, newClientSession, connectMessage, decision](const optional<RecordData>& record)
                 {
                     Variant prefetched;
                     if (record)
                     {
                         prefetched = Variant(Buffer(record->c_str(), record->bytes()));
                     }
                     // On the storage reader thread, which every reply waits behind: hand the work over.
                     runConnectCompletion([this, newClientSession, connectMessage, decision, prefetched = std::move(prefetched)]() mutable
                     {
                         newClientSession->setPrefetchedSession(std::move(prefetched));
                         completePendingConnect(newClientSession, connectMessage, decision);
                     });
                 });
}

void Server::completePendingConnect(const SClientSession&             newClientSession, const SConnectMessage& connectMessage,
                                    const ExtensionHost::AuthDecision decision)
{
    newClientSession->setAuthenticationPending(false);

    SClientSession surviving;
    const auto     outcome = completeConnectMessage(newClientSession, connectMessage, decision, &surviving);
    if (outcome == ReasonCode::Success)
    {
        // The survivor, not the session that carried the CONNECT: a takeover keeps the existing
        // one, and it is the session that lives on - for the timer, and for the bytes to be read.
        const auto& reader = surviving ? surviving : newClientSession;
        reader->scheduleIdleDisconnect();
        // A session that has just moved here gets what the node it left sent on for it meanwhile.
        if (const auto cluster = m_cluster.load(); cluster && cluster->coordinator() != nullptr)
        {
            cluster->sessionArrived(connectMessage->getParameters()->getClientId(), reader);
        }
        // Whatever the client sent behind its CONNECT is still in the read buffer and the socket,
        // and the reactor has no further event to give for it: an edge-triggered pool reported
        // those bytes once, while this session was refusing to read them. They go to the session
        // that came out of this - the existing one when the CONNECT took a session over, since the
        // session that carried the CONNECT no longer has the socket and is never read again.
        auto awaiting = newClientSession->takeBytesAwaitingAuthentication();
        if (awaiting)
        {
            reader->adoptPendingBytes(std::move(awaiting));
        }
        // An inline authentication completes inside the receive pass already reading this
        // session: the rest of its buffer is parsed by that pass and new bytes raise their own
        // event. Only a completion from outside a receive pass, or bytes put aside while the
        // answer was pending, need the session queued again.
        if (reader && (awaiting || !reader->receiveProcessing()))
        {
            reader->enqueueReceive(reader);
        }
    }
    else
    {
        logMessage(LogSubject::Connect, LogPriority::Error,
                   format("Session rejected, reason: {}.", xmq::toString(outcome)));
    }
}

void Server::runConnectCompletion(std::function<void()> work)
{
    std::call_once(m_connectCompletionsStarted, [this]
    {
        // Sized to the machine, because this is on every connection that waits on Redis. Four was
        // the figure from when persistence was rare; a deployment with it on has this as a ceiling
        // no matter what the authentication path does.
        const auto cores = std::thread::hardware_concurrency();
        const auto threads = std::clamp<size_t>(cores == 0 ? MinConnectCompletionThreads : cores,
                                                MinConnectCompletionThreads, MaxConnectCompletionThreads);
        for (size_t i = 0; i < threads; ++i)
        {
            m_connectCompletionThreads.emplace_back(&Server::connectCompletionThread, this);
        }
    });
    m_connectCompletions.push_back(std::move(work));
}

void Server::connectCompletionThread()
{
    constexpr auto waitTime = chrono::milliseconds(200);
    while (!m_connectCompletionsStopped.load(memory_order_relaxed))
    {
        std::function<void()> work;
        if (!m_connectCompletions.pop_front(work, waitTime))
        {
            continue;
        }
        try
        {
            work();
        }
        catch (const exception& e)
        {
            logMessage(LogSubject::Connect, LogPriority::Error, format("Completing a CONNECT failed: {}.", e.what()));
        }
    }
}

void Server::stopConnectCompletions()
{
    m_connectCompletionsStopped = true;
    m_connectCompletions.wakeup();
    for (auto& thread: m_connectCompletionThreads)
    {
        if (thread.joinable())
        {
            thread.join();
        }
    }
    m_connectCompletionThreads.clear();
}

ReasonCode Server::completeConnectMessage(const SClientSession&             newClientSession, const SConnectMessage& connectMessage,
                                          const ExtensionHost::AuthDecision extensionDecision,
                                          SClientSession*                   survivingSession)
{
    const auto& connectMessageParameters = connectMessage->getParameters();
    const auto  protocolVersion = connectMessageParameters->m_protocolVersion;
    const auto& clientId = connectMessageParameters->getClientId();

    // The extension/Redis reply can outlive the socket carrying CONNECT. Refuse that late
    // completion before anything can disconnect a live incumbent.
    const auto pendingConnection = newClientSession->getConnection();
    const auto unavailable = protocolVersion == ProtocolVersion::MqttV5
                                 ? ReasonCode::ServerUnavailable
                                 : ReasonCode::ErrorServerNotAvailable;
    if (!pendingConnection)
    {
        return unavailable;
    }
    const auto pendingSocket = pendingConnection->getSocket();
    if (!pendingSocket || !pendingSocket->active())
    {
        return unavailable;
    }

    auto reasonCode = connectMessage->getReasonCode();

    // Resolve the accepting listener's security policy once, by the key the accept path recorded on
    // the connection. A connection with no listener (no key) inherits the global policy, which is
    // exactly the behaviour before per-listener security existed. This runs once per CONNECT, never
    // on a message path.
    const auto listenerKey = pendingConnection->listenerKey();
    const auto security = listenerSecurityFor(listenerKey);

    // protocol_versions: refuse a version this listener does not accept. The CONNACK carries the
    // reason code the client's own protocol understands, and the connection is closed after it goes
    // out (below), so the client sees why rather than a silent drop.
    if (reasonCode == ReasonCode::Success && security->protocolVersions.any() &&
        !security->protocolVersions.test(static_cast<uint8_t>(protocolVersion)))
    {
        logMessage(LogSubject::ServerConnections, LogPriority::Error,
                   format("Listener {}: MQTT protocol version {} is not accepted here.",
                          listenerKeyName(listenerKey), static_cast<unsigned>(protocolVersion)));
        reasonCode = protocolVersion == ProtocolVersion::MqttV5
                         ? ReasonCode::UnsupportedProtocolVersion
                         : ReasonCode::ErrorInvalidProtocol;
    }

    // clientid_prefixes: a named client must carry one of the listener's prefixes. Checked on the id
    // the client sent, before any generation, so a broker-assigned id is not judged against it and an
    // empty id is left to the zero-length rule below.
    if (reasonCode == ReasonCode::Success && !clientId.empty() && !security->clientIdPrefixes.empty())
    {
        bool matches = false;
        for (const auto& prefix: security->clientIdPrefixes)
        {
            if (clientId.starts_with(prefix))
            {
                matches = true;
                break;
            }
        }
        if (!matches)
        {
            logMessage(LogSubject::ServerConnections, LogPriority::Error,
                       format("Listener {}: client id '{}' does not match the listener's prefixes.",
                              listenerKeyName(listenerKey), clientId));
            reasonCode = protocolVersion == ProtocolVersion::MqttV5
                             ? ReasonCode::IdentifierRejected
                             : ReasonCode::ErrorIdentifierRejected;
        }
    }

    // A Will asking to be retained is a retained publish on a timer. With retain_available off
    // the broker would have nothing to keep it in, and the client asked for a state the CONNACK
    // says is unavailable: refused at CONNECT, like the Will topic itself, before the session is
    // built. Cluster links and bridges are exempt for the same reason as on the publish path -
    // their traffic is the broker's own bookkeeping, not a client asking for retained state.
    if (reasonCode == ReasonCode::Success && connectMessageParameters->m_lastWill &&
        connectMessageParameters->m_lastWill->m_retain &&
        !getSettings()->m_server_limits.m_retain_available.asBool() &&
        connectMessage->getUsername() != "cluster" &&
        (!connectMessage->getProperties() ||
         connectMessage->getProperties()->getUserProperty("origin-node").empty()))
    {
        logMessage(LogSubject::Connect, LogPriority::Warning,
                   format("Client '{}': refused, the Will asks to be retained but server_limits.retain_available is off.",
                          clientId));
        reasonCode = protocolVersion == ProtocolVersion::MqttV5
                         ? ReasonCode::RetainNotSupported
                         : ReasonCode::ErrorNotAuthorized;
    }

    // Empty client id: when the listener allows zero-length ids and the session is clean, generate a
    // name here, before the session lookup and authenticate(), so the session registers under it. The
    // marker tells the CONNACK writer to return it as an Assigned Client Identifier (MQTT 5). MQTT 3.1
    // always requires a non-empty id, and Clean Start=0 has no session to resume without a name; an
    // empty id that is not generated here is left for authenticate() to refuse, exactly as before,
    // with the same reason code and in the same order relative to the cluster checks.
    if (reasonCode == ReasonCode::Success && clientId.empty() &&
        security->allowZeroLengthClientId && connectMessageParameters->m_cleanSession != 0 &&
        protocolVersion != ProtocolVersion::MqttV31)
    {
        const auto username = connectMessage->getUsername();
        const bool useUsername = !username.empty() &&
                                 security->useUsernameAsClientId.value_or(
                                     getSettings()->m_server_limits.m_use_username_as_clientid.asBool());
        // With the policy on, the account the client authenticated as is its name; this is what a
        // migration from a broker that identified clients by account expects. Still an assigned id
        // (the CONNACK says so), still subject to the listener's zero-length and clean-session
        // rules, and still a generated one if the CONNECT carried no user name at all.
        const auto assigned = useUsername ? string(username) : generateClientId(security->autoIdPrefix);
        connectMessageParameters->setClientId(assigned);
        connectMessageParameters->m_clientIdAssigned = true;
        logMessage(LogSubject::ServerConnections, LogPriority::Debug,
                   format("Listener {}: assigned client id '{}' to a connection that sent none{}.",
                          listenerKeyName(listenerKey), assigned,
                          useUsername ? " (user name)" : ""));
    }

    auto existingClientSession = getClientSession(clientId);

    if (reasonCode == ReasonCode::Success && connectMessage->getUsername() == "cluster")
    {
        if (!dynamic_pointer_cast<SSLSocket>(pendingSocket))
        {
            // Reject before authentication or takeover: a plain socket cannot own a cluster link.
            reasonCode = ReasonCode::ErrorNotAuthorized;
        }
    }

    if (reasonCode == ReasonCode::Success && isMqttPaused() && connectMessage->getUsername() != "cluster")
    {
        logMessage(LogSubject::Connect, LogPriority::Warning,
                   format("Client '{}': refused, MQTT is paused.", clientId));
        reasonCode = protocolVersion == ProtocolVersion::MqttV5
                         ? ReasonCode::ServerUnavailable
                         : ReasonCode::ErrorServerNotAvailable;
    }

    if (reasonCode == ReasonCode::Success && connectMessage->getUsername() != "cluster" && !m_cluster.load()->isOnline())
    {
        // Cluster-offline: this node may not serve clients, whose sessions may be served by another
        // node meanwhile. Not the cluster links, which the node needs to get its lease back.
        // Said out loud, with what the node knows of itself: a client turned away here has no way to
        // tell this apart from a broker that is down, and the state that decided it - participating,
        // holding its lease, or neither - is the whole diagnosis.
        const auto cluster = m_cluster.load();
        logMessage(LogSubject::ClusterEvents, LogPriority::Warning,
                   [&clientId, cluster]
                   {
                       const auto* coordinator = cluster ? cluster->coordinator() : nullptr;
                       if (!coordinator)
                       {
                           return format("{}: refused, the cluster is offline, and no coordinator is running.", clientId);
                       }
                       return format("{}: refused, the cluster is offline: participating {}, lease held {}.",
                                     clientId, coordinator->isParticipating(), coordinator->isOnline());
                   });
        reasonCode = protocolVersion == ProtocolVersion::MqttV5
                         ? ReasonCode::ServerUnavailable
                         : ReasonCode::ErrorServerNotAvailable;
    }

    if (reasonCode == ReasonCode::Success && existingClientSession &&
        existingClientSession->isClusterSession() != (connectMessage->getUsername() == "cluster"))
    {
        // A takeover hands over the existing session, cluster flag and all. An ordinary client
        // naming a cluster link's client id would come away with a session that skips the topic
        // rules and may publish to $CLUSTER, and the link would be closed under its node. The
        // other way round, a node would close an ordinary client and inherit its session. Checked
        // before authentication, and before anything is closed for this connection.
        reasonCode = ReasonCode::ErrorNotAuthorized;
    }

    if (reasonCode == ReasonCode::Success)
    {
        // The process-wide limits. Two exemptions, both about reconnection rather than scale: a
        // bridge session (a CONNECT carrying the origin-node user property) and a cluster link
        // (username "cluster") must be able to come back however full the broker is - a refused
        // bridge or node link strands the sessions behind it. And a connection that replaces one
        // already counted is not a new one: a takeover or a reconnect of an existing session
        // swaps connections, it does not add to the count.
        const bool clusterLink = connectMessage->getUsername() == "cluster";
        const bool bridgeSession = connectMessage->getProperties() &&
                                   !connectMessage->getProperties()->getUserProperty("origin-node").empty();
        const bool newLiveConnection = !existingClientSession || !existingClientSession->isConnected();

        if (!clusterLink && !bridgeSession)
        {
            const auto* limits = &getSettings()->m_server_limits;

            if (newLiveConnection && limits->m_global_max_connections.asInteger() > 0 &&
                systemStatistics()->connectedClients() >=
                    static_cast<uint64_t>(limits->m_global_max_connections.asInteger()))
            {
                logMessage(LogSubject::Connect, LogPriority::Warning,
                           format("Client '{}': refused, server_limits.global_max_connections is {} "
                                  "and {} connections are already live.",
                                  clientId, limits->m_global_max_connections.asInteger(),
                                  systemStatistics()->connectedClients()));
                reasonCode = protocolVersion == ProtocolVersion::MqttV5
                                 ? ReasonCode::ServerBusy
                                 : ReasonCode::ErrorServerNotAvailable;
            }
            else if (!existingClientSession && limits->m_global_max_clients.asInteger() > 0 &&
                     getClientSessionManager()->clientCount() >=
                         static_cast<uint64_t>(limits->m_global_max_clients.asInteger()))
            {
                // Sessions, not connections: a session with no live connection still holds its
                // subscriptions and queue, so it counts against the client limit. A session
                // under this client id already exists and is counted already, so reconnecting
                // to it adds no client and is not refused.
                logMessage(LogSubject::Connect, LogPriority::Warning,
                           format("Client '{}': refused, server_limits.global_max_clients is {} "
                                  "and {} client sessions are already held.",
                                  clientId, limits->m_global_max_clients.asInteger(),
                                  getClientSessionManager()->clientCount()));
                reasonCode = protocolVersion == ProtocolVersion::MqttV5
                                 ? ReasonCode::ServerBusy
                                 : ReasonCode::ErrorServerNotAvailable;
            }
        }

        // max_connections, per listener rather than process-wide. The same two exemptions and the
        // same takeover rule apply: a node link or a bridge session must be able to come back
        // however full its listener is, and a connection that replaces one already counted is not
        // a new one.
        if (reasonCode == ReasonCode::Success && !listenerKey.empty() && security->maxConnections > 0 &&
            !clusterLink && !bridgeSession && newLiveConnection)
        {
            // Read once: the count moves as clients come and go, and a second reading in the log
            // line could disagree with the one that decided the refusal.
            const auto live = listenerConnectionCount(listenerKey);
            if (live >= security->maxConnections)
            {
                logMessage(LogSubject::Connect, LogPriority::Warning,
                           format("Client '{}': refused on listener {}: max_connections is {}, {} already live.",
                                  clientId, listenerKeyName(listenerKey), security->maxConnections, live));
                reasonCode = protocolVersion == ProtocolVersion::MqttV5
                                 ? ReasonCode::ServerBusy
                                 : ReasonCode::ErrorServerNotAvailable;
            }
        }
    }

    if (reasonCode == ReasonCode::Success)
    {
        // The peer address is read only for a refusal, where the error event names where the
        // connection came from; on the ordinary admitted path it is never needed.
        reasonCode = authenticate(clientId,
                                  connectMessage->getUsername(),
                                  connectMessage->getPassword(),
                                  *pendingConnection,
                                  connectMessageParameters->m_protocolVersion,
                                  extensionDecision,
                                  *security,
                                  listenerKey);
    }

    // A live session under this client id is either taken over or refused, and only now that the
    // client has been authenticated: a refusal says whether an id is in use, which is not something
    // to tell a caller that never proved who it is.
    //
    // True is today's behaviour - the newcomer takes the session over. False refuses the duplicate,
    // leaving the running session alone: the operator asked for the clash to be loud, so it is
    // logged and answered with "identifier rejected" rather than a quiet eviction. Cluster links
    // keep their own rule - a link opening again is how a node reconnects to its peer, and it must
    // not be refused. A session with no live connection is not a duplicate either: it is a client
    // reconnecting after a dropped link, and the takeover it would have had is what it is asking
    // for.
    if (reasonCode == ReasonCode::Success && existingClientSession && existingClientSession->isConnected())
    {
        const auto clusterLink = connectMessage->getUsername() == "cluster";
        if (!clusterLink && !getSettings()->m_server_limits.m_allow_duplicate_clientids.asBool())
        {
            logMessage(LogSubject::ServerConnections, LogPriority::Warning,
                       format("Client '{}': refused, a live connection with this client id is already running.",
                              clientId));
            reasonCode = protocolVersion == ProtocolVersion::MqttV5
                             ? ReasonCode::IdentifierRejected
                             : ReasonCode::ErrorIdentifierRejected;
        }
        else
        {
            closeSession(existingClientSession, true);
            if (loggerHas(LogPriority::Debug))
            {
                logMessage(LogSubject::ServerConnections, LogPriority::Debug,
                           [&clientId]
                           {
                               return clientId + " is taking over the existing session.";
                           });
            }
        }
    }

    auto existingSessionIsClean = true;
    auto clientSession = newClientSession;
    if (reasonCode == ReasonCode::Success)
    {
        if (const auto& messageProperties = connectMessage->getProperties())
        {
            const auto bridgeOrigin = messageProperties->getUserProperty("origin-node");
            clientSession->setBridgeOrigin(string(bridgeOrigin));
        }
        clientSession->setClusterSession(connectMessage->getUsername() == "cluster");
        if (const auto& messageProperties = connectMessage->getProperties(); messageProperties && clientSession->isClusterSession())
        {
            // "index/count": which of a node's links to this one it is.
            const string link(messageProperties->getUserProperty("cluster-link"));
            if (const auto slash = link.find('/'); slash != string::npos)
            {
                const auto index = stoul(link.substr(0, slash));
                const auto count = stoul(link.substr(slash + 1));
                if (count > 0 && index < count)
                {
                    clientSession->setClusterLink(index, count);
                }
                logMessage(LogSubject::ClusterConnections, LogPriority::Info,
                           format("Link {} accepted from node '{}'.", connectMessage->getParameters()->getClientId(), clientSession->bridgeOrigin()));
            }
        }

        // The listener's topic prefix, resolved once here and fixed for the session. A cluster link
        // is exempt: its topics are the broker's own bookkeeping between nodes, not a client's
        // traffic, and mounting them would corrupt the cluster's state exchange.
        if (!clientSession->isClusterSession() && !security->mountPoint.empty())
        {
            clientSession->setMountPoint(security->mountPoint);
        }

        if (!existingClientSession)
        {
            auto loadedPersistentData = false;
            if (!initializeNewClientSession(newClientSession, connectMessage, loadedPersistentData))
            {
                // Duplicate clientId or other problems
                reasonCode = ReasonCode::ErrorIdentifierRejected;
            }
            if (loadedPersistentData)
            {
                existingClientSession = newClientSession;
            }
        }
        else
        {
            existingSessionIsClean = existingClientSession->isCleanSession();
            // The takeover moves the connection to the existing session; everything below
            // (CONNACK, session continuation) must operate on that session, not newClientSession.
            clientSession = takeOverExistingClientSession(newClientSession, existingClientSession);
            if (!clientSession)
            {
                return unavailable;
            }
            // One-shot disarms a socket when its event fires, so the socket carrying this CONNECT
            // has to be re-armed once it belongs to the session that took over. Edge-triggered
            // leaves it armed and must be left alone: SocketPool only issues EPOLL_CTL_MOD for a
            // one-shot re-arm, so this would reach EPOLL_CTL_ADD on a socket already in the
            // reactor, fail with EEXIST, and FastTCPServer answers a failed add by closing the
            // connection - the client is left with a socket the broker never reads again, and its
            // DISCONNECT is never seen.
            if (getTriggerMode() == SocketPoolTriggerMode::OneShot)
            {
                watchSession(clientSession, true);
            }
        }
    }

    if (reasonCode == ReasonCode::Success)
    {
        // The listener's publish ceiling, resolved at CONNECT and fixed for this connection. A
        // cluster link keeps its exemption on the publish path; every other client uses the value
        // chosen for the listener it connected to.
        clientSession->setMaxPublishQos(security->maxQos.value_or(
            static_cast<int>(getSettings()->m_server_limits.m_max_qos.asInteger())));
    }

    if (clientSession->protocol().version() != protocolVersion)
    {
        const auto& newProtocol = getGenericProtocols()->getProtocol(protocolVersion);
        clientSession->setProtocol(newProtocol);
    }

    if (const auto& connectMessageProperties = connectMessage->getProperties())
    {
        Latency::SNAP_LATENCY(connectMessageProperties, LatencyPhase::ServerHandler);
        Latency::SNAP_LATENCY(connectMessageProperties, LatencyPhase::ServerDelivery);
    }

    const Buffer messageBuffer = sendConnectAckMessage(connectMessage, reasonCode, existingClientSession, clientSession);

    if (reasonCode != ReasonCode::Success)
    {
        closeSession(newClientSession);
        return reasonCode;
    }

    if (systemStatistics())
    {
        clientSession->registerConnectedClient(*systemStatistics(), existingSessionIsClean);
        systemStatistics()->registerSentData(messageBuffer.bytes(), 1, 0);
    }

    if (existingClientSession)
    {
        if (connectMessageParameters->m_cleanSession != 0)
        {
            clientSession->clearSession(connectMessage);
        }
        else
        {
            clientSession->continueSession(connectMessage);
        }
    }

    logMessage(LogSubject::Connect, LogPriority::Debug,
               [&clientId, clientSession]
               {
                   return format("{} uses {} protocol.", clientId, to_string(clientSession->getProtocolVersion()));
               });

    // The address goes as an attribute rather than a field: a fact the broker knows about an event
    // should not cost an ABI version to publish. Built only if some extension asked for it - the
    // ordinary case is that nobody did, and a string allocation per connection is not free.
    std::string remoteAddress;
    if (m_extensions.isAttributeWanted(ExtensionHost::remoteAddressAttribute))
    {
        const auto connected = clientSession->getConnection();
        if (connected)
        {
            remoteAddress = connected->address();
        }
    }

    m_extensions.publishEvent(XMQ_EVENT_CLIENT_CONNECTED, clientId, clientSession->getUsername(), {}, 0, 0,
                              false, {{ExtensionHost::remoteAddressAttribute, remoteAddress}});

    clientSession->noteDisconnect(ClientSession::DisconnectInitiator::Unspecified, ReasonCode::Success);
    if (!clientSession->isClusterSession())
    {
        MqttAddonLifecycleEvent event;
        event.connected = true;
        event.clientId = clientId;
        event.clientIdBrokerAssigned = connectMessageParameters->m_clientIdAssigned;
        event.username = std::string(clientSession->getUsername());
        event.mqttVersion = static_cast<int>(protocolVersion);
        if (const auto connected = clientSession->getConnection())
        {
            event.sourceIp = std::string(connected->address());
            event.listenerPort = listenerPortFromKey(connected->listenerKey());
            event.tlsConnection = connected->isEncrypted();
        }
        if (const auto properties = connectMessage->getProperties())
        {
            properties->forEachUserProperty([&event](const std::string_view name, const std::string_view value)
                                            {
                                                event.userProperties.emplace_back(std::string(name), std::string(value));
                                            });
        }
        reportClientLifecycleEvent(event);
    }

    // Which session came out of this, for a caller that has more to do with it. A takeover keeps
    // the existing session and discards newClientSession, and the comment above that swap says
    // everything after it must use the survivor - but the asynchronous connect path is outside this
    // function and had no way to know which one that was. It queued newClientSession to be read
    // again, so a SUBSCRIBE pipelined behind a CONNECT that took over a session was never processed.
    if (survivingSession != nullptr)
    {
        *survivingSession = clientSession;
    }

    return ReasonCode::Success;
}

void Server::handleMqtt5ConnectProperties(const SClientSession& clientSession, const SConnectMessage& connectMessage, ReasonCode& reasonCode)
{
    using enum Property;

    const auto properties = connectMessage->getProperties();
    if (!properties)
    {
        if (clientSession)
        {
            clientSession->setBrokerTopicAliasMaximum(0);
        }
        return;
    }
    reasonCode = properties->validate();

    // Only what the client is telling us about itself, and only into the session. This used to walk
    // every integer property the client sent and copy each one into the CONNACK on the way past,
    // which meant the answer reported the client's own limits back to it as the server's: a client
    // asking for ReceiveMaximum 10 was told the server accepts 10, when it accepts 32768, and duly
    // throttled itself. The same for MaximumPacketSize and TopicAliasMaximum. Nothing caught it
    // because the load generator sends no CONNECT properties at all, so every measurement took the
    // one path where the fault cannot appear.
    //
    // The CONNACK's properties are now built in one place, from the server's settings, and nothing
    // else writes to them.
    if (int64_t value = 0;
        clientSession && properties->getProperty(MaximumPacketSize, value))
    {
        clientSession->setMaximumPacketSize(static_cast<size_t>(value));
    }

    if (int64_t value = 0;
        clientSession && properties->getProperty(ReceiveMaximum, value))
    {
        clientSession->setMaxInflightMessages(static_cast<uint16_t>(value));
    }

    int64_t clientTopicAliasMaximum = 0;
    if (clientSession && properties->getProperty(TopicAliasMaximum, clientTopicAliasMaximum))
    {
        clientSession->setTopicAliasMaximum(static_cast<uint16_t>(clientTopicAliasMaximum));
    }

    if (clientSession)
    {
        // Broker-created outbound topic aliases: the listener's cap (Mosquitto default 10 when
        // the field is absent) capped by what the client announced it accepts in CONNECT.
        std::uint16_t listenerCap = 10;
        if (const auto connection = clientSession->getConnection())
        {
            if (const auto security = listenerSecurityFor(connection->listenerKey());
                security && security->maxTopicAliasBroker)
            {
                listenerCap = static_cast<std::uint16_t>(std::clamp(*security->maxTopicAliasBroker, 0, 65535));
            }
        }
        const auto clientCap = static_cast<std::uint16_t>(
            std::clamp<int64_t>(clientTopicAliasMaximum, 0, 65535));
        clientSession->setBrokerTopicAliasMaximum(std::min(listenerCap, clientCap));
    }
}

namespace {

/**
 * @brief How to say "ask again later" to a client that cannot be authenticated right now.
 *
 * Not a failed authentication. The client's credentials were never judged - nothing that could
 * judge them was reachable - and telling it they were wrong sends a person to reset a password
 * that was fine, and a device into the retry-with-new-credentials path it keeps for that answer.
 * Both codes below mean the server, not the client, is the reason.
 */
ReasonCode unavailableFor(const ProtocolVersion protocolVersion)
{
    return protocolVersion == ProtocolVersion::MqttV5
               ? ReasonCode::ServerUnavailable
               : ReasonCode::ErrorServerNotAvailable;
}

} // namespace

ExtensionHost::Report Server::reloadExtensions()
{
    // The broker's own configuration may have moved the accounts since the last time; an extension
    // asked to re-read its settings should not be answered with yesterday's address.
    m_extensions.userDatabaseUri(getSettings()->userDatabaseUri());

    // Read afresh from disk, exactly as start-up does, so there is one way a configuration reaches
    // the broker and not two that can disagree.
    return m_extensions.reloadSettings(
        m_extensions.configured(getSettings()->configurationPath()));
}

vector<ExtensionHost::Description> Server::describeExtensions() const
{
    return m_extensions.describe();
}

ExtensionHost::Report Server::switchExtension(const string& name, const bool on)
{
    // Written before anything is switched, for the same reason a changed setting is: a decision
    // that cannot be recorded must not be acted on, or a restart quietly undoes it and nothing says
    // why. If an enable attempt fails, restore the previous disabled flag.
    const auto configurationPath = getSettings()->configurationPath();
    const auto readExtensions = [&]
    {
        return m_extensions.configured(configurationPath);
    };
    const bool alreadyEnabled = on && std::ranges::any_of(readExtensions(), [&name](const auto& item)
    {
        return item.identity() == name && item.m_enabled;
    });
    auto written = m_extensions.writeEnabled(name, on);
    if (written.failed())
    {
        return written; // refusedWrite has already said why, in the log and here
    }

    if (!on)
    {
        written += m_extensions.disable(name);
        return written;
    }

    // Read afresh, because the entry may have been edited while the extension was off - and because
    // there is one way a configuration reaches the broker, not two that can disagree.
    const auto configured = readExtensions();
    const auto wanted = ranges::find_if(configured, [&name](const auto& candidate)
    {
        return candidate.identity() == name;
    });
    auto enabled = wanted == configured.end()
        ? ExtensionHost::Report::problem(name + ": the configuration no longer lists it")
        : m_extensions.enable(*wanted);
    if (enabled.failed())
    {
        if (!alreadyEnabled)
            enabled += m_extensions.writeEnabled(name, false);
        return enabled;
    }
    written += enabled;
    return written;
}

ExtensionHost::Report Server::addExtensionInstance(const string& name, const string& instance,
                                                    const string& displayName)
{
    return m_extensions.addInstance(name, instance, displayName);
}

ExtensionHost::Report Server::renameExtensionInstance(const string& name, const string& instance,
                                                     const string& displayName)
{
    return m_extensions.renameInstance(name, instance, displayName);
}

ExtensionHost::Report Server::removeExtensionInstance(const string& name, const string& instance)
{
    return m_extensions.removeInstance(name, instance);
}

ExtensionHost::Report Server::switchExtensionEnabled(const string& name, const bool on)
{
    return on ? m_extensions.enableExtension(name) : m_extensions.disableExtension(name);
}

ExtensionHost::Report Server::setConfigurationEnabled(const string& identity, const bool on)
{
    return m_extensions.writeEnabled(identity, on);
}

ExtensionHost::Report Server::setExtensionSettings(const string& name, const map<string, string>& settings)
{
    const auto extensionName = ExtensionHost::splitIdentity(name).first;
    if (extensionName == "message_export" || extensionName == "log_export")
    {
        const auto schema = settings.find("json_schema");
        if (schema != settings.end())
        {
            const auto text = webhook_sql::trimmed(schema->second);
            if (!text.empty())
            {
#ifdef XMQ_SPTK_JSON_SCHEMA
                try
                {
                    (void)sptk::xdoc::JsonSchema::compile(text);
                }
                catch (const std::exception& error)
                {
                    return ExtensionHost::Report::problem(name + ": json_schema: " + error.what());
                }
#else
                return ExtensionHost::Report::problem(name + ": json_schema requires SPTK built with JSON Schema support");
#endif
            }
        }
    }

    const auto described = m_extensions.describe();
    const auto target = ranges::find_if(described, [&name](const auto& candidate)
    {
        return ExtensionHost::identityOf(candidate.m_name, candidate.m_extensionInstance) == name;
    });
    const bool stopped = target != described.end() && !target->m_running;
    auto report = m_extensions.writeSettings(name, settings);
    if (report.failed())
    {
        // Nothing was written, so there is nothing to apply and re-reading the file would report
        // the settings the extension already has as though they had just been accepted.
        return report;
    }
    // Staging settings for a stopped extension must not start it or retry unrelated extensions.
    if (stopped)
        return report;

    // The user-database extension's database_uri is also the broker's authentication.database_uri:
    // the two must agree, or accounts written on the Users page go to a different database than
    // the one the extension authenticates against.
    if (extensionName == "user-database")
    {
        if (const auto it = settings.find("database_uri"); it != settings.end())
        {
            getSettings()->setAccountDatabaseUri(it->second);
        }
    }

    // Applied by re-reading the file that was just written, rather than from what arrived over the
    // wire: what the broker runs is then what is on disk, and the two cannot disagree.
    m_extensions.userDatabaseUri(getSettings()->userDatabaseUri());
    const auto applied = m_extensions.reloadSettings(
        m_extensions.configured(getSettings()->configurationPath()), name);
    // Keep its refusals, but not a second success line: the write above already said "Settings applied".
    for (const auto& problem: applied.m_problems)
        report.m_problems.push_back(problem);
    return report;
}

ReasonCode Server::authenticate(const string& clientId,
                                const string& username,
                                const string& /*password*/,
                                const ServerConnectionExt&        pendingConnection,
                                const ProtocolVersion             protocolVersion,
                                const ExtensionHost::AuthDecision extensionDecision,
                                const ListenerSecurity&           listenerSecurity,
                                const std::string&                listenerKey)
{
    std::string  remoteAddress;
    bool         remoteAddressBuilt = false;
    const auto   remoteAddressValue = [&]() -> const std::string&
    {
        if (!remoteAddressBuilt)
        {
            remoteAddress = pendingConnection.address();
            remoteAddressBuilt = true;
        }
        return remoteAddress;
    };
    if (constexpr auto maxClientIdLength = 255;
        clientId.empty() || clientId.size() > maxClientIdLength)
    {
        logMessage(LogSubject::ServerConnections, LogPriority::Error,
                   format("Listener {}: {}", listenerKeyName(listenerKey),
                          clientId.empty() ? "Empty client identifier."
                                           : "Invalid client identifier: '" + clientId + "'."));
        m_extensions.publishError(LogSubject::Connect, "invalid_client_id",
                                  clientId.empty()
                                      ? "Empty client identifier"
                                      : "Invalid client identifier",
                                  clientId, username,
                                  {{ExtensionHost::remoteAddressAttribute, remoteAddressValue()}});
        return protocolVersion == ProtocolVersion::MqttV5 ? ReasonCode::IdentifierRejected : ReasonCode::ErrorIdentifierRejected;
    }

    switch (extensionDecision)
    {
        case ExtensionHost::AuthDecision::Allow:
            // An extension vouched for this client. Its own accounts are not consulted: the point
            // of an enterprise directory is that it, and not a file on the broker, is the register.
            break;

        case ExtensionHost::AuthDecision::Deny:
            logMessage(LogSubject::ServerConnections, LogPriority::Error,
                       [&clientId, &username]
                       {
                           return (username.empty()
                                       ? clientId
                                       : username + " (" + clientId + ")") +
                                  ": refused by an extension.";
                       });
            m_extensions.publishError(LogSubject::Connect, "refused", "Refused by an extension",
                                      clientId, username,
                                      {{ExtensionHost::remoteAddressAttribute, remoteAddressValue()}});
            return protocolVersion == ProtocolVersion::MqttV5
                       ? ReasonCode::AuthenticationFailed : ReasonCode::ErrorAuthenticationFailed;

        case ExtensionHost::AuthDecision::Unavailable:
            // Nobody could be asked. Admitting the client would mean admitting everyone for as
            // long as the outage lasts, which is the one failure an authenticator must not have.
            logMessage(LogSubject::ServerConnections, LogPriority::Error,
                       [&clientId]
                       {
                           return clientId + ": refused, no authentication thread was free.";
                       });
            m_extensions.publishError(LogSubject::Connect, "no_authentication_thread",
                                      "No authentication thread was free", clientId, username,
                                      {{ExtensionHost::remoteAddressAttribute, remoteAddressValue()}});
            return unavailableFor(protocolVersion);

        case ExtensionHost::AuthDecision::SubsystemError:
            // The extension answered, and its answer was that it could not reach what it
            // authenticates against. Its own accounts are not tried: a store that cannot be read
            // must not quietly become a store that says yes.
            logMessage(LogSubject::ServerConnections, LogPriority::Error,
                       [&clientId]
                       {
                           return clientId + ": refused, an extension could not reach its authentication store.";
                       });
            m_extensions.publishError(LogSubject::Connect, "unavailable",
                                      "An extension could not reach its authentication store",
                                      clientId, username,
                                      {{ExtensionHost::remoteAddressAttribute, remoteAddressValue()}});
            return unavailableFor(protocolVersion);

        case ExtensionHost::AuthDecision::NotHandled:
            // Nothing claimed this client. A name is refused here, and the broker's own accounts are
            // not consulted: from 0.9.16 an MQTT client is admitted by an extension or not at all,
            // and a fallback would make "authentication is an extension's job" true only until the
            // extension was missing. UserManager stays for the web interface, which has to work in
            // order to repair a broken extension - and for the one decision below.
            //
            // A client with no name is different. Whether anonymous access is allowed is the
            // broker's policy, written in its configuration, and an extension abstains on an empty
            // username precisely so that this is decided in one place. The listener may override the
            // global setting for its own port; absent, it inherits it.
            if (username.empty())
            {
                const bool allowAnonymous = listenerSecurity.allowAnonymous.value_or(
                    getSettings()->userManager().isAllowAnonymous());
                if (!allowAnonymous)
                {
                    logMessage(LogSubject::ServerConnections, LogPriority::Error,
                               format("Listener {}: {}: anonymous connections are not allowed.",
                                      listenerKeyName(listenerKey), clientId));
                    m_extensions.publishError(
                        LogSubject::Connect, "anonymous_refused", "Anonymous connections are not allowed",
                        clientId, username, {{ExtensionHost::remoteAddressAttribute, remoteAddressValue()}});
                    return protocolVersion == ProtocolVersion::MqttV5
                               ? ReasonCode::AuthenticationFailed : ReasonCode::ErrorAuthenticationFailed;
                }
                break;
            }

            logMessage(LogSubject::ServerConnections, LogPriority::Error,
                       [&clientId, this]
                       {
                           return clientId + (m_extensions.authenticating()
                                                  ? ": no extension recognised this account."
                                                  : ": refused, because no extension authenticates. "
                                                  "Configure an authenticator in xmq_extensions.d.");
                       });

            // The reason is finer than what the client is told, which learns only that it failed:
            // an extension counting attempts has to tell "nobody knows this name" from "there is
            // nothing here that could know it".
            m_extensions.publishError(
                LogSubject::Connect,
                m_extensions.authenticating() ? "no_account" : "no_authenticator",
                "Invalid username or password", clientId, username,
                {{ExtensionHost::remoteAddressAttribute, remoteAddressValue()}});

            return protocolVersion == ProtocolVersion::MqttV5
                       ? ReasonCode::AuthenticationFailed : ReasonCode::ErrorAuthenticationFailed;
    }

    const auto logDebugMessages = loggerHas(LogPriority::Debug);
    if (logDebugMessages)
    {
        logMessage(LogSubject::ServerConnections, LogPriority::Debug,
                   [&clientId]
                   {
                       return clientId + " authenticated.";
                   });
    }

    // The takeover of a live incumbent is not done here any more: it is the first thing a successful
    // authentication used to do, which meant a policy decided before it - the duplicate client id
    // rule - could not refuse without having to undo it. completeConnectMessage() now closes the
    // incumbent once every policy has had its say, so a refusal leaves the running session alone.
    return ReasonCode::Success;
}

std::string Server::getClusterPassword() const
{
    // Absent on a server that has never been clustered, and asked for regardless: this node's own
    // cluster entry is built at startup, whether or not there is a cluster. Reported as no
    // password rather than by throwing, which took the whole broker down over an account only
    // cluster peers ever use.
    // The configuration first, which is where this belongs: it is a secret to be presented, and a
    // presented secret has to be readable. The accounts database holds only a verifier for it, so
    // that incoming peers can be checked without anyone being able to read the secret back out.
    if (const auto configured = getSettings()->clusterPassword();
        !configured.empty())
    {
        return configured;
    }

    // Nothing else can answer: the account holds a verifier, which is not something to present.
    // The configuration is filled from the accounts on the last reading that could still see the
    // secret, so an empty answer here means a node that has never had one.
    return {};
}

void Server::attachToCluster(const Host& host, const bool encrypted) const
{
    m_cluster.load()->joinCluster(host, encrypted);
}

void Server::detachFromCluster() const
{
    m_cluster.load()->detachCluster();
}

void Server::adoptSession(const string& clientId)
{
    if (getClientSession(clientId))
    {
        return;
    }
    const auto parameters = make_shared<ConnectMessageParameters>();
    parameters->m_cleanSession = false;
    parameters->setClientId(clientId);
    // factory() persists the session: it loads the record, restores its subscriptions and messages,
    // and moves it to this node's set - as a restoring node does with its own.
    getClientSessionManager()->add(ClientSession::factory(this, parameters));
}

namespace {

std::string subscriptionFilterError(const std::string_view filter)
{
    if (filter.empty())
    {
        return "the topic filter is empty";
    }
    if (filter.size() > 65535)
    {
        return "the topic filter is too long";
    }
    if (filter.find('\0') != std::string_view::npos)
    {
        return "the topic filter contains a NUL character";
    }
    if (String(filter.data(), filter.size()).toLowerCase().starts_with("$cluster/"))
    {
        return "cluster control topics cannot be subscribed to";
    }

    size_t start = 0;
    for (;;)
    {
        const auto end = filter.find('/', start);
        const auto level = filter.substr(start, end == std::string_view::npos ? std::string_view::npos : end - start);
        const bool last = end == std::string_view::npos;
        if (const auto hash = level.find('#'); hash != std::string_view::npos && (level != "#" || !last))
        {
            return "the '#' wildcard must be the whole last level";
        }
        if (const auto plus = level.find('+'); plus != std::string_view::npos && level != "+")
        {
            return "the '+' wildcard must occupy a whole level";
        }
        if (last)
        {
            break;
        }
        start = end + 1;
    }
    return {};
}

/// The first packed string of a session record is the node name it was written under.
std::string packedSessionNodeName(const RecordData& record)
{
    if (record.bytes() < 5 || record.c_str()[0] != 's')
    {
        return {};
    }
    uint32_t length = 0;
    std::memcpy(&length, record.c_str() + 1, sizeof(length));
    if (length > record.bytes() - 5)
    {
        return {};
    }
    return std::string(record.c_str() + 5, length);
}

} // namespace

ClientControlResult Server::clientControl(const ClientControlRequest& request)
{
    if (const auto cluster = m_cluster.load())
    {
        return cluster->clientControl(request);
    }
    return applyClientControl(request);
}

ClientControlResult Server::applyClientControl(const ClientControlRequest& request)
{
    ClientControlResult result;
    if (request.clientId.empty())
    {
        result.error = "Client ID is required.";
        return result;
    }

    const auto session = getClientSession(request.clientId);
    const auto target = [&request] { return "'" + request.clientId + "'"; };
    if (session && session->isClusterSession())
    {
        result.error = "Session " + target() + " is a cluster link and cannot be managed as a client session.";
        return result;
    }

    switch (request.action)
    {
        case ClientAction::Disconnect:
        {
            if (!session || !session->isConnected())
            {
                result.error = "Client " + target() + " is not connected.";
                return result;
            }
            const auto connection = session->getConnection();
            if (!connection)
            {
                result.error = "Client " + target() + " is not connected.";
                return result;
            }
            if (request.publishWill)
            {
                session->publishLastWill();
            }
            else
            {
                session->clearLastWill();
            }
            connection->setHangup(false);
            closeSession(session, false, connection);
            result.success = true;
            return result;
        }

        case ClientAction::DeleteSession:
        {
            bool existed = session != nullptr;
            if (session)
            {
                if (session->isConnected())
                {
                    if (const auto connection = session->getConnection())
                    {
                        // Deleting a session is not a client will event.
                        session->clearLastWill();
                        connection->setHangup(false);
                        closeSession(session, false, connection);
                    }
                }
                // A reconnect may have taken over the id while the old connection was closing.
                // Its session is not ours to delete.
                if (const auto current = getClientSession(request.clientId);
                    current && current.get() != session.get())
                {
                    result.error = "Client " + target() + " reconnected while its session was being deleted.";
                    return result;
                }
                session->markReleased();
                if (const auto current = getClientSessionManager()->find(request.clientId);
                    current.get() == session.get())
                {
                    session->clearProtocol();
                    session->clearSession();
                    getClientSessionManager()->remove(session);
                }
            }
            MessageDelivery::flushPendingWrites();
            const bool stored = purgeClientSessionStorage(request.clientId, session ? session->getNodeName() : string());
            if (const auto cluster = m_cluster.load())
            {
                cluster->releaseSessionOwnership(request.clientId);
            }
            if (!existed && !stored)
            {
                result.error = "Session " + target() + " does not exist.";
                return result;
            }
            result.success = true;
            return result;
        }

        case ClientAction::ListSubscriptions:
        {
            if (!session)
            {
                result.error = "Session " + target() + " does not exist.";
                return result;
            }
            result.subscriptions = session->subscriptionSnapshot();
            result.success = true;
            return result;
        }

        case ClientAction::Subscribe:
        {
            if (!session)
            {
                result.error = "Session " + target() + " does not exist.";
                return result;
            }
            if (request.qos < 0 || request.qos > 2)
            {
                result.error = "QoS must be 0, 1 or 2.";
                return result;
            }
            if (const auto filterError = subscriptionFilterError(request.topic); !filterError.empty())
            {
                result.error = "Topic filter '" + request.topic + "' is invalid: " + filterError + ".";
                return result;
            }
            const Topic* topic = nullptr;
            try
            {
                topic = getTopicManager()->getTopic(request.topic);
            }
            catch (const Exception& e)
            {
                result.error = "Topic filter '" + request.topic + "' is invalid: " + string(e.what()) + ".";
                return result;
            }
            if (!topic)
            {
                result.error = "Topic filter '" + request.topic + "' is invalid.";
                return result;
            }
            if (session->isSubscribed(request.topic))
            {
                unsubscribeClient(session.get(), Destination(topic));
            }
            subscribeClient(session, Destination(topic, SubscriptionOptions(static_cast<Qos>(request.qos))));
            result.subscriptions = session->subscriptionSnapshot();
            result.success = true;
            return result;
        }

        case ClientAction::Unsubscribe:
        {
            if (!session)
            {
                result.error = "Session " + target() + " does not exist.";
                return result;
            }
            if (!session->isSubscribed(request.topic))
            {
                result.error = "Client " + target() + " is not subscribed to '" + request.topic + "'.";
                return result;
            }
            const auto* topic = getTopicManager()->getTopic(request.topic);
            if (!topic)
            {
                result.error = "Topic filter '" + request.topic + "' is invalid.";
                return result;
            }
            unsubscribeClient(session.get(), Destination(topic));
            result.subscriptions = session->subscriptionSnapshot();
            result.success = true;
            return result;
        }
    }
    result.error = "Unknown client action.";
    return result;
}

bool Server::hasStoredClientSession(const std::string& clientId) const
{
    const auto backend = getStorageBackend();
    if (!backend || !backend->persistent())
    {
        return false;
    }
    bool found = false;
    backend->forEach(storage::key(RecordKind::Session, {clientId}),
                     [&found](const RecordKey&, const RecordData&)
                     {
                         found = true;
                     });
    return found;
}

ClientControlResult Server::deleteStoredClientSession(const std::string& clientId)
{
    ClientControlResult result;
    if (clientId.empty())
    {
        result.error = "Client ID is required.";
        return result;
    }

    if (const auto session = getClientSession(clientId))
    {
        return applyClientControl({ClientAction::DeleteSession, clientId});
    }
    const bool stored = purgeClientSessionStorage(clientId, {});
    if (const auto cluster = m_cluster.load())
    {
        cluster->releaseSessionOwnership(clientId);
    }
    if (!stored)
    {
        result.error = "Session '" + clientId + "' does not exist.";
        return result;
    }
    result.success = true;
    return result;
}

bool Server::purgeClientSessionStorage(const std::string& clientId, const std::string& nodeNameHint)
{
    const auto backend = getStorageBackend();
    if (!backend || !backend->persistent())
    {
        return false;
    }

    bool   found = false;
    bool   ownerFound = false;
    string nodeName = nodeNameHint;
    backend->forEach(storage::key(RecordKind::Session, {clientId}),
                     [&found, &nodeName](const RecordKey&, const RecordData& data)
                     {
                         found = true;
                         if (nodeName.empty())
                         {
                             nodeName = packedSessionNodeName(data);
                         }
                     });
    backend->forEach(storage::key(RecordKind::SessionOwner, {clientId}),
                     [&ownerFound](const RecordKey&, const RecordData&)
                     {
                         ownerFound = true;
                     });
    vector<RecordKey> keys;
    keys.push_back(storage::key(RecordKind::Session, {clientId}));
    keys.push_back(storage::key(RecordKind::SessionOwner, {clientId}));
    backend->forEach(storage::keyPrefix(RecordKind::SessionQos2, {clientId}),
                     [&found, &keys](const RecordKey& key, const RecordData&)
                     {
                         found = true;
                         keys.push_back(key);
                     });
    backend->forEach(storage::keyPrefix(RecordKind::SessionMessage, {clientId}),
                     [&found, &keys](const RecordKey& key, const RecordData&)
                     {
                         found = true;
                         keys.push_back(key);
                     });
    if (!nodeName.empty())
    {
        keys.push_back(storage::key(RecordKind::NodeSession, {nodeName, clientId}));
    }
    if (!found && !ownerFound)
    {
        return false;
    }
    backend->eraseBatch(keys);
    if (const auto redis = getRedisStorage())
    {
        redis->waitForWrites(chrono::seconds(2));
    }
    return true;
}

bool Server::releaseSession(const string& clientId)
{
    const auto session = getClientSession(clientId);
    if (!session)
    {
        return true;
    }

    // From here on nothing of it is written: what is in Redis is the other node's now.
    session->markReleased();
    closeSession(session, false);
    getClientSessionManager()->remove(session);
    // In memory only: the subscriptions stay in the session's record, for the other node to restore.
    session->unsubscribeAll();

    // Its queued messages: each record written, if it was still waiting to be, and left in Redis
    // when the delivery here is dropped - removing it is what dropping a delivery normally does.
    MessageDelivery::flushPendingWrites();
    if (const auto queue = session->getInflightQueue())
    {
        logMessage(LogSubject::ClusterEvents, LogPriority::Debug,
                   format("Session {} let go with {} queued message(s).", clientId, queue->size()));
        queue->forEach([](const SMessageDispatch& dispatch)
        {
            if (const auto delivery = dynamic_pointer_cast<MessageDelivery>(dispatch))
            {
                delivery->keepRecord();
            }
        });
        queue->clear();
    }

    const auto     redisStorage = getRedisStorage();
    constexpr auto writesTimeout = chrono::seconds(2);
    return !redisStorage || redisStorage->waitForWrites(writesTimeout);
}

void Server::onClusterStateChanged(const bool online)
{
    if (online)
    {
        logMessage(LogSubject::ClusterEvents, LogPriority::Info, "Cluster-online: serving clients.");
        return;
    }

    logMessage(LogSubject::ClusterEvents, LogPriority::Warning,
               "Cluster-offline: the shared storage cannot be reached. Disconnecting clients until it can.");
    vector<SClientSession> clients;
    getClientSessionManager()->forEach([&clients](const SClientSession& session)
    {
        if (!session->isClusterSession() && session->getConnection())
        {
            clients.push_back(session);
        }
    });
    // Outside forEach(), which holds the manager's lock that closing a session takes too.
    for (const auto& session: clients)
    {
        closeSession(session, false);
    }
}

namespace {

/// The refusal code for the protocol the client is speaking. MQTT 5 has a code that says why;
/// earlier versions do not, and get the general one.
ReasonCode refusalFor(const SClientSession& client)
{
    return client->getProtocolVersion() == ProtocolVersion::MqttV5
               ? ReasonCode::NotAuthorized
               : ReasonCode::UnspecifiedError;
}

/**
 * @brief What an authorizing extension says about this session and this topic.
 *
 * Reached only when such an extension is loaded, and then it is a hash lookup on a table shared by
 * every session in the group; the extension itself is called once per group and topic and not
 * again. A broker with no such extension does not get this far - the caller tests aclGroup()
 * first, which is a null check on a pointer the session already holds.
 *
 * A cluster session is not asked about. Traffic between nodes is the broker's own, and running it
 * past a customer's topic rules would let a rule mistake partition the cluster.
 */
ReasonCode extensionGrants(const SClientSession&  client, const Topic*, const xmq_acl_action action,
                           const std::string_view topicName)
{
    if (client->isClusterSession())
    {
        return ReasonCode::Success;
    }
    switch (client->aclGroup()->authorize(topicName, action))
    {
        case AclDecision::Deny:
        case AclDecision::SubsystemError:
            // Refused the same way, and only this one operation: the session stays, so the client
            // may try again once the store is back. Told apart in the log by the host, not here -
            // this runs at message rate.
            return refusalFor(client);
        case AclDecision::Allow:
        case AclDecision::NotHandled:
            break;
    }
    return ReasonCode::Success;
}

} // namespace

void Server::reloadAclRules()
{
    const scoped_lock lock(m_aclRulesMutex);
    const auto        settings = getSettings();
    m_aclRules.reload(settings->userManager().store(), settings->userManager());
    m_aclRulesLoaded.store(true, std::memory_order_release);
}

void Server::accountsChanged()
{
    // The rules and the default-deny policy live with the accounts, so an account change is also
    // the moment to re-read them: a change made on another node arrives through the cluster as this
    // call, and it has to reach the publish path there too. A database that cannot be read leaves
    // the rules already loaded in place, which is the answer the broker had a moment ago.
    try
    {
        reloadAclRules();
    }
    catch (const Exception& e)
    {
        logMessage(LogSubject::ServerEvents, LogPriority::Error,
                   std::string("Cannot reload topic permissions: ") + e.what() + ".");
    }
    m_extensions.accountsChanged();
}

void Server::pskKeysChanged()
{
    const auto settings = getSettings();
    bool       changed = false;
    try
    {
        changed = settings->applyPskChanges();
    }
    catch (const Exception& e)
    {
        logMessage(LogSubject::ServerEvents, LogPriority::Error,
                   std::string("Cannot read the shared pre-shared keys: ") + e.what() + ".");
        return;
    }

    if (!changed)
    {
        return;
    }

    try
    {
        // The set changed, so the keys the listeners answer with have to change with it. The
        // context cache tells one set from another by its contents, so this builds a context for
        // the new set and leaves the one open connections use alone: a key proved at a handshake
        // is not withdrawn by removing it, it stops admitting new ones.
        const auto keys = settings->sslKeysControl("get", CSSLKeys {});
        const auto psk = settings->effectivePskKeys();
        const auto verifyDepth = keys.m_verify_depth.asInteger();
        const auto verifyMode = verifyDepth ? SSL_VERIFY_PEER | SSL_VERIFY_CLIENT_ONCE : SSL_VERIFY_NONE;

        // The paths are given as C strings, the way the other constructions here give them: MSVC
        // will not convert sptk::String to std::filesystem::path, and the difference does not show
        // on Linux, where the build compiles either way.
        auto sslKeys = make_shared<SSLKeys>(keys.m_keyfile.asString().c_str(),
                                            keys.m_certfile.asString().c_str(), "",
                                            keys.m_cafile.asString().c_str(), verifyMode, verifyDepth, psk.m_file);
        if (!psk.m_identities.empty())
        {
            sslKeys->setPskIdentities(psk.m_identities);
        }
        setSSLKeys(sslKeys);

        logMessage(LogSubject::ServerEvents, LogPriority::Info,
                   "Pre-shared keys changed in the shared database; the TLS listeners now admit the new set.");
    }
    catch (const Exception& e)
    {
        logMessage(LogSubject::ServerEvents, LogPriority::Error,
                   std::string("Cannot apply the shared pre-shared keys: ") + e.what() + ".");
    }
}

ReasonCode Server::grantPublish(const SClientSession& client, const Topic* topic,
                                string*               explanation)
{
    using enum ReasonCode;

    if (!client->isClusterSession())
    {
        auto& server = client->server();
        if (!server.m_aclRulesLoaded.load(std::memory_order_acquire))
        {
            server.reloadAclRules();
        }
        const auto* identity = client->aclGroup();
        const auto native = identity && identity->nativeIdentity()
            ? server.m_aclRules.authorizeIdentity(identity->nativeGroups(), client->getUsername(),
                                                  client->getClientId(), topic->fullName(), true, explanation)
            : server.m_aclRules.authorize(client->getUsername(), client->getClientId(),
                                           topic->fullName(), true, explanation);
        if (native == AclRules::Decision::Deny)
        {
            return refusalFor(client);
        }
        if (native == AclRules::Decision::Allow)
        {
            // The database rules are the product's rules; an extension is not asked to second-guess
            // them. The system/cluster checks below still apply.
            goto systemChecks;
        }
    }

    if (client->aclGroup() && extensionGrants(client, topic, XMQ_ACL_PUBLISH, topic->fullName()) != Success)
    {
        if (explanation != nullptr)
        {
            *explanation = "denied by an authorizing extension";
        }
        return refusalFor(client);
    }

systemChecks:

    if (!topic->isSystem())
    {
        if (client->isClusterSession())
        {
            return Success;
        }
        if (!topic->isCluster())
        {
            return Success;
        }
    }
    if (explanation != nullptr)
    {
        *explanation = "denied: system and cluster topics are reserved";
    }
    return refusalFor(client);
}

bool Server::mayRetainSource(const string_view clientId, const Topic* topic)
{
    if (topic == nullptr || clientId.empty())
    {
        // No source was recorded (an older record, a system topic, or a cluster update): re-checking
        // an unknown publisher would refuse a message that was admitted when it was published.
        return true;
    }
    if (!m_aclRulesLoaded.load(std::memory_order_acquire))
    {
        reloadAclRules();
    }
    return m_aclRules.authorize("", clientId, topic->fullName(), true, nullptr) != AclRules::Decision::Deny;
}

ReasonCode Server::grantSubscription(const SClientSession& client, const Topic* topic)
{
    using enum ReasonCode;

    if (!client->isClusterSession())
    {
        auto& server = client->server();
        if (!server.m_aclRulesLoaded.load(std::memory_order_acquire))
        {
            server.reloadAclRules();
        }
        const auto* identity = client->aclGroup();
        const auto native = identity && identity->nativeIdentity()
            ? server.m_aclRules.authorizeIdentity(identity->nativeGroups(), client->getUsername(),
                                                  client->getClientId(), topic->filterName(), false)
            : server.m_aclRules.authorize(client->getUsername(), client->getClientId(),
                                           topic->filterName(), false);
        if (native == AclRules::Decision::Deny)
        {
            return refusalFor(client);
        }
        if (native == AclRules::Decision::Allow)
        {
            goto systemChecks;
        }
    }

    if (client->aclGroup() && extensionGrants(client, topic, XMQ_ACL_SUBSCRIBE, topic->filterName()) != Success)
    {
        return refusalFor(client);
    }

systemChecks:

    if (client->isClusterSession())
    {
        return Success;
    }
    if (!topic->isCluster())
    {
        return Success;
    }
    return refusalFor(client);
}

void Server::scheduleConnectTimeoutTimerUnlocked()
{
    constexpr sptk::DateTime::time_point noDeadline{};
    if (m_connectTimeoutsHead == nullptr || m_isStopped.get())
    {
        return;
    }
    const auto deadline = m_connectTimeoutsHead->m_connectDeadline;
    if (deadline == noDeadline)
    {
        return;
    }
    if (m_connectTimeoutEvent && m_connectTimeoutScheduled <= deadline)
    {
        return;
    }
    if (m_connectTimeoutEvent)
    {
        m_connectTimeoutTimer.cancel(m_connectTimeoutEvent);
    }
    m_connectTimeoutScheduled = deadline;
    m_connectTimeoutEvent = m_connectTimeoutTimer.fireAt(deadline, [this]
    {
        onConnectTimeoutTimer();
    });
}

void Server::watchConnectTimeout(ClientSession* session, const sptk::DateTime::time_point deadline)
{
    constexpr sptk::DateTime::time_point noDeadline{};
    if (session == nullptr || deadline == noDeadline)
    {
        return;
    }
    const scoped_lock lock(m_connectTimeoutsMutex);
    if (m_isStopped.get() || session->m_connectTimeoutWatched)
    {
        return;
    }
    session->m_connectTimeoutWatched = true;
    session->m_connectTimeoutWeak = session->weak_from_this();
    session->m_connectTimeoutPrev = nullptr;
    session->m_connectTimeoutNext = nullptr;

    // Deadlines are almost always non-decreasing, so this appends in one step. The walk keeps
    // the list ordered if the wall clock moved backwards between accepts.
    auto* insertAfter = m_connectTimeoutsTail;
    while (insertAfter && insertAfter->m_connectDeadline > deadline)
    {
        insertAfter = insertAfter->m_connectTimeoutPrev;
    }
    if (insertAfter)
    {
        session->m_connectTimeoutPrev = insertAfter;
        session->m_connectTimeoutNext = insertAfter->m_connectTimeoutNext;
        if (insertAfter->m_connectTimeoutNext)
        {
            insertAfter->m_connectTimeoutNext->m_connectTimeoutPrev = session;
        }
        else
        {
            m_connectTimeoutsTail = session;
        }
        insertAfter->m_connectTimeoutNext = session;
    }
    else
    {
        session->m_connectTimeoutNext = m_connectTimeoutsHead;
        if (m_connectTimeoutsHead)
        {
            m_connectTimeoutsHead->m_connectTimeoutPrev = session;
        }
        else
        {
            m_connectTimeoutsTail = session;
        }
        m_connectTimeoutsHead = session;
    }
    scheduleConnectTimeoutTimerUnlocked();
}

void Server::unwatchConnectTimeout(const ClientSession* session)
{
    if (session == nullptr)
    {
        return;
    }
    const scoped_lock lock(m_connectTimeoutsMutex);
    if (!session->m_connectTimeoutWatched)
    {
        return;
    }
    auto* mutableSession = const_cast<ClientSession*>(session);
    if (mutableSession->m_connectTimeoutPrev)
    {
        mutableSession->m_connectTimeoutPrev->m_connectTimeoutNext = mutableSession->m_connectTimeoutNext;
    }
    else
    {
        m_connectTimeoutsHead = mutableSession->m_connectTimeoutNext;
    }
    if (mutableSession->m_connectTimeoutNext)
    {
        mutableSession->m_connectTimeoutNext->m_connectTimeoutPrev = mutableSession->m_connectTimeoutPrev;
    }
    else
    {
        m_connectTimeoutsTail = mutableSession->m_connectTimeoutPrev;
    }
    mutableSession->m_connectTimeoutPrev = nullptr;
    mutableSession->m_connectTimeoutNext = nullptr;
    mutableSession->m_connectTimeoutWatched = false;
    // The pending one-shot event is left where it is: it is due no later than the new head, so
    // the thread wakes at the removed head's deadline, finds the next one, and re-arms. That is
    // at most one wake per CONNECT time instead of one per accepted connection.
    scheduleConnectTimeoutTimerUnlocked();
}

void Server::onConnectTimeoutTimer()
{
    vector<SClientSession> due;
    {
        const scoped_lock lock(m_connectTimeoutsMutex);
        m_connectTimeoutEvent.reset();
        m_connectTimeoutScheduled = {};
        if (m_isStopped.get())
        {
            return;
        }
        const auto now = sptk::DateTime::clock::now();
        while (m_connectTimeoutsHead && m_connectTimeoutsHead->m_connectDeadline <= now)
        {
            auto* session = m_connectTimeoutsHead;
            m_connectTimeoutsHead = session->m_connectTimeoutNext;
            if (m_connectTimeoutsHead)
            {
                m_connectTimeoutsHead->m_connectTimeoutPrev = nullptr;
            }
            else
            {
                m_connectTimeoutsTail = nullptr;
            }
            session->m_connectTimeoutPrev = nullptr;
            session->m_connectTimeoutNext = nullptr;
            session->m_connectTimeoutWatched = false;
            if (const auto base = session->m_connectTimeoutWeak.lock())
            {
                if (const auto clientSession = std::dynamic_pointer_cast<ClientSession>(base))
                {
                    due.push_back(std::move(clientSession));
                }
            }
        }
        scheduleConnectTimeoutTimerUnlocked();
    }
    for (const auto& session: due)
    {
        session->expireConnectTimeout();
    }
}

void Server::watchConnection(const shared_ptr<ServerConnection>& connection, const bool rearmOneShot)
{
    if (!connection)
    {
        return;
    }
    if (const auto connectionExt = dynamic_pointer_cast<ServerConnectionExt>(connection))
    {
        if (const auto worker = connectionExt->getReceiveThread().lock())
        {
            worker->watchConnection(connectionExt, rearmOneShot);
        }
    }
}

void Server::unwatchConnection(const shared_ptr<ServerConnection>& connection)
{
    if (!connection)
    {
        return;
    }
    if (const auto connectionExt = dynamic_pointer_cast<ServerConnectionExt>(connection))
    {
        if (const auto worker = connectionExt->getReceiveThread().lock())
        {
            worker->unwatchConnection(connectionExt);
        }
    }
}

void Server::closeConnection(const shared_ptr<ServerConnection>& connection)
{
    if (!connection)
    {
        return;
    }
    if (const auto connectionExt = dynamic_pointer_cast<ServerConnectionExt>(connection))
    {
        if (const auto worker = connectionExt->getReceiveThread().lock())
        {
            worker->closeConnection(connectionExt);
            return;
        }
    }
    connection->close();
}

void Server::watchSession(const SClientSession& clientSession, const bool rearmOneShot)
{
    try
    {
        if (const auto& socket = clientSession->getSocket();
            socket && socket->active()) // Is the server running?
        {
            watchConnection(clientSession->getConnection(), rearmOneShot);
        }
    }
    catch (const Exception& e)
    {
        logMessage(LogSubject::SessionErrors, LogPriority::Error, std::string(e.what()) + ".");
    }
}

void Server::unwatchSession(const SClientSession& clientSession)
{
    if (clientSession->isConnected())
    {
        unwatchConnection(clientSession->getConnection());
        //COUT("Unwatching connection " << clientSession->getClientId() << ", socket " << clientSession->getConnection()->getSocket()->fd());
    }
}

shared_ptr<Subscription> Server::subscribeClient(const SClientSession& client, const Destination& destination, const uint32_t subscriptionId) const
{
    return m_subscriptionManager->subscribe(destination.m_topic, client,
                                            static_cast<Qos>(destination.m_subscribeOptions.m_maxQos), subscriptionId,
                                            destination.m_subscribeOptions);
}

void Server::unsubscribeClient(ClientSession* clientSession, const Destination& destination) const
{
    m_subscriptionManager->unsubscribe(destination.m_topic, clientSession);
}

void Server::clear()
{
    m_clientSessionThreads.stop();
    m_subscriptionManager->clear();
    getClientSessionManager()->clear();
}

[[maybe_unused]] std::vector<CConnectionInfo> Server::getClientConnectionsInfo(const RegularExpression& matchClientId) const
{
    return getClientSessionManager()->getClientConnectionsInfo(matchClientId);
}

ClientSessionThreads Server::getClientSessionThreads(const bool encrypted)
{
    return m_clientSessionThreads.getClientSessionThreads(encrypted);
}

SClientSessionSendThread Server::findLeastLoadedSendThread(const SClientSessionSendThread& current)
{
    return m_clientSessionThreads.findLeastLoadedSendThread(current);
}

ClientSessionThreadManager::SendQueueSnapshot Server::sendQueueSnapshot()
{
    return m_clientSessionThreads.sendQueueSnapshot();
}

void Server::publishMessage(const SPublishMessage& publishMessage) const
{
    m_messageDeliveryThreads.publishMessage(publishMessage);
}

const std::set<Server*>& Server::instances()
{
    std::scoped_lock lock(m_instancesMutex);
    return m_instancesSet;
}
