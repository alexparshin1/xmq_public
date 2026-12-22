import React from "react";
import DocumentationPage from "./DocumentationPage";

export default function XmqPubDocumentation() {
    return <DocumentationPage page="cli_pub">
        <p>
            The <code>xmq_pub</code> utility is a command-line client for MQTT version 5/3.1.1/3.1 used for publishing messages.
        </p>
        <section>
            <h2>Usage</h2>
            <p><code>xmq_pub [options]</code></p>
        </section>
        <section>
            <h2>Examples</h2>
            <pre className="userManualCode">{`# Publish one message to a topic:
xmq_pub -h broker.example.com -t sensors/temperature -m "22.5"

# Publish 1000 messages at 100 per second with QoS 1:
xmq_pub -h broker.example.com -t sensors/%ClientIndex% -r 1000 -g 100 -q 1

# Publish a retained message:
xmq_pub -h broker.example.com -t status -m "online" -R

# Read messages from stdin, one per line:
cat messages.txt | xmq_pub -h broker.example.com -t logs -s

# Publish with MQTT 5 properties (message expiry and user properties):
xmq_pub -h broker.example.com -t commands -m "reboot" -V 5 \\
       -D publish message-expiry-interval 60 \\
       -D publish user-property name source -D publish user-property value test-script`}</pre>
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
                <li><code>--encrypted</code>: Connect over TLS. Needed on its own only when no client certificate is used: a listener that does not ask for one still encrypts, and <code>--cafile</code> or <code>--cert</code>/<code>--key</code> imply this option. The encrypted listener is on a different port.</li>
                <li><code>--help</code>: Print this help.</li>
                <li><code>-h</code>, <code>--host</code>: Server hostname. (Default: <code>localhost</code>)</li>
                <li><code>-k</code>, <code>--keep-alive</code>: Keep alive seconds, 0 or omit to disable. (Default: 0)</li>
                <li><code>--key</code>: Path to client private key file.</li>
                <li><code>-M</code>, <code>--max-inflight</code>: The maximum inflight messages for QoS 1/2. (Default: 128)</li>
                <li><code>-m</code>, <code>--message</code>: Message text.</li>
                <li><code>-f</code>, <code>--message-file</code>: Send file content as message.</li>
                <li><code>-g</code>, <code>--message-rate</code>: Messages send rate, messages per second. (Default: 0)</li>
                <li><code>-P</code>, <code>--password</code>: Password.</li>
                <li><code>-p</code>, <code>--port</code>: Server port number. (Default: 1883)</li>
                <li><code>-D</code>, <code>--property</code>: Command properties. See <a href="#connect-properties">Connect Properties</a> and <a href="#publish-properties">Publish Properties</a> sections below. This parameter can be specified multiple times.</li>
                <li><code>-V</code>, <code>--protocol-version</code>: Protocol version: {'{3,4,5}'}. (Default: 3)</li>
                <li><code>-q</code>, <code>--qos</code>: Message QOS: {'{0,1,2}'}. (Default: 0)</li>
                <li><code>--quiet</code>: Don't print to stdout.</li>
                <li><code>-r</code>, <code>--repeat</code>: Message repeat count. (Default: 1)</li>
                <li><code>--result-interval</code>: How much time each reported result row covers, e.g. <code>30s</code> or <code>1m</code>. Omit to divide the run into ten intervals.</li>
                <li><code>-R</code>, <code>--retain</code>: Publish as a retained message: the broker keeps the last one per topic and gives it to each new subscriber.</li>
                <li><code>-l</code>, <code>--send-timestamp</code>: Inject a send timestamp at the beginning of each message. Used by <code>xmq_sub</code> for latency measurements.</li>
                <li><code>-x</code>, <code>--session-expiry-interval</code>: Session expiry interval, the default is no expire.</li>
                <li><code>-n</code>, <code>--sessions</code>: Number of sessions to connect. (Default: 1)</li>
                <li><code>--show-counters</code>: Show progress counters.</li>
                <li><code>--show-counters-csv</code>: Show progress counters in CSV format.</li>
                <li><code>-s</code>, <code>--stdin</code>: Read messages from stdin, one message per line.</li>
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
        <section>
            <h2 id="publish-properties">Publish Properties</h2>
            <p>
                The following properties can be provided with <code>-D</code> (or <code>--property</code>) arguments:
            </p>
            <ul>
                <li><code>content-type</code> (UTF-8 string)</li>
                <li><code>correlation-data</code> (binary data - note treated as a string in mosquitto_pub)</li>
                <li><code>message-expiry-interval</code> (32-bit unsigned integer)</li>
                <li><code>payload-format-indicator</code> (8-bit unsigned integer)</li>
                <li><code>response-topic</code> (UTF-8 string)</li>
                <li><code>topic-alias</code> (16-bit unsigned integer)</li>
                <li><code>user-property</code> (UTF-8 string pair)</li>
            </ul>
        </section>
        <section>
            <h2>Notes</h2>
            <ul>
                <li>Any of <code>--encrypted</code>, <code>--cafile</code> or <code>--cert</code>/<code>--key</code> sends this client over TLS, and <code>--cert</code> and <code>--key</code> must be given together. In that case, use the SSL port number (defaults to 8883). Otherwise, use the TCP port number (defaults to 1883).</li>
            </ul>
        </section>
    </DocumentationPage>;
}