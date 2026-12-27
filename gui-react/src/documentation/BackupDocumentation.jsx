import React from "react";
import DocumentationPage from "./DocumentationPage";

export default function BackupDocumentation() {
    return <DocumentationPage page="backup">
        <h2 id="backup">Backup and deployment template</h2>
        <p>
            XMQ has two different archives for two different jobs. A <b>backup</b> is a protected
            restore artefact containing everything a node needs to come back: it includes secrets
            and private keys. A <b>template</b> is a sanitized starting point for a new standalone
            deployment: it includes the node's configuration shape, listeners and extension
            settings, users, groups and ACL rules, but no secrets, private keys, password verifiers
            or broker working data.
        </p>
        <p>
            Neither is the diagnostic archive. The diagnostic archive is the support bundle with
            redacted configuration, logs, statistics and recent metric history; the configuration
            database is deliberately not copied into it. Use a backup for disaster recovery and a
            template for a new deployment, never as a support attachment.
        </p>

        <h2 id="backup-archive">Making a backup</h2>
        <p>
            From the command line, with the configuration to back up selected by <code>-c</code>:
        </p>
        <pre><code>xmq_server -c /etc/xmq/xmq_server.conf --backup /secure/backup/xmq-backup.zip</code></pre>
        <p>
            The command does not start the broker. When the broker is already running, the
            interface's <b>Operation → Backup and template → Make backup</b> button opens a dialog
            asking for the destination directory on the XMQ host and the backup file name. The
            dialog starts with the default directory <code>var/lib/xmq/backups</code> (under the
            installation prefix) and a generated name using the local time to the minute, such as
            <code>xmq-backup-node-2026-12-27-11-15.zip</code>; the server creates a missing directory
            and writes the archive there. The control API operation <code>GetBackupArchive</code>
            takes the same optional <code>directory</code> and <code>name</code>;
            <code>GetBackupDefaults</code> answers the defaults offered by the dialog, and a request
            without a directory returns the ZIP as Base64 in <code>content</code>. For a strictly
            consistent copy of active state, run the command-line backup while the broker is
            stopped.
        </p>
        <p>The archive is one compressed ZIP with a versioned <code>manifest.json</code> and:</p>
        <ul>
            <li><code>configuration.json</code> — the complete effective configuration, including
                credentials, URIs and bridge/OTLP passwords;</li>
            <li><code>xmq_node.id</code> — the node GUID;</li>
            <li><code>configuration-database.jsonl</code> — a logical, backend-neutral dump of the
                configuration database tables: users and password verifiers, groups, memberships,
                ACL rules, cluster credential, node rows, listener rows, PSK identities, extension
                instances and metric history;</li>
            <li><code>storage-records.jsonl</code> — the broker's persistent records (sessions,
                subscriptions inside the session records, queued messages, inbound QoS 2 IDs, session
                ownership, node links, retained messages and node records) with their backend-neutral
                record keys and Base64 values;</li>
            <li><code>files/…</code> — the certificate, key, CA, CRL and PSK files referenced by the
                configuration, and <code>xmq_extensions.conf</code> /
                <code>xmq_extensions.d/*.conf</code>;</li>
            <li><code>manifest.json</code> — format <code>xmq-backup</code>, version 1, node name,
                node ID, server version, row counts and record counts.</li>
        </ul>
        <p>
            The backup is protected data: it contains passwords, password verifiers, the cluster
            credential, PSK keys and private keys. Store it with owner-only permissions and do not
            put it on a support ticket. The command-line backup file is created with owner-only
            permissions on Unix.
        </p>

        <h2 id="template-archive">Making a deployment template</h2>
        <pre><code>xmq_server -c /etc/xmq/xmq_server.conf --template /tmp/xmq-template.zip</code></pre>
        <p>
            The interface exposes the same operation as <b>Make template</b>
            (<code>GetTemplateArchive</code>), with the same directory-and-name dialog and default
            directory, suggesting a generated template name. The template ZIP unpacks directly into
            a new directory and contains:
        </p>
        <ul>
            <li><code>xmq_server.conf</code> — a complete standalone configuration with persistence
                off, cluster membership off, bridges, OTLP and Prometheus disabled, metrics history
                left local, and credentials, URI passwords and TLS file paths removed. Listener and
                queue/server settings, logging, web port, alerts and extension configuration are
                kept as the starting values;</li>
            <li><code>xmq_node.id</code> — a fresh node GUID, different from the source;</li>
            <li><code>xmq_users.db</code> — a local SQLite configuration database with the schema and
                the source users, groups, memberships and ACL rules. Every user password is empty
                (the account exists but admits nobody until a password is set), the internal
                <code>cluster</code> account is omitted, and there is no cluster credential, PSK
                row, metric history or other node's row;</li>
            <li><code>xmq_extensions.conf</code> and <code>xmq_extensions.d/*.conf</code> — extension
                configuration with secret values emptied and URI passwords masked;</li>
            <li><code>manifest.json</code> — format <code>xmq-template</code>, version 1, source node
                name and the new node ID.</li>
        </ul>
        <p>
            Unpack the template into an empty directory, edit names, hosts, ports, credentials,
            database URIs and extension settings for the new deployment, then run
            <code>xmq_server -c &lt;directory&gt;/xmq_server.conf</code>. The database file is found
            beside the configuration. Set the administrator and user passwords before exposing the
            node; an empty password is a state that authenticates nobody, and the web interface stays
            on the loopback address until the administrator has a password.
        </p>

        <h2 id="backup-restore">Restoring a backup</h2>
        <p>
            Stop the target broker and restore into an empty target directory:
        </p>
        <pre><code>xmq_server -c /srv/xmq/xmq_server.conf --restore /secure/backup/xmq-backup.zip</code></pre>
        <p>
            For a backup of a SQLite node, the restore writes the configuration, the node identity,
            TLS material under <code>files/</code>, extension configuration, the restored
            configuration database as <code>xmq_users.db</code> and persistent records into
            <code>xmq_storage.db</code> beside <code>-c</code>. All original certificate/key paths
            are rewritten to the restored files. This is the way to bring a node back on the same or
            another host directory, and to migrate a single node between hosts.
        </p>
        <p>
            For a node whose configuration database was PostgreSQL or MySQL, pass
            <code>--restore-database-uri</code> naming an empty target database; a non-SQLite
            storage URI is kept from the backup unless <code>--restore-storage-uri</code> overrides
            it. The restore imports the logical table dump and inserts the persistent records using
            the target backend's own storage implementation, so a backup of a Redis storage and one
            of a SQL storage carry the same record format.
        </p>
        <p>
            Restore refuses to write into a non-empty configuration database or a non-empty storage:
            there is no merge or conflict resolution against a running broker in this release. A
            backup is a snapshot for an empty target, not an online restore into a live cluster.
            Cluster runtime registry entries (leases and membership) are not part of the backup;
            they are rebuilt when a node starts, and a shared cluster configuration database
            contains all nodes' rows as it was backed up. After a restore, start the broker and
            verify a persistent session, queued messages and retained messages.
        </p>

        <h2 id="backup-audit">Audit and limits</h2>
        <p>
            Backup and template operations through the control interface record
            <code>backup.create</code> and <code>template.create</code> events in the audit log
            with the saved path (or the file name when the archive is returned as Base64) and the
            result. The command-line commands are local administrative operations and do not write
            a control-service audit record.
        </p>
        <p>
            The backup format is identified by <code>manifest.json</code> format and version; a
            restore refuses an unknown format or version and a non-backup archive (including a
            deployment template). The restore does not replace a template, and a backup cannot be
            used as a diagnostic archive or shared outside the recovery procedure.
        </p>
    </DocumentationPage>;
}
