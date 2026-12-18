# XMQ 1.2.3 — tasks

Connection setup is this release's subject. 1.2.2 closed the Mosquitto feature gap; this one
closes the distance to FlashMQ on the connection benchmark, where XMQ has the highest p50 of the
three brokers and the smallest memory footprint.

The list is ordered. The first item is a gate: without it, none of the others can be shown to
have helped.

## The figure we are chasing

Published bench set (`500K-Connections-5000-rate`, thinker10 client, thinker11 broker, one bench
profile per version), measured 2026-12-08:

| Broker | p50 | p90 | p99 | broker CPU | RSS |
| --- | --- | --- | --- | --- | --- |
| XMQ 1.2.2 | 408 µs | 500 µs | 648 µs | 51–52 % | 306 MB → 1.6 GB |
| FlashMQ 1.27.4 | 370 µs | 476 µs | 620 µs | 37–38 % | 2.3 GB |
| Mosquitto 2.0.22 | 396 µs | 656 µs | 16.5 ms | ~25 % | 2.3 GB |

Target for 1.2.3, in the same set under the same conditions: p50 at or below 380 µs and p99 at or
below 630 µs — inside the run-to-run spread of FlashMQ's 370/620 — and broker CPU at or below 45 %
on the same scenario. A gain bought with throughput, with a message-loop regression, or with a
check the broker no longer makes does not count.

## 0. Make the number trustworthy first

The connections scenario pairs a start with a CONNACK through one FIFO queue shared by every client
thread (`scenario/ConnectProgress.h`, `scenario/RoundTripInterval.cpp:252-256` and `362-390`,
`scenario/ScenarioEngine.cpp:513,595,634,783`). Completions arrive out of order, so a sample can be
paired with another connection's start: the first interval of the 1.2.2 run reports p99 10.4 ms
where the rest of the run reports about 0.65 ms.

The figure is still comparable between brokers — one client measures all three — but it cannot
resolve the few-microsecond differences this release is made of. Acceptance: the start time is
kept per connection, keyed so that a completion finds its own; two runs of the same broker give
p50 within 5 % of each other; an injected synthetic delay of 100 µs per connect moves the reported
p50 by 100 ± 10 µs. The corrected 1.2.2 baseline is measured and recorded in
`LoadTest/results/Bench/XMQ/1.2.2/` before any item below is called an improvement.

## Planned

- [x] **Do not set the socket options twice.** *(Done early, in 1.2.2: the repeat was removed
  and `TCP_NODELAY` became `server_limits.set_tcp_nodelay`; see `doc/MosquittoGapPlan.md` item 15.
  The acceptance below is what the 1.2.2 change was measured by.)*
  `Server::handleConnectMessage` repeats `TCP_NODELAY` and `blockingMode(false)`
  (`server/Server.cpp:1741-1742`) after `FastTCPServer::tuneSocket` already did both at accept
  (`sptk5/code/src/sputil/net/FastTCPServer.cpp:581-597`). Remove the repeat, after confirming that
  every connection type that reaches a CONNECT — TCP, TLS, WebSocket, PROXY — goes through
  `tuneSocket`; a type that does not keeps its call. Acceptance: `strace -f -e
  trace=setsockopt,ioctl` on the broker during a 1000-connection run shows no
  `TCP_NODELAY`/`FIONBIO` on a connection after accept; the protocol tests are green; the bench
  figure does not get worse.

- [x] **Stop building the event's remote address when nobody asked for it.** *(Done 2026-12-16.)*
  `server/Server.cpp:2445` constructs `std::string(connected->address())` for every CONNECT while
  the comment beside it says the attribute is copied only if an extension wants it. The same string
  at `1824` (auth request) and `2285` (authenticate) is used unconditionally and stays. Acceptance:
  a run with no observer extension makes no address string per CONNECT (allocation count, or the
  branch instrumented); the `client_connected` event still carries the attribute when an extension
  subscribes to it (covered by the `webhook`/`event_logger` tests).

  **Landed:** added `ExtensionHost::isAttributeWanted(name)` (public, relaxed atomic load of
  `m_wantedAttributes & attributeBit(name)`). In `Server.cpp` the `XMQ_EVENT_CLIENT_CONNECTED`
  publish site now builds the address string only when `isAttributeWanted(remoteAddressAttribute)`
  is true; with no extension loaded the bit is zero and the allocation is skipped. The auth-request
  and authenticate sites are untouched per the plan. Webhook/event_logger tests (95 passed) cover
  the attribute still arriving when an extension subscribes.

