import React from 'react';
import './App.css';
import './Primary.css'
import './screen/LoginScreen.jsx'
import {Route, Routes, useParams} from 'react-router-dom';
import HomeScreen from "./screen/Home";
import DashboardScreen from "./screen/DashboardScreen";
import SessionsScreen from "./screen/SessionsScreen";
import RequireAuth from "./components/RequireAuth";
import RequirePermission from "./components/RequirePermission";
import {
    BACKUP, EDIT_CONFIG, EDIT_SECURITY, MANAGE_CLUSTER, MANAGE_EXTENSIONS,
    MANAGE_SERVER, MANAGE_USERS, READ_STATE
} from "./utils/permissions";
import ControlAPI from "./ControlAPI";
import MainMenu from "./components/MainMenu";
import LoginScreen from "./screen/LoginScreen";
import UsersScreen from "./screen/UsersScreen";
import UserGroupsScreen from "./screen/UserGroupsScreen";
import PermissionsScreen from "./screen/PermissionsScreen";
import MosquittoImportScreen from "./screen/MosquittoImportScreen";
import ListenersScreen from "./screen/Listeners";
import PersistenceScreen from "./screen/PersistenceScreen";
import SSLKeysScreen from "./screen/SSLKeysScreen";
import ServerLimitsScreen from "./screen/ServerLimitsScreen";
import LoggingScreen from "./screen/LoggingScreen";
import BridgesScreen from "./screen/BridgesScreen";
import ClusterScreen from "./screen/ClusterScreen";
import XmqServiceScreen from "./screen/XmqServiceScreen";
import InitialSetupScreen from "./screen/InitialSetupScreen";
import SettingsScreen from "./screen/SettingsScreen";
import UserManualScreen from "./screen/UserManualScreen";
import Documentation from "./documentation/Documentation";
import {documentationPages} from "./documentation/pages";
import InstalledExtensionsScreen from "./screen/InstalledExtensionsScreen";
import DataIntegrationsScreen from "./screen/DataIntegrationsScreen";
import AuthenticationScreen from "./screen/AuthenticationScreen";
import PrometheusScreen from "./screen/PrometheusScreen";
import OtlpScreen from "./screen/OtlpScreen";
import AlertsScreen from "./screen/AlertsScreen";
import TracesScreen from "./screen/TracesScreen";
import DiagnosticArchiveScreen from "./screen/DiagnosticArchiveScreen";
import BackupScreen from "./screen/BackupScreen";
import AuditScreen from "./screen/AuditScreen";
import PoliciesScreen from "./screen/PoliciesScreen";
import BehaviourPoliciesScreen from "./screen/BehaviourPoliciesScreen";
import TransformationPoliciesScreen from "./screen/TransformationPoliciesScreen";
import SparkplugScreen from "./screen/SparkplugScreen";
import MqttAddonsScreen from "./screen/MqttAddonsScreen";
import ConfigurationsScreen from "./screen/ConfigurationsScreen";
import {humanName} from "./extensionGroups";

/**
 * A menu section named in an extension's config, with no screen of its own in the code.
 *
 * The route carries the key, not the operator's label: a label can contain spaces and changes in
 * the config without leaving every saved link behind. The label is for display only.
 */
function ConfigurationsByGroup() {
    const {group} = useParams();
    return <ConfigurationsScreen page={group} title={humanName(group)}/>;
}

class App extends React.Component {

    state = {
        serverVersion: ControlAPI.serverVersion
    };

    componentDidMount() {
        this.unsubscribeVersion = ControlAPI.setOnServerVersionChange(
            version => this.setState({serverVersion: version}));
    }

    componentWillUnmount() {
        if (this.unsubscribeVersion) {
            this.unsubscribeVersion();
        }
    }

