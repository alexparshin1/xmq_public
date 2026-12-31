#pragma once

#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <list>
#include <mutex>
#include <optional>
#include <unordered_map>
#include <utility>
#include <vector>

namespace xmq {

/// One send timestamp per sequence. Fan-out tracks which destinations already received it.
class PublishPairing
{
public:
    using Clock = std::chrono::steady_clock;

    /// Per-shard cap that bounds the pairing table when a broker is overloaded.
    ///
    /// Normal runs hold only roughly the round-trip window (a few thousand entries). Under a
    /// sustained overload, messages that are dropped or delivered seconds late would otherwise
    /// leave their sent entries in the hash map forever: the client then grew by gigabytes during
    /// a P2P run and looked like a memory leak in the load generator. 64 shards * 16384 entries is
    /// about a million outstanding messages; older sent entries are evicted first and a delivery
    /// arriving after its entry was evicted counts as unmatched, which is the honest answer for a
    /// message that waited that long.
    static constexpr size_t maxEntriesPerShard = 16384;

    void sent(uint32_t sequence, size_t deliveries, std::optional<size_t> destination = {},
              std::optional<Clock::time_point> startedAt = {})
    {
        if (deliveries == 0)
        {
            return;
        }
        // startedAt is when the message was due, not when it was sent: the schedule hands out a
        // slot whether or not the generator was there to use it, and measuring from the send hides
        // exactly the wait a client keeping the rate would have seen - coordinated omission.
        Entry entry {startedAt.value_or(Clock::now()), deliveries, deliveries, destination, {}, {}};
        if (deliveries > 1)
        {
            entry.seen.resize((deliveries + 63) / 64);
        }
        auto& shard = forSequence(sequence);
        const std::scoped_lock lock(shard.mutex);
        if (const auto existing = shard.entries.find(sequence); existing != shard.entries.end())
        {
            shard.order.erase(existing->second.order);
            shard.entries.erase(existing);
        }
        shard.order.push_back(sequence);
        entry.order = std::prev(shard.order.end());
        shard.entries.emplace(sequence, std::move(entry));
        while (shard.entries.size() > maxEntriesPerShard && !shard.order.empty())
        {
            const auto oldest = shard.order.front();
            shard.order.pop_front();
            shard.entries.erase(oldest);
        }
    }

    std::optional<Clock::time_point> received(uint32_t sequence, size_t subscriber)
    {
        auto& shard = forSequence(sequence);
        const std::scoped_lock lock(shard.mutex);
        const auto it = shard.entries.find(sequence);
        if (it == shard.entries.end())
        {
            return {};
        }
        auto& entry = it->second;
        if (entry.destination && *entry.destination != subscriber)
        {
            return {};
        }
        if (!entry.seen.empty())
        {
            if (subscriber >= entry.destinations)
            {
                return {};
            }
            const auto mask = uint64_t{1} << (subscriber % 64);
            auto& word = entry.seen[subscriber / 64];
            if (word & mask)
            {
                return {};
            }
            word |= mask;
        }
        const auto at = entry.at;
        if (--entry.remaining == 0)
        {
            shard.order.erase(entry.order);
            shard.entries.erase(it);
        }
        return at;
    }

    void cancel(uint32_t sequence)
    {
        auto& shard = forSequence(sequence);
        const std::scoped_lock lock(shard.mutex);
        const auto it = shard.entries.find(sequence);
        if (it != shard.entries.end())
        {
            shard.order.erase(it->second.order);
            shard.entries.erase(it);
        }
    }

private:
    struct Entry
    {
        Clock::time_point at;
        size_t remaining;
        size_t destinations;
        std::optional<size_t> destination;
        std::vector<uint64_t> seen;
        std::list<uint32_t>::iterator order;
    };
    struct Shard
    {
        std::mutex mutex;
        std::unordered_map<uint32_t, Entry> entries;
        std::list<uint32_t> order;
    };
    std::array<Shard, 64> m_shards;
    Shard& forSequence(uint32_t sequence) { return m_shards[sequence % m_shards.size()]; }
};

} // namespace xmq
