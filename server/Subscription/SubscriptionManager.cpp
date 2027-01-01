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

#include "SubscriptionManager.h"
#include "ClientSession.h"
#include "Server.h"
#include "ReliableMessageStore.h"
#include "base/MessageProperties.h"
#include "common/mqtt/PublishMessage.h"
#include "server/Cluster/Cluster.h"

#include <sptk5/DateTime.h>

#include <chrono>
#include <ranges>
#include <utility>

using namespace std;
using namespace sptk;
using namespace xmq;

namespace {

bool wildcardFilterMatchesTopic(const Topic& filter, const Topic& topic)
{
    const auto& filterPath = filter.path();
    const auto& topicPath = topic.path();
    if (filterPath.empty())
    {
        return false;
    }
    if ((filterPath[0] == "#" || filterPath[0] == "+") && !topic.fullName().empty() && topic.fullName()[0] == '$')
    {
        return false;
    }
    size_t filterLevel = 0;
    size_t topicLevel = 0;
    while (filterLevel < filterPath.size())
    {
        const auto& filterName = filterPath[filterLevel];
        if (filterName == "#")
        {
            return true;
        }
        if (topicLevel >= topicPath.size())
        {
            return false;
        }
        if (filterName != "+" && filterName != topicPath[topicLevel])
        {
            return false;
        }
        ++filterLevel;
        ++topicLevel;
    }
    return topicLevel == topicPath.size();
}

/// When a retained message stored now stops being valid. Zero means the policy is off.
int64_t retainedExpiresAt(const Server* server)
{
    if (server == nullptr)
    {
        return 0;
    }
    const auto interval = server->getSettings()->m_server_limits.m_retain_expiry_interval.asInteger();
    if (interval <= 0)
    {
        return 0;
    }
    return chrono::duration_cast<chrono::seconds>(DateTime::Now().sinceEpoch()).count() + interval;
}

/**
 * @brief The message as it goes to the node behind a cluster link: a copy that names the shared
 *        subscriptions assigned to that node.
 *
 * A copy, properties included: the message is shared by every recipient, and none of the others
 * is to see what was assigned to this one.
 */
/// The message without the shared subscriptions assigned to another node: a copy, when it names any.
SPublishMessage withoutClusterShares(const SPublishMessage& message)
{
    const auto& properties = message->getProperties();
    bool        named = false;
    if (properties)
    {
        properties->forEachUserProperty([&named](const string_view name, const string_view)
                                        {
                                            named = named || name == xmq::PublishMessage::ClusterShareProperty;
                                        });
    }
    const auto published = dynamic_pointer_cast<mqtt::PublishMessage>(message);
    if (!named || !published)
    {
        return message;
    }
    auto copy = make_shared<mqtt::PublishMessage>(*published);
    auto copied = make_shared<MessageProperties>(dynamic_cast<const MessageProperties&>(*properties));
    copied->removeUserProperty(xmq::PublishMessage::ClusterShareProperty);
    copy->setProperties(copied);
    return copy;
}

SMessage withClusterShares(const xmq::PublishMessage& message, const vector<string>& shares, const vector<string>& sessions = {})
{
    const auto* published = dynamic_cast<const mqtt::PublishMessage*>(&message);
    if (published == nullptr)
    {
        return {};
    }
    auto copy = make_shared<mqtt::PublishMessage>(*published);
    const auto& original = message.getProperties();
    auto        properties = original ? make_shared<MessageProperties>(dynamic_cast<const MessageProperties&>(*original))
                                      : make_shared<MessageProperties>();
    for (const auto& share: shares)
    {
        properties->setUserProperty(xmq::PublishMessage::ClusterShareProperty, share);
    }
    for (const auto& session: sessions)
    {
        properties->setUserProperty(xmq::PublishMessage::ClusterSessionProperty, session);
    }
    copy->setProperties(properties);
    return copy;
}

/**
 * @brief The message as a mounted client is to receive it: a copy whose destination has the
 *        listener's mount point stripped.
 *
 * A mounted listener stores and matches every topic under its prefix, but the client never sees the
 * prefix - so a publication fanning out to a mounted recipient is rebuilt with the destination
 * shortened back to what the client subscribed and published as. Only the destination changes; the
 * payload, properties, id and flags ride along untouched. A session mounted on nothing, or a
 * message whose destination does not actually carry the prefix, is returned as it is.
 */
SPublishMessage withMountStripped(const SPublishMessage& message, const Topic* strippedTopic)
{
    if (strippedTopic == nullptr)
    {
        return message;
    }
    const auto published = dynamic_pointer_cast<mqtt::PublishMessage>(message);
    if (published == nullptr)
    {
        return message;
    }
    const auto copy = make_shared<mqtt::PublishMessage>(strippedTopic, published->payload(), published->getId(),
                                                        published->isRetain());
    copy->setQos(published->getQos());
    copy->setDup(published->isDuplicate());
    copy->setProperties(published->getProperties());
    copy->setSender(published->getSender());
    copy->setFromCluster(published->isFromCluster());
    copy->setSourceNode(published->getSourceNode());
    return copy;
}

} // namespace

