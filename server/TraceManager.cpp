/*
 * This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at https://mozilla.org/MPL/2.0/.
 */

#include "TraceManager.h"

#include "common/ConnectMessage.h"
#include "common/DirectoryNames.h"
#include "common/DisconnectMessage.h"
#include "common/PublishMessage.h"
#include "common/SubscribeMessage.h"
#include "common/UnsubscribeMessage.h"
#include "server/Subscription/RetainedMessages.h"

#include <sptk5/DateTime.h>
#include <sptk5/xdoc/Document.h>

#include <algorithm>
#include <cctype>
#include <cerrno>
#include <cstring>
#include <format>
#include <ranges>
#include <set>
#include <sstream>

using namespace std;
using namespace sptk;

namespace xmq {

namespace {

struct PacketTypeInfo
{
    const char*    name;
    Message::Type  type;
};

constexpr PacketTypeInfo packetTypes[] = {
    {"CONNECT", Message::Type::Connect},
    {"CONNACK", Message::Type::ConnectAck},
    {"PUBLISH", Message::Type::Publish},
    {"PUBACK", Message::Type::PublishAck},
    {"PUBREC", Message::Type::PublishReceived},
    {"PUBREL", Message::Type::PublishRelease},
    {"PUBCOMP", Message::Type::PublishComplete},
    {"SUBSCRIBE", Message::Type::Subscribe},
    {"SUBACK", Message::Type::SubscribeAck},
    {"UNSUBSCRIBE", Message::Type::Unsubscribe},
    {"UNSUBACK", Message::Type::UnsubscribeAck},
    {"PINGREQ", Message::Type::PingReq},
    {"PINGRESP", Message::Type::PingResp},
    {"DISCONNECT", Message::Type::Disconnect},
};

uint32_t bitOf(const Message::Type type)
{
    return 1U << static_cast<unsigned>(type);
}

const char* packetTypeName(const Message::Type type)
{
    for (const auto& entry: packetTypes)
    {
        if (entry.type == type)
        {
            return entry.name;
        }
    }
    return "UNKNOWN";
}

uint32_t allPacketTypesMask()
{
    uint32_t mask = 0;
    for (const auto& entry: packetTypes)
    {
        mask |= bitOf(entry.type);
    }
    return mask;
}

string toUpper(string text)
{
    for (auto& character: text)
    {
        character = static_cast<char>(toupper(static_cast<unsigned char>(character)));
    }
    return text;
}

string trim(string text)
{
    const auto first = text.find_first_not_of(" \t\r\n");
    if (first == string::npos)
    {
        return {};
    }
    const auto last = text.find_last_not_of(" \t\r\n");
    return text.substr(first, last - first + 1);
}

/// Parses the comma-separated packet types into a mask and a normalized comma-separated list.
uint32_t parsePacketTypes(const string& text, string& normalized)
{
    normalized.clear();
    if (trim(text).empty())
    {
        for (const auto& entry: packetTypes)
        {
            if (!normalized.empty()) normalized += ',';
            normalized += entry.name;
        }
        return allPacketTypesMask();
    }

    uint32_t mask = 0;
    std::set<Message::Type> chosen;
    string remaining = text;
    size_t start = 0;
    while (start <= remaining.size())
    {
        const auto comma = remaining.find(',', start);
        const auto token = toUpper(trim(remaining.substr(start, comma == string::npos ? string::npos : comma - start)));
        if (!token.empty())
        {
            const auto found = ranges::find_if(packetTypes, [&token](const auto& entry)
                                               { return token == entry.name; });
            if (found == end(packetTypes))
            {
                throw invalid_argument("The trace setting 'packet_types' has an unknown packet type: " + token + ".");
            }
            mask |= bitOf(found->type);
            chosen.insert(found->type);
        }
        if (comma == string::npos) break;
        start = comma + 1;
    }
    if (mask == 0)
    {
        throw invalid_argument("The trace setting 'packet_types' should name at least one packet type.");
    }
    for (const auto& entry: packetTypes)
    {
        if (!chosen.contains(entry.type)) continue;
        if (!normalized.empty()) normalized += ',';
        normalized += entry.name;
    }
    return mask;
}

/// Whether a topic filter is syntactically usable: '#' ends the filter, '+' fills one level.
string topicFilterError(const string& filter)
{
    if (filter.find('\0') != string::npos)
    {
        return "cannot contain a NUL character";
    }
    if (filter.empty())
    {
        return {};
    }
    size_t start = 0;
    while (start <= filter.size())
    {
        const auto slash = filter.find('/', start);
        const auto segment = filter.substr(start, slash == string::npos ? string::npos : slash - start);
        const auto plus = segment.find('+');
        if (plus != string::npos && segment != "+")
        {
            return "'+' must stand alone in a topic level";
        }
        const auto hash = segment.find('#');
        if (hash != string::npos && (segment != "#" || slash != string::npos))
        {
            return "'#' must be the last level of the filter";
        }
        if (slash == string::npos) break;
        start = slash + 1;
    }
    return {};
}

string timestampNow()
{
    const auto now = DateTime::Now().isoDateTimeString(DateTime::PrintAccuracy::MILLISECONDS, true);
    return now.c_str();
}

int64_t epochSeconds()
{
    return chrono::duration_cast<chrono::seconds>(chrono::system_clock::now().time_since_epoch()).count();
}

string escapeText(const string_view text, const size_t limit)
{
    string escaped;
    const auto shown = min(text.size(), limit);
    escaped.reserve(shown + 16);
    constexpr char hex[] = "0123456789abcdef";
    for (size_t index = 0; index < shown; ++index)
    {
        const auto character = static_cast<unsigned char>(text[index]);
        switch (character)
        {
            case '\\': escaped += "\\\\"; break;
            case '"': escaped += "\\\""; break;
            case '\n': escaped += "\\n"; break;
            case '\r': escaped += "\\r"; break;
            case '\t': escaped += "\\t"; break;
            default:
                if (character >= 0x20 && character < 0x7f)
                {
                    escaped += static_cast<char>(character);
                }
                else
                {
                    escaped += "\\x";
                    escaped += hex[character >> 4];
                    escaped += hex[character & 0x0f];
                }
        }
    }
    if (text.size() > limit)
    {
        escaped += "...";
    }
    return escaped;
}

string messageDetails(const Message& message)
{
    if (const auto* publish = dynamic_cast<const PublishMessage*>(&message))
    {
        const auto* destination = publish->destination();
        const string topic(destination ? destination->fullName() : string_view {});
        stringstream out;
        out << "topic='" << escapeText(topic, 256) << "'"
            << " id=" << static_cast<int>(publish->getId())
            << " qos=" << static_cast<int>(publish->getQos())
            << " retain=" << (publish->isRetain() ? 1 : 0)
            << " dup=" << (publish->isDuplicate() ? 1 : 0)
            << " payload=" << publish->payloadSize() << " bytes";
        if (publish->payloadSize() > 0)
        {
            const string_view payload(reinterpret_cast<const char*>(publish->payloadData()), publish->payloadSize());
            out << " \"" << escapeText(payload, 512) << "\"";
        }
        return out.str();
    }

    string text = message.toString();
    const auto name = message.name();
    if (text.starts_with(name))
    {
        size_t position = name.size();
        if (position == text.size())
        {
            return {};
        }
        if (text[position] == ' ')
        {
            ++position;
        }
        return text.substr(position);
    }
    return text;
}

} // namespace

TraceManager::TraceManager(filesystem::path directory)
    : m_directory(directory.empty() ? DirectoryNames::dataDirectory() / "traces" : std::move(directory))
{
    error_code errorCode;
    filesystem::create_directories(m_directory, errorCode);
    if (errorCode)
    {
        m_directoryError = errorCode.message();
    }
    loadIndexLocked();
    m_timer = thread([this]
                     { timerLoop(); });
}

TraceManager::~TraceManager()
{
    {
        const scoped_lock lock(m_mutex);
        m_timerStop = true;
        for (auto& [id, recording]: m_recordings)
        {
            if (recording.view.active)
            {
                stopLocked(recording, "server_stopped", epochSeconds());
            }
        }
        if (m_directoryError.empty())
        {
            saveIndexLocked();
        }
    }
    m_timerCv.notify_all();
    if (m_timer.joinable())
    {
        m_timer.join();
    }
}

vector<string> TraceManager::supportedPacketTypes()
{
    vector<string> names;
    for (const auto& entry: packetTypes)
    {
        names.emplace_back(entry.name);
    }
    return names;
}

void TraceManager::validateFilter(const TraceFilter& filter)
{
    if (filter.maxSeconds < MinimumSeconds || filter.maxSeconds > MaximumSeconds)
    {
        throw invalid_argument("The trace setting 'max_seconds' should be between " +
                               to_string(MinimumSeconds) + " and " + to_string(MaximumSeconds) + ".");
    }
    if (filter.maxBytes < MinimumBytes || filter.maxBytes > MaximumBytes)
    {
        throw invalid_argument("The trace setting 'max_bytes' should be between " +
                               to_string(MinimumBytes) + " and " + to_string(MaximumBytes) + ".");
    }
    if (filter.clientId.find('\0') != string::npos)
    {
        throw invalid_argument("The trace setting 'client_id' cannot contain a NUL character.");
    }
    if (const auto error = topicFilterError(filter.topicFilter); !error.empty())
    {
        throw invalid_argument("The trace setting 'topic_filter' is invalid: " + error + ".");
    }
    string normalized;
    parsePacketTypes(filter.packetTypes, normalized);
}

TraceRecordingView TraceManager::start(const TraceFilter& filter)
{
    validateFilter(filter);

    TraceRecordingView view;
    string normalizedTypes;
    const auto typeMask = parsePacketTypes(filter.packetTypes, normalizedTypes);

    const scoped_lock lock(m_mutex);
    if (!m_directoryError.empty())
    {
        throw Exception("The trace directory '" + m_directory.string() + "' cannot be created: " +
                        m_directoryError);
    }

    const auto stamp = to_string(epochSeconds());
    int sequence = 0;
    do
    {
        view.id = "trace-" + stamp + "-" + to_string(++sequence);
    }
    while (m_recordings.contains(view.id) || filesystem::exists(m_directory / (view.id + ".trace")));

    const auto path = m_directory / (view.id + ".trace");
    Recording recording;
    recording.view.id = view.id;
    recording.view.active = true;
    recording.view.clientId = filter.clientId;
    recording.view.topicFilter = filter.topicFilter;
    recording.view.packetTypes = normalizedTypes;
    recording.view.startedAt = epochSeconds();
    recording.view.maxSeconds = filter.maxSeconds;
    recording.view.maxBytes = filter.maxBytes;
    recording.view.fileName = (view.id + ".trace");
    recording.filter = filter;
    recording.filter.packetTypes = normalizedTypes;
    recording.typeMask = typeMask;
    recording.deadline = chrono::steady_clock::now() + chrono::seconds(filter.maxSeconds);
    errno = 0;
    recording.file.open(path, ios::out | ios::binary | ios::trunc);
    if (!recording.file)
    {
        const auto reason = error_code(errno, generic_category()).message();
        throw Exception("The trace file '" + path.string() + "' cannot be opened: " +
                        (reason.empty() ? string("unknown error") : reason));
    }

    view = recording.view;
    m_recordings.emplace(view.id, std::move(recording));
    m_active.fetch_add(1, memory_order_relaxed);
    saveIndexLocked();
    m_timerCv.notify_all();
    return view;
}

TraceRecordingView TraceManager::stop(const string& id)
{
    const scoped_lock lock(m_mutex);
    const auto iterator = m_recordings.find(id);
    if (iterator == m_recordings.end())
    {
        throw Exception("Trace recording '" + id + "' was not found.");
    }
    if (iterator->second.view.active)
    {
        stopLocked(iterator->second, "user", epochSeconds());
        saveIndexLocked();
    }
    return iterator->second.view;
}

void TraceManager::remove(const string& id)
{
    const scoped_lock lock(m_mutex);
    const auto iterator = m_recordings.find(id);
    if (iterator == m_recordings.end())
    {
        throw Exception("Trace recording '" + id + "' was not found.");
    }
    if (iterator->second.view.active)
    {
        stopLocked(iterator->second, "user", epochSeconds());
    }
    const auto path = m_directory / iterator->second.view.fileName;
    error_code errorCode;
    filesystem::remove(path, errorCode);
    m_recordings.erase(iterator);
    saveIndexLocked();
}

vector<TraceRecordingView> TraceManager::list() const
{
    const scoped_lock lock(m_mutex);
    vector<TraceRecordingView> result;
    result.reserve(m_recordings.size());
    for (const auto& [id, recording]: m_recordings)
    {
        result.push_back(recording.view);
    }
    // Newest first, the order the interface shows them in.
    ranges::sort(result, [](const auto& left, const auto& right)
    {
        if (left.startedAt != right.startedAt) return left.startedAt > right.startedAt;
        return left.id < right.id;
    });
    return result;
}

optional<TraceRecordingView> TraceManager::get(const string& id) const
{
    const scoped_lock lock(m_mutex);
    const auto iterator = m_recordings.find(id);
    if (iterator == m_recordings.end())
    {
        return nullopt;
    }
    return iterator->second.view;
}

string TraceManager::download(const string& id, string& fileName)
{
    const scoped_lock lock(m_mutex);
    const auto iterator = m_recordings.find(id);
    if (iterator == m_recordings.end())
    {
        throw Exception("Trace recording '" + id + "' was not found.");
    }
    auto& recording = iterator->second;
    fileName = recording.view.fileName;
    if (recording.file.is_open())
    {
        recording.file.flush();
    }
    const auto path = m_directory / recording.view.fileName;
    ifstream input(path, ios::binary);
    if (!input)
    {
        const auto reason = error_code(errno, generic_category()).message();
        throw Exception("The trace file '" + path.string() + "' cannot be read: " +
                        (reason.empty() ? string("file not found") : reason));
    }
    return string(istreambuf_iterator<char>(input), istreambuf_iterator<char>());
}

bool TraceManager::matches(const Recording& recording, const string_view clientId, const Message::Type type,
                           const Message* message) const
{
    if (!recording.view.active)
    {
        return false;
    }
    if ((recording.typeMask & bitOf(type)) == 0)
    {
        return false;
    }
    if (!recording.filter.clientId.empty() && recording.filter.clientId != clientId)
    {
        return false;
    }
    if (!recording.filter.topicFilter.empty())
    {
        // The topic filter applies to PUBLISH; other packet types carry no topic and pass.
        if (const auto* publish = dynamic_cast<const PublishMessage*>(message); publish != nullptr)
        {
            const auto* destination = publish->destination();
            const auto topic = destination ? destination->fullName() : string_view {};
            if (!RetainedMessages::matches(recording.filter.topicFilter, topic))
            {
                return false;
            }
        }
    }
    return true;
}

void TraceManager::appendLocked(Recording& recording, const string& line)
{
    if (recording.view.bytesWritten + static_cast<int64_t>(line.size()) > recording.filter.maxBytes)
    {
        ++recording.view.droppedPackets;
        stopLocked(recording, "size", epochSeconds());
        saveIndexLocked();
        return;
    }
    recording.file.write(line.data(), static_cast<streamsize>(line.size()));
    if (!recording.file)
    {
        stopLocked(recording, "error", epochSeconds());
        saveIndexLocked();
        return;
    }
    recording.view.bytesWritten += static_cast<int64_t>(line.size());
    ++recording.view.packetsWritten;
}

void TraceManager::stopLocked(Recording& recording, const char* reason, const int64_t nowSeconds)
{
    if (!recording.view.active)
    {
        return;
    }
    if (recording.file.is_open())
    {
        recording.file.close();
    }
    recording.view.active = false;
    recording.view.endReason = reason;
    recording.view.endedAt = nowSeconds;
    m_active.fetch_sub(1, memory_order_relaxed);
}

void TraceManager::expireLocked()
{
    const auto now = chrono::steady_clock::now();
    bool changed = false;
    for (auto& [id, recording]: m_recordings)
    {
        if (recording.view.active && now >= recording.deadline)
        {
            stopLocked(recording, "duration", epochSeconds());
            changed = true;
        }
    }
    if (changed)
    {
        saveIndexLocked();
    }
}

void TraceManager::timerLoop()
{
    unique_lock lock(m_mutex);
    while (!m_timerStop)
    {
        auto next = chrono::steady_clock::time_point::max();
        for (const auto& [id, recording]: m_recordings)
        {
            if (recording.view.active)
            {
                next = min(next, recording.deadline);
            }
        }
        if (next == chrono::steady_clock::time_point::max())
        {
            m_timerCv.wait(lock, [this]
                           { return m_timerStop || m_active.load(memory_order_relaxed) > 0; });
            continue;
        }
        m_timerCv.wait_until(lock, next);
        if (m_timerStop)
        {
            break;
        }
        expireLocked();
    }
}

void TraceManager::recordMessage(const TraceDirection direction, const string_view clientId,
                                 const Message& message)
{
    if (!tracing())
    {
        return;
    }
    const scoped_lock lock(m_mutex);
    if (m_active.load(memory_order_relaxed) == 0)
    {
        return;
    }
    bool any = false;
    for (const auto& [id, recording]: m_recordings)
    {
        if (matches(recording, clientId, message.type(), &message))
        {
            any = true;
            break;
        }
    }
    if (!any)
    {
        return;
    }

    const string timestamp = timestampNow();
    const string details = messageDetails(message);
    const char* directionText = direction == TraceDirection::Inbound ? "in" : "out";
    const string line = timestamp + " " + directionText + " client='" + escapeText(clientId, 256) +
                        "' " + packetTypeName(message.type()) +
                        (details.empty() ? string {} : " " + details) + "\n";
    for (auto& [id, recording]: m_recordings)
    {
        if (matches(recording, clientId, message.type(), &message))
        {
            appendLocked(recording, line);
            if (m_active.load(memory_order_relaxed) == 0)
            {
                break;
            }
        }
    }
}

void TraceManager::recordOutboundAck(const string_view clientId, const Message* request,
                                     const ReasonCode reasonCode)
{
    if (!tracing() || request == nullptr)
    {
        return;
    }
    using enum Message::Type;
    auto type = request->type();
    switch (type)
    {
        case Publish:
            type = request->getQos() == Qos::Qos2 ? PublishReceived : PublishAck;
            break;
        case PublishRelease:
            type = PublishComplete;
            break;
        case Subscribe:
            type = SubscribeAck;
            break;
        case Unsubscribe:
            type = UnsubscribeAck;
            break;
        case PingReq:
            type = PingResp;
            break;
        default:
            break;
    }
    recordSimple(TraceDirection::Outbound, clientId, type,
                 "id=" + to_string(static_cast<int>(request->getId())) +
                     " reason=" + xmq::toString(reasonCode));
}

void TraceManager::recordSimple(const TraceDirection direction, const string_view clientId,
                                const Message::Type type, const string_view detail)
{
    if (!tracing())
    {
        return;
    }
    const scoped_lock lock(m_mutex);
    if (m_active.load(memory_order_relaxed) == 0)
    {
        return;
    }
    bool any = false;
    for (const auto& [id, recording]: m_recordings)
    {
        if (matches(recording, clientId, type, nullptr))
        {
            any = true;
            break;
        }
    }
    if (!any)
    {
        return;
    }

    const string timestamp = timestampNow();
    const char* directionText = direction == TraceDirection::Inbound ? "in" : "out";
    const string line = timestamp + " " + directionText + " client='" + escapeText(clientId, 256) +
                        "' " + packetTypeName(type) +
                        (detail.empty() ? string {} : " " + string(detail)) + "\n";
    for (auto& [id, recording]: m_recordings)
    {
        if (matches(recording, clientId, type, nullptr))
        {
            appendLocked(recording, line);
            if (m_active.load(memory_order_relaxed) == 0)
            {
                break;
            }
        }
    }
}

void TraceManager::loadIndexLocked()
{
    if (!m_directoryError.empty())
    {
        return;
    }
    const auto path = m_directory / "traces.json";
    if (!filesystem::exists(path))
    {
        return;
    }
    try
    {
        Buffer content;
        content.loadFromFile(path);
        xdoc::Document document;
        document.load(String(content.c_str(), content.bytes()));
        const auto root = document.root();
        const auto recordings = root->findFirst("recordings");
        if (!recordings)
        {
            return;
        }
        bool changed = false;
        for (const auto& node: recordings->nodes())
        {
            TraceRecordingView view;
            view.id = node->getString("id").c_str();
            if (view.id.empty() || view.id.find('/') != string::npos || view.id.find('\\') != string::npos ||
                view.id.find("..") != string::npos)
            {
                continue;
            }
            view.active = node->getBoolean("active");
            view.endReason = node->getString("end_reason").c_str();
            view.clientId = node->getString("client_id").c_str();
            view.topicFilter = node->getString("topic_filter").c_str();
            view.packetTypes = node->getString("packet_types").c_str();
            view.startedAt = node->getInteger("started_at");
            view.endedAt = node->getInteger("ended_at");
            view.maxSeconds = static_cast<int>(node->getInteger("max_seconds"));
            view.maxBytes = static_cast<int>(node->getInteger("max_bytes"));
            view.bytesWritten = node->getInteger("bytes_written");
            view.packetsWritten = node->getInteger("packets_written");
            view.droppedPackets = node->getInteger("dropped_packets");
            view.fileName = node->getString("file_name").c_str();
            if (view.fileName.empty())
            {
                view.fileName = view.id + ".trace";
            }
            if (view.active)
            {
                view.active = false;
                view.endReason = "server_restarted";
                view.endedAt = epochSeconds();
                changed = true;
            }
            Recording recording;
            recording.filter.clientId = view.clientId;
            recording.filter.topicFilter = view.topicFilter;
            recording.filter.packetTypes = view.packetTypes;
            recording.filter.maxSeconds = view.maxSeconds;
            recording.filter.maxBytes = view.maxBytes;
            try
            {
                string normalized;
                recording.typeMask = parsePacketTypes(view.packetTypes, normalized);
                view.packetTypes = std::move(normalized);
            }
            catch (const std::invalid_argument&)
            {
                recording.typeMask = allPacketTypesMask();
            }
            recording.view = std::move(view);
            m_recordings.emplace(recording.view.id, std::move(recording));
        }
        if (changed)
        {
            saveIndexLocked();
        }
    }
    catch (const std::exception&)
    {
        // A corrupt index costs the list, not the broker.
    }
}

void TraceManager::saveIndexLocked() const
{
    if (!m_directoryError.empty())
    {
        return;
    }
    try
    {
        xdoc::Document document;
        const auto root = document.root();
        const auto recordings = root->pushNode("recordings", xdoc::Node::Type::Array);
        for (const auto& [id, recording]: m_recordings)
        {
            const auto item = recordings->pushNode("", xdoc::Node::Type::Object);
            const auto& view = recording.view;
            item->set("id", view.id);
            item->set("active", view.active);
            item->set("end_reason", view.endReason);
            item->set("client_id", view.clientId);
            item->set("topic_filter", view.topicFilter);
            item->set("packet_types", view.packetTypes);
            item->set("started_at", static_cast<int>(view.startedAt));
            item->set("ended_at", static_cast<int>(view.endedAt));
            item->set("max_seconds", view.maxSeconds);
            item->set("max_bytes", view.maxBytes);
            item->set("bytes_written", static_cast<int>(view.bytesWritten));
            item->set("packets_written", static_cast<int>(view.packetsWritten));
            item->set("dropped_packets", static_cast<int>(view.droppedPackets));
            item->set("file_name", view.fileName);
        }
        Buffer output;
        document.exportTo(xdoc::DataFormat::JSON, output, false);
        const auto path = m_directory / "traces.json";
        const auto temporary = m_directory / "traces.json.tmp";
        {
            ofstream file(temporary, ios::binary | ios::trunc);
            if (!file)
            {
                return;
            }
            file.write(reinterpret_cast<const char*>(output.data()), static_cast<streamsize>(output.bytes()));
        }
        error_code errorCode;
        filesystem::rename(temporary, path, errorCode);
        if (errorCode)
        {
            filesystem::remove(temporary, errorCode);
        }
    }
    catch (const std::exception&)
    {
        // The recordings themselves are still being written; the index is for the list.
    }
}

} // namespace xmq
