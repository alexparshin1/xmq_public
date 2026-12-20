# Plan: close the feature gap with Mosquitto

Purpose: a prioritised list of features Mosquitto 2.x has and XMQ lacks, ordered by practical
value to XMQ users. Each item says what it is, where it would land in the XMQ code, and roughly
how large the work is.

Excluded on purpose: BSD/kqueue (already done), traffic modification via plugins (not planned),
Sparkplug, TLS key logging, a libmosquitto-style C client library, pluggable persistence backends.

Release mapping (internal, this document): the plan is delivered in **one release, XMQ 1.2.2**.
The separate 1.2.3 was dropped: the four items that were planned for it are small enough to land
with the rest, and shipping one complete release is worth more than two partial ones. The order
below is by value still, not by release: the last four build on the first four, so they come after
them in the work, not in a later version.

- **1.2.2** — PROXY protocol, listener-level security options, systemd watchdog, duplicate-message
  control and zero-length client IDs, TLS-PSK, will delay interval, bridge options parity,
  `xmq_rr`.
- **1.2.2, second pass** — the remaining Mosquitto configuration surface: global resource limits,
  Server Keep Alive, per-listener connection and TLS limits, bridge backoff and address lists,
  `tls_version`/CRL, process and configuration-file options, file-based accounts. See the section
  "Second pass" at the end of this document; it joins the same release, for the same reason.

## How the estimates below turned out

Written after all eight items shipped (2026-12-09), because the estimates were the one part of this
document that proved wrong, and wrong in the same direction every time.

The plan said roughly two weeks: a week for the four 1.2.2 items and a week for the four 1.2.3
ones. The work took about **25 hours** of agent time - three to four working days - measured from
the commits and the session record, not instrumented. Every item was delivered; the split between
the two releases was dropped when the second four turned out to fit with the first.

| Item | Planned | Actual | Size of the change | What dominated |
| --- | --- | --- | --- | --- |
| PROXY protocol | 1–2 weeks | ~3 h | 21 files, +1075 | The v2 parser and its malformed-input tests; a peek in SPTK |
| Listener-level security | 1–2 weeks | ~3 h | 19 files, +1654 | Per-listener resolution replacing one global policy; tests |
| Systemd watchdog | 1 day | ~2 h | 10 files, +1066 | The unit file and the executor; little of it is code |
| Duplicate control | a few days | ~4.5 h | 15 files, +927 | A test that looked like a broker bug for an hour; then moving the takeover behind authentication |
| TLS-PSK | ~1 week | ~5.5 h | 19 files, +838 (two repos) | Three SPTK guards that silently disabled PSK; the rest was plumbing |
| Will delay interval | small-to-medium | ~2.5 h | 6 files, +334 | Session-expiry interaction; one self-inflicted deadlock in the timer |
| Bridge options | small-to-medium | ~2.5 h | 11 files, +362 | Finding that the client never announced its own Receive Maximum |
| `xmq_rr` | small | ~2 h | 14 files, +770 | Writing the brief and reviewing what came back |

What the numbers say, in the form useful for the next plan:

- **A planned human-day is worth about three agent hours** on work of this shape. The ratio held
  across all eight items: the plan's 80 hours became 25.
- **The variation is in the unknowns, not the size.** `xmq_rr` is 770 lines in two hours; TLS-PSK
  is 838 in five and a half, because the second one had a foreign API whose behaviour had to be
  discovered. Lines of diff say nothing; unverified API behaviour says everything.
- **Review is part of the estimate, not extra.** Three of the eight items had a real defect found
  in review - the takeover before authentication, the timer cancel deadlock, the missing Receive
  Maximum. They cost one to two hours of the total and would have cost far more after a release.
- **What these hours exclude**: full test runs (nine minutes each, several per item), time waiting
  for background runs, and any human review or decision time.

For planning, size the items in unknowns rather than days: a field plumbed end to end is one
unknown and one to two hours; new behaviour on the wire is three to five unknowns and three to five
hours; anything touching an API this codebase does not already use is unbounded until it has been
read, and should be estimated only after that reading.

---

## 1. PROXY protocol (v1 and v2) — 1.2.2

**Mosquitto:** a listener can be configured with `proxy_protocol` and reads real client IP, port
and TLS info from a preceding PROXY header, even behind a TCP load balancer.

**Why it matters:** without it, every XMQ node behind an L4/L7 balancer or NAT sees the balancer's
address, not the device's. That breaks IP-based ACLs, per-source rate limiting, connection
whitelists, cluster diagnostics, and audit trails. It is the most requested thing in the list for
production deployments.

**Where it lands:**

- `server/ClientSession/ClientConnection.cpp` / `SocketWriteBuffer` path — the point where a TCP
  connection is accepted and its peer address is known. The PROXY header must be parsed and
  consumed *before* the MQTT handshake starts; until then the socket is unencrypted and the broker
  must not treat it as an MQTT client.
- `CListener` (generated from `service/CListener.h`, `xmq.wsdl`) — a new `proxy_protocol` field
  (`none|v1|v2`), threaded through `server/Settings/ListenerManager`, the JSON config
  (`xmq_server.conf`), and the web-interface listener editor.
- Address substitution: the real peer address must reach the client session so that ACLs,
  `whitelist`, `$SYS` reporting and the audit log all see the true source. Check whether anything
  today assumes `peer address == socket peer` (e.g. statistics in `server/HostMetrics.cpp`).

**Sizing:** medium. Parsing PROXY v1 is a few dozen lines; v2 (TLV, including SSL blocks) is
harder and must reject malformed headers (see the Mosquitto CVEs for v2 — duplicate SSL_CN,
non-UTF-8 strings — treat them as security-relevant input validation). TLS handshake must start
*after* the PROXY header when the listener is TLS, which touches the handshake ordering in the
connection setup. **Actual: about three hours**, 21 files and 1075 lines including tests.

**Test plan:** unit tests for v1/v2 parsing (valid, truncated, oversized, duplicate fields);
integration test with a fake proxy that sends the header; a docker-compose setup with HAProxy
for one end-to-end check.

---

## 2. Listener-level security options — 1.2.2

**Mosquitto:** with `per_listener_settings` (now replaced by listener-scoped options in 2.1) each
listener independently controls `allow_anonymous`, `password_file`, `acl_file`, `psk_file`,
`clientid_prefixes`, `auto_id_prefix`, `allow_zero_length_clientid`, and which MQTT protocol
versions are accepted (`accept_protocol_versions`).

**Why it matters:** XMQ has one global `allow_anonymous` and one global authentication/ACL model.
A typical deployment wants: an internal trusted listener (anonymous-free, full ACLs) plus an
edge listener for untrusted devices. Today that is impossible — every listener inherits the same
rules. The per-listener MQTT version limit also lets a broker refuse legacy 3.1 clients on a
specific port without disabling them everywhere.

**Where it lands:**

