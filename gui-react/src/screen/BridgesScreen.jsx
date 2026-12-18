import React from "react";
import DataTable from "../components/DataTable";
import ControlAPI from "../ControlAPI";
import HelpButton from "../components/HelpButton";
import BasicScreen from "./BasicScreen";
import "./InputScreen.css";
import PageTitle from "../components/PageTitle";
import {errorWindow} from "../components/MessageWindow";
import PasswordInput from "../components/PasswordInput";

/**
 * Password placeholder. The server never sends a bridge password back, it sends this instead,
 * and accepts it on save to mean "keep the stored password".
 */
const MaskedPassword = "*****";

/**
 * An empty bridge, used when adding one.
 */
const NewBridge = {
    id: 0,
    node_name: "",
    enabled: true,
    host: "",
    port: 1883,
    username: "",
    password: "",
    client_id: "",
    local_prefix: "",
    remote_prefix: "",
    clean_session: false,
    encrypted: false,
    cafile: "",
    certfile: "",
    keyfile: "",
    verify_depth: 0,
    receive_maximum: 0,
    session_expiry_interval: 0,
    tls_use_os_certs: false,
    addresses: "",
    restart_timeout: 0,
    protocol_version: 5,
    keepalive: 0,
    max_packet_size: 0,
    notification_topic: "",
    bridge_insecure: false,
    bridge_alpn: "",
    bridge_require_ocsp: false,
    bridge_max_topic_alias: 10,
    bridge_outgoing_retain: true,
    bridge_tcp_keepalive: 0,
    bridge_tcp_user_timeout: 0,
    topics: []
};

/**
 * Bridges screen, as a master-detail page: the bridge list on top, and the settings and
 * topics of the selected bridge below. The fields match the Bridge and BridgeTopic types
 * in xmq.wsdl.
 */
export default class BridgesScreen extends BasicScreen {

    state = {
        bridgeHeaders: [
            {headerName: "Name", field: "node_name", cellClass: "ViewCellLeftAligned", width: 150},
            {headerName: "Host", field: "host_port", cellClass: "ViewCellLeftAligned", width: 200},
            {headerName: "Mode", field: "mode", cellClass: "ViewCellLeftAligned", width: 100},
            {headerName: "Topics", field: "topic_count", width: 100},
            {headerName: "Enabled", field: "enabled", cellClass: "ViewCellLeftAligned", width: 100}
        ],
        topicHeaders: [
            {
                headerName: "Id", field: "id", hide: true,
                context: {hide: true, inputType: 'hidden'}
            },
            {
                headerName: "Pattern", field: "pattern", cellClass: "ViewCellLeftAligned", width: 250,
                context: {helpKey: "bridge.topic_pattern"}
            },
            {
                headerName: "Direction", field: "direction", cellClass: "ViewCellLeftAligned", width: 150,
                context: {inputType: 'select', options: ["inout", "in", "out"],
                          helpKey: "bridge.topic_direction"}
            },
            {
                headerName: "QoS", field: "qos", width: 100,
                context: {inputType: 'integer', helpKey: "bridge.topic_qos"}
            }
        ],
        rows: [],
        // The row selected in the list, for the Edit button to work on.
        selectedRow: null,
        // The bridge being edited, in the page's own flat shape; null while the dialog is closed.
        selected: null,
        // Why the dialog refused the last Save, shown in the dialog so it can be corrected there.
        dialogError: "",
        dataVersion: 0
    };

    componentDidMount() {
        ControlAPI.asyncMakeAPICall("BridgeControl", {action: "list"})
            .then(data => {
                if (!data || !data.list) {
                    return;
                }
                // Cluster node connections are carried as bridges too. Clustering isn't part of
                // the interface, so those are left out rather than shown as something editable.
                const bridges = data.list
                                    .filter(bridge => bridge.mode !== "cluster")
                                    .map(bridge => ({
                                        ...bridge,
                                        topic_count: bridge.topics ? bridge.topics.length : 0
                                    }));
                this.setState({rows: bridges, selected: null});
            });
    }

