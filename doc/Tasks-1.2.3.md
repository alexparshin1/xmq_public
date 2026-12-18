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
