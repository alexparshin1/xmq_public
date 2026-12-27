import React from 'react';
import ControlAPI from '../ControlAPI';
import PageTitle from '../components/PageTitle';
import {confirmationWindow, errorWindow} from '../components/MessageWindow';
import './InputScreen.css';
import './SessionsScreen.css';
import {MANAGE_SESSIONS, hasPermission} from '../utils/permissions';

export default class SessionsScreen extends React.Component {
    state = {
        prefix: '',
        limit: 100,
        sessions: [],
        hasMore: false,
        searched: false,
        loading: false,
        error: '',
        busyClient: '',
        subscriptionClient: '',
        subscriptions: [],
        subscriptionTopic: '',
        subscriptionQos: 0,
        subscriptionLoading: false,
        subscriptionBusy: false,
        subscriptionError: ''
    };

    unmounted = false;

    componentDidMount() {
        this.search();
    }

    componentWillUnmount() {
        this.unmounted = true;
    }

    search = async (event) => {
        if (event) event.preventDefault();
        const {prefix, limit} = this.state;
        const count = Number(limit);
        if (!Number.isInteger(count) || count < 1 || count > 500) {
            this.setState({error: 'Limit must be between 1 and 500.'});
            return;
        }
        if (prefix.length > 256) {
            this.setState({error: 'Prefix must be 256 characters or fewer.'});
            return;
        }
        this.setState({loading: true, error: ''});
        const result = await ControlAPI.asyncMakeAPICall('GetClientSessions', {prefix, limit: count}, true);
        if (this.unmounted) return;
        const error = result ? ControlAPI.apiError(result) : 'The XMQ interface did not answer the request.';
        this.setState({
            loading: false,
            searched: true,
            error: error || '',
            sessions: error ? [] : (result.client_sessions || []),
            hasMore: !error && result.has_more === true
        });
    };

    clientAction = async (action, clientId, extra = {}) => {
        const response = await ControlAPI.asyncMakeAPICall('ClientControl',
            {action, client_id: clientId, ...extra}, true);
        const error = response ? ControlAPI.apiError(response) : 'The XMQ interface did not answer the request.';
        return {response, error};
    };

    runRowAction = async (session, title, message, action, extra = {}) => {
        if (!await confirmationWindow(message, title)) {
            return;
        }
        const clientId = session.client_id;
        this.setState({busyClient: clientId});
        const {error} = await this.clientAction(action, clientId, extra);
        if (this.unmounted) return;
        this.setState({busyClient: ''});
        if (error) {
            errorWindow("Can't " + action.split('_').join(' ') + " client '" + clientId + "': " + error);
            return;
        }
        await this.search();
    };

    disconnect = (session, publishWill) => {
        if (publishWill) {
            return this.runRowAction(session, 'Disconnect with will',
                "Disconnect client '" + session.client_id + "' and publish its last will?",
                'disconnect', {publish_will: true});
        }
        return this.runRowAction(session, 'Disconnect client',
            "Disconnect client '" + session.client_id + "'? Its last will is not published.",
            'disconnect', {publish_will: false});
    };

    deleteSession = (session) => {
        return this.runRowAction(session, 'Delete session',
            "Delete the session for client '" + session.client_id +
            "'? Its stored record and queued messages are removed; a connected client is disconnected.",
            'delete_session');
    };

    openSubscriptions = async (session) => {
        const clientId = session.client_id;
        this.setState({
            subscriptionClient: clientId,
            subscriptions: [],
            subscriptionTopic: '',
            subscriptionQos: 0,
            subscriptionLoading: true,
            subscriptionBusy: false,
            subscriptionError: ''
        });
        const {response, error} = await this.clientAction('list_subscriptions', clientId);
        if (this.unmounted || this.state.subscriptionClient !== clientId) return;
        if (error) {
            this.setState({subscriptionLoading: false, subscriptionError: error});
            return;
        }
        this.setState({subscriptionLoading: false, subscriptions: response.subscription || []});
    };

    closeSubscriptions = () => {
        this.setState({
            subscriptionClient: '',
            subscriptions: [],
            subscriptionTopic: '',
            subscriptionQos: 0,
            subscriptionLoading: false,
            subscriptionBusy: false,
            subscriptionError: ''
        });
    };

    addSubscription = async (event) => {
        event.preventDefault();
        const topic = this.state.subscriptionTopic.trim();
        if (!topic) {
            this.setState({subscriptionError: 'Enter a topic filter.'});
            return;
        }
        const clientId = this.state.subscriptionClient;
        const qos = Number(this.state.subscriptionQos);
        this.setState({subscriptionBusy: true, subscriptionError: ''});
        const {response, error} = await this.clientAction('subscribe', clientId, {topic, qos});
        if (this.unmounted) return;
        this.setState({subscriptionBusy: false});
        if (error) {
            this.setState({subscriptionError: error});
            return;
        }
        this.setState({
            subscriptions: response.subscription || [],
            subscriptionTopic: '',
            subscriptionQos: 0
        });
        await this.search();
    };

    removeSubscription = async (topic) => {
        const clientId = this.state.subscriptionClient;
        if (!await confirmationWindow("Remove subscription '" + topic + "' from client '" + clientId + "'?",
            'Remove subscription')) {
            return;
        }
        this.setState({subscriptionBusy: true, subscriptionError: ''});
        const {response, error} = await this.clientAction('unsubscribe', clientId, {topic});
        if (this.unmounted) return;
        this.setState({subscriptionBusy: false});
        if (error) {
            this.setState({subscriptionError: error});
            return;
        }
        this.setState({subscriptions: response.subscription || []});
        await this.search();
    };

