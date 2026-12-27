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

#include <set>
#include <string>
#include <string_view>

namespace xmq::admin_permissions {

/// View dashboard, sessions, statistics, metrics history and alerts.
inline constexpr std::string_view read_state = "read_state";

/// Change listeners, limits, logging, persistence, bridges, the web service and settings.
inline constexpr std::string_view edit_config = "edit_config";

/// Change TLS keys, certificates, authentication settings and the audit log settings.
inline constexpr std::string_view edit_security = "edit_security";

/// Manage users, groups, administrative permissions and topic-permission rules.
inline constexpr std::string_view manage_users = "manage_users";

/// Cluster control operations.
inline constexpr std::string_view manage_cluster = "manage_cluster";

/// Client control operations: disconnect, delete session, subscriptions.
inline constexpr std::string_view manage_sessions = "manage_sessions";

/// Server control operations: start, stop, pause, resume, reload configuration and extensions.
inline constexpr std::string_view manage_server = "manage_server";

/// Diagnostic archive and backup downloads.
inline constexpr std::string_view backup = "backup";

/// Extensions, data integrations and observability (Prometheus, OTLP, history, alerts, trace).
inline constexpr std::string_view manage_extensions = "manage_extensions";

/// Every named permission, in a stable order for the interface.
inline constexpr std::string_view allValues[] = {
    read_state, edit_config, edit_security, manage_users,
    manage_cluster, manage_sessions, manage_server, backup, manage_extensions,
};

/// The complete set of permissions, granted to the Administrators group.
[[nodiscard]] inline std::set<std::string> all()
{
    return {
        std::string(read_state),
        std::string(edit_config),
        std::string(edit_security),
        std::string(manage_users),
        std::string(manage_cluster),
        std::string(manage_sessions),
        std::string(manage_server),
        std::string(backup),
        std::string(manage_extensions),
    };
}

/// Whether the name is one of the administrative permissions.
[[nodiscard]] inline bool isValid(const std::string_view permission)
{
    for (const auto value: allValues)
    {
        if (value == permission)
        {
            return true;
        }
    }
    return false;
}

} // namespace xmq::admin_permissions
