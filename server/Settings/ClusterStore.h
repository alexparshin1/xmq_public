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

#pragma once

#include "base/xmq.h"

#include <sptk5/cdatabase>
#include <sptk5/cutils>

#include <memory>
#include <optional>

namespace xmq {

class CListener;

/**
 * @brief Normalises a listener for the JSON a node row carries beside the detail table.
 *
 * That text is the mirror an older build reads - the detail table is newer than they are - and
 * their schema validates it against enumerations this build leaves open. `proxy_protocol` is the
 * one that bites: empty is not "none" to them but a value they refuse, and a node whose row does
 * not load does not start. The mirror therefore carries what this build would apply, spelled out.
 *
 * `enable` is normalised for the same reason in the other direction: an absent boolean is written
 * as false, which would come back as a listener turned off in a mirror only meant to be read.
 */
XMQ_EXPORT void normalizeStoredListener(CListener& listener);

/**
 * @brief The cluster's own configuration, in the shared SQL database.
 *
 * The settings that describe a cluster rather than a machine - the storage every node works
 * against, the accounts database, the cluster's switches, and which nodes have been declared -
 * cannot live in a file that is copied from machine to machine. They are shared data, and a
 * shared SQL database is where they belong: one row per node in `xmq_cluster_node`, keyed by the node's
 * GUID, and its columns are the settings.
 *
 * Redis is not replaced by this: membership, leases, sessions and retained messages are written
 * several times per lease and stay there. What is here is what an administrator edits and what
 * has to survive a restart of every node.
 *
 * PostgreSQL and MySQL only. SQLite is not a cluster database: the file belongs to one machine,
 * and a cluster of nodes sharing it does not exist.
 */
class XMQ_EXPORT ClusterStore
{
public:
    /// One declared node, as the database holds it.
    struct Node
    {
        sptk::String m_nodeId;          ///< The node's GUID, as kept in `xmq_node.id`.
        sptk::String m_name;            ///< For people, unique in the cluster.
        sptk::String m_hostPort;        ///< The TLS address other nodes link to.
        sptk::String m_state;           ///< Standalone, Joining, Failed, Retired or Removed.
        sptk::String m_lastError;       ///< Why the last attempt ended as it did.
        sptk::String m_redisUri;        ///< The storage the cluster works against.
        sptk::String m_databaseUri;     ///< The accounts database every node shares.
        bool         m_clusterEnabled {false};
        int          m_leaseSeconds {0};///< 0 means the default, as in cluster.lease_seconds.
        int          m_links {0};       ///< 0 means the default, as in cluster.links.
        sptk::String m_certificate;        ///< The node's PEM certificate, for automatic trust.

        // Queue limits. Optional because a row written before these columns existed has no value
        // for them, and the configuration file is then still what decides: null means "not stored
        // here", not "no limit". A stored 0 does mean no limit, which is why the distinction
        // cannot be made with the number alone.
        std::optional<int>    m_queueMaxSize;      ///< queue_limits.max_size.
        std::optional<int>    m_queueMaxInflight;  ///< queue_limits.max_inflight_messages.
        std::optional<int64_t> m_queueMaxInflightBytes; ///< queue_limits.max_inflight_bytes.
        std::optional<int64_t> m_queueMaxBytes;    ///< queue_limits.max_bytes.

        /// The web interface: the port it listens on and whether it is served over TLS. The key
        /// and certificate paths stay in the file - they name files on this machine.
        std::optional<int>  m_webPort;
        std::optional<bool> m_webEncrypted;
        /// Who may reach the interface: comma-separated IPv4 addresses with optional prefixes.
        /// Null when the row has none, and the file decides - the same rule as the port.
        std::optional<sptk::String> m_webWhitelist;

        // The web interface settings as one JSON object, the way the file holds them. Null when the
        // row predates the section or holds none, and the file decides. The three fields above stay
        // for nodes that have no web service: a port of 0 is a listener that is off, not a setting
        // to be forgotten.
        std::optional<sptk::String> m_webSettings;

