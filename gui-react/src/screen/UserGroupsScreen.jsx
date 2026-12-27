import React from "react";
import {errorWindow} from "../components/MessageWindow";
import DataTable from "../components/DataTable";
import ControlAPI from "../ControlAPI";
import "./InputScreen.css";
import PageTitle from "../components/PageTitle";
import {ALL_PERMISSIONS} from "../utils/permissions";

/**
 * Groups screen.
 *
 * A group is a name and the administrative permissions (a role) it grants. Accounts are put in
 * groups on the Users page; the permissions chosen here decide what those accounts may do.
 * The Administrators group always has every permission and is shown with all of them.
 */
export default class UserGroupsScreen extends React.Component {

    state = {
        headers: [
            {
                // The server matches on the name; the id is carried so a row can be edited.
                headerName: "Id", field: "id", hide: true,
                context: {hide: true, inputType: 'hidden'}
            },
            {
                headerName: "Group", field: "name", width: 220, cellClass: "ViewCellLeftAligned",
                context: {readOnlyOnEdit: true}
            },
            {
                headerName: "Permissions", field: "permissions", width: 420,
                cellClass: "ViewCellLeftAligned",
                valueFormatter: params => Array.isArray(params.value) ? params.value.join(", ") : "",
                context: {inputType: "multiselect", options: ALL_PERMISSIONS}
            }
        ],
        rows: []
    }

    componentDidMount() {
        ControlAPI.asyncMakeAPICall("UserGroupControl", {action: "list"})
            .then(data => {
                if (!data) {
                    return;
                }
                this.setState({rows: (data.list || []).map(group => ({
                    ...group,
                    permissions: Array.isArray(group.permissions) ? group.permissions : []
                }))});
            });
    }

    render() {
        return <div>
            <PageTitle>Groups</PageTitle>

            <div className="inputScreenIntro">
                <p>
                    Groups are what accounts are put in on the Users page. A group needs to exist
                    here before an account can belong to it: the server refuses a group it does not
                    know rather than creating one, so that a name typed wrongly is reported instead
                    of quietly becoming a group of its own.
                </p>
                <p>
                    Select the administrative permissions the group grants. Every account in the
                    group receives their union: read_state, edit_config, edit_security,
                    manage_users, manage_cluster, manage_sessions, manage_server, backup and
                    manage_extensions. The Administrators group always grants every permission
                    and is not edited.
                </p>
                <p>
                    Removing a group takes everybody's membership of it with it. The accounts
                    themselves are not touched. A group cannot be renamed.
                </p>
            </div>

            <DataTable objectName="Group" headers={this.state.headers}
                       rows={this.state.rows}
                       getRowId={params => String(params.data.id)}
                       onRowDataChange={this.onRowDataChange}
                       editorWidth={"520px"} editorHeight={"520px"}/>
        </div>;
    }

    onRowDataChange = (action, data) => {
        if (action === "modify" && data.name === "Administrators") {
            errorWindow("The Administrators group always has every permission and cannot be changed.");
            return;
        }

        // The server calls an edit of a group's permissions "update"; DataTable calls it "modify".
        const requestAction = action === "modify" ? "update" : action;
        const group = {
            ...data,
            permissions: Array.isArray(data.permissions) ? data.permissions : []
        };
        ControlAPI.asyncMakeAPICall("UserGroupControl", {action: requestAction, group: group})
            .then(result => {
                if (result === null) {
                    // XMQ server is offline
                    return;
                }
                const error = ControlAPI.apiError(result);
                if (error) {
                    errorWindow("Can't save the group: " + error);
                    return;
                }
                this.componentDidMount();
            });
    }
}
