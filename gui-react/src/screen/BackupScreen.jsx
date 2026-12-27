import React from "react";
import "./InputScreen.css";
import "./BackupScreen.css";
import ControlAPI from "../ControlAPI";
import BasicScreen from "./BasicScreen";
import PageTitle from "../components/PageTitle";
import {errorWindow, informationWindow} from "../components/MessageWindow";

/**
 * Backup and deployment template screen.
 *
 * A backup is the full restorable archive: configuration with secrets, TLS material, the
 * configuration database logical dump and persistent broker records. A template is a sanitized
 * standalone deployment starting point with no secrets, private keys or broker state.
 *
 * Both actions open a dialog asking for the destination directory on the XMQ host and the archive
 * file name, pre-filled with the default directory and a generated name. The server writes the
 * ZIP there; the dialog does not depend on browser download support.
 */
export default class BackupScreen extends BasicScreen {
    state = {
        tab: "backup",
        directory: "",
        backupName: "",
        templateName: "",
        dialogKind: "",
        loadingDefaults: true,
        busy: false,
        lastBackupName: "",
        restoreDirectory: "",
        restoreName: "",
        restoreFiles: [],
        dataMode: "preserve",
        restoring: false,
        restoreMessage: "",
        restoreFailed: false
    };

    componentDidMount() {
        this.loadDefaults(false);
    }

    /**
     * Reads the server defaults offered by the backup/template dialog.
     *
     * When preserveEdits is true (the dialog is opened again later), values the operator has
     * already edited are kept; only fields still holding the previous defaults are refreshed, so
     * a generated file name advances with the clock without discarding an entered path or name.
     */
    loadDefaults(preserveEdits) {
        const previous = preserveEdits
            ? {directory: this.state.directory, backupName: this.state.backupName, templateName: this.state.templateName}
            : null;
        const request = ControlAPI.asyncMakeAPICall("GetBackupDefaults", {})
            .then(result => {
                if (result === null) {
                    this.setState({loadingDefaults: false});
                    return;
                }
                const error = ControlAPI.apiError(result);
                if (error) {
                    this.setState({loadingDefaults: false});
                    errorWindow("Can't read the backup defaults: " + error);
                    return;
                }
                return new Promise(resolve => {
                    this.setState(prev => preserveEdits ? {
                        directory: prev.directory === previous.directory ? (result.directory || "") : prev.directory,
                        backupName: prev.backupName === previous.backupName ? (result.backup_name || "") : prev.backupName,
                        templateName: prev.templateName === previous.templateName ? (result.template_name || "") : prev.templateName,
                        loadingDefaults: false
                    } : {
                        directory: result.directory || "",
                        backupName: result.backup_name || "",
                        templateName: result.template_name || "",
                        loadingDefaults: false
                    }, resolve);
                });
            });
        this.defaultsRequest = request.catch(() => {});
        return this.defaultsRequest;
    }

    openDialog(kind) {
        this.setState({dialogKind: kind});
        this.loadDefaults(true);
    }

    closeDialog() {
        if (!this.state.busy) {
            this.setState({dialogKind: ""});
        }
    }

    updateField(name, value) {
        this.setState({[name]: value});
    }

