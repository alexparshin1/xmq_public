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

#include "Coordinator.h"
#include "NodeIdentity.h"
#include "server/Server.h"
#include "storage/RedisKeys.h"

using namespace std;
using namespace sptk;
using namespace xmq::cluster;

namespace {

// What JoinScript answers.
constexpr int64_t Joined = 1;
constexpr int64_t ClusterFull = 0;
constexpr int64_t NameTaken = -1;

int64_t ticks(const chrono::steady_clock::time_point time)
{
    return time.time_since_epoch().count();
}

} // namespace

Coordinator::Coordinator(string nodeId, string nodeName, string hostPort, string xmqVersion,
                         SRedisStorage redisStorage, const chrono::milliseconds lease, StateChanged stateChanged,
                         ErrorHandler errorHandler)
    : m_nodeId(std::move(nodeId))
    , m_nodeName(std::move(nodeName))
    , m_hostPort(std::move(hostPort))
    , m_xmqVersion(std::move(xmqVersion))
    , m_runId(NodeIdentity::generate())
    , m_redisStorage(std::move(redisStorage))
    , m_lease(lease)
    // Five steps a lease: a step that is late, or a Redis command that is slow, still leaves four.
    , m_tick(lease / 5)
    , m_stateChanged(std::move(stateChanged))
    , m_errorHandler(std::move(errorHandler))
{
    if (!m_redisStorage)
    {
        throw Exception("A coordinator needs the shared Redis storage.");
    }
    ensureLane(m_lane);
}

Coordinator::Coordinator(string nodeId, string nodeName, string hostPort, SRedisStorage redisStorage,
                         const chrono::milliseconds lease, StateChanged stateChanged, ErrorHandler errorHandler)
    : Coordinator(std::move(nodeId), std::move(nodeName), std::move(hostPort), string(Server::getVersion().c_str()),
                  std::move(redisStorage), lease, std::move(stateChanged), std::move(errorHandler))
{
}

Coordinator::~Coordinator()
{
    stop();
}

void Coordinator::ensureLane(SRedisLane& lane)
{
    if (lane && m_redisStorage->isConnected(lane))
    {
        return;
    }

    // Within a step, not the system's own connect timeout: storage the network has lost sends no
    // refusal, and a connect left to the system waits it out - minutes, with this lane's mutex held
    // and no step taken, so the node came back that much later than the storage did. A timeout the
    // URL names is kept when it is shorter.
    auto timeout = chrono::duration_cast<chrono::milliseconds>(m_tick);
    if (const auto& params = m_redisStorage->url().params(); params.has("connect_timeout"))
    {
        timeout = min(timeout, chrono::duration_cast<chrono::milliseconds>(chrono::seconds(params.get("connect_timeout").toInt())));
    }
    // And an answer within a step too: a connection the network lost answers nothing, and a step
    // waiting on it held this node's mutex until TCP gave up - the node came back that much later
    // than the storage did.
    lane = m_redisStorage->dedicatedLane(chrono::duration_cast<chrono::milliseconds>(m_tick), timeout);
}

void Coordinator::discardLane(SRedisLane& lane)
{
    // A timed-out read may have consumed only part of a reply. Reusing that stream pairs the next
    // command with old data, even after Redis is reachable again.
    if (lane)
    {
        m_redisStorage->discard(lane);
        lane.reset();
    }
}

Coordinator::OwnershipLane& Coordinator::ownershipLane(const string& clientId)
{
    const auto index = hash<string_view>{}(clientId) % m_ownershipLanes.size();
    return m_ownershipLanes[index];
}

Variant Coordinator::getValue(SRedisLane& lane, const string& key)
{
    try
    {
        ensureLane(lane);
        return m_redisStorage->getValue(lane, key);
    }
    catch (...)
    {
        discardLane(lane);
        throw;
    }
}

