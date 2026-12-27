import React from 'react';
import "./InputScreen.css"
import ControlAPI from "../ControlAPI";
import BasicScreen from "./BasicScreen";
import HelpButton from "../components/HelpButton";
import PageTitle from "../components/PageTitle";
import {confirmationWindow, errorWindow} from "../components/MessageWindow";
import {isValidWhitelist} from "../ipWhitelist";
import {EDIT_CONFIG, MANAGE_SERVER, hasPermission} from "../utils/permissions";

/**
 * How long the result is left on screen before the browser is sent to the interface's new port.
 * Long enough to read what happened, short enough not to feel stuck.
 */
const redirectDelayMs = 3000;

/**
 * Control service screen.
 * The field matches the WebService type in xmq.wsdl, that is the "web_service" section of
 * the server configuration: the port this interface itself is served on.
 */
export default class XmqServiceScreen extends BasicScreen {
    state = {
        listener_port: 18883,
        // Absent means encrypted: the server treats a configuration that says nothing about it as
        // asking for HTTPS, and this page has to agree with it or the checkbox lies on first load.
        encrypted: true,
        whitelist: "",
        // What came back from the last save, shown on the page rather than in a popup: it names
        // the address the interface has moved to, which is worth having on screen.
        message: "",
        failed: false,
        movedTo: "",
        busy: false
    }

    componentDidMount() {
        if (!hasPermission(ControlAPI.permissions, EDIT_CONFIG)) {
            return;
        }
        ControlAPI.asyncMakeAPICall("ServiceControl", {action: "get"})
            .then(result => {
                if (!result || !result.web_service) {
                    return;
                }
                this.setState({
                    listener_port: result.web_service.listener_port,
                    encrypted: result.web_service.encrypted !== false,
                    whitelist: result.web_service.whitelist || ""
                });
            });
    }

    componentWillUnmount() {
        // A page that has been navigated away from has no business sending the browser anywhere.
        if (this.redirectTimer) {
            clearTimeout(this.redirectTimer);
        }
    }

    async saveSettings() {
        const port = parseInt(this.state.listener_port);
        if (!port || port < 1024 || port > 65535) {
            errorWindow("The port number must be between 1024 and 65535.");
            return;
        }

        const encrypted = this.state.encrypted;
        if (!encrypted && !await confirmationWindow(
                "Serve this interface over plain HTTP?\n\n"
                + "It carries the administrator's password and everything the server is "
                + "configured with, none of which is encrypted after this.")) {
            return;
        }

        const whitelist = (this.state.whitelist || "").trim();
        if (!isValidWhitelist(whitelist)) {
            errorWindow("The IP white list is not valid.\n\nEnter comma-separated IPv4 addresses, "
                + "each with an optional /prefix, for example: 10.1.1.1/24,10.1.2.123/32,10.1.1.242\n"
                + "Leave it empty to allow any IP address.");
            return;
        }

        // Compared against the address this page was actually opened at, rather than against what
        // was loaded into the form: that is what decides whether the browser has to be sent
        // somewhere else, and it is the only thing that does.
        const scheme = encrypted ? "https:" : "http:";
        const addressChanges = port !== parseInt(ControlAPI.defaultPort()) ||
                               scheme !== window.location.protocol;

        this.setState({message: "", failed: false, movedTo: ""});

        ControlAPI.asyncMakeAPICall("ServiceControl", {
            action: "set",
            web_service: {listener_port: port, encrypted: encrypted, whitelist: whitelist}
        }).then(result => {
            if (result === null) {
                // XMQ server is offline
                return;
            }
            const error = ControlAPI.apiError(result);
            if (error) {
                this.setState({failed: true, message: "Can't change the service settings: " + error});
                return;
            }

            if (result.service_restart_required) {
                // Saved, but the running interface could not take it - the port is held by
                // something else, or a certificate could not be prepared. It stays where it is.
                this.setState({
                    failed: true,
                    message: (result.message || "The interface could not be changed.") +
                             "\nIt is still served at " + window.location.protocol + "//"
                             + window.location.hostname + ":" + ControlAPI.defaultPort() +
                             ", and stays there until the XMQ service is restarted."
                });
                return;
            }

            if (!addressChanges) {
                this.setState({message: "The service settings are saved."});
                return;
            }

            // The interface has moved. The browser follows it, rather than leaving someone on a
            // page whose every call now goes somewhere nothing is listening.
            const movedTo = ControlAPI.interfaceUrl(port, scheme);
            this.redirectTimer = setTimeout(() => window.location.assign(movedTo), redirectDelayMs);
            this.setState({
                movedTo: movedTo,
                message: "The interface is now served at " + movedTo + ". Taking you there now."
                         + (encrypted ? "\nThe browser may ask about the certificate again."
                                      : "")
            });
        });
    }