- `CListener` / `xmq.wsdl` — new optional fields per listener: `allow_anonymous`,
  `protocol_versions` (e.g. `"3,4,5"`), `clientid_prefixes`, `allow_zero_length_clientid`,
  `auto_id_prefix`.
- `server/Settings/ListenerManager` — store and apply per listener; `Settings.cpp` currently
  resolves `allow_anonymous` once globally (line ~627) — that resolution must move per listener.
- `server/ClientSession/ClientSession.cpp` — the CONNECT/ACK handling reads the resolved
  authentication model; it must consult the listener the connection arrived on. This is the
  delicate part: the session currently assumes one model.
- `server/Settings/AclRules` — ACL evaluation may need to know which listener a session came
  from, or the rules stay global (acceptable for a first iteration).

**Sizing:** medium. The config plumbing is mechanical (same shape as `threads`, `whitelist`
today). The risk is concentrated in ClientSession: per-connection authentication decisions and
the anonymous check. **Actual: about three hours**, 19 files and 1654 lines, documentation and the
web UI fields included.

**Migration:** default values must preserve today's behaviour exactly (global `allow_anonymous`
applies to all listeners unless overridden). No user action required.

---

## 3. Systemd watchdog — 1.2.2

**Mosquitto:** 2.1 adds `WatchdogSec` support via `sd_notify` — the broker tells systemd it is
alive, and if it hangs, systemd kills and restarts it.

**Why it matters:** XMQ ships `.deb`/`.rpm` packages for systemd hosts. A hung broker (deadlock,
stuck Redis write, starved thread) currently survives until something external notices. Watchdog
support turns "hang" into "automatic restart with evidence in the journal". It is cheap: a few
lines plus one package change.

**Where it lands:**

- A small addition to `server/main.cpp` / `CXmqServiceBase` (or a `service/`-level helper):
  open the systemd notification socket (`NOTIFY_SOCKET`), send `READY=1` once the broker is
  accepting, then a periodic `WATCHDOG=1` ping from a lightweight background timer.
- `CMakeLists.txt` / packaging: add `WatchdogSec=30` (and `Restart=on-failure`,
  `RestartSec=5`) to the unit files in `packages/` / `msi/` / the `.service` templates; guard the
  code so it is a no-op outside systemd (plain `sd_notify` with `NOTIFY_SOCKET` unset is a no-op,
  which is exactly the behaviour we want).

**Sizing:** small. **Actual: about two hours**, most of it the unit file. Watch for two pitfalls:
the ping must come from a thread that cannot be blocked by a stuck listener, and the interval
must be shorter than `WatchdogSec` with margin.

---

## 4. Duplicate-message control and zero-length client IDs — 1.2.2

**Mosquitto:** `allow_duplicate_messages` (default `true` in 2.1) lets the operator reject QoS>0
retransmissions; `allow_zero_length_clientid false` + `auto_id_prefix` force unique client IDs
instead of the silent "session taken over" kick.

**Why it matters:** duplicate delivery on retransmission is a classic source of confusing reports
("the broker sent it twice"). And duplicate client IDs silently evict sessions — operators learn
about it from missing data, not errors. Both are small, self-contained, and answer a real support
ticket.

**Where it lands:**

- `server/ServerLimits` (the `max_packet_size`-style limits structure) — two new booleans,
  plumbed through `Settings.cpp` JSON, the web UI, and `ClusterStore` so cluster nodes agree.
- `server/ClientSession/ClientSession.cpp` — on CONNECT/RECONNECT, check zero-length client ID
  and duplicate-ID policy; on publish, apply the duplicate policy (MQTT 5 has the `dup` flag and
  the `idempotent` property to key on).

**Sizing:** small. **Actual: about four and a half hours** for both policies together, 927 lines -
and half of that was a test that looked like a broker bug and was not.

---

## 5. TLS-PSK — 1.2.2

**Mosquitto:** `psk_file` with `identity:key` lines and `use_identity_as_username`.

**Why it matters:** constrained devices that cannot carry X.509 certificates (battery sensors,
LPWAN gateways) often use PSK. XMQ currently hard-excludes PSK ciphers (`!PSK` in the SSL socket
cipher string) and has no PSK configuration path at all.

**Where it lands:** `common/SocketFactory` (cipher string and PSK identity callback via
`SSL_CTX_set_psk_*`), `Settings` (a PSK section or per-listener `psk_file`), `AclRules`
(map identity → username for authorization), `CListener` (enable PSK per listener).

**Sizing:** medium. OpenSSL PSK is a known API; the work is config plumbing, the cipher-string
interaction, and the mapping of PSK identity onto the XMQ account/ACL model. **Actual: about five
and a half hours** across two repositories. The estimate was right in shape and wrong in where the
time would go: the parsing and the callbacks were quick, and three SPTK guards that quietly made a
configured key set unusable took the rest.

---

## 6. Will Delay Interval — 1.2.2

**Mosquitto:** `will_delay_interval` — publish the will later instead of immediately, which lets
a cleanly-disconnecting client's will not fire, and lets a broker survive a brief disconnect.

**Why it matters:** lower priority for XMQ because XMQ has a different recovery model (Redis
persistence, session expiry), but some operators expect it and its absence is a compatibility
gap for users migrating from Mosquitto configs.

**Where it lands:** `server/ClientSession/ClientSession.cpp` (the will path around line 1644,
`getLastWillMessage`) — a delay timer instead of immediate delivery; a setting in
`ServerLimits`/`Settings` + web UI + `ClusterStore`.

**Sizing:** small-to-medium. The tricky part is interaction with session expiry and reconnection
(a will must not fire for a client that came back — Mosquitto had CVEs here, so copy the fixed
behaviour, not the broken one). **Actual: about two and a half hours**, including a deadlock of my
own making in the session timer: clearing the deadline re-armed the timer, and cancelling an event
that is already firing waits for the thread running it.

---

## 7. Bridge options parity — 1.2.2

**Mosquitto:** `bridge_receive_maximum`, `bridge_session_expiry_interval`,
`bridge_tls_use_os_certs`, improved reconnection backoff.

**Why it matters:** XMQ has bridges; these three options are MQTT-5 bridge tuning that improves
behaviour on flaky links and removes the need for manual CA management on bridges.

**Where it lands:** `server/Bridge/` (Bridge.cpp, BridgeSubscriber.cpp) and the bridge config
schema (`CBridge`, `service/`-generated, web UI).

**Sizing:** small-to-medium per option; the OS-cert-store one is trivial, the MQTT-5 ones need
care with session state. **Actual: about two and a half hours** for all three. One of them,
`bridge_receive_maximum`, exposed that the MQTT client never announced a Receive Maximum of its
own.

---

## 8. Client tools — 1.2.2

**Mosquitto:** `mosquitto_rr` (request/response), `mosquitto_passwd`, `mosquitto_ctrl` (dynamic
management), `mosquitto_sub --message-rate/--latency`.

