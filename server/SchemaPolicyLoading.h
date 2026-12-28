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

#include "PublishSchemaPolicies.h"
#include "Settings/Settings.h"

#include <memory>
#include <string>

namespace xmq {

/**
 * @brief The result of loading the ingress schema policies for a node.
 *
 * `policies` is null when nothing could be loaded (an absent file) and is the only value that matters
 * to the publish path. `notice` is announced once per load (currently: the first-boot import of the
 * legacy file), `warning` is announced when the managed store failed and the file took over.
 */
struct SchemaPoliciesInit
{
    std::shared_ptr<const PublishSchemaPolicies> policies;
    std::string warning;
    std::string notice;
};

/**
 * @brief Loads the ingress schema policies for this node.
 *
 * With a database present, the managed SchemaPolicyStore governs the publish path; the legacy file
 * is imported once, on the first boot, when the store is empty. Without a database (or when the
 * store fails and the file is the source), the legacy file-based configuration is used unchanged.
 *
 * Any store failure falls back to the file, logged, so a broken store never takes validation away.
 *
 * @param importFileOnce  true when this is the first load (start), so an empty store imports the
 *                       legacy file; false for steady-state reloads, where deleting every policy
 *                       must stay deleted.
 */
SchemaPoliciesInit loadSchemaPolicies(const Settings& settings, bool importFileOnce);

} // namespace xmq
