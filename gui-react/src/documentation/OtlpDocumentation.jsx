import React from "react";
import {Link} from "react-router-dom";
import DocumentationPage from "./DocumentationPage";

export default function OtlpDocumentation() {
    return <DocumentationPage page="otlp">
            <section>
            <h4 id="otlp">OpenTelemetry export</h4>

            <p>
                XMQ can push its counters and log lines to an OpenTelemetry collector over
                OTLP/HTTP. It is the push side of observability: the Prometheus listener
                (<Link to="/xmq_doc_prometheus">Prometheus metrics</Link>) is pulled by the
                scraper, this is pushed by the broker, and the two carry the same broker
                counters and host figures. It is off unless enabled, because a broker should not
                reach out to a collector without being asked.
            </p>

            <h4 id="otlp-export">What is exported</h4>

            <p>
                The metrics are the same <code>SystemStatistics</code> and host figures the
                Prometheus endpoint answers, encoded as OTLP metrics: broker counters
                (<code>xmq_broker_*</code>), cluster figures (<code>xmq_cluster_*</code>) and
                host/process figures (<code>xmq_host_*</code>, <code>xmq_process_*</code>). A
                stopped broker pushes <code>xmq_up</code> as <code>0</code> rather than going
                silent, the way the scrape endpoint answers.
            </p>

            <p>
                Each node answers for itself. The resource attributes are <code>service.name</code>
                (<code>xmq</code>), <code>service.version</code> (the broker version) and
                <code>service.instance.id</code> (the node name), so a collector can tell three
                cluster nodes apart; aggregate in the query, not in the broker.
            </p>

            <p>
                The log side, when enabled, pushes the broker's log lines as they are written: the
                line's text is the record body, its syslog priority becomes the OTLP severity
                number and text, and the logger's prefixes (<code>(component)</code>,
                <code>&lt;subject&gt;</code>, <code>[scope]</code>) become record attributes. Only
                lines at or above <code>log_min_priority</code> are sent; the quieter ones stay on
                disk only.
            </p>

            <h4 id="otlp-configure">Configuration</h4>

            <p>
                The exporter is configured on <b>Configuration → OpenTelemetry</b>. Saving
                replaces the exporter at once: no broker restart, and no MQTT client is
                disconnected. The same section can be written in <code>xmq_server.conf</code> when
                the interface is not available:
            </p>

            <pre className="userManualCode">{`"otlp": {
  "enabled": true,
  "endpoint": "http://collector.example:4318",
  "interval_seconds": 60,
  "username": "",
  "password": "",
  "logs_enabled": false,
  "log_min_priority": "info",
  "ca_file": ""
}`}</pre>

            <table className="userManualTable">
                <thead><tr><th>Key</th><th>Meaning</th><th>Default</th></tr></thead>
                <tbody>
                <tr><td><code>enabled</code></td><td>Whether the exporter runs. Also off while the endpoint is empty.</td><td><code>false</code></td></tr>
                <tr><td><code>endpoint</code></td><td>The collector's OTLP/HTTP address, <code>http://</code> or <code>https://</code>.</td><td>empty</td></tr>
                <tr><td><code>interval_seconds</code></td><td>Seconds between two metric pushes; 5 to 86400.</td><td><code>60</code></td></tr>
                <tr><td><code>username</code></td><td>HTTP Basic username; empty means no authentication.</td><td>empty</td></tr>
                <tr><td><code>password</code></td><td>HTTP Basic password; kept as text, see below.</td><td>empty</td></tr>
                <tr><td><code>logs_enabled</code></td><td>Whether log lines are pushed as OTLP log records.</td><td><code>false</code></td></tr>
                <tr><td><code>log_min_priority</code></td><td>Quietest syslog priority sent: <code>debug</code> … <code>panic</code>.</td><td><code>info</code></td></tr>
                <tr><td><code>ca_file</code></td><td>PEM file with the authorities the collector's certificate is checked against; empty means the system trust store.</td><td>empty</td></tr>
                </tbody>
            </table>

            <p>
                The first metric push comes one interval after the exporter starts, not
                immediately. The log side is not on that interval: log lines are flushed on their
                own, within five seconds of being written, whatever <code>interval_seconds</code>
                says. At most 4096 records are queued; when the queue is full the oldest go, and
                the exporter logs a warning naming how many were dropped.
            </p>

            <h4 id="otlp-endpoints">Endpoints and protocol</h4>

            <p>
                The exporter POSTs protobuf-encoded OTLP to two paths under the endpoint's host:
            </p>

            <pre className="userManualCode">{`POST <endpoint>/v1/metrics   ExportMetricsServiceRequest
POST <endpoint>/v1/logs      ExportLogsServiceRequest   (only when logs are enabled)`}</pre>

            <p>
                Both carry <code>Content-Type: application/x-protobuf</code>. With a username and
                password every push also carries <code>Authorization: Basic ...</code>; a username
                requires a password and a password on its own is refused, because it would
                authenticate nobody.
            </p>

            <p>
                <code>https://</code> encrypts the push. The collector's certificate is verified
                against the system trust store, or against the private authority <code>ca_file</code>
                names; verification is never skipped. <code>http://</code> sends the push,
                credentials included, in the clear.
            </p>

            <p>
                The endpoint may name a port; when it does not, 4318 is used. A literal IPv6 address
                is enclosed in square brackets, as in <code>http://[::1]:4318</code>.
            </p>

            <p>
                The endpoint is parsed once when the exporter starts: an endpoint that cannot be
                parsed, or a host it cannot split into an address and a port, leaves the exporter
                inactive rather than throwing into the caller.
            </p>

            <h4 id="otlp-failures">Failure behaviour</h4>

            <p>
                A push that fails - a refused connection, a timeout, a status outside 2xx - is
                logged once for the episode and then every hundredth failure, because a collector
                that stays down would otherwise log once per interval forever. The lines the
                exporter writes for its own failures carry the <code>[OTLP] </code> prefix, and
                lines with that prefix are never pushed back: the self-skip is what keeps a down
                collector from being told about its own downness in a loop. When the collector
                answers again, one line says the export is working.
            </p>

            <h4 id="otlp-password">The password in the configuration file</h4>

            <p>
                Unlike the Prometheus endpoint, which stores a one-way verifier, the OTLP password
                is kept as text, because the collector needs it with every push. The configuration
                interface never sends the password back: the field shows a mask (<code>*****</code>)
                once one is set, and an unchanged mask is sent back unchanged, so saving does not
                clear the password in place. The file itself therefore holds the password in the
                clear - keep it readable only by the broker's owner, or put <code>https://</code> in
                front of the endpoint on a network nobody else is on.
            </p>

            <h4 id="otlp-limits">What it does not do</h4>

            <ul>
                <li>No traces. The extension ABI's observer capabilities are a separate design.</li>
                <li>No alert states: the <code>xmq_alert_*</code> gauges are served by the Prometheus endpoint only, not pushed over OTLP.</li>
                <li>No history in the push: the broker keeps its own metric history in the configuration database (<code>xmq_metric_history</code>, charted on the Dashboard), but only live samples are pushed; the collector's storage is still the long-term history.</li>
                <li>No cluster-wide aggregation or filtering per metric: each node answers for itself, as with the Prometheus listener.</li>
            </ul>
            </section>
    </DocumentationPage>;
}