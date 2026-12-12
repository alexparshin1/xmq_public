# Broker State Query

`GetStatistics` answers the fixed questions every deployment watches. This answers the one an
operator thinks of during an incident, or a script asks every minute: how many clients are on this
listener, how many subscriptions are there to this filter, how many topics are there under this
tree. The answer is **one number**. There is no row-returning form and nothing that writes state,
which is what lets a query run against the live broker under the locks its state already has.

XMQ 1.2.2 and later. The Control API operation is `CountState`; `xmq_query` is the command-line
client.

## The language

```
SELECT COUNT(<target>) [WHERE <condition> [AND <condition> ...]]
```

Keywords are case-insensitive, a trailing `;` is allowed, and the whole query is one string.
Whitespace and line breaks are free.

```
SELECT COUNT(clients) WHERE listener = 'tcp:1883' AND connected = true
SELECT COUNT(subscriptions) WHERE filter = 'sensors/#'
SELECT COUNT(topics) WHERE topic = 'sites/+'
SELECT COUNT(clients) WHERE client_id LIKE 'pump-%' AND queue_depth >= 100
```

## Targets

| Target | What is counted |
| --- | --- |
| `clients` | Client sessions - connected ones and restored ones with no connection. |
| `subscriptions` | Subscription records: one per client and filter. A filter held by three clients is three records. |
| `topics` | Concrete topic names the broker has seen since it started. |

`topics` is the operator's tree: subscription filters (anything containing `+`, `#` or the
`$share/` prefix) are cached by the same factory but are not topics, and the broker's own
`$SYS/` and `$cluster/` namespaces are outside the count. A bare `SELECT COUNT(topics)` therefore
counts the same set as `WHERE topic = '#'`.

A bridge's subscription is a cluster link rather than a client subscription, and contributes
nothing to `subscriptions`.

## Fields

A condition names a field the target has; a field the target does not have is refused, and the
message lists the ones it does have.

| Target | Fields |
| --- | --- |
| `clients` | `client_id`, `listener`, `connected`, `clean_session`, `queue_depth` |
| `subscriptions` | `filter`, `client_id` |
| `topics` | `topic` |

### Comparisons

`=` and `<>` compare text exactly. `LIKE` supports `%` (any run of characters, including none) and
`_` (exactly one character); there is no escape character, and the comparison is case-sensitive.
`<`, `<=`, `>`, `>=` are available on `queue_depth` only, which counts the messages waiting in the
session's in-flight queue.

| Field | Comparisons | Notes |
| --- | --- | --- |
| `client_id` | `=`, `<>`, `LIKE` | The client id as the broker holds it. |
| `listener` | `=`, `<>`, `LIKE` | See below. |
| `connected` | `=`, `<>` | `true` when the session currently has a connection. |
| `clean_session` | `=`, `<>` | `true` for a session that ends with its connection. |
| `queue_depth` | `=`, `<>`, `<`, `<=`, `>`, `>=` | Messages in the in-flight queue. |
| `filter` | `=`, `<>`, `LIKE` | Text of the filter the client asked for, `$share/<group>/` prefix included. |
| `topic` | `=`, `<>` | An MQTT filter; see below. |

A text value is single-quoted, and two quotes inside it are one quote: `client_id = 'it''s here'`.
A boolean is `true` or `false`, unquoted.

**`listener`** accepts the key the broker uses internally, its wording in a log line, or the part
that varies: `'tcp:1883'`, `'port 1883'` and `'1883'` name the same TCP listener;
`'unix:/run/xmq/xmq.sock'`, `'socket /run/xmq/xmq.sock'` and `'/run/xmq/xmq.sock'` name the same
socket listener. Both key and wording are compared for `LIKE`. A session with no connection (a
restored one) has no listener, so no `listener` condition matches it.

**`topic`** takes an MQTT filter and is matched as MQTT matches a filter against a topic name:
`'sites/#'` counts the whole tree, `'sites/+'` exactly one level below `sites`. `LIKE` is refused
there because it would silently mean string matching instead. `<>` is the same test inverted.

