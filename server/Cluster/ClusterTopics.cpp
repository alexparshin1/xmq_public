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

#include "ClusterTopics.h"

using namespace std;
using namespace sptk;
using namespace xmq;
using namespace cluster;

namespace {
constexpr string_view AttachNodeRequest = "$CLUSTER/request/join";
constexpr string_view AttachNodeResponse = "$CLUSTER/request/join_response";
constexpr string_view DetachNodeRequest = "$CLUSTER/request/detach_request";
constexpr string_view DetachNodeResponse = "$CLUSTER/request/detach_response";
constexpr string_view DisconnectClient = "$CLUSTER/request/disconnect_client";
constexpr string_view NodeDetached = "$CLUSTER/request/node_detached";
constexpr string_view SubscriptionSnapshot = "$CLUSTER/request/subscription_snapshot";
constexpr string_view SubscriptionUpdate = "$CLUSTER/request/subscription_update";
constexpr string_view Batch = "$CLUSTER/request/batch";
constexpr string_view RetainedUpdate = "$CLUSTER/request/retained";
constexpr string_view ReleaseSession = "$CLUSTER/request/release_session";
constexpr string_view ClientCommand = "$CLUSTER/request/client_control";
constexpr string_view ClientCommandReply = "$CLUSTER/request/client_control_reply";
constexpr string_view AccountsChanged = "$CLUSTER/request/accounts_changed";
constexpr string_view PskKeysChanged = "$CLUSTER/request/psk_keys_changed";
constexpr string_view MaintenanceRequest = "$CLUSTER/request/maintenance";
constexpr string_view MaintenanceResponse = "$CLUSTER/request/maintenance_response";
constexpr string_view BehaviourPoliciesChanged = "$CLUSTER/request/behaviour_policies_changed";
constexpr string_view TransformationPoliciesChanged = "$CLUSTER/request/transformation_policies_changed";
} // namespace

Topics::Topics(const STopicManager& topicManager)
    : m_topicCommand {
          {AttachNodeRequest, Command::AttachNodeRequest},
          {AttachNodeResponse, Command::AttachNodeResponse},
          {DetachNodeRequest, Command::DetachNodeRequest},
          {DetachNodeResponse, Command::DetachNodeResponse},
          {DisconnectClient, Command::DisconnectClient},
          {NodeDetached, Command::NodeDetached},
          {SubscriptionSnapshot, Command::SubscriptionSnapshot},
          {SubscriptionUpdate, Command::SubscriptionUpdate},
          {Batch, Command::Batch},
          {RetainedUpdate, Command::RetainedUpdate},
          {ReleaseSession, Command::ReleaseSession},
          {ClientCommand, Command::ClientCommand},
          {ClientCommandReply, Command::ClientCommandReply},
          {AccountsChanged, Command::AccountsChanged},
          {PskKeysChanged, Command::PskKeysChanged},
          {MaintenanceRequest, Command::MaintenanceRequest},
          {MaintenanceResponse, Command::MaintenanceResponse},
          {BehaviourPoliciesChanged, Command::BehaviourPoliciesChanged},
          {TransformationPoliciesChanged, Command::TransformationPoliciesChanged},
      }
    , m_commandTopic {
          {Command::AttachNodeRequest, topicManager->getTopic(AttachNodeRequest)},
          {Command::AttachNodeResponse, topicManager->getTopic(AttachNodeResponse)},
          {Command::DetachNodeRequest, topicManager->getTopic(DetachNodeRequest)},
          {Command::DetachNodeResponse, topicManager->getTopic(DetachNodeResponse)},
          {Command::DisconnectClient, topicManager->getTopic(DisconnectClient)},
          {Command::NodeDetached, topicManager->getTopic(NodeDetached)},
          {Command::SubscriptionSnapshot, topicManager->getTopic(SubscriptionSnapshot)},
          {Command::SubscriptionUpdate, topicManager->getTopic(SubscriptionUpdate)},
          {Command::Batch, topicManager->getTopic(Batch)},
          {Command::RetainedUpdate, topicManager->getTopic(RetainedUpdate)},
          {Command::ReleaseSession, topicManager->getTopic(ReleaseSession)},
          {Command::ClientCommand, topicManager->getTopic(ClientCommand)},
          {Command::ClientCommandReply, topicManager->getTopic(ClientCommandReply)},
          {Command::AccountsChanged, topicManager->getTopic(AccountsChanged)},
          {Command::PskKeysChanged, topicManager->getTopic(PskKeysChanged)},
          {Command::MaintenanceRequest, topicManager->getTopic(MaintenanceRequest)},
          {Command::MaintenanceResponse, topicManager->getTopic(MaintenanceResponse)},
          {Command::BehaviourPoliciesChanged, topicManager->getTopic(BehaviourPoliciesChanged)},
          {Command::TransformationPoliciesChanged, topicManager->getTopic(TransformationPoliciesChanged)},
      }
{
}

const Topic* Topics::getTopic(const Command command) const
{
    if (const auto it = m_commandTopic.find(command);
        it != m_commandTopic.end())
    {
        return it->second;
    }
    return nullptr;
}

string_view Topics::getTopicName(const Command command) const
{
    if (const auto* topic = getTopic(command))
    {
        return topic->fullName();
    }
    throw Exception("Cluster topic not found");
}

Command Topics::getCommand(const Topic* topic) const
{
    if (const auto it = m_topicCommand.find(topic->fullName());
        it != m_topicCommand.end())
    {
        return it->second;
    }
    return Command::Unknown;
}
