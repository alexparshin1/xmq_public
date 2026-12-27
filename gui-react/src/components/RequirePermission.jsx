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
        if (!hasPermission(this.state.permissions, permission)) {
            return <div className="permissionDenied" role="alert"
                        style={{padding: "20px", textAlign: "center"}}>
                Permission denied: you need the '{permission}' permission.
            </div>;
        }
        return children;
    }
}
