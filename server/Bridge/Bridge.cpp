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

#include "Bridge.h"

#include "server/Server.h"
#include "server/Settings/Settings.h"
#include "server/Subscription/Subscription.h"
#include "server/Subscription/SubscriptionManager.h"

#include <chrono>
#include <limits>

using namespace std;
using namespace sptk;
using namespace xmq;

namespace {

// How long to wait before trying an unreachable remote broker again. Brief, because two brokers
// bridged to each other cannot both be started first: the one that starts first will always fail
// its initial attempt and should pick the connection up promptly once its peer is listening.
constexpr auto ReconnectInterval = chrono::milliseconds(500);

// A remote that is down tends to stay down for a while, and retrying twice a second buys nothing
// but a failure logged twice a second. The wait doubles after each failed attempt up to this cap,
// and returns to ReconnectInterval as soon as a connection succeeds, so a bridge still recovers
// promptly once the remote comes back.
constexpr auto MaxReconnectInterval = chrono::milliseconds(30000);

constexpr uint16_t DefaultMqttPort = 1883;

/**
 * @brief The protocol version a bridge's protocol_version names.
 *
 * 3, 4 and 5 are the three versions MQTT defines; anything else is a configuration error, and one
 * that would otherwise surface as a mysterious CONNACK from the remote, so it stops the bridge
 * with a line saying what was wrong.
 */
ProtocolVersion parseProtocolVersion(const int value)
{
    switch (value)
    {
        case 3:
            return ProtocolVersion::MqttV31;
        case 4:
            return ProtocolVersion::MqttV311;
        case 5:
            return ProtocolVersion::MqttV5;
        default:
            throw Exception("Bridge protocol_version must be 3, 4 or 5; found " + to_string(value) + ".");
    }
}

// How long to wait for the remote to confirm the bridge's inbound subscriptions. It answers at
// once under any normal load; this is only a bound on how long a broken remote can hold up the
// bridge's readiness.
constexpr auto SubscribeAckTimeout = chrono::milliseconds(5000);

// A topic is carried inbound when its direction says so. Absent direction means both ways, which
// matches how the bridge's own mode is written.
bool isInboundTopic(const CBridgeTopic& topic)
{
    const auto direction = topic.m_direction.asString();
    return direction.empty() || direction == "in" || direction == "inout";
}

bool isOutboundTopic(const CBridgeTopic& topic)
{
    const auto direction = topic.m_direction.asString();
    return direction.empty() || direction == "out" || direction == "inout";
}

String topicPrefix(const String& value)
{
    if (value.find_first_of("+#") != String::npos || value.find('\0') != String::npos)
    {
        throw Exception("Bridge topic prefixes cannot contain MQTT wildcards or NUL.");
    }
    return value;
}

} // namespace

