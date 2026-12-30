import React from "react";
import {Link} from "react-router-dom";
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
            Neither is the <Link to="/xmq_doc_trace">diagnostic archive</Link>. The diagnostic archive
            is the support bundle with redacted configuration, logs, statistics and recent metric
            history; the configuration database is deliberately not copied into it. Use a backup for
            disaster recovery and a template for a new deployment, never as a support attachment.
        </p>

        <h2 id="backup-archive">Making a backup</h2>
        <p>
            From the command line, with the configuration to back up selected by <code>-c</code>:
        </p>
        <pre><code>xmq_server -c /etc/xmq/xmq_server.conf --backup /secure/backup/xmq-backup.zip</code></pre>
        <p>
            The command does not start the broker. When the broker is already running, the
            interface's <b>Operation → Backup and Restore → Backup tab → Make backup</b> button opens a dialog
            asking for the destination directory on the XMQ host and the backup file name. The
            dialog starts with the default directory <code>var/lib/xmq/backups</code> (under the
            installation prefix) and a generated name using the local time to the minute, such as
            <code>xmq-backup-node-2026-12-27-11-15.zip</code> (the generated name is refreshed
            each time the dialog opens); the server creates a missing directory and writes the
            archive there. The control API operation <code>GetBackupArchive</code> takes the same
            optional <code>directory</code> and <code>name</code>; <code>GetBackupDefaults</code>
            answers the defaults offered by the dialog, and a request without a directory returns
            the ZIP as Base64 in <code>content</code>.
        </p>
        <p>
            A live backup pauses MQTT service for the snapshot: existing client sessions are closed
            without publishing their wills, new client connections are refused with
            <code>ServerUnavailable</code> (MQTT 5) or <code>ErrorServerNotAvailable</code> (MQTT 3.x),
            configuration changes are refused, metric-history writes stop and pending session and
            retained-message writes are flushed before the archive is read. Cluster links and the
            control interface stay alive. On a cluster, every member is paused through a cluster
            barrier before anything is read; the backup aborts and resumes all members if any
            member is offline or if cluster topology or the coordinator term changes during the
            snapshot. A pause on a member is automatically released if the barrier is not completed
            within its timeout.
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
                node ID, server version, row counts and record counts; a cluster backup also carries
                a <code>cluster</code> section with the cluster ID, coordination term and the list
                of member nodes.</li>
        </ul>
        <p>
            A backup of a running cluster represents the whole cluster: it adds
            <code>cluster-state.jsonl</code> with the persistent cluster Redis keys (retained-message
            shards <code>cluster:retained:&lt;shard&gt;</code> and their revision counters,
            <code>cluster:id</code>, membership, names, node records and storage identity) and one
            compressed local-artefacts bundle per member under
            <code>cluster/nodes/&lt;node-id&gt;.zip</code> (that node's configuration, identity, TLS
            material and extension configuration). Volatile coordination state — leases,
            <code>cluster:alive:&lt;id&gt;</code>, the coordinator key, the term counter and adoption
            or recovery queues — and runtime node connection records are excluded; they are rebuilt
            when the restored nodes start.
        </p>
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
            In the interface, choose a backup archive under <b>Restore backup</b>: the dialog
            defaults to the backup directory where backups are written and lists the
            <code>.zip</code> archives found there. Select what to do with stored broker data
            (<b>Data: Preserve / Restore / Clear</b>) and confirm.
            The current node's configuration is always overwritten from the archive (hard restore,
            no merge): configuration database tables, local configuration, TLS material and
            extension configuration files are replaced. <b>Preserve</b> leaves current sessions,
            queues and retained messages untouched; <b>Restore</b> clears the node's stored records
            and replaces them with records from the archive; <b>Clear</b> removes them without
            restoring records from the archive. MQTT service is stopped during the operation and
            restarted with the restored configuration. Restore through the interface is available
            for a standalone node and for a cluster backup restored into the same running cluster;
            it refuses a backup belonging to another node, cluster or topology, and another host or
            cluster uses the offline restore below. The control operation is
            <code>RestoreBackup</code> with Base64 <code>content</code> and <code>data_mode</code>.
        </p>
        <p>
            A live cluster restore requires every member to be running and the backup's cluster ID
            and member list to match the current cluster. It pauses all nodes through the same
            barrier, overwrites the shared configuration database and handles shared storage and
            retained data according to <b>Preserve</b>, <b>Restore</b> or <b>Clear</b>, restores each
            member's local-artefacts bundle on that member, reloads configuration and restarts MQTT
            while the cluster rejoins, then resumes every node. Local node files and the shared
            configuration are always overwritten; there is no merge and no conflict resolution.
        </p>
        <p>
            The <b>Service</b> page also offers <b>Pause MQTT</b>, <b>Resume MQTT</b> and
            <b>Reload configuration</b> (<code>ServerControl</code> actions <code>pause</code>,
            <code>resume</code>, <code>reload-configuration</code>). Pause closes client sessions
            without wills, refuses new client connections with <code>ServerUnavailable</code> (MQTT 5)
            or <code>ErrorServerNotAvailable</code> (MQTT 3.x), keeps cluster links and Control
            interface alive, stops metric history writes, flushes pending session and retained
            writes, and blocks configuration-changing control operations until resumed. Bridges lose
            their client connections while paused and reconnect after resume; persistent sessions,
            queued messages and retained messages are kept. Reload re-reads the configuration and
            recreates the MQTT server.
        </p>
        <p>
            When the configuration is broken, the broker does not start or the interface cannot be
            reached, stop the broker and restore offline from the command line:
        </p>
        <pre><code>xmq_server --restore /secure/backup/xmq-backup.zip</code></pre>
        <p>
            Without <code>-c</code> the command targets the default configuration file; with
            <code>-c /srv/xmq/xmq_server.conf</code> it targets that node. It does not read the
            existing configuration: it hard-overwrites the configuration file, the configuration
            database tables, the node identity, extension configuration and TLS material from the
            backup (no merge). <code>--restore-data-mode</code> selects what happens to stored
            broker data: <b>preserve</b> (the default) leaves existing sessions, queues and retained
            messages untouched, <b>restore</b> clears the target storage and imports records and
            cluster data from the archive, and <b>clear</b> removes stored records without importing
            them. When restoring a SQLite node in place, the node's original material and SQLite
            database paths are kept; restoring into another directory rewrites paths and places
            material under <code>files/</code>, the configuration database in
            <code>xmq_users.db</code> and storage in <code>xmq_storage.db</code> beside <code>-c</code>.
        </p>
        <p>
            For a node whose configuration database was PostgreSQL or MySQL, pass
            <code>--restore-database-uri</code> naming the target database; a non-SQLite storage URI
            is kept from the backup unless <code>--restore-storage-uri</code> overrides it. The
            restore imports the logical table dump and inserts persistent records using the target
            backend's own storage implementation, so a backup of a Redis storage and one of a SQL
            storage carry the same record format.
        </p>
        <p>
            The offline path accepts a cluster backup too: it restores the configuration dump,
            persistent records and cluster Redis data (retained shards, revisions and persistent
            cluster metadata; volatile leases, coordinator and runtime registry keys are omitted or
            rebuilt) according to the selected data mode. Use it for a backup of another cluster or
            to bring a cluster back on new hosts; a live same-cluster restore is performed from the
            interface as described above. A shared cluster configuration database contains all
            nodes' rows as it was backed up. After a restore, start the broker and verify a
            persistent session, queued messages and retained messages.
        </p>

        <h2 id="backup-audit">Audit and limits</h2>
        <p>
            Backup, template and restore operations through the control interface record
            <code>backup.create</code>, <code>template.create</code> and
            <code>backup.restore</code> events in the audit log with the saved path or node name
            (and, for backup/template, the file name when the archive is returned as Base64), the
            data mode for restore and the result. The command-line commands are local
            administrative operations and do not write a control-service audit record.
        </p>
        <p>
            The backup format is identified by <code>manifest.json</code> format and version; a
            restore refuses an unknown format or version and a non-backup archive (including a
            deployment template). The restore does not replace a template, and a backup cannot be
            used as a diagnostic archive or shared outside the recovery procedure.
        </p>
    </DocumentationPage>;
}
