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

#pragma once

#include "base/xmq.h"

#include <sptk5/Buffer.h>
#include <sptk5/DateTime.h>
#include <sptk5/Exception.h>

#include <cstdint>
#include <cstring>
#include <functional>
#include <initializer_list>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace xmq {

class Server;

using RecordKey = std::string;
using RecordData = sptk::Buffer;
using RecordFields = std::unordered_map<std::string, sptk::Buffer>;

struct BatchItem
{
    RecordKey  key;
    RecordData record;
};

/// One operation of an atomic durable batch. Erase has no record data.
struct BatchOperation
{
    enum class Kind
    {
        Put,
        Erase
    };

    Kind      kind {Kind::Put};
    RecordKey key;
    RecordData record;
};

/**
 * @brief The logical kind of a record in the storage layer.
 *
 * The session layer names what a record is; the backend owns how it is laid out physically.
 * The key encoding below is the backend-neutral address passed to StorageBackend methods.
 */
enum class RecordKind : uint8_t
{
    Session = 1,
    SessionMessage,
    SessionQos2,
    SessionOwner,
    NodeSession,
    Retained,
    NodeRecord,
    RawString,
    RawHash,
    RawSet
};

namespace storage {

inline void appendPart(RecordKey& key, const std::string_view part)
{
    const auto size = static_cast<uint32_t>(part.size());
    key.append(reinterpret_cast<const char*>(&size), sizeof(size));
    key.append(part.data(), part.size());
}

inline RecordKey key(const RecordKind kind, const std::initializer_list<std::string_view> parts = {})
{
    RecordKey result;
    result.push_back(static_cast<char>(kind));
    for (const auto part: parts)
    {
        appendPart(result, part);
    }
    return result;
}

/// The prefix shared by every key of this kind (and these leading parts).
inline RecordKey keyPrefix(const RecordKind kind, const std::initializer_list<std::string_view> parts = {})
{
    return key(kind, parts);
}

/// Opaque raw Redis-shaped key helpers used by generic persistence tests and legacy APIs.
inline RecordKey rawStringKey(const std::string_view value)
{
    return key(RecordKind::RawString, {value});
}

inline RecordKey rawHashKey(const std::string_view hashKey, const std::string_view field)
{
    return key(RecordKind::RawHash, {hashKey, field});
}

inline RecordKey rawSetKey(const std::string_view setKey, const std::string_view member)
{
    return key(RecordKind::RawSet, {setKey, member});
}

struct ParsedRecordKey
{
    RecordKind               kind {};
    std::vector<std::string> parts;
};

inline ParsedRecordKey parseKey(const std::string_view encoded)
{
    if (encoded.empty())
    {
        throw sptk::Exception("Storage record key is empty.");
    }
    const auto kindValue = static_cast<uint8_t>(encoded.front());
    if (kindValue < static_cast<uint8_t>(RecordKind::Session) ||
        kindValue > static_cast<uint8_t>(RecordKind::RawSet))
    {
        throw sptk::Exception("Storage record key has an unknown record kind.");
    }
    ParsedRecordKey parsed;
    parsed.kind = static_cast<RecordKind>(kindValue);
    size_t position = 1;
    while (position < encoded.size())
    {
        if (encoded.size() - position < sizeof(uint32_t))
        {
            throw sptk::Exception("Storage record key is truncated.");
        }
        uint32_t length = 0;
        std::memcpy(&length, encoded.data() + position, sizeof(length));
        position += sizeof(length);
        if (encoded.size() - position < length)
        {
            throw sptk::Exception("Storage record key has a truncated part.");
        }
        parsed.parts.emplace_back(encoded.substr(position, length));
        position += length;
    }
    return parsed;
}

} // namespace storage

/**
 * @brief The storage contract shared by Redis and SQL backends.
 *
 * The broker works in records, batches of message records and prefix iteration. Atomicity is
 * guaranteed at batch granularity; the backend owns the physical layout, connection affinity and
 * durability policy. Cluster coordination and Redis administration stay outside this interface.
 */
class XMQ_EXPORT StorageBackend
{
public:
    using Completion = std::function<void()>;
    using RecordCallback = std::function<void(std::optional<RecordData>)>;

    struct Capabilities
    {
        bool   durable {false};          ///< ack_after_store is possible.
        bool   cluster {false};          ///< May serve as the cluster's shared storage.
        size_t maxBatchRecords {0};      ///< Largest batch one commit carries; 0: no fixed limit.
        bool   backendClock {false};     ///< The clock is shared by every node.
    };

    virtual ~StorageBackend() = default;

    virtual void connect() = 0;
    virtual void disconnect() = 0;
    virtual void initialize(bool cleanStart) = 0;
    [[nodiscard]] virtual bool persistent() const = 0;
    [[nodiscard]] virtual bool isConnected() const = 0;

    /// Read one record; callback receives nullopt when it is absent.
    virtual void get(const RecordKey& key, const RecordCallback& done) = 0;
    virtual void put(const RecordKey& key, const RecordData& record, const Completion& done = {}) = 0;
    virtual void erase(const RecordKey& key, const Completion& done = {}) = 0;
    virtual void writeBatch(std::span<const BatchItem> batch, const Completion& done = {}) = 0;
    virtual void eraseBatch(std::span<const RecordKey> keys, const Completion& done = {}) = 0;

    /// Prepare the durable synchronous path before the broker starts serving. Throws when the
    /// backend cannot provide the durable guarantee this configuration asks for.
    virtual void prepareDurable() = 0;

    /// Apply a mixed batch atomically and synchronously. Throws when the batch was not applied;
    /// a thrown exception must leave the applied/not-applied distinction to the caller's fence.
    virtual void applyBatch(std::span<const BatchOperation> operations) = 0;

    /// Wait until every batch applied so far meets the configured durable guarantee. Throws when
    /// that cannot be confirmed.
    virtual void fenceDurable() = 0;
    virtual void forEach(std::string_view keyPrefix,
                         const std::function<void(const RecordKey&, const RecordData&)>& visit) = 0;
    virtual void clearNode() = 0;
    /// Drops every record of every node. A test/reset operation only; the broker uses clearNode().
    virtual void clearAll() = 0;
    [[nodiscard]] virtual sptk::DateTime now() const = 0;
    [[nodiscard]] virtual Capabilities capabilities() const = 0;
};

using SStorageBackend = std::shared_ptr<StorageBackend>;

/// Build a storage backend from a configured persistence URI (Redis, SQLite, PostgreSQL, MySQL).
[[nodiscard]] XMQ_EXPORT SStorageBackend createStorageBackend(std::string uri, Server* server = nullptr,
                                                              size_t connectionPoolSize = 2,
                                                              bool cleanStart = false);

} // namespace xmq
