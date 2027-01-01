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

#include "Server.h"
#include "ClusterEnvelope.h"
#include "ClusterRegistry.h"
#include "NodeIdentity.h"
#include "VersionCompatibility.h"
#include "server/Settings/UriSecret.h"
#include "server/Settings/ClusterStore.h"
#include "server/OSService.h"
#include "base/MessageProperties.h"
#include "common/mqtt/PublishMessage.h"
#include "service/CServerNode.h"
#include "server/BackupArchive.h"

#include <sptk5/Base64.h>
#include <sptk5/xdoc/Document.h>

#include <ranges>

using namespace std;
using namespace sptk;
using namespace xmq;
using namespace cluster;

namespace {

string nodeVersionOf(const CServerNode& node)
{
    if (node.m_xmq_version.isNull())
    {
        return {};
    }
    return string(node.m_xmq_version.asString().c_str());
}

string clientActionName(const ClientAction action)
{
    switch (action)
    {
        case ClientAction::Disconnect:
            return "disconnect";
        case ClientAction::DeleteSession:
            return "delete_session";
        case ClientAction::ListSubscriptions:
            return "list_subscriptions";
        case ClientAction::Subscribe:
            return "subscribe";
        case ClientAction::Unsubscribe:
            return "unsubscribe";
    }
    return "list_subscriptions";
}

bool parseClientAction(const string& name, ClientAction& action)
{
    if (name == "disconnect")
    {
        action = ClientAction::Disconnect;
    }
    else if (name == "delete_session")
    {
        action = ClientAction::DeleteSession;
    }
    else if (name == "list_subscriptions")
    {
        action = ClientAction::ListSubscriptions;
    }
    else if (name == "subscribe")
    {
        action = ClientAction::Subscribe;
    }
    else if (name == "unsubscribe")
    {
        action = ClientAction::Unsubscribe;
    }
    else
    {
        return false;
    }
    return true;
}

Buffer encodeClientControlRequest(const string& requestId, const ClientControlRequest& request)
{
    xdoc::Document document;
    const auto     root = document.root();
    root->set("request_id", requestId);
    root->set("action", clientActionName(request.action));
    root->set("client_id", request.clientId);
    root->set("publish_will", request.publishWill);
    root->set("topic", request.topic);
    root->set("qos", request.qos);
    Buffer payload;
    document.exportTo(xdoc::DataFormat::JSON, payload, false);
    return payload;
}

bool decodeClientControlRequest(const string& text, string& requestId, ClientControlRequest& request, string& error)
{
    try
    {
        xdoc::Document document;
        document.load(string(text));
        const auto root = document.root();
        requestId = root->getString("request_id").c_str();
        if (!parseClientAction(root->getString("action").c_str(), request.action))
        {
            error = "unknown client action";
            return false;
        }
        request.clientId = root->getString("client_id").c_str();
        request.publishWill = root->findFirst("publish_will") ? root->getBoolean("publish_will") : false;
        request.topic = root->getString("topic").c_str();
        request.qos = root->findFirst("qos") ? static_cast<int>(root->getInteger("qos")) : 0;
        return true;
    }
    catch (const std::exception& exception)
    {
        error = exception.what();
        return false;
    }
}

Buffer encodeClientControlReply(const string& requestId, const ClientControlResult& result)
{
    xdoc::Document document;
    const auto     root = document.root();
    root->set("request_id", requestId);
    root->set("success", result.success);
    root->set("error", result.error);
    const auto subscriptions = root->pushNode("subscriptions", xdoc::Node::Type::Array);
    for (const auto& subscription: result.subscriptions)
    {
        const auto item = subscriptions->pushNode("", xdoc::Node::Type::Object);
        item->set("topic", subscription.topic);
        item->set("qos", subscription.qos);
        item->set("options", subscription.options);
    }
    Buffer payload;
    document.exportTo(xdoc::DataFormat::JSON, payload, false);
    return payload;
}

bool decodeClientControlReply(const string& text, string& requestId, ClientControlResult& result)
{
    try
    {
        xdoc::Document document;
        document.load(string(text));
        const auto root = document.root();
        requestId = root->getString("request_id").c_str();
        result.success = root->findFirst("success") && root->getBoolean("success");
        result.error = root->getString("error").c_str();
        result.subscriptions.clear();
        if (const auto subscriptions = root->findFirst("subscriptions"))
        {
            for (const auto& node: subscriptions->nodes())
            {
                ClientSubscriptionDescription description;
                description.topic = node->getString("topic").c_str();
                description.qos = static_cast<int>(node->getInteger("qos"));
                description.options = static_cast<int>(node->getInteger("options"));
                result.subscriptions.push_back(std::move(description));
            }
        }
        return true;
    }
    catch (const std::exception&)
    {
        return false;
    }
}

string base64Text(const string& bytes)
{
    Buffer buffer(bytes.data(), bytes.size());
    String encoded;
    Base64::encode(encoded, buffer);
    return {encoded.c_str(), encoded.size()};
}

string base64Decode(const string& text)
{
    Buffer decoded;
    Base64::decode(decoded, String(text.c_str()));
    return {decoded.c_str(), decoded.bytes()};
}

Buffer encodeMaintenanceRequest(const string& requestId, const string& action, const string& payload,
                                const chrono::milliseconds timeout)
{
    xdoc::Document document;
    const auto     root = document.root();
    root->set("request_id", requestId);
    root->set("action", action);
    root->set("payload", base64Text(payload));
    root->set("timeout_ms", static_cast<int64_t>(timeout.count()));
    Buffer encoded;
    document.exportTo(xdoc::DataFormat::JSON, encoded, false);
    return encoded;
}

bool decodeMaintenanceRequest(const string& text, string& requestId, string& action, string& payload,
                              chrono::milliseconds& timeout, string& error)
{
    try
    {
        xdoc::Document document;
        document.load(String(text));
        const auto root = document.root();
        requestId = root->getString("request_id").c_str();
        action = root->getString("action").c_str();
        payload = base64Decode(root->getString("payload").c_str());
        timeout = chrono::milliseconds(root->findFirst("timeout_ms") ? root->getInteger("timeout_ms") : 0);
        return true;
    }
    catch (const std::exception& exception)
    {
        error = exception.what();
        return false;
    }
}

Buffer encodeMaintenanceResponse(const string& requestId, const MaintenanceReply& reply)
{
    xdoc::Document document;
    const auto     root = document.root();
    root->set("request_id", requestId);
    root->set("success", reply.success);
    root->set("error", reply.error);
    root->set("data", base64Text(reply.data));
    root->set("node_id", reply.nodeId);
    root->set("node_name", reply.nodeName);
    root->set("term", reply.term);
    Buffer encoded;
    document.exportTo(xdoc::DataFormat::JSON, encoded, false);
    return encoded;
}

bool decodeMaintenanceResponse(const string& text, string& requestId, MaintenanceReply& reply)
{
    try
    {
        xdoc::Document document;
        document.load(String(text));
        const auto root = document.root();
        requestId = root->getString("request_id").c_str();
        reply.success = root->findFirst("success") && root->getBoolean("success");
        reply.error = root->getString("error").c_str();
        reply.data = base64Decode(root->getString("data").c_str());
        reply.nodeId = root->getString("node_id").c_str();
        reply.nodeName = root->getString("node_name").c_str();
        reply.term = root->findFirst("term") ? root->getInteger("term") : 0;
        return true;
    }
    catch (const std::exception&)
    {
        return false;
    }
}

} // namespace

Cluster::Cluster(Server* server)
    : m_server(server)
    , m_settings(server->getSettings())
    , m_subscriptionManager(server->getSubscriptionManager())
    , m_logEngine(server->getLogEngine())
    , m_connectedNodes(this, server->getStorage())
    , m_clusterTopics(server->getTopicManager())
    , m_subscriptionClient(make_shared<SubscriptionClient>(server))
{
    auto& thisNodeSettings = m_settings->m_cluster.m_this_node;
    if (const char* reported = getenv("XMQ_CLUSTER_VERSION"); reported != nullptr && *reported != '\0')
    {
        m_reportedVersion = reported;
    }
    else
    {
        m_reportedVersion = Server::getVersion().c_str();
    }
    thisNodeSettings.m_xmq_version = m_reportedVersion.c_str();
    thisNodeSettings.m_encrypted = true;
    thisNodeSettings.m_node_state = static_cast<int>(ServerNodeState::Standalone);
    m_thisNode = make_shared<ServerNode>(m_server, m_settings->m_cluster.m_this_node, m_clusterTopics);

    // Kept beside the configuration. Without one there is nowhere to keep it, and the node is a new
    // one every start - which only a test that never restarts a node does.
    if (const auto configuration = m_settings->configurationPath(); !configuration.empty())
    {
        m_nodeId = NodeIdentity::load(filesystem::path(configuration).replace_filename(NodeIdentity::FileName));
    }
    else
    {
        m_nodeId = NodeIdentity::generate();
    }
    m_connectedNodes.storeNodeRecord(m_thisNode);
    m_subscriptionSender = thread([this] { sendSubscriptions(); });
    m_releaseWorker = thread([this] { releaseSessions(); });
    m_batchSender = thread([this] { sendBatches(); });
    m_barrierWatch = thread([this] { watchMaintenancePause(); });
}

Cluster::~Cluster()
{
    {
        const scoped_lock lock(m_barrierMutex);
        m_barrierStopping = true;
        m_barrierPaused = false;
    }
    m_barrierWake.notify_all();
    if (m_barrierWatch.joinable() && m_barrierWatch.get_id() != this_thread::get_id())
    {
        m_barrierWatch.join();
    }
    stopBatchSender();
    stopSubscriptionSender();
    stopReleaseWorker();
}

void Cluster::stopBatchSender()
{
    {
        const scoped_lock lock(m_batchMutex);
        m_stopBatchSender = true;
    }
    m_batchWorkAdded.notify_all();
    if (m_batchSender.joinable() && m_batchSender.get_id() != this_thread::get_id())
    {
        m_batchSender.join();
    }
    {
        // Release any queued sessions before the server tears its session manager down.
        const scoped_lock lock(m_batchMutex);
        m_batchQueues.clear();
    }
}

void Cluster::stopReleaseWorker()
{
    {
        const scoped_lock lock(m_releaseMutex);
        m_stopping = true;
    }
    m_releaseAdded.notify_all();
    if (m_releaseWorker.joinable() && m_releaseWorker.get_id() != this_thread::get_id())
    {
        m_releaseWorker.join();
    }
}

void Cluster::releaseSessions()
{
    unique_lock lock(m_releaseMutex);
    while (!m_stopping)
    {
        m_releaseAdded.wait(lock, [this] { return m_stopping || !m_releaseRequests.empty() || !m_sessionTasks.empty(); });
        while (!m_sessionTasks.empty() && !m_stopping)
        {
            const auto task = std::move(m_sessionTasks.front());
            m_sessionTasks.pop_front();
            lock.unlock();
            try
            {
                task();
            }
            catch (const Exception& e)
            {
                logMessage(LogPriority::Error, [&e] { return format("Cluster session task failed: {}.", e.what()); });
            }
            lock.lock();
        }
        while (!m_releaseRequests.empty() && !m_stopping)
        {
            const auto [clientId, nodeId] = m_releaseRequests.front();
            m_releaseRequests.pop_front();
            lock.unlock();
            try
            {
                logMessage(LogPriority::Debug, [&clientId] { return format("Letting session {} go.", clientId); });
                // What matches it from now on goes to the node it moves to, named, until that node
                // has subscribed for it - recorded before it is let go, so that nothing falls between.
                if (auto* coordinator = m_coordinatorView.load())
                {
                    if (const auto session = m_server->getClientSession(clientId))
                    {
                        MovedSession moved {coordinator->nodeName(nodeId), {}, chrono::steady_clock::now()};
                        for (const auto& filter: views::keys(session->getSubscribedTo()))
                        {
                            if (!filter.starts_with("$share/"))
                            {
                                moved.m_filters.emplace_back(filter);
                            }
                        }
                        if (!moved.m_nodeName.empty() && !moved.m_filters.empty())
                        {
                            const scoped_lock movedLock(m_movedMutex);
                            m_hasMovedSessions.store(true, memory_order_release);
                            m_movedSessions[clientId] = std::move(moved);
                        }
                    }
                }
                if (!m_server->releaseSession(clientId))
                {
                    logMessage(LogPriority::Warning, [&clientId]
                               {
                                   return format("Session {}: Redis did not confirm its writes before the handover.", clientId);
                               });
                }
                if (auto* coordinator = m_coordinatorView.load())
                {
                    coordinator->handOverSession(clientId, nodeId);
                }
            }
            catch (const Exception& e)
            {
                logMessage(LogPriority::Error, [&clientId, &e] { return format("Can't hand session {} over: {}.", clientId, e.what()); });
            }
            lock.lock();
        }
    }
}

void Cluster::queueSessionTask(function<void()> task)
{
    {
        const scoped_lock lock(m_releaseMutex);
        m_sessionTasks.push_back(std::move(task));
    }
    m_releaseAdded.notify_one();
}

void Cluster::adoptSessions(const vector<string>& clientIds)
{
    auto* coordinator = m_coordinatorView.load();
    if (coordinator == nullptr)
    {
        return;
    }
    size_t adopted = 0;
    for (const auto& clientId: clientIds)
    {
        // A client back already, on this node or another, holds its session: it is not an orphan.
        if (m_server->getClientSession(clientId) || !coordinator->claimOrphanSession(clientId))
        {
            continue;
        }
        m_server->adoptSession(clientId);
        ++adopted;
    }
    logMessage(LogPriority::Info, [adopted, &clientIds]
               {
                   return format("Adopted {} of {} session(s) of nodes that are gone.", adopted, clientIds.size());
               });
}

