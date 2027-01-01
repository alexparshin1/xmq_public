import React from "react";
import ControlAPI from "../ControlAPI";
import PageTitle from "../components/PageTitle";
import HelpButton from "../components/HelpButton";

/**
 * MQTT add-ons: analytical topics ($expired/$dropped/$dead), client lifecycle events
 * ($client-events) and broker-declared shared subscriptions.
 */
export default class MqttAddonsScreen extends React.Component {

    state = {
        loaded: false,
        expired_enabled: false,
        dropped_enabled: false,
        dead_enabled: false,
        client_lifecycle_enabled: false,
        lifecycle_identifier: "client-id",
        client_groups: "",
        lifecycle_all_enabled: true,
        lifecycle_remaining_enabled: false,
        declared_shared_subscriptions: "",
        message: "",
        error: "",
        saving: false
    };

    componentDidMount() {
        this.read();
    }

    read() {
        ControlAPI.asyncMakeAPICall("MqttAddonsControl", {action: "get"})
            .then(result => {
                if (!result) {
                    this.setState({error: "Can't load the MQTT add-ons settings: the interface did not answer."});
                    return;
                }
                const error = ControlAPI.apiError(result);
                if (error) {
                    this.setState({error: "Can't load the MQTT add-ons settings: " + error});
                    return;
                }
                const s = result.settings || {};
                this.setState({
                    loaded: true,
                    expired_enabled: Boolean(s.expired_enabled),
                    dropped_enabled: Boolean(s.dropped_enabled),
                    dead_enabled: Boolean(s.dead_enabled),
                    client_lifecycle_enabled: Boolean(s.client_lifecycle_enabled),
                    lifecycle_identifier: s.lifecycle_identifier || "client-id",
                    client_groups: s.client_groups || "",
                    lifecycle_all_enabled: s.lifecycle_all_enabled === undefined ? true : Boolean(s.lifecycle_all_enabled),
                    lifecycle_remaining_enabled: Boolean(s.lifecycle_remaining_enabled),
                    declared_shared_subscriptions: s.declared_shared_subscriptions || "",
                    message: "", error: ""
                });
            });
    }

    save = async () => {
        this.setState({saving: true, message: "", error: ""});
        let result;
        try {
            result = await ControlAPI.asyncMakeAPICall("MqttAddonsControl", {
                action: "set",
                settings: {
                    expired_enabled: Boolean(this.state.expired_enabled),
                    dropped_enabled: Boolean(this.state.dropped_enabled),
                    dead_enabled: Boolean(this.state.dead_enabled),
                    client_lifecycle_enabled: Boolean(this.state.client_lifecycle_enabled),
                    lifecycle_identifier: this.state.lifecycle_identifier,
                    client_groups: this.state.client_groups,
                    lifecycle_all_enabled: Boolean(this.state.lifecycle_all_enabled),
                    lifecycle_remaining_enabled: Boolean(this.state.lifecycle_remaining_enabled),
                    declared_shared_subscriptions: this.state.declared_shared_subscriptions
                }
            }, true);
        } catch (e) {
            this.setState({saving: false, error: "Can't save the MQTT add-ons settings: " + (e && e.message ? e.message : String(e))});
            return;
        }
        if (result === null) {
            this.setState({saving: false, error: "Can't save the MQTT add-ons settings: the interface did not answer."});
            return;
        }
        const error = ControlAPI.apiError(result);
        if (error) {
            this.setState({saving: false, error: "Can't save the MQTT add-ons settings: " + error});
            return;
        }
        const s = result.settings || {};
        this.setState({
            saving: false,
            expired_enabled: Boolean(s.expired_enabled),
            dropped_enabled: Boolean(s.dropped_enabled),
            dead_enabled: Boolean(s.dead_enabled),
            client_lifecycle_enabled: Boolean(s.client_lifecycle_enabled),
            lifecycle_identifier: s.lifecycle_identifier || "client-id",
            client_groups: s.client_groups || "",
            lifecycle_all_enabled: s.lifecycle_all_enabled === undefined ? true : Boolean(s.lifecycle_all_enabled),
            lifecycle_remaining_enabled: Boolean(s.lifecycle_remaining_enabled),
            declared_shared_subscriptions: s.declared_shared_subscriptions || "",
            message: result.message || "MQTT add-ons settings saved"
        });
    };

