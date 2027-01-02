# Certificate-bound MQTT identity and revocation

Experimental in XMQ 1.1.2; requires the paired SPTK 5.6.21. The automatic revocation checking
described below (HiveMQ gap plan item 13) requires SPTK 5.6.27, whose `configureServerTlsHandshake`
hook carries an OCSP staple into a listener's TLS handshake.

TLS encryption alone does not bind MQTT's username to the client certificate. These optional
policies bind that username to a verified certificate and check certificate revocation. They
run before password authentication, session lookup or takeover, and cannot be overridden by a
successful password or another authenticator.

## Configuration

Configure the broker keys under `connections.ssl_keys`:

```json
{
  "cafile": "/etc/xmq/certs/client-ca.pem",
  "keyfile": "/etc/xmq/certs/server.key",
  "certfile": "/etc/xmq/certs/server.crt",
  "verify_depth": "3",
  "identity_field": "cn",
  "crlfile": "/etc/xmq/certs/clients.crl.pem"
}
```

`identity_field` is optional:

| Value | MQTT username must equal |
|---|---|
| omitted, empty, `off` | No certificate identity binding |
| `cn` | The subject's sole Common Name |
| `san_uri` | The sole URI Subject Alternative Name |
| `san_email` | The sole email Subject Alternative Name |

Matching is exact and case-sensitive. The selected field must occur exactly once: no fallback
from SAN to CN, no choosing the first of several values, no wildcard matching or prefix removal.
An empty MQTT username is refused. The broker verifies the client-authentication purpose,
trust chain, certificate lifetime and configured verification depth; issuer names alone do not
establish trust. Certificate names must be issued under a controlled enrollment policy.

**This does not replace password authentication.** The client still sends its ordinary MQTT
username and password/token; its authenticator must accept them. The matching username is the
subject of the existing groups and topic permissions. Unknown or disabled local accounts do not
gain access just by obtaining a certificate. No new user database or ACL engine is introduced.

**The policy is node-wide, not per listener.** Enabling either identity binding or CRL checking
requires a certificate on every MQTT connection, including WS/WSS, bridges and cluster links.
Plain TCP/WS is refused, so it cannot bypass the policy. Provision certificates for every peer
before enabling it; cluster peers using username `cluster` need a selected identity of `cluster`.
It does not affect the separate web/control service's login. With both options unset, existing
TCP, TLS, WS and WSS authentication behaves as before.

The SSL Keys page offers identity selection and a PEM CRL-bundle upload. Apply the keys there
for new connections; when editing the configuration file directly, restart the broker.
Untouched upload fields retain installed files. To remove CRL enforcement, clear `crlfile` in
the configuration and restart. Setting identity to Off alone does not disable CRL enforcement.

## TLS version floor

`tls_version` under `connections.ssl_keys` sets the lowest TLS version the broker's `MQTT+SSL` and
`MQTT+WSS` listeners accept:

```json
{
  "keyfile": "/etc/xmq/certs/server.key",
  "certfile": "/etc/xmq/certs/server.crt",
  "verify_depth": 0,
  "tls_version": "1.2"
}
```

| Value | Effect |
|---|---|
| omitted, empty | The TLS library's default; an existing configuration behaves as before |
| `"1.2"` | A client offering TLS 1.1 or older is refused during the handshake |
| `"1.3"` | A client offering TLS 1.2 or older is refused during the handshake |

The version is one property of the certificate, so it applies to every TLS listener, not to one
port. A value other than these three is refused by `--check-config` and by the key page rather
than read as "no floor". Pre-shared key clients are TLS 1.2 only, so a listener that serves them
cannot require 1.3. Applying the key page raises or lowers the floor for connections made from
then on, without a restart.

## CRL operation

An omitted or empty `crlfile` disables that uploaded list, not revocation checking as a whole:
the automatic sources below still apply when configured. A configured PEM file must contain
current, correctly signed CRLs for every issuer of the verified client chain (including
intermediate issuers). Full-chain CRL verification is enabled. A revoked certificate, absent
list, wrong issuer, invalid signature, expired list or unreadable file refuses MQTT CONNECT.
Each list must specify both `lastUpdate` and `nextUpdate` and be current. There is no fail-open
mode.

At each CONNECT the broker rereads the CA and CRL files and verifies the chain on a completion
worker, not a receive worker. There is no cached ALLOW that could conceal a CRL update. Distribute
the bundle to **every node**, replacing files atomically before `nextUpdate`; a missing or expired
bundle can prevent every client and cluster peer from reconnecting. Monitor this separately.

