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
#include <vector>

namespace xmq {

/// One member as the shared storage reports it: what to call it, where it links and whether its
/// lease is held. A plain record, so storage/ does not depend on the server's coordinator types.
struct ClusterRegistryMember
{
    std::string m_name;     ///< Node name.
    std::string m_hostPort; ///< TLS endpoint, host:port.
    bool        m_alive {}; ///< Holds its lease: it is running.
    std::string m_nodeId;   ///< Identity within this storage, independent of its display name.
    std::string m_xmqVersion; ///< XMQ version the member reported at join; empty for older nodes.
};

/// The membership view read by the cluster registry and by administration.
struct ClusterRegistrySnapshot
{
    std::vector<ClusterRegistryMember> m_members;
    std::string                        m_coordinatorName;
};

} // namespace xmq
