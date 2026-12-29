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

namespace xmq {

struct Settings;

/**
 * Sparkplug Aware broker settings, local to a node.
 */
enum class SparkplugInvalidAction
{
    Log,
    Reject,
    Drop
};

struct SparkplugConfig
{
    bool                   m_enabled {false};
    std::string            m_namespace {"spBv1.0"};
    bool                   m_rewriteNdeathTimestamp {false};
    bool                   m_validatePayloads {false};
    SparkplugInvalidAction m_invalidAction {SparkplugInvalidAction::Log};
    bool                   m_publishJson {false};
    bool                   m_fanoutMetrics {false};
};

/**
 * What the Aware broker does with one accepted client publish, decided from its topic.
 */
struct SparkplugAction
{
    /// Retained certificate topic to publish the payload to, empty when none applies.
    std::string certificateTopic;
    /// Rewrite the NDEATH payload timestamp field to the UTC delivery time.
    bool rewriteNdeathTimestamp {false};
};

/**
 * @brief Classifies a publish topic for Sparkplug Aware processing.
 *
 * NBIRTH: <namespace>/<group_id>/NBIRTH/<edge_node_id> -> retained copy on
 *         $sparkplug/certificates/<namespace>/<group_id>/NBIRTH/<edge_node_id>.
 * DBIRTH: <namespace>/<group_id>/DBIRTH/<edge_node_id>/<device_id> -> retained copy on
 *         $sparkplug/certificates/... with the same trailing path.
 * NDEATH: <namespace>/<group_id>/NDEATH/<edge_node_id> -> optionally rewrite payload
 *         field 1 (timestamp) to the delivery time.
 */
[[nodiscard]] SparkplugAction sparkplugActionFor(const SparkplugConfig& config,
                                                 std::span<const std::string_view> topicPath);

/**
 * @brief Returns the Sparkplug message type level (NBIRTH, NDATA, ...) when the topic is a
 * recognised Sparkplug message in the configured namespace, or an empty view otherwise.
 */
[[nodiscard]] std::string_view sparkplugMessageType(const SparkplugConfig& config,
                                                    std::span<const std::string_view> topicPath);

/**
 * @brief Replaces the top-level protobuf field 1 (timestamp, varint) of a Sparkplug payload.
 *
 * Only the wire framing around field 1 is touched; every other field is preserved byte for
 * byte. Malformed wire data is returned unchanged. A payload without field 1 gets the field
 * prepended.
 */
[[nodiscard]] std::string rewriteSparkplugTimestamp(std::string_view payload, uint64_t timestampMs);

/**
 * @brief Returns the current UTC time in milliseconds, the Sparkplug timestamp unit.
 */
[[nodiscard]] uint64_t sparkplugTimestampNowMs();

/// Builds the snapshot config from the settings.
[[nodiscard]] SparkplugConfig sparkplugConfigFrom(const Settings& settings);

} // namespace xmq