SubscriptionManager::SubscriptionManager(Server* server, STopicManager topicManager, LogEngine& logEngine)
    : m_topicManager(std::move(topicManager))
    , m_logger(logEngine, "SubscriptionManager ")
    , m_topics(server)
    , m_wildcards(server)
    , m_retainedMessages(server)
    , m_server(server)
{
}

size_t SubscriptionManager::publishMessage(const shared_ptr<PublishMessage>& message, const MessageDomain domain)
{
    // Find all the sessions that should receive the message
    mqtt::SubscriptionIds deliverToSessions;
    cluster::NodeSet      deliverToBridges;

    if (!matchMessage(message, domain, deliverToSessions, deliverToBridges))
    {
        return 0;
    }

    const auto deliverCount = deliverShard(message, deliverToSessions, 0, 1, m_topicManager, false, m_server);

    for (auto& clusterNode: deliverToBridges)
    {
        clusterNode->publish(message);
    }

    return deliverCount;
}

bool SubscriptionManager::matchMessage(const std::shared_ptr<PublishMessage>& message, const MessageDomain domain,
                                       mqtt::SubscriptionIds& deliverToSessions, cluster::NodeSet& deliverToBridges)
{
    const auto& msg = *message;

    if (domain == MessageDomain::Client && msg.destination()->isSystem())
    {
        // Client can't publish to system topics
        return false;
    }

    const auto* destination = msg.destination();

    // A retained message belongs to the topic it was published to, so it is recorded here - before
    // any subscription is consulted, and whether or not anyone is subscribed. Publishing an empty
    // payload with the retain flag clears it, which is MQTT's own way of saying "forget this".
    // A publication forwarded by another cluster node is left alone: its node commits the change and
    // sends it with its revision, and only that copy can be ordered against the others.
    if (msg.isRetain() && !msg.isFromCluster())
    {
        const auto topicName = std::string(destination->fullName());
        // $SYS is its node's own and regenerated continuously; a policy on client publications
        // must not silently retire the broker's own metrics.
        const auto expiresAt = destination->isSystem() ? 0 : retainedExpiresAt(m_server);
        // $SYS is published from the moment the statistics start - before the server has a cluster
        // to ask about, so it is not asked.
        const auto cluster = m_server != nullptr && !destination->isSystem() ? m_server->getCluster() : nullptr;
        auto*      retainedSync = cluster ? cluster->retainedSync() : nullptr;
        if (destination->isSystem())
        {
            // $SYS is each node's own and regenerated continuously: neither shared nor persisted -
            // that would be a write per counter update, forever, of values stale once read.
            (void) m_retainedMessages.set(topicName, msg.payload(), msg.getQos(), 0, msg.getSender());
        }
        else if (auto* transaction = ReliableMessageStore::Transaction::current())
        {
            transaction->changesRetained();
            const auto key = storage::key(RecordKind::Retained, {m_server->getNodeName(), topicName});
            const string payload(msg.payload());
            const auto qos = msg.getQos();
            if (payload.empty())
            {
                transaction->erase(key);
            }
            else
            {
                transaction->put(key, RetainedMessages::packRecord({payload, qos, 0, expiresAt, msg.getSender()}));
            }
            transaction->onCommit([this, topicName, payload, qos, expiresAt, source = string(msg.getSender()), domain]
            {
                const auto change = m_retainedMessages.set(topicName, payload, qos, expiresAt, source);
                if (domain == MessageDomain::Client) countRetainedChange(change);
            });
        }
        else if (retainedSync != nullptr)
        {
            // The cluster's: every node holds it, whether or not anyone there is subscribed.
            retainedSync->publish(topicName, msg.payload(), msg.getQos());
        }
        else if (const auto change = m_retainedMessages.set(topicName, msg.payload(), msg.getQos(), expiresAt, msg.getSender());
                 change != RetainedMessages::Change::None)
        {
            // Storage before statistics, and deliberately so: the in-memory store has already
            // changed, and a counter that throws must not leave the persisted copy behind - that is
            // how a cleared retained message used to come back after a restart.
            if (m_server != nullptr)
            {
                m_retainedMessages.store(m_server->getStorage(), m_server->getNodeName(), topicName);
            }
            if (domain == MessageDomain::Client)
            {
                countRetainedChange(change);
            }
        }
    }

    auto dynamicRoute = false;
    if (!destination->isWildcard() && !destination->isShared())
    {
        SSubscription flat;
        if (const auto weak = destination->getSubscription().lock(); weak && !weak->hasSubscriptionGroup())
        {
            flat = weak;
        }
        else
        {
            const shared_lock lock(m_exactMutex);
            if (const auto iterator = m_exactSubscriptions.find(destination->fullName()); iterator != m_exactSubscriptions.end())
            {
                flat = iterator->second;
            }
        }
        if (flat)
        {
            flat->matchSessionsForDelivery(msg, deliverToSessions, deliverToBridges, dynamicRoute, domain);
        }
    }
    m_topics.matchSessionsForDelivery(destination, msg, false, deliverToSessions, deliverToBridges, dynamicRoute, domain);
    if (m_hasUsedWildcards.load(memory_order_acquire))
    {
        m_wildcards.matchSessionsForDelivery(destination, msg, true, deliverToSessions, deliverToBridges, dynamicRoute, domain);
    }

    if (!destination->isSystem())
    {
        if (const auto cluster = m_server ? m_server->getCluster() : nullptr)
        {
            cluster->matchExactSubscriptions(destination->fullName(), msg, deliverToSessions);
        }
        matchMovedSessions(message, deliverToSessions);
    }

    // A session matched by an exact topic and by a wildcard was listed twice above - and a session
    // named by the node it moved from, once it has subscribed here, is listed twice too.
    deliverToSessions.finish();

    return true;
}

