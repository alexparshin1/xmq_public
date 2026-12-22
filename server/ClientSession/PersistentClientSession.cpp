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

#include "PersistentClientSession.h"
#include "server/ReliableMessageStore.h"
#include "ClientSession.h"
#include "Server.h"
#include "storage/MessageDeliveryPacker.h"
#include "storage/StorageBackend.h"

#include <future>
#include <ranges>

using namespace std;
using namespace sptk;
using namespace xmq;

namespace {

// The storage backend doesn't exist when persistence is disabled.
SStorageBackend sessionBackend(const Server* server)
{
    return server->getStorageBackend();
}

} // namespace

ReliableMessageStore* PersistentClientSession::reliableStore() const noexcept
{
    return serverUnlocked().reliableMessageStore();
}

PersistentClientSession::PersistentClientSession(Server*                          server,
                                                 const SConnectMessageParameters& connectMessageParameters,
                                                 const SMessageProperties&        connectMessageProperties)
    : ClientSessionData(server, connectMessageParameters, connectMessageProperties)
    , PersistentObject(sessionBackend(server))
{
}

void PersistentClientSession::redisStoreSession(SessionStoreType sessionStoreType)
{
    if (m_released || m_restoringSubscriptions) return;
    if (auto* store = server().reliableMessageStore(); store && !isCleanSession())
    {
        try
        {
            // Raw Redis commands must never share the pool's synchronous socket: executeCommand
            // has no internal lock. Stage metadata on the reliable store's serialized connection,
            // together with retained deliveries when this is a SUBSCRIBE transaction.
            unique_ptr<ReliableMessageStore::Transaction> own;
            auto* transaction = ReliableMessageStore::Transaction::current();
            if (!transaction)
            {
                own = make_unique<ReliableMessageStore::Transaction>(*store);
                transaction = own.get();
            }
            Buffer data;
            pack(data);
            transaction->put(storage::key(RecordKind::Session, {getClientId()}), data);
            transaction->onRollback([store] { store->invalidate(); });
            if (sessionStoreType == SessionStoreType::SessionDataAndNodeLink)
            {
                transaction->put(storage::key(RecordKind::NodeSession, {server().getNodeName(), getClientId()}), Buffer());
            }
            if (own) own->commit();
        }
        catch (...)
        {
            store->invalidate();
            throw;
        }
        return;
    }
    // A session that has not run initSession() has no persistent session state yet: a clean
    // session keeps no session record, and storage access for it only starts if the session is
    // (re)initialised as persistent.
    const auto storage = backend();
    if (!storage || !m_sessionInitialized) return;
    const auto   clientId = string(getClientId());
    const auto   sessionKey = storage::key(RecordKind::Session, {clientId});
    Buffer       sessionData;
    pack(sessionData);
    if (sessionStoreType == SessionStoreType::SessionDataAndNodeLink)
    {
        // The record and its node link travel together on the session's ordering lane, so the
        // link can never land before the record it names.
        const vector<BatchItem> batch {{sessionKey, sessionData},
                                       {storage::key(RecordKind::NodeSession, {server().getNodeName(), clientId}), RecordData()}};
        storage->writeBatch(batch);
        return;
    }
    storage->put(sessionKey, sessionData);
}

