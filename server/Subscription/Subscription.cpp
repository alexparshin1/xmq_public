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

#include "Subscription.h"
#include "Server.h"
#include "Cluster/Cluster.h"
#include "SessionSubscription.h"

#include <ranges>
#include <utility>

using namespace std;
using namespace sptk;
using namespace xmq;

atomic_uint32_t Subscription::m_serial;

std::shared_ptr<Subscription> Subscription::create(Server* server, const Topic* topic, SubscriptionGroup& subscriptionGroup)
{
    auto subscription = make_shared<Subscription>(server, topic, subscriptionGroup);
    return subscription;
}

std::shared_ptr<Subscription> Subscription::create(Server* server, const Topic* topic)
{
    return make_shared<Subscription>(server, topic);
}

Subscription::Subscription(Server* server, const Topic* topic, SubscriptionGroup& subscriptionGroup)
    : m_topic(topic)
      , m_subscriptionGroup(&subscriptionGroup)
      , m_server(server)
{
    ++m_serial;
}

Subscription::Subscription(Server* server, const Topic* topic)
    : m_topic(topic)
      , m_server(server)
{
    ++m_serial;
}

Subscription::~Subscription()
{
    if (auto* topic = const_cast<Topic*>(m_topic))
    {
        topic->setSubscription({});
    }
}

void Subscription::addSubscriptionClient(const std::shared_ptr<ISubscriptionClient>& subscriptionClient,
                                         const Qos                                   qos,
                                         const uint32_t                              subscriptionId,
                                         const SubscriptionOptions                   subscriptionOptions)
{
    if (subscriptionClient != nullptr)
    {
        bool       wasEffective = false;
        bool       isEffective = false;
        const bool effectiveClient = subscriptionClient->getUsername() != "cluster";
        {
            const unique_lock lock(m_mutex);
            wasEffective = m_effectiveClients != 0;

            const SSubscription self = dynamic_pointer_cast<Subscription>(shared_from_this());
            const auto          sessionSubscription = SessionSubscription::create(subscriptionClient, self, qos, subscriptionOptions, subscriptionId);
            const bool          isNew = m_clients.addClient(subscriptionClient.get(), sessionSubscription);
            if (isNew && effectiveClient)
            {
                ++m_effectiveClients;
            }
            isEffective = m_effectiveClients != 0;
        }
        if (wasEffective != isEffective && !m_server->isStopping())
        {
            if (const auto cluster = m_server->getCluster())
            {
                cluster->updateLocalSubscription(fullName(), isEffective);
            }
        }
    }
}

void Subscription::addSubscriptionClient(const SSessionSubscription& sessionSubscription, const std::shared_ptr<ISubscriptionClient>& subscriptionClient)
{
    if (subscriptionClient != nullptr)
    {
        bool       wasEffective = false;
        bool       isEffective = false;
        const bool effectiveClient = subscriptionClient->getUsername() != "cluster";
        {
            const unique_lock lock(m_mutex);
            wasEffective = m_effectiveClients != 0;
            const bool isNew = m_clients.addClient(subscriptionClient.get(), sessionSubscription);
            if (isNew && effectiveClient)
            {
                ++m_effectiveClients;
            }
            isEffective = m_effectiveClients != 0;
        }
        if (wasEffective != isEffective && !m_server->isStopping())
        {
            if (const auto cluster = m_server->getCluster())
            {
                cluster->updateLocalSubscription(fullName(), isEffective);
            }
        }
    }
}

void Subscription::drainDeclaredQueue(const std::shared_ptr<ISubscriptionClient>& joiningMember)
{
    if (!isShared() || !joiningMember || joiningMember->isDeclaredSubscription())
    {
        return;
    }
    vector<shared_ptr<ISubscriptionClient>> declaredMembers;
    {
        const shared_lock lock(m_mutex);
        m_clients.for_each([&declaredMembers](ISubscriptionClient* client, const SSessionSubscription& subscription)
                           {
                               if (client != nullptr && client->isDeclaredSubscription())
                               {
                                   // Keep the declared member alive; the callback is made outside
                                   // the subscription lock.
                                   if (auto owner = subscription->clientSession())
                                   {
                                       declaredMembers.push_back(std::move(owner));
                                   }
                               }
                           });
    }
    for (const auto& declaredMember: declaredMembers)
    {
        declaredMember->onSharedMemberJoined(*this, joiningMember);
    }
}
void Subscription::removeSubscriptionClient(ISubscriptionClient* subscriptionClient)
{
    if (subscriptionClient)
    {
        bool       wasEffective = false;
        bool       isEffective = false;
        const bool effectiveClient = subscriptionClient->getUsername() != "cluster";
        {
            const unique_lock lock(m_mutex);
            wasEffective = m_effectiveClients != 0;
            if (m_clients.removeClient(subscriptionClient) && effectiveClient && m_effectiveClients > 0)
            {
                --m_effectiveClients;
            }
            isEffective = m_effectiveClients != 0;
        }
        if (wasEffective != isEffective && !m_server->isStopping())
        {
            if (const auto cluster = m_server->getCluster())
            {
                cluster->updateLocalSubscription(fullName(), isEffective);
            }
        }
    }
}

