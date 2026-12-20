# Brief: every place a Variant is read as bool or integer while it holds a string

Priority: hot-path correctness. The same defect shows up twice: as a wrong value (a string that
`asBool()` reads by its first letter, an integer that is parsed on every access) and as cost on the
publish path, where `server_limits` fields are re-read and re-parsed per message. One of them is
already visible in the P2P numbers of the 1.2.2 line — see "Why now".

Deliverable: **an inventory, one row per site**, and the change that makes each site's Variant hold
the type it is read as. This brief is the inventory first: a site whose Variant type cannot be
proven is reported as unproven, not guessed.

## The mechanism, verified

- `sptk::WSInteger`, `sptk::WSBool` and the other `WS*` scalars wrap a `sptk::Variant`
  (`/home/alexeyp/workspace/sptk5/code/sptk5/wsdl/WSBasicTypes.h`).
- `WSInteger::defaultDataType()` is `VAR_INT` (`:946`) and `WSBool`'s is `VAR_BOOL`, but a
  `WSInteger`/`WSBool` constructed with a *name* is `setNull(VAR_INT)`/`VAR_BOOL` and only becomes a
  number or a bool when it is filled through `load(const xdoc::SNode&)` (`src/wsdl/WSBasicTypes.cpp`:
  `WSBool::load` at `:142`, `WSInteger::load` at `:334`) or `load(const String&)` (`:154`, `:369`).
  Any other path that puts a string into `value()` leaves a `VAR_STRING` behind a type that is read
  as a number.
- `Variant::asBool()` on a `VAR_STRING` is documented in `sptk5/Variant.h:337-344` as: first char
  `'Y','y','T','t'` is true, `'N','n','F','f'` is false. So a string `"false"` reads as `false` by
  luck, `"no"` reads as `false` by luck, and `"0"`, `"off"`, `"none"`, `"2"` read as **true**.
- `Variant::asInteger()` on a `VAR_STRING` parses the text on every call. There is no cache.
- `WSRestriction` validates the *string form* of the value (today's example: an absent listener
  field reported as `The value '' is invalid for restriction on element Listener.proxy_protocol in
  WSRestriction.cpp:124`), which is how a type mismatch surfaces as a configuration refusal.

## Why now

`server/ClientSession/ClientSession.cpp` reads `server_limits` per published message or per
delivery: `m_memory_limit.asInteger()` (`:1091`), `m_queue_qos0_messages.asBool()` (`:995`),
`m_allow_duplicate_messages.asBool()` (`:1619`), `m_max_qos.asInteger()` (`:1646`), and
`Subscription.cpp`'s `m_upgrade_outgoing_qos.asBool()` per delivery. A diagnostic A/B on the home
stand between the 1.2.2 baseline (`77e79d9`) and the last 1.2.2-line build (`79cb933`) shows the
P2P p50 moving 215 → 218 µs and p90 286 → 296 µs with the same client binary and the same bench
profile, so per-message settings reads are a candidate for a few percent that nobody asked for.

## Scope

- Every `asBool()`, `asInteger()`, `asInt64()`, `asFloat()` call on a `sptk::Variant` or on a
  `WS*` wrapper, in `server/`, `storage/`, `service/`, `utilities/`, `common/`. There are 467 in
  the tree; the inventory does not need a row per call when several calls read the same object, but
  it must name the object, the file and the line of the first read.
- The type the object actually holds at that moment: `VAR_BOOL`/`VAR_INT` (fine), `VAR_STRING`
  (the defect), or unknown (unproven — say so and say what would prove it).
- The load path that filled it: configuration JSON, the cluster-store row (PostgreSQL), the REST
  control interface, a scenario file, or a default.

Not in scope:

- `sptk5` itself. `WSBool::load(const String&)` throwing on anything but `"true"`/`"false"` is the
  library's contract; if a fix belongs there, record it as a finding for the SPTK repository and do
  not change it here.
- Rewriting the settings model. Converting a value once at load and keeping the field typed is the
  fix; a new settings abstraction is not.
- The publish-path caches themselves. Making the read cheap is this brief's business; where the
  cached copy lives is the caller's design and must keep "a limits update applies without restart".

## Method

1. Build with the instrumentation: a temporary `assert`-style hook in `Variant::asBool()`,
   `asInteger()`, `asInt64()` and `asFloat()` that logs `file:line` (or a backtrace) when the type
   is `VAR_STRING`. It is a local, uncommitted build change; it is not part of the deliverable.
2. Exercise every load path with that build: `xmq_server --check-config` on the bench profile and
   on a full GUI-written configuration, the broker start, one REST `SetStatistics`/limits round
   trip, `xmq_query`, and the unit suite.
3. Turn the caught sites into rows: object, file:line, held type, load path, and the one-line fix
   (`setInteger`/`setBool` at load, or a typed accessor).
4. Fix, then repeat steps 1-2 and show the hook silent.

## Acceptance criteria

1. `tasks/` is unchanged apart from this brief; the inventory lives where the work records it, and
   every row names object, `file:line`, held Variant type, load path and the fix applied.
2. The instrumented build, while running `xmq_server --check-config -c ~/bench-1.2.2/xmq_server.conf`
   on thinker11 and while serving the P2P diagnostic mentioned above, prints **no** `VAR_STRING`
   reads after the fix. Paste the command and the (empty) output.
3. `~/.local/bin/xmq-tests-locked ctest --test-dir <build dir> --output-on-failure` reports the
   same passed count as before the change, with the summary line pasted.
4. `git diff --stat` lists only the files whose variants were retyped and, if any, the new test;
   paste it.
5. No `sptk5` change is made and pushed as part of this work; a library-side finding, if any, is
   listed in the inventory as a note for the SPTK repository.
6. A site that could not be proven is marked unproven with the reason; it is never reported as
   fixed.
7. For every settings field the publish path reads, paste the measured cost of one read
   (`asInteger()` on a `VAR_STRING` vs a `VAR_INT`, 1e8 iterations, same binary) and the resulting
   P2P p50/p90 from the diagnostic A/B, before and after.