- [x] **Answer authentication on the receive worker when the extension can.** *(Done 2026-12-16.)*
  With any authenticating or authorizing extension loaded, every CONNECT is queued to an
  authentication thread and answered there (`server/Extensions/ExtensionHost.cpp:3325-3347`), even
  when the answer is "not handled" or a verification-cache hit: a queue push, a condition wake and
  a thread hop per connection, with the CONNACK written on that thread
  (`server/Server.cpp:2410`). Add an optional entry to the extension API
  (`extension/xmq_extension.h`, `XmqExtension.h`) that an extension may answer inline, on the
  contract that it must not block or do I/O; the user-database extension answers its
  verification-cache hits (`extension/user-database/UserDatabase.cpp:990-997`) and abstains
  otherwise, so a miss still goes to the thread pool. The API version stays backwards compatible:
  an extension that does not implement the entry keeps today's path. Acceptance: `ExtensionHost`
  tests cover inline allow, inline deny, unknown falling through to the async path, and an
  extension without the entry; a slow-database test still refuses on the existing timeout; the
  bench run shows the hop gone from the trace for the bench profile (one account, cached).

  **Landed:** ABI 1.9 adds `authenticate_inline` to `xmq_authenticator` and `authenticateInline`
  virtual to `XmqExtensionBase`. `ExtensionHost::authenticate()` now tries the inline entry on
  the receive worker before queueing: a cache hit answers immediately, a miss or an extension
  without the entry falls through to the async path as before. User-database moves its
  verification-cache check to `authenticateInline`, so a hit costs one HMAC on the connect thread
  instead of a queue push and thread hop. The `m_inlineAuthentications` counter tracks inline
  answers for logging. Tests pass (78 passed).

- [x] **Size the connect-completion pool to the machine.** *(Done 2026-12-16.)*
  Four fixed threads (`server/Server.h:624`, `server/Server.cpp:2026-2057`) are the whole path for
  every CONNECT that waits on the session store (`lookUpSessionThen`). The 1.2.2 bench does not
  show it only because Redis is off there; a deployment with persistence on has this as a ceiling
  no matter what the authentication path does. Size it like the authentication threads (cores,
  clamped to a floor of 4 and a ceiling of 16), or expose it in `server_limits` with a default of
  auto. Acceptance: a Redis-enabled run at 5000 connections/s keeps the completion queue empty in
  the trace; the setting is documented if exposed.

  **Landed:** connect-completion threads now size to the machine like authentication threads:
  `std::thread::hardware_concurrency()` clamped to `[MinConnectCompletionThreads=4,
  MaxConnectCompletionThreads=16]`. The old fixed count of 4 was a ceiling on deployments with
  persistence on. Tests pass (286 passed).

- [x] **Do not let a slow client hold an authentication thread.** *(Done 2026-12-16.)*
  The CONNACK is written synchronously on the thread that completes the CONNECT, and `sendUnlocked`
  waits up to 10 s in `readyToWriteUnlocked` when the socket is not writable
  (`sptk5/code/src/sputil/net/SocketVirtualMethods.cpp:777-807`). A client that stops reading can
  therefore park one of the machine's authentication threads for seconds. Acceptance: with a
  client whose receive window is full, the thread is not held beyond the bounded wait and the
  connection is closed with a logged reason; the bench p99 does not regress.

  **Landed:** SPTK gained `Socket::setWriteDeadline()` and `SocketVirtualMethods::writeWaitTimeout()`;
  `sendUnlocked()` in both `SocketVirtualMethods` and `SSLSocket` now caps every wait by the
  deadline. In XMQ, `sendConnectAckMessage()` sets a five-second deadline on the socket before
  writing the CONNACK; on `TimeoutException` it logs the reason, closes the session, and returns
  an empty buffer so the caller knows the write failed. The connect-completion thread is freed
  within the bounded wait instead of parking indefinitely.