**Why it matters:** `xmq_pub`/`xmq_sub` cover publish/subscribe, but there is no request/response
tool (handy for testing shared subscriptions and retained-message semantics) and no passwd-style
password management tool (users are managed through the web UI or API today).

**Where it lands:** `utilities/` — a new `xmq_rr` client alongside `xmq_pub`/`xmq_sub` is the
highest-value piece; a `xmq_passwd`-like tool is optional given the web interface exists.

**Sizing:** small for `xmq_rr` (reuse `UtilityClient`), small for a password tool. **Actual: about
two hours** for `xmq_rr`, more than half of it the brief and the review of what a delegated model
returned.

---

## Suggested order

1. **PROXY protocol** (done) — blocks real deployments behind load balancers; security-relevant parsing.
2. **Listener-level security** (done) — unblocks multi-tenant / trusted-vs-edge listener setups.
3. **Systemd watchdog** (done) — cheapest, and directly improves package quality on Linux.
4. **Duplicate-message control + zero-length client ID handling** (done) — small, high support value.
5. **TLS-PSK** (next) — needs the listener scoping from item 2, which is in place.
6. **Will Delay Interval** and **bridge options** — parity items.
7. **`xmq_rr`** — nice-to-have tooling.

Items 1–3 are independent and can start in parallel; item 5 should wait for item 2.

## Release split

Everything above ships as **1.2.2**. There is no 1.2.3: the four later items are small enough to
land with the rest, and one complete release is worth more than two partial ones. TLS-PSK still
comes after listener-level security in the work, because it needs per-listener enablement.

---

# Second pass: what remains after the first eight

Written 2026-12-09, after a source-verified comparison with `mosquitto.conf(5)` 2.1.x (the
comparison itself is `reports/Mosquitto vs XMQ Capabilities.md`). The first eight items closed the
protocol and listener gaps. What remains is mostly resource bounding and the single-node
configuration surface: things Mosquitto needs because it is one process reading one file, which an
XMQ broker reads from JSON and manages at runtime.

This pass continues **1.2.2** and does not open 1.2.3. The release is not cut, and the argument
that dropped the first 1.2.3 applies unchanged: one complete release is worth more than two
partial ones. The numbering continues from the first pass.

Sizing follows the lesson of the retrospective above: count unknowns, not days. "One field
plumbed end to end" is one unknown and one to two hours; behaviour on the wire is three to five.

## 9. Process-wide limits: memory, clients, connections, default expiry

**Mosquitto:** `memory_limit`, `global_max_clients` (sessions, offline included),
`global_max_connections` (currently connected), `persistent_client_expiration` (a default for
persistent clients), `message_size_limit` (publish payload).

**Why it matters:** XMQ bounds a session, not the process. To be precise about what is and is not a
gap: `max_queued_messages`/`max_queued_bytes` in Mosquitto are **per client**, and XMQ already
matches them with `queue_limits.max_size`/`max_bytes` (`common/BaseClientSession.cpp:105,126`),
defaults aside. What XMQ lacks is the process-wide half — no heap ceiling, no global counters, and
no default expiry for detached sessions — so many slow consumers, or one very large retained set,
can still grow the broker until the host's OOM killer notices.

**Where it lands:**

- `service/CServerLimits.h` (and `service/CXMqWSDL.cpp` regenerated) — `memory_limit`,
  `global_max_clients`, `global_max_connections`, `persistent_client_expiration`,
  `message_size_limit`.
- `server/Settings/Settings.cpp` — defaults, JSON and the web-interface form; `ClusterStore` so
  cluster nodes agree on the caps, as the duplicate-message flags already do.
- Connection refusal in the accept/CONNECT path for the two global counters, and a broker-wide
  default deadline for detached sessions where `ClientSession::scheduleExpiration()` currently has
  none.
- **The memory ceiling is the design decision of this item, and it is taken.** Mosquitto wraps the
  allocator; wrapping `operator new` in a code base this size is a large change and is not the one
  to make. `memory_limit` will bound **broker-managed message bytes** — the payload and topic bytes
  of messages held in session queues, where the growth that causes OOM comes from — and the
  documentation will say in those words that it is not process RSS and not the retained store. The
  counting lives in `MessageQueue`, which already sums exactly these bytes per queue
  (`base/MessageQueue.h:146`), and is summed broker-wide by a small sink the queues report to.
- `message_size_limit` is optional here: the payload check before enqueue plus the MQTT 5
  implementation-specific reason code is a small, separate change.

**Sizing:** the largest item of the pass — four or five unknowns; the memory accounting is now
bounded by the decision above. The counters, the default expiry and the payload check are small.

**Done when:** with `global_max_connections: 100`, the 101st concurrent connection is refused and
the log says why; a session with no Session Expiry Interval is dropped after
`persistent_client_expiration`; a flood of queued messages stops growing the broker's accounted
memory at `memory_limit` and the drop is visible in `$SYS`/statistics; `xmq_server --check-config`
accepts the new keys and rejects a negative one.

**Briefs:** the item is split in two, because the counters and the ceiling have different risks and
one can be reviewed without the other — `tasks/process-limits.md` (clients, connections, default
persistent expiry) and `tasks/memory-limit.md` (the accounting and the ceiling).

**Delivered** in `230f7e1`, together with item 10; the cluster settings row and its tests followed in
`tasks/persist-server-limits.md`.

## 10. Server Keep Alive and `max_keepalive`

**Mosquitto:** `max_keepalive` caps the keepalive a client may request, and the broker returns a
Server Keep Alive property so the client uses the capped value.

**Why it matters:** it is the cheapest protection against a client that asks for a ten-minute
keepalive and then disappears, and the protocol property is already in the enum —
`Property::ServerKeepAlive` exists at `base/Property.h:42` and no server code sets it. Every other
MQTT 5 limit is already announced in `connectAckProperties()` (`server/Server.cpp:1568-1588`).

**Where it lands:** `CServerLimits.h` (`max_keepalive`), `server/Server.cpp` (add the property to
the CONNACK builder; clamp the value), `ClientSession` (the keepalive timer uses the clamped
interval, and a client that exceeds it is disconnected).

**Sizing:** one or two unknowns; the smallest item in the pass and the most visible on the wire.

**Done when:** a client connecting with keepalive 600 against `max_keepalive 60` receives
`ServerKeepAlive=60` in CONNACK and is disconnected after 90 s of silence; a test asserts both.

**Brief:** `tasks/max-keepalive.md`.

**Delivered** in `230f7e1`, with item 9.

## 11. Listener connection limit

**Mosquitto:** `max_connections` per listener.

**Why it matters:** listener-level security (item 2) lets an edge listener face untrusted devices,
but nothing bounds how many of them arrive. Today `service/CListener.h` has no such field and no
enforcement.

**Where it lands:** `CListener`/WSDL, `server/Settings/ListenerManager`, the accept path on the
listener's socket (refuse with a log line and close before CONNECT), the listener editor in the UI.

**Sizing:** one unknown. The trap is where the refusal happens: too early and the listener's
statistics do not count it, too late and a session object has already been built.

