import React from "react";
import DocumentationPage from "./DocumentationPage";

export default function XmqSubDocumentation() {
    return <DocumentationPage page="cli_sub">
        <p>
            The <code>xmq_sub</code> utility is a command-line client for MQTT version 5/3.1.1/3.1 used for subscribing to topics and receiving messages.
        </p>
        <section>
            <h2>Usage</h2>
            <p><code>xmq_sub [options]</code></p>
        </section>
        <section>
            <h2>Examples</h2>
            <pre className="userManualCode">{`# Subscribe to a topic and print each received message:
xmq_sub -h broker.example.com -t sensors/temperature -v

# Subscribe to two topics at QoS 1, stop after 50 messages:
xmq_sub -h broker.example.com -t "sensors/temperature;sensors/humidity" -q 1 -C 50

# Subscribe and stop after 30 seconds of waiting:
xmq_sub -h broker.example.com -t status -W 30

# Subscribe with MQTT 5 properties (receive maximum and user properties):
xmq_sub -h broker.example.com -t events -V 5 -v \\
       -D connect receive-maximum 100 \\
       -D connect user-property name client -D connect user-property value xmq_sub`}</pre>
        </section>
        <section>
            <h2>Options</h2>
            <ul>
                <li><code>-A</code>, <code>--bind-address</code>: Local interface IP addresses to bind to, separated with comma.</li>
                <li><code>--cafile</code>: Path to CA certificates file.</li>
                <li><code>--cert</code>: Path to client certificate file.</li>
                <li><code>-i</code>, <code>--client-id</code>: Client id. (Default: <code>test-client</code>)</li>
                <li><code>-c</code>, <code>--disable-clean-session</code>: Disable clean session.</li>
                <li><code>-d</code>, <code>--debug</code>: Print debug messages.</li>
                <li><code>-W</code>, <code>--disconnect-after</code>: Disconnect after waiting for messages for N seconds. (Default: 0)</li>
                <li><code>--encrypted</code>: Connect over TLS. Needed on its own only when no client certificate is used: a listener that does not ask for one still encrypts, and <code>--cafile</code> or <code>--cert</code>/<code>--key</code> imply this option. The encrypted listener is on a different port.</li>
                <li><code>--help</code>: Print this help.</li>
                <li><code>-h</code>, <code>--host</code>: Server hostname. (Default: <code>localhost</code>)</li>
                <li><code>-k</code>, <code>--keep-alive</code>: Keep alive seconds, 0 or omit to disable. (Default: 0)</li>
                <li><code>--key</code>: Path to client private key file.</li>
                <li><code>-P</code>, <code>--password</code>: Password.</li>
                <li><code>-p</code>, <code>--port</code>: Server port number. (Default: 1883)</li>
                <li><code>-v</code>, <code>--print-messages</code>: Print received messages.</li>
                <li><code>-D</code>, <code>--property</code>: Command properties. See <a href="#connect-properties">Connect Properties</a> section below. This parameter can be specified multiple times.</li>
                <li><code>-V</code>, <code>--protocol-version</code>: Protocol version: {'{3,4,5}'}. (Default: 3)</li>
                <li><code>-q</code>, <code>--qos</code>: Message QOS: {'{0,1,2}'}. (Default: 0)</li>
                <li><code>--quiet</code>: Don't print messages to stdout.</li>
                <li><code>-C</code>, <code>--receive-count</code>: Disconnect and exit after receiving the 'msg_count' messages. (Default: 0)</li>
                <li><code>--result-interval</code>: How much time each reported result row covers, e.g. <code>30s</code> or <code>1m</code>. Omit to divide the run into ten intervals.</li>
                <li><code>-x</code>, <code>--session-expiry-interval</code>: Session expiry interval, the default is no expire.</li>
                <li><code>-n</code>, <code>--sessions</code>: Number of sessions to connect. (Default: 1)</li>
                <li><code>--show-counters</code>: Show progress counters.</li>
                <li><code>--show-counters-csv</code>: Show progress counters in CSV format.</li>
                <li><code>-t</code>, <code>--topic</code>: Message topic. Multiple topics can be separated by semicolon. The topic may include <code>%ClientIndex%</code> that is substituted by the client index (number).</li>
                <li><code>-L</code>, <code>--url</code>: Session URL. Possible example is <code>mqtt://user:password@127.0.0.1:1884/topic1</code>.</li>
                <li><code>-u</code>, <code>--username</code>: User name.</li>
                <li><code>--version</code>: Print the version and exit.</li>
            </ul>
        </section>
        <section>
            <h2 id="connect-properties">Connect Properties</h2>
            <p>
                The following properties can be provided with <code>-D</code> (or <code>--property</code>) arguments:
            </p>
            <ul>
                <li><code>authentication-data</code> (binary data - note treated as a string)</li>
                <li><code>authentication-method</code> (UTF-8 string pair)</li>
                <li><code>maximum-packet-size</code> (32-bit unsigned integer)</li>
                <li><code>receive-maximum</code> (16-bit unsigned integer)</li>
                <li><code>request-problem-information</code> (8-bit unsigned integer)</li>
                <li><code>request-response-information</code> (8-bit unsigned integer)</li>
                <li><code>session-expiry-interval</code> (32-bit unsigned integer, note use <code>-x</code> instead)</li>
                <li><code>topic-alias-maximum</code> (16-bit unsigned integer)</li>
                <li><code>user-property</code> (UTF-8 string pair)</li>
            </ul>
        </section>
    </DocumentationPage>;
}