    /**
     * Splits a bridge as the server sends it into the flat shape the detail form edits.
     * @param {Object} bridge    Bridge from BridgeControl
     * @return {Object} the bridge, with host_port and ssl_keys split into separate fields
     */
    toFormValues(bridge) {
        const hostPort = bridge.host_port ? bridge.host_port.split(":") : ["", "1883"];
        const sslKeys = bridge.ssl_keys ? bridge.ssl_keys : {};
        const topics = bridge.topics ? bridge.topics : [];
        return {
            id: bridge.id,
            node_name: bridge.node_name,
            enabled: bridge.enabled,
            host: hostPort[0],
            port: hostPort.length > 1 ? hostPort[1] : 1883,
            mode: bridge.mode ? bridge.mode : "out",
            username: bridge.username ? bridge.username : "",
            password: bridge.password ? bridge.password : "",
            client_id: bridge.client_id ? bridge.client_id : "",
            local_prefix: bridge.local_prefix || "",
            remote_prefix: bridge.remote_prefix || "",
            clean_session: bridge.clean_session === true,
            encrypted: bridge.encrypted === true,
            cafile: sslKeys.cafile ? sslKeys.cafile : "",
            certfile: sslKeys.certfile ? sslKeys.certfile : "",
            keyfile: sslKeys.keyfile ? sslKeys.keyfile : "",
            verify_depth: sslKeys.verify_depth ? sslKeys.verify_depth : 0,
            receive_maximum: bridge.receive_maximum ? bridge.receive_maximum : 0,
            session_expiry_interval: bridge.session_expiry_interval ? bridge.session_expiry_interval : 0,
            tls_use_os_certs: bridge.tls_use_os_certs === true,
            // The address list is edited as one comma-separated line: several text rows for a
            // list that is usually empty would be more controls than content.
            addresses: (bridge.addresses ? bridge.addresses : []).join(", "),
            restart_timeout: bridge.restart_timeout ? bridge.restart_timeout : 0,
            protocol_version: bridge.protocol_version ? bridge.protocol_version : 5,
            keepalive: bridge.keepalive ? bridge.keepalive : 0,
            max_packet_size: bridge.max_packet_size ? bridge.max_packet_size : 0,
            notification_topic: bridge.notification_topic ? bridge.notification_topic : "",
            bridge_insecure: bridge.bridge_insecure === true,
            bridge_alpn: bridge.bridge_alpn ? bridge.bridge_alpn : "",
            bridge_require_ocsp: bridge.bridge_require_ocsp === true,
            bridge_max_topic_alias: (bridge.bridge_max_topic_alias === undefined ||
                                     bridge.bridge_max_topic_alias === null)
                                        ? 10 : bridge.bridge_max_topic_alias,
            bridge_outgoing_retain: bridge.bridge_outgoing_retain !== false,
            bridge_tcp_keepalive: bridge.bridge_tcp_keepalive ? bridge.bridge_tcp_keepalive : 0,
            bridge_tcp_user_timeout: bridge.bridge_tcp_user_timeout ? bridge.bridge_tcp_user_timeout : 0,
            // The topics table needs a row id to tell an added row from an edited one.
            topics: topics.map((topic, index) => ({
                id: index + 1,
                pattern: topic.pattern,
                direction: topic.direction ? topic.direction : "inout",
                qos: topic.qos === undefined ? 1 : topic.qos
            }))
        };
    }

