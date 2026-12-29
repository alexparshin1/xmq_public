import React from "react";
import {confirmationWindow, errorWindow, informationWindow} from "../components/MessageWindow";
import DataTable from "../components/DataTable";
import ControlAPI from "../ControlAPI";
import PageTitle from "../components/PageTitle";

/**
 * Managed payload transformation policies.
 *
 * A policy matches an MQTT topic filter and rewrites matching payloads with a sandboxed
 * ECMAScript function (Duktape ES5.1 with partial ES2015 extensions). The script is the body of
 * a function with parameters `payload` and `topic` and returns the new payload string. Policies
 * are stored cluster-wide in the shared configuration database and compiled by the broker when
 * saved; the publish path never reads the store.
 */
export default class TransformationPoliciesScreen extends React.Component {

    state = {
        headers: [
            {
                headerName: "Id", field: "id", hide: true,
                context: {hide: true, inputType: 'hidden'}
            },
            {
                headerName: "Name", field: "name", minWidth: 110, flex: 1, cellClass: "ViewCellLeftAligned",
                context: {required: true}
            },
            {
                headerName: "Topic filter", field: "topic_filter", minWidth: 130, flex: 1,
                cellClass: "ViewCellLeftAligned",
                context: {required: true}
            },
            {
                headerName: "Script", field: "script", minWidth: 200, flex: 3,
                cellClass: "ViewCellLeftAligned",
                valueFormatter: params => {
                    const script = params.value || "";
                    return script.length > 60 ? script.slice(0, 57) + "..." : script;
                },
                context: {inputType: 'textarea', required: true,
                          placeholder: "var obj = JSON.parse(payload);\nobj.processed = true;\nreturn JSON.stringify(obj);",
                          helpKey: "transformation_policy.script"}
            },
            {
                headerName: "Enabled", field: "enabled", width: 85,
                valueFormatter: params => params.value ? "yes" : "no",
                context: {inputType: 'checkbox', default: true}
            },
            {
                headerName: "Counters", field: "counters", minWidth: 210, flex: 2,
                cellClass: "ViewCellLeftAligned",
                valueFormatter: params => "evaluated " + (params.value?.evaluated || 0) +
                    " · transformed " + (params.value?.transformed || 0) +
                    " · failed " + (params.value?.failed || 0),
                context: {hide: true, inputType: "hidden"}
            }
        ],
        rows: []
    };

    componentDidMount() {
        this.load();
    }

    load() {
        ControlAPI.asyncMakeAPICall("TransformationPolicyControl", {action: "list"})
            .then(data => {
                if (!data) {
                    return;
                }
                const error = ControlAPI.apiError(data);
                if (error) {
                    errorWindow("Can't load the transformation policies: " + error);
                    return;
                }
                this.setState({rows: (data.list || []).map(policy => ({
                    id: policy.id,
                    name: policy.name,
                    enabled: Boolean(policy.enabled),
                    topic_filter: policy.topic_filter,
                    script: policy.script,
                    counters: {
                        evaluated: policy.evaluated || 0,
                        transformed: policy.transformed || 0,
                        failed: policy.failed || 0
                    }
                }))});
            });
    }

    render() {
        return <div>
            <PageTitle>Transformation Policies</PageTitle>
            <div className="inputScreenIntro">
                <p>
                    A transformation policy matches a topic filter and rewrites the payload of
                    matching publishes before delivery, retain storage and queueing. The script is
                    the body of an ECMAScript function (ES5.1 with Duktape extensions) with
                    parameters <code>payload</code> and <code>topic</code>; it returns the new
                    payload string. Policies run in creation order, each seeing the previous
                    result.
                </p>
                <p>
                    Scripts are sandboxed: no filesystem, network, process or timers; each call is
                    limited in memory and wall-clock time. A failing script refuses the publish
                    with the Implementation specific error reason. Policies are managed
                    cluster-wide in the configuration database; counters are per-node and reset
                    on reload.
                </p>
            </div>
            <DataTable objectName="Transformation policy" headers={this.state.headers}
                       rows={this.state.rows}
                       getRowId={params => String(params.data.id)}
                       submitAsync={this.submitAsync}
                       onRowDataChange={this.onRowDataChange}
                       editorWidth={"720px"} editorHeight={"560px"}/>
        </div>;
    }

    submitAsync = async values => {
        const request = {
            action: values.id ? "update" : "create",
            name: values.name,
            enabled: Boolean(values.enabled),
            topic_filter: values.topic_filter,
            script: values.script
        };
        if (values.id) {
            request.id = values.id;
        }
        let result;
        try {
            result = await ControlAPI.asyncMakeAPICall("TransformationPolicyControl", request, true);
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
        confirmationWindow("Delete the transformation policy \"" + data.name + "\"?", "Delete policy")
            .then(confirmed => {
                if (!confirmed) {
                    return;
                }
                ControlAPI.asyncMakeAPICall("TransformationPolicyControl", {action: "delete", id: data.id})
                    .then(result => {
                        if (result === null) {
                            return;
                        }
                        const error = ControlAPI.apiError(result);
                        if (error) {
                            errorWindow("Can't delete the transformation policy: " + error);
                            return;
                        }
                        informationWindow("Policy removed.");
                        this.load();
                    });
            });
    }
}
