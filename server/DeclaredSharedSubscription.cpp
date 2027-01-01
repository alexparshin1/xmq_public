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

#include "DeclaredSharedSubscription.h"

#include "Server.h"
#include "Subscription/Subscription.h"
#include "base/MessageProperties.h"
#include "common/mqtt/PublishMessage.h"
#include "storage/StorageBackend.h"

#include <algorithm>
#include <cstring>

using namespace std;
using namespace sptk;
using namespace xmq;

namespace {

void appendU32(Buffer& buffer, const uint32_t value)
{
    buffer.append(value);
}

bool takeU32(const uint8_t*& cursor, const uint8_t* end, uint32_t& value)
{
    if (static_cast<size_t>(end - cursor) < sizeof(uint32_t))
    {
        return false;
    }
    memcpy(&value, cursor, sizeof(uint32_t));
    cursor += sizeof(uint32_t);
    return true;
}

bool takeBytes(const uint8_t*& cursor, const uint8_t* end, const uint8_t*& data, uint32_t& size)
{
    if (!takeU32(cursor, end, size) || static_cast<size_t>(end - cursor) < size)
    {
        return false;
    }
    data = cursor;
    cursor += size;
    return true;
}

Buffer packDeclaredMessage(const PublishMessage& message, const Qos qos, const bool retain)
{
    Buffer buffer;
    const auto topic = string(message.destination()->fullName());
    appendU32(buffer, static_cast<uint32_t>(topic.size()));
    buffer.append(topic.data(), topic.size());
    appendU32(buffer, message.payloadSize());
    buffer.append(message.payloadData(), message.payloadSize());
    const uint8_t flags = static_cast<uint8_t>(qos) | (retain ? 0x80u : 0u);
    buffer.append(flags);
    const auto properties = message.getProperties();
    if (properties)
    {
        buffer.append(uint8_t {1});
        const auto expected = properties->expectedSize();
        appendU32(buffer, expected);
        const auto tail = buffer.data() + buffer.bytes();
        buffer.bytes(buffer.bytes() + expected);
        uint8_t* writer = tail;
        properties->write(writer, {});
    }
    else
    {
        buffer.append(uint8_t {0});
    }
    return buffer;
}

bool unpackDeclaredMessage(Server* server, const Buffer& buffer, const MessageId recordId,
                           SMessage& message, Qos& qos, bool& retain)
{
    const auto* cursor = reinterpret_cast<const uint8_t*>(buffer.c_str());
    const auto* end = cursor + buffer.bytes();
    uint32_t    topicSize = 0;
    const uint8_t* topicData = nullptr;
    if (!takeBytes(cursor, end, topicData, topicSize))
    {
        return false;
    }
    const string topic(topicData, topicData + topicSize);
    uint32_t      payloadSize = 0;
    const uint8_t* payloadData = nullptr;
    if (!takeBytes(cursor, end, payloadData, payloadSize))
    {
        return false;
    }
    if (cursor >= end)
    {
        return false;
    }
    const uint8_t flags = *cursor++;
    qos = static_cast<Qos>(flags & 0x03u);
    retain = (flags & 0x80u) != 0;
    if (cursor >= end)
    {
        return false;
    }
    const uint8_t hasProperties = *cursor++;
    auto published = make_shared<mqtt::PublishMessage>(server->getTopic(topic),
                                                       string_view(reinterpret_cast<const char*>(payloadData), payloadSize),
                                                       recordId, retain);
    if (hasProperties)
    {
        const uint8_t* props = nullptr;
        uint32_t       propsSize = 0;
        if (!takeBytes(cursor, end, props, propsSize))
        {
            return false;
        }
        auto properties = make_shared<MessageProperties>();
        properties->read(props, propsSize);
        published->setProperties(properties);
    }
    published->setQos(qos);
    message = published;
    return true;
}

} // namespace

DeclaredSharedClient::DeclaredSharedClient(Server* server, MqttAddonDeclaredSubscription config)
    : m_server(server)
    , m_config(std::move(config))
    , m_clientId("$xmq-declared$" + m_config.fullFilter)
    , m_queue(make_shared<MessageQueue>(32768, [](const SMessageDispatch&) {}, server ? server->getBrokerMemory() : nullptr))
{
    m_queue->setQueueLimits(static_cast<uint32_t>(m_config.maxMessages), 0);
}

void DeclaredSharedClient::updateConfig(const MqttAddonDeclaredSubscription& config)
{
    const scoped_lock lock(m_mutex);
    m_config = config;
    m_queue->setQueueLimits(static_cast<uint32_t>(m_config.maxMessages), 0);
}