void SubscriptionManager::matchMovedSessions(const std::shared_ptr<PublishMessage>& message, mqtt::SubscriptionIds& deliverToSessions) const
{
    const auto cluster = m_server ? m_server->getCluster() : nullptr;
    if (!cluster)
    {
        return;
    }

    // Named by the node a session moved from: delivered to it whether or not its subscriptions are
    // here yet - and kept for it until its CONNECT has completed, as the CONNACK goes first.
    for (const auto& clientId: message->clusterSessions())
    {
        if (cluster->holdForSession(clientId, message))
        {
            // Its subscriptions may be back already, its CONNACK not yet: matched by them, it would
            // be sent this before the CONNACK. The copy kept is its delivery.
            deliverToSessions.removeClient(clientId);
            continue;
        }
        if (const auto session = m_server->getClientSession(clientId))
        {
            deliverToSessions.add(session, message->getQos(), 0, SubscriptionOptions(message->getQos()));
        }
    }

    // Moved from here: what matches it goes to the node it moved to, naming it, until that node has
    // subscribed for it. Not while it is still here and matched itself - it is let go after its move
    // is recorded, and a message it was given is in the queue it takes along.
    for (const auto& [nodeName, clientId]: cluster->movedSessionsMatching(message->destination()->fullName()))
    {
        if (!deliverToSessions.hasClient(clientId))
        {
            deliverToSessions.addClusterSession(cluster->linkFrom(nodeName, message->destination()->fullName()), clientId);
        }
    }
}