    render() {
        return (
            <div className="App">
                <table style={{height: "800px", borderSpacing: 0}} className="ContentTable">
                    <tbody>
                    <tr style={{height: "30px"}} className="XMQ-panel">
                        <td style={{width: '200px'}}></td>
                        <td style={{width: '90%', textAlign: 'left'}}>
                            {/* The version is the server's own, shown once it has reported it.
                                Nothing is shown before then rather than a guess: an interface
                                naming a version it has not been told is wrong as often as not. */}
                            XMQ server{this.state.serverVersion ? " " + this.state.serverVersion : ""}
                            {" "}(C)opyright 2024-2026 Alexey Parshin.
                        </td>
                    </tr>
                    <tr>
                        <td className="XMQ-panel" style={{textAlign: 'left', verticalAlign: 'top'}}>
                            <MainMenu/>
                        </td>
                        <td style={{verticalAlign: 'top', padding: '10px'}}>
                            <div className='content'>
                                <Routes>
                                    {/* Open to everyone: signing in, signing out, and the manual -
                                        installing and tuning the host happen before there is
                                        anything to sign in to. */}
                                    <Route path="/" Component={HomeScreen}/>
                                    <Route path="/login" Component={LoginScreen}/>
                                    <Route path="/manual" Component={UserManualScreen}/>
                                    {documentationPages.map(page =>
                                        <Route key={page.id} path={page.path}
                                               element={<Documentation page={page.id}/>}/>)}
                                    {/* Extension-management pages need a session and the
                                        extension permission; the server checks the same. */}
                                    <Route path="/extensions" element={<RequireAuth><RequirePermission permission={MANAGE_EXTENSIONS}><InstalledExtensionsScreen/></RequirePermission></RequireAuth>}/>
                                    <Route path="/data-integrations" element={<RequireAuth><RequirePermission permission={MANAGE_EXTENSIONS}><DataIntegrationsScreen/></RequirePermission></RequireAuth>}/>
                                    <Route path="/authentication" element={<RequireAuth><RequirePermission permission={MANAGE_EXTENSIONS}><AuthenticationScreen/></RequirePermission></RequireAuth>}/>
                                    <Route path="/configurations/:group" element={<RequireAuth><RequirePermission permission={MANAGE_EXTENSIONS}><ConfigurationsByGroup/></RequirePermission></RequireAuth>}/>

                                    {/* Everything else needs a session and the permission its
                                        controls call for. Wrapped rather than checked inside each
                                        screen, so a page cannot stay on display after the session
                                        behind it expired or after its role changed. */}
                                    <Route path="/dashboard" element={<RequireAuth><RequirePermission permission={READ_STATE}><DashboardScreen/></RequirePermission></RequireAuth>}/>
                                    <Route path="/sessions" element={<RequireAuth><RequirePermission permission={READ_STATE}><SessionsScreen/></RequirePermission></RequireAuth>}/>
                                    <Route path="/traces" element={<RequireAuth><RequirePermission permission={MANAGE_EXTENSIONS}><TracesScreen/></RequirePermission></RequireAuth>}/>
                                    <Route path="/diagnostic" element={<RequireAuth><RequirePermission permission={BACKUP}><DiagnosticArchiveScreen/></RequirePermission></RequireAuth>}/>
                                    <Route path="/backup" element={<RequireAuth><RequirePermission permission={BACKUP}><BackupScreen/></RequirePermission></RequireAuth>}/>
                                    <Route path="/users" element={<RequireAuth><RequirePermission permission={MANAGE_USERS}><UsersScreen/></RequirePermission></RequireAuth>}/>
                                    <Route path="/usergroups" element={<RequireAuth><RequirePermission permission={MANAGE_USERS}><UserGroupsScreen/></RequirePermission></RequireAuth>}/>
                                    <Route path="/permissions" element={<RequireAuth><RequirePermission permission={MANAGE_USERS}><PermissionsScreen/></RequirePermission></RequireAuth>}/>
                                    <Route path="/import" element={<RequireAuth><RequirePermission permission={MANAGE_USERS}><MosquittoImportScreen/></RequirePermission></RequireAuth>}/>
                                    <Route path="/listeners" element={<RequireAuth><RequirePermission permission={EDIT_CONFIG}><ListenersScreen/></RequirePermission></RequireAuth>}/>
                                    <Route path="/persistence" element={<RequireAuth><RequirePermission permission={EDIT_CONFIG}><PersistenceScreen/></RequirePermission></RequireAuth>}/>
                                    <Route path="/sslkeys" element={<RequireAuth><RequirePermission permission={EDIT_SECURITY}><SSLKeysScreen/></RequirePermission></RequireAuth>}/>
                                    <Route path="/serverlimits" element={<RequireAuth><RequirePermission permission={EDIT_CONFIG}><ServerLimitsScreen/></RequirePermission></RequireAuth>}/>
                                    <Route path="/logging" element={<RequireAuth><RequirePermission permission={EDIT_CONFIG}><LoggingScreen/></RequirePermission></RequireAuth>}/>
                                    <Route path="/policies" element={<RequireAuth><RequirePermission permission={EDIT_CONFIG}><PoliciesScreen/></RequirePermission></RequireAuth>}/>
                                    <Route path="/behaviour-policies" element={<RequireAuth><RequirePermission permission={EDIT_CONFIG}><BehaviourPoliciesScreen/></RequirePermission></RequireAuth>}/>
                                    <Route path="/transformation-policies" element={<RequireAuth><RequirePermission permission={EDIT_CONFIG}><TransformationPoliciesScreen/></RequirePermission></RequireAuth>}/>
                                    <Route path="/sparkplug" element={<RequireAuth><RequirePermission permission={EDIT_CONFIG}><SparkplugScreen/></RequirePermission></RequireAuth>}/>
                                    <Route path="/mqtt-addons" element={<RequireAuth><RequirePermission permission={EDIT_CONFIG}><MqttAddonsScreen/></RequirePermission></RequireAuth>}/>
                                    <Route path="/prometheus" element={<RequireAuth><RequirePermission permission={MANAGE_EXTENSIONS}><PrometheusScreen/></RequirePermission></RequireAuth>}/>
                                    <Route path="/otlp" element={<RequireAuth><RequirePermission permission={MANAGE_EXTENSIONS}><OtlpScreen/></RequirePermission></RequireAuth>}/>
                                    <Route path="/alerts" element={<RequireAuth><RequirePermission permission={MANAGE_EXTENSIONS}><AlertsScreen/></RequirePermission></RequireAuth>}/>
                                    <Route path="/audit" element={<RequireAuth><RequirePermission permission={EDIT_SECURITY}><AuditScreen/></RequirePermission></RequireAuth>}/>
                                    <Route path="/service" element={<RequireAuth><RequirePermission permission={[EDIT_CONFIG, MANAGE_SERVER]}><XmqServiceScreen/></RequirePermission></RequireAuth>}/>
                                    <Route path="/bridges" element={<RequireAuth><RequirePermission permission={EDIT_CONFIG}><BridgesScreen/></RequirePermission></RequireAuth>}/>
                                    <Route path="/cluster" element={<RequireAuth><RequirePermission permission={MANAGE_CLUSTER}><ClusterScreen/></RequirePermission></RequireAuth>}/>
                                    <Route path="/setup" element={<RequireAuth><RequirePermission permission={EDIT_SECURITY}><InitialSetupScreen/></RequirePermission></RequireAuth>}/>
                                    <Route path="/settings" element={<RequireAuth><RequirePermission permission={EDIT_CONFIG}><SettingsScreen/></RequirePermission></RequireAuth>}/>
                                </Routes>
                            </div>
                        </td>
                    </tr>
                    </tbody>
                </table>
            </div>
        );
    }
}

export default App;
