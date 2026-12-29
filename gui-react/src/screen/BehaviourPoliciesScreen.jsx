import React from "react";
import {confirmationWindow, errorWindow, informationWindow} from "../components/MessageWindow";
import DataTable from "../components/DataTable";
import ControlAPI from "../ControlAPI";
import PageTitle from "../components/PageTitle";

const ACTIONS_BY_KIND = {
    duplicate: ["allow", "log", "silent"],
    publish_rate: ["log", "silent", "disconnect"]
};

/**
 * Managed behaviour policies.
 *
 * Two kinds exist: `duplicate` (retransmitted publish) and `publish_rate` (per-client rate
 * limit). At most one enabled policy per kind; an enabled policy of a kind overrides the
 * matching server_limits keys for that kind only. With no enabled policy the server_limits
 * configuration governs. The publish path never reads the store: a managed policy changes
 * behaviour through the immutable snapshot Server rebuilds when this screen saves.
 */
export default class BehaviourPoliciesScreen extends React.Component {

    state = {
        headers: [
            {
                headerName: "Id", field: "id", hide: true,
                context: {hide: true, inputType: 'hidden'}
            },
            {
                headerName: "Name", field: "name", width: 200, cellClass: "ViewCellLeftAligned",
                context: {inputType: 'text', required: true}
            },
            {
                headerName: "Kind", field: "kind", width: 150, cellClass: "ViewCellLeftAligned",
                context: {inputType: "select", options: ["duplicate", "publish_rate"], default: "duplicate"}
            },
            {
                headerName: "Action", field: "policy_action", width: 130, cellClass: "ViewCellLeftAligned",
                context: {inputType: "select", options: ["allow", "log", "silent", "disconnect"], default: "log"}
            },
            {
                headerName: "Limit /s", field: "limit_per_second", width: 110, cellClass: "ViewCellLeftAligned",
                valueFormatter: params => String(params.value ?? ""),
                context: {inputType: "integer", min: 1, max: 2147483647, default: 0}
            },
            {
                headerName: "Enabled", field: "enabled", width: 90,
                valueFormatter: params => params.value ? "yes" : "no",
                context: {inputType: 'checkbox', default: true}
            },
            {
                headerName: "Triggered", field: "triggered", width: 110,
                valueFormatter: params => String(params.value ?? 0),
                context: {hide: true, inputType: "hidden"}
            }
        ],
        rows: [],
        editor: null, // {row: …} | {new: true} while the editor is open
        selected: null
    };

    componentDidMount() {
        this.load();
    }

    load() {
        ControlAPI.asyncMakeAPICall("BehaviourPolicyControl", {action: "list"})
            .then(data => {
                if (!data) {
                    return;
                }
                const error = ControlAPI.apiError(data);
                if (error) {
                    errorWindow("Can't load the behaviour policies: " + error);
                    return;
                }
                this.setState({rows: (data.list || []).map(policy => ({
                    id: policy.id,
                    name: policy.name,
                    enabled: Boolean(policy.enabled),
                    kind: policy.kind,
                    policy_action: policy.policy_action,
                    limit_per_second: policy.limit_per_second || 0,
                    triggered: policy.triggered || 0
                }))});
            });
    }

    render() {
        return <div>
            <PageTitle>Behaviour Policies</PageTitle>
            <div className="inputScreenIntro">
                <p>
                    Two kinds of managed behaviour policy: <code>duplicate</code> decides what happens
                    to a retransmitted publish, <code>publish_rate</code> caps the publishes per second
                    a client may make. At most one enabled policy per kind; an enabled policy overrides
                    the matching <code>server_limits</code> keys for that kind only. With no enabled
                    policy the <code>server_limits</code> configuration governs.
                </p>
                <p>
                    &quot;Triggered&quot; is the per-node live count since the broker started.
                </p>
            </div>
            <DataTable objectName="Policy" headers={this.state.headers}
                       rows={this.state.rows}
                       getRowId={params => String(params.data.id)}
                       buttons={["add", "edit", "remove"]}
                       onAdd={this.openAdd}
                       onEdit={this.openEdit}
                       onSelectionChanged={this.onSelectionChanged}
                       sidePanel={this.state.selected ? (
                           <button className="dataTableAddEditButton"
                                   onClick={() => this.toggleEnabled(this.state.selected)}>
                               {this.state.selected.enabled ? "Disable" : "Enable"}
                           </button>
                       ) : null}
                       getRowHeight={() => 32}
                       onRowDataChange={this.onRowDataChange}/>
            {this.state.editor && (
                <PolicyEditorEditor
                    editor={this.state.editor}
                    submit={this.submitAsync}
                    cancel={this.closeEditor}/>
            )}
        </div>;
    }

    openAdd = () => {
        this.setState({editor: {new: true}, selected: null});
    }

    openEdit = row => {
        this.setState({editor: {row}, selected: null});
    }

    closeEditor = () => {
        this.setState({editor: null});
    }

    onSelectionChanged = row => {
        this.setState({selected: row});
    }

