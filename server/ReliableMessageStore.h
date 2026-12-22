/* SPDX-License-Identifier: MPL-2.0 */
#pragma once

#include "storage/StorageBackend.h"
#include <functional>
#include <atomic>
#include <mutex>
#include <vector>
#include <condition_variable>
#include <deque>
#include <future>
#include <thread>
#include <array>
#include <unordered_map>
#include <chrono>
#include <optional>

namespace xmq {

/** A standalone broker's serialized publication transactions. No success ACK precedes fsync. */
class ReliableMessageStore
{
    using Operation = BatchOperation;
    struct CommitAction { std::function<void()> run; bool durableOnly; };
    struct Pending;
public:
    explicit ReliableMessageStore(const SStorageBackend& storage);
    ~ReliableMessageStore();
    void invalidate() { m_indeterminate = true; }
    void drain();
    void shutdown();
    // Delivery ACK cleanup is already ordered after its durable publication. It must not
    // take the staging lock: its caller can hold the recipient's queue/session lock.
    void eraseDelivery(std::string key, std::string field, std::function<void()> success,
                       std::function<void(std::exception_ptr)> failure, bool coalesceQos1 = false);
    void writeDelivery(std::string key, std::string field, const sptk::Buffer& value,
                       std::function<void()> success, std::function<void(std::exception_ptr)> failure);
    void eraseDeliveryRecord(const RecordKey& key, std::function<void()> success,
                             std::function<void(std::exception_ptr)> failure, bool coalesceQos1 = false);
    void writeDeliveryRecord(const RecordKey& key, const sptk::Buffer& value,
                             std::function<void()> success, std::function<void(std::exception_ptr)> failure);

    struct Statistics
    {
        uint64_t transactions, batches, largestBatch;
        uint64_t profiledBatches, profiledRequests;
        // Serialization, script call, WAITAOF, installation, completion, recycling (nanoseconds).
        std::array<uint64_t, 6> phaseNs;
    };
    Statistics statistics() const;

    class Transaction
    {
    public:
        explicit Transaction(ReliableMessageStore& store, bool readsRetained = false);
        ~Transaction();
        Transaction(const Transaction&) = delete;
        Transaction& operator=(const Transaction&) = delete;

        // Backend-neutral operations; each operation is validated before any write is attempted.
        void put(const RecordKey& key, const sptk::Buffer& value);
        void erase(const RecordKey& key);
        // Legacy raw Redis-shaped helpers, kept for existing persistence tests.
        void set(const std::string& key, const sptk::Buffer& value);
        void hashSet(const std::string& key, const std::string& field, const sptk::Buffer& value);
        void addMember(const std::string& key, const std::string& member);
        void hashDelete(const std::string& key, const std::string& field);
        void onCommit(std::function<void()> action);
        void onDurable(std::function<void()> action);
        void onRollback(std::function<void()> action);
        void commit();
        // The callbacks own any session/connection state needed after the receive pass returns.
        void commitAsync(std::function<void()> success, std::function<void(std::exception_ptr)> failure);
        void changesRetained() { m_changesRetained = true; }
        static Transaction* current() { return s_current; }

    private:
        ReliableMessageStore& m_store;
        std::unique_lock<std::mutex> m_lock;
        std::vector<Operation> m_operations;
        std::vector<CommitAction> m_commit;
        std::vector<std::function<void()>> m_rollback;
        bool m_submitted {false};
        bool m_changesRetained {false};
        std::shared_ptr<Pending> submit(std::function<void()> success = {},
                                        std::function<void(std::exception_ptr)> failure = {},
                                        bool waitForCompletion = false);
        static thread_local Transaction* s_current;
    };

private:
    struct Pending
    {
        std::vector<Operation> operations;
        std::vector<CommitAction> commit;
        std::vector<std::function<void()>> rollback;
        std::function<void()> success;
        std::function<void(std::exception_ptr)> failure;
        std::optional<std::promise<void>> completed;
        size_t bytes {0};
        bool changesRetained {false};
        size_t cleanupCount {0}, cleanupBytes {0};
    };
    struct CleanupEntry
    {
        RecordKey key;
        std::function<void()> success;
        std::function<void(std::exception_ptr)> failure;
        size_t bytes;
    };
    void flushCleanupLocked(const std::string& onlyKey = {});
    void enqueueCleanupLocked(const std::string& key, std::vector<CleanupEntry>& entries);
    void flushReadyCleanupLocked();
    void enqueue(const std::shared_ptr<Pending>& pending);
    void queueDeliveryOperation(Operation operation, std::function<void()> success,
                                std::function<void(std::exception_ptr)> failure);
    struct CommittedBatch
    {
        std::vector<std::shared_ptr<Pending>> requests;
        std::exception_ptr failure;
        bool applied {false}, durable {false}, profile {false};
        std::array<uint64_t, 6> phases {};
    };
    void run();
    void complete();
    SStorageBackend m_storageBackend;
    // Protects staging/visibility order, never held while awaiting disk I/O.
    std::mutex m_mutex;
    std::atomic_bool m_indeterminate {false};
    mutable std::mutex m_queueMutex;
    std::condition_variable m_changed, m_readyChanged;
    std::deque<std::shared_ptr<Pending>> m_pending;
    std::deque<CommittedBatch> m_ready;
    std::unordered_map<std::string, std::vector<CleanupEntry>> m_cleanup, m_readyCleanup;
    std::chrono::steady_clock::time_point m_cleanupDue;
    size_t m_cleanupCount {0}, m_cleanupBytes {0}, m_ordinaryOutstanding {0};
    bool m_flushCleanup {false};
    size_t m_outstanding {0}, m_pendingBytes {0}, m_pendingRetained {0};
    bool m_stopping {false};
    bool m_writerDone {false};
    std::thread m_worker, m_completer;
    uint64_t m_transactions {0}, m_batches {0}, m_largestBatch {0};
    uint64_t m_finished {0};
    uint64_t m_profiledBatches {0}, m_profiledRequests {0};
    std::array<uint64_t, 6> m_phaseNs {};
};
} // namespace xmq
