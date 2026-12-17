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

#include "ClientSessionThread.h"
#include "base/ProtocolException.h"
#include "server/Server.h"

#include <limits>
#include <string_view>

#ifdef __linux__
#include <pthread.h>
#endif

using namespace std;
using namespace sptk;

namespace xmq {

ClientSessionThread::ClientSessionThread(Server* server, LogEngine& logEngine, const size_t sessionBatch,
                                         const bool sendWorker, const bool autoStart)
    : m_server(server)
    , m_sendWorker(sendWorker)
    , m_sessionBatch(sessionBatch < 1 ? size_t {1} : sessionBatch)
    , m_logger(logEngine)
{
    // Unset keeps the production queue unchanged. Explicit 0 and 1 select identical queues
    // for the experiment, differing only in the notification policy.
    if (const auto* policy = getenv("XMQ_SEND_COALESCE"); sendWorker && policy != nullptr)
    {
        m_sendQueue = make_unique<SendSessionQueue<SClientSession>>(
            string_view(policy) == "1", getenv("XMQ_SEND_QUEUE_STATS") != nullptr);
    }
    if (autoStart)
    {
        startThread();
    }
}

void ClientSessionThread::startThread()
{
    const std::scoped_lock lock(m_mutex);
    if (m_sessionThread.joinable())
    {
        return;
    }
    m_sessionThread = thread(&ClientSessionThread::threadFunction, this);
}

ClientSessionThread::~ClientSessionThread()
{
    terminate();
    if (m_sessionThread.joinable())
    {
        m_sessionThread.join();
    }
}

size_t ClientSessionThread::sendSessionBatchSize()
{
    static const size_t batchSize = []
    {
        const char* value = getenv("XMQ_SEND_BATCH");
        const auto  parsed = value != nullptr ? strtoul(value, nullptr, 10) : DefaultSessionBatch;
        return parsed < 1 ? size_t {1} : min<size_t>(parsed, 256);
    }();
    return batchSize;
}

void ClientSessionThread::threadFunction()
{
    vector<SClientSession> batch;
    batch.reserve(m_sessionBatch);
    const bool measure = m_sendQueue && m_sendQueue->measuring();
#ifdef __linux__
    // Names are set for every worker, not only for the measuring queue: they identify the role
    // in /proc/<pid>/task/<tid>/comm when scheduling the broker under load.
    pthread_setname_np(pthread_self(), m_sendQueue ? "xmq-send" : "xmq-recv");
#endif
    auto nextReport = chrono::steady_clock::now() + 1s;

    while (!terminated())
    {
        // One lock for the whole round. Receive workers drain every session already queued when
        // they wake, instead of taking one per lock and wakeup; send workers keep their bounded
        // round. An idle worker still blocks exactly as it did before.
        const auto queueBatch = m_sendWorker ? m_sessionBatch : numeric_limits<size_t>::max();
        const bool ready = m_sendQueue ? m_sendQueue->pop(batch, m_sessionBatch, 1s)
                                       : m_sessionQueue.pop_front(batch, queueBatch, 1s);
        if (ready)
        {
            m_queueLength.fetch_sub(batch.size(), std::memory_order_relaxed);
            if (!terminated())
            {
                processBatch(batch);
            }
        }
        if (measure && chrono::steady_clock::now() >= nextReport)
        {
            nextReport = chrono::steady_clock::now() + 1s;
            const auto stats = m_sendQueue->takeStats();
            COUT("SEND-QUEUE enqueued=" << stats.enqueued << " notifications=" << stats.notifications
                 << " empty_pops=" << stats.emptyPops << " rounds=" << stats.rounds);
        }
    }
}

void ClientSessionThread::processBatch(span<SClientSession> sessions)
{
    for (auto& clientSession: sessions)
    {
        if (terminated())
        {
            break;
        }
        runSession(clientSession);
    }
}

void ClientSessionThread::runSession(SClientSession& clientSession)
{
    if (!clientSession || !clientSession->isConnected())
    {
        return;
    }
    // The connection this send is for. A session that is not clean outlives its connections, so by
    // the time a write fails the client may already have reconnected and the session may be holding
    // a different one. isConnected() cannot tell the difference: it would be true of the
    // replacement, and closing on that answer drops the socket the reconnect is using - the client
    // keeps a connection the broker never reads again, and whatever it sends next (a bridge sends
    // SUBSCRIBE) is silently never dispatched.
    const auto sendConnection = clientSession->getConnection();

    try
    {
        processSession(clientSession);
    }
    // Through the server, not straight into the session, and naming the connection.
    //
    // Naming it, because comparing here and then calling the unguarded close leaves a gap between
    // the two that a takeover fits into, and the close would then drop the socket the reconnect is
    // using. Server::closeSession() repeats the comparison under the session's lock, where the
    // takeover cannot slip past it.
    //
    // Through the server, because the session only knows how to close the socket. Taking a
    // connection down also means removing it from the reactor first, and only the server can do
    // that. Closing the descriptor while it is still registered frees the number for the next
    // accept() to hand out, and the EPOLL_CTL_DEL that follows then unwatches whichever connection
    // inherited it - leaving a live client the broker never reads again.
    catch (const ConnectionException&)
    {
        m_server->closeSession(clientSession, false, sendConnection);
    }
    catch (const Exception& e)
    {
        if (clientSession->isConnected() && clientSession->getConnection() == sendConnection)
        {
            log(LogPriority::Error, "(" + m_server->getSettings()->m_cluster.m_this_node.m_node_name.asString() + ") " +
                                        string(clientSession->getClientId()) +
                                        " can't send message: " + String(e.message()));
        }
        m_server->closeSession(clientSession, false, sendConnection);
    }
}

void ClientSessionThread::terminate()
{
    const std::scoped_lock lock(m_mutex);
    requestTermination();
    // NOTE: intentionally do NOT call m_sessionQueue.wakeup() here. wakeup() only signals the
    // queue's semaphore without enqueuing an item; the BlockingConcurrentQueue::wait_dequeue_timed
    // then busy-spins forever in `while (!try_dequeue(item)) continue;` because no item ever
    // materialises. At shutdown that trapped every session worker in a 100% CPU spin, saturating
    // the machine and starving the join()s of the other thread pools (delivery, Web GUI), so the
    // server never finished stopping.
    //
    // An empty session instead: a real item, so the waiting pop_front() returns at once, sees
    // m_terminated and leaves without processing it. Waiting out the 1-second timeout instead cost
    // up to a second per server stop - a second of nearly every test that starts a server.
    queueProcessSession(SClientSession {});
}

void ClientSessionThread::log(const LogPriority priority, const String& message) const
{
    m_logger.log(priority, message);
}

void ClientSessionThread::clear()
{
    if (m_sendQueue)
    {
        m_sendQueue->clear();
        m_queueLength.store(0, std::memory_order_relaxed);
    }
    else
    {
        m_sessionQueue.clear();
        m_queueLength.store(0, std::memory_order_relaxed);
    }
}

} // namespace xmq
