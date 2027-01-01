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

#include "Server.h"

#include "DeclaredSharedSubscription.h"
#include "base/MessageProperties.h"
#include "common/mqtt/PublishMessage.h"

#include <chrono>
#include <cstdio>
#include <ctime>
#include <format>
#include <ranges>
#include <regex>
#include <sstream>
#include <unordered_set>

using namespace std;
using namespace sptk;
using namespace xmq;

namespace {

int64_t nowEpochMs()
{
    return chrono::duration_cast<chrono::milliseconds>(chrono::system_clock::now().time_since_epoch()).count();
}

string isoTimestampNow()
{
    const auto now = chrono::system_clock::now();
    const auto ms = chrono::duration_cast<chrono::milliseconds>(now.time_since_epoch()).count() % 1000;
    const time_t seconds = chrono::system_clock::to_time_t(now);
    tm           utc {};
#ifdef _WIN32
    gmtime_s(&utc, &seconds);
#else
    gmtime_r(&seconds, &utc);
#endif
    char buffer[64];
    strftime(buffer, sizeof(buffer), "%Y-%m-%dT%H:%M:%S", &utc);
    return format("{}.{:03d}Z", buffer, static_cast<int>(ms));
}

string jsonEscape(const string_view text)
{
    string out;
    out.reserve(text.size() + 8);
    for (const char c: text)
    {
        switch (c)
        {
            case '"': out += "\\\""; break;
            case '\\': out += "\\\\"; break;
            case '\n': out += "\\n"; break;
            case '\r': out += "\\r"; break;
            case '\t': out += "\\t"; break;
            default:
                if (static_cast<unsigned char>(c) < 0x20)
                {
                    out += format("\\u{:04x}", static_cast<unsigned>(static_cast<unsigned char>(c)));
                }
                else
                {
                    out.push_back(c);
                }
                break;
        }
    }
    return out;
}

bool isDroppedOriginCandidate(const string_view topic)
{
    return !topic.empty() && topic[0] != '$';
}

bool isDeadOriginCandidate(const string_view topic)
{
    if (topic.empty())
    {
        return false;
    }
    if (topic.starts_with("$client-events/"))
    {
        return true;
    }
    if (topic[0] == '$')
    {
        return false;
    }
    return true;
}

shared_ptr<MessageProperties> analyticalProperties(const PublishMessage& source)
{
    auto properties = make_shared<MessageProperties>();
    if (const auto original = source.getProperties())
    {
        original->forEachUserProperty([&properties](const string_view name, const string_view value)
                                      {
                                          properties->setUserProperty(name, value);
                                      });
    }
    return properties;
}

} // namespace

void Server::reloadMqttAddonsConfig()
{
    MqttAddonsConfig config;
    try
    {
        if (const auto settings = getSettings())
        {
            config = mqttAddonsConfigFrom(*settings);
        }
    }
    catch (const exception& e)
    {
        logMessage(LogSubject::ServerEvents, LogPriority::Error,
                   string("MQTT add-ons configuration invalid: ") + e.what());
    }

    const auto snapshot = make_shared<const MqttAddonsConfig>(config);
    m_mqttAddonsConfig.store(snapshot);

    vector<shared_ptr<DeclaredSharedClient>> removed;
    vector<pair<shared_ptr<DeclaredSharedClient>, MqttAddonDeclaredSubscription>> added;
    {
        const scoped_lock lock(m_declaredMutex);
        unordered_set<string> wanted;
        for (const auto& declared: config.declared)
        {
            wanted.insert(declared.fullFilter);
        }
        for (auto it = m_declaredSubscriptions.begin(); it != m_declaredSubscriptions.end();)
        {
            if (!wanted.contains(it->first))
            {
                removed.push_back(it->second);
                it = m_declaredSubscriptions.erase(it);
            }
            else
            {
                ++it;
            }
        }
        for (const auto& declared: config.declared)
        {
            if (const auto it = m_declaredSubscriptions.find(declared.fullFilter); it != m_declaredSubscriptions.end())
            {
                it->second->updateConfig(declared);
                continue;
            }
            auto client = make_shared<DeclaredSharedClient>(this, declared);
            m_declaredSubscriptions.emplace(declared.fullFilter, client);
            added.emplace_back(client, declared);
        }
    }

    for (const auto& client: removed)
    {
        if (const auto topic = getTopic(client->config().fullFilter))
        {
            getSubscriptionManager()->unsubscribe(topic, client.get());
        }
        client->clearQueue();
    }

    const auto backend = getStorageBackend();
    for (const auto& [client, declared]: added)
    {
        (void) getSubscriptionManager()->subscribe(getTopic(declared.fullFilter), client,
                                                   static_cast<Qos>(declared.qos), 0,
                                                   SubscriptionOptions(static_cast<Qos>(declared.qos)));
        if (backend && backend->persistent() && backend->isConnected())
        {
            client->restoreStoredMessages();
        }
    }
}