ClientControlResult Cluster::clientControl(const ClientControlRequest& request)
{
    ClientControlResult result;
    if (request.clientId.empty())
    {
        result.error = "Client ID is required.";
        return result;
    }

    auto* coordinator = m_coordinatorView.load();
    if (coordinator == nullptr || !coordinator->isParticipating())
    {
        return m_server->applyClientControl(request);
    }

    try
    {
        auto ownerId = coordinator->sessionOwner(request.clientId);
        if (!ownerId.empty() && ownerId != m_nodeId)
        {
            const auto ownerName = coordinator->nodeName(ownerId);
            if (const auto node = findClusterNode(ownerName); node && node->isConnected())
            {
                return sendClientControl(ownerName, request);
            }

            if (!coordinator->claimOrphanSession(request.clientId))
            {
                result.error = "Session '" + request.clientId + "' is held by node '" +
                               (ownerName.empty() ? ownerId : ownerName) + "', which is not reachable.";
                return result;
            }
            if (request.action == ClientAction::Disconnect)
            {
                // No running node was serving a connection; do not keep an orphan claim for a
                // request that has nothing to disconnect.
                coordinator->releaseSessionOwnership(request.clientId);
                result.error = "Client '" + request.clientId + "' is not connected.";
                return result;
            }
            ownerId = m_nodeId;
        }

        const bool localSession = m_server->getClientSession(request.clientId) != nullptr;
        if (!localSession && request.action != ClientAction::Disconnect)
        {
            if (!m_server->hasStoredClientSession(request.clientId))
            {
                coordinator->releaseSessionOwnership(request.clientId);
                result.error = "Session '" + request.clientId + "' does not exist.";
                return result;
            }

            if (ownerId.empty() && !coordinator->claimOrphanSession(request.clientId))
            {
                // Another node claimed the stored session between the lookup and the claim.
                const auto racedOwner = coordinator->sessionOwner(request.clientId);
                if (!racedOwner.empty() && racedOwner != m_nodeId)
                {
                    const auto racedName = coordinator->nodeName(racedOwner);
                    if (const auto node = findClusterNode(racedName); node && node->isConnected())
                    {
                        return sendClientControl(racedName, request);
                    }
                    result.error = "Session '" + request.clientId + "' is held by node '" +
                                   (racedName.empty() ? racedOwner : racedName) + "', which is not reachable.";
                    return result;
                }
                result.error = "Session '" + request.clientId + "' changed owner while the request was being routed.";
                return result;
            }

            if (request.action == ClientAction::DeleteSession)
            {
                return m_server->deleteStoredClientSession(request.clientId);
            }
            if (request.action == ClientAction::ListSubscriptions ||
                request.action == ClientAction::Subscribe ||
                request.action == ClientAction::Unsubscribe)
            {
                m_server->adoptSession(request.clientId);
            }
        }

        return m_server->applyClientControl(request);
    }
    catch (const Exception& e)
    {
        result.error = e.message();
        return result;
    }
    catch (const std::exception& e)
    {
        result.error = e.what();
        return result;
    }
}

ClientControlResult Cluster::sendClientControl(const string& nodeName, const ClientControlRequest& request)
{
    ClientControlResult result;
    const auto         node = findClusterNode(nodeName);
    if (!node || !node->isConnected())
    {
        result.error = "The node that owns session '" + request.clientId + "' ('" + nodeName + "') is not connected.";
        return result;
    }

    const auto requestId = m_nodeId + "-" + to_string(++m_clientControlSerial);
    auto       pending = make_shared<PendingClientControl>();
    {
        const scoped_lock lock(m_clientControlMutex);
        m_clientControlPending[requestId] = pending;
    }

    const auto payload = encodeClientControlRequest(requestId, request);
    auto       message = make_shared<mqtt::PublishMessage>(m_clusterTopics.getTopic(Command::ClientCommand),
                                                           string_view(payload.c_str(), payload.bytes()));
    message->setQos(Qos::Qos1);
    if (node->publish(message) == 0)
    {
        const scoped_lock lock(m_clientControlMutex);
        m_clientControlPending.erase(requestId);
        result.error = "The node that owns session '" + request.clientId + "' ('" + nodeName + "') could not be reached.";
        return result;
    }

    constexpr auto timeout = chrono::seconds(5);
    const bool     answered = pending->ready.wait_for(timeout);
    {
        const scoped_lock lock(m_clientControlMutex);
        m_clientControlPending.erase(requestId);
    }
    if (!answered)
    {
        result.error = "The node that owns session '" + request.clientId + "' ('" + nodeName + "') did not answer.";
        return result;
    }
    return pending->result;
}

void Cluster::onClientControlRequest(const SPublishMessage& message, const string& sender)
{
    if (sender.empty() || sender == "incoming")
    {
        return;
    }

    string              requestId;
    ClientControlRequest request;
    string              parseError;
    if (!decodeClientControlRequest(string(message->payload()), requestId, request, parseError))
    {
        ClientControlResult failure;
        failure.error = "Invalid client control request: " + parseError;
        if (!requestId.empty())
        {
            if (const auto node = findClusterNode(sender))
            {
                const auto payload = encodeClientControlReply(requestId, failure);
                auto       response = make_shared<mqtt::PublishMessage>(
                    m_clusterTopics.getTopic(Command::ClientCommandReply),
                    string_view(payload.c_str(), payload.bytes()));
                response->setQos(Qos::Qos1);
                node->publish(response);
            }
        }
        return;
    }

    queueSessionTask([this, sender, requestId, request = std::move(request)]() mutable
                     {
                         ClientControlResult result;
                         try
                         {
                             result = m_server->applyClientControl(request);
                         }
                         catch (const Exception& e)
                         {
                             result.error = e.message();
                         }
                         catch (const std::exception& e)
                         {
                             result.error = e.what();
                         }
                         const auto node = findClusterNode(sender);
                         if (!node || !node->isConnected())
                         {
                             return;
                         }
                         const auto payload = encodeClientControlReply(requestId, result);
                         auto       response = make_shared<mqtt::PublishMessage>(
                             m_clusterTopics.getTopic(Command::ClientCommandReply),
                             string_view(payload.c_str(), payload.bytes()));
                         response->setQos(Qos::Qos1);
                         node->publish(response);
                     });
}

void Cluster::onClientControlReply(const SPublishMessage& message)
{
    string              requestId;
    ClientControlResult result;
    if (!decodeClientControlReply(string(message->payload()), requestId, result))
    {
        return;
    }

    shared_ptr<PendingClientControl> pending;
    {
        const scoped_lock lock(m_clientControlMutex);
        const auto       iterator = m_clientControlPending.find(requestId);
        if (iterator == m_clientControlPending.end())
        {
            return;
        }
        pending = iterator->second;
        m_clientControlPending.erase(iterator);
    }
    pending->result = std::move(result);
    pending->ready.post();
}

void Cluster::setMaintenanceHandler(std::function<MaintenanceReply(const std::string& action,
                                                                     const std::string& payload)> handler)
{
    const scoped_lock lock(m_maintenanceMutex);
    m_maintenanceHandler = std::move(handler);
}

void Cluster::setBarrierPauseDeadline(const chrono::milliseconds timeout)
{
    {
        const scoped_lock lock(m_barrierMutex);
        m_barrierDeadline = chrono::steady_clock::now() + (timeout.count() > 0 ? timeout : 30s);
        m_barrierPaused = true;
    }
    m_barrierWake.notify_all();
}

void Cluster::clearBarrierPause()
{
    {
        const scoped_lock lock(m_barrierMutex);
        m_barrierPaused = false;
    }
    m_barrierWake.notify_all();
}

void Cluster::watchMaintenancePause()
{
    unique_lock lock(m_barrierMutex);
    while (!m_barrierStopping)
    {
        if (!m_barrierPaused)
        {
            m_barrierWake.wait(lock, [this] { return m_barrierStopping || m_barrierPaused; });
            continue;
        }
        if (chrono::steady_clock::now() < m_barrierDeadline)
        {
            m_barrierWake.wait_until(lock, m_barrierDeadline);
            continue;
        }
        m_barrierPaused = false;
        lock.unlock();
        logMessage(LogPriority::Warning,
                   [this]
                   {
                       return format("Maintenance pause on node '{}' timed out; resuming MQTT service.",
                                     m_server->getNodeName());
                   });
        try
        {
            std::function<MaintenanceReply(const std::string&, const std::string&)> handler;
            {
                const scoped_lock handlerLock(m_maintenanceMutex);
                handler = m_maintenanceHandler;
            }
            if (handler)
            {
                (void) handler("resume", {});
            }
            else
            {
                m_server->resumeMqtt();
            }
        }
        catch (const Exception& e)
        {
            logMessage(LogPriority::Error,
                       [&e] { return format("Can't resume MQTT after a maintenance pause timeout: {}.", e.what()); });
        }
        catch (const std::exception& e)
        {
            logMessage(LogPriority::Error,
                       [&e] { return format("Can't resume MQTT after a maintenance pause timeout: {}.", e.what()); });
        }
        lock.lock();
    }
}

MaintenanceReply Cluster::sendMaintenanceRequest(const string& nodeName, const string& action,
                                                  const string& payload, const chrono::milliseconds timeout)
{
    MaintenanceReply result;
    const auto         node = findClusterNode(nodeName);
    if (!node || !node->isConnected())
    {
        result.error = "Node '" + nodeName + "' is not connected; cannot perform maintenance action '" + action + "'.";
        return result;
    }

    const auto requestId = m_nodeId + "-m" + to_string(++m_maintenanceSerial);
    auto       pending = make_shared<PendingMaintenance>();
    {
        const scoped_lock lock(m_maintenanceMutex);
        m_maintenancePending[requestId] = pending;
    }

    try
    {
        const auto payloadBuffer = encodeMaintenanceRequest(requestId, action, payload, timeout);
        auto       message = make_shared<mqtt::PublishMessage>(
            m_clusterTopics.getTopic(Command::MaintenanceRequest),
            string_view(payloadBuffer.c_str(), payloadBuffer.bytes()));
        message->setQos(Qos::Qos1);
        if (node->publish(message) == 0)
        {
            const scoped_lock lock(m_maintenanceMutex);
            m_maintenancePending.erase(requestId);
            result.error = "Node '" + nodeName + "' could not be reached for maintenance action '" + action + "'.";
            return result;
        }

        const bool answered = pending->ready.wait_for(timeout);
        {
            const scoped_lock lock(m_maintenanceMutex);
            m_maintenancePending.erase(requestId);
        }
        if (!answered)
        {
            result.error = "Node '" + nodeName + "' did not answer maintenance action '" + action + "' within " +
                           to_string(timeout.count()) + " ms.";
            return result;
        }
        return pending->reply;
    }
    catch (const Exception& e)
    {
        const scoped_lock lock(m_maintenanceMutex);
        m_maintenancePending.erase(requestId);
        result.error = "Node '" + nodeName + "' maintenance action '" + action + "' failed: " + e.message();
        return result;
    }
    catch (const std::exception& e)
    {
        const scoped_lock lock(m_maintenanceMutex);
        m_maintenancePending.erase(requestId);
        result.error = "Node '" + nodeName + "' maintenance action '" + action + "' failed: " + e.what();
        return result;
    }
}

void Cluster::onMaintenanceRequest(const SPublishMessage& message, const string& sender)
{
    if (sender.empty() || sender == "incoming")
    {
        return;
    }

    string              requestId;
    string              action;
    string              payload;
    chrono::milliseconds timeoutMs;
    string              parseError;
    if (!decodeMaintenanceRequest(string(message->payload()), requestId, action, payload, timeoutMs, parseError))
    {
        MaintenanceReply failure;
        failure.error = "Invalid maintenance request: " + parseError;
        if (!requestId.empty())
        {
            if (const auto node = findClusterNode(sender); node && node->isConnected())
            {
                const auto responsePayload = encodeMaintenanceResponse(requestId, failure);
                auto       response = make_shared<mqtt::PublishMessage>(
                    m_clusterTopics.getTopic(Command::MaintenanceResponse),
                    string_view(responsePayload.c_str(), responsePayload.bytes()));
                response->setQos(Qos::Qos1);
                node->publish(response);
            }
        }
        return;
    }

    MaintenanceReply reply;
    try
    {
        if (action == "pause")
        {
            std::function<MaintenanceReply(const std::string&, const std::string&)> handler;
            {
                const scoped_lock lock(m_maintenanceMutex);
                handler = m_maintenanceHandler;
            }
            if (handler)
            {
                reply = handler("pause", payload);
            }
            else
            {
                m_server->pauseMqtt();
                reply.success = true;
            }
            if (reply.success)
            {
                setBarrierPauseDeadline(timeoutMs);
            }
        }
        else if (action == "resume")
        {
            clearBarrierPause();
            std::function<MaintenanceReply(const std::string&, const std::string&)> handler;
            {
                const scoped_lock lock(m_maintenanceMutex);
                handler = m_maintenanceHandler;
            }
            if (handler)
            {
                reply = handler("resume", payload);
            }
            else
            {
                m_server->resumeMqtt();
                reply.success = true;
            }
        }
        else if (action == "local_artefacts")
        {
            reply.data = createLocalNodeArtefacts(*m_settings);
            reply.success = true;
        }
        else if (action == "restore_local")
        {
            std::function<MaintenanceReply(const std::string&, const std::string&)> handler;
            {
                const scoped_lock lock(m_maintenanceMutex);
                handler = m_maintenanceHandler;
            }
            if (!handler)
            {
                reply.error = "No maintenance handler is installed on node '" + m_server->getNodeName() + "'.";
            }
            else
            {
                reply = handler(action, payload);
            }
        }
        else
        {
            reply.error = "Unknown maintenance action '" + action + "'.";
        }
    }
    catch (const Exception& e)
    {
        reply.success = false;
        reply.error = e.message().c_str();
    }
    catch (const std::exception& e)
    {
        reply.success = false;
        reply.error = e.what();
    }

    reply.nodeId = m_nodeId;
    reply.nodeName = m_server->getNodeName();
    if (auto* coordinator = m_coordinatorView.load())
    {
        reply.term = coordinator->term();
    }

    if (const auto node = findClusterNode(sender); node && node->isConnected())
    {
        try
        {
            const auto responsePayload = encodeMaintenanceResponse(requestId, reply);
            auto       response = make_shared<mqtt::PublishMessage>(
                m_clusterTopics.getTopic(Command::MaintenanceResponse),
                string_view(responsePayload.c_str(), responsePayload.bytes()));
            response->setQos(Qos::Qos1);
            node->publish(response);
        }
        catch (const std::exception&)
        {
            // The requester has its own timeout; a broken link must not take the link thread down.
        }
    }
}

