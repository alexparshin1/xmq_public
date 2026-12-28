import React from 'react';
import "./InputScreen.css"
import ControlAPI from "../ControlAPI";
import BasicScreen from "./BasicScreen";
import {parameterHelp} from "../help/ParameterHelp";
import PageTitle from "../components/PageTitle";
import HelpButton from "../components/HelpButton";
import {errorWindow, warningWindow} from "../components/MessageWindow";

/**
 * Server and queue limits screen.
 * The fields match the ServerLimits and QueueLimits types in xmq.wsdl, that is the
 * "server_limits" and "queue_limits" sections of the server configuration.
 */
export default class ServerLimitsScreen extends BasicScreen {
    static threadModes(value) {
        // "auto" and 0/"0" both mean automatic.
        const t = String(value).trim().toLowerCase();
        return t === "auto" || t === "0" || t === "" ? "auto" : "manual";
    }

    state = {
        send_threads: 0,
        receive_threads: 0,
        delivery_threads: 0,
        send_mode: "auto",
        receive_mode: "auto",
        delivery_mode: "auto",
        max_topic_alias: 128,
        max_packet_size: 256 * 1024 * 1024,
        message_size_limit: 0,
        memory_limit: 0,
        max_keepalive: 0,
        sys_interval: 1,
        bind_interface: "",
        set_tcp_nodelay: true,
        allow_duplicate_messages: true,
        duplicate_action: "log",
        publish_rate_limit: 0,
        publish_rate_action: "log",
        allow_duplicate_clientids: true,
        global_max_clients: 0,
        global_max_connections: 0,
        persistent_client_expiration: 0,
        upgrade_outgoing_qos: true,
        max_qos: 2,
        queue_qos0_messages: true,
        check_retain_source: false,
        retain_expiry_interval: 0,
        use_username_as_clientid: false,
        retain_available: true,
        max_size: 16384,
        max_inflight_messages: 128,
        max_inflight_bytes: 0,
        max_bytes: 0
    };

    componentDidMount() {
        ControlAPI.asyncMakeAPICall("LimitsControl", {action: "get"})
            .then(result => {
                if (!result || !result.server_limits || !result.queue_limits) {
                    return;
                }
                this.setState({
                    send_threads: ServerLimitsScreen.threadModes(result.server_limits.send_threads) === "auto" ? 0 : parseInt(result.server_limits.send_threads),
                    receive_threads: ServerLimitsScreen.threadModes(result.server_limits.receive_threads) === "auto" ? 0 : parseInt(result.server_limits.receive_threads),
                    delivery_threads: ServerLimitsScreen.threadModes(result.server_limits.delivery_threads) === "auto" ? 0 : parseInt(result.server_limits.delivery_threads),
                    send_mode: ServerLimitsScreen.threadModes(result.server_limits.send_threads),
                    receive_mode: ServerLimitsScreen.threadModes(result.server_limits.receive_threads),
                    delivery_mode: ServerLimitsScreen.threadModes(result.server_limits.delivery_threads),
                    max_topic_alias: result.server_limits.max_topic_alias,
                    max_packet_size: result.server_limits.max_packet_size,
                    message_size_limit: result.server_limits.message_size_limit ?? 0,
                    memory_limit: result.server_limits.memory_limit ?? 0,
                    max_keepalive: result.server_limits.max_keepalive ?? 0,
                    sys_interval: result.server_limits.sys_interval ?? 1,
                    bind_interface: result.server_limits.bind_interface ?? "",
                    set_tcp_nodelay: result.server_limits.set_tcp_nodelay ?? true,
                    allow_duplicate_messages: result.server_limits.allow_duplicate_messages ?? true,
                    duplicate_action: result.server_limits.duplicate_action ?? "log",
                    publish_rate_limit: result.server_limits.publish_rate_limit ?? 0,
                    publish_rate_action: result.server_limits.publish_rate_action ?? "log",
                    allow_duplicate_clientids: result.server_limits.allow_duplicate_clientids ?? true,
                    global_max_clients: result.server_limits.global_max_clients ?? 0,
                    global_max_connections: result.server_limits.global_max_connections ?? 0,
                    persistent_client_expiration: result.server_limits.persistent_client_expiration ?? 0,
                    upgrade_outgoing_qos: result.server_limits.upgrade_outgoing_qos ?? true,
                    max_qos: result.server_limits.max_qos ?? 2,
                    queue_qos0_messages: result.server_limits.queue_qos0_messages ?? true,
                    check_retain_source: result.server_limits.check_retain_source ?? false,
                    retain_expiry_interval: result.server_limits.retain_expiry_interval ?? 0,
                    use_username_as_clientid: result.server_limits.use_username_as_clientid ?? false,
                    retain_available: result.server_limits.retain_available ?? true,
                    max_size: result.queue_limits.max_size,
                    max_inflight_messages: result.queue_limits.max_inflight_messages,
                    max_inflight_bytes: result.queue_limits.max_inflight_bytes ?? 0,
                    max_bytes: result.queue_limits.max_bytes ?? 0
                });
            });
    }