Bridge::Bridge(Server* server, const CBridge& settings)
    : m_server(server)
    , m_settings(settings)
    , m_remoteNodeName(settings.m_node_name.asString())
    // The client logs through the server's log engine, labelled with the bridge configuration
    // entry it belongs to - node name and id, because several bridges may share a client id and
    // the shipped sample configuration does exactly that. Without a log engine the client is
    // silent, and the bridge's own view of what it sent - the one thing that separates "never
    // sent" from "sent and lost" - is invisible.
    , m_mqttClient(server->getLogEngine(),
                   "(bridge " + settings.m_node_name.asString() +
                       (settings.m_id.isNull() ? String("") : "#" + settings.m_id.asString()) + ") ")
{
    topicPrefix(m_settings.m_local_prefix.asString());
    topicPrefix(m_settings.m_remote_prefix.asString());

    // The configured client id, or one derived the way the cluster names its node connections.
    // Either way it must be stable across reconnects: a non-clean bridge session on the remote
    // broker is keyed by it.
    m_clientId = m_settings.m_client_id.isNull() ? "" : m_settings.m_client_id.asString();
    if (m_clientId.empty())
    {
        m_clientId = "bridge_" + m_server->getNodeName() + "_" + m_remoteNodeName;
    }

    // Read on the threads the broker's own clients share, not on those of every client: a slow
    // remote broker's bridge would hold back the cluster links and the other bridges.
    m_mqttClient.useBrokerThreads();

    // host_port first, then whatever addresses names: the first is the one every configuration
    // written before this option existed has, so the list starts in the order the operator reads.
    if (const auto first = m_settings.m_host_port.asString(); !first.empty())
    {
        m_addresses.push_back(first);
    }
    for (const auto& address: m_settings.m_addresses)
    {
        const auto value = String(address.asString()).trim();
        if (!value.empty())
        {
            m_addresses.push_back(value);
        }
    }
    if (m_addresses.empty())
    {
        throw Exception("Bridge '" + m_remoteNodeName + "' has no address to connect to.");
    }

    if (!m_settings.m_restart_timeout.isNull())
    {
        const auto seconds = m_settings.m_restart_timeout.asInteger();
        if (seconds < 0)
        {
            throw Exception("Bridge '" + m_remoteNodeName + "' has a negative restart_timeout.");
        }
        m_restartTimeout = chrono::seconds(seconds);
    }

    if (!m_settings.m_protocol_version.isNull())
    {
        try
        {
            m_protocolVersion = parseProtocolVersion(static_cast<int>(m_settings.m_protocol_version.asInteger()));
        }
        catch (const Exception& exception)
        {
            throw Exception("Bridge '" + m_remoteNodeName + "': " + exception.message());
        }
    }

    // Where the connection state is announced. Empty, the default, leaves the bridge silent on
    // the operator's topic: the $SYS topic is still written, but nothing there is asked for.
    if (!m_settings.m_notification_topic.isNull())
    {
        m_notificationTopic = m_settings.m_notification_topic.asString().trim();
    }

    // The Mosquitto 2.1 bridge options. Each is optional and has the Mosquitto default when
    // absent, so a bridge written before these fields existed keeps the connection it had.
    if (!m_settings.m_bridge_insecure.isNull())
    {
        m_tlsInsecure = m_settings.m_bridge_insecure.asBool();
    }
    if (!m_settings.m_bridge_alpn.isNull())
    {
        m_tlsAlpn = m_settings.m_bridge_alpn.asString().trim();
        if (m_tlsAlpn.find('\0') != String::npos)
        {
            throw Exception("Bridge '" + m_remoteNodeName + "' has bridge_alpn with an embedded NUL byte.");
        }
        constexpr size_t maxAlpnLength = 254;
        if (m_tlsAlpn.size() > maxAlpnLength)
        {
            throw Exception("Bridge '" + m_remoteNodeName + "' has bridge_alpn " +
                            to_string(m_tlsAlpn.size()) + " bytes; maximum is " +
                            to_string(maxAlpnLength) + ".");
        }
    }
    if (!m_settings.m_bridge_require_ocsp.isNull())
    {
        m_requireOcsp = m_settings.m_bridge_require_ocsp.asBool();
    }
    if (!m_settings.m_bridge_max_topic_alias.isNull())
    {
        const auto value = m_settings.m_bridge_max_topic_alias.asInteger();
        if (value < 0 || value > 65535)
        {
            throw Exception("Bridge '" + m_remoteNodeName + "' has bridge_max_topic_alias " +
                            to_string(value) + "; expected 0..65535.");
        }
        m_maxTopicAlias = static_cast<uint16_t>(value);
    }
    if (!m_settings.m_bridge_outgoing_retain.isNull())
    {
        m_outgoingRetain = m_settings.m_bridge_outgoing_retain.asBool();
    }
    if (!m_settings.m_bridge_tcp_keepalive.isNull())
    {
        const auto value = m_settings.m_bridge_tcp_keepalive.asInteger();
        if (value < 0 || value > numeric_limits<int>::max())
        {
            throw Exception("Bridge '" + m_remoteNodeName + "' has bridge_tcp_keepalive " +
                            to_string(value) + " s; expected 0.." +
                            to_string(numeric_limits<int>::max()) + ".");
        }
        if (value > 0)
        {
            m_tcpKeepAliveSeconds = static_cast<int>(value);
        }
    }
    if (!m_settings.m_bridge_tcp_user_timeout.isNull())
    {
        const auto value = m_settings.m_bridge_tcp_user_timeout.asInteger();
        if (value > numeric_limits<int>::max())
        {
            throw Exception("Bridge '" + m_remoteNodeName + "' has bridge_tcp_user_timeout " +
                            to_string(value) + " ms; maximum is " +
                            to_string(numeric_limits<int>::max()) + ".");
        }
        if (value >= 0)
        {
            m_tcpUserTimeoutMs = static_cast<int>(value);
        }
    }
}

