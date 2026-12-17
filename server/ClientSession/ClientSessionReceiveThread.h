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
║  file, You can obtain one at https://mozilla.org/MPL/2.0/.                  ║
╚══════════════════════════════════════════════════════════════════════════════╝
*/

#pragma once

#include "ClientSessionThread.h"

#include <sptk5/net/ServerConnection.h>

#include <memory>
#include <mutex>
#include <unordered_map>
#include <vector>

namespace sptk {
struct SocketEventType;
template<typename T> class SocketObjectPool;
}

namespace xmq {

class ServerConnectionExt;

class ClientSessionReceiveThread final
    : public ClientSessionThread
    , public std::enable_shared_from_this<ClientSessionReceiveThread>
{
public:
    /**
     * @brief Constructor.
     *
     * Each receive worker owns its own SocketObjectPool and calls waitForEvents() itself: incoming
     * connections are registered in the pool of the worker that will read them, so there is no
     * receive queue between a reactor and a consumer.
     */
    ClientSessionReceiveThread(Server* server, sptk::LogEngine& logEngine, size_t reserveConnections = 0);

    /**
     * @brief Destructor.
     */
    ~ClientSessionReceiveThread() override;

    void terminate() override;

    /**
     * @brief Register a connection in this worker's pool.
     */
    bool watchConnection(const std::shared_ptr<sptk::ServerConnection>& connection, bool rearmOneShot = false);

    /**
     * @brief Remove a connection from this worker's pool without closing its socket.
     */
    void unwatchConnection(const std::shared_ptr<sptk::ServerConnection>& connection);

    /**
     * @brief Remove a connection and close its socket.
     */
    void closeConnection(const std::shared_ptr<sptk::ServerConnection>& connection);

    /**
     * @brief Close every connection held by this worker.
     */
    void closeAllConnections();

    [[nodiscard]] size_t connectionCount() const;

    /**
     * @brief Schedule a session for another receive pass without a new socket event.
     *
     * Used only for the rare paths that resume processing without an epoll event (authentication
     * completion, write-capacity resume, takeover pending bytes). The hot socket path never
     * touches this list.
     */
    void scheduleReceive(const SClientSession& clientSession);

protected:
    void processSession(SClientSession& clientSession) override;

    void threadFunction() override;

private:
    void onSocketEvent(const std::weak_ptr<sptk::ServerConnection>& weakConnection, sptk::SocketEventType eventType);

    void drainDeferredSessions();

    std::unique_ptr<sptk::SocketObjectPool<sptk::ServerConnection>> m_pool;

    mutable std::mutex m_connectionsMutex;
    std::unordered_map<sptk::ServerConnection*, std::shared_ptr<sptk::ServerConnection>> m_connections;

    std::mutex                  m_deferredMutex;
    std::vector<SClientSession> m_deferredSessions;
};

using SClientSessionReceiveThread = std::shared_ptr<ClientSessionReceiveThread>;

} // namespace xmq