    /**
     * Builds the Bridge object to send, from the detail form.
     * @return {Object} bridge, in the shape BridgeControl expects
     */
    toBridge() {
        const selected = this.state.selected;
        const bridge = {
            node_name: selected.node_name,
            enabled: selected.enabled,
            host_port: selected.host + ":" + selected.port,
            username: selected.username,
            password: selected.password,
            client_id: selected.client_id,
            local_prefix: selected.local_prefix,
            remote_prefix: selected.remote_prefix,
            clean_session: selected.clean_session,
            encrypted: selected.encrypted,
            mode: selected.mode,
            // Sent without the row ids the topics table added for its own use.
            topics: selected.topics.map(topic => ({
                pattern: topic.pattern,
                direction: topic.direction,
                qos: parseInt(topic.qos)
            }))
        };

        if (selected.id) {
            bridge.id = selected.id;
        }

        // MQTT 5 tuning, left out when not set so the broker keeps what it had: an empty field is
        // "not sent", not zero, and zero is a real value for both.
        if (selected.receive_maximum) {
            bridge.receive_maximum = parseInt(selected.receive_maximum);
        }
        if (selected.session_expiry_interval) {
            bridge.session_expiry_interval = parseInt(selected.session_expiry_interval);
        }
        if (selected.tls_use_os_certs) {
            bridge.tls_use_os_certs = true;
        }

        // The connection's own options. Each is left out when it holds its default, so a bridge
        // saved before these existed keeps sending exactly what it did.
        const addresses = (selected.addresses || "").split(",").map(a => a.trim()).filter(a => a);
        if (addresses.length) {
            bridge.addresses = addresses;
        }
        if (parseInt(selected.restart_timeout)) {
            bridge.restart_timeout = parseInt(selected.restart_timeout);
        }
        if (parseInt(selected.protocol_version) && parseInt(selected.protocol_version) !== 5) {
            bridge.protocol_version = parseInt(selected.protocol_version);
        }
        if (parseInt(selected.keepalive)) {
            bridge.keepalive = parseInt(selected.keepalive);
        }
        if (parseInt(selected.max_packet_size)) {
            bridge.max_packet_size = parseInt(selected.max_packet_size);
        }
        // The notification topic: sent only when set, so a bridge saved before it existed keeps
        // sending exactly what it did. Empty means no operator topic; the $SYS state topic is
        // written whether or not one is configured.
        if (selected.notification_topic && selected.notification_topic.trim()) {
            bridge.notification_topic = selected.notification_topic.trim();
        }

        // Per-bridge TLS and TCP hardening. Each is omitted at its default, since the server
        // replaces the whole bridge entry on save and an absent field takes the Mosquitto default.
        if (selected.bridge_insecure) {
            bridge.bridge_insecure = true;
        }
        if (selected.bridge_alpn && selected.bridge_alpn.trim()) {
            bridge.bridge_alpn = selected.bridge_alpn.trim();
        }
        if (selected.bridge_require_ocsp) {
            bridge.bridge_require_ocsp = true;
        }
        const maxTopicAlias = parseInt(selected.bridge_max_topic_alias);
        if (!isNaN(maxTopicAlias) && maxTopicAlias !== 10) {
            bridge.bridge_max_topic_alias = maxTopicAlias;
        }
        if (selected.bridge_outgoing_retain === false) {
            bridge.bridge_outgoing_retain = false;
        }
        if (parseInt(selected.bridge_tcp_keepalive) > 0) {
            bridge.bridge_tcp_keepalive = parseInt(selected.bridge_tcp_keepalive);
        }
        if (parseInt(selected.bridge_tcp_user_timeout) > 0) {
            bridge.bridge_tcp_user_timeout = parseInt(selected.bridge_tcp_user_timeout);
        }

        if (selected.encrypted) {
            bridge.ssl_keys = {
                cafile: selected.cafile,
                certfile: selected.certfile,
                keyfile: selected.keyfile,
                verify_depth: String(selected.verify_depth)
            };
        }

        return bridge;
    }

    setField(fieldName, value) {
        this.setState({
            selected: {
                ...this.state.selected,
                [fieldName]: value
            }
        });
    }

    /**
     * Applies an Add, Edit, or Remove from the topics table to the selected bridge.
     * Nothing reaches the server until the bridge itself is saved.
     */
    onTopicChange = (action, topic) => {
        const topics = this.state.selected.topics;
        let updated;
        if (action === "add") {
            const nextId = topics.reduce((maxId, row) => Math.max(maxId, row.id), 0) + 1;
            updated = [...topics, {...topic, id: nextId, qos: parseInt(topic.qos)}];
        } else if (action === "modify") {
            updated = topics.map(row => row.id === topic.id
                                        ? {...topic, qos: parseInt(topic.qos)}
                                        : row);
        } else {
            updated = topics.filter(row => row.id !== topic.id);
        }
        this.setField("topics", updated);
    }

