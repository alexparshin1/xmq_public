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

#include "common/SessionThread.h"
#include "SendSessionQueue.h"
#include "server/MessageDelivery.h"
#include "server/Settings/Settings.h"

#include <span>

#include <atomic>
#include <sptk5/cutils>

namespace xmq {

class GenericConnection;
class GenericProtocol;
class Server;

class ClientSession;
using SClientSession = std::shared_ptr<ClientSession>;

class XMQ_EXPORT ClientSessionThread
{
public:
    /**
     * @brief Constructor.
     */
    /**
     * @param server            Owning server.
     * @param logEngine         Log engine.
     * @param sessionBatch      How many sessions this worker takes from its queue per round.
     */
    ClientSessionThread(Server* server, sptk::LogEngine& logEngine, size_t sessionBatch = 1, bool sendWorker = false,
                        bool autoStart = true);

    /**
     * @brief Destructor.
     */
    virtual ~ClientSessionThread();

    void join()
    {
        // Idempotent, and never a self-join: stop() may run more than once (Server::clear() and
        // the manager's destructor) and is not called from a worker.
        if (m_sessionThread.joinable() && m_sessionThread.get_id() != std::this_thread::get_id())
        {
            m_sessionThread.join();
        }
    }

    virtual void terminate();

    bool terminated() const
    {
        return m_terminated;
    }

    /**
     * @brief Log a message.
     * @param priority          Log priority.
     * @param message           Message to log.
     */
    void log(sptk::LogPriority priority, const sptk::String& message) const;

    void queueProcessSession(const SClientSession& clientSession)
    {
        m_queueLength.fetch_add(1, std::memory_order_relaxed);
        if (m_sendQueue)
        {
            m_sendQueue->push(clientSession);
        }
        else
        {
            m_sessionQueue.push_back(clientSession);
        }
    }

    size_t sessionQueueLength() const
    {
        return m_queueLength.load(std::memory_order_relaxed);
    }

    Server& server() const
    {
        return *m_server;
    }

protected:
    virtual void processSession(SClientSession& /*clientSession*/) = 0;

    /**
     * @brief Start the worker thread.
     *
     * Called by the base constructor unless autoStart is false, in which case a derived constructor
     * calls it after its own members are ready.
     */
    void startThread();

    /**
     * @brief Ask the worker to stop without queue-specific wakeups.
     */
    void requestTermination()
    {
        m_terminated.store(true, std::memory_order_release);
    }

    virtual void threadFunction();

    /**
     * @brief Default number of sessions a send worker takes from the queue per blocking wait.
     *
     * The receive workers drain every session already queued when they wake, in one pop, and
     * process them in order; taking them one at a time paid one queue lock and one wakeup per
     * session when the queue had a backlog.
     *
     * What a round is for: every pop_front() takes the queue's mutex, and every pop that finds the
     * queue empty parks the worker, so at a quarter of a million flushes a second both show up in
     * the profile. Taking several sessions per blocking wait pays one lock and one wakeup instead
     * of N. What it costs is ordering - a session taken into a round waits for the ones ahead of
     * it to be encoded and written instead of going to whichever worker is idle. The send side
     * keeps a small fixed round; the receive side takes the whole backlog that is already there.
     *
     * The value of 3 is inherited, not re-proven. It came from a sweep this comment used to
     * reproduce, and that sweep - like every bench number taken before 2026-09-20 - was measured
     * on a rig whose NIC had a single hardware queue and no RPS, which serialised precisely the
     * parallelism a round-size sweep exists to price. The tables have been removed rather than
     * left here to be cited; git history has them if anyone wants to see what was withdrawn.
     * Nothing has shown 3 to be wrong, and nothing has shown it to be best either.
     */
    static constexpr size_t DefaultSessionBatch = 3;

    /**
     * @brief How many sessions the send workers take from the queue per blocking wait.
     *
     * The first take of a round blocks; the rest are non-blocking, so an empty queue costs exactly
     * what it did before.
     *
     * Overridden by XMQ_SEND_BATCH, which exists for experiments; 1 restores the original
     * one-at-a-time behaviour.
     *
     * The receive workers take the whole backlog already queued in one pop. On the 2026-12-17
     * 6-receive-thread P2P 50K/50K/100K diagnostic (with the smoothed client pacemaker) average
     * receive queue depth was 3.8 against 5.9 for one-at-a-time pops, median peak 99 against 234,
     * and p50/p95/p99 226/358/876us against 246/1592/3296us. The earlier configuration also used
     * the old client pacing, so this is not an isolated measurement of the receive change alone.
     * Rare scheduler stalls still stretch one receive pass or send batch to ~15ms, so the extreme
     * p99.9 tail remains while the common path improves.
     *
     * An earlier round-size sweep on 2026-09-21 found rounds of 10 change nothing when the queue
     * was almost always empty at wake - the futex traffic was structural, one handoff per
     * message, not burstiness that fixed-size rounds could coalesce. Draining the whole backlog
     * changes that shape: when the queue has accumulated work, one pop services it all.
     *
     * Removing the queue altogether was measured in the same run and rejected. It does buy CPU,
     * 11% on Fan-Out and 20% on P2P, because the reactor then reads the session itself and nothing
     * is handed anywhere. But Fan-Out latency rises 73% and the P2P tail 2.5x, against 4% on the
     * P2P median - the ordering cost above, paid in full. Lower CPU does not buy latency here.
     *
     * If an absolute is ever wanted here, take it from the broker's own phase breakdown rather
     * than from a scenario median, for the reason the first paragraph gives.
     */
    static size_t sendSessionBatchSize();

    /**
     * @brief Runs one session through processSession(), with the error handling around it.
     */
    void runSession(SClientSession& clientSession);

    /**
     * @brief Handles the sessions taken from the queue in one round.
     *
     * The default runs each session in turn, which is what receive workers want. The send worker
     * overrides it: having the whole round in hand is what lets one mechanism write to many
     * sockets at once.
     */
    virtual void processBatch(std::span<SClientSession> sessions);

private:
    mutable std::mutex                      m_mutex;
    Server*                                 m_server;
    sptk::SynchronizedQueue<SClientSession> m_sessionQueue;
    std::unique_ptr<SendSessionQueue<SClientSession>> m_sendQueue;
    const bool                              m_sendWorker;                  ///< True for send workers, false for receive.
    std::atomic<size_t>                     m_queueLength {0};             ///< Receive queue depth, maintained on push/pop.
    const size_t                            m_sessionBatch;               ///< Sessions taken per round; 1 for receive workers.
    sptk::Logger                            m_logger;
    std::thread                             m_sessionThread;
    std::atomic_bool                        m_terminated {false};

    /**
     * @brief Clear send and receive queues.
     */
    void clear();
};

} // namespace xmq
