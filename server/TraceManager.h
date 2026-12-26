/*
 * This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at https://mozilla.org/MPL/2.0/.
 */

#pragma once

#include "base/xmq.h"
#include "base/Message.h"

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <map>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

namespace xmq {

enum class TraceDirection : uint8_t
{
    Inbound,
    Outbound
};

/**
 * @brief What a trace recording captures.
 */
struct TraceFilter
{
    std::string clientId;       ///< Empty matches every client.
    std::string topicFilter;    ///< Empty matches every publish topic; MQTT filter otherwise.
    std::string packetTypes;    ///< Comma-separated standard MQTT names; empty means every type.
    int         maxSeconds {300}; ///< Recording length limit; 5 to 86400 seconds.
    int         maxBytes {10 * 1024 * 1024}; ///< File size limit; 1024 to 104857600 bytes.
};

/**
 * @brief One trace recording as the interface lists it.
 */
struct TraceRecordingView
{
    std::string id;
    bool        active {false};
    std::string endReason;      ///< Empty while active; user, duration, size, error or server_restarted.
    std::string clientId;       ///< Filter the recording was created with.
    std::string topicFilter;
    std::string packetTypes;    ///< Normalized comma-separated upper-case packet types.
    int64_t     startedAt {0};  ///< Epoch seconds.
    int64_t     endedAt {0};    ///< Epoch seconds; 0 while active.
    int         maxSeconds {0};
    int         maxBytes {0};
    int64_t     bytesWritten {0};
    int64_t     packetsWritten {0};
    int64_t     droppedPackets {0};
    std::string fileName;
};

/**
 * @brief Live MQTT traffic recordings, bounded by time and file size.
 *
 * A recording is a plain-text file of matching packets with a timestamp, direction, client id
 * and packet details, one packet per line. Recordings are created, stopped, listed, downloaded
 * and deleted through the Control API and are stored in the data directory's traces directory
 * beside an index that keeps the list across restarts.
 *
 * The broker packet paths call recordMessage()/recordSimple() only after one relaxed atomic
 * load, and the manager does no work at all while no recording is active.
 */
class XMQ_EXPORT TraceManager final
{
public:
    static constexpr int MinimumSeconds = 5;
    static constexpr int MaximumSeconds = 86400;
    static constexpr int DefaultSeconds = 300;
    static constexpr int MinimumBytes = 1024;
    static constexpr int MaximumBytes = 100 * 1024 * 1024;
    static constexpr int DefaultBytes = 10 * 1024 * 1024;

    explicit TraceManager(std::filesystem::path directory = {});
    ~TraceManager();

    TraceManager(const TraceManager&) = delete;
    TraceManager& operator=(const TraceManager&) = delete;

    /// The MQTT packet type names a filter accepts, in display order.
    [[nodiscard]] static std::vector<std::string> supportedPacketTypes();

    /// Throws std::invalid_argument naming the field and why, before anything is stored.
    static void validateFilter(const TraceFilter& filter);

    /// Start a recording; throws sptk::Exception when the file cannot be created.
    TraceRecordingView start(const TraceFilter& filter);

    /// Stop a recording, if still active; throws sptk::Exception when the id is unknown.
    TraceRecordingView stop(const std::string& id);

    /// Delete a recording and its file; throws sptk::Exception when the id is unknown.
    void remove(const std::string& id);

    [[nodiscard]] std::vector<TraceRecordingView> list() const;
    [[nodiscard]] std::optional<TraceRecordingView> get(const std::string& id) const;

    /// Read a recording's file; throws sptk::Exception when the id or the file is missing.
    std::string download(const std::string& id, std::string& fileName);

    /// True while at least one recording is active; the packet paths check this first.
    [[nodiscard]] bool tracing() const noexcept
    {
        return m_active.load(std::memory_order_relaxed) > 0;
    }

    /// Records one decoded packet (inbound from a client, or outbound to a client).
    void recordMessage(TraceDirection direction, std::string_view clientId, const Message& message);

    /// Records an acknowledgement sent in response to an inbound packet.
    void recordOutboundAck(std::string_view clientId, const Message* request, ReasonCode reasonCode);

    /// Records a fixed packet type with preformatted details (CONNACK, DISCONNECT).
    void recordSimple(TraceDirection direction, std::string_view clientId, Message::Type type,
                      std::string_view detail = {});

private:
    struct Recording
    {
        TraceRecordingView              view;
        TraceFilter                     filter;
        uint32_t                        typeMask {0};
        std::chrono::steady_clock::time_point deadline {};
        std::ofstream                   file;
    };

    [[nodiscard]] bool matches(const Recording& recording, std::string_view clientId,
                               Message::Type type, const Message* message) const;
    void               appendLocked(Recording& recording, const std::string& line);
    void               stopLocked(Recording& recording, const char* reason, int64_t nowSeconds);
    void               expireLocked();
    void               timerLoop();
    void               loadIndexLocked();
    void               saveIndexLocked() const;
    [[nodiscard]] std::string directoryErrorLocked() const;

    std::filesystem::path        m_directory;
    mutable std::mutex           m_mutex;
    std::condition_variable      m_timerCv;
    std::map<std::string, Recording> m_recordings;
    std::atomic<int>             m_active {0};
    std::thread                  m_timer;
    bool                         m_timerStop {false};
    std::string                  m_directoryError;
};

} // namespace xmq
