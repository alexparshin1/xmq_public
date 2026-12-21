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

#include "ClientSessionData.h"
#include "server/MessageDelivery.h"
#include "storage/RedisStorage.h"

#include <optional>

namespace xmq {

class ClientSession;
class Server;
class ReliableMessageStore;

class PersistentClientSession
    : public ClientSessionData
    , public PersistentObject
{
public:
    // The owning server is immutable. Delivery destruction can call this while holding
    // the session lock, so it must not reacquire that lock through server().
    [[nodiscard]] ReliableMessageStore* reliableStore() const noexcept;
    /**
     * @brief Session initialization type.
     */
    enum class SessionInitType : uint8_t
    {
        New,      ///< Created new session.
        Restored, ///< Restored existing session.
        Error     ///< Couldn't load session.
    };

    enum class SessionStoreType : uint8_t
    {
        SessionData,
        SessionDataAndNodeLink
    };

    /**
     * @brief Constructor.
     * @param server Server.
     * @param connectMessageParameters Connect message parameters.
     * @param connectMessageProperties Connect message properties.
     */
    explicit PersistentClientSession(Server*                          server,
                                     const SConnectMessageParameters& connectMessageParameters,
                                     const SMessageProperties&        connectMessageProperties);

    /**
     * @brief Store session to Redis.
     * @remarks Asynchronously store session data, if exists, and link session data to its node.
     * @param sessionStoreType
     */
    void redisStoreSession(SessionStoreType sessionStoreType);


    /**
     * @brief Remove session from Redis.
     * @remarks Asynchronously remove session data, if exists, and unlink session data from its node.
     * @param clientId Client ID.
     * @param removeSessionMessages If true, then remove session messages.
     */
    void redisRemoveSession(const std::string& clientId, bool removeSessionMessages);

    /**
     * @brief Remove session from Redis.
     * @remarks Remove session data, if exists, and unlink session data from its node.
     * @param sessionData Session data.
     * @param removeSessionMessages If true, then remove session messages.
     */
    void redisRemoveSession(const sptk::Buffer& sessionData, bool removeSessionMessages);

    /**
     * @brief Destructor.
     */
    ~PersistentClientSession() override = default;

    bool load();

    /**
     * @brief The session's record, already fetched from Redis, for the next load() to use.
     *
     * The CONNECT path looks it up asynchronously so that no thread waits on Redis for it (see
     * Server::lookUpSessionThen()), and hands the answer over here; load() then takes it instead of
     * asking again. A null Variant is an answer too: no such session.
     */
    void setPrefetchedSession(sptk::Variant record)
    {
        m_prefetchedSession = std::move(record);
    }

    /**
     * @brief The session's queued messages and unreleased QoS 2 ids, already fetched from Redis.
     *
     * The startup restore fetches these for many sessions in one pipeline (see
     * ClientSessionManager::load()), and hands the answers over here before load() runs. Without
     * them, each session costs two more synchronous round trips - sixty thousand sessions spent
     * half a minute in round trips on a link whose Redis answered every command in a microsecond.
     */
    void setPrefetchedMessages(RedisStorage::RedisFields messages)
    {
        m_prefetchedMessages = std::move(messages);
    }

    void setPrefetchedQos2Keys(std::vector<std::string> keys)
    {
        m_prefetchedQos2Keys = std::move(keys);
    }

    void persist();
    void unpersist();

    /**
     * @brief Another cluster node takes this session over: from now on this one writes nothing of it
     *        to Redis, where its state is the other node's.
     */
    void markReleased()
    {
        m_released = true;
    }

    /**
     * @brief The CONNECT this session carries has claimed the session from the cluster already.
     */
    void setClaimedForCluster()
    {
        m_claimedForCluster = true;
    }

    /**
     * @return True once setClaimedForCluster() has been called.
     */
    [[nodiscard]] bool isClaimedForCluster() const
    {
        return m_claimedForCluster.load();
    }

    /**
     * @return True once markReleased() has been called.
     */
    [[nodiscard]] bool isReleased() const
    {
        return m_released.load();
    }

    /**
     * @brief Whether this session's record has a Redis lane: only a session that ran initSession()
     *        has one, as its old m_redisConnection was assigned there. A clean session has none.
     */
    [[nodiscard]] bool hasPersistentSessionStorage() const noexcept
    {
        return lane() && m_sessionInitialized;
    }

    bool initSession(const std::string& clientId, bool cleanSession);

    /**
     * @brief Initialize session.
     * @param serverNodeName           Server node ID.
     * @param clientId               Session's client ID.
     * @param cleanSession           Clean session flag.
     * @param onMessage              Callback executed for each loaded message.
     * @return Session init type: new or restored.
     */
    virtual SessionInitType initSession(const std::string& serverNodeName,
                                        const std::string& clientId, bool cleanSession, const std::function<void(const std::shared_ptr<MessageDelivery>&)>& onMessage);

    void pack(sptk::Buffer& buffer) override;
    void unpack(const sptk::Buffer& sourceData) override;
    void unpack(const sptk::Buffer& sourceData, std::string& nodeName, std::string& clientId, ProtocolVersion& protocolVersion, Destinations& destinations);
    void storeRecordAsync(const std::function<void()>& callback) override;

    RecordId recordId() const override
    {
        return 0;
    }

    SStorage storage() const override
    {
        return nullptr;
    }

    void subscribedTo(const std::shared_ptr<Subscription>& subscription, Qos qos, SubscriptionOptions subscriptionOptions) override;
    void unsubscribedFrom(const Subscription& subscription) override;

private:
    std::optional<sptk::Variant>        m_prefetchedSession; ///< See setPrefetchedSession(); consumed by the next lookup.
    std::optional<RedisStorage::RedisFields> m_prefetchedMessages;
    std::optional<std::vector<std::string>>           m_prefetchedQos2Keys;
    bool m_restoringSubscriptions {false}; ///< Replay already-durable metadata without rewriting partial state.
    bool                                m_sessionInitialized {false}; ///< Set once initSession() gave this session a Redis lane; see redisStoreSession().
    std::atomic_bool                    m_released {false};  ///< See markReleased().
    std::atomic_bool                    m_claimedForCluster {false}; ///< See setClaimedForCluster().
};

} // namespace xmq