void PersistentClientSession::redisRemoveSession(const Buffer& sessionData, const bool removeSessionMessages)
{
    const auto storage = backend();
    if (!storage)
    {
        return;
    }

    string              nodeName;
    string              clientId;
    ProtocolVersion     protocolVersion;
    vector<Destination> destinations;
    unpack(sessionData, nodeName, clientId, protocolVersion, destinations);

    // The record, the inbound QoS 2 ids that are meaningless without it, and the cluster
    // ownership marker: with the session gone, there is nothing left to own, and leaving the
    // marker made Redis grow one key per connect. The node link goes with the node it was
    // written under.
    storage->erase(storage::key(RecordKind::Session, {clientId}));
    storage->erase(storage::key(RecordKind::SessionOwner, {clientId}));

    vector<RecordKey> qos2Keys;
    storage->forEach(storage::keyPrefix(RecordKind::SessionQos2, {clientId}),
                     [&qos2Keys](const RecordKey& key, const RecordData&)
                     {
                         qos2Keys.push_back(key);
                     });
    if (!qos2Keys.empty())
    {
        storage->eraseBatch(qos2Keys);
    }

    if (removeSessionMessages)
    {
        vector<RecordKey> messageKeys;
        storage->forEach(storage::keyPrefix(RecordKind::SessionMessage, {clientId}),
                         [&messageKeys](const RecordKey& key, const RecordData&)
                         {
                             messageKeys.push_back(key);
                         });
        if (!messageKeys.empty())
        {
            storage->eraseBatch(messageKeys);
        }
    }

    if (!nodeName.empty())
    {
        storage->erase(storage::key(RecordKind::NodeSession, {nodeName, clientId}));
    }
}

void PersistentClientSession::redisRemoveSession(const string& clientId, bool removeSessionMessages)
{
    if (m_released)
    {
        return;
    }

    const auto storage = server().getStorageBackend();
    if (!storage)
    {
        return;
    }

    // The session is kept alive for the callback: a clean session's record is removed while the
    // session may already be on its way out.
    const auto session = static_pointer_cast<PersistentClientSession>(shared_from_this());
    storage->get(storage::key(RecordKind::Session, {clientId}),
                 [session, removeSessionMessages](const optional<RecordData>& record)
                 {
                     if (!record)
                     {
                         return;
                     }
                     const Buffer sessionData(record->c_str(), record->bytes());
                     session->redisRemoveSession(sessionData, removeSessionMessages);
                 });
}

