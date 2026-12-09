# Brief: `memory_limit` — a broker-wide ceiling on queued message bytes

Part two of item 9 of `doc/MosquittoGapPlan.md`. Part one, the client and connection limits, is
`tasks/process-limits.md` and is independent of this task except that both add fields to
`ServerLimits`.

## Context

Mosquitto's `memory_limit` is a ceiling on broker heap. When an allocation would cross it, the
message in hand is dropped and the client that caused it is disconnected. XMQ bounds a **session**
(`queue_limits.max_size` / `max_bytes`) but nothing bounds the **process**, so many slow consumers,
or one large retained set fanned out to many sessions, still grows the broker until the host's OOM
killer acts.

Wrapping `operator new` across a code base this size is not the change to make. **The decision is
taken in this brief and is not yours to revisit:** the limit bounds *broker-managed message bytes* -
the payload and topic bytes of messages held in session queues, which is where the growth that
causes OOM actually comes from. It does not bound the process RSS, TLS buffers, or the retained
message store, and the documentation says so in those words. Do not start with an allocator.

Verified facts (read before changing anything):

- The bytes are already counted per queue: `MessageQueue::m_queuedBytes`
  (`base/MessageQueue.h:146`) is the sum of payload plus topic name for the messages a session
  holds, in flight and waiting. `messageBytes()`
  (`base/MessageQueue.cpp:40-52`) is the definition of a message's size and is the only one to use.
- `m_queuedBytes` is written at **eight** places in `base/MessageQueue.cpp`: `:210`, `:217`, `:246`,
  `:296`, `:318`, `:353`, `:438`, `:450`, and reset to zero in `clear()` at `:318-319`. This is the
  trap of the task: adding a broker-wide counter beside each site is how one of them gets missed,
  and a missed subtraction turns the ceiling into a slow leak that eventually refuses everything.
  Centralise: two private helpers that adjust `m_queuedBytes` **and** the broker counter together,
  and no direct assignment to `m_queuedBytes` anywhere else.
- `MessageQueue` lives in `base/` and may not include `server/`; the shared counter therefore lives
  in `base/` too and is passed in. The queue is created lazily, from a const path, in
  `BaseClientSession::inflightQueueUnlocked()` (`common/BaseClientSession.cpp:88-107`), through
  `make_shared<MessageQueue>(...)` at `:100`; the constructor is
  `MessageQueue(uint16_t maxInflightMessages, ForwardMessage forwardMessage)`
  (`base/MessageQueue.h:38`). The destructor is `base/MessageQueue.cpp:56`.
- A `ClientSession` has the server: `ClientSession`'s constructor
  (`server/ClientSession/ClientSession.cpp:95-127`) already reads
  `server->getSettings()->m_queue_limits`. `BaseClientSession` does not hold a server, so the
  pointer must be handed to it explicitly.
- The per-session check is in `ClientSession::enqueueMessage` (`server/ClientSession/ClientSession.cpp`),
  at the `qos != Qos::Qos0` branch around `:1018-1027`, which returns 0 after raising
  `countDroppedPublish()`. That counter is the existing `$SYS/broker/messages/publish/dropped`
  metric (`server/SystemStatistics.cpp:38`, `SysTopicKind::BrokerMessagesPublishDropped`), readable
  in tests through `SystemStatistics::getValue(...)` (`server/SystemStatistics.h:190`). No new
  metric is required, and **do not add one**: the published `$SYS` topic set is documented.
- `ServerLimits` is generated from `xmq.wsdl:113-157`; do not hand-edit `service/CServerLimits.*`
  or `service/CXmqWSDL.cpp`. Defaults are the JSON in `server/Settings/Settings.cpp:188`, and
  `builtInDefaults()` (`:477-490`) means a field absent from that JSON is null, not zero.
  Validation is `validateConfigurationValues()` (`server/Settings/Settings.cpp:905-1015`), whose
  established shape is the lease check at `:1006-1011` and is reached by
  `Settings::checkConfiguration()`, that is, by `xmq_server --check-config`.
