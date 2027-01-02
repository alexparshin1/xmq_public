import React from "react";
import {errorWindow} from "../components/MessageWindow";
import DataTable from "../components/DataTable";
import ControlAPI from "../ControlAPI";
import HelpButton from "../components/HelpButton";
import {isValidWhitelist} from "../ipWhitelist";
import "./InputScreen.css";
import PageTitle from "../components/PageTitle";

/**
 * The protocol versions a listener accepts: empty means every version, otherwise a comma-separated
 * subset of 3, 4 and 5 without repeats. The same rule the server's ListenerManager enforces.
 */
function isValidProtocolVersions(text) {
    if (!text) {
        return true;
    }
    const seen = {};
    for (const token of text.split(",")) {
        if (token !== "3" && token !== "4" && token !== "5") {
            return false;
        }
        if (seen[token]) {
            return false;
        }
        seen[token] = true;
    }
    return true;
}

/**
 * The client id prefixes a listener admits: empty means any id, otherwise non-empty prefixes without
 * spaces. Spaces around an entry are ignored, as in the IP white list.
 */
function isValidClientIdPrefixes(text) {
    if (!text) {
        return true;
    }
    for (let token of text.split(",")) {
        token = token.trim();
        if (!token || /\s/.test(token)) {
            return false;
        }
    }
    return true;
}

/**
 * Listeners screen.
 * The fields match the Listener type in xmq.wsdl, that is the "connections.listener"
 * section of the server configuration.
 */
export default class ListenersScreen extends React.Component {

