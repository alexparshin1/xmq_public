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

#include "MqttAddons.h"

#include "Settings/Settings.h"
#include "base/ReasonCode.h"
#include "base/Topic.h"
#include "service/CMqttAddons.h"

#include <algorithm>
#include <cctype>
#include <stdexcept>
#include <unordered_set>

using namespace std;

namespace xmq {

namespace {

string trim(const string& text)
{
    const auto first = text.find_first_not_of(" \t\r\n");
    const auto last = text.find_last_not_of(" \t\r\n");
    return first == string::npos ? string() : text.substr(first, last - first + 1);
}

vector<string> split(const string& text, const char delimiter)
{
    vector<string> result;
    size_t         start = 0;
    while (start <= text.size())
    {
        const auto end = text.find(delimiter, start);
        result.push_back(end == string::npos ? text.substr(start) : text.substr(start, end - start));
        if (end == string::npos)
        {
            break;
        }
        start = end + 1;
    }
    return result;
}

vector<string> linesOf(const sptk::Variant& value)
{
    vector<string> lines;
    if (value.isNull())
    {
        return lines;
    }
    const string text(value.asString().c_str());
    for (const auto& line: split(text, '\n'))
    {
        const auto trimmed = trim(line);
        if (!trimmed.empty())
        {
            lines.push_back(trimmed);
        }
    }
    return lines;
}

string lower(string text)
{
    for (auto& c: text)
    {
        c = static_cast<char>(tolower(static_cast<unsigned char>(c)));
    }
    return text;
}

void validateGroupName(const string& name)
{
    if (name.empty())
    {
        throw invalid_argument("The configuration key 'mqtt_addons.client_groups' contains a group with an empty name.");
    }
    if (lower(name) == "all" || lower(name) == "remaining")
    {
        throw invalid_argument("The configuration key 'mqtt_addons.client_groups' cannot declare reserved group '" + name + "'.");
    }
    if (name.find_first_of("/+#") != string::npos || name.find('\0') != string::npos)
    {
        throw invalid_argument("The configuration key 'mqtt_addons.client_groups' has an invalid group name '" + name + "'; '/' '+' '#' and NUL are not allowed.");
    }
    if (name.find_first_of(" \t\r\n=") != string::npos)
    {
        throw invalid_argument("The configuration key 'mqtt_addons.client_groups' has an invalid group name '" + name + "'; whitespace and '=' are not allowed.");
    }
}

} // namespace

uint16_t listenerPortFromKey(const string_view key)
{
    const auto colon = key.find(':');
    if (colon == string_view::npos || key.substr(0, colon) != "tcp")
    {
        return 0;
    }
    try
    {
        const auto port = stoul(string(key.substr(colon + 1)));
        return port > 65535 ? 0 : static_cast<uint16_t>(port);
    }
    catch (const exception&)
    {
        return 0;
    }
}

string disconnectInitiatorName(const uint8_t initiator)
{
    switch (initiator)
    {
        case 1: return "CLIENT";
        case 2: return "SERVER";
        case 3: return "SESSION_TAKEN_OVER";
        default: return "UNSPECIFIED";
    }
}

string disconnectReasonName(const uint8_t initiator, const uint8_t reasonCode)
{
    if (initiator == 3)
    {
        return "SESSION_TAKEN_OVER";
    }
    switch (static_cast<ReasonCode>(reasonCode))
    {
        case ReasonCode::Success: return "NORMAL_DISCONNECTION";
        case ReasonCode::UnspecifiedError: return "UNSPECIFIED_ERROR";
        case ReasonCode::MalformedPacket: return "MALFORMED_PACKET";
        case ReasonCode::ProtocolError: return "PROTOCOL_ERROR";
        case ReasonCode::ImplementationSpecificError: return "IMPLEMENTATION_SPECIFIC_ERROR";
        case ReasonCode::UnsupportedProtocolVersion: return "UNSUPPORTED_PROTOCOL_VERSION";
        case ReasonCode::IdentifierRejected: return "CLIENT_IDENTIFIER_NOT_VALID";
        case ReasonCode::AuthenticationFailed: return "BAD_USER_NAME_OR_PASSWORD";
        case ReasonCode::NotAuthorized: return "NOT_AUTHORIZED";
        case ReasonCode::ServerUnavailable: return "SERVER_UNAVAILABLE";
        case ReasonCode::ServerBusy: return "SERVER_BUSY";
        case ReasonCode::Banned: return "BANNED";
        case ReasonCode::QosNotSupported: return "QOS_NOT_SUPPORTED";
        case ReasonCode::PacketTooLarge: return "PACKET_TOO_LARGE";
        case ReasonCode::QuotaExceeded: return "QUOTA_EXCEEDED";
        case ReasonCode::PayloadFormatInvalid: return "PAYLOAD_FORMAT_INVALID";
        case ReasonCode::RetainNotSupported: return "RETAIN_NOT_SUPPORTED";
        case ReasonCode::WillQoSNotSupported: return "QOS_NOT_SUPPORTED";
        case ReasonCode::ConnectionRateExceeded: return "CONNECTION_RATE_EXCEEDED";
        default: return "UNSPECIFIED_ERROR";
    }
}

string encodeLifecycleIdentifier(const string_view value)
{
    string result;
    result.reserve(value.size() + 8);
    for (const char c: value)
    {
        switch (c)
        {
            case '%': result += "%25"; break;
            case '+': result += "%2B"; break;
            case '#': result += "%23"; break;
            case '/': result += "%2F"; break;
            default: result.push_back(c); break;
        }
    }
    return result;
}

string dropReasonName(const string_view reason)
{
    if (reason == "client_queue_full") return "Client Message Queue Full";
    if (reason == "shared_subscription_queue_full") return "Shared Subscription Queue Full";
    if (reason == "qos0_memory_exceeded") return "QoS 0 Memory Exceeded";
    if (reason == "write_not_possible") return "QoS 0 Channel Not Writable";
    if (reason == "packet_too_large") return "Maximum Packet Size Exceeded";
    if (reason == "policy_prevented") return "Extension Prevented";
    if (reason == "internal") return "Internal Error";
    if (reason.empty()) return "Internal Error";
    return string(reason);
}

MqttAddonsConfig parseMqttAddonsConfig(const CMqttAddons& values)
{
    MqttAddonsConfig config;
    config.expiredEnabled = !values.m_expired_enabled.isNull() && values.m_expired_enabled.asBool();
    config.droppedEnabled = !values.m_dropped_enabled.isNull() && values.m_dropped_enabled.asBool();
    config.deadEnabled = !values.m_dead_enabled.isNull() && values.m_dead_enabled.asBool();
    config.lifecycleEnabled = !values.m_client_lifecycle_enabled.isNull() && values.m_client_lifecycle_enabled.asBool();

    config.lifecycleIdentifier = values.m_lifecycle_identifier.isNull()
                                     ? string("client-id")
                                     : lower(trim(values.m_lifecycle_identifier.asString().c_str()));
    if (config.lifecycleIdentifier.empty())
    {
        config.lifecycleIdentifier = "client-id";
    }
    if (config.lifecycleIdentifier != "client-id" && config.lifecycleIdentifier != "username")
    {
        throw invalid_argument("The configuration key 'mqtt_addons.lifecycle_identifier' must be 'client-id' or 'username', got '" +
                               config.lifecycleIdentifier + "'.");
    }

    unordered_set<string> groupNames;
    for (const auto& line: linesOf(values.m_client_groups.value()))
    {
        if (line.starts_with('#'))
        {
            continue;
        }
        const auto equals = line.find('=');
        if (equals == string::npos)
        {
            throw invalid_argument("The configuration key 'mqtt_addons.client_groups' expects 'name=client-id|username:pattern[,pattern...]', got '" + line + "'.");
        }
        const auto name = trim(line.substr(0, equals));
        validateGroupName(name);
        if (!groupNames.insert(lower(name)).second)
        {
            throw invalid_argument("The configuration key 'mqtt_addons.client_groups' declares group '" + name + "' more than once.");
        }
        const auto rest = trim(line.substr(equals + 1));
        const auto colon = rest.find(':');
        if (colon == string::npos)
        {
            throw invalid_argument("The configuration key 'mqtt_addons.client_groups' expects '<type>:<pattern>' for group '" + name + "'.");
        }
        const auto type = lower(trim(rest.substr(0, colon)));
        if (type != "client-id" && type != "username")
        {
            throw invalid_argument("The configuration key 'mqtt_addons.client_groups' has invalid identifier type '" + type +
                                   "' for group '" + name + "'; expected 'client-id' or 'username'.");
        }
        MqttAddonClientGroup group;
        group.name = name;
        group.identifierType = type;
        for (const auto& rawPattern: split(rest.substr(colon + 1), ','))
        {
            const auto pattern = trim(rawPattern);
            if (pattern.empty())
            {
                throw invalid_argument("The configuration key 'mqtt_addons.client_groups' has an empty pattern for group '" + name + "'.");
            }
            try
            {
                group.regexes.emplace_back(pattern, regex::ECMAScript);
            }
            catch (const regex_error& e)
            {
                throw invalid_argument("The configuration key 'mqtt_addons.client_groups' has an invalid pattern '" + pattern +
                                       "' for group '" + name + "': " + e.what() + ".");
            }
            group.patterns.push_back(pattern);
        }
        if (group.patterns.empty())
        {
            throw invalid_argument("The configuration key 'mqtt_addons.client_groups' has no patterns for group '" + name + "'.");
        }
        config.groups.push_back(std::move(group));
    }

    config.allEnabled = values.m_lifecycle_all_enabled.isNull()
                            ? config.groups.empty()
                            : values.m_lifecycle_all_enabled.asBool();
    config.remainingEnabled = values.m_lifecycle_remaining_enabled.isNull()
                                  ? !config.groups.empty()
                                  : values.m_lifecycle_remaining_enabled.asBool();

    unordered_set<string> declaredFilters;
    for (const auto& line: linesOf(values.m_declared_shared_subscriptions.value()))
    {
        if (line.starts_with('#'))
        {
            continue;
        }
        const auto tokens = split(line, ' ');
        vector<string> nonEmpty;
        for (const auto& token: tokens)
        {
            const auto trimmed = trim(token);
            if (!trimmed.empty())
            {
                nonEmpty.push_back(trimmed);
            }
        }
        if (nonEmpty.empty())
        {
            continue;
        }
        const auto& fullFilter = nonEmpty[0];
        if (!fullFilter.starts_with("$share/") || fullFilter.size() < 10)
        {
            throw invalid_argument("The configuration key 'mqtt_addons.declared_shared_subscriptions' expects a '$share/<group>/<filter>' subscription, got '" + fullFilter + "'.");
        }
        const auto afterShare = fullFilter.substr(7);
        const auto slash = afterShare.find('/');
        if (slash == string::npos || slash == 0 || slash + 1 >= afterShare.size())
        {
            throw invalid_argument("The configuration key 'mqtt_addons.declared_shared_subscriptions' expects '$share/<group>/<filter>', got '" +
                                   fullFilter + "'.");
        }
        const auto group = afterShare.substr(0, slash);
        const auto filter = afterShare.substr(slash + 1);
        if (group.find_first_of("+#/") != string::npos || group.find('\0') != string::npos)
        {
            throw invalid_argument("The configuration key 'mqtt_addons.declared_shared_subscriptions' has invalid share group '" +
                                   group + "' for '" + fullFilter + "'.");
        }
        if (filter.find('\0') != string::npos || filter.find('/') == 0)
        {
            throw invalid_argument("The configuration key 'mqtt_addons.declared_shared_subscriptions' has invalid filter '" +
                                   filter + "' for '" + fullFilter + "'.");
        }
        for (const auto& level: split(filter, '/'))
        {
            if (level.empty() || (level.size() != 1 && level.find_first_of("#+") != string::npos) ||
                (level.find('#') != string::npos && level != "#"))
            {
                throw invalid_argument("The configuration key 'mqtt_addons.declared_shared_subscriptions' has invalid filter '" +
                                       filter + "' for '" + fullFilter + "'.");
            }
        }
        if (filter[0] == '$' && !(filter == "$SYS" || filter.starts_with("$SYS/") ||
                                  filter == "$cluster" || filter.starts_with("$cluster/") ||
                                  filter == "$sparkplug" || filter.starts_with("$sparkplug/") ||
                                  filter == "$expired" || filter.starts_with("$expired/") ||
                                  filter == "$dropped" || filter.starts_with("$dropped/") ||
                                  filter == "$dead" || filter.starts_with("$dead/") ||
                                  filter == "$client-events" || filter.starts_with("$client-events/")))
        {
            throw invalid_argument("The configuration key 'mqtt_addons.declared_shared_subscriptions' has unsupported system filter '" +
                                   filter + "' for '" + fullFilter + "'.");
        }
        if (!declaredFilters.insert(fullFilter).second)
        {
            throw invalid_argument("The configuration key 'mqtt_addons.declared_shared_subscriptions' declares '" + fullFilter + "' more than once.");
        }
        MqttAddonDeclaredSubscription declared;
        declared.fullFilter = fullFilter;
        declared.topicFilter = filter;
        declared.shareGroup = group;
        for (size_t i = 1; i < nonEmpty.size(); ++i)
        {
            const auto& option = nonEmpty[i];
            const auto equals = option.find('=');
            if (equals == string::npos)
            {
                throw invalid_argument("The configuration key 'mqtt_addons.declared_shared_subscriptions' has invalid option '" +
                                       option + "' for '" + fullFilter + "'.");
            }
            const auto key = lower(option.substr(0, equals));
            const auto value = option.substr(equals + 1);
            try
            {
                if (key == "qos")
                {
                    const auto qos = stoi(value);
                    if (qos < 0 || qos > 2)
                    {
                        throw invalid_argument("qos must be 0, 1 or 2");
                    }
                    declared.qos = qos;
                }
                else if (key == "expiry")
                {
                    declared.expirySeconds = stoi(value);
                    if (declared.expirySeconds < 0)
                    {
                        throw invalid_argument("expiry must not be negative");
                    }
                }
                else if (key == "max_messages")
                {
                    declared.maxMessages = static_cast<size_t>(stoull(value));
                    if (declared.maxMessages == 0)
                    {
                        throw invalid_argument("max_messages must be positive");
                    }
                }
                else
                {
                    throw invalid_argument("unknown option '" + key + "'");
                }
            }
            catch (const invalid_argument& e)
            {
                throw invalid_argument("The configuration key 'mqtt_addons.declared_shared_subscriptions' has invalid option '" +
                                       option + "' for '" + fullFilter + "': " + e.what() + ".");
            }
        }
        config.declared.push_back(std::move(declared));
    }
    return config;
}

MqttAddonsConfig mqttAddonsConfigFrom(const Settings& settings)
{
    return parseMqttAddonsConfig(settings.mqttAddonsSettings());
}

} // namespace xmq
