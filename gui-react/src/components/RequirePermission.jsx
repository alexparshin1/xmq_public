import React from "react";
import ControlAPI from "../ControlAPI";
import {hasPermission} from "../utils/permissions";

/**
 * Shows its content only when the signed-in account has the named permission.
 *
 * A direct visit to a page the account may not use renders a refusal naming the missing
 * permission instead. The server enforces the same permission on every operation; this only keeps
 * the interface from offering what would be refused.
 */
export default class RequirePermission extends React.Component {
    state = {
        permissions: ControlAPI.permissions
    };

    componentDidMount() {
        this.unsubscribe = ControlAPI.setOnConnectedChange(() => {
            this.setState({permissions: ControlAPI.permissions});
        });
        this.setState({permissions: ControlAPI.permissions});
    }

    componentWillUnmount() {
        if (this.unsubscribe) {
            this.unsubscribe();
        }
    }

    render() {
        const {permission, children} = this.props;
        const required = Array.isArray(permission) ? permission : [permission];
        if (!required.some(name => hasPermission(this.state.permissions, name))) {
            const need = required.length === 1
                ? `the '${required[0]}' permission`
                : `one of the ${required.map(name => `'${name}'`).join(", ")} permissions`;
            return <div className="permissionDenied" role="alert"
                        style={{padding: "20px", textAlign: "center"}}>
                Permission denied: you need {need}.
            </div>;
        }
        return children;
    }
}