    state = {
        headers: [
            {
                // Carried through the editor so that "modify" can name the listener it changes:
                // the server matches on the id, and rejects a change that doesn't carry one.
                headerName: "Id", field: "id", hide: true,
                context: {hide: true, inputType: 'hidden'}
            },
            {
                headerName: "Name", field: "name", width: 250, cellClass: "ViewCellLeftAligned",
                context: {helpKey: "listener.name"}
            },
            {
                // The address a listener serves, in the terms the operator chooses: a TCP port or
                // a local Unix-domain socket. Derived from the address the row carries - a path
                // means Local socket, a port means TCP - and it is the dialog's own trigger:
                // "TCP" shows the port field below, "Local socket" the socket path field. Hidden in
                // the table, whose Port and Socket path columns say the same thing.
                headerName: "Socket domain", field: "socket_domain", width: 130,
                cellClass: "ViewCellLeftAligned", hide: true,
                context: {inputType: 'select', options: ["TCP", "Local socket"],
                          default: "TCP", helpKey: "listener.transport"}
            },
            {
                // The listener schema field socket_domain is the IP address family. The editor's
                // transient socket_domain above is its TCP/Local-socket selector, so the real
                // value is held under address_family while editing and written back on save.
                headerName: "Address family", field: "address_family", width: 130,
                cellClass: "ViewCellLeftAligned",
                context: {inputType: 'select', options: ["", "ipv4", "ipv6"],
                          helpKey: "listener.socket_domain"}
            },
            {
                // The editor shows either the port or the socket path, never both: the Socket
                // domain select above decides which one is on screen, and its own value triggers
                // it - "TCP" shows the port, "Local socket" the path.
                headerName: "Port", field: "port", type: 'numericColumn', width: 100,
                context: {inputType: 'integer', helpKey: "listener.port",
                          visibleWhen: {field: "socket_domain", value: "TCP"}}
            },
            {
                headerName: "Socket path", field: "path", width: 220,
                cellClass: "ViewCellLeftAligned",
                context: {helpKey: "listener.path",
                          visibleWhen: {field: "socket_domain", value: "Local socket"}}
            },
            {
                headerName: "Protocol", field: "protocol", width: 150, cellClass: "ViewCellLeftAligned",
                context: {inputType: 'select', options: ["MQTT", "MQTT+SSL", "MQTT+WS", "MQTT+WSS"],
                          helpKey: "listener.protocol"}
            },
            {
                headerName: "Bind IP address", field: "bind_ip", width: 180,
                cellClass: "ViewCellLeftAligned",
                context: {helpKey: "listener.bind_ip"}
            },
            {
                headerName: "IP white list", field: "whitelist", width: 260,
                cellClass: "ViewCellLeftAligned",
                context: {inputType: 'text', helpKey: "listener.whitelist"}
            },
            {
                headerName: "Proxy protocol", field: "proxy_protocol", width: 150,
                cellClass: "ViewCellLeftAligned",
                context: {inputType: 'select', options: ["none", "v1", "v2"],
                          helpKey: "listener.proxy_protocol"}
            },
            {
                headerName: "Allow anonymous", field: "allow_anonymous", width: 150,
                cellClass: "ViewCellLeftAligned",
                context: {inputType: 'checkbox', helpKey: "listener.allow_anonymous"}
            },
            {
                headerName: "Protocol versions", field: "protocol_versions", width: 150,
                cellClass: "ViewCellLeftAligned",
                context: {inputType: 'text', helpKey: "listener.protocol_versions"}
            },
            {
                headerName: "Client ID prefixes", field: "clientid_prefixes", width: 180,
                cellClass: "ViewCellLeftAligned",
                context: {inputType: 'text', helpKey: "listener.clientid_prefixes"}
            },
            {
                headerName: "Allow zero-length client ID", field: "allow_zero_length_clientid", width: 190,
                cellClass: "ViewCellLeftAligned",
                context: {inputType: 'checkbox', helpKey: "listener.allow_zero_length_clientid"}
            },
            {
                headerName: "Auto ID prefix", field: "auto_id_prefix", width: 140,
                cellClass: "ViewCellLeftAligned",
                context: {inputType: 'text', helpKey: "listener.auto_id_prefix"}
            },
            {
                headerName: "PSK identity is username", field: "use_identity_as_username", width: 190,
                cellClass: "ViewCellLeftAligned",
                context: {inputType: 'checkbox', helpKey: "listener.use_identity_as_username"}
            },
            {
                headerName: "Max connections", field: "max_connections", type: 'numericColumn', width: 150,
                context: {inputType: 'integer', required: false, helpKey: "listener.max_connections"}
            },
            {
                headerName: "Max QoS", field: "max_qos", type: 'numericColumn', width: 110,
                context: {inputType: 'integer', required: false, helpKey: "listener.max_qos"}
            },
            {
                headerName: "Use username as client ID", field: "use_username_as_clientid", width: 190,
                cellClass: "ViewCellLeftAligned",
                context: {inputType: 'select', options: ["", "true", "false"],
                          helpKey: "listener.use_username_as_clientid"}
            },
            {
                headerName: "Max broker topic aliases", field: "max_topic_alias_broker", type: 'numericColumn',
                width: 170,
                context: {inputType: 'integer', required: false, helpKey: "listener.max_topic_alias_broker"}
            },
            {
                headerName: "Certificate file", field: "certfile", width: 200,
                cellClass: "ViewCellLeftAligned",
                context: {inputType: 'text', helpKey: "listener.certfile"}
            },
            {
                headerName: "Key file", field: "keyfile", width: 200,
                cellClass: "ViewCellLeftAligned",
                context: {inputType: 'text', helpKey: "listener.keyfile"}
            },
            {
                headerName: "CA file", field: "cafile", width: 200,
                cellClass: "ViewCellLeftAligned",
                context: {inputType: 'text', helpKey: "listener.cafile"}
            },
            {
                headerName: "CRL file", field: "crlfile", width: 200,
                cellClass: "ViewCellLeftAligned",
                context: {inputType: 'text', helpKey: "listener.crlfile"}
            },
            {
                headerName: "Verify depth", field: "verify_depth", type: 'numericColumn', width: 130,
                context: {inputType: 'integer', required: false, helpKey: "listener.verify_depth"}
            },
            {
                headerName: "OCSP stapling responder", field: "ocsp_responder_url", width: 220,
                cellClass: "ViewCellLeftAligned",
                context: {inputType: 'text', required: false, helpKey: "listener.ocsp_responder_url"}
            },
            {
                headerName: "OCSP check URL", field: "ocsp_url", width: 220,
                cellClass: "ViewCellLeftAligned",
                context: {inputType: 'text', required: false, helpKey: "listener.ocsp_url"}
            },
            {
                headerName: "CRL fetch URL", field: "crl_url", width: 220,
                cellClass: "ViewCellLeftAligned",
                context: {inputType: 'text', required: false, helpKey: "listener.crl_url"}
            },
            {
                headerName: "Threads", field: "threads", type: 'numericColumn', width: 120,
                context: {inputType: 'integer', required: false, helpKey: "listener.threads"}
            },
            {
                headerName: "Enabled", field: "enable", width: 110, cellClass: "ViewCellLeftAligned",
                context: {inputType: 'checkbox', helpKey: "listener.enable"}
            }
        ],
        rows: [],
        dataVersion: 0
    };