    // The save is owned by the editor: it is awaited before the editor closes, and the reason
    // it was refused is shown inside the editor, where the value can be corrected.
    submitAsync = async values => {
        const target = this.state.editor && this.state.editor.row ? this.state.editor.row : null;
        const request = {
            action: target ? "update" : "create",
            name: values.name,
            enabled: Boolean(values.enabled),
            kind: values.kind,
            policy_action: values.policy_action
        };
        if (values.kind === "publish_rate") {
            request.limit_per_second = Number(values.limit_per_second);
        }
        if (target) {
            request.id = target.id;
        }
        let result;
        try {
            result = await ControlAPI.asyncMakeAPICall("BehaviourPolicyControl", request, true);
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
        this.closeEditor();
        this.load();
        return null;
    }

    toggleEnabled = row => {
        ControlAPI.asyncMakeAPICall("BehaviourPolicyControl", {
            action: "set_enabled", id: row.id, enabled: !row.enabled
        }).then(result => {
            if (result === null) {
                return;
            }
            const error = ControlAPI.apiError(result);
            if (error) {
                errorWindow("Can't change the enabled state: " + error);
                return;
            }
            this.load();
        });
    }

    onRowDataChange = (action, data) => {
        if (action !== "remove") {
            return;
        }
        confirmationWindow("Delete the policy \"" + data.name + "\"?", "Delete policy")
            .then(confirmed => {
                if (!confirmed) {
                    return;
                }
                ControlAPI.asyncMakeAPICall("BehaviourPolicyControl", {action: "delete", id: data.id})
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
            });
    }
}

function PolicyEditorEditor({editor, submit, cancel}) {
    const row = editor.row;
    const [values, setValues] = React.useState({
        name: row?.name ?? "",
        kind: row?.kind ?? "duplicate",
        policy_action: row?.policy_action ?? "allow",
        limit_per_second: row?.limit_per_second ?? 0,
        enabled: row?.enabled ?? true
    });
    const [error, setError] = React.useState(null);
    const [submitting, setSubmitting] = React.useState(false);

    const kind = values.kind;
    const actions = ACTIONS_BY_KIND[kind] || ["log"];

    const set = (field, value) => {
        setValues(current => {
            const next = {...current, [field]: value};
            // Narrowing the kind can leave a stale action behind; land on the first allowed
            // action for the new kind rather than submit one the server will refuse.
            if (field === "kind" && !(ACTIONS_BY_KIND[value] || []).includes(next.policy_action)) {
                next.policy_action = (ACTIONS_BY_KIND[value] || ["log"])[0];
            }
            return next;
        });
    };

    const onSubmit = async () => {
        setSubmitting(true);
        setError(null);
        try {
            const failure = await submit(values);
            if (failure) {
                setError(failure);
            }
        } finally {
            setSubmitting(false);
        }
    };

    const limitNumber = Number(values.limit_per_second);
    const limitValid = kind !== "publish_rate" ||
        (Number.isInteger(limitNumber) && limitNumber >= 1 && limitNumber <= 2147483647);

    return (
        <div className="modalBackground">
            <div className="modalContainer" style={{width: 460, height: "auto"}}>
                <div className="title">{row ? "Edit Behaviour Policy" : "Add Behaviour Policy"}</div>
                <form className="modalContainerRow" autoComplete="off">
                    <div>
                        <label className="modalContainerLabel" htmlFor="bp-name">Name:</label>
                        <input id="bp-name" name="name" type="text"
                            value={values.name} required={true}
                            onChange={e => set("name", e.target.value)}/>
                    </div>
                    <div>
                        <label className="modalContainerLabel" htmlFor="bp-kind">Kind:</label>
                        <select id="bp-kind" name="kind" value={values.kind}
                                onChange={e => set("kind", e.target.value)}>
                            <option value="duplicate">duplicate</option>
                            <option value="publish_rate">publish_rate</option>
                        </select>
                    </div>
                    <div>
                        <label className="modalContainerLabel" htmlFor="bp-action">Action:</label>
                        <select id="bp-action" name="policy_action" value={values.policy_action}
                                onChange={e => set("policy_action", e.target.value)}>
                            {actions.map(option => <option key={option} value={option}>{option}</option>)}
                        </select>
                    </div>
                    {kind === "publish_rate" && (
                        <div>
                            <label className="modalContainerLabel" htmlFor="bp-limit">Limit per second:</label>
                            <input id="bp-limit" name="limit_per_second" type="number"
                                   min={1} max={2147483647}
                                   value={values.limit_per_second === 0 ? "" : String(values.limit_per_second)}
                                   onChange={e => set("limit_per_second", e.target.value)}/>
                        </div>
                    )}
                    <div>
                        <label className="modalContainerLabel" htmlFor="bp-enabled">Enabled:</label>
                        <input id="bp-enabled" name="enabled" type="checkbox"
                               checked={values.enabled}
                               onChange={e => set("enabled", e.target.checked)}/>
                    </div>
                </form>
                <div className="modalFooterSpace"/>
                {error
                    ? <div className="dialogError">{error}</div>
                    : null}
                <hr className="modalDivider"/>
                <div className="modalFooter">
                    <button className="modalOkButton"
                            disabled={submitting || !values.name.trim() || !limitValid}
                            onClick={onSubmit}>{submitting ? "Saving…" : "Ok"}</button>
                    <button className="modalCancelButton"
                            disabled={submitting}
                            onClick={cancel}>Cancel</button>
                </div>
            </div>
        </div>
    );
}
