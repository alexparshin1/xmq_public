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

ClusterRegistry::ClusterRegistry(SRedisStorage redisStorage, SRedisLane lane)
    : m_redisStorage(std::move(redisStorage))
    , m_lane(lane)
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

ClusterRegistry::Snapshot ClusterRegistry::readSnapshot()
{
    return m_redisStorage->readSnapshot(m_lane);
}

bool ClusterRegistry::removeOfflineMember(const string& nodeId)
{
    return m_redisStorage->removeOfflineMember(m_lane, nodeId);
}

int ClusterRegistry::membership(const string& nodeId)
{
    return m_redisStorage->membership(m_lane, nodeId);
}

void ClusterRegistry::clearClusterState()
{
    m_redisStorage->clearClusterState(m_lane);
}