namespace {

/// Offer each message to its shared subscription again, choosing only among the sessions allowed.
/// A message forwarded by another node is offered as this node's own, so that a node with members
/// may be chosen - a forwarded message is otherwise kept from going back into the cluster.
void reassign(SubscriptionManager& manager, const vector<pair<weak_ptr<Subscription>, SMessage>>& messages,
              const function<bool(const ISubscriptionClient*)>& allowed)
{
    for (const auto& [sharedSubscription, message]: messages)
    {
        const auto subscription = sharedSubscription.lock();
        auto       publishMessage = dynamic_pointer_cast<PublishMessage>(message);
        if (!subscription || !publishMessage)
        {
            continue;
        }
        // Sent over a cluster link, it named the subscription assigned to the node behind it; chosen
        // again, it is assigned afresh.
        publishMessage = withoutClusterShares(publishMessage);
        if (publishMessage->isFromCluster())
        {
            if (const auto published = dynamic_pointer_cast<mqtt::PublishMessage>(publishMessage))
            {
                auto local = make_shared<mqtt::PublishMessage>(*published);
                local->setFromCluster(false);
                local->setSourceNode("");
                publishMessage = local;
            }
        }
        // Chosen as any message is - the next member, or a node with members - from those allowed.
        // No member left, and it goes nowhere, as a message nobody subscribes to does.
        mqtt::SubscriptionIds deliverToSessions;
        cluster::NodeSet      notForwarded;
        bool                  dynamicRoute = false;
        subscription->matchSessionsForDelivery(*publishMessage, deliverToSessions, notForwarded, dynamicRoute,
                                               MessageDomain::Server, allowed);
        deliverToSessions.finish();
        manager.deliverShard(publishMessage, deliverToSessions, 0, 1, manager.topicManager(), false, manager.server());
    }
}

} // namespace

void SubscriptionManager::reassignShared(const vector<pair<weak_ptr<Subscription>, SMessage>>& messages,
                                         const ISubscriptionClient*                               endedSession)
{
    reassign(*this, messages, [endedSession](const ISubscriptionClient* session) { return session != endedSession; });
}

void SubscriptionManager::reassignSharedToMembers(const vector<pair<weak_ptr<Subscription>, SMessage>>& messages)
{
    reassign(*this, messages, [](const ISubscriptionClient*) { return true; });
}

void SubscriptionManager::handOffSharedToOtherNodes(const vector<pair<weak_ptr<Subscription>, SMessage>>& messages)
{
    reassign(*this, messages, [](const ISubscriptionClient* session) { return session->isClusterLink(); });
}

void SubscriptionManager::countRetainedChange(const RetainedMessages::Change change) const
{
    if (const auto statistics = m_server ? m_server->systemStatistics() : nullptr)
    {
        if (change == RetainedMessages::Change::Added)
        {
            statistics->increment(SystemStatistics::SysTopicKind::BrokerMessagesRetainedCount);
        }
        else if (change == RetainedMessages::Change::Removed)
        {
            statistics->decrement(SystemStatistics::SysTopicKind::BrokerMessagesRetainedCount);
        }
    }
}

size_t SubscriptionManager::deliverShard(const std::shared_ptr<PublishMessage>& message, const mqtt::SubscriptionIds& deliverToSessions,
                                         const size_t shardIndex, const size_t shardCount, const STopicManager& topicManager,
                                         const bool inlineSend, Server* server)
{
    size_t deliverCount = 0;

    for (const auto& [session, info]: deliverToSessions)
    {
        if (shardCount > 1 && shardOf(session, shardCount) != shardIndex)
        {
            continue;
        }
        // Retain As Published means the message keeps the retain flag it was published with, not
        // that it becomes retained. Passing the option itself marks every delivery to such a
        // subscription as retained, and a bridge then stores each one as the retained message for
        // its topic - so every later subscriber is greeted by the last thing that crossed.
        const auto retain = info.m_options.m_retainAsPublished && message->isRetain();

        // A mounted recipient sees the topic with its listener's prefix stripped. The mount is
        // fixed for the session, so the stripped copy is rebuilt once per mounted recipient and
        // shared by the cluster, shared and plain shapes below. Bridges and cluster links mount
        // nothing and are handed the message as it is.
        const auto mount = info.m_session->mountPoint();
        auto       delivered = message;
        if (!mount.empty())
        {
            const auto destination = message->destination();
            if (destination != nullptr)
            {
                const auto         name = destination->name();
                const size_t       prefixLength = mount.size();
                const string_view  stripped(name);
                if (name.size() > prefixLength && stripped.substr(0, prefixLength) == mount)
                {
                    delivered = withMountStripped(message, topicManager->getTopic(stripped.substr(prefixLength)));
                }
            }
        }

        if (!info.m_clusterShares.empty() || !info.m_clusterSessions.empty())
        {
            // The link keeps the subscriptions assigned: if it breaks before the other node
            // acknowledges, the message is offered to another member of each.
            const auto assigned = withClusterShares(*delivered, info.m_clusterShares, info.m_clusterSessions);
            info.m_session->postMessage(assigned ? assigned : delivered, info.m_qos, info.m_ids, retain, info.m_sharedSubscriptions);
        }
        else if (!info.m_sharedSubscriptions.empty())
        {
            info.m_session->postMessage(delivered, info.m_qos, info.m_ids, retain, info.m_sharedSubscriptions);
        }
        else
        {
            const auto cluster = server != nullptr ? server->getCluster() : nullptr;
            const auto* destination = delivered->destination();
            if (cluster != nullptr && info.m_session->isClusterLink() && !info.m_session->bridgeOrigin().empty() &&
                info.m_ids.empty() && destination != nullptr && !destination->isCluster() && !destination->isSystem())
            {
                if (const auto linkSession = dynamic_pointer_cast<ClientSession>(info.m_session))
                {
                    cluster->forwardPublish(linkSession, delivered, info.m_qos, retain);
                    ++deliverCount;
                    continue;
                }
            }
            // Only the plain shape takes the hint: the cluster and shared shapes queue for a
            // reason of their own and are not what a small fan-out is.
            info.m_session->postMessage(delivered, info.m_qos, info.m_ids, retain, {}, inlineSend);
        }
        ++deliverCount;
    }

    return deliverCount;
}

