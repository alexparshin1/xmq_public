import React from 'react';
import "./InputScreen.css"
import ControlAPI from "../ControlAPI";
import BasicScreen from "./BasicScreen";
import PageTitle from "../components/PageTitle";
import {errorWindow, informationWindow} from "../components/MessageWindow";

/**
 * Audit log screen.
 *
 * The fields match the Audit type in xmq.wsdl, that is the "audit" section of the server
 * configuration. Saving writes the configuration and applies the new destination at once; no
 * broker restart is needed.
 */
export default class AuditScreen extends BasicScreen {
    state = {
        enabled: true,
        path: "audit.log",
        keep_days: 0
    };

    componentDidMount() {
        this.load();
    }

    load() {
        ControlAPI.asyncMakeAPICall("AuditControl", {action: "get"})
            .then(result => {
                if (!result || !result.settings) {
                    return;
                }
                const error = ControlAPI.apiError(result);
                if (error) {
                    errorWindow("Can't read the audit settings: " + error);
                    return;
                }
                this.setState({
                    enabled: result.settings.enabled,
                    path: result.settings.path || "audit.log",
                    keep_days: result.settings.keep_days || 0
                });
            });
    }

    render() {
        return <div>
            <PageTitle>Audit</PageTitle>

            <div className="inputScreenIntro">
                <p>
                    Writes administrative and security-relevant actions to an append-only file, one
                    JSON object per line: sign-ins, account and permission changes, listener and
                    configuration changes, server start/stop and cluster operations.
                </p>
                <p>
                    The active file is rotated daily; rotated files keep the timestamp appended to
                    their name. A bare file name is placed in the broker's logs directory beside the
                    server log. The file is readable and writable only by the broker's account.
                </p>
            </div>

            <fieldset>
                <legend>Audit log</legend>
                {this.renderCheckBox("Enabled", "enabled", "audit.enabled")}
                {this.renderTextInput("File", "path", "audit.path", "320px")}
                {this.renderInput("Keep days", "keep_days", "audit.keep_days", "90px")}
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
        ControlAPI.asyncMakeAPICall("AuditControl", {
            action: "set",
            settings: {
                enabled: this.state.enabled,
                path: this.state.path,
                keep_days: parseInt(this.state.keep_days)
            }
        }).then(result => {
            if (result === null) {
                // XMQ server is offline
                return false;
            }
            const error = ControlAPI.apiError(result);
            if (error) {
                errorWindow("Can't change the audit settings: " + error);
                return false;
            }
            if (result.settings) {
                this.setState({
                    enabled: result.settings.enabled,
                    path: result.settings.path || "audit.log",
                    keep_days: result.settings.keep_days || 0
                });
            }
            informationWindow(result.settings && result.settings.enabled
                                  ? "Audit settings saved; administrative actions are being recorded."
                                  : "Audit settings saved; the audit log is off.",
                              "Audit settings");
            return true;
        });
    }
}