        // The rest of persistence. The storage URI is m_redisUri; these are the switches and the
        // pool sizes beside it.
        std::optional<bool> m_persistEnabled;
        std::optional<bool> m_persistAckAfterStore;
        std::optional<bool> m_persistCleanStart;
        std::optional<int>  m_persistMaxRedisConnections;
        std::optional<int>  m_persistMaxQueuedWrites;

        /// The bridges, as the JSON the configuration file would hold for them. One column, the way
        /// the logging section and the listeners are: a bridge carries several fields, some of them
        /// credentials, and the set changes with the release.
        std::optional<sptk::String> m_bridges;

        /// The listener array, as the JSON the configuration file would hold for it. The rows live
        /// in `xmq_listener`, one per listener, keyed by the listener's own id; this text is
        /// the shape the settings layer hands over and reads back, and the copy written into the
        /// node row's own `listeners_json` column so that a node of an older build still finds it.
        /// Null when the node has none, and then the file decides.
        std::optional<sptk::String> m_listeners;

        /// The whole logging section, as the JSON the configuration file would hold for it: a
        /// column per log subject would be a schema change for every subject added. Null when the
        /// row predates it, and the file decides.
        std::optional<sptk::String> m_logging;

        /// The alerts section as the JSON the configuration file would hold for it: the switch
        /// and the rule list, which changes with every rule an operator adds. Null when the row
        /// predates it, and the file decides for that row.
        std::optional<sptk::String> m_alerts;

        /// The protocol-policy choices as one JSON object. Six booleans and numbers in one column:
        /// a column per choice would be a schema change every time the policy grows. Null when the
        /// row predates them, and the file decides.
        std::optional<sptk::String> m_protocolPolicy;

        // server_limits. A thread count is a number here, with 0 for "auto" - the two spellings
        // already mean the same thing to the code that resolves them, and a text column would be a
        // fourth place where a charset has to agree with the connection's. Optional for the same
        // reason as the rest: a row that predates them stores no opinion, and the file decides.
        std::optional<int>          m_sendThreads;      ///< 0 is "auto", the same as the file's "auto".
        std::optional<int>          m_receiveThreads;
        std::optional<int>          m_deliveryThreads;
        std::optional<int>          m_maxTopicAlias;
        std::optional<int64_t>      m_maxPacketSize;
        /// Payload-only limit on a client PUBLISH; 0 means no limit. Null when the row predates
        /// the column, and the file decides for it, like the rest.
        std::optional<int64_t>      m_messageSizeLimit;
        /// The broker-wide ceiling on message bytes held in session queues; 0 means no limit.
        /// Null when the row predates the column, and the file decides for it, like the rest.
        std::optional<int64_t>      m_memoryLimit;
        /// Process-wide client, connection and keep-alive ceilings. Same rule: 0 is the setting's
        /// own "off"/default, and a row that predates the columns stores no opinion.
        std::optional<int64_t>      m_globalMaxClients;
        std::optional<int64_t>      m_globalMaxConnections;
        std::optional<int64_t>      m_persistentClientExpiration;
        std::optional<int64_t>      m_maxKeepAlive;
        /// Duplicate-message policy. True keeps retransmissions; false refuses them. Null when
        /// the row predates the column, and the file decides for it, like the rest.
        std::optional<bool>         m_allowDuplicateMessages;
        /// Duplicate client id policy. True takes over an existing session; false refuses the
        /// duplicate CONNECT. Null when the row predates the column.
        std::optional<bool>         m_allowDuplicateClientIds;
    };

    /// A pre-shared key an operator added to the shared table, rather than to a file on a node.
    struct PskIdentity
    {
        sptk::String m_identity;   ///< The name the client presents in the handshake.
        sptk::String m_keyHex;     ///< The key in hex, exactly as the file holds it.
        bool         m_enabled {true};
        /// Tombstone: the device was removed, and a node that has not read this yet has to drop it
        /// rather than never hearing about it. A row is deleted for real only after a retention
        /// period, and a node absent longer than that reads the table whole.
        bool         m_deleted {false};
    };