**`filter`** is compared as text, deliberately: MQTT defines no containment between two filters, so
`filter = 'sensors/#'` counts the subscriptions that asked for exactly that, not the ones a message
on `sensors/1` would reach.

## Refusals

These are refused rather than reinterpreted, and the message quotes the query and says what is
accepted:

- anything that is not `SELECT COUNT(...)` - an `INSERT`, `UPDATE`, `DELETE` or any other write
  verb is named as a write, `SELECT *` and `SELECT <field>` as a request for rows;
- an unknown target, or an unknown field for the target;
- a value of the wrong type: a boolean written as a number, a number quoted, a text value without
  quotes;
- a comparison the field cannot make, such as `LIKE` on `queue_depth`, `<` on `connected`, or
  `LIKE` on `topic`;
- a dangling or trailing clause.

When the broker is not running the request is refused with "The broker is not running, so it holds
no clients to count" and the like. A zero would read as "nothing matched", which is a different
statement.

## The Command Line: `xmq_query`

```
xmq_query [options] <query>
```

It signs in to the Control API of the node named by the configuration, posts the query, and prints
the number on one line. Exit code 0 means the count was printed; 1 means the query or the call
failed, and the reason is on standard error.

| Option | Meaning |
| --- | --- |
| `-f`, `--configuration-file` | Configuration whose Control API port and certificate are used. |
| `--api-host` | Host the configuration interface listens on (default `127.0.0.1`). |
| `--api-port` | Its port; zero takes it from the configuration. |
| `--admin-user` | Administrator account (default `admin`). |
| `--admin-password` | Administrator password. Required. |
| `--ca-file` | Trusted certificate for the interface's TLS port. |
| `--insecure` | Do not verify the interface's certificate. For a node whose certificate cannot be trusted from this machine. |

```
xmq_query --admin-password "$ADMIN_PASSWORD" "SELECT COUNT(clients) WHERE connected = true"
xmq_query --admin-password "$ADMIN_PASSWORD" "SELECT COUNT(clients) WHERE listener = '1883'"
xmq_query --admin-password "$ADMIN_PASSWORD" "SELECT COUNT(subscriptions) WHERE filter LIKE 'sensors/%'"
xmq_query --admin-password "$ADMIN_PASSWORD" "SELECT COUNT(topics) WHERE topic = 'sites/#'"
```

A script asks for one figure and compares it:

```
waiting=$(xmq_query --admin-password "$ADMIN_PASSWORD" \
          "SELECT COUNT(clients) WHERE queue_depth >= 1000") || exit 1
[ "$waiting" -gt 0 ] && echo "$waiting clients are queueing"
```

## The Control API

`CountState` takes one string and returns one number:

```json
POST /CountState
{"query": "SELECT COUNT(clients) WHERE connected = true"}

{"result": {"success": true}, "count": 12}
```

A refusal is HTTP 200 with `result.success` false and the reason in `result.description`, the same
shape every other operation uses. `count` is absent when the query was refused or no broker is
running, so a caller cannot mistake a refusal for zero. The operation needs the same administrator
sign-in as the rest of the Control API.

## What a query costs

The walk is a single pass over the state under the locks that state already takes, with no snapshot
built and no list of records formed: clients under the session manager's shared lock, subscription
records as a lookup of the subscription tree passes them, topics under the topic factory's reader
lock. Publishers and subscribers are not stopped for longer than a lookup of the same structure
stops them, and the request itself runs on the Control API's own threads, not an MQTT worker.

The cost is therefore proportional to the state, not to the answer: a broker with a million topics
walks a million names to count twelve. This is an operator's tool, not something to put on a timer
per subscriber.

## Limitations

- One node answers: a cluster's clients and subscriptions live per node, and nothing here fans out
  or sums across nodes.
- `topics` counts names the broker has cached since it started. A topic no client subscribes to
  and no retained message holds stays counted until restart, because the factory does not forget
  names.
- A cluster link is a client session with the `cluster` user name, so it is counted as a client
  like any other session. A bridge is a client of the remote broker and is not counted here.
- There is no ordering, grouping or history: one criterion, one number.
