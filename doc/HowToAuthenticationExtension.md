# HowTo: Authentication Extension

## 1. What we want to do

We want XMQ to admit MQTT clients by our own authentication rule instead of a password stored in
the broker: a directory, a token, a challenge/response protocol, or a service we operate. The
broker must decide at CONNECT whether the client may connect, optionally hold an MQTT 5 `AUTH`
dialog with the client, and optionally re-check the credential of an already connected client.

The worked example in this tree is the first **function demo** utility, `demo/auth/`:

- `libxmq_demo_auth.so` — an extension implementing `SCRAM-SHA-256` and `HMAC-SHA256` over MQTT 5
  `AUTH`;
- `xmq_demo_auth` — a command-line client that drives both exchanges and prints every packet.

`demo/auth/README.md` documents the wire protocols and CLI; this page explains how to build an
authentication extension of your own and connect it to XMQ.

## 2. How we do it

1. Build a shared-library extension against the extension ABI only (`extension/xmq_extension.h`
   and `extension/XmqExtension.h`). It links nothing of the broker.
2. Declare the capability the job needs:
   - `XMQ_CAP_AUTHENTICATOR` for a one-shot CONNECT decision (`authenticate()`), optionally with
     native groups (`authenticateWithGroups()`);
   - `XMQ_CAP_ENHANCED_AUTHENTICATOR` for an MQTT 5 `AUTH` exchange and re-authentication
     (`authenticateStep()`);
   - `XMQ_CAP_PERIODIC_RECHECK` to re-verify a connected client later (`recheck()`).
3. Read the extension's settings in `start()`/`reload()` through `setting("key", fallback)`,
   declare them in `xmq_setting[]`, and return a decision plus, for a challenge, the next message
   bytes the broker puts into `AUTH 0x18`'s `AuthenticationData`.
4. Keep exchange state in the extension keyed by client id, verify identities and proofs in
   constant time, abstain (`NOT_HANDLED`) on credentials the extension does not own, and fail
   closed (`SUBSYSTEM_ERROR`) when the store cannot be reached.
5. For a demo utility, pair the extension with a CLI under `demo/<name>/` and a ready-made
   `70-<name>.conf` fragment, as `demo/auth/` does with `DemoAuthExtension.cpp`,
   `DemoAuthMain.cpp` and `70-demo-auth.conf`.

## 3. What we get as a result

- The broker loads the library at startup, logs its name, capabilities and any settings error,
  and calls it on authentication threads — never on a thread carrying MQTT messages.