shared_ptr<Subscription> SubscriptionManager::subscribe(const Topic*                                topic,
                                                        const std::shared_ptr<ISubscriptionClient>& clientSession,
                                                        const Qos                                   qos,
                                                        const uint32_t                              subscriptionId,
                                                        const SubscriptionOptions                   options)
{
    SSubscription subscription;

    if (!topic->isWildcard() && !topic->isShared())
    {
        const scoped_lock lock(m_exactMutex);
        if (const auto iterator = m_exactSubscriptions.find(topic->fullName()); iterator != m_exactSubscriptions.end())
        {
            subscription = iterator->second;
            subscription->addSubscriptionClient(clientSession, qos, subscriptionId, options);
        }
        else
        {
            subscription = Subscription::create(m_server, topic);
            subscription->addSubscriptionClient(clientSession, qos, subscriptionId, options);
            m_exactSubscriptions.emplace(subscription->getTopic()->fullName(), subscription);
            const_cast<Topic*>(subscription->getTopic())->setSubscription(subscription);
        }
        if (clientSession != nullptr)
        {
            clientSession->subscribedTo(subscription, qos, options);
        }
        return subscription;
    }

    if (topic->isWildcard())
    {
        // Wildcard subscription can't start from '$', unless it's $SYS, $CLUSTER, or $share.
        if (topic->isSystem() || topic->isCluster() || topic->isShared() || topic->name()[0] != '$')
        {
            // Once enabled, keep matching during unsubscribe and clear as well. A concurrent
            // publish must never skip a wildcard that was already installed.
            m_hasUsedWildcards.store(true, memory_order_release);
            subscription = m_wildcards.subscribe(topic, clientSession, qos, subscriptionId, options);
        }
        else
        {
            m_logger.error("Wildcard subscription can't start from '$', unless it's $SYS or $share.");
        }
    }
    else
    {
        subscription = m_topics.subscribe(topic, clientSession, qos, subscriptionId, options);
    }

    if (clientSession != nullptr)
    {
        clientSession->subscribedTo(subscription, qos, options);
    }

    return subscription;
}

void SubscriptionManager::unsubscribe(const Topic* topic, ISubscriptionClient* clientSession)
{
    if (!topic->isWildcard() && !topic->isShared())
    {
        SSubscription subscription;
        {
            const scoped_lock lock(m_exactMutex);
            const auto       iterator = m_exactSubscriptions.find(topic->fullName());
            if (iterator == m_exactSubscriptions.end())
            {
                return;
            }
            subscription = iterator->second;
            if (clientSession != nullptr)
            {
                subscription->removeSubscriptionClient(clientSession);
                clientSession->unsubscribedFrom(*subscription);
            }
            if (subscription->empty())
            {
                m_exactSubscriptions.erase(iterator);
                const_cast<Topic*>(subscription->getTopic())->setSubscription({});
                subscription.reset();
            }
        }
        return;
    }

    bool destroyed = false;
    if (topic->isWildcard())
    {
        m_wildcards.unsubscribe(topic, clientSession, destroyed);
    }
    else
    {
        m_topics.unsubscribe(topic, clientSession, destroyed);
    }
}

