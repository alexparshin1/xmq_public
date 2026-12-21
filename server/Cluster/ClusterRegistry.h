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

#include "storage/ClusterRegistrySnapshot.h"
#include "storage/RedisStorage.h"

#include <string>

namespace xmq::cluster {

/**
 * @brief The cluster registry operations, on a lane of their own.
 *
 * Membership, the coordinator view and forced removal live in the shared Redis storage, but they
 * are not record writes: keeping them here rather than on RedisStorage lets a later backend
 * declare that it cannot serve as a cluster's shared storage, without implementing them.
 */
class XMQ_EXPORT ClusterRegistry final
{
public:
    using Snapshot = ClusterRegistrySnapshot;

    /**
     * @brief Constructor.
     * @param redisStorage      The storage facade.
     * @param lane              The lane the registry operations run on. Empty acquires one
     *                          dedicated lane for the registry's lifetime.
     */
    explicit ClusterRegistry(SRedisStorage redisStorage, SRedisLane lane = {});

    ClusterRegistry(const ClusterRegistry&) = delete;
    ClusterRegistry& operator=(const ClusterRegistry&) = delete;

    /// Read-only view for administration, including from a Standalone or stopped broker.
    /// Does not acquire a lease, join, or renew membership.
    [[nodiscard]] Snapshot readSnapshot();

    /// Atomically refuse a live lease, revoke automatic rejoin, and retain recovery work.
    /// Returns false if the target still has a lease. Redis must be reachable.
    bool removeOfflineMember(const std::string& nodeId);

    /// 1: a member; 0: not a member of a cluster that exists; -1: there is no cluster.
    [[nodiscard]] int membership(const std::string& nodeId);

    /// Delete every cluster key: membership, names, terms, the coordinator and the leases.
    /// For tests, which start a new cluster on a storage the previous one used.
    void clearClusterState();

private:
    SRedisStorage m_redisStorage;
    SRedisLane    m_lane;
};

} // namespace xmq::cluster
