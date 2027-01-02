import React from "react";
import {Link} from "react-router-dom";
import DocumentationPage from "./DocumentationPage";

export default function SSLKeysDocumentation() {
    return <DocumentationPage page="ssl-keys">
        <section>
            <h4 id="ssl-keys">SSL Keys</h4>

            <p>
                The <b>SSL Keys</b> page holds the certificates and keys the broker presents on
                its TLS listeners, the CA, CRL and verification policy for client certificates,
                the minimum TLS version, and the pre-shared keys used by devices that cannot
                carry an X.509 certificate. A listener can override the certificate and TLS
                material; the <Link to="/xmq_doc_listeners">Listeners</Link> page describes those
                per-listener fields.
            </p>

            <h5 id="ssl-certificates">SSL certificates</h5>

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
                CRLs fail closed. Replace the bundle on every node before it expires.
                Enabling either policy requires a CA and positive verify depth, and applies to
                <b> every MQTT connection on this node</b>, including bridges and cluster peers.
                Plain TCP/WS cannot bypass it. Untouched uploads keep existing files; to disable CRL
                enforcement, clear <code>connections.ssl_keys.crlfile</code> in configuration and restart.
            </p>

            <h5 id="revocation-automation">Automatic revocation checking</h5>

            <p>
                Beyond an uploaded bundle, the broker can check revocation on its own. Four settings
                on the <b>SSL Keys</b> page drive it; all are off by default, so a configuration
                written before they existed behaves exactly as before, and every one of them fails
                closed - a check that cannot be satisfied refuses the connection rather than letting
                it through.
            </p>

            <ul>
                <li>
                    <b>OCSP stapling responder</b>
                    (<code>ocsp_responder_url</code>): the URL the broker fetches the status of its
                    own certificate from, and staples the responder&apos;s answer into every TLS
                    handshake, so an <code>openssl s_client -status</code> shows a response. The
                    answer is validated before it is stapled - one the broker cannot vouch for is
                    not stapled, and the handshake continues without it rather than failing.
                    Stapling is an optimisation; it never admits or refuses a client on its own.
                </li>
                <li>
                    <b>Client certificate OCSP check</b>
                    (<code>ocsp_url</code>): the URL the status of a connecting client&apos;s
                    certificate is asked of at MQTT CONNECT. The broker asks this configured
                    responder; a distribution point embedded in the client certificate is not
                    consulted. A revoked certificate refuses the CONNECT; so does a status that
                    cannot be determined, and so does a responder that cannot be reached. There is
                    no fail-open mode. Needs a client CA certificate and a positive verify depth.
                </li>
                <li>
                    <b>Automatic CRL fetch</b> (<code>crl_url</code>): where a certificate revocation
                    list is fetched from - a URL or a file path; the bytes may be PEM or DER. The
                    list is fetched on a timer and checked at each CONNECT, replacing the need to
                    upload a bundle by hand. A fetched
                    list that is missing or expired refuses the CONNECT rather than skipping the check.
                    The fetched list is added beside the configured CRL bundle; distribution points
                    embedded in certificates are not read. Needs a client CA and positive verify depth.
                </li>
                <li>
                    <b>Refresh interval</b> (<code>ocsp_refresh_seconds</code>): how often the staple
                    and the fetched CRLs are refreshed, in seconds. Absent or 0 means the default,
                    3600. A failed refresh retries within a minute, so a responder that comes back is
                    noticed without waiting a full interval.
                </li>
            </ul>

            <p>
                Each of these can be overridden on one encrypted listener; the
                <Link to="/xmq_doc_listeners">Listeners</Link> page describes the per-listener fields.
                The revocation state is refreshed without a restart, and a CRL fetched from its
                distribution point replaces the previous list on the next refresh cycle.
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
                The table is filled on the <b>SSL Keys</b> page, one identity at a time: a key
                file is not imported into it. Adding an identity that already exists replaces its
                key, which is how a key is rotated. <b>Both</b> serves the file and the table together, the table winning where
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
        </section>
    </DocumentationPage>;
}
