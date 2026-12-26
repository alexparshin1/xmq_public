# OpenTelemetry export

XMQ can push its counters and log lines to an OpenTelemetry collector over OTLP/HTTP. It is the
push side of observability: the Prometheus listener (`doc/Prometheus.md`) is pulled by the
scraper, this is pushed by the broker, and the two carry the same broker counters and host
figures. It is off unless the configuration enables it.

## What is exported

The metrics are the same `SystemStatistics` and host figures the Prometheus endpoint answers,
encoded as OTLP metrics: broker counters (`xmq_broker_*`), cluster figures (`xmq_cluster_*`) and
host/process figures (`xmq_host_*`, `xmq_process_*`). A stopped broker pushes `xmq_up` as `0`
rather than going silent, the way the scrape endpoint answers.

Each node answers for itself. The resource attributes are `service.name` (`xmq`),
`service.version` (the broker version) and `service.instance.id` (the node name), so a collector
can tell three cluster nodes apart; aggregate in the query, not in the broker.

The log side, when enabled, pushes the broker's log lines as they are written: the line's text is
the record body, its syslog priority becomes the OTLP severity number and text, and the logger's
prefixes (`(component)`, `<subject>`, `[scope]`) become record attributes. Only lines at or above
`log_min_priority` are sent; the quieter ones stay on disk only.

## Configuration

The exporter is configured on the **OpenTelemetry** page of the configuration interface. Saving
replaces the exporter at once: no broker restart, and no MQTT client is disconnected. The same
section can be edited in `xmq_server.conf` when the interface is not available:

```json
"otlp": {
  "enabled": true,
  "endpoint": "http://collector.example:4318",
  "interval_seconds": 60,
  "username": "",
  "password": "",
  "logs_enabled": false,
  "log_min_priority": "info",
  "ca_file": ""
}
```

| Key | Meaning | Default |
|---|---|---|
| `enabled` | Whether the exporter runs. Also off while the endpoint is empty. | `false` |
| `endpoint` | The collector's OTLP/HTTP address, `http://` or `https://`. | empty |
| `interval_seconds` | Seconds between two metric pushes; 5 to 86400. | `60` |
| `username` | HTTP Basic username; empty means no authentication. | empty |
| `password` | HTTP Basic password; kept as text, see below. | empty |
| `logs_enabled` | Whether log lines are pushed as OTLP log records. | `false` |
| `log_min_priority` | Quietest syslog priority sent: `debug`, `info`, `notice`, `warning`, `error`, `critical`, `alert` or `panic`. | `info` |
| `ca_file` | PEM file with the authorities the collector's certificate is checked against; empty means the system trust store. | empty |

The first metric push comes one interval after the exporter starts, not immediately. The log side
is not on that interval: log lines are flushed on their own, within five seconds of being
written, whatever `interval_seconds` says. At most 4096 records are queued; when the queue is
full the oldest go, and the exporter logs a warning naming how many were dropped.

## Endpoints and protocol

The exporter POSTs protobuf-encoded OTLP to two paths under the endpoint's host:

```text
POST <endpoint>/v1/metrics   ExportMetricsServiceRequest
POST <endpoint>/v1/logs      ExportLogsServiceRequest   (only when logs are enabled)
```

Both carry `Content-Type: application/x-protobuf`. With a username and password every push also
carries `Authorization: Basic ...`; a username requires a password and a password on its own is
refused, because it would authenticate nobody.

`https://` encrypts the push. The collector's certificate is verified against the system trust
store, or against the private authority `ca_file` names; verification is never skipped.
`http://` sends the push, credentials included, in the clear.

The endpoint may name a port; when it does not, 4318 is used. A literal IPv6 address is enclosed
in square brackets, as in `http://[::1]:4318`.

The endpoint is parsed once when the exporter starts: an endpoint that cannot be parsed, or a
host it cannot split into an address and a port, leaves the exporter inactive rather than
throwing into the caller.

## Failure behaviour

A push that fails - a refused connection, a timeout, a status outside 2xx - is logged once for
the episode and then every hundredth failure, because a collector that stays down would
otherwise log once per interval forever. The lines the exporter writes for its own failures
carry the `[OTLP] ` prefix, and lines with that prefix are never pushed back: the self-skip is
what keeps a down collector from being told about its own downness in a loop. When the collector
answers again, one line says the export is working.

## The password in the configuration file

Unlike the Prometheus endpoint, which stores a one-way verifier, the OTLP password is kept as
text, because the collector needs it with every push. The configuration interface never sends
the password back: the field shows a mask (`*****`) once one is set, and an unchanged mask is
sent back unchanged, so saving does not clear the password in place. The file itself therefore
holds the password in the clear - keep it readable only by the broker's owner, or put `https://`
in front of the endpoint on a network nobody else is on.

## What it does not do

- No traces. The extension ABI's observer capabilities are a separate design.
- No alert states: the `xmq_alert_*` gauges are served by the Prometheus endpoint only, not
  pushed over OTLP.
- No history in the push: the broker keeps its own metric history in the configuration database
  (`xmq_metric_history`, charted on the Dashboard), but only live samples are pushed; the
  collector's storage is still the long-term history.
- No cluster-wide aggregation or filtering per metric: each node answers for itself, as with
  the Prometheus listener.