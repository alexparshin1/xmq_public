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
     *
     * Send workers rotate across every send worker. An unencrypted connection rotates across the
     * first half of the receive workers; an encrypted one may use any receive worker and takes
     * the least loaded, rotating on ties. Sessions created without a connection (restored or
     * offline) are treated as unencrypted, so their worker is also valid for any later plain
     * connection takeover.
     *
     * @param encrypted Whether the connection is encrypted (TLS or WSS).
     * @return session threads.
     */
    ClientSessionThreads getClientSessionThreads(bool encrypted = false);

    /**
     * @brief Stop the thread pool.
     */
    void stop();

    /**
     * @brief Close every connection registered in the receive workers' pools.
     */
    void closeAllConnections();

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
    size_t                                   m_nextSendThreadIndex {0};          ///< Next thread index
    size_t                                   m_nextReceiveThreadIndex {0};       ///< Next encrypted receive worker rotation
    size_t                                   m_nextPlainReceiveThreadIndex {0};  ///< Next unencrypted receive worker rotation
    mutable size_t                           m_nextSendSteerIndex {0};           ///< Rotation for the empty send-queue search
};

} // namespace xmq
