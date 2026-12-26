import React from 'react';
import "./InputScreen.css"
import ControlAPI from "../ControlAPI";
import BasicScreen from "./BasicScreen";
import StatPanel, {Gauge, Stat, formatBytes, formatCount, formatDuration} from "../components/StatPanel";
import HistoryChart from "../components/HistoryChart";
import PowerSwitch from "../components/PowerSwitch";
import PageTitle from "../components/PageTitle";
import {errorWindow, serviceWindow} from "../components/MessageWindow";

function displayDatabaseUri(uri) {
    return (uri || "").replace(/^([a-z][a-z0-9+.-]*:\/\/[^:/?#@]*):[^/]*@/i, "$1@");
}

/**
 * Works out per-second rates from a recorded history's counters.
 *
 * The history stores the same totals the live counters do, so a rate here is the difference
 * between two neighbouring samples divided by the seconds between them. A pair of samples where
 * the counter is missing - the broker was stopped between them - or that went backwards - a
 * restart resets the totals - is skipped rather than turned into a wrong rate.
 */
function counterRates(samples, field) {
    const points = [];
    for (let i = 1; i < samples.length; i++) {
        const previous = samples[i - 1];
        const current = samples[i];
        if (previous[field] === undefined || current[field] === undefined) {
            continue;
        }
        const seconds = current.timestamp - previous.timestamp;
        const delta = current[field] - previous[field];
        if (seconds <= 0 || delta < 0) {
            continue;
        }
        points.push([current.timestamp, delta / seconds]);
    }
    return points;
}

/** A history field taken straight as one point per sample, e.g. CPU percents or queue depths. */
function gaugePoints(samples, field) {
    return samples
        .filter(sample => sample[field] !== undefined)
        .map(sample => [sample.timestamp, sample[field]]);
}

/**
 * Dashboard.
 *
 * The node's vital signs and the controls that are about this node alone: starting and stopping the
 * MQTT server, and reading the mode, the storage and the Configuration DB. Changing the mode is not
 * one of them - Start cluster, Join cluster and Leave cluster on the Cluster Configuration page are
 * the one way it changes, so the two screens cannot disagree about how a node becomes a cluster member.
 *
 * The interface is served from outside the server, so it stays up while the server is stopped - which
 * is what makes it possible to correct a configuration that prevents the server from starting at all.
 */
export default class DashboardScreen extends BasicScreen {
    state = {
        running: null,      // null until the first status reply: "unknown" is not "stopped"
        version: "",
        message: "",        // why the server is not running, when it was asked to start
        busy: false,
        cleanStart: null,   // null until read: "not known" is not "no", and this one guards a database
        statistics: null,   // last GetStatistics reply
        rates: null,        // messages per second, worked out between polls
        pollSeconds: 10,
        cluster: null,      // last ClusterControl reply: the mode and what it works against
        historyHours: 24,   // window the history charts ask over; at least 24 h is the item's floor
        history: null,      // last GetMetricsHistory reply
        alerts: null,       // last GetAlerts reply: the states of the node's rules
    }

    componentDidMount() {
        this.refreshStatus();
        this.readStatistics();
        this.readCluster();
        this.readHistory();
        this.readAlerts();
        this.startPolling();
    }

    componentWillUnmount() {
        this.stopPolling();
    }

    startPolling() {
        this.stopPolling();
        this.timer = setInterval(() => {
            // Skipped while the tab is in the background: an open dashboard nobody is looking at
            // should not keep asking, nor keep a session alive by doing so.
            if (document.visibilityState === "visible") {
                this.readStatistics();
                this.readAlerts();
                this.sendAction("status");
                if (this.state.cleanStart === null) {
                    // Only while it is still unknown: the read on arrival did not get through,
                    // and without it the clean-start warning cannot be offered at all.
                    this.readPersistence();
                }
            }
        }, this.state.pollSeconds * 1000);
    }

    stopPolling() {
        if (this.timer) {
            clearInterval(this.timer);
            this.timer = null;
        }
    }

    setPollSeconds(pollSeconds) {
        this.setState({pollSeconds: pollSeconds}, () => this.startPolling());
    }

    /**
     * Reads the counters, and works out per-second rates from the change since the last read.
     *
     * The server reports totals since it started, which say how much has happened but not how
     * busy it is now. The difference between two reads is what answers that, and it can only be
     * taken here, where the previous read is remembered.
     */
    readStatistics() {
        ControlAPI.asyncMakeAPICall("GetStatistics", {}, true)
            .then(result => {
                if (!result || ControlAPI.apiError(result)) {
                    return;
                }
                const now = Date.now();
                const previous = this.state.statistics;
                let rates = null;
                if (previous && previous.broker && result.broker) {
                    const seconds = (now - previous.readAt) / 1000;
                    // A restart resets the counters; a negative difference means the totals are
                    // not comparable, so no rate is claimed rather than a wrong one shown.
                    const delta = (field) => result.broker[field] - previous.broker[field];
                    if (seconds > 0 && delta("messages_publish_received") >= 0 && delta("messages_publish_sent") >= 0) {
                        rates = {
                            // Publishes, not packets. The all-message counters include the
                            // acknowledgements, so a QoS 1 publish shows up twice in them - once
                            // going out and once as the PUBACK coming back - and the rate reads
                            // as double what was actually published.
                            received: delta("messages_publish_received") / seconds,
                            sent: delta("messages_publish_sent") / seconds,
                            packetsIn: delta("messages_received") / seconds,
                            packetsOut: delta("messages_sent") / seconds,
                            bytesIn: delta("bytes_received") / seconds,
                            bytesOut: delta("bytes_sent") / seconds
                        };
                    }
                }
                result.readAt = now;
                this.setState({statistics: result, rates: rates || this.state.rates});
            });
    }

    refreshStatus() {
        this.sendAction("status");
        this.readPersistence();
    }

    /**
     * Reads whether starting the server would clear this node's persisted state.
     *
     * Read fresh rather than remembered: persistence can be changed - in another tab, or by
     * another person - between this page loading and Start being pressed.
     *
     * Quietly, because nobody asked for it: this page is where signing in leads, and it makes
     * this read on arrival. A failure here is not worth a window over the screen - it only means
     * the warning below cannot be offered, and the read is made again with the next poll.
     */
    readPersistence() {
        return ControlAPI.asyncMakeAPICall("PersistenceControl", {action: "get"}, true)
            .then(data => {
                if (!data || !data.persistence) {
                    return null;
                }
                const persistence = data.persistence;
                const cleanStart = persistence.enabled === true && persistence.clean_start === true;
                this.setState({cleanStart: cleanStart});
                return cleanStart;
            });
    }

    /**
     * Reads the recorded history for the selected window, and the history settings beside it.
     *
     * Quietly, like the other reads of this page: a node with history switched off answers with
     * nothing to chart, which is not news worth a window over the screen. The read is made on
     * arrival and again with the polls of the window, so the charts move as the node records;
     * the history is per-node by decision, so this is this node's own record.
     */
    readHistory() {
        return Promise.all([
            ControlAPI.asyncMakeAPICall("GetMetricsHistory", {hours: this.state.historyHours}, true),
            ControlAPI.asyncMakeAPICall("HistoryControl", {action: "get"}, true)
        ]).then(([history, settings]) => {
            // Absent, the node has never been asked about its history: the charts say what was
            // recorded and nothing else. Present, its "enabled" says whether a sampler is
            // running, which is what separates an off switch from a gap in the record.
            const enabled = settings && settings.result && settings.result.success === true &&
                            settings.settings && settings.settings.enabled === true;
            if (!history || ControlAPI.apiError(history)) {
                this.setState({history: null, historyEnabled: enabled === true});
                return;
            }
            this.setState({
                history: Array.isArray(history.samples) ? history.samples : [],
                historyEnabled: enabled === true
            });
        });
    }

    setHistoryHours(hours) {
        this.setState({historyHours: hours}, () => this.readHistory());
    }

    /**
     * Reads the states of the node's alert rules.
     *
     * Quietly, like the other reads of this page: a node with no rules answers with an empty
     * list, which is not news worth a window over the screen. The read is made on arrival and
     * again with the polls, so an alert that fires or clears shows up without a reload.
     */
    readAlerts() {
        return ControlAPI.asyncMakeAPICall("GetAlerts", {}, true)
            .then(result => {
                if (!result || ControlAPI.apiError(result)) {
                    return;
                }
                this.setState({alerts: Array.isArray(result.alerts) ? result.alerts : []});
            });
    }

    /**
     * Reads the cluster mode and what it works against.
     *
     * Quietly, and with the same rule as the other reads of this page: a failure only means the
     * mode cannot be shown, which is not worth a window over the screen.
     */
    readCluster() {
        return ControlAPI.asyncMakeAPICall("ClusterControl", {action: "get"}, true)
            .then(result => {
                if (!result || ControlAPI.apiError(result)) {
                    return null;
                }
                this.setState({cluster: result});
                return result;
            });
    }

    /**
     * Starts the server, asking first and offering to discard the stored state.
     *
     * Stop keeps persistent sessions; a start with the tick set clears this node's state before
     * restoring anything. Asking every time is the point: a start reads as a pause, and what it
     * does to queued messages has to be visible at the moment it is pressed rather than decided
     * by a setting somewhere else. The tick starts as the configured clean_start, and the answer
     * applies to this start alone - the setting is not changed.
     */
    startServer() {
        // Read now rather than trusted from arrival: the setting may have been changed since the
        // page was opened, here or by somebody else, and it decides what the tick starts as.
        this.readPersistence().then(async cleanStart => {
            if (cleanStart === null) {
                errorWindow("The Clean start setting could not be read, so it is unclear what " +
                             "starting the server would do to this node's stored sessions and queued " +
                             "messages. Try again.");
                return;
            }
            const answer = await serviceWindow({cleanByDefault: cleanStart});
            if (!answer.confirmed) {
                return;
            }
            this.sendAction("start", {clean_state: answer.clean});
        });
    }

    /**
     * Stops the server, asking whether the stored state should go with it.
     *
     * A stop keeps the sessions and their queued messages, which is what makes stop-then-start a
     * pause. A broker being taken out for good is the case where they should not be kept, and it
     * is a decision made at the moment of stopping rather than by a setting.
     */
    stopServer() {
        // No read of the setting: a stop keeps the state unless the tick says otherwise, and the
        // tick starts clear. Nothing has to be known to ask.
        serviceWindow({stop: true}).then(answer => {
            if (!answer.confirmed) {
                return;
            }
            this.sendAction("stop", {clean_state: answer.clean});
        });
    }

    /**
     * Sends a server control action and folds the reply into the state.
     * @param {string} action  One of "status", "start", "stop".
     * @param {Object} extra   Further request fields, e.g. the start's clean_start answer.
     */
    sendAction(action, extra) {
        // Only a start or a stop is "working". The periodic status read is background noise, and
        // marking the page busy for it meant a click that happened to land while a poll was in
        // flight was dropped in silence - a switch that does nothing, with nothing to explain it.
        const background = action === "status";
        const done = background ? {} : {busy: false};
        if (!background) {
            this.setState({busy: true});
        }

        // Quiet when it is the timer asking: a missed poll is not news, and the switch shows the
        // state as unknown until one gets through. Starting and stopping are asked for by hand
        // and say so when they fail.
        ControlAPI.asyncMakeAPICall("ServerControl", Object.assign({action: action}, extra || {}), background)
            .then(result => {
                if (result === null) {
                    // The call did not get through. What the server is doing is now unknown, and
                    // saying so beats leaving the last answer on screen as though it still held.
                    this.setState({...done, running: null});
                    return;
                }
                const error = ControlAPI.apiError(result);
                if (error) {
                    this.setState({...done, message: error});
                    return;
                }
                ControlAPI.setServerVersion(result.version);
                this.setState({
                    ...done,
                    running: result.running === true,
                    version: result.version || this.state.version,
                    // A start that did not happen explains itself here rather than in a popup:
                    // the reason usually needs reading twice and acting on.
                    message: result.message || "",
                    // The counters belong to the server that has just gone or just arrived, so
                    // the rates worked out from them mean nothing across the change.
                    rates: background ? this.state.rates : null
                });

                if (!background) {
                    // Read again at once rather than waiting for the next poll: otherwise a
                    // stopped server goes on showing its broker figures for up to a minute,
                    // which reads as though the stop did not take.
                    this.readStatistics();
                }
            });
    }

    render() {
        const {running, version, message, busy} = this.state;
        // The node name belongs beside the version: the screen looks the same on every node, and
        // this is what says which one is being looked at. It comes with the cluster state, which
        // carries it whether the server is running or not - the settings know it either way.
        const nodeName = this.state.cluster && this.state.cluster.this_node
            ? this.state.cluster.this_node.name
            : "";

        return <div className="InputScreen">
            <PageTitle>Dashboard</PageTitle>

            <fieldset>
                <legend>MQTT broker</legend>

                <div style={{display: "flex", alignItems: "center", gap: "24px", margin: "10px 0"}}>
                    <PowerSwitch running={running}
                                 busy={busy}
                                 onStart={() => this.startServer()}
                                 onStop={() => this.stopServer()}/>
                    {(nodeName || version)
                        ? <div style={{color: "#666"}}>
                            {nodeName ? <>node <b>{nodeName}</b></> : null}
                            {nodeName && version ? "  ·  " : null}
                            {version ? "version " + version : null}
                        </div>
                        : null}
                </div>

                {/* Said in words as well as by the switch: "the broker is stopped" and "the
                    process is gone" are different states on this page, and a switch position is
                    not enough to tell them apart. */}
                <div style={{margin: "6px 0", color: "#444"}}>
                    {running === null
                        ? "The broker's state is not known yet: no answer has come back from the server."
                        : (running
                            ? "The MQTT broker is serving. Clients can connect and the bridge links are up."
                            : "The MQTT broker is stopped: its listeners are closed and clients are disconnected. " +
                              "The process itself is still running, which is what serves this page - Start brings " +
                              "the broker back.")}
                </div>

                {message
                    ? <div style={{color: "#c62828", margin: "8px 0", whiteSpace: "pre-wrap"}}>{message}</div>
                    : null}

                <p style={{color: "#666", fontSize: "0.9em", maxWidth: "46em"}}>
                    Stopping the broker closes every MQTT listener and disconnects its clients; this
                    interface stays available, because it runs in the same process and outside the
                    broker. Configuration can be changed while the broker is stopped &mdash; it is
                    saved straight away and applied when the broker is started again.
                </p>
            </fieldset>

            {this.renderCluster()}

            {this.renderAlerts()}

            {this.renderHistory()}

            {this.renderPanels()}
        </div>;
    }

    /**
     * The recorded history as charts: this node's own figures over a window the reader picks.
     *
     * The live panels below answer "how busy is it now"; these answer "what happened", and they
     * do it from the file the node writes, so a window that reaches past a stop still shows what
     * the node recorded before it stopped.
     */
    renderHistory() {
        const {history, historyHours, historyEnabled} = this.state;

        return <fieldset>
            <legend>Metrics history</legend>

            <div style={{display: "flex", alignItems: "center", gap: "8px", margin: "4px 0 10px"}}>
                <span style={{color: "#888", fontSize: "0.85em"}}>Window:</span>
                <select value={historyHours}
                        onChange={event => this.setHistoryHours(parseInt(event.target.value))}
                        aria-label="History window">
                    <option value={6}>6 hours</option>
                    <option value={24}>24 hours</option>
                    <option value={72}>72 hours</option>
                </select>
                <span style={{color: "#888", fontSize: "0.85em"}}>
                    {historyEnabled
                        ? "This node records its figures once a minute; the record survives a stop."
                        : "Metric history is switched off on this node, so nothing is recorded."}
                </span>
            </div>

            {history === null
                ? <div style={{color: "#888"}}>Reading the history&hellip;</div>
                : (history.length === 0
                    ? <div style={{color: "#888"}}>
                        {historyEnabled
                            ? "No samples in this window yet: the first is taken within a minute of the node recording."
                            : "Nothing recorded: switch history on in the node's configuration to chart it."}
                      </div>
                    : <div style={{display: "flex", flexWrap: "wrap", gap: "12px"}}>
                        <HistoryChart title="CPU"
                                      series={[
                                          {label: "Whole machine", colour: "#1565c0",
                                           points: gaugePoints(history, "cpu_percent_total")},
                                          {label: "XMQ process", colour: "#c62828",
                                           points: gaugePoints(history, "cpu_percent_process")}
                                      ]}
                                      format={value => `${value.toFixed(0)}%`}
                                      note="Percent of one core's worth for the process, of the whole machine for the total."/>

                        <HistoryChart title="Memory"
                                      series={[
                                          {label: "In use", colour: "#6a1b9a",
                                           points: gaugePoints(history, "memory_used")},
                                          {label: "XMQ process", colour: "#ef6c00",
                                           points: gaugePoints(history, "memory_used_by_process")}
                                      ]}
                                      format={formatBytes}
                                      note="Memory the machine holds in use, and what the XMQ process itself takes."/>

                        <HistoryChart title="Clients connected"
                                      series={[
                                          {label: "Clients", colour: "#2e7d32",
                                           points: gaugePoints(history, "clients_connected")}
                                      ]}
                                      format={formatCount}
                                      note="Absent while the broker was stopped at the sample's moment."/>

                        <HistoryChart title="Publishes per second"
                                      series={[
                                          {label: "In", colour: "#1565c0",
                                           points: counterRates(history, "publish_received")},
                                          {label: "Out", colour: "#00838f",
                                           points: counterRates(history, "publish_sent")},
                                          {label: "Dropped", colour: "#c62828",
                                           points: counterRates(history, "publish_dropped")}
                                      ]}
                                      format={value => value >= 100 ? value.toFixed(0) : value.toFixed(1)}
                                      note="Worked out between neighbouring samples; a restart's counter reset skips a pair."/>

                        <HistoryChart title="Queues"
                                      series={[
                                          {label: "Send", colour: "#ef6c00",
                                           points: gaugePoints(history, "queue_send")},
                                          {label: "Delivery", colour: "#6a1b9a",
                                           points: gaugePoints(history, "queue_delivery")}
                                      ]}
                                      format={formatCount}
                                      note="Work waiting inside the broker at each sample."/>
                    </div>)}
        </fieldset>;
    }

    renderCluster() {
        const cluster = this.state.cluster;
        if (!cluster) {
            return null;
        }

        return <fieldset>
            <legend>Cluster</legend>

            <div className="inputScreenRow">
                <label className="inputScreenLabel">Mode:</label>
                <span>{cluster.enabled === true ? "Cluster" : "Standalone"}</span>
                <span className="inputScreenHint">
                    {cluster.enabled === true
                        ? "This node works with " + (cluster.redis_uri || "no storage") +
                          " and the Configuration DB " + (displayDatabaseUri(cluster.database_uri) || "—") + "."
                        : "A standalone node keeps its state to itself."}
                </span>
            </div>

            <p style={{color: "#666", fontSize: "0.9em", maxWidth: "46em"}}>
                The mode is changed on the Cluster Configuration page, where a node starts a cluster,
                joins one, or leaves it; this page only shows what the node is.
            </p>
        </fieldset>;
    }

    /**
     * The node's alert rules as they stand: which are firing, and on what.
     *
     * A rule that is firing says so in one line each, with the value that made it fire and the
     * condition it breached; a node with no rules or none firing says nothing here at all - an
     * empty alert list is the normal state, not a gap to explain.
     */
    renderAlerts() {
        const alerts = this.state.alerts;
        if (!alerts || alerts.length === 0) {
            return null;
        }

        const firing = alerts.filter(alert => alert.firing === true);
        if (firing.length === 0) {
            return null;
        }

        return <fieldset style={{borderColor: "#c62828"}}>
            <legend style={{color: "#c62828"}}>Active alerts</legend>

            {firing.map(alert =>
                <div key={alert.rule} style={{margin: "4px 0"}}>
                    <span style={{fontWeight: "bold", color: "#c62828"}}>{alert.rule}</span>
                    {" — "}
                    <span>{alert.metric} {alert.condition} {alert.threshold}</span>
                    {alert.value !== undefined && alert.value !== null &&
                        <span>, measured {alert.value}</span>}
                    {alert.since !== undefined && alert.since !== null &&
                        <span>, since {new Date(alert.since * 1000).toLocaleTimeString()}</span>}
                </div>
            )}

            <p style={{color: "#666", fontSize: "0.9em", maxWidth: "46em", marginTop: "8px"}}>
                The rules are configured on this node; an alert fires when its condition holds for
                the rule's duration, and clears when the condition stops holding.
            </p>
        </fieldset>;
    }

    renderPanels() {
        const {statistics, rates, pollSeconds} = this.state;
        if (!statistics) {
            return <p style={{color: "#888"}}>Reading statistics&hellip;</p>;
        }

        const broker = statistics.broker;
        const host = statistics.host;
        const redis = statistics.redis;

        return <>
            <div style={{display: "flex", alignItems: "center", gap: "8px", margin: "14px 0 6px"}}>
                <span style={{fontWeight: "bold"}}>Statistics</span>
                <span style={{color: "#888", fontSize: "0.85em"}}>refreshed every</span>
                <select value={pollSeconds}
                        onChange={event => this.setPollSeconds(parseInt(event.target.value))}>
                    <option value={10}>10 seconds</option>
                    <option value={30}>30 seconds</option>
                    <option value={60}>1 minute</option>
                </select>
            </div>

            <div style={{display: "flex", flexWrap: "wrap", gap: "12px"}}>
                <StatPanel title="Broker"
                           note={broker ? null : "The server is stopped, so it holds no counters."}>
                    {broker
                        ? <>
                            <Stat label="Clients connected" value={formatCount(broker.clients_connected)}/>
                            <Stat label="Peak clients" value={formatCount(broker.clients_maximum)}/>
                            <Stat label="Topics" value={formatCount(broker.subscriptions)}
                                  hint="Topics the server knows, including its own $SYS topics"/>
                            <Stat label="Retained messages" value={formatCount(broker.messages_retained)}/>
                            <Stat label="Stored messages" value={formatCount(broker.messages_stored)}
                                  hint="Retained messages plus messages held in session queues"/>
                            <Stat label="Dropped publishes" value={formatCount(broker.messages_publish_dropped)}/>
                            <Stat label="Broker up" value={formatDuration(broker.uptime_seconds)}
                                  hint="Since the broker was last started. Stopping it and starting it
                                        again begins at zero; the process below is not restarted."/>
                        </>
                        : <Stat label="Clients connected" value="—"/>}
                </StatPanel>

                <StatPanel title="Queues"
                           note={broker
                                 ? "Work waiting inside the broker, sampled once a second. Counters above say what it has done; these say whether it is keeping up."
                                 : "The server is stopped."}>
                    {broker
                        ? <>
                            <Stat label="Receive" value={formatCount(broker.queue_receive)}
                                  hint="Sessions handed over by the reactor and not yet read"/>
                            <Stat label="Send" value={formatCount(broker.queue_send)}
                                  hint="Sessions with messages waiting to go out"/>
                            <Stat label="Delivery" value={formatCount(broker.queue_delivery)}
                                  hint="Fan-out tasks waiting for a delivery worker"/>
                        </>
                        : <Stat label="Receive" value="—"/>}
                </StatPanel>

                <StatPanel title="Throughput"
                           note={rates ? null : "Rates appear once two readings have been taken."}>
                    {broker
                        ? <>
                            <Stat label="Publishes in"
                                  value={rates ? `${rates.received.toFixed(1)}/s` : "—"}
                                  hint="Worked out from the change between readings"/>
                            <Stat label="Publishes out"
                                  value={rates ? `${rates.sent.toFixed(1)}/s` : "—"}/>
                            <Stat label="Packets in"
                                  value={rates ? `${rates.packetsIn.toFixed(1)}/s` : "—"}
                                  hint="Every MQTT packet, acknowledgements included"/>
                            <Stat label="Packets out"
                                  value={rates ? `${rates.packetsOut.toFixed(1)}/s` : "—"}/>
                            <Stat label="Bytes in"
                                  value={rates ? `${formatBytes(rates.bytesIn)}/s` : "—"}/>
                            <Stat label="Bytes out"
                                  value={rates ? `${formatBytes(rates.bytesOut)}/s` : "—"}/>
                            <Stat label="Total publishes in" value={formatCount(broker.messages_publish_received)}/>
                            <Stat label="Total publishes out" value={formatCount(broker.messages_publish_sent)}/>
                        </>
                        : <Stat label="Messages in" value="—"/>}
                </StatPanel>

                <StatPanel title="Host">
                    {host
                        ? <>
                            <Gauge fraction={host.cpu_percent_total / 100}
                                   caption="CPU, whole machine"
                                   detail={`${host.cpu_percent_total.toFixed(1)}%`}/>
                            {/* Drawn on the same scale as the machine above - a share of the
                                whole host - so the two bars can be read against each other. The
                                figure beside it stays in the familiar form, where 400% means
                                four cores' worth, as top reports it.

                                Without a core count - an older server, which does not report one -
                                the bar falls back to a share of a single core. That over-reads on
                                a multi-core host, but a bar that moves and overstates is worth
                                more than one that sits at zero looking broken. */}
                            <Gauge fraction={host.cpu_percent_process /
                                             (100 * (host.cpu_cores || 1))}
                                   caption="CPU, XMQ"
                                   detail={host.cpu_cores
                                               ? `${host.cpu_percent_process.toFixed(1)}% of ${host.cpu_cores} cores`
                                               : `${host.cpu_percent_process.toFixed(1)}% (core count unknown)`}/>
                            <Gauge fraction={host.memory_total ? host.memory_used / host.memory_total : 0}
                                   caption="Memory in use"
                                   detail={`${formatBytes(host.memory_used)} of ${formatBytes(host.memory_total)}`}/>
                            <Stat label="Memory available"
                                  value={formatBytes(host.memory_available)}
                                  hint="What a new workload could claim, including reclaimable cache"/>
                            <Stat label="Memory, XMQ" value={formatBytes(host.memory_used_by_process)}/>
                            <Stat label="XMQ process up" value={formatDuration(host.process_uptime_seconds)}
                                  hint="The process that runs both the broker and this interface.
                                        Stopping the broker does not restart it - the process is what
                                        serves this page while the broker is stopped."/>
                        </>
                        : <Stat label="CPU" value="—"/>}
                </StatPanel>

                {redis
                    ? <StatPanel title="Redis"
                                 note={redis.is_local === false
                                           ? "Disk is not shown: Redis is on another host, where this machine's figures would not apply."
                                           : (redis.disk_total ? null : "Redis did not report where its database lives, so disk is not shown.")}>
                        <Stat label="Connection"
                              value={redis.connected ? "Connected" : "Not connected"}/>
                        <Stat label="Host" value={redis.host || "—"}/>
                        <Stat label="Keys" value={formatCount(redis.keys)}/>
                        <Stat label="Memory in use" value={formatBytes(redis.used_memory)}/>
                        <Stat label="Memory peak" value={formatBytes(redis.used_memory_peak)}/>
                        {redis.disk_total
                            ? <Gauge fraction={1 - redis.disk_available / redis.disk_total}
                                     caption="Database filesystem"
                                     detail={`${formatBytes(redis.disk_available)} free of ${formatBytes(redis.disk_total)}`}/>
                            : null}
                    </StatPanel>
                    : null}
            </div>
        </>;
    }
}
