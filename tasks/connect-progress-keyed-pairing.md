# Brief: connect progress — keyed pairing instead of FIFO

## Context

The 1.2.3 release plan (`doc/Tasks-1.2.3.md`, item 0) is a measurement gate: the connections
scenario pairs a connect start with its CONNACK through one FIFO queue shared by every client
thread, so a sample can be paired with **another connection's** start. Completions arrive out of
order (128 worker threads, `ScenarioEngine.cpp:625` `threadCount = 128`), and the head of the queue
is popped for whichever CONNACK lands first. The result is a tail that is not the broker's: the
2026-12-16 16:01 run of `500K-Connections-5000-rate` reports p99 5824 µs in the first interval
against a p50 of 412 µs, and the tail smears across later intervals (30000 ms: p99 1592 µs,
60000 ms: p99 2480 µs). The figure is comparable between brokers — one client measures all three —
but it cannot resolve the few-microsecond differences 1.2.3 is made of. Until this is fixed, no
later item can be shown to have helped.

Verified facts (read before changing anything):

- The connect path uses the **FIFO** pairing of `RoundTripLatency`:
  - `scenario/ScenarioEngine.cpp:513` — `progress->latency.sent()` (no argument) pushes the start
    time into the shared `sptk::SynchronizedQueue m_started`.
  - `scenario/ConnectProgress.h:25` — the CONNACK completion callback calls
    `self->latency.received()` (no argument), which pops the **head** of that same queue
    (`scenario/RoundTripInterval.cpp:362-390`). The callback carries no connection identity.
  - `scenario/ScenarioEngine.cpp:497-526` — `connectClientAsync` receives `clientIndex` as a
    parameter (line 499) but does not pass it into the completion callback.
- The **keyed** pairing already exists in the same class and is already tested, but is wired to
  nothing in production:
  - `scenario/RoundTripInterval.h:104-111, 258-268` — `sent(uint32_t sequence)` records the start
    under `m_startedBySequence`; `received(uint32_t sequence)` finds its own start by key, erases
    it, and counts an unmatched delivery (no send under that key) without shifting the rest.
  - `scenario/RoundTripInterval.cpp:258-268` (`sent`), `264-268` (`cancel`), `392-421`
    (`received(sequence)`).
  - The only callers of the keyed form are tests: `test/ScenarioTests/ScenarioTests.cpp:200-236`
    (`RoundTripLatencyTests.sequencesPairOutOfOrderAndLostMessagesDoNotShiftTheRest`). Production
    connect code calls the FIFO form.
- A **second, unrelated** pairing class exists and must not be confused with this one:
  `scenario/PublishPairing.h:16` (`PublishPairing`) pairs **messages** (publish/subscribe) by a
  sequence carried in the payload; it is used at `ScenarioEngine.cpp:1910-1916, 1956` and tested at
  `ScenarioTests.cpp:29-49`. `ConnectProgress::latency` is a `RoundTripLatency`, not a
  `PublishPairing`. Do not touch the publish path.
- `MqttClient` has a per-instance index (`client/MqttClient.cpp:151-152`, getter `:881-884`,
  setter `:886-889`), but `connectClientAsync` creates the client without setting it
  (`ScenarioEngine.cpp:512`), so `getClientIndex()` is not the connect-path `clientIndex`. The key
  must be the `clientIndex` parameter, captured into the callback.

## The figure we are chasing (the baseline, as measured)

The baseline is the 2026-12-16 run already filed under `LoadTest/results/Bench/XMQ/1.2.3/`
(`500K-Connections-5000-rate.txt`: p50 428 µs, p99 2144 µs, first-interval p99 5824 µs). Per the
user, 1.2.3 before any change is effectively 1.2.2 and does **not** need re-measuring; those filed
numbers are the "before". The acceptance of this item is that the **measurement becomes
trustworthy**, not that the broker gets faster — the broker-side gains are later items measured
with this corrected instrument.

## Agreed design (confirmed with the user 2026-12-16; do not relitigate)

1. Keep the connect path on `RoundTripLatency`, but switch it from the FIFO `sent()`/`received()`
   to the **keyed** `sent(sequence)`/`received(sequence)` that already exists. Do not write a new
   pairing mechanism; reuse the tested one.
2. The key is the connect-path **`clientIndex`** (unique within the group; `ConnectProgress::latency`
   is one object per group, so there are no cross-group collisions). Capture it into the completion
   callback — do not rely on `MqttClient::getClientIndex()`.
3. A CONNACK whose key has no recorded start (a duplicate, a warm-up, a reconnect) is counted
   unmatched and changes no percentile — that is the existing `received(sequence)` behaviour, keep
   it.
