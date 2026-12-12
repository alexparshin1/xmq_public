import React from "react";
import DocumentationPage from "./DocumentationPage";

export default function XmqQueryDocumentation() {
    return <DocumentationPage page="cli_query">
        <p>
            The <code>xmq_query</code> utility asks a running broker how many clients, subscription
            records or topics match a criterion, and prints one number. It is the command-line face
            of the Control API's <code>CountState</code> operation: it signs in, posts the query and
            prints the answer, so a shell script does not have to speak JSON.
        </p>
        <section>
            <h2>Usage</h2>
            <p><code>xmq_query [options] &lt;query&gt;</code></p>
            <p>
                The query is
                <code> SELECT COUNT(clients|subscriptions|topics) [WHERE condition [AND condition ...]]</code>.
                It is read-only and answers only a count: a write verb, a <code>SELECT *</code> or a
                request for rows is refused. The targets, the fields each one accepts, the
                comparisons and every refusal are described in the
                <a href="/xmq_doc_state_query">Broker State Query</a> page.
            </p>
        </section>
        <section>
            <h2>Examples</h2>
            <pre className="userManualCode">{`# Clients connected through one listener:
xmq_query --admin-password "$ADMIN_PASSWORD" \\
          "SELECT COUNT(clients) WHERE listener = 'tcp:1883' AND connected = true"

# Clients whose id starts with a prefix:
xmq_query --admin-password "$ADMIN_PASSWORD" "SELECT COUNT(clients) WHERE client_id LIKE 'pump-%'"

# Subscriptions to a tree, and subscriptions held by one client:
xmq_query --admin-password "$ADMIN_PASSWORD" \\
          "SELECT COUNT(subscriptions) WHERE filter LIKE 'sensors/%'"
xmq_query --admin-password "$ADMIN_PASSWORD" \\
          "SELECT COUNT(subscriptions) WHERE client_id = 'telemetry-gateway-1'"

# Topics under one level, by an MQTT filter:
xmq_query --admin-password "$ADMIN_PASSWORD" "SELECT COUNT(topics) WHERE topic = 'sites/+'"`}</pre>
            <p>
                A script asks for one figure and compares it. The number is the whole of standard
                output, so <code>$(...)</code> is the count:
            </p>
            <pre className="userManualCode">{`waiting=$(xmq_query --admin-password "$ADMIN_PASSWORD" \\
          "SELECT COUNT(clients) WHERE queue_depth >= 1000") || exit 1
[ "$waiting" -gt 0 ] && echo "$waiting clients are queueing"`}</pre>
        </section>
        <section>
            <h2>Options</h2>
            <ul>
                <li><code>-f</code>, <code>--configuration-file</code>: Configuration whose Control API port and certificate are used. The query itself is answered by the running broker, not read from this file.</li>
                <li><code>--api-host</code>: Host the configuration interface listens on. (Default: <code>127.0.0.1</code>)</li>
                <li><code>--api-port</code>: Configuration interface port. Zero takes it from the configuration file. (Default: <code>0</code>)</li>
                <li><code>--admin-user</code>: Administrator account used to sign in to the Control API. (Default: <code>admin</code>)</li>
                <li><code>--admin-password</code>: Administrator password for the Control API. Required.</li>
                <li><code>--ca-file</code>: Trusted certificate for the interface's TLS port. Empty takes the node certificate named by the configuration.</li>
                <li><code>--insecure</code>: Do not verify the interface's certificate. Only for a node whose certificate cannot be trusted from this machine.</li>
                <li><code>-h</code>, <code>--help</code>: Print this help.</li>
                <li><code>-v</code>, <code>--version</code>: Print the version and exit.</li>
            </ul>
        </section>
        <section>
            <h2>Output and exit codes</h2>
            <p>
                The count goes to standard output on one line. Exit code <code>0</code> means it was
                printed; <code>1</code> means the query was refused or the interface could not be
                reached, and the reason is on standard error. A refusal is the broker's own message,
                quoting the query and saying what is accepted:
            </p>
            <pre className="userManualCode">{`$ xmq_query --admin-password admin "SELECT * FROM clients"
State query 'SELECT * FROM clients': only a count can be read: write SELECT COUNT(clients),
COUNT(subscriptions) or COUNT(topics), not SELECT * FROM clients.
$ echo $?
1`}</pre>
            <p>
                A stopped broker is reported as such - "The broker is not running, so it holds no
                clients to count" - never as a count of zero, which would read as "nothing matched".
                A refusal from the interface or a broker that is not there is likewise an error and
                never a number.
            </p>
        </section>
    </DocumentationPage>;
}
