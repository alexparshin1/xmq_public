import React from "react";
import {errorWindow, informationWindow} from "../components/MessageWindow";
import DataTable from "../components/DataTable";
import ControlAPI from "../ControlAPI";
import PageTitle from "../components/PageTitle";
import {Link} from "react-router-dom";

/**
 * Ingress JSON Schema policies.
 *
 * A policy is a topic filter and a JSON Schema: a payload that arrives on a topic matching the
 * filter has to validate against the schema, or the configured action runs: reject (the default),
 * redirect to a configured topic, drop silently, or disconnect the publisher. The policies are
 * managed cluster-wide through the Control API; the legacy xmq_publish_schemas.json file is
 * imported once, on first start, when the store is empty.
 */
export default class PoliciesScreen extends React.Component {

    state = {
        headers: [
            {
                // Carried through the editor and the grid so a row can be edited by id.
                headerName: "Id", field: "id", hide: true,
                context: {hide: true, inputType: 'hidden'}
            },
            {
                headerName: "Name", field: "name", minWidth: 100, flex: 1, cellClass: "ViewCellLeftAligned",
                context: {required: true}
            },
            {
                headerName: "Topic filter", field: "topic_filter", minWidth: 120, flex: 1,
                cellClass: "ViewCellLeftAligned",
                context: {required: true}
            },
            {
                headerName: "JSON Schema", field: "schema_json", minWidth: 140, flex: 2,
                cellClass: "ViewCellLeftAligned",
                valueFormatter: params => {
                    const schema = params.value || "";
                    return schema.length > 60 ? schema.slice(0, 57) + "..." : schema;
                },
                context: {inputType: 'textarea', required: true,
                          placeholder: '{"type":"object","required":["temp"],"properties":{"temp":{"type":"number"}}}',
                          helpKey: "ingress_policy.schema_json"}
            },
            {
                headerName: "If not valid", field: "policy_action", width: 110,
                cellClass: "ViewCellLeftAligned",
                context: {inputType: 'select', options: ["reject", "redirect", "drop", "disconnect"], default: "reject"}
            },
            {
                headerName: "Redirect topic", field: "redirect_topic", minWidth: 110, flex: 1,
                cellClass: "ViewCellLeftAligned",
                // A redirect topic is only meaningful for a redirect policy: it is hidden where
                // the action is reject, so the value is not sent and cannot be corrected by
                // mistake.
                context: {required: false, visibleWhen: {field: "policy_action", value: "redirect"}}
            },
            {
                headerName: "User properties", field: "user_properties", minWidth: 100, flex: 1,
                cellClass: "ViewCellLeftAligned",
                valueFormatter: params => (params.value || "").replace(/\n/g, " "),
                context: {inputType: 'textarea', required: false,
                          placeholder: "key=value, one per line, e.g.\nsource=edge\nreason=invalid",
                          helpKey: "ingress_policy.user_properties",
                          visibleWhen: {field: "policy_action", value: "redirect"}}
            },
            {
                headerName: "Enabled", field: "enabled", width: 80,
                valueFormatter: params => params.value ? "yes" : "no",
                context: {inputType: 'checkbox', default: true}
            },
            {
                // Counters are read-only and belong to the grid, not the editor.
                headerName: "Counters", field: "counters", minWidth: 180, flex: 2,
                cellClass: "ViewCellLeftAligned",
                valueFormatter: params => "evaluated " + (params.value?.evaluated || 0) +
                    " · rejected " + (params.value?.rejected || 0) +
                    " · redirected " + (params.value?.redirected || 0) +
                    " · dropped " + (params.value?.dropped || 0) +
                    " · disconnected " + (params.value?.disconnected || 0),
                context: {hide: true, inputType: "hidden"}
            }
        ],
        rows: []
    };

    componentDidMount() {
        this.load();
    }

    load() {
        ControlAPI.asyncMakeAPICall("SchemaPolicyControl", {action: "list"})
            .then(data => {
                if (!data) {
                    return;
                }
                const error = ControlAPI.apiError(data);
                if (error) {
                    errorWindow("Can't load the schema policies: " + error);
                    return;
                }
                this.setState({rows: (data.list || []).map(policy => ({
                    id: policy.id,
                    name: policy.name,
                    enabled: Boolean(policy.enabled),
                    topic_filter: policy.topic_filter,
                    schema_json: policy.schema_json,
                    policy_action: policy.action || "reject",
                    redirect_topic: policy.redirect_topic || "",
                    user_properties: policy.user_properties || "",
                    // Per-policy counters live on the rule, not in the row; carry them through.
                    counters: {
                        evaluated: policy.evaluated || 0,
                        rejected: policy.rejected || 0,
                        redirected: policy.redirected || 0,
                        dropped: policy.dropped || 0,
                        disconnected: policy.disconnected || 0
                    }
                }))});
            });
    }

    render() {
        return <div>
            <PageTitle>Ingress Policies</PageTitle>
            <div className="inputScreenIntro">
                <p>
                    A policy states a topic filter and a JSON Schema. A payload arriving on a topic
                    matching the filter is validated against the schema: if it does not validate it
                    is rejected (the default, Payload Format Invalid reason code), redirected to the
                    configured topic (optionally with extra user properties), dropped without
                    delivery (the publish is acknowledged), or the publisher is disconnected.
                    How to write a schema, with examples, is described in the
                    {" "}<Link to="/xmq_doc_ingress_policies">Ingress Policies manual</Link>.
                </p>
                <p>
                    Policies are managed cluster-wide in the configuration database. The legacy
                    <code> xmq_publish_schemas.json</code> file is imported once, at the first
                    start, when the store is empty; there is no database, it stays the source.
                    Dropped publishes are acknowledged to the publisher but delivered nowhere;
                    disconnecting closes the publisher's connection and publishes its last will.
                    Counters are per-node and reset whenever the policies are (re)loaded.
                </p>
            </div>
            <DataTable objectName="Policy" headers={this.state.headers}
                       rows={this.state.rows}
                       getRowId={params => String(params.data.id)}
                       submitAsync={this.submitAsync}
                       onRowDataChange={this.onRowDataChange}
                       editorWidth={"640px"} editorHeight={"560px"}/>
        </div>;
    }

    // The save is owned by the dialog: it is awaited before the dialog closes, and the reason
    // it was refused is shown inside the dialog, where the value can be corrected - a failure
    // reported afterwards cannot be fixed by that message.
    submitAsync = async values => {
        const request = {
            action: values.id ? "update" : "create",
            name: values.name,
            enabled: Boolean(values.enabled),
            topic_filter: values.topic_filter,
            schema_json: values.schema_json,
            policy_action: values.policy_action
        };
        // The redirect topic is only meaningful for a redirect policy; a stale value carried
        // over from an earlier redirect action is not sent.
        if (values.policy_action === "redirect") {
            request.redirect_topic = values.redirect_topic || "";
            request.user_properties = values.user_properties || "";
        }
        if (values.id) {
            request.id = values.id;
        }
        let result;
        try {
            result = await ControlAPI.asyncMakeAPICall("SchemaPolicyControl", request, true);
        } catch (e) {
            return "Can't save the policy: " + (e && e.message ? e.message : String(e));
        }
        if (result === null) {
            return "Can't save the policy: the XMQ interface did not answer the request.";
        }
        const error = ControlAPI.apiError(result);
        if (error) {
            return "Can't save the policy: " + error;
        }
        this.load();
        return null;
    }

    onRowDataChange = (action, data) => {
        if (action !== "remove") {
            return;
        }
        // The grid speaks add/modify/remove; the control operation speaks create/update/delete.
        ControlAPI.asyncMakeAPICall("SchemaPolicyControl", {action: "delete", id: data.id})
            .then(result => {
                if (result === null) {
                    return;
                }
                const error = ControlAPI.apiError(result);
                if (error) {
                    errorWindow("Can't delete the policy: " + error);
                    return;
                }
                informationWindow("Policy removed.");
                this.load();
            });
    }
}
