import React from "react";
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

# MQTT 5 with a connect property:
xmq_con -h broker.example.com -V 5 -D connect receive-maximum 10`}</pre>
        </section>
        <section>
            <h2>Options</h2>
            <ul>
                <li><code>-n</code>, <code>--sessions</code>: Number of sessions to connect. (Default: 1)</li>
                <li><code>-R</code>, <code>--connect-rate</code>: Connect rate per second.</li>
                <li><code>--result-interval</code>: How much time each reported result row covers, e.g. <code>30s</code> or <code>1m</code>.</li>
                <li><code>--quiet</code>: Don't print to stdout.</li>
                <li><code>-d</code>, <code>--debug</code>: Print debug messages.</li>
                <li><code>-?</code>, <code>--help</code>: Print this help.</li>
            </ul>
        </section>
        <section>
            <h2>Connect Properties</h2>
            <p>The following properties can be provided:</p>
            <ul>
                <li><code>authentication-data</code> (binary data - note treated as a string)</li>
                <li><code>authentication-method</code> (UTF-8 string pair)</li>
                <li><code>maximum-packet-size</code> (32-bit unsigned integer)</li>
                <li><code>receive-maximum</code> (16-bit unsigned integer)</li>
                <li><code>request-problem-information</code> (8-bit unsigned integer)</li>
                <li><code>request-response-information</code> (8-bit unsigned integer)</li>
                <li><code>session-expiry-interval</code> (32-bit unsigned integer, note use -x instead)</li>
                <li><code>topic-alias-maximum</code> (16-bit unsigned integer)</li>
                <li><code>user-property</code> (UTF-8 string pair)</li>
            </ul>
        </section>
    </DocumentationPage>;
}
