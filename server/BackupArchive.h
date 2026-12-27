/*
 * This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at https://mozilla.org/MPL/2.0/.
 */

#pragma once

#include "base/xmq.h"

#include <cstddef>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace xmq {

class Settings;
class StorageBackend;

/**
 * @brief Builds the two deploy artefacts of item 5: a full backup and a sanitized template.
 *
 * The backup is a restore artefact. It carries the full configuration with its secrets, the node
 * identity, TLS material and extension configuration files the configuration points at, a logical
 * dump of the configuration database (accounts, ACL, node rows, listeners, PSK records, extension
 * instances and metric history), and every persistent broker record (sessions, subscriptions,
 * queued messages, QoS 2 ids, retained messages, node links and node records) in a backend-neutral
 * JSON-lines form. Because it holds secrets and private keys it must be handled as a protected
 * file; it is never returned by the diagnostic archive.
 *
 * The template is a sanitized starting point for a new node: a standalone configuration with
 * secrets, private key paths, URI credentials, bridges and runtime state removed, a fresh node
 * GUID, a local SQLite configuration database with users, groups and ACL rules but no password
 * verifiers, cluster credential or PSKs, and sanitized extension configuration files. It contains
 * no persistent broker records.
 */
struct BackupArchiveResult
{
    std::string fileName;
    std::string content;
};

/// One cluster member's local artefacts bundle carried in a cluster backup.
struct ClusterBackupNode
{
    std::string nodeId;
    std::string nodeName;
    /// Compressed per-node local artefacts bundle, as createLocalNodeArtefacts() returns.
    std::string bundle;
};

/// Whole-cluster context added to a backup taken while every member is paused.
struct ClusterBackupSnapshot
{
    std::string                   clusterId;
    std::string                   term;
    std::vector<ClusterBackupNode> nodes;
};

/**
 * @brief Creates a full backup archive.
 *
 * @param settings      The node configuration to back up.
 * @param liveStorage   The running server's storage backend, or null to open the configured one
 *                      offline from the persistence URI.
 * @param cluster       Whole-cluster snapshot context when this is a cluster backup: every node's
 *                      local artefacts bundle, the cluster id and the coordination term. Null for
 *                      a standalone node backup.
 * @return the archive bytes and a suggested file name.
 */
[[nodiscard]] XMQ_EXPORT BackupArchiveResult createBackupArchive(const Settings& settings,
                                                                 StorageBackend* liveStorage,
                                                                 const ClusterBackupSnapshot* cluster = nullptr);

/**
 * @brief Builds one node's local artefacts bundle: configuration with secrets, node identity,
 *        extension configuration and referenced TLS/key files - everything held on its machine
 *        rather than in the shared database or shared storage.
 */
[[nodiscard]] XMQ_EXPORT std::string createLocalNodeArtefacts(const Settings& settings);

/**
 * @brief Restores a local artefacts bundle over the running node's own files.
 *
 * The bundle must belong to this node (same node identity). The configuration file, material
 * files, extension configuration and node identity are overwritten; the configuration database
 * and persistent broker data are not touched. The caller reloads Settings afterwards.
 */
XMQ_EXPORT void restoreLocalNodeArtefacts(const Settings& settings, std::string_view bundle);

/// Identity and topology of a backup archive as its manifest describes it.
struct ClusterBackupInfo
{
    bool                                       isCluster {false};
    std::string                                clusterId;
    std::string                                term;
    std::string                                initiatorNodeId;
    std::string                                initiatorNodeName;
    std::vector<std::pair<std::string, std::string>> nodes; ///< node id, node name
};

/// Reads the backup manifest to tell a cluster backup from a standalone one.
[[nodiscard]] XMQ_EXPORT ClusterBackupInfo inspectBackupArchive(std::string_view archiveData);

/// Extracts one node's local artefacts bundle from a cluster backup archive.
[[nodiscard]] XMQ_EXPORT std::string clusterNodeBundle(std::string_view archiveData,
                                                       std::string_view nodeId);

