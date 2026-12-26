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
        this.setState({busy: kind});
        return ControlAPI.asyncMakeAPICall(operation, {})
            .then(result => {
                this.setState({busy: ""});
                if (result === null) {
                    return false;
                }
                const error = ControlAPI.apiError(result);
                if (error) {
                    errorWindow(errorTitle + error);
                    return false;
                }
                const bytes = base64Bytes(result.content);
                const blob = new Blob([bytes], {type: "application/zip"});
                const url = URL.createObjectURL(blob);
                const link = document.createElement("a");
                link.href = url;
                link.download = result.file_name || (kind === "backup" ? "xmq-backup.zip" : "xmq-template.zip");
                document.body.appendChild(link);
                link.click();
                link.remove();
                URL.revokeObjectURL(url);
                this.setState({
                    lastFile: result.file_name || "",
                    lastSize: result.size_bytes || bytes.length
                });
                return true;
            });
    }

    render() {
        const {busy, lastFile, lastSize} = this.state;

        return <div>
            <PageTitle>Backup and template</PageTitle>

            <div className="inputScreenIntro">
                <p>
                    <b>Make backup</b> downloads one full restore archive: configuration with secrets,
                    TLS material, a logical dump of the configuration database (accounts, ACL, node
                    records, listeners and integrations) and the broker's persistent sessions,
                    subscriptions, queued messages and retained messages. It contains passwords and
                    private keys, so protect the file like a private key and never send it as a
                    diagnostic archive.
                </p>
                <p>
                    <b>Make template</b> downloads a sanitized standalone deployment starting point:
                    configuration without secrets or private keys, a local configuration database
                    with users, groups and ACL rules but no password verifiers or cluster credential,
                    and no persistent broker records. Set the account passwords and fill in the
                    credentials and hosts of the new deployment after unpacking it.
                </p>
                {lastFile
                    ? <p>Last archive downloaded: {lastFile} ({lastSize} bytes).</p>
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