void DeclaredSharedClient::subscribedTo(const shared_ptr<Subscription>& subscription, Qos, SubscriptionOptions)
{
    const scoped_lock lock(m_mutex);
    m_subscription = subscription;
}

void DeclaredSharedClient::unsubscribedFrom(const Subscription& subscription)
{
    const scoped_lock lock(m_mutex);
    if (auto current = m_subscription.lock(); !current || current.get() == &subscription)
    {
        m_subscription.reset();
    }
}

void DeclaredSharedClient::onMessage(MessageCallback messageCallback)
{
    const scoped_lock lock(m_mutex);
    m_messageCallback = std::move(messageCallback);
}

string DeclaredSharedClient::storageKey(const MessageId deliveryId) const
{
    return string(); // unused; keys are built through storage::key
}

void DeclaredSharedClient::persist(const MessageId deliveryId, const SMessage& message, const Qos qos, const bool retain)
{
    const auto backend = m_server ? m_server->getStorageBackend() : nullptr;
    if (!backend || !backend->persistent() || deliveryId == 0)
    {
        return;
    }
    const auto published = dynamic_pointer_cast<mqtt::PublishMessage>(message);
    if (!published)
    {
        return;
    }
    try
    {
        const auto record = packDeclaredMessage(*published, qos, retain);
        backend->put(storage::key(RecordKind::SessionMessage, {m_clientId, to_string(deliveryId)}), record);
    }
    catch (const Exception&)
    {
    }
}

void DeclaredSharedClient::removeStored(const MessageId deliveryId)
{
    const auto backend = m_server ? m_server->getStorageBackend() : nullptr;
    if (!backend || !backend->persistent() || deliveryId == 0)
    {
        return;
    }
    try
    {
        backend->erase(storage::key(RecordKind::SessionMessage, {m_clientId, to_string(deliveryId)}), {});
    }
    catch (const Exception&)
    {
    }
}

void DeclaredSharedClient::removeAllStored()
{
    const auto backend = m_server ? m_server->getStorageBackend() : nullptr;
    if (!backend || !backend->persistent())
    {
        return;
    }
    try
    {
        vector<RecordKey> keys;
        backend->forEach(storage::keyPrefix(RecordKind::SessionMessage, {m_clientId}),
                         [&keys](const RecordKey& key, const RecordData&)
                         {
                             keys.push_back(key);
                         });
        if (!keys.empty())
        {
            backend->eraseBatch(keys);
        }
    }
    catch (const Exception&)
    {
    }
}

void DeclaredSharedClient::clearQueue()
{
    const scoped_lock lock(m_mutex);
    m_queue->clear();
    removeAllStored();
}

void DeclaredSharedClient::restoreStoredMessages()
{
    const auto backend = m_server ? m_server->getStorageBackend() : nullptr;
    if (!backend || !backend->persistent())
    {
        return;
    }

    struct Stored
    {
        MessageId id;
        RecordData data;
    };
    vector<Stored> records;
    try
    {
        backend->forEach(storage::keyPrefix(RecordKind::SessionMessage, {m_clientId}),
                         [&records](const RecordKey& key, const RecordData& data)
                         {
                             const auto parsed = storage::parseKey(key);
                             if (parsed.parts.size() != 2)
                             {
                                 return;
                             }
                             try
                             {
                                 records.push_back({static_cast<MessageId>(stoul(parsed.parts[1])), data});
                             }
                             catch (const exception&)
                             {
                             }
                         });
    }
    catch (const Exception&)
    {
        return;
    }
    sort(records.begin(), records.end(), [](const Stored& a, const Stored& b) { return a.id < b.id; });

    const scoped_lock lock(m_mutex);
    for (const auto& record: records)
    {
        SMessage message;
        Qos      qos = Qos::Qos1;
        bool     retain = false;
        if (!unpackDeclaredMessage(m_server, record.data, record.id, message, qos, retain) || qos == Qos::Qos0)
        {
            removeStored(record.id);
            continue;
        }
        auto dispatch = make_shared<MessageDispatch>(message, qos, record.id, retain, SubscriptionIdSet {});
        m_queue->restoreMessage(dispatch);
    }
    // Restored records sit in the waiting list; move them into the in-flight map so that new
    // messages queue behind them in delivery-id order.
    m_queue->sendWaitingMessages([](const SMessageDispatch&) {});
    m_queue->setQueueLimits(static_cast<uint32_t>(m_config.maxMessages), 0);
}

void DeclaredSharedClient::pruneExpired()
{
    vector<SMessageDispatch> expired;
    {
        const scoped_lock lock(m_mutex);
        uint32_t         secondsUntilNext = 0;
        m_queue->removeExpiredMessages(secondsUntilNext, true, &expired);
        for (const auto& dispatch: expired)
        {
            removeStored(dispatch->m_deliveryId);
        }
    }
    for (const auto& dispatch: expired)
    {
        const auto& message = dispatch->m_message;
        if (m_server)
        {
            m_server->reportExpiredMessage(message, dispatch->m_flags.getQos(), m_clientId,
                                           "shared subscription", m_config.fullFilter);
        }
    }
}

MessageId DeclaredSharedClient::postMessage(const SMessage& message, const Qos qos, const SubscriptionIdSet& subscriptionIds,
                                            const bool retain)
{
    if (!message || !message->is(Message::Type::Publish))
    {
        return 0;
    }
    const auto published = dynamic_pointer_cast<mqtt::PublishMessage>(message);
    if (!published)
    {
        return 0;
    }
    pruneExpired();

    SMessage stored = message;
    MqttAddonDeclaredSubscription config;
    {
        const scoped_lock lock(m_mutex);
        config = m_config;
    }
    if (config.expirySeconds > 0)
    {
        auto copy = make_shared<mqtt::PublishMessage>(*published);
        SMessageProperties properties;
        if (const auto original = published->getProperties())
        {
            properties = original->clone();
        }
        else
        {
            properties = make_shared<MessageProperties>();
        }
        properties->setProperty(Property::MessageExpiryInterval, static_cast<int64_t>(config.expirySeconds));
        copy->setProperties(properties);
        stored = copy;
    }

    // A declared subscription queues before any member exists, so QoS 0 is stored at QoS 1 in
    // the queue and reduced to the member's granted QoS when it drains.
    const Qos queuedQos = qos == Qos::Qos0 ? Qos::Qos1 : qos;

    MessageId id = 0;
    string    sharedFilter;
    {
        const scoped_lock lock(m_mutex);
        auto dispatch = make_shared<MessageDispatch>(stored, queuedQos, 0, retain, subscriptionIds);
        id = m_queue->queueMessage(dispatch);
        if (id != 0)
        {
            persist(id, stored, queuedQos, retain);
        }
        else
        {
            sharedFilter = m_config.fullFilter;
        }
    }
    if (id == 0)
    {
        if (m_server)
        {
            m_server->reportDroppedMessage(message, qos, m_clientId, "shared_subscription_queue_full",
                                           "shared subscription", sharedFilter);
        }
        return 0;
    }
    return id;
}

void DeclaredSharedClient::onSharedMemberJoined(const Subscription& subscription,
                                                const shared_ptr<ISubscriptionClient>& member)
{
    if (!member || member->isDeclaredSubscription() || member.get() == this)
    {
        return;
    }
    (void) subscription;
    const auto self = m_subscription.lock();
    if (!self || self.get() != &subscription)
    {
        return;
    }
    drainTo(self, member);
}

void DeclaredSharedClient::drainTo(const shared_ptr<Subscription>& subscription,
                                   const shared_ptr<ISubscriptionClient>& member)
{
    if (!subscription || !member || member->isDeclaredSubscription())
    {
        return;
    }
    pruneExpired();

    vector<SMessageDispatch> taken;
    {
        const scoped_lock lock(m_mutex);
        taken = m_queue->takeDeliveries([](const SMessageDispatch&) { return true; });
        for (const auto& dispatch: taken)
        {
            removeStored(dispatch->m_deliveryId);
        }
    }
    if (taken.empty())
    {
        return;
    }

    Qos      memberQos = Qos::Qos2;
    uint32_t subscriptionId = 0;
    if (const auto* details = subscription->sessionSubscription(member))
    {
        memberQos = details->qos();
        subscriptionId = details->subscriptionId();
    }
    const SubscriptionIdSet ids = subscriptionId != 0 ? SubscriptionIdSet {subscriptionId} : SubscriptionIdSet {};
    const vector<weak_ptr<Subscription>> shared {subscription};

    for (const auto& dispatch: taken)
    {
        Qos deliveryQos = dispatch->m_flags.getQos();
        if (deliveryQos > memberQos)
        {
            deliveryQos = memberQos;
        }
        if (deliveryQos == Qos::Invalid)
        {
            deliveryQos = Qos::Qos0;
        }
        member->postMessage(dispatch->m_message, deliveryQos, ids, false, shared);
    }
}