void Cluster::onMaintenanceResponse(const SPublishMessage& message)
{
    string           requestId;
    MaintenanceReply reply;
    if (!decodeMaintenanceResponse(string(message->payload()), requestId, reply))
    {
        return;
    }

    shared_ptr<PendingMaintenance> pending;
    {
        const scoped_lock lock(m_maintenanceMutex);
        const auto        iterator = m_maintenancePending.find(requestId);
        if (iterator == m_maintenancePending.end())
        {
            return;
        }
        pending = iterator->second;
        m_maintenancePending.erase(iterator);
    }
    pending->reply = std::move(reply);
    pending->ready.post();
}

void Cluster::flushRetained(const chrono::milliseconds timeout)
{
    if (auto* retainedSync = m_retainedSyncView.load())
    {
        if (!retainedSync->waitForPending(timeout))
        {
            throw Exception("Retained-message commits did not finish within " + to_string(timeout.count()) +
                            " ms; the snapshot would be inconsistent.");
        }
    }
}

void Cluster::releaseSessionOwnership(const string& clientId)
{
    auto* coordinator = m_coordinatorView.load();
    if (coordinator == nullptr || !coordinator->isParticipating())
    {
        return;
    }
    try
    {
        coordinator->releaseSessionOwnership(clientId);
    }
    catch (const Exception& e)
    {
        logMessage(LogPriority::Error, [&clientId, &e] { return format("Can't release session ownership {}: {}.", clientId, e.what()); });
    }
}

void Cluster::dropSessionsOwnedElsewhere()
{
    auto* coordinator = m_coordinatorView.load();
    if (coordinator == nullptr)
    {
        return;
    }
    vector<string> held;
    m_server->getClientSessionManager()->forEach([&held](const SClientSession& session)
                                                 {
                                                     if (!session->isClusterSession() && !session->isCleanSession())
                                                     {
                                                         held.emplace_back(session->getClientId());
                                                     }
                                                 });
    size_t dropped = 0;
    for (const auto& clientId: held)
    {
        if (const auto owner = coordinator->sessionOwner(clientId); !owner.empty() && owner != m_nodeId)
        {
            (void) m_server->releaseSession(clientId);
            ++dropped;
        }
    }
    if (dropped > 0)
    {
        logMessage(LogPriority::Info, [dropped] { return format("Let go of {} session(s) other nodes took over while this one was offline.", dropped); });
    }
}

bool Cluster::claimSession(const string& clientId)
{
    auto* coordinator = m_coordinatorView.load();
    if (coordinator == nullptr || !coordinator->isParticipating())
    {
        return true;
    }

    // Long enough for a node to write out a session with a full queue; short enough to answer the
    // client while it still waits for its CONNACK.
    constexpr auto claimTimeout = chrono::seconds(3);
    constexpr auto askAgainAfter = chrono::milliseconds(500);
    const auto     giveUpAt = chrono::steady_clock::now() + claimTimeout;
    auto           askedAt = chrono::steady_clock::time_point {};
    try
    {
        for (;;)
        {
            const auto holder = coordinator->claimSession(clientId);
            if (holder.empty())
            {
                logMessage(LogPriority::Debug, [&clientId] { return format("Session {} is this node's.", clientId); });
                return true;
            }
            const auto now = chrono::steady_clock::now();
            if (now > giveUpAt)
            {
                break;
            }
            if (now - askedAt >= askAgainAfter)
            {
                askedAt = now;
                if (const auto node = findClusterNode(coordinator->nodeName(holder)); node && node->isConnected())
                {
                    node->publish(make_shared<mqtt::PublishMessage>(m_clusterTopics.getTopic(Command::ReleaseSession),
                                                                     string_view(clientId + "\n" + m_nodeId)));
                }
            }
            this_thread::sleep_for(10ms);
        }
    }
    catch (const Exception& e)
    {
        logMessage(LogPriority::Error, [&clientId, &e] { return format("Can't claim session {}: {}.", clientId, e.what()); });
        return false;
    }

    logMessage(LogPriority::Warning, [&clientId]
               {
                   return format("Session {} is held by another node, which did not let it go in time.", clientId);
               });
    return false;
}

void Cluster::stopSubscriptionSender()
{
    {
        const scoped_lock lock(m_subscriptionMutex);
        m_stopSubscriptionSender = true;
    }
    m_subscriptionWorkAdded.notify_all();
    if (m_subscriptionSender.joinable() && m_subscriptionSender.get_id() != this_thread::get_id())
    {
        m_subscriptionSender.join();
    }
}

DateTime Cluster::getClusterTime() const
{
    // Delegated rather than cached here: the storage clock is what every node in the cluster
    // compares against, and Storage re-samples the offset as it ages. A copy taken once when the
    // cluster was constructed would drift for as long as the process ran.
    if (const auto storage = m_server->getStorage())
    {
        return storage->getCurrentTime();
    }

    // No persistence configured, so there is no shared clock to anchor to and nothing that needs
    // one: without storage there is no cross-node state to time out.
    return DateTime::Now();
}

void Cluster::joinCluster(const Host& clusterNodeHost, const bool encrypted)
{
    if (m_server->reliableMessageStore())
    {
        throw Exception("ack_after_store does not support cluster membership");
    }
    if (!m_settings->m_cluster.m_enabled.isNull() && !m_settings->m_cluster.m_enabled.asBool())
    {
        throw Exception("Use Join cluster before attaching this node to the cluster.");
    }
    if (!encrypted)
    {
        throw Exception("Cluster connections require MQTT+SSL.");
    }

    // Admitted first, by itself, through the shared storage: a cluster that is full, or has a node
    // of this name, refuses it before any link is opened. The node it asks then finds it a member.
    // Not when there is no cluster yet: the node asked forms it, as its first member, and this one
    // follows when it answers (onAttachNodeResponse) - admitted first, it would be the senior.
    if (clusterExists())
    {
        startCoordinator();
    }

    // The address is the peer's TLS listener. Keys and trust settings belong to the local node.
    CServerNode nodeSettings;
    nodeSettings.m_node_name = format("{}_{}", clusterNodeHost.hostname(), clusterNodeHost.port());
    nodeSettings.m_host_port = clusterNodeHost.toString();
    nodeSettings.m_encrypted = true;
    nodeSettings.m_ssl_keys = m_settings->m_connections.m_ssl_keys;
    const auto serverNode = make_shared<ServerNode>(m_server, nodeSettings, m_clusterTopics);

    m_attachResponseReceived = false;
    if (serverNode->connect() != ReasonCode::Success)
    {
        throw Exception("Cannot connect to the cluster TLS listener.");
    }
    serverNode->sendAttachNodeRequest();
    // The peer answers only after the attach has reached the shared storage and the coordinator
    // has admitted it, so the wait covers that round trip, not just the network. A second was
    // tight enough to tear a healthy link down on a loaded host; five seconds still reports a
    // node that never answers.
    if (!m_attachResponseReceived.wait_for(true, 5s))
    {
        logMessage(LogPriority::Error, [this, clusterNodeHost]
                   {
                       stringstream str;
                       str << "Node " << m_server->getNodeName() << ": no attach response from node "
                           << clusterNodeHost.hostname() << ":" << clusterNodeHost.port()
                           << " within 5 s; the cluster link was closed.";
                       return str.str();
                   });
    }
}

void Cluster::connectToCluster()
{
    /*
    logMessage(LogPriority::Info, []
               {
                   return "─────────────[Begin cluster handshake]────────────────────";
               });

    m_server->setMode(NodeStatus::Connecting);

    mqttConnectAllNodes();
    notifyAllNodes(Command::AttachNode);

    logMessage(LogPriority::Info, []
               {
                   return "─────────────[Finish cluster handshake]────────────────────";
               });
    */
}

void Cluster::detachCluster()
{
    // A detach closes the links from both ends, but keepLinks() runs once a second and can be
    // inside its pass at that moment: it would open a link again just after the other end closed
    // it, and the node - no longer a member - would be left linked to a cluster it left. The flag
    // keeps it from opening any new link while the detach is in progress.
    {
        const scoped_lock lock(m_linkMutex);
        m_detaching = true;
    }

    notifyAllNodes(Command::DetachNodeRequest);
    if (auto* coordinator = m_coordinatorView.load())
    {
        coordinator->leave();
    }

    // Whatever keepLinks() opened before the flag was set, or while the request was in flight, is
    // closed here: once the node has left, nothing else will close it.
    {
        const scoped_lock lock(m_linkMutex);
        vector<SNode> nodes;
        {
            const scoped_lock nodesLock(m_mutex);
            nodes = m_connectedNodes.nodes();
        }
        for (const auto& node: nodes)
        {
            if (node->getName() != m_server->getNodeName())
            {
                disconnectNode(node);
            }
        }
        m_detaching = false;
    }
}

void Cluster::startup()
{
    const auto storage = m_server->getStorage();
    const auto redisStorage = m_server->getRedisStorage();
    const auto enabled = !m_settings->m_cluster.m_enabled.isNull() && m_settings->m_cluster.m_enabled.asBool();
    if (!storage || !storage->isPersistent() || !redisStorage)
    {
        if (enabled) throw Exception("Cluster mode requires its shared Redis storage to be available.");
        return;
    }

    const auto registry = createClusterRegistry(redisStorage);
    const auto membership = registry->membership(m_nodeId);

    if (enabled || (membership == 1 && m_settings->m_cluster.m_enabled.isNull()))
    {
        startCoordinator();
        return;
    }

    if (membership >= 0)
    {
        // The storage is shared with a cluster, and this node is not a member. What has been
        // enabled is the one thing that could join it, and it is off: the node serves standalone.
        // Its sessions are written under its own GUID so that the cluster never reads them, and
        // what the cluster writes does not interfere with what this node is serving.
        const auto nodeId = m_server->getCluster()->nodeId();
        storage->setSessionNamespace(nodeId + ":");
        m_server->logMessage(LogSubject::ServerEvents, LogPriority::Info,
                             format("The storage {} is shared with a cluster, and this node is not a member. "
                                    "Serving standalone under the namespace {}.",
                                    UriSecret::hidden(redisStorage->url().toString()).c_str(), nodeId));

        // A clean start already ran, against the non-namespaced keys. With the namespace now
        // set, the node's sessions - including any stored from a separate standalone run -
        // live under it, so the clean start must reach them too.
        if (!m_settings->m_persistence.m_clean_start.isNull() && m_settings->m_persistence.m_clean_start.asBool())
        {
            redisStorage->clearNodeState(m_server->getNodeName(), storage->sessionNamespace());
        }
        return;
    }
}

bool Cluster::clusterExists() const
{
    const auto storage = m_server->getStorage();
    const auto redisStorage = m_server->getRedisStorage();
    if (!storage || !storage->isPersistent() || !redisStorage)
    {
        return false;
    }
    return createClusterRegistry(redisStorage)->membership(m_nodeId) >= 0;
}

void Cluster::rejoinInBackground()
{
    // The same thread then keeps the links: whether this node was a member at start or becomes
    // one later, by joining, it has links that can break.
    if (!m_rejoinThread.joinable())
    {
        m_rejoinThread = thread([this]
                                {
                                    rejoin();
                                    keepLinks();
                                });
    }
}

void Cluster::keepLinks()
{
    // A link between two running nodes that broke - closed by the other end, or its CONNECT not
    // answered in time by a node busy with clients' TLS handshakes - was opened again by nothing:
    // links were opened only as a node started, joined or rejoined, and the two nodes stayed
    // unlinked, each one's subscribers out of reach of the other's publishers, until one of them
    // restarted. Once a second, a member that holds its lease and has no link from this node is
    // linked to again.
    constexpr auto checkInterval = 1s;
    constexpr auto step = 100ms;
    while (!m_stopping)
    {
        for (auto waited = 0ms; waited < checkInterval && !m_stopping; waited += step)
        {
            this_thread::sleep_for(step);
        }

        auto* coordinator = m_coordinatorView.load();
        if (m_stopping || coordinator == nullptr || !coordinator->isParticipating())
        {
            continue;
        }
        if (!coordinator->isOnline())
        {
            // Offline, the node has no links: it neither forwards to the nodes it can reach nor
            // takes their traffic as if it were a member. Opening one here would undo the close
            // the state change made, one second later.
            continue;
        }

        vector<Coordinator::Member> members;
        try
        {
            members = coordinator->members();
        }
        catch (const Exception&)
        {
            continue; // The storage is away: there is no telling who is running.
        }

        // A node that is not a live member is gone, whatever its links still say: a detach request
        // can be lost while the links it travelled on are closed, and an open link to a node that
        // has left is not a cluster link. A live member with a broken link is left alone - the loop
        // below opens the missing links without throwing away what the record holds.
        {
            vector<SNode> nodes;
            {
                const scoped_lock lock(m_mutex);
                nodes = m_connectedNodes.nodes();
            }
            for (const auto& node: nodes)
            {
                if (node->getName() == m_server->getNodeName())
                {
                    continue;
                }
                const auto member = ranges::find_if(members, [&node](const auto& candidate)
                                                    { return candidate.m_alive && candidate.m_name == node->getName(); });
                if (member == members.end())
                {
                    disconnectNode(node);
                }
            }
        }

        for (const auto& member: members)
        {
            if (m_stopping)
            {
                return;
            }
            if (member.m_name == m_server->getNodeName() || !member.m_alive || member.m_hostPort.empty())
            {
                continue;
            }

            // A detach may run while this pass is in progress. The lock makes the flag and the
            // opening of a link one step: the detach either sees this pass finish, or this pass
            // sees the flag. Either way no link opened here outlives the detach.
            const scoped_lock lock(m_linkMutex);
            if (m_detaching || m_stopping || !coordinator->isParticipating())
            {
                continue;
            }
            if (const auto node = findClusterNode(member.m_name); node && node->isConnected())
            {
                continue;
            }

            logMessage(LogPriority::Info, [&member] { return format("No link to node '{}': opening it again.", member.m_name); });
            CServerNode nodeSettings;
            nodeSettings.m_node_name = member.m_name;
            nodeSettings.m_host_port = member.m_hostPort;
            // A member admitted by an older build did not write its version into the registry;
            // it was already a member, so the rolling-window assumption applies to it.
            nodeSettings.m_xmq_version = (member.m_xmqVersion.empty() ? m_reportedVersion : member.m_xmqVersion).c_str();
            nodeSettings.m_encrypted = true;
            nodeSettings.m_ssl_keys = m_settings->m_connections.m_ssl_keys;
            try
            {
                (void) connectNode(nodeSettings);
            }
            catch (const Exception& e)
            {
                logMessage(LogPriority::Warning, [&member, &e] { return format("Can't link to node '{}': {}.", member.m_name, e.what()); });
            }
        }
    }
}

