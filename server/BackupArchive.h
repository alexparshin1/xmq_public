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

/**
 * @brief Creates a full backup archive.
 *
 * @param settings      The node configuration to back up.
 * @param liveStorage   The running server's storage backend, or null to open the configured one
 *                      offline from the persistence URI.
 * @return the archive bytes and a suggested file name.
 */
[[nodiscard]] XMQ_EXPORT BackupArchiveResult createBackupArchive(const Settings& settings,
                                                                 StorageBackend* liveStorage);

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

} // namespace xmq