    openNewBridge = () => {
        this.setState({selected: {...NewBridge, mode: "out", topics: []}, dialogError: ""});
    };

    editBridge = () => {
        if (this.state.selectedRow) {
            this.setState({selected: this.toFormValues(this.state.selectedRow), dialogError: ""});
        }
    };

    closeBridge = () => {
        this.setState({selected: null, dialogError: ""});
    };

    saveBridge() {
        const selected = this.state.selected;
        if (!selected.node_name || !selected.host) {
            this.setState({dialogError: "A bridge needs a name and a host."});
            return;
        }
        if (selected.topics.length === 0) {
            this.setState({dialogError: "A bridge with no topics carries no messages. Add at least one topic."});
            return;
        }

        const action = selected.id ? "modify" : "add";
        ControlAPI.asyncMakeAPICall("BridgeControl", {action: action, bridge: this.toBridge()})
            .then(result => {
                if (result === null) {
                    // XMQ server is offline
                    return;
                }
                const error = ControlAPI.apiError(result);
                if (error) {
                    this.setState({dialogError: "Can't save the bridge: " + error});
                    return;
                }
                // Saved, then applied: a bridge that is only written does nothing, and a page
                // that says "saved" while nothing is connected is the worst of both. The
                // connection is built here, so that saving is the whole action the operator means.
                this.closeBridge();
                this.applyBridges();
            });
    }

    /**
     * Rebuilds the server's bridge connections from the saved configuration.
     *
     * Called after every save and every removal, because writing the configuration does not build
     * anything: a new bridge does not connect, and a removed one stays connected, until the
     * connections are rebuilt.
     */
    applyBridges = () => {
        ControlAPI.asyncMakeAPICall("BridgeControl", {action: "apply"})
            .then(result => {
                if (result === null) {
                    // XMQ server is offline
                    return;
                }
                const error = ControlAPI.apiError(result);
                if (error) {
                    errorWindow("Can't apply the bridges: " + error);
                    return;
                }
                this.componentDidMount();
            });
    }

    onBridgeListChange = (action, bridge) => {
        if (action === "remove") {
            // The whole bridge, not just its id. The server validates the CBridge it is handed
            // against the schema before it looks anything up, so an id on its own is rejected
            // for an empty node_name, host_port and mode - and that rejection arrives in the
            // shape apiError() below exists to cope with. topic_count is this page's own
            // display column and is not part of the type.
            const {topic_count, ...bridgeToRemove} = bridge;
            ControlAPI.asyncMakeAPICall("BridgeControl", {action: "remove", bridge: bridgeToRemove})
                .then(result => {
                    if (result === null) {
                        return;
                    }
                    const error = ControlAPI.apiError(result);
                    if (error) {
                        errorWindow("Can't remove the bridge: " + error);
                        return;
                    }
                    // The removed bridge must stop carrying messages now, not at the next restart:
                    // the connections are rebuilt from the configuration as it stands.
                    this.applyBridges();
                });
        }
    }

    renderTextField(label, fieldName, width = "200px", helpKey = null) {
        return <div className="inputScreenRow">
            <label htmlFor={fieldName} className="inputScreenLabel">{label}:</label>
            <input name={fieldName} type="text" style={{width: width}}
                   value={this.state.selected[fieldName]}
                   onChange={(e) => this.setField(fieldName, e.target.value)}/>
            <HelpButton helpKey={helpKey}/>
        </div>
    }

    renderCheckField(label, fieldName, helpKey = null) {
        return <div className="inputScreenRow">
            <label htmlFor={fieldName} className="inputScreenLabel">{label}:</label>
            <input name={fieldName} type="checkbox"
                   checked={this.state.selected[fieldName]}
                   onChange={(e) => this.setField(fieldName, e.target.checked)}/>
            <HelpButton helpKey={helpKey}/>
        </div>
    }