void Cluster::rejoin()
{
    auto* coordinator = m_coordinatorView.load();
    if (coordinator == nullptr)
    {
        return;
    }

    // The members that are running know the rest: a link to one of them is answered with all of
    // them, as a join through it is. Tried in turn, again while none answers.
    while (!m_stopping)
    {
        vector<Coordinator::Member> members;
        try
        {
            members = coordinator->members();
        }
        catch (const Exception& e)
        {
            logMessage(LogPriority::Warning, [&e] { return format("Can't read the cluster members: {}.", e.what()); });
        }

        bool anyOther = false;
        for (const auto& member: members)
        {
            if (m_stopping || member.m_name == m_server->getNodeName() || !member.m_alive || member.m_hostPort.empty())
            {
                continue;
            }
            anyOther = true;
            try
            {
                joinCluster(Host(member.m_hostPort));
                if (getConnectedNodeCount(member.m_name) > 0)
                {
                    logMessage(LogPriority::Info, [&member] { return format("Rejoined the cluster through node [{}].", member.m_name); });
                    return;
                }
            }
            catch (const Exception& e)
            {
                logMessage(LogPriority::Warning, [&member, &e]
                           {
                               return format("Can't link to cluster node [{}] at {}: {}.", member.m_name, member.m_hostPort, e.what());
                           });
            }
        }
        if (!anyOther)
        {
            // The only member running: there is nobody to link to, and the others link to this
            // node when they start.
            return;
        }
        for (int i = 0; i < 10 && !m_stopping; ++i)
        {
            this_thread::sleep_for(100ms);
        }
    }
}

void Cluster::stop()
{
    m_stopping = true;
    if (m_rejoinThread.joinable())
    {
        m_rejoinThread.join();
    }
    stopBatchSender();
    stopSubscriptionSender();
    if (auto* retainedSync = m_retainedSyncView.load())
    {
        retainedSync->stop();
    }
    // A node that stops is down, not gone: it keeps its place among the members, to rejoin with.
    if (auto* coordinator = m_coordinatorView.load())
    {
        coordinator->stop();
    }
    notifyAllNodes(Command::DetachNodeRequest);

    vector<SNode> nodes;
    {
        const scoped_lock lock(m_mutex);
        nodes = m_connectedNodes.nodes();
    }
    for (const auto& node: nodes)
    {
        if (node->getName() != m_server->getNodeName() && node->isConnected())
        {
            node->disconnect();
        }
    }

    // A link message may have been dispatched just before its handler was cleared. It reaches
    // back into the server, so the server must not go on to destroy what it uses - its logging
    // mutex, among the rest - while one is still running. The wait is bounded: a wedged link is
    // a reason to report, not to keep a stopping server alive.
    if (m_activeLinkCallbacks.load() != 0)
    {
        const auto deadline = chrono::steady_clock::now() + 10s;
        while (m_activeLinkCallbacks.load() != 0 && chrono::steady_clock::now() < deadline)
        {
            this_thread::sleep_for(1ms);
        }
        if (const auto left = m_activeLinkCallbacks.load(); left != 0)
        {
            logMessage(LogPriority::Warning, [left]
                       {
                           return format("Stopping: {} cluster link message(s) are still being dispatched.", left);
                       });
        }
    }
}

Coordinator& Cluster::coordinatorForCluster()
{
    const scoped_lock lock(m_coordinatorMutex);
    if (!m_coordinator)
    {
        const auto storage = m_server->getStorage();
        const auto redisStorage = m_server->getRedisStorage();
        if (!storage || !storage->isPersistent() || !redisStorage)
        {
            throw Exception("A cluster needs the shared Redis storage: persistence.redis_uri is not set.");
        }
        const auto& leaseSetting = m_settings->m_cluster.m_lease_seconds;
        constexpr int defaultLeaseSeconds = 10;
        const auto    leaseSeconds = leaseSetting.isNull() || leaseSetting.asInteger() <= 0 ? defaultLeaseSeconds
                                                                                            : leaseSetting.asInteger();
        m_coordinator = make_unique<Coordinator>(
            m_nodeId, m_server->getNodeName(), m_settings->m_cluster.m_this_node.m_host_port.asString().c_str(),
            m_reportedVersion, redisStorage, chrono::seconds(leaseSeconds),
            [this](const bool online)
            {
                m_server->onClusterStateChanged(online);
                if (!online)
                {
                    // An offline node is not a member: it neither forwards to the nodes it can reach
                    // nor takes their forwarded traffic as if it were. Closing the links does both,
                    // and keepLinks opens them again once the node holds its lease - it runs on the
                    // rejoin thread and opens what is missing to the members it finds.
                    vector<SNode> nodes;
                    {
                        const shared_lock lock(m_mutex);
                        nodes = m_connectedNodes.nodes();
                    }
                    for (const auto& node: nodes)
                    {
                        node->disconnect();
                    }
                }
                if (online)
                {
                    // Reported only after being offline: what this node held may be another's now,
                    // and the retained messages may have changed without this node hearing of it.
                    queueSessionTask([this] { dropSessionsOwnedElsewhere(); });
                    if (auto* retainedSync = m_retainedSyncView.load())
                    {
                        retainedSync->resynchronize();
                    }
                }
            },
            [this](const string& error)
            {
                logMessage(LogPriority::Warning, [&error]
                           { return "Cluster lease update failed; Redis connection discarded: " + error + "."; });
            });
        m_coordinator->onAdoptSessions([this](vector<string> clientIds)
                                       {
                                           queueSessionTask([this, clientIds = std::move(clientIds)] { adoptSessions(clientIds); });
                                       });
        m_coordinatorView = m_coordinator.get();

        m_retainedSync = make_unique<RetainedSync>(
            redisStorage, m_subscriptionManager->retainedMessages(),
            [this](const string& topicName, const RetainedMessages::Record& record) { publishRetained(topicName, record); },
            [this](const string&, const RetainedMessages::Change change) { m_subscriptionManager->countRetainedChange(change); },
            [this](const LogPriority priority, const Logger::OutputString& output) { logMessage(priority, output); });
        m_retainedSyncView = m_retainedSync.get();
    }
    return *m_coordinator;
}

void Cluster::startCoordinator()
{
    coordinatorForCluster().start();
    // After the coordinator, which has made this node a member: the retained messages are read
    // before a client is served.
    m_retainedSyncView.load()->start();
}

size_t Cluster::linkCountOf(const std::string& nodeName) const
{
    const shared_lock lock(m_mutex);
    if (const auto node = m_connectedNodes.findNode(nodeName))
    {
        return node->linkCount();
    }
    return 0;
}

size_t Cluster::connectedPeerCount() const
{
    const shared_lock lock(m_mutex);
    size_t count = 0;
    for (const auto& node: m_connectedNodes.nodes())
    {
        if (node->getName() != m_server->getNodeName() && node->isConnected())
        {
            ++count;
        }
    }
    return count;
}

SNode Cluster::findClusterNode(const std::string& nodeName) const
{
    return m_connectedNodes.findNode(nodeName);
}

void Cluster::updateClusterInfo() const
{
    m_settings->m_cluster.m_nodes.clear();
    m_settings->m_cluster.m_this_node.m_node_name = m_server->getNodeName();
    for (const auto& node: m_connectedNodes.nodes())
    {
        m_settings->m_cluster.m_nodes.push_back(node->getNodeSettings());
    }
}

void Cluster::registerConnectedNode(const SNode& node)
{
    if (!node->isConnected())
    {
        return;
    }

    try
    {
        unique_lock lock(m_mutex);

        m_connectedNodes.addNode(node, StoreNodeMode::InsertOnly);

        updateClusterInfo();

        logMessage(LogPriority::Info,
                   [&node]
                   {
                       return "Connected node '" + node->getName() + "'.";
                   });
    }
    catch (const Exception& e)
    {
        logMessage(LogPriority::Error,
                   [&node, e]
                   {
                       return format("Can't register connected node '{}': {}.", node->getName(), e.what());
                   });
    }
}

void Cluster::deregisterConnectedNode(const SNode& node)
{
    unique_lock lock(m_mutex);

    m_connectedNodes.setNodeToOffline(node);

    updateClusterInfo();
}

SNode Cluster::connectNode(const CServerNode& nodeSettings)
{
    const string nodeName = nodeSettings.m_node_name.asString().c_str();
    if (nodeName == m_server->getNodeName())
    {
        return nullptr;
    }

    const string peerVersion = nodeVersionOf(nodeSettings);
    if (!versionsCompatible(m_reportedVersion, peerVersion))
    {
        logMessage(LogPriority::Error, [&nodeName, &peerVersion, this]
                   {
                       return format("Refusing cluster link to node '{}' (XMQ {}): this node runs XMQ {}; "
                                     "cluster links require {}.",
                                     nodeName, peerVersion.empty() ? string("unknown") : peerVersion,
                                     m_reportedVersion, compatibilityWindowDescription());
                   });
        return nullptr;
    }

    // keepLinks() and an attach request can find the same peer unlinked at the same moment. Without
    // this lock both create a ServerNode and open the same client ids to that peer, and the second
    // connection takes the first one over before the attach response reaches the joining node.
    const scoped_lock connectLock(m_connectMutex);

    auto node = findClusterNode(nodeName);
    if (!node)
    {
        node = make_shared<ServerNode>(m_server, nodeSettings, m_clusterTopics);
    }

    if (node->isConnected())
    {
        return node;
    }

    ReasonCode rc;
    try
    {
        rc = node->connect();
    }
    catch (const Exception& e)
    {
        // A record that is not encrypted, or a node there is nothing to verify against. Neither
        // is cured by retrying, and neither should take the discovery of the other nodes with it.
        logMessage(LogPriority::Error, [&node, &e]
                   {
                       return "Couldn't connect to node '" + node->getName() + "': " + e.what() + ".";
                   });
        return nullptr;
    }

    if (rc == ReasonCode::Success)
    {
        registerConnectedNode(node);
        // The link's receive thread can be inside this callback while the server is being
        // destroyed: disconnect() clears the handler for what comes next, but not for a message
        // already being dispatched. A weak reference lets that callback either keep the cluster
        // alive for its duration or see that it is gone - without it, the callback reached a
        // destroyed Server and locked its logging mutex, which libc++ reports as "mutex lock
        // failed: Invalid argument" on FreeBSD.
        const auto weakCluster = weak_from_this();
        node->onMessage([weakCluster, node](const SPublishMessage& message)
                        {
                            const auto cluster = weakCluster.lock();
                            if (!cluster)
                            {
                                return;
                            }
                            // Counted for as long as this message is being dispatched: stop() waits
                            // for the count to fall before the server it reaches into is destroyed.
                            struct ActiveGuard
                            {
                                Cluster& cluster;
                                explicit ActiveGuard(Cluster& cluster)
                                    : cluster(cluster)
                                {
                                    ++cluster.m_activeLinkCallbacks;
                                }
                                ~ActiveGuard() { --cluster.m_activeLinkCallbacks; }
                            } guard {*cluster};
                            cluster->acceptClusterMessage(message, node->getName());
                        });
        publishSubscriptionSnapshot(node);

        return node;
    }

    logMessage(LogPriority::Warning, [&node, rc]
               {
                   return "Couldn't connect to node '" + node->getName() + "': " + toString(rc) + ".";
               });

    return nullptr;
}

void Cluster::disconnectNode(const SNode& node)
{
    node->disconnect();
    deregisterConnectedNode(node);
    {
        const scoped_lock lock(m_subscriptionMutex);
        m_nodeSubscriptions.erase(node->getName());
    }
    {
        // Nothing can be sent there any more.
        const scoped_lock lock(m_movedMutex);
        erase_if(m_movedSessions, [&node](const auto& moved) { return moved.second.m_nodeName == node->getName(); });
        m_hasMovedSessions.store(!m_movedSessions.empty(), memory_order_release);
    }
    logMessage(LogPriority::Info, [&node]
               {
                   return "Disconnected node '" + node->getName() + "'.";
               });

    // What the node's links took from a shared subscription and never acknowledged goes to the
    // members that are left, now: a connection to a process that is gone can stay half-open for
    // minutes, and until it fails those deliveries reach nobody - nor does anything else re-offer
    // them, because only closeSession() collects them. Taking them from the queue rather than
    // closing the session keeps the link's ordinary traffic where it is: a node that is only
    // momentarily detached must still get what its queue owes it when it comes back.
    const auto linkBase = "node_" + node->getName() + "_" + string(m_server->getNodeName());
    const auto links = node->linkCount();
    for (size_t index = 0; index < links; ++index)
    {
        const auto session = m_server->getClientSession(index == 0 ? linkBase : linkBase + "#" + to_string(index));
        if (!session)
        {
            continue;
        }
        session->detachFromSharedSubscriptions();
        const auto messages = session->takeUnacknowledgedShared();
        if (messages.empty())
        {
            continue;
        }
        logMessage(LogPriority::Info, [&messages, &node]
                   {
                       return format("Node '{}' was disconnected: {} shared message(s) it took go to the members left.",
                                     node->getName(), messages.size());
                   });
        if (m_server->isStopping())
        {
            // This node is on its way down too: its own members are going with it, and offering to
            // them only comes back here. Whatever link is still up is the way out.
            m_server->getSubscriptionManager()->handOffSharedToOtherNodes(messages);
        }
        else
        {
            m_server->getSubscriptionManager()->reassignSharedToMembers(messages);
        }
    }
}