    async save() {
        if (this.defaultsRequest) {
            await this.defaultsRequest;
        }
        const {dialogKind, directory, backupName, templateName} = this.state;
        const backup = dialogKind === "backup";
        const name = (backup ? backupName : templateName).trim();
        const targetDirectory = directory.trim();
        if (!targetDirectory) {
            errorWindow("Enter a directory for the archive.", backup ? "Make backup" : "Make template");
            return Promise.resolve(false);
        }
        if (!name) {
            errorWindow("Enter a name for the archive.", backup ? "Make backup" : "Make template");
            return Promise.resolve(false);
        }
        const operation = backup ? "GetBackupArchive" : "GetTemplateArchive";
        const errorTitle = backup
            ? "Can't save the backup: "
            : "Can't save the deployment template: ";
        this.setState({busy: true});
        return ControlAPI.asyncMakeAPICall(operation, {directory: targetDirectory, name})
            .then(result => {
                if (result === null) {
                    this.setState({busy: false});
                    return false;
                }
                const error = ControlAPI.apiError(result);
                if (error) {
                    this.setState({busy: false});
                    errorWindow(errorTitle + error);
                    return false;
                }
                this.setState(prev => ({
                    busy: false,
                    dialogKind: "",
                    lastBackupName: backup ? name : prev.lastBackupName
                }));
                informationWindow(backup ? "Backup operation completed." : "Template operation completed.", "Information");
                return true;
            });
    }

    loadRestoreFiles(directory) {
        const request = ControlAPI.asyncMakeAPICall("GetBackupDefaults", {directory})
            .then(result => {
                if (result === null) {
                    return;
                }
                const error = ControlAPI.apiError(result);
                if (error) {
                    return;
                }
                const files = Array.isArray(result.backup_files) ? result.backup_files : [];
                this.setState(prev => ({
                    restoreFiles: files,
                    restoreName: prev.restoreName || files[0] || ""
                }));
            });
        return request;
    }

    openRestoreDialog() {
        const directory = this.state.directory;
        this.setState({
            dialogKind: "restore",
            restoreDirectory: directory,
            restoreName: this.state.lastBackupName || "",
            restoreFiles: [],
            restoreMessage: "",
            restoreFailed: false
        });
        this.loadRestoreFiles(directory);
    }

    async restore() {
        const {restoreDirectory, restoreName, dataMode} = this.state;
        const directory = restoreDirectory.trim();
        const name = restoreName.trim();
        if (!directory) {
            errorWindow("Enter a directory for the backup archive.", "Restore backup");
            return false;
        }
        if (!name) {
            errorWindow("Enter a backup archive file name.", "Restore backup");
            return false;
        }
        this.setState({restoring: true, restoreMessage: "", restoreFailed: false});
        try {
            const result = await ControlAPI.asyncMakeAPICall("RestoreBackup", {
                directory,
                name,
                data_mode: dataMode
            });
            if (result === null) {
                this.setState({restoring: false});
                return false;
            }
            const error = ControlAPI.apiError(result);
            if (error) {
                this.setState({
                    restoring: false,
                    restoreFailed: true,
                    restoreMessage: "Can't restore the backup: " + error
                });
                return false;
            }
            this.setState({
                restoring: false,
                dialogKind: "",
                restoreFailed: false,
                restoreMessage: result.message || "Backup restored."
            });
            return true;
        } catch (error) {
            this.setState({
                restoring: false,
                restoreFailed: true,
                restoreMessage: "Can't restore the backup: " + (error && error.message ? error.message : error)
            });
            return false;
        }
    }