**Done when:** with `max_connections: 2`, a third concurrent connection is closed and the
listener's log says why; two connect normally.

**Delivered** in `74c8540`, with one decision that differs from the text above. The refusal happens
at CONNECT, not in the accept path: over the limit, the broker answers with server busy (MQTT 5) or
server not available (3.1.1) — the pair the process-wide limits use — where closing the socket
before CONNECT tells the client nothing and leaves no count in the statistics. The trap named in the
sizing survives in another form: the count is raised and lowered in
`ClientSession::registerConnectedClient`/`closeSession()`, the one pair that runs exactly once per
connection, and a takeover that arrives on a different listener has its own test because the count
has to move with the session.

## 12. Per-listener TLS material

**Delivered** in `cdb2625` with one decision recorded there: a listener that names no TLS pair of its
own inherits the global `cafile`, `crlfile` and `verify_depth`, so policy-only fields work without a
certificate per listener.

**Mosquitto:** `certfile`, `keyfile`, `cafile`, `crlfile`, `dhparamfile`, `tls_version`,
`require_certificate` and PSK options are listener-scoped.

**Why it matters:** XMQ loads one `SSLKeys` set for the whole broker (`server/Server.cpp:574-640`)
and every `MQTT+SSL`/`MQTT+WSS` listener shares it. Two listeners cannot present different
certificates, which is what a trusted internal port and an edge port normally need.

**Where it lands:** optional per-listener TLS fields in `CListener` (the same shape as
`CSSLKeys`, so `crlfile` and `identity_field` become per-listener with the rest); a map from
listener id to `SSLKeys` built in `loadSslKeys`; the `MQTT+SSL`/`MQTT+WSS` branch in
`createMqttListeners` picks the listener's set and falls back to the global one; the UI and JSON.
The CONNECT-time policy in `Server::handleConnectMessage` already reads
`sslKeysControl("get", ...)` — it must read the connecting listener's set, not the global one.

**Sizing:** three unknowns — schema, loading, and the fallback rule that keeps existing
configurations byte-for-byte equivalent in behaviour (the global set stays the default).

**Done when:** two TLS listeners with different certificates serve their own certificate, verified
with `openssl s_client -connect host:port` producing different subjects; a configuration without
per-listener files behaves as before.

## 13. Bridge: backoff, address lists, protocol version, limits

**Mosquitto:** `restart_timeout`, several addresses with round-robin, `bridge_protocol_version`,
`bridge_max_packet_size`, per-bridge keepalive and TLS options.

**Why it matters:** the bridge is XMQ's wide-area link. Its retry is a compile-time 500 ms → 30 s
(`server/Bridge/Bridge.cpp:31,37,184`), it has one address, and it always speaks MQTT 5
(`:319`). A flaky link, a remote that only speaks 3.1.1, and a packet-size ceiling are the three
things an operator cannot express today.

**Where it lands:** `service/CBridge.h` + WSDL (`restart_timeout`, `addresses` list,
`protocol_version`, `max_packet_size`, `keepalive`), the reconnect loop, the `connect()` call, and
the bridge editor.

**Sizing:** four unknowns; round-robin across addresses is a state machine on top of the existing
single-address loop, so keep the list order deterministic and rotate only on failure first.

**Done when:** a bridge configured with two addresses and protocol 4 connects to the second when
the first refuses, logs both attempts, and presents MQTT 3.1.1 in CONNECT; a test asserts the
version byte and the failover.

**Delivered.** The bridge entry gained five options, all optional, so a configuration written before
them behaves exactly as it did: `restart_timeout` (seconds; fixed wait instead of the built-in
500 ms doubling to 30 s), `addresses` (further `host:port` entries of the same remote, tried after
`host_port` in order, rotating only on a failed attempt and keeping the address that worked, each
failover logged with both addresses at Notice), `protocol_version` (3, 4 or 5, default 5),
`keepalive` (seconds, 0 disables it) and `max_packet_size` (announced as the MQTT 5 Maximum Packet
Size). The client grew one parameter for the last one (`ConnectParameters::m_maxPacketSize`, sent
in CONNECT beside Receive Maximum), and the origin-node mark and the MQTT 5 options are now sent
only when the bridge speaks MQTT 5 - before, the CONNECT was always 5. The reconnect schedule is a
static `Bridge::reconnectInterval()` so a test can check it without sleeping through it. The editor
on the Bridges page and the field help carry all five. Verified: `BridgeOptionsTests` fails over
from a closed port to the live one, sees protocol 4 as `MqttV311` on the remote, and reads back
keep alive 7 and Maximum Packet Size 1024 from the remote's session; `ConfigurationFileTests`
round-trips the address array and the four scalars through the file and refuses an address that is
not `host:port`; the existing in/out/inout and TLS bridge tests stay green.

**`round_robin` — decided 2026-12-19, closed as `round_robin true`.** The capability report's
claim that Mosquitto "rotates between addresses on every attempt" was wrong: its `round_robin
true` is exactly what XMQ's list does (in order, rotating only on a failed attempt, the working
address sticks). The only unmatched piece is the `round_robin false` default's return to the main
address — periodic attempts back to the first address while connected to a secondary. No XMQ
deployment asks for it, and implementing it would add a state the bridge does not have; the
decision is recorded in `reports/Mosquitto vs XMQ Capabilities.md` §3.

**Split clean-session (`local_cleansession`/`remote_cleansession`) — not a parity item.** XMQ's
`clean_session` sets the bridge's remote session only (`server/Bridge/Bridge.cpp:462`). The local
half of Mosquitto's option would mean a new entity: local persistence for a down bridge, so
messages published to an unreachable remote are queued and delivered on recovery. That is new
behaviour, not a second flag, and it is tracked as a feature candidate under item 22 below.

## 22. Bridge local persistence (feature candidate, not parity)

**Status: proposed 2026-12-19, not scheduled.**

Mosquitto's `local_cleansession false` keeps the bridge's local connection state so a bridge that
loses its remote does not lose what was published to it meanwhile; XMQ's bridge has no local
session at all. The useful XMQ shape is: a per-bridge queue for outgoing messages while the remote
is down (bounded, dropped oldest or refused on the publish side — a decision to make), drained on
reconnect, and reported in `$SYS`. It would close the "bridge down loses messages" gap that is
real for both products. Sizing: one to two unknowns — where the queue lives (session queue vs a
bridge-local one) and how its bound interacts with `queue_limits`. Needs its own brief before any
work starts.

## 14. TLS protocol floor (and DH parameters)

**Mosquitto:** `tls_version` as the minimum (`tlsv1.2` or `tlsv1.3`), `dhparamfile`.

**Why it matters:** the protocol floor is hard-wired in SPTK and differs by direction — TLS 1.1 for
the server context (`sptk5/code/src/sputil/net/SSLContext.cpp:145`), TLS 1.2 for client trust
(`:167`) — so a deployment cannot refuse TLS 1.1 on the listener, nor require 1.3. CRL is *not*
part of this item: `ssl_keys.crlfile` and `identity_field` are enforced at CONNECT by
`server/CertificateIdentity.cpp`; only their per-listener scoping belongs to item 12.

**Where it lands:** SPTK `SSLContext` (accept `minVersion`/`maxVersion` in the constructor or a
setter, two call sites), `CSSLKeys`/`ssl_keys` JSON (`tls_version`, optionally `dhparamfile`), the
UI. `tls_engine`/`tls_keyform` stay out.

**Sizing:** two unknowns across two repositories; the SPTK API is the risk, not the plumbing.

**Done when:** `tls_version: "1.3"` makes a TLS 1.2 handshake fail and a 1.3 handshake succeed
(`openssl s_client -tls1_2` vs `-tls1_3`), and `tls_version: "1.2"` refuses a TLS 1.1 client; a
configuration without the setting behaves exactly as today.

**Delivered** without the SPTK change the sizing anticipated, because 1.2.2 is pinned to SPTK
5.6.24 and its version is not raised: the floor is set on the SSL context SPTK already caches for
the broker's keys (`Server::applyTlsFloor`, `Server::enforceTlsFloor`), and re-applied when that
cache replaces the context after a certificate change. The accept path compares the context
identity and costs one atomic read once the floor is in place. `dhparamfile` is not included —
OpenSSL selects its own DH parameters, and there is no operator-facing reason to ship a file of
them. Pre-shared key clients are TLS 1.2 only, so `tls_version: "1.3"` and PSK are mutually
exclusive; the key page's help says so.

## 15. Process and configuration-file options

**Mosquitto:** `pid_file`, `user`/`group` (privilege drop), `include_dir`, `bind_interface`,
`sys_interval`, `set_tcp_nodelay`.

**Why it matters:** packaging and operations: a pid file for supervisors that want one, a
privilege drop for a broker started as root, split configuration files, and a `$SYS` interval that
is currently fixed at 1 s (`server/SystemStatistics.cpp:281-290`). `bind_interface` and
`set_tcp_nodelay` are smaller: the first is a bind by device name, the second is a latency/energy
trade-off XMQ currently decides for the operator (always on, `server/Server.cpp:1680`).

**Where it lands:** `ServerCommandLine` (`--pid-file`), `main.cpp` (write it after daemon setup,
remove on exit), the configuration loader (`include_dir`, resolved before typed validation so a
file can override), `CServerLimits` (`sys_interval`), and a `--user`/`--group` option that
`setgid`/`setuid`s after sockets and files are open.

**Sizing:** mostly mechanical, three unknowns; the privilege drop is the careful one — every file
the broker will ever open must be open, or owned, before the change.

**Done when:** the pid file exists while the broker runs and is gone after a clean stop;
`include_dir` merges a second file and `--check-config` reports the merged result; `sys_interval:
5` changes the `$SYS` publish timestamps; running as root with `--user` switches the process UID
(checked in `/proc/<pid>/status`).

**Delivered.** `include_dir` merges JSON objects key by key, includes override the main file, a
relative path is resolved beside it, and the key survives the rewrite the broker performs when
the rest of the configuration lives in the node's row. `--pid-file` writes the id after every
command that exits immediately has returned and removes it from a destructor, so a start that
fails after writing leaves no file. `--user`/`--group` drop privileges in `OSService` right after
the listeners, log and storage connections are open, group before user, and verify what the
kernel did; the account must be able to write the configuration and log directories.
`sys_interval` is read by the scan thread between passes, so a change through the limits page
takes effect without a restart. `bind_interface` resolves the interface's IPv4 address once at
start and binds listeners whose `bind_ip` is empty or `0.0.0.0`; a missing address stops the start
and names the interface. `set_tcp_nodelay` became a `Server::tuneSocket` override, and the
duplicate `TCP_NODELAY`/`blockingMode(false)` calls in `handleConnectMessage` are gone - two
syscalls per connection that changed nothing, and the second place a Nagle decision could
disagree with the first. That also closes item 1 of the 1.2.3 plan ahead of time.

Verified on the home machine: pid file present while serving and absent after SIGTERM;
`include_dir` override visible after a load and through `--check-config`; `$SYS/broker/uptime`
delivered 5 messages in 7 s at `sys_interval: 2` and 8 at `1`; a listener with no `bind_ip` bound
`127.0.0.1` for `bind_interface: "lo"`; `strace -e setsockopt` showed no `TCP_NODELAY` with
`set_tcp_nodelay: false` and exactly one with `true`; running as root with `--user nobody
--group nogroup` left `Uid:`/`Gid:` 65534 in `/proc/<pid>/status`, and starting as a normal user
with `--user` refused with "requires starting as root".

## 16. File-based accounts and a password tool

**Mosquitto:** `password_file` written by `mosquitto_passwd`, `acl_file` in a text format.

**Why it matters:** automation without the UI, and migration that does not need the import screen.
XMQ already has more of this than the first survey suggested: `--users-file`
(`server/ServerCommandLine.cpp:55`, loaded by `Settings::loadUsersUnlocked`),
`--set-password <account> <password>` for a one-line change (`server/main.cpp:366`), and a one-time
Mosquitto **import** of password files (`PasswordImport`, `$7$` PBKDF2, plaintext and legacy
hashes) and ACL/dynamic-security files (`PermissionsImport`), exposed through the control API
(`server/ControlService.cpp:895,1367`) and the import screen.

What is still missing is the tool that does the editing without running the broker — create, add,
delete, list — and the live file the broker re-reads on SIGHUP, which is how a Mosquitto deployment
rotates an account without a restart.

**Where it lands:** a new `xmq_passwd` utility in `utilities/` that reuses `PasswordHash` and
accepts the same formats as `PasswordImport` (`-c` to create, `-b` for a batch, `-D` to delete);
the users-file loader gaining a SIGHUP re-read, with the same plan/conflict rules the importer
already uses. Do not write a second parser.

**Sizing:** two unknowns, now that the formats and the hashing exist; the tool is a thin shell over
code that is already tested.

**Done when:** `xmq_passwd -c users.txt alice` then `xmq_passwd users.txt bob` produces a file the
broker accepts, and a client authenticating as `bob` connects; deleting `bob` from the file and
sending SIGHUP disconnects that client or refuses its next CONNECT without a broker restart; a
Mosquitto-style `$7$` file is still accepted.

**Delivered, in the shape the code has now.** The sketch above assumed the users file is the live
source, and by 1.2.2 it is not: `Settings::userDatabaseUriUnlocked()` answers with a database
always - the configured `database_uri`, or SQLite `xmq_users.db` beside the configuration - and the
users file is only a migration source, renamed `.hide` once its accounts are in. A tool writing a
second live file would be a second answer to "who exists", and the broker would not read it. So
`xmq_passwd` (`utilities/PasswordToolMain.cpp`) edits that one store through `AccountAdmin`
(`server/Settings/AccountAdmin.*`), the code the interface's account pages already use:

- `xmq_passwd alice` creates an account, or changes the password of one that exists - Mosquitto's
  default action; `-b` reads the password from standard input rather than asking twice, so it never
  appears in the process list; `-D` deletes, `-l` lists, and the last enabled administrator is
  refused exactly as the interface refuses it.
- `-i` imports a Mosquitto password file with the parser the import screen uses (`PasswordImport`),
  copying `$7$` verifiers as they are and hashing clear-text lines; `-e` writes the same shape, with
  XMQ's verifiers. `$6$` and `$argon2id$` stay reported-not-imported where this build cannot check
  them.
- `--set-password` now goes through the same `AccountAdmin`, so the two do not drift.

The live re-read the item asked for exists too, on the store that is live: SIGHUP now calls
`ServerController::reloadAccounts()` → `Settings::reloadAccounts()` → `UserManager::reload()` and
then `Server::accountsChanged()`, which drops the verification cache, reloads the topic-permission
rules and tells every extension. A client's next CONNECT is answered by the accounts as they are
now, without a restart.

Verified live on the home machine, broker on 18896 with the `user-database` extension and a SQLite
account store: `alice` created with `xmq_passwd -b`, connects; deleted with `-D alice`, still
connects (the extension's verification cache, the reason this item needs SIGHUP); SIGHUP logged
`Accounts re-read from the database sqlite3://…/xmq_users.db.` and the next CONNECT was refused -
`failed 1`, `Authentication failed` in the log. Import of a file with a `$7$` line, a clear-text
line and a broken line added two accounts and reported `line 5` for the third; export wrote four
accounts and refused to invent a line for the administrator whose password has never been set;
`-D admin` was refused as the last administrator, `-D nobody` said there is no such account.

**A defect found on the way, in item 15's deliverable:** `xmq_server --check-config` validated the
file as a whole configuration, while an installed file is the trimmed shape - settings live in the
node's row - so the check refused every configuration the broker had written, including the one it
had just installed (`Element 'listener_port' is required`). It now reads the file through
`loadEitherShape()`, the way a start does, and passes both the installed configuration and the
trimmed one in `test/SettingsTests/ConfigurationFileTests.cpp`.

**Decision applied 2026-12-12:** the account verbs now use the same REST path as the permissions in
item 19. The broker's address and administrator credentials are passed on `xmq_passwd`'s command
line, and `UserControl` (`add`, `modify`, `remove`, `list`, `import-apply`) is the tool's way to
change accounts and passwords. Writing the store directly through `AccountAdmin` required a SIGHUP
to be seen by a running broker and only worked where the tool saw the broker's configuration; going
through the Control API makes the change live at once and gives one client and one set of credentials
for both accounts and topic rules. `AccountAdmin` remains the store layer the control service uses;
the tool becomes its client instead of a second writer. An export needs what `UserControl list`
deliberately hides, so the broker gained one more administrator-only operation, `ExportUsers`, that
answers with verifiers; no other screen or CLI verb asks for them. A password change sends the
account as listed, with only the verifier replaced, so a disabled account stays disabled.

## 17. Protocol policy options (small, in any order)

**Mosquitto:** `upgrade_outgoing_qos`, `max_qos`, `queue_qos0_messages`, `check_retain_source`,
`retain_expiry_interval`, `use_username_as_clientid`.

**Why it matters:** migration compatibility and a few policy knobs (`max_qos` is a hard ceiling
that some regulated deployments require). None is large; each is a field plus one branch.
`use_subject_as_username` is not in this item: `ssl_keys.identity_field` already implements the
certificate-subject-to-username check (`server/CertificateIdentity.cpp:141-145`).

**Where it lands:** `CServerLimits`/publish path/retain store.

**Sizing:** one unknown each; batch them.

**Done when:** for each option, a test asserts the documented effect (for `max_qos: 1`, a QoS 2
publish is refused with the MQTT 5 reason code).

**Delivered:** all six are `server_limits` fields, added to `xmq.wsdl` so the generated
`CServerLimits` and the Limits screen carry them, and stored with the node's other limits (the six
as one JSON column when the configuration lives in a database). Each default keeps the behaviour
XMQ had before: upgrading, queueing QoS 0, and `max_qos` 2 are on or unlimited; the three policy
switches are off. `upgrade_outgoing_qos` off caps the outgoing QoS at the publisher's;
`max_qos` refuses an over-ceiling publish with the MQTT 5 reason code `QoS not supported` (0x94),
added to `ReasonCode`; `queue_qos0_messages` off drops QoS 0 for an offline durable session;
`use_username_as_clientid` substitutes the CONNECT user name for a generated id; a retained
message carries its publisher's client id and expiry time, so `check_retain_source` re-checks that
source's permission on replay and `retain_expiry_interval` hides it once its interval has passed.
Tests: `ProtocolPolicyTests` covers each effect, including the refusal's reason code, the new
client id and retain expiry; `ListenerSecurityTests` covers the assigned id over a raw CONNECT;
`RetainedMessagesTests` covers the stored source and expiry, and `reasonCodeToString` the new code.

## 18. Administrative CLI (`xmq_signal`, optionally `xmq_ctrl`)

**Mosquitto:** `mosquitto_signal` (reload/statistics signals), `mosquitto_ctrl`.

**Why it matters:** a shell-native reload exists today only as `kill -HUP`. A ten-line
`xmq_signal` makes the operation discoverable. An `xmq_ctrl` wrapper over the REST API is *not*
proposed: the Web UI and the API are the admin surface, and a second client to maintain buys
little.

**Sizing:** trivial for `xmq_signal`; `xmq_ctrl` deliberately out of scope.

**Delivered** in `c85f778`: `xmq_signal reload|statistics` reads the pid file and sends SIGHUP or
SIGUSR1, and the service loop answers SIGUSR1 with the dashboard's counters, one line per subject,
so a drop or a full queue can be read back from the log. The pid file outlives the broker, and
SIGHUP to whatever inherited the id ends that process, so the tool asks `/proc/<pid>/comm` and
refuses anything but `xmq_server`, naming what it found; `--force` sends it anyway. Each refusal is
one line naming the pid file and the pid (`no such process`, `operation not permitted`, `no process
id in the file; found '…'`), and the tool exits `1`. `xmq_ctrl` stays out: the REST API and the
Web UI are the administrative surface, and a second client to it would be a second thing to keep
working.

**Decision (2026-12-11):** keep the statistics verb and the `GetStatistics` API behind it. With
accounts and permissions going through the Control API, `reload` is no longer needed to apply a
change; if it stays, its remaining job is to re-read a configuration file and rotate the log. The
counters are worth keeping as a written snapshot beside the events they explain, and they are the
ground for item 21.

## 19. Topic permissions from the command line

