import React from "react";
import "./InputScreen.css";
import ControlAPI from "../ControlAPI";
import BasicScreen from "./BasicScreen";
import PageTitle from "../components/PageTitle";
import {confirmationWindow, errorWindow} from "../components/MessageWindow";

/**
 * @brief Reads a File as Base64 text (without the data URL prefix).
 */
function fileToBase64(file)
{
    return new Promise((resolve, reject) => {
        const reader = new FileReader();
        reader.onload = () => {
            const text = String(reader.result || "");
            const comma = text.indexOf(",");
            resolve(comma >= 0 ? text.slice(comma + 1) : text);
        };
        reader.onerror = () => reject(reader.error || new Error("Cannot read the selected file."));
        reader.readAsDataURL(file);
    });
}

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
        directory: "",
        backupName: "",
        templateName: "",
        dialogKind: "",
        loadingDefaults: true,
        busy: false,
        restoreFile: null,
        restoreFileName: "",
        dataMode: "preserve",
        restoring: false,
        restoreMessage: "",
        restoreFailed: false
    };

    componentDidMount() {
        this.loadDefaults();
    }

    loadDefaults() {
        return ControlAPI.asyncMakeAPICall("GetBackupDefaults", {})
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
                this.setState({
                    directory: result.directory || "",
                    backupName: result.backup_name || "",
                    templateName: result.template_name || "",
                    loadingDefaults: false
                });
            });
    }

    openDialog(kind) {
        this.setState({dialogKind: kind});
    }

    closeDialog() {
        if (!this.state.busy) {
            this.setState({dialogKind: ""});
        }
    }

    updateField(name, value) {
        this.setState({[name]: value});
    }

    save() {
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
                this.setState({
                    busy: false,
                    dialogKind: ""
                });
                return true;
            });
    }

    async restore() {
        const {restoreFile, dataMode} = this.state;
        if (!restoreFile) {
            errorWindow("Choose a backup archive file (xmq-backup-*.zip).", "Restore backup");
            return false;
        }
        if (!await confirmationWindow(
            "Restore this backup into the current node?\n\n" +
            "The node configuration will be overwritten from the archive. " +
            "Stored broker data will be handled by the selected data mode: " + dataMode + ".")) {
            return false;
        }
        this.setState({restoring: true, restoreMessage: "", restoreFailed: false});
        try {
            const content = await fileToBase64(restoreFile);
            const result = await ControlAPI.asyncMakeAPICall("RestoreBackup", {content, data_mode: dataMode});
            if (result === null) {
                this.setState({restoring: false});
                return false;
            }
            const error = ControlAPI.apiError(result);
            if (error) {
                this.setState({restoring: false, restoreFailed: true, restoreMessage: "Can't restore the backup: " + error});
                return false;
            }
            this.setState({
                restoring: false,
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

    renderDialog() {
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

    render() {
        const {loadingDefaults, busy, restoring, restoreFileName, dataMode, restoreMessage, restoreFailed} = this.state;

        return <div>
            <PageTitle>Backup and template</PageTitle>

            <div className="inputScreenIntro">
                <p>
                    <b>Make backup</b> asks for a destination directory and file name, suggesting
                    the default directory and a generated name, and writes one full restore
                    archive on the XMQ host: configuration with secrets, TLS material, a logical
                    dump of the configuration database (accounts, ACL, node records, listeners and
                    integrations) and the broker's persistent sessions, subscriptions, queued
                    messages and retained messages. It contains passwords and private keys, so
                    protect the file like a private key and never send it as a diagnostic archive.
                </p>
                <p>
                    <b>Make template</b> uses the same dialog and writes a sanitized standalone
                    deployment starting point: configuration without secrets or private keys, a
                    local configuration database with users, groups and ACL rules but no password
                    verifiers or cluster credential, and no persistent broker records. Set the
                    account passwords and fill in the credentials and hosts of the new deployment
                    after unpacking it.
                </p>
            </div>

            <div className="inputScreenRow">
                <label className="inputScreenLabel"/>
                <button type="button" className="inputScreenSaveButton inputScreenActionButton"
                        disabled={loadingDefaults || busy}
                        onClick={() => this.openDialog("backup")}>
                    Make backup
                </button>
            </div>
            <div className="inputScreenRow">
                <label className="inputScreenLabel"/>
                <button type="button" className="inputScreenSaveButton inputScreenActionButton"
                        disabled={loadingDefaults || busy}
                        onClick={() => this.openDialog("template")}>
                    Make template
                </button>
            </div>

            <hr className="modalDivider"/>
            <div className="inputScreenIntro">
                <p>
                    <b>Restore backup</b> overwrites this node's configuration from a backup archive
                    (<code>xmq-backup-*.zip</code>). Choose what to do with the stored broker data:
                    <b>Preserve</b> leaves the current sessions, queues and retained messages untouched,
                    <b>Restore</b> replaces them with the records from the backup, and <b>Clear</b>
                    removes them.
                </p>
            </div>
            <div className="inputScreenRow">
                <label htmlFor="restore_file" className="inputScreenLabel">Backup file:</label>
                <input id="restore_file" name="restore_file" type="file" accept=".zip,application/zip"
                       disabled={restoring}
                       onChange={event => this.setState({
                           restoreFile: event.target.files && event.target.files.length ? event.target.files[0] : null,
                           restoreFileName: event.target.files && event.target.files.length ? event.target.files[0].name : ""
                       })}/>
                {restoreFileName ? <span className="inputScreenHint">{restoreFileName}</span> : null}
            </div>
            <div className="inputScreenRow">
                <label htmlFor="restore_data_mode" className="inputScreenLabel">Data:</label>
                <select id="restore_data_mode" name="data_mode" className="inputScreenSelect"
                        value={dataMode} disabled={restoring}
                        onChange={event => this.setState({dataMode: event.target.value})}>
                    <option value="preserve">Preserve</option>
                    <option value="restore">Restore</option>
                    <option value="clear">Clear</option>
                </select>
            </div>
            <div className="inputScreenRow">
                <label className="inputScreenLabel"/>
                <button type="button" className="inputScreenSaveButton inputScreenActionButton"
                        disabled={restoring}
                        onClick={() => this.restore()}>
                    {restoring ? "Restoring..." : "Restore backup"}
                </button>
            </div>
            {restoreMessage
                ? <div style={{textAlign: "left", maxWidth: "640px", margin: "8px 10px", whiteSpace: "pre-wrap",
                                color: restoreFailed ? "#c62828" : "#2e7d32"}}>
                    {restoreMessage}
                </div>
                : null}

            {this.state.dialogKind ? this.renderDialog() : null}
        </div>;
    }
}
