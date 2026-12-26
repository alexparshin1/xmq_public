import React from "react";
import "./InputScreen.css";
import "./AlertsScreen.css";
import ControlAPI from "../ControlAPI";
import BasicScreen from "./BasicScreen";
import PageTitle from "../components/PageTitle";
import HelpButton from "../components/HelpButton";
import {errorWindow, informationWindow} from "../components/MessageWindow";

/**
 * The figures an alert rule may watch, in the names the configuration and the event log use.
 *
 * The same list the WSDL restricts AlertRule.metric to; the unit is what the threshold is
 * compared in, which is the unit the history records and the Prometheus endpoint reports.
 */
/// Seconds between two alert evaluations; a rule's duration may not be shorter.
const CHECK_INTERVAL_SECONDS = 5;

const METRICS = [
    {value: "clients_connected", label: "Clients connected", unit: "count"},
    {value: "publish_received_rate", label: "Publishes received", unit: "per second"},
    {value: "publish_sent_rate", label: "Publishes sent", unit: "per second"},
    {value: "publish_dropped_rate", label: "Publishes dropped", unit: "per second"},
    {value: "queue_send", label: "Send queue depth", unit: "messages"},
    {value: "queue_delivery", label: "Delivery queue depth", unit: "messages"},
    {value: "cpu_percent_total", label: "Host CPU, whole machine", unit: "percent"},
    {value: "cpu_percent_process", label: "XMQ server process CPU", unit: "percent of one core"},
    {value: "memory_used", label: "Memory in use", unit: "bytes"},
    {value: "memory_available", label: "Memory available", unit: "bytes"},
    {value: "memory_used_by_process", label: "Memory, XMQ process", unit: "bytes"}
];

/**
 * A rule as the form edits it: threshold and duration are strings while being typed, and the
 * row key keeps React from confusing two rows after one is removed.
 */
function ruleFromServer(rule, key)
{
    return {
        key: key,
        name: rule.name || "",
        metric: rule.metric || "cpu_percent_total",
        condition: rule.condition || "above",
        threshold: (rule.threshold === undefined || rule.threshold === null) ? "" : String(rule.threshold),
        duration_seconds: (rule.duration_seconds === undefined || rule.duration_seconds === null)
            ? String(CHECK_INTERVAL_SECONDS) : String(rule.duration_seconds)
    };
}

/**
 * The states GetAlerts answered with, keyed by rule name for the row that carries the rule.
 */
function statesByName(reply)
{
    const states = {};
    if (reply && Array.isArray(reply.alerts)) {
        for (const alert of reply.alerts) {
            if (alert && alert.rule) {
                states[alert.rule] = alert;
            }
        }
    }
    return states;
}

/**
 * Alerts screen: the node's threshold rules and whether each is firing now.
 *
 * The settings match the Alerts type in xmq.wsdl and the xmq_node row that holds them. The
 * rules are evaluated on this node every 5 seconds against the same figures the metrics history
 * records; a firing rule shows on the Dashboard and in the Prometheus alert gauges. Saving
 * replaces the rule set at once, so an edit needs no broker restart.
 */
export default class AlertsScreen extends BasicScreen {
    state = {
        enabled: false,
        rules: [],
        states: {},
        active: false,
        nextKey: 1
    };

    componentDidMount() {
        this.load();
    }

    load() {
        return Promise.all([
            ControlAPI.asyncMakeAPICall("AlertControl", {action: "get"}),
            ControlAPI.asyncMakeAPICall("GetAlerts", {})
        ]).then(([result, states]) => {
            const error = result ? ControlAPI.apiError(result) : "No reply from the server";
            if (error) {
                errorWindow("Can't read the alert rules: " + error);
                return;
            }
            if (!result.settings) {
                return;
            }
            const rules = (result.settings.rules || []).map((rule, index) => ruleFromServer(rule, index + 1));
            this.setState({
                enabled: result.settings.enabled === true,
                rules: rules,
                active: result.active === true,
                nextKey: rules.length + 1,
                states: statesByName(states)
            });
        });
    }

