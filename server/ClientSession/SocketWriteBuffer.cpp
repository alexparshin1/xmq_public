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

#include "SocketWriteBuffer.h"
#include "ClientSession.h"
#include "base/ReasonCode.h"
#include "server/Server.h"

#include <iterator>
#include <string>

using namespace std;
using namespace std::chrono;
using namespace sptk;
using namespace xmq;

namespace xmq {
namespace sendpathdiagnostics {

// TEMPORARY 2026-11-08: five buckets of the wait from a queued buffer to its write, in
// microseconds. The metrics scan reads and clears them once a second; see the header note on
// what the numbers belong to.
std::atomic<uint64_t> g_sendWaitCounts[] = {0, 0, 0, 0, 0};
// TEMPORARY 2026-11-08: the notice itself, and the flush read that cleared a stamp.
std::atomic<uint64_t> g_noticeQueued{0};
std::atomic<uint64_t> g_flushCleared{0};

// TEMPORARY 2026-12-07: send-queue occupancy when a queued buffer waited over 1ms for a send worker.
std::atomic<uint64_t> g_tailSamples {0};
std::atomic<uint64_t> g_tailEmptySum {0};
std::atomic<uint64_t> g_tailTotalSum {0};
std::atomic<uint64_t> g_tailOwnSum {0};
std::atomic<uint64_t> g_tailMaxUs {0};
std::atomic<uint64_t> g_tailEmptyHist[16] {};

void noteSendWait(const uint64_t elapsedNs)
{
    const auto   us = elapsedNs / 1000;
    const size_t bucket = us < 10 ? 0 : us < 50 ? 1 : us < 200 ? 2 : us < 1000 ? 3 : 4;
    g_sendWaitCounts[bucket].fetch_add(1, std::memory_order_relaxed);
}

void noteSendTail(const uint64_t elapsedNs, const size_t emptyThreads, const size_t totalQueued, const size_t ownQueued)
{
    const auto us = elapsedNs / 1000;
    g_tailSamples.fetch_add(1, std::memory_order_relaxed);
    g_tailEmptySum.fetch_add(emptyThreads, std::memory_order_relaxed);
    g_tailTotalSum.fetch_add(totalQueued, std::memory_order_relaxed);
    g_tailOwnSum.fetch_add(ownQueued, std::memory_order_relaxed);
    if (emptyThreads < std::size(g_tailEmptyHist))
    {
        g_tailEmptyHist[emptyThreads].fetch_add(1, std::memory_order_relaxed);
    }
    auto current = g_tailMaxUs.load(std::memory_order_relaxed);
    while (us > current && !g_tailMaxUs.compare_exchange_weak(current, us, std::memory_order_relaxed))
    {
    }
}

bool sendPathDiagnosticsEnabled()
{
    static const bool enabled = getenv("XMQ_SEND_DIAG") != nullptr;
    return enabled;
}

void reportSendWait()
{
    if (!sendPathDiagnosticsEnabled())
    {
        return;
    }
    const auto w0 = g_sendWaitCounts[0].exchange(0, std::memory_order_relaxed);
    const auto w1 = g_sendWaitCounts[1].exchange(0, std::memory_order_relaxed);
    const auto w2 = g_sendWaitCounts[2].exchange(0, std::memory_order_relaxed);
    const auto w3 = g_sendWaitCounts[3].exchange(0, std::memory_order_relaxed);
    const auto w4 = g_sendWaitCounts[4].exchange(0, std::memory_order_relaxed);
    const auto noticed = g_noticeQueued.exchange(0, std::memory_order_relaxed);
    const auto cleared = g_flushCleared.exchange(0, std::memory_order_relaxed);
    COUT(std::format("SEND-PATH-DIAG per second: to10us={} to50={} to200={} to1ms={} over1ms={} notices={} flushWrites={}",
        w0, w1, w2, w3, w4, noticed, cleared));

    const auto samples = g_tailSamples.exchange(0, std::memory_order_relaxed);
    if (samples != 0)
    {
        const auto emptySum = g_tailEmptySum.exchange(0, std::memory_order_relaxed);
        const auto totalSum = g_tailTotalSum.exchange(0, std::memory_order_relaxed);
        const auto ownSum = g_tailOwnSum.exchange(0, std::memory_order_relaxed);
        const auto maxUs = g_tailMaxUs.exchange(0, std::memory_order_relaxed);
        std::string histogram;
        for (size_t i = 0; i < std::size(g_tailEmptyHist); ++i)
        {
            const auto count = g_tailEmptyHist[i].exchange(0, std::memory_order_relaxed);
            if (count != 0)
            {
                histogram += (histogram.empty() ? "" : ",") + std::to_string(i) + ":" + std::to_string(count);
            }
        }
        COUT(std::format("SEND-TAIL samples={} avg_empty={:.3f} avg_queued={:.1f} avg_own={:.1f} max_wait_us={} empty_hist={{{}}}",
            samples, double(emptySum) / double(samples), double(totalSum) / double(samples),
            double(ownSum) / double(samples), maxUs, histogram));
    }
}

} // namespace sendpathdiagnostics
} // namespace xmq