Bridge::~Bridge()
{
    stop();
}

void Bridge::start()
{
    {
        const scoped_lock lock(m_mutex);
        if (m_thread.joinable())
        {
            return;
        }
        m_stopping = false;
    }

    m_thread = thread([this]
                      {
                          run();
                      });
}

void Bridge::stop()
{
    {
        const scoped_lock lock(m_mutex);
        if (m_stopping)
        {
            return;
        }
        m_stopping = true;
    }
    m_wakeup.notify_all();

    if (m_thread.joinable())
    {
        m_thread.join();
    }

    if (m_mqttClient.isConnected())
    {
        // Before the disconnect, while there is still a connection to send it on. A failure here
        // must not stop the rest of the shutdown - the remote may already have gone away, which
        // is precisely one of the reasons a bridge is being stopped.
        if (!m_remoteSubscriptions.empty())
        {
            try
            {
                m_mqttClient.unsubscribe(m_remoteSubscriptions);
            }
            catch (const Exception& exception)
            {
                m_server->logMessage(LogSubject::ServerConnections, LogPriority::Debug,
                                     [this, &exception]
                                     {
                                         return format("Bridge to {} could not unsubscribe on stop: {}.",
                                                       m_remoteNodeName, exception.what());
                                     });
            }
        }
        m_mqttClient.disconnect();
    }
    m_ready.store(false);
    m_remoteSubscriptions.clear();

    // Take the outbound subscriber back out of the local subscriptions. Its callback captures
    // this Bridge, so a subscription still holding it after the bridge goes away would deliver
    // into a destroyed object. Done after the thread is joined, so nothing re-subscribes behind
    // this loop.
    for (const auto& subscription: m_outboundSubscriptions)
    {
        subscription->removeSubscriptionClient(m_outboundSubscriber.get());
    }
    m_outboundSubscriptions.clear();
    m_outboundSubscriber.reset();
}

bool Bridge::isConnected() const
{
    return m_ready.load() && m_mqttClient.isConnected();
}

STCPSocket Bridge::getSocket() const
{
    return m_mqttClient.getSocket();
}

void Bridge::publishConnectionState(const bool connected)
{
    // Retained '1' connected, '0' dropped - the Mosquitto 2.1 payloads, so a Mosquitto client
    // reading either topic sees what it expects. Published through the server domain: a bridge
    // thread is not a client session, and the $SYS topic is the broker's own to write to.
    const string_view payload = connected ? "1" : "0";

    const auto publish = [this, payload](const string_view topicName)
    {
        try
        {
            auto message = make_shared<mqtt::PublishMessage>(m_server->getTopic(topicName), payload, 0, true);
            m_server->getSubscriptionManager()->publishMessage(message, MessageDomain::Server);
        }
        catch (const Exception& exception)
        {
            m_server->logMessage(LogSubject::ServerConnections, LogPriority::Warning,
                                 [this, &exception, topicName]
                                 {
                                     return format("Bridge to {}: could not publish its state on {}: {}.",
                                                   m_remoteNodeName, topicName, exception.what());
                                 });
        }
    };

    if (!m_notificationTopic.empty())
    {
        publish(m_notificationTopic);
    }
    publish("$SYS/broker/connection/" + m_clientId + "/state");

    m_server->logMessage(LogSubject::ServerConnections, LogPriority::Info,
                         [this, connected]
                         {
                             return format("Bridge to {} is {}.", m_remoteNodeName, connected ? "online" : "offline");
                         });
}