void Cluster::logMessage(const LogPriority logPriority, const Logger::OutputString& output) const
{
    m_server->logMessage(LogSubject::ClusterEvents, logPriority, output);
}

void Cluster::mqttConnectAllNodes()
{
    for (const auto& nodeSettings: m_settings->m_cluster.m_nodes)
    {
        try
        {
            (void) connectNode(nodeSettings);
        }
        catch (const Exception& e)
        {
            logMessage(LogPriority::Error,
                       [&nodeSettings, &e]
                       {
                           stringstream str;
                           str << "Couldn't connect to node '" << nodeSettings.m_node_name.asString()
                               << "' at " << nodeSettings.m_host_port.asString() << ": " << e.what() << ".";
                           return str.str();
                       });
        }
    }
}

void Cluster::notifyAllNodes(const Command clusterCommand, const string& content) const
{
    scoped_lock lock(m_mutex);
    for (const auto& node: m_connectedNodes.nodes())
    {
        if (!node->isConnected())
        {
            continue;
        }
        if (node->getName() == m_server->getNodeName())
        {
            continue;
        }

        using enum Command;
        switch (clusterCommand)
        {
            case DetachNodeRequest:
                node->publish(make_shared<mqtt::PublishMessage>(m_clusterTopics.getTopic(DetachNodeRequest), string_view(m_server->getNodeName())));
                break;
            case DisconnectClient:
                node->publish(make_shared<mqtt::PublishMessage>(m_clusterTopics.getTopic(DisconnectClient), string_view(content)));
                break;
            case AccountsChanged:
                node->publish(make_shared<mqtt::PublishMessage>(m_clusterTopics.getTopic(AccountsChanged), string_view(content)));
                break;
            case PskKeysChanged:
                node->publish(make_shared<mqtt::PublishMessage>(m_clusterTopics.getTopic(PskKeysChanged), string_view(content)));
                break;
            case BehaviourPoliciesChanged:
                node->publish(make_shared<mqtt::PublishMessage>(m_clusterTopics.getTopic(BehaviourPoliciesChanged), string_view(content)));
                break;
            case TransformationPoliciesChanged:
                node->publish(make_shared<mqtt::PublishMessage>(m_clusterTopics.getTopic(TransformationPoliciesChanged), string_view(content)));
                break;
            default:
                break;
        }
    }
}

void Cluster::notifyAccountsChanged() const
{
    notifyAllNodes(Command::AccountsChanged);
}

void Cluster::notifyPskKeysChanged(const string& cursor) const
{
    // The cursor, not the keys: every node reads the shared table itself, so what travels here is
    // which change to look for. A node already at that stamp does nothing.
    notifyAllNodes(Command::PskKeysChanged, cursor);
}

void Cluster::notifyBehaviourPoliciesChanged() const
{
    // No payload: every node reads the shared store itself, so the message is only the
    // invitation to look.
    notifyAllNodes(Command::BehaviourPoliciesChanged);
}

void Cluster::notifyTransformationPoliciesChanged() const
{
    notifyAllNodes(Command::TransformationPoliciesChanged);
}

void Cluster::notifyUserChanged(const char action, const int64_t id, const string& username, const string& timestamp) const
{
    xdoc::Document document;
    document.root()->set("action", string(1, action));
    document.root()->set("id", to_string(id));
    document.root()->set("username", username);
    document.root()->set("timestamp", timestamp);
    Buffer payload;
    document.exportTo(xdoc::DataFormat::JSON, payload, false);
    notifyAllNodes(Command::AccountsChanged,
                   string(reinterpret_cast<const char*>(payload.data()), payload.size()));
}

void Cluster::onAttachNodeRequest(const SPublishMessage& message)
{
    if (!m_settings->m_cluster.m_enabled.isNull() && !m_settings->m_cluster.m_enabled.asBool())
    {
        throw Exception("This node is Standalone. Start or join the cluster before attaching.");
    }
    auto attachNodeRequest = deserializeMessage<CCluster>(message);

    const string peerName = attachNodeRequest.m_this_node.m_node_name.asString().c_str();
    const string peerVersion = nodeVersionOf(attachNodeRequest.m_this_node);
    if (!versionsCompatible(m_reportedVersion, peerVersion))
    {
        logMessage(LogPriority::Error, [&peerName, &peerVersion, this]
                   {
                       return format("Refusing cluster link from node '{}' (XMQ {}): this node runs XMQ {}; "
                                     "cluster links require {}.",
                                     peerName, peerVersion.empty() ? string("unknown") : peerVersion,
                                     m_reportedVersion, compatibilityWindowDescription());
                   });
        return;
    }

    const auto redisStorage = m_server->getRedisStorage();
    if (!redisStorage)
    {
        throw Exception("Cluster nodes must use the same Redis storage and cluster identity.");
    }
    const auto lane = redisStorage->dedicatedLane();
    if (attachNodeRequest.m_storage_id.asString() != redisStorage->storageIdentity(lane) ||
        attachNodeRequest.m_cluster_id.asString() != redisStorage->storageIdentity(lane, true))
    {
        throw Exception("Cluster nodes must use the same Redis storage and cluster identity.");
    }

    if (!attachNodeRequest.m_database_uri.isNull() && attachNodeRequest.m_database_uri.asString() != m_settings->m_authentication.m_database_uri.asString())
    {
        throw Exception("Cluster nodes must share one accounts database.");
    }

    // This node is in a cluster from now on, as its first member if it was alone. The joining node
    // has admitted itself through the storage before asking - unless this request forms the
    // cluster - and one that is not a member, refused there, gets no link back.
    const bool forming = m_coordinatorView.load() == nullptr;
    startCoordinator();
    const string joiningNode = attachNodeRequest.m_this_node.m_node_name.asString().c_str();
    if (!forming && !coordinatorForCluster().isMember(joiningNode))
    {
        logMessage(LogPriority::Error, [&joiningNode]
                   {
                       return format("Node [{}] asked to join, but is not a member of the cluster.", joiningNode);
                   });
        return;
    }

    CCluster existingCluster;
    existingCluster.m_this_node.m_node_name = m_server->getNodeName();

    // Add all connected cluster nodes to the response object:
    for (const auto& node: m_connectedNodes.nodes())
    {
        existingCluster.m_nodes.push_back(node->getNodeSettings());
    }

    // Add the current node to the response object:
    existingCluster.m_nodes.push_back(m_thisNode->getNodeSettings());

    // Connect the joining node to this node cluster:
    if (const auto connectedNode = connectNode(attachNodeRequest.m_this_node))
    {
        connectedNode->publish(Command::AttachNodeResponse, existingCluster);
        connectedNode->setState(ServerNodeState::ConnectedToCluster);
        m_connectedNodes.addNode(connectedNode, StoreNodeMode::InsertOnly);
    }

    logMessage(LogPriority::Info, [&attachNodeRequest]
               {
                   return format("Attached to cluster node [{}].", attachNodeRequest.m_this_node.m_node_name.asString().c_str());
               });

    m_thisNode->setState(ServerNodeState::ConnectedToCluster);
    m_connectedNodes.storeNodeRecord(m_thisNode);

    // A node that was away missed every invitation while it was gone. This is where it catches up:
    // the read is a delta from the cursor it stopped at, so joining costs the changes rather than
    // the table.
    m_server->pskKeysChanged();
}

void Cluster::onAttachNodeResponse(const SPublishMessage& message)
{
    if (!m_settings->m_cluster.m_enabled.isNull() && !m_settings->m_cluster.m_enabled.asBool())
    {
        throw Exception("This node has not been admitted to the cluster.");
    }
    auto clusterSettings = deserializeMessage<CCluster>(message);

    // Admitted by the node it joined through, so this only starts taking part.
    startCoordinator();

    CCluster attachNodeRequest;
    attachNodeRequest.m_this_node = m_settings->m_cluster.m_this_node;
    attachNodeRequest.m_nodes.push_back(attachNodeRequest.m_this_node);

    for (const auto& nodeSettings: clusterSettings.m_nodes)
    {
        const auto connectedNode = connectNode(nodeSettings);
        if (!connectedNode)
        {
            // This node itself, or one the answering node still lists but that is down: the
            // members link to it when it starts again.
            continue;
        }

        // Don't send the join request to the server that sent the join response:
        if (clusterSettings.m_this_node.m_node_name.asString() != nodeSettings.m_node_name.asString())
        {
            connectedNode->publish(Command::AttachNodeResponse, attachNodeRequest);
        }

        m_connectedNodes.addNode(connectedNode, StoreNodeMode::InsertOnly);
    }

    m_thisNode->setState(ServerNodeState::ConnectedToCluster);
    m_connectedNodes.storeNodeRecord(m_thisNode);

    logMessage(LogPriority::Info, [&clusterSettings]
               {
                   return format("Attached to cluster node [{}].", clusterSettings.m_this_node.m_node_name.asString().c_str());
               });
}

void Cluster::onDetachNodeRequest(const SPublishMessage& message)
{
    const string nodeName(message->payload());
    const auto   node = findClusterNode(nodeName);
    if (node == nullptr)
    {
        return;
    }
    const auto detachMessage = make_shared<mqtt::PublishMessage>(m_clusterTopics.getTopic(Command::DetachNodeResponse), string_view(m_server->getNodeName()));
    node->publish(detachMessage);
    node->flush();
    disconnectNode(node);
}

void Cluster::onDetachNodeResponse(const SPublishMessage& message)
{
    const string nodeName(message->payload());
    const auto   node = findClusterNode(nodeName);
    if (node == nullptr)
    {
        return;
    }
    disconnectNode(node);
}

void Cluster::onDisconnectClientRequest(const SPublishMessage& message, const string& sender) const
{
    if (sender != m_server->getNodeName() && sender != "internal")
    {
        logMessage(LogPriority::Debug, [&message]
                   {
                       return format("Process disconnect {}.", message->toString());
                   });

        m_server->closeSession(string(message->payload()));
    }
}

void Cluster::acceptForwardedPublish(const SPublishMessage& publishMessage, const string& sender)
{
    // Bridged message
    publishMessage->setSender(sender);
    publishMessage->setSourceNode(sender);
    publishMessage->setFromCluster();

    // The shared subscriptions the sending node assigned to this one. Taken off the message:
    // they are for this node, not for the clients it delivers to.
    if (const auto& properties = publishMessage->getProperties())
    {
        vector<string> shares;
        vector<string> sessions;
        properties->forEachUserProperty(
            [&shares, &sessions](const string_view name, const string_view value)
            {
                if (name == PublishMessage::ClusterShareProperty)
                {
                    shares.emplace_back(value);
                }
                else if (name == PublishMessage::ClusterSessionProperty)
                {
                    sessions.emplace_back(value);
                }
            });
        if (!shares.empty())
        {
            properties->removeUserProperty(PublishMessage::ClusterShareProperty);
            publishMessage->setClusterShares(std::move(shares));
        }
        if (!sessions.empty())
        {
            properties->removeUserProperty(PublishMessage::ClusterSessionProperty);
            publishMessage->setClusterSessions(std::move(sessions));
        }
    }
    ++m_forwardedMessagesReceived;
    if (auto* statistics = m_server->systemStatistics())
    {
        statistics->increment(SystemStatistics::SysTopicKind::BrokerClusterMessagesReceived);
    }
    m_server->publishMessage(publishMessage);
}

void Cluster::acceptClusterMessage(const SPublishMessage& publishMessage, const string& sender)
{
    if (publishMessage->destination()->isCluster())
    {
        // Cluster message
        processClusterMessage(publishMessage, sender);
    }
    else
    {
        acceptForwardedPublish(publishMessage, sender);
    }
}

void Cluster::processEnvelope(const SPublishMessage& message, const string& sender)
{
    try
    {
        ClusterEnvelopeReader reader(message->payload());
        ClusterEnvelopeEntry  entry;
        vector<pair<bool, string>> pendingChanges;
        bool subscriptionTouched = false;

        const auto flushChanges = [&]
        {
            if (!pendingChanges.empty())
            {
                applyNodeSubscriptions(sender, pendingChanges);
                pendingChanges.clear();
            }
        };

        while (reader.next(entry))
        {
            switch (entry.m_operation)
            {
                case EnvelopeOperation::Publish:
                {
                    const auto& publish = entry.m_publish;
                    const auto* topic = m_server->getTopic(publish.m_topicName);
                    auto        forwarded = make_shared<mqtt::PublishMessage>(topic, publish.m_payload);
                    forwarded->setQos(publish.m_qos);
                    forwarded->setRetain(publish.m_retain);
                    if (!publish.m_properties.empty())
                    {
                        auto properties = make_shared<MessageProperties>();
                        properties->read(reinterpret_cast<const uint8_t*>(publish.m_properties.data()), publish.m_properties.size());
                        forwarded->setProperties(properties);
                    }
                    acceptForwardedPublish(forwarded, sender);
                    break;
                }
                case EnvelopeOperation::Subscribe:
                case EnvelopeOperation::Unsubscribe:
                {
                    const auto subscribed = entry.m_operation == EnvelopeOperation::Subscribe;
                    string     filter(entry.m_filter);
                    bool       changed = false;
                    {
                        const scoped_lock lock(m_subscriptionMutex);
                        auto&             filters = m_nodeSubscriptions[sender];
                        if (subscribed)
                        {
                            changed = filters.emplace(filter).second;
                        }
                        else
                        {
                            changed = filters.erase(filter) != 0;
                        }
                    }
                    if (changed)
                    {
                        pendingChanges.emplace_back(subscribed, std::move(filter));
                        subscriptionTouched = true;
                    }
                    break;
                }
                case EnvelopeOperation::SubscriptionSnapshot:
                {
                    flushChanges();
                    ClusterFilterSet old;
                    {
                        const scoped_lock lock(m_subscriptionMutex);
                        m_nodeSubscriptions[sender].swap(old);
                    }
                    vector<pair<bool, string>> removals;
                    for (const auto& filter: old)
                    {
                        if (filter.starts_with("$share/") || filter.find_first_of("+#") != string::npos)
                        {
                            removals.emplace_back(false, filter);
                        }
                    }
                    applyNodeSubscriptions(sender, removals);
                    subscriptionTouched = true;
                    break;
                }
            }
        }

        flushChanges();
        if (subscriptionTouched)
        {
            forgetCoveredMoves(sender);
        }
    }
    catch (const Exception& e)
    {
        logMessage(LogPriority::Warning, [&sender, &e]
                   {
                       return format("Can't read cluster envelope from node '{}': {}.", sender, e.what());
                   });
    }
}