void Server::restoreDeclaredSubscriptions() const
{
    vector<shared_ptr<DeclaredSharedClient>> clients;
    {
        const scoped_lock lock(m_declaredMutex);
        for (const auto& client: views::values(m_declaredSubscriptions))
        {
            clients.push_back(client);
        }
    }
    for (const auto& client: clients)
    {
        client->restoreStoredMessages();
    }
}

void Server::reportDroppedMessage(const SMessage& message, const Qos qos, const string_view clientId,
                                  const string_view reason, const string_view origin,
                                  const string_view sharedSubscription)
{
    const auto config = mqttAddonsConfig();
    if (!config || !config->droppedEnabled)
    {
        return;
    }
    const auto published = dynamic_pointer_cast<PublishMessage>(message);
    if (!published || !published->destination())
    {
        return;
    }
    const string originalTopic(published->destination()->fullName());
    if (!isDroppedOriginCandidate(originalTopic))
    {
        return;
    }
    const string eventTopic = "$dropped/" + originalTopic;
    if (eventTopic.size() > 65535)
    {
        return;
    }
    auto properties = analyticalProperties(*published);
    properties->setUserProperty("hmq-drop-timestamp", isoTimestampNow());
    properties->setUserProperty("hmq-drop-origin", origin);
    if (!clientId.empty())
    {
        properties->setUserProperty("hmq-drop-client", clientId);
    }
    if (!sharedSubscription.empty())
    {
        properties->setUserProperty("hmq-drop-shared-subscription", sharedSubscription);
    }
    properties->setUserProperty("hmq-drop-reason", dropReasonName(reason));
    properties->setUserProperty("hmq-drop-topic", originalTopic);
    properties->setUserProperty("hmq-drop-qos", to_string(static_cast<int>(qos)));

    auto event = make_shared<mqtt::PublishMessage>(getTopic(eventTopic), published->payload(), 0, false);
    event->setQos(Qos::Qos0);
    event->setProperties(properties);
    event->setSender(published->getSender());
    getSubscriptionManager()->publishMessage(event, MessageDomain::Server);
}

void Server::reportExpiredMessage(const SMessage& message, const Qos qos, const string_view clientId,
                                  const string_view origin, const string_view sharedSubscription)
{
    const auto config = mqttAddonsConfig();
    if (!config || !config->expiredEnabled)
    {
        return;
    }
    const auto published = dynamic_pointer_cast<PublishMessage>(message);
    if (!published || !published->destination())
    {
        return;
    }
    const string originalTopic(published->destination()->fullName());
    if (!isDroppedOriginCandidate(originalTopic))
    {
        return;
    }
    const string eventTopic = "$expired/" + originalTopic;
    if (eventTopic.size() > 65535)
    {
        return;
    }
    auto properties = analyticalProperties(*published);
    properties->setUserProperty("hmq-exp-timestamp", isoTimestampNow());
    properties->setUserProperty("hmq-exp-origin", origin);
    if (!clientId.empty())
    {
        properties->setUserProperty("hmq-exp-client", clientId);
    }
    if (!sharedSubscription.empty())
    {
        properties->setUserProperty("hmq-exp-shared-subscription", sharedSubscription);
    }
    properties->setUserProperty("hmq-exp-topic", originalTopic);
    properties->setUserProperty("hmq-exp-qos", to_string(static_cast<int>(qos)));

    auto event = make_shared<mqtt::PublishMessage>(getTopic(eventTopic), published->payload(), 0, false);
    event->setQos(Qos::Qos0);
    event->setProperties(properties);
    event->setSender(published->getSender());
    getSubscriptionManager()->publishMessage(event, MessageDomain::Server);
}

