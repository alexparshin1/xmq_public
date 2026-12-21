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

namespace xmq::redis {

/// Every key the broker reads or writes, built in one place.
///
/// The session namespace (Storage::sessionNamespace(): the node's GUID with a colon, empty for a
/// cluster member) is passed explicitly - it is the caller's fact, not something a key builder may
/// guess. The cluster keys are fixed names and take no namespace: they belong to the cluster's own
/// registry on the shared storage, whatever session namespaces run beside it.
///
/// Naming conventions kept from before the facade:
///   node_[name]                - the node's settings.
///   node_[name]_sessions       - set of the node's client ids.
///   session_[client_id]        - one session's packed record.
///   session_[client_id]_messages - hash of its queued messages.

inline std::string session(std::string_view ns, std::string_view clientId)
{
    return std::string(ns) + "session_" + std::string(clientId);
}

inline std::string sessionMessages(std::string_view ns, std::string_view clientId)
{
    return std::string(ns) + "session_" + std::string(clientId) + "_messages";
}

inline std::string sessionQos2(std::string_view ns, std::string_view clientId)
{
    return std::string(ns) + "session_" + std::string(clientId) + "_qos2";
}

inline std::string sessionOwner(std::string_view ns, std::string_view clientId)
{
    return std::string(ns) + "session_" + std::string(clientId) + "_owner";
}

inline std::string nodeSessions(std::string_view ns, std::string_view nodeName)
{
    return std::string(ns) + "node_" + std::string(nodeName) + "_sessions";
}

inline std::string nodeRetained(std::string_view ns, std::string_view nodeName)
{
    return std::string(ns) + "node_" + std::string(nodeName) + "_retained";
}

inline std::string nodeRecord(std::string_view nodeName)
{
    return std::string("node_") + std::string(nodeName);
}

/// The cluster registry: fixed names, no namespace.

inline std::string clusterMembers() { return "cluster:members"; }
inline std::string clusterAdmission() { return "cluster:admission"; }
inline std::string clusterNames() { return "cluster:names"; }
inline std::string clusterNode(std::string_view nodeId) { return "cluster:node:" + std::string(nodeId); }
inline std::string clusterAlive(std::string_view nodeId) { return "cluster:alive:" + std::string(nodeId); }
inline std::string clusterCoordinator() { return "cluster:coordinator"; }
inline std::string clusterAdopt(std::string_view nodeId) { return "cluster:adopt:" + std::string(nodeId); }
inline std::string clusterRecovery() { return "cluster:recovery"; }
inline std::string clusterRevoked() { return "cluster:revoked"; }
inline std::string clusterTerm() { return "cluster:term"; }
inline std::string retainedRevision(std::string_view shard) { return "cluster:retained_rev:" + std::string(shard); }
inline std::string retained(std::string_view shard) { return "cluster:retained:" + std::string(shard); }

// Identity keys, read and written by the StorageIdentity script.

inline std::string storageId() { return "storage:id"; }
inline std::string clusterId() { return "cluster:id"; }

} // namespace xmq::redis