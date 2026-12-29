/*
╔══════════════════════════════════════════════════════════════════════════════╗
║                       XMQ Message QUEUE                                      ║
╟──────────────────────────────────────────────────────────────────────────────╢
║  copyright            © 1999-2026 by Alexey Parshin                          ║
║  email                alexeyp@gmail.com                                      ║
╟──────────────────────────────────────────────────────────────────────────────╢
║  This Source Code Form is subject to the terms of the Mozilla Public         ║
║  License, v. 2.0. If a copy of the MPL was not distributed with this         ║
║  file, You can obtain one at https://mozilla.org/MPL/2.0/.                   ║
╚══════════════════════════════════════════════════════════════════════════════╝
*/

#include "SparkplugAware.h"

#include "Settings/Settings.h"

#include <chrono>
#include <stdexcept>
#include <vector>

using namespace std;

namespace xmq {

namespace {

constexpr string_view certificatePrefix = "$sparkplug/certificates/";

bool readVarint(const string_view bytes, size_t& pos, uint64_t& value)
{
    value = 0;
    unsigned shift = 0;
    while (pos < bytes.size() && shift < 64)
    {
        const auto byte = static_cast<uint8_t>(bytes[pos++]);
        value |= static_cast<uint64_t>(byte & 0x7fU) << shift;
        if ((byte & 0x80U) == 0)
            return true;
        shift += 7;
    }
    return false;
}

void appendVarint(string& out, uint64_t value)
{
    do
    {
        auto byte = static_cast<uint8_t>(value & 0x7fU);
        value >>= 7;
        if (value != 0)
            byte |= 0x80U;
        out.push_back(static_cast<char>(byte));
    } while (value != 0);
}

} // namespace

string_view sparkplugMessageType(const SparkplugConfig& config,
                                  const span<const string_view> topicPath)
{
    if (!config.m_enabled || topicPath.size() < 4 || topicPath.size() > 5 ||
        topicPath.front() != config.m_namespace)
        return {};
    const auto type = topicPath[2];
    if (type == "NBIRTH" || type == "NDEATH" || type == "DBIRTH" || type == "DDEATH" ||
        type == "NDATA" || type == "DDATA" || type == "NCMD" || type == "DCMD")
        return type;
    return {};
}

SparkplugAction sparkplugActionFor(const SparkplugConfig& config,
                                  const span<const string_view> topicPath)
{
    SparkplugAction action;
    if (!config.m_enabled || topicPath.empty() || topicPath.front() != config.m_namespace)
        return action;
    if (topicPath.size() == 4 && topicPath[2] == "NBIRTH")
    {
        string topic(certificatePrefix);
        for (size_t i = 0; i < topicPath.size(); ++i)
        {
            if (i != 0)
                topic.push_back('/');
            topic.append(topicPath[i]);
        }
        action.certificateTopic = std::move(topic);
        return action;
    }
    if (topicPath.size() == 5 && topicPath[2] == "DBIRTH")
    {
        string topic(certificatePrefix);
        for (size_t i = 0; i < topicPath.size(); ++i)
        {
            if (i != 0)
                topic.push_back('/');
            topic.append(topicPath[i]);
        }
        action.certificateTopic = std::move(topic);
        return action;
    }
    if (topicPath.size() == 4 && topicPath[2] == "NDEATH")
        action.rewriteNdeathTimestamp = config.m_rewriteNdeathTimestamp;
    return action;
}

uint64_t sparkplugTimestampNowMs()
{
    return static_cast<uint64_t>(
        chrono::duration_cast<chrono::milliseconds>(chrono::system_clock::now().time_since_epoch()).count());
}

string rewriteSparkplugTimestamp(const string_view payload, const uint64_t timestampMs)
{
    string       out;
    out.reserve(payload.size() + 16);
    size_t       pos = 0;
    bool         replaced = false;

    while (pos < payload.size())
    {
        const auto fieldStart = pos;
        uint64_t   key = 0;
        if (!readVarint(payload, pos, key))
            return string(payload);
        const auto field = key >> 3;
        const auto wire = static_cast<unsigned>(key & 7U);
        if (field == 0)
            return string(payload);

        switch (wire)
        {
            case 0: // varint
            {
                const auto valueStart = pos;
                uint64_t   value = 0;
                if (!readVarint(payload, pos, value))
                    return string(payload);
                if (field == 1 && !replaced)
                {
                    out.append(payload.substr(fieldStart, valueStart - fieldStart));
                    appendVarint(out, timestampMs);
                    replaced = true;
                }
                else
                {
                    out.append(payload.substr(fieldStart, pos - fieldStart));
                }
                break;
            }
            case 1: // 64-bit
                if (pos + 8 > payload.size())
                    return string(payload);
                pos += 8;
                out.append(payload.substr(fieldStart, pos - fieldStart));
                break;
            case 2: // length-delimited
            {
                uint64_t length = 0;
                if (!readVarint(payload, pos, length) || length > payload.size() - pos)
                    return string(payload);
                pos += static_cast<size_t>(length);
                out.append(payload.substr(fieldStart, pos - fieldStart));
                break;
            }
            case 5: // 32-bit
                if (pos + 4 > payload.size())
                    return string(payload);
                pos += 4;
                out.append(payload.substr(fieldStart, pos - fieldStart));
                break;
            default:
                return string(payload);
        }
    }

    if (!replaced)
    {
        string result;
        result.reserve(payload.size() + 16);
        result.push_back(0x08);
        appendVarint(result, timestampMs);
        result.append(payload);
        return result;
    }
    return out;
}

SparkplugConfig sparkplugConfigFrom(const Settings& settings)
{
    const auto values = settings.sparkplugSettings();
    SparkplugConfig config;
    config.m_enabled = !values.m_enabled.isNull() && values.m_enabled.asBool();
    config.m_namespace = values.m_namespace.isNull() ? "spBv1.0" : std::string(values.m_namespace.asString().c_str());
    if (config.m_namespace.empty())
        config.m_namespace = "spBv1.0";
    config.m_rewriteNdeathTimestamp = !values.m_rewrite_ndeath_timestamp.isNull() &&
                                      values.m_rewrite_ndeath_timestamp.asBool();
    config.m_validatePayloads = !values.m_validate_payloads.isNull() && values.m_validate_payloads.asBool();
    const std::string invalidAction = values.m_invalid_action.isNull()
                                          ? std::string("log")
                                          : std::string(values.m_invalid_action.asString().trim().c_str());
    if (invalidAction == "reject")
        config.m_invalidAction = SparkplugInvalidAction::Reject;
    else if (invalidAction == "drop")
        config.m_invalidAction = SparkplugInvalidAction::Drop;
    else
        config.m_invalidAction = SparkplugInvalidAction::Log;
    config.m_publishJson = !values.m_publish_json.isNull() && values.m_publish_json.asBool();
    config.m_fanoutMetrics = !values.m_fanout_metrics.isNull() && values.m_fanout_metrics.asBool();
    return config;
}

} // namespace xmq