void Server::reportDeadMessage(const SPublishMessage& message, const string_view origin,
                               const string_view clientId)
{
    const auto config = mqttAddonsConfig();
    if (!config || !config->deadEnabled || !message || !message->destination())
    {
        return;
    }
    const string originalTopic(message->destination()->fullName());
    if (!isDeadOriginCandidate(originalTopic))
    {
        return;
    }
    const string eventTopic = "$dead/" + originalTopic;
    if (eventTopic.size() > 65535)
    {
        return;
    }
    auto properties = analyticalProperties(*message);
    properties->setUserProperty("hmq-dead-timestamp", isoTimestampNow());
    properties->setUserProperty("hmq-dead-origin", origin);
    if (!clientId.empty())
    {
        properties->setUserProperty("hmq-dead-client", clientId);
    }
    properties->setUserProperty("hmq-dead-topic", originalTopic);
    properties->setUserProperty("hmq-dead-qos", to_string(static_cast<int>(message->getQos())));

    auto event = make_shared<mqtt::PublishMessage>(getTopic(eventTopic), message->payload(), 0, false);
    event->setQos(Qos::Qos0);
    event->setProperties(properties);
    event->setSender(message->getSender());
    getSubscriptionManager()->publishMessage(event, MessageDomain::Server);
}

void Server::reportClientLifecycleEvent(const MqttAddonLifecycleEvent& event)
{
    const auto config = mqttAddonsConfig();
    if (!config || !config->lifecycleEnabled)
    {
        return;
    }

    string payload;
    {
        ostringstream json;
        json << "{\"eventType\":\"" << (event.connected ? "CONNECTED" : "DISCONNECTED") << "\"";
        json << ",\"timestamp\":" << nowEpochMs();
        if (!event.sourceIp.empty())
        {
            json << ",\"sourceIp\":\"" << jsonEscape(event.sourceIp) << "\"";
        }
        json << ",\"clientId\":\"" << jsonEscape(event.clientId) << "\"";
        json << ",\"clientIdBrokerAssigned\":" << (event.clientIdBrokerAssigned ? "true" : "false");
        if (!event.nodeIp.empty())
        {
            json << ",\"nodeIp\":\"" << jsonEscape(event.nodeIp) << "\"";
        }
        if (event.listenerPort != 0)
        {
            json << ",\"listenerPort\":" << event.listenerPort;
        }
        json << ",\"tlsConnection\":" << (event.tlsConnection ? "true" : "false");
        json << ",\"mqttVersion\":" << event.mqttVersion;
        if (!event.username.empty())
        {
            json << ",\"username\":\"" << jsonEscape(event.username) << "\"";
        }
        if (!event.userProperties.empty())
        {
            json << ",\"userProperties\":{";
            bool first = true;
            for (const auto& [name, value]: event.userProperties)
            {
                if (!first)
                {
                    json << ',';
                }
                first = false;
                json << "\"" << jsonEscape(name) << "\":\"" << jsonEscape(value) << "\"";
            }
            json << "}";
        }
        if (!event.connected)
        {
            json << ",\"disconnectInitiator\":\"" << jsonEscape(event.disconnectInitiator) << "\"";
            json << ",\"disconnectReasonCode\":\"" << jsonEscape(event.disconnectReasonCode) << "\"";
            json << ",\"timeElapsedSinceConnect\":" << event.timeElapsedSinceConnectMs;
        }
        json << "}";
        payload = json.str();
    }

    struct Target
    {
        string group;
        string identifierType;
        string identifierValue;
    };
    vector<Target> targets;
    bool           inNamedGroup = false;
    const auto     valueFor = [&event](const string& type) -> string
    {
        return type == "username" ? event.username : event.clientId;
    };
    for (const auto& group: config->groups)
    {
        const string value = valueFor(group.identifierType);
        if (value.empty())
        {
            continue;
        }
        bool matches = false;
        for (const auto& expression: group.regexes)
        {
            if (regex_match(value, expression))
            {
                matches = true;
                break;
            }
        }
        if (matches)
        {
            inNamedGroup = true;
            targets.push_back({group.name, group.identifierType, value});
        }
    }
    if (config->allEnabled)
    {
        if (const string value = valueFor(config->lifecycleIdentifier); !value.empty())
        {
            targets.push_back({"all", config->lifecycleIdentifier, value});
        }
    }
    if (config->remainingEnabled && !inNamedGroup)
    {
        if (const string value = valueFor(config->lifecycleIdentifier); !value.empty())
        {
            targets.push_back({"remaining", config->lifecycleIdentifier, value});
        }
    }

    for (const auto& target: targets)
    {
        const string topic = "$client-events/" + target.group + "/" + target.identifierType + "/" +
                             encodeLifecycleIdentifier(target.identifierValue);
        if (topic.size() > 65535)
        {
            continue;
        }
        auto message = make_shared<mqtt::PublishMessage>(getTopic(topic), payload, 0, false);
        message->setQos(Qos::Qos1);
        const auto delivered = getSubscriptionManager()->publishMessage(message, MessageDomain::Server);
        if (delivered == 0)
        {
            reportDeadMessage(message, "broker", event.clientId);
        }
    }
}
