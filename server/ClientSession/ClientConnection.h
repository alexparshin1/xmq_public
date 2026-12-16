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

#include "common/AtomicSharedPtr.h"
#include "ClientSessionThreadManager.h"
#include "PersistentClientSession.h"
#include "ServerConnectionExt.h"
#include "common/GenericProtocols.h"

#include <atomic>
#include <mutex>

namespace xmq {

class Server;
class XMQ_EXPORT ClientConnection
    : public PersistentClientSession
{
public:
    /**
     * @brief Constructor.
     * Creates the client connection object and makes it persistent
     * @param server            Server.
     * @param topicManager      Topic manager.
     * @param connectParameters Session connect parameters.
     * @param connectMessageProperties Connect message properties
     */
    explicit ClientConnection(Server*                          server,
                              const STopicManager&             topicManager,
                              const SConnectMessageParameters& connectParameters = {},
                              const SMessageProperties&        connectMessageProperties = {});

    /**
     * @brief Destructor
     */
    ~ClientConnection() override = default;

    /**
     * @brief Set the hangup state of the connection this session currently holds.
     * @remarks Does nothing when the session holds no connection - there is then nothing whose
     *          ending could be recorded.
     * @param hangup            True if the connection ended without an orderly disconnect.
     */
    void setHangup(const bool hangup) const
    {
        if (const auto connection = getConnection())
        {
            connection->setHangup(hangup);
        }
    }

    /**
     * @brief Check whether the connection this session currently holds ended abnormally.
     * @remarks Deliberately asks the *current* connection. A hangup recorded against a connection
     *          this session has already replaced says nothing about the one it is serving now.
     * @return True if the current connection hung up.
     */
    [[nodiscard]] bool isHangup() const
    {
        const auto connection = getConnection();
        return connection && connection->isHangup();
    }

    void clearConnection();
    void setConnection(const std::shared_ptr<ServerConnectionExt>& connection, const GenericProtocols& protocols);

    /**
     * @brief The connection this session is currently serving, as an owning pointer.
     *
     * A copy, taken atomically, and it has to be both. Three threads read this - the reactor
     * dispatching an event, the receive worker, the send worker - while a takeover replaces it and
     * a close clears it. A plain shared_ptr read racing one of those writes is not a stale answer
     * but a torn reference count: the connection can be released while a reader is still using it,
     * and the crash then lands wherever that reader happened to be.
     */
    [[nodiscard]] std::shared_ptr<ServerConnectionExt> getConnection() const
    {
        return m_connection.load(std::memory_order_acquire);
    }

    [[nodiscard]] SClientSessionSendThread clientSessionSendThread() const;

    /**
     * @brief Put this session in its send worker's queue.
     *
     * An active session stays on the worker that owns it. Only an idle session may be steered to
     * a less loaded worker, so one session is never written by two send workers at once.
     */
    void enqueueSend(const SClientSession& self);

    /// Mark the start/end of a send pass over this session.
    void sendPassBegin();
    void sendPassEnd();

    /**
     * @brief The receive worker this session is currently assigned to.
     *
     * The assignment may move while the session is idle, so the value is taken under the session's
     * receive lock rather than returned by reference.
     */
    [[nodiscard]] SClientSessionReceiveThread clientSessionReceiveThread() const;

    /**
     * @brief Put this session in its receive worker's queue.
     *
     * While the session is queued or being processed, every enqueue goes to the worker that owns
     * it, so the session is never in two receive queues at once. Only an idle session may be
     * steered: when its worker's queue is above the steering threshold, the least loaded worker
     * takes it.
     */
    void enqueueReceive(const SClientSession& self);

    /**
     * @brief Mark the start of a receive pass over this session.
     */
    void receivePassBegin();

    /**
     * @brief Whether a receive worker is inside a receive pass over this session.
     */
    [[nodiscard]] bool receiveProcessing() const
    {
        const std::scoped_lock lock(m_receiveMutex);
        return m_receiveProcessing;
    }

    /**
     * @brief Mark the end of a receive pass over this session.
     */
    void receivePassEnd();

private:
    ClientSessionThreads m_clientSessionThreads; ///< Assigned client connection thread.
    const STopicManager  m_topicManager;         ///< Topic manager.

    mutable std::mutex           m_receiveMutex;
    SClientSessionReceiveThread  m_receiveThread;  ///< Current receive worker (guarded).
    SClientSessionReceiveThread  m_receiveOwner;   ///< Worker holding queued work or processing (guarded).
    size_t                       m_receiveQueued {0};      ///< Entries this session has in the owner's queue (guarded).
    bool                         m_receiveProcessing {false}; ///< The owner is inside a receive pass (guarded).

    mutable std::mutex           m_sendStateMutex;
    SClientSessionSendThread     m_sendThread;  ///< Current send worker (guarded).
    SClientSessionSendThread     m_sendOwner;   ///< Worker holding queued work or writing (guarded).
    size_t                       m_sendQueued {0};         ///< Entries this session has in the owner's queue (guarded).
    bool                         m_sendProcessing {false}; ///< The owner is writing this session (guarded).

    /// Server connection; replaced on takeover and cleared on close, read by three threads meanwhile.
    AtomicSharedPtr<ServerConnectionExt> m_connection;
};


} // namespace xmq