    /**
     * Refreshes the firing states without touching the rules being edited.
     */
    loadStates() {
        return ControlAPI.asyncMakeAPICall("GetAlerts", {}).then(states => {
            this.setState({states: statesByName(states)});
        });
    }

    updateRule(key, field, value) {
        this.setState(previous => ({
            rules: previous.rules.map(rule => rule.key === key ? {...rule, [field]: value} : rule)
        }));
    }

    addRule() {
        this.setState(previous => ({
            nextKey: previous.nextKey + 1,
            rules: [...previous.rules, {
                key: previous.nextKey,
                name: "",
                metric: "cpu_percent_total",
                condition: "above",
                threshold: "",
                duration_seconds: String(CHECK_INTERVAL_SECONDS)
            }]
        }));
    }

    removeRule(key) {
        this.setState(previous => ({rules: previous.rules.filter(rule => rule.key !== key)}));
    }

    save() {
        for (const rule of this.state.rules) {
            if (rule.threshold === "" || Number.isNaN(Number(rule.threshold))) {
                errorWindow("Each alert rule needs a numeric threshold.", "Alert rules");
                return Promise.resolve(false);
            }
            const duration = Number(rule.duration_seconds);
            if (rule.duration_seconds === "" || Number.isNaN(duration) ||
                !Number.isInteger(duration) || duration < CHECK_INTERVAL_SECONDS) {
                errorWindow("Each alert rule needs a duration of at least " +
                            CHECK_INTERVAL_SECONDS + " seconds.", "Alert rules");
                return Promise.resolve(false);
            }
        }

        const settings = {
            enabled: this.state.enabled,
            rules: this.state.rules.map(rule => ({
                name: rule.name,
                metric: rule.metric,
                condition: rule.condition,
                threshold: Number(rule.threshold),
                duration_seconds: parseInt(rule.duration_seconds, 10)
            }))
        };

        return ControlAPI.asyncMakeAPICall("AlertControl", {action: "set", settings})
            .then(result => {
                if (result === null) {
                    return false;
                }
                const error = ControlAPI.apiError(result);
                if (error) {
                    errorWindow("Can't change the alert rules: " + error);
                    return false;
                }
                const saved = result.settings || settings;
                const savedRules = saved.rules || [];
                const rules = savedRules.map((rule, index) => ruleFromServer(rule, index + 1));
                this.setState({
                    enabled: saved.enabled === true,
                    rules: rules,
                    active: result.active === true,
                    nextKey: rules.length + 1
                }, () => this.loadStates());

                const count = savedRules.length;
                let message;
                if (result.active === true) {
                    message = "Watching " + count + " alert rule" + (count === 1 ? "" : "s") + ".";
                } else if (saved.enabled === true && count === 0) {
                    message = "Alert rules are enabled, but no rules are configured: nothing is watched.";
                } else {
                    message = "Alert rules saved; nothing is being watched.";
                }
                informationWindow(message, "Alert rules");
                return true;
            });
    }

    renderRuleStatus(rule) {
        const state = this.state.states[rule.name];
        if (!state) {
            return <span className="alertsStatusQuiet">—</span>;
        }
        if (state.firing) {
            const since = state.since !== undefined && state.since !== null
                ? new Date(state.since * 1000).toLocaleTimeString() : "";
            const value = state.value !== undefined && state.value !== null ? "measured " + state.value : "";
            return <span className="alertsStatusFiring" title={[value, since && "since " + since].filter(Boolean).join(", ")}>
                firing
            </span>;
        }
        return <span className="alertsStatusOk">ok</span>;
    }