PersistentClientSession::SessionInitType
PersistentClientSession::initSession(const string&                                             serverNodeName,
                                     const std::string&                                        clientId,
                                     const bool                                                cleanSession,
                                     const function<void(const shared_ptr<MessageDelivery>&)>& onMessage)
{
    if (!onMessage)
    {
        throw Exception("Invalid (null) onMessage callback");
    }

    const auto storage = backend();
    if (!storage)
    {
        return SessionInitType::New;
    }
    // This flag stands in for the old m_redisConnection assignment and gates session writes and
    // removal: a clean session that never ran initSession() keeps no session record.
    m_sessionInitialized = true;

    // Find the session. A CONNECT has normally looked it up already, without any thread waiting
    // on the backend for it (Server::lookUpSessionThen()), and left the answer here. Otherwise
    // it is asked for now, and this thread waits with a bound.
    string sessionRecord;
    if (m_prefetchedSession)
    {
        if (!m_prefetchedSession->isNull())
        {
            const auto buffer = m_prefetchedSession->asBuffer();
            sessionRecord.assign(buffer.c_str(), buffer.bytes());
        }
        m_prefetchedSession.reset();
    }
    else
    {
        auto answer = make_shared<promise<optional<RecordData>>>();
        auto future = answer->get_future();
        storage->get(storage::key(RecordKind::Session, {clientId}),
                     [answer](const optional<RecordData>& record)
                     {
                         answer->set_value(record);
                     });
        if (constexpr auto lookupTimeout = chrono::seconds(10); future.wait_for(lookupTimeout) != future_status::ready)
        {
            throw Exception("Storage did not answer the session lookup for " + clientId);
        }
        if (const auto record = future.get())
        {
            sessionRecord.assign(record->c_str(), record->bytes());
        }
    }
    const auto sessionInitType = sessionRecord.empty() ? SessionInitType::New : SessionInitType::Restored;

    if (sessionInitType == SessionInitType::New)
    {
        if (!cleanSession)
        {
            // New session: create session data and include it in the node's session set - queued,
            // not waited for.
            //
            // This runs on an authentication thread, and nothing the client is owed depends on
            // these two writes: the CONNACK's session-present flag comes from the lookup above,
            // which is the one round trip that has to be synchronous. Waiting for them cost two
            // thirds of the thread's time per connection, and the pool in front of these threads
            // is bounded (MaxQueuedAuthentications): a 20K persistent-session run filled it in
            // half a second and the broker refused 6562 of 20000 connections outright, reporting
            // "Server not available" to each.
            //
            // Ordering is safe. Every later write for this session goes through this same
            // lane - redisStoreSession() queues on it - and a connection performs its queued
            // operations in order on one worker thread, so a subscription stored a millisecond
            // later still lands after the session record it belongs to.
            Buffer sessionData;
            pack(sessionData);
            if (auto* store = server().reliableMessageStore())
            {
                ReliableMessageStore::Transaction transaction(*store);
                transaction.put(storage::key(RecordKind::Session, {clientId}), sessionData);
                transaction.put(storage::key(RecordKind::NodeSession, {serverNodeName, clientId}), Buffer());
                transaction.commit();
                return sessionInitType;
            }
            const vector<BatchItem> batch {{storage::key(RecordKind::Session, {clientId}), sessionData},
                                           {storage::key(RecordKind::NodeSession, {serverNodeName, clientId}), RecordData()}};
            storage->writeBatch(batch);
        }
        return sessionInitType;
    }

    // Session exists, continue:

    string          oldNodeName;
    string          clientIdStr;
    ProtocolVersion protocolVersion;
    Destinations    destinations;
    unpack(Buffer(sessionRecord.c_str(), sessionRecord.size()), oldNodeName, clientIdStr, protocolVersion, destinations);

    if (cleanSession)
    {
        if (!oldNodeName.empty())
        {
            try
            {
                redisRemoveSession(clientId, true);
            }
            catch (const Exception& e)
            {
                server().logMessage(LogSubject::SessionErrors, LogPriority::Error, std::string(e.what()) + ".");
            }
        }
        return SessionInitType::New;
    }

    auto*      store = server().reliableMessageStore();
    const bool restoredFromNodeSet = m_prefetchedMessages.has_value();
    try
    {
        if (store)
        {
            // Startup prefetch came from the recovered discovery set itself. A live CONNECT
            // instead repairs/confirms membership before any restored subscription is visible.
            if (!restoredFromNodeSet)
            {
                ReliableMessageStore::Transaction transaction(*store);
                transaction.put(storage::key(RecordKind::NodeSession, {serverNodeName, clientId}), Buffer());
                transaction.commit();
            }
        }
        else if (oldNodeName != serverNodeName)
        {
            Buffer sessionData;
            pack(sessionData);
            if (!oldNodeName.empty())
            {
                storage->erase(storage::key(RecordKind::NodeSession, {oldNodeName, clientId}));
            }
            const vector<BatchItem> batch {{storage::key(RecordKind::NodeSession, {serverNodeName, clientId}), RecordData()},
                                           {storage::key(RecordKind::Session, {clientId}), sessionData}};
            storage->writeBatch(batch);
        }
    }
    catch (const Exception& e)
    {
        if (store) throw;
        server().logMessage(LogSubject::SessionErrors, LogPriority::Error, std::string(e.what()) + ".");
    }

    const auto self = dynamic_pointer_cast<ClientSession>(shared_from_this());
    {
        // These subscriptions are already in the durable record. Rewriting it during replay
        // would both fsync once per topic and temporarily replace the full record with a prefix.
        m_restoringSubscriptions = store != nullptr;
        struct ResetFlag { bool& value; ~ResetFlag() { value = false; } } reset {m_restoringSubscriptions};
        for (const auto& destination: destinations)
            (void) server().subscribeClient(self, destination);
    }
    if (store && (!restoredFromNodeSet || oldNodeName != serverNodeName))
    {
        // Only pack after the entire subscription set has been installed. CONNECT may change
        // protocol/session options, but a crash during replay must retain the old full record.
        Buffer sessionData;
        pack(sessionData);
        ReliableMessageStore::Transaction transaction(*store);
        transaction.put(storage::key(RecordKind::Session, {clientId}), sessionData);
        transaction.commit();
    }

    // Load session message records - all of this session's messages. The startup restore has
    // already fetched them, together with the QoS 2 ids below, in a pipeline shared by thousands
    // of sessions; a connecting client has not, and pays the two round trips.
    RecordFields sessionMessageMap;
    if (m_prefetchedMessages)
    {
        sessionMessageMap = std::move(*m_prefetchedMessages);
        m_prefetchedMessages.reset();
    }
    else
    {
        storage->forEach(storage::keyPrefix(RecordKind::SessionMessage, {clientId}),
                         [&sessionMessageMap](const RecordKey& key, const RecordData& data)
                         {
                             const auto parsed = storage::parseKey(key);
                             if (parsed.parts.size() == 2)
                             {
                                 sessionMessageMap.emplace(parsed.parts[1], data);
                             }
                         });
    }

    vector<RecordId> recordIds(sessionMessageMap.size());
    ranges::transform(sessionMessageMap | views::keys, recordIds.begin(),
                      [](const string& recordId)
                      {
                          return std::stoll(recordId);
                      });
    ranges::sort(recordIds);

    for (const auto recordId: recordIds)
    {
        const auto& record = sessionMessageMap.at(to_string(recordId));
        auto        messageDelivery = make_shared<MessageDelivery>(self, record);
        onMessage(messageDelivery);
    }

    // Restore the inbound QoS 2 packet ids still awaiting PUBREL. Without these, a PUBLISH the
    // client repeats after the session moves here would be delivered a second time.
    std::vector<std::string> unreleasedKeys;
    if (m_prefetchedQos2Keys)
    {
        unreleasedKeys = std::move(*m_prefetchedQos2Keys);
        m_prefetchedQos2Keys.reset();
    }
    else
    {
        storage->forEach(storage::keyPrefix(RecordKind::SessionQos2, {clientId}),
                         [&unreleasedKeys](const RecordKey& key, const RecordData&)
                         {
                             const auto parsed = storage::parseKey(key);
                             if (parsed.parts.size() == 2)
                             {
                                 unreleasedKeys.push_back(parsed.parts[1]);
                             }
                         });
    }
    vector<MessageId> unreleasedQos2Ids;
    unreleasedQos2Ids.reserve(unreleasedKeys.size());
    for (const auto& unreleasedKey: unreleasedKeys)
    {
        unreleasedQos2Ids.push_back(static_cast<MessageId>(stoul(unreleasedKey)));
    }
    self->restoreQos2ReceiveIds(unreleasedQos2Ids);

    return SessionInitType::Restored;
}

