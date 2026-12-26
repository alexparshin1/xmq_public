import React from "react";
import "./InputScreen.css";
import "./TracesScreen.css";
import ControlAPI from "../ControlAPI";
import BasicScreen from "./BasicScreen";
import PageTitle from "../components/PageTitle";
import {formatBytes} from "../components/StatPanel";
import {errorWindow, informationWindow} from "../components/MessageWindow";

const PACKET_TYPES = [
    "CONNECT", "CONNACK", "PUBLISH", "PUBACK", "PUBREC", "PUBREL", "PUBCOMP",
    "SUBSCRIBE", "SUBACK", "UNSUBSCRIBE", "UNSUBACK", "PINGREQ", "PINGRESP", "DISCONNECT"
];

const END_REASONS = {
    user: "stopped",
    duration: "duration limit",
    size: "size limit",
    error: "write error",
    server_stopped: "server stopped",
    server_restarted: "server restarted"
};

/**
 * @brief Saves a downloaded trace recording through the browser.
 */
function saveTextFile(fileName, content)
{
    const blob = new Blob([content], {type: "text/plain;charset=utf-8"});
    const url = URL.createObjectURL(blob);
    const link = document.createElement("a");
    link.href = url;
    link.download = fileName || "trace.txt";
    document.body.appendChild(link);
    link.click();
    link.remove();
    URL.revokeObjectURL(url);
}

/**
 * Trace recordings screen.
 *
 * Starts a bounded live capture of MQTT packets filtered by client id, PUBLISH topic and packet
 * types; lists active and completed recordings, and stops, downloads or deletes them. The
 * recordings live in the node's data directory; the list survives a restart through the manager's
 * index.
 */
export default class TracesScreen extends BasicScreen {
    state = {
        recordings: [],
        loading: true,
        client_id: "",
        topic_filter: "",
        packet_types: [...PACKET_TYPES],
        max_seconds: "300",
        max_kib: "10240"
    };

    componentDidMount() {
        this.load();
    }

    load() {
        return ControlAPI.asyncMakeAPICall("TraceControl", {action: "list"})
            .then(result => {
                if (!result) {
                    this.setState({loading: false});
                    return;
                }
                const error = ControlAPI.apiError(result);
                if (error) {
                    errorWindow("Can't read the trace recordings: " + error);
                    this.setState({loading: false});
                    return;
                }
                this.setState({
                    recordings: Array.isArray(result.recordings) ? result.recordings : [],
                    loading: false
                });
            });
    }

    togglePacketType(type) {
        this.setState(previous => ({
            packet_types: previous.packet_types.includes(type)
                ? previous.packet_types.filter(value => value !== type)
                : [...previous.packet_types, type]
        }));
    }

    create() {
        const seconds = Number(this.state.max_seconds);
        if (this.state.max_seconds === "" || !Number.isInteger(seconds) || seconds < 5 || seconds > 86400) {
            errorWindow("Maximum duration must be a whole number of seconds between 5 and 86400.", "Trace recordings");
            return Promise.resolve(false);
        }
        const kib = Number(this.state.max_kib);
        if (this.state.max_kib === "" || !Number.isInteger(kib) || kib < 1 || kib > 102400) {
            errorWindow("Maximum size must be a whole number of KB between 1 and 102400.", "Trace recordings");
            return Promise.resolve(false);
        }
        if (this.state.packet_types.length === 0) {
            errorWindow("Select at least one packet type to record.", "Trace recordings");
            return Promise.resolve(false);
        }

        return ControlAPI.asyncMakeAPICall("TraceControl", {
            action: "create",
            settings: {
                client_id: this.state.client_id,
                topic_filter: this.state.topic_filter,
                packet_types: this.state.packet_types.join(","),
                max_seconds: seconds,
                max_bytes: kib * 1024
            }
        }).then(result => {
            if (result === null) {
                return false;
            }
            const error = ControlAPI.apiError(result);
            if (error) {
                errorWindow("Can't start the trace recording: " + error);
                return false;
            }
            const id = result.recording && result.recording.id ? result.recording.id : "";
            informationWindow(id ? "Recording " + id + " started." : "Recording started.", "Trace recordings");
            return this.load().then(() => true);
        });
    }

    stop(id) {
        return ControlAPI.asyncMakeAPICall("TraceControl", {action: "stop", id: id})
            .then(result => {
                if (result === null) {
                    return false;
                }
                const error = ControlAPI.apiError(result);
                if (error) {
                    errorWindow("Can't stop the trace recording: " + error);
                    return false;
                }
                return this.load().then(() => true);
            });
    }

    remove(id) {
        return ControlAPI.asyncMakeAPICall("TraceControl", {action: "delete", id: id})
            .then(result => {
                if (result === null) {
                    return false;
                }
                const error = ControlAPI.apiError(result);
                if (error) {
                    errorWindow("Can't delete the trace recording: " + error);
                    return false;
                }
                return this.load().then(() => true);
            });
    }

