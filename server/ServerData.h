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

#include "ClientSession/ClientSession.h"
#include "ClientSession/ClientSessionManager.h"
#include "Settings/Settings.h"
#include "TraceManager.h"

#include <sptk5/net/FastTCPServer.h>

#include <functional>
#include <string_view>

namespace xmq {

class XMQ_EXPORT ServerData : public sptk::FastTCPServer
{
public:
    /**
     * @brief Constructor.
     * @param settings          Server settings.
     * @param logEngine         Log engine.
     * @param triggerMode       Socket pool trigger mode.
     */
    ServerData(const std::shared_ptr<Settings>& settings, const std::shared_ptr<sptk::LogEngine>& logEngine,
               sptk::SocketPoolTriggerMode triggerMode, TraceManager* trace = nullptr);

    /// The trace recordings of this node, when the controller passed one.
    [[nodiscard]] TraceManager* traceManager() const { return m_trace; }

    /// One relaxed load while no trace recording is active; the packet paths check this first.
    [[nodiscard]] bool tracing() const { return m_trace != nullptr && m_trace->tracing(); }

    /**
     * @brief Destructor.
     */
    ~ServerData() override;

    /**
     * @brief Get log engine.
     */
    std::shared_ptr<sptk::LogEngine> getLogEngine() const;

    /**
     * @brief Get server settings.
     */
    std::shared_ptr<Settings> getSettings() const;

    /**
     * @brief Find a client session.
     * @param clientId         Client ID.
     */
    SClientSession getClientSession(const sptk::String& clientId) const
    {
        return m_clientSessionManager->find(clientId);
    }

    /**
     * @brief Remove client session.
     * @param clientSession    Client session.
     */
    void removeClientSession(const SClientSession& clientSession)
    {
        clientSession->clearProtocol();
        clientSession->clearSession();
        m_clientSessionManager->remove(clientSession);
    }

    /**
     * @brief Get the client session manager.
     */
    [[nodiscard]] SClientSessionManager getClientSessionManager() const; ///< Client session manager

    /**
     * @brief Restart logger.
     */
    void loggerReset() const;

    std::shared_ptr<TopicManager> getTopicManager() const
    {
        return m_topicManager;
    }

    std::shared_ptr<GenericProtocols> getGenericProtocols() const
    {
        return m_genericProtocols;
    }

    const Topic* getTopic(const std::string_view topic) const
    {
        return m_topicManager->getTopic(topic);
    }

    bool loggerHas(const sptk::LogPriority logPriority) const
    {
        return m_logger->has(logPriority);
    }

    void logMessage(LogSubject subject, sptk::LogPriority priority, const std::string& message) const;
    void logMessage(LogSubject subject, sptk::LogPriority priority, const sptk::Logger::OutputString& output) const;

    /**
     * @brief A second destination for the lines that reach the log file.
     *
     * Set once, by the server, to the extension host's log tap. It runs on the thread that wrote
     * the line, so it must only enqueue: this is the path that carries every log write, including
     * the ones that report a fault elsewhere.
     */
    void setLogSink(std::function<void(LogSubject, sptk::LogPriority, std::string_view)> sink);

    [[nodiscard]] std::string getNodeName() const;
    [[nodiscard]] const std::string* getNodeNameShared() const
    {
        return m_nodeNameShared;
    }

    [[nodiscard]] RecordId getNodeId() const;
    void                   setNodeId(RecordId nodeId);

    [[nodiscard]] cluster::ServerNodeState getNodeState() const;
    void                                   setNodeState(cluster::ServerNodeState state);

    /**
     * @brief The broker-wide byte counter every session queue reports to.
     */
    std::shared_ptr<BrokerMemory> getBrokerMemory() const
    {
        return m_brokerMemory;
    }

private:
    mutable std::shared_mutex             m_mutex;
    std::shared_ptr<sptk::LogEngine>      m_logEngine;                                     ///< External log engine.
    std::shared_ptr<sptk::Logger>         m_logger;                                        ///< Logger.
    std::shared_ptr<Settings>             m_settings;                                      ///< Server getSettings.
    TraceManager*                         m_trace {nullptr};                                ///< Trace recordings, owned by the controller.
    std::shared_ptr<BrokerMemory>         m_brokerMemory;                                  ///< Broker-wide byte counter.
    std::function<void(LogSubject, sptk::LogPriority, std::string_view)> m_logSink;         ///< Second destination, if any.
    STopicManager                         m_topicManager;                                  ///< Topic manager.
    SGenericProtocols                     m_genericProtocols;                              ///< Generic protocols.
    std::shared_ptr<ClientSessionManager> m_clientSessionManager;                          ///< Client session manager.
    std::string                           m_nodeName;                                      ///< Node name.
    const std::string*                    m_nodeNameShared {nullptr};                      ///< m_nodeName interned in SharedStringTable.
    RecordId                              m_nodeId {0};                                    ///< Node ID.
    cluster::ServerNodeState              m_nodeState {cluster::ServerNodeState::Offline}; ///< Node state.
};

} // namespace xmq
