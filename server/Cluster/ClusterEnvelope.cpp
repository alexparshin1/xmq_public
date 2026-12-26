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

#include "ClusterEnvelope.h"

#include "base/MessageProperties.h"

#include <sptk5/Buffer.h>

using namespace std;
using namespace sptk;

namespace {

void appendU8(Buffer& buffer, const uint8_t value)
{
    buffer.append(&value, sizeof(value));
}

void appendU16(Buffer& buffer, const uint16_t value)
{
    const uint8_t bytes[2] {static_cast<uint8_t>(value & 0xFFu), static_cast<uint8_t>((value >> 8) & 0xFFu)};
    buffer.append(bytes, sizeof(bytes));
}

void appendU32(Buffer& buffer, const uint32_t value)
{
    const uint8_t bytes[4] {static_cast<uint8_t>(value & 0xFFu), static_cast<uint8_t>((value >> 8) & 0xFFu),
                            static_cast<uint8_t>((value >> 16) & 0xFFu), static_cast<uint8_t>((value >> 24) & 0xFFu)};
    buffer.append(bytes, sizeof(bytes));
}

void writeU32At(uint8_t* target, const uint32_t value)
{
    target[0] = static_cast<uint8_t>(value & 0xFFu);
    target[1] = static_cast<uint8_t>((value >> 8) & 0xFFu);
    target[2] = static_cast<uint8_t>((value >> 16) & 0xFFu);
    target[3] = static_cast<uint8_t>((value >> 24) & 0xFFu);
}

} // namespace