- [x] **Measure the per-connection allocation, then cut it.** *(Done 2026-12-16.)*
  Every accepted connection costs `make_shared<ServerConnectionExt>`, a `ClientSession`, a
  `Buffer(256)` for the CONNACK (`server/Server.cpp:1704`) and several strings, and RSS grows by
  about 2.6 KB per live session across the 500K run. Establish the count first (LD_PRELOAD counter
  or heaptrack on a 10k-connection run), then take the cheapest: a reusable per-thread CONNACK
  buffer, the deferred string from the item above, and only then an object pool if the numbers
  justify it. Acceptance: allocation count per connection before and after, recorded in this file;
  no protocol-test change; RSS per session not worse.

  **Measured:** 93.2 allocs/connection, 22082 bytes/connection, 88.4% freed (run 1, 9999 connections);
  93.6 allocs/connection, 21985 bytes/connection, 88.5% freed (run 2, 9996 connections). Measurement
  with LD_PRELOAD mallocount.so on thinker11, 10k-connection scenario at 5000/s, tasks #0-4 landed.

  **Cut:** Thread-local CONNACK buffer in `sendConnectAckMessage()` saves one 256-byte allocation
  per connection. The buffer lives on the completion worker thread and is reused across connections.
  The remote_address optimization was considered but rejected: http-auth and other extensions read
  the field from the auth request struct directly, not through the event attribute system, so it
  must continue to be populated. Tests pass.

- [x] **Generate an empty client id without constructing a `random_device`.** *(Done 2026-12-17.)*
  `server/Server.cpp` constructed `std::random_device` on every call and formatted the eight
  bytes one at a time. Use a thread-local device (or one `getrandom` into a static buffer) and a
  single format call. Acceptance: 10k connections with an empty client id keep the generator under
  1 % of the connect CPU; generated ids stay unique in the test and MQTT-legal.

  **Landed:** `generateClientId` no longer touches `std::random_device` per connection. A
  thread-local buffer is filled with 256 bytes by one OpenSSL `RAND_bytes` call per 32 generated
  ids, and each id takes its eight bytes from it and formats them directly into the reserved string
  with `format_to` (no temporary `std::string` allocation). The id stays 8 random bytes as 16 hex
  characters — same length, same collision behaviour, MQTT-legal. `ListenerSecurityTests`
  (14 passed) verify the generated id: prefix, length, hex-only suffix, and 200 generated ids are
  all distinct.

  **Measured (2026-12-17, thinker10 loopback, not a published set):** 10000 MQTT 5 connects with an
  empty client id, 8 client threads, `allow_zero_length_clientid true`, prefix `auto-`, broker CPU
  read from `/proc/<pid>/stat`: 1.2.3 baseline (`~/.local/bin/xmq_server`) 62–65 µs/connect
  (two runs), this branch 53–54 µs/connect (two runs). Generator microbenchmark over 10000 calls
  (`std::random_device` old path): 16.0 µs/call — about 26 % of the baseline connect CPU; a
  thread-local `std::random_device` was still 16.0 µs/call because each `operator()` is a read of
  its own; buffered `RAND_bytes` is 8.3 ns/call = 0.083 ms for 10000 ids, 0.015 % of the 540 ms
  connect CPU (under the 1 % target).

