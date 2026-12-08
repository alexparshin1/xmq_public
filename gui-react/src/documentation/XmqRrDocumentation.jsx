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
                a responder that ignores the property will not answer at all.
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
xmq_rr -t health/ping -e health/replies -w 2 --quiet || echo "no answer"`}</pre>
        </section>
        <section>
            <h2>Options</h2>
            <ul>
                <li><code>-t</code>, <code>--topic</code>: Request topic to publish the request to. Required.</li>
                <li><code>-e</code>, <code>--response-topic</code>: Response topic to subscribe to for the reply. Required.</li>
                <li><code>-m</code>, <code>--message</code>: Request payload. (Default: empty)</li>
                <li><code>-q</code>, <code>--qos</code>: Message QOS: <code>{'{0,1,2}'}</code>. (Default: 0)</li>
                <li><code>-c</code>, <code>--count</code>: How many responses to wait for. (Default: 1)</li>
                <li><code>-w</code>, <code>--wait</code>: Seconds to wait for the responses before giving up. (Default: 10)</li>
                <li><code>-C</code>, <code>--correlation-data</code>: Correlation data for the request. Not sent when empty.</li>
                <li><code>--quiet</code>: Don't print the response payloads to stdout, only use the exit code.</li>
            </ul>
            <p>
                The connection options are the ones every XMQ client takes: <code>-h</code> host,
                <code>-p</code> port, <code>-u</code>/<code>-P</code> credentials, <code>-i</code>
                client id, <code>-V</code> protocol version, and the TLS options.
            </p>
        </section>
        <section>
            <h2>Exit codes</h2>
            <ul>
                <li><code>0</code> - at least one response arrived.</li>
                <li><code>1</code> - a connection failure, or no response within <code>--wait</code>.</li>
                <li><code>2</code> - <code>--topic</code> or <code>--response-topic</code> is missing.</li>
            </ul>
            <p>
                The subscription is acknowledged before the request is published, so a responder
                that answers immediately does not answer into a subscription that does not exist yet.
            </p>
        </section>
    </DocumentationPage>;
}