    renderRestoreDialog() {
        const {restoreDirectory, restoreName, restoreFiles, dataMode, restoring, restoreMessage, restoreFailed} = this.state;
        const trimmedDirectory = restoreDirectory.trim();
        const relativeDirectory = trimmedDirectory.replace(/[\\/]+$/, "");
        const fullPath = relativeDirectory && restoreName.trim()
            ? relativeDirectory + "/" + restoreName.trim()
            : trimmedDirectory;
        return <div className="modalBackground">
            <div className="modalContainer" role="dialog" aria-label="Restore backup"
                 style={{width: "620px", height: "auto", minHeight: "0"}}>
                <div className="title">Restore backup</div>
                <div className="modalContainerRow" style={{padding: "8px 12px 4px 12px"}}>
                    <div className="inputScreenRow">
                        <label htmlFor="restore_directory" className="inputScreenLabel">Directory:</label>
                        <input id="restore_directory" name="directory" type="text"
                               style={{width: "360px"}}
                               value={restoreDirectory}
                               disabled={restoring}
                               onChange={event => this.setState({restoreDirectory: event.target.value})}
                               onBlur={() => this.loadRestoreFiles(this.state.restoreDirectory)}/>
                    </div>
                    <div className="inputScreenRow">
                        <label htmlFor="restore_name" className="inputScreenLabel">Backup file:</label>
                        <input id="restore_name" name="name" type="text"
                               style={{width: "360px"}}
                               list="restore_backup_files"
                               value={restoreName}
                               disabled={restoring}
                               placeholder="xmq-backup-*.zip"
                               onChange={event => this.setState({restoreName: event.target.value})}/>
                        <datalist id="restore_backup_files">
                            {restoreFiles.map(file =>
                                <option key={file} value={file}/>)}
                        </datalist>
                    </div>
                    <div className="inputScreenRow">
                        <label className="inputScreenLabel">File path:</label>
                        <span id="restore_file_path" className="inputScreenHint" style={{paddingLeft: "0"}}>
                            {fullPath || "No file selected"}
                        </span>
                    </div>
                    <div className="inputScreenRow">
                        <label htmlFor="restore_data_mode" className="inputScreenLabel">Data mode:</label>
                        <select id="restore_data_mode" name="data_mode" className="inputScreenSelect"
                                value={dataMode} disabled={restoring}
                                onChange={event => this.setState({dataMode: event.target.value})}>
                            <option value="preserve">Preserve</option>
                            <option value="restore">Restore</option>
                            <option value="clear">Clear</option>
                        </select>
                    </div>
                    <p className="inputScreenHint" style={{display: "block", paddingLeft: "10px", marginTop: "10px"}}>
                        The current system configuration would be replaced by the backup configuration.
                    </p>
                    {restoreMessage
                        ? <div className="backupRestoreMessage"
                               style={{color: restoreFailed ? "#c62828" : "#2e7d32"}}>
                            {restoreMessage}
                        </div>
                        : null}
                </div>
                <hr className="modalDivider"/>
                <div className="modalFooter">
                    <button type="button" className="modalOkButton" disabled={restoring}
                            onClick={() => this.restore()}>
                        {restoring ? "Restoring..." : "Ok"}
                    </button>
                    <button type="button" className="modalCancelButton" disabled={restoring}
                            onClick={() => this.closeDialog()}>
                        Cancel
                    </button>
                </div>
            </div>
        </div>;
    }

    renderDialog() {
        if (this.state.dialogKind === "restore") {
            return this.renderRestoreDialog();
        }
        const backup = this.state.dialogKind === "backup";
        const title = backup ? "Make backup" : "Make template";
        const nameField = backup ? "backupName" : "templateName";
        const nameLabel = backup ? "Backup name:" : "Template name:";
        const nameId = backup ? "backup_name" : "template_name";
        const nameValue = backup ? this.state.backupName : this.state.templateName;
        return <div className="modalBackground">
            <div className="modalContainer" role="dialog" aria-label={title}
                 style={{width: "620px", height: "auto", minHeight: "0"}}>
                <div className="title">{title}</div>
                <div className="modalContainerRow" style={{padding: "8px 12px 4px 12px"}}>
                    <div className="inputScreenRow">
                        <label htmlFor="backup_directory" className="inputScreenLabel">Directory:</label>
                        <input id="backup_directory" name="directory" type="text"
                               style={{width: "360px"}}
                               value={this.state.directory}
                               onChange={event => this.updateField("directory", event.target.value)}/>
                    </div>
                    <div className="inputScreenRow">
                        <label htmlFor={nameId} className="inputScreenLabel">{nameLabel}</label>
                        <input id={nameId} name="name" type="text"
                               style={{width: "360px"}}
                               value={nameValue}
                               onChange={event => this.updateField(nameField, event.target.value)}/>
                    </div>
                    <p className="inputScreenHint">
                        The archive is written into this directory on the XMQ host; the directory is
                        created when it does not exist.
                    </p>
                </div>
                <hr className="modalDivider"/>
                <div className="modalFooter">
                    <button type="button" className="modalOkButton" disabled={this.state.busy}
                            onClick={() => this.save()}>
                        {this.state.busy ? "Saving..." : "Save"}
                    </button>
                    <button type="button" className="modalCancelButton" disabled={this.state.busy}
                            onClick={() => this.closeDialog()}>
                        Cancel
                    </button>
                </div>
            </div>
        </div>;
    }

    renderBackupTab() {
        const {loadingDefaults, busy} = this.state;
        return <div className="backupActions">
            <div className="backupActionRow">
                <button type="button" className="inputScreenSaveButton inputScreenActionButton backupActionButton"
                        disabled={loadingDefaults || busy}
                        onClick={() => this.openDialog("backup")}>
                    Make backup
                </button>
                <div className="backupActionDescription">
                    Writes a full restorable backup archive on the XMQ host: configuration with
                    secrets, TLS material, a logical dump of the configuration database (accounts,
                    ACL, node records, listeners and integrations) and the broker's persistent
                    sessions, subscriptions, queued messages and retained messages. The archive
                    contains passwords and private keys, so protect it like a private key and never
                    send it as a diagnostic archive.
                </div>
            </div>
            <div className="backupActionRow">
                <button type="button" className="inputScreenSaveButton inputScreenActionButton backupActionButton"
                        disabled={loadingDefaults || busy}
                        onClick={() => this.openDialog("template")}>
                    Make template
                </button>
                <div className="backupActionDescription">
                    Writes a sanitized standalone deployment template: configuration without secrets
                    or private keys, a local configuration database with users, groups and ACL rules
                    but no password verifiers or cluster credential, and no persistent broker
                    records. Set the account passwords and fill in the credentials and hosts of the
                    new deployment after unpacking it.
                </div>
            </div>
        </div>;
    }

    renderRestoreTab() {
        const {restoring, restoreMessage, restoreFailed} = this.state;
        return <div>
            <div className="backupActions">
                <div className="backupActionRow">
                    <button type="button" className="inputScreenSaveButton inputScreenActionButton backupActionButton"
                            disabled={restoring}
                            onClick={() => this.openRestoreDialog()}>
                        {restoring ? "Restoring..." : "Restore"}
                    </button>
                    <div className="backupActionDescription">
                        Restores the node's configuration from a backup archive
                        (<code>xmq-backup-*.zip</code>) and handles stored broker data as chosen:
                        <b>Preserve</b> leaves the current sessions, queues and retained messages
                        untouched, <b>Restore</b> replaces them with the records from the backup,
                        and <b>Clear</b> removes them. The configuration is always replaced by the
                        backup configuration.
                    </div>
                </div>
            </div>
            {restoreMessage && !this.state.dialogKind
                ? <div className="backupRestoreMessage"
                       style={{color: restoreFailed ? "#c62828" : "#2e7d32"}}>
                    {restoreMessage}
                </div>
                : null}
        </div>;
    }

    render() {
        const {tab} = this.state;

        return <div>
            <PageTitle>Backup and Restore</PageTitle>

            <div className="backupTabs" role="tablist">
                <button type="button" role="tab" aria-selected={tab === "backup"}
                        className={"backupTab" + (tab === "backup" ? " backupTabActive" : "")}
                        onClick={() => this.setState({tab: "backup"})}>Backup</button>
                <button type="button" role="tab" aria-selected={tab === "restore"}
                        className={"backupTab" + (tab === "restore" ? " backupTabActive" : "")}
                        onClick={() => this.setState({tab: "restore"})}>Restore</button>
            </div>

            {tab === "restore" ? this.renderRestoreTab() : this.renderBackupTab()}
            {this.state.dialogKind ? this.renderDialog() : null}
        </div>;
    }
}
