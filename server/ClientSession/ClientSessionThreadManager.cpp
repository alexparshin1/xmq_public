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

#include "ClientSessionThreadManager.h"
#include "ClientSessionSendThread.h"
#include "ClientSessionThread.h"
#include "base/DescriptorLimit.h"

using namespace std;
using namespace xmq;
using namespace sptk;

ClientSessionThreadManager::ClientSessionThreadManager(Server* server, const size_t sendThreadCount, const size_t receiveThreadCount, LogEngine& logEngine)
{
    // Each receive worker owns its registration map; divide the descriptor-based reservation
    // between them so the total memory stays what one map used to cost.
    const auto totalReserve = possibleConnectionCount(1000000);
    const auto receiveReserve = receiveThreadCount > 0 ? totalReserve / receiveThreadCount + 1 : 0;
    for (size_t i = 0; i < receiveThreadCount; ++i)
    {
        auto thread = make_shared<ClientSessionReceiveThread>(server, logEngine, receiveReserve);
        m_receiveThreads.push_back(thread);
    }

    for (size_t i = 0; i < sendThreadCount; ++i)
    {
        auto thread = make_shared<ClientSessionSendThread>(server, logEngine);
        m_sendThreads.push_back(thread);
    }
}

ClientSessionThreadManager::~ClientSessionThreadManager()
{
    stop();

    m_receiveThreads.clear();
    m_sendThreads.clear();
}

void ClientSessionThreadManager::stop()
{
    // terminate() only asks the worker to leave after the session it is in; join() is what makes
    // stop() mean "the workers are no longer running". Without it the join happened by accident,
    // in ~ClientSessionThread - and that object is kept alive by every ClientConnection holding a
    // shared_ptr to it (ClientSessionThreads), so the join could happen long after stop() returned
    // or not before the Server was freed. A worker still inside a session then used a destroyed
    // Server: an AddressSanitizer heap-use-after-free in ServerNode::connect() -> logMessage(),
    // and the same crash without the sanitizer.
    for (const auto& thread: m_receiveThreads)
    {
        thread->terminate();
    }

    for (const auto& thread: m_sendThreads)
    {
        thread->terminate();
    }

    for (const auto& thread: m_receiveThreads)
    {
        thread->join();
    }

    for (const auto& thread: m_sendThreads)
    {
        thread->join();
    }
}

void ClientSessionThreadManager::closeAllConnections()
{
    for (const auto& thread: m_receiveThreads)
    {
        thread->closeAllConnections();
    }
}

ClientSessionThreads ClientSessionThreadManager::getClientSessionThreads()
{
    ClientSessionThreads sessionThreads;

    std::scoped_lock lock(m_mutex);

    m_nextSendThreadIndex = (m_nextSendThreadIndex + 1) % m_sendThreads.size();
    sessionThreads.m_sendThread = m_sendThreads[m_nextSendThreadIndex];

    m_nextReceiveThreadIndex = (m_nextReceiveThreadIndex + 1) % m_receiveThreads.size();
    sessionThreads.m_receiveThread = m_receiveThreads[m_nextReceiveThreadIndex];

    return sessionThreads;
}

size_t ClientSessionThreadManager::receiveQueueLength() const
{
    std::scoped_lock lock(m_mutex);
    size_t           total = 0;
    for (const auto& thread: m_receiveThreads)
    {
        total += thread->sessionQueueLength();
    }
    return total;
}

SClientSessionReceiveThread ClientSessionThreadManager::findLeastLoadedReceiveThread(const SClientSessionReceiveThread& current) const
{
    std::scoped_lock lock(m_mutex);
    const auto       count = m_receiveThreads.size();
    size_t           bestLength = current ? current->sessionQueueLength() : SIZE_MAX;
    SClientSessionReceiveThread best;
    for (size_t i = 0; i < count; ++i)
    {
        const auto index = (m_nextSteerIndex + i) % count;
        const auto& thread = m_receiveThreads[index];
        if (thread == current)
        {
            continue;
        }
        const auto length = thread->sessionQueueLength();
        if (length < bestLength)
        {
            bestLength = length;
            best = thread;
            m_nextSteerIndex = (index + 1) % count;
        }
    }
    return best;
}

SClientSessionSendThread ClientSessionThreadManager::findLeastLoadedSendThread(const SClientSessionSendThread& current) const
{
    std::scoped_lock lock(m_mutex);
    const auto       count = m_sendThreads.size();
    size_t           bestLength = current ? current->sessionQueueLength() : SIZE_MAX;
    SClientSessionSendThread best;
    for (size_t i = 0; i < count; ++i)
    {
        const auto index = (m_nextSendSteerIndex + i) % count;
        const auto& thread = m_sendThreads[index];
        if (thread == current)
        {
            continue;
        }
        const auto length = thread->sessionQueueLength();
        if (length < bestLength)
        {
            bestLength = length;
            best = thread;
            m_nextSendSteerIndex = (index + 1) % count;
        }
    }
    return best;
}

size_t ClientSessionThreadManager::sendQueueLength() const
{
    std::scoped_lock lock(m_mutex);
    size_t           total = 0;
    for (const auto& thread: m_sendThreads)
    {
        total += thread->sessionQueueLength();
    }
    return total;
}

ClientSessionThreadManager::SendQueueSnapshot ClientSessionThreadManager::sendQueueSnapshot() const
{
    std::scoped_lock lock(m_mutex);
    SendQueueSnapshot snapshot;
    for (const auto& thread: m_sendThreads)
    {
        const auto length = thread->sessionQueueLength();
        if (length == 0)
        {
            ++snapshot.m_empty;
        }
        snapshot.m_total += length;
    }
    return snapshot;
}