- Restored sessions go through their own path: `ClientSessionManager::load()`
  (`server/ClientSession/ClientSessionManager.cpp:168-182`) builds sessions whose queues are filled
  by `MessageQueue::restoreMessage` (`base/MessageQueue.cpp:236-248`). Accounting inside the queue
  covers them without extra work - which is another reason the counter belongs in the queue.

## What to build

1. **The counter.** New header `base/BrokerMemory.h` with

   ```cpp
   class XMQ_EXPORT BrokerMemory final
   {
   public:
       void add(uint64_t bytes);
       void remove(uint64_t bytes);           // saturating: never wraps below zero
       [[nodiscard]] uint64_t bytes() const;
   private:
       std::atomic_uint64_t m_bytes {0};
   };
   ```

   Header-only (inline methods) is fine; no `.cpp` unless something needs one. It holds a count and
   nothing else: the **limit is read from the settings at the check site**, so the screen can change
   it without the counter having to be told.

2. **Wire the queue to it.** `MessageQueue` gains a third constructor parameter,
   `std::shared_ptr<BrokerMemory> brokerMemory = {}`, stored as a member (`{}` keeps every existing
   caller and every queue with no broker - bridge and test clients - compiling and working). Destroy
   it with the queue: the destructor must subtract whatever it still holds, and `clear()` must
   subtract in full. Then replace every `m_queuedBytes += x` / `-= x` / `= 0` with the two helpers
   described above so the broker counter and the session counter cannot disagree.

3. **Hand it over.** Add `void setBrokerMemory(std::shared_ptr<BrokerMemory>)` and a member to
   `BaseClientSession` (`common/BaseClientSession.h`, next to `m_inflightQueue` at `:253`), and pass
   it in the `make_shared<MessageQueue>` call at `common/BaseClientSession.cpp:100`. Call the setter
   from `ClientSession`'s constructor with the server's instance.

4. **Own it.** `Server` gets `std::shared_ptr<BrokerMemory> brokerMemory() const` (member in
   `ServerData`, created in its constructor beside the session manager). Nothing else is needed:
   the counter is a sink that sessions report to.

