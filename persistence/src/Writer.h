#pragma once

#include <cstdint>
#include <span>
#include <string>

namespace persistence_bench {

/// One stored record, in the shape the broker writes it: the session that owns it, its position
/// in that session's queue, and the packed bytes the session layer would hand to storage.
struct Record
{
    int64_t     session {0};
    int64_t     sequence {0};
    std::string data;
};

/// Builds a record whose size, header included, is exactly payloadSize bytes. The header carries
/// the session and the sequence, so a record can be traced back to what wrote it.
Record makeRecord(int64_t session, int64_t sequence, int payloadSize);

/// A writer owns one connection and commits one batch at a time. The interface is deliberately
/// batch-first: on both engines the batch, not the record, is the unit of durability, which is
/// the whole reason the broker got 100k records/s out of Redis and why a per-record interface
/// would measure an engine nobody would run.
class Writer
{
public:
    virtual ~Writer() = default;

    /// Writes one batch and returns when it is durable as far as this engine is configured:
    /// acknowledged by Redis (pipelined when --window is larger than one batch), or committed
    /// by the database.
    virtual void writeBatch(std::span<const Record> batch) = 0;

    /// Waits for everything still in flight. Called before the writer is destroyed.
    virtual void finish()
    {
    }

    /// Removes every record this writer's schema holds, so a run starts from empty.
    virtual void erase()
    {
    }

    /// One line naming the connection and the settings that matter, for the report header.
    [[nodiscard]] virtual std::string describe() const = 0;

    /// Number of records written, as the engine counted them, when it can count them itself.
    [[nodiscard]] virtual int64_t verify()
    {
        return -1;
    }
};

} // namespace persistence_bench
