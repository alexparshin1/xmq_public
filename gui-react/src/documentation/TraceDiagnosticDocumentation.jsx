import React from "react";
import {Link} from "react-router-dom";
import DocumentationPage from "./DocumentationPage";

export default function TraceDiagnosticDocumentation() {
    return <DocumentationPage page="trace-diagnostic">
        <section>
            <h4 id="trace">Trace recordings</h4>

            <p>
                A trace recording captures the MQTT packets of selected clients and topics into a
                plain-text file on the node while the broker keeps running: no restart and no
                global debug log level. Recordings are useful for one client's traffic or one
                topic subtree; they are bounded by a duration and a file size, and are created,
                stopped, listed, downloaded and deleted from the <b>Trace recordings</b> page or
                the <code>TraceControl</code> operation. Both require the
                <code>manage_extensions</code> permission.
            </p>

            <p>
                Recordings are local to the node that created them; there is no cluster-wide
                recording or aggregation. Files live in the node's data directory under
                <code>traces/</code> together with an index that preserves the list across a
                broker restart.
            </p>

            <h4 id="trace-recordings">Starting a recording</h4>

            <p>
                On <b>Trace recordings</b>, fill the filter and press <b>Start recording</b>. An
                empty field means "no restriction":
            </p>

            <table className="userManualTable">
                <thead><tr><th>Setting</th><th>Meaning</th><th>Default</th></tr></thead>
                <tbody>
                <tr>
                    <td><code>client_id</code></td>
                    <td>Record only packets of this client; empty records every client.</td>
                    <td>empty</td>
                </tr>
                <tr>
                    <td><code>topic_filter</code></td>
                    <td>
                        MQTT topic filter with wildcards applied to PUBLISH topic names; empty
                        matches every topic. Other packet types are not filtered by topic.
                    </td>
                    <td>empty</td>
                </tr>
                <tr>
                    <td><code>packet_types</code></td>
                    <td>
                        Comma-separated subset of <code>CONNECT</code>, <code>CONNACK</code>,
                        <code>PUBLISH</code>, <code>PUBACK</code>, <code>PUBREC</code>,
                        <code>PUBREL</code>, <code>PUBCOMP</code>, <code>SUBSCRIBE</code>,
                        <code>SUBACK</code>, <code>UNSUBSCRIBE</code>, <code>UNSUBACK</code>,
                        <code>PINGREQ</code>, <code>PINGRESP</code>, <code>DISCONNECT</code>;
                        empty records every type. An unknown name is refused.
                    </td>
                    <td>empty (all)</td>
                </tr>
                <tr>
                    <td><code>max_seconds</code></td>
                    <td>Duration limit in seconds, 5 to 86400. The interface asks in seconds.</td>
                    <td>300</td>
                </tr>
                <tr>
                    <td><code>max_bytes</code></td>
                    <td>
                        File size limit in bytes, 1024 to 104857600 (100 MiB). The interface asks
                        in KB (1 to 102400).
                    </td>
                    <td>10485760 (10 MiB)</td>
                </tr>
                </tbody>
            </table>

            <p>
                A recording ends when it is stopped, when its duration expires, when the next line
                would exceed its size limit, on an I/O error, or when the broker restarts. The
                end reason is shown in the list (<code>user</code>, <code>duration</code>,
                <code>size</code>, <code>error</code>, <code>server_restarted</code>); ended
                recordings remain listed and downloadable until deleted. More than one recording
                can be active at the same time; the packet is written to each recording whose
                filter matches.
            </p>

            <p>
                The packet paths check one atomic flag first and do no work while no recording is
                active; a recording only adds a filter check and one line write per matching
                packet. Recording payloads puts client data on disk: treat trace files as
                sensitive.
            </p>

            <h4 id="trace-format">File format</h4>

            <p>
                One line per matching packet: an ISO 8601 timestamp with milliseconds and time
                zone, the direction (<code>in</code> from the client, <code>out</code> to the
                client), the quoted client ID, the MQTT packet type and packet details. PUBLISH
                lines carry the topic, packet ID, QoS, retain and dup flags, the payload size and
                up to 512 bytes of the payload as an escaped quoted string:
            </p>

            <pre className="userManualCode">{`2026-12-28T11:15:02.418+11:00 in client='sensor-17' PUBLISH topic='sensors/17/temp' id=7 qos=1 retain=0 dup=0 payload=12 bytes "{"celsius":21}"
2026-12-28T11:15:02.419+11:00 out client='dash-1' PUBLISH topic='sensors/17/temp' id=3 qos=1 retain=0 dup=0 payload=12 bytes "{"celsius":21}"
2026-12-28T11:15:03.002+11:00 out client='sensor-17' PUBACK id=7 reason=Success`}</pre>

            <p>
                Control characters and bytes outside printable ASCII are escaped
                (<code>\n</code>, <code>\r</code>, <code>\t</code>, <code>\\</code>,
                <code>\"</code>, <code>\xHH</code>); text longer than the limit is cut and ends
                with <code>...</code>. Timestamps are the node's local time with offset.
            </p>

            <h4 id="trace-api">Control API and audit</h4>

            <p>
                <code>TraceControl</code> takes an <code>action</code> and, where needed,
                <code>id</code> and <code>settings</code>:
            </p>
            <ul>
                <li><code>create</code> — starts a recording from <code>settings</code>
                    (<code>client_id</code>, <code>topic_filter</code>, <code>packet_types</code>,
                    <code>max_seconds</code>, <code>max_bytes</code>) and returns the new
                    recording, its <code>id</code> and file name;</li>
                <li><code>list</code> — returns every recording, newest first, with state, end
                    reason, filter, start/end time, size, packets written and dropped packets;</li>
                <li><code>stop</code> — stops an active recording; its file is kept;</li>
                <li><code>download</code> — returns the recording's text in <code>content</code>
                    and its file name in <code>file_name</code>;</li>
                <li><code>delete</code> — stops the recording if active and removes its file.</li>
            </ul>
            <p>
                <code>create</code>, <code>stop</code>, <code>delete</code> and
                <code>download</code> are written to the audit log as <code>trace.create</code>,
                <code>trace.stop</code>, <code>trace.delete</code> and
                <code>trace.download</code> with the recording ID as the target and the failure
                reason on refusal; <code>list</code> is a read and is not audited.
            </p>

            <h4 id="diagnostic-archive">Diagnostic archive</h4>

            <p>
                The diagnostic archive is the support bundle for a node: one ZIP built on request
                from the <b>Diagnostic archive</b> page (button <b>Download diagnostic archive</b>)
                or the <code>GetDiagnosticArchive</code> control operation, which returns the file
                name, size and Base64 content. It requires the <code>backup</code> permission and
                records <code>diagnostic.download</code> in the audit log with the file name as
                the target. The file is named
                <code>diagnostics-&lt;node-name&gt;-&lt;timestamp&gt;.zip</code>.
            </p>

            <p>
                Unlike a <Link to="/xmq_doc_backup">backup</Link>, which is a protected restore
                artefact containing secrets, the diagnostic archive is redacted and is not a
                restore format. Entries are stored without compression:
            </p>

            <table className="userManualTable">
                <thead><tr><th>Entry</th><th>Contents</th></tr></thead>
                <tbody>
                <tr>
                    <td><code>manifest.json</code></td>
                    <td>Format <code>xmq-diagnostic-archive</code>, version 1, creation time, node
                        name and ID, server version, configuration file path, and the list of
                        entries with their sizes. It also states that the accounts database is not
                        copied.</td>
                </tr>
                <tr>
                    <td><code>configuration.json</code></td>
                    <td>The effective configuration with secrets removed and URI credentials
                        masked.</td>
                </tr>
                <tr>
                    <td><code>node.json</code></td>
                    <td>Node name, node ID, host and port, server version, configuration file
                        path, whether the broker is running and when the archive was created.</td>
                </tr>
                <tr>
                    <td><code>statistics.json</code></td>
                    <td>Current broker counters (clients, publishes, drops, duplicates, rate
                        limits, Sparkplug invalid payloads, queues, retained and stored messages,
                        cluster links, uptime) and current host figures (CPU, memory, process
                        uptime) when the host metrics are available.</td>
                </tr>
                <tr>
                    <td><code>cluster.json</code></td>
                    <td>Whether clustering is enabled, this node's cluster coordinates, and the
                        stored cluster rows (node ID, name, host:port, state, last error, lease
                        seconds, links, with Redis/database URIs masked).</td>
                </tr>
                <tr>
                    <td><code>extensions.json</code></td>
                    <td>Each extension's name, instance, version, running/enabled state,
                        capabilities, delivery and drop counters, and its settings with secret,
                        password, token and API-key values replaced by <code>*****</code> and URI
                        credentials masked.</td>
                </tr>
                <tr>
                    <td><code>logs/…</code></td>
                    <td>
                        The tail of the server log (up to 5 MiB), the tails of the two most recent
                        rotated log files (up to 2 MiB each) and the tail of the audit log when it
                        is a different file (up to 1 MiB). A tail cut in the middle of a line
                        starts at the next whole line.
                    </td>
                </tr>
                <tr>
                    <td><code>metrics-history.jsonl</code></td>
                    <td>
                        The node's metric history for the last 24 hours from the configuration
                        database (<code>xmq_metric_history</code>), one JSON sample per line,
                        when that database is available and has samples.
                    </td>
                </tr>
                </tbody>
            </table>

            <p>
                The account database is deliberately not copied: it holds password verifiers and
                tokens, and in a cluster it is shared by every node. The archive is one node's
                bundle, built on that node; there is no cluster-wide archive. A password, private
                key or token is not put into it, but logs can still mention topics and client IDs,
                so it is support material rather than public output.
            </p>
        </section>
    </DocumentationPage>;
}
