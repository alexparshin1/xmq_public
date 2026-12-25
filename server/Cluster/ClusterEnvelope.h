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
║  file, You can obtain one at http://mozilla.org/MPL/2.0/.                    ║
╚══════════════════════════════════════════════════════════════════════════════╝
*/

#pragma once

#include "base/Topic.h"
#include "base/xmq.h"
#include "common/PublishMessage.h"

#include <cstdint>
#include <string>
#include <string_view>

namespace xmq::cluster {

/**
 * @brief Operation stored in a cluster envelope entry.
 *
 * Publish is implemented first. Subscribe and Unsubscribe are reserved so subscription traffic
 * can use the same envelope without changing the framing.
 */
enum class EnvelopeOperation : uint8_t
{
    Publish = 1,
    Subscribe = 2,
    Unsubscribe = 3,
    /// Clear every subscription advertised by the sender; the following Subscribe entries
    /// rebuild its snapshot.
    SubscriptionSnapshot = 4
};

/**
 * @brief Builds one or more cluster envelopes from publications that are ready to send.
 *
 * The writer appends entries into a single binary payload. Its size is bounded by
 * MaxPayloadSize; the sender flushes the buffer and starts another one when the next entry
 * would cross the bound.
 */
class ClusterEnvelopeWriter final
{
public:
    static constexpr size_t   MaxPayloadSize = 256 * 1024;
    static constexpr uint16_t Magic = 0x4558; // little-endian bytes "XE"
    static constexpr uint8_t  Version = 1;
    static constexpr size_t   HeaderSize = 12;

    ClusterEnvelopeWriter() = default;

    void reset(uint32_t sequence);

    [[nodiscard]] bool empty() const
    {
        return m_itemCount == 0;
    }

    [[nodiscard]] size_t size() const
    {
        return m_buffer.bytes();
    }

    [[nodiscard]] uint32_t itemCount() const
    {
        return m_itemCount;
    }

    static size_t publishEntrySize(const PublishMessage& message);
    static size_t subscriptionEntrySize(std::string_view filter);

    [[nodiscard]] bool canAppendPublish(const PublishMessage& message) const;
    [[nodiscard]] bool canAppendSubscription(std::string_view filter) const;
    [[nodiscard]] bool canAppendSnapshotMarker() const;

    void appendPublish(const PublishMessage& message, Qos qos, bool retain);
    void appendSubscribe(std::string_view filter);
    void appendUnsubscribe(std::string_view filter);
    void appendSnapshotMarker();

    [[nodiscard]] sptk::Buffer takePayload();

private:
    sptk::Buffer m_buffer;
    uint32_t     m_itemCount {0};
    uint32_t     m_sequence {0};
};

/**
 * @brief One decoded publication from a cluster envelope.
 *
 * The views point into the envelope payload, which must outlive the entry.
 */
struct ClusterEnvelopePublish
{
    std::string_view m_topicName;
    std::string_view m_properties;
    std::string_view m_payload;
    Qos              m_qos {Qos::Qos0};
    bool             m_retain {false};
};

struct ClusterEnvelopeEntry
{
    EnvelopeOperation      m_operation {EnvelopeOperation::Publish};
    ClusterEnvelopePublish m_publish;
    std::string_view       m_filter;
};

/**
 * @brief Reads entries from a cluster envelope payload.
 *
 * Throws sptk::Exception on a malformed or unsupported entry.
 */
class ClusterEnvelopeReader final
{
public:
    explicit ClusterEnvelopeReader(std::string_view payload);

    [[nodiscard]] uint32_t sequence() const
    {
        return m_sequence;
    }

    [[nodiscard]] uint32_t itemCount() const
    {
        return m_itemCount;
    }

    bool next(ClusterEnvelopeEntry& entry);

private:
    std::string_view m_payload;
    size_t           m_offset {0};
    uint32_t         m_sequence {0};
    uint32_t         m_itemCount {0};
    uint32_t         m_remaining {0};

    uint8_t  readU8();
    uint16_t readU16();
    uint32_t readU32();
    std::string_view readBytes(size_t bytes);
};

} // namespace xmq::cluster