Variant Coordinator::getHashValue(SRedisLane& lane, const string& key, const string& field)
{
    try
    {
        ensureLane(lane);
        return m_redisStorage->getHashValue(lane, key, field);
    }
    catch (...)
    {
        discardLane(lane);
        throw;
    }
}

vector<Variant> Coordinator::eval(SRedisLane& lane, const RedisScript script, const vector<string>& keys,
                                  const vector<string>& arguments)
{
    if (m_storageLost.load())
    {
        throw Exception("Storage loss simulated by a test");
    }
    while (m_storageHung.load())
    {
        this_thread::sleep_for(10ms);
    }
    try
    {
        ensureLane(lane);
        return m_redisStorage->evalScriptResults(lane, script, keys, arguments);
    }
    catch (...)
    {
        discardLane(lane);
        throw;
    }
}

void Coordinator::start()
{
    {
        const scoped_lock lock(m_mutex);
        if (m_thread.joinable())
        {
            return;
        }
        ensureLane(m_lane);
        (void) m_redisStorage->storageIdentity(m_lane);
        (void) m_redisStorage->storageIdentity(m_lane, true);

        // A node that crashed and was started again finds the lease of its previous run, which
        // serves nothing but holds the lease until it expires. Any longer, and another process has
        // this node's GUID.
        const auto giveUpAt = Clock::now() + m_lease + m_tick;
        for (;;)
        {
            const auto joined = eval(m_lane, RedisScript::Join,
                                     {redis::clusterMembers(), redis::clusterAdmission(), redis::clusterNames(),
                                      redis::clusterNode(m_nodeId), redis::clusterAlive(m_nodeId)},
                                     {m_nodeId, m_nodeName, m_hostPort, to_string(MaxMembers), m_runId,
                                      to_string(m_lease.count()), m_xmqVersion});
            const auto answer = joined.empty() ? ClusterFull : joined[0].asInt64();
            if (answer == Joined)
            {
                break;
            }
            if (answer == NameTaken)
            {
                throw Exception(format("Another node of the cluster is called '{}'.", m_nodeName));
            }
            if (answer == -3)
            {
                throw Exception("This node was force removed from the cluster. Its old identity cannot rejoin.");
            }
            if (answer == ClusterFull)
            {
                throw Exception(format("The cluster has {} nodes already, the most it supports.", MaxMembers));
            }
            if (Clock::now() > giveUpAt)
            {
                throw Exception(format("Node '{}' ({}) is running elsewhere: another process holds its lease.",
                                       m_nodeName, m_nodeId));
            }
            this_thread::sleep_for(m_tick);
        }

        m_stopping = false;
        m_participating = true;
        step();

        // Installed before the lock is let go, so that the question above - is it running already? -
        // means something. Assigned after it, two callers arriving together - the node's own start
        // and an attach over a link - both passed the question, and the second assignment, to a
        // running std::thread, ended the process. The thread waits for this lock before its first
        // step, so starting it here costs nothing.
        m_thread = thread([this] { run(); });
        {
            const scoped_lock watchLock(m_watchMutex);
            m_stopWatch = false;
        }
        m_watch = thread([this] { watch(); });
    }
    reportState();
}

void Coordinator::stop()
{
    {
        const scoped_lock lock(m_watchMutex);
        m_stopWatch = true;
    }
    m_watchWake.notify_all();
    if (m_watch.joinable() && m_watch.get_id() != this_thread::get_id())
    {
        m_watch.join();
    }

    {
        const scoped_lock lock(m_mutex);
        m_stopping = true;
    }
    m_wake.notify_all();
    if (m_thread.joinable() && m_thread.get_id() != this_thread::get_id())
    {
        m_thread.join();
    }
}

