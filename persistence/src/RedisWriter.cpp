#include "RedisWriter.h"

#include <sptk5/net/URL.h>

#include <map>
#include <stdexcept>

namespace persistence_bench {

RedisWriter::RedisWriter(const std::string& uri, const int window, const int sessions)
    : m_window(window)
    , m_sessions(sessions)
{
    m_redis.setAsyncErrorHandler([this](const sptk::Exception& error) {
        std::lock_guard lock(m_mutex);
        if (!m_error)
            m_error = std::make_exception_ptr(std::runtime_error(error.message()));
        m_drained.notify_all();
    });
    m_redis.connect(sptk::URL(uri));
}

RedisWriter::~RedisWriter()
{
    try
    {
        finish();
    }
    catch (...)
    {
        // A destructor has nowhere to report a write that failed while it was being torn down.
    }
    m_redis.disconnect();
}

std::string RedisWriter::hashKey(const int64_t session)
{
    return "bench_" + std::to_string(session) + "_messages";
}

void RedisWriter::writeBatch(std::span<const Record> batch, std::vector<int64_t>* insertedIds)
{
    std::map<int64_t, sptk::RedisConnect::KeysAndValues> groups;
    for (const auto& record: batch)
        groups[record.session].emplace(std::to_string(record.sequence), sptk::Variant(sptk::Buffer(record.data)));

    {
        std::unique_lock lock(m_mutex);
        // A batch larger than the window would wait for room it can never make on its own, so the
        // last writer is allowed through regardless: the window bounds the pipeline, not the batch.
        m_drained.wait(lock, [this, batch] {
            return m_inFlight == 0 || m_inFlight + static_cast<int64_t>(batch.size()) <= m_window;
        });
        if (m_error)
            std::rethrow_exception(m_error);
        m_inFlight += static_cast<int64_t>(batch.size());
    }

    for (const auto& [session, values]: groups)
    {
        const auto count = static_cast<int64_t>(values.size());
        m_redis.setHashValuesAsync(hashKey(session), values, [this, count] {
            std::lock_guard lock(m_mutex);
            m_inFlight -= count;
            m_drained.notify_all();
        });
    }
}

void RedisWriter::finish()
{
    std::unique_lock lock(m_mutex);
    m_drained.wait(lock, [this] { return m_inFlight == 0; });
    if (m_error)
        std::rethrow_exception(m_error);
}

void RedisWriter::erase()
{
    std::vector<std::string> keys;
    keys.reserve(static_cast<size_t>(m_sessions));
    for (int64_t session = 0; session < m_sessions; ++session)
        keys.push_back(hashKey(session));

    std::mutex doneMutex;
    std::condition_variable done;
    bool erased = false;

    m_redis.deleteKeysAsync(keys, [&](const size_t&) {
        std::lock_guard lock(doneMutex);
        erased = true;
        done.notify_all();
    });

    std::unique_lock lock(doneMutex);
    done.wait(lock, [&] { return erased; });
}

int64_t RedisWriter::verify()
{
    int64_t total = 0;
    for (int64_t session = 0; session < m_sessions; ++session)
    {
        std::vector<sptk::Variant> results;
        m_redis.executeCommand(sptk::RedisCommand("HLEN", hashKey(session)), results);
        if (!results.empty())
            total += results.front().asInteger();
    }
    return total;
}

std::string RedisWriter::describe() const
{
    return "redis, one hash per session, window " + std::to_string(m_window) + " records";
}

} // namespace persistence_bench