namespace xmq::cluster {

void ClusterEnvelopeWriter::reset(const uint32_t sequence)
{
    m_buffer.bytes(0);
    m_buffer.reserve(HeaderSize);
    appendU16(m_buffer, Magic);
    appendU8(m_buffer, Version);
    appendU8(m_buffer, 0);
    appendU32(m_buffer, sequence);
    appendU32(m_buffer, 0);
    m_itemCount = 0;
    m_sequence = sequence;
}

size_t ClusterEnvelopeWriter::publishEntrySize(const PublishMessage& message)
{
    const auto* destination = message.destination();
    const auto  topicSize = destination != nullptr ? destination->name().size() : 0;
    const auto& properties = message.getProperties();
    const auto  propertiesSize = properties != nullptr ? properties->expectedSize() : 0;
    return 1 + 1 + 2 + topicSize + 4 + propertiesSize + 4 + message.payloadSize();
}

size_t ClusterEnvelopeWriter::subscriptionEntrySize(const string_view filter)
{
    return 1 + 2 + filter.size();
}

bool ClusterEnvelopeWriter::canAppendPublish(const PublishMessage& message) const
{
    // A single entry larger than the batch bound still goes out on its own; the bound exists to
    // keep the common case bounded, not to refuse a legal large publication.
    return empty() || m_buffer.bytes() + publishEntrySize(message) <= MaxPayloadSize;
}

bool ClusterEnvelopeWriter::canAppendSubscription(const string_view filter) const
{
    return empty() || m_buffer.bytes() + subscriptionEntrySize(filter) <= MaxPayloadSize;
}

bool ClusterEnvelopeWriter::canAppendSnapshotMarker() const
{
    return empty() || m_buffer.bytes() + 1 <= MaxPayloadSize;
}

void ClusterEnvelopeWriter::appendPublish(const PublishMessage& message, const Qos qos, const bool retain)
{
    const auto* destination = message.destination();
    if (destination == nullptr)
    {
        throw Exception("Cluster envelope publication has no destination");
    }

    const auto  topic = destination->name();
    const auto& properties = message.getProperties();
    const auto  propertiesSize = properties != nullptr ? properties->expectedSize() : 0;
    if (topic.size() > UINT16_MAX)
    {
        throw Exception("Cluster envelope topic is too long");
    }

    const auto entrySize = publishEntrySize(message);
    m_buffer.reserve(m_buffer.bytes() + entrySize);
    appendU8(m_buffer, static_cast<uint8_t>(EnvelopeOperation::Publish));
    appendU8(m_buffer, static_cast<uint8_t>((retain ? 1u : 0u) | (static_cast<uint8_t>(qos) << 1)));
    appendU16(m_buffer, static_cast<uint16_t>(topic.size()));
    m_buffer.append(topic.data(), topic.size());
    appendU32(m_buffer, static_cast<uint32_t>(propertiesSize));
    if (propertiesSize > 0)
    {
        const auto offset = m_buffer.bytes();
        m_buffer.bytes(offset + propertiesSize);
        uint8_t* const tail = m_buffer.data() + offset;
        uint8_t*       end = tail;
        const SubscriptionIdSet subscriptionIds;
        properties->write(end, subscriptionIds);
        if (static_cast<size_t>(end - tail) != propertiesSize)
        {
            m_buffer.bytes(offset);
            throw Exception("Cluster envelope properties size changed while encoding");
        }
    }
    appendU32(m_buffer, message.payloadSize());
    if (message.payloadSize() > 0)
    {
        m_buffer.append(message.payloadData(), message.payloadSize());
    }
    ++m_itemCount;
}

void ClusterEnvelopeWriter::appendSubscribe(const string_view filter)
{
    if (filter.empty() || filter.size() > UINT16_MAX)
    {
        throw Exception("Cluster envelope subscription filter is invalid");
    }
    m_buffer.reserve(m_buffer.bytes() + subscriptionEntrySize(filter));
    appendU8(m_buffer, static_cast<uint8_t>(EnvelopeOperation::Subscribe));
    appendU16(m_buffer, static_cast<uint16_t>(filter.size()));
    m_buffer.append(filter.data(), filter.size());
    ++m_itemCount;
}

void ClusterEnvelopeWriter::appendUnsubscribe(const string_view filter)
{
    if (filter.empty() || filter.size() > UINT16_MAX)
    {
        throw Exception("Cluster envelope subscription filter is invalid");
    }
    m_buffer.reserve(m_buffer.bytes() + subscriptionEntrySize(filter));
    appendU8(m_buffer, static_cast<uint8_t>(EnvelopeOperation::Unsubscribe));
    appendU16(m_buffer, static_cast<uint16_t>(filter.size()));
    m_buffer.append(filter.data(), filter.size());
    ++m_itemCount;
}

void ClusterEnvelopeWriter::appendSnapshotMarker()
{
    m_buffer.reserve(m_buffer.bytes() + 1);
    appendU8(m_buffer, static_cast<uint8_t>(EnvelopeOperation::SubscriptionSnapshot));
    ++m_itemCount;
}

Buffer ClusterEnvelopeWriter::takePayload()
{
    if (m_buffer.bytes() < HeaderSize)
    {
        throw Exception("Cluster envelope header is missing");
    }
    writeU32At(m_buffer.data() + 8, m_itemCount);
    return std::move(m_buffer);
}

ClusterEnvelopeReader::ClusterEnvelopeReader(const string_view payload)
    : m_payload(payload)
{
    if (payload.size() < ClusterEnvelopeWriter::HeaderSize)
    {
        throw Exception("Cluster envelope is truncated");
    }
    const auto byte = [this](const size_t index)
    {
        return static_cast<uint8_t>(m_payload[index]);
    };
    const auto magic = static_cast<uint16_t>(byte(0) | (byte(1) << 8));
    if (magic != ClusterEnvelopeWriter::Magic)
    {
        throw Exception("Cluster envelope has an invalid magic");
    }
    if (byte(2) != ClusterEnvelopeWriter::Version)
    {
        throw Exception("Cluster envelope has an unsupported version");
    }
    m_sequence = static_cast<uint32_t>(byte(4)) | (static_cast<uint32_t>(byte(5)) << 8) |
                 (static_cast<uint32_t>(byte(6)) << 16) | (static_cast<uint32_t>(byte(7)) << 24);
    m_itemCount = static_cast<uint32_t>(byte(8)) | (static_cast<uint32_t>(byte(9)) << 8) |
                  (static_cast<uint32_t>(byte(10)) << 16) | (static_cast<uint32_t>(byte(11)) << 24);
    m_remaining = m_itemCount;
    m_offset = ClusterEnvelopeWriter::HeaderSize;
}

uint8_t ClusterEnvelopeReader::readU8()
{
    return static_cast<uint8_t>(readBytes(1)[0]);
}

uint16_t ClusterEnvelopeReader::readU16()
{
    const auto bytes = readBytes(2);
    return static_cast<uint16_t>(static_cast<uint8_t>(bytes[0]) | (static_cast<uint8_t>(bytes[1]) << 8));
}

uint32_t ClusterEnvelopeReader::readU32()
{
    const auto bytes = readBytes(4);
    return static_cast<uint32_t>(static_cast<uint8_t>(bytes[0])) |
           (static_cast<uint32_t>(static_cast<uint8_t>(bytes[1])) << 8) |
           (static_cast<uint32_t>(static_cast<uint8_t>(bytes[2])) << 16) |
           (static_cast<uint32_t>(static_cast<uint8_t>(bytes[3])) << 24);
}

string_view ClusterEnvelopeReader::readBytes(const size_t bytes)
{
    if (bytes > m_payload.size() - m_offset)
    {
        throw Exception("Cluster envelope is truncated");
    }
    const auto result = m_payload.substr(m_offset, bytes);
    m_offset += bytes;
    return result;
}

bool ClusterEnvelopeReader::next(ClusterEnvelopeEntry& entry)
{
    if (m_remaining == 0)
    {
        return false;
    }

    entry = {};
    const auto rawOperation = readU8();
    entry.m_operation = static_cast<EnvelopeOperation>(rawOperation);
    switch (entry.m_operation)
    {
        case EnvelopeOperation::Publish:
        {
            const auto flags = readU8();
            const auto rawQos = static_cast<Qos>((flags >> 1) & 0x3);
            if (rawQos > Qos::Qos2)
            {
                throw Exception("Cluster envelope has an invalid QoS");
            }
            entry.m_publish.m_qos = rawQos;
            entry.m_publish.m_retain = (flags & 0x1) != 0;

            const auto topicSize = readU16();
            entry.m_publish.m_topicName = readBytes(topicSize);
            if (entry.m_publish.m_topicName.empty())
            {
                throw Exception("Cluster envelope publication has an empty topic");
            }
            const auto propertiesSize = readU32();
            entry.m_publish.m_properties = readBytes(propertiesSize);
            const auto payloadSize = readU32();
            entry.m_publish.m_payload = readBytes(payloadSize);
            break;
        }
        case EnvelopeOperation::Subscribe:
        case EnvelopeOperation::Unsubscribe:
        {
            const auto filterSize = readU16();
            entry.m_filter = readBytes(filterSize);
            if (entry.m_filter.empty())
            {
                throw Exception("Cluster envelope subscription has an empty filter");
            }
            break;
        }
        case EnvelopeOperation::SubscriptionSnapshot:
            break;
        default:
            throw Exception(format("Cluster envelope operation {} is not supported", static_cast<unsigned>(rawOperation)));
    }

    --m_remaining;
    return true;
}

} // namespace xmq::cluster
