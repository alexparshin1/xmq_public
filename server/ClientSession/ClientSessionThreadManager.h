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

#include "ClientSessionReceiveThread.h"
#include "ClientSessionSendThread.h"

namespace xmq {

struct ClientSessionThreads
{
    SClientSessionReceiveThread m_receiveThread;
    SClientSessionSendThread    m_sendThread;
};

/**
 * @brief Connection thread pool.
 * @param server                Server.
 * @param threadCount           Number of threads.
 * @param publishThreads        Publish threads.
 * @param logEngine             Logger.
 */
class XMQ_EXPORT ClientSessionThreadManager final
{
public:
    /**
     * @brief Constructor.
     * @param server            Server.
     * @param sendThreadCount   Number of send threads.
     * @param receiveThreadCount Number of receive threads.
     * @param logEngine         Logger.
     */
    explicit ClientSessionThreadManager(Server* server, size_t sendThreadCount, size_t receiveThreadCount, sptk::LogEngine& logEngine);

    /**
     * @brief Destructor.
     */
    ~ClientSessionThreadManager();

    /**
     * @brief Get next session threads from the thread pool.
     * @return session threads.
     */
    ClientSessionThreads getClientSessionThreads();

    /**
     * @brief Stop the thread pool.
     */
    void stop();

    /**
     * @brief Close every connection registered in the receive workers' pools.
     */
    void closeAllConnections();

    /**
     * @brief Total number of sessions waiting in the receive workers' queues.
     *
     * The one number that says the broker has started falling behind before the delay shows up in
     * latency: sessions handed over by the reactor and not yet taken. Summed across workers, so a
     * single busy worker does not hide behind idle ones.
     *
     * Reading it is a load of an atomic the workers maintain on push and pop, so it is cheap enough
     * to consult on the message path.
     */
    [[nodiscard]] size_t receiveQueueLength() const;

    /**
     * @brief The least loaded receive worker other than the one the session is already on.
     *
     * Scanned in rotation so that ties do not always choose the same worker. Returns nullptr when
     * no worker is shorter than the one the session is on.
     */
    [[nodiscard]] SClientSessionReceiveThread findLeastLoadedReceiveThread(const SClientSessionReceiveThread& current) const;

    /**
     * @brief The least loaded send worker, scanned in rotation.
     */
    [[nodiscard]] SClientSessionSendThread findLeastLoadedSendThread(const SClientSessionSendThread& current) const;

    /**
     * @brief Total number of sessions waiting in the send workers' queues.
     */
    [[nodiscard]] size_t sendQueueLength() const;

    /// Temporary tail diagnostic: empty send-worker count and total queued sessions.
    struct SendQueueSnapshot
    {
        size_t m_empty {0};
        size_t m_total {0};
    };

    [[nodiscard]] SendQueueSnapshot sendQueueSnapshot() const;

private:
    mutable std::mutex                       m_mutex;                      ///< Mutex to protect access to the thread list
    std::vector<SClientSessionReceiveThread> m_receiveThreads;             ///< Session receive threads
    std::vector<SClientSessionSendThread>    m_sendThreads;                ///< Session send threads
    size_t                                   m_nextSendThreadIndex {0};    ///< Next thread index
    size_t                                   m_nextReceiveThreadIndex {0}; ///< Next thread index
    mutable size_t                           m_nextSteerIndex {0};         ///< Rotation for the empty-queue search
    mutable size_t                           m_nextSendSteerIndex {0};     ///< Rotation for the empty send-queue search
};

} // namespace xmq
