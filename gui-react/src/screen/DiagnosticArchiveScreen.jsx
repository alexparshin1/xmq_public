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
 * Diagnostic archive screen.
 *
 * Downloads one ZIP with the node's redacted configuration, identity, version, logs, current
 * statistics, cluster membership, extension settings summary and recent metric history. The
 * archive never includes the accounts database file or a database backup: that database holds
 * password verifiers and tokens, and the archive carries a logical redacted snapshot instead.
 */
export default class DiagnosticArchiveScreen extends BasicScreen {
    state = {
        busy: false,
        lastFile: "",
        lastSize: 0
    };

    download() {
        this.setState({busy: true});
        return ControlAPI.asyncMakeAPICall("GetDiagnosticArchive", {})
            .then(result => {
                this.setState({busy: false});
                if (result === null) {
                    return false;
                }
                const error = ControlAPI.apiError(result);
                if (error) {
                    errorWindow("Can't build the diagnostic archive: " + error);
                    return false;
                }
                const bytes = base64Bytes(result.content);
                const blob = new Blob([bytes], {type: "application/zip"});
                const url = URL.createObjectURL(blob);
                const link = document.createElement("a");
                link.href = url;
                link.download = result.file_name || "diagnostic-archive.zip";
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
            <PageTitle>Diagnostic archive</PageTitle>

            <div className="inputScreenIntro">
                <p>
                    Builds one ZIP for support with the node's redacted configuration, node
                    identity, server version, logs, current statistics, cluster membership,
                    extension settings summary and recent metric history (the last 24 hours from
                    the configuration database, as <code>metrics-history.jsonl</code>).
                </p>
                <p>
                    The configuration database is included as a redacted logical snapshot
                    (configuration and cluster nodes with URI credentials masked), not as a
                    SQLite file or database backup: the accounts database holds password
                    verifiers and tokens, and in a cluster it is shared by every node. No
                    password, private key or token is put into the archive.
                </p>
                {lastFile
                    ? <p>Last archive downloaded: {lastFile} ({lastSize} bytes).</p>
                    : null}
            </div>

            <div className="inputScreenRow">
                <label className="inputScreenLabel"/>
                <button type="button" className="inputScreenSaveButton inputScreenActionButton"
                        disabled={busy}
                        onClick={() => this.download()}>
                    {busy ? "Building..." : "Download diagnostic archive"}
                </button>
            </div>
        </div>;
    }
}