void Bridge::run()
{
    // The first wait is the configured one when there is one: a restart_timeout of five seconds
    // means the first retry comes five seconds later, not half a second and five after that.
    auto retryInterval = m_restartTimeout > chrono::milliseconds::zero() ? m_restartTimeout : ReconnectInterval;

    while (true)
    {
        {
            unique_lock lock(m_mutex);
            if (m_stopping)
            {
                return;
            }
        }

        const auto connected = m_mqttClient.isConnected() || connectAndSubscribe();
        if (!connected)
        {
            // A drop is only visible here, on the next poll after the connection went away. The
            // announce is once per change: the state is announced on the first failure and then
            // only when it moves again, so a link that stays down does not repeat itself. Outside
            // the lock: it reaches the server's own subscribers.
            bool expected = true;
            if (m_stateAnnounced.compare_exchange_strong(expected, false))
            {
                publishConnectionState(false);
            }

            {
                unique_lock lock(m_mutex);
                m_wakeup.wait_for(lock, retryInterval, [this]
                                  {
                                      return m_stopping;
                                  });
            }
            retryInterval = reconnectInterval(m_restartTimeout, retryInterval, false);
            continue;
        }

        // Connected, so the next outage starts from the short interval again.
        retryInterval = reconnectInterval(m_restartTimeout, retryInterval, true);

        // The first success, and every success after a drop, announces '1' - on the $SYS topic
        // always, on the operator's topic when one is configured. Once per change: nothing is
        // published while the link stays up, and a bridge that never connected announces nothing.
        bool expected = false;
        if (m_stateAnnounced.compare_exchange_strong(expected, true))
        {
            publishConnectionState(true);
        }

        // Connected: poll for a drop, and re-establish the subscriptions when one happens. The
        // remote may have restarted, in which case it remembers nothing about this bridge.
        unique_lock lock(m_mutex);
        m_wakeup.wait_for(lock, ReconnectInterval, [this]
                          {
                              return m_stopping;
                          });
    }
}

chrono::milliseconds Bridge::reconnectInterval(const chrono::milliseconds configured,
                                               const chrono::milliseconds current,
                                               const bool              connected)
{
    // A configured restart_timeout is the whole answer, before every attempt and after a success:
    // it exists because the operator knows how long the remote takes to come back, and a schedule
    // that grew from it would be a second opinion nobody asked for.
    if (configured > chrono::milliseconds::zero())
    {
        return configured;
    }

    if (connected)
    {
        return ReconnectInterval;
    }

    return std::min(current * 2, MaxReconnectInterval);
}