- At CONNECT the extension's answer becomes the broker's answer: `ALLOW` → `CONNACK Success`;
  `DENY` → authentication failure; `NOT_HANDLED` → the next authenticator in
  `xmq_extensions.conf` (and finally the broker's accounts) is asked; `SUBSYSTEM_ERROR` → the
  connection is refused because the answer could not be trusted.
- With the enhanced capability, the client and extension exchange `AUTH 0x18` messages and the
  exchange ends with `CONNACK Success`, `CONNACK Bad authentication method (0x8C)` if no extension
  handles the method, or `DISCONNECT AuthenticationFailed` when a live re-authentication is
  refused. The last will is published through the normal close path.
- With the re-check capability, a session whose credential stops verifying is disconnected with
  its last will, and the next CONNECT with the same credential is refused.
- A native-group `ALLOW` gives the broker the groups for the session's identity, which its ACL
  rules use for publish/subscribe permissions.
- The demo pair adds `libxmq_demo_auth.so` and the `xmq_demo_auth` CLI, and shows a successful
  `SCRAM-SHA-256`/`HMAC-SHA256` CONNECT, a live re-authentication and a refused wrong secret.

## 4. How to connect it to XMQ

Build, install, configure, and try it from the broker tree:

```sh
# 1. Build the broker and the demo extension/CLI.
cmake .
make -j8 xmq_server xmq_demo_auth xmq_demo_auth_cli

# 2. Install them. The extension goes to lib/xmq-extensions (not lib/xmq), the CLI to bin.
make -j8 install
# or copy the built files to your prefix:
#   lib/libxmq_demo_auth.so -> <prefix>/lib/xmq-extensions/
#   demo/auth/xmq_demo_auth -> <prefix>/bin/

# 3. Copy the configuration fragment beside xmq_server.conf and adjust "library" to the prefix.
mkdir -p ~/.local/etc/xmq/xmq_extensions.d
cp demo/auth/70-demo-auth.conf ~/.local/etc/xmq/xmq_extensions.d/

# 4. Validate the configuration (this checks the broker config and extension fragments; it does
#    not dlopen the library).
~/.local/bin/xmq_server --check-config

# 5. Start the broker and check the log: the extension must be logged as loaded with
#    "capabilities: ... authenticator=true".
~/.local/bin/xmq_server --configuration-file ~/.local/etc/xmq/xmq_server.conf

# 6. In another terminal, run one exchange (add --reauth to re-authenticate on the live connection).
~/.local/bin/xmq_demo_auth -h 127.0.0.1 -p 1883 -u alice -P secret -m SCRAM-SHA-256 --reauth
~/.local/bin/xmq_demo_auth -h 127.0.0.1 -p 1883 -u alice -P secret -m HMAC-SHA256 --reauth
```

The fragment names the extension, points at the installed library and holds the demo accounts:

```json
{
  "extensions": [
    {
      "name": "demo-auth",
      "group": "Authentication",
      "library": "/usr/local/lib/xmq-extensions/libxmq_demo_auth.so",
      "enabled": true,
      "required": false,
      "settings": {
        "users": "alice:secret\nbob:another-secret",
        "iterations": "4096"
      }
    }
  ]
}
```

`name` must match the name the library declares. Use `required: true` only when the broker must
not serve MQTT without this authenticator. When the extension is later combined with
`user-database` or another authenticator, keep this one returning `NOT_HANDLED` for ordinary
CONNECT credentials so it handles only its own methods.

## 5. How to verify it works

1. **The extension loads.** Start the broker with the fragment above and check the log for:

   ```
   [extensions] demo-auth: ready for methods SCRAM-SHA-256 and HMAC-SHA256
   [extensions] demo-auth 1.0 loaded from .../libxmq_demo_auth.so
   [extensions] capabilities: observer=false, authenticator=true, authorizer=false, ...
   ```

   A wrong setting (for example `iterations: "0"` or a missing `users`) is logged with the reason
   and the extension does not start.

2. **A challenge/response succeeds.** Run the client and check that it reaches `CONNACK Success`:

   ```sh
   ~/.local/bin/xmq_demo_auth -h 127.0.0.1 -p 1883 -u alice -P secret -m SCRAM-SHA-256 --reauth
   ```

   Expected lines include `AUTH 0x18 server-first`, `AUTH 0x18 client-final`,
   `AUTH 0x18 server-final ... (verified)`, `CONNACK Success`, then `AUTH 0x19 Re-authenticate`
   and `AUTH 0x00 Success (re-authenticated)`; the exit code is `0`. The same with
   `-m HMAC-SHA256` prints the nonce challenge, the keyed answer and the final `AUTH 0x00`.

3. **A wrong secret is refused.** The same command with `-P wrong` prints
   `CONNECT: CONNACK Bad user name or password` and exits with code `1`; a wrong answer during
   re-authentication prints `DISCONNECT Bad user name or password` (`0x86`,
   `AuthenticationFailed`) and closes the connection.

4. **An unknown method is refused with the right reason code.** A client that sends CONNECT with
   an `AuthenticationMethod` no enhanced authenticator handles gets `CONNACK Bad authentication
   method (0x8C)` instead of a generic failure. The broker unit tests cover this and the other
   exchange paths:

   ```sh
   ~/.local/bin/xmq-tests-locked ./test/xmq_unit_tests \
     --gtest_filter='*ChallengeResponse*:*AuthMethodUnsupported*:*Recheck*'
   ```

   The summary line must report `PASSED` with no failures; `RecheckTest` additionally exercises
   the `jwt` periodic re-check (expired token, last will published, next CONNECT refused).

5. **The broker configuration is valid.** `xmq_server --check-config` accepts a valid fragment
   and rejects invalid broker/extension keys it knows about (for example a `recheck_seconds`
   outside `0..86400`). Extension-specific settings are validated by the extension at start; the
   log line from step 1 is the check for them.

6. **Audit trail (when audit is enabled).** With audit logging enabled, the broker records
   enhanced authentication and re-authentication decisions as `auth.enhanced` and `auth.reauth`
   (and periodic re-checks as `auth.recheck`) in the audit file, with the client id, user and
   outcome.

---

The sections below cover each part in detail.

## 6. Choosing the authentication model

| Capability / hook | When it is used | Examples |
|---|---|---|
| `XMQ_CAP_AUTHENTICATOR` — `authenticate()` / `authenticateWithGroups()` | One-shot decision at CONNECT from username, password, client id, remote address and TLS state. | `user-database`, `ldap`, `jwt`, `http-auth` |
| `XMQ_CAP_ENHANCED_AUTHENTICATOR` — `authenticateStep()` | MQTT 5 `AUTH` exchange between CONNECT and CONNACK, and re-authentication (`AUTH 0x19`) on a live connection. | `demo/auth` (`SCRAM-SHA-256`, `HMAC-SHA256`) |
| `XMQ_CAP_PERIODIC_RECHECK` — `recheck()` | Periodic re-verification of a connected client's credential; a refusal disconnects it and publishes the last will. | `jwt` with `recheck_seconds` |

A password or bearer token presented whole at CONNECT needs only the first row. A dialog with the
client — a nonce challenge, SCRAM, OTP, challenge-response — uses `authenticateStep()`. Clients
that must be disconnected when a credential expires or is revoked need `recheck()` as well.
`authenticate()` should still be implemented on an enhanced authenticator and return
`XMQ_AUTH_NOT_HANDLED`: ordinary CONNECT clients then fall through to the next authenticator in
`xmq_extensions.conf` (or the broker's accounts) instead of being locked out.

## 7. Project layout and build

A demo utility lives under `demo/<name>/`:

```
demo/auth/
  CMakeLists.txt          # builds the extension and the CLI
  DemoAuthExtension.cpp   # libxmq_demo_auth.so
  DemoAuthMain.cpp        # xmq_demo_auth
  DemoAuthCrypto.h        # shared crypto/encoding helpers
  70-demo-auth.conf       # ready-made xmq_extensions.d fragment
  README.md               # protocol details and runnable examples
```

The extension is built with the helper the broker installs, so it gets the ABI headers and
nothing of the broker:

```cmake
FIND_PACKAGE(OpenSSL 3.0 QUIET)
IF (OPENSSL_FOUND)
    XMQ_ADD_EXTENSION(xmq_demo_auth SOURCES ${CMAKE_CURRENT_LIST_DIR}/DemoAuthExtension.cpp OPENSSL)
    INSTALL(TARGETS xmq_demo_auth
            LIBRARY DESTINATION lib/xmq-extensions
            RUNTIME DESTINATION lib/xmq-extensions)

    ADD_EXECUTABLE(xmq_demo_auth_cli ${CMAKE_CURRENT_LIST_DIR}/DemoAuthMain.cpp)
    SET_TARGET_PROPERTIES(xmq_demo_auth_cli PROPERTIES OUTPUT_NAME xmq_demo_auth)
    TARGET_LINK_LIBRARIES(xmq_demo_auth_cli xmq_base OpenSSL::Crypto)
ENDIF ()
```

Install the library into `lib/xmq-extensions` (never `lib/xmq`, which is served over HTTP by the
control service) and the CLI into `bin`. A standalone project can include the installed
`share/xmq/cmake/XmqExtension.cmake` and call `XMQ_ADD_EXTENSION` the same way; see
[`extension/README.md`](../extension/README.md) and `extension/new-extension.py`.

## 8. The extension skeleton

`DemoAuthExtension.cpp` derives from `xmq::XmqExtensionBase` and declares its capabilities and
settings:

```cpp
#include "extension/XmqExtension.h"

class DemoAuthExtension final : public xmq::XmqExtensionBase
{
public:
    using XmqExtensionBase::XmqExtensionBase;

    bool start() override;      // read settings, start any workers
    bool stop() override;       // stop workers, drop in-flight state
    bool reload() override;     // parse settings into a new immutable snapshot

    xmq_auth_decision authenticate(const xmq_auth_request& request) override
    {
        return XMQ_AUTH_NOT_HANDLED; // leave ordinary CONNECT to others
    }

    xmq_enhanced_decision authenticateStep(const xmq_enhanced_request& request,
                                           char* challenge, size_t challengeSize,
                                           size_t* challengeLength) override;

private:
    mutable std::mutex              m_configMutex;
    std::shared_ptr<const Config>   m_config;
    std::mutex                      m_exchangesMutex;
    std::map<std::string, Exchange> m_exchanges;
};

const xmq_setting demoAuthSettings[]{
    {.name = "users", .label = "Users",
     .description = "One 'username:secret' per line",
     .type = XMQ_SETTING_STRING, .default_value = nullptr, .choices = nullptr, .required = 0},
    {.name = "iterations", .label = "SCRAM iterations",
     .description = "PBKDF2-HMAC-SHA256 iteration count (1..1000000)",
     .type = XMQ_SETTING_INTEGER, .default_value = "4096", .choices = nullptr, .required = 0}
};

XMQ_DEFINE_EXTENSION_DESCRIBED(
    DemoAuthExtension, "demo-auth", "1.0",
    XMQ_CAP_AUTHENTICATOR | XMQ_CAP_ENHANCED_AUTHENTICATOR,
    "Demonstration enhanced authenticator: SCRAM-SHA-256 and HMAC-SHA256 over MQTT 5 AUTH",
    demoAuthSettings, "authentication")
```

The declared name must match `"name"` in the configuration. Declaring `xmq_setting` entries gives
the Extensions page labelled fields and types; values are read through `setting("key", fallback)`
in `start()` or `reload()`, not per connection.

`reload()` should build a complete new configuration object and swap it under a mutex only after
everything validates; a malformed value should log the reason and return `false`, leaving the old
snapshot in place. `authenticateStep()` copies the snapshot pointer, then does not hold the config
mutex while doing crypto or lookups.

## 9. Answering CONNECT

For one-shot authentication return one of:

- `XMQ_AUTH_ALLOW` — admit the client.
- `XMQ_AUTH_DENY` — refuse it (CONNACK `Bad user name or password`, `0x86`).
- `XMQ_AUTH_NOT_HANDLED` — no opinion; ask the next authenticator. Use this for credentials the
  extension does not recognise, otherwise installing it locks out every other account source.
- `XMQ_AUTH_SUBSYSTEM_ERROR` — the store or directory could not be reached; this must never look
  like `NOT_HANDLED` or `ALLOW`. The broker refuses the connection rather than admitting it
  unchecked.

`authenticate()` runs on an authentication thread owned by the broker, never on a thread carrying
messages, so blocking I/O is expected and does not stall other clients. Do not call back into the
broker from it, and keep the answer independent of the extension's own caches when the credential
may have changed.

For native group permissions, set `static constexpr bool NativeGroups = true;` and override
`authenticateWithGroups(request, groups)`: a successful `ALLOW` passes the group names to the
broker as the session's native identity groups (`resolveGroup`/an authorizing extension is not
involved). A group that maps to no rule grants no permissions; native permissions fail closed.

## 10. Answering the MQTT 5 AUTH exchange

With `XMQ_CAP_ENHANCED_AUTHENTICATOR`, the client names an `AuthenticationMethod` in CONNECT. The
broker calls `authenticateStep()` for every step and sends the extension's answer as an `AUTH`
packet:

- `XMQ_ENHANCED_CONTINUE` — write the next challenge bytes into `challenge` (at most
  `challengeSize`, currently 4096 bytes) and set `*challengeLength`; the broker sends `AUTH 0x18`.
- `XMQ_ENHANCED_ALLOW` — finish: CONNACK Success at CONNECT, or `AUTH 0x00` for re-authentication.
- `XMQ_ENHANCED_DENY` — refuse: CONNACK failure at CONNECT, or `DISCONNECT AuthenticationFailed`
  on a live session (which publishes the last will through the ordinary close path).
- `XMQ_ENHANCED_SUBSYSTEM_ERROR` — treated as a refusal; never admit on "could not tell".
- `XMQ_ENHANCED_NOT_HANDLED` — this extension does not know the method; continue to the next one.
  If no loaded extension handles the method, CONNECT is refused with `Bad authentication method`
  (`0x8C`).

The request (`xmq_enhanced_request`) carries `client_id`, `username`, `password`,
`remote_address`, `protocol_version`, `encrypted`, `is_reauth`, `method` and `method_data`.
`method_data` is the `AuthenticationData` of the previous step; at the first CONNECT-time step it
is the CONNECT's `AuthenticationData` property, so a SCRAM client-first message can travel in
CONNECT. MQTT 5 `AUTH` packets have no payload (section 3.15.3): exchange messages always travel
in the `AuthenticationData` property.

On a live connection, a client starts re-authentication with `AUTH 0x19` under the same method.
`is_reauth` is `1`; the exchange runs the same state machine and ends with `AUTH 0x00` or a
disconnect. A re-authentication must prove the credential again — do not simply return `ALLOW`.

State handling rules:

- `authenticateStep()` runs on an authentication thread, so it may block on a directory or
  database, but it must not touch the connection or write buffer; the broker owns those.
- Key exchange state by `client_id` (and method) under a mutex, not by a global variable; several
  connections run concurrently.
- Keep every step idempotent and safe if the session closes mid-exchange. Remove state on final
  allow/deny and prune abandoned exchanges (the demo drops them after ten minutes).
- Check the identity in the exchange against the CONNECT identity: `SCRAM-SHA-256` requires the
  SCRAM `n=` user to equal the MQTT username, and `HMAC-SHA256` binds the client id into the MAC.
- Cap sizes: reject method data longer than a sensible limit before parsing, validate nonces and
  base64, and compare proofs/MACs in constant time.
- Never log secrets, proofs or the password; log the user, method and outcome instead.

## 11. Periodic re-check

With `XMQ_CAP_PERIODIC_RECHECK`, override `recheck(const xmq_auth_request&)`. It is called on an
authentication thread when the broker's timer fires for a session this extension authenticated.
Return `ALLOW` to keep the client, `DENY` or `SUBSYSTEM_ERROR` to close the session (the last will
is published), `NOT_HANDLED` to keep it. A re-check must re-run the full check against current keys
and revocation data and must not consult the extension's decision cache. The extension advertises
its interval through its settings; the broker arms its timer for the smallest positive interval
among loaded re-check extensions and tracks each session's next due time.

## 12. The demo pair and its protocols

`demo/auth/` is the first "function demo" utility. `DemoAuthExtension.cpp` reads the `users` map
once in `reload()`, keeps a mutex-protected table of in-flight exchanges keyed by client id, and
implements two methods:

- **`SCRAM-SHA-256`** — client-first in CONNECT `AuthenticationData` →
  `AUTH 0x18` server-first (`r=`, `s=`, `i=`) → client-final (`c=`, `r=`, `p=`) →
  `AUTH 0x18` server-final (`v=`) → empty `AUTH 0x18` acknowledgement → `ALLOW`. The server keeps
  only `StoredKey` and `ServerKey` for the exchange; the client verifies `v=`.
- **`HMAC-SHA256`** — `AUTH 0x18` with a 16-byte hex nonce → client answers
  `hex(HMAC-SHA256(secret, nonce + ":" + client_id))` → constant-time check → `ALLOW`/`DENY`.

Both methods reject a wrong secret with `CONNACK Bad user name or password` and support
re-authentication through `AUTH 0x19`. `DemoAuthMain.cpp` implements the client side of both
exchanges and prints each packet (`--reauth` runs the second exchange). Full wire details and
output examples are in [`demo/auth/README.md`](../demo/auth/README.md).

## 13. Security checklist

- `NOT_HANDLED` for credentials/methods the extension does not own; `SUBSYSTEM_ERROR` on outages.
- Settings parsed only in `start()`/`reload()` into an immutable snapshot; malformed values reject
  the reload or start with a clear log line.
- No secrets in logs or error strings; no secret echoed in CONNECT for challenge/response methods.
- Constant-time comparisons; random nonces from `RAND_bytes`/SPRNG; bounded input sizes.
- Re-authentication really verifies the credential again; abandoned exchange state is pruned.
- Build produces a shared library with no link to `libxmq_*`; install under
  `lib/xmq-extensions`.
- Test with `xmq_server --check-config`, a valid and a wrong credential, re-authentication, an
  unknown method and a reload with changed settings.
