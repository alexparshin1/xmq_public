import React from "react";
import {Link} from "react-router-dom";
import DocumentationPage from "./DocumentationPage";

export default function XmqConDocumentation() {
    return <DocumentationPage page="cli_con">
        <p>
            The <code>xmq_con</code> utility is a command-line client for MQTT version 5/3.1.1/3.1 used to test and verify connections.
        </p>
        <section>
            <h2>Usage</h2>
            <p><code>xmq_con [options]</code></p>
        </section>
        <section>
            <h2>Examples</h2>
            <pre className="userManualCode">{`# Connect once to a broker on localhost:
xmq_con

# Connect to a remote broker with credentials:
xmq_con -h broker.example.com -p 1883 -u user -P password

# Open 100 sessions at 50 per second, reporting a row every 30s:
xmq_con -h broker.example.com -n 100 -R 50 --result-interval 30s

# MQTT 5 with connect properties (receive maximum and user properties):
xmq_con -h broker.example.com -V 5 -D connect receive-maximum 10 -D connect user-property name test -D connect user-property value demo

# Connect over TLS with a CA certificate (the certificate alone implies TLS):
xmq_con -h broker.example.com -p 8883 --cafile /path/to/ca.crt

# Bind to specific network interfaces (multiple IP addresses):
xmq_con -h broker.example.com -n 50 -A 192.168.1.1,192.168.1.2`}</pre>
        </section>
        <section>
            <h2>Options</h2>
            <ul>
                <li><code>-A</code>, <code>--bind-address</code>: Local interface IP addresses to bind to, separated with comma.</li>
                <li><code>--cafile</code>: Path to CA certificates file.</li>
                <li><code>--cert</code>: Path to client certificate file.</li>
                <li><code>-i</code>, <code>--client-id</code>: Client id. (Default: <code>test-client</code>)</li>
                <li><code>-R</code>, <code>--connect-rate</code>: Connect rate per second.</li>
                <li><code>-d</code>, <code>--debug</code>: Print debug messages.</li>
                <li><code>--encrypted</code>: Connect over TLS. Needed on its own only when no client certificate is used: a listener that does not ask for one still encrypts, and <code>--cafile</code> or <code>--cert</code>/<code>--key</code> imply this option. The encrypted listener is on a different port.</li>
                <li><code>-?</code>, <code>--help</code>: Print this help.</li>
                <li><code>-h</code>, <code>--host</code>: Server hostname. (Default: <code>localhost</code>)</li>
                <li><code>-k</code>, <code>--keep-alive</code>: Keep alive seconds, 0 or omit to disable. (Default: 0)</li>
                <li><code>--key</code>: Path to client private key file.</li>
                <li><code>-P</code>, <code>--password</code>: Password.</li>
                <li><code>-p</code>, <code>--port</code>: Server port number. (Default: 1883)</li>
                <li><code>-D</code>, <code>--property</code>: Command properties. See <a href="#connect-properties">Connect Properties</a> section below. This parameter can be specified multiple times.</li>
                <li><code>-V</code>, <code>--protocol-version</code>: Protocol version: {3,4,5}. (Default: 3)</li>
                <li><code>--quiet</code>: Don't print to stdout.</li>
                <li><code>--result-interval</code>: How much time each reported result row covers, e.g. <code>30s</code> or <code>1m</code>. Omit to divide the run into ten intervals.</li>
                <li><code>-n</code>, <code>--sessions</code>: Number of sessions to connect. (Default: 1)</li>
                <li><code>--show-counters</code>: Show progress counters.</li>
                <li><code>--show-counters-csv</code>: Show progress counters in CSV format.</li>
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