bool Bridge::connectAndSubscribe()
{
    m_ready.store(false);
    const auto& address = m_addresses[m_addressIndex % m_addresses.size()];

    auto remoteHost = make_unique<Host>(address);
    if (remoteHost->port() == 0)
    {
        remoteHost = make_unique<Host>(address, DefaultMqttPort);
    }

    const ConnectCredentials credentials(m_clientId,
                                         m_settings.m_username.asString(),
                                         m_settings.m_password.asString());

    client::ConnectParameters connectParameters;
    connectParameters.m_cleanSession = m_settings.m_clean_session.isNull() || m_settings.m_clean_session.asBool();

    // Per-bridge TLS and socket options, carried through every reconnect too because the client
    // keeps the ConnectParameters it was given.
    connectParameters.m_tlsVerifyHostName = !m_tlsInsecure;
    connectParameters.m_tlsInsecure = m_tlsInsecure;
    connectParameters.m_tlsAlpn = m_tlsAlpn;
    connectParameters.m_tlsRequireOcsp = m_requireOcsp;
    connectParameters.m_topicAliasMaximum = m_maxTopicAlias;
    connectParameters.m_tcpKeepAliveSeconds = m_tcpKeepAliveSeconds;
    connectParameters.m_tcpUserTimeoutMs = m_tcpUserTimeoutMs;

    // The bridge's own keep alive: absent leaves the client's 60 s, zero asks for none, which MQTT
    // spells as a keep alive of 0 - the remote then holds no deadline on this connection.
    if (!m_settings.m_keepalive.isNull())
    {
        const auto seconds = m_settings.m_keepalive.asInteger();
        if (seconds < 0 || seconds > 65535)
        {
            m_server->logMessage(LogSubject::ServerConnections, LogPriority::Error,
                                 [this, &connectParameters]
                                 {
                                     return format("Bridge to {}: keepalive is out of range, using {} seconds.",
                                                   m_remoteNodeName, connectParameters.m_keepAliveInterval.count());
                                 });
        }
        else
        {
            connectParameters.m_keepAliveInterval = chrono::seconds(seconds);
        }
    }

    // Largest packet the remote may build for this bridge, in bytes.
    if (!m_settings.m_max_packet_size.isNull())
    {
        const auto maxPacketSize = m_settings.m_max_packet_size.asInteger();
        if (maxPacketSize > 0)
        {
            connectParameters.m_maxPacketSize = static_cast<size_t>(maxPacketSize);
        }
    }

    // How many unacknowledged publishes this bridge will take from the remote: its Receive Maximum.
    // Absent leaves the client's default, which the remote caps at its own limit anyway.
    if (!m_settings.m_receive_maximum.isNull())
    {
        const auto receiveMaximum = m_settings.m_receive_maximum.asInteger();
        if (receiveMaximum > 0 && receiveMaximum <= 65535)
        {
            connectParameters.m_maxInflightMessages = static_cast<uint16_t>(receiveMaximum);
        }
    }

    // Tells the remote that this connection is a bridge from this node. It marks the session as a
    // bridge origin, which is what stops it echoing back messages that originated elsewhere.
    // There is nowhere to put this before MQTT 5, so an older remote simply does not get it.
    shared_ptr<MessageProperties> messageProperties;
    if (m_protocolVersion == ProtocolVersion::MqttV5)
    {
        messageProperties = make_shared<MessageProperties>();
        messageProperties->setUserProperty("origin-node", m_server->getNodeName());
    }

    // How long this bridge's session on the remote outlives a dropped link. Told rather than left
    // to the remote's default, so a bridge that is down for a while resumes where it stopped
    // instead of finding its queue discarded - which is what the setting is for. An MQTT 5
    // property, so a bridge speaking an older version has nowhere to say it and leaves it out.
    if (messageProperties && !m_settings.m_session_expiry_interval.isNull())
    {
        const auto expiry = m_settings.m_session_expiry_interval.asInteger();
        if (expiry >= 0)
        {
            messageProperties->setProperty(Property::SessionExpiryInterval, expiry);
        }
    }

    // A failed attempt at one address is a reason to try the next, and only the last one failing
    // leaves the bridge with nothing new to try - it then starts over from the first.
    const auto attemptFailed = [this, &address]
    {
        if (m_addresses.size() < 2)
        {
            return;
        }

        m_addressIndex = (m_addressIndex + 1) % m_addresses.size();
        m_server->logMessage(LogSubject::ServerConnections, LogPriority::Notice,
                             [this, &address]
                             {
                                 return format("Bridge to {}: no connection at {}, trying {}.",
                                               m_remoteNodeName, address, m_addresses[m_addressIndex]);
                             });
    };

    shared_ptr<SSLKeys> sslKeys;
    if (!m_settings.m_encrypted.isNull() && m_settings.m_encrypted.asBool())
    {
        const auto& keysData = m_settings.m_ssl_keys;

        // This node's own pair when the bridge names none: what identifies this server to the
        // remote is the same certificate whatever the link, and asking for it to be configured
        // per bridge only invites the copies to drift apart.
        const auto [nodeCertificate, nodeKey] = Settings::nodeKeyFiles();
        const auto certificateFile = keysData.m_certfile.asString().empty()
                                         ? nodeCertificate.string()
                                         : keysData.m_certfile.asString();
        const auto privateKeyFile = keysData.m_keyfile.asString().empty()
                                        ? nodeKey.string()
                                        : keysData.m_keyfile.asString();

        // The certificates of the nodes this one trusts, when the bridge names no authority of
        // its own. Between brokers there is usually no certificate authority at all: each side
        // holds the other's certificate, and a self-signed certificate vouches for itself.
        // This machine's own trust store, when the bridge asks for it: the remote's certificate
        // comes from a public authority, and there is no bundle here to keep up to date. Empty
        // paths are what SPTK reads as the system store, so nothing else has to be arranged.
        const auto useOsCerts = !m_settings.m_tls_use_os_certs.isNull() && m_settings.m_tls_use_os_certs.asBool();

        auto authorityFile = keysData.m_cafile.asString();
        if (authorityFile.empty() && !useOsCerts)
        {
            authorityFile = Settings::buildPeerCertificateBundle().string();
        }

        // Verification follows the configured depth, the same way the listeners' does - except
        // that a bridge with trusted peers and nothing said about depth verifies, because an
        // administrator who imported the remote's certificate meant it to be checked. Left
        // unverified, as this was regardless of configuration, the link is protected against
        // listening and not at all against something answering in the remote broker's place.
        auto verifyDepth = keysData.m_verify_depth.asInteger();
        if (verifyDepth == 0 && (useOsCerts || (!authorityFile.empty() && keysData.m_cafile.asString().empty())))
        {
            verifyDepth = 1;
        }
        const auto verifyMode = verifyDepth ? SSL_VERIFY_PEER : SSL_VERIFY_NONE;

        sslKeys = make_shared<SSLKeys>(privateKeyFile.c_str(), certificateFile.c_str(), "",
                                       authorityFile.c_str(), verifyMode, verifyDepth);
    }

    try
    {
        m_mqttClient.onMessage([this](const SPublishMessage& message)
                               {
                                   acceptRemoteMessage(message);
                               });

        if (const auto reasonCode = m_mqttClient.connect(*remoteHost, credentials, connectParameters,
                                                         m_protocolVersion, messageProperties, sslKeys);
            reasonCode != ReasonCode::Success)
        {
            attemptFailed();
            return false;
        }
    }
    catch (const Exception& exception)
    {
        m_server->logMessage(LogSubject::ServerConnections, LogPriority::Debug,
                             [this, &address, &exception]
                             {
                                 return format("Bridge to {} at {} not connected yet: {}.",
                                               m_remoteNodeName, address, exception.what());
                             });
        attemptFailed();
        return false;
    }

    size_t subscribedCount = 0;
    m_remoteSubscriptions.clear();
    for (const auto& topic: m_settings.m_topics)
    {
        if (!isInboundTopic(topic))
        {
            continue;
        }

        if (topic.m_pattern.asString().empty())
        {
            continue;
        }
        const auto pattern = m_settings.m_remote_prefix.asString() + topic.m_pattern.asString();

        const auto qos = topic.m_qos.isNull() ? Qos::Qos1 : static_cast<Qos>(topic.m_qos.asInteger());

        // No Local: the remote must not send back what this bridge itself published there. It is
        // the standard form of what Mosquitto's try_private asks for, it is enforced by the
        // remote rather than relying on anything this side marks, and it works against any MQTT 5
        // broker. Retain As Published: without it a retained message loses its retain flag on the
        // way across, and arrives as an ordinary one.
        auto remoteOptions = SubscriptionOptions(qos);
        remoteOptions.setNoLocal(true);
        remoteOptions.setRetainAsPublished(true);

        m_mqttClient.subscribe(Destination(client::MqttClient::getTopic(pattern), remoteOptions));
        // Remembered so stop() can take them off the remote again. A bridge session is not clean,
        // so the remote keeps whatever this bridge subscribed to: left behind, the filters of a
        // bridge that has been reconfigured or removed stay live, and the remote goes on queueing
        // for a session nothing will read.
        m_remoteSubscriptions.emplace_back(client::MqttClient::getTopic(pattern), remoteOptions);
        ++subscribedCount;
    }

    subscribeOutboundTopics();

    // The remote routes matching messages here only once it has processed each SUBSCRIBE, and the
    // SUBACK is what says it has. Announcing the bridge as connected before them was a promise it
    // could not keep: a message published at that instant went nowhere, which the first bridge
    // test after a fresh start occasionally saw.
    for (size_t acknowledged = 0; acknowledged < subscribedCount; ++acknowledged)
    {
        if (!m_mqttClient.waitForSubscribeAck(SubscribeAckTimeout))
        {
            m_server->logMessage(LogSubject::ServerConnections, LogPriority::Warning,
                                 [this, acknowledged, subscribedCount]
                                 {
                                     return format("Bridge to {}: {} of {} subscription(s) not acknowledged.",
                                                   m_remoteNodeName, subscribedCount - acknowledged, subscribedCount);
                                 });
            break;
        }
    }

    m_ready.store(true);

    m_server->logMessage(LogSubject::ServerConnections, LogPriority::Info,
                         [this, &remoteHost, subscribedCount]
                         {
                             return format("Bridge to {} ({}) connected, {} inbound topic(s).",
                                           m_remoteNodeName, remoteHost->toString(), subscribedCount);
                         });

    return true;
}