An uploaded bundle is one way to feed the check. The broker can also fetch a list itself from a
distribution point - see [Automatic revocation checking](#automatic-revocation-checking) below -
and can ask an OCSP responder about a connecting client's certificate. With none of those set and
no `crlfile`, there is no revocation check at all; setting any of them fails closed.

Revocation is checked at CONNECT, not continuously. **Existing connections are not terminated
when a certificate is revoked or expires.** Disconnect affected clients operationally when
immediate revocation is needed. The same check runs on MQTT reconnect even when TLS resumes.
This is not a complete certificate lifecycle service: issuance, renewal, distribution and
immediate eviction remain operator responsibilities.

## Automatic revocation checking

HiveMQ gap plan item 13. Four settings under `connections.ssl_keys` let the broker check
revocation on its own, without an uploaded bundle. All are off by default, so a configuration
written before they existed behaves exactly as before, and every one of them fails closed: a
check that cannot be satisfied refuses the connection rather than letting it through.

```json
{
  "cafile": "/etc/xmq/certs/client-ca.pem",
  "keyfile": "/etc/xmq/certs/server.key",
  "certfile": "/etc/xmq/certs/server.crt",
  "verify_depth": "3",
  "identity_field": "cn",
  "ocsp_responder_url": "http://ocsp.example.com",
  "ocsp_url": "http://ocsp.example.com",
  "crl_url": "http://crl.example.com/ca.crl",
  "ocsp_refresh_seconds": "3600"
}
```

| Setting | Effect |
|---|---|
| `ocsp_responder_url` | The broker fetches the status of **its own** certificate and staples the responder's answer into every TLS handshake, so `openssl s_client -status` shows a response. The answer is validated before it is stapled - one the broker cannot vouch for is not stapled, and the handshake continues without it rather than failing. Stapling is an optimisation; it never admits or refuses a client on its own. |
| `ocsp_url` | The URL the status of a connecting **client's** certificate is asked of at MQTT CONNECT. The broker asks the configured responder; a distribution point or AIA pointer embedded in the client certificate is not consulted. A revoked certificate refuses the CONNECT; so does a status that cannot be determined, and so does a responder that cannot be reached. There is no fail-open mode. Requires a client CA and a positive verify depth, like the identity and CRL policies. |
| `crl_url` | Where a CRL is fetched from - a URL or a file path; the bytes may be PEM or DER. The list is fetched on a timer and checked at each CONNECT, replacing the need to upload a bundle by hand. A fetched list that is missing or expired refuses the CONNECT rather than skipping the check. The fetched list is added to the check beside the configured `crlfile`; the broker does not read CRL distribution points embedded in certificates. Requires a client CA and a positive verify depth. |
| `ocsp_refresh_seconds` | How often the staple and the fetched CRLs are refreshed, in seconds. Absent or `0` means the default, `3600`. A failed refresh retries within a minute, so a responder that comes back is noticed without waiting a full interval. |

The certificate file the broker presents must carry its issuer chain, or the issuer must be in the
configured `cafile`, so the OCSP request for the broker's own certificate can be built. The
broker asks the responder configured here and does not read AIA or CRL distribution points
embedded in certificates.

`ocsp_url` and `crl_url` decide whether a **client** is admitted; `ocsp_responder_url` only reports
the **server's** status to clients that support stapling. The stapling state is refreshed on its own
timer and applied through the SPTK `configureServerTlsHandshake` hook; a staple that cannot be
fetched or validated degrades to stapling nothing, never to refusing connections.

Each of these can be overridden on a single encrypted listener with the per-listener fields
`ocsp_responder_url`, `ocsp_url` and `crl_url` on `Listener`; an empty or absent value falls back to
the global `ssl_keys` value. The revocation state is refreshed without a restart, and a CRL fetched
from its distribution point replaces the previous list on the next refresh cycle.

## Verification

`test/ServerTests/CertificateIdentity.cpp` generates an isolated CA, certificates and signed CRLs
at runtime. Tests cover CN/SAN matching, username substitution, ambiguous/missing identities,
expired/untrusted certificates, missing/malformed/expired CRLs and CRL replacement. MQTT tests
exercise real TLS connections, password authentication, plaintext/missing-certificate refusal
and revocation on reconnect.

Run:

```sh
./test/xmq_unit_tests --gtest_filter='CertificateIdentityTests.*'
./test/xmq_unit_tests --gtest_filter='CertificateRevocationTests.*'
```

`test/ServerTests/CertificateRevocationTests.cpp` covers the item 13 automation: OCSP stapling on
a configured listener (read off the wire with a raw TLS handshake requesting the status extension,
what `openssl s_client -status` shows), a revoked or unknown client certificate refused at
CONNECT, a GOOD/REVOKED answer cached and an UNKNOWN one asked again, a CRL fetched from its
distribution point replacing the old list without a restart (PEM or DER), a per-listener responder
override, enabling stapling after start without a restart, a CRL-only policy, validation of
http/https/empty/plain-listener values, and an unreachable responder refusing the connection. The
staple is dropped rather than served stale when its refresh fails. The test generates its own CA,
certificates and an in-process OCSP responder and CRL server at runtime.