void Cluster::applyNodeSubscriptions(const string& sender, const vector<pair<bool, string>>& changes)
{
    const auto base = "node_" + sender + "_" + m_server->getNodeName();
    const auto first = m_server->getClientSession(base);
    if (!first || changes.empty())
    {
        return;
    }

    size_t count = first->clusterLinkCount();
    if (count == 0)
    {
        count = 1;
    }
    vector<SClientSession> sessions(count);
    sessions[0] = first;
    for (size_t link = 1; link < count; ++link)
    {
        sessions[link] = m_server->getClientSession(base + "#" + to_string(link));
    }

    for (const auto& [subscribed, filter]: changes)
    {
        // Exact non-shared filters are routed through m_nodeSubscriptions directly (see
        // matchExactSubscriptions): installing them in the subscription tree on every node was
        // the expensive part of subscription setup and snapshot replay at cluster scale.
        if (!filter.starts_with("$share/") && filter.find_first_of("+#") == string::npos)
        {
            continue;
        }
        try
        {
            vector<size_t> links;
            if (filter.starts_with("$share/"))
            {
                links.push_back(0);
            }
            else if (filter.find_first_of("+#") != string::npos)
            {
                links.reserve(count);
                for (size_t link = 0; link < count; ++link)
                {
                    links.push_back(link);
                }
            }

            const auto* topic = m_server->getTopic(filter);
            if (!topic)
            {
                continue;
            }
            if (subscribed)
            {
                const Destination destination(topic, SubscriptionOptions(Qos::Qos1, SubscribeRetainHandling::DoNotRetain, true));
                for (const auto link: links)
                {
                    if (sessions[link])
                    {
                        m_server->subscribeClient(sessions[link], destination);
                    }
                }
            }
            else
            {
                const Destination destination(topic);
                for (const auto link: links)
                {
                    if (sessions[link])
                    {
                        m_server->unsubscribeClient(sessions[link].get(), destination);
                    }
                }
            }
        }
        catch (const Exception& e)
        {
            logMessage(LogPriority::Warning, [&filter, &sender, subscribed, &e]
                       {
                           return format("Can't {} '{}' for node '{}': {}.", subscribed ? "subscribe" : "unsubscribe", filter, sender, e.what());
                       });
        }
    }
}

void Cluster::matchExactSubscriptions(const string_view topicName, const PublishMessage& message, mqtt::SubscriptionIds& deliverToSessions) const
{
    // A message that came from another node is delivered locally only: sending it back out over a
    // cluster link would loop it through the cluster (the same rule the subscription tree uses).
    if (!message.getSourceNode().empty() || message.destination()->isSystem() || message.destination()->isCluster())
    {
        return;
    }

    const auto upgradeOutgoingQos = m_server->getSettings()->m_server_limits.m_upgrade_outgoing_qos.asBool();
    const auto qos = !upgradeOutgoingQos && Qos::Qos1 > message.getQos() ? message.getQos() : Qos::Qos1;
    const auto options = SubscriptionOptions(Qos::Qos1, SubscribeRetainHandling::DoNotRetain, true);

    const shared_lock lock(m_subscriptionMutex);
    for (const auto& [nodeName, filters]: m_nodeSubscriptions)
    {
        if (nodeName == m_server->getNodeName() || !filters.contains(topicName))
        {
            continue;
        }
        if (const auto link = linkFrom(nodeName, topicName))
        {
            deliverToSessions.add(link, qos, 0, options);
        }
    }
}

void Cluster::updateLocalSubscription(const string_view topicFilter, const bool subscribed)
{
    // A node with no Redis storage cannot be part of a cluster: there is no shared registry, no
    // peer, and nothing that could ever join later. Keeping every local filter in memory here
    // only doubles the subscription footprint of a standalone broker.
    if (!m_server->getRedisStorage())
    {
        return;
    }
    {
        const scoped_lock lock(m_subscriptionMutex);
        if (subscribed)
        {
            m_localSubscriptions.emplace(topicFilter);
        }
        else
        {
            m_localSubscriptions.erase(string(topicFilter));
        }

        // With no other node there is nobody to tell; a node that joins later is sent the whole set.
        if (!m_connectedNodes.anyNodes() || m_stopSubscriptionSender)
        {
            return;
        }

        // Only the change, and not from here: this runs in a client's SUBSCRIBE or session expiry,
        // which must not wait for the network - nor send the node's whole filter set every time,
        // which for N subscriptions is N snapshots of up to N filters each.
        m_pendingSubscriptionChanges.push_back({subscribed, string(topicFilter)});
    }
    m_subscriptionWorkAdded.notify_one();
}

void Cluster::forwardPublish(const std::shared_ptr<ClientSession>& linkSession, const SPublishMessage& message, const Qos qos, const bool retain)
{
    if (!linkSession || !message)
    {
        return;
    }

    constexpr size_t maxPendingPerLink = 32768;
    {
        const scoped_lock lock(m_batchMutex);
        if (m_stopBatchSender || m_stopping)
        {
            return;
        }
        if (!linkSession->isConnected())
        {
            return;
        }
        auto& batch = m_batchQueues[linkSession.get()];
        if (!batch.m_session)
        {
            batch.m_session = linkSession;
        }
        if (batch.m_items.size() >= maxPendingPerLink)
        {
            if (auto* statistics = m_server->systemStatistics())
            {
                statistics->registerPublishDropped();
            }
            return;
        }
        batch.m_items.push_back({message, qos, retain});
    }
    m_batchWorkAdded.notify_one();
}

void Cluster::sendBatches()
{
    while (true)
    {
        vector<pair<shared_ptr<ClientSession>, deque<OutgoingPublish>>> ready;
        {
            unique_lock lock(m_batchMutex);
            m_batchWorkAdded.wait(lock, [this]
            {
                if (m_stopBatchSender)
                {
                    return true;
                }
                for (const auto& [session, batch]: m_batchQueues)
                {
                    if (!batch.m_items.empty())
                    {
                        return true;
                    }
                }
                return false;
            });
            if (m_stopBatchSender)
            {
                break;
            }

            for (auto iterator = m_batchQueues.begin(); iterator != m_batchQueues.end();)
            {
                auto& batch = iterator->second;
                if (!batch.m_session || !batch.m_session->isConnected())
                {
                    // A link that went away loses what it had not sent, as its MQTT session does.
                    iterator = m_batchQueues.erase(iterator);
                    continue;
                }
                if (!batch.m_items.empty())
                {
                    deque<OutgoingPublish> items;
                    items.swap(batch.m_items);
                    ready.emplace_back(batch.m_session, std::move(items));
                }
                ++iterator;
            }
        }

        for (auto& [session, items]: ready)
        {
            try
            {
                sendPublishBatch(session, items);
            }
            catch (const Exception& e)
            {
                logMessage(LogPriority::Warning, [&session, &e]
                           {
                               return format("Can't send batch to link '{}': {}.", session ? session->getClientId() : "unknown", e.what());
                           });
            }
        }
    }
}

void Cluster::sendPublishBatch(const std::shared_ptr<ClientSession>& session, deque<OutgoingPublish>& items)
{
    if (!session || !session->isConnected())
    {
        return;
    }

    const auto nextSequence = [this]
    {
        return m_envelopeSequence.fetch_add(1, memory_order_relaxed) + 1;
    };

    ClusterEnvelopeWriter writer;
    writer.reset(nextSequence());

    const auto flush = [&]() -> bool
    {
        if (writer.empty())
        {
            return true;
        }
        auto payload = writer.takePayload();
        writer.reset(nextSequence());
        if (!session->isConnected())
        {
            return false;
        }
        auto envelope = make_shared<mqtt::PublishMessage>(m_clusterTopics.getTopic(Command::Batch),
                                                          string_view(payload.c_str(), payload.bytes()));
        envelope->setQos(Qos::Qos1);
        session->postMessage(envelope, Qos::Qos1, {}, false);
        return true;
    };

    for (auto& item: items)
    {
        if (!writer.canAppendPublish(*item.m_message))
        {
            if (!flush())
            {
                return;
            }
        }
        writer.appendPublish(*item.m_message, item.m_qos, item.m_retain);
    }
    flush();
}

void Cluster::publishRetained(const string& topicName, const RetainedMessages::Record& record) const
{
    if (!m_connectedNodes.anyNodes())
    {
        return;
    }

    Buffer payload;
    RetainedMessages::encode(payload, topicName, record);

    const scoped_lock nodesLock(m_mutex);
    for (const auto& node: m_connectedNodes.nodes())
    {
        if (!node->isConnected() || node->getName() == m_server->getNodeName())
        {
            continue;
        }
        node->publish(retainedMessage(payload));
    }
}

SPublishMessage Cluster::retainedMessage(const Buffer& payload) const
{
    auto message = make_shared<mqtt::PublishMessage>(m_clusterTopics.getTopic(Command::RetainedUpdate),
                                                     string_view(payload.c_str(), payload.bytes()));
    message->setQos(Qos::Qos1);
    return message;
}

void Cluster::publishSubscriptionSnapshot(const SNode& node)
{
    {
        const scoped_lock lock(m_subscriptionMutex);
        if (m_stopSubscriptionSender)
        {
            return;
        }
        // A flapping link can reconnect many times before the sender thread drains its queue; one
        // snapshot per node is enough, the latest set is taken when it is actually sent.
        if (ranges::find(m_pendingSnapshots, node) == m_pendingSnapshots.end())
        {
            m_pendingSnapshots.push_back(node);
        }
    }
    m_subscriptionWorkAdded.notify_one();
}

void Cluster::sendSubscriptions()
{
    // How long a change waits for others to share its message. A burst of subscriptions - a client
    // reconnecting with thousands of them, or thousands of clients - then goes out as a few messages.
    constexpr auto gatherTime = 5ms;

    const auto nextSequence = [this]
    {
        return m_envelopeSequence.fetch_add(1, memory_order_relaxed) + 1;
    };

    while (true)
    {
        vector<SubscriptionChange> changes;
        vector<SNode>              snapshotNodes;
        ClusterFilterSet           snapshot;
        {
            unique_lock lock(m_subscriptionMutex);
            m_subscriptionWorkAdded.wait(lock, [this]
                                         {
                                             return m_stopSubscriptionSender || !m_pendingSubscriptionChanges.empty() ||
                                                    !m_pendingSnapshots.empty();
                                         });
            if (m_stopSubscriptionSender)
            {
                return;
            }
            lock.unlock();
            this_thread::sleep_for(gatherTime);
            lock.lock();

            changes.swap(m_pendingSubscriptionChanges);
            snapshotNodes.swap(m_pendingSnapshots);
            // Taken with the changes, so it already holds every one of them: a node sent this
            // snapshot and then the same changes ends where the set is.
            if (!snapshotNodes.empty())
            {
                snapshot = m_localSubscriptions;
            }
        }

        for (const auto& node: snapshotNodes)
        {
            if (!node->isConnected())
            {
                continue;
            }
            // A link that breaks between isConnected() and the write throws, and this thread has
            // no caller to catch it: an exception here used to end the whole process through
            // std::terminate while a node was being stopped or rejoined. One unreachable node
            // must not take the sender, or the snapshot to the other nodes, with it.
            try
            {
                ClusterEnvelopeWriter writer;
                writer.reset(nextSequence());
                auto flush = [&]() -> bool
                {
                    if (writer.empty())
                    {
                        return true;
                    }
                    auto payload = writer.takePayload();
                    writer.reset(nextSequence());
                    auto message = make_shared<mqtt::PublishMessage>(m_clusterTopics.getTopic(Command::Batch),
                                                                     string_view(payload.c_str(), payload.bytes()));
                    message->setQos(Qos::Qos1);
                    return node->publish(message) != 0;
                };

                writer.appendSnapshotMarker();
                bool ok = true;
                for (const auto& filter: snapshot)
                {
                    if (!writer.canAppendSubscription(filter))
                    {
                        if (!flush())
                        {
                            ok = false;
                            break;
                        }
                    }
                    writer.appendSubscribe(filter);
                }
                if (ok)
                {
                    flush();
                }
            }
            catch (const Exception& e)
            {
                logMessage(LogPriority::Error, [&e, &node]
                {
                    return format("Cluster subscription snapshot to node '{}' failed: {}.", node->getName(), e.what());
                });
            }
        }

        if (changes.empty())
        {
            continue;
        }

        vector<SNode> nodes;
        {
            const shared_lock lock(m_mutex);
            nodes = m_connectedNodes.nodes();
        }
        for (const auto& node: nodes)
        {
            if (!node->isConnected() || node->getName() == m_server->getNodeName())
            {
                continue;
            }
            // Same as the snapshot above: the link can break under the write, and an exception
            // escaping this thread ends the process instead of failing one update.
            try
            {
                ClusterEnvelopeWriter writer;
                writer.reset(nextSequence());
                auto flush = [&]() -> bool
                {
                    if (writer.empty())
                    {
                        return true;
                    }
                    auto payload = writer.takePayload();
                    writer.reset(nextSequence());
                    auto message = make_shared<mqtt::PublishMessage>(m_clusterTopics.getTopic(Command::Batch),
                                                                     string_view(payload.c_str(), payload.bytes()));
                    message->setQos(Qos::Qos1);
                    return node->publish(message) != 0;
                };

                bool ok = true;
                for (const auto& [subscribed, filter]: changes)
                {
                    if (!writer.canAppendSubscription(filter))
                    {
                        if (!flush())
                        {
                            ok = false;
                            break;
                        }
                    }
                    if (subscribed)
                    {
                        writer.appendSubscribe(filter);
                    }
                    else
                    {
                        writer.appendUnsubscribe(filter);
                    }
                }
                if (ok)
                {
                    flush();
                }
            }
            catch (const Exception& e)
            {
                logMessage(LogPriority::Error, [&e, &node]
                {
                    return format("Cluster subscription update to node '{}' failed: {}.", node->getName(), e.what());
                });
            }
        }
    }
}