4. The three checks from the plan are the acceptance of this item:
   - two runs of the same broker give p50 within 5 % of each other;
   - an injected synthetic delay of 100 µs per connect moves the reported p50 by 100 ± 10 µs;
   - the start time is kept per connection, keyed so that a completion finds its own.

## What to build

1. **`scenario/ConnectProgress.h`** — give `completion()` a key parameter and call the keyed
   `received`:
   - change the signature to take the connect-path key (e.g. `size_t key`);
   - the lambda calls `self->latency.received(key)` instead of `self->latency.received()`.
   Keep the `counted->exchange(true)` guard and the `connected`/`finished` bookkeeping exactly as
   they are — only the latency call changes.
2. **`scenario/ScenarioEngine.cpp`** — pass the key through:
   - line 513: `progress->latency.sent(clientIndex)` instead of `progress->latency.sent()`;
   - line 517: pass `clientIndex` into `progress->completion(...)` so the callback can call
     `received(clientIndex)`.
   The `clientIndex` parameter already exists at line 499; nothing else in the connect loop changes.
3. **Tests** in `test/ScenarioTests/ScenarioTests.cpp`, beside
   `RoundTripLatencyTests.sequencesPairOutOfOrderAndLostMessagesDoNotShiftTheRest`:
   - a `ConnectProgress`/`RoundTripLatency` connect case where completions arrive **out of order**
     and each is still paired with its own start (the FIFO version would mis-pair it);
   - a completion with no recorded start is unmatched and does not move the percentiles;
   - keep the existing FIFO and publish-pairing tests green.
4. **The synthetic-delay check** — the plan wants "an injected synthetic delay of 100 µs per connect
   moves the reported p50 by 100 ± 10 µs". Find the cheapest honest way to inject a known delay on
   the connect path in a test or a diagnostic build (a `sleep_for(100µs)` between `sent()` and the
   CONNACK, or a test hook), and assert the reported p50 moves by the injected amount. If no clean
   injection point exists without touching production timing, add the narrowest test-only hook and
   say so in the brief's evidence.

## What must not happen

- No commit, no push. Work stays in the working tree.
- Do not touch `Testing/`, `tasks/` (this brief excepted) or `reports/`.
- Do not touch anything under `LoadTest/results/` — the baseline numbers are filed there and are
  the record; do not rewrite them.
- Do not change the publish/message path (`PublishPairing`, `ScenarioEngine.cpp:1900-1956`) or its
  tests.
- Do not change what the broker checks on a CONNECT, the pace-maker, or the scenario JSON files —
  this item is about the **client's measurement**, not the broker's behaviour.
- Do not remove the FIFO `sent()`/`received()` methods from `RoundTripLatency` if any other caller
  still uses them; check first (`grep`), and only deprecate the connect path's use of them.
- Do not run the farm build. Build in place: `cmake . && make -j8`.

## Acceptance criteria

Each item names the command and the observable result; paste the command and its output. A check
that could not be run is reported as unverified with the reason, never as passed.

1. `cmake . && make -j8 xmq_scn xmq_unit_tests` exits 0; paste the last build line and
   `git diff --stat`.
2. `git diff scenario/ConnectProgress.h scenario/ScenarioEngine.cpp` shows the key threaded through
   and the two latency calls switched to the keyed form, and nothing else; paste the diff.
3. `./test/xmq_unit_tests --gtest_filter='RoundTripLatencyTests.*'` reports `[  PASSED  ]` with the
   existing cases plus the new out-of-order and unmatched cases; paste the summary block including
   test names.
4. The publish-pairing tests still pass unchanged:
   `./test/xmq_unit_tests --gtest_filter='*PublishPairing*:*Pairing*'`; paste the summary line.
5. The synthetic-delay check: paste the command that injects 100 µs and the reported p50 before and
   after, showing the move is within 100 ± 10 µs. If the injection is a test-only hook, paste the
   hook and the assertion.
6. Two consecutive runs of the same broker on the stand give p50 within 5 % — run only if the stand
   is reachable; a failure here aborts the check, it is never reported as passed or skipped:
   ```
   ssh -o BatchMode=yes -o ConnectTimeout=10 thinker11 true
   ```
   If this exits non-zero, paste its output and stop: the stand is unreachable, the conditions are
   invalid. Only when it passes, run the connections scenario twice against the same broker and
   paste both p50 figures and the percentage difference. A diagnostic A/B of the client change is
   run with `xmq_scn` directly against a broker built in place and is **not** filed as the published
   set; do not write into `LoadTest/results/Bench/`.
7. `grep -n "latency.sent()\|latency.received()" scenario/ScenarioEngine.cpp scenario/ConnectProgress.h`
   prints nothing — the connect path no longer uses the FIFO form; paste the (empty) output.
8. Nothing under `LoadTest/results/` changed: `git status --short LoadTest/results/` shows no
   modified tracked result file; paste the output.