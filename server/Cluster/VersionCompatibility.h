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

#include <string>
#include <string_view>

namespace xmq::cluster {

/// A parsed XMQ version (major.minor[.patch]).
struct XmqVersion
{
    int major {0};
    int minor {0};
    int patch {0};
};

/// Parses major.minor[.patch]. Returns false on a malformed version.
[[nodiscard]] bool parseXmqVersion(std::string_view text, XmqVersion& version);

/**
 * @brief Whether two XMQ versions may share a cluster during a rolling upgrade.
 *
 * The compatibility window is one minor step: same major and at most one minor apart. Patch
 * releases inside a minor line always match. See doc/RollingUpgrades.md.
 */
[[nodiscard]] bool versionsCompatible(std::string_view first, std::string_view second);

/// Human-readable description of the compatibility window, for diagnostics.
[[nodiscard]] std::string compatibilityWindowDescription();

} // namespace xmq::cluster