    componentDidMount() {
        ControlAPI.asyncMakeAPICall("ListenerControl", {action: "list"})
            .then(data => {
                if (!data || !data.list) {
                    return;
                }
                // The editor's selects work in strings, while the server sends and expects
                // a boolean, so the flag is converted on the way in and on the way out. The
                // security booleans are three-state: an absent field is "inherit", which follows
                // the global setting, and is left out of the request again on the way out.
                this.setState({
                    rows: data.list.map(listener => ({
                        ...listener,
                        // What the editor opens on: the Socket domain a saved listener implies.
                        // A row that names a path is a local-socket listener, a row that names a
                        // port - and a new one that names nothing yet - is TCP. The domain is not
                        // stored; it is re-derived from whichever address the row carries.
                        socket_domain: listener.path ? "Local socket" : "TCP",
                        address_family: listener.socket_domain || "",
                        // The three checkboxes are real booleans: an absent or null value is off,
                        // which is also what the server does when the key is left out.
                        enable: listener.enable === true,
                        allow_anonymous: listener.allow_anonymous === true,
                        allow_zero_length_clientid: listener.allow_zero_length_clientid === true,
                        use_identity_as_username: listener.use_identity_as_username === true,
                        use_username_as_clientid: listener.use_username_as_clientid == null
                            ? "" : String(listener.use_username_as_clientid),
                        max_qos: listener.max_qos == null ? "" : listener.max_qos,
                        max_topic_alias_broker: listener.max_topic_alias_broker == null
                            ? "" : listener.max_topic_alias_broker,
                        protocol_versions: listener.protocol_versions || "",
                        clientid_prefixes: listener.clientid_prefixes || "",
                        auto_id_prefix: listener.auto_id_prefix || ""
                    }))
                });
            });
    }

    render() {
        return <div>
            <PageTitle>Listeners</PageTitle>

            <div className="inputScreenIntro">
                <p>
                    Each listener is a port the server accepts MQTT connections on, or a Unix-domain
                    socket path for a listener that serves the same host only. A disabled
                    listener keeps its settings but does not open its address.
                    <HelpButton helpKey="listener.protocol"/>
                </p>
                <p>
                    Changes apply immediately: the listener is reopened as soon as it is
                    saved. Thread counts
                    <HelpButton helpKey="listener.threads"/>
                    and bind addresses
                    <HelpButton helpKey="listener.bind_ip"/>
                    are explained by the buttons here, the IP white list
                    <HelpButton helpKey="listener.whitelist"/>
                    and the PROXY protocol
                    <HelpButton helpKey="listener.proxy_protocol"/>
                    by their own.
                </p>
                <p>
                    A listener can also carry its own TLS material: a <code>certfile</code> and
                    <code>keyfile</code> pair it presents on its port, a <code>cafile</code>,
                    a <code>crlfile</code> and a <code>verify_depth</code>.
                    <HelpButton helpKey="listener.certfile"/>
                    A listener that names none of these uses the global <code>ssl_keys</code> set,
                    which is the behaviour before per-listener TLS existed. A listener whose TLS
                    material fails to load does not open its port.
                </p>
                <p>
                    A listener can also carry its own security policy: whether anonymous clients
                    may connect
                    <HelpButton helpKey="listener.allow_anonymous"/>,
                    which MQTT versions it accepts
                    <HelpButton helpKey="listener.protocol_versions"/>,
                    which client id prefixes it admits
                    <HelpButton helpKey="listener.clientid_prefixes"/>,
                    whether it accepts an empty client id
                    <HelpButton helpKey="listener.allow_zero_length_clientid"/>
                    the prefix for a name it generates
                    <HelpButton helpKey="listener.auto_id_prefix"/>,
                    and whether a pre-shared key identity becomes the username
                    <HelpButton helpKey="listener.use_identity_as_username"/>.
                    The anonymous, zero-length client id, and PSK identity flags are checkboxes:
                    off means off, and a listener that never sets them refuses anonymous clients,
                    refuses an empty client id, and does not take a username from a key.
                </p>
            </div>

            <DataTable objectName="Listener" paging={false} headers={this.state.headers}
                       rows={this.state.rows}
                       onRowDataChange={this.onRowDataChange}
                       validate={this.validateListener}
                       height={280}
                       editorWidth={"450px"} editorHeight={"320px"}/>
        </div>;
    }

