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

#include "ClientSessionReceiveThread.h"
#include "ClientSession.h"
#include "ServerConnectionExt.h"
#include "base/LatencyTrace.h"
#include "server/Server.h"

#include <sptk5/net/SocketPool.h>

#include <chrono>

#ifdef __linux__
#include <pthread.h>
#endif

using namespace std;
using namespace sptk;
using namespace xmq;

namespace {

constexpr auto pollTimeout = chrono::milliseconds(100);
constexpr size_t reactorMaxEvents = 32;

} // namespace

ClientSessionReceiveThread::ClientSessionReceiveThread(Server* server, LogEngine& logEngine, const size_t reserveConnections)
    : ClientSessionThread(server, logEngine, 1, false, false)
{
    m_connections.reserve(reserveConnections);
    m_pool = make_unique<SocketObjectPool<ServerConnection>>(
        SocketEventCallback<ServerConnection>(
            [this](const weak_ptr<ServerConnection>& weakConnection, const SocketEventType eventType)
            {
                onSocketEvent(weakConnection, eventType);
            }),
        server->getTriggerMode(), reactorMaxEvents, reserveConnections);
    startThread();
}

ClientSessionReceiveThread::~ClientSessionReceiveThread()
{
    terminate();
    join();
    closeAllConnections();
}

void ClientSessionReceiveThread::terminate()
{
    requestTermination();
    if (m_pool)
    {
        m_pool->wakeUp();
    }
}

bool ClientSessionReceiveThread::watchConnection(const shared_ptr<ServerConnection>& connection, const bool rearmOneShot)
{
    if (!connection)
    {
        return false;
    }
    const auto socket = connection->getSocket();
    if (!socket)
    {
        return false;
    }

    {
        const scoped_lock lock(m_connectionsMutex);
        m_connections[connection.get()] = connection;
    }

    try
    {
        m_pool->add(socket, connection, rearmOneShot);
        return true;
    }
    catch (const Exception& e)
    {
        log(LogPriority::Error, String(e.message()));
        closeConnection(connection);
        return false;
    }
}

void ClientSessionReceiveThread::unwatchConnection(const shared_ptr<ServerConnection>& connection)
{
    if (!connection)
    {
        return;
    }
    if (const auto socket = connection->getSocket())
    {
        try
        {
            m_pool->remove(socket);
        }
        catch (const Exception&)
        {
            // Already removed or never added.
        }
    }
    const scoped_lock lock(m_connectionsMutex);
    m_connections.erase(connection.get());
}

void ClientSessionReceiveThread::closeConnection(const shared_ptr<ServerConnection>& connection)
{
    if (!connection)
    {
        return;
    }
    const auto socket = connection->getSocket();
    if (socket)
    {
        try
        {
            m_pool->remove(socket);
        }
        catch (const Exception&)
        {
            // Already removed or never added.
        }
        connection->close();
    }
    const scoped_lock lock(m_connectionsMutex);
    m_connections.erase(connection.get());
}

void ClientSessionReceiveThread::closeAllConnections()
{
    unordered_map<ServerConnection*, shared_ptr<ServerConnection>> connections;
    {
        const scoped_lock lock(m_connectionsMutex);
        connections.swap(m_connections);
    }
    for (const auto& entry: connections)
    {
        const auto& connection = entry.second;
        const auto  socket = connection->getSocket();
        if (!socket)
        {
            continue;
        }
        try
        {
            m_pool->remove(socket);
        }
        catch (const Exception&)
        {
            // Already removed or never added.
        }
        connection->close();
    }
    {
        const scoped_lock lock(m_deferredMutex);
        m_deferredSessions.clear();
    }
}

size_t ClientSessionReceiveThread::connectionCount() const
{
    const scoped_lock lock(m_connectionsMutex);
    return m_connections.size();
}

void ClientSessionReceiveThread::scheduleReceive(const SClientSession& clientSession)
{
    if (terminated())
    {
        return;
    }
    {
        const scoped_lock lock(m_deferredMutex);
        m_deferredSessions.push_back(clientSession);
    }
    if (m_pool)
    {
        m_pool->wakeUp();
    }
}

