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

#pragma once

#include "base/xmq.h"

#include <regex>
#include <string>
#include <vector>

namespace xmq {

class Settings;
class CMqttAddons;

/// One configured lifecycle client group.
struct MqttAddonClientGroup
{
    std::string              name;
    std::string              identifierType {"client-id"}; ///< client-id or username
    std::vector<std::string> patterns;
    std::vector<std::regex>  regexes;
};

/// One broker-declared shared subscription.
struct MqttAddonDeclaredSubscription
{
    std::string fullFilter;   ///< $share/<group>/<filter>
    std::string topicFilter;  ///< <filter>
    std::string shareGroup;
    int         qos {1};
    int         expirySeconds {0};
    size_t      maxMessages {1000};
};

/// Parsed MQTT add-ons configuration.
struct MqttAddonsConfig
{
    bool expiredEnabled {false};
    bool droppedEnabled {false};
    bool deadEnabled {false};
    bool lifecycleEnabled {false};
    std::string lifecycleIdentifier {"client-id"};
    bool allEnabled {true};
    bool remainingEnabled {false};
    std::vector<MqttAddonClientGroup>         groups;
    std::vector<MqttAddonDeclaredSubscription> declared;
};

/// One client lifecycle event, as published under $client-events/.
struct MqttAddonLifecycleEvent
{
    bool        connected {true};
    std::string clientId;
    bool        clientIdBrokerAssigned {false};
    std::string username;
    std::string sourceIp;
    uint16_t    listenerPort {0};
    bool        tlsConnection {false};
    int         mqttVersion {0};
    std::string nodeIp;
    std::vector<std::pair<std::string, std::string>> userProperties;
    std::string disconnectInitiator;
    std::string disconnectReasonCode;
    int64_t     timeElapsedSinceConnectMs {0};
};

/// Parses and validates the add-ons settings. Throws std::invalid_argument naming the key.
[[nodiscard]] MqttAddonsConfig parseMqttAddonsConfig(const CMqttAddons& values);

/// Parses the add-ons section of the server settings.
[[nodiscard]] MqttAddonsConfig mqttAddonsConfigFrom(const Settings& settings);

/// Extracts the TCP port from a listener key ("tcp:1883"), or 0 for anything else.
[[nodiscard]] uint16_t listenerPortFromKey(std::string_view key);

/// Lifecycle event vocabulary for a disconnect initiator and MQTT reason code.
[[nodiscard]] std::string disconnectInitiatorName(uint8_t initiator);
[[nodiscard]] std::string disconnectReasonName(uint8_t initiator, uint8_t reasonCode);

/// Percent-encodes the client id or username for the lifecycle topic.
[[nodiscard]] std::string encodeLifecycleIdentifier(std::string_view value);

/// Human-readable drop reason matching the HiveMQ analytical topic vocabulary.
[[nodiscard]] std::string dropReasonName(std::string_view reason);

} // namespace xmq