void Coordinator::leave()
{
    stop();
    const scoped_lock lock(m_mutex);
    // A failed removal is not a successful leave: otherwise restart finds the old membership
    // and silently rejoins. Let the caller report that storage could not confirm the operation.
    (void) eval(m_lane, RedisScript::Leave,
                {redis::clusterCoordinator(), redis::clusterMembers(), redis::clusterNames(),
                 redis::clusterNode(m_nodeId), redis::clusterAlive(m_nodeId)},
                {m_nodeId, m_nodeName, format("{} {}", m_term.load(), m_nodeId)});
    m_coordinator = false;
    m_leaseUntil = 0;
    // Out of the cluster, the node is on its own again and serves its clients as any broker does.
    m_participating = false;
    m_reportedOnline = true;
}

void Coordinator::simulateStorageLoss(const bool lost)
{
    m_storageLost = lost;
}

void Coordinator::simulateStorageHang(const bool hung)
{
    m_storageHung = hung;
}

bool Coordinator::isOnline() const
{
    if (!m_participating.load())
    {
        return true;
    }
    return ticks(Clock::now()) < m_leaseUntil.load();
}

string Coordinator::coordinatorName() const
{
    const scoped_lock lock(m_mutex);
    return m_coordinatorName;
}

vector<Coordinator::Member> Coordinator::members()
{
    const scoped_lock lock(m_mutex);
    const auto        results = eval(m_lane, RedisScript::Members, {redis::clusterMembers()},
                                     {redis::clusterNode({}), redis::clusterAlive({})});
    vector<Member>    members;
    for (size_t i = 0; i + 4 < results.size(); i += 5)
    {
        members.push_back({results[i].asString().c_str(), results[i + 1].asString().c_str(),
                           results[i + 2].asInt64() == 1, results[i + 3].asString().c_str(),
                           results[i + 4].asString().c_str()});
    }
    return members;
}

bool Coordinator::isMember(const string& nodeName)
{
    const scoped_lock lock(m_mutex);
    const auto id = getHashValue(m_lane, redis::clusterNames(), nodeName);
    if (id.isNull() || id.asString().empty())
    {
        return false;
    }
    try
    {
        ensureLane(m_lane);
        return m_redisStorage->sortedSetContains(m_lane, redis::clusterMembers(), string(id.asString().c_str()));
    }
    catch (...)
    {
        discardLane(m_lane);
        throw;
    }
}

bool Coordinator::admitAbsentNode(const string& nodeName)
{
    const scoped_lock lock(m_mutex);
    const auto        id = NodeIdentity::generate();
    const auto        admitted = eval(m_lane, RedisScript::AdmitAbsent,
                                      {redis::clusterMembers(), redis::clusterAdmission(), redis::clusterNames(),
                                       redis::clusterNode(id)},
                                      {id, nodeName, to_string(MaxMembers)});
    return !admitted.empty() && admitted[0].asInt64() == Joined;
}

string Coordinator::claimSession(const string& clientId)
{
    auto&             ownership = ownershipLane(clientId);
    const scoped_lock lock(ownership.mutex);
    const auto        result = eval(ownership.lane, RedisScript::ClaimSession, {redis::sessionOwner({}, clientId)},
                                    {m_nodeId, redis::clusterAlive({})});
    return result.empty() ? string() : string(result[0].asString().c_str());
}

void Coordinator::releaseSessionOwnership(const string& clientId)
{
    auto&             ownership = ownershipLane(clientId);
    const scoped_lock lock(ownership.mutex);
    (void) eval(ownership.lane, RedisScript::ReleaseOwnership, {redis::sessionOwner({}, clientId)}, {m_nodeId});
}

bool Coordinator::claimOrphanSession(const string& clientId)
{
    auto&             ownership = ownershipLane(clientId);
    const scoped_lock lock(ownership.mutex);
    const auto        result = eval(ownership.lane, RedisScript::ClaimOrphan, {redis::sessionOwner({}, clientId)},
                                    {m_nodeId, redis::clusterAlive({})});
    return !result.empty() && result[0].asInt64() == 1;
}

string Coordinator::sessionOwner(const string& clientId)
{
    auto&             ownership = ownershipLane(clientId);
    const scoped_lock lock(ownership.mutex);
    const auto        owner = getValue(ownership.lane, redis::sessionOwner({}, clientId));
    return owner.isNull() ? string() : string(owner.asString().c_str());
}