void ClientSessionReceiveThread::threadFunction()
{
#ifdef __linux__
    pthread_setname_np(pthread_self(), "xmq-recv");
#endif

    while (!terminated())
    {
        try
        {
            if (!m_pool || !m_pool->waitForEvents(pollTimeout))
            {
                break;
            }
        }
        catch (const Exception& e)
        {
            log(LogPriority::Error, String(e.what()));
        }
        if (terminated())
        {
            break;
        }
        drainDeferredSessions();
    }
}

void ClientSessionReceiveThread::onSocketEvent(const weak_ptr<ServerConnection>& weakConnection, const SocketEventType eventType)
{
    const auto connection = weakConnection.lock();
    if (!connection)
    {
        return;
    }
    const auto connectionExt = dynamic_pointer_cast<ServerConnectionExt>(connection);
    if (!connectionExt)
    {
        return;
    }

    auto session = connectionExt->getClientSession();
    if (!session)
    {
        // A connection that has been superseded or is otherwise no longer bound to a session.
        server().closeConnection(connection);
        return;
    }

    if (eventType.m_hangup || eventType.m_error)
    {
        connectionExt->setHangup(true);
        if (!eventType.m_data)
        {
            server().closeSession(session, false, connectionExt);
            return;
        }
    }

    if (eventType.m_data)
    {
        if (LatencyTrace::tracingEnabled())
        {
            session->setReactorReadyTimestamp(LatencyTrace::now());
        }
        session->receivePassBegin();
        runSession(session);
        session->receivePassEnd();
    }
}

void ClientSessionReceiveThread::drainDeferredSessions()
{
    vector<SClientSession> pending;
    {
        const scoped_lock lock(m_deferredMutex);
        pending.swap(m_deferredSessions);
    }
    for (auto& session: pending)
    {
        if (terminated())
        {
            break;
        }
        if (!session)
        {
            continue;
        }
        session->receivePassBegin();
        runSession(session);
        session->receivePassEnd();
    }
}

void ClientSessionReceiveThread::processSession(SClientSession& clientSession)
{
    // The connection this pass is about, taken before any of it runs. A reconnect can hand the
    // session a replacement at any point below - the CONNECT it carries is processed on another
    // thread - and every decision from here on has to stay about the connection whose bytes were
    // just read. Asking the session instead returns whatever it holds by the time the question is
    // put, which after a takeover is the reconnect's own connection.
    const auto processedConnection = clientSession->getConnection();
    bool       more = true;

    while (more && !terminated())
    {
        more = false;
        const auto result = clientSession->receiveMessages();

        if (server().systemStatistics())
        {
            server().systemStatistics()->registerReceivedData(result.bytes, result.anyMessages, result.publishMessages);
        }

        // Asked of that connection, not of the session: a hangup belongs to the connection that
        // ended, and the health of the one that replaced it says nothing about it.
        if (processedConnection && processedConnection->isHangup())
        {
            // Recorded before the close, which clears it: the last will belongs to a client that
            // vanished, and must not be published for one that has already reconnected.
            const auto stillServingThisConnection = clientSession->getConnection() == processedConnection;

            server().closeSession(clientSession, false, processedConnection);

            if (stillServingThisConnection)
            {
                clientSession->handleConnectionHangup();
            }
            break;
        }

        if (clientSession->isConnected() && clientSession->getConnection() == processedConnection)
        {
            if (clientSession->awaitingWriteCapacity())
            {
                // Neither re-armed nor scheduled: a OneShot re-arm would fire straight back for the
                // bytes left in the socket. Resuming schedules the session.
            }
            else if (server().getTriggerMode() == SocketPoolTriggerMode::OneShot)
            {
                // OneShot disarmed the socket when the event fired; the re-arm re-checks
                // readiness, so any bytes left in the socket re-fire the event immediately.
                server().watchSession(clientSession, true);
            }
            else if (!result.noMoreMessages)
            {
                // EdgeTriggered: the socket stays armed, but leftover bytes never re-fire on
                // their own. This worker is already the consumer, so take another pass directly.
                more = true;
            }
        }
    }
}
