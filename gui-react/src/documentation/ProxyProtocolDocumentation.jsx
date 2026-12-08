import React from "react";
import DocumentationPage from "./DocumentationPage";

export default function ProxyProtocolDocumentation() {
    return <DocumentationPage page="proxy-protocol">
        <section>
            <h4 id="proxy-protocol">PROXY Protocol Support</h4>

            <p>
                A load balancer in front of XMQ hides the real address of every client: the broker
                sees the proxy's address, not the device's. That breaks the things that need the
                client's address — an IP allow list, an ACL rule by source, a session log that tells
                you who connected, a per-device rate limit.
            </p>

            <p>
                The PROXY protocol is a convention for carrying the original client address across
                a proxy. The proxy prepends a header to every connection it forwards; the broker
                reads that header, learns the real address, and uses it from that point on. XMQ
                supports both versions of the protocol: v1 (an ASCII line) and v2 (a binary header
                with TLV extensions).
            </p>

            <h5>How it works</h5>

            <ul>
                <li>A listener is marked as sitting behind a proxy with the <code>proxy_protocol</code>
                    option: <code>none</code>, <code>v1</code>, or <code>v2</code>.</li>
                <li>When a client connects, the broker reads the PROXY header before anything else.
                    The header is read as untrusted input: a truncated, oversized, duplicate or
                    hostile header is refused and the connection is closed.</li>
                <li>The address from the header replaces the socket's address for the rest of the
                    session: the allow list checks that address, the session log prints it, ACL
                    decisions by IP see it, and statistics count it.</li>
                <li>The MQTT handshake (including TLS) starts only after the header is consumed. A
                    proxy that pipelines the header with the first application packet in one TCP
                    segment does not lose data.</li>
            </ul>

            <h5 id="proxy-protocol-v1">PROXY protocol v1</h5>

            <p>
                Version 1 is a single ASCII line, up to 107 bytes including the CRLF:
            </p>

            <pre className="userManualCode">PROXY TCP4 192.168.1.10 10.0.0.1 55555 443\r\n</pre>

            <p>
                The fields are, in order: the protocol family (<code>TCP4</code> or
                <code>TCP6</code>), the source address, the destination address, the source port,
                and the destination port. A line that names any other family, carries an address
                that does not match its family, or has a port outside 0–65535 is refused.
            </p>

            <p>
                A proxy may also send <code>PROXY UNKNOWN\r\n</code> when it speaks the protocol but
                has nothing to advertise — for example, a health check that does not know the real
                client. In that case the broker uses the socket's own address, which is the proxy's.
            </p>

            <h5 id="proxy-protocol-v2">PROXY protocol v2</h5>

            <p>
                Version 2 is a binary header, always exactly 16 bytes plus however many bytes the
                length field declares after the fixed part. The fixed part is a 12-byte signature,
                a version and command byte, a family and protocol byte, and the 16-bit length field
                (network order).
            </p>

            <p>
                The address block that follows is 12 bytes for IPv4, 36 for IPv6, or 216 for UNIX.
                After the addresses come TLV blocks — type-length-value extensions that carry
                additional information: the SSL handshake details (TLS version, client common name),
                network namespace, a unique connection id, and so on. The parser reads and validates
                the SSL TLV; this release does not put the common name or the TLS version into the
                session or the log.
            </p>

            <p>
                A v2 header with the <code>LOCAL</code> command means the proxy itself is the client
                — a health check, for example. The broker accepts it and uses the socket's own
                address, same as <code>UNKNOWN</code> in v1.
            </p>

            <p>
                A header of a version the listener did not ask for is refused, not guessed: a v1
                line that arrives where v2 was asked for, or a v2 header where v1 was, is a
                configuration mismatch a person has to see rather than a format the receiver should
                silently work around.
            </p>

            <h5 id="proxy-protocol-config">Configuring a listener</h5>

            <p>
                Add the <code>proxy_protocol</code> field to the listener's configuration:
            </p>

            <pre className="userManualCode">{`"listener": [
    {
        "name": "Behind HAProxy",
        "protocol": "MQTT",
        "bind_ip": "10.0.0.5",
        "port": 1883,
        "threads": 4,
        "enable": true,
        "whitelist": "10.1.0.0/16",
        "proxy_protocol": "v1"
    }
]`}</pre>

            <p>
                The default is <code>none</code>: the connection starts with its own MQTT or TLS
                bytes, and no header is read. Set it to <code>v1</code> or <code>v2</code> only when
                a proxy in front of this listener actually sends a header. A listener with
                <code>none</code> reads MQTT bytes as a header and refuses the first connection.
            </p>

            <p>
                The broker waits up to 3 seconds for the header to arrive. A client that sends
                nothing in that time is disconnected. This prevents a silent client from hanging the
                accept loop.
            </p>

            <p>
                The field is available in the web interface: edit the listener and set
                <b>PROXY protocol</b> to the version the proxy sends. The help button on the field
                explains what each value means.
            </p>

            <h5 id="proxy-protocol-security">Security considerations</h5>

            <p>
                The PROXY header is untrusted input. A client that can reach the broker's port can
                forge a header and make its connection look like it came from an address it did
                not. XMQ treats the header as an attack surface:
            </p>

            <ul>
                <li>A header that cannot be parsed is refused, and the connection is closed. There
                    is no "best effort" parsing or fallback to the socket address.</li>
                <li>A header of the wrong version is refused, not guessed.</li>
                <li>A duplicate SSL TLV, a non-UTF-8 common name, or a TLV that runs past the end
                    of the header is refused.</li>
                <li>A header longer than this receiver accepts — 232 bytes, the 16-byte fixed part
                    plus the largest address block the protocol defines — is refused.</li>
            </ul>

            <p>
                The address in the header is used for allow lists and ACL decisions by IP. The
                listeners and their allow lists are IPv4 only, so a header that names an IPv6
                client is refused rather than admitted under the proxy's own address; the log says
                which address it was.
            </p>

            <p>
                <b>The allow list on such a listener filters the client, not the proxy.</b> The
                proxy's own address is not checked, because the header is read before the list is
                applied. Set <code>proxy_protocol</code> only on a port that only the proxy can
                reach: bind the listener to the interface the proxy connects from, or firewall the
                port to the proxy's address. The allow list then says which clients the proxy may
                relay, and the firewall says which proxies may connect.
            </p>

            <p>
                Turn on PROXY protocol only on listeners that are actually behind a proxy. A
                listener that is directly exposed to clients must not have PROXY protocol enabled,
                or it will refuse every connection.
            </p>

            <h5 id="proxy-protocol-troubleshooting">Troubleshooting</h5>

            <p>
                If a connection is refused right after it opens, check the broker log for a line
                like:
            </p>

            <pre className="userManualCode">A PROXY protocol header was refused: ... The connection was closed.</pre>

            <p>
                The message names the reason: a truncated header, a header of the wrong version, an
                unparseable address, or a header that exceeds the protocol's limits. The most common
                causes are:
            </p>

            <ul>
                <li>The proxy is not configured to send PROXY headers, but the listener expects
                    them. Set <code>proxy_protocol</code> to <code>none</code> on the listener, or
                    configure the proxy to send headers.</li>
                <li>The proxy sends headers in a version the listener does not expect. Match the
                    versions.</li>
                <li>The proxy is sending headers with trailing whitespace or extra bytes. Some
                    proxies pad the header; XMQ accepts trailing whitespace on a v1 line but not
                    on a v2 header.</li>
            </ul>

            <p>
                To prove a listener reads the header, connect to it with a raw TCP client (for
                example, <code>openssl s_client</code> or a script) and send a PROXY line followed
                by an MQTT CONNECT. A CONNACK means the header was read and the CONNECT that
                followed it survived; a connection closed without one means the listener refused
                the bytes it saw.
            </p>
        </section>
    </DocumentationPage>;
}