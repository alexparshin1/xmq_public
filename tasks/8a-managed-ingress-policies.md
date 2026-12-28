# Managed ingress JSON Schema policies (HiveMQ gap 8a)

Task tree `xmq.task8a`, one feature: move ingress JSON Schema validation from the
file-based `xmq_publish_schemas.json` to a managed, cluster-consistent store, exposed
through the Control API and the UI, with per-policy counters and a reject/redirect action.
The file path stays working: with a configuration database present, an empty managed
store imports the file once and says so; with no database, the file remains the source.

Scope stays inside 8a (not behaviour policies, transformations, or Sparkplug):

## 1. Shared store + policy engine
- New `server/Settings/SchemaPolicyStore` (SQL, cluster-shared, like `ConfigurationStore`
  but without per-node scoping): table `xmq_schema_policy` (id, name, enabled,
  topic_filter, schema_json, action, redirect_topic), `createSchema()`, `list()`, `find()`,
  `insert()`, `update()`, `remove()`.
- `server/PublishSchemaPolicies` gains a managed mode: same accept/reject semantics, plus
  per-policy counters (evaluated, rejected, redirected) and the redirect action.
- Publish path (`server/ClientSession/ClientSession.cpp` ~2024): on validation failure,
  increment the counter, then either reject (default, current behaviour, reason code
  `PayloadFormatInvalid`) or redirect the payload to the configured topic via the normal
  publish path with a `redirected` flag so the redirect cannot re-trigger its own policy.
  Retained-clear and internal cluster-control exemptions keep working.

## 2. Control API + UI
- New `schema_policy_control` operation in `xmq.wsdl` + `ControlService` (list / get /
  create / update / delete, counters in the list response), same shape as
  `extension_control`: JSON input, permission check, audit entry.
- New Policies screen in `gui-react/src/screen/` (modeled on ConfigurationsScreen):
  list, create/edit form (name, topic filter, JSON Schema, action reject/redirect,
  redirect topic), delete; per-policy counters shown; reload after save.

## 3. Keep the file working
- File `xmq_publish_schemas.json` stays the source when no database is configured.
- With a database: on start, if the managed store is empty and the file exists, import
  its entries (reject action, no redirect topic) — logged, one time.
- `doc/DataIntegration.md` updated; CHANGELOG entry.

## 4. Tests
- ServerTests: store round-trip (insert/list/update/remove/disable), publish-path
  reject + redirect behaviour with a managed policy, counters, file import.

## Acceptance criteria
1. `./utilities/xmq_tests ... PublishSchemaPolicies*` (new tests) exit 0.
2. `cmake . && make -j8` in this tree succeeds.
3. A managed policy created through the Control API rejects an invalid publish with reason
   code `Payload format invalid`, without a restart; the rejected counter increments.
4. A redirect policy republishes the payload to the configured redirect topic and increments
   the redirected counter; the redirect does not re-enter the same policy.
5. With no database, `xmq_publish_schemas.json` behaves exactly as before.
6. The managed store with a database present imports the file once and logs it.
7. `gui-react` build/test passes.
