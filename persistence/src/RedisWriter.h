#pragma once

#include "Writer.h"

#include <sptk5/net/RedisConnect.h>

#include <condition_variable>
#include <exception>
#include <mutex>

namespace persistence_bench {

/// Writes records as hash fields, one hash per session, which is the layout the broker's Redis
/// backend uses for a session's queued messages: `session_<id>_messages`, field = position in the
/// queue, value = the packed record.
///
/// A batch becomes one pipelined group of HSETs per session, issued without waiting for the
/// previous batch - that pipeline is what carries the broker past ~38,000 unserialized writes/s.
/// `window` bounds how many records may be in flight, the same way persistence.max_queued_writes
/// bounds the broker: at the limit the writer blocks instead of queueing without end.
class RedisWriter final : public Writer
{
public:
    RedisWriter(const std::string& uri, int window, int sessions);
    ~RedisWriter() override;

    void writeBatch(std::span<const Record> batch, std::vector<int64_t>* insertedIds = nullptr) override;
    void finish() override;
    void erase() override;
    [[nodiscard]] std::string describe() const override;
    [[nodiscard]] int64_t verify() override;

private:
    static std::string hashKey(int64_t session);

    sptk::RedisConnect      m_redis;
    int64_t                 m_window;
    int                     m_sessions;
    std::mutex              m_mutex;
    std::condition_variable m_drained;
    int64_t                 m_inFlight {0};
    std::exception_ptr      m_error;
};

} // namespace persistence_bench