void Bridge::subscribeOutboundTopics()
{
    if (const auto mode = m_settings.m_mode.asString();
        mode != "out" && mode != "inout")
    {
        return;
    }

    // Subscribe once, on the first successful connection: the local subscription is independent
    // of the remote connection and must not be duplicated when the bridge reconnects.
    if (m_outboundSubscriber)
    {
        return;
    }

    m_outboundSubscriber = make_shared<BridgeSubscriber>("bridge_out_" + m_clientId, m_remoteNodeName,
                                                         [this](const SPublishMessage& message)
                                                         {
                                                             forwardToRemote(message);
                                                         });

    size_t outboundCount = 0;
    for (const auto& topic: m_settings.m_topics)
    {
        if (!isOutboundTopic(topic))
        {
            continue;
        }

        if (topic.m_pattern.asString().empty())
        {
            continue;
        }
        const auto pattern = m_settings.m_local_prefix.asString() + topic.m_pattern.asString();

        const auto qos = topic.m_qos.isNull() ? Qos::Qos1 : static_cast<Qos>(topic.m_qos.asInteger());

        // Retain As Published on the local side too, so a retained message keeps its retain flag
        // when it is handed to this subscriber and goes out to the remote still retained. No
        // Local has nothing to do here: it compares the publisher against the subscriber's own
        // client id, and this subscriber never publishes.
        auto localOptions = SubscriptionOptions(qos);
        localOptions.setRetainAsPublished(true);

        auto subscription = m_server->getSubscriptionManager()->subscribe(m_server->getTopic(pattern), m_outboundSubscriber,
                                                                          qos, 0, localOptions);
        if (subscription)
        {
            m_outboundSubscriptions.push_back(std::move(subscription));
        }
        ++outboundCount;
    }

    m_server->logMessage(LogSubject::ServerConnections, LogPriority::Info,
                         [this, outboundCount]
                         {
                             return format("Bridge to {} forwarding {} outbound topic(s).",
                                           m_remoteNodeName, outboundCount);
                         });
}

