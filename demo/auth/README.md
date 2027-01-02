# Demo authentication: SCRAM-SHA-256 and HMAC-SHA256 over MQTT 5 AUTH

For the general guide to writing an authentication extension, with this demo as the worked
example, see [`doc/HowToAuthenticationExtension.md`](../../doc/HowToAuthenticationExtension.md).

This is a demonstration pair, not a production authenticator:

- `libxmq_demo_auth.so` — a broker extension declaring `XMQ_CAP_ENHANCED_AUTHENTICATOR`. It drives
  MQTT 5 `AUTH` exchanges for two authentication methods:
  - `SCRAM-SHA-256` — mutual challenge/response without sending the password (RFC 5802 / RFC 7677,
    without channel binding).
  - `HMAC-SHA256` — a nonce challenge answered with an HMAC of the shared secret.
- `xmq_demo_auth` — the command-line client that speaks both exchanges and prints every packet, so
  the AUTH flow can be seen end to end.

The extension stores its demo users in its own settings as plaintext `user:secret` lines. That is
fine for a demo and wrong for production; do not put real accounts there.

## Build

From the broker tree:

```sh
cmake .
make -j8 xmq_server xmq_demo_auth xmq_demo_auth_cli
```

The extension lands in `lib/libxmq_demo_auth.so`, the client at `demo/auth/xmq_demo_auth`.

## Configure the broker

Copy the ready-made fragment [`70-demo-auth.conf`](70-demo-auth.conf) into
`xmq_extensions.d/` beside `xmq_server.conf` (or merge it into `xmq_extensions.conf`), then set
`library` to the prefix the extension was installed into — for example
`/usr/local/lib/xmq-extensions/libxmq_demo_auth.so` or
`~/.local/lib/xmq-extensions/libxmq_demo_auth.so`. The fragment contains:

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

| Setting | Default | Meaning |
|---|---|---|
| `users` | — | One `username:secret` per line; the extension refuses to start without it. |
| `iterations` | `4096` | PBKDF2-HMAC-SHA256 iterations used by SCRAM-SHA-256 (1..1000000). |

The extension abstains on ordinary CONNECT credentials (`XMQ_AUTH_NOT_HANDLED`), so a broker can
keep `user-database` or another authenticator for password clients and use this one only when a
client names one of the two methods.

## Try it

SCRAM-SHA-256, followed by a re-authentication on the live connection:

```sh
demo/auth/xmq_demo_auth -h 127.0.0.1 -p 1883 -u alice -P secret -m SCRAM-SHA-256 --reauth
```

```
CONNECT with AuthenticationMethod=SCRAM-SHA-256, AuthenticationData=client-first
AUTH 0x18 server-first: r=...,s=...,i=4096
AUTH 0x18 client-final: c=biws,r=...,p=...
AUTH 0x18 server-final: v=... (verified)
AUTH 0x18 client acknowledgement
CONNACK Success
AUTH 0x19 Re-authenticate, AuthenticationData=client-first
AUTH 0x18 server-first: r=...,s=...,i=4096
AUTH 0x18 client-final: c=biws,r=...,p=...
AUTH 0x18 server-final: v=... (verified)
AUTH 0x18 client acknowledgement
AUTH 0x00 Success (re-authenticated)
```

HMAC-SHA256:

```sh
demo/auth/xmq_demo_auth -h 127.0.0.1 -p 1883 -u alice -P secret -m HMAC-SHA256 --reauth
```

```
CONNECT with AuthenticationMethod=HMAC-SHA256
AUTH 0x18 challenge nonce: b7675bc9cffcbe6661fe0eb17282878b
AUTH 0x18 HMAC-SHA256 answer: c5c07e0a6ebfa81c5db5bffc05ed1cc5404caf567208134492957b79948e4eb7
CONNACK Success
AUTH 0x19 Re-authenticate
AUTH 0x18 challenge nonce: d360e5ce9ec28e0cab7af930168fa2c0
AUTH 0x18 HMAC-SHA256 answer: d05ff5d5371a2f3bb3275ebac4df7269d9a37e60dcad7806e2dc62495ee9b7e1
AUTH 0x00 Success (re-authenticated)
```

A wrong secret is refused:

```sh
demo/auth/xmq_demo_auth -h 127.0.0.1 -p 1883 -u alice -P wrong -m SCRAM-SHA-256
# ...
CONNECT: CONNACK Bad user name or password
# exit code 1
```

Options: `-h/--host`, `-p/--port`, `-i/--client-id`, `-u/--username`, `-P/--password`,
`-m/--method` (`SCRAM-SHA-256` or `HMAC-SHA256`), `--reauth`, `--quiet`, `--help`, `--version`.
Exit code `0` on success, `1` on connection or authentication failure, `2` on usage errors.

## What happens on the wire

1. The client sends CONNECT with MQTT 5 properties `AuthenticationMethod` and, when the method
   needs it, `AuthenticationData` (SCRAM's client-first message). The secret itself is never in the
   CONNECT packet.
2. The broker hands the method and CONNECT's `AuthenticationData` to the extension. Every
   `Continue` decision becomes `AUTH 0x18` carrying the extension's challenge bytes in the
   `AuthenticationData` property; the client answers with `AUTH 0x18` and its own
   `AuthenticationData`. The AUTH packet has no payload (MQTT 5 section 3.15.3): all exchange
   data travels in the `AuthenticationData` property.
3. `Allow` completes CONNECT with `CONNACK Success`. `Deny` gets `CONNACK Bad user name or password`
   (`0x86`).
4. To re-authenticate, the client sends `AUTH 0x19` on the live connection; the same exchange
   runs again and ends with `AUTH 0x00` on success or `DISCONNECT Not authorized`/`0x86` on
   refusal.

### SCRAM-SHA-256

Standard SCRAM messages are carried in the `AuthenticationData` property of the AUTH packets:

1. Client (in CONNECT `AuthenticationData`): `n,,n=<user>,r=<client nonce>`.
2. Server (`AUTH 0x18`): `r=<client nonce><server nonce>,s=<base64 salt>,i=<iterations>`.
3. Client (`AUTH 0x18`): `c=biws,r=<combined nonce>,p=<base64 proof>`.
4. Server (`AUTH 0x18`): `v=<base64 server signature>`.
5. Client (`AUTH 0x18`, empty data): acknowledgement so the broker can finish the exchange with
   `CONNACK Success` / `AUTH 0x00`.

The server stores only the PBKDF2-derived `StoredKey` and `ServerKey` for the duration of the
exchange; the client checks `v=` to authenticate the broker. Channel binding (`p=...` GS2 header)
and authorization ids are not supported and are refused.

### HMAC-SHA256

HMAC messages are carried in the `AuthenticationData` property of the AUTH packets:

1. Server (`AUTH 0x18`): a 16-byte nonce, hex encoded (32 characters).
2. Client (`AUTH 0x18`): `hex(HMAC-SHA256(secret, nonce + ":" + client_id))`, lowercase.
3. `Allow` on a matching constant-time comparison; otherwise `Deny`.

The client identifier is part of the MAC so an answer captured for one connection cannot be
replayed by another client id.
