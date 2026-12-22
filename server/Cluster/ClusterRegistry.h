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

#include <memory>
#include <string>

namespace xmq::cluster {

/**
 * @brief The cluster registry contract: membership, coordinator view and forced removal.
 *
 * Cluster coordination is not a record write: a backend whose capabilities say cluster=false
 * never implements this interface, and the broker refuses cluster mode on it.
 */
class XMQ_EXPORT ClusterRegistry
{
public:
    using Snapshot = ClusterRegistrySnapshot;

    virtual ~ClusterRegistry() = default;

    /// Read-only view for administration, including from a Standalone or stopped broker.
    /// Does not acquire a lease, join, or renew membership.
    [[nodiscard]] virtual Snapshot readSnapshot() = 0;

    /// Atomically refuse a live lease, revoke automatic rejoin, and retain recovery work.
    /// Returns false if the target still has a lease. Storage must be reachable.
    virtual bool removeOfflineMember(const std::string& nodeId) = 0;

    /// 1: a member; 0: not a member of a cluster that exists; -1: there is no cluster.
    [[nodiscard]] virtual int membership(const std::string& nodeId) = 0;

    /// Delete every cluster key: membership, names, terms, the coordinator and the leases.
    /// For tests, which start a new cluster on a storage the previous one used.
    virtual void clearClusterState() = 0;
};

/// The Redis implementation of the cluster registry.
class XMQ_EXPORT RedisClusterRegistry final
    : public ClusterRegistry
{
public:
    /**
     * @brief Constructor.
     * @param redisStorage      The storage facade.
     * @param lane              The lane the registry operations run on. Empty acquires one
     *                          dedicated lane for the registry's lifetime.
     */
    explicit RedisClusterRegistry(SRedisStorage redisStorage, SRedisLane lane = {});

    RedisClusterRegistry(const RedisClusterRegistry&) = delete;
    RedisClusterRegistry& operator=(const RedisClusterRegistry&) = delete;

    [[nodiscard]] Snapshot readSnapshot() override;
    bool                 removeOfflineMember(const std::string& nodeId) override;
    [[nodiscard]] int    membership(const std::string& nodeId) override;
    void                 clearClusterState() override;

private:
    SRedisStorage m_redisStorage;
    SRedisLane    m_lane;
};

/// Build the cluster registry for a backend, refusing a backend whose capabilities.cluster is false.
[[nodiscard]] std::shared_ptr<ClusterRegistry> createClusterRegistry(const SStorageBackend& backend);

} // namespace xmq::cluster