void Coordinator::handOverSession(const string& clientId, const string& nodeId)
{
    auto&             ownership = ownershipLane(clientId);
    const scoped_lock lock(ownership.mutex);
    (void) eval(ownership.lane, RedisScript::HandOver, {redis::sessionOwner({}, clientId)}, {m_nodeId, nodeId});
}

string Coordinator::nodeName(const string& nodeId)
{
    const scoped_lock lock(m_mutex);
    const auto name = getHashValue(m_lane, redis::clusterNode(nodeId), "name");
    return name.isNull() ? string() : string(name.asString().c_str());
}

void Coordinator::run()
{
    unique_lock lock(m_mutex);
    while (!m_stopping)
    {
        m_wake.wait_for(lock, m_tick, [this] { return m_stopping; });
        if (m_stopping)
        {
            break;
        }
        step();
    }
}

void Coordinator::watch()
{
    // Apart from the steps, which wait on Redis - up to its read timeout, longer than a lease - with
    // the step's lock held. The lease is a deadline, and a node whose storage has gone has to stop
    // serving when it passes, not when the step that is waiting on that storage gives up: reported
    // from the step, the clients of a node that had lost its storage stayed connected for as long
    // as Redis kept the step waiting. Only atomics are read here, so nothing a step holds can delay it.
    const auto interval = min(chrono::duration_cast<chrono::milliseconds>(m_tick) / 4, chrono::milliseconds(250));
    unique_lock lock(m_watchMutex);
    while (!m_stopWatch)
    {
        m_watchWake.wait_for(lock, interval, [this] { return m_stopWatch; });
        lock.unlock();
        reportState();
        lock.lock();
    }
}