    explicit ClusterStore(std::shared_ptr<sptk::DatabaseConnectionPool> database);

    /**
     * @brief Creates or upgrades the schema, removing obsolete invitation storage.
     *
     * Safe at every start, as UserStore::createSchema() is: a migration step somebody has to
     * remember to run is a broker that will not start because of it.
     */
    void createSchema();

    /// The node's row, if it has one.
    [[nodiscard]] std::optional<Node> node(const sptk::String& nodeId);

    /// The row known by a name, if there is one. Names are unique in the database.
    [[nodiscard]] std::optional<Node> nodeByName(const sptk::String& name);

    /// Adds a row for a node that has none yet.
    void insertNode(const Node& node);

    /// Writes what an administrator changes; the row must exist.
    void updateNode(const Node& node);

    /**
     * @brief Moves a node's row to another key, keeping what it holds.
     *
     * A declaration another node placed for this one carries a GUID that node invented; the node
     * itself joins under the GUID of its own identity file, and its row has to follow. The detail
     * rows are written again from the row's listeners, which keep their values but not their ids.
     */
    void rekeyNode(const sptk::String& existingNodeId, const Node& node);

    /**
     * @brief Writes the logging section alone.
     *
     * Kept out of updateNode() on purpose: each writer says what it owns, and a statement that
     * carries one parameter cannot get its length wrong. The defect that led here was in the MySQL
     * driver - a text longer than its 256-byte fetch buffer was truncated and reported at full
     * length, so the section was read back with zeros after byte 256 and written to the same column
     * as invalid text. Fixed in SPTK 5.6.17; the split stays because it reads better.
     */
    void updateLogging(const sptk::String& nodeId, const std::optional<sptk::String>& logging);

    /// Erases a node row. Running configurations use removeConfiguration() for a tombstone.
    void removeNode(const sptk::String& nodeId);

    /// Explicit configuration removal. Keep a tombstone so startup cannot recreate the row.
    void removeConfiguration(const sptk::String& nodeId);

    /// Every declared node, for the Cluster Configuration screen.
    [[nodiscard]] std::vector<Node> nodes();

    /// Whether the node has listener rows of its own in the detail table. False on a database
    /// that has no such table yet, which is how a row written before it existed is told apart
    /// from a node that has genuinely no listeners to store.
    [[nodiscard]] bool hasListenerRows(const sptk::String& nodeId);

    /// The ids of the node's listener rows, in the order the node declares its listeners in. What
    /// the settings layer needs after a save, because an inserted row's id is assigned by the
    /// database rather than by the caller.
    [[nodiscard]] std::vector<int64_t> listenerIds(const sptk::String& nodeId);

    /// The node's stored state only, with the error text of its last attempt; both empty when
    /// there is no row. The states that come from Redis - Clustered, Offline - are not here.
    [[nodiscard]] std::pair<sptk::String, sptk::String> stateOf(const sptk::String& nodeId);

    /// Every live pre-shared key in the shared table. Empty when there are none, and on a database
    /// that has no such table yet - a node configured for file keys must not need one.
    [[nodiscard]] std::vector<PskIdentity> pskIdentities();

    /**
     * @brief The changes since a cursor, tombstones included.
     *
     * The cursor is a millisecond stamp taken from the database's own clock, so every writer agrees
     * on it whatever the nodes' clocks say. The query starts a little before the cursor - see
     * pskCursor() - because CURRENT_TIMESTAMP is the transaction's start, and a transaction that
     * began earlier can commit later; the overlap makes that row visible to the next read, and
     * applying it twice costs nothing.
     *
     * @param cursor            Where to read from, from pskCursor() on the previous read.
     * @return the rows at or after the cursor, in no particular order.
     */
    [[nodiscard]] std::vector<PskIdentity> pskChangesSince(int64_t cursor);

