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

#include "ClusterLinks.h"
#include "PublishMessage.h"
#include "SubscriptionOptions.h"
#include "storage/Storage.h"

namespace xmq {

class Subscription;
class Storage;

using SStorage = std::shared_ptr<Storage>;
using MessageCallback = std::function<void(const SMessage& message)>;
using PublishMessageCallback = std::function<void(const SPublishMessage& message)>;

/**
 * @interface ISubscriptionClient
 * @brief Interface for implementing subscription-based client services.
 *
 * Provides an abstraction for clients that need to subscribe to and manage
 * messages.
 */
class ISubscriptionClient
{
public:
    virtual ~ISubscriptionClient() = default;

    /**
     * @brief Retrieves the unique identifier for the client.
     *
     * Provides a method to get the client's unique ID.
     *
     * @return The unique client identifier as a string.
     */
    [[nodiscard]] virtual const std::string& getClientId() const = 0;

    /**
     * @brief Retrieves the unique identifier for the client (unlocked version).
     * @return The unique client identifier as a string.
     */
    [[nodiscard]] virtual std::string_view getClientIdUnlocked() const = 0;

    /**
     * @brief Retrieves the username associated with the client.
     * @return The username as a constant reference to a string.
     */
    [[nodiscard]] virtual std::string_view getUsername() const = 0;

    /**
     * @brief Retrieves the database record ID associated with the client session.
     * @return The optional session record ID (for persistent objects) as a RecordId type.
     */
    [[nodiscard]] virtual RecordId recordId() const = 0;

    /**
     * @brief Represents a system for managing and storing data.
     * @return The optional storage (for persistent objects) where the object is stored.
     */
    [[nodiscard]] virtual SStorage storage() const = 0;

    /**
     * @brief Register subscription.
     * @param subscription Subscription.
     * @param qos Subscription QOS.
     * @param subscriptionOptions Subscription options.
     */
    virtual void subscribedTo(const std::shared_ptr<Subscription>& subscription, Qos qos, SubscriptionOptions subscriptionOptions) = 0;

    /**
     * @brief Remove the subscription from the client.
     */
    virtual void unsubscribedFrom(const Subscription&)
    {
    }

    virtual MessageId postMessage(const SMessage& message, Qos qos, const SubscriptionIdSet& subscriptionIds, bool retain) = 0;

    /**
     * @brief Post a message a shared subscription chose this client for.
     *
     * A client that keeps what it is sent until it is acknowledged keeps the subscription with it, so
     * that a message left unacknowledged when the session ends can go to another member - MQTT 5,
     * section 4.8.2. Anything else posts it as any message.
     *
     * @param sharedSubscriptions The shared subscriptions that chose this client - several only for a
     *                            cluster link, which carries the message for each to the node behind it.
     */
    virtual MessageId postMessage(const SMessage& message, Qos qos, const SubscriptionIdSet& subscriptionIds, bool retain,
                                  const std::vector<std::weak_ptr<Subscription>>& sharedSubscriptions)
    {
        (void) sharedSubscriptions;
        return postMessage(message, qos, subscriptionIds, retain);
    }

    /**
     * @brief Post a message for sending, with the socket write done on this thread.
     *
     * The sender says it can write the recipient's socket as soon as the message clears the
     * queue: the send worker that would otherwise wake up for it is skipped, and its queue
     * notification skipped with it. The session has a say in whether the write happens here, per
     * message - ones it will send another way ignore the hint. Meant for deliveries of a
     * publication that did not fan out.
     * @param inlineSend Write on this thread rather than waking the send worker.
     */
    virtual MessageId postMessage(const SMessage& message, Qos qos, const SubscriptionIdSet& subscriptionIds, bool retain,
                                  const std::vector<std::weak_ptr<Subscription>>& sharedSubscriptions, [[maybe_unused]] bool inlineSend)
    {
        return postMessage(message, qos, subscriptionIds, retain, sharedSubscriptions);
    }

    virtual void onMessage(MessageCallback messageCallback) = 0;

    [[nodiscard]] virtual std::string bridgeOrigin() const = 0;

    /**
     * @brief The listener's topic prefix this client is mounted under, empty when it is mounted
     *        on nothing.
     *
     * A mounted listener prepends its prefix to every topic its clients name, before the ACL check.
     * The client never sees the prefix: a message delivered to a mounted client carries the topic
     * with it stripped, so the fan-out needs to know which recipient is mounted and by how much.
     * Bridges and cluster links mount nothing and report the empty string.
     */
    [[nodiscard]] virtual std::string_view mountPoint() const
    {
        return {};
    }

    /**
     * @brief Is this the link another node of this broker's cluster receives publications over?
     *
     * A bridge has a bridge origin too, but leads to a broker outside the cluster, which is not to
     * be told anything about this cluster's shared subscriptions.
     */
    [[nodiscard]] virtual bool isClusterLink() const
    {
        return false;
    }

    /// Of how many links between two nodes this one is, and which; one of one for anything else.
    [[nodiscard]] virtual size_t clusterLinkCount() const
    {
        return 1;
    }

    [[nodiscard]] virtual size_t clusterLinkIndex() const
    {
        return 0;
    }

    /**
     * @brief Does a publication on the topic go over this link?
     *
     * A node opens several links to another, and a topic is carried by one of them, so that its
     * messages stay in order and none arrives twice.
     */
    [[nodiscard]] bool carriesTopic(const std::string_view topicName) const
    {
        const auto count = clusterLinkCount();
        return count <= 1 || clusterLinkOf(topicName, count) == clusterLinkIndex();
    }

    virtual void setBridgeOrigin(const std::string& bridgeOrigin) = 0;

    /// True for the synthetic member a broker-declared shared subscription queues on.
    [[nodiscard]] virtual bool isDeclaredSubscription() const
    {
        return false;
    }

    /// Called on existing members when another member joins a shared subscription. A declared
    /// subscription uses it to hand its queued messages to the first real member.
    virtual void onSharedMemberJoined(const Subscription&, const std::shared_ptr<ISubscriptionClient>&)
    {
    }
};

} // namespace xmq
