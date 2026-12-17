import React from "react";
import DocumentationPage from "./DocumentationPage";

export default function UnixDomainSocketDocumentation() {
    return <DocumentationPage page="unix-domain-socket">
        <section>
            <h4 id="unix-domain-socket">Unix-Domain Socket Listeners</h4>

            <p>
                A listener can serve MQTT over a Unix-domain socket instead of a TCP port. That is
                how a same-host client or a container sidecar reaches the broker without opening a
                network port, and how a deployment grants access through filesystem ownership
                instead of an IP allow list or a certificate. The permissions on the socket file
                are the access control: the kernel refuses a connect from a process that may not
                write to the file, before the broker sees anything.
            </p>

            <p>
                XMQ 1.2.2 and later, POSIX only. A <code>path</code> on Windows is refused.
            </p>

            <h5 id="unix-domain-socket-config">Configuring a listener</h5>

            <p>
                On the <b>Listeners</b> page a listener is either a TCP port or a local
                Unix-domain socket: the <b>Socket domain</b> field says which, and the editor shows
                the port or the socket path that goes with it. The two are mutually exclusive, and
                never neither. The <code>path</code> replaces <code>port</code> and
                <code>bind_ip</code>:
            </p>

            <pre className="userManualCode">{`"listener": [
    {
        "name": "Local socket",
        "protocol": "MQTT",
        "path": "/run/xmq/mqtt.sock",
        "threads": 1,
        "enable": true
    }
]`}</pre>

            <p>
                The socket file is created at start, with the broker's umask applied to it, and is
                removed when the broker stops cleanly. Who may connect is decided by the file's
                owner, group and mode together with the directory's search permission - set those
                deliberately (for example a directory owned by the broker's group with socket mode
                0660) rather than relying on a default umask.
            </p>

            <p>
                A Unix-domain listener always has one accept thread whatever <code>threads</code>
                says: a socket path can be bound by one socket only.
            </p>

            <h5 id="unix-domain-socket-settings">Settings a socket listener refuses</h5>

            <ul>
                <li><code>protocol</code> must be <code>MQTT</code>. <code>MQTT+SSL</code> and
                    <code> MQTT+WSS</code> are refused: TLS is not available on a Unix-domain
                    socket.</li>
                <li><code>certfile</code>, <code>keyfile</code>, <code>cafile</code>,
                    <code> crlfile</code> and <code>verify_depth</code> are refused.</li>
                <li><code>proxy_protocol</code> is refused unless <code>none</code>: a PROXY header
                    carries an Internet address, and a Unix socket has none.</li>
                <li><code>whitelist</code> is refused: an IP allow list cannot judge a Unix-domain
                    connection.</li>
                <li><code>bind_ip</code> is refused: a Unix-domain socket has no IP address to
                    bind.</li>
            </ul>

            <p>
                Each is refused rather than ignored - by <code>--check-config</code>, by a start,
                and by the control API alike. A setting that silently does nothing is worse than
                one that is rejected.
            </p>

            <h5 id="unix-domain-socket-path">The path</h5>

            <ul>
                <li>It must be <b>absolute</b>. A relative path is refused.</li>
                <li>Its <b>directory must exist</b> before the broker starts; the broker does not
                    create it.</li>
                <li>It must fit the platform's socket path limit - 107 bytes on Linux. A longer
                    path is refused with its length in the message.</li>
                <li>On Windows a <code>path</code> is refused outright.</li>
            </ul>

            <h5 id="unix-domain-socket-stale">A socket file that already exists</h5>

            <p>
                A start that finds a file at the path refuses it and names the path, its owner and
                its modification time:
            </p>

            <pre className="userManualCode">Listener Local socket (MQTT) cannot listen on socket /run/xmq/mqtt.sock: the socket file already exists, owned by uid 1000 (alexeyp), last modified 2026-12-12T12:13:08. It may belong to a running broker; remove it yourself if no broker is listening on it. The file is not removed automatically.</pre>

            <p>
                The file is never unlinked automatically. Unlinking a socket that a live broker is
                listening on takes that broker off the air: new clients can no longer find it,
                while its existing clients know nothing. If the broker stopped without cleaning up
                (a <code>SIGKILL</code>, for instance), remove the file yourself and start again.
            </p>

            <h5 id="unix-domain-socket-clients">Connecting a client</h5>

            <p>
                Any MQTT client that can open a Unix-domain socket connects by path. The XMQ
                command-line utilities take <code>--unix &lt;path&gt;</code> in place of
                <code>--host</code> and <code>--port</code>:
            </p>

            <pre className="userManualCode">{`xmq_sub --unix /run/xmq/mqtt.sock -t sensors/1
xmq_pub --unix /run/xmq/mqtt.sock -t sensors/1 -m "21.5"
xmq_con --unix /run/xmq/mqtt.sock`}</pre>

            <p>
                TLS and automatic reconnect are not available on such a connection: a socket file
                is already confined to this machine, and a reconnect plan is built from a host and
                a port. A drop stays a drop, and the application reconnects when it chooses.
            </p>

            <p>
                A library client opens the socket itself - <code>mosquitto_pub --unix
                /run/xmq/mqtt.sock</code>, or ten lines of Python with
                <code>socket.AF_UNIX</code>. The MQTT traffic is the same as on a port; nothing
                about the protocol is different, only how the connection is established.
            </p>

            <h5 id="unix-domain-socket-identity">Who connected</h5>

            <p>
                A Unix-domain connection has no peer address to log. At the debug log level for
                <code> server_connections</code> the broker logs the peer's credentials instead -
                uid, gid and, on Linux, pid from <code>SO_PEERCRED</code> (<code>getpeereid()</code>
                on the BSDs and macOS). That is a log line for the operator, not an authorization
                decision: the kernel already enforced the socket file's permissions before
                accept(), and the listener's ordinary MQTT authentication still applies at CONNECT.
                There is no UID-to-account mapping setting, deliberately - access on this listener
                is what the file's owner, group and mode say.
            </p>

            <p>
                Per-listener security (<code>allow_anonymous</code>, <code>protocol_versions</code>,
                <code> max_connections</code> and the rest) applies to a socket listener exactly
                as to a port listener; the listener is identified in log lines by its path, as a
                TCP listener is by its port.
            </p>

            <h5 id="unix-domain-socket-troubleshooting">Troubleshooting</h5>

            <ul>
                <li>The log says the socket file already exists: a broker is running on that path,
                    or one stopped hard and left the file. Check for a live broker before removing
                    it.</li>
                <li><code>--check-config</code> refuses the path: a relative path, a missing
                    directory, an over-long path, or a TCP-only setting on the same listener. The
                    message names the key.</li>
                <li>A client gets <code>Permission denied</code> on connect: the kernel refused
                    it - no write permission on the socket file, or no search permission on its
                    directory. This happens before the broker sees a connection.</li>
                <li>The file is still there after the broker stops: it did not stop cleanly. A
                    clean stop removes it.</li>
            </ul>
        </section>
    </DocumentationPage>;
}