    renderSslKeys() {
        if (!this.state.selected.encrypted) {
            return null;
        }
        return <div>
            {this.renderTextField("CA certificate file", "cafile", "300px", "bridge.cafile")}
            {this.renderTextField("Certificate file", "certfile", "300px", "bridge.certfile")}
            {this.renderTextField("Key file", "keyfile", "300px", "bridge.keyfile")}
            <div className="inputScreenRow">
                <label htmlFor="verify_depth" className="inputScreenLabel">Verify depth:</label>
                <input name="verify_depth" type="number" style={{width: '70px'}}
                       value={this.state.selected.verify_depth}
                       onChange={(e) => this.setField("verify_depth", e.target.value)}/>
                <HelpButton helpKey="bridge.verify_depth"/>
            </div>
        </div>
    }

    /**
     * The editor, as a modal window over the list.
     *
     * The whole page is one activity - picking a bridge and editing it - and a detail form below
     * the table left the page as two halves that both scroll, with the form's Save a screen away
     * from the row it saves. A dialog is the shape the rest of the interface uses for editing one
     * row, and it keeps the list where it was when the dialog closes.
     */
    renderBridgeDialog() {
        const selected = this.state.selected;
        if (!selected) {
            return null;
        }

        return <div className="modalBackground">
            <div className="modalContainer" style={{width: '900px', height: '86vh'}}>
                <div className="title">{selected.id ? "Bridge: " + selected.node_name : "New Bridge"}</div>
                <div className="modalContainerRow" style={{paddingRight: '12px'}}>
                <fieldset>
                    {this.renderTextField("Node name", "node_name", "200px", "bridge.node_name")}

                    <div className="inputScreenRow">
                        <label htmlFor="host" className="inputScreenLabel">Host:</label>
                        <input name="host" type="text" style={{width: '200px'}}
                               value={selected.host}
                               onChange={(e) => this.setField("host", e.target.value)}/>
                        <HelpButton helpKey="bridge.host"/>
                        <label htmlFor="port" className="inputScreenLabel"
                               style={{width: '50px'}}>port:</label>
                        <input name="port" type="number" style={{width: '80px'}}
                               value={selected.port}
                               onChange={(e) => this.setField("port", e.target.value)}/>
                        <HelpButton helpKey="bridge.port"/>
                    </div>

                    <div className="inputScreenRow">
                        <label htmlFor="local_prefix" className="inputScreenLabel">Local topic prefix:</label>
                        <input id="local_prefix" className="inputScreenInput" value={selected.local_prefix}
                               onChange={(e) => this.setField("local_prefix", e.target.value)}/>
                        <HelpButton helpKey="bridge.local_prefix"/>
                        <label htmlFor="remote_prefix" className="inputScreenLabel">Remote topic prefix:</label>
                        <input id="remote_prefix" className="inputScreenInput" value={selected.remote_prefix}
                               onChange={(e) => this.setField("remote_prefix", e.target.value)}/>
                        <HelpButton helpKey="bridge.remote_prefix"/>
                        <label htmlFor="mode" className="inputScreenLabel">Mode:</label>
                        <select name="mode" className="inputScreenSelect" value={selected.mode}
                                onChange={(e) => this.setField("mode", e.target.value)}>
                            <option value="out">out</option>
                            <option value="in">in</option>
                            <option value="inout">inout</option>
                        </select>
                        <HelpButton helpKey="bridge.mode"/>
                    </div>

                    {this.renderTextField("Username", "username", null, "bridge.username")}

                    <div className="inputScreenRow">
                        <label htmlFor="password" className="inputScreenLabel">Password:</label>
                        <PasswordInput name="password" style={{width: '200px'}}
                                       value={selected.password}
                                       onChange={(e) => this.setField("password", e.target.value)}/>
                        <HelpButton helpKey="bridge.password"/>
                        {selected.password === MaskedPassword &&
                            <span className="inputScreenNote">unchanged</span>}
                    </div>

                    {this.renderTextField("Client ID", "client_id", "200px", "bridge.client_id")}
                    {this.renderCheckField("Enabled", "enabled", "bridge.enabled")}
                    {this.renderCheckField("Clean session", "clean_session", "bridge.clean_session")}
                    {this.renderCheckField("Encrypted", "encrypted", "bridge.encrypted")}
                    {this.renderSslKeys()}
                    <div className="inputScreenRow">
                        <label htmlFor="bridge_alpn" className="inputScreenLabel">ALPN protocol:</label>
                        <input name="bridge_alpn" type="text" style={{width: '140px'}} maxLength={254}
                               value={selected.bridge_alpn}
                               onChange={(e) => this.setField("bridge_alpn", e.target.value)}/>
                        <HelpButton helpKey="bridge.bridge_alpn"/>
                        <label htmlFor="bridge_max_topic_alias" className="inputScreenLabel">Max topic aliases:</label>
                        <input name="bridge_max_topic_alias" type="number" style={{width: '90px'}}
                               min={0} max={65535}
                               value={selected.bridge_max_topic_alias}
                               onChange={(e) => this.setField("bridge_max_topic_alias", e.target.value)}/>
                        <HelpButton helpKey="bridge.bridge_max_topic_alias"/>
                        <span className="inputScreenNote">0 disables</span>
                    </div>
                    {this.renderCheckField("Insecure TLS (skip host name check)", "bridge_insecure", "bridge.bridge_insecure")}
                    {this.renderCheckField("Require OCSP stapling", "bridge_require_ocsp", "bridge.bridge_require_ocsp")}
                    {this.renderCheckField("Outgoing retain", "bridge_outgoing_retain", "bridge.bridge_outgoing_retain")}
                    <div className="inputScreenRow">
                        <label htmlFor="bridge_tcp_keepalive" className="inputScreenLabel">TCP keepalive (s):</label>
                        <input name="bridge_tcp_keepalive" type="number" style={{width: '80px'}} min={0}
                               value={selected.bridge_tcp_keepalive}
                               onChange={(e) => this.setField("bridge_tcp_keepalive", e.target.value)}/>
                        <HelpButton helpKey="bridge.bridge_tcp_keepalive"/>
                        <span className="inputScreenNote">0 disables</span>
                        <label htmlFor="bridge_tcp_user_timeout" className="inputScreenLabel">TCP user timeout (ms):</label>
                        <input name="bridge_tcp_user_timeout" type="number" style={{width: '100px'}} min={0}
                               value={selected.bridge_tcp_user_timeout}
                               onChange={(e) => this.setField("bridge_tcp_user_timeout", e.target.value)}/>
                        <HelpButton helpKey="bridge.bridge_tcp_user_timeout"/>
                        <span className="inputScreenNote">0 system default</span>
                    </div>
                    <div className="inputScreenRow">
                        <label htmlFor="receive_maximum" className="inputScreenLabel">Receive maximum:</label>
                        <input name="receive_maximum" type="number" style={{width: '90px'}}
                               min={0} max={65535}
                               value={selected.receive_maximum}
                               onChange={(e) => this.setField("receive_maximum", e.target.value)}/>
                        <HelpButton helpKey="bridge.receive_maximum"/>
                        <span className="inputScreenNote">0 uses the client default</span>
                    </div>
                    <div className="inputScreenRow">
                        <label htmlFor="session_expiry_interval" className="inputScreenLabel">Session expiry (s):</label>
                        <input name="session_expiry_interval" type="number" style={{width: '110px'}}
                               min={0}
                               value={selected.session_expiry_interval}
                               onChange={(e) => this.setField("session_expiry_interval", e.target.value)}/>
                        <HelpButton helpKey="bridge.session_expiry_interval"/>
                        <span className="inputScreenNote">0 leaves it to the remote broker</span>
                    </div>
                    {this.renderCheckField("Use OS certificates", "tls_use_os_certs", "bridge.tls_use_os_certs")}

                    <div className="inputScreenRow">
                        <label htmlFor="protocol_version" className="inputScreenLabel">Protocol version:</label>
                        <select name="protocol_version" className="inputScreenSelect" value={selected.protocol_version}
                                onChange={(e) => this.setField("protocol_version", e.target.value)}>
                            <option value="5">5 (MQTT 5)</option>
                            <option value="4">4 (MQTT 3.1.1)</option>
                            <option value="3">3 (MQTT 3.1)</option>
                        </select>
                        <HelpButton helpKey="bridge.protocol_version"/>
                        <label htmlFor="keepalive" className="inputScreenLabel">Keep alive (s):</label>
                        <input name="keepalive" type="number" style={{width: '80px'}} min={0} max={65535}
                               value={selected.keepalive}
                               onChange={(e) => this.setField("keepalive", e.target.value)}/>
                        <HelpButton helpKey="bridge.keepalive"/>
                        <span className="inputScreenNote">0 uses the client default</span>
                    </div>

                    <div className="inputScreenRow">
                        <label htmlFor="restart_timeout" className="inputScreenLabel">Restart timeout (s):</label>
                        <input name="restart_timeout" type="number" style={{width: '80px'}} min={0}
                               value={selected.restart_timeout}
                               onChange={(e) => this.setField("restart_timeout", e.target.value)}/>
                        <HelpButton helpKey="bridge.restart_timeout"/>
                        <span className="inputScreenNote">0 doubles 0.5 s up to 30 s</span>
                        <label htmlFor="max_packet_size" className="inputScreenLabel">Max packet (bytes):</label>
                        <input name="max_packet_size" type="number" style={{width: '110px'}} min={0}
                               value={selected.max_packet_size}
                               onChange={(e) => this.setField("max_packet_size", e.target.value)}/>
                        <HelpButton helpKey="bridge.max_packet_size"/>
                        <span className="inputScreenNote">0 sends nothing</span>
                    </div>

                    <div className="inputScreenRow">
                        <label htmlFor="notification_topic" className="inputScreenLabel">Notification topic:</label>
                        <input id="notification_topic" className="inputScreenInput" style={{width: '300px'}}
                               placeholder="bridge/state"
                               value={selected.notification_topic}
                               onChange={(e) => this.setField("notification_topic", e.target.value)}/>
                        <HelpButton helpKey="bridge.notification_topic"/>
                    </div>

                    <div className="inputScreenRow">
                        <label htmlFor="addresses" className="inputScreenLabel">Other addresses:</label>
                        <input id="addresses" className="inputScreenInput" style={{width: '400px'}}
                               placeholder="host:port, host:port"
                               value={selected.addresses}
                               onChange={(e) => this.setField("addresses", e.target.value)}/>
                        <HelpButton helpKey="bridge.addresses"/>
                    </div>
                </fieldset>

                <fieldset>
                    <legend>Topics <HelpButton helpKey="bridge.topic_pattern"/></legend>
                    <DataTable objectName="Topic" headers={this.state.topicHeaders}
                               rows={selected.topics} height={260} paging={false}
                               onRowDataChange={this.onTopicChange}
                               editorWidth={"450px"} editorHeight={"260px"}/>
                </fieldset>
                    {this.state.dialogError
                        ? <div className="dialogError">{this.state.dialogError}</div>
                        : null}
                </div>
                <hr className="modalDivider"/>
                <div className="modalFooter">
                    <button className="modalOkButton" onClick={() => this.saveBridge()}>Save and Apply</button>
                    <button className="modalCancelButton" onClick={this.closeBridge}>Cancel</button>
                </div>
            </div>
        </div>;
    }

    render() {
        return <div>
            <PageTitle>Bridges</PageTitle>

            <div className="inputScreenIntro">
                <p>
                    A bridge is a client connection this server makes to another MQTT broker,
                    carrying the topics listed for it. The remote broker doesn't have to be XMQ.
                </p>
            </div>

            <DataTable objectName="Bridge" headers={this.state.bridgeHeaders}
                       rows={this.state.rows} height={420} paging={false}
                       buttons={["add", "remove"]}
                       sidePanel={
                           <button className="dataTableAddEditButton"
                                   disabled={!this.state.selectedRow}
                                   onClick={this.editBridge}>Edit</button>
                       }
                       onAdd={this.openNewBridge}
                       onSelectionChanged={(row) => this.setState({selectedRow: row ? row : null})}
                       onRowDataChange={this.onBridgeListChange}/>

            {this.renderBridgeDialog()}
        </div>;
    }
}