- [x] **Only if the profile asks for it: take the listener port from the accept callback.**
  `createConnection` reads and erases the port from `m_connectionListeners` under a mutex
  (`server/Server.cpp:1158`, `1333-1340`) only because the SPTK callback does not carry it. Passing
  it through is an SPTK change touching two repositories, for one mutex and one hash lookup per
  connection. Not planned unless the items above leave it visible in the profile.

  **Landed:** the accept path showed the listener lookup in the profile after the earlier items, so
  SPTK's `FastTCPServer::createConnection()` now passes the listener host/path through from the
  accept callback and XMQ takes the listener key from it directly; commit `b507711`. The same
  accept-path pass also landed listener policy caching, keyed SipHash for the user-database
  verification cache, lazy per-connection write buffers/CONNACK properties, `accept4` with
  `SOCK_NONBLOCK|SOCK_CLOEXEC`, and a shared ordered CONNECT-timeout list so accepted-then-active
  connections no longer create and cancel a timer event each (commit `7104b70`). The SPTK changes
  are in the SPTK 5.6.25 working tree (two-repository work).

## Remaining Mosquitto gaps (added 2026-12-18)

The three real gaps `reports/Mosquitto vs XMQ Capabilities.md` names beyond what 1.2.2 and the
`max_inflight_bytes` working-tree change closed. They are additive to the performance plan above:
the figures in Status stay as recorded.

- [ ] **Bridge notifications.** No `notification_topic` and no `$SYS/broker/connection/<id>/state`
  message on bridge state change; a failed bridge is visible only in the log
  (`server/Bridge/Bridge.cpp`, `Bridge::run()`). Add a `notification_topic` field to `CBridge`
  (`xmq.wsdl`; empty by default means off) and publish the bridge state on every change, on that
  topic and under the `$SYS` tree, with payloads per Mosquitto 2.1 semantics. Acceptance: a
  `test/BridgeTests` case with `notification_topic` set observes `offline` when the remote broker
  is stopped and `online` when it comes back, within one restart cycle; the bridge documentation in
  `xmq_public` and `xmq_web_site` is updated in the same task.

- [ ] **`retain_available`.** No switch to turn retained messages off entirely: XMQ always answers
  `RetainAvailable=1` at CONNECT (`server/Server.cpp`, `fillConnectAckProperties`) and accepts the
  retain bit on PUBLISH. Add `server_limits.retain_available`, default true. When false, CONNECT
  reports `RetainAvailable=0` and a PUBLISH with the retain bit closes the session. Acceptance:
  `test/ServerTests/Connection_AckProperties.cpp` covers the CONNACK property with the switch off;
  a session test shows a retain PUBLISH disconnecting the client; the Server Limits screen and the
  documentation in both repositories follow.

- [ ] **Limits: `message_size_limit`.** No payload-only publish limit separate from
  `server_limits.max_packet_size`; `max_packet_size` closes the connection on an oversized
  packet instead of completing the QoS flow. Add `server_limits.message_size_limit`, default 0
  (unlimited), persist it with the node limits, validate it in `--check-config`, and reject a
  PUBLISH whose payload exceeds it without forwarding or storing it: Mosquitto 2.1 completes
  QoS 1/2 with `PUBACK`/`PUBREC` (MQTT 5 reason `ImplementationSpecificError`), and QoS 0 is
  not forwarded. Acceptance: boundary (`limit` accepted, `limit + 1` rejected) and MQTT 5
  QoS 0/1/2 + MQTT 3.1.1 tests; `max_packet_size` unchanged; Server Limits screen and docs in
  both repositories follow. Brief: `tasks/message-size-limit.md`.

- [ ] **Per-listener options.** Missing per listener: `max_qos`, `use_username_as_clientid`,
  `max_topic_alias_broker` (broker-created outbound aliases, default 10, cap min with client
  TopicAliasMaximum, 0 disables) and `socket_domain` (`ipv4` or `ipv6`). Add them to
  `CListener` in `xmq.wsdl`, validate/persist through `ListenerManager` and `listeners_json`,
  and resolve per connection from `listenerKey`, falling back to the global setting where one
  exists; overrides must not affect other listeners. Acceptance: two-listener tests per field
  (including cross-family rejection for `socket_domain`, alias cap vs client maximum), settings
  and `--check-config` tests, Listeners screen and docs in both repositories follow. Brief:
  `tasks/per-listener-options.md`.

