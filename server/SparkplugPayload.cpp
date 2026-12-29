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

#include "SparkplugPayload.h"

#include <cmath>
#include <cstring>
#include <iomanip>
#include <sstream>
#include <utility>

using namespace std;

namespace xmq {

namespace {

bool readVarint(const string_view data, size_t& pos, uint64_t& value)
{
    value = 0;
    unsigned shift = 0;
    for (int bytes = 0; bytes < 10; ++bytes)
    {
        if (pos >= data.size())
            return false;
        const auto byte = static_cast<uint8_t>(data[pos++]);
        value |= static_cast<uint64_t>(byte & 0x7fU) << shift;
        if ((byte & 0x80U) == 0)
            return true;
        shift += 7;
    }
    return false;
}

bool readLengthDelimited(const string_view data, size_t& pos, string_view& out)
{
    uint64_t length = 0;
    if (!readVarint(data, pos, length) || length > data.size() - pos)
        return false;
    out = data.substr(pos, static_cast<size_t>(length));
    pos += static_cast<size_t>(length);
    return true;
}

bool skipField(const string_view data, size_t& pos, const unsigned wire)
{
    switch (wire)
    {
        case 0:
        {
            uint64_t ignored = 0;
            return readVarint(data, pos, ignored);
        }
        case 1:
            if (pos + 8 > data.size())
                return false;
            pos += 8;
            return true;
        case 2:
        {
            uint64_t length = 0;
            if (!readVarint(data, pos, length) || length > data.size() - pos)
                return false;
            pos += static_cast<size_t>(length);
            return true;
        }
        case 5:
            if (pos + 4 > data.size())
                return false;
            pos += 4;
            return true;
        default:
            return false;
    }
}

bool parseMetric(const string_view bytes, SparkplugMetric& metric, string& error)
{
    size_t pos = 0;
    while (pos < bytes.size())
    {
        uint64_t key = 0;
        if (!readVarint(bytes, pos, key))
        {
            error = "truncated metric field key";
            return false;
        }
        const auto field = key >> 3;
        const auto wire = static_cast<unsigned>(key & 7U);
        switch (field)
        {
            case 1:
            {
                string_view value;
                if (wire != 2 || !readLengthDelimited(bytes, pos, value))
                {
                    error = "invalid metric name field";
                    return false;
                }
                metric.hasName = true;
                metric.name = string(value);
                break;
            }
            case 2:
            {
                if (wire != 0 || !readVarint(bytes, pos, metric.alias))
                {
                    error = "invalid metric alias field";
                    return false;
                }
                metric.hasAlias = true;
                break;
            }
            case 3:
            {
                if (wire != 0 || !readVarint(bytes, pos, metric.timestamp))
                {
                    error = "invalid metric timestamp field";
                    return false;
                }
                metric.hasTimestamp = true;
                break;
            }
            case 4:
            {
                uint64_t value = 0;
                if (wire != 0 || !readVarint(bytes, pos, value) || value > 0xffffffffULL)
                {
                    error = "invalid metric datatype field";
                    return false;
                }
                metric.hasDatatype = true;
                metric.datatype = static_cast<uint32_t>(value);
                break;
            }
            case 5:
            case 6:
            case 7:
            case 14:
            {
                uint64_t value = 0;
                if (wire != 0 || !readVarint(bytes, pos, value))
                {
                    error = "invalid metric boolean field";
                    return false;
                }
                if (field == 5)
                    metric.isHistorical = value != 0;
                else if (field == 6)
                    metric.isTransient = value != 0;
                else if (field == 7)
                    metric.isNull = value != 0;
                else
                {
                    if (metric.valueKind != SparkplugMetric::ValueKind::None)
                    {
                        error = "metric has more than one value";
                        return false;
                    }
                    metric.valueKind = SparkplugMetric::ValueKind::Bool;
                    metric.boolValue = value != 0;
                }
                break;
            }
            case 10:
            {
                uint64_t value = 0;
                if (wire != 0 || !readVarint(bytes, pos, value) || value > 0xffffffffULL)
                {
                    error = "invalid metric int_value field";
                    return false;
                }
                if (metric.valueKind != SparkplugMetric::ValueKind::None)
                {
                    error = "metric has more than one value";
                    return false;
                }
                metric.valueKind = SparkplugMetric::ValueKind::Int;
                metric.intValue = static_cast<uint32_t>(value);
                break;
            }
            case 11:
            {
                if (wire != 0 || !readVarint(bytes, pos, metric.longValue))
                {
                    error = "invalid metric long_value field";
                    return false;
                }
                if (metric.valueKind != SparkplugMetric::ValueKind::None)
                {
                    error = "metric has more than one value";
                    return false;
                }
                metric.valueKind = SparkplugMetric::ValueKind::Long;
                break;
            }
            case 12:
            {
                if (wire != 5 || pos + 4 > bytes.size())
                {
                    error = "invalid metric float_value field";
                    return false;
                }
                float value = 0;
                memcpy(&value, bytes.data() + pos, sizeof(value));
                pos += 4;
                if (metric.valueKind != SparkplugMetric::ValueKind::None)
                {
                    error = "metric has more than one value";
                    return false;
                }
                metric.valueKind = SparkplugMetric::ValueKind::Float;
                metric.doubleValue = value;
                break;
            }
            case 13:
            {
                if (wire != 1 || pos + 8 > bytes.size())
                {
                    error = "invalid metric double_value field";
                    return false;
                }
                double value = 0;
                memcpy(&value, bytes.data() + pos, sizeof(value));
                pos += 8;
                if (metric.valueKind != SparkplugMetric::ValueKind::None)
                {
                    error = "metric has more than one value";
                    return false;
                }
                metric.valueKind = SparkplugMetric::ValueKind::Double;
                metric.doubleValue = value;
                break;
            }
            case 15:
            {
                string_view value;
                if (wire != 2 || !readLengthDelimited(bytes, pos, value))
                {
                    error = "invalid metric string_value field";
                    return false;
                }
                if (metric.valueKind != SparkplugMetric::ValueKind::None)
                {
                    error = "metric has more than one value";
                    return false;
                }
                metric.valueKind = SparkplugMetric::ValueKind::String;
                metric.stringValue = string(value);
                break;
            }
            case 16:
            {
                string_view value;
                if (wire != 2 || !readLengthDelimited(bytes, pos, value))
                {
                    error = "invalid metric bytes_value field";
                    return false;
                }
                if (metric.valueKind != SparkplugMetric::ValueKind::None)
                {
                    error = "metric has more than one value";
                    return false;
                }
                metric.valueKind = SparkplugMetric::ValueKind::Bytes;
                metric.stringValue = string(value);
                break;
            }
            default:
                if (!skipField(bytes, pos, wire))
                {
                    error = "malformed metric field " + to_string(field);
                    return false;
                }
                break;
        }
    }
    return true;
}

bool parsePayload(const string_view bytes, SparkplugPayload& payload, string& error)
{
    size_t pos = 0;
    while (pos < bytes.size())
    {
        uint64_t key = 0;
        if (!readVarint(bytes, pos, key))
        {
            error = "truncated payload field key";
            return false;
        }
        const auto field = key >> 3;
        const auto wire = static_cast<unsigned>(key & 7U);
        switch (field)
        {
            case 1:
                if (wire != 0 || !readVarint(bytes, pos, payload.timestamp))
                {
                    error = "invalid payload timestamp field";
                    return false;
                }
                payload.hasTimestamp = true;
                break;
            case 2:
            {
                string_view value;
                if (wire != 2 || !readLengthDelimited(bytes, pos, value))
                {
                    error = "invalid payload metric field";
                    return false;
                }
                SparkplugMetric metric;
                if (!parseMetric(value, metric, error))
                    return false;
                payload.metrics.push_back(std::move(metric));
                break;
            }
            case 3:
                if (wire != 0 || !readVarint(bytes, pos, payload.seq))
                {
                    error = "invalid payload seq field";
                    return false;
                }
                payload.hasSeq = true;
                break;
            case 4:
            {
                string_view value;
                if (wire != 2 || !readLengthDelimited(bytes, pos, value))
                {
                    error = "invalid payload uuid field";
                    return false;
                }
                payload.uuid = string(value);
                break;
            }
            default:
                if (!skipField(bytes, pos, wire))
                {
                    error = "malformed payload field " + to_string(field);
                    return false;
                }
                break;
        }
    }
    return true;
}

string jsonEscape(const string_view text)
{
    string out;
    out.reserve(text.size() + 2);
    for (const auto c: text)
    {
        switch (c)
        {
            case '"': out += "\\\""; break;
            case '\\': out += "\\\\"; break;
            case '\n': out += "\\n"; break;
            case '\r': out += "\\r"; break;
            case '\t': out += "\\t"; break;
            default:
                if (static_cast<unsigned char>(c) < 0x20)
                {
                    ostringstream escape;
                    escape << "\\u" << std::hex << setw(4) << setfill('0')
                           << static_cast<int>(static_cast<unsigned char>(c));
                    out += escape.str();
                }
                else
                    out.push_back(c);
                break;
        }
    }
    return out;
}

string hexOf(const string_view bytes)
{
    ostringstream out;
    out << hex << setfill('0');
    for (const auto c: bytes)
        out << setw(2) << static_cast<int>(static_cast<unsigned char>(c));
    return out.str();
}

string numberText(const double value)
{
    ostringstream out;
    out << setprecision(17) << value;
    return out.str();
}

string metricValueJson(const SparkplugMetric& metric)
{
    switch (metric.valueKind)
    {
        case SparkplugMetric::ValueKind::Int:
            return to_string(metric.intValue);
        case SparkplugMetric::ValueKind::Long:
            return to_string(metric.longValue);
        case SparkplugMetric::ValueKind::Float:
        case SparkplugMetric::ValueKind::Double:
            return numberText(metric.doubleValue);
        case SparkplugMetric::ValueKind::Bool:
            return metric.boolValue ? "true" : "false";
        case SparkplugMetric::ValueKind::String:
            return "\"" + jsonEscape(metric.stringValue) + "\"";
        case SparkplugMetric::ValueKind::Bytes:
            return "\"" + hexOf(metric.stringValue) + "\"";
        case SparkplugMetric::ValueKind::None:
            return "null";
    }
    return "null";
}

string metricValueText(const SparkplugMetric& metric)
{
    switch (metric.valueKind)
    {
        case SparkplugMetric::ValueKind::Int:
            return to_string(metric.intValue);
        case SparkplugMetric::ValueKind::Long:
            return to_string(metric.longValue);
        case SparkplugMetric::ValueKind::Float:
        case SparkplugMetric::ValueKind::Double:
            return numberText(metric.doubleValue);
        case SparkplugMetric::ValueKind::Bool:
            return metric.boolValue ? "true" : "false";
        case SparkplugMetric::ValueKind::String:
            return metric.stringValue;
        case SparkplugMetric::ValueKind::Bytes:
            return hexOf(metric.stringValue);
        case SparkplugMetric::ValueKind::None:
            return {};
    }
    return {};
}

string sanitizeTopicLevel(const string_view text)
{
    string out;
    out.reserve(text.size());
    for (const auto c: text)
    {
        if (c == '+' || c == '#')
            out.push_back('_');
        else
            out.push_back(c);
    }
    return out;
}

} // namespace

bool decodeSparkplugPayload(const string_view data, SparkplugPayload& payload, string& error)
{
    payload = SparkplugPayload {};
    error.clear();
    if (!parsePayload(data, payload, error))
    {
        payload = SparkplugPayload {};
        return false;
    }
    return true;
}

bool validateSparkplugPayload(const SparkplugPayload& payload, const string_view messageType, string& error)
{
    error.clear();
    bool hasBdSeq = false;
    for (const auto& metric: payload.metrics)
    {
        if (!metric.hasDatatype || metric.datatype == 0)
        {
            error = "metric '" + (metric.hasName ? metric.name : string("<unnamed>")) + "' has no datatype";
            return false;
        }
        if (metric.datatype > 34)
        {
            error = "metric '" + (metric.hasName ? metric.name : string("<unnamed>")) + "' has unknown datatype " +
                    to_string(metric.datatype);
            return false;
        }
        if (!metric.isNull && metric.valueKind == SparkplugMetric::ValueKind::None)
        {
            error = "metric '" + (metric.hasName ? metric.name : string("<unnamed>")) + "' has no value";
            return false;
        }
        if (!metric.isNull)
        {
            const auto datatype = metric.datatype;
            if (datatype >= 1 && datatype <= 8 && datatype != 4 && datatype != 8 &&
                metric.valueKind != SparkplugMetric::ValueKind::Int)
            {
                error = "metric '" + (metric.hasName ? metric.name : string("<unnamed>")) +
                        "' datatype " + to_string(datatype) + " expects int_value";
                return false;
            }
            if ((datatype == 4 || datatype == 8) && metric.valueKind != SparkplugMetric::ValueKind::Long)
            {
                error = "metric '" + (metric.hasName ? metric.name : string("<unnamed>")) +
                        "' datatype " + to_string(datatype) + " expects long_value";
                return false;
            }
            if (datatype == 9 && metric.valueKind != SparkplugMetric::ValueKind::Float)
            {
                error = "metric '" + (metric.hasName ? metric.name : string("<unnamed>")) + "' datatype 9 expects float_value";
                return false;
            }
            if (datatype == 10 && metric.valueKind != SparkplugMetric::ValueKind::Double)
            {
                error = "metric '" + (metric.hasName ? metric.name : string("<unnamed>")) + "' datatype 10 expects double_value";
                return false;
            }
            if (datatype == 11 && metric.valueKind != SparkplugMetric::ValueKind::Bool)
            {
                error = "metric '" + (metric.hasName ? metric.name : string("<unnamed>")) + "' datatype 11 expects boolean_value";
                return false;
            }
            if ((datatype == 12 || datatype == 14) && metric.valueKind != SparkplugMetric::ValueKind::String)
            {
                error = "metric '" + (metric.hasName ? metric.name : string("<unnamed>")) +
                        "' datatype " + to_string(datatype) + " expects string_value";
                return false;
            }
        }
        if (metric.hasName && metric.name == "bdSeq" &&
            (metric.datatype == 1 || metric.datatype == 2 || metric.datatype == 3 ||
             metric.datatype == 4 || metric.datatype == 5 || metric.datatype == 6 ||
             metric.datatype == 7 || metric.datatype == 8))
        {
            hasBdSeq = true;
        }
    }
    if ((messageType == "NBIRTH" || messageType == "NDEATH") && !hasBdSeq)
    {
        error = "Sparkplug " + string(messageType) + " payload has no numeric bdSeq metric";
        return false;
    }
    return true;
}

string sparkplugPayloadToJson(const string_view topic, const SparkplugPayload& payload)
{
    ostringstream out;
    out << "{\"topic\":\"" << jsonEscape(topic) << "\"";
    out << ",\"timestamp\":" << payload.timestamp;
    out << ",\"seq\":" << payload.seq;
    out << ",\"metrics\":[";
    for (size_t i = 0; i < payload.metrics.size(); ++i)
    {
        const auto& metric = payload.metrics[i];
        if (i != 0)
            out << ",";
        out << "{";
        bool first = true;
        if (metric.hasName)
        {
            out << "\"name\":\"" << jsonEscape(metric.name) << "\"";
            first = false;
        }
        if (metric.hasAlias)
        {
            if (!first) out << ",";
            out << "\"alias\":" << metric.alias;
            first = false;
        }
        if (metric.hasTimestamp)
        {
            if (!first) out << ",";
            out << "\"timestamp\":" << metric.timestamp;
            first = false;
        }
        if (!first) out << ",";
        out << "\"datatype\":" << metric.datatype;
        out << ",\"is_null\":" << (metric.isNull ? "true" : "false");
        if (metric.isHistorical)
            out << ",\"is_historical\":true";
        if (metric.isTransient)
            out << ",\"is_transient\":true";
        out << ",\"value\":";
        if (metric.isNull)
            out << "null";
        else
            out << metricValueJson(metric);
        out << "}";
    }
    out << "]}";
    return out.str();
}

vector<SparkplugPublication> sparkplugMetricFanout(const span<const string_view> topicPath,
                                                    const SparkplugPayload& payload)
{
    vector<SparkplugPublication> publications;
    // Topic path: <namespace>/<group_id>/<message_type>/<edge_node_id>[/<device_id>].
    if (topicPath.size() < 4)
        return publications;
    const auto group = sanitizeTopicLevel(topicPath[1]);
    const auto edge = sanitizeTopicLevel(topicPath[3]);
    const auto device = topicPath.size() >= 5 ? sanitizeTopicLevel(topicPath[4]) : string();
    for (const auto& metric: payload.metrics)
    {
        if (!metric.hasName || metric.name.empty() || metric.isNull)
            continue;
        if (metric.valueKind == SparkplugMetric::ValueKind::None)
            continue;
        string topic("$sparkplug/metrics/");
        topic += group;
        topic.push_back('/');
        topic += edge;
        if (!device.empty())
        {
            topic.push_back('/');
            topic += device;
        }
        topic.push_back('/');
        topic += sanitizeTopicLevel(metric.name);
        publications.push_back({std::move(topic), metricValueText(metric)});
    }
    return publications;
}

} // namespace xmq
