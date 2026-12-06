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
cat messages.txt | xmq_pub -h broker.example.com -t logs -s`}</pre>
        </section>
        <section>
            <h2>Options</h2>
            <ul>
                <li><code>-m</code>, <code>--message</code>: Message text.</li>
                <li><code>-q</code>, <code>--qos</code>: Message QOS: <code>{'{0,1,2}'}</code>. (Default: 0)</li>
                <li><code>-r</code>, <code>--repeat</code>: Message repeat count. (Default: 1)</li>
                <li><code>-x</code>, <code>--session-expiry-interval</code>: Session expiry interval, the default is no expire.</li>
                <li><code>-f</code>, <code>--message-file</code>: Send file content as message.</li>
                <li><code>-M</code>, <code>--max-inflight</code>: The maximum inflight messages for QoS 1/2. (Default: 128)</li>
                <li><code>-g</code>, <code>--message-rate</code>: Messages send rate, messages per second. (Default: 0)</li>
                <li><code>-t</code>, <code>--topic</code>: Message topic. Multiple topics can be separated by semicolon. The topic may include %ClientIndex% that is substituted by the client index (number).</li>
                <li><code>-R</code>, <code>--retain</code>: Publish as a retained message: the broker keeps the last one per topic and gives it to each new subscriber.</li>
                <li><code>-s</code>, <code>--stdin</code>: Read messages from stdin, one message for per line.</li>
                <li><code>--quiet</code>: Don't print to stdout.</li>
                <li><code>-d</code>, <code>--debug</code>: Print debug messages.</li>
                <li><code>--help</code>: Print this help.</li>
                <li><code>-c</code>, <code>--disable-clean-session</code>: Disable clean session.</li>
                <li><code>-l</code>, <code>--send-timestamp</code>: Inject a send timestamp at the beginning of each message. Used by <code>xmq_sub</code> for latency measurements.</li>
            </ul>
        </section>
    </DocumentationPage>;
}
