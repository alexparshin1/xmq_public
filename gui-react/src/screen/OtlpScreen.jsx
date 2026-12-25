import React from 'react';
import "./InputScreen.css"
import ControlAPI from "../ControlAPI";
import BasicScreen from "./BasicScreen";
import PageTitle from "../components/PageTitle";
import HelpButton from "../components/HelpButton";
import PasswordInput from "../components/PasswordInput";
import {errorWindow, informationWindow} from "../components/MessageWindow";

/**
 * OpenTelemetry screen.
 *
 * The fields match the OtlpSettings type in xmq.wsdl, that is the "otlp" section of the server
 * configuration: metrics are pushed on an interval, log lines are pushed as they are written,
 * and both go to one collector over OTLP/HTTP. Saving replaces the exporter at once, so a change
 * of endpoint or interval does not need a broker restart.
 */
export default class OtlpScreen extends BasicScreen {
    state = {
        enabled: false,
        endpoint: "",
        interval_seconds: 60,
        username: "",
        password: "",
        logs_enabled: false,
        log_min_priority: "info",
        ca_file: "",
        active: false
    };

    componentDidMount() {
        this.load();
    }

    load() {
        ControlAPI.asyncMakeAPICall("OtlpControl", {action: "get"})
            .then(result => {
                // The refusal is checked before the settings: a failure carries no settings, and
                // returning on that would swallow the reason the read failed.
                const error = result ? ControlAPI.apiError(result) : "No reply from the server";
                if (error) {
                    errorWindow("Can't read the OpenTelemetry settings: " + error);
                    return;
                }
                if (!result.settings) {
                    return;
                }
                this.setState({
                    enabled: result.settings.enabled,
                    endpoint: result.settings.endpoint || "",
                    interval_seconds: result.settings.interval_seconds,
                    username: result.settings.username || "",
                    password: result.settings.password || "",
                    logs_enabled: result.settings.logs_enabled,
                    log_min_priority: result.settings.log_min_priority || "info",
                    ca_file: result.settings.ca_file || "",
                    active: result.active
                });
            });
    }

    render() {
        return <div>
            <PageTitle>OpenTelemetry</PageTitle>

            <div className="inputScreenIntro">
                <p>
                    Pushes the broker's counters to an OpenTelemetry collector over OTLP/HTTP, on
                    the same interval as the Prometheus listener reports them, and the broker's log
                    lines as they are written. It is off unless enabled here.
                </p>
                <p>
                    The endpoint is the collector's OTLP/HTTP address, for example
                    <code> http://collector.example:43181</code>. A username and password make
                    pushes carry HTTP Basic authentication; without one the endpoint needs none.
                    Each node answers for itself, with host and process figures as well as the
                    broker's own.
                </p>
                {this.state.active
                    ? <p>Exporting to {this.state.endpoint}.</p>
                    : <p>Not exporting.</p>}
            </div>

            <fieldset>
                <legend>Exporter</legend>
                {this.renderCheckBox("Enabled", "enabled", "otlp.enabled")}
                {this.renderTextInput("Endpoint", "endpoint", "otlp.endpoint", "280px")}
                {this.renderInput("Interval, seconds", "interval_seconds", "otlp.interval_seconds", "90px")}
                {this.renderTextInput("Username", "username", "otlp.username", "140px")}
                <div className="inputScreenRow">
                    <label htmlFor="otlp_password" className="inputScreenLabel">Password:</label>
                    <PasswordInput id="otlp_password" name="otlp_password"
                                   style={{width: "140px"}}
                                   value={this.state.password}
                                   placeholder="not set"
                                   onChange={e => this.setState({password: e.target.value})}/>
                    <HelpButton helpKey="otlp.password"/>
                </div>
                {this.renderTextInput("CA file", "ca_file", "otlp.ca_file", "280px")}
            </fieldset>

            <fieldset>
                <legend>Logs</legend>
                {this.renderCheckBox("Send log lines", "logs_enabled", "otlp.logs_enabled")}
                <div className="inputScreenRow">
                    <label htmlFor="otlp_log_min_priority" className="inputScreenLabel">Minimum priority:</label>
                    <select id="otlp_log_min_priority" className="inputScreenSelect"
                            value={this.state.log_min_priority}
                            onChange={e => this.setState({log_min_priority: e.target.value})}>
                        <option value="debug">debug</option>
                        <option value="info">info</option>
                        <option value="notice">notice</option>
                        <option value="warning">warning</option>
                        <option value="error">error</option>
                        <option value="critical">critical</option>
                        <option value="alert">alert</option>
                        <option value="panic">panic</option>
                    </select>
                    <HelpButton helpKey="otlp.log_min_priority"/>
                </div>
            </fieldset>

            <div className="inputScreenRow">
                <label className="inputScreenLabel"/>
                <button className="inputScreenSaveButton" onClick={() => this.save()}>
                    Save
                </button>
            </div>
        </div>
    }

    save() {
        ControlAPI.asyncMakeAPICall("OtlpControl", {
            action: "set",
            settings: {
                enabled: this.state.enabled,
                endpoint: this.state.endpoint,
                interval_seconds: parseInt(this.state.interval_seconds),
                username: this.state.username,
                password: this.state.password,
                logs_enabled: this.state.logs_enabled,
                log_min_priority: this.state.log_min_priority,
                ca_file: this.state.ca_file
            }
        }).then(result => {
            if (result === null) {
                // XMQ server is offline
                return false;
            }
            const error = ControlAPI.apiError(result);
            if (error) {
                errorWindow("Can't change the OpenTelemetry settings: " + error);
                return false;
            }
            if (result.settings) {
                this.setState({
                    enabled: result.settings.enabled,
                    endpoint: result.settings.endpoint || "",
                    interval_seconds: result.settings.interval_seconds,
                    username: result.settings.username || "",
                    password: result.settings.password || "",
                    logs_enabled: result.settings.logs_enabled,
                    log_min_priority: result.settings.log_min_priority || "info",
                    ca_file: result.settings.ca_file || "",
                    active: result.active
                });
            }
            informationWindow(result.active
                                  ? "OpenTelemetry is now exporting to " + result.settings.endpoint + "."
                                  : "OpenTelemetry settings saved; the exporter is not running.",
                              "OpenTelemetry settings");
            return true;
        });
    }
}