**Delivered.** `xmq_passwd` gained `--grant`, `--deny`, `--revoke`, `--list-rules [<group>]`,
`--add-member`, `--remove-member` and the options `--api-host`, `--api-port`, `--admin-user`,
`--admin-password`, `--ca-file` and `--insecure`. The verb signs in through the Control API
(`Login`, then `POST /PermissionsControl` or `/UserControl` as the bearer) and the broker makes the
change itself, so no SIGHUP and no direct write to the store. Membership changes go through
`UserControl modify` with the password masked as `"*****"`; an empty name is the sentinel that lets
the last group be removed. The refusal list above is the whole list: no last-rule guard, as decided.
Tests: three HTTPS tests in `HttpsInterfaceTests.cpp` and a manual end-to-end run on a temporary
broker.

**Mosquitto:** `mosquitto_ctrl dynsec addRoleACL`/`removeRoleACL`/`getRole`, and the `acl_file` that
is edited with a text editor. The useful part is not the transport: it is changing who may publish
and subscribe without a UI.

**Why it matters:** item 16 gives the shell the accounts and nothing else. Topic permissions are
written by the interface and by nothing else - `xmq_passwd` does not touch them - so an operator on
a host without a browser, or a deployment script, has no supported way to change them. It is the one
place where a migration from Mosquitto leaves someone without a tool, since the import brings the
rules in but nothing afterwards edits them.

**Where it lands:** `utilities/PasswordToolMain.cpp` for the arguments and a client of the existing
Control API: `PermissionsControl` already has `add`, `remove` and `list` and validates rules exactly
as the interface does. The same REST client serves the account verbs (`UserControl` has `add`,
`modify`, `remove` and `list`). The broker's address and the administrator credentials are options
of `xmq_passwd` itself - one set for both kinds of verb - so the broker applies every change to the
running configuration itself. No new executable, no second API and no direct writes to `UserStore`
from the tool.

**The shape the store dictates:** a rule belongs to a **group**, not to an account - the table has
`group_name`, `action` (`publish` or `subscribe`), `deny`, `filter`, `order`, and a `pattern` flag
for filters that are templates over `%u` and `%c`. So the verbs are about groups and rules:
`--grant <group> <publish|subscribe> <filter>`, `--deny <group> <publish|subscribe> <filter>`,
`--revoke <rule-id>`, `--list-rules [<group>]`, `--add-member <group> <account>` and
`--remove-member <group> <account>`. `--list-rules` prints what the editor shows, one rule per line,
with the id `--revoke` takes. Refusals reuse the interface's wording, as the account verbs already
do - a missing group, a filter that is empty. There is no "last rule" guard here: unlike the last
administrator, a broker that refuses every MQTT client still lets an administrator change the ACL
through the Control API, so no permission change can lock the administrator out.

**Sizing:** a parser, the REST calls and the CLI options that carry the broker's address and admin
credentials. Those options are shared with the account verbs, so this is one piece of `xmq_passwd`,
not a second tool. No SIGHUP: every change is made by the broker, with the same immediate effect as
a change in the interface, and the unknown a direct store write would have left about notifying a
running broker disappears.

**Done when:** `--grant kitchen subscribe kitchen/orders` lets an account in that group subscribe
and `--revoke` removes the id it printed; `--deny kitchen publish kitchen/#` refuses a publish the
grant had allowed; `--list-rules` matches what the interface shows for the same store, and a rule
written by the interface appears in `--list-rules`. Turning off default deny needs no refusal: the
administrator can still sign in and change the rules when MQTT admits nobody.

## 20. Unix-domain socket listeners

**Delivered (1.2.2).** `CListener` gained a `path` beside `port` and `bind_ip`, and a listener
names one or the other, never both. The accept path is SPTK's: `Socket::listenUnix`,
`FastTCPServer::addUnixListener`/`removeUnixListener`, and a four-argument `allowConnection`
whose `listenerPath` tells the two kinds apart; the socket file is unlinked when the listening
socket closes. No second accept loop in XMQ. Listener identity in XMQ is now a string key
(`tcp:<port>`, `unix:<path>`) through `server/ListenerKey`, so every per-listener policy map
whitelist, PROXY protocol, security, TLS material, `max_connections` count - works for a socket
listener unchanged. Validation, shared by `--check-config`, the loader and the control API, refuses a
relative path, a missing directory, an over-long path, a path on Windows, and anything a Unix
socket cannot honour: TLS material or an encrypted protocol, `proxy_protocol`, a whitelist,
`bind_ip`. A pre-existing file at the path is refused at start naming the path, owner and age,
and is never unlinked: it may belong to a running broker. Peer credentials (`SO_PEERCRED`,
`getpeereid()`) are logged at debug level for `server_connections`; they are deliberately not an
authorization policy - the socket file's permissions are enforced by the kernel, and MQTT
authentication still applies at CONNECT. `xmq_con`, `xmq_pub`, `xmq_sub` and `xmq_rr` take
`--unix <path>` in place of `--host`/`--port`. Tests: `SocketTests.listenUnix*` (file created and
removed, an existing path refused and left in place, a file another socket now owns left alone,
over-long path refused) and `FastTcpServerTests.unixListener*` (echo, eight clients at once,
remove/stop removing the file, a re-created file left to its new owner, duplicate path, TLS and a
missing directory refused, a Unix and a TCP listener serving side by side) in SPTK;
`ListenerUnixSocketTests` (MQTT publish/subscribe over the socket, the listener's own connection
count, the file gone after the broker stops, the stale-file refusal naming the owner, two
listeners on one path refused at start) and the `XMQ_Settings.listener*` validation tests in XMQ,
including one address claimed twice - a path or a `bind_ip:port` - which the loader now refuses
across the list with both listeners named. Verified end to end as well on a live broker:
publish/subscribe over the socket, OS refusal on a socket file without write permission,
`--check-config` accepting a valid path and refusing each bad case, the file present while serving
and gone after SIGTERM, and a stale-file start refusing while leaving the file in place.

**Status: delivered.**

**Mosquitto:** a `listener` whose first argument is a path instead of a port
(`listener 0 /run/mosquitto/mqtt.sock`) serves MQTT over a unix socket. POSIX only; the file's
permissions are the access control.

**Why it matters:** it is how a same-host client or a container sidecar reaches the broker without
opening a port, and how a deployment grants access through filesystem ownership instead of TLS.
The target for this pass is "usable almost everywhere Mosquitto is used", and this is the one
listener type that is missing rather than merely different. Embedded builds remain the deliberate
exception, together with SQLite persistence.

**Where it lands:** `CListener` in `xmq.wsdl` (a `path` beside `port` and `bind_ip`),
`server/Settings/ListenerManager`, `Server::createMqttListeners`, and SPTK's accept path. **Read
SPTK before estimating:** whether `TCPServerSocket` can be told to listen on `AF_UNIX` at all, or
whether the accept loop needs a second socket type, decides whether this is a day or a week. Do not
build a second accept loop in XMQ - the exactly-once close on a failed accept is the reason the
connection socket comes from SPTK (see item 12).

**Decisions the item has to make:**

