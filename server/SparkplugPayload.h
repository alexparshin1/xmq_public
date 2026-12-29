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

#include <cstdint>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace xmq {

/// One Sparkplug B metric, as far as the Sparkplug module decodes it.
struct SparkplugMetric
{
    enum class ValueKind
    {
        None,
        Int,
        Long,
        Float,
        Double,
        Bool,
        String,
        Bytes
    };

    bool        hasName {false};
    std::string name;
    bool        hasAlias {false};
    uint64_t    alias {0};
    bool        hasTimestamp {false};
    uint64_t    timestamp {0};
    bool        hasDatatype {false};
    uint32_t    datatype {0};
    bool        isHistorical {false};
    bool        isTransient {false};
    bool        isNull {false};
    ValueKind   valueKind {ValueKind::None};
    uint32_t    intValue {0};
    uint64_t    longValue {0};
    double      doubleValue {0.0};
    bool        boolValue {false};
    std::string stringValue;
};

/// Decoded Sparkplug B Payload message (protobuf wire format).
struct SparkplugPayload
{
    bool                        hasTimestamp {false};
    uint64_t                    timestamp {0};
    bool                        hasSeq {false};
    uint64_t                    seq {0};
    std::string                 uuid;
    std::vector<SparkplugMetric> metrics;
};

/// One internal publication produced by Sparkplug metric fan-out.
struct SparkplugPublication
{
    std::string topic;
    std::string payload;
};

/**
 * @brief Decodes a Sparkplug B Payload from protobuf wire bytes.
 * @return False with a descriptive error on malformed wire data or a malformed metric.
 */
[[nodiscard]] bool decodeSparkplugPayload(std::string_view data, SparkplugPayload& payload, std::string& error);

/**
 * @brief Validates a decoded payload for the Sparkplug message type (NBIRTH, NDATA, ...).
 *
 * Checks metric datatype/value consistency and requires the bdSeq metric in NBIRTH and NDEATH.
 */
[[nodiscard]] bool validateSparkplugPayload(const SparkplugPayload& payload, std::string_view messageType, std::string& error);

/// JSON representation of a decoded Sparkplug B payload (for $sparkplug/json/...).
[[nodiscard]] std::string sparkplugPayloadToJson(std::string_view topic, const SparkplugPayload& payload);

/// Per-metric publications ($sparkplug/metrics/<group>/<edge>[/<device>]/<metric>).
[[nodiscard]] std::vector<SparkplugPublication> sparkplugMetricFanout(std::span<const std::string_view> topicPath,
                                                                       const SparkplugPayload& payload);

} // namespace xmq