    serverAction(action) {
        this.setState({message: "", failed: false});
        this.setState({busy: true});
        return ControlAPI.asyncMakeAPICall("ServerControl", {action})
            .then(result => {
                this.setState({busy: false});
                if (result === null) {
                    return false;
                }
                const error = ControlAPI.apiError(result);
                if (error) {
                    this.setState({failed: true, message: "Can't " + action + " MQTT: " + error});
                    return false;
                }
                const text = result.message || (action === "pause" ? "MQTT paused."
                    : action === "resume" ? "MQTT resumed." : "Configuration reloaded.");
                this.setState({failed: false, message: text});
                return true;
            });
    }

    render() {
        const canEditConfig = hasPermission(ControlAPI.permissions, EDIT_CONFIG);
        const canManageServer = hasPermission(ControlAPI.permissions, MANAGE_SERVER);
        return <div className="inputScreen">
            <PageTitle>Service</PageTitle>

            <div className="inputScreenIntro">
                <p>
                    The port this configuration interface is served on. It is not an MQTT port:
                    clients connect on the ports set up under Listeners.
                </p>
                <p>
                    Served over HTTPS unless that is turned off here. Unless a certificate has been
                    installed under SSL Keys, it is one the server issued to itself, which browsers
                    warn about on the first visit &mdash; the fingerprint to check it against is on
                    that page and in the server log.
                </p>
                <p>
                    Both changes take effect at once, and this page follows the interface to
                    wherever it has gone; connections already open are served to the end. If
                    something else already holds the port, or a certificate cannot be prepared, the
                    interface stays where it is and says so.
                </p>
            </div>

            {canEditConfig ? <>
                {this.renderInput("Service port number", "listener_port",
                                  "web_service.listener_port", "90px")}

                <div className="inputScreenRow">
                    <label htmlFor="encrypted" className="inputScreenLabel">Serve over HTTPS:</label>
                    <input name="encrypted" type="checkbox"
                           checked={this.state.encrypted}
                           onChange={e => this.setState({encrypted: e.target.checked})}/>
                    <HelpButton helpKey="web_service.encrypted"/>
                </div>

                <div className="inputScreenRow">
                    <label htmlFor="whitelist" className="inputScreenLabel">IP white list:</label>
                    <input name="whitelist" type="text" style={{width: "320px"}}
                           value={this.state.whitelist}
                           onChange={e => this.setState({whitelist: e.target.value})}/>
                    <HelpButton helpKey="web_service.whitelist"/>
                </div>
                <div className="inputScreenRow">
                    <label className="inputScreenLabel"/>
                    <div style={{fontSize: "12px", color: "#666", maxWidth: "640px"}}>
                        Comma-separated IPv4 addresses, each with an optional /prefix, for example
                        10.1.1.1/24,10.1.2.123/32,10.1.1.242. Empty means anyone may reach the interface.
                    </div>
                </div>

                <div className="inputScreenRow">
                    <label className="inputScreenLabel"/>
                    <button className="inputScreenSaveButton" onClick={e => this.saveSettings()}>
                        Save
                    </button>
                </div>
            </> : null}

            {canManageServer ? <div className="inputScreenRow">
                <label className="inputScreenLabel">MQTT service:</label>
                <button type="button" className="inputScreenSaveButton inputScreenActionButton"
                        disabled={this.state.busy}
                        onClick={() => this.serverAction("pause")}>Pause MQTT</button>
                <button type="button" className="inputScreenSaveButton inputScreenActionButton"
                        disabled={this.state.busy}
                        onClick={() => this.serverAction("resume")}>Resume MQTT</button>
                <button type="button" className="inputScreenSaveButton inputScreenActionButton"
                        disabled={this.state.busy}
                        onClick={() => this.serverAction("reload-configuration")}>Reload configuration</button>
            </div> : null}

            {this.state.message
                ? <div style={{
                    textAlign: "left", maxWidth: "640px", margin: "8px 10px", whiteSpace: "pre-wrap",
                    color: this.state.failed ? "#c62828" : "#2e7d32"
                }}>
                    {this.state.message}
                    {/* Offered as a link as well as followed automatically: a browser that blocks
                        the redirect, or a host reached under a different name, still leaves
                        somewhere to click. */}
                    {this.state.movedTo
                        ? <div style={{marginTop: "8px"}}>
                            <a href={this.state.movedTo}>{this.state.movedTo}</a>
                        </div>
                        : null}
                </div>
                : null}
        </div>
    }
}
