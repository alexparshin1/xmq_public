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

#include "MessageQueue.h"
#include "AckMessage.h"

#include <ranges>

using namespace std;
using namespace sptk;

using namespace xmq;

MessageQueue::MessageQueue(const uint16_t maxInflightMessages, ForwardMessage forwardMessage,
                           std::shared_ptr<BrokerMemory> brokerMemory)
    : m_maxInflightMessages(maxInflightMessages > 0 ? maxInflightMessages : 32768)
    , m_brokerMemory(std::move(brokerMemory))
    , m_forwardMessage(std::move(forwardMessage))
{
    if (m_forwardMessage == nullptr)
    {
        throw invalid_argument("forwardMessage is null");
    }
}

namespace
{
/// What one queued publication costs, as the queue limit counts it: its payload and the topic it
/// names. Not the object's size in memory - that is the allocator's business and differs between
/// platforms - so that the same configuration means the same number of bytes everywhere.
uint64_t messageBytes(const SMessageDispatch& messageDispatch)
{
    const auto publish = messageDispatch->getPublishMessage();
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
} // namespace

/// What one queue holds, in the session's counter and in the broker's: both move together so they
/// cannot disagree. The broker counter's `remove()` saturates; this one clamps to zero the way it
/// did before the broker counter existed.
void MessageQueue::addQueuedMessage(const uint64_t bytes)
{
    m_queuedBytes += bytes;
    if (m_brokerMemory)
    {
        m_brokerMemory->add(bytes);
        m_brokerMemory->addMessage();
    }
}

void MessageQueue::removeQueuedMessage(const uint64_t bytes, const uint64_t messages)
{
    m_queuedBytes -= std::min(m_queuedBytes, bytes);
    if (m_brokerMemory)
    {
        m_brokerMemory->remove(bytes);
        m_brokerMemory->removeMessage(messages);
    }
}

MessageQueue::~MessageQueue()
{
    const scoped_lock lock(m_mutex);
    // Whatever is still held leaves with the queue: the broker counters must not keep bytes or
    // messages for a session that no longer exists.
    const auto heldMessages = m_inflightMessages.size() + waitingCount();
    m_waitingMessages.reset();
    m_inflightMessages.clear();
    removeQueuedMessage(m_queuedBytes, heldMessages);
}

MessageQueue::WaitingMessages& MessageQueue::waitingMessages()
{
    if (!m_waitingMessages)
    {
        m_waitingMessages = make_unique<WaitingMessages>();
    }
    return *m_waitingMessages;
}

size_t MessageQueue::waitingCount() const
{
    return m_waitingMessages ? m_waitingMessages->size() : 0;
}

void MessageQueue::setMaxInflightMessages(const uint16_t maxInflightMessages)
{
    m_maxInflightMessages = maxInflightMessages > 0 ? maxInflightMessages : 32768;
}

void MessageQueue::setMaxInflightBytes(const uint64_t maxInflightBytes)
{
    m_maxInflightBytes = maxInflightBytes;
}

void MessageQueue::setQueueLimits(const uint32_t maxMessages, const uint64_t maxBytes)
{
    m_maxQueuedMessages = maxMessages;
    m_maxQueuedBytes = maxBytes;
}

uint64_t MessageQueue::droppedMessages() const
{
    return m_droppedMessages.load(std::memory_order_relaxed);
}

bool MessageQueue::exceedsLimitsUnlocked(const uint64_t messageBytes) const
{
    // In flight and waiting alike: a message the client has not acknowledged is held by this
    // session just as one behind the window is, and the memory it costs is the same.
    const auto held = m_inflightMessages.size() + waitingCount() + m_reservedMessages;

    if (const auto maxMessages = m_maxQueuedMessages.load(std::memory_order_relaxed);
        maxMessages > 0 && held >= maxMessages)
    {
        return true;
    }

    const auto maxBytes = m_maxQueuedBytes.load(std::memory_order_relaxed);
    return maxBytes > 0 && messageBytes != 0 && m_queuedBytes + m_reservedBytes + messageBytes > maxBytes;
}

bool MessageQueue::canStartInflightUnlocked(const uint64_t messageBytes) const
{
    if (m_maxInflightMessages > 0 && m_inflightMessages.size() >= m_maxInflightMessages)
    {
        return false;
    }

    const auto maxBytes = m_maxInflightBytes.load(std::memory_order_relaxed);
    if (maxBytes == 0 || m_inflightMessages.empty())
    {
        // An empty window always takes one message, even one larger than the byte limit: refusing
        // it would leave it waiting for room that can never be freed, because nothing is in flight.
        return true;
    }

    return m_inflightBytes <= maxBytes && messageBytes <= maxBytes - m_inflightBytes;
}

bool MessageQueue::canAccept(const uint64_t bytes) const
{
    const scoped_lock lock(m_mutex);
    return !exceedsLimitsUnlocked(bytes);
}

bool MessageQueue::reserve(const uint64_t bytes)
{
    const scoped_lock lock(m_mutex);
    if (exceedsLimitsUnlocked(bytes)) return false;
    ++m_reservedMessages;
    m_reservedBytes += bytes;
    return true;
}

void MessageQueue::cancelReservation(const uint64_t bytes)
{
    const scoped_lock lock(m_mutex);
    if (!m_reservedMessages || m_reservedBytes < bytes)
        throw Exception("Invalid durable queue reservation");
    --m_reservedMessages;
    m_reservedBytes -= bytes;
}

MessageId MessageQueue::queueReservedMessage(const SMessageDispatch& messageDispatch)
{
    const scoped_lock lock(m_mutex);
    const auto bytes = messageBytes(messageDispatch);
    if (!m_reservedMessages || m_reservedBytes < bytes)
        throw Exception("Invalid durable queue reservation");
    --m_reservedMessages;
    m_reservedBytes -= bytes;
    return queueMessageUnlocked(messageDispatch, false);
}

MessageId MessageQueue::queueMessage(const SMessageDispatch& messageDispatch)
{
    const scoped_lock lock(m_mutex);
    return queueMessageUnlocked(messageDispatch);
}

MessageId MessageQueue::queueCommittedMessage(const SMessageDispatch& messageDispatch)
{
    const scoped_lock lock(m_mutex);
    return queueMessageUnlocked(messageDispatch, false);
}

MessageId MessageQueue::restoreMessage(SMessageDispatch& messageDispatch)
{
    const scoped_lock lock(m_mutex);
    return restoreMessageUnlocked(messageDispatch);
}

MessageId MessageQueue::nextDeliveryId()
{
    const scoped_lock lock(m_mutex);
    return nextDeliveryIdUnlocked();
}

MessageId MessageQueue::nextDeliveryIdUnlocked()
{
    ++m_nextMessageId;
    if (m_nextMessageId == 0)
    {
        // 0 is not a valid MQTT packet identifier.
        m_nextMessageId = 1;
    }
    return m_nextMessageId;
}

MessageId MessageQueue::queueMessageUnlocked(const SMessageDispatch& messageDispatch, const bool applyLimits)
{
    if (messageDispatch->m_flags.getQos() == Qos::Qos0)
    {
        m_forwardMessage(messageDispatch);
        return 0;
    }

    // Keep an id the caller already allocated: it is the one under which this delivery's record
    // was persisted, and reassigning here would put a different id on the wire.
    if (messageDispatch->m_deliveryId == 0)
    {
        messageDispatch->m_deliveryId = nextDeliveryIdUnlocked();
    }

    const auto messageId = messageDispatch->m_deliveryId;
    const auto bytes = messageBytes(messageDispatch);

    // The newest message is the one dropped: what is already there has waited longest and is the
    // closest to being delivered, and dropping it would make a slow client lose the oldest
    // messages it never saw. Checked before the window is considered, because the limits bound the
    // session and not just the queue behind the window.
    if (applyLimits && exceedsLimitsUnlocked(bytes))
    {
        m_droppedMessages.fetch_add(1, std::memory_order_relaxed);
        return 0;
    }

    if (!canStartInflightUnlocked(bytes))
    {
        waitingMessages().push_back(messageDispatch);
        addQueuedMessage(bytes);
        return messageId;
    }

    m_forwardMessage(messageDispatch);

    m_inflightMessages[messageId] = messageDispatch;
    m_inflightBytes += bytes;
    addQueuedMessage(bytes);

    return messageId;
}

MessageId MessageQueue::restoreMessageUnlocked(SMessageDispatch& messageDispatch)
{
    if (messageDispatch->m_flags.getQos() == Qos::Qos0)
    {
        constexpr MessageId messageId = 0;
        return messageId;
    }

    if (messageDispatch->m_deliveryId == 0)
    {
        // A record written before the delivery id was persisted. Nothing to preserve, so fall back
        // to a fresh id - the client cannot match a late ack to it either way.
        messageDispatch->m_deliveryId = nextDeliveryIdUnlocked();
    }
    else if (messageDispatch->m_deliveryId > m_nextMessageId)
    {
        // Keep the allocator above every id already outstanding, so a message queued later cannot
        // be handed an id the client is still expecting to acknowledge.
        m_nextMessageId = messageDispatch->m_deliveryId;
    }

    // Captured before the move: reading through messageDispatch afterwards is undefined.
    const auto messageId = messageDispatch->m_deliveryId;

    addQueuedMessage(messageBytes(messageDispatch));
    waitingMessages().push_back(std::move(messageDispatch));

    return messageId;
}

void MessageQueue::receiveAck(MessageId messageId, Message::Type ackType)
{
    const scoped_lock lock(m_mutex);

    if (ackType == Message::Type::Publish)
    {
        const auto ackMessage = make_shared<AckMessage>(Message::Type::PublishAck, messageId);
        const auto messageDispatch = make_shared<MessageDispatch>(ackMessage, Qos::Qos0, messageId);
        if (m_forwardMessage)
        {
            m_forwardMessage(messageDispatch);
        }
    }

    if (ackType == Message::Type::PublishReceived)
    {
        auto       ackMessage = make_shared<AckMessage>(Message::Type::PublishRelease, messageId);
        const auto messageDispatch = make_shared<MessageDispatch>(ackMessage, Qos::Qos1, messageId);
        if (m_forwardMessage)
        {
            m_forwardMessage(messageDispatch);
        }
        return;
    }

    if (ackType == Message::Type::PublishRelease)
    {
        auto       ackMessage = make_shared<AckMessage>(Message::Type::PublishComplete, messageId);
        const auto messageDispatch = make_shared<MessageDispatch>(ackMessage, Qos::Qos1, messageId);
        if (m_forwardMessage)
        {
            m_forwardMessage(messageDispatch);
        }
        return;
    }

    const auto inflightIt = m_inflightMessages.find(messageId);
    if (inflightIt == m_inflightMessages.end())
    {
        CERR("Unexpected ACK id=" << messageId << " type=" << static_cast<int>(ackType));
        return;
    }

    // Acknowledged: the session no longer holds it, so it leaves the byte counts as well as the map.
    const auto acknowledgedBytes = messageBytes(inflightIt->second);
    removeQueuedMessage(acknowledgedBytes);
    m_inflightBytes -= std::min(m_inflightBytes, acknowledgedBytes);
    m_inflightMessages.erase(inflightIt);

    // Waiting to in flight is a move within what the session holds, not a change to the bytes the
    // session holds; only the in-flight window's byte count moves. One acknowledgement can free
    // room for more than one waiting message when the limit is bytes rather than count.
    while (waitingCount() != 0)
    {
        auto& messageDispatch = m_waitingMessages->front();
        const auto bytes = messageBytes(messageDispatch);
        if (!canStartInflightUnlocked(bytes))
        {
            break;
        }
        m_forwardMessage(messageDispatch);

        const auto deliveryId = messageDispatch->m_deliveryId;
        m_inflightBytes += bytes;
        m_inflightMessages.try_emplace(deliveryId, std::move(messageDispatch));

        m_waitingMessages->pop_front();
    }
}

std::vector<SMessageDispatch> MessageQueue::takeDeliveries(const std::function<bool(const SMessageDispatch&)>& matches)
{
    const scoped_lock lock(m_mutex);

    std::vector<SMessageDispatch> taken;

    for (auto it = m_inflightMessages.begin(); it != m_inflightMessages.end();)
    {
        if (!matches(it->second))
        {
            ++it;
            continue;
        }
        const auto bytes = messageBytes(it->second);
        removeQueuedMessage(bytes);
        m_inflightBytes -= std::min(m_inflightBytes, bytes);
        taken.push_back(it->second);
        it = m_inflightMessages.erase(it);
    }

    if (m_waitingMessages)
    {
        for (const auto& dispatch: *m_waitingMessages)
        {
            if (matches(dispatch))
            {
                removeQueuedMessage(messageBytes(dispatch));
                taken.push_back(dispatch);
            }
        }
        erase_if(*m_waitingMessages, matches);
    }

    return taken;
}

void MessageQueue::clear()
{
    const scoped_lock lock(m_mutex);

    const auto held = m_queuedBytes;
    const auto heldMessages = m_inflightMessages.size() + waitingCount();
    m_inflightMessages.clear();
    m_inflightBytes = 0;
    m_waitingMessages.reset();
    // Through the helper, so the session counter and the broker counters leave together.
    removeQueuedMessage(held, heldMessages);
}

void MessageQueue::rescheduleMessagesWaitingForAck()
{
    const scoped_lock lock(m_mutex);

    if (m_inflightMessages.empty())
    {
        return;
    }

    auto& waiting = waitingMessages();
    for (auto& messageDispatch: views::values(m_inflightMessages))
    {
        waiting.push_back(std::move(messageDispatch));
    }
    m_inflightMessages.clear();
    m_inflightBytes = 0;
}

void MessageQueue::sendWaitingMessages(const ForwardMessage& forwardMessage)
{
    const scoped_lock lock(m_mutex);

    vector<SMessageDispatch> waitingMessages;
    waitingMessages.reserve(m_inflightMessages.size());

    MessageDispatchMap inflight;
    inflight.swap(m_inflightMessages);
    m_inflightBytes = 0;

    for (const auto& messageDispatch: views::values(inflight))
    {
        // Re-queued without the session limits: these were accepted under the limits as they stood
        // then, and a reconnect sends what it was promised. The byte count is taken off and put
        // back by queueMessageUnlocked() - the message never left the session.
        removeQueuedMessage(messageBytes(messageDispatch));
        queueMessageUnlocked(messageDispatch, false);
    }

    while (waitingCount() != 0)
    {
        const auto& front = m_waitingMessages->front();
        const auto bytes = messageBytes(front);
        if (!canStartInflightUnlocked(bytes))
        {
            break;
        }
        // Waiting to in flight: still held, so the total held byte count stays as it is.
        auto messageDispatch = std::move(m_waitingMessages->front());
        m_waitingMessages->pop_front();
        forwardMessage(messageDispatch);
        m_inflightBytes += bytes;
        m_inflightMessages[messageDispatch->m_deliveryId] = std::move(messageDispatch);
    }
}

void MessageQueue::forEach(const ForwardMessage& action) const
{
    const scoped_lock lock(m_mutex);
    for (const auto& dispatch: views::values(m_inflightMessages))
    {
        action(dispatch);
    }
    if (m_waitingMessages)
    {
        for (const auto& dispatch: *m_waitingMessages)
        {
            action(dispatch);
        }
    }
}

vector<SMessageDispatch> MessageQueue::enqueuedMessages() const
{
    const scoped_lock lock(m_mutex);

    std::vector<SMessageDispatch> result;
    result.reserve(m_inflightMessages.size() + waitingCount());

    std::ranges::transform(m_inflightMessages, back_inserter(result),
                           [](const auto& pair)
                           {
                               return make_shared<MessageDispatch>(*pair.second);
                           });

    if (m_waitingMessages)
    {
        std::ranges::transform(*m_waitingMessages, back_inserter(result),
                               [](const auto& dispatch)
                               {
                                   return make_shared<MessageDispatch>(*dispatch);
                               });
    }

    return result;
}

size_t MessageQueue::size() const
{
    const scoped_lock lock(m_mutex);
    return m_inflightMessages.size() + waitingCount();
}

size_t MessageQueue::removeExpiredMessages(uint32_t& secondsUntilNextExpiration, const bool includeUnacknowledged,
                                           vector<SMessageDispatch>* expired)
{
    const scoped_lock lock(m_mutex);

    secondsUntilNextExpiration = 0;

    const auto isExpired = [](const SMessageDispatch& messageDispatch)
    {
        uint32_t remainingSeconds = 0;
        return messageDispatch->m_message->isExpired(remainingSeconds);
    };

    const auto sizeBefore = waitingCount() + m_inflightMessages.size();

    if (m_waitingMessages)
    {
        for (const auto& messageDispatch: *m_waitingMessages)
        {
            if (isExpired(messageDispatch))
            {
                removeQueuedMessage(messageBytes(messageDispatch));
                if (expired)
                {
                    expired->push_back(messageDispatch);
                }
            }
        }
        erase_if(*m_waitingMessages, isExpired);
    }

    if (includeUnacknowledged)
    {
        for (auto it = m_inflightMessages.begin(); it != m_inflightMessages.end();)
        {
            if (isExpired(it->second))
            {
                if (expired)
                {
                    expired->push_back(it->second);
                }
                const auto bytes = messageBytes(it->second);
                removeQueuedMessage(bytes);
                m_inflightBytes -= std::min(m_inflightBytes, bytes);
                it = m_inflightMessages.erase(it);
            }
            else
            {
                ++it;
            }
        }
    }

    // Taken from what is left, so the caller can come back exactly when the next one is due
    // rather than polling. isExpired() reports the remaining seconds, and leaves them at zero for
    // a message with no expiry at all - which is unambiguous here, since a message whose expiry
    // had already arrived would have been reported as expired instead.
    uint32_t   soonestSeconds = 0;
    const auto trackSoonest = [&soonestSeconds](const SMessageDispatch& messageDispatch)
    {
        uint32_t remainingSeconds = 0;
        if (messageDispatch->m_message->isExpired(remainingSeconds))
        {
            return;
        }
        if (remainingSeconds != 0 && (soonestSeconds == 0 || remainingSeconds < soonestSeconds))
        {
            soonestSeconds = remainingSeconds;
        }
    };

    if (m_waitingMessages)
    {
        ranges::for_each(*m_waitingMessages, trackSoonest);
    }
    ranges::for_each(views::values(m_inflightMessages), trackSoonest);

    // One second past the interval: expiry is carried in whole seconds, so coming back exactly on
    // the boundary can land a moment early and find nothing to drop.
    secondsUntilNextExpiration = soonestSeconds != 0 ? soonestSeconds + 1 : 0;

    return sizeBefore - (waitingCount() + m_inflightMessages.size());
}
