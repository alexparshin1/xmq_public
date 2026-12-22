/*
╔══════════════════════════════════════════════════════════════════════════════╗
║                       XMQ Message QUEUE                                      ║
╟──────────────────────────────────────────────────────────────────────────────╢
║  copyright            © 1999-2026 by Alexey Parshin                          ║
║  email                alexeyp@gmail.com                                      ║
║  code review                                                                 ║
╟──────────────────────────────────────────────────────────────────────────────╢
║  This Source Code Form is subject to the terms of the Mozilla Public         ║
║  License, v. 2.0. If a copy of the MPL was not distributed with this         ║
║  file, You can obtain one at https://mozilla.org/MPL/2.0/.                   ║
╚══════════════════════════════════════════════════════════════════════════════╝
*/

#pragma once

#include <string>
#include <string_view>

namespace xmq {

/**
 * @brief The Lua scripts the broker runs, in one catalog.
 *
 * Lua is the broker's only atomicity primitive - there is no MULTI/EXEC/WATCH anywhere - so the
 * texts live with the storage layer that runs them, and the callers name a script instead of
 * carrying its body. keyCount is the number of keys the script's own call sites pass; the batch
 * scripts (RetainedCommit) use every key they are given.
 */
enum class RedisScript
{
    Join, Leave, Members, Snapshot, ClaimSession, ReleaseOwnership, ClaimOrphan,
    HandOver, Status, Acquire, Renew, Requeue, Distribute, TakeAdopted, AdmitAbsent,
    RemoveOffline, RetainedCommit, StorageIdentity, ReliableCommit, MoveSessionSet
};

struct RedisScriptDefinition
{
    std::string_view body;      ///< The script text, verbatim.
    int              keyCount;  ///< Keys the script expects; -1 for a variable number.
};

// Returned by value, not by reference: the switch builds the definition on the spot, and a
// reference would bind to that temporary and dangle the moment the function returns.
[[nodiscard]] RedisScriptDefinition redisScript(RedisScript script);

} // namespace xmq