    /// The cursor to hand to pskChangesSince(): the database's now, less a window wide enough to
    /// cover a write that started before an already-read one and committed after it.
    [[nodiscard]] int64_t pskCursor() const;

    /// Drops tombstones older than the retention period. A node that has been away longer than that
    /// reads the table whole instead, which is why this is safe to run at any time.
    void prunePskTombstones(int retentionDays);

    /// Adds or replaces one pre-shared key, keyed by its identity.
    void setPskIdentity(const PskIdentity& identity);

    /// Removes one pre-shared key: recorded as a tombstone, so a node that has not read the
    /// change yet learns that the device is gone. Absent is not an error.
    void removePskIdentity(const sptk::String& identity);

    /// True when the driver is PostgreSQL or MySQL - what a cluster configuration needs.
    [[nodiscard]] bool isClusterDatabase() const;

    /// Any SQL database can hold this node's own settings row. Only a shared PostgreSQL/MySQL
    /// database may hold other nodes - see isClusterDatabase().
    [[nodiscard]] bool isLocalSettingsDatabase() const { return true; }

private:
    /// One run of createSchema(); the public one retries it once when a concurrent start
    /// wins the race to create the same table (see the definition).
    void                        createSchemaOnce();
    [[nodiscard]] sptk::String tableSuffix() const;

    /// The database's own clock, in milliseconds. Taken from the database rather than from this
    /// process, because the cursor is compared against stamps the database writes.
    [[nodiscard]] int64_t databaseNowMs() const;
    [[nodiscard]] bool          tableExists(const sptk::String& tableName);
    /// The same question on a connection the caller already holds: a second connection out of a
    /// one-connection pool is a deadlock, not a wait.
    [[nodiscard]] bool          tableExists(const sptk::AutoDatabaseConnection& connection,
                                            const sptk::String&                  tableName);
    void                        executeStatement(const sptk::String& sql);
    /// The same on a connection the caller already holds - a statement of a transaction cannot
    /// open a second connection out of a one-connection pool.
    void                        executeStatement(const sptk::AutoDatabaseConnection& connection,
                                                 const sptk::String&                  sql);

    /// Writes the row and its listener rows on a connection the caller holds, inside the caller's
    /// transaction.
    void writeNode(const std::shared_ptr<sptk::AutoDatabaseConnection>& connection, const Node& node);

    /// The listeners of one node from the detail table, merged into the JSON the node row already
    /// holds, so that the elements that are not theirs - the TLS key paths of the machine - survive
    /// the round trip. Null when the node has no rows there: then the column is what remains, and a
    /// node that has no listeners at all has no JSON either.
    [[nodiscard]] std::optional<sptk::String> listenerRowsJson(const sptk::AutoDatabaseConnection& connection,
                                                               const sptk::String&                  nodeId,
                                                               const std::optional<sptk::String>&  storedListeners);

    /// The same read with the table's existence already established, for a caller that reads many
    /// nodes and asks once - the check is a query of its own, not a catalogue lookup.
    [[nodiscard]] std::optional<sptk::String> listenerRowsJsonFromTable(const sptk::AutoDatabaseConnection& connection,
                                                                        const sptk::String&                  nodeId,
                                                                        const std::optional<sptk::String>&  storedListeners);

    /// Replaces the node's listener rows with what the JSON holds: a listener that carries the id
    /// of a row of this node is updated in place, one that carries no such id is inserted and gets
    /// the id the database assigns, and a row the set no longer holds is removed by its id. Called
    /// after the node row is written, never instead of it. Returns the ids in the order the node
    /// declares its listeners in.
    std::vector<int64_t> replaceListenerRows(const std::shared_ptr<sptk::AutoDatabaseConnection>& connection,
                                             const sptk::String& nodeId,
                                             const std::optional<sptk::String>& listeners);

    std::shared_ptr<sptk::DatabaseConnectionPool> m_database;
};

} // namespace xmq