SocketWriteBuffer::SocketWriteBuffer(ClientSession* clientSession, const shared_ptr<ServerConnectionExt>& connection,
                                     const STCPSocket& socket, const MessageWriter* writer, size_t size)
    : m_writer(writer)
      , m_buffer(make_unique<Buffer>(size))
      , m_clientSession(clientSession)
      , m_connection(connection)
      , m_bound(connection != nullptr)
      , m_socket(socket)
{
}

bool SocketWriteBuffer::isFor(const shared_ptr<ServerConnectionExt>& connection) const
{
    if (!connection)
    {
        return !m_bound;
    }
    return m_connection.lock() == connection;
}

shared_ptr<ServerConnectionExt> SocketWriteBuffer::connection() const
{
    return m_connection.lock();
}

bool SocketWriteBuffer::appendMessageToBuffer(const Message& message, const MessageFlags                          messageFlags, const MessageId& deliveryId,
                                              const uint32_t remainingExpirationSeconds, const SubscriptionIdSet& subscriptionIds,
                                              const size_t   maxPacketSize, const bool                            notifySendWorker)
{
    std::scoped_lock lock(m_mutex);

    const auto bufferWasEmpty = m_buffer->empty();
    OutboundTopicAlias topicAlias;
    bool               newTopicAlias = false;
    std::string        aliasedTopic;
    if (m_topicAliasMaximum > 0 && m_writer->getProtocolVersion() == ProtocolVersion::MqttV5 &&
        message.is(Message::Type::Publish))
    {
        const auto& publish = static_cast<const PublishMessage&>(message);
        const auto* destination = publish.destination();
        if (destination != nullptr && !destination->empty())
        {
            const auto name = destination->name();
            if (const auto iterator = m_outboundTopicAliases.find(name); iterator != m_outboundTopicAliases.end())
            {
                topicAlias.alias = iterator->second;
                topicAlias.omitTopic = true;
            }
            else if (m_nextOutboundTopicAlias >= 1 && m_nextOutboundTopicAlias <= m_topicAliasMaximum)
            {
                topicAlias.alias = m_nextOutboundTopicAlias;
                topicAlias.omitTopic = false;
                aliasedTopic.assign(name);
                m_outboundTopicAliases.emplace(aliasedTopic, topicAlias.alias);
                ++m_nextOutboundTopicAlias;
                newTopicAlias = true;
            }
        }
    }

    const auto rc = m_writer->appendMessageToBuffer(*m_buffer, message, messageFlags, deliveryId, remainingExpirationSeconds,
                                                    subscriptionIds, maxPacketSize, topicAlias);
    if (!rc && newTopicAlias)
    {
        // The packet did not fit, so the client never learned this alias. Release it before the
        // next message tries to establish it, or a later publish would use an unknown alias.
        m_outboundTopicAliases.erase(aliasedTopic);
        m_nextOutboundTopicAlias = topicAlias.alias;
    }
    if (rc && m_clientSession)
    {
        if (auto* trace = m_clientSession->serverUnlockedForDiagnostics().traceManager(); trace && trace->tracing())
        {
            trace->recordMessage(TraceDirection::Outbound, m_clientSession->getClientIdUnlocked(), message);
        }
    }
    queueMessageIfBufferWasEmpty(bufferWasEmpty, notifySendWorker);
    ++m_messageCount;
    if (message.is(Message::Type::Publish))
    {
        ++m_publishCount;
    }
    return rc;
}


void SocketWriteBuffer::appendAckToBuffer(const Message* message, const ReasonCode reasonCode)
{
    std::scoped_lock lock(m_mutex);
    const auto       bufferWasEmpty = m_buffer->empty();
    m_writer->appendAckToBuffer(*m_buffer, message, reasonCode);
    if (m_clientSession)
    {
        if (auto* trace = m_clientSession->serverUnlockedForDiagnostics().traceManager(); trace && trace->tracing())
        {
            trace->recordOutboundAck(m_clientSession->getClientIdUnlocked(), message, reasonCode);
        }
    }
    queueMessageIfBufferWasEmpty(bufferWasEmpty);
    ++m_messageCount;
}