/**
 * @brief Restores the shared part of a cluster backup while every node is paused: the shared
 *        configuration database, shared persistent records and cluster retained data according
 *        to dataMode ("preserve", "restore" or "clear"). Local per-node files are restored
 *        separately from each node's bundle.
 */
XMQ_EXPORT void restoreClusterSharedState(const Settings& settings, std::string_view archiveData,
                                          const std::string& dataMode);

/**
 * @brief Creates a sanitized deployment template archive.
 *
 * @param settings      The node configuration whose settings, accounts and ACL seed the template.
 * @return the archive bytes and a suggested file name.
 */
[[nodiscard]] XMQ_EXPORT BackupArchiveResult createTemplateArchive(const Settings& settings);

/**
 * @brief Default directory offered for backup and template archives on this node.
 *
 * The node's configuration directory with a backups subdirectory beside it. The directory is
 * created when an archive is saved there.
 */
[[nodiscard]] XMQ_EXPORT std::string defaultBackupDirectory(const Settings& settings);

/// Default generated file name for a backup archive.
[[nodiscard]] XMQ_EXPORT std::string defaultBackupFileName(const Settings& settings);

/// Default generated file name for a deployment template archive.
[[nodiscard]] XMQ_EXPORT std::string defaultTemplateFileName(const Settings& settings);

/// Where a saved archive was written and how large it is.
struct SavedArchiveFile
{
    std::string filePath;
    std::string fileName;
    size_t      sizeBytes {0};
};

/**
 * @brief Writes archive bytes to a directory under a single file name.
 *
 * The directory is created when absent. The name must be a bare file name; it cannot contain a
 * path separator. Returns the absolute file path. For a backup, @p ownerOnly keeps the file
 * readable and writable only by its owner; a template can keep group read access.
 */
[[nodiscard]] XMQ_EXPORT SavedArchiveFile saveArchiveFile(const std::string& bytes,
                                                           const std::string& directory,
                                                           const std::string& fileName,
                                                           bool ownerOnly = false);

/**
 * @brief Where a backup archive is restored.
 */
struct RestoreOptions
{
    /// Configuration file to write. Its parent directory becomes the restored node directory.
    std::string targetConfigurationFile;
    /// Target configuration database URI. Empty means the backup's SQLite configuration is
    /// restored to xmq_users.db beside targetConfigurationFile; a backup whose configuration
    /// database was PostgreSQL or MySQL requires this to name an empty target database.
    std::string databaseUri;
    /// Target persistence URI. Empty keeps a non-SQLite URI from the backup and puts a SQLite
    /// storage into xmq_storage.db beside targetConfigurationFile.
    std::string storageUri;
    /// Allow overwriting a non-empty target configuration database and storage. The historical
    /// default is false: a restore into a non-empty target is refused rather than overwritten.
    /// Emergency offline recovery and the command-line --restore set this to true.
    bool        overwriteExisting {false};
    /// What to do with stored broker records and retained data: "preserve" leaves the target
    /// storage untouched, "restore" clears it and imports records from the backup, and "clear"
    /// removes stored records without importing the backup's records. Empty means "restore".
    std::string dataMode;
};

/**
 * @brief Restores a full backup archive into an empty target.
 *
 * Writes the configuration, node identity, TLS material and extension configuration, imports the
 * configuration database dump and restores the persistent broker records. Both the target
 * configuration database and the target storage must be empty: restoring into a broker that is
 * running or already holds state is refused rather than merged.
 */
XMQ_EXPORT void restoreBackupArchive(std::string_view archiveData, const RestoreOptions& options);

/**
 * @brief Restores a backup into the current node, hard-overwriting its configuration.
 *
 * The archive must be a backup of this node (matching node identity). The configuration database
 * and local configuration/extension/TLS files are overwritten from the archive. Persistent broker
 * data is handled by @p dataMode: "preserve" leaves it untouched, "clear" removes the node's
 * stored records, and "restore" replaces them with the records in the archive. The caller must
 * have stopped MQTT service before calling; the Settings object still holds the pre-restore values
 * and must be reloaded afterwards.
 */
XMQ_EXPORT void restoreBackupToCurrentNode(const Settings& settings, std::string_view archiveData,
                                           const std::string& dataMode);

} // namespace xmq
