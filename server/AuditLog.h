/*
 * This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at https://mozilla.org/MPL/2.0/.
 */

#pragma once

#include "base/xmq.h"

#include <filesystem>
#include <functional>
#include <memory>
#include <mutex>
#include <string>

namespace sptk {
class FileLogEngine;
}

namespace xmq {

/**
 * @brief Append-only audit log for administrative and security-relevant actions.
 *
 * One JSON object is appended per event, with the event's timestamp, node, user, source channel,
 * operation, target and outcome. The active file is configured by path; on the first write after
 * the local calendar day changes it is rotated to a dated archive, and older archives beyond the
 * configured count are removed.
 *
 * A write that cannot be performed throws rather than succeeding silently. The control service
 * checks the destination before changing configuration when audit is enabled, so an unavailable
 * audit log refuses the action instead of applying it unrecorded.
 *
 * The writer uses SPTK's FileLogEngine for the file, rotation and retention mechanics; the log's
 * own mutex serialises rotation and writes across the web service's worker threads.
 */
class XMQ_EXPORT AuditLog final
{
public:
    /// Returns the current timestamp as ISO-8601 text; its first ten characters are YYYY-MM-DD.
    /// Empty selects the system clock.
    using ClockFunction = std::function<std::string()>;

    explicit AuditLog(ClockFunction clock = {});
    ~AuditLog();

    AuditLog(const AuditLog&) = delete;
    AuditLog& operator=(const AuditLog&) = delete;

    /**
     * @brief Open the audit file and rotate it if a new day has started.
     *
     * Used before a configuration change so an unavailable or unwritable audit destination refuses
     * the action before anything is applied. Does nothing when audit is disabled in settings; the
     * caller decides that.
     *
     * @param path              Audit log file path.
     * @param keepDays          Number of daily archives to keep; zero keeps all.
     * @throws sptk::Exception  When the file cannot be opened, written or rotated.
     */
    void prepare(const std::filesystem::path& path, int keepDays);

    /**
     * @brief Append one audit event.
     *
     * @param path              Audit log file path.
     * @param keepDays          Number of daily archives to keep; zero keeps all.
     * @param user              Account that performed the action, or attempted it.
     * @param operation         Operation name, such as "user.add" or "login".
     * @param target            Object the operation acted on, such as a user name or listener.
     * @param success           Whether the operation succeeded.
     * @param detail            Optional failure reason or extra information.
     * @param node              This node's name.
     * @param nodeAddress       This node's advertised address.
     * @param source            Originating channel, such as "control-api".
     * @param sourceAddress     Client network address, or empty when unknown.
     * @throws sptk::Exception  When the record cannot be written.
     */
    void write(const std::filesystem::path& path, int keepDays,
               const std::string& user, const std::string& operation,
               const std::string& target, bool success, const std::string& detail,
               const std::string& node, const std::string& nodeAddress,
               const std::string& source, const std::string& sourceAddress);

    /// Close the active file; the next prepare or write reopens it.
    void close();

    /// The file path of the currently open audit log, or empty when closed.
    [[nodiscard]] std::filesystem::path currentPath() const;

private:
    using Engine = sptk::FileLogEngine;

    mutable std::mutex      m_mutex;
    ClockFunction           m_clock;
    std::unique_ptr<Engine> m_engine;
    std::filesystem::path   m_path;
    std::string             m_day;
    int                     m_keepDays {0};

    void prepareLocked(const std::filesystem::path& path, int keepDays, const std::string& timestamp);
    void closeLocked();
};

} // namespace xmq
