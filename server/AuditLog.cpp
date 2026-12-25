/*
 * This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at https://mozilla.org/MPL/2.0/.
 */

#include "AuditLog.h"

#include <sptk5/DateTime.h>
#include <sptk5/FileLogEngine.h>
#include <sptk5/Logger.h>
#include <sptk5/cutils>

#include <algorithm>
#include <cstdio>
#include <fstream>
#include <sstream>
#include <string_view>

using namespace std;
using namespace sptk;
using namespace xmq;

namespace {

string currentTimestamp()
{
    return DateTime::Now().isoDateTimeString(DateTime::PrintAccuracy::MILLISECONDS).c_str();
}

/// JSON string escaping for the audit record's free-text fields.
string escape(const string& value)
{
    string escaped;
    escaped.reserve(value.size() + 8);
    for (const auto character: value)
    {
        switch (character)
        {
            case '"': escaped += "\\\""; break;
            case '\\': escaped += "\\\\"; break;
            case '\b': escaped += "\\b"; break;
            case '\f': escaped += "\\f"; break;
            case '\n': escaped += "\\n"; break;
            case '\r': escaped += "\\r"; break;
            case '\t': escaped += "\\t"; break;
            default:
                if (static_cast<unsigned char>(character) < 0x20)
                {
                    char code[7];
                    snprintf(code, sizeof(code), "\\u%04x", static_cast<unsigned char>(character));
                    escaped += code;
                }
                else
                {
                    escaped += character;
                }
                break;
        }
    }
    return escaped;
}

/// The date prefix of the last complete record in an existing audit file, or empty when none.
string lastRecordDay(const filesystem::path& path)
{
    constexpr streamoff tailSize = 65536;
    error_code        errorCode;
    if (!filesystem::exists(path, errorCode) || filesystem::file_size(path, errorCode) == 0)
    {
        return {};
    }

    ifstream input(path, ios::binary);
    if (!input)
    {
        return {};
    }
    input.seekg(0, ios::end);
    const auto size = static_cast<streamoff>(input.tellg());
    if (size <= 0)
    {
        return {};
    }
    const auto start = max<streamoff>(0, size - tailSize);
    input.seekg(start);
    string chunk(static_cast<size_t>(size - start), '\0');
    input.read(chunk.data(), static_cast<streamsize>(chunk.size()));

    // A last line without its newline is a record that was not completed; ignore it.
    if (chunk.empty() || chunk.back() != '\n')
    {
        const auto completeEnd = chunk.rfind('\n');
        if (completeEnd == string::npos)
        {
            return {};
        }
        chunk.resize(completeEnd + 1);
    }
    chunk.pop_back(); // the final newline
    const auto lineStart = chunk.rfind('\n');
    const auto line = lineStart == string::npos ? chunk : chunk.substr(lineStart + 1);
    // The record's timestamp is the first field: {"timestamp":"YYYY-MM-DD...
    static constexpr string_view marker = "\"timestamp\":\"";
    if (const auto at = line.find(marker); at != string::npos && line.size() >= at + marker.size() + 10)
    {
        const auto date = line.substr(at + marker.size(), 10);
        if (date[4] == '-' && date[7] == '-')
        {
            return date;
        }
    }
    return {};
}

#ifndef _WIN32
void restrictOwnerOnly(const filesystem::path& path)
{
    error_code ignored;
    filesystem::permissions(path,
                            filesystem::perms::owner_read | filesystem::perms::owner_write,
                            filesystem::perm_options::replace, ignored);
}
#else
void restrictOwnerOnly(const filesystem::path&)
{
}
#endif

string jsonString(const char* value)
{
    return "\"" + escape(value == nullptr ? "" : value) + "\"";
}

string jsonString(const string& value)
{
    return "\"" + escape(value) + "\"";
}

} // namespace

AuditLog::AuditLog(ClockFunction clock)
    : m_clock(std::move(clock))
{
    if (!m_clock)
    {
        m_clock = currentTimestamp;
    }
}

AuditLog::~AuditLog()
{
    close();
}

void AuditLog::closeLocked()
{
    m_engine.reset();
    m_path.clear();
    m_day.clear();
}

