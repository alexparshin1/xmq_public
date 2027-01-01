import React from "react";
import DocumentationPage from "./DocumentationPage";

export default function MqttAddonsDocumentation() {
    return <DocumentationPage page="mqtt-addons">
            <section>
            <h4 id="mqtt-addons">MQTT add-ons</h4>

            <p>
                The broker can publish broker-side events as ordinary MQTT messages and declare
                shared subscriptions that queue before any client subscribes. These are the
                HiveMQ MQTT add-ons: analytical topics (<code>$expired</code>,
                <code>$dropped</code>, <code>$dead</code>), the client lifecycle topic
                (<code>$client-events</code>) and declared shared subscriptions. All of them are
                off by default and configured in the <code>mqtt_addons</code> section of
                <code>xmq_server.conf</code>, or on <b>Configuration → MQTT Add-ons</b>
                (control operation <code>MqttAddonsControl</code>, <code>edit_config</code>
                permission, audited as <code>mqtt_addons.set</code>).
            </p>

            <h4 id="mqtt-addons-analytical">Analytical topics</h4>

            <p>
                <code>expired_enabled</code>, <code>dropped_enabled</code> and
                <code>dead_enabled</code> turn on per-message events. An event is published
                non-retained on <code>$expired/&lt;original-topic&gt;</code>,
                <code>$dropped/&lt;original-topic&gt;</code> or
                <code>$dead/&lt;original-topic&gt;</code> with the original payload and user
                properties, plus HiveMQ-compatible user properties:
            </p>

            <table className="userManualTable">
                <thead><tr><th>Topic</th><th>Properties</th><th>Meaning</th></tr></thead>
                <tbody>
                <tr>
                    <td><code>$expired/&lt;topic&gt;</code></td>
                    <td><code>hmq-exp-timestamp</code>, <code>hmq-exp-origin</code>,
                        <code>hmq-exp-client</code>, <code>hmq-exp-shared-subscription</code>,
                        <code>hmq-exp-topic</code>, <code>hmq-exp-qos</code></td>
                    <td>A queued message removed after its Message Expiry Interval elapsed
                        (persistent session or declared shared subscription).</td>
                </tr>
                <tr>
                    <td><code>$dropped/&lt;topic&gt;</code></td>
                    <td><code>hmq-drop-timestamp</code>, <code>hmq-drop-origin</code>,
                        <code>hmq-drop-client</code>, <code>hmq-drop-shared-subscription</code>,
                        <code>hmq-drop-reason</code>, <code>hmq-drop-topic</code>,
                        <code>hmq-drop-qos</code></td>
                    <td>A message dropped instead of delivered: queue full, shared or declared
                        queue full, QoS 0 memory exceeded, packet too large, policy prevented or
                        internal error.</td>
                </tr>
                <tr>
                    <td><code>$dead/&lt;topic&gt;</code></td>
                    <td><code>hmq-dead-timestamp</code>, <code>hmq-dead-origin</code>,
                        <code>hmq-dead-client</code>, <code>hmq-dead-topic</code>,
                        <code>hmq-dead-qos</code></td>
                    <td>A publication matching no local or cluster subscriber; a lifecycle
                        event with no subscriber has origin <code>broker</code>.</td>
                </tr>
                </tbody>
            </table>

            <p>
                Analytical publications use the internal server domain: they do not re-enter
                client validation, transformations or permissions, and events already under
                <code>$expired/</code>, <code>$dropped/</code>, <code>$dead/</code> or
                <code>$client-events/</code> are never re-reported. The namespaces are
                top-level system topics: clients cannot publish to them, leading
                <code>#</code>/<code>+</code> wildcards do not match them, and a subscription
                to them is subject to topic permissions like any other system topic.
            </p>

            <h4 id="mqtt-addons-lifecycle">Client lifecycle topic</h4>

            <p>
                <code>client_lifecycle_enabled</code> publishes CONNECTED and DISCONNECTED events
                at QoS 1, non-retained, as a JSON object. The topic is
                <code>$client-events/&lt;group&gt;/&lt;identifier-type&gt;/&lt;identifier-value&gt;</code>,
                where the identifier type is <code>client-id</code> or <code>username</code> and
                <code>%</code>, <code>+</code>, <code>#</code> and <code>/</code> in the value
                are encoded as <code>%25</code>, <code>%2B</code>, <code>%23</code> and
                <code>%2F</code>.
            </p>

            <p>
                The JSON carries <code>eventType</code>, <code>timestamp</code>,
                <code>sourceIp</code>, <code>clientId</code>,
                <code>clientIdBrokerAssigned</code>, <code>listenerPort</code>,
                <code>tlsConnection</code>, <code>mqttVersion</code>, <code>username</code> and
                CONNECT <code>userProperties</code>. Disconnect events add
                <code>disconnectInitiator</code> (<code>CLIENT</code>, <code>SERVER</code>,
                <code>SESSION_TAKEN_OVER</code> or <code>UNSPECIFIED</code>),
                <code>disconnectReasonCode</code> and
                <code>timeElapsedSinceConnect</code>.
            </p>

            <p>
                Groups are selected by <code>client_groups</code>, one group per line:
                <code>name=client-id|username:pattern[,pattern...]</code>. Patterns are regular
                expressions matched against the whole identifier. A client receives one event
                per matching group. The reserved group <code>all</code> matches every client
                (<code>lifecycle_all_enabled</code>), and <code>remaining</code> matches clients
                in no named group (<code>lifecycle_remaining_enabled</code>). When omitted,
                <code>all</code> defaults to on without groups and <code>remaining</code> to on
                with groups. The reserved groups use <code>lifecycle_identifier</code>
                (<code>client-id</code> by default, or <code>username</code>). Names
                <code>all</code> and <code>remaining</code>, and names containing whitespace,
                <code>=</code>, <code>/</code>, <code>+</code> or <code>#</code>, are refused.
            </p>

            <pre className="userManualCode">{`"mqtt_addons": {
  "expired_enabled": false,
  "dropped_enabled": true,
  "dead_enabled": true,
  "client_lifecycle_enabled": true,
  "lifecycle_identifier": "client-id",
  "client_groups": "devices=client-id:dev-.*,edge-.*\\nops=username:admin",
  "declared_shared_subscriptions": "$share/workers/jobs/# qos=1 expiry=300 max_messages=1000"
}`}</pre>

            <h4 id="mqtt-addons-declared">Declared shared subscriptions</h4>

            <p>
                <code>declared_shared_subscriptions</code> holds one declaration per line:
                <code>$share/&lt;group&gt;/&lt;filter&gt; [qos=0|1|2] [expiry=&lt;seconds&gt;]
                [max_messages=&lt;n&gt;]</code>. The default QoS is 1 and the default maximum queue
                length is 1000. A declared subscription is a broker-declared member of the shared
                subscription: matching messages are queued before any real client subscribes and
                the first member that subscribes receives them after its SUBACK. Once a real
                member or a cluster node with members exists, later messages are offered to those
                members in normal shared-subscription round robin; the declared queue is used
                only when no real member can take the message.
            </p>

            <p>
                Queued messages are persisted under a synthetic session id
                (<code>$xmq-declared$&lt;filter&gt;</code>) in the shared storage backend and
                restored when the broker restarts with the declaration still configured. The
                optional <code>expiry</code> sets a Message Expiry Interval for queued messages
                that do not bring their own; expired messages are removed and reported on
                <code>$expired</code>. Overflow past <code>max_messages</code> is reported on
                <code>$dropped</code> with origin <code>shared subscription</code>.
            </p>
            </section>
        </DocumentationPage>;
}