    download(id) {
        return ControlAPI.asyncMakeAPICall("TraceControl", {action: "download", id: id})
            .then(result => {
                if (result === null) {
                    return false;
                }
                const error = ControlAPI.apiError(result);
                if (error) {
                    errorWindow("Can't download the trace recording: " + error);
                    return false;
                }
                saveTextFile(result.file_name, result.content || "");
                return true;
            });
    }

    renderState(recording) {
        if (recording.active) {
            return <span className="traceStateActive">recording</span>;
        }
        const reason = END_REASONS[recording.end_reason] || recording.end_reason || "stopped";
        return <span className="traceStateStopped">stopped ({reason})</span>;
    }

    render() {
        const {recordings, loading, client_id, topic_filter, packet_types, max_seconds, max_kib} = this.state;

        return <div>
            <PageTitle>Trace recordings</PageTitle>

            <div className="inputScreenIntro">
                <p>
                    Records matching MQTT packets with timestamps into a plain text file: one line
                    per packet, with direction, client id, packet type, topic and payload excerpt for
                    PUBLISH. A recording stops at its duration limit, its size limit, or when
                    stopped here. Files are kept in the node's data directory and are listed
                    across a restart.
                </p>
                <p>
                    Empty client id matches every client. A topic filter applies to PUBLISH only
                    and accepts MQTT wildcards; empty matches every topic. Other packet types pass
                    the topic filter.
                </p>
            </div>

            <fieldset>
                <legend>New recording</legend>
                {this.renderTextInput("Client ID", "client_id", null, "180px")}
                {this.renderTextInput("Topic filter", "topic_filter", null, "180px")}
                <div className="inputScreenRow">
                    <label className="inputScreenLabel">Packet types:</label>
                    <span className="tracePacketTypes">
                        {PACKET_TYPES.map(type =>
                            <label key={type} className="tracePacketType">
                                <input type="checkbox" checked={packet_types.includes(type)}
                                       onChange={() => this.togglePacketType(type)}/>
                                {type}
                            </label>)}
                    </span>
                </div>
                {this.renderInput("Max duration, seconds", "max_seconds", null, "90px")}
                {this.renderInput("Max size, KB", "max_kib", null, "90px")}
                <div className="inputScreenRow">
                    <label className="inputScreenLabel"/>
                    <button type="button" className="inputScreenSaveButton inputScreenActionButton"
                            onClick={() => this.create()}>
                        Start recording
                    </button>
                </div>
            </fieldset>

            <fieldset>
                <legend>Recordings</legend>
                <div className="inputScreenRow">
                    <button type="button" className="inputScreenSaveButton inputScreenActionButton"
                            onClick={() => this.load()}>
                        Refresh
                    </button>
                </div>
                <table className="tracesTable">
                    <thead>
                    <tr>
                        <th>ID</th>
                        <th>State</th>
                        <th>Client</th>
                        <th>Topic filter</th>
                        <th>Packet types</th>
                        <th>Started</th>
                        <th>Size</th>
                        <th>Packets</th>
                        <th>Actions</th>
                    </tr>
                    </thead>
                    <tbody>
                    {loading &&
                        <tr><td colSpan="9" className="traceQuiet">Reading recordings&hellip;</td></tr>}
                    {!loading && recordings.length === 0 &&
                        <tr><td colSpan="9" className="traceQuiet">No trace recordings.</td></tr>}
                    {recordings.map(recording =>
                        <tr key={recording.id}>
                            <td className="traceId">{recording.id}</td>
                            <td>{this.renderState(recording)}</td>
                            <td>{recording.client_id || "any"}</td>
                            <td>{recording.topic_filter || "any"}</td>
                            <td className="tracePacketList">{recording.packet_types || "all"}</td>
                            <td>{recording.started_at
                                ? new Date(recording.started_at * 1000).toLocaleString() : ""}</td>
                            <td>{formatBytes(recording.bytes_written || 0)}</td>
                            <td>{recording.packets_written || 0}
                                {recording.dropped_packets > 0 &&
                                    <span className="traceDropped" title="packets not written">
                                        {" "}({recording.dropped_packets} dropped)
                                    </span>}
                            </td>
                            <td className="traceActions">
                                {recording.active &&
                                    <button type="button" className="traceActionButton"
                                            aria-label={`Stop recording ${recording.id}`}
                                            onClick={() => this.stop(recording.id)}>
                                        Stop
                                    </button>}
                                <button type="button" className="traceActionButton"
                                        aria-label={`Download recording ${recording.id}`}
                                        onClick={() => this.download(recording.id)}>
                                    Download
                                </button>
                                <button type="button" className="traceActionButton traceDeleteButton"
                                        aria-label={`Delete recording ${recording.id}`}
                                        onClick={() => this.remove(recording.id)}>
                                    Delete
                                </button>
                            </td>
                        </tr>)}
                    </tbody>
                </table>
            </fieldset>
        </div>;
    }
}
