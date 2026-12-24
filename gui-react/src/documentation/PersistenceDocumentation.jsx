import React from "react";
import DocumentationPage from "./DocumentationPage";

export default function PersistenceDocumentation() {
    return <DocumentationPage page="persistence">
        <section>
            <h2 id="persistence-backends">Persistence databases and modes</h2>
            <p>
                XMQ stores persistent client sessions, subscriptions, retained messages and
                undelivered QoS 1 and QoS 2 messages in the selected persistence database. The
                Persistence screen offers two modes, and the available database types depend on the
                selected mode:
            </p>
            <table className="userManualTable">
                <thead><tr><th>Mode</th><th>Available databases</th><th>When to use it</th></tr></thead>
                <tbody>
                <tr>
                    <td><b>Persistent</b></td>
                    <td>Redis, PostgreSQL, MySQL, SQLite</td>
                    <td>
                        Write-behind persistence with a 10&nbsp;ms window. Choose PostgreSQL or MySQL
                        when your organisation already operates that database and wants XMQ state in
                        it, or SQLite for a simple single-node local file. Choose Redis for the
                        lowest-latency write-behind path or when cluster storage is required.
                    </td>
                </tr>
                <tr>
                    <td><b>Durable</b></td>
                    <td>Redis only</td>
                    <td>
                        XMQ waits for Redis to confirm a local AOF fsync before sending a successful
                        publish acknowledgement. Choose this when every acknowledged publish must be
                        on stable storage before the client is told it was stored.
                    </td>
                </tr>
                </tbody>
            </table>
            <p>
                PostgreSQL, MySQL and SQLite cannot be used in Durable mode. The server refuses that
                combination and keeps the stored settings unchanged; SQL backends support Persistent
                mode only. Redis remains the only backend for cluster mode and for durable
                publication acknowledgements.
            </p>
            <p>
                With PostgreSQL or MySQL, XMQ writes batched message records through the configured
                database connection. Durability of committed rows then follows the database's own
                configuration, backups, replication and PITR. In Persistent mode an acknowledgement
                can still be sent before the batch commits, so a crash can lose up to the queued-write
                window; use Durable mode with Redis when acknowledgement-before-commit is not
                acceptable. SQLite is embedded and single-node: it needs no server, is limited by one
                local writer and the filesystem's fsync behavior, and cannot serve a cluster.
            </p>
        </section>

        <section>
            <h2 id="persistence-modes">Redis persistence modes</h2>
            <p>
                When Redis is selected, XMQ changes Redis persistence settings on apply and saves
                them to the Redis configuration file. Redis itself does not restart. These settings
                apply to the <b>entire Redis server</b>, including every database and every
                application using it, not only XMQ or the database number in its URI. Use a Redis
                instance dedicated to XMQ if other applications need different persistence settings.
                Selecting PostgreSQL, MySQL or SQLite in Persistent mode does not change Redis
                settings.
            </p>
            <table className="userManualTable">
                <thead><tr><th>Mode</th><th>Redis settings</th><th>Behavior</th></tr></thead>
                <tbody>
                <tr>
                    <td><b>Persistent</b></td>
                    <td><code>appendonly no</code></td>
                    <td>
                        XMQ uses a 10 ms write-behind window. A publisher may receive its
                        acknowledgement before Redis stores the corresponding record. The
                        <code>Max queued writes</code> default is 1000. When this queue fills,
                        publishers pause until Redis catches up. After a Redis restart, recovery
                        depends on RDB snapshots; without RDB, Redis restart loses its data.
                    </td>
                </tr>
                <tr>
                    <td><b>Durable</b></td>
                    <td><code>appendonly yes</code>, <code>appendfsync always</code></td>
                    <td>
                        XMQ waits for Redis to confirm a local AOF fsync before it sends a
                        successful publish acknowledgement. The interface uses a zero queued-write
                        limit for this mode.
                    </td>
                </tr>
                </tbody>
            </table>
            <p>
                Redis must permit <code>CONFIG SET</code> and <code>CONFIG REWRITE</code>. XMQ
                checks that Redis can accept and save the requested settings; if this fails, the
                mode change is rejected.
            </p>
        </section>

        <section>
            <h2 id="persistence-failures">Failure guarantees</h2>
            <table className="userManualTable">
                <thead><tr><th>Failure</th><th>Persistent</th><th>Durable</th></tr></thead>
                <tbody>
                <tr>
                    <td>XMQ process restart</td>
                    <td>
                        Records already stored remain available. Writes still queued in XMQ can be
                        lost, bounded by <code>Max queued writes</code>.
                    </td>
                    <td>
                        A successful acknowledgement waits for local Redis AOF fsync. If no
                        acknowledgement was received, retry according to the MQTT QoS flow; an
                        ambiguous outcome can result in a duplicate.
                    </td>
                </tr>
                <tr>
                    <td>Redis process restart, disk intact</td>
                    <td>Recovery depends on Redis RDB snapshots because AOF is disabled.</td>
                    <td>Redis recovers the AOF, including writes confirmed by the local fsync barrier.</td>
                </tr>
                <tr>
                    <td>Database host or disk loss</td>
                    <td>Data on that host may be lost; SQL durability then depends on the database's own backups and replication.</td>
                    <td>
                        Redis data on that host may be lost. XMQ does not wait for a replica fsync
                        and does not provide replica failover guarantees.
                    </td>
                </tr>
                </tbody>
            </table>
            <p>
                Durable mode depends on the operating system, filesystem, controller and drive
                honoring <code>fsync</code>. It protects locally fsynced Redis data against an
                ordinary Redis process restart while its storage remains intact; it is not a
                substitute for backups or a tested high-availability design. Persistent mode's
                queue limit is a count bound, not a fixed time bound when storage is slow.
            </p>
            <p>
                If the configured persistence database is unavailable when XMQ starts, XMQ logs the
                connection failure and can continue using in-memory storage unless Durable mode is
                configured. In that state, session and message persistence is unavailable; check the
                broker log and the database connection.
            </p>
        </section>

        <section>
            <h2 id="persistence-switching">Switching modes</h2>
            <p>
                Choose Persistent or Durable, select the persistence database type, enter its
                connection fields and apply the change. The type list is limited to Redis in Durable
                mode; switching from Persistent with PostgreSQL, MySQL or SQLite to Durable selects
                Redis again. XMQ validates the configuration, saves the settings and restarts the
                MQTT service. MQTT clients disconnect during the broker restart; Redis itself does
                not restart. Because Redis settings are server-wide, consider other databases and
                applications on the same Redis server before switching Redis modes.
            </p>
        </section>
    </DocumentationPage>;
}
