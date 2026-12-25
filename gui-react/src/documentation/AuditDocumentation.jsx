import React from "react";
import DocumentationPage from "./DocumentationPage";

export default function AuditDocumentation() {
    return <DocumentationPage page="audit">
        <section>
            <h4 id="audit">Audit log</h4>

            <p>
                XMQ can record administrative and security-relevant actions in an append-only file.
                Each event is one JSON object on its own line, written as the action happens. The
                record names who acted, from which address, what was done, to which object, on which
                node, and whether it succeeded.
            </p>

            <p>
                The log is local to each node, like the server log and the configuration interface
                certificate. A cluster with three nodes has three audit files; the <code>node</code>
                and <code>node_address</code> fields say which node wrote a record.
            </p>

            <h4 id="audit-configuration">Configuration</h4>

            <p>
                Open <b>Configuration → Audit</b>, choose whether the log is enabled, set the file,
                and press <b>Save</b>. The new destination is used at once; no broker restart is
                needed. The same section can be written in <code>xmq_server.conf</code>:
            </p>

            <pre className="userManualCode">{`"audit": {
  "enabled": true,
  "path": "audit.log",
  "keep_days": 0
}`}</pre>

            <table className="userManualTable">
                <thead><tr><th>Key</th><th>Meaning</th><th>Default</th></tr></thead>
                <tbody>
                <tr><td><code>enabled</code></td><td>Whether administrative actions are recorded.</td><td><code>true</code></td></tr>
                <tr><td><code>path</code></td><td>Active audit file. A bare name is resolved in the broker's logs directory, beside the server log; empty uses <code>audit.log</code> there. A path with a directory part is used as written.</td><td><code>audit.log</code></td></tr>
                <tr><td><code>keep_days</code></td><td>Number of daily rotated files to keep; zero keeps every rotated file. Negative values are refused by <code>--check-config</code> and the interface.</td><td><code>0</code></td></tr>
                </tbody>
            </table>

            <p>
                The section stays in the node's configuration file when the rest of the node's
                settings live in a shared SQL database, because the path names a file on this
                machine.
            </p>

            <h4 id="audit-format">Record format</h4>

            <p>
                A record is a JSON object with these fields, in this order:
            </p>

            <pre className="userManualCode">{`{"timestamp":"2026-12-25T14:02:11.482+11:00","node":"primary","node_address":"broker1:8883",
 "user":"admin","source":"control-api","source_address":"127.0.0.1","operation":"user.add",
 "target":"alice","result":"success","detail":""}`}</pre>

            <table className="userManualTable">
                <thead><tr><th>Field</th><th>Meaning</th></tr></thead>
                <tbody>
                <tr><td><code>timestamp</code></td><td>ISO 8601 local time with milliseconds and the local UTC offset.</td></tr>
                <tr><td><code>node</code></td><td>This node's name.</td></tr>
                <tr><td><code>node_address</code></td><td>The address other nodes reach this one at.</td></tr>
                <tr><td><code>user</code></td><td>The account whose credentials made the request, or the account name attempted in a failed sign-in.</td></tr>
                <tr><td><code>source</code></td><td>The channel the request arrived through: <code>control-api</code>.</td></tr>
                <tr><td><code>source_address</code></td><td>The client's network address. For a request through a reverse proxy on this machine, the proxy's <code>Remote-Ip</code> header value is recorded instead.</td></tr>
                <tr><td><code>operation</code></td><td>The operation name, such as <code>login</code>, <code>user.add</code>, <code>permissions.add</code>, <code>listener.modify</code>, <code>server.stop</code> or <code>cluster.join</code>.</td></tr>
                <tr><td><code>target</code></td><td>The object of the action: an account, a rule's group and filter, a listener and its port, a node, and so on.</td></tr>
                <tr><td><code>result</code></td><td><code>success</code> or <code>failure</code>.</td></tr>
                <tr><td><code>detail</code></td><td>Empty on success; the reason on a failed sign-in.</td></tr>
                </tbody>
            </table>

            <p>
                Recorded operations include sign-in success and failure, account and group changes,
                topic-permission changes, listener changes, server start/stop/reload, limits,
                persistence, logging, Prometheus, web-interface, initial-setup, extension, bridge,
                TLS-key and audit-settings changes, Mosquitto imports, account exports and accepted
                cluster operations. Read-only requests such as listing sessions or reading the
                statistics are not recorded.
            </p>

            <h4 id="audit-rotation">Rotation and retention</h4>

            <p>
                The first write after the local calendar day changes rotates the active file: the
                old file is renamed by appending a timestamp,
                <code>audit.log.20261225.2359</code>, and a fresh active file is started. When
                <code>keep_days</code> is greater than zero, the oldest such archives are removed so
                that at most that many remain; <code>0</code> keeps all of them. Only files whose
                names look like this log's own archives are ever removed.
            </p>

            <p>
                On Unix the active file is made readable and writable only by its owner. On a
                packaged installation that means the service account; the directory must belong to
                that account.
            </p>

            <h4 id="audit-failures">When the log cannot be written</h4>

            <p>
                The audit log is fail-closed for administrative changes. Before an action changes
                the configuration, the broker opens and rotates the audit file; if that fails (a
                bad path, insufficient permission, a full or read-only filesystem), the action is
                refused with the file's error and nothing is changed. A sign-in cannot complete if
                its success cannot be recorded.
            </p>

            <p>
                A failed sign-in is also recorded, with the attempted account in <code>user</code>
                and the reason in <code>detail</code>. The audit file records no passwords,
                configuration values or message payloads.
            </p>

            <h4 id="audit-limits">What it does not cover</h4>

            <p>
                This log covers the configuration interface's operations. MQTT client
                authentication failures, topic-permission denials and ordinary publish/subscribe
                traffic are not written to it; they belong to the server log subjects and topic
                permissions rather than to this audit trail.
            </p>
        </section>
    </DocumentationPage>;
}