    render() {
        const fieldRow = (field, label, control, helpKey) =>
            <tr>
                <td className="inputScreenLabel"><label htmlFor={field}>{label}:</label></td>
                <td>{control}<HelpButton helpKey={helpKey}/></td>
            </tr>;
        return <div>
            <PageTitle>MQTT Add-ons</PageTitle>
            <div className="inputScreenIntro">
                <p>
                    Broker-side analytical topics republish expired, dropped and undeliverable
                    messages under <code>$expired/</code>, <code>$dropped/</code> and
                    <code> $dead/</code> with HiveMQ-compatible user properties. Client lifecycle
                    events are published as JSON under <code>$client-events/</code>, filtered by
                    client groups. Declared shared subscriptions queue matching messages before
                    any member subscribes.
                </p>
            </div>
            <table className="inputScreenTable">
                <tbody>
                {fieldRow("expired_enabled", "Publish $expired events",
                    <input id="expired_enabled" type="checkbox" checked={this.state.expired_enabled}
                           onChange={e => this.setState({expired_enabled: e.target.checked})}/>,
                    "mqtt_addons.expired_enabled")}
                {fieldRow("dropped_enabled", "Publish $dropped events",
                    <input id="dropped_enabled" type="checkbox" checked={this.state.dropped_enabled}
                           onChange={e => this.setState({dropped_enabled: e.target.checked})}/>,
                    "mqtt_addons.dropped_enabled")}
                {fieldRow("dead_enabled", "Publish $dead events",
                    <input id="dead_enabled" type="checkbox" checked={this.state.dead_enabled}
                           onChange={e => this.setState({dead_enabled: e.target.checked})}/>,
                    "mqtt_addons.dead_enabled")}
                {fieldRow("client_lifecycle_enabled", "Publish client lifecycle events",
                    <input id="client_lifecycle_enabled" type="checkbox" checked={this.state.client_lifecycle_enabled}
                           onChange={e => this.setState({client_lifecycle_enabled: e.target.checked})}/>,
                    "mqtt_addons.client_lifecycle_enabled")}
                {fieldRow("lifecycle_identifier", "Lifecycle identifier",
                    <select id="lifecycle_identifier" value={this.state.lifecycle_identifier}
                            onChange={e => this.setState({lifecycle_identifier: e.target.value})}>
                        <option value="client-id">client-id</option>
                        <option value="username">username</option>
                    </select>,
                    "mqtt_addons.lifecycle_identifier")}
                {fieldRow("client_groups", "Client groups",
                    <textarea id="client_groups" rows={4} cols={60} value={this.state.client_groups}
                              onChange={e => this.setState({client_groups: e.target.value})}/>,
                    "mqtt_addons.client_groups")}
                {fieldRow("lifecycle_all_enabled", "Publish group 'all'",
                    <input id="lifecycle_all_enabled" type="checkbox" checked={this.state.lifecycle_all_enabled}
                           onChange={e => this.setState({lifecycle_all_enabled: e.target.checked})}/>,
                    "mqtt_addons.lifecycle_all_enabled")}
                {fieldRow("lifecycle_remaining_enabled", "Publish group 'remaining'",
                    <input id="lifecycle_remaining_enabled" type="checkbox" checked={this.state.lifecycle_remaining_enabled}
                           onChange={e => this.setState({lifecycle_remaining_enabled: e.target.checked})}/>,
                    "mqtt_addons.lifecycle_remaining_enabled")}
                {fieldRow("declared_shared_subscriptions", "Declared shared subscriptions",
                    <textarea id="declared_shared_subscriptions" rows={4} cols={60}
                              value={this.state.declared_shared_subscriptions}
                              onChange={e => this.setState({declared_shared_subscriptions: e.target.value})}/>,
                    "mqtt_addons.declared_shared_subscriptions")}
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
