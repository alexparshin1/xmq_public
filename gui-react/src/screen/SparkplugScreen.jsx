import React from "react";
import ControlAPI from "../ControlAPI";
import PageTitle from "../components/PageTitle";
import HelpButton from "../components/HelpButton";

/**
 * Sparkplug Aware broker settings: retaining NBIRTH/DBIRTH under the Sparkplug certificate
 * topic tree and optional NDEATH timestamp rewriting. Stored in the node's local configuration.
 */
export default class SparkplugScreen extends React.Component {

    state = {
        loaded: false,
        enabled: false,
        namespace: "spBv1.0",
        rewrite_ndeath_timestamp: false,
        message: "",
        error: "",
        saving: false
    };

    componentDidMount() {
        this.read();
    }

    read() {
        ControlAPI.asyncMakeAPICall("SparkplugControl", {action: "get"})
            .then(result => {
                if (!result) {
                    this.setState({error: "Can't load the Sparkplug settings: the interface did not answer."});
                    return;
                }
                const error = ControlAPI.apiError(result);
                if (error) {
                    this.setState({error: "Can't load the Sparkplug settings: " + error});
                    return;
                }
                const s = result.settings || {};
                this.setState({
                    loaded: true,
                    enabled: Boolean(s.enabled),
                    namespace: s.namespace || "spBv1.0",
                    rewrite_ndeath_timestamp: Boolean(s.rewrite_ndeath_timestamp),
                    message: "", error: ""
                });
            });
    }

    save = async () => {
        this.setState({saving: true, message: "", error: ""});
        let result;
        try {
            result = await ControlAPI.asyncMakeAPICall("SparkplugControl", {
                action: "set",
                settings: {
                    enabled: Boolean(this.state.enabled),
                    namespace: this.state.namespace,
                    rewrite_ndeath_timestamp: Boolean(this.state.rewrite_ndeath_timestamp)
                }
            }, true);
        } catch (e) {
            this.setState({saving: false, error: "Can't save the Sparkplug settings: " + (e && e.message ? e.message : String(e))});
            return;
        }
        if (result === null) {
            this.setState({saving: false, error: "Can't save the Sparkplug settings: the interface did not answer."});
            return;
        }
        const error = ControlAPI.apiError(result);
        if (error) {
            this.setState({saving: false, error: "Can't save the Sparkplug settings: " + error});
            return;
        }
        const s = result.settings || {};
        this.setState({
            saving: false,
            enabled: Boolean(s.enabled),
            namespace: s.namespace || "spBv1.0",
            rewrite_ndeath_timestamp: Boolean(s.rewrite_ndeath_timestamp),
            message: result.message || "Sparkplug settings saved"
        });
    };

    render() {
        const fieldRow = (field, label, control, helpKey) =>
            <tr>
                <td className="inputScreenLabel"><label htmlFor={field}>{label}:</label></td>
                <td>{control}<HelpButton helpKey={helpKey}/></td>
            </tr>;
        return <div>
            <PageTitle>Sparkplug</PageTitle>
            <div className="inputScreenIntro">
                <p>
                    Sparkplug Aware broker behaviour for the Sparkplug 3.0 topic namespace. When
                    enabled, NBIRTH and DBIRTH messages are republished retained under
                    <code> $sparkplug/certificates/...</code> and NDEATH timestamps can be rewritten
                    to the delivery time. Regular Sparkplug MQTT traffic works with this off.
                </p>
            </div>
            <table className="inputScreenTable">
                <tbody>
                {fieldRow("enabled", "Enabled",
                    <input id="enabled" type="checkbox" name="enabled" checked={this.state.enabled}
                           onChange={e => this.setState({enabled: e.target.checked})}/>,
                    "sparkplug.enabled")}
                {fieldRow("namespace", "Namespace",
                    <input id="namespace" type="text" name="namespace" value={this.state.namespace}
                           onChange={e => this.setState({namespace: e.target.value})}/>,
                    "sparkplug.namespace")}
                {fieldRow("rewrite_ndeath_timestamp", "Rewrite NDEATH timestamp",
                    <input id="rewrite_ndeath_timestamp" type="checkbox" name="rewrite_ndeath_timestamp"
                           checked={this.state.rewrite_ndeath_timestamp}
                           onChange={e => this.setState({rewrite_ndeath_timestamp: e.target.checked})}/>,
                    "sparkplug.rewrite_ndeath_timestamp")}
                </tbody>
            </table>
            <div style={{marginTop: 12}}>
                <button className="inputScreenSaveButton" disabled={!this.state.loaded || this.state.saving}
                        onClick={this.save}>{this.state.saving ? "Saving…" : "Save"}</button>
                {this.state.message && <span style={{marginLeft: 12}}>{this.state.message}</span>}
                {this.state.error && <div style={{marginTop: 8, color: "crimson"}}>{this.state.error}</div>}
            </div>
        </div>;
    }
}