    render() {
        return <div>
            <PageTitle>Server Limits</PageTitle>

            <div className="inputScreenIntro">
                <p>
                    Thread counts and the bounds the server places on each client session.
                </p>
                <p>
                    The thread groups on this page share the host's physical cores with the
                    persistence threads and with the per-listener threads
                    set on the Listeners page. No group should be larger than the host's physical
                    core count.
                </p>
            </div>

            <fieldset>
                <legend>Threads</legend>
                {this.renderThreadInput("Message send threads", "send_threads",
                                  "server_limits.send_threads")}
                {this.renderThreadInput("Message receive threads", "receive_threads",
                                  "server_limits.receive_threads")}
                {this.renderThreadInput("Message delivery threads", "delivery_threads",
                                  "server_limits.delivery_threads")}
            </fieldset>

            <fieldset>
                <legend>Session Limits</legend>
                {this.renderInput("Max topic alias", "max_topic_alias",
                                  "server_limits.max_topic_alias", "90px")}
                {this.renderInput("Max queue size", "max_size",
                                  "queue_limits.max_size", "110px")}
                {this.renderInput("Max packet size", "max_packet_size",
                                  "server_limits.max_packet_size", "130px")}
                {this.renderInput("Max message size", "message_size_limit",
                                  "server_limits.message_size_limit", "130px")}
                {this.renderInput("Memory limit", "memory_limit",
                                  "server_limits.memory_limit", "130px")}
                {this.renderInput("Max keep alive, seconds", "max_keepalive",
                                  "server_limits.max_keepalive", "130px")}
                {this.renderInput("$SYS refresh, seconds", "sys_interval",
                                  "server_limits.sys_interval", "90px")}
                {this.renderTextInput("Listen interface", "bind_interface",
                                      "server_limits.bind_interface", "150px")}
                {this.renderCheckBox("TCP_NODELAY on connections", "set_tcp_nodelay",
                                     "server_limits.set_tcp_nodelay")}
                {this.renderInput("Max inflight messages", "max_inflight_messages",
                                  "queue_limits.max_inflight_messages", "110px")}
                {this.renderInput("Max inflight bytes", "max_inflight_bytes",
                                  "queue_limits.max_inflight_bytes", "130px")}
                {this.renderInput("Max queued bytes", "max_bytes",
                                  "queue_limits.max_bytes", "130px")}
            </fieldset>

            <fieldset>
                <legend>Duplicate Control</legend>
                {this.renderCheckBox("Allow duplicate messages", "allow_duplicate_messages",
                                     "server_limits.allow_duplicate_messages")}
                {this.renderCheckBox("Allow duplicate client ids", "allow_duplicate_clientids",
                                     "server_limits.allow_duplicate_clientids")}
                <div className="inputScreenRow">
                    <label htmlFor="duplicate_action" className="inputScreenLabel">
                        Refused duplicates:
                    </label>
                    <select id="duplicate_action" name="duplicate_action"
                            value={this.state.duplicate_action}
                            onChange={(e) => this.setState({duplicate_action: e.target.value})}>
                        <option value="log">log one line per refusal</option>
                        <option value="silent">stay silent</option>
                    </select>
                    <HelpButton helpKey="server_limits.duplicate_action"/>
                </div>
            </fieldset>

            <fieldset>
                <legend>Per-client Rate Limit</legend>
                {this.renderInput("Publish rate limit, messages per second (0 disables)", "publish_rate_limit",
                                  "server_limits.publish_rate_limit", "130px")}
                <div className="inputScreenRow">
                    <label htmlFor="publish_rate_action" className="inputScreenLabel">
                        When the limit trips:
                    </label>
                    <select id="publish_rate_action" name="publish_rate_action"
                            value={this.state.publish_rate_action}
                            onChange={(e) => this.setState({publish_rate_action: e.target.value})}>
                        <option value="log">refuse the publish and log one line</option>
                        <option value="silent">refuse the publish silently</option>
                        <option value="disconnect">disconnect the client</option>
                    </select>
                    <HelpButton helpKey="server_limits.publish_rate_action"/>
                </div>
            </fieldset>

            <fieldset>
                <legend>Protocol Policy</legend>
                <p>
                    Defaults keep the broker's existing behaviour. QoS 0 and retained messages are
                    held as before, messages go out at the QoS the subscriber was granted, and the
                    client id is generated when a client sends none.
                </p>
                {this.renderCheckBox("Upgrade outgoing QoS to the subscription", "upgrade_outgoing_qos",
                                     "server_limits.upgrade_outgoing_qos")}
                {this.renderInput("Max publish QoS (0-2)", "max_qos",
                                  "server_limits.max_qos", "90px")}
                {this.renderCheckBox("Queue QoS 0 for offline sessions", "queue_qos0_messages",
                                     "server_limits.queue_qos0_messages")}
                {this.renderCheckBox("Check the source of retained messages", "check_retain_source",
                                     "server_limits.check_retain_source")}
                {this.renderInput("Retain expiry, seconds (0 keeps forever)", "retain_expiry_interval",
                                  "server_limits.retain_expiry_interval", "130px")}
                {this.renderCheckBox("Use user name as client id", "use_username_as_clientid",
                                     "server_limits.use_username_as_clientid")}
                {this.renderCheckBox("Allow retained messages", "retain_available",
                                     "server_limits.retain_available")}
            </fieldset>

            <fieldset>
                <legend>Process Limits</legend>
                <p>
                    0 means no limit. Bridges and cluster links are exempt from both maxima,
                    so a broker under load can still reconnect its own node links.
                </p>
                {this.renderInput("Max client sessions", "global_max_clients",
                                  "server_limits.global_max_clients", "130px")}
                {this.renderInput("Max connected clients", "global_max_connections",
                                  "server_limits.global_max_connections", "130px")}
                {this.renderInput("Persistent session expiration, seconds", "persistent_client_expiration",
                                  "server_limits.persistent_client_expiration", "130px")}
            </fieldset>

            <div className="inputScreenRow">
                <label className="inputScreenLabel"/>
                <button className="inputScreenSaveButton" onClick={e => this.saveLimits()}>
                    Save
                </button>
            </div>
        </div>
    }