void AuditLog::close()
{
    const lock_guard lock(m_mutex);
    closeLocked();
}

filesystem::path AuditLog::currentPath() const
{
    const lock_guard lock(m_mutex);
    return m_path;
}

void AuditLog::prepareLocked(const filesystem::path& path, const int keepDays, const string& timestamp)
{
    if (path.empty())
    {
        throw Exception("Audit log: no file path is configured.");
    }
    if (keepDays < 0)
    {
        throw Exception("The configuration key 'audit.keep_days' should not be negative.");
    }
    if (timestamp.size() < 10)
    {
        throw Exception("Audit log: the timestamp is not valid ISO-8601 text.");
    }
    const auto day = timestamp.substr(0, 10);

    if (!m_engine || m_path != path)
    {
        closeLocked();

        error_code errorCode;
        if (filesystem::is_directory(path, errorCode))
        {
            throw Exception("Audit log '" + path.string() + "' is a directory.");
        }
        if (const auto parent = path.parent_path(); !parent.empty())
        {
            filesystem::create_directories(parent, errorCode);
            if (errorCode)
            {
                throw Exception("Audit log directory '" + parent.string() +
                                "' cannot be created: " + errorCode.message());
            }
        }

        // Read before opening: the FileLogEngine constructor opens the file in append mode and
        // creates an empty one, which would erase the "was there a record for an earlier day"
        // fact the rotation on the next write needs.
        const auto previousDay = lastRecordDay(path);
        try
        {
            auto engine = make_unique<FileLogEngine>(path, true);
            engine->options({LogEngine::Option::ENABLE});
            m_engine = std::move(engine);
        }
        catch (const std::exception& error)
        {
            throw Exception("Audit log '" + path.string() + "' cannot be opened: " + error.what());
        }
        m_path = path;
        m_day = previousDay;
        restrictOwnerOnly(path);
    }

    m_keepDays = keepDays;

    if (m_day.empty())
    {
        m_day = day;
        return;
    }
    if (m_day == day)
    {
        return;
    }

    error_code errorCode;
    const auto hadContent = filesystem::exists(path, errorCode) &&
                            filesystem::file_size(path, errorCode) > 0;
    const auto keepArchives = keepDays > 0
                                  ? static_cast<size_t>(keepDays)
                                  : LogEngine::keepAllArchives;
    const auto archived = m_engine->rotate(keepArchives);
    if (hadContent && archived.empty())
    {
        throw Exception("Audit log '" + path.string() + "': daily rotation failed.");
    }
    m_day = day;
    restrictOwnerOnly(path);
}

void AuditLog::prepare(const filesystem::path& path, const int keepDays)
{
    const lock_guard lock(m_mutex);
    prepareLocked(path, keepDays, m_clock());
}

void AuditLog::write(const filesystem::path& path, const int keepDays,
                     const string& user, const string& operation,
                     const string& target, const bool success, const string& detail,
                     const string& node, const string& nodeAddress,
                     const string& source, const string& sourceAddress)
{
    const lock_guard lock(m_mutex);
    const auto timestamp = m_clock();
    prepareLocked(path, keepDays, timestamp);

    const string line = "{\"timestamp\":" + jsonString(timestamp) +
                        ",\"node\":" + jsonString(node) +
                        ",\"node_address\":" + jsonString(nodeAddress) +
                        ",\"user\":" + jsonString(user) +
                        ",\"source\":" + jsonString(source) +
                        ",\"source_address\":" + jsonString(sourceAddress) +
                        ",\"operation\":" + jsonString(operation) +
                        ",\"target\":" + jsonString(target) +
                        ",\"result\":" + jsonString(success ? "success" : "failure") +
                        ",\"detail\":" + jsonString(detail) + "}";

    if (!m_engine || !m_engine->saveMessage(Logger::Message(LogPriority::Info, line)))
    {
        throw Exception("Audit log '" + path.string() + "': the record could not be written.");
    }
    // Administrative events are few and their evidence is expected to outlive a crash: push the
    // line to the OS with each write rather than leave it in the file stream's buffer.
    m_engine->flush();
}
