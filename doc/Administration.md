# Administrative RBAC and Identity-Provider Login

The management interface (HTTP control API and web UI) uses the accounts and groups in the
accounts database. The `Administrators` group always grants every administrative permission.
Other groups grant only the named administrative permissions assigned to them.

## Permissions

| Permission | Allows |
|---|---|
| `read_state` | Dashboard, client sessions, statistics, subscriptions, metrics history, alerts |
| `edit_config` | Listeners, limits, logging, persistence, bridges, the web service and settings |
| `edit_security` | TLS keys/certificates, audit settings, initial setup |
| `manage_users` | Users, groups and their permissions, topic permissions, Mosquitto import, user export |
| `manage_cluster` | Cluster control |
| `manage_sessions` | Client control: disconnect, delete session, subscriptions |
| `manage_server` | Server control: start/stop MQTT, pause/resume, reload configuration and extensions |
| `backup` | Diagnostic archive download |
| `manage_extensions` | Extensions, data integrations, Prometheus, OpenTelemetry, history, alerts, traces |

Every control operation checks exactly one permission. A refusal names the missing permission in
its answer and is written to the audit log with `result=failure` and
`detail="missing permission: <permission>"`. `Login` and `SetupState` require no permission:
`Login` returns the authenticated account's permission set, and `SetupState` answers before
anyone has signed in.

`Administrators` members have all nine permissions. Assigning permissions to another group is
an `update` action on `UserGroupControl`; the group's permissions are returned by `list`.
Permissions are stored in the accounts database (`xmq_user_group_permission`) and are read on
every call, so editing a role applies to existing sessions immediately.

## Management identity federation

The optional `management_auth` section of `xmq_server.conf` chooses how the management interface
authenticates a login:

```json
"management_auth": {
  "mode": "local",
  "group_mappings": ""
}
```

`mode` is `local` (default), `jwt` or `ldap`. The capability is also included in the split
configuration shape, so it stays in the node's configuration file when the rest of the
configuration lives in a shared database.

### JWT / OIDC

```json
"management_auth": {
  "mode": "jwt",
  "group_mappings": "xmq-admins => Administrators\nxmq-readers => Operators",
  "jwt": {
    "algorithm": "RS256",
    "secret": "",
    "public_key": "",
    "jwks_url": "https://idp.example/realms/xmq/protocol/openid-connect/certs",
    "jwks_ca_file": "",
    "issuer": "https://idp.example/realms/xmq",
    "audience": "xmq",
    "username_claim": "preferred_username",
    "groups_claim": "groups",
    "clock_skew_seconds": 30,
    "timeout_seconds": 5
  }
}
```

When `mode` is `jwt`, `Login` takes the token from the `Authorization: Bearer` header or, for
the sign-in form, from the `password` field when it has JWT shape. The token is verified with
the configured algorithm and key (`secret` for HS256; `public_key` or `jwks_url` for
RS256/ES256), and `iss`, `exp`, `nbf` and optional `aud` are checked. The account name comes
from `username_claim` (with a fallback to `sub`); the groups claim may be a string or an array
and is mapped through `group_mappings`. Without `group_mappings`, claim values are used as XMQ
group names. A missing mapped group refuses the login. The user account is created in the
accounts database with no local password if it does not exist; the session carries the mapped
groups and receives their permissions.

`issuer` is required. Only the configured algorithm is accepted and a verification key is
required even when the token claims `alg: none`.

### LDAP / Active Directory

```json
"management_auth": {
  "mode": "ldap",
  "group_mappings": "cn=xmq-admins,ou=groups,dc=example,dc=org => Administrators",
  "ldap": {
    "uri": "ldaps://directory.example:636",
    "start_tls": true,
    "directory_type": "ldap",
    "nested_groups": false,
    "base": "dc=example,dc=org",
    "bind_dn": "cn=svc-xmq,dc=example,dc=org",
    "bind_password": "secret",
    "user_filter": "(uid={username})",
    "group_filter": "",
    "ca_file": "",
    "timeout_seconds": 3
  }
}
```

`uri` is `ldaps://host[:port]` or `ldap://host[:port]` with `start_tls` (plaintext binds on
`ldap://` without StartTLS are refused). The login binds with the supplied username and password
after finding the unique user entry under `base`; membership is checked at each group DN in
`group_mappings` using `(member={dn})` (or `(member:1.2.840.113556.1.4.1941:={dn})` for nested AD
groups). The mapped XMQ group names must exist in the accounts database. As with JWT, a missing
local account is created with no local password, and the session carries the mapped groups.

### Audit

Successful logins are recorded with `source=jwt` or `source=ldap` and the mapped XMQ groups in the
audit detail; failures carry the provider's refusal reason (for example `JWT login failed: token is
expired or has no expiry`). Role changes are recorded as `group.add`, `group.update` and
`group.remove` with the permission list for updates.