    renderThreadInput(label, fieldName, helpKey, width = "80px")
    {
        const help = parameterHelp(helpKey);
        const mode = this.state[fieldName + "_mode"] || "auto";
        const isManual = mode === "manual";
        const value = this.state[fieldName];
        const warning = isManual && help && help.warning ? help.warning(parseInt(value)) : null;

        return <div className="inputScreenRow">
            <label htmlFor={fieldName} className="inputScreenLabel">{label}:</label>
            <select id={fieldName + "_mode"} name={fieldName + "_mode"}
                    value={mode}
                    onChange={(e) => {
                        const newMode = e.target.value;
                        const patch = {[fieldName + "_mode"]: newMode};
                        if (newMode === "manual" && !(this.state[fieldName] > 0)) {
                            patch[fieldName] = 4;
                        }
                        this.setState(patch);
                    }}>
                <option value="auto">auto</option>
                <option value="manual">manual</option>
            </select>
            {isManual && <input id={fieldName} name={fieldName} type="number"
                                style={{width: width}}
                                min={1} max={256}
                                value={value}
                                onChange={(e) => this.setState({[fieldName]: parseInt(e.target.value) || 0})}/>}
            <HelpButton helpKey={helpKey}/>
            {warning && <span className="inputScreenWarning">{warning}</span>}
        </div>;
    }

    saveLimits() {
        ControlAPI.asyncMakeAPICall("LimitsControl",
            {
                action: "set",
                server_limits: {
                    send_threads: this.state.send_mode === "auto" ? "auto" : parseInt(this.state.send_threads),
                    receive_threads: this.state.receive_mode === "auto" ? "auto" : parseInt(this.state.receive_threads),
                    delivery_threads: this.state.delivery_mode === "auto" ? "auto" : parseInt(this.state.delivery_threads),
                    max_topic_alias: parseInt(this.state.max_topic_alias),
                    max_packet_size: parseInt(this.state.max_packet_size),
                    message_size_limit: parseInt(this.state.message_size_limit),
                    memory_limit: parseInt(this.state.memory_limit),
                    max_keepalive: parseInt(this.state.max_keepalive),
                    sys_interval: parseInt(this.state.sys_interval),
                    bind_interface: this.state.bind_interface,
                    set_tcp_nodelay: this.state.set_tcp_nodelay,
                    allow_duplicate_messages: this.state.allow_duplicate_messages,
                    duplicate_action: this.state.duplicate_action,
                    publish_rate_limit: parseInt(this.state.publish_rate_limit),
                    publish_rate_action: this.state.publish_rate_action,
                    allow_duplicate_clientids: this.state.allow_duplicate_clientids,
                    global_max_clients: parseInt(this.state.global_max_clients),
                    global_max_connections: parseInt(this.state.global_max_connections),
                    persistent_client_expiration: parseInt(this.state.persistent_client_expiration),
                    upgrade_outgoing_qos: this.state.upgrade_outgoing_qos,
                    max_qos: parseInt(this.state.max_qos),
                    queue_qos0_messages: this.state.queue_qos0_messages,
                    check_retain_source: this.state.check_retain_source,
                    retain_expiry_interval: parseInt(this.state.retain_expiry_interval),
                    use_username_as_clientid: this.state.use_username_as_clientid,
                    retain_available: this.state.retain_available
                },
                queue_limits: {
                    max_size: parseInt(this.state.max_size),
                    max_inflight_messages: parseInt(this.state.max_inflight_messages),
                    max_inflight_bytes: parseInt(this.state.max_inflight_bytes),
                    max_bytes: parseInt(this.state.max_bytes)
                }
            }
        ).then(result => {
            if (result === null) {
                // XMQ server is offline
                return false;
            }
            const error = ControlAPI.apiError(result);
            if (error) {
                errorWindow("Can't change the server limits: " + error);
                return false;
            }
            warningWindow("Server limits changed. Thread counts take effect at the next start; the other limits apply from the next connection.");
            return true;
        });
    }
}
