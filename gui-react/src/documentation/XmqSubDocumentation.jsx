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
xmq_sub -h broker.example.com -t status -W 30`}</pre>
        </section>
        <section>
            <h2>Options</h2>
            <ul>
                <li><code>-W</code>, <code>--disconnect-after</code>: Disconnect after waiting for messages for N seconds. (Default: 0)</li>
                <li><code>-C</code>, <code>--receive-count</code>: Disconnect and exit after receiving the 'msg_count' messages. (Default: 0)</li>
                <li><code>-x</code>, <code>--session-expiry-interval</code>: Session expiry interval, the default is no expire.</li>
                <li><code>-q</code>, <code>--qos</code>: Message QOS: <code>{'{0,1,2}'}</code>. (Default: 0)</li>
                <li><code>-t</code>, <code>--topic</code>: Message topic. Multiple topics can be separated by semicolon. The topic may include %ClientIndex% that is substituted by the client index (number).</li>
                <li><code>--quiet</code>: Don't print to stdout.</li>
                <li><code>-d</code>, <code>--debug</code>: Print debug messages.</li>
                <li><code>--help</code>: Print this help.</li>
                <li><code>-c</code>, <code>--disable-clean-session</code>: Disable clean session.</li>
                <li><code>-v</code>, <code>--print-messages</code>: Print received messages.</li>
            </ul>
        </section>
    </DocumentationPage>;
}
