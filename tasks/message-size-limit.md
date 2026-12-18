# Brief: `server_limits.message_size_limit` — payload-only publish limit

## Context

XMQ is an MQTT 5 broker in `/home/alexeyp/workspace/xmq_public`, branch `1.2.3`, built in place
(`cmake .; make -j8`). Mosquitto 2.1 has `message_size_limit`: the maximum PUBLISH payload size
accepted from a client. It is separate from the wire packet limit: an oversized PUBLISH is not
forwarded or stored, but for QoS 1 and QoS 2 the acknowledgement flow completes, and an MQTT 5
client receives `PUBACK` or `PUBREC` with the implementation-specific-error reason code
(`ReasonCode::ImplementationSpecificError`, 0x83/131 in `base/ReasonCode.h:41`). The default is
0, unlimited; MQTT itself caps a packet at 268435455 bytes.

XMQ has only `server_limits.max_packet_size` (`CServerLimits::m_max_packet_size`), announced as
`MaximumPacketSize` in CONNACK (`server/Server.cpp`, `connectAckProperties`) and enforced by
`MessageReader` on the remaining length (`common/mqtt/MessageReader.cpp:47`), which closes the
connection instead of completing the QoS flow. `reports/Mosquitto vs XMQ Capabilities.md:53`
records the gap.

## What to build

1. **Setting.**
   - Add `message_size_limit` to the `ServerLimits` complex type in `xmq.wsdl` (next to
     `max_packet_size`): optional `xsd:int` with `minInclusive 0` (or a wider type if the maximum
     MQTT payload 268435455 needs it; `max_packet_size` is `xsd:int`, so check the generated C++
     type and validation). Do not edit generated `service/CServerLimits.*` or
     `service/CXmqWSDL.cpp` by hand; let `wsdl2cxx` regenerate them.
   - Add `"message_size_limit": 0` to the shipped defaults JSON in `server/Settings/Settings.cpp`
     (the `"server_limits"` object), and a `WSInteger m_message_size_limit` field in the generated
     type via the WSDL. Validate negative values with a message naming
     `server_limits.message_size_limit`; `Settings::checkConfiguration()` and
     `xmq_server --check-config` must refuse them.
   - Persist it in the node row with the other server limits: add column
     `limits_message_size_limit` to `server/Settings/ClusterStore.*` (create/alter, select,
     bind, read, update, migrations), mirroring the `limits_max_packet_size` /
     `queue_max_inflight_bytes` pattern. Add the default to `xmq_server.conf.template` only if
     the other server limits are present there.
   - Expose it through the existing Server Limits control/API and the Server Limits screen
     (`gui-react/src/screen/ServerLimitsScreen.jsx`: initial state, mount copy, save payload,
     row) and help (`gui-react/src/help/ParameterHelp.js`). Update the manual in
     `~/workspace/xmq_web_site` (server limits table / sizing or testing wording) and run
     `node scripts/sync-documentation.js` followed by `--check`.

2. **Enforcement.**
   - Check the payload size of every incoming client PUBLISH where the existing publish policy
     checks run (`server/ClientSession/ClientSession.cpp`, the block that checks
     `m_retain_available` and `m_max_qos`). Use the payload length only, not topic, properties,
     remaining length, or packet length; `max_packet_size` stays an independent, broader limit.
   - When `message_size_limit > 0` and payload size is greater than the limit, do not enqueue,
     deliver, retain, or persist the message. Follow Mosquitto 2.1:
     - MQTT 5 QoS 1: reply `PUBACK` with `ReasonCode::ImplementationSpecificError`; QoS 2:
       reply `PUBREC` with `ReasonCode::ImplementationSpecificError`;
     - MQTT 3.1/3.1.1 QoS 1/2: complete the acknowledgement flow without a reason code, and do
       not forward;
     - QoS 0: complete the protocol handling without forwarding (verify against Mosquitto 2.1
       whether the connection stays open or is closed, and match it in a test).
   - Apply the limit only to client PUBLISH messages; do not apply it to broker-generated state
     traffic (cluster links, `$SYS`, bridges' internal traffic, retained delivery) and do not
     change `max_packet_size` behaviour. `0` means unlimited, preserving today's behaviour.
   - Decide and document exemption consistency with the existing `max_qos`/`retain_available`
     checks (cluster links and bridges are exempt from those policies where the code already
     does so); keep the rule explicit in a comment and test it.

3. **Tests.**
   - Server tests: exact boundary (`payload == limit` accepted, `limit + 1` rejected) for a
     MQTT 5 subscription (nothing delivered/retained), MQTT 5 QoS 1 `PUBACK` reason
     `ImplementationSpecificError`, MQTT 5 QoS 2 `PUBREC` reason `ImplementationSpecificError`,
     MQTT 3.1.1 QoS 1 acknowledgement and non-delivery, QoS 0 non-delivery, `0` unlimited, and
     `max_packet_size` still working independently.
   - Settings/control tests: default, persistence in node row, validation of a negative value
     through `--check-config`, and control API save/read.
   - Do not change unrelated tests or reports.

## What must not happen

- Do not commit or push in either repository. Work stays in the working tree.
- Do not touch `Testing/`, `reports/`, other files in `tasks/`, or raw `LoadTest/results/`.
- Do not edit generated `service/CServerLimits.*` / `service/CXmqWSDL.cpp` by hand; change
  `xmq.wsdl` and regenerate.
- Do not make `message_size_limit` a whole-packet limit or replace `max_packet_size`; do not
  reject CONNECT/SUBSCRIBE/PUBACK or outbound notices because of it.
- Do not change the default (`0` unlimited) or breaking `max_packet_size` behaviour.
- Do not skip the web documentation sync: both repositories must agree.

## Acceptance criteria

1. `cmake . && make -j8 xmq_unit_tests xmq_server` exits 0; paste the last build line and
   `git diff --stat`.
2. `./test/xmq_unit_tests --gtest_filter='*MessageSizeLimit*:*Publish*'` (name the exact
   new suite) prints `[  PASSED  ]`; paste the summary block naming every new case: exact
   boundary accepted and one-byte-over rejected, MQTT5 QoS1 `PUBACK`
   `ImplementationSpecificError`, MQTT5 QoS2 `PUBREC` `ImplementationSpecificError`, MQTT3
   QoS1 accepted acknowledgement without delivery, QoS0 non-delivery, `0` unlimited,
   `max_packet_size` unchanged.
3. With `message_size_limit` set to a small value through the control API, a raw/MQTT test
   publishes payload `N` bytes and `N+1` bytes; paste the observed reason codes and prove no
   subscriber receives either rejected publish nor any retained copy.
4. `xmq_server --check-config -c <copy>` with `message_size_limit: -1` exits non-zero naming
   `server_limits.message_size_limit`; with `0` and a positive value exits 0. Paste both.
5. Settings/control tests prove the value is stored in and read back from the node row and
   appears in the Server Limits control response; paste the test summary and request/response
   excerpt.
6. `cd ~/workspace/xmq_web_site && node scripts/sync-documentation.js && node scripts/sync-documentation.js --check`
   exits 0; paste the check output and `git status --short` for affected files in both
   repositories.
7. State in one paragraph any choice made where the plan left room (exact QoS0 connection
   handling, cluster/bridge exemption) and any check that could not be run.