namespace {

/// How long a moved session is sent on by name without the node it went to subscribing for it, and
/// how long a message waits for a session that is to arrive: a node that has not subscribed by then
/// has the session no more, and a CONNECT that has not completed by then has failed.
constexpr auto MovedSessionLifetime = 60s;
constexpr auto HeldMessageLifetime = 10s;

} // namespace

vector<pair<string, string>> Cluster::movedSessionsMatching(const string_view topicName)
{
    if (!m_hasMovedSessions.load(memory_order_acquire))
    {
        return {};
    }

    vector<pair<string, string>> matching;
    const scoped_lock            lock(m_movedMutex);
    if (m_movedSessions.empty())
    {
        return matching;
    }
    const auto now = chrono::steady_clock::now();
    erase_if(m_movedSessions, [now](const auto& moved) { return now - moved.second.m_movedAt > MovedSessionLifetime; });
    if (m_movedSessions.empty())
    {
        m_hasMovedSessions.store(false, memory_order_release);
    }
    for (const auto& [clientId, moved]: m_movedSessions)
    {
        if (ranges::any_of(moved.m_filters, [topicName](const string& filter) { return RetainedMessages::matches(filter, topicName); }))
        {
            matching.emplace_back(moved.m_nodeName, clientId);
        }
    }
    return matching;
}

bool Cluster::divertToMovedSession(const string& clientId, const SMessage& message)
{
    string nodeName;
    {
        const scoped_lock lock(m_movedMutex);
        if (const auto moved = m_movedSessions.find(clientId); moved != m_movedSessions.end())
        {
            nodeName = moved->second.m_nodeName;
        }
    }
    const auto published = dynamic_pointer_cast<mqtt::PublishMessage>(message);
    const auto link = nodeName.empty() || !published ? nullptr : linkFrom(nodeName, published->destination()->fullName());
    if (!link)
    {
        return false;
    }
    auto copy = make_shared<mqtt::PublishMessage>(*published);
    const auto& original = message->getProperties();
    auto        properties = original ? make_shared<MessageProperties>(dynamic_cast<const MessageProperties&>(*original))
                                      : make_shared<MessageProperties>();
    properties->setUserProperty(PublishMessage::ClusterSessionProperty, clientId);
    copy->setProperties(properties);
    link->postMessage(copy, Qos::Qos1, {}, false);
    return true;
}

shared_ptr<ISubscriptionClient> Cluster::linkFrom(const string& nodeName, const string_view topicName) const
{
    // The client ids a node connects to this one with; see ServerNode.
    const auto base = "node_" + nodeName + "_" + m_server->getNodeName();
    const auto first = m_server->getClientSession(base);
    if (!first || first->clusterLinkCount() <= 1)
    {
        return first;
    }
    const auto index = clusterLinkOf(topicName, first->clusterLinkCount());
    return index == 0 ? first : m_server->getClientSession(base + "#" + to_string(index));
}

bool Cluster::holdForSession(const string& clientId, const SPublishMessage& message)
{
    const scoped_lock lock(m_movedMutex);
    const auto        now = chrono::steady_clock::now();
    // Named for as long as the node it left sends on by name, and some.
    erase_if(m_arrivedSessions, [now](const auto& arrived) { return now - arrived.second > 2 * MovedSessionLifetime; });
    if (m_arrivedSessions.contains(clientId))
    {
        return false;
    }
    erase_if(m_heldMessages, [now](auto& held)
             {
                 erase_if(held.second, [now](const HeldMessage& message) { return now - message.m_heldAt > HeldMessageLifetime; });
                 return held.second.empty();
             });
    m_heldMessages[clientId].push_back({message, now});
    return true;
}

void Cluster::sessionArrived(const string& clientId, const shared_ptr<ISubscriptionClient>& session)
{
    vector<HeldMessage> held;
    {
        // Marked arrived with what was held taken, under one lock: a message named for it from now
        // on goes to it directly, and none falls between.
        const scoped_lock lock(m_movedMutex);
        m_arrivedSessions[clientId] = chrono::steady_clock::now();
        if (const auto found = m_heldMessages.find(clientId); found != m_heldMessages.end())
        {
            held = std::move(found->second);
            m_heldMessages.erase(found);
        }
    }
    for (const auto& message: held)
    {
        session->postMessage(message.m_message, message.m_message->getQos(), {}, false);
    }
}

void Cluster::forgetCoveredMoves(const string& nodeName)
{
    // The common case: no session has moved, so there is nothing to look for. Copying the
    // advertised filter set on every subscription batch was O(cluster topics) per batch and held
    // m_subscriptionMutex while copying, starving every subscription update as the set grew.
    if (!m_hasMovedSessions.load(memory_order_acquire))
    {
        return;
    }
    {
        const scoped_lock lock(m_movedMutex);
        if (m_movedSessions.empty())
        {
            m_hasMovedSessions.store(false, memory_order_release);
            return;
        }
    }
    ClusterFilterSet advertised;
    {
        const shared_lock lock(m_subscriptionMutex);
        if (const auto found = m_nodeSubscriptions.find(nodeName); found != m_nodeSubscriptions.end())
        {
            advertised = found->second;
        }
    }
    // Subscribed for there now: what matches goes there as anything does, and the session is
    // matched by its own subscriptions.
    const scoped_lock lock(m_movedMutex);
    erase_if(m_movedSessions, [&nodeName, &advertised](const auto& moved)
             {
                 return moved.second.m_nodeName == nodeName &&
                        ranges::all_of(moved.second.m_filters, [&advertised](const string& filter) { return advertised.contains(filter); });
             });
    m_hasMovedSessions.store(!m_movedSessions.empty(), memory_order_release);
}

set<string> Cluster::getNodeSubscriptions(const string_view nodeName) const
{
    const shared_lock lock(m_subscriptionMutex);
    const auto        convert = [](const ClusterFilterSet& filters)
    {
        return set<string>(filters.begin(), filters.end());
    };
    if (nodeName == m_server->getNodeName())
    {
        return convert(m_localSubscriptions);
    }
    if (const auto it = m_nodeSubscriptions.find(string(nodeName));
        it != m_nodeSubscriptions.end())
    {
        return convert(it->second);
    }
    return {};
}

Strings Cluster::getClusterNodesNames() const
{
    const scoped_lock lock(m_mutex);
    Strings           nodeNames;
    for (const auto& node: m_connectedNodes.nodes())
    {
        nodeNames.push_back(node->getName());
    }
    return nodeNames;
}

Server* Cluster::getServer() const
{
    return m_server;
}

void Cluster::processClusterMessage(const SPublishMessage& message, const string& sender)
{
    using enum Command;
    switch (m_clusterTopics.getCommand(message->destination()))
    {
        case AttachNodeRequest:
        case AttachNode:
            onAttachNodeRequest(message);
            break;
        case AttachNodeResponse:
            m_attachResponseReceived = true;
            onAttachNodeResponse(message);
            break;
        case DetachNodeRequest:
            onDetachNodeRequest(message);
            break;
        case DetachNodeResponse:
            onDetachNodeResponse(message);
            break;
        case DisconnectClient:
            onDisconnectClientRequest(message, sender);
            break;
        case ClientCommand:
            onClientControlRequest(message, sender);
            break;
        case ClientCommandReply:
            onClientControlReply(message);
            break;
        case MaintenanceRequest:
            onMaintenanceRequest(message, sender);
            break;
        case MaintenanceResponse:
            onMaintenanceResponse(message);
            break;
        case ReleaseSession:
        {
            // "<client id>\n<asking node's GUID>". Let go of off this thread: it waits for Redis.
            const string_view payload = message->payload();
            if (const auto separator = payload.find('\n'); separator != string_view::npos)
            {
                {
                    const scoped_lock lock(m_releaseMutex);
                    m_releaseRequests.emplace_back(string(payload.substr(0, separator)), string(payload.substr(separator + 1)));
                }
                m_releaseAdded.notify_one();
            }
            break;
        }
        case SubscriptionSnapshot:
        {
            ClusterFilterSet filters;
            string_view      payload = message->payload();
            while (!payload.empty())
            {
                const auto separator = payload.find('\n');
                const auto filter = payload.substr(0, separator);
                if (!filter.empty())
                {
                    filters.emplace(filter);
                }
                if (separator == string_view::npos)
                {
                    break;
                }
                payload.remove_prefix(separator + 1);
            }
            {
                const scoped_lock lock(m_subscriptionMutex);
                m_nodeSubscriptions[sender] = std::move(filters);
            }
            forgetCoveredMoves(sender);
            break;
        }
        case SubscriptionUpdate:
        {
            // "+filter" or "-filter" per line, in the order the sending node made them.
            {
                const scoped_lock lock(m_subscriptionMutex);
                auto&             filters = m_nodeSubscriptions[sender];
                string_view       payload = message->payload();
                while (!payload.empty())
                {
                    const auto separator = payload.find('\n');
                    const auto line = payload.substr(0, separator);
                    if (line.size() > 1 && line[0] == '+')
                    {
                        filters.emplace(string(line.substr(1)));
                    }
                    else if (line.size() > 1 && line[0] == '-')
                    {
                        filters.erase(string(line.substr(1)));
                    }
                    if (separator == string_view::npos)
                    {
                        break;
                    }
                    payload.remove_prefix(separator + 1);
                }
            }
            forgetCoveredMoves(sender);
            break;
        }
        case Batch:
            processEnvelope(message, sender);
            break;
        case RetainedUpdate:
            if (!RetainedMessages::decode(message->payload(),
                                          [this](const string& topicName, const RetainedMessages::Record& record)
                                          {
                                              if (auto* retainedSync = m_retainedSyncView.load())
                                              {
                                                  retainedSync->receive(topicName, record);
                                              }
                                          }))
            {
                logMessage(LogPriority::Error, [&sender]
                           {
                               return format("Damaged retained messages from node '{}'.", sender);
                           });
            }
            break;
        case PskKeysChanged:
            // The keys themselves never travel: each node reads the shared table, so a message is
            // an invitation to look rather than the change. A reload that finds nothing different
            // leaves the TLS contexts alone, which is why this is safe to repeat.
            m_server->pskKeysChanged();
            break;
        case BehaviourPoliciesChanged:
            // The policies themselves never travel either: each node reads the shared store, so a
            // message is an invitation to look.
            m_server->reloadBehaviourPolicies();
            break;
        case TransformationPoliciesChanged:
            m_server->reloadTransformationPolicies();
            break;
        case AccountsChanged:
            // An empty message covers group or anonymous-access changes. A user event carries
            // its identity and refreshes only that indexed row from the shared SQL database.
            if (!message->payload().empty())
            {
                xdoc::Document document;
                document.load(string(message->payload()));
                const auto root = document.root();
                const auto action = root->getString("action");
                const auto id = stoll(root->getString("id").c_str());
                const auto timestamp = root->getString("timestamp");
                const auto username = root->getString("username");
                if ((action == "A" || action == "U" || action == "D") && id >= 0 && !username.empty() && !timestamp.empty())
                {
                    m_settings->userManager().refreshUser(username);
                }
            }
            m_server->accountsChanged();
            break;
        case Unknown:
            logMessage(LogPriority::Error, [&message]
                       {
                           return format("Unknown cluster command: {}.", message->toString());
                       });
            break;
        case NodeDetached:
            logMessage(LogPriority::Debug, [&message]
                       {
                           return format("Node detached: {}.", message->toString());
                       });
            break;
    }
}

size_t Cluster::getNodeCountUnlocked(const ServerNodes& nodes, const string& nodeNameFilter) const
{
    if (nodeNameFilter.empty())
    {
        return m_connectedNodes.size();
    }

    const RegularExpression matchNodeNames(nodeNameFilter);

    size_t count = 0;

    for (const auto& node: nodes.nodes())
    {
        if (matchNodeNames.matches(node->getName()))
        {
            ++count;
        }
    }

    return count;
}

void Cluster::answerHello(const shared_ptr<PublishMessage>& message) const
{
    std::string_view responseTopic;
    const auto properties = message->getProperties();
    if (!properties || !properties->getProperty(Property::ResponseTopic, responseTopic) || responseTopic.empty())
    {
        return;
    }

    // Remote node actions verify the target's GUID, version and shared accounts database.
    xdoc::Document document;
    document.root()->set("node_id", m_nodeId);
    document.root()->set("name", m_server->getNodeName());
    document.root()->set("xmq_version", String(m_reportedVersion));
    document.root()->set("database_uri", m_settings->userDatabaseUri());
    document.root()->set("node_actions", true);
    Buffer payload;
    document.exportTo(xdoc::DataFormat::JSON, payload, false);
    auto answer = make_shared<mqtt::PublishMessage>(m_server->getTopic(responseTopic), String(payload));
    answer->setQos(Qos::Qos1);
    m_server->publishMessage(answer);
}