5. **Setting.** Add `memory_limit` to `ServerLimits` in `xmq.wsdl` (`xsd:long`, `minOccurs="0"`,
   `minInclusive 0`, documentation "broker-managed message bytes held in session queues; 0 means no
   limit"), add `"memory_limit": 0` to the `"server_limits"` JSON, and refuse a negative value in
   `validateConfigurationValues()` with
   `The configuration key 'server_limits.memory_limit' should not be negative.`

6. **Enforce.** In `ClientSession::enqueueMessage`, in the `qos != Qos::Qos0` branch that already
   asks `queue->canAccept(...)`, first check the broker ceiling:

   ```cpp
   const auto limit = server().getSettings()->m_server_limits.m_memory_limit.asInteger();
   if (limit > 0 && m_brokerMemory && m_brokerMemory->bytes() + publishedBytes(message) > static_cast<uint64_t>(limit))
   {
       countDroppedPublish();
       return 0;
   }
   ```

   `server()` is the accessor the class already uses (`server().systemStatistics()` at `:931`);
   `m_brokerMemory` is the member added in step 3. Same reading of settings and same accounting
   helper as the rest of the class. The drop is already
   visible in `$SYS/broker/messages/publish/dropped`; log it at `LogPriority::Debug` through the
   existing log-subject mechanism at most once per second if a log line is added at all - a flood of
   slow consumers must not turn into a flood of log lines.

7. **Document the ceiling's scope.** `xmq_web_site/src/documentation/SetupDocumentation.jsx`, the
   server-limits table (`allow_duplicate_messages` row at `:1017`): state plainly that this bounds
   broker-managed message bytes in session queues, not process RSS and not the retained store. Then
   `gui-react/src/screen/ServerLimitsScreen.jsx` (state, `componentDidMount` copy, save payload, one
   input row) and `gui-react/src/help/ParameterHelp.js` (`server_limits.memory_limit`). From
   `~/workspace/xmq_web_site` run `node scripts/sync-documentation.js` and then `node
   scripts/sync-documentation.js --check` (must exit 0); never edit `gui-react/src/documentation/`
   by hand.

## Tests

New file `test/BrokerMemoryTests.cpp` (the test glob at `test/CMakeLists.txt:6-34` covers `*.cpp` at
the root and has `CONFIGURE_DEPENDS`). Use `MessageQueue` directly with a trivial forward callback,
no server needed:

1. Two queues sharing one `BrokerMemory`: queue a message in each, the counter equals the sum of
   both queues' `messageBytes`; `clear()` on one leaves the other's bytes.
2. Destroying a queue that still holds messages returns its bytes to the counter.
3. A queue that refuses a message by its own limit adds nothing to the counter.
4. `remove()` past zero saturates at zero and does not wrap.
5. A message delivered and then acknowledged returns its bytes (drive `receiveAck` with the same
   packet id, or whatever the existing `test/InflightQueueTests.cpp` uses - read it first; it is the
   pattern to copy).

Then an integration case in `test/ServerTests/Connection_MemoryLimit.cpp`, fixture
`ServerTests_Suite` (compare `test/ServerTests/Connection_AckProperties.cpp` for the shape, and
`test/ServerTests/CertificateIdentity.cpp:298-320` for `MqttClient::connect` returning a
`ReasonCode`):

6. Set `server()->getSettings()->m_server_limits.m_memory_limit` to a small value with an RAII guard
   that restores it; connect a subscriber that does not read, publish until messages stop being
   queued, and assert `server()->systemStatistics()->getValue(SysTopicKind::BrokerMessagesPublishDropped)`
   moved and that the queued bytes are at or under the limit.

## Build, test, check

```bash
cd /home/alexeyp/workspace/xmq_public
cmake .                                  # regenerates service/ from xmq.wsdl
make -j8 xmq_unit_tests xmq_server
./test/xmq_unit_tests --gtest_filter='XMQ_BrokerMemoryTests.*:XMQ_ConnectionMemoryLimitTests.*:XMQ_InflightQueue.*'
./xmq_server --check-config -c xmq_server.conf
```

The suite starts an in-process broker and needs the Redis the other tests use
(`redis_server:6379`). If it is unreachable, report the run as unverified with the error, never as
passed.

## Must not happen

- Do not wrap `operator new`, do not add an allocator, and do not rename the limit to mean process
  RSS.
- Do not assign `m_queuedBytes` directly after the helpers exist; every mutation goes through them,
  and the destructor and `clear()` included.
- Do not add a new `$SYS` topic. The drop is counted by the existing one.
- Do not edit `service/CServerLimits.*` or `service/CXmqWSDL.cpp` by hand.
- Do not commit or push. Do not reformat files you touch. Do not run the load-test stand or any
  release step. Do not change `xmq_server.conf`.
- Do not create files in `Testing/`, `reports/` or `tasks/`.

## Acceptance criteria

Each item names the command and the observable result; paste the command and its output. A check
that could not be run is reported as unverified with the reason, never as passed.

1. `cmake . && make -j8 xmq_unit_tests xmq_server` exits 0; paste the last build line and
   `git diff --stat`.
2. `git diff xmq.wsdl` shows only the `memory_limit` element; paste the hunk.
3. `grep -n "m_queuedBytes" base/MessageQueue.cpp` shows the field touched only inside the two
   helpers, the member declaration and its initialisation; paste the grep.
4. `./test/xmq_unit_tests --gtest_filter='XMQ_BrokerMemoryTests.*'` reports `[  PASSED  ]` with all
   five cases named; paste the summary block.
5. The integration case passes and the assertion names the drop counter; paste the test lines and
   the `[  PASSED  ]` line, or the reason it could not be run.
6. `./test/xmq_unit_tests --gtest_filter='XMQ_InflightQueue.*'` still passes; paste the summary
   line.
7. `./xmq_server --check-config -c xmq_server.conf` exits 0 and prints `is valid`. Then on a copy in
   `/tmp` with `"memory_limit": 1048576`, rerun: exit 0; with `-1`: non-zero exit and a message
   naming `server_limits.memory_limit`. Paste all three outputs.
8. `cd ~/workspace/xmq_web_site && node scripts/sync-documentation.js && node
   scripts/sync-documentation.js --check` exits 0; paste the second command's output and
   `git status --short` in both repositories.
