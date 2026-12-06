import React from "react";
import DocumentationPage from "./DocumentationPage";

export default function XmqPubDocumentation() {
    return <DocumentationPage page="cli_pub">
        <p>
            The <code className="font-bold">xmq_pub</code> utility is a command-line client for MQTT version 5/3.1.1/3.1 used for publishing messages.
        </p>
        <section>
            <h2>Usage</h2>
            <p><code className="font-bold">xmq_pub [options]</code></p>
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
cat messages.txt | xmq_pub -h broker.example.com -t logs -s`}</pre>
        </section>
        <section>
            <h2>Options</h2>
            <ul>
                <li><code className="font-bold">-m</code>, <code className="font-bold">--message</code>: Message text.</li>
                <li><code className="font-bold">-q</code>, <code className="font-bold">--qos</code>: Message QOS: {0,1,2}. (Default: 0)</li>
                <li><code className="font-bold">-r</code>, <code className="font-bold">--repeat</code>: Message repeat count. (Default: 1)</li>
                <li><code className="font-bold">-x</code>, <code className="font-bold">--session-expiry-interval</code>: Session expiry interval, the default is no expire.</li>
                <li><code className="font-bold">-f</code>, <code className="font-bold">--message-file</code>: Send file content as message.</li>
                <li><code className="font-bold">-M</code>, <code className="font-bold">--max-inflight</code>: The maximum inflight messages for QoS 1/2. (Default: 128)</li>
                <li><code className="font-bold">-g</code>, <code className="font-bold">--message-rate</code>: Messages send rate, messages per second. (Default: 0)</li>
                <li><code className="font-bold">-t</code>, <code className="font-bold">--topic</code>: Message topic. Multiple topics can be separated by semicolon. The topic may include %ClientIndex% that is substituted by the client index (number).</li>
                <li><code className="font-bold">-R</code>, <code className="font-bold">--retain</code>: Publish as a retained message: the broker keeps the last one per topic and gives it to each new subscriber.</li>
                <li><code className="font-bold">-s</code>, <code className="font-bold">--stdin</code>: Read messages from stdin, one message for per line.</li>
                <li><code className="font-bold">--quiet</code>: Don't print to stdout.</li>
                <li><code className="font-bold">-d</code>, <code className="font-bold">--debug</code>: Print debug messages.</li>
                <li><code className="font-bold">--help</code>: Print this help.</li>
                <li><code className="font-bold">-c</code>, <code className="font-bold">--disable-clean-session</code>: Disable clean session.</li>
                <li><code className="font-bold">-l</code>, <code className="font-bold">--send-timestamp</code>: Inject a send timestamp at the beginning of each message. Used by <code className="font-bold">xmq_sub</code> for latency measurements.</li>
            </ul>
        </section>
    </DocumentationPage>;
}
