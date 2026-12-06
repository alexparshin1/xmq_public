import React from "react";
import DocumentationPage from "./DocumentationPage";

export default function CommandLineUtilitiesDocumentation() {
    return <DocumentationPage page="command-line-utilities">
        <p>
            XMQ provides several command-line utilities for testing and interacting with the MQTT broker.
        </p>
        <section>
            <h2>Quick Start</h2>
            <p>All three utilities connect to a broker with <code>-h</code> (hostname, default <code>localhost</code>), <code>-p</code> (port, default <code>1883</code>), <code>-u</code> and <code>-P</code> (credentials), and <code>-V</code> (protocol version <code>3</code>, <code>4</code> or <code>5</code>). A typical session:</p>
            <pre className="userManualCode">{`# In one terminal, start receiving on a topic:
xmq_sub -h broker.example.com -t demo -v

# In another, publish to it:
xmq_pub -h broker.example.com -t demo -m "hello"`}</pre>
        </section>
        <section>
            <h2 id="cli-con">xmq_con</h2>
            <p>
                A client for connection tests and verification.
            </p>
            <p>
                <a href="/xmq_doc_cli_con">View details</a>
            </p>
        </section>
        <section>
            <h2 id="cli-pub">xmq_pub</h2>
            <p>
                A client for publishing messages to topics.
            </p>
            <p>
                <a href="/xmq_doc_cli_pub">View details</a>
            </p>
        </section>
        <section>
            <h2 id="cli-sub">xmq_sub</h2>
            <p>
                A client for subscribing to topics and receiving messages.
            </p>
            <p>
                <a href="/xmq_doc_cli_sub">View details</a>
            </p>
        </section>
    </DocumentationPage>;
}