- a listener names a port or a path, never both; `--check-config` refuses a relative path, a path
  whose directory does not exist, and a path on Windows, where Mosquitto does not offer this either
  and there are no peer credentials;
- the socket file is created at start and removed at stop; a stale file at start is refused naming
  the path and its owner, never silently unlinked - unlinking a socket that a live broker is
  listening on takes that broker off the air;
- client identity: `SO_PEERCRED` on Linux and `getpeereid()` on the BSDs give the peer's UID, and
  the policy that turns a UID into an account - or into an anonymous client - belongs in the
  listener's configuration, where `proxy_protocol` made the same kind of decision;
- TLS material or `proxy_protocol` on a unix-socket listener is refused rather than ignored, for the
  same reason a TLS file on a plain port is refused (item 12).

**Sizing:** unbounded until SPTK is read; after that one unknown for the accept path and a parser.

**Done when:** a client connects over the socket and publish/subscribe works end to end; a process
without permission on the file is refused by the OS; `--check-config` accepts a valid path and
refuses the four cases above; the file exists while serving and is gone after SIGTERM; a start with
a stale file refuses and names it.

## 21. Queryable broker state

**Status: delivered in 1.2.2.**

**Idea:** keep `GetStatistics` as the transport for named figures, and add a way to ask an ad-hoc
question in the shape of an SQL query - but the answer is a **count**, never a list. How many
clients on this listener, how many subscriptions matching this filter, how many topics in this
tree. A criterion narrows what is counted; it does not select rows to display.

**Why it matters:** the log snapshot and the dashboard answer fixed questions. An operator chasing
a live incident, or a script, needs ad-hoc ones - how many clients are on port 8883, how many
subscriptions to `sensors/#`, how many topics under `site/+`. The broker already has the state;
only a general way to count it is missing.

**Where it lands:** `xmq.wsdl` (a count action alongside `GetStatistics`), `server/ControlService.cpp`,
and a CLI client - either a subcommand of `xmq_signal` or a separate utility once the name has to
stop saying "signal". The REST call stays the only way in; nothing here writes state.

**Scope, decided:** the counts are of live clients, subscriptions and topics; the answer is one
number per question, not rows about individual clients, accounts or filters. There is no need to
snapshot the whole session registry to build a list to query: a count can be taken by walking the
state under its existing locks and applying the criterion as it goes.

**Decisions the item still has to make:** which fields the criterion may test (listener, client id,
topic filter, clean session, queue depth) and how topic filters are matched; whether the syntax is
a small read-only `SELECT count(...) ... WHERE ...` or a simpler named-criterion form; and how to
bound the walk so a query cannot hold a receive worker or a store lock for long. Write queries and
queries that ask for rows are refused.

**Sizing:** one unknown - the criterion over live state. No snapshot path, row format or ordering
is needed, so this is much smaller than a general query engine; it is a parser plus a few counting
walks.

**Done when:** a CLI call over REST returns the count of clients, subscriptions or topics matching
a criterion, a criterion that asks for rows or writes state is refused, and an absent broker or
absent optional statistics section is reported rather than shown as zero.

**Delivered:** the `CountState` operation in `xmq.wsdl` and `server/ControlService.cpp`, the
language in `server/StateQuery.{h,cpp}`, and `xmq_query` in `utilities/QueryToolMain.cpp`. The
syntax chosen is the SQL-shaped one: `SELECT COUNT(clients|subscriptions|topics) [WHERE ...
[AND ...]]`. The criterion may test `client_id`, `listener`, `connected`, `clean_session` and
`queue_depth` on clients, `filter` and `client_id` on subscriptions, and `topic` on topics; a
field the target does not have is refused with the ones it does. A `topic` condition is an MQTT
filter, because that is what an operator writes; a `filter` condition compares the subscription's
own text, because MQTT defines no containment between filters. `clients` counts sessions rather
than connections, `subscriptions` counts client-and-filter records, and `topics` counts concrete
names, excluding subscription filters and the broker's `$SYS`/`$cluster` namespaces.

The walk is bounded by the state rather than the answer and builds no snapshot: the session
manager, the subscription tree and the topic factory are walked under their existing shared or
reader locks, and the request runs on the Control API's own threads. A refused query is parsed
before the broker is asked anything, and a stopped broker is an error rather than a count of zero.
Tests: `XMQ_StateQuery.*` for the parser and the matching, and `XMQ_ControlServiceTests.countState*`
for the three targets, every criterion, the refusals and the stopped broker.

## Suggested order for the second pass

1. **10. Server Keep Alive** — smallest, protocol-visible, no new state.
2. **9. Process-wide limits** — the largest operational win; decide the memory-accounting approach
   first and give the item its own review.
3. **11. Per-listener `max_connections`** — independent and small.
4. **12. Per-listener TLS** — unblocks multi-tenant listener setups; independent of 9.
5. **13. Bridge backoff/addresses/version** — independent; the bridge is a live component, so
   test it against a real remote.
6. **14. `tls_version`/CRL** — needs the SPTK change first; do not start before reading the SPTK
   API.
7. **15. Process and file options** — mechanical, any time.
8. **16. Accounts file and `xmq_passwd`** — after 15, since both touch configuration loading.
9. **17. Protocol policy options** — batch at the end.
10. **18. `xmq_signal`** — when convenient. *Done in `c85f778`.*
11. **19. Topic permissions from the command line** — after 16, whose arguments and store it
    reuses; small, and it closes the last hole item 16 leaves.
12. **20. Unix-domain socket listeners** — done in 1.2.2; it was last because it was the only
    item whose size was unknown until SPTK was read.
13. **21. Queryable broker state** - done in 1.2.2; the answer is a count of matching clients,
    subscriptions or topics, never a list.

## Out of scope for this pass

- **Split bridge clean-session (`local_cleansession`/`remote_cleansession`)** — not parity: XMQ's
  `clean_session` sets the remote session only, and the local half is a new entity (a per-bridge
  queue for a down remote, item 22), not a second flag. Tracked there, not scheduled.
- **Per-listener WebSocket knobs** (`websockets_origin`, `websockets_headers_size`,
  `http_dir`, `mount_point`) — the defaults are adequate for every deployment that has asked; a
  browser origin that must be pinned is a small item if one appears.
- **`tls_engine`, `tls_keyform`, `psk_hint`** — PKCS#11/engine use has no current user.
- **A plugin ABI** — XMQ's extension host is the supported model; mimicking Mosquitto's plugin
  interface would be a second, unmaintained one.
- **`mosquitto_ctrl` analogue** — see item 18; item 19 is where its useful part lands.
- **Embedded builds and file/SQLite persistence** — deliberately a different durability model, not
  a gap to close. This and embedded are the standing exceptions to "works everywhere Mosquitto
  works".

## Release note for the second pass

All items join **1.2.2**. If the release is cut before they land, the remainder becomes 1.2.3
without renumbering: the items and their order are the plan, the version number is the schedule.