void PersistentClientSession::pack(Buffer& buffer)
{
    startPacking(buffer);

    // A copy, held for the whole pack. getClientId() returns a reference to a member whose
    // shared_lock is released before the caller ever reads through it, so a reconnect writing the
    // client id on another thread would free the characters mid-write.
    const std::string clientId = getClientId();

    write(getNodeName());
    write(clientId);
    write(static_cast<uint8_t>(getProtocolVersion()));

    // Read under the lock, not through getSubscribedTo(): that returns a reference to the map and
    // releases its lock before the caller ever walks it. Meanwhile clearSessionUnlocked() calls
    // m_subscribedTo.clear() while holding the same mutex, so an unlocked walk here iterates map
    // nodes as they are being freed - which corrupts the heap rather than failing cleanly.
    const std::shared_lock subscriptionsLock(m_mutex);

    const auto& subscriptions = getSubscribedToUnlocked();
    write(static_cast<uint16_t>(subscriptions.size()));
    for (const auto& [subscription, qos, subscriptionOptions]: subscriptions | views::values)
    {
        write(subscription->fullName());
        write(static_cast<uint8_t>(qos));
    }
}

void PersistentClientSession::unpack(const Buffer& sourceData)
{
    string          nodeName;
    string          clientId;
    ProtocolVersion protocolVersion;
    Destinations    destinations;
    unpack(sourceData, nodeName, clientId, protocolVersion, destinations);
    setNodeName(nodeName);
    setClientId(clientId);
    setProtocolVersion(protocolVersion);

    const auto self = dynamic_pointer_cast<ClientSession>(shared_from_this());
    for (const auto& destination: destinations)
    {
        (void) server().subscribeClient(self, destination);
    }
}

