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

#include "ClusterRegistry.h"

using namespace std;
using namespace sptk;
using namespace xmq;
using namespace xmq::cluster;

RedisClusterRegistry::RedisClusterRegistry(SRedisStorage redisStorage, SRedisLane lane)
    : m_redisStorage(std::move(redisStorage))
    , m_lane(std::move(lane))
{
    if (!m_redisStorage)
    {
        throw Exception("The cluster registry needs the shared Redis storage.");
    }
    if (!m_lane)
    {
        m_lane = m_redisStorage->dedicatedLane();
    }
}

ClusterRegistry::Snapshot RedisClusterRegistry::readSnapshot()
{
    return m_redisStorage->readSnapshot(m_lane);
}

bool RedisClusterRegistry::removeOfflineMember(const string& nodeId)
{
    return m_redisStorage->removeOfflineMember(m_lane, nodeId);
}

int RedisClusterRegistry::membership(const string& nodeId)
{
    return m_redisStorage->membership(m_lane, nodeId);
}

void RedisClusterRegistry::clearClusterState()
{
    m_redisStorage->clearClusterState(m_lane);
}

std::shared_ptr<ClusterRegistry> xmq::cluster::createClusterRegistry(const SStorageBackend& backend)
{
    if (!backend)
    {
        throw Exception("The cluster registry needs the shared storage backend.");
    }
    if (!backend->capabilities().cluster)
    {
        throw Exception("This storage backend does not support cluster mode.");
    }
    const auto redis = dynamic_pointer_cast<RedisStorage>(backend);
    if (!redis)
    {
        throw Exception("This storage backend does not provide a cluster registry implementation.");
    }
    return make_shared<RedisClusterRegistry>(redis);
}
