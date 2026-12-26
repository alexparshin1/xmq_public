import React from "react";
import "./InputScreen.css";
import ControlAPI from "../ControlAPI";
import BasicScreen from "./BasicScreen";
import PageTitle from "../components/PageTitle";
import {errorWindow} from "../components/MessageWindow";

/**
 * @brief Decodes Base64 content into bytes for a browser download.
 */
function base64Bytes(content)
{
    const binary = atob(content || "");
    const bytes = new Uint8Array(binary.length);
    for (let index = 0; index < binary.length; index++) {
        bytes[index] = binary.charCodeAt(index);
    }
    return bytes;
}

/**
 * @brief Saves archive bytes through the browser Save As dialog when the browser supports it.
 *
 * The dialog asks for the destination directory and file name, offering the generated name as
 * the default. Browsers without the File System Access API fall back to an ordinary download.
 * Returns the saved file name, or null when the user cancelled the dialog.
 */
async function saveArchive(bytes, suggestedName, fallbackName)
{
    const blob = new Blob([bytes], {type: "application/zip"});
    if (typeof window !== "undefined" && typeof window.showSaveFilePicker === "function") {
        let handle;
        try {
            handle = await window.showSaveFilePicker({
                suggestedName: suggestedName || fallbackName,
                types: [{description: "ZIP archive", accept: {"application/zip": [".zip"]}}]
            });
        } catch (error) {
            if (error && error.name === "AbortError") {
                return null;
            }
            throw error;
        }
        const writable = await handle.createWritable();
        await writable.write(blob);
        await writable.close();
        return handle.name || suggestedName || fallbackName;
    }
    const url = URL.createObjectURL(blob);
    const link = document.createElement("a");
    link.href = url;
    link.download = suggestedName || fallbackName;
    document.body.appendChild(link);
    link.click();
    link.remove();
    URL.revokeObjectURL(url);
    return suggestedName || fallbackName;
}

/**
 * Backup and deployment template screen.
 *
 * A backup is the full restorable archive: configuration with secrets, TLS material, the
 * configuration database logical dump and persistent broker records. A template is a sanitized
 * standalone deployment starting point with no secrets, private keys or broker state.
 */
export default class BackupScreen extends BasicScreen {
    state = {
        busy: "",
        lastFile: "",
        lastSize: 0
    };

    download(kind) {
        const operation = kind === "backup" ? "GetBackupArchive" : "GetTemplateArchive";
        const errorTitle = kind === "backup"
            ? "Can't build the backup: "
            : "Can't build the deployment template: ";
        const fallbackName = kind === "backup" ? "xmq-backup.zip" : "xmq-template.zip";
        this.setState({busy: kind});
        return ControlAPI.asyncMakeAPICall(operation, {})
            .then(async result => {
                if (result === null) {
                    this.setState({busy: ""});
                    return false;
                }
                const error = ControlAPI.apiError(result);
                if (error) {
                    this.setState({busy: ""});
                    errorWindow(errorTitle + error);
                    return false;
                }
                const bytes = base64Bytes(result.content);
                try {
                    const savedName = await saveArchive(bytes, result.file_name || fallbackName, fallbackName);
                    this.setState({
                        busy: "",
                        ...(savedName ? {
                            lastFile: savedName,
                            lastSize: result.size_bytes || bytes.length
                        } : {})
                    });
                    return savedName !== null;
                } catch (saveError) {
                    this.setState({busy: ""});
                    errorWindow("Can't save the archive: " + (saveError && saveError.message ? saveError.message : saveError));
                    return false;
                }
            });
    }

    render() {
        const {busy, lastFile, lastSize} = this.state;

        return <div>
            <PageTitle>Backup and template</PageTitle>

            <div className="inputScreenIntro">
                <p>
                    <b>Make backup</b> asks for a directory and file name in the browser's Save As
                    dialog, suggesting a generated name, and writes one full restore archive:
                    configuration with secrets, TLS material, a logical dump of the configuration
                    database (accounts, ACL, node records, listeners and integrations) and the
                    broker's persistent sessions, subscriptions, queued messages and retained
                    messages. It contains passwords and private keys, so protect the file like a
                    private key and never send it as a diagnostic archive.
                </p>
                <p>
                    <b>Make template</b> asks for a directory and file name in the same dialog and
                    writes a sanitized standalone deployment starting point: configuration without
                    secrets or private keys, a local configuration database with users, groups and
                    ACL rules but no password verifiers or cluster credential, and no persistent
                    broker records. Set the account passwords and fill in the credentials and hosts
                    of the new deployment after unpacking it.
                </p>
                {lastFile
                    ? <p>Last archive saved: {lastFile} ({lastSize} bytes).</p>
                    : null}
            </div>

            <div className="inputScreenRow">
                <label className="inputScreenLabel"/>
                <button type="button" className="inputScreenSaveButton inputScreenActionButton"
                        disabled={busy !== ""}
                        onClick={() => this.download("backup")}>
                    {busy === "backup" ? "Building..." : "Make backup"}
                </button>
            </div>
            <div className="inputScreenRow">
                <label className="inputScreenLabel"/>
                <button type="button" className="inputScreenSaveButton inputScreenActionButton"
                        disabled={busy !== ""}
                        onClick={() => this.download("template")}>
                    {busy === "template" ? "Building..." : "Make template"}
                </button>
            </div>
        </div>;
    }
}