void PersistentClientSession::unpack(const Buffer& sourceData, std::string& nodeName, std::string& clientId,
                                     ProtocolVersion& protocolVersion, Destinations& destinations)
{
    startUnpacking({sourceData.c_str(), sourceData.size()});
    read(nodeName);
    read(clientId);
    read(*reinterpret_cast<uint8_t*>(&protocolVersion));

    destinations.clear();
    uint16_t subscriptionCount;
    read(subscriptionCount);
    for (size_t i = 0; i < subscriptionCount; ++i)
    {
        string subscriptionName;
        read(subscriptionName);
        uint8_t qos;
        read(qos);

        const auto* topic = server().getTopic(subscriptionName);
        destinations.emplace_back(topic, SubscriptionOptions(qos));
    }
}

void PersistentClientSession::storeRecordAsync(const function<void()>&)
{
    if (m_released)
    {
        return;
    }
    if (const auto storage = server().getStorageBackend())
    {
        Buffer buffer;
        pack(buffer);
        // The bare put keeps the record without touching the node's session set: the link is
        // made when the session is first stored, and survives a rewrite of the record.
        storage->put(storage::key(RecordKind::Session, {getClientId()}), buffer);
    }
}

bool PersistentClientSession::load()
{
    const string clientId(getClientId());
    if (isCleanSession())
    {
        // A clean session keeps no persistent state, so there is nothing to load. Any stale session
        // left in Redis (possibly by another cluster node, whose release leaves the record behind)
        // is removed asynchronously, off the connecting reactor thread.
        redisRemoveSession(clientId, true);
        return false;
    }
    return initSession(clientId, isCleanSession());
}

void PersistentClientSession::persist()
{
    if (m_released)
    {
        return;
    }
    if (isCleanSession())
    {
        redisRemoveSession(getClientId(), true);
        return;
    }

    initSession(getClientId(), false);
}

void PersistentClientSession::unpersist()
{
    if (m_sessionInitialized)
    {
        redisRemoveSession(getClientId(), true);
    }
}

bool PersistentClientSession::initSession(const string& clientId, const bool cleanSession)
{
    auto persistentDataLoaded = false;
    try
    {
        const auto clientSession = dynamic_pointer_cast<ClientSession>(shared_from_this());

        const auto sessionInitType = initSession(server().getNodeName(), clientId, cleanSession, [this](const SMessageDelivery& messageDelivery)
                                                 {
                                                     SMessageDispatch messageDispatch = dynamic_pointer_cast<MessageDispatch>(messageDelivery);
                                                     restoreMessageDelivery(messageDispatch);
                                                 });


        if (sessionInitType == SessionInitType::Restored && !cleanSession)
        {
            persistentDataLoaded = sessionInitType == SessionInitType::Restored;
        }
    }
    catch (const Exception& exception)
    {
        if (server().reliableMessageStore()) throw;
        server().logMessage(LogSubject::SessionErrors, LogPriority::Error, [message = exception.what()]
                            {
                                return format("PersistentClientSession::getPersistentData: {}.", message);
                            });
    }

    return persistentDataLoaded;
}

void PersistentClientSession::subscribedTo(const std::shared_ptr<Subscription>& subscription, const Qos qos, const SubscriptionOptions subscriptionOptions)
{
    ClientSessionData::subscribedTo(subscription, qos, subscriptionOptions);
    redisStoreSession(SessionStoreType::SessionData);
}

void PersistentClientSession::unsubscribedFrom(const Subscription& subscription)
{
    ClientSessionData::unsubscribedFrom(subscription);
    redisStoreSession(SessionStoreType::SessionData);
}