void Cluster::acceptSharedJoin(const shared_ptr<PublishMessage>& message)
{
    string_view responseTopic;
    const auto properties = message->getProperties();
    if (!properties || !properties->getProperty(Property::ResponseTopic, responseTopic) || responseTopic.empty())
    {
        return;
    }
    String error;
    bool joining = false;
    try
    {
        xdoc::Document request;
        request.load(string(message->payload()));
        const auto root = request.root();
        const auto requestedVersion = root->findFirst("xmq_version") ? root->getString("xmq_version") : String();
        if (root->getString("node_id") != m_nodeId ||
            !versionsCompatible(string(requestedVersion.c_str()), m_reportedVersion))
        {
            throw Exception("The target UUID or XMQ version does not match the node action request: this node runs XMQ " +
                            m_reportedVersion + "; " + compatibilityWindowDescription() + ".");
        }
        const auto database = m_settings->userDatabaseUri();
        if (root->getString("database_uri") != database)
        {
            throw Exception("Node actions require both nodes to use the same shared accounts database URI.");
        }
        const auto pool = m_settings->accountsPool();
        if (!pool)
        {
            throw Exception("The shared accounts database is not available.");
        }
        ClusterStore store(pool);
        if (!store.isClusterDatabase())
        {
            throw Exception("Node actions require a shared PostgreSQL or MySQL accounts database.");
        }
        const auto local = store.node(m_nodeId);
        const auto action = root->findFirst("action") ? root->getString("action") : String("join");
        if (action == "start")
        {
            if (!local || local->m_state == "Removed" || local->m_state == "Retired" || local->m_clusterEnabled)
            {
                throw Exception("This node must have an active Standalone configuration to start a cluster.");
            }
            const auto redisStorage = m_server->getRedisStorage();
            if (!redisStorage)
            {
                throw Exception("Redis isn't available");
            }
            if (redisStorage->membershipAt(URL(local->m_redisUri), m_nodeId) != -1)
            {
                throw Exception("This storage already has cluster members. Restore an Offline member or force remove an unrecoverable member before starting a new cluster.");
            }
            joining = true;
            error = m_settings->applyClusterEnable(local->m_redisUri, database);
        }
        else if (action == "disable" || action == "retire")
        {
            if (!local || local->m_state == "Removed" || local->m_state == "Retired")
            {
                throw Exception("This node has no active configuration in the shared database.");
            }
            if (action == "disable" && !m_settings->m_cluster.m_enabled.asBool())
            {
                throw Exception("This node is already Standalone.");
            }
            if (action == "retire" && m_settings->m_cluster.m_enabled.asBool())
            {
                throw Exception("Leave the cluster before retiring this configuration.");
            }
            OSService::queueNodeAction(m_nodeId, database, action);
        }
        else
        {
            if (action != "join") throw Exception("Unsupported selected node action.");
            joining = true;
            const auto leader = store.node(root->getString("leader_id"));
            const auto redisUri = root->getString("redis_uri");
            if (!local || local->m_state == "Removed" || local->m_state == "Retired" || local->m_clusterEnabled)
            {
                throw Exception("This node must have a Standalone configuration before joining.");
            }
            if (!leader || !leader->m_clusterEnabled || leader->m_state == "Removed" ||
                leader->m_state == "Retired" || redisUri.empty())
            {
                throw Exception("The requested cluster does not match an enabled node in this shared database.");
            }
            const auto redisStorage = m_server->getRedisStorage();
            if (!redisStorage)
            {
                throw Exception("The requested Redis storage or cluster identity does not match.");
            }
            const auto lane = redisStorage->dedicatedLaneAt(URL(redisUri), chrono::milliseconds(1000), chrono::milliseconds(1000));
            if (root->getString("storage_id") != redisStorage->storageIdentity(lane) ||
                root->getString("cluster_id") != redisStorage->storageIdentity(lane, true))
            {
                throw Exception("The requested Redis storage or cluster identity does not match.");
            }
            const auto snapshot = redisStorage->readSnapshot(lane);
            if (ranges::none_of(snapshot.m_members, [&](const auto& member) { return member.m_nodeId == leader->m_nodeId && member.m_alive; }))
            {
                throw Exception("The selected cluster has no live member matching the requesting node.");
            }
            if (snapshot.m_members.size() >= Coordinator::MaxMembers)
            {
                throw Exception("The cluster already has the maximum number of members.");
            }
            error = m_settings->applyClusterJoin(redisUri, database);
        }
    }
    catch (const exception& exception)
    {
        error = exception.what();
    }
    xdoc::Document response;
    response.root()->set("node_id", m_nodeId);
    response.root()->set("accepted", error.empty());
    response.root()->set("joined", joining && error.empty());
    response.root()->set("error", error);
    Buffer payload;
    response.exportTo(xdoc::DataFormat::JSON, payload, false);
    auto reply = make_shared<mqtt::PublishMessage>(m_server->getTopic(responseTopic), String(payload));
    reply->setQos(Qos::Qos1);
    m_server->publishMessage(reply);
    if (joining && error.empty())
    {
        OSService::queueNodeAction(m_nodeId, m_settings->userDatabaseUri(), "reload");
    }
}

Cluster::NodeActionResult Cluster::sendNodeAction(const String& hostPort, const String& targetNodeName,
                                               const String& expectedNodeId, const String& nodeAction,
                                               const String& leaderNodeId)
{
    NodeActionResult result;

    try
    {
        const Host host(hostPort);
        if (host.hostname().empty() || host.port() == 0)
        {
            result.m_error = format("'{}' is not an address a node listens on.", hostPort.c_str());
            return result;
        }

        // The local node's certificate, verified against the peer bundle: a request goes only
        // to a node whose certificate is trusted, exactly as a cluster link would.
        const auto& settings = m_server->getSettings();
        settings->refreshPeerCertificates();
        const auto& keysData = settings->m_connections.m_ssl_keys;
        const auto [nodeCertificate, nodeKey] = Settings::nodeKeyFiles();
        const auto certificateFile = keysData.m_certfile.asString().empty() ? nodeCertificate.string() : keysData.m_certfile.asString();
        const auto privateKeyFile = keysData.m_keyfile.asString().empty() ? nodeKey.string() : keysData.m_keyfile.asString();
        auto authorityFile = keysData.m_cafile.asString();
        if (authorityFile.empty())
        {
            authorityFile = Settings::peerCertificateAuthority(targetNodeName).string();
        }
        const auto verifyDepth = max<int64_t>(keysData.m_verify_depth.asInteger(), 1);

        client::MqttClient client;
        client.useBrokerThreads();

        struct ReplyState
        {
            Semaphore ready;
            mutex lock;
            String payload;
            String error;
            bool joining {false};
        };
        const auto reply = make_shared<ReplyState>();
        const auto replyTopic = format("cluster/hello-reply/{}", NodeIdentity::generate());
        client.onMessage([reply](const SPublishMessage& message)
                         {
                             const string_view payload(message->payload());
                             const scoped_lock lock(reply->lock);
                             if (reply->joining && payload.find(R"("accepted")") == string_view::npos &&
                                 payload.find(R"("joined")") == string_view::npos)
                             {
                                 return; // A duplicate hello is not the join acknowledgement.
                             }
                             if (payload.find(R"("node_id")") != string_view::npos)
                             {
                                 reply->payload = string(payload);
                             }
                             else
                             {
                                 reply->error = string(payload);
                             }
                             reply->ready.post();
                         });

        auto properties = make_shared<MessageProperties>();
        properties->setProperty(Property::ResponseTopic, replyTopic);

        // Authenticate with the shared cluster credential before requesting any change.
        const auto password = settings->clusterPassword();
        if (password.empty())
        {
            result.m_error = "The accounts database has no cluster credential matching the cluster account. "
                             "Run Initial Setup with the existing shared cluster password.";
            return result;
        }
        const auto rc = client.connect(host, ConnectCredentials(format("xmq-node-action-{}", m_nodeId), "cluster", password),
                                       {.m_cleanSession = true}, ProtocolVersion::MqttV5, properties,
                                       make_shared<SSLKeys>(privateKeyFile.c_str(), certificateFile.c_str(), "",
                                                            authorityFile.c_str(), SSL_VERIFY_PEER, static_cast<int>(verifyDepth)));
        if (rc != ReasonCode::Success)
        {
            result.m_error = format("Node '{}' refused the cluster user: {}.", targetNodeName.c_str(), toString(rc).c_str());
            return result;
        }

        // The reply must be in place before the question goes out.
        client.subscribe(Destination(client::MqttClient::getTopic(replyTopic), SubscriptionOptions(Qos::Qos1)));

        auto hello = make_shared<mqtt::PublishMessage>(client::MqttClient::getTopic("cluster/hello"), String("{}"));
        hello->setQos(Qos::Qos1);
        hello->setProperties(properties);
        client.publish(*hello);

        if (!reply->ready.wait_for(5s))
        {
            result.m_error = format("Node '{}' did not answer what it is.", targetNodeName.c_str());
            return result;
        }
        String answerPayload;
        String answerError;
        {
            const scoped_lock lock(reply->lock);
            answerPayload = reply->payload;
            answerError = reply->error;
        }
        if (!answerError.empty())
        {
            result.m_error = answerError;
            return result;
        }

        xdoc::Document document;
        document.load(answerPayload);
        const auto nodeIdNode = document.root()->findFirst("node_id");
        const auto versionNode = document.root()->findFirst("xmq_version");
        if (!nodeIdNode || nodeIdNode->getValue().isNull() || !versionNode || versionNode->getValue().isNull())
        {
            result.m_error = format("Node '{}' answered, but not with an identity.", targetNodeName.c_str());
            return result;
        }
        const String nodeId = nodeIdNode->getValue().asString();
        const String version = versionNode->getValue().asString();
        if (!versionsCompatible(string(version.c_str()), m_reportedVersion))
        {
            result.m_error = format("Node '{}' runs XMQ {}, this node {} - a node joins only a cluster within the compatibility window: {}.",
                                    targetNodeName.c_str(), version.c_str(), m_reportedVersion.c_str(),
                                    compatibilityWindowDescription().c_str());
            return result;
        }

        if (expectedNodeId.empty() || nodeId != expectedNodeId ||
            document.root()->getString("database_uri") != m_settings->userDatabaseUri())
        {
            result.m_error = "The target UUID or shared accounts database does not match the selected configuration.";
            return result;
        }
        const auto capability = document.root()->findFirst("node_actions");
        if (nodeAction != "join" && (!capability || !capability->getValue().asBool()))
        {
            result.m_error = "The selected server must be updated before remote Leave or Retire is available.";
            return result;
        }
        xdoc::Document request;
        request.root()->set("action", nodeAction);
        request.root()->set("node_id", nodeId);
        request.root()->set("leader_id", leaderNodeId.empty() ? String(m_nodeId) : leaderNodeId);
        request.root()->set("xmq_version", String(m_reportedVersion));
        request.root()->set("redis_uri", m_settings->m_persistence.m_redis_uri.asString());
        if (nodeAction == "join")
        {
            const auto redisStorage = m_server->getRedisStorage();
            if (!redisStorage)
            {
                throw Exception("Redis isn't available");
            }
            const auto lane = redisStorage->dedicatedLane();
            request.root()->set("storage_id", redisStorage->storageIdentity(lane));
            request.root()->set("cluster_id", redisStorage->storageIdentity(lane, true));
        }
        request.root()->set("database_uri", m_settings->userDatabaseUri());
        Buffer payload;
        request.exportTo(xdoc::DataFormat::JSON, payload, false);
        {
            const scoped_lock lock(reply->lock);
            reply->payload.clear();
            reply->error.clear();
            reply->joining = true;
            while (reply->ready.wait_for(0ms)) {}
        }
        auto action = make_shared<mqtt::PublishMessage>(client::MqttClient::getTopic(
            nodeAction == "join" ? "cluster/join" : "cluster/node-action"), String(payload));
        action->setQos(Qos::Qos1);
        action->setProperties(properties);
        client.publish(*action);
        if (!reply->ready.wait_for(5s))
        {
            result.m_error = "The node did not acknowledge the action. Check its state before retrying.";
            return result;
        }
        {
            const scoped_lock lock(reply->lock);
            answerPayload = reply->payload;
            answerError = reply->error;
        }
        if (!answerError.empty())
        {
            result.m_error = answerError;
            return result;
        }
        xdoc::Document response;
        response.load(answerPayload);
        result.m_success = response.root()->getString("node_id") == nodeId &&
                           (response.root()->findFirst("accepted") ? response.root()->getBoolean("accepted")
                                                                  : response.root()->getBoolean("joined"));
        if (!result.m_success)
        {
            result.m_error = response.root()->getString("error");
        }
        client.disconnect();
        return result;
    }
    catch (const Exception& e)
    {
        result.m_error = e.what();
        return result;
    }
}

CCluster Cluster::getClusterSettings() const
{
    scoped_lock lock(m_mutex);
    return m_settings->m_cluster;
}

size_t Cluster::getConnectedNodeCount(const string& nodeNameFilter) const
{
    scoped_lock lock(m_mutex);
    return getNodeCountUnlocked(m_connectedNodes, nodeNameFilter);
}

size_t Cluster::getClusterNodeCount(const std::string& nodeNameFilter) const
{
    scoped_lock lock(m_mutex);
    return getNodeCountUnlocked(m_connectedNodes, nodeNameFilter);
}

void Cluster::connectClusterNode(string_view)
{
    // Not implemented yet
}

void Cluster::disconnectClusterNode(string_view)
{
    // Not implemented yet
}

Host Cluster::getNodeHost() const
{
    return Host {m_settings->m_cluster.m_this_node.m_host_port.asString()};
}
