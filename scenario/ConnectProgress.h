/* SPDX-License-Identifier: MPL-2.0 */
#pragma once
#include "RoundTripInterval.h"
#include "base/Message.h"
#include <atomic>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <string>

namespace xmq {

// Connect completions can arrive after a group's timeout or after its caller returns. Keep
// everything the callback touches alive independently of that caller's stack and engine.
struct ConnectProgress : std::enable_shared_from_this<ConnectProgress>
{
    std::atomic_size_t connected {0};
    std::atomic_size_t failed {0};
    sptk::Semaphore finished;
    RoundTripLatency latency;

    void complete(uint32_t key, size_t total, bool measure, const std::shared_ptr<std::atomic_bool>& counted)
    {
        if (counted->exchange(true)) return;
        if (measure) latency.received(key);
        if (++connected == total) finished.post();
    }

    void fail(const std::string& reason, size_t total, const std::shared_ptr<std::atomic_bool>& counted)
    {
        if (counted->exchange(true))
        {
            return;
        }
        {
            std::lock_guard lock(m_failureMutex);
            if (m_firstFailure.empty()) m_firstFailure = reason;
        }
        ++failed;
        if (++connected == total) finished.post();
    }

    std::string firstFailure() const
    {
        std::lock_guard lock(m_failureMutex);
        return m_firstFailure;
    }

    /**
     * @brief Build the callback a connect is started with.
     *
     * @param key The key this connect was started under, from takeKey(). The completion
     *        records its sample against that key, so a CONNACK pairs with the connect it
     *        answers, whatever order CONNACKs arrive in.
     * @param total The number of clients whose completion closes the phase.
     * @param measure True when the connect latency is being recorded (it always is when a
     *        connection rate is set).
     * @param counted A per-client flag; the first completion of that client sets it, so a
     *        reconnect path that runs the callback a second time cannot count the client
     *        twice.
     * @return The callback to hand to the client.
     */
    std::function<void(const SMessage&)> completion(uint32_t key, size_t total, bool measure,
                                                    std::shared_ptr<std::atomic_bool> counted)
    {
        return [self = shared_from_this(), key, total, measure, counted = std::move(counted)](const SMessage&)
        {
            self->complete(key, total, measure, counted);
        };
    }

    /**
     * @brief Hand out the key a connect attempt is measured under.
     *
     * A connect completion finds its own start time by this key, not by the order the
     * CONNACKs happen to arrive in; the counter is monotonic, so two attempts never share a
     * key even if the same client object is started twice.
     *
     * @return A key no connect has used yet in this group.
     */
    uint32_t takeKey()
    {
        return m_nextKey.fetch_add(1, std::memory_order_relaxed);
    }

private:
    std::atomic_uint32_t m_nextKey {0};
    mutable std::mutex   m_failureMutex;
    std::string          m_firstFailure;
};
} // namespace xmq
