import React from "react";
import {Link} from "react-router-dom";
import DocumentationPage from "./DocumentationPage";

export default function ListenersDocumentation() {
    return <DocumentationPage page="listeners">
        <section>
            <h4 id="listeners">Listeners</h4>

            <p>
                The <b>Listeners</b> page holds one row per listener: a port, a protocol and a
                thread count, together with the bind address, IP allow list, proxy protocol and
                per-listener TLS and security settings. A disabled listener keeps its settings but
                does not open its port. Changes apply immediately: the port is reopened as soon as
                the listener is saved, without restarting the broker.
            </p>

            <p>
                A listener names either a port or a Unix-domain socket path, never both. The
                editor asks which of the two it is - the <b>Socket domain</b> field, <code>TCP</code>
                or <code>Local socket</code> - and shows the port or the socket path that goes with
                the choice. The <code>socket_domain</code> configuration field is a different
                choice: the listener's IP address family, <code>ipv4</code> or <code>ipv6</code>,
                shown in the editor as <b>Address family</b>. Socket listeners are described on the
                <Link to="/xmq_doc_unix_domain_socket">Unix-Domain Socket Listeners</Link> page.
            </p>

            <h5 id="listeners-ports">Port numbers</h5>

            <p>
                Listeners are configured on the <b>Listeners</b> page. Each one is a port, a
                protocol, and a thread count. The shipped configuration defines MQTT and MQTT+SSL;
                MQTT+WS and MQTT+WSS are available as additional listeners:
            </p>

            <table className="userManualTable">
                <thead>
                <tr>
                    <th>Port</th>
                    <th>Protocol</th>
                    <th>Purpose</th>
                </tr>
                </thead>
                <tbody>
                <tr>
                    <td>1883</td>
                    <td>MQTT</td>
                    <td>Plain TCP, the standard MQTT port</td>
                </tr>
                <tr>
                    <td>8883</td>
                    <td>MQTT+SSL</td>
                    <td>TLS, the standard secure MQTT port</td>
                </tr>
                <tr>
                    <td>Custom</td>
                    <td>MQTT+WS</td>
                    <td>MQTT over WebSocket without TLS. Use behind a TLS-terminating proxy or on a trusted network.</td>
                </tr>
                <tr>
                    <td>Custom</td>
                    <td>MQTT+WSS</td>
                    <td>MQTT over WebSocket with TLS. Requires the server key and certificate.</td>
                </tr>
                <tr>
                    <td>18883</td>
                    <td>HTTP</td>
                    <td>The configuration interface and its control API</td>
                </tr>
                </tbody>
            </table>

            <p>
                MQTT and MQTT+SSL use the standard MQTT ports, so most clients need no port setting at all.
                If another broker on the same host already holds them, either stop it or move one
                of the two: the Listeners page changes listener ports, while Settings also
                provides the MQTT, MQTT+SSL and Web interface ports. WebSocket listeners use the
                custom port entered when they are added.
            </p>

            <p>
                A listener also carries a bind address. <code>0.0.0.0</code> accepts on every
                interface; naming one address restricts the listener to it, which is a simple way
                to keep a port on an internal network. Disabling a listener keeps its settings but
                closes its port.
            </p>

            <h5 id="listeners-tls">Per-listener TLS</h5>

            <p>
                Encrypted listeners (MQTT+SSL and MQTT+WSS) can carry their own TLS material:
                <code>certfile</code>, <code>keyfile</code>, <code>cafile</code>, <code>crlfile</code>
                and <code>verify_depth</code>. A listener that names none of these uses the global
                <code>ssl_keys</code> set, which is the behaviour before per-listener TLS existed.
                A listener that names a <code>certfile</code> and <code>keyfile</code> pair presents
                that certificate on its port; the other fields are inherited from <code>ssl_keys</code>
                where the listener sets none. A listener whose TLS material fails to load does not
                open its port &mdash; the broker logs the problem and skips the listener rather than
                fall back to the global certificate.
            </p>

            <h5 id="listener-behind-proxy">Listening behind a proxy</h5>

            <p>
                Behind a TCP proxy &mdash; HAProxy, nginx&apos;s stream module, Envoy, a cloud load
                balancer &mdash; every connection appears to come from the proxy. Set the
                listener&apos;s <b>Proxy protocol</b> field to <code>v1</code> or <code>v2</code> and
                the broker reads the header the proxy prepends and uses the client&apos;s real
                address: in the allow list, the log lines, topic permissions and statistics. The
                version must match what the proxy sends, and the header must arrive within three
                seconds; otherwise the connection is closed rather than guessed at. The allow list
                then filters the clients, not the proxy, so the port must be reachable by the proxy
                alone.
            </p>
            <p>
                The <Link to="/xmq_doc_proxy_protocol">PROXY Protocol</Link> page covers the wire
                formats, the security rule and the limits.
            </p>

            <h5 id="listener-security">Per-listener security</h5>

            <p>
                By default every listener shares one global authentication policy. A listener can
                also carry its own security fields, so an internal trusted port and an edge port for
                untrusted devices can behave differently on the same broker. Each field is optional:
                left unset, the listener inherits the global setting, so a configuration written
                before these fields existed behaves exactly as it did. The fields are edited on the
                <b>Listeners</b> page and stored with the listener.
            </p>

            <table className="userManualTable">
                <thead>
                <tr>
                    <th>Field</th>
                    <th>Meaning</th>
                    <th>When unset</th>
                </tr>
                </thead>
                <tbody>
                <tr>
                    <td><code>allow_anonymous</code></td>
                    <td>Whether clients with no username may connect on this port.</td>
                    <td>Inherits the global <code>allow_anonymous</code>.</td>
                </tr>
                <tr>
                    <td><code>protocol_versions</code></td>
                    <td>Which MQTT versions are accepted: a comma-separated list of 3, 4 and 5
                        without repeats, e.g. <code>4,5</code>.</td>
                    <td>Every version is accepted.</td>
                </tr>
                <tr>
                    <td><code>clientid_prefixes</code></td>
                    <td>Client id prefixes admitted, comma-separated, e.g. <code>dev-,test-</code>.
                        A named client whose id matches none is refused.</td>
                    <td>Any client id is admitted.</td>
                </tr>
                <tr>
                    <td><code>allow_zero_length_clientid</code></td>
                    <td>Whether an empty client id is accepted (with a clean session) and a name
                        generated for it.</td>
                    <td>An empty id is refused.</td>
                </tr>
                <tr>
                    <td><code>auto_id_prefix</code></td>
                    <td>Prefix for a generated client id; 16 secure hexadecimal characters are
                        appended.</td>
                    <td>The prefix <code>auto-</code>.</td>
                </tr>
                <tr>
                    <td><code>use_identity_as_username</code></td>
                    <td>Whether the identity a client proves with a pre-shared key becomes its
                        username, and the key is the whole credential: no password is asked for,
                        and topic permissions apply to that name.</td>
                    <td>Off: the key only encrypts the channel, and the client authenticates with a
                        username and password.</td>
                </tr>
                <tr>
                    <td><code>max_connections</code></td>
                    <td>The most clients this listener may have connected at once. One more is
                        refused at CONNECT with the server-busy code (MQTT 5)
                        or the server-not-available code (3.1.1). A takeover of an existing
                        connection is never refused by it.</td>
                    <td>No limit: every client is accepted.</td>
                </tr>
                <tr>
                    <td><code>max_qos</code></td>
                    <td>The highest QoS a client on this listener may publish at, 0 to 2. A higher
                        QoS publication is refused with QoS not supported (MQTT 5), like the global
                        <code>server_limits.max_qos</code>.</td>
                    <td>Inherits the global <code>server_limits.max_qos</code>.</td>
                </tr>
                <tr>
                    <td><code>use_username_as_clientid</code></td>
                    <td>When on, an empty CONNECT client id becomes the authenticated username
                        instead of a generated id, with the same zero-length and clean-session
                        rules as the global option.</td>
                    <td>Inherits the global <code>server_limits.use_username_as_clientid</code>.</td>
                </tr>
                <tr>
                    <td><code>max_topic_alias_broker</code></td>
                    <td>Maximum broker-created outbound topic aliases for an MQTT 5 client on this
                        listener, 0 to 65535. The effective cap is the smaller of this value and
                        the client&apos;s CONNECT TopicAliasMaximum; 0 disables broker-created
                        aliases. This does not change the inbound
                        <code>server_limits.max_topic_alias</code> CONNACK property.</td>
                    <td>Uses Mosquitto&apos;s default 10.</td>
                </tr>
                <tr>
                    <td><code>socket_domain</code></td>
                    <td>IP address family the listener binds: <code>ipv4</code> or
                        <code>ipv6</code>. An IPv6 listener uses IPV6_V6ONLY and therefore accepts
                        no IPv4 connections; an IPv4 listener accepts no IPv6 connections.
                        Empty/0.0.0.0 on an IPv6 listener binds every IPv6 address.</td>
                    <td>Empty keeps the existing IPv4 listener behaviour.</td>
                </tr>
                <tr>
                    <td><code>certfile</code></td>
                    <td>The PEM certificate this listener presents, with the matching
                        <code>keyfile</code>. Applies to the encrypted protocols (MQTT+SSL and
                        MQTT+WSS) only.</td>
                    <td>Uses the global <code>ssl_keys</code> certificate.</td>
                </tr>
                <tr>
                    <td><code>keyfile</code></td>
                    <td>The PEM private key that matches <code>certfile</code>. Applies to the
                        encrypted protocols only; both files are set together or not at all.</td>
                    <td>Uses the global <code>ssl_keys</code> key.</td>
                </tr>
                <tr>
                    <td><code>cafile</code></td>
                    <td>The PEM CA certificate this listener uses to verify client certificates.
                        Applies to the encrypted protocols only.</td>
                    <td>Inherits the global <code>ssl_keys</code> CA.</td>
                </tr>
                <tr>
                    <td><code>crlfile</code></td>
                    <td>The PEM certificate revocation list consulted when verifying a client
                        certificate. Applies to the encrypted protocols only.</td>
                    <td>Inherits the global <code>ssl_keys</code> CRL.</td>
                </tr>
                <tr>
                    <td><code>verify_depth</code></td>
                    <td>How deep the chain is verified when a client presents a certificate;
                        zero means no certificate is asked for. Applies to the encrypted
                        protocols only.</td>
                    <td>Inherits the global <code>ssl_keys</code> verify depth.</td>
                </tr>
                <tr>
                    <td><code>ocsp_responder_url</code></td>
                    <td>The responder URL this listener staples its own certificate status from,
                        for OCSP stapling. Applies to the encrypted protocols only.</td>
                    <td>Inherits the global <code>ssl_keys.ocsp_responder_url</code>; empty staples
                        nothing.</td>
                </tr>
                <tr>
                    <td><code>ocsp_url</code></td>
                    <td>The responder URL this listener asks about a client certificate at CONNECT.
                        A revoked or undeterminable status refuses the connection. Applies to the
                        encrypted protocols only.</td>
                    <td>Inherits the global <code>ssl_keys.ocsp_url</code>; empty skips the
                        per-connection check.</td>
                </tr>
                <tr>
                    <td><code>crl_url</code></td>
                    <td>Where this listener fetches a certificate revocation list from - a URL or a
                        file path - checked on a timer rather than uploaded by hand. Applies to the
                        encrypted protocols only.</td>
                    <td>Inherits the global <code>ssl_keys.crl_url</code>; empty fetches nothing.</td>
                </tr>
                </tbody>
            </table>

            <p>
                A refusal is sent to the client as an MQTT reason code, not a silent drop, and the
                log names the listener port and the reason. A version the listener does not accept
                is refused with the code the client&apos;s own protocol understands; a client id
                that matches no prefix, or an empty id the listener does not allow, is refused with
                the identifier-rejected code; an anonymous client the listener forbids is refused
                with the bad-username-or-password code.
            </p>

            <p>
                When <code>allow_zero_length_clientid</code> is on and a client sends an empty id
                with a clean session, the broker generates a name from <code>auto_id_prefix</code>.
                For MQTT 5 the name is returned in the CONNACK as an <i>Assigned Client
                Identifier</i>, so the client knows what to use on its next connect; an empty id
                with Clean Start=0 is refused, because there is no session to resume without a name.
                For MQTT 3.1.1 the generated name lives in the session only, as 3.1.1 has no CONNACK
                properties. MQTT 3.1 requires a non-empty id and is always refused.
            </p>

            <p>
                Two things to keep in mind. The policy belongs to the connection, not to a stored
                session: a client that reconnects on a different listener is judged by that
                listener&apos;s policy. And cluster links connect over MQTT 5, so narrowing
                <code>protocol_versions</code> on a listener that carries cluster traffic to exclude
                5 will cut the cluster off; leave the internal TLS listeners inheriting.
            </p>
        </section>
    </DocumentationPage>;
}
