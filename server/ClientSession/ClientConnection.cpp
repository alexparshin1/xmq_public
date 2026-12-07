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

#include "ClientConnection.h"
#include "server/Server.h"

using namespace std;
using namespace sptk;
using namespace xmq;

ClientConnection::ClientConnection(Server*                          server,
                                   const STopicManager&             topicManager,
                                   const SConnectMessageParameters& connectParameters,
                                   const SMessageProperties&        connectMessageProperties)
    : PersistentClientSession(server, connectParameters, connectMessageProperties)
    , m_clientSessionThreads(server->getClientSessionThreads())
    , m_topicManager(topicManager)
    , m_receiveThread(m_clientSessionThreads.m_receiveThread)
    , m_sendThread(m_clientSessionThreads.m_sendThread)
{
}

SClientSessionReceiveThread ClientConnection::clientSessionReceiveThread() const
{
    const std::scoped_lock lock(m_receiveMutex);
    return m_receiveThread;
}

void ClientConnection::enqueueReceive(const SClientSession& self)
{
    SClientSessionReceiveThread target;
    {
        const std::scoped_lock lock(m_receiveMutex);
        if (m_receiveProcessing || m_receiveQueued > 0)
        {
            // Already owned by a worker: stay on it, whatever its queue says. Moving now would put
            // one session in two queues, and two workers would then process it at once.
            ++m_receiveQueued;
            target = m_receiveOwner ? m_receiveOwner : m_receiveThread;
            if (!m_receiveOwner)
            {
                m_receiveOwner = target;
            }
        }
        else
        {
            target = m_receiveThread;
            const auto threshold = serverUnlocked().receiveSteerThreshold();
            if (threshold > 0 && target && target->sessionQueueLength() > threshold)
            {
                if (auto shorter = serverUnlocked().findLeastLoadedReceiveThread(target))
                {
                    m_receiveThread = shorter;
                    target = shorter;
                }
            }
            m_receiveOwner = target;
            m_receiveQueued = 1;
        }
    }
    if (target)
    {
        target->queueProcessSession(self);
    }
}

void ClientConnection::receivePassBegin()
{
    const std::scoped_lock lock(m_receiveMutex);
    if (m_receiveQueued > 0)
    {
        --m_receiveQueued;
    }
    m_receiveProcessing = true;
}

void ClientConnection::receivePassEnd()
{
    const std::scoped_lock lock(m_receiveMutex);
    m_receiveProcessing = false;
    if (m_receiveQueued == 0)
    {
        m_receiveOwner.reset();
    }
}

SClientSessionSendThread ClientConnection::clientSessionSendThread() const
{
    const std::scoped_lock lock(m_sendStateMutex);
    return m_sendThread;
}

void ClientConnection::enqueueSend(const SClientSession& self)
{
    SClientSessionSendThread target;
    {
        const std::scoped_lock lock(m_sendStateMutex);
        if (m_sendProcessing || m_sendQueued > 0)
        {
            ++m_sendQueued;
            target = m_sendOwner ? m_sendOwner : m_sendThread;
            if (!m_sendOwner)
            {
                m_sendOwner = target;
            }
        }
        else
        {
            target = m_sendThread;
            const auto threshold = serverUnlocked().sendSteerThreshold();
            if (threshold > 0 && target && target->sessionQueueLength() > threshold)
            {
                if (auto shorter = serverUnlocked().findLeastLoadedSendThread(target))
                {
                    m_sendThread = shorter;
                    target = shorter;
                }
            }
            m_sendOwner = target;
            m_sendQueued = 1;
        }
    }
    if (target)
    {
        target->queueProcessSession(self);
    }
}

void ClientConnection::sendPassBegin()
{
    const std::scoped_lock lock(m_sendStateMutex);
    if (m_sendQueued > 0)
    {
        --m_sendQueued;
    }
    m_sendProcessing = true;
}

void ClientConnection::sendPassEnd()
{
    const std::scoped_lock lock(m_sendStateMutex);
    m_sendProcessing = false;
    if (m_sendQueued == 0)
    {
        m_sendOwner.reset();
    }
}

void ClientConnection::clearConnection()
{
    // No lock of its own: ClientSession::closeSession() already holds m_mutex when it calls this,
    // and that mutex is not recursive. What the lock cannot do is keep the readers out - they take
    // none - so the connection is released with an atomic store rather than a bare reset().
    clearProtocol();
    setSocket(nullptr);
    m_connection.store(nullptr, std::memory_order_release);
}

void ClientConnection::setConnection(const shared_ptr<ServerConnectionExt>& connection, const GenericProtocols& protocols)
{
    // Read before the lock is taken: getProtocolVersion() takes the same, non-recursive mutex.
    const auto& protocol = protocols.getProtocol(getProtocolVersion());
    const auto  clientSession = dynamic_pointer_cast<ClientSession>(shared_from_this());

    shared_ptr<ServerConnectionExt> supersededConnection;

    {
        // Under the session's own lock, and it has to be: every guarded close compares the
        // connection it was asked to close against the session's current one and then closes that
        // session's socket, all under this mutex. Swapping the two here without it makes the
        // comparison meaningless - a close can pass its check against the old connection and then
        // close the socket this line has just installed, which is the reconnect's own socket. The
        // client is left holding a connection the broker never reads again, and the SUBSCRIBE that
        // follows its CONNECT is never answered.
        const unique_lock lock(m_mutex);

        setProtocol(protocol);
        if (clientSession)
        {
            // Before the new socket is attached: whatever the previous connection left half-read
            // belongs to a stream that has ended, and prepending it to the new one misframes
            // everything after it.
            clientSession->discardReadBuffer();
        }
        setSocket(connection->getSocket());

        // One step, and it yields the connection being replaced. Nothing else ever lets go of that
        // one: unwatchConnection() is only ever reached through the session's *current* connection,
        // and authenticate() skips its takeover close when the old connection has already dropped -
        // which is exactly the case here, since a client that vanished rather than disconnecting is
        // why it is being replaced.
        supersededConnection = m_connection.exchange(connection, std::memory_order_acq_rel);
    }

    connection->setClientSession(clientSession);

    if (supersededConnection && supersededConnection != connection)
    {
        // Cut the back-pointer to this session. Events for a connection that is still registered
        // in the reactor resolve their session through it, so leaving it set lets the dead
        // connection's hangup tear down the socket that replaced it - and the client is left with
        // a connection the broker never reads again.
        supersededConnection->setClientSession(nullptr);
    }
}