    /**
     * What the dialog's Ok button checks, before the dialog closes: a refusal keeps the dialog
     * open with the typed value in place. The address a listener serves is one of the two: TCP
     * needs a port, Local socket a path - and the other one's field is not on screen at all, the
     * two swapping with the domain. The same rule the server enforces (a listener names a port or
     * a path, never both and never neither), caught here so a mistake is corrected at the field
     * rather than bouncing off the server after the dialog closed.
     */
    validateListener = data => {
        const domain = data.socket_domain === "Local socket" ? "Local socket" : "TCP";
        if (domain === "TCP") {
            const port = Number(data.port);
            if (data.port === "" || data.port == null || !Number.isInteger(port)
                || port < 1 || port > 65535) {
                return "A TCP listener needs a port: a whole number from 1 to 65535, "
                    + "for example 1883. Or choose Local socket for a listener that serves a "
                    + "Unix-domain socket.";
            }
        }
        else {
            const path = String(data.path ?? "").trim();
            if (path === "") {
                return "A local-socket listener needs a socket path: the absolute path of the "
                    + "Unix-domain socket, for example /run/xmq/mqtt.sock.";
            }
            if (!path.startsWith("/")) {
                return "The socket path must be absolute, for example /run/xmq/mqtt.sock.";
            }
        }
        if (data.max_qos !== "" && data.max_qos != null && !Number.isNaN(data.max_qos)) {
            const maxQos = Number(data.max_qos);
            if (!Number.isInteger(maxQos) || maxQos < 0 || maxQos > 2) {
                return "Max QoS must be 0, 1, or 2, or left empty to inherit the server limit.";
            }
        }
        if (data.max_topic_alias_broker !== "" && data.max_topic_alias_broker != null
            && !Number.isNaN(data.max_topic_alias_broker)) {
            const maxAlias = Number(data.max_topic_alias_broker);
            if (!Number.isInteger(maxAlias) || maxAlias < 0 || maxAlias > 65535) {
                return "Max broker topic aliases must be between 0 and 65535, or left empty for the default 10.";
            }
        }
        return null;
    }

