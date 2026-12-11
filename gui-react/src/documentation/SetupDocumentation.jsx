import React from "react";
import {Link} from "react-router-dom";
import DocumentationPage from "./DocumentationPage";

export default function SetupDocumentation() {
    return <DocumentationPage page="setup">
            <section>
            <h4 id="basic-setup">Basic MQTT setup</h4>

            <p>
                The configuration interface writes server settings to
                <code>/etc/xmq/xmq_server.conf</code>. User accounts can be kept in the local
                SQLite database or in a shared PostgreSQL or MySQL database. Use the interface to
                change settings and accounts so the running server and stored configuration stay
                in step.
            </p>
            <p>
                The XMQ configuration interface is available through the browser at{" "}
                <code>https://xmq_host:18883</code>, where xmq_host is the host the XMQ server runs
                on. It is administered through the <code>admin</code> account. A server that has
                never been set up is the exception in two ways: it answers at{" "}
                <code>https://127.0.0.1:18883</code> and nowhere else, and <code>admin</code> has
                no password yet &mdash; the interface signs the administrator in by itself and
                opens the <b>Initial Setup</b> page, which is where the password is set.
            </p>

            <h5>Starting from scratch</h5>

            <p>
                The <b>Initial Setup</b> page starts a new installation or replaces its server
                configuration. It asks for administrator and cluster passwords, node name and
                address, MQTT, MQTT+SSL and Web interface ports, optional Redis connection details,
                and the User Database location. The node name starts with this host's hostname.
                Redis can use database number 0 through 16 and optional username and password;
                its host, port and credentials are checked when they are entered.
            </p>
            <p>
                Initial Setup starts from the installed configuration template, not the active
                settings. The control API&apos;s <code>InitialSetupControl</code> action
                <code>get</code> returns those template values for the form; it is not a read-back
                of settings already applied, and it answers the same before and after setup. The
                <code>set</code> reply is the one to check: it echoes the applied node, ports, Redis
                settings and database URI, with the account and Redis passwords removed but the
                database password still present, so redact it before sharing. After submitting,
                the server log and the Settings page show the connections actually in use.
            </p>
            <p>
                A reset does not replace the accounts. Afterwards the server uses the accounts
                database named by the starting configuration &mdash; normally the local SQLite
                file &mdash; so <code>admin</code> there may already have a password even though the
                node has to be set up again. The startup log says
                <code>No password is set for the &apos;admin&apos; account</code> only while that
                account is still passwordless; sign in with the existing password otherwise, or set
                a new one with <code>xmq_server --set-password admin</code> before opening the
                interface.
            </p>

            <p>
                The <code>admin</code> account is the administrator account for the interface.
                Setup requires its password and a matching repeat, plus a cluster password and a
                matching repeat. On a shared database that already has accounts, the supplied
                administrator and cluster passwords are checked against the existing accounts;
                setup preserves those users. On an empty database, it initializes the administrator
                and cluster accounts. A local SQLite setup replaces the local accounts.
            </p>
            <p>
                Both passwords must be at least eight characters long and contain a lowercase
                letter, an uppercase letter, a digit and a punctuation character. A password that
                does not meet those rules is refused with the list of what is missing, and nothing is
                applied.
            </p>

            <p>
                The deployment values themselves &mdash; node name, advertised address, ports, the
                Redis database number, the SQL URI and both account passwords &mdash; are not part
                of this documentation and are not published with it: they belong to the
                installation. Keep them in the deployment&apos;s own configuration or secret store,
                and read them from there rather than substituting defaults or choosing a password
                for the occasion. On a shared database the passwords are the ones the accounts
                already have; anything else is refused with
                <code>The admin password does not match the one in the shared database</code>.
            </p>

            <p>
                The interface is HTTPS with a certificate the server issued itself, so the first
                visit is met with the browser's <b>Your connection is not private</b> warning
                (Chrome: <code>NET::ERR_CERT_AUTHORITY_INVALID</code>): press <b>Advanced</b> and
                <b>Proceed to ... (unsafe)</b>. Nothing is wrong - no browser trusts a
                certificate it has never seen, and a fresh installation has nothing else to
                offer yet. The <b>SSL Keys</b> page installs a certificate that a browser does
                trust when one exists, and reissues the self-signed pair when it does not.
            </p>

            <p>
                On a server being set up for the first time, that password does one more thing: it
                is what moves the interface off the loopback address. Until it is set the interface
                accepts connections from the server&apos;s own machine only, because an account
                that anyone can sign in to without a password has no business being reachable from
                a network. The account is refused everywhere else in the meantime &mdash; an MQTT
                client offering <code>admin</code> and no password is not connected.
            </p>

            <p>
                Settings not requested on this page come from
                <code>/etc/xmq/xmq_server.conf.template</code>. Listeners, bridges, limits and
                logging settings therefore return to the template defaults. Installed certificate
                files are kept, but their configured paths are reset. Initial Setup does not join a
                cluster: it leaves the node Standalone. For a shared SQL database, enter the same
                database and Redis settings, administrator password and cluster password on every
                node. Submit and restart checks the Redis and PostgreSQL or MySQL connections
                before applying the new configuration.
            </p>

            <p>
                Submitting restarts the MQTT server, which disconnects every client. Changing the
                interface port takes effect at once too: the interface starts answering on the new
                port before it stops answering on the old one, and the browser is sent there.
                Connections already open are served to the end, so the reply announcing the move
                still arrives. A port that cannot be taken &mdash; because something else holds it
                &mdash; leaves the interface where it was, and the page says so instead of sending
                the browser nowhere.
            </p>

            <h5>Change node settings after setup</h5>

            <p>
                <b>Configuration → Settings</b>, immediately after Initial Setup in the menu,
                edits this node's name and advertised address, MQTT and Web ports, Redis connection,
                and User Database. Redis settings include host, port, database number (0–16), and
                optional username and password. The User Database can be local SQLite or a
                PostgreSQL or MySQL database with a host, port, name, user and password. Use
                <b> Test connections</b> before saving; passwords are masked, and leaving a stored
                mask unchanged keeps the current password.
            </p>

            <p>
                <b>Save and restart MQTT</b> checks the connections and restarts MQTT; client
                connections briefly drop and reconnect. Existing accounts and other configuration
                are preserved. Changing the Redis address does not move sessions or queued
                messages. Leave the cluster before changing a clustered node to different Redis
                storage or a different accounts database. If the Web port changes, Settings shows
                the new interface address after applying the change.
            </p>

            <p>
                A missing configuration is not an error: the server writes a starting one from
                <code>xmq_server.conf.template</code>, or from its own defaults if the template is
                gone too, and comes up on the ports above. A fresh local accounts database has an
                <code>admin</code> account with no password until Initial Setup is completed. No
                usable password is installed by the package. The extension that verifies those
                accounts, and the cache in front of it, is described in
                <Link to="/xmq_doc_user_database">User Database Authentication</Link>.
            </p>

            <h5>When the interface will not start</h5>

            <p>
                The Initial Setup page needs the interface to be running, which is no help when the
                configuration is what stops the server from starting: a port already taken, a
                listener bound to an address this host does not have, or a file edited into
                something that will not parse. The same reset is available from the command line,
                where nothing needs to be running:
            </p>

            <pre className="userManualCode">{`pgrep -af xmq_server
sudo systemctl stop xmq_server
pgrep -af xmq_server
sudo pkill -TERM -x xmq_server
pgrep -x xmq_server || true
xmq_server --reset-configuration`}</pre>

            <p>
                Stop every running <code>xmq_server</code> process before resetting, using the
                service manager or supervisor that owns it. Stopping a systemd service needs root,
                so <code>systemctl</code> is run with <code>sudo</code>; a
                <code>not-found</code> or <code>not loaded</code> answer only means this
                installation is not run by systemd under that name, and the process cleanup below
                still applies. The service name and executable path vary by installation; a
                user-local install may have no systemd unit. If any broker processes remain after
                stopping the service, terminate them gracefully (SIGTERM) and verify none remain
                before resetting.
            </p>
            <p>
                Verify with <code>pgrep -x xmq_server</code>, which matches the process name exactly.
                The <code>-f</code> form also matches shells whose command line merely mentions the
                name, and those are not brokers.
            </p>
            <p>
                Run the reset as the account that owns the installation and its configuration. The
                reset command starts XMQ in the foreground; use the installation&apos;s persistent
                service/supervisor, or start it detached (<code>nohup</code>) when running over SSH,
                because the broker ends with the session otherwise. Before the administrator
                password is set, the interface is available only on the server at
                <code>https://127.0.0.1:18883</code>.
            </p>
            <p>
                It replaces <code>xmq_server.conf</code> with the starting configuration and carries
                on into a normal start. The file it replaced is kept beside it as
                <code>xmq_server.conf.old</code>, since it is usually still worth reading. Accounts
                are not touched &mdash; they are in their own file, and are not what stops a server
                from starting &mdash; except that one for <code>admin</code> is created, without a
                password, if there are no accounts at all.
            </p>

            <h5>Port numbers</h5>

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

            <p>
                The Web interface port can be changed on <b>Settings</b> or the <b>Service</b>
                page. Settings applies it with the MQTT restart; the interface follows the new
                address after the change. If something else already holds the port, the interface
                stays where it is and reports the failure.
            </p>

            <h5>SSL certificates</h5>

            <p>
                An <code>MQTT+SSL</code> listener needs a server key and certificate. Install them
                from the <b>SSL Keys</b> page: choosing a file uploads its contents, and the server
                writes it into <code>/etc/xmq/certs</code>
                (<code>C:\ProgramData\xmq\certs</code> on Windows) and records the path. A previous
                file of the same name is kept beside the new one with an <code>.old</code> suffix.
                An upload is checked before it is installed: bytes that are not a PEM certificate
                and key, a certificate that has expired, or a key that belongs to another
                certificate is refused with the file and the reason, and the pair already in place
                is left untouched.
            </p>

            <ul>
                <li><b>Server key</b> and <b>server certificate</b> are required for TLS.</li>
                <li><b>CA certificate</b> is needed only to verify client certificates.</li>
                <li>
                    <b>Verify depth</b> of 0 means clients are not asked for a certificate: the TLS
                    listener proves the server's identity and no more. Above 0, the broker asks
                    for a certificate and verifies it when supplied. The identity and CRL policies
                    below make a client certificate mandatory at MQTT CONNECT.
                </li>
                <li>
                    <b>Minimum TLS version</b> refuses a client that offers an older version during
                    the handshake, before any MQTT byte. Choose <b>TLS 1.3</b> where every client
                    supports it, <b>TLS 1.2</b> to keep older clients out of TLS 1.1 and below, or
                    leave the library default, which is what a broker that never set it uses. One
                    limitation: pre-shared key clients are TLS 1.2 only, so a broker serving them
                    cannot require 1.3.
                </li>
            </ul>

            <p>
                Experimental <b>Client identity</b> binding selects the subject CN, SAN URI or SAN email.
                Exactly one selected value must match the MQTT username, case-sensitively; missing or
                ambiguous values are refused. Existing password/token authentication and topic permissions
                still apply. This is certificate-bound authentication, not passwordless login.
            </p>
            <p>
                A <b>Client CRL bundle</b> enables full-chain revocation checks at every MQTT CONNECT.
                Upload current, signed PEM CRLs for all issuers in the chain. Missing, invalid or expired
                CRLs fail closed. Replace the bundle on every node before it expires. There is no
                automatic download or OCSP, and already connected clients are not evicted.
                Enabling either policy requires a CA and positive verify depth, and applies to
                <b> every MQTT connection on this node</b>, including bridges and cluster peers.
                Plain TCP/WS cannot bypass it. Untouched uploads keep existing files; to disable CRL
                enforcement, clear <code>connections.ssl_keys.crlfile</code> in configuration and restart.
            </p>

            <p>
                If the keys are missing or fail to load, the server logs an error, skips the
                MQTT+SSL listener, and carries on serving the plain one. That is worth checking in
                the log after installing certificates for the first time.
            </p>

            <h5 id="tls-psk">TLS with pre-shared keys</h5>

            <p>
                Devices that cannot carry an X.509 certificate - battery sensors, LPWAN gateways -
                can prove themselves with a key both ends already hold. Upload a
                <b>pre-shared key file</b> on the <b>SSL Keys</b> page: one
                <code>identity:key</code> per line, the key in hexadecimal. That is the shape
                Mosquitto&apos;s <code>psk_file</code> has, so a file already in use can be
                uploaded unchanged.
            </p>

            <pre className="userManualCode">{`sensor-01:00112233445566778899aabbccddeeff
sensor-02:ffeeddccbbaa99887766554433221100`}</pre>

            <p>
                With a key file in place, the TLS listeners admit key clients as well as
                certificate clients, and a listener may serve both at once. A client that presents
                an identity the file does not name cannot complete the handshake: the broker
                answers no key, and the failure happens at the TLS layer, before any MQTT byte.
                A key that is malformed or repeated refuses the listener&apos;s start with the line
                number, rather than coming up and answering nobody. Keys are loaded with the rest
                of the TLS material, so replacing the file takes effect for new connections
                without a restart.
            </p>

            <p>
                Whether the identity also becomes the MQTT username is a per-listener setting,
                <code>use_identity_as_username</code>, off by default. Off, the key only encrypts
                the channel and the client authenticates with a username and password as it would
                over a certificate - useful when the broker already has accounts and only the
                device transports are constrained. On, the key is the credential: the handshake
                proved the client holds it, no password is asked for, no authenticator is
                consulted, and topic permissions apply to the identity&apos;s name. A client that
                sends a different username is admitted as its identity, not as what it sent. A
                certificate client on the same listener is unaffected and authenticates normally.
            </p>

            <p>
                One limitation, from how the keys are carried: the connection is TLS 1.2. TLS 1.3
                moves external pre-shared keys to a different handshake, which XMQ does not
                implement; a listener that also has a certificate keeps TLS 1.3 for its
                certificate clients.
            </p>

            <p>
                In a cluster the key file is the wrong shape: one copy per node, and a device added
                to one of them is missing on the others. Choose <b>Pre-shared keys from: shared
                database</b> instead. The keys then live in the <code>xmq_psk_identity</code> table
                of the accounts database - one row per device, for every node - and are added on
                the <b>SSL Keys</b> page: an identity and its key in hex. The page lists the
                devices it admits and never sends a key back, because the key is the credential.
                Adding an identity that already exists replaces its key, which is how a key is
                rotated. <b>Both</b> serves the file and the table together, the table winning where
                the same identity appears in each and the collision is written to the log.
            </p>

            <p>
                A node reads the table when it starts, and follows it afterwards: a key added or
                removed on any node reaches the others as a cluster message, and each of them reads
                only what changed since its last look, so a large table costs a node the size of the
                change rather than the size of the table. The keys themselves never travel between
                nodes - the message says that the table moved on, and every node reads it from the
                database, which stays the single record. A node that was away catches up when its
                link is re-attached, and one that has been away longer than the tombstones are kept
                reads the table whole.
            </p>

            <p>
                Removing a device refuses its next handshake, while a connection it already holds
                stays until it ends - the key was proved when that connection was made, and a
                handshake already accepted is not withdrawn by a later change.
            </p>

            <h5>Logging</h5>

            <p>
                The <b>Logging</b> page sets the log file and the level per subject. The
                <b>minimum log level</b> is a ceiling rather than a floor: each subject has its own
                level, and the server clips it to this one. Turning the ceiling down to
                <code>INFO</code> quietens everything without touching the individual subjects,
                and turning it up to <code>DEBUG</code> lets them speak at their configured level.
            </p>

            <p>
                Levels are <code>PANIC</code>, <code>ERROR</code>, <code>WARNING</code>,
                <code>NOTICE</code>, <code>INFO</code>, <code>DEBUG</code>, from quietest to most
                verbose. Two subjects deserve care: <b>Publish</b> and <b>Acks</b> produce a line
                per message, not per client. At the rates XMQ is built for, <code>DEBUG</code>
                there can outweigh everything else the server logs and cost real throughput. Leave
                them at <code>ERROR</code> unless you are chasing something specific.
            </p>

            <p>
                <b>Format</b> chooses how a line is written. <code>text</code> is the historical
                format; <code>json</code> writes one object per line with
                <code>timestamp</code>, <code>level</code>, <code>node</code>, an optional
                <code>subject</code>, a <code>component</code> for startup and service records, and
                the <code>message</code>. That is what a log shipper, Loki, Elastic or an OTel
                collector can index without a parser. The same objects go to the file and to
                stdout. A format change takes effect at the next start, because the engine that
                writes the lines is built while the server starts; the levels above still apply
                immediately.
            </p>

            <p>
                Log rotation is left to the system. Session errors are always logged at
                <code>ERROR</code> and are not configurable.
            </p>

            <h5>Users and anonymous access</h5>

            <p>
                Accounts on the <b>Users</b> page serve both MQTT clients and the configuration interface. An
                administrator may change the configuration; a non-administrator can connect but not
                administer. <b>Allow anonymous</b> lets MQTT clients connect with no credentials at
                all; it does not affect the configuration interface, which always requires signing in.
            </p>

            <p>
                The accounts themselves live in the accounts database - <code>database_uri</code>,
                a local SQLite file beside the configuration when nothing else is named - not in the
                configuration file, which keeps only the keys that belong to the machine. The same
                accounts are reachable from a command line with <code>xmq_passwd</code>, for a script
                or a host with no browser:
            </p>

            <pre>{`# Create an account, or change an existing one (it asks for the password twice):
xmq_passwd alice
# From a script: the password comes on standard input, never in the process list.
printf '%s' "$PASSWORD" | xmq_passwd -b alice
# List, delete, and move a password file in or out:
xmq_passwd -l
xmq_passwd -D alice
xmq_passwd -i mosquitto.passwd
xmq_passwd -e exported.passwd`}</pre>

            <p>
                <code>-f</code> names the configuration whose accounts are changed, and the tool
                writes the store the broker reads - so an account created this way signs in exactly
                as one created on the <b>Users</b> page. The account that can still administer the
                broker is refused on <code>-D</code>, as it is in the interface: the way back into a
                server nobody can administer is that interface. An import reads a Mosquitto password
                file, copying <code>$7$</code> verifiers as they are, hashing clear-text lines, and
                skipping accounts that already exist rather than replacing their passwords. What
                <code>-e</code> writes is the same shape, with XMQ's own verifiers, which
                <code>mosquitto_passwd</code> cannot read.
            </p>

            <p>
                A running broker keeps every account and its verifier in memory, because the password
                check happens on the CONNECT path, so a change made by <code>xmq_passwd</code> while
                the broker runs is picked up at the next CONNECT only after the accounts are re-read:
                send <code>SIGHUP</code> (<code>systemctl reload xmq</code>, or <code>kill -HUP
                &lt;pid&gt;</code>) and the log says where they were read from. The same signal
                rotates the log and re-reads the extension configuration.
            </p>

            <p>
                Topic permissions and group membership are edited from the same tool, but through
                the broker's control interface rather than a local store: the broker makes the
                change itself, so no <code>SIGHUP</code> is needed. The administrator's name and
                password, and the interface's address, are options of <code>xmq_passwd</code>:
            </p>

            <pre>{`xmq_passwd --admin-password "$ADMIN_PASSWORD" --grant kitchen subscribe 'kitchen/orders'
xmq_passwd --admin-password "$ADMIN_PASSWORD" --deny kitchen publish 'kitchen/#'
xmq_passwd --admin-password "$ADMIN_PASSWORD" --list-rules kitchen
xmq_passwd --admin-password "$ADMIN_PASSWORD" --revoke 42
xmq_passwd --admin-password "$ADMIN_PASSWORD" --add-member kitchen alice
xmq_passwd --admin-password "$ADMIN_PASSWORD" --remove-member kitchen alice`}</pre>

            <p>
                A rule belongs to a group, not to an account. <code>--list-rules</code> prints one
                rule per line with the id <code>--revoke</code> takes; an optional group name after
                it narrows the list. <code>--api-host</code> and <code>--api-port</code> point at a
                broker whose interface is elsewhere, <code>--ca-file</code> supplies a trusted
                certificate for its TLS port, and <code>--insecure</code> skips verification as a
                last resort. All the permission verbs use the same credentials, so a script needs
                one place to keep them.
            </p>

            <h5>Signals and the log</h5>

            <p>
                <code>xmq_signal</code> names the two signals an operator sends a running broker, so
                that a script says what it means instead of a number:
            </p>

            <pre>{`# Re-read the accounts and the extension configuration, and rotate the log:
xmq_signal -p /run/xmq/xmq_server.pid reload

# Write the current counters into the broker's log:
xmq_signal -p /run/xmq/xmq_server.pid statistics`}</pre>

            <p>
                <code>reload</code> is <code>SIGHUP</code> and <code>statistics</code> is
                <code>SIGUSR1</code>. The pid file is the one <code>xmq_server --pid-file PATH</code>
                writes; <code>--pid</code> names the process directly, for a start that wrote none.
                A pid file outlives the broker that wrote it, and the id in a stale one usually
                belongs to some other process by now - to which <code>SIGHUP</code> is a request to
                exit. The tool therefore checks what the process is called and refuses anything but
                <code>xmq_server</code>; <code>--force</code> sends the signal anyway.
            </p>

            <p>
                <code>statistics</code> writes the same figures the dashboard, Prometheus and
                <code>$SYS</code> show, one line per subject, to the log. It exists because those
                three answer <i>now</i>: a publisher queue that stood full at 03:14 is a zero by
                morning, while the log still says it. Delivery pauses and cluster figures appear on
                their line only when there were any.
            </p>

            <h5>Persistence</h5>

            <p>
                Without persistence the server keeps everything in memory and nothing survives a
                restart. With it, client sessions, their subscriptions, and undelivered QoS 1 and
                QoS 2 messages are stored in Redis. Redis is a separate service, not part of XMQ:
                install and start it yourself, then configure it on Initial Setup, Settings or the
                <b>Persistence</b> page.
            </p>

            <p>
                If the server cannot reach Redis at startup it logs the error and keeps running
                with in-memory storage. The server stays up and nothing is persisted, so the log is
                worth a look after enabling it.
            </p>

            <p>
                The Persistence page offers <b>Persistent</b> and <b>Durable</b> modes. Persistent
                uses a 10&nbsp;ms write-behind window, disables Redis AOF, and defaults
                <code>Max queued writes</code> to 1000; writes can be lost before Redis stores
                them, and Redis restart recovery depends on RDB snapshots. Durable enables Redis
                AOF with <code>appendfsync always</code> and waits for local fsync before
                acknowledging successful publishes. This protects against a Redis process restart
                while its disk remains intact, but not loss of the Redis host or disk. Switching
                modes updates configuration for the <b>entire Redis server</b> and restarts the
                XMQ MQTT service; Redis itself does not restart. See the mode details and failure
                boundaries on{" "}
                <a href="https://xmq.sptk.net/xmq_persistence" target="_blank"
                   rel="noopener noreferrer">xmq.sptk.net/xmq_persistence</a>.
            </p>
            </section>
            <section>
            <h4 id="advanced-setup">Advanced setup</h4>

            <h5>MQTT bridges</h5>

            <p>
                A bridge is a client connection XMQ makes to another MQTT broker, carrying an
                agreed set of topics. The remote broker does not have to be XMQ: bridging to
                Mosquitto, EMQX, or anything else speaking MQTT works the same way. Bridges are
                configured on the <b>Bridges</b> page.
            </p>

            <p>
                A bridge has a direction, and so does each of its topics:
            </p>

            <table className="userManualTable">
                <thead>
                <tr>
                    <th>Mode</th>
                    <th>Meaning</th>
                </tr>
                </thead>
                <tbody>
                <tr>
                    <td><code>out</code></td>
                    <td>Messages published on this server are forwarded to the remote one</td>
                </tr>
                <tr>
                    <td><code>in</code></td>
                    <td>This server subscribes to the remote one and republishes what it sends</td>
                </tr>
                <tr>
                    <td><code>inout</code></td>
                    <td>Both directions</td>
                </tr>
                </tbody>
            </table>

            <p>
                Each topic entry carries a pattern, a direction of its own, and the QoS to
                subscribe with. A topic's direction narrows the bridge's: a topic marked
                <code>out</code> on an <code>inout</code> bridge travels outbound only. Topics keep
                the name they were published with by default. Starting with XMQ 1.2.0,
                <code>local_prefix</code> and <code>remote_prefix</code> map a namespace between
                brokers. With filter <code>sensors/#</code>, an empty local prefix and remote prefix
                <code>site-a/</code>, outbound <code>sensors/temp</code> becomes
                <code>site-a/sensors/temp</code>; inbound messages map in reverse. Prefixes apply
                to every filter on the bridge, cannot contain wildcards, and are concatenated
                literally: include the slash if needed.
                A bridge with no topics carries nothing.
            </p>

            <h5>Things worth getting right</h5>

            <ul>
                <li>
                    <b>Client ID must be stable.</b> The remote broker keys the bridge's stored
                    subscriptions and queued messages by it. An id that changes between reconnects
                    leaves orphaned sessions accumulating on the remote. Left empty, XMQ derives one
                    from the two node names, which is stable.
                </li>
                <li>
                    <b>Leave clean session off.</b> The remote then keeps the subscriptions and
                    queues messages while the link is down, so a brief outage does not lose them.
                    With it on, the session starts empty each time and anything published while
                    disconnected is gone.
                </li>
                <li>
                    <b>Loops.</b> XMQ marks its bridge connections with an origin node, so it will
                    not echo back a message that arrived over the bridge. Bridging through a broker
                    that does not do the same, in both directions, on overlapping topics, can still
                    produce a loop.
                </li>
                <li>
                    <b>Encrypted bridges</b> use key files already present on the XMQ host, given by
                    path. That is the opposite of the SSL Keys page, which uploads content. The
                    remote broker must be listening on its TLS port. A bridge can instead verify
                    the remote against this machine's own trust store, for a remote whose
                    certificate comes from a public authority and needs no bundle here.
                </li>
                <li>
                    <b>MQTT 5 tuning.</b> A bridge tells the remote three things about the session
                    it opens there. <b>Receive maximum</b> bounds how many unacknowledged
                    publications it will take at once, which is what keeps a slow link from pushing
                    a queue into this node; left at 0 it uses the client default, and the remote caps
                    it at its own limit regardless. <b>Session expiry</b> says how long that session
                    outlives a dropped link, so a bridge that is down for a while resumes instead of
                    finding its queue discarded; left at 0 nothing is sent and the remote's own
                    default applies, as it did before. <b>Max packet size</b> is the largest packet
                    the bridge accepts from the remote, announced as the MQTT 5 Maximum Packet Size
                    so the remote does not build one the link cannot carry; left at 0 the remote's
                    own limit applies. All three are MQTT 5 properties, so a bridge speaking an
                    older version does not send them.
                </li>
                <li>
                    <b>Several addresses.</b> <b>Other addresses</b> lists further
                    <code>host:port</code> entries of the same remote. The bridge tries the main
                    address and then these in order, moving to the next after a failed attempt and
                    staying on the address that worked, and logs each failover with both addresses.
                    That is how a remote with several interfaces, or a set of endpoints behind a
                    name that does not rotate, stays reachable without an external balancer.
                </li>
                <li>
                    <b>Retrying.</b> <b>Restart timeout</b> fixes the wait before an unreachable
                    remote is tried again. Left at 0 the bridge uses half a second at first, doubles
                    it after each failure up to thirty seconds, and returns to half a second after a
                    connection succeeds: prompt for a remote that is starting up, quiet for one that
                    is down for an hour.
                </li>
                <li>
                    <b>Protocol version.</b> A bridge speaks MQTT 5 by default. Set
                    <b>protocol version</b> to 4 for a remote that only speaks MQTT 3.1.1, or 3 for
                    3.1, which is what a migration with an older broker at the other end needs. The
                    MQTT 5 tuning above, and the origin-node mark that keeps a bridge from echoing
                    messages back, are not sent on an older version: there is nowhere to put them.
                </li>
                <li>
                    <b>Keep alive.</b> The bridge's own connection keep alive, in seconds; 0 uses
                    the client's sixty. A shorter value notices a dead link sooner and costs a ping
                    per interval, a longer one is cheaper on a link that carries little traffic.
                </li>
            </ul>

            <h5>Bridging two XMQ servers, step by step</h5>

            <p>
                This walks through joining two XMQ servers so that a client on either one sees
                traffic published on the other. Call them <b>mq-a</b> and <b>mq-b</b>; substitute
                your own host names throughout. One bridge is enough, defined on <b>mq-a</b> and
                pointing at <b>mq-b</b>, in <code>inout</code> mode - that single bridge carries
                both directions. Do not define a second one on mq-b pointing back; see the end of
                this section for why.
            </p>

            <p>
                The shipped configuration defines <b>no bridges and no cluster nodes</b>, so the
                Bridges page is empty on a fresh installation. Everything below is added by hand.
            </p>

            <p><b>Before you start</b></p>

            <ul>
                <li>Both servers installed, running, and reachable from each other on their MQTT
                    port - a bridge is an ordinary outbound MQTT connection, so a firewall between
                    the hosts needs that port open in both directions.
                </li>
                <li>Decide which topics to carry. This example uses <code>test/#</code>. Prefer a
                    specific prefix to <code>#</code>: it keeps the link's traffic to what you
                    actually meant to share.
                </li>
                <li>An account on each server for the other's bridge to log in as. The bridge
                    authenticates like any client, so it needs a real account on the
                    <em>remote</em> server. A non-administrator account is enough; create it on the
                    <b>Users</b> page if you do not already have one.
                </li>
            </ul>

            <p><b>Step 1 - add the bridge on mq-a</b></p>

            <p>
                Open <code>http://mq-a:18883</code>, sign in as an administrator, and go to the
                <b>Bridges</b> page. It lists the bridges; <b>Add</b> opens the editor in a window
                over the list, and a row selected in the list is edited with <b>Edit</b>. Fill the
                settings in and press <b>Save and Apply</b>:
            </p>

            <table className="userManualTable">
                <thead>
                <tr>
                    <th>Field</th>
                    <th>Value on mq-a</th>
                    <th>Notes</th>
                </tr>
                </thead>
                <tbody>
                <tr>
                    <td>Node name</td>
                    <td><code>mq-b</code></td>
                    <td>The name this server knows the remote by. It appears in the log and marks
                        messages that arrived over the link, which is how loops are prevented.
                        A name already used by another bridge is rejected.
                    </td>
                </tr>
                <tr>
                    <td>Host / port</td>
                    <td><code>mq-b</code> / <code>1883</code></td>
                    <td>The remote MQTT listener, not its configuration port. A second bridge to
                        the same host and port is rejected: it would carry every message twice.
                    </td>
                </tr>
                <tr>
                    <td>Mode</td>
                    <td><code>inout</code></td>
                    <td>Both directions.</td>
                </tr>
                <tr>
                    <td>Username</td>
                    <td>the account on <b>mq-b</b></td>
                    <td>Credentials for the remote server, not this one.</td>
                </tr>
                <tr>
                    <td>Password</td>
                    <td>its password</td>
                    <td></td>
                </tr>
                <tr>
                    <td>Client ID</td>
                    <td>leave empty</td>
                    <td>XMQ then derives a stable id from the two node names. Set one only if the
                        remote requires a particular id, and never one that varies.
                    </td>
                </tr>
                <tr>
                    <td>Enabled</td>
                    <td>ticked</td>
                    <td></td>
                </tr>
                <tr>
                    <td>Clean session</td>
                    <td>unticked</td>
                    <td>So mq-b keeps the subscriptions and queues messages while the link is down.</td>
                </tr>
                <tr>
                    <td>Encrypted</td>
                    <td>unticked</td>
                    <td>Tick it only when bridging to the remote's TLS port; it reveals the key
                        file fields, which are paths on this host.
                    </td>
                </tr>
                </tbody>
            </table>

            <p>
                Then fill the <b>Topics</b> table below the settings. Press its <b>Add</b> and give
                the topic a <b>Pattern</b> of <code>test/#</code>, a <b>Direction</b> of
                <code>inout</code>, and a <b>QoS</b> of 1. A bridge with no topics connects and
                carries nothing, so this table is not optional.
            </p>

            <p>
                Press <b>Save Bridge</b>. The bridge appears in the list with its topic count, and
                the configuration file is written immediately.
            </p>

            <p><b>Step 2 - nothing to do on mq-b</b></p>

            <p>
                mq-b needs no bridge of its own. It needs only the account the bridge signs in
                with, which it already has if you used one of its existing users. Nothing on mq-b
                records that a bridge exists: to it, mq-a's bridge is an ordinary client that
                subscribes and publishes.
            </p>

            <p><b>Step 3 - save the bridge on mq-a</b></p>

            <p>
                <b>Save and Apply</b> on the Bridges page both stores the bridge and rebuilds the
                connections from the configuration as it now stands: the bridges that were running
                are stopped, and the configured ones are started. Saving alone no longer leaves a
                bridge written but not connected, and removing one stops it at once. Do this on
                <b>mq-a</b>.
            </p>

            <p>
                Neither server has to be restarted, and mq-b does not have to be up yet: a bridge
                whose remote is not answering retries on its own, the wait between attempts growing
                to half a minute and dropping back as soon as it connects.
            </p>

            <p>
                Restarting the server has the same effect, since bridges are started with it, and
                remains the way to apply a change made by editing the configuration file directly:
            </p>

            <pre className="userManualCode">{`sudo systemctl restart xmq_server`}</pre>

            <p><b>Step 4 - confirm the link came up</b></p>

            <p>
                With <b>Connections</b> at <code>DEBUG</code> on the <b>Logging</b> page, mq-a's
                log carries two lines for the bridge:
            </p>

            <pre className="userManualCode">{`Bridge to mq-b forwarding 1 outbound topic(s).
Bridge to mq-b (mq-b:1883) connected, 1 inbound topic(s).`}</pre>

            <p>
                Both counts matter. <code>connected</code> with <b>0 inbound topics</b> means the
                bridge reached the remote but carries nothing - almost always an empty or
                mistyped Topics field.
            </p>

            <p><b>Step 5 - prove a message crosses</b></p>

            <p>
                Subscribe on one server and publish on the other. The subscriber has no other way
                to see the message, so receiving it is itself the proof the bridge carried it:
            </p>

            <pre className="userManualCode">{`xmq_sub -h mq-b -p 1883 -u user -P secret -t test/bridge -q 1 -v -C 1 -W 15

xmq_pub -h mq-a -p 1883 -u user -P secret -t test/bridge -q 1 -m "over the bridge"`}</pre>

            <p>
                Then swap the two hosts and repeat, to check the other direction: one
                <code>inout</code> bridge carries both, but the two use different halves of it, and
                it is quite possible for one to work while the other does not.
            </p>

            <p>
                For a measured run rather than a single message, <code>xmq_scn</code> can publish
                to one server and subscribe on the other:
            </p>

            <pre className="userManualCode">{`xmq_scn -s Basic/Point-To-Point-1K-1K-1K-1K.json \\
        --host mq-a --port 1883 --subscriber-host mq-b --subscriber-port 1883`}</pre>

            <p>
                Every message it counts has crossed the bridge, so the reported latency includes
                the extra broker hop and the round trip between the hosts. Compare it against the
                same scenario run without <code>--subscriber-host</code> to see what the link costs.
            </p>

            <p><b>If nothing crosses</b></p>

            <ul>
                <li><b>No bridge line in the log at all</b> - the bridge is not enabled, or the
                    server was not saved since it was added. Saving with <b>Save and Apply</b>
                    starts it; a bridge added before that button existed needs the save repeated
                    or the server restarted.
                </li>
                <li><b>Repeated connect failures</b> - the host or port is wrong, the port is
                    blocked, or the credentials name an account that does not exist on the
                    <em>remote</em> server. The log names the reason.
                </li>
                <li><b>Connected, nothing carried</b> - the topic pattern does not cover the topic
                    being published. Patterns are matched as MQTT subscriptions:
                    <code>test/#</code> covers <code>test/bridge</code>, while <code>test</code>
                    on its own does not.
                </li>
                <li><b>One direction only</b> - check the mode on both bridges. A bridge in
                    <code>out</code> mode forwards but never subscribes.
                </li>
                <li><b>Everything arrives twice</b> - a bridge is defined on both servers, each
                    covering the same topics. One <code>inout</code> bridge carries both
                    directions by itself, so the second one only moves the same message a second
                    way; remove it. The subscribers on the publishing server still see one copy,
                    which is what makes this look like a delivery fault rather than a
                    configuration one. This is explained under <i>Why one bridge, and not one on
                        each server</i> below.
                </li>
            </ul>

            <p><b>Why one bridge, and not one on each server</b></p>

            <p>
                An <code>inout</code> bridge already carries both directions on its own: it
                subscribes on the remote for what comes in, and subscribes locally for what goes
                out. A second bridge, defined on the other server and pointing back, adds nothing
                but a second copy - the message arrives once because this server pulled it, and
                again because the other server pushed it. Both copies are legitimate deliveries,
                so nothing detects or suppresses them: a subscriber simply receives everything
                twice.
            </p>

            <p>
                Define the bridge on one of the two servers only. Which one does not matter.
            </p>

            <p>
                Bridged traffic is not sent back the way it came - a message is marked with the
                node it arrived from, and a bridge subscription is never given a marked message.
                That marking is XMQ's own, so it only covers the bridges XMQ itself makes. When
                the broker at the other end is doing the bridging, what protects you is described
                next.
            </p>

            <h5>More than two servers</h5>

            <p>
                Bridged traffic is not passed on. A message that reached this server over one
                bridge is delivered to its own subscribers, but it is not handed to a second
                bridge - that is the same rule that stops a message going back where it came
                from, and it cannot tell "back" from "onward".
            </p>

            <p>
                So the shapes that look natural do not work. In a chain
                <code>A - B - C</code>, B sees everything from both, but A and C never see each
                other. In a star, the hub sees every spoke and no spoke sees another.
            </p>

            <p>
                Give every pair its own bridge instead. Three servers need three:
                <code>A-B</code>, <code>A-C</code> and <code>B-C</code>, each defined once, on
                either end. Every server then has a direct link to every other, so nothing needs
                relaying - and because nothing is relayed, nothing is duplicated either: each
                message arrives exactly once at each server.
            </p>

            <p>
                The cost is that the number of bridges grows as the square of the number of
                servers: three servers need three bridges, four need six, five need ten. Bridging
                suits a handful of servers, and the arithmetic is what limits it.
            </p>

            <h5>Bridging to a broker that is not XMQ</h5>

            <p>
                A bridge to Mosquitto, EMQX, or anything else speaking MQTT is configured exactly
                as above; only the remote's own settings differ. One of them is worth getting
                right, because it decides whether messages can circulate endlessly between the two
                brokers.
            </p>

            <p>
                <b>Configure the remote's bridge to use MQTT 5.</b> In Mosquitto that is one line
                in its bridge block:
            </p>

            <pre className="userManualCode">{`connection xmq
address xmq-host:1883
topic test/# both 0 "" ""
remote_username user
remote_password secret
bridge_protocol_version mqttv50`}</pre>

            <p>
                MQTT 5 defines two subscription options that exist for precisely this purpose.
                <b>No Local</b> tells the broker not to send a subscriber back what that same
                connection published, which is what stops a message going round; and <b>Retain As
                Published</b> keeps a retained message retained as it crosses. A bridge that
                subscribes with them cannot be echoed to, and XMQ honours both, whoever set them.
                XMQ's own bridges set them too, which is why a bridge between two XMQ servers needs
                nothing configured for this.
            </p>

            <p>
                Mosquitto defaults to <code>mqttv311</code> instead. Such a bridge still connects
                and still carries messages, but the loop protection is absent: MQTT 3.1.1 has no
                subscription options to carry it, and the non-standard "bridge" protocol variant
                Mosquitto tries first - a protocol level with the high bit set - is not something
                XMQ accepts. Mosquitto notices the refusal and reconnects as an ordinary client,
                so the only visible cost is one rejected connection attempt, and the invisible one
                is that XMQ cannot tell that client is a bridge.
            </p>

            <p>
                With a 3.1.1 remote bridge, then, keep the topic patterns from overlapping in both
                directions - carry <code>a/#</code> one way and <code>b/#</code> the other, rather
                than <code>#</code> both ways - or drive the link entirely from the XMQ side, where
                the origin marking applies.
            </p>

            <h5>Server limits</h5>

            <p>
                The <b>Server Limits</b> page holds the thread counts and the per-session bounds.
                The rule for threads is short: XMQ pins its threads to physical cores, and no thread
                group should be larger than the host's physical core count. The groups share those
                cores, so count the send threads, the receive threads, the persistence threads and
                the per-listener threads together rather than each on its own. Adding threads past
                that buys contention, not throughput.
            </p>

            <p>
                Two booleans on the same page control duplicates, and both default to on:
            </p>

            <table className="userManualTable">
                <thead>
                <tr>
                    <th>Field</th>
                    <th>Meaning</th>
                    <th>When off</th>
                </tr>
                </thead>
                <tbody>
                <tr>
                    <td><code>allow_duplicate_messages</code></td>
                    <td>Whether a retransmission is delivered again.</td>
                    <td>A QoS 1 or QoS 2 publication carrying the DUP flag, or a packet id still
                        awaiting its PUBREL, is not passed on to subscribers. It is acknowledged as
                        usual - QoS 1 with a PUBACK, QoS 2 with a PUBREC - so the client stops
                        retrying and the other subscribers see the message once.</td>
                </tr>
                <tr>
                    <td><code>allow_duplicate_clientids</code></td>
                    <td>Whether a second connection for a live client id takes its session over.</td>
                    <td>The second connection is refused with <i>identifier rejected</i> and the
                        running session keeps its connection, so the operator sees the clash in the
                        log instead of a client silently losing its session. The refusal is given
                        only to a client that has authenticated: a caller that never proved who it
                        is hears the authentication refusal instead, so live client ids cannot be
                        enumerated from outside.</td>
                </tr>
                </tbody>
            </table>

            <p>
                Neither refusal applies to a session with no live connection: a client whose link
                dropped and reconnects on the same id is reconnecting, not duplicating, and is
                admitted either way. Cluster links are exempt from both rules - they are how nodes
                find each other, their ids are equal across the cluster by design, and their own
                state traffic is QoS 1 between nodes, where a lost acknowledgement must never turn
                a retransmission into a lost retained update. Both settings take effect on the next
                message and the next CONNECT, without a restart. They are kept with the node's other
                limits, in its settings row when the configuration lives in a database, and each
                node has a row of its own: a change made here applies to this node, and the other
                nodes apply theirs.
            </p>

            <p>
                Three further numbers, under <b>Process Limits</b> on the same page, cap the
                broker as a whole rather than any one session. All three default to 0, which
                means no limit - the behaviour every release before 1.2.2 had:
            </p>

            <table className="userManualTable">
                <thead>
                <tr>
                    <th>Field</th>
                    <th>Meaning</th>
                </tr>
                </thead>
                <tbody>
                <tr>
                    <td><code>global_max_clients</code></td>
                    <td>The most client sessions the broker holds at once, live or detached: a
                        session counts while its link is up, and a persistent session that has
                        lost its link still counts until it expires. A new client beyond this
                        count is refused with <i>server busy</i> (MQTT 5) or <i>server not
                        available</i> (MQTT 3.1.1), and the refusal is logged with the client id,
                        the limit and the current count.</td>
                </tr>
                <tr>
                    <td><code>global_max_connections</code></td>
                    <td>The most clients connected at once, for the same refusal. A client
                        reconnecting on an id that still has a live connection takes that
                        connection over instead of adding to the count, so a reconnect is never
                        refused by this limit.</td>
                </tr>
                <tr>
                    <td><code>persistent_client_expiration</code></td>
                    <td>Seconds a detached persistent session waits for its client to return
                        before the broker removes it, with its subscriptions and its queued
                        messages. A client that states its own Session Expiry Interval keeps that
                        value, even a zero that discards the session at once; this default applies
                        only to sessions that ask for nothing, which covers every MQTT 3.1.1
                        persistent session. 0 keeps the session until the broker stops.</td>
                </tr>
                </tbody>
            </table>

            <p>
                Bridges and cluster links are exempt from both maxima - a broker that refused its
                own node links would partition rather than merely stay full - and so are
                reconnects and takeovers of sessions that already count. Both maxima take effect
                on the next CONNECT; the expiration default on the next session detach. Neither
                needs a restart.
            </p>

            <p>
                The same page holds <code>memory_limit</code>, a broker-wide ceiling on the message
                bytes held in session queues. The per-session bounds on that page bound one client;
                many slow consumers, or one large retained set fanned out to many sessions, still
                grow the broker as a whole. <code>memory_limit</code> is the ceiling on the total:
                payload and topic bytes of messages held in session queues, across every session,
                and when a publication would take the total over it the message is dropped and
                counted in <code>$SYS/broker/messages/publish/dropped</code>. Zero means no limit,
                which is the default.
            </p>

            <p>
                <b>What it does not bound is process memory.</b> It counts broker-managed message
                bytes in session queues - not process RSS, not TLS buffers, and not the retained
                message store. Set it below what a session's own limit would allow anyway and the
                two bounds simply stack; set it above and it never bites. The setting takes effect
                on the next message, without a restart.
            </p>

            <p>
                The page also holds <code>max_keepalive</code>, the longest keep alive, in
                seconds, an MQTT 5 client may ask for. A client asking for more is told the
                enforced value in the Server Keep Alive CONNACK property, and the session is
                stored with that value; the server drops a session that sends nothing within
                1.5x the effective keep alive, so the ceiling is what bounds how long an idle
                client may hold its connection. Zero means no limit, which is the default, and
                MQTT 3.1/3.1.1 keep alives are never shortened. The setting takes effect on the
                next CONNECT, without a restart.
            </p>

            <p>
                Three smaller settings share the page. <code>sys_interval</code> is how often the
                <code>$SYS</code> topics are refreshed, in seconds, one by default; it also sets
                how often the broker samples its own CPU and memory. <code>bind_interface</code>
                names a network interface (<code>eth0</code>, <code>ens3</code>) whose address
                listeners with no <code>bind_ip</code> bind to, and an interface with no IPv4
                address stops the start with its name rather than binding the wildcard.
                <code>set_tcp_nodelay</code>, on by default, decides whether accepted connections
                turn off Nagle's algorithm; turning it off batched small messages at the cost of a
                delay on each. The first two apply without a restart; the third applies to
                connections accepted after the change.
            </p>

            <h5>Protocol policy</h5>

            <p>
                The <b>Protocol Policy</b> section of the same page holds six small choices. Their
                defaults keep the behaviour XMQ has always had, so a configuration written before
                they existed is unchanged. They are read per message or per CONNECT, except for
                the client id rule, which is read at CONNECT, and none needs a restart:
            </p>

            <table className="userManualTable">
                <thead>
                <tr>
                    <th>Field</th>
                    <th>Default</th>
                    <th>Effect</th>
                </tr>
                </thead>
                <tbody>
                <tr>
                    <td><code>upgrade_outgoing_qos</code></td>
                    <td>true</td>
                    <td>Messages go out at the QoS the subscriber was granted, even when the
                        publisher used a lower one. Turning it off caps the outgoing QoS at the
                        publisher's, so a QoS 0 publication reaches a QoS 1 subscriber at QoS 0.
                        Cluster links keep their own QoS and are not capped.</td>
                </tr>
                <tr>
                    <td><code>max_qos</code></td>
                    <td>2</td>
                    <td>A hard ceiling on the QoS a client may publish at. A publication above it
                        is refused with the MQTT 5 reason code <i>QoS not supported</i> (0x94) and
                        reaches no subscriber; MQTT 3 clients only see it in the log. Cluster
                        links are exempt because their state traffic is QoS 1.</td>
                </tr>
                <tr>
                    <td><code>queue_qos0_messages</code></td>
                    <td>true</td>
                    <td>QoS 0 publications are held for a disconnected client with a durable
                        session. Turning it off drops them instead: a publisher at QoS 0 was
                        never promised delivery to a client that is not there.</td>
                </tr>
                <tr>
                    <td><code>check_retain_source</code></td>
                    <td>false</td>
                    <td>When a retained message is sent to a new subscriber, check that the client
                        that published it may still publish to that topic. A permission revoked
                        since publication hides the message without clearing it; restoring the
                        permission brings it back.</td>
                </tr>
                <tr>
                    <td><code>retain_expiry_interval</code></td>
                    <td>0</td>
                    <td>Seconds a retained message stays valid, counted from publication. An
                        expired message is no longer sent to subscribers and is no longer counted
                        as retained; zero keeps it until it is replaced or cleared. The expiry is
                        stored with the message, so a restart does not revive it.</td>
                </tr>
                <tr>
                    <td><code>use_username_as_clientid</code></td>
                    <td>false</td>
                    <td>Use the CONNECT user name as the client id when the client sends none,
                        instead of a generated one. The listener must still allow zero-length
                        ids and the client must still ask for a clean session, and the CONNACK
                        names the assigned id in either case.</td>
                </tr>
                </tbody>
            </table>

            <h5>Process and configuration files</h5>

            <p>
                <code>include_dir</code> in the configuration file names a directory whose files
                are merged over the main file, in name order, before the result is validated. Each
                file is a JSON object like the main one; objects merge key by key, and anything
                else - a number, a string, a list - replaces what came before. A relative path is
                resolved beside the main file, hidden files are skipped, and the key survives the
                rewrite the broker performs, so a split configuration stays split. A save through
                the interface writes the effective configuration into the main file; an included
                file is still merged over it on the next start, which is what keeps the include
                authoritative. Files are read as the broker starts: a change needs a restart, and
                <code>xmq_server --check-config</code> reports the merged result.
            </p>

            <p>
                <code>--pid-file PATH</code> writes the process id while the broker runs and
                removes it on a clean stop, for supervisors that want one, and it is what
                <code>xmq_signal</code> reads to find the process. The commands that exit
                immediately - <code>--check-config</code>, <code>--set-password</code>, the clone
                and cluster commands - never write it.
            </p>

            <p>
                <code>--user ACCOUNT</code> and <code>--group GROUP</code> switch the process to
                another account once the listeners, the log and the storage connections are open,
                which is what lets it bind ports and read keys root owns before it stops being
                root. Switching requires starting as root; an account the process already runs as
                is accepted and changes nothing. The account has to own, or be able to write, the
                configuration and log directories: the broker rewrites its configuration on a
                change and rotates its log. The packaged systemd unit already runs the broker as
                the <code>xmq</code> account, so these options are for a supervisor that does not.
            </p>
            </section>
    </DocumentationPage>;
}
