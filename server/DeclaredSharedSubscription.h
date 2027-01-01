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

#include "MqttAddons.h"
#include "base/MessageQueue.h"
#include "common/ISubscriptionClient.h"

#include <memory>
#include <mutex>
#include <string>

namespace xmq {

class Server;
class Subscription;

/// Synthetic shared-subscription member that queues messages before any real member exists.
class DeclaredSharedClient final
    : public ISubscriptionClient
    , public std::enable_shared_from_this<DeclaredSharedClient>
{
public:
    DeclaredSharedClient(Server* server, MqttAddonDeclaredSubscription config);

    [[nodiscard]] const std::string& getClientId() const override { return m_clientId; }
    [[nodiscard]] std::string_view getClientIdUnlocked() const override { return m_clientId; }
    [[nodiscard]] std::string_view getUsername() const override { return m_username; }
    [[nodiscard]] RecordId recordId() const override { return 0; }
    [[nodiscard]] SStorage storage() const override { return {}; }
    void subscribedTo(const std::shared_ptr<Subscription>& subscription, Qos qos,
                      SubscriptionOptions subscriptionOptions) override;
    void unsubscribedFrom(const Subscription& subscription) override;
    MessageId postMessage(const SMessage& message, Qos qos, const SubscriptionIdSet& subscriptionIds,
                          bool retain) override;
    void onMessage(MessageCallback messageCallback) override;
    [[nodiscard]] std::string bridgeOrigin() const override { return {}; }
    void setBridgeOrigin(const std::string&) override {}
    [[nodiscard]] bool isDeclaredSubscription() const override { return true; }
    void onSharedMemberJoined(const Subscription& subscription,
                              const std::shared_ptr<ISubscriptionClient>& member) override;

    [[nodiscard]] const MqttAddonDeclaredSubscription& config() const { return m_config; }
    void updateConfig(const MqttAddonDeclaredSubscription& config);
    void restoreStoredMessages();
    void clearQueue();
    void pruneExpired();

    /// Delivers what this queue holds to a real member.
    void drainTo(const std::shared_ptr<Subscription>& subscription,
                 const std::shared_ptr<ISubscriptionClient>& member);

private:
    [[nodiscard]] std::string storageKey(MessageId deliveryId) const;
    void persist(MessageId deliveryId, const SMessage& message, Qos qos, bool retain);
    void removeStored(MessageId deliveryId);
    void removeAllStored();

    Server*                         m_server;
    MqttAddonDeclaredSubscription   m_config;
    std::string                     m_clientId;
    std::string                     m_username;
    mutable std::mutex              m_mutex;
    SMessageQueue                   m_queue;
    std::weak_ptr<Subscription>     m_subscription;
    MessageCallback                 m_messageCallback;
};

} // namespace xmq