    onRowDataChange = (action, data) => {
        if ((action === "add" || action === "modify") && !isValidWhitelist(data.whitelist)) {
            errorWindow("The IP white list is not valid.\n\nEnter comma-separated IPv4 addresses, "
                + "each with an optional /prefix, for example: 10.1.1.1/24,10.1.2.123/32,10.1.1.242\n"
                + "Leave it empty to allow any IP address.");
            return;
        }
        if ((action === "add" || action === "modify") && !isValidProtocolVersions(data.protocol_versions)) {
            errorWindow("The protocol versions are not valid.\n\nEnter a comma-separated list of the MQTT "
                + "versions 3, 4 and 5, without repeats, for example: 4,5\n"
                + "Leave it empty to accept every version.");
            return;
        }
        if ((action === "add" || action === "modify") && !isValidClientIdPrefixes(data.clientid_prefixes)) {
            errorWindow("The client ID prefixes are not valid.\n\nEnter comma-separated prefixes without "
                + "spaces, for example: dev-,test-\nLeave it empty to accept any client ID.");
            return;
        }

        // The Socket domain the editor showed, and the one address that goes with it. TCP means a
        // port, Local socket means a path; the two are mutually exclusive, which is the same rule
        // the server enforces and the dialog's Ok has already checked.
        const domain = data.socket_domain === "Local socket" ? "Local socket" : "TCP";

        const listener = {
            ...data,
            // The address of the chosen domain, and nothing of the other one: the socket_domain
            // field is the editor's own and is left out of the request.
            ...(domain === "TCP" && data.port !== "" && data.port != null
                ? {port: parseInt(String(data.port).trim())} : {}),
            ...(domain === "Local socket" ? {path: String(data.path ?? "").trim()} : {}),
            // Threads, max connections, max QoS and max broker topic aliases are optional in the
            // listener API. Leave an empty field out of the request.
            ...(data.threads === "" || data.threads == null ? {} : {threads: parseInt(data.threads)}),
            ...(data.max_connections === "" || data.max_connections == null ? {} :
                {max_connections: parseInt(data.max_connections)}),
            ...(data.max_qos === "" || data.max_qos == null || Number.isNaN(Number(data.max_qos)) ? {} :
                {max_qos: parseInt(String(data.max_qos))}),
            ...(data.max_topic_alias_broker === "" || data.max_topic_alias_broker == null ||
                Number.isNaN(Number(data.max_topic_alias_broker))
                ? {} : {max_topic_alias_broker: parseInt(String(data.max_topic_alias_broker))}),
            // The four checkboxes are always sent as real booleans: an absent value means off,
            // which is also what the server does when the key is left out.
            enable: data.enable === true,
            allow_anonymous: data.allow_anonymous === true,
            allow_zero_length_clientid: data.allow_zero_length_clientid === true,
            use_identity_as_username: data.use_identity_as_username === true
        };
        // The editor's own transport selector, and the address of the other domain: neither is sent.
        delete listener.socket_domain;
        // The real listener socket_domain is the IP family held in address_family while editing.
        // An empty selection means inherit the default behaviour, so it is left out.
        delete listener.address_family;
        if (domain === "TCP" && data.address_family) {
            listener.socket_domain = data.address_family;
        }
        // use_username_as_clientid is tri-state: empty inherits the global setting, "true"/"false"
        // explicitly overrides it. It is a real JSON boolean when sent.
        delete listener.use_username_as_clientid;
        if (typeof data.use_username_as_clientid === "boolean") {
            listener.use_username_as_clientid = data.use_username_as_clientid;
        }
        else if (data.use_username_as_clientid === "true" || data.use_username_as_clientid === "false") {
            listener.use_username_as_clientid = data.use_username_as_clientid === "true";
        }
        if (domain === "TCP") {
            delete listener.path;
        }
        else {
            delete listener.port;
        }

        // An empty text field is left out, which is the inherit/default case for each: every version,
        // any client id, and the "auto-" prefix for a generated name.
        if (!data.protocol_versions) {
            delete listener.protocol_versions;
        }
        if (!data.clientid_prefixes) {
            delete listener.clientid_prefixes;
        }
        if (!data.auto_id_prefix) {
            delete listener.auto_id_prefix;
        }

        ControlAPI.asyncMakeAPICall("ListenerControl", {action: action, listener: listener})
            .then(result => {
                if (result === null) {
                    // XMQ server is offline
                    return;
                }
                const error = ControlAPI.apiError(result);
                if (error) {
                    errorWindow("Can't save the listener: " + error);
                    return;
                }
                this.componentDidMount();
                this.setState({dataVersion: this.state.dataVersion + 1});
            });
    }
}
