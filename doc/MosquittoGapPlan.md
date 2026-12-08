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