void Subscription::removeSubscriptionClients()
{
    bool                         wasEffective;
    vector<SSessionSubscription> detached;
    {
        const unique_lock lock(m_mutex);
        wasEffective = m_effectiveClients != 0;
        m_effectiveClients = 0;
        m_clients.takeAll(detached);
    }
    detached.clear();
    if (wasEffective && !m_server->isStopping())
    {
        if (const auto cluster = m_server->getCluster())
        {
            cluster->updateLocalSubscription(fullName(), false);
        }
    }
}

vector<shared_ptr<ISubscriptionClient>> Subscription::getClientSessions(const std::string& matchClientSessions) const
{
    vector<shared_ptr<ISubscriptionClient>> subscribedClients;

    const shared_lock lock(m_mutex);
    RegularExpression filter(matchClientSessions);

    m_clients.for_each(
        [&subscribedClients, &filter, &matchClientSessions](const ISubscriptionClient* client, const auto& sessionSubscription)
        {
            if (matchClientSessions.empty() || filter.m(client->getClientId()))
            {
                subscribedClients.push_back(sessionSubscription->clientSession());
            }
        });

    return subscribedClients;
}

std::vector<shared_ptr<cluster::ServerNode>> Subscription::getClusterNodes() const
{
    vector<shared_ptr<cluster::ServerNode>> clusterNodes;

    const shared_lock lock(m_mutex);

    for (const auto& clusterNode: m_clusterNodes)
    {
        clusterNodes.push_back(clusterNode);
    }

    return clusterNodes;
}

