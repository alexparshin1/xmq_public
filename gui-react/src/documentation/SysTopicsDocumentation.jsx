import React from "react";
import DocumentationPage from "./DocumentationPage";

export default function SysTopicsDocumentation() {
    return <DocumentationPage page="sys-topics">
        <section>
            <h4 id="sys-topics">System topics ($SYS)</h4>

            <p>
                XMQ publishes its own broker and process metrics under <code>$SYS/broker/...</code>.
                They are ordinary MQTT topics for subscribers, but reserved for the broker:
                clients cannot publish to <code>$SYS/...</code>, and the values are held in
                memory only, never written to Redis or SQL persistence. Each node publishes its own
                set and answers for itself.
            </p>

            <p>
                Every message is QoS 0 and retained, so a client that subscribes receives the
                current value immediately and later updates as they are published. Payloads are
                UTF-8 text: decimal numbers, except <code>$SYS/broker/version</code>,
                <code>$SYS/broker/uptime</code> and <code>$SYS/broker/time</code>, which carry the
                formats noted below. For example:
            </p>

            <pre className="userManualCode">{`xmq_sub -h broker.example.com -p 1883 -t '$SYS/#' -v`}</pre>

            <p>
                <code>#</code> and <code>+</code> at the start of a filter do not match topics
                beginning with <code>$</code>, as MQTT requires: subscribe to <code>$SYS/#</code> or
                a named subtree such as <code>$SYS/broker/clients/+</code> rather than
                <code>#</code>. A mounted listener is no exception - <code>$SYS</code> is the
                broker's own namespace and is not prefixed by the listener's mount point.
                Subscriptions follow the normal topic-permission rules, so a client needs
                permission to subscribe to the <code>$SYS</code> filter it asks for.
            </p>

            <h5 id="sys-topics-refresh">Refresh and lifetime</h5>

            <p>
                The broker's statistics thread runs every
                <code>server_limits.sys_interval</code> seconds: one second by default, accepted
                in the range 1 to 3600. The same scan samples the broker process's CPU and memory,
                so changing <code>sys_interval</code> on the Server Limits page changes both
                without a restart. Cumulative counters are published when their value changes;
                gauges such as queue depths, CPU and memory are published on every scan, and
                <code>$SYS/broker/uptime</code> and <code>$SYS/broker/time</code> with them.
                <code>$SYS/broker/version</code> is published once when the scan starts.
            </p>

            <p>
                All values are in memory only and are reset on a broker restart. The cumulative
                counters count from the start of this broker process, not from the start of the
                node. The retained values on <code>$SYS</code> are not counted in
                <code>$SYS/broker/messages/retained/count</code> (that counter covers retained
                messages published by clients), do not expire, and are not persisted or shared
                between cluster nodes.
            </p>

            <h5 id="sys-topics-values">Topics</h5>

            <table className="userManualTable">
                <thead>
                <tr>
                    <th>Topic</th>
                    <th>Value</th>
                    <th>Updates</th>
                </tr>
                </thead>
                <tbody>
                <tr>
                    <td><code>$SYS/broker/version</code></td>
                    <td>Broker version string, for example <code>1.2.3</code>.</td>
                    <td>Once at start.</td>
                </tr>
                <tr>
                    <td><code>$SYS/broker/time</code></td>
                    <td>Broker local time, ISO 8601 with milliseconds and UTC offset.</td>
                    <td>Every scan.</td>
                </tr>
                <tr>
                    <td><code>$SYS/broker/uptime</code></td>
                    <td>Time since the broker started, formatted <code>H:MM:SS</code>.</td>
                    <td>Every scan.</td>
                </tr>
                <tr>
                    <td><code>$SYS/broker/clients/connected</code></td>
                    <td>Client sessions with an active connection.</td>
                    <td>On change.</td>
                </tr>
                <tr>
                    <td><code>$SYS/broker/clients/disconnected</code></td>
                    <td>Persistent sessions currently without a connection and kept for their
                        client to return.</td>
                    <td>On change.</td>
                </tr>
                <tr>
                    <td><code>$SYS/broker/clients/maximum</code></td>
                    <td>High-water mark of connected clients since the broker started.</td>
                    <td>On change.</td>
                </tr>
                <tr>
                    <td><code>$SYS/broker/clients/total</code></td>
                    <td>Connected and disconnected sessions together.</td>
                    <td>On change.</td>
                </tr>
                <tr>
                    <td><code>$SYS/broker/load/bytes/received</code></td>
                    <td>Bytes received from clients on MQTT connections.</td>
                    <td>On change.</td>
                </tr>
                <tr>
                    <td><code>$SYS/broker/load/bytes/sent</code></td>
                    <td>Bytes sent to clients on MQTT connections.</td>
                    <td>On change.</td>
                </tr>
                <tr>
                    <td><code>$SYS/broker/messages/received</code></td>
                    <td>MQTT packets of every type received from clients, including control
                        packets such as SUBSCRIBE, PING and acknowledgements.</td>
                    <td>On change.</td>
                </tr>
                <tr>
                    <td><code>$SYS/broker/messages/sent</code></td>
                    <td>MQTT packets of every type sent to clients.</td>
                    <td>On change.</td>
                </tr>
                <tr>
                    <td><code>$SYS/broker/messages/publish/received</code></td>
                    <td>PUBLISH messages received from clients.</td>
                    <td>On change.</td>
                </tr>
                <tr>
                    <td><code>$SYS/broker/messages/publish/sent</code></td>
                    <td>PUBLISH messages sent to clients.</td>
                    <td>On change.</td>
                </tr>
                <tr>
                    <td><code>$SYS/broker/messages/publish/dropped</code></td>
                    <td>PUBLISH messages dropped instead of being queued or delivered: session queue
                        limits (<code>queue_limits.max_size</code>, <code>max_bytes</code>), the
                        broker-wide <code>server_limits.memory_limit</code>, or a QoS 0 publication
                        for an offline session with <code>queue_qos0_messages</code> off.</td>
                    <td>On change.</td>
                </tr>
                <tr>
                    <td><code>$SYS/broker/messages/retained/count</code></td>
                    <td>Retained messages currently stored for clients.</td>
                    <td>On change.</td>
                </tr>
                <tr>
                    <td><code>$SYS/broker/messages/stored</code></td>
                    <td>Messages held for later delivery: retained messages
                        (<code>$SYS/broker/messages/retained/count</code>) plus messages held in
                        session queues, in flight and waiting alike.</td>
                    <td>Every scan.</td>
                </tr>
                <tr>
                    <td><code>$SYS/broker/subscriptions/count</code></td>
                    <td>Number of topic names in the broker's topic cache, updated on subscribe and
                        unsubscribe. The cache holds publication topics, subscription filters and
                        the broker's own namespaces alike, so this is not a count of client
                        subscriptions.</td>
                    <td>On change.</td>
                </tr>
                <tr>
                    <td><code>$SYS/broker/queues/receive/length</code></td>
                    <td>Session work items queued for the receive threads.</td>
                    <td>Every scan.</td>
                </tr>
                <tr>
                    <td><code>$SYS/broker/queues/send/length</code></td>
                    <td>Session work items queued for the send threads.</td>
                    <td>Every scan.</td>
                </tr>
                <tr>
                    <td><code>$SYS/broker/queues/delivery/length</code></td>
                    <td>Delivery tasks queued for the message-delivery threads.</td>
                    <td>Every scan.</td>
                </tr>
                <tr>
                    <td><code>$SYS/broker/system/cpu/percent</code></td>
                    <td>Broker process CPU use as a percentage of one core, rounded to a whole
                        percent. May exceed 100 on a multi-core machine.</td>
                    <td>Every scan.</td>
                </tr>
                <tr>
                    <td><code>$SYS/broker/system/memory/rss_bytes</code></td>
                    <td>Resident memory of the broker process, in bytes.</td>
                    <td>Every scan.</td>
                </tr>
                <tr>
                    <td><code>$SYS/broker/cluster/messages/received</code></td>
                    <td>Publications received from other cluster nodes. Zero on a standalone
                        node.</td>
                    <td>On change.</td>
                </tr>
                <tr>
                    <td><code>$SYS/broker/connection/&lt;client id&gt;/state</code></td>
                    <td>A bridge's connection state, per Mosquitto 2.1: retained <code>1</code>
                        when connected, <code>0</code> when the link dropped. The bridge's own
                        client id, configured or derived.</td>
                    <td>On change.</td>
                </tr>
                </tbody>
            </table>

            <p>
                <code>$SYS/broker/messages/stored</code> is the total the Dashboard calls "Stored
                messages" and Prometheus exports as <code>xmq_broker_stored_messages</code>. It is
                the sum of <code>$SYS/broker/messages/retained/count</code> and the messages
                currently held in session queues (in flight and waiting); the retained part is also
                available on its own under <code>$SYS/broker/messages/retained/count</code>.
                The <code>$SYS/broker/subscriptions/count</code> name is kept for Mosquitto
                compatibility, but XMQ fills it from its topic cache rather than from the
                subscription managers. Use <b>Broker State Query</b> (<code>xmq_query</code> with
                <code>SELECT COUNT(subscriptions)</code>) for a real count of subscriptions.
            </p>

            <h5 id="sys-topics-access">Publishing and reading</h5>

            <p>
                A client cannot publish to <code>$SYS/...</code>: the publication is ignored and the
                broker's own values continue unchanged. The broker publishes these messages from
                its own internal domain, so ACL rules for publishing do not protect or block them.
                For subscriptions, ordinary topic-permission rules apply - grant a group or user a
                subscribe rule for the <code>$SYS</code> subtree it needs, or leave ACL open as
                the deployment requires.
            </p>

            <p>
                The same counters are available outside MQTT through the JSON statistics API
                (<code>GetStatistics</code>), <code>xmq_signal statistics</code>, the Dashboard,
                and the Prometheus endpoint described on the <b>Prometheus</b> page. Prometheus
                exports gauges and counters under <code>xmq_...</code> names; the two process
                figures above are also published on <code>$SYS</code> from the same sampler.
            </p>
        </section>
    </DocumentationPage>;
}