    renderActions(session) {
        const busy = this.state.busyClient === session.client_id;
        return <td className="sessionsActions">
            {session.online && <button type="button" className="sessionsActionButton"
                                       disabled={busy} onClick={() => this.disconnect(session, false)}>Disconnect</button>}
            {session.online && <button type="button" className="sessionsActionButton"
                                       disabled={busy} onClick={() => this.disconnect(session, true)}>Disconnect with will</button>}
            {session.persistent && <button type="button" className="sessionsActionButton sessionsActionDanger"
                                         disabled={busy} onClick={() => this.deleteSession(session)}>Delete</button>}
            <button type="button" className="sessionsActionButton"
                    disabled={busy} onClick={() => this.openSubscriptions(session)}>Subscriptions</button>
        </td>;
    }

    renderSubscriptions() {
        const {subscriptionClient, subscriptions, subscriptionTopic, subscriptionQos,
            subscriptionLoading, subscriptionBusy, subscriptionError} = this.state;
        if (!subscriptionClient) return null;
        return <div className="modalBackground">
            <div className="modalContainer sessionsSubscriptionsDialog" role="dialog" aria-label="Subscriptions">
                <div className="title">Subscriptions — {subscriptionClient}</div>
                <div className="sessionsDialogBody">
                    {subscriptionError && <p role="alert" className="sessionsError">{subscriptionError}</p>}
                    {subscriptionLoading ? <p>Loading subscriptions…</p> :
                        <table className="sessionsTable sessionsSubscriptionsTable">
                            <thead><tr><th>Topic filter</th><th>QoS</th><th></th></tr></thead>
                            <tbody>
                            {subscriptions.length === 0
                                ? <tr><td colSpan="3">No subscriptions.</td></tr>
                                : subscriptions.map(subscription => <tr key={subscription.topic}>
                                    <td>{subscription.topic}</td>
                                    <td>{subscription.qos}</td>
                                    <td>
                                        <button type="button" className="sessionsActionButton sessionsActionDanger"
                                                disabled={subscriptionBusy}
                                                onClick={() => this.removeSubscription(subscription.topic)}>Remove</button>
                                    </td>
                                </tr>)}
                            </tbody>
                        </table>}
                    <form className="sessionsSubscriptionAdd" onSubmit={this.addSubscription}>
                        <label>Topic filter
                            <input aria-label="Topic filter" value={subscriptionTopic} maxLength={65535}
                                   onChange={event => this.setState({subscriptionTopic: event.target.value})}/>
                        </label>
                        <label>QoS
                            <select aria-label="QoS" value={subscriptionQos}
                                    onChange={event => this.setState({subscriptionQos: Number(event.target.value)})}>
                                <option value="0">0</option>
                                <option value="1">1</option>
                                <option value="2">2</option>
                            </select>
                        </label>
                        <button type="submit" disabled={subscriptionBusy || !subscriptionTopic.trim()}>Add</button>
                    </form>
                </div>
                <hr className="modalDivider"/>
                <div className="modalFooter">
                    <button type="button" className="modalCancelButton"
                            onClick={this.closeSubscriptions}>Close</button>
                </div>
            </div>
        </div>;
    }

    render() {
        const {prefix, limit, sessions, hasMore, searched, loading, error} = this.state;
        const canManage = hasPermission(ControlAPI.permissions, MANAGE_SESSIONS);
        return <div className="InputScreen SessionsScreen">
            <PageTitle>Sessions</PageTitle>
            <form className="sessionsSearch" onSubmit={this.search}>
                <label>Client ID prefix
                    <input aria-label="Client ID prefix" value={prefix} maxLength={256}
                           onChange={event => this.setState({prefix: event.target.value})}
                           placeholder="All client IDs"/>
                </label>
                <label>Limit
                    <input aria-label="Limit" type="number" min="1" max="500" value={limit}
                           onChange={event => this.setState({limit: event.target.value})}/>
                </label>
                <button type="submit" disabled={loading}>{loading ? 'Searching…' : 'Search'}</button>
            </form>
            {error && <p role="alert" className="sessionsError">{error}</p>}
            {!error && searched && <p className="sessionsSummary">
                Showing {sessions.length} session{sessions.length === 1 ? '' : 's'}{hasMore ? '; more match this prefix. Enter more characters or raise the limit.' : '.'}
            </p>}
            <div className="sessionsTableWrap">
                <table className="sessionsTable">
                    <thead><tr>
                        <th>Client ID</th><th>Connected at</th><th>Status</th><th>Persistent</th>
                        <th title="Waiting or sent but not yet acknowledged">Queued messages</th><th>Subscriptions</th>
                        {canManage && <th>Actions</th>}
                    </tr></thead>
                    <tbody>
                    {sessions.map(session => <tr key={session.client_id}>
                        <td>{session.client_id}</td>
                        <td>{session.connected_at ? new Date(session.connected_at).toLocaleString() : '—'}</td>
                        <td>{session.online ? 'Online' : 'Offline'}</td>
                        <td>{session.persistent ? 'Yes' : 'No'}</td>
                        <td>{session.queued_messages}</td>
                        <td>{session.subscription_count}</td>
                        {canManage && this.renderActions(session)}
                    </tr>)}
                    </tbody>
                </table>
            </div>
            {this.renderSubscriptions()}
        </div>;
    }
}