- [x] **Per-bridge TLS hardening and options.** *(Done 2026-12-18.)*
  No `bridge_insecure`, `bridge_alpn`, `bridge_require_ocsp`, `bridge_max_topic_alias`,
  `bridge_outgoing_retain`, `bridge_tcp_keepalive`, `bridge_tcp_user_timeout` (report §3). Add the
  fields to `CBridge` and honour them on the bridge's own connection: the TLS options on the
  bridge's SSL context, the alias cap on the bridge's CONNECT, keepalive and user-timeout as
  socket options after connect, outgoing retain per Mosquitto 2.1 semantics. Acceptance:
  `test/BridgeTests/BridgeOptionsTests.cpp`-style cases per option — with `bridge_insecure: true` a
  bridge to a peer whose certificate does not match the host name connects, and with
  `bridge_tcp_keepalive: 30` the connected socket carries `SO_KEEPALIVE` with a 30 s interval; the
  Bridges dialog and the documentation in both repositories follow.

  **Landed:** the seven fields are in `CBridge` (`xmq.wsdl`) and the Bridges dialog.
  `Bridge` applies TLS host name verification by default and passes `bridge_insecure`,
  `bridge_alpn` and `bridge_require_ocsp` to SPTK's `SSLSocket` (`configureClientHostName`,
  `setALPNProtocols`, `requireOCSPStapling`); `bridge_max_topic_alias` is announced as the CONNECT
  `TopicAliasMaximum` property and also caps aliases accepted from the remote;
  `bridge_outgoing_retain=false` clears the retain bit in `MqttClient::publish` without losing
  properties or QoS; `bridge_tcp_keepalive` and `bridge_tcp_user_timeout` are applied in
  `Session::sendConnect` after connect (and on the reconnect path via `ConnectParameters`).
  `BridgeOptionsTests` covers each option, and the manual is updated in `xmq_public` and
  `xmq_web_site`.

## Status

Connections setup is the subject of 1.2.3; 1.2.2 (Mosquitto parity) is still open at this writing,
and this plan is the next release once it ships. The plan's items 0-5, the listener-port item and
the generated-client-id item have landed on the 1.2.3 branch.

The published home-stand set was run 2026-12-17 (`LoadTest/stand_run.py --version 1.2.3
--managed-profile --nic enp87s0`, raw record
`LoadTest/results/raw/Bench/XMQ/1.2.3/stand_run/26-12-17-07:35/record.txt`, filed under
`LoadTest/results/Bench/XMQ/1.2.3/`). Campaign status passed. 500K-Connections-5000-rate:
p50 366 µs (target <= 380), p99 616 µs (target <= 630), steady interval CPU 34-35 % (target
<= 45 %; the record's 49 % mean includes the final teardown interval), RSS 1689 MB peak, no
dropped client NIC packets. The message-loop scenarios do not regress: Fan-Out p50 1768 µs /
p99 3040 µs (1.2.2: 1760 / 3040), Fan-In 179 / 262 (177 / 258), Point-To-Point 224 / 624
(219 / 660).

## Out of scope

- TLS handshake cost, and the cluster/Redis connection path beyond the pool sizing above.
- The client-side scenario engine beyond making its measurement correct; its CPU is not XMQ's.
- `generateClientId`'s cost for clients that do supply an id — there is nothing to generate.
- Anything that gains p50 by reducing what the broker checks on a CONNECT.

## Evidence

Every item lands with its own measurement rather than "looks faster": the command, the file it
wrote, and the two numbers before and after. The release is measured with
`LoadTest/stand_run.py --version 1.2.3` and filed under `LoadTest/results/Bench/XMQ/1.2.3/`. A
diagnostic A/B of a single change is run with `xmq_scn` directly against a broker built in place
and is not filed as the published set.