void SocketWriteBuffer::appendDisconnectToBuffer(const ReasonCode reasonCode)
{
    std::scoped_lock lock(m_mutex);
    const auto       bufferWasEmpty = m_buffer->empty();
    m_writer->appendDisconnectToBuffer(*m_buffer, reasonCode);
    if (m_clientSession)
    {
        if (auto* trace = m_clientSession->serverUnlockedForDiagnostics().traceManager(); trace && trace->tracing())
        {
            trace->recordSimple(TraceDirection::Outbound, m_clientSession->getClientIdUnlocked(),
                                Message::Type::Disconnect, "reason=" + xmq::toString(reasonCode));
        }
    }
    queueMessageIfBufferWasEmpty(bufferWasEmpty);
    ++m_messageCount;
}

void SocketWriteBuffer::queueMessageIfBufferWasEmpty(const bool bufferWasEmpty, const bool notifySendWorker) const
{
    if (bufferWasEmpty && notifySendWorker && !m_buffer->empty())
    {
        if (sendpathdiagnostics::sendPathDiagnosticsEnabled())
        {
            sendpathdiagnostics::g_noticeQueued.fetch_add(1, std::memory_order_relaxed);
            const_cast<std::atomic<uint64_t>&>(m_enqueuedNs).store(std::chrono::duration_cast<std::chrono::nanoseconds>(
                std::chrono::steady_clock::now().time_since_epoch()).count());
        }
        m_clientSession->enqueueSend(m_clientSession->shared());
    }
}

SocketWriteMetrics SocketWriteBuffer::detach(std::unique_ptr<Buffer>& exchangeBuffer)
{
    std::scoped_lock lock(m_mutex);
    const SocketWriteMetrics metrics {m_buffer->bytes(), m_messageCount, m_publishCount};
    m_buffer.swap(exchangeBuffer);
    m_buffer->bytes(0);
    m_messageCount = 0;
    m_publishCount = 0;
    return metrics;
}

void SocketWriteBuffer::noteFlushWait()
{
    if (!sendpathdiagnostics::sendPathDiagnosticsEnabled())
    {
        return;
    }
    if (const auto enqueued = m_enqueuedNs.exchange(0); enqueued != 0)
    {
        sendpathdiagnostics::g_flushCleared.fetch_add(1, std::memory_order_relaxed);
        const auto now = std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
        const auto waited = static_cast<uint64_t>(now) > enqueued ? static_cast<uint64_t>(now) - enqueued : 0;
        sendpathdiagnostics::noteSendWait(waited);
        if (waited >= 1000000)
        {
            const auto snapshot = m_clientSession->serverUnlockedForDiagnostics().sendQueueSnapshot();
            const auto own = m_clientSession->clientSessionSendThread()->sessionQueueLength();
            sendpathdiagnostics::noteSendTail(waited, snapshot.m_empty, snapshot.m_total, own);
        }
    }
}

SocketWriteMetrics SocketWriteBuffer::send(std::unique_ptr<sptk::Buffer>& exchangeBuffer)
{
    // One section for the taking and the sending, so no writer of this session's socket can slip
    // between a detached buffer and its write - see the comment in the header. The buffer's own
    // lock keeps the swap and the counters atomic inside it.
    std::scoped_lock sendLock(m_sendMutex);

    noteFlushWait();

    const auto metrics = detach(exchangeBuffer);

    // The session may have disconnected (and cleared its socket) between the flush being queued
    // and this task running; if so, there is nothing left to write to.
    if (!metrics.m_bytes)
    {
        return {};
    }

    // The connection this buffer was built for, not the session's current one: a takeover may
    // have replaced the connection while this flush was queued, and bytes from the old stream
    // (an UNSUBACK, a PUBLISH) must never be written ahead of the replacement's CONNACK.
    const auto connection = m_connection.lock();
    if (m_socket && (!m_bound || connection))
    {
        // A WebSocket connection sends the same MQTT bytes as a TCP one, one frame per write, so a
        // frame is never split across two send workers and two frames never interleave.
        const auto webSocket = connection ? connection->getWebSocket() : nullptr;
        if (webSocket)
        {
            Buffer wire;
            webSocket->send(exchangeBuffer->data(), exchangeBuffer->bytes(), wire);
            if (!wire.empty())
            {
                m_socket->write(wire);
            }
        }
        else
        {
            m_socket->write(*exchangeBuffer);
        }
    }

    return metrics;
}

void SocketWriteBuffer::setTopicAliasMaximum(const uint16_t maxAliases)
{
    std::scoped_lock lock(m_mutex);
    m_topicAliasMaximum = maxAliases;
    m_nextOutboundTopicAlias = 1;
    m_outboundTopicAliases.clear();
}

size_t SocketWriteBuffer::bytes() const
{
    std::scoped_lock lock(m_mutex);
    return m_buffer->bytes();
}
