import React from "react";
import DocumentationPage from "./DocumentationPage";

export default function ClientControlDocumentation() {
    return <DocumentationPage page="client-control">
        <section>
            <h4 id="client-control">Client session actions</h4>

            <p>
                The <b>Sessions</b> page lists the client sessions the broker holds, and can act on
                one of them: disconnect a connected client, delete a stored session, and list, add
                or remove its subscriptions. The same actions are available over the control API
                as the <code>ClientControl</code> operation. The broker performs the action; the
                interface only sends it, so every rule below applies to both paths.
            </p>

            <p>
                Viewing the list requires the <code>read_state</code> permission; every action
                requires <code>manage_sessions</code>. An account without that permission, or a
                disabled account, is refused with a message naming the missing permission and the
                refusal is written to the audit log.
            </p>

            <h4 id="client-control-actions">The actions</h4>

            <table className="userManualTable">
                <thead><tr><th>Action</th><th>What the broker does</th></tr></thead>
                <tbody>
                <tr>
                    <td><code>disconnect</code><br/><b>Disconnect</b></td>
                    <td>
                        Closes the connected client's TCP connection. By default its last will is
                        cleared and not published; <code>publish_will</code> /
                        <b>Disconnect with will</b> publishes the will instead. Fails with
                        "Client '&lt;id&gt;' is not connected" when the client has no live
                        connection.
                    </td>
                </tr>
                <tr>
                    <td><code>delete_session</code><br/><b>Delete</b></td>
                    <td>
                        Removes the session record, its subscriptions, queued messages, inbound
                        QoS 2 packet IDs, session ownership marker and node link. A connected client
                        is disconnected first without publishing its will. A clean reconnect after
                        deletion creates a fresh session. Works on a stored persistent session even
                        while the client is offline; fails with "Session '&lt;id&gt;' does not
                        exist" when there is nothing to delete.
                    </td>
                </tr>
                <tr>
                    <td><code>list_subscriptions</code><br/><b>Subscriptions</b></td>
                    <td>
                        Lists the session's subscriptions with topic filter, QoS and options. Also
                        reports the subscriptions of an offline persistent session.
                    </td>
                </tr>
                <tr>
                    <td><code>subscribe</code></td>
                    <td>
                        Adds a subscription for the topic filter at the given QoS (0, 1 or 2); an
                        existing subscription for the same filter is replaced. The filter is
                        validated with the normal MQTT wildcard rules. Updates both the live session
                        and the persistent record.
                    </td>
                </tr>
                <tr>
                    <td><code>unsubscribe</code></td>
                    <td>
                        Removes one subscription by its topic filter from the live session and the
                        persistent record.
                    </td>
                </tr>
                </tbody>
            </table>

            <p>
                A session that is a cluster link (the broker's inter-node connection) is refused:
                it cannot be managed as a client session.
            </p>

            <h4 id="client-control-cluster">Behaviour in a cluster</h4>

            <p>
                A session is owned by one node, so a request sent to any node is routed to the
                owner over the cluster's request channel
                (<code>$CLUSTER/request/client_control</code>) and the owner's answer is returned.
                If the owner has gone away or is unreachable, the receiving node claims the orphan
                session:
            </p>
            <ul>
                <li>
                    <code>delete_session</code> deletes the stored record directly;
                </li>
                <li>
                    <code>subscribe</code>, <code>unsubscribe</code> and
                    <code>list_subscriptions</code> apply to the stored session and take effect when
                    the client next connects;
                </li>
                <li>
                    <code>disconnect</code> fails with "Client '&lt;id&gt;' is not connected",
                    because no node is serving a connection.
                </li>
            </ul>
            <p>
                An action is refused with "Session '&lt;id&gt;' is held by node
                '&lt;node&gt;', which is not reachable" when the ownership cannot be claimed, and
                "Client '&lt;id&gt;' reconnected while its session was being deleted" when a
                reconnect races a deletion.
            </p>

            <h4 id="client-control-api">Control API</h4>

            <p>
                <code>ClientControl</code> takes the action, the <code>client_id</code> and the
                action's own fields, and returns a <code>result</code> plus the session's
                subscriptions after the action:
            </p>

            <pre className="userManualCode">{`{
  "action": "subscribe",
  "client_id": "sensor-17",
  "topic": "sensors/17/#",
  "qos": 1
}`}</pre>

            <table className="userManualTable">
                <thead><tr><th>Field</th><th>Used by</th><th>Meaning</th></tr></thead>
                <tbody>
                <tr><td><code>action</code></td><td>all</td><td><code>disconnect</code>, <code>delete_session</code>, <code>list_subscriptions</code>, <code>subscribe</code> or <code>unsubscribe</code>.</td></tr>
                <tr><td><code>client_id</code></td><td>all</td><td>The client identifier; required.</td></tr>
                <tr><td><code>publish_will</code></td><td><code>disconnect</code></td><td>Publish the client's last will instead of discarding it; default <code>false</code>.</td></tr>
                <tr><td><code>topic</code></td><td><code>subscribe</code>, <code>unsubscribe</code></td><td>The topic filter; required for these actions.</td></tr>
                <tr><td><code>qos</code></td><td><code>subscribe</code></td><td>Maximum QoS, 0 to 2; default 0.</td></tr>
                </tbody>
            </table>

            <p>
                Viewing sessions uses <code>GetClientSessions</code> with a client ID prefix (up to
                256 characters) and a limit of 1 to 500.
            </p>

            <h4 id="client-control-audit">Audit events</h4>

            <p>
                Each mutating action records <code>client.disconnect</code>,
                <code>client.delete_session</code>, <code>client.subscribe</code> or
                <code>client.unsubscribe</code>, naming the client ID as the target (and the topic
                filter for the subscription actions), with the result and the failure reason on
                refusal. <code>list_subscriptions</code> is a read and is not audited.
            </p>

            <h4 id="client-control-limits">Limits</h4>
            <ul>
                <li>
                    <code>disconnect</code> does not queue a will for later; with
                    <code>publish_will</code> off (or on an offline client) no will is sent.
                </li>
                <li>
                    Deleting a session removes queued messages without delivering them and does not
                    touch retained messages.
                </li>
                <li>
                    A subscription added to an offline persistent session is not delivered queued
                    messages until the client reconnects; only new matching messages are queued.
                </li>
                <li>
                    Retained messages matching a newly added subscription are not re-sent to an
                    existing session by <code>subscribe</code>; the client receives them on its
                    next SUBSCRIBE.
                </li>
                <li>
                    The actions do not work on cluster links, and a client that reconnects during
                    a delete can leave the deletion refused rather than applied to the new session.
                </li>
            </ul>
        </section>
    </DocumentationPage>;
}
