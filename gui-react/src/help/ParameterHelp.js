/**
 * Explanations, ranges, and suggested values for the XMQ configuration parameters.
 *
 * Entries are keyed "<configuration section>.<field>", and the screens reference those keys
 * rather than carrying the wording themselves. Keeping it in one file means the help text,
 * the input bounds, and the "this looks unwise" warnings stay together and can't drift apart.
 *
 * Entry fields:
 *   title      Popup window title.
 *   text       Array of paragraphs.
 *   range      Human-readable valid range, shown in the popup. Optional.
 *   suggested  Human-readable suggested value, shown in the popup. Optional.
 *   min, max   Bounds applied to the input itself. Optional.
 *   warning    Function of the current value, returning a note to show next to the field,
 *              or null when there is nothing to say. Used for values that are allowed but
 *              rarely a good idea. Optional.
 *   example    A short piece of example text or JSON shown in a code block in the popup. Optional.
 *   link       {label, path} pointing at a manual page inside the interface. Optional.
 */
const ParameterHelp = {

    "persistence.enabled": {
        title: "Persistence",
        text: [
            "Stores client sessions, their subscriptions, retained messages, and undelivered " +
            "messages in the selected persistence database so that they survive a server restart.",
            "Persistent mode supports Redis, PostgreSQL, MySQL and SQLite. Durable mode " +
            "acknowledges a publish only after the storage commit and is supported by Redis only.",
            "When persistence is off, the server keeps all of that in memory only, and nothing " +
            "is recovered after a restart."
        ]
    },

    "persistence.database_uri": {
        title: "Persistence Database",
        text: [
            "Select the storage backend and its connection fields. Redis can be used in Persistent " +
            "and Durable modes; PostgreSQL, MySQL and SQLite are available in Persistent mode only.",
            "Redis is the right choice when Durable mode (ack after store) or cluster storage is " +
            "needed. Persistent mode with a SQL database uses write-behind records and the database's " +
            "own durability, without changing Redis settings.",
            "An existing URI that cannot be shown as separate fields is edited as a single text URI."
        ]
    },

    "persistence.max_storage_connections": {
        title: "Max storage connections",
        text: [
            "How many connections to the persistence database the broker keeps. Every thread shares " +
            "them, in turn.",
            "Redis performs best with a small number of connections carrying large batches; SQL " +
            "workers also spread their batches over these connections. Two is a good default."
        ],
        range: "1 .. 512",
        suggested: "2",
        min: 1,
        max: 512
    },

    "persistence.redis_host": {
        title: "Persistence host and port",
        text: [
            "Address of the persistence database server. For Redis it is the Redis host and port.",
            "The database may run on the XMQ host or on a separate one. A remote database adds a " +
            "network round trip to every persisted write, so it is worth keeping the two close."
        ],
        suggested: "localhost:6379"
    },

    "persistence.redis_username": {
        title: "Persistence database credentials",
        text: [
            "Username and password sent when connecting to the persistence database.",
            "Leave both empty when the database requires no authentication. For Redis with a " +
            "password but no ACL users, fill in the password and leave the username empty."
        ]
    },

    "persistence.max_redis_connections": {
        title: "Max Redis connections",
        text: [
            "How many connections to Redis the broker keeps. Every thread shares them, in turn.",
            "More is not faster. Each connection keeps many batches of commands in flight, so a " +
            "few connections carry large batches, which is what Redis does fastest; many " +
            "connections split the same writes into small ones. Two measured best at 50,000 " +
            "persistent messages a second."
        ],
        range: "1 .. 512",
        suggested: "2",
        min: 1,
        max: 512,
        warning: (value) => value > 8
                            ? "More connections spread the same writes thinner, which Redis handles slower."
                            : null
    },

    "persistence.clean_start": {
        title: "Clean start",
        text: [
            "Discards this node's persisted state when the server starts: its sessions and their " +
            "queued messages. Other nodes' state is left alone - a clean start never flushes the " +
            "whole persistence database.",
            "Useful for test environments that should begin from a known state. On a production " +
            "server it means every durable session is lost on each restart, which is usually the " +
            "opposite of why persistence was enabled.",
            "It is also the answer the Dashboard's start dialog starts with: the tick there, " +
            "\"Clean broker/cluster state\", applies to that start alone and leaves this setting as it is."
        ],
        suggested: "off, except in test environments"
    },

    "web_service.listener_port": {
        title: "Service port number",
        text: [
            "TCP port serving this configuration interface and the control API behind it, over " +
            "HTTPS.",
            "It must differ from every MQTT listener port. Anyone who can reach it can attempt " +
            "to sign in, so on a public host it is worth restricting to a trusted network at the " +
            "firewall.",
            "The certificate is the server's own unless one has been installed at the paths in " +
            "the web_service section of the configuration. A self-signed certificate is warned " +
            "about by every browser; the server logs its fingerprint at startup so that the " +
            "warning can be answered by checking rather than by clicking through."
        ],
        range: "1024 .. 65535",
        suggested: "18883",
        min: 1024,
        max: 65535
    },

    "initial_setup.admin_password": {
        title: "Administrator account",
        text: [
            "The account this configuration interface is administered through. Its name is " +
            "always \"admin\": setup rewrites the account list, and this is the account it " +
            "leaves, so the configuration it produces always comes with a way in.",
            "It is an interface account, not an MQTT one. MQTT clients authenticate against the " +
            "accounts on the Users page.",
            "Changing it ends the current session, since the session carries the password it " +
            "signed in with. Sign in again with the new one.",
            "On a server being set up for the first time it does one more thing: a freshly " +
            "installed admin account has no password, and the interface answers on the server's " +
            "own machine alone for as long as that is true. Setting a password here is what " +
            "opens the interface to the network."
        ]
    },

    "initial_setup.node_name": {
        title: "Node name",
        text: [
            "Name this server is known by. It identifies the node in its own log, in the cluster " +
            "it belongs to, and in the client identifiers its bridges connect with.",
            "It must be unique among the servers this one is bridged or clustered with: two nodes " +
            "sharing a name displace each other's sessions. Naming it after the host it runs on, " +
            "with the MQTT port when a host runs more than one, keeps that straightforward.",
            "Letters, digits, dots, dashes, and underscores, starting with a letter, digit, or " +
            "underscore, and at least two characters long."
        ],
        suggested: "the host name, e.g. mqtt-primary"
    },

    "initial_setup.node_host": {
        title: "Node address",
        text: [
            "The host name or address other machines reach this server at. Different from the " +
            "node name, which only labels it: this one has to resolve from the machines that " +
            "connect here.",
            "Two things are built from it. Other nodes in a cluster are told to connect to this " +
            "address, and the certificate issued during setup is made out to it - a certificate " +
            "naming a host nobody connects by proves nothing to the node that connects by another.",
            "It is offered as this machine's own host name, which is right for a server reached " +
            "only from itself and usually wrong for one in a cluster. No port: the ports are set " +
            "below and are appended to this."
        ],
        suggested: "the name other machines resolve, e.g. mqtt-1.example.net"
    },

    "initial_setup.mqtt_port": {
        title: "MQTT port",
        text: [
            "TCP port for unencrypted MQTT connections.",
            "1883 is the registered MQTT port, and what clients try when told nothing else."
        ],
        range: "1024 .. 65535",
        suggested: "1883",
        min: 1024,
        max: 65535
    },

    "initial_setup.mqtt_ssl_port": {
        title: "MQTT+SSL port",
        text: [
            "TCP port for MQTT over TLS.",
            "8883 is the registered port for it. The listener needs a server certificate and key " +
            "to accept connections; install them under SSL Keys once the server is set up."
        ],
        range: "1024 .. 65535",
        suggested: "8883",
        min: 1024,
        max: 65535
    },

    "initial_setup.database_uri": {
        title: "User Database URI",
        text: [
            "A database shared by every node in a cluster, so that any node can authenticate " +
            "a client.",
            "Select PostgreSQL or MySQL, enter the hostname (optionally with a port) and " +
            "database name. The default database name is xmq. Enter the database user and " +
            "password in the fields below; the connection URI is built automatically.",
            "Select SQLite (local) for a standalone server that keeps its accounts in a local " +
            "SQLite file under the configuration directory."
        ]
    },

    "ssl_keys.verify_depth": {
        title: "Verify depth",
        text: [
            "How far up a client's certificate chain the server will follow when verifying it.",
            "0 turns client certificate verification off entirely: clients are not asked for a " +
            "certificate, and the TLS listener only proves the server's own identity. Above 0, " +
            "the broker requests and verifies a supplied certificate. Certificate identity or CRL " +
            "policy makes a certificate mandatory at MQTT CONNECT."
        ],
        range: "0 .. 10",
        suggested: "0, unless clients authenticate by certificate"
    },

    "ssl_keys.tls_version": {
        title: "Minimum TLS version",
        text: [
            "The lowest TLS version the broker's MQTT+SSL and MQTT+WSS listeners accept. A " +
            "client offering an older version is refused during the handshake, before it can " +
            "send CONNECT.",
            "\"Library default\" leaves the choice to the TLS library, which is what a broker " +
            "that never set this did, so an existing installation behaves exactly as before. " +
            "TLS 1.3 with pre-shared keys is not offered: PSK suites are TLS 1.2 only."
        ],
        suggested: "TLS 1.2, or TLS 1.3 where every client supports it"
    },

    "ssl_keys.identity_field": {
        title: "Certificate-bound MQTT identity",
        text: [
            "When enabled, every MQTT client must use TLS and present a valid client certificate. " +
            "Exactly one selected CN or SAN value must match the MQTT username, case-sensitively. " +
            "Missing or ambiguous identities are refused; there is no fallback to another field.",
            "This binds the existing authentication and topic ACLs to the certificate. " +
            "It does not replace the password or authentication extension. Configure a CA file " +
            "and a positive verify depth. The policy also applies to bridge and cluster clients."
        ]
    },
    "ssl_keys.crlfile": {
        title: "Client certificate revocation",
        text: [
            "Upload a PEM bundle of CRLs for all issuers in the client chain. At each MQTT CONNECT " +
            "the broker verifies the client chain and current CRLs. Missing, expired, untrusted " +
            "or invalid lists refuse the connection; a revoked certificate is never admitted.",
            "Replace the bundle before nextUpdate. Existing connections are not disconnected " +
            "automatically. A list can also be fetched automatically from a URL - see crl_url " +
            "below. An empty upload keeps the installed file; removing CRL enforcement requires " +
            "clearing crlfile in configuration."
        ]
    },

    "ssl_keys.ocsp_responder_url": {
        title: "OCSP stapling responder",
        text: [
            "The URL the broker fetches the status of its own certificate from, so it can staple " +
            "the responder's answer into every TLS handshake. A client that supports OCSP stapling " +
            "then learns the certificate's revocation status from the broker instead of contacting " +
            "the responder itself.",
            "The response is checked before it is stapled - a response the broker cannot vouch for " +
            "is not stapled, and the handshake continues without it rather than failing. Stapling " +
            "is an optimisation; the checks below decide whether a client is admitted.",
            "The responder must serve the status of the certificate this listener presents. Leave " +
            "it empty to staple nothing."
        ],
        suggested: "the responder named in the certificate's AIA extension"
    },

    "ssl_keys.ocsp_url": {
        title: "Client certificate OCSP check",
        text: [
            "The URL the status of a connecting client's certificate is asked of at MQTT CONNECT. " +
            "The broker asks this configured responder; a distribution point embedded in the client " +
            "certificate is not consulted.",
            "A revoked certificate refuses the CONNECT. So does a certificate whose status cannot " +
            "be determined, and so does a responder that cannot be reached - there is no fail-open " +
            "mode, because a check that cannot be satisfied is not a check that passed.",
            "This needs a client CA certificate and a positive verify depth, like the identity and " +
            "CRL policies. It is separate from the stapling responder above: stapling reports the " +
            "server's own status to clients, this one checks the client's status before admitting it."
        ],
        suggested: "leave empty unless clients authenticate by certificate and you run a responder"
    },

    "ssl_keys.crl_url": {
        title: "Automatic CRL fetch",
        text: [
            "Where a certificate revocation list is fetched from: a URL, or a file path; the bytes " +
            "may be PEM or DER. The list is fetched on a timer and checked at each MQTT CONNECT, " +
            "replacing the need to upload a bundle by hand.",
            "A fetched list that is missing or expired refuses the CONNECT rather than skipping " +
            "the check. The fetched list is added to the check beside the configured crlfile; " +
            "distribution points embedded in client certificates are not read.",
            "This needs a client CA certificate and a positive verify depth. The refresh interval " +
            "is ocsp_refresh_seconds below."
        ],
        suggested: "a distribution point the certificate's issuer publishes"
    },

    "ssl_keys.ocsp_refresh_seconds": {
        title: "Revocation refresh interval",
        text: [
            "How often the OCSP staple and the fetched CRLs are refreshed, in seconds.",
            "Absent or 0 means the default, 3600. A refresh that fails retries sooner - within a " +
            "minute - so a responder that comes back is noticed without waiting a full interval.",
            "Lower it only when revocation changes fast enough to matter between the intervals you " +
            "would otherwise wait."
        ],
        range: "seconds, 0 for the default",
        suggested: "3600"
    },
    "ssl_keys.psk_file": {
        title: "Pre-shared key file",
        text: [
            "A file of pre-shared keys, one identity:key per line, the key in hexadecimal - the " +
            "shape Mosquitto's psk_file has, so a file already in use can be uploaded unchanged.",
            "Present, it lets a TLS listener admit clients that hold a key instead of a " +
            "certificate: battery sensors and other devices that cannot carry an X.509 " +
            "certificate. A listener may serve both kinds of client at once, and the certificate " +
            "and key above stay optional when only keys are used.",
            "A client that presents an identity the file does not name cannot complete the " +
            "handshake. Whether that identity also becomes the username is a per-listener " +
            "setting; see the Listeners page.",
            "The file is written to the certificates directory, readable only by the broker's " +
            "account, because the keys in it are the credentials themselves."
        ]
    },

    "ssl_keys.psk_source": {
        title: "Pre-shared keys from",
        text: [
            "Where the keys the broker answers PSK handshakes with are kept.",
            "The key file is the Mosquitto-shaped file above: one copy per node, and it works with " +
            "no database at all. The shared database holds them in a table instead - one row per " +
            "device for the whole cluster, so a sensor is added once and every node that reads the " +
            "table admits it after its next start. Both serves the file and the table together, " +
            "with the table winning where the same identity appears in each.",
            "A node reads the table when it starts, and again at once when a key is added or removed " +
            "on this node. A key added on another node is picked up here at the next start."
        ],
        suggested: "the file for a single node, the database for a cluster"
    },

    "ssl_keys.psk_database": {
        title: "Devices in the shared table",
        text: [
            "Add a device by its identity and its key in hexadecimal, the same key the device " +
            "holds. Adding an identity that already exists replaces its key, which is how a key is " +
            "rotated.",
            "The list shows names only. A key is a credential, and it is never sent back to the " +
            "browser once stored.",
            "Removing a device refuses its next handshake; a connection it already holds stays " +
            "until it ends, because the key was proved when that connection was made."
        ],
        suggested: "one row per device"
    },

    "web_service.encrypted": {
        title: "Serve over HTTPS",
        text: [
            "Whether this configuration interface is served over TLS.",
            "It carries the administrator's password on every request, and everything the server " +
            "is configured with in both directions. On a network where anyone can watch the " +
            "traffic, turning this off hands them the password.",
            "Turning it on needs no preparation: if no certificate has been installed, the server " +
            "issues one to itself. Changing this takes effect at once, on the same port, and the " +
            "browser has to be sent to the other scheme afterwards - which this page does."
        ],
        suggested: "on, unless something in front of the server already terminates TLS"
    },

    "web_service.whitelist": {
        title: "Interface IP white list",
        text: [
            "Which remote addresses may reach this configuration interface.",
            "A comma-separated list of IPv4 addresses, each with an optional prefix length: " +
            "10.1.1.1/24 matches the whole 10.1.1.0 network, 10.1.2.123/32 matches one address, " +
            "and 10.1.1.242 without a prefix means the same as /32. Spaces around entries are " +
            "ignored.",
            "Empty means any address may reach it. A non-empty list admits only a matching " +
            "address; everyone else is refused before the request is read, which is the point: " +
            "this interface carries everything the server is configured with.",
            "The page itself is not exempt. Add the address you administer from before saving a " +
            "list that does not contain it, or the interface becomes unreachable from here.",
            "Behind a load balancer or a proxy, every request appears to come from the " +
            "balancer's address, so this list is about the balancer rather than the browsers."
        ],
        suggested: "empty on a trusted network; the administrator's network where it is not"
    },

    "web_service.certfile": {
        title: "Interface certificate",
        text: [
            "The certificate this configuration interface is served with, which is what browsers " +
            "check before they will show the page without a warning.",
            "It is a different certificate from the broker's. The two are reached under different " +
            "names as often as not - clients connect to the MQTT port by one name, an " +
            "administrator opens this page by another - and a certificate replaced for one " +
            "should not silently change the other. Pointing both at the same file is a supported " +
            "arrangement, not a requirement.",
            "Until one is installed, the server issues a certificate to itself. That is enough to " +
            "encrypt the connection, and it is not enough to remove the browser's warning: only a " +
            "certificate from an authority the browser already trusts does that."
        ],
        suggested: "a certificate naming the host this interface is opened by"
    },

    "web_service.keyfile": {
        title: "Interface key",
        text: [
            "The private key belonging to the interface certificate.",
            "It is installed together with the certificate: the two have to match, and a key that " +
            "does not go with the certificate leaves the interface unable to answer at all.",
            "The server stores it readable by its own account only. It never leaves the machine, " +
            "and nothing in this interface will show it back."
        ],
        suggested: "the key the certificate was issued for"
    },

    "authentication.allow_anonymous": {
        title: "Allow anonymous",
        text: [
            "Lets MQTT clients connect without a username and password.",
            "Convenient on a closed network, and a way for anyone who can reach the port to " +
            "publish and subscribe. It does not affect this interface, which always requires " +
            "signing in."
        ],
        suggested: "off, unless the server is reachable only from a trusted network"
    },

    "listener.name": {
        title: "Listener name",
        text: [
            "What this listener is called. The name is for the operator: it identifies the port in " +
            "the log, in the interface and in a configuration import.",
            "The name is not used to match anything and may repeat; the id, shown in the table as " +
            "the first column, is what a change is applied to."
        ],
        suggested: "a name that says what the port is for"
    },

    "listener.transport": {
        title: "Socket domain",
        text: [
            "What kind of address this listener serves: a TCP port, or a local Unix-domain " +
            "socket. The editor shows the port or the socket path that goes with the choice - " +
            "never both.",
            "A TCP listener is the ordinary one: it binds an address and a port and accepts " +
            "connections from anywhere the network allows. A local-socket listener serves the " +
            "same host only, through a socket file whose owner, group and permissions decide who " +
            "may connect; see the Unix-Domain Socket Listeners page of the manual.",
            "The choice is not stored: the server keeps a port or a path, and the domain is " +
            "read back from whichever of the two a saved listener carries."
        ],
        suggested: "TCP, unless the listener serves only this host"
    },

    "listener.socket_domain": {
        title: "Address family",
        text: [
            "Which IP address family the listener binds: empty keeps the existing IPv4 behaviour, " +
            "\"ipv4\" opens an IPv4-only listener, and \"ipv6\" opens an IPv6-only listener.",
            "An IPv6 listener sets IPV6_V6ONLY, so it refuses IPv4 connections and an IPv4 " +
            "listener does not accept IPv6. The bind IP address stays an IPv4 literal or empty; " +
            "an empty or 0.0.0.0 address on an IPv6 listener binds every IPv6 address.",
            "A Unix-domain socket listener has no IP address family, so leave the field empty " +
            "there. The IP white list is IPv4-only and cannot be used on an IPv6 listener."
        ],
        suggested: "empty, unless the port must be restricted to one address family"
    },

    "listener.port": {
        title: "Port",
        text: [
            "The TCP port the listener accepts connections on. 1883 is the usual MQTT port and " +
            "8883 the usual one for MQTT+SSL.",
            "A port may not be opened twice on the same address: a second listener naming a port " +
            "already in use fails to start, and the port is left to the first listener.",
            "Shown while the Socket domain is TCP. A local-socket listener names a socket path " +
            "instead: a listener names a port or a path, never both and never neither."
        ],
        suggested: "1883 for MQTT, 8883 for MQTT+SSL"
    },

    "listener.path": {
        title: "Socket path",
        text: [
            "The absolute path of a Unix-domain socket this listener serves, for example " +
            "/run/xmq/mqtt.sock. Shown while the Socket domain is Local socket; an ordinary TCP " +
            "listener names a port instead.",
            "The socket file is created at start and removed when the server stops cleanly. Who may " +
            "connect is decided by the file's owner, group and permissions, together with the " +
            "search permission on its directory - not by an IP white list, which such a listener " +
            "refuses along with TLS, proxy_protocol and bind_ip.",
            "A file that already exists at the path is refused, with its owner in the message, and " +
            "is never removed automatically: it may belong to a server that is still running."
        ],
        suggested: "/run/xmq/mqtt.sock"
    },

    "listener.enable": {
        title: "Enabled",
        text: [
            "Whether the listener is open. On opens the port and serves connections on it; off " +
            "keeps the listener's settings but does not open its port.",
            "Changes apply immediately: a listener is reopened as soon as it is saved."
        ],
        suggested: "on, unless the port should stay closed"
    },

    "ssl_keys.certfile": {
        title: "Server certificate",
        text: [
            "The PEM certificate the server presents on its TLS ports, which is what clients check " +
            "before they trust the server.",
            "A listener with its own certfile and keyfile shows those instead; this certificate is " +
            "what a listener that names none of them shows."
        ],
        suggested: "a certificate naming the host clients connect to"
    },

    "ssl_keys.keyfile": {
        title: "Server key",
        text: [
            "The PEM private key that matches the server certificate. It is read together with the " +
            "certificate, and a key that does not match it leaves the TLS ports unable to answer.",
            "The server stores it readable by its own account only. It never leaves the machine, " +
            "and nothing in this interface will show it back."
        ],
        suggested: "the key the server certificate was issued for"
    },

    "ssl_keys.cafile": {
        title: "Client CA certificate",
        text: [
            "The PEM CA certificate used to verify the certificates clients present, when a client " +
            "presents one.",
            "It matters only when verify_depth is above zero: then the broker asks for a client " +
            "certificate and verifies it against this CA."
        ],
        suggested: "the CA that issued the client certificates"
    },

    "listener.threads": {
        title: "Listener thread count",
        text: [
            "Threads accepting and serving connections on this listener.",
            "These share the host's physical cores with the send, receive, and persistence " +
            "threads, and no group should exceed the physical core count. Count every listener: " +
            "two listeners with four threads each are eight threads, not four."
        ],
        range: "1 .. 64, and no more than the host's physical core count",
        suggested: "4",
        min: 1,
        max: 64,
        warning: (value) => value > 8
                            ? "Check the host: thread groups should not exceed its physical core count."
                            : null
    },

    "listener.bind_ip": {
        title: "Bind IP address",
        text: [
            "Which local address the listener accepts connections on.",
            "0.0.0.0 accepts on every interface of the host. A specific address restricts the " +
            "listener to that interface, which is a way to keep a port on an internal network " +
            "only. Empty means the same as 0.0.0.0."
        ],
        suggested: "0.0.0.0"
    },

    "listener.protocol": {
        title: "Listener protocol",
        text: [
            "MQTT is a plain TCP listener. MQTT+SSL is the same protocol over TLS, using the " +
            "certificates from the SSL Keys page.",
            "An MQTT+SSL listener is not created if those keys are missing or fail to load: the " +
            "server logs an error and carries on without it."
        ]
    },

    "listener.whitelist": {
        title: "IP white list",
        text: [
            "Which remote addresses this listener accepts MQTT connections from.",
            "A comma-separated list of IPv4 addresses, each with an optional prefix length: " +
            "10.1.1.1/24 matches the whole 10.1.1.0 network, 10.1.2.123/32 matches one address, " +
            "and 10.1.1.242 without a prefix means the same as /32. Spaces around entries are " +
            "ignored.",
            "Empty means any address may connect. A non-empty list admits only an address that " +
            "one of its entries matches, and refuses the rest before the connection is set up. " +
            "The check applies to new connections only: one already open is served to the end.",
            "Behind a load balancer or a proxy, every connection appears to come from the " +
            "balancer's address, so this list is about the balancer rather than the clients. " +
            "Set the listener's PROXY protocol to v1 or v2 and the clients behind the proxy " +
            "are checked instead."
        ],
        suggested: "empty, unless the port is reachable from networks that should not connect"
    },

    "listener.proxy_protocol": {
        title: "PROXY protocol",
        text: [
            "Whether the proxy in front of this listener sends a PROXY protocol header before " +
            "every MQTT connection, and of which version.",
            "none reads no header: the connection starts with its own MQTT or TLS bytes. v1 reads " +
            "one ASCII line, v2 the binary header; a header of the other version is refused and " +
            "the connection is closed.",
            "A header is read before the TLS handshake, so the proxy's bytes never reach it. The " +
            "address it advertises becomes the connection's address: the session log, ACL " +
            "decisions by IP and statistics all see the client rather than the proxy.",
            "The server waits up to 3 seconds for the header to arrive. A client that sends " +
            "nothing in that time is disconnected.",
            "Turn it on only when a proxy actually sends a header. A listener with none reads " +
            "MQTT bytes as a header and refuses the first connection."
        ],
        suggested: "none, unless the port is behind a proxy that sends headers"
    },

    "listener.allow_anonymous": {
        title: "Allow anonymous",
        text: [
            "Whether clients that send no username may connect on this listener.",
            "Off (the default) refuses anonymous clients, which is also the global default. On " +
            "admits them on this port regardless of the global setting.",
            "A named client is unaffected: it is authenticated by an extension as usual. This only " +
            "decides the clients that present no name at all.",
            "The refusal is sent as an MQTT reason code (bad username or password), and the log " +
            "names the listener port."
        ],
        suggested: "off, unless this port should serve anonymous clients"
    },

    "listener.protocol_versions": {
        title: "Protocol versions",
        text: [
            "Which MQTT protocol versions this listener accepts.",
            "A comma-separated list of 3, 4 and 5 without repeats, for example 4,5. Empty accepts " +
            "every version, which is the default.",
            "A client whose CONNECT names a version not in the list is refused with the reason code " +
            "its own protocol understands (unacceptable protocol version for 3.x, unsupported " +
            "protocol version for 5), and the connection is closed after the CONNACK so the client " +
            "sees why.",
            "Cluster links connect over MQTT 5. Narrowing this on a listener that carries cluster " +
            "traffic to exclude 5 will cut the cluster off."
        ],
        suggested: "empty (every version), unless the port serves only known clients"
    },

    "listener.clientid_prefixes": {
        title: "Client ID prefixes",
        text: [
            "Which client id prefixes this listener admits.",
            "A comma-separated list of prefixes, for example dev-,test-. A client whose id starts " +
            "with none of them is refused with the identifier-rejected reason code. Empty places no " +
            "restriction on the client id, which is the default.",
            "The check applies to the id the client sends. A name the broker generates for an empty " +
            "id is not judged against it, and an empty id is handled by the zero-length option below.",
            "Prefixes must be non-empty and contain no spaces."
        ],
        suggested: "empty, unless the port should admit only a known family of devices"
    },

    "listener.allow_zero_length_clientid": {
        title: "Allow zero-length client ID",
        text: [
            "Whether this listener accepts a client that sends an empty client id.",
            "Off (the default) refuses an empty id, which is the behaviour before this option " +
            "existed. On accepts it with a clean session and generates a name for it, using the " +
            "auto ID prefix below.",
            "For MQTT 5 the generated name is returned in the CONNACK as an Assigned Client " +
            "Identifier, so the client knows what to use next time. An empty id with Clean Start=0 " +
            "is always refused: there is no session to resume without a name. For MQTT 3.1.1 the " +
            "generated name lives in the session only, as 3.1.1 has no CONNACK properties. MQTT 3.1 " +
            "requires a non-empty id and is always refused."
        ],
        suggested: "off (refuse), unless the port serves devices that cannot choose a name"
    },

    "listener.auto_id_prefix": {
        title: "Auto ID prefix",
        text: [
            "The prefix for the client id the broker generates when it accepts an empty one.",
            "The generated id is this prefix followed by 16 hexadecimal characters from a " +
            "cryptographically secure source. Empty uses the default prefix auto-.",
            "Only used when allow_zero_length_clientid is true. The prefix is a convenience for " +
            "recognising broker-assigned names in logs and the session list; it is not a security " +
            "boundary."
        ],
        suggested: "auto-"
    },

    "listener.max_connections": {
        title: "Max connections",
        text: [
            "How many clients this listener may have connected at once.",
            "A client refused at CONNECT while the listener is at the limit gets the server-busy",
            "reason code (MQTT 5) or server not available (3.1.1). Zero, or the field left empty,",
            "means no limit, which is the default. A takeover of an existing connection is not a",
            "new one and is never refused by this limit."
        ],
        suggested: "0 (no limit), unless the port should cap its clients"
    },

    "listener.max_qos": {
        title: "Max QoS",
        text: [
            "The highest QoS a client on this listener may publish at: 0, 1 or 2. A publish above " +
            "the ceiling is refused with QoS not supported (MQTT 5), just as the global " +
            "server_limits.max_qos does.",
            "Empty inherits the global server_limits.max_qos. Cluster links remain exempt from " +
            "the publish ceiling."
        ],
        range: "0 .. 2",
        suggested: "empty, unless this port has a tighter publish ceiling"
    },

    "listener.use_username_as_clientid": {
        title: "Use username as client ID",
        text: [
            "When a client connects with an empty client id, use the username it authenticated " +
            "as instead of a generated id, as server_limits.use_username_as_clientid does.",
            "\"true\" enables it for this listener, \"false\" disables it even when the global " +
            "setting is on, and empty inherits the global setting."
        ],
        suggested: "empty, unless this port should differ from the global setting"
    },

    "listener.max_topic_alias_broker": {
        title: "Max broker topic aliases",
        text: [
            "The most broker-created outbound topic aliases an MQTT 5 client may receive on this " +
            "listener. The effective cap is the smaller of this value and the client's CONNECT " +
            "TopicAliasMaximum.",
            "0 disables broker-created outbound aliases. Empty uses the Mosquitto default 10. " +
            "This is separate from the inbound server_limits.max_topic_alias announced in the " +
            "CONNACK."
        ],
        range: "0 .. 65535",
        suggested: "empty (default 10), or 0 to disable outbound aliases"
    },

    "listener.certfile": {
        title: "Certificate file",
        text: [
            "The PEM certificate this listener presents on its port, and the private key file that",
            "matches it (keyfile). Applies to MQTT+SSL and MQTT+WSS listeners only.",
            "Both files must be present together, or both absent: half a credential is a mistake",
            "that only surfaces at run time, when the port configured for one certificate answers",
            "with none.",
            "A listener that names neither uses the global ssl_keys certificate. A listener whose",
            "certificate fails to load does not open its port - the broker logs the problem and",
            "skips the listener rather than fall back to the global certificate."
        ],
        suggested: "a path under /etc/xmq/certs, with keyfile"
    },

    "listener.keyfile": {
        title: "Key file",
        text: [
            "The PEM private key that matches the listener's certificate file (certfile). Applies",
            "to MQTT+SSL and MQTT+WSS listeners only. Both files must be present together, or",
            "both absent."
        ],
        suggested: "a path under /etc/xmq/certs, with certfile"
    },

    "listener.cafile": {
        title: "CA file",
        text: [
            "The PEM CA certificate this listener uses to verify client certificates. Applies to",
            "MQTT+SSL and MQTT+WSS listeners only.",
            "Left unset, the listener inherits the global ssl_keys CA. The CA is needed only when",
            "clients present certificates; verify_depth controls whether they are asked for."
        ],
        suggested: "a path under /etc/xmq/certs"
    },

    "listener.crlfile": {
        title: "CRL file",
        text: [
            "The PEM certificate revocation list this listener consults when verifying a client",
            "certificate. Applies to MQTT+SSL and MQTT+WSS listeners only.",
            "Left unset, the listener inherits the global ssl_keys CRL. A CRL whose next update",
            "has passed is refused with a named reason at CONNECT; clearing the field stops the",
            "check at the next restart."
        ],
        suggested: "a path under /etc/xmq/certs"
    },

    "listener.verify_depth": {
        title: "Verify depth",
        text: [
            "How deep the certificate chain is verified when a client presents one. Applies to",
            "MQTT+SSL and MQTT+WSS listeners only.",
            "Zero means clients are not asked for a certificate: the listener proves the server's",
            "identity and no more. Above zero, the broker asks for a certificate and verifies it",
            "when supplied. Left unset, the listener inherits the global ssl_keys verify_depth."
        ],
        suggested: "0, unless the port must verify client certificates"
    },

    "listener.ocsp_responder_url": {
        title: "Listener OCSP stapling responder",
        text: [
            "The responder URL this listener staples its own certificate status from. Applies to",
            "MQTT+SSL and MQTT+WSS listeners only.",
            "Left unset or empty, the listener inherits the global ssl_keys ocsp_responder_url; a",
            "value given here replaces it on this port alone. An empty explicit value turns",
            "stapling off for this listener. The certificate file must carry its issuer chain (or",
            "the issuer must be in the CA file) for the request to be built."
        ],
        suggested: "empty to inherit the global setting"
    },

    "listener.ocsp_url": {
        title: "Listener client certificate OCSP check",
        text: [
            "The responder URL this listener asks about a connecting client certificate at MQTT",
            "CONNECT. Applies to MQTT+SSL and MQTT+WSS listeners only.",
            "Left unset or empty, the listener inherits the global ssl_keys ocsp_url; a value given",
            "here replaces it on this port alone. A revoked, unknown or undeterminable status",
            "refuses the connection, and an unreachable responder refuses it too - there is no",
            "fail-open mode. Needs a client CA and positive verify depth."
        ],
        suggested: "empty to inherit the global setting"
    },

    "listener.crl_url": {
        title: "Listener automatic CRL fetch",
        text: [
            "Where this listener fetches a certificate revocation list from - a URL or a file path.",
            "Applies to MQTT+SSL and MQTT+WSS listeners only. Left unset or empty, the listener",
            "inherits the global ssl_keys crl_url; a value given here replaces it on this port",
            "alone. The list is fetched on the refresh timer and added to the check beside the",
            "configured CRL file; a missing or expired fetched list refuses the CONNECT. Needs a",
            "client CA and positive verify depth."
        ],
        suggested: "empty to inherit the global setting"
    },

    "listener.use_identity_as_username": {
        title: "PSK identity is username",
        text: [
            "Whether the identity a client proves with a pre-shared key becomes its username.",
            "Off, which is the default, a PSK connection is only an encrypted channel: the client " +
            "authenticates with a username and password exactly as it would over a certificate.",
            "On, the key is the credential. The handshake already proved the client holds the key " +
            "the file names for that identity, so no password is asked for and no authenticator " +
            "is consulted; topic permissions apply to the identity's name. A client that sends a " +
            "different username is admitted as the identity, not as what it sent.",
            "A certificate client on the same listener is unaffected and authenticates normally: " +
            "the setting says where a username may come from, not that every client must bring a key."
        ],
        suggested: "off, unless clients hold keys and nothing else"
    },

    "bridge.receive_maximum": {
        title: "Receive maximum",
        text: [
            "How many unacknowledged publishes this bridge accepts from the remote broker at once.",
            "Zero leaves the client's default, which the remote caps at its own inflight limit " +
            "anyway. A lower value bounds how much a slow link can push into this node before the " +
            "remote has to wait for acknowledgements."
        ],
        suggested: "0, unless the link is slow and memory is tight"
    },

    "bridge.session_expiry_interval": {
        title: "Session expiry",
        text: [
            "How long, in seconds, this bridge's session on the remote broker outlives a dropped " +
            "link.",
            "Told to the remote rather than left to its default, so a bridge that is down for a " +
            "while resumes where it stopped instead of finding its queue discarded. Zero sends " +
            "nothing, which is what every earlier release did."
        ],
        suggested: "0, unless messages must survive a long outage"
    },

    "bridge.tls_use_os_certs": {
        title: "Use OS certificates",
        text: [
            "Verify the remote broker against this machine's own trust store instead of the CA " +
            "file or the certificates imported for that peer.",
            "Useful where the remote's certificate comes from a public authority and there is no " +
            "bundle here to keep up to date. Off, the current rule applies: the configured CA, or " +
            "the peer certificates imported on the SSL Keys page."
        ],
        suggested: "off, unless the remote uses a public certificate authority"
    },

    "bridge.addresses": {
        title: "Other addresses",
        text: [
            "Further addresses of the same remote broker, in the same host:port form as the main " +
            "one, separated by commas.",
            "The bridge tries the main address and then these in order, moving to the next one " +
            "after a failed attempt and staying on the address that worked. That is how a remote " +
            "with several interfaces, or a set of endpoints behind a name that does not rotate, " +
            "stays reachable without an external load balancer.",
            "Each line of the failover is logged with both addresses, so a link that spends its " +
            "life on the second address says so."
        ],
        suggested: "empty, unless the remote is reachable at more than one address"
    },

    "bridge.restart_timeout": {
        title: "Restart timeout",
        text: [
            "How long, in seconds, the bridge waits before trying an unreachable remote broker " +
            "again.",
            "Zero keeps the built-in schedule: half a second at first, doubling after each failure " +
            "up to thirty seconds, and back to half a second after a connection succeeds. A " +
            "positive value fixes the wait instead, for a remote whose downtime is known: there is " +
            "no point retrying forty times in the first half minute, nor waiting half a minute " +
            "when the remote takes three seconds to come back."
        ],
        suggested: "0, unless the remote's restart takes a known time"
    },

    "bridge.protocol_version": {
        title: "Protocol version",
        text: [
            "The MQTT version this bridge's CONNECT speaks: 5 (the default), 4 for MQTT 3.1.1, or " +
            "3 for MQTT 3.1.",
            "A remote broker too old to speak MQTT 5 needs this; everything else is unchanged. The " +
            "MQTT 5 options of the bridge - receive maximum, session expiry, maximum packet size, " +
            "and the origin-node mark that stops echoed messages - are not sent on an older " +
            "version, because there is nowhere to put them. Only one end of a bridge is XMQ in the " +
            "usual migration case, so this is what lets the other end be an older broker."
        ],
        suggested: "5, unless the remote only speaks an older version"
    },

    "bridge.keepalive": {
        title: "Keep alive",
        text: [
            "The keep alive of the bridge's own connection, in seconds. Zero uses the client's " +
            "sixty.",
            "A shorter value notices a dead link sooner and costs a PINGREQ per interval; a longer " +
            "one is cheaper on a link that carries little traffic. The remote treats a bridge that " +
            "sends nothing within one and a half intervals as gone, and drops its session."
        ],
        suggested: "0, unless the link is idle for long stretches"
    },

    "bridge.max_packet_size": {
        title: "Max packet size",
        text: [
            "The largest MQTT packet, in bytes, this bridge accepts from the remote broker.",
            "Announced to the remote as the MQTT 5 Maximum Packet Size, so the remote does not " +
            "build a packet bigger than the link can carry and drop the connection over it. Zero " +
            "sends nothing and leaves the remote to its own limit. Ignored on protocol version 4 " +
            "or 3, which have no way to carry the value."
        ],
        suggested: "0, unless the remote sends large payloads over a constrained link"
    },

    "bridge.notification_topic": {
        title: "Notification topic",
        text: [
            "Topic the bridge publishes its connection state to, in the Mosquitto 2.1 form: a " +
            "retained '1' when connected, a retained '0' when the link dropped.",
            "The state is announced under " +
            "$SYS/broker/connection/<client id>/state always, and on this topic as well when " +
            "set - the topic never gates the announcement, only where the operator's copy goes. " +
            "Empty, the default, means no operator topic; the $SYS state topic is written " +
            "either way."
        ],
        suggested: "empty unless an operator or a monitoring tool subscribes to it"
    },

    "bridge.bridge_insecure": {
        title: "Insecure TLS",
        text: [
            "Skip checking the remote certificate's host name against the bridge's host. The " +
            "certificate chain is still verified as the bridge's verify depth asks; only the name " +
            "match is disabled, which is Mosquitto's bridge_insecure.",
            "Off, the default, a certificate issued for another host name is refused. Host name " +
            "verification is now enabled by default for TLS bridges, so an existing bridge to a " +
            "certificate for another name needs this option turned on. Turning it on lets any " +
            "trusted certificate answer in the remote's place, so use it only for testing or with " +
            "a certificate check some other layer provides."
        ],
        suggested: "off, except for testing"
    },

    "bridge.bridge_alpn": {
        title: "ALPN protocol",
        text: [
            "Application-layer protocol offered in the bridge's TLS handshake, in Mosquitto's " +
            "bridge_alpn form: one protocol name, trimmed and at most 254 bytes, sent as a single " +
            "entry. A longer value is refused when the bridge configuration is loaded.",
            "Useful where the remote TLS port serves more than one protocol and needs to know " +
            "which one this connection speaks. Empty offers no ALPN extension."
        ],
        suggested: "empty unless the remote requires a particular protocol name"
    },

    "bridge.bridge_require_ocsp": {
        title: "Require OCSP stapling",
        text: [
            "Ask the remote for a stapled OCSP response and refuse the connection unless the " +
            "response is present, correctly signed, current and says the peer certificate itself " +
            "is good. A response that omits the peer certificate or covers another certificate " +
            "is refused.",
            "A missing, expired, invalid, revoked or unknown status fails the handshake, so a " +
            "certificate that has been revoked cannot be used to impersonate the remote even when " +
            "its signature still verifies."
        ],
        suggested: "off, unless the remote broker staples OCSP responses"
    },

    "bridge.bridge_max_topic_alias": {
        title: "Max topic aliases",
        text: [
            "How many topic aliases this bridge accepts from the remote broker when speaking MQTT " +
            "5: 0 disables incoming aliases, 10 is the default and 65535 is the maximum.",
            "Sent as the CONNECT TopicAliasMaximum property, so the remote knows the limit before " +
            "it publishes. Ignored on protocol version 4 or 3, which cannot carry topic aliases."
        ],
        suggested: "10, or 0 to disable incoming topic aliases"
    },

    "bridge.bridge_outgoing_retain": {
        title: "Outgoing retain",
        text: [
            "Keep the retain bit on messages forwarded to the remote broker. Off, every outgoing " +
            "message crosses as an ordinary one, whatever retain flag it had on this server.",
            "Mosquitto's bridge_outgoing_retain exists for remotes that do not support retained " +
            "messages - commonly MQTT 3.1.1 brokers, which cannot say so themselves. It defaults to " +
            "on."
        ],
        suggested: "on, unless the remote does not support retained messages"
    },

    "bridge.bridge_tcp_keepalive": {
        title: "TCP keepalive",
        text: [
            "TCP keepalive idle and probe interval, in seconds, set on the bridge's connected " +
            "socket (SO_KEEPALIVE with TCP_KEEPIDLE or macOS TCP_KEEPALIVE and TCP_KEEPINTVL; " +
            "Winsock SIO_KEEPALIVE_VALS on Windows). Zero disables it; negative values are refused.",
            "Lets a long MQTT keepalive coexist with faster detection of a dropped link, or a " +
            "remote that bills for PINGREQ messages. It does not replace the MQTT keepalive."
        ],
        suggested: "0, unless the link is idle and the remote charges for PINGREQ"
    },

    "bridge.bridge_tcp_user_timeout": {
        title: "TCP user timeout",
        text: [
            "Maximum time, in milliseconds, that data written on the bridge's TCP connection may " +
            "remain unacknowledged before TCP gives up on the connection (TCP_USER_TIMEOUT on " +
            "Linux). Zero or empty leaves the system default.",
            "One way to notice a silently dropped link sooner than the kernel's default retry " +
            "schedule allows. It combines with TCP keepalive and can change how keepalive behaves."
        ],
        suggested: "empty or 0; a value such as 30000 detects a dead link faster"
    },

    "bridge.mode": {
        title: "Bridge mode",
        text: [
            "Which way messages travel over this bridge.",
            "\"out\" forwards messages published on this server to the remote one. \"in\" subscribes " +
            "to the remote server and republishes what it sends here. \"inout\" does both.",
            "A topic can narrow this further: a topic with its own direction is carried only that " +
            "way, whatever the bridge mode says."
        ],
        suggested: "out, unless the remote server also has messages this one needs"
    },

    "bridge.client_id": {
        title: "Client ID",
        text: [
            "MQTT client identifier this bridge connects with.",
            "It must stay the same across reconnects: with a non-clean session, the remote broker " +
            "keys the bridge's stored subscriptions and queued messages by this id, and a changing " +
            "id leaves orphaned sessions behind on the remote.",
            "Left empty, XMQ derives one from the two node names."
        ],
        suggested: "leave empty unless the remote requires a particular id"
    },

    "bridge.clean_session": {
        title: "Clean session",
        text: [
            "Whether the bridge asks the remote broker to forget its session on disconnect.",
            "Off is what a bridge normally wants: the remote keeps the subscriptions and queues " +
            "messages while the link is down, so a brief outage doesn't lose them. On means the " +
            "session starts empty each time, and anything published while disconnected is gone."
        ],
        suggested: "off"
    },

    "bridge.encrypted": {
        title: "Encrypted bridge connection",
        text: [
            "Connects to the remote broker over TLS, using the key files named below.",
            "Unlike the server's own SSL Keys page, these are paths to files already on the XMQ " +
            "host, not uploads: /etc/xmq/certs on Linux, C:/ProgramData/xmq/certs on Windows. The " +
            "remote broker must be listening on its TLS port."
        ]
    },

    "bridge.topic_pattern": {
        title: "Topic pattern",
        text: [
            "MQTT topic filter selecting the messages this entry carries, such as sensors/# or " +
            "site/+/status.",
            "Topics keep the name they were published with: there is no rewriting between the two " +
            "servers.",
            "A bridge with no topics carries nothing, so at least one entry is needed."
        ],
        suggested: "the narrowest filter that covers what the remote needs"
    },

    "bridge.node_name": {
        title: "Node name",
        text: [
            "The name this bridge is known by on the Bridges page.",
            "It is only a label for the eye: the connection itself is made to the host and port " +
            "below, and the remote broker never sees this name."
        ]
    },

    "bridge.host": {
        title: "Host",
        text: [
            "Address of the remote broker this bridge connects to: a host name or an IP address.",
            "The remote broker must be listening on its MQTT port, or on its TLS port when the " +
            "bridge is encrypted."
        ]
    },

    "bridge.port": {
        title: "Port",
        text: [
            "Port on the remote broker this bridge connects to.",
            "The usual values are 1883 for plain MQTT and 8883 for MQTT+SSL; a non-TLS bridge " +
            "against a TLS port simply fails to connect."
        ],
        suggested: "1883"
    },

    "bridge.username": {
        title: "Username",
        text: [
            "MQTT username the bridge authenticates with on the remote broker.",
            "It is used only when the remote broker requires authentication; a remote that " +
            "accepts anonymous clients ignores it."
        ]
    },

    "bridge.password": {
        title: "Password",
        text: [
            "Password the bridge authenticates with on the remote broker.",
            "The server never sends a stored password back, so the field shows a placeholder for " +
            "a saved one: leave it as it is to keep the stored password, or type a new one to " +
            "replace it."
        ]
    },

    "bridge.enabled": {
        title: "Enabled",
        text: [
            "Whether this bridge connects and carries messages.",
            "Turning a bridge off keeps its settings and topics; it only stops the connection. " +
            "Turn it back on to resume without re-entering anything."
        ],
        suggested: "on"
    },

    "bridge.local_prefix": {
        title: "Local topic prefix",
        text: [
            "Prefix prepended to the topics this server sends over the bridge, and the one " +
            "stripped from what it receives back.",
            "It lets two servers with overlapping topic names share one bridge: the remote sees " +
            "the prefixed form, and this server matches its own topics when the message arrives."
        ]
    },

    "bridge.remote_prefix": {
        title: "Remote topic prefix",
        text: [
            "Prefix the remote broker's topics carry on the remote side.",
            "Like the local prefix it is for separating two brokers that would otherwise use the " +
            "same topic names; it is stripped from incoming messages before they are published " +
            "here."
        ]
    },

    "bridge.cafile": {
        title: "CA certificate file",
        text: [
            "Path to the CA certificate that signs the remote broker's certificate, used when " +
            "the bridge is encrypted.",
            "It is a path on the XMQ host, not an upload: /etc/xmq/certs on Linux, " +
            "C:/ProgramData/xmq/certs on Windows."
        ]
    },

    "bridge.certfile": {
        title: "Certificate file",
        text: [
            "Path to the certificate this bridge presents to the remote broker, used when the " +
            "bridge is encrypted and the remote asks for one.",
            "It is a path on the XMQ host, not an upload."
        ]
    },

    "bridge.keyfile": {
        title: "Key file",
        text: [
            "Path to the private key matching the certificate above, used when the bridge is " +
            "encrypted.",
            "It is a path on the XMQ host, not an upload."
        ]
    },

    "bridge.verify_depth": {
        title: "Verify depth",
        text: [
            "How many CA certificates deep the chain may go when the remote broker is verified.",
            "0 verifies only the remote's own certificate against the CA file; each added level " +
            "admits one more intermediate certificate in the chain."
        ],
        suggested: "0"
    },

    "bridge.topic_direction": {
        title: "Topic direction",
        text: [
            "Which way the messages this topic carries travel over the bridge.",
            "\"out\" sends them to the remote broker, \"in\" receives them from it, \"inout\" does " +
            "both. It narrows the bridge's own mode: a topic with its own direction is carried " +
            "only that way, whatever the bridge mode says."
        ],
        suggested: "out, unless the remote server also has messages this one needs"
    },

    "bridge.topic_qos": {
        title: "Topic QoS",
        text: [
            "Delivery quality this topic's messages are carried with over the bridge: 0 at most " +
            "once, 1 at least once, 2 exactly once.",
            "A message is never delivered with a higher quality than the sender published it " +
            "with, so setting a higher value here cannot make delivery more reliable than it was."
        ],
        suggested: "0"
    },

    "logging.log_to": {
        title: "Log to file",
        text: [
            "Path of the server log file, on the machine running XMQ.",
            "The default log directory is /var/log/xmq on Linux and C:/ProgramData/xmq/logs on " +
            "Windows. The server must be able to write there: on a packaged install that means a " +
            "directory owned by the account XMQ runs as.",
            "Rotating the file is left to the system's own log rotation."
        ],
        suggested: "xmq_server.log in the platform's log directory"
    },

    "logging.min_log_level": {
        title: "Minimum log level",
        text: [
            "A ceiling on how verbose any subject can be, not a floor.",
            "Each subject below has its own level, and the server clips it to this one. With this " +
            "set to INFO, a subject asking for DEBUG still logs at INFO, so this single setting " +
            "turns the whole log down without touching the individual subjects.",
            "Levels run PANIC, ERROR, WARNING, NOTICE, INFO, DEBUG, from quietest to most verbose."
        ],
        suggested: "INFO in production, DEBUG while investigating"
    },

    "logging.publish": {
        title: "Publish and Ack logging",
        text: [
            "These two subjects produce a log line per message, not per client.",
            "At the message rates XMQ is built for, DEBUG here can generate far more log volume " +
            "than the rest of the server put together, and the writing itself costs throughput. " +
            "Worth turning up only while chasing a specific problem."
        ],
        suggested: "ERROR, raised temporarily when investigating"
    },

    "server_limits.send_threads": {
        title: "Message send threads",
        text: [
            "Threads delivering messages to subscribers.",
            "All the thread groups share the host's physical cores, so count the send threads, the " +
            "receive threads, the delivery threads, the persistence threads, and the per-listener " +
            "threads together, not one group at a time.",
            "Use auto to run four, which is what the load-test campaign of 2026-10-17 settled on. " +
            "Sending is not where a Point-To-Point over TLS at a hundred thousand connections " +
            "spends its time, and more than four did not show up in the measurements."
        ],
        range: "1 .. 256, or auto",
        suggested: "auto",
        min: 1,
        max: 256,
        allowAuto: true,
        warning: (value) => value > 8
                            ? "Check the host: this is a lot of threads for one machine to share."
                            : null
    },

    "server_limits.receive_threads": {
        title: "Message receive threads",
        text: [
            "Threads reading messages published by clients. When the broker has no persistent store, " +
            "no bridge and no cluster node, they also match and deliver what they read.",
            "All the thread groups share the host's physical cores, so count them together rather " +
            "than one group at a time.",
            "Use auto to run one receive thread per logical CPU core. TLS decryption happens on the " +
            "receive path: encrypted connections may use all of those threads, while unencrypted " +
            "connections are spread over only the first half. Six threads took the TLS median from " +
            "549us to 273us on the test instance, and eight was the best TLS receive count on the " +
            "eight-core bench; plain TCP ran best with four."
        ],
        range: "1 .. 256, or auto",
        suggested: "auto",
        min: 1,
        max: 256,
        allowAuto: true,
        warning: (value) => value > 8
                            ? "Check the host: this is a lot of threads for one machine to share."
                            : null
    },

    "server_limits.delivery_threads": {
        title: "Message delivery threads",
        text: [
            "Threads delivering queued messages to subscribers.",
            "The delivery pool is separate from the send and receive pools, and all of them share " +
            "the host's physical cores.",
            "Use auto to run four. Two was chosen when the send and receive counts were three and " +
            "four; at four and six the delivery stage became the one holding a Fan-Out back, and " +
            "four workers recovered it."
        ],
        range: "1 .. 256, or auto",
        suggested: "auto",
        min: 1,
        max: 256,
        allowAuto: true,
        warning: (value) => value > 8
                            ? "Check the host: all thread groups share the physical cores."
                            : null
    },

    "server_limits.max_topic_alias": {
        title: "Max topic alias",
        text: [
            "Highest topic alias an MQTT 5 client may use on a connection.",
            "Aliases let a client send a long topic name once and refer to it by number afterwards. " +
            "The server holds the alias table per connection, so a large value costs memory on " +
            "every connection."
        ],
        range: "1 .. 65534",
        suggested: "128",
        min: 1,
        max: 65534
    },

    "server_limits.max_packet_size": {
        title: "Max packet size",
        text: [
            "Largest MQTT packet the server accepts, in bytes. Clients are told this limit when " +
            "they connect, and a larger packet is rejected.",
            "This bounds what a single client can make the server buffer, so it is a memory " +
            "safeguard as much as a protocol setting."
        ],
        range: "1024 .. 268435456 (256 MB)",
        suggested: "268435456 (256 MB)",
        min: 1024,
        max: 268435456
    },

    "server_limits.message_size_limit": {
        title: "Max message size",
        text: [
            "Largest PUBLISH payload a client may send, in bytes. Zero means no limit.",
            "A larger publication is not forwarded, retained or stored. MQTT 5 QoS 1 and QoS 2 " +
            "publishers receive PUBACK or PUBREC with Implementation specific error (0x83); " +
            "MQTT 3 clients complete the acknowledgement flow without a reason code, and QoS 0 " +
            "publishers are simply not forwarded. The session stays open.",
            "This is a payload limit, separate from Max packet size, which bounds the whole MQTT " +
            "packet. Cluster links and bridges are exempt, as they are for the other client " +
            "publish policies."
        ],
        range: "0 .. 268435455",
        suggested: "0",
        min: 0,
        max: 268435455
    },

    "server_limits.memory_limit": {
        title: "Memory limit",
        text: [
            "Broker-wide ceiling on the payload and topic bytes held in session queues. When a " +
            "publication would take the total over the limit, it is dropped and counted in " +
            "$SYS/broker/messages/publish/dropped. Zero means no limit.",
            "This bounds broker-managed message bytes in session queues, not process RSS and not " +
            "the retained message store: TLS buffers, connections and persistence hold memory too. " +
            "The per-session bounds still apply, so a slow consumer is caught by its own session " +
            "limit as well.",
            "This is the bound that keeps many slow consumers, or one large retained set fanned " +
            "out to many sessions, from growing the broker until the host's OOM killer acts."
        ],
        range: "0 .. 1073741824",
        suggested: "1048576",
        min: 0,
        max: 1073741824
    },

    "server_limits.max_keepalive": {
        title: "Max keep alive",
        text: [
            "Longest MQTT keep alive, in seconds, the broker accepts from an MQTT 5 client. A client " +
            "asking for more is told the enforced value in the Server Keep Alive CONNACK property. " +
            "Zero means no limit.",
            "The server drops a session that sends nothing within 1.5x the effective keep alive, so " +
            "the ceiling is what bounds how long an idle client may hold its connection. MQTT " +
            "3.1/3.1.1 keep alives are never shortened."
        ],
        range: "0 .. 65535",
        suggested: "0",
        min: 0,
        max: 65535
    },

    "server_limits.sys_interval": {
        title: "$SYS refresh interval",
        text: [
            "How often the $SYS topics are republished, in seconds. The same scan samples the " +
            "broker process's own CPU and memory, so the interval is also how often the dashboard " +
            "and Prometheus see a new process cost.",
            "One second is what the broker always did before the setting existed."
        ],
        range: "1 .. 3600",
        suggested: "1",
        min: 1,
        max: 3600
    },

    "server_limits.bind_interface": {
        title: "Listen interface",
        text: [
            "The network interface whose address listeners bind to, by the name the operating " +
            "system knows it by (eth0, ens3). A listener with its own bind_ip keeps that address; " +
            "one left empty or at 0.0.0.0 is bound to this interface instead.",
            "An interface with no IPv4 address stops the broker at start and is named in the " +
            "message, rather than binding the wildcard the setting was meant to narrow. Not " +
            "supported on Windows: use a listener's bind_ip there."
        ],
        suggested: "empty, unless the host has several interfaces"
    },

    "server_limits.set_tcp_nodelay": {
        title: "TCP_NODELAY on connections",
        text: [
            "Whether accepted connections turn off Nagle's algorithm. On, which is the default, " +
            "small messages leave immediately - what a broker's latency is measured by. Off " +
            "batches them, which can help a saturated high-latency link and costs a small delay " +
            "on each message.",
            "Applies to connections accepted after the change; open sockets keep the option they " +
            "were accepted with."
        ],
        suggested: "on"
    },

    "queue_limits.max_size": {
        title: "Max queue size",
        text: [
            "Most messages held for one client session, behind the in-flight window, before " +
            "further messages are dropped. The newest is dropped: what is already queued has " +
            "waited longest.",
            "This is a per-session bound, so the worst case is this many messages times the number " +
            "of sessions. With persistence enabled the queued messages are in Redis; without it " +
            "they are in server memory.",
            "Unbounded, this is what killed a two-node Windows cluster: 3000 subscriptions took " +
            "each broker to 16 GB of virtual memory and stopped them."
        ],
        range: "2 .. 10000000",
        suggested: "16384",
        min: 2,
        max: 10000000
    },

    "server_limits.allow_duplicate_messages": {
        title: "Allow duplicate messages",
        text: [
            "Whether a retransmitted QoS 1 or QoS 2 publication is delivered to subscribers again.",
            "On, which is the default and what every release before 1.2.2 did, a client that did " +
            "not see its acknowledgement sends the message again and subscribers receive it twice.",
            "Off, the retransmission is acknowledged as usual but not passed on: the publisher stops " +
            "retrying, and the other subscribers see the message once."
        ],
        suggested: "on"
    },

    "server_limits.duplicate_action": {
        title: "Refused duplicate log action",
        text: [
            "What the broker does with a refused duplicate publish when allow_duplicate_messages " +
            "is off: one info line per refusal, or silence. The refusal itself - acknowledge the " +
            "packet, drop the delivery - happens either way, and the broker's duplicate counter " +
            "increments either way.",
            "Silence is for a client stuck on retry that would bury the log; the refusal and the " +
            "counter are the record, not the line."
        ],
        suggested: "log"
    },

    "server_limits.publish_rate_limit": {
        title: "Per-client publish rate limit",
        text: [
            "How many publishes one client session may send in a second. The limit is a token " +
            "bucket: the bucket holds as many tokens as the rate, so a client may burst to the " +
            "rate and is then held to it. Node-local, per client session; cluster links and bridge " +
            "sessions are exempt, as they are for every other client publish policy.",
            "Zero, which is the default, disables the limit. Every refused publish increments the " +
            "broker's rate-limited counter and shows in $SYS/broker/messages/publish/rate_limited."
        ],
        suggested: "0"
    },

    "server_limits.publish_rate_action": {
        title: "Rate-limit refusal action",
        text: [
            "What the broker does when the per-client rate limit trips. 'log' refuses the publish " +
            "(the acknowledgement carries the 'quota exceeded' reason on MQTT 5; MQTT 3 has no " +
            "reason code and gets the plain acknowledgement) and writes one info line per " +
            "refusal; 'silent' does the same refusal without the line; 'disconnect' closes the " +
            "connection and the session instead, with the 'quota exceeded' reason on MQTT 5 and " +
            "the last will published as for any dropped link.",
            "The refusal always increments the broker's rate-limited counter, whatever the action."
        ],
        suggested: "log"
    },

    "server_limits.allow_duplicate_clientids": {
        title: "Allow duplicate client ids",
        text: [
            "Whether a second connection carrying a client id that is already connected takes its " +
            "session over.",
            "On, which is the default and what every release before 1.2.2 did, the newer connection " +
            "wins and the older one is disconnected without an error - the operator learns about the " +
            "clash, if at all, from a client that stopped receiving.",
            "Off, the second connection is refused with 'identifier rejected' and the running session " +
            "keeps its connection, so the clash shows up in the log instead.",
            "A client whose connection dropped and comes back on the same id is reconnecting, not " +
            "duplicating, and is admitted either way. Cluster links are exempt."
        ],
        suggested: "on"
    },

    "server_limits.global_max_clients": {
        title: "Max client sessions",
        text: [
            "Most client sessions the broker holds across the whole process: a session counts " +
            "whether its connection is live or the session is detached and kept - clean start " +
            "false, or MQTT 5 with a session expiry interval that has not run out.",
            "A new CONNECT beyond this many sessions is refused with 'server busy' (MQTT 5) or " +
            "'server not available' (MQTT 3.1.1), and the refusal is logged with the client id, " +
            "the limit and the current count.",
            "Zero, the default, means no limit, which is what every release before 1.2.2 did.",
            "Bridge sessions and cluster links are exempt: a broker that refused its own node " +
            "links would partition rather than merely stay full. A reconnect to a session that " +
            "already counts, and a takeover, are not new sessions and are never refused."
        ],
        range: "0 .. 2147483647, 0 for unlimited",
        suggested: "0",
        min: 0,
        max: 2147483647
    },

    "server_limits.global_max_connections": {
        title: "Max connected clients",
        text: [
            "Most currently connected clients the broker carries across the whole process. A " +
            "connection beyond this many is refused with 'server busy' (MQTT 5) or 'server not " +
            "available' (MQTT 3.1.1), and the refusal is logged with the client id, the limit " +
            "and the current count.",
            "Zero, the default, means no limit, which is what every release before 1.2.2 did.",
            "Bridge sessions and cluster links are exempt. A client reconnecting on an id that " +
            "still has a live connection takes that connection over rather than adding to the " +
            "count, so it is not refused."
        ],
        range: "0 .. 2147483647, 0 for unlimited",
        suggested: "0",
        min: 0,
        max: 2147483647
    },

    "server_limits.persistent_client_expiration": {
        title: "Persistent session expiration (seconds)",
        text: [
            "Broker-wide default lifetime for a detached persistent session: how long it waits " +
            "for its client to come back before the broker removes it, with its subscriptions " +
            "and its queued messages.",
            "A client that states its own Session Expiry Interval keeps that value, even a zero " +
            "that discards the session at once. This default applies only to the sessions that " +
            "ask for nothing, which covers every MQTT 3.1.1 persistent session.",
            "Zero, the default, keeps the session until the broker stops, which is what every " +
            "release before 1.2.2 did."
        ],
        range: "0 .. 4294967295, 0 to keep forever",
        suggested: "0",
        min: 0,
        max: 4294967295
    },

    "server_limits.upgrade_outgoing_qos": {
        title: "Upgrade outgoing QoS",
        text: [
            "Send at the QoS the subscriber was granted even when the publisher used a lower one.",
            "This is on by default because it is what XMQ has always done. Turning it off caps " +
            "the outgoing QoS at the publisher's: a QoS 0 publication then reaches a QoS 1 " +
            "subscriber at QoS 0, with no acknowledgement."
        ],
        range: "true or false",
        suggested: "true"
    },

    "server_limits.max_qos": {
        title: "Max publish QoS",
        text: [
            "A hard ceiling on the QoS a client may publish at. A publication above it is refused " +
            "with the MQTT 5 reason code QoS not supported (0x94) and reaches no subscriber.",
            "Two, the default, imposes no ceiling. Cluster links are exempt: their state traffic " +
            "is QoS 1 and must keep flowing even when clients are capped at zero."
        ],
        range: "0 .. 2",
        suggested: "2",
        min: 0,
        max: 2
    },

    "server_limits.queue_qos0_messages": {
        title: "Queue QoS 0 messages",
        text: [
            "Hold QoS 0 publications for a disconnected session with a durable subscription, and " +
            "hand them over when its client returns.",
            "On by default, as XMQ has always done. Turning it off drops them at publication: " +
            "a publisher at QoS 0 was never promised delivery to an absent client."
        ],
        range: "true or false",
        suggested: "true"
    },

    "server_limits.check_retain_source": {
        title: "Check the source of retained messages",
        text: [
            "Before a retained message is sent to a new subscriber, check that the client that " +
            "published it may still publish to that topic.",
            "Off by default. Turning it on hides messages whose source has lost the permission " +
            "since publication; restoring the permission brings them back, because the message " +
            "itself is not cleared."
        ],
        range: "true or false",
        suggested: "false"
    },

    "server_limits.retain_expiry_interval": {
        title: "Retain expiry interval (seconds)",
        text: [
            "How long a retained message stays valid, counted from the moment it is published.",
            "An expired message is no longer sent to subscribers, and its place in the retained " +
            "count is freed. Zero, the default, keeps a retained message until it is replaced " +
            "or cleared by an empty publication."
        ],
        range: "0 .. 2147483647, 0 to keep forever",
        suggested: "0",
        min: 0,
        max: 2147483647
    },

    "server_limits.use_username_as_clientid": {
        title: "Use user name as client id",
        text: [
            "When a client connects with an empty client id, use the user name it authenticated " +
            "as instead of a generated one.",
            "Off by default, which generates a name with the listener's auto-id prefix. The " +
            "listener must still allow zero-length ids and the client must still request a clean " +
            "session; the CONNACK reports the assigned name in both cases."
        ],
        range: "true or false",
        suggested: "false"
    },

    "server_limits.retain_available": {
        title: "Allow retained messages",
        text: [
            "On by default: the server stores retained messages and says so in the CONNACK.",
            "Turning it off makes the CONNACK report RetainAvailable 0, and closes the session of " +
            "a client that publishes with the retain bit set anyway. A Will with Will Retain set " +
            "is refused at CONNECT with Retain not supported (MQTT 5). Retained messages already " +
            "stored are still delivered to subscribers; the switch governs what clients may ask " +
            "the server to keep. Bridge and cluster links are exempt."
        ],
        range: "true or false",
        suggested: "true"
    },

    "queue_limits.max_inflight_messages": {
        title: "Max inflight messages",
        text: [
            "How many QoS 1 and QoS 2 messages may be awaiting acknowledgement on a session at once.",
            "Higher values keep the link busy while acknowledgements are in flight, which matters " +
            "on slow or distant connections. Lower values bound how much a slow consumer can make " +
            "the server hold."
        ],
        range: "1 .. 65535",
        suggested: "128",
        min: 1,
        max: 65535
    },

    "queue_limits.max_inflight_bytes": {
        title: "Max inflight bytes",
        text: [
            "Payload and topic bytes of QoS 1 and QoS 2 messages allowed in flight on a session " +
            "at once. Zero means no limit.",
            "The byte twin of max_inflight_messages: a count alone lets a window of 128 messages " +
            "hold megabytes when the payloads are large. A single message larger than the limit " +
            "is still sent on its own; further messages wait in the queue until acknowledgements " +
            "free room, and max_size and max_bytes still bound the whole session."
        ],
        range: "0 .. 1073741824",
        suggested: "0",
        min: 0,
        max: 1073741824
    },

    "queue_limits.max_bytes": {
        title: "Max queued bytes",
        text: [
            "Bytes of payload and topic held for one client session before further messages are " +
            "dropped. Zero means no limit.",
            "The message count says nothing about the memory when payloads are large: a thousand " +
            "256 KB messages is a quarter of a gigabyte. This is the bound that catches that, and " +
            "it is the one to set on a node that carries sessions of its own."
        ],
        range: "0 .. 1073741824",
        suggested: "1048576",
        min: 0,
        max: 1073741824
    },


    "logging.format": {
        title: "Log format",
        text: [
            "Text is the historical format: a date, a priority, the node, the subject and the " +
            "message, as one readable line.",
            "JSON writes one object per line with timestamp, level, node, optional subject, the " +
            "component for startup and service records, and the message. It is what Loki, Elastic, " +
            "OTel and a log shipper expect, and what makes a subject or a node filterable without " +
            "regexes.",
            "A format change takes effect at the next start: the engine that writes the lines is " +
            "built while the server starts."
        ],
        suggested: "text, unless the logs are collected by a log platform"
    },

    "prometheus.enabled": {
        title: "Prometheus endpoint",
        text: [
            "Answers GET /metrics with the broker's counters, queue depths, and the host's and " +
            "process's CPU and memory, in the Prometheus text format.",
            "It is a listener of its own rather than a path on the configuration interface: a " +
            "scrape carries no credentials, and the scraper often cannot reach the interface.",
            "Off by default. It is also off, whatever this says, while MQTT is stopped: the " +
            "endpoint stays up and reports xmq_up 0, which is what makes a failed start visible."
        ]
    },

    "prometheus.bind_ip": {
        title: "Bind address",
        text: [
            "The address the Prometheus endpoint accepts scrapes on. 0.0.0.0 means every address.",
            "The endpoint has no authentication and no TLS. Bind it to a private address, or put " +
            "the same network policy in front of it as the rest of your metrics."
        ],
        suggested: "0.0.0.0 behind a private network, otherwise the address the scraper uses"
    },

    "prometheus.port": {
        title: "Port",
        text: [
            "The TCP port the endpoint listens on. It must not be one of the MQTT, MQTT+SSL or " +
            "web interface ports.",
            "9184 is the default and is not otherwise used by XMQ."
        ],
        range: "1025 .. 65535",
        suggested: "9184",
        min: 1025,
        max: 65535
    },

    "prometheus.username": {
        title: "Username",
        text: [
            "Username for HTTP Basic authentication on the Prometheus endpoint. Leave it empty " +
            "to leave the endpoint open, as it is by default.",
            "A username requires a password; the two are set and cleared together. Scrapes then " +
            "carry an Authorization header, which Prometheus configures under basic_auth."
        ]
    },

    "prometheus.password": {
        title: "Password",
        text: [
            "Password for HTTP Basic authentication. It is stored as a one-way verifier, not as " +
            "text, and is never sent back to this page: the field shows a mask once one is set. " +
            "Leave the mask unchanged to keep it, or clear the username to remove authentication.",
            "At least 8 characters. Basic authentication sends the password with every scrape, so " +
            "use this together with a private network, or put TLS in front of the endpoint."
        ],
        range: "8 characters or more",
        suggested: "a generated secret, shared only with the scraper"
    },

    "otlp.enabled": {
        title: "OpenTelemetry export",
        text: [
            "Pushes the broker's counters to an OpenTelemetry collector over OTLP/HTTP, and the " +
            "broker's log lines as they are written.",
            "It is off by default, and also off, whatever this says, while the endpoint or " +
            "interval is missing: a setting that works until the process ends is not a setting.",
            "The Prometheus listener stays as it is: it is the pull side, this is the push side, " +
            "and the two carry the same counters."
        ]
    },

    "otlp.endpoint": {
        title: "Endpoint",
        text: [
            "The collector's OTLP/HTTP address, for example http://collector.example:4318. " +
            "http:// sends the push, including any Basic credentials, in the clear; https:// " +
            "encrypts it.",
            "The exporter appends the /v1/metrics and /v1/logs paths to the endpoint, so a " +
            "collector that serves OTLP/HTTP on a path of its own is reached by naming that path."
        ],
        suggested: "http://collector.example:4318 on a private network"
    },

    "otlp.interval_seconds": {
        title: "Interval",
        text: [
            "Seconds between two metric pushes. The first push comes one interval after the " +
            "exporter starts, not immediately.",
            "The log side is not on this interval: log lines are flushed on their own, within " +
            "five seconds of being written, whatever this says."
        ],
        range: "5 .. 86400",
        suggested: "60",
        min: 5,
        max: 86400
    },

    "otlp.username": {
        title: "Username",
        text: [
            "Username for HTTP Basic authentication on the collector. Leave it empty to leave the " +
            "endpoint open, as it is by default.",
            "A username requires a password; a password on its own is refused, because it would " +
            "authenticate nobody. It cannot contain a colon or whitespace."
        ]
    },

    "otlp.password": {
        title: "Password",
        text: [
            "Password for HTTP Basic authentication. It is kept as text, because the collector " +
            "needs it with every push; the field shows a mask once one is set, and the mask " +
            "means unchanged - leave it as it is to keep the password, or clear the username to " +
            "remove the password.",
            "Basic authentication sends the password with every push, so use https:// or a " +
            "private network."
        ],
        suggested: "a generated secret, shared only with the collector"
    },

    "otlp.logs_enabled": {
        title: "Send log lines",
        text: [
            "Pushes the broker's log lines to the collector as OTLP log records, at most 4096 of " +
            "them queued, the oldest dropped first when the queue is full.",
            "Each line carries its severity as an OTLP severity number and its text as the body; " +
            "the node and the log file are resource attributes, so a collector can tell where a " +
            "line came from."
        ]
    },

    "otlp.log_min_priority": {
        title: "Minimum priority",
        text: [
            "Log lines at or above this priority are sent; the quieter ones stay on disk only.",
            "The priority is the syslog severity the line was written with, so a line set to " +
            "ERROR is sent while the minimum is WARNING."
        ],
        suggested: "info"
    },

    "otlp.ca_file": {
        title: "CA file",
        text: [
            "PEM file with the certificate authorities the collector's https:// certificate is " +
            "checked against. Leave it empty to use the system trust store.",
            "It is only read when the endpoint is https://; an http:// endpoint ignores it."
        ],
        suggested: "empty for a collector signed by a well-known authority"
    },

    "alerts.enabled": {
        title: "Alert rules",
        text: [
            "Evaluates the threshold rules on this node every 5 seconds against the same figures " +
            "the metrics history records and the Prometheus endpoint answers with.",
            "A rule that breaches its condition for its duration fires: the Dashboard shows it " +
            "in Active alerts, the Prometheus endpoint reports xmq_alert_state, xmq_alert_value " +
            "and xmq_alert_since_seconds, and the log gets a [Alerts] warning. Clearing writes " +
            "one info line.",
            "Off by default. Rules are local to this node and stored in its row in the " +
            "configuration database (xmq_node.alerts_json); the configuration file never carries " +
            "them, and a node without a configuration database refuses the save. Enabled with no " +
            "rules is accepted and watches nothing."
        ]
    },

    "alerts.rules.name": {
        title: "Rule name",
        text: [
            "A name unique among this node's rules. It appears in the [Alerts] log events, on " +
            "the Dashboard's Active alerts and as the rule label of the Prometheus alert gauges.",
            "Renaming a rule starts a new alert: the state of the old name is gone, and a " +
            "firing rule under the new name fires again."
        ],
        suggested: "a short name naming the figure, e.g. cpu-high"
    },

    "alerts.rules.metric": {
        title: "Metric",
        text: [
            "The figure the rule watches. Broker counters - clients, publishes, queue depths - " +
            "are absent while MQTT is stopped: a rule on them stays quiet then, and one that was " +
            "firing clears.",
            "Publish rates are measured per second between two samples, so they need one " +
            "5-second check interval to appear after the node starts. CPU and memory figures " +
            "are read on the host and are always present. Host CPU is the whole machine " +
            "(cpu_percent_total); XMQ server process CPU is this broker's own share only " +
            "(cpu_percent_process), so a build or other program on the host will not raise it."
        ]
    },

    "alerts.rules.condition": {
        title: "Condition",
        text: [
            "above fires when the figure is greater than the threshold; below fires when it is " +
            "less. The comparison is strict: a figure equal to the threshold has not breached it.",
            "A rule clears as soon as the comparison stops holding for one sample, or when its " +
            "figure is no longer measured."
        ]
    },

    "alerts.rules.threshold": {
        title: "Threshold",
        text: [
            "The value the figure is compared with, in the figure's own unit: a count for the " +
            "counts, publishes per second for the rates, a percent for the CPU figures, bytes " +
            "for the memory figures.",
            "Memory thresholds are in bytes: 2 GiB is 2147483648. The CPU of the XMQ process is " +
            "percent of one core and may exceed 100 on a multi-core machine."
        ]
    },

    "alerts.rules.duration_seconds": {
        title: "Duration",
        text: [
            "Seconds the breach must hold before the rule fires. A condition that drops back " +
            "before the duration passes raises nothing, and a later breach starts the duration " +
            "over.",
            "The rule is checked every 5 seconds and the duration must be at least that check " +
            "interval: 5 seconds fires on the next check after the first breach, and a shorter " +
            "value is refused."
        ],
        range: "5 or more, seconds",
        suggested: "5 for the fastest alert, 300 for a sustained breach"
    },

    "audit.enabled": {
        title: "Audit log",
        text: [
            "Appends administrative and security-relevant actions to the audit file, one JSON " +
            "object per line: sign-ins and failures, account and permission changes, listener and " +
            "configuration changes, server start/stop, extension and bridge changes, and cluster " +
            "operations.",
            "On by default. When enabled and the file cannot be written, the administrated action " +
            "is refused before it changes the configuration rather than applied without a record."
        ]
    },

    "audit.path": {
        title: "Audit file",
        text: [
            "Path of the active audit log file. A bare file name is placed in the broker's logs " +
            "directory beside the server log; an empty value uses audit.log there.",
            "Relative paths with a directory part are resolved against the process working " +
            "directory. The file is created if missing and is written with owner-only permissions " +
            "on Unix.",
            "On the first write after the local day changes, the active file is rotated to a file " +
            "whose name has a timestamp appended (audit.log.YYYYMMDD.HHMM)."
        ],
        suggested: "audit.log in the broker's logs directory"
    },

    "audit.keep_days": {
        title: "Keep days",
        text: [
            "Number of daily rotated audit files to keep. Zero keeps every rotated file.",
            "A positive number removes the oldest rotated files once more than this many exist; " +
            "only files whose names look like this log's own timestamped archives are removed."
        ],
        range: "0 or more",
        suggested: "30 or 365 according to your retention policy, or 0 to keep all",
        min: 0
    },

    "persistence.max_queued_writes": {
        title: "Max queued writes",
        text: [
            "How many messages may be delivered while their persistence records are still being written.",
            "At 0 every message waits for its own record to become durable before it is sent. " +
            "That is the safest setting, and the slowest: a single Redis connection answers about " +
            "38,000 unpipelined writes per second, against about 600,000 pipelined.",
            "Above 0, record writes pipeline instead, and a record whose message is acknowledged " +
            "within a millisecond is never written at all. The value is also how many messages " +
            "could be lost if the server were killed outright - on top of what storage itself loses " +
            "when its host goes down, which the database's persistence settings decide.",
            "When the window is full, the publisher's connection is not read until storage catches " +
            "up: the publisher slows down, nobody else does."
        ],
        range: "0 .. 100000",
        suggested: "1000 (the default): at 60,000 messages a second that is under 20 ms of traffic",
        min: 0,
        max: 100000,
        warning: (value) => value > 1000
                            ? "A crash could lose up to this many messages."
                            : null
    },

    "ingress_policy.schema_json": {
        title: "Policy JSON Schema",
        text: [
            "A JSON Schema Draft 2020-12 document that the payload of every publish matching " +
            "the topic filter must validate against. The payload is read as UTF-8 JSON: a " +
            "payload that is not valid JSON fails validation. The broker compiles the schema " +
            "when the policy is saved and refuses a policy whose schema does not compile.",
            "A failed validation triggers the policy action: reject (default, MQTT 5 " +
            "'Payload format invalid' reason), redirect to the redirect topic, drop the " +
            "publish, or disconnect the publisher.",
            "Common keywords: type (object, array, string, number, integer, boolean, null), " +
            "required (array of mandatory property names), properties (schema per property), " +
            "additionalProperties (false refuses unknown properties), items (array elements), " +
            "minimum/maximum, minLength/maxLength/pattern, enum/const, anyOf/oneOf/allOf/not."
        ],
        example: `{
  "type": "object",
  "required": ["temp", "unit"],
  "properties": {
    "temp": { "type": "number", "minimum": -100, "maximum": 200 },
    "unit": { "type": "string", "enum": ["C", "F", "K"] }
  },
  "additionalProperties": false
}`,
        link: {label: "Ingress Policies manual: writing a JSON Schema", path: "/xmq_doc_ingress_policies"}
    },

    "ingress_policy.user_properties": {
        title: "User properties on redirect",
        text: [
            "Extra MQTT 5 user properties added to the message a redirect policy republishes " +
            "to its redirect topic. Subscribers on MQTT 3 receive the payload without them.",
            "Write one property per line as key=value, for example source=edge and " +
            "reason=invalid. The value may be empty or contain '=', the name before the first " +
            "'=' must not be empty. Blank lines are ignored.",
            "The properties are only used when the policy action is redirect; the broker " +
            "refuses them for reject, drop and disconnect."
        ],
        suggested: "one key=value per line; leave empty for no extra properties",
        link: {label: "Ingress Policies manual", path: "/xmq_doc_ingress_policies"}
    },

    "sparkplug.enabled": {
        title: "Sparkplug Aware broker",
        text: [
            "When enabled, the broker behaves as a Sparkplug 3.0 Aware broker for the configured " +
            "namespace: NBIRTH and DBIRTH messages are stored and republished retained under " +
            "$sparkplug/certificates/<namespace>/<group_id>/<NBIRTH|DBIRTH>/<edge_node_id>[/<device_id>] " +
            "so late-joining applications can retrieve the birth certificate.",
            "The original birth message is still delivered normally; the certificate copy is an " +
            "internal publication and never re-enters validation, transformations or this rule. " +
            "Regular Sparkplug traffic works with the option off."
        ]
    },

    "sparkplug.namespace": {
        title: "Sparkplug namespace",
        text: [
            "The first topic level of the Sparkplug namespace, spBv1.0 by default. It must be a " +
            "single MQTT topic level: no '/', '+', '#' or whitespace."
        ],
        suggested: "spBv1.0"
    },

    "sparkplug.validate_payloads": {
        title: "Validate SparkplugB payloads",
        text: [
            "When enabled, SparkplugB payloads on Sparkplug topics in the namespace are decoded " +
            "as protobuf Payload/Metric messages and checked: a datatype and a matching value " +
            "are required for every metric (unless is_null is set), and NBIRTH/NDEATH must " +
            "contain a numeric bdSeq metric.",
            "An invalid payload increments $SYS/broker/sparkplug/invalid_payloads (Prometheus " +
            "xmq_broker_sparkplug_invalid_payloads_total) and is handled by Invalid payload " +
            "action. Decoding depends on no external protobuf library."
        ]
    },

    "sparkplug.invalid_action": {
        title: "Invalid SparkplugB payload action",
        text: [
            "log (the default) counts and logs the invalid payload and delivers it unchanged.",
            "reject refuses the publish with the MQTT 5 Payload format invalid reason.",
            "drop acknowledges the publish and delivers nothing."
        ]
    },

    "sparkplug.publish_json": {
        title: "Publish SparkplugB JSON",
        text: [
            "When enabled, each valid SparkplugB message is also published by the broker as a " +
            "JSON object to $sparkplug/json/<original-topic>, containing topic, timestamp, seq " +
            "and the decoded metrics with name, alias, timestamp, datatype, is_null and value.",
            "The internal publication does not re-enter client validation or transformations."
        ]
    },

    "sparkplug.fanout_metrics": {
        title: "SparkplugB metric fan-out",
        text: [
            "When enabled, each named scalar metric of a valid SparkplugB message is published " +
            "to $sparkplug/metrics/<group>/<edge>[/<device>]/<metric> with its value as text " +
            "(numbers, true/false, strings; bytes as hex). Internal publications do not loop."
        ]
    },

    "sparkplug.rewrite_ndeath_timestamp": {
        title: "Rewrite NDEATH timestamp",
        text: [
            "When enabled, the broker replaces the top-level protobuf field 1 (timestamp, " +
            "milliseconds since the Unix epoch) of NDEATH payloads with the UTC delivery time, " +
            "leaving every other protobuf field untouched. A malformed payload is left unchanged.",
            "Requires the Sparkplug Aware broker to be enabled. This does not decode or validate " +
            "SparkplugB payloads."
        ]
    },

    "mqtt_addons.expired_enabled": {
        title: "Publish $expired events",
        text: [
            "When enabled, a queued message removed after its Message Expiry Interval elapsed is " +
            "republished non-retained on $expired/<original-topic> with the original payload and " +
            "hmq-exp-* user properties naming the client, topic, QoS and origin.",
            "The analytical event is a broker publication: it never re-enters client validation " +
            "or the analytical topics themselves."
        ],
        link: {label: "MQTT Add-ons manual", path: "/xmq_doc_mqtt_addons"}
    },

    "mqtt_addons.dropped_enabled": {
        title: "Publish $dropped events",
        text: [
            "When enabled, a message the broker drops instead of delivering (session or shared " +
            "subscription queue full, QoS 0 memory exceeded, packet too large, policy prevented, " +
            "internal error) is republished on $dropped/<original-topic> with hmq-drop-reason, " +
            "hmq-drop-origin, hmq-drop-client, hmq-drop-topic and hmq-drop-qos user properties."
        ]
    },

    "mqtt_addons.dead_enabled": {
        title: "Publish $dead events",
        text: [
            "When enabled, a publication that matches no local or cluster subscriber is " +
            "republished on $dead/<original-topic> with hmq-dead-origin, hmq-dead-client, " +
            "hmq-dead-topic and hmq-dead-qos user properties. Lifecycle events with no " +
            "subscriber are reported with origin broker."
        ]
    },

    "mqtt_addons.client_lifecycle_enabled": {
        title: "Publish client lifecycle events",
        text: [
            "When enabled, CONNECT and disconnect events are published at QoS 1 (non-retained) " +
            "as JSON on $client-events/<group>/<identifier-type>/<identifier-value>: eventType, " +
            "timestamp, sourceIp, clientId, clientIdBrokerAssigned, listenerPort, tlsConnection, " +
            "mqttVersion, username and CONNECT userProperties; disconnect events add " +
            "disconnectInitiator, disconnectReasonCode and timeElapsedSinceConnect.",
            "Clients with no matching named group receive the reserved 'remaining' group when it " +
            "is enabled; every client receives 'all' when that is enabled."
        ]
    },

    "mqtt_addons.lifecycle_identifier": {
        title: "Lifecycle identifier",
        text: [
            "Which client identity the reserved groups all and remaining use in their topic: " +
            "client-id (default) or username. Named groups choose their own identifier type.",
            "Percent characters, '+', '#' and '/' in the value are encoded as %25, %2B, %23 and %2F."
        ],
        suggested: "client-id"
    },

    "mqtt_addons.client_groups": {
        title: "Lifecycle client groups",
        text: [
            "One group per line: name=client-id|username:pattern[,pattern...]. Patterns are " +
            "regular expressions matched against the whole client id or username.",
            "Reserved names all and remaining are refused, as are group names containing " +
            "whitespace, '=', '/', '+' or '#'."
        ],
        suggested: "devices=client-id:dev-.*,edge-.*"
    },

    "mqtt_addons.lifecycle_all_enabled": {
        title: "Publish lifecycle group 'all'",
        text: [
            "Whether every client gets a lifecycle event under the 'all' group. Defaults to on " +
            "when no client groups are configured and off when groups are."
        ]
    },

    "mqtt_addons.lifecycle_remaining_enabled": {
        title: "Publish lifecycle group 'remaining'",
        text: [
            "Whether clients matching no named group get an event under the 'remaining' group. " +
            "Defaults to on when client groups are configured and off otherwise."
        ]
    },

    "mqtt_addons.declared_shared_subscriptions": {
        title: "Declared shared subscriptions",
        text: [
            "One broker-declared shared subscription per line: $share/<group>/<filter> " +
            "[qos=0|1|2] [expiry=<seconds>] [max_messages=<n>]. Messages are matched and queued " +
            "before any member subscribes; the first real member receives the queued messages " +
            "and later messages follow the normal shared-subscription round robin.",
            "Queued messages are persisted and restored at restart while the declaration stays " +
            "configured; queue overflow publishes a $dropped event."
        ],
        suggested: "$share/workers/jobs/# qos=1 max_messages=1000"
    },

    "transformation_policy.script": {
        title: "Transformation script",
        text: [
            "JavaScript (ES5.1 with partial ES2015 extensions, no classes/arrow functions/let/" +
            "const/Promise/Map/Set) evaluated by the embedded sandboxed Duktape engine. The script " +
            "is the body of a function with parameters payload and topic; it must return the new " +
            "payload string. Both parameters and the return value are strings.",
            "Use JSON.parse(payload) to read JSON and JSON.stringify(obj) to produce the result. " +
            "There is no filesystem, network, process, print or timer; Duktape is not exposed. " +
            "Each call is limited in memory and wall-clock time (100 ms); a failure or timeout " +
            "refuses the publish with the Implementation specific error reason.",
            "Matching policies run in creation order; a later policy receives the previous " +
            "policy's output. The broker compiles the script when the policy is saved and refuses " +
            "a syntax error without storing the policy."
        ],
        example: "var obj = JSON.parse(payload);\nobj.processed = true;\nobj.topic = topic;\nreturn JSON.stringify(obj);"
    }
};

/**
 * Returns the help entry for a parameter, or null when the parameter has no help defined.
 * @param {String} helpKey    Parameter key, "<section>.<field>"
 * @return {Object|null} the help entry
 */
export function parameterHelp(helpKey)
{
    if (!helpKey)
    {
        return null;
    }
    return ParameterHelp.hasOwnProperty(helpKey) ? ParameterHelp[helpKey] : null;
}

export default ParameterHelp;