void Coordinator::step()
{
    // Taken before Redis is asked: the lease is counted from a moment no later than Redis's own
    // start of it, so this node stops serving no later than Redis lets it expire - and no later than
    // another node may take over what it serves.
    const auto started = Clock::now();
    try
    {
        const auto readStatus = [this]
        {
            const auto status = eval(m_lane, RedisScript::Status,
                                     {redis::clusterCoordinator(), redis::clusterMembers(), redis::clusterAlive(m_nodeId)},
                                     {m_nodeId, m_runId, to_string(m_lease.count()), redis::clusterNode({})});
            if (status.size() != 5)
            {
                throw Exception("Unexpected cluster status from Redis.");
            }
            return make_tuple(string(status[0].asString().c_str()), status[1].asInt64(), status[2].asInt64(),
                              string(status[3].asString().c_str()), status[4].asInt64() == 1);
        };

        auto [coordinator, rank, coordinatorRank, coordinatorName, ownLease] = readStatus();

        if (rank < 0 || !ownLease)
        {
            // Not a member - removed while it was running, or the storage was wiped - or another
            // process runs this node and holds its lease. Either way it serves nothing in the
            // cluster's name.
            if (rank < 0)
            {
                // A node whose place went with the storage takes it back by itself. The
                // alternative is a node that was cut off once and then serves nothing until
                // somebody restarts it, which is the failure this cluster exists to avoid.
                // JoinScript answers "running elsewhere" when another process holds this node's
                // lease, so a clone still cannot come up beside its original: only a node whose
                // own lease is absent, or its own, is let back in.
                const auto joined = eval(m_lane, RedisScript::Join,
                                         {redis::clusterMembers(), redis::clusterAdmission(), redis::clusterNames(),
                                          redis::clusterNode(m_nodeId), redis::clusterAlive(m_nodeId)},
                                         {m_nodeId, m_nodeName, m_hostPort, to_string(MaxMembers), m_runId,
                                          to_string(m_lease.count()), m_xmqVersion});
                if (!joined.empty() && joined[0].asInt64() == Joined)
                {
                    tie(coordinator, rank, coordinatorRank, coordinatorName, ownLease) = readStatus();
                }
            }

            if (rank < 0 || !ownLease)
            {
                m_coordinatorName.clear();
                m_coordinator = false;
                m_leaseUntil = 0;
                return;
            }
        }
        m_leaseUntil = ticks(started + m_lease);

        if (coordinator.empty())
        {
            if (m_coordinatorAbsentSince == Clock::time_point {})
            {
                m_coordinatorAbsentSince = started;
            }
            // The most senior node takes it at once, each one after it a tick later, so the first
            // in the order that is alive wins without the others having to agree on who that is.
            if (started - m_coordinatorAbsentSince >= m_tick * rank)
            {
                if (const auto acquired = eval(m_lane, RedisScript::Acquire, {redis::clusterCoordinator(), redis::clusterTerm()},
                                               {m_nodeId, to_string(m_lease.count())});
                    !acquired.empty() && acquired[0].asInt64() > 0)
                {
                    coordinator = format("{} {}", acquired[0].asInt64(), m_nodeId);
                    coordinatorName = m_nodeName;
                }
            }
        }
        else
        {
            m_coordinatorAbsentSince = {};
        }

        int64_t term = 0;
        string  coordinatorId;
        if (const auto space = coordinator.find(' '); space != string::npos)
        {
            term = stoll(coordinator.substr(0, space));
            coordinatorId = coordinator.substr(space + 1);
        }

        if (coordinatorId == m_nodeId)
        {
            const auto renewed = eval(m_lane, RedisScript::Renew, {redis::clusterCoordinator()},
                                      {coordinator, to_string(m_lease.count())});
            const auto holds = !renewed.empty() && renewed[0].asInt64() == 1;
            // The term first: whoever sees this node coordinator sees the term it is coordinator in.
            if (holds)
            {
                m_term = term;
            }
            m_coordinator = holds;
            if (holds)
            {
                (void) eval(m_lane, RedisScript::Distribute, {redis::clusterMembers()},
                            {redis::clusterNode({}), redis::clusterAlive({}), redis::clusterAdopt({})});
            }
        }
        else
        {
            m_coordinator = false;
            if (coordinatorRank >= 0 && rank < coordinatorRank)
            {
                // Ahead of the coordinator in the order: this node was coordinator, or was due to
                // be, and was passed over while it was down or cut off. It cannot claim that place
                // back, and goes to the end, behind every node admitted meanwhile. That keeps the
                // coordinator first in the order, so the next one is always the node after it.
                (void) eval(m_lane, RedisScript::Requeue, {redis::clusterMembers(), redis::clusterAdmission()}, {m_nodeId});
            }
        }

        // What the coordinator gave this node to adopt, a batch a step: the work itself is the
        // adopter's, on a thread of its own, and a step must stay short.
        if (m_adoptSessions)
        {
            constexpr int batch = 1000;
            const auto    taken = eval(m_lane, RedisScript::TakeAdopted, {redis::clusterAdopt(m_nodeId)}, {to_string(batch)});
            vector<string> clients;
            for (const auto& client: taken)
            {
                if (!client.isNull())
                {
                    clients.emplace_back(client.asString().c_str());
                }
            }
            if (!clients.empty())
            {
                m_adoptSessions(std::move(clients));
            }
        }

        m_coordinatorName = coordinatorName;
        m_term = term;
    }
    catch (const std::exception& error)
    {
        // Also discard replies with an unexpected shape: they may be leftovers of
        // a command interrupted before this step. The next step opens a fresh stream.
        discardLane(m_lane);
        m_coordinator = false;
        if (m_errorHandler)
        {
            m_errorHandler(error.what());
        }
        // Keep the last confirmed deadline. The independent watcher stops service
        // when it expires, even while a Redis read is still waiting.
    }
}

void Coordinator::reportState()
{
    const auto online = isOnline();
    if (m_reportedOnline.exchange(online) != online && m_stateChanged)
    {
        m_stateChanged(online);
    }
}