void Bridge::forwardToRemote(const SPublishMessage& message)
{
    if (!message || !m_mqttClient.isConnected())
    {
        return;
    }

    try
    {
        const auto local = m_settings.m_local_prefix.asString();
        const auto remote = m_settings.m_remote_prefix.asString();
        if (local.empty() && remote.empty())
        {
            m_mqttClient.publish(*message, message->destination(), m_outgoingRetain);
            return;
        }
        const string_view name = message->destination()->fullName();
        if (!name.starts_with(local))
        {
            return;
        }
        const auto mapped = remote + string(name.substr(local.size()));
        if (!mapped.empty() && mapped.size() <= 65535)
        {
            m_mqttClient.publish(*message, client::MqttClient::getTopic(mapped), m_outgoingRetain);
        }
    }
    catch (const Exception& exception)
    {
        m_server->logMessage(LogSubject::ServerConnections, LogPriority::Error,
                             [this, &exception]
                             {
                                 return format("Bridge to {} could not forward a message: {}.",
                                               m_remoteNodeName, exception.what());
                             });
    }
}

void Bridge::acceptRemoteMessage(const SPublishMessage& message) const
{
    if (!message)
    {
        return;
    }

    // The message was decoded by the bridge's own client, which keeps a topic manager of its own,
    // so its destination is a different Topic object than the server's one of the same name.
    // Subscriptions are keyed by topic pointer: left as it arrived, the message is filed under a
    // subscription beside the one local subscribers hold. Live delivery does not notice - the
    // whole group for the topic is visited - but the retained message would be kept where nobody
    // ever looks for it, and the topic counted twice.
    const auto local = m_settings.m_local_prefix.asString();
    const auto remote = m_settings.m_remote_prefix.asString();
    const string_view name = message->destination()->fullName();
    if (!name.starts_with(remote))
    {
        return;
    }
    const auto mapped = local + string(name.substr(remote.size()));
    if (mapped.empty() || mapped.size() > 65535)
    {
        return;
    }
    message->setDestination(m_server->getTopic(mapped));

    // Stamping the source node is what marks this as bridged traffic: Subscription::deliverTo()
    // refuses to hand a message with a source node to a bridge subscription, so it cannot travel
    // back the way it came.
    message->setSender(m_remoteNodeName);
    message->setSourceNode(m_remoteNodeName);

    m_server->logMessage(LogSubject::ServerConnections, LogPriority::Debug,
                         [this, &message]
                         {
                             return format("Bridge from {} carried a message on {}{}.",
                                           m_remoteNodeName, message->destination()->fullName(),
                                           message->isRetain() ? " (retained)" : "");
                         });

    m_server->publishMessage(message);
}
