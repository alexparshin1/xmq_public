# MQTT 5 enhanced authentication and token lifecycle (HiveMQ gap 12)

## Where to work

You are working in the git worktree `~/workspace/xmq.task12` on branch
`task/xmq.task12`, based on branch `1.2.5` at commit `4c178ba`. Work only in this
tree. Do not touch `~/workspace/xmq_public`, other worktrees, `~/workspace/sptk5`,
`~/workspace/xmq_web_site`, or any other host. Read `AGENTS.md` in this worktree first.

Do not run `make install`: the installed binaries under `~/.local/bin` are used by a
live broker. Build targets only (`make -j8 xmq_server xmq_unit_tests`). Do not restart any
running broker. Run every test through `~/.local/bin/xmq-tests-locked <command>`. Do not
create or modify files under `Testing/`, `tasks/` or `reports/` (you wrote this brief; do not
edit it). Never push. Commit on the task branch as you go.

## Goal

Implement HiveMQ gap plan item 12 (`doc/HiveMQGapPlan.md`, section "#### 12. MQTT 5 enhanced
authentication and token lifecycle"): MQTT 5 `AUTH` packets for challenge/response
authentication and re-authentication on a live connection, an extension ABI capability for
enhanced authenticators, and a token recheck/revocation lifecycle for the `jwt` extension.

Out of scope: OCSP/CRL (item 13), rolling upgrades (item 11), OAuth realms (item 6, already
partially delivered), Protobuf (item 15), and any change to the existing single-shot
CONNECT authentication path or the existing extension ABI (only additive).

## Verified starting point in this tree (do not rediscover)

- `base/ReasonCode.h`: `enum class ReasonCode : uint8_t` — no 0x18 (Continue
  authentication) or 0x19 (Re-authenticate) values. `base/ReasonCode.cpp` — `toString`.
- `common/mqtt/PacketReaderMqtt.{h,cpp}` — `PacketReaderMqtt::readPacket` parses the MQTT 5
  frame; `common/mqtt/MessageReader.{h,cpp}` — packet readers; `common/mqtt/MessageWriter` —
  packet writers; `common/Packet.h` — `Packet` base.
- `base/Property.h:27-28` — `AuthenticationData = 0x16`, `AuthenticationMethod = 0x15`;
  `base/PropertyValueTypes.cpp:23-24` — `Binary`/`String` types. Properties are parsed in
  CONNECT only; nothing produces/sends AUTH yet.
- `common/ConnectMessage.h:42-75` — `ConnectMessageParameters : ConnectCredentials` (no
  AuthMethod/AuthData fields; they ride in properties); `common/ConnectMessage.h:110+` —
  `ConnectMessage` (getClientId/getUsername/getPassword/getReasonCode/sessionPresent).
- `server/ClientSession/ClientSession.cpp:2595` — `handleConnectMessage` → sets
  `SessionState::Authenticating`, calls `server().handleConnectMessage(sharedSession,
  connectMessage)`. CONNACK is sent synchronously via `sendConnectAckMessage`
  (`server/Server.cpp:2946-3060`) from `Server::handleConnectMessage` (`server/Server.cpp:3071`)
  and `continueConnectAuthentication` (`server/Server.cpp:3152-3260`); the extension hop is
  async via `m_extensions.authenticate(AuthRequest{...}, callback)`
  (`server/Extensions/ExtensionHost.h:694-760`).
- `server/Server.h:572` — `handleConnectMessage` declaration.
- `extension/xmq_extension.h` — C ABI: `XMQ_CAP_AUTHENTICATOR = 1u<<1` (`:542`),
  `xmq_auth_decision` (`:565`), `xmq_auth_request` (`:575`), `xmq_authenticator` (`:600`),
  ABI version 1.9. The binary ABI is stable: add new capability/flags only, never break old
  layouts.
- `server/Extensions/ExtensionHost.{h,cpp}:3331` — `authenticate(...)`; `:3388` —
  `askAuthenticators(...)`; `server/Extensions/ExtensionHost.h:700-760` —
  `AuthDecision { NotHandled, Allow, Deny, Unavailable, SubsystemError }`, `AuthRequest {
  m_clientId, m_username, m_password, m_remoteAddress, m_protocolVersion, m_encrypted }`.
- `extension/jwt/Jwt.cpp` + `extension/jwt/JwtVerify.h` — `authenticateWithGroups` (`:748`):
  NOT_HANDLED on non-JWT password → cache hit → parse → algorithm check → JWKS key → verify →
  `accepts()` (iss/aud/exp/nbf) → identity extract → username-agreement → groups → cache store →
  ALLOW. `XmqDecisionCache` (`:402`) with `cache_ttl_seconds` (default 60),
  `negative_cache_ttl_seconds` (10), `cache_max_entries` (4096), `keySetLifetimeSeconds` (300).
  `XmqJwksProvider` refreshes JWKS on unknown keyId only. **No periodic revalidation loop exists.**
- `ClientSession::closeSession(expectedConnection)` (`ClientSession.cpp:455`) and
  `publishLastWill()` (`ClientSession.cpp:2562`) — the disconnect-with-will path; no timer hook
  exists for token expiry. `SessionState` transitions in `server/ClientSession/ClientSession.h`.
- `xmq.wsdl` — `authentication` (`:447-450`), `ManagementAuth` (`:1118-1135`), `otlp` (`:1011`)
  sections with `Settings` parsing in `server/Settings/Settings.{h,cpp}`; `validateOtlpSettings`
  (`:163`). New sections must be added following the same pattern (`xmq.wsdl` + `Settings` +
  validation + `--check-config` + UI where it is operator-visible).
- Tests: `test/ServerTests/` (Connection_*, JWTManagerTests, PskTests),
  `extension/jwt/tests/JwtTests.cpp`, `test/ExtensionTests/ExtensionHostTests.cpp`. Follow
  their style.

## The lifecycle trap

CONNACK is sent **synchronously** today — the broker never holds an indeterminate auth state.
The enhanced path must not regress that: `AUTH` exchange exists only between the CONNECT and
CONNACK (or the disconnect), and only for clients whose extension advertised the enhanced
capability. A bug to watch: the extension hop is asynchronous on a thread pool — state machine
transitions must be idempotent and safe if the session closes mid-exchange.

## Scope (both halves, not just one)

### A. MQTT 5 AUTH packet + re-authentication (protocol)

1. `base` codec: `AUTH` packet parse/serialize (topic-name-free; it carries AuthenticationMethod
   and AuthenticationData), reason codes 0x18 (Continue authentication) and 0x19 (Re-authenticate)
   in `ReasonCode`, with `toString` entries and tests.
2. `ClientSession` state machine: when the CONNECT carries an enhanced-authenticator
   `AuthenticationMethod` and the extension advertised the enhanced capability, the broker sends
   CONNACK? No — it sends `AUTH`-driven flow per MQTT 5: on CONNECT, the broker answers with
   reason code 0x18 (Continue authentication) in CONNACK if the extension requires more, then
   receives 0..n AUTH packets. (Read the MQTT 5 spec sections "Continue authentication" and
   "Re-authenticate" before writing anything — the flow is: CONNECT → CONNACK with
   reason 0x18 → AUTH → CONNACK with success, or CONNACK with failure reason.) Implement the
   happy path and the failure path (a documented reason code, connection closed, audit/log line).
3. Extension ABI: new capability flag (e.g. `XMQ_CAP_ENHANCED_AUTHENTICATOR`) + new optional
   `authenticate_enhanced` (or an extended `xmq_auth_request`/`xmq_auth_decision`) descriptor —
   additive only; existing `XMQ_CAP_AUTHENTICATOR` descriptors must still load.
4. Re-authentication: on a live connection, a client sends AUTH with reason 0x19
   (Re-authenticate); the broker re-runs the extension decision for the session and, on success,
   acknowledges; on deny, disconnects the client (will per the disconnect rules).
5. Audit events for AUTH failures and re-auth decisions where the control plane audits actions
   (follow the existing audit record shape in `server/AuditLog.*`).
6. Tests: packet codec round-trip, CONNACK 0x18 path, successful challenge/response, failure
   with reason code, re-authentication success/failure on a live connection. Unit tests under
   `test/` plus extension tests if the enhanced capability is wired to the jwt extension.

### B. Token lifecycle for `jwt` (recheck/revocation)

1. Optional periodic revalidation: a setting (e.g. `jwt.recheck_seconds`, 0 = off) that makes
   the extension periodically re-verify the token for connected clients whose extension
   advertised the periodic-recheck capability. Document the cost: one HTTP/JWKS re-verification
   per client per interval (or per config), and the metric/log line when a recheck fails.
2. Revocation/introspection: optional `jwks_url` re-check with a deny-list/introspection hook —
   per the plan, "optional introspection endpoint and deny-list/recheck policy". Keep the default
   behavior unchanged (no introspection) and add a config flag for it; wire the failure to the
   same disconnect path as expiry.
3. Disconnect on expiry/revocation: when the periodic recheck or an active expiry check fails,
   close the client session and publish the last will (same rules as `closeSession` +
   `publishLastWill`). The next CONNECT must fail with the documented authentication failure
   reason.
4. Tests: expired token → disconnect + will published; revoked/denied recheck → disconnect;
   next CONNECT fails; recheck off → unchanged behavior.

## Acceptance criteria

1. `make -j8 xmq_server xmq_unit_tests` builds clean and exits 0.
2. `~/.local/bin/xmq-tests-locked ./test/xmq_unit_tests --gtest_filter=*Auth*:*Jwt*:*Token*:*EnhancedAuth*`
   (or the project's equivalent runner) passes and the new tests are verifiably run — paste the
   summary line.
3. `xmq_server --check-config` accepts the new configuration keys and refuses invalid values —
   paste the output for a valid and an invalid config.
4. A test or scripted client scenario demonstrates: an AUTH challenge/response completes and
   the client connects; with the recheck on, an expired token causes the connected client to be
   disconnected with will published and the next CONNECT to fail. Paste the exact output.
5. `git log --oneline 1.2.5..HEAD` and `git diff --stat 1.2.5..HEAD` are shown to the reviewer;
   every criterion above or its unverified reason is reported.

## Do not

- Do not modify `xmq_public`, other worktrees, `~/workspace/sptk5`, `~/workspace/xmq_web_site`,
  or any host outside this tree.
- Do not run `make install`, restart the live broker, or touch `~/.local/bin` binaries.
- Do not edit `Testing/`, `tasks/`, `reports/` (this brief file included).
- Do not break the existing `XMQ_CAP_AUTHENTICATOR` extension ABI or the existing single-shot
  CONNECT flow. Do not reformat files you did not otherwise touch.
- Do not commit to any branch other than `task/xmq.task12` in this worktree. Never push.