void SubscriptionManager::clear()
{
    {
        vector<SSubscription> exact;
        {
            const scoped_lock lock(m_exactMutex);
            exact.reserve(m_exactSubscriptions.size());
            for (const auto& subscription: views::values(m_exactSubscriptions))
            {
                exact.push_back(subscription);
            }
            m_exactSubscriptions.clear();
        }
        for (const auto& subscription: exact)
        {
            subscription->removeSubscriptionClients();
        }
    }
    m_topics.clear();
    m_wildcards.clear();
}

void SubscriptionManager::find(const Topic* topic, const Subscriptions::Action& action, const bool autoCreate, const bool exactMatch)
{
    if (!topic->isWildcard() && !topic->isShared())
    {
        SSubscription subscription;
        if (const auto weak = topic->getSubscription().lock(); weak && !weak->hasSubscriptionGroup())
        {
            subscription = weak;
        }
        else
        {
            const shared_lock lock(m_exactMutex);
            if (const auto iterator = m_exactSubscriptions.find(topic->fullName()); iterator != m_exactSubscriptions.end())
            {
                subscription = iterator->second;
            }
        }
        if (subscription)
        {
            SubscriptionGroup group;
            group.emplace(subscription->getTopic(), subscription);
            action(group);
        }
        m_topics.find(topic, action, autoCreate);
        if (!exactMatch)
        {
            m_wildcards.findWildcardsMatchingTopic(&m_wildcards, topic->path(), 0, action);
        }
        return;
    }

    if (topic->isWildcard())
    {
        if (!exactMatch)
        {
            vector<SSubscription> matches;
            {
                const shared_lock lock(m_exactMutex);
                for (const auto& subscription: views::values(m_exactSubscriptions))
                {
                    if (wildcardFilterMatchesTopic(*topic, *subscription->getTopic()))
                    {
                        matches.push_back(subscription);
                    }
                }
            }
            vector<string_view> removed;
            for (const auto& subscription: matches)
            {
                SubscriptionGroup group;
                group.emplace(subscription->getTopic(), subscription);
                if (action(group) == Subscriptions::ActionType::Remove)
                {
                    removed.push_back(subscription->getTopic()->fullName());
                }
            }
            if (!removed.empty())
            {
                const scoped_lock lock(m_exactMutex);
                for (const auto key: removed)
                {
                    m_exactSubscriptions.erase(key);
                }
            }
            m_topics.find(topic, action);
        }
        m_wildcards.find(topic, action);
    }
    else
    {
        m_topics.find(topic, action, autoCreate);
        if (!exactMatch)
        {
            m_wildcards.findWildcardsMatchingTopic(&m_wildcards, topic->path(), 0, action);
        }
    }
}

SSubscription SubscriptionManager::find(const int subscriptionRecordId)
{
    const lock_guard lock(m_mutex);
    if (const auto itor = m_subscriptionIndex.find(subscriptionRecordId);
        itor != m_subscriptionIndex.end())
    {
        return itor->second;
    }
    return nullptr;
}

map<const Topic*, weak_ptr<Subscription>, less<>> SubscriptionManager::getSubscriptions(const std::string& topicName)
{
    map<const Topic*, weak_ptr<Subscription>, less<>> result;
    const Topic*                                      topic = m_topicManager->getTopic(topicName);

    find(topic,
         [&result](const SubscriptionGroup& subscriptionGroup)
         {
             for (const auto& subscription: views::values(subscriptionGroup))
             {
                 result[subscription->getTopic()] = subscription;
             }
             return Subscriptions::ActionType::Continue;
         });

    return result;
}

size_t SubscriptionManager::countSubscriptions(
    const FunctionRef<bool(std::string_view, std::string_view)>& predicate)
{
    size_t count = 0;

    // Every subscription, including the flat exact ones (find("#") visits those too), found the
    // way a lookup finds it. The trailing wildcard names the whole tree; it is a filter the paying
    // callers already cache.
    find(m_topicManager->getTopic("#"),
         [&count, &predicate](const SubscriptionGroup& subscriptionGroup)
         {
             for (const auto& subscription: views::values(subscriptionGroup))
             {
                 const auto filter = subscription->getTopic()->fullName();
                 count += subscription->countClientSubscriptions(
                     [filter, &predicate](const std::string_view clientId)
                     {
                         return predicate(filter, clientId);
                     });
             }
             return Subscriptions::ActionType::Continue;
         });

    return count;
}
