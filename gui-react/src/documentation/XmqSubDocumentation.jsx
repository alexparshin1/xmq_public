import React from "react";
import DocumentationPage from "./DocumentationPage";

export default function XmqSubDocumentation() {
    return <DocumentationPage page="cli_sub">
        <p>
            The <code className="font-bold">xmq_sub</code> utility is a command-line client for MQTT version 5/3.1.1/3.1 used for subscribing to topics and receiving messages.
        </p>
        <section>
            <h2>Usage</h2>
            <p><code className="font-bold">xmq_sub [options]</code></p>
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
                <li><code className="font-bold">-W</code>, <code className="font-bold">--disconnect-after</code>: Disconnect after waiting for messages for N seconds. (Default: 0)</li>
                <li><code className="font-bold">-C</code>, <code className="font-bold">--receive-count</code>: Disconnect and exit after receiving the 'msg_count' messages. (Default: 0)</li>
                <li><code className="font-bold">-x</code>, <code className="font-bold">--session-expiry-interval</code>: Session expiry interval, the default is no expire.</li>
                <li><code className="font-bold">-q</code>, <code className="font-bold">--qos</code>: Message QOS: {0,1,2}. (Default: 0)</li>
                <li><code className="font-bold">-t</code>, <code className="font-bold">--topic</code>: Message topic. Multiple topics can be separated by semicolon. The topic may include %ClientIndex% that is substituted by the client index (number).</li>
                <li><code className="font-bold">--quiet</code>: Don't print to stdout.</li>
                <li><code className="font-bold">-d</code>, <code className="font-bold">--debug</code>: Print debug messages.</li>
                <li><code className="font-bold">--help</code>: Print this help.</li>
                <li><code className="font-bold">-c</code>, <code className="font-bold">--disable-clean-session</code>: Disable clean session.</li>
                <li><code className="font-bold">-v</code>, <code className="font-bold">--print-messages</code>: Print received messages.</li>
            </ul>
        </section>
    </DocumentationPage>;
}