    render() {
        const {enabled, rules, active} = this.state;

        return <div>
            <PageTitle>Alerts</PageTitle>

            <div className="inputScreenIntro">
                <p>
                    Threshold rules over the same figures the metrics history records and the
                    Prometheus endpoint answers with, evaluated on this node every 5 seconds. A
                    rule that breaches its condition for its duration fires an alert, shown on the
                    Dashboard and in the Prometheus alert gauges; firing writes a warning to the
                    log and clearing writes an info line. The duration must be at least the
                    5-second check interval. It is off unless enabled here.
                </p>
                <p>
                    The rules are local to this node and stored in its row in the configuration
                    database (<code>xmq_node</code>); the configuration file never carries them.
                    A rule whose figure is not measured - a broker counter while MQTT is stopped -
                    stays quiet and clears if it was firing.
                </p>
                {active
                    ? <p>Watching {rules.length} alert rule{rules.length === 1 ? "" : "s"}.</p>
                    : <p>{enabled
                        ? "Alert rules are enabled, but no rules are configured: nothing is watched."
                        : "Not watching alerts."}</p>}
            </div>

            <fieldset>
                <legend>Rules</legend>
                {this.renderCheckBox("Enabled", "enabled", "alerts.enabled")}

                <table className="alertsRulesTable">
                    <thead>
                    <tr>
                        <th>Name <HelpButton helpKey="alerts.rules.name"/></th>
                        <th>Metric <HelpButton helpKey="alerts.rules.metric"/></th>
                        <th>Condition <HelpButton helpKey="alerts.rules.condition"/></th>
                        <th>Threshold <HelpButton helpKey="alerts.rules.threshold"/></th>
                        <th>Duration, seconds <HelpButton helpKey="alerts.rules.duration_seconds"/></th>
                        <th>Status</th>
                        <th/>
                    </tr>
                    </thead>
                    <tbody>
                    {rules.length === 0 &&
                        <tr>
                            <td colSpan="7" className="alertsStatusQuiet">No rules configured.</td>
                        </tr>}
                    {rules.map((rule, index) =>
                        <tr key={rule.key}>
                            <td>
                                <input aria-label={`Rule ${index + 1} name`} name="name" type="text"
                                       value={rule.name}
                                       onChange={event => this.updateRule(rule.key, "name", event.target.value)}/>
                            </td>
                            <td>
                                <select aria-label={`Rule ${index + 1} metric`} name="metric"
                                        value={rule.metric}
                                        onChange={event => this.updateRule(rule.key, "metric", event.target.value)}>
                                    {METRICS.map(metric =>
                                        <option key={metric.value} value={metric.value}>
                                            {metric.label} ({metric.unit})
                                        </option>)}
                                </select>
                            </td>
                            <td>
                                <select aria-label={`Rule ${index + 1} condition`} name="condition"
                                        value={rule.condition}
                                        onChange={event => this.updateRule(rule.key, "condition", event.target.value)}>
                                    <option value="above">above</option>
                                    <option value="below">below</option>
                                </select>
                            </td>
                            <td>
                                <input aria-label={`Rule ${index + 1} threshold`} name="threshold"
                                       type="number" step="any" className="alertsNumberInput"
                                       value={rule.threshold}
                                       onChange={event => this.updateRule(rule.key, "threshold", event.target.value)}/>
                            </td>
                            <td>
                                <input aria-label={`Rule ${index + 1} duration seconds`} name="duration_seconds"
                                       type="number" min={CHECK_INTERVAL_SECONDS} step="1"
                                       className="alertsNumberInput"
                                       value={rule.duration_seconds}
                                       onChange={event => this.updateRule(rule.key, "duration_seconds", event.target.value)}/>
                            </td>
                            <td className="alertsStatusCell">{this.renderRuleStatus(rule)}</td>
                            <td>
                                <button type="button" className="alertsRemoveButton"
                                        aria-label={`Remove rule ${index + 1}`}
                                        onClick={() => this.removeRule(rule.key)}>
                                    Remove
                                </button>
                            </td>
                        </tr>)}
                    </tbody>
                </table>

                <div className="inputScreenRow">
                    <button type="button" className="inputScreenSaveButton inputScreenActionButton"
                            onClick={() => this.addRule()}>
                        Add rule
                    </button>
                </div>
            </fieldset>

            <div className="inputScreenRow">
                <label className="inputScreenLabel"/>
                <button type="button" className="inputScreenSaveButton" onClick={() => this.save()}>
                    Save
                </button>
            </div>
        </div>;
    }
}