void Subscription::matchSessionsForDelivery(const PublishMessage&                                   publishMessage,
                                            mqtt::SubscriptionIds&                                  deliverToSessions,
                                            cluster::NodeSet&                                       deliverToClusterNodes,
                                            bool&                                                   dynamicRoute,
                                            const MessageDomain                                     domain,
                                            const std::function<bool(const ISubscriptionClient*)>& allowed)
{
    // A shared subscription picks a different client per message (round-robin), so its route can't
    // be memorised by topic.
    if (isShared())
    {
        dynamicRoute = true;
    }

    // A retained publication with an empty payload clears the stored value, but it is still a
    // publication. In particular, cluster subscribers must receive it to clear their own copy.

    // Who may be handed this message at all. Shared and not: a shared subscription offers the
    // message to the next member that passes, rather than to the next member.
    const auto topicName = publishMessage.destination()->fullName();
    auto eligible = [this, &publishMessage, &dynamicRoute, &allowed, &topicName](const ISubscriptionClient* clientSession, const SSessionSubscription& subscription)
    {
        // One of the links between two nodes carries a topic. A shared subscription has members, not
        // topics, behind the link, and is on the first one only.
        if (!isShared() && !clientSession->carriesTopic(topicName))
        {
            return false;
        }
        if (allowed && !allowed(clientSession))
        {
            return false;
        }
        if (subscription->options().m_noLocal)
        {
            // Membership depends on the publisher's client id, so this route can't be memoised.
            dynamicRoute = true;
            if (publishMessage.getSender() == clientSession->getClientId())
            {
                return false;
            }
        }
        // Not to a bridge or cluster link if the message came from another node: it goes back
        // nowhere it came from, and the node it came from has delivered it there already.
        return clientSession->bridgeOrigin().empty() || publishMessage.getSourceNode().empty();
    };

    // A shared subscription goes with what it hands a member, to hand it to another if the member's
    // session ends before acknowledging it.
    const auto sharedSubscription = isShared() ? weak_from_this() : weak_ptr<Subscription>();

    // XMQ has always sent at the QoS the subscriber was granted. With upgrade_outgoing_qos off,
    // the publisher's QoS is the ceiling instead: a QoS 0 publication need not burden a QoS 1
    // subscriber with acknowledgements it never promised to send. A subscription without a server
    // keeps the old behaviour. Cluster shares use their own QoS and are not capped here.
    const auto upgradeOutgoingQos = m_server == nullptr ||
                                    m_server->getSettings()->m_server_limits.m_upgrade_outgoing_qos.asBool();
    const auto outgoingQos = [&](Qos granted)
    {
        return !upgradeOutgoingQos && granted > publishMessage.getQos() ? publishMessage.getQos() : granted;
    };

    auto addToDeliverToSessions = [&deliverToSessions, &sharedSubscription, &outgoingQos](const ISubscriptionClient*, const SSessionSubscription& subscription)
    {
        const auto* clientSubscriptionDetails = subscription.get();
        deliverToSessions.add(subscription->clientSession(), outgoingQos(clientSubscriptionDetails->qos()),
                              clientSubscriptionDetails->subscriptionId(), clientSubscriptionDetails->options(), sharedSubscription);
    };

    const shared_lock lock(m_mutex);

    if (isShared())
    {
        // A real member, or a cluster link with real members behind it, always gets the message
        // before a declared subscription's own queue does.
        const auto offerToNext = [&](const auto& offer, const bool declaredOnly)
        {
            bool chosen = false;
            m_clients.for_next(
                [&chosen, &offer](const ISubscriptionClient* clientSession, const SSessionSubscription& subscription)
                {
                    chosen = true;
                    offer(clientSession, subscription);
                },
                [&eligible, &chosen, declaredOnly](const ISubscriptionClient* clientSession, const SSessionSubscription& subscription)
                {
                    if (clientSession->isDeclaredSubscription() != declaredOnly)
                    {
                        return false;
                    }
                    if (!eligible(clientSession, subscription))
                    {
                        return false;
                    }
                    // Marked on the first eligible attempt, cleared by the caller through chosen.
                    return true;
                });
            return chosen;
        };
        const auto offerLocalOnly = [&](const ISubscriptionClient* clientSession, const SSessionSubscription& subscription)
        {
            addToDeliverToSessions(clientSession, subscription);
        };
        const auto offerLocalOrCluster = [this, &deliverToSessions, &addToDeliverToSessions]
            (const ISubscriptionClient* clientSession, const SSessionSubscription& subscription)
        {
            if (!clientSession->isClusterLink())
            {
                addToDeliverToSessions(clientSession, subscription);
                return;
            }
            const auto* details = subscription.get();
            deliverToSessions.addClusterShare(subscription->clientSession(), details->qos(), details->subscriptionId(),
                                              details->options(), fullName(), weak_from_this());
        };

        // One recipient in the whole cluster, chosen by the node the message entered through.
        if (publishMessage.isFromCluster())
        {
            // Chosen elsewhere: one of this node's members only when the subscription was assigned
            // here. Otherwise a member was served on the node that chose, or on another one.
            if (publishMessage.isAssignedClusterShare(fullName()))
            {
                if (!offerToNext(offerLocalOnly, false))
                {
                    (void) offerToNext(offerLocalOnly, true);
                }
            }
        }
        else
        {
            // Chosen here. A cluster link stands for the members on the node behind it; choosing it
            // assigns the subscription to that node, which is told so with the message.
            if (!offerToNext(offerLocalOrCluster, false))
            {
                (void) offerToNext(offerLocalOrCluster, true);
            }
        }
    }
    else
    {
        m_clients.for_each([&eligible, &addToDeliverToSessions](ISubscriptionClient* clientSession, const SSessionSubscription& subscription)
                           {
                               if (eligible(clientSession, subscription))
                               {
                                   addToDeliverToSessions(clientSession, subscription);
                               }
                           });
    }

    if (!m_clusterNodes.empty())
    {
        for (const auto& clusterNode: m_clusterNodes)
        {
            deliverToClusterNodes.insert(clusterNode);
        }
    }
}

void Subscription::clearTopic()
{
    const unique_lock lock(m_mutex);
    m_topic = nullptr;
}

bool Subscription::empty() const
{
    const shared_lock lock(m_mutex);
    return m_clients.empty();
}

size_t Subscription::clientCount() const
{
    const shared_lock lock(m_mutex);
    return m_clients.size();
}

size_t Subscription::countClientSubscriptions(const FunctionRef<bool(std::string_view)>& predicate) const
{
    const shared_lock lock(m_mutex);

    size_t count = 0;
    m_clients.for_each([&count, &predicate](const ISubscriptionClient* client, const SSessionSubscription&)
                       {
                           if (predicate(client->getClientId()))
                           {
                               ++count;
                           }
                       });
    return count;
}

SessionSubscription* Subscription::sessionSubscription(const shared_ptr<ISubscriptionClient>& subscriptionClient) const
{
    return m_clients.getSubscription(subscriptionClient.get()).get();
}

String Subscription::toString() const
{
    std::stringstream output;

    output << "path='" << name() << "'";

    return output.str();
}

void Subscription::addClusterNode(const std::shared_ptr<cluster::ServerNode>& clusterNode)
{
    const unique_lock lock(m_mutex);
    m_clusterNodes.insert(clusterNode);
}

void Subscription::removeClusterNode(const shared_ptr<cluster::ServerNode>& clusterNode)
{
    const unique_lock lock(m_mutex);
    m_clusterNodes.erase(clusterNode);
}
