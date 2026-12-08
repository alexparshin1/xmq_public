import React from "react";
import {Link} from "react-router-dom";
import DocumentationPage from "./DocumentationPage";

export default function CommandLineUtilitiesDocumentation() {
    return <DocumentationPage page="command-line-utilities">
        <p>
            XMQ provides several command-line utilities for testing and interacting with the MQTT broker.
            These four are the MQTT clients; the load-test tools - <code>xmq_scn</code>,
            <code>xmq_scn_cluster</code> and <code>xmq_runner</code> - are described under{" "}
            <Link to="/xmq_doc_testing">Testing</Link>.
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
                <Link to="/xmq_doc_cli_con">View details</Link>
            </p>
        </section>
        <section>
            <h2 id="cli-pub">xmq_pub</h2>
            <p>
                A client for publishing messages to topics.
            </p>
            <p>
                <Link to="/xmq_doc_cli_pub">View details</Link>
            </p>
        </section>
        <section>
            <h2 id="cli-sub">xmq_sub</h2>
            <p>
                A client for subscribing to topics and receiving messages.
            </p>
            <p>
                <Link to="/xmq_doc_cli_sub">View details</Link>
            </p>
        </section>
        <section>
            <h2 id="cli-rr">xmq_rr</h2>
            <p>
                A request/response client: it asks one MQTT 5 service and prints what comes back.
            </p>
            <p>
                <Link to="/xmq_doc_cli_rr">View details</Link>
            </p>
        </section>
    </DocumentationPage>;
}
