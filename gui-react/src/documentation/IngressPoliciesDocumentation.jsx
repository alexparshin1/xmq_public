import React from "react";
import DocumentationPage from "./DocumentationPage";

export default function IngressPoliciesDocumentation() {
    return <DocumentationPage page="ingress-policies">
        <section>
            <h4 id="ingress-policies">Ingress policies</h4>

            <p>
                An ingress policy validates the payload of every MQTT publish that matches its
                topic filter against a JSON Schema before the message is delivered, retained or
                stored for a session. A policy that fails validation runs its configured action:
                reject the publish, redirect it to another topic, drop it, or disconnect the
                publisher.
            </p>

            <p>
                Policies are managed cluster-wide in the <code>xmq_schema_policy</code> table of
                the shared configuration database (the SQLite file beside the configuration by
                default, or the PostgreSQL/MySQL accounts database). The <b>Ingress Policies</b>
                screen (Configuration → Ingress Policies) and the <code>SchemaPolicyControl</code>
                control operation create, edit, enable, disable and delete them without a broker
                restart. Every node loads the same set; a change made through one node takes effect
                on the next reload of that node.
            </p>

            <h4 id="ingress-policies-schema">Writing a JSON Schema</h4>

            <p>
                A schema is a JSON Schema Draft 2020-12 document. The MQTT payload is parsed as
                UTF-8 JSON and validated against the schema: a payload that is not valid JSON (or
                not valid UTF-8) fails validation. The schema is compiled when the policy is saved,
                and a schema that does not compile is refused before anything is stored.
            </p>

            <p>
                For a sensor reading published to <code>sensors/+/reading</code>, a schema that
                requires an object with a numeric <code>temperature</code>, a non-empty
                <code>unit</code> and an optional <code>timestamp</code> looks like this:
            </p>

            <pre className="userManualCode">{`{
  "type": "object",
  "required": ["temperature", "unit"],
  "properties": {
    "temperature": { "type": "number", "minimum": -100, "maximum": 200 },
    "unit": { "type": "string", "enum": ["C", "F", "K"] },
    "timestamp": { "type": "string" }
  },
  "additionalProperties": false
}`}</pre>

            <p>
                Common JSON Schema keywords:
            </p>

            <table className="userManualTable">
                <thead><tr><th>Keyword</th><th>What it requires</th></tr></thead>
                <tbody>
                <tr><td><code>type</code></td><td>The JSON type: <code>object</code>, <code>array</code>, <code>string</code>, <code>number</code>, <code>integer</code>, <code>boolean</code> or <code>null</code>, or a list of them.</td></tr>
                <tr><td><code>required</code></td><td>An array of property names that must be present.</td></tr>
                <tr><td><code>properties</code></td><td>A schema for each named property of an object.</td></tr>
                <tr><td><code>additionalProperties</code></td><td><code>false</code> rejects properties not listed in <code>properties</code>; a schema validates their values.</td></tr>
                <tr><td><code>items</code></td><td>A schema applied to every element of an array.</td></tr>
                <tr><td><code>minimum</code>, <code>maximum</code></td><td>Inclusive numeric bounds.</td></tr>
                <tr><td><code>minLength</code>, <code>maxLength</code>, <code>pattern</code></td><td>String length and regular-expression checks.</td></tr>
                <tr><td><code>enum</code>, <code>const</code></td><td>A fixed set of allowed values, or one exact value.</td></tr>
                <tr><td><code>anyOf</code>, <code>oneOf</code>, <code>allOf</code>, <code>not</code></td><td>Combine other schemas.</td></tr>
                </tbody>
            </table>

            <p>
                The full language is defined by the
                {" "}<a href="https://json-schema.org/understanding-json-schema/" target="_blank" rel="noopener noreferrer">JSON Schema
                documentation</a>. Protobuf payloads are not validated by ingress policies yet.
            </p>

            <h4 id="ingress-policies-actions">What happens on a failed validation</h4>

            <p>
                A policy evaluates every publish matching its topic filter and takes one action:
            </p>

            <ul>
                <li><b>reject</b> (default): the publish is refused. On MQTT 5 the acknowledgement
                    carries the <code>Payload format invalid</code> reason; MQTT 3 clients get the
                    plain acknowledgement and the message is not delivered.</li>
                <li><b>redirect</b>: the payload is republished to the configured redirect topic
                    through the internal delivery path, so the redirect never re-enters
                    validation. The publisher sees a successful acknowledgement. Optional user
                    properties, written one per line as <code>key=value</code>, are added to the
                    redirected message as MQTT 5 user properties.</li>
                <li><b>drop</b>: the publish is acknowledged as accepted but delivered nowhere and
                    retained nowhere.</li>
                <li><b>disconnect</b>: the publisher's connection is closed, with an MQTT 5
                    DISCONNECT carrying <code>Payload format invalid</code>, and its last will is
                    published.</li>
            </ul>

            <p>
                Policies are checked in creation order and the first matching rule that fails
                decides. Cluster links and broker-internal control topics are exempt. Per-node
                counters <code>evaluated</code>, <code>rejected</code>, <code>redirected</code>,
                <code>dropped</code> and <code>disconnected</code> are shown on the Ingress
                Policies screen and through the control API; they reset when policies are
                (re)loaded.
            </p>

            <h4 id="ingress-policies-managed">Files, permissions and limits</h4>

            <p>
                With no configuration database configured, create
                <code>xmq_publish_schemas.json</code> beside the broker configuration and restart
                MQTT to enforce it: each key is an MQTT topic filter and each value a schema file
                path relative to the policy file. When a database is present, an empty managed
                store imports that file once at startup and logs it; after that the store is the
                source of truth and the file is no longer consulted.
            </p>

            <p>
                Changing policies requires the <code>edit_config</code> permission and every
                mutation is written to the audit log. Per-topic policy parameters beyond the topic
                filter, Protobuf schemas, and payload transformation scripts are not part of
                ingress policies.
            </p>
        </section>
    </DocumentationPage>;
}
