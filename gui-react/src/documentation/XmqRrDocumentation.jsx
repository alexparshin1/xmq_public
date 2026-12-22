import React from "react";
import DocumentationPage from "./DocumentationPage";

export default function XmqRrDocumentation() {
    return <DocumentationPage page="cli_rr">
        <p>
            The <code>xmq_rr</code> utility is a command-line request/response client for MQTT
            version 5. It subscribes to a response topic, publishes one request that names it, prints
            the replies, and exits.
        </p>
        <section>
            <h2>Usage</h2>
            <p><code>xmq_rr [options]</code></p>
            <p>
                The request carries the MQTT 5 <b>Response Topic</b> property, and optionally
                <b> Correlation Data</b>, so an MQTT 5 responder knows where and with what
                reference to answer. That is the request/response pattern of MQTT 5, section 4.10;
                a responder that ignores the property will not answer at all. The properties need
                <code>-V 5</code>; on MQTT 3 the request goes out without them.
            </p>
        </section>
        <section>
            <h2>Examples</h2>
            <pre className="userManualCode">{`# Ask a service and print its reply:
xmq_rr -h broker.example.com -t services/time/get -e client/replies/42 -q 1

# Send a request with a payload and correlation data, waiting up to 30 seconds:
xmq_rr -h broker.example.com -t sensors/calibrate -e replies/calibrate \\
       -m '{"offset":0.5}' -C request-4711 -w 30

# Use it as a health check: the exit code is what matters, the reply is not printed:
xmq_rr -t health/ping -e health/replies -w 2 --quiet || echo "no answer"

# Send a request with MQTT 5 properties (correlation data and user properties):
xmq_rr -h broker.example.com -t sensors/calibrate -e replies/calibrate -V 5 \\
       -m '{"offset":0.5}' -C request-4711 \\
       -D publish user-property name source -D publish user-property value test-script`}</pre>
        </section>
        <section>
            <h2>Options</h2>
            <ul>
                <li><code>-A</code>, <code>--bind-address</code>: Local interface IP addresses to bind to, separated with comma.</li>
                <li><code>--cafile</code>: Path to CA certificates file.</li>
                <li><code>--cert</code>: Path to client certificate file.</li>
                <li><code>-i</code>, <code>--client-id</code>: Client id. (Default: <code>test-client</code>)</li>
                <li><code>-C</code>, <code>--correlation-data</code>: Correlation data for the request. Not sent when empty.</li>
                <li><code>-c</code>, <code>--count</code>: How many responses to wait for. (Default: 1)</li>
                <li><code>-d</code>, <code>--debug</code>: Print debug messages.</li>
                <li><code>--encrypted</code>: Connect over TLS. Needed on its own only when no client certificate is used: a listener that does not ask for one still encrypts, and <code>--cafile</code> or <code>--cert</code>/<code>--key</code> imply this option. The encrypted listener is on a different port.</li>
                <li><code>--help</code>: Print this help.</li>
                <li><code>-h</code>, <code>--host</code>: Server hostname. (Default: <code>localhost</code>)</li>
                <li><code>-k</code>, <code>--keep-alive</code>: Keep alive seconds, 0 or omit to disable. (Default: 0)</li>
                <li><code>--key</code>: Path to client private key file.</li>
                <li><code>-m</code>, <code>--message</code>: Request payload. (Default: empty)</li>
                <li><code>-P</code>, <code>--password</code>: Password.</li>
                <li><code>-p</code>, <code>--port</code>: Server port number. (Default: 1883)</li>
                <li><code>-D</code>, <code>--property</code>: Command properties. See <a href="#connect-properties">Connect Properties</a> section below. This parameter can be specified multiple times.</li>
                <li><code>-V</code>, <code>--protocol-version</code>: Protocol version: {'{3,4,5}'}. (Default: 3)</li>
                <li><code>-q</code>, <code>--qos</code>: Message QOS: {'{0,1,2}'}. (Default: 0)</li>
                <li><code>--quiet</code>: Don't print the response payloads to stdout, only use the exit code.</li>
                <li><code>-e</code>, <code>--response-topic</code>: Response topic to subscribe to for the reply. Required.</li>
                <li><code>--result-interval</code>: How much time each reported result row covers, e.g. <code>30s</code> or <code>1m</code>. Omit to divide the run into ten intervals.</li>
                <li><code>-n</code>, <code>--sessions</code>: Not supported: the tool sends one request per run, and several sessions would count one reply once per session. A value other than 1 is refused with exit code 2.</li>
                <li><code>--show-counters</code>: Show progress counters.</li>
                <li><code>--show-counters-csv</code>: Show progress counters in CSV format.</li>
                <li><code>-t</code>, <code>--topic</code>: Request topic to publish the request to. Required.</li>
                <li><code>-L</code>, <code>--url</code>: Session URL. Possible example is <code>mqtt://user:password@127.0.0.1:1884/topic1</code>.</li>
                <li><code>-u</code>, <code>--username</code>: User name.</li>
                <li><code>--version</code>: Print the version and exit.</li>
                <li><code>-w</code>, <code>--wait</code>: Seconds to wait for the responses before giving up. (Default: 10)</li>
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
        <section>
            <h2>Exit codes</h2>
            <ul>
                <li><code>0</code> - at least one response arrived.</li>
                <li><code>1</code> - a connection failure, or no response within <code>--wait</code>.</li>
                <li><code>2</code> - <code>--topic</code> or <code>--response-topic</code> is missing, or more than one session was asked for.</li>
            </ul>
            <p>
                The subscription is acknowledged before the request is published, so a responder
                that answers immediately does not answer into a subscription that does not exist yet.
            </p>
        </section>
    </DocumentationPage>;
}