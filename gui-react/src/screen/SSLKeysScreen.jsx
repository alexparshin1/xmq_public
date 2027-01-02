import React from 'react';
import "./InputScreen.css"
import FileLoad from "../components/FileLoad";
import ControlAPI from "../ControlAPI";
import HelpButton from "../components/HelpButton";
import PageTitle from "../components/PageTitle";
import {confirmationWindow, errorWindow, informationWindow} from "../components/MessageWindow";

/**
 * SSL keys screen.
 * The fields match the SSLKeys and WebServiceKeys types in xmq.wsdl, that is "connections.ssl_keys"
 * and the certificate named by "web_service".
 *
 * The configuration holds the paths of the installed files, while this screen uploads their
 * content: a chosen file is read in the browser and sent, and the server writes it into its
 * certificates directory and records the path. A key left untouched keeps what is installed.
 *
 * Two certificates live here, and they are not the same one. The broker proves its identity to
 * MQTT clients; the configuration interface proves its identity to browsers. They are usually
 * reached under different names, so each is installed on its own.
 */
export default class SSLKeysScreen extends React.Component {
    state = {
        // Paths of the installed broker files, as reported by the server.
        installed: {
            cafile: "",
            keyfile: "",
            certfile: "",
            crlfile: "",
            psk_file: ""
        },
        // Content of the files chosen in this session, keyed the same way. Only these are sent.
        uploaded: {},
        // Names of the chosen files, for showing what is about to be installed.
        chosenNames: {},
        verify_depth: 0,
        identity_field: "off",
        // Lowest TLS version the broker's TLS listeners accept. Empty is the library's default,
        // which is what a configuration written before this setting existed has.
        tls_version: "",
        // Automatic certificate revocation checking (HiveMQ gap plan item 13). All empty by
        // default, which is what a configuration written before they existed has: no stapling, no
        // per-connection OCSP check, no automatic CRL fetch.
        ocsp_responder_url: "",
        ocsp_url: "",
        crl_url: "",
        ocsp_refresh_seconds: "",
        // Where the pre-shared keys come from, and the devices the shared table admits. The keys
        // themselves are never reported back: the list is names only.
        psk_source: "file",
        pskIdentities: [],
        newPskIdentity: "",
        newPskKey: "",

        // The same three things for the interface's own certificate, plus what that certificate
        // says about itself - subject, expiry and fingerprint, as the server reads them.
        webface: {
            certfile: "",
            keyfile: "",
            description: ""
        },
        webfaceUploaded: {},
        webfaceChosenNames: {},

        // The nodes this one trusts on bridge and cluster links, and this node's own certificate
        // in PEM form - what the other nodes have to be given.
        peers: [],
        nodeCertificate: "",
        nodeName: "",           // this node's own name, for the label naming whose certificate is shown
        peerName: "",
        peerCertificate: "",
        peerFileName: "",

        // A note from the last save that is worth leaving on screen rather than in a popup.
        message: ""
    };

    componentDidMount() {
        ControlAPI.asyncMakeAPICall("SSLKeysControl", {action: "get"})
            .then(result => this.applyResult(result));

        // This node's name, for the label that says whose certificate the PEM below is - the
        // certificate belongs to one node, and the same screen open on two of them shows the
        // same thing. Read with the cluster state, which carries the name in either mode, and
        // quietly: a name that cannot be read leaves the label without it.
        ControlAPI.asyncMakeAPICall("ClusterControl", {action: "get"}, true)
            .then(result => {
                if (!result || ControlAPI.apiError(result) || !result.this_node) {
                    return;
                }
                this.setState({nodeName: result.this_node.name || ""});
            });
    }

    /**
     * Takes what the server reported into the form. Used after loading and after every save, so
     * that the screen shows what is installed rather than what was typed.
     */
    applyResult(result) {
        if (!result) {
            return;
        }

        const keys = result.keys;
        if (keys) {
            this.setState({
                installed: {
                    cafile: keys.cafile ? keys.cafile : "",
                    keyfile: keys.keyfile ? keys.keyfile : "",
                    certfile: keys.certfile ? keys.certfile : "",
                    crlfile: keys.crlfile || "",
                    psk_file: keys.psk_file || ""
                },
                verify_depth: keys.verify_depth ? keys.verify_depth : 0,
                identity_field: keys.identity_field || "off",
                tls_version: keys.tls_version || "",
                ocsp_responder_url: keys.ocsp_responder_url || "",
                ocsp_url: keys.ocsp_url || "",
                crl_url: keys.crl_url || "",
                ocsp_refresh_seconds: keys.ocsp_refresh_seconds || "",
                psk_source: keys.psk_source || "file"
            });
        }

        this.setState({pskIdentities: result.psk_identities ? result.psk_identities : []});

        this.setState({
            peers: result.peers ? result.peers : [],
            nodeCertificate: result.node_certificate ? result.node_certificate : ""
        });

        const webface = result.web_service_keys;
        if (webface) {
            this.setState({
                webface: {
                    certfile: webface.certfile ? webface.certfile : "",
                    keyfile: webface.keyfile ? webface.keyfile : "",
                    description: webface.description ? webface.description : ""
                }
            });
        }
    }

    /**
     * Adds or replaces one device in the shared table. The key is sent once and never read back;
     * the list refreshes from what the server reports, so a row added on another node appears
     * after the next load of this page.
     */
    addPskIdentity() {
        const identity = this.state.newPskIdentity.trim();
        const key = this.state.newPskKey.trim();
        if (!identity || !key) {
            errorWindow("An identity and a key are both needed.");
            return;
        }

        ControlAPI.asyncMakeAPICall("SSLKeysControl", {
            action: "psk-set",
            psk_identity: {identity: identity, enabled: true},
            psk_key: key
        }).then(result => {
            if (result === null) {
                return;
            }
            const error = ControlAPI.apiError(result);
            if (error) {
                errorWindow("Can't add the key: " + error);
                return;
            }
            this.setState({newPskIdentity: "", newPskKey: ""});
            this.applyResult(result);
        });
    }

    removePskIdentity(identity) {
        if (!confirmationWindow("Remove the key for '" + identity + "'?")) {
            return;
        }

        ControlAPI.asyncMakeAPICall("SSLKeysControl", {
            action: "psk-remove",
            psk_identity: {identity: identity}
        }).then(result => {
            if (result === null) {
                return;
            }
            const error = ControlAPI.apiError(result);
            if (error) {
                errorWindow("Can't remove the key: " + error);
                return;
            }
            this.applyResult(result);
        });
    }

    installKeys() {
        const uploaded = this.state.uploaded;
        ControlAPI.asyncMakeAPICall("SSLKeysControl", {
            action: "set",
            keys: {
                // An empty field means "keep the installed file".
                cafile: uploaded.cafile ? uploaded.cafile : "",
                keyfile: uploaded.keyfile ? uploaded.keyfile : "",
                certfile: uploaded.certfile ? uploaded.certfile : "",
                verify_depth: String(this.state.verify_depth),
                identity_field: this.state.identity_field,
                tls_version: this.state.tls_version,
                crlfile: uploaded.crlfile || "",
                ocsp_responder_url: this.state.ocsp_responder_url,
                ocsp_url: this.state.ocsp_url,
                crl_url: this.state.crl_url,
                ocsp_refresh_seconds: this.state.ocsp_refresh_seconds,
                psk_file: uploaded.psk_file || "",
                psk_source: this.state.psk_source
            }
        }).then(result => {
            if (result === null) {
                // XMQ server is offline
                return;
            }
            const error = ControlAPI.apiError(result);
            if (error) {
                errorWindow("Can't install the keys: " + error);
                return;
            }
            informationWindow("The keys are installed. Existing MQTT+SSL connections keep the previous "
                  + "certificate until they reconnect.");
            this.setState({uploaded: {}, chosenNames: {}});
            this.applyResult(result);
        });
    }

    installWebfaceKeys() {
        const uploaded = this.state.webfaceUploaded;

        // Both together: a certificate installed over a key that does not match it would leave the
        // interface unable to complete a handshake, and this page is what would have to fix it.
        if (!uploaded.certfile || !uploaded.keyfile) {
            errorWindow("Choose both the certificate and its private key.");
            return;
        }

        ControlAPI.asyncMakeAPICall("SSLKeysControl", {
            action: "set",
            web_service_keys: {certfile: uploaded.certfile, keyfile: uploaded.keyfile}
        }).then(result => this.afterWebfaceChange(result, "Can't install the certificate: "));
    }

    async reissueWebfaceCertificate() {
        if (!await confirmationWindow("Issue a new self-signed certificate for this interface?\n\n"
                            + "The certificate installed now is replaced. Browsers that accepted "
                            + "the old one will warn again, because the new one has a different "
                            + "fingerprint.")) {
            return;
        }

        ControlAPI.asyncMakeAPICall("SSLKeysControl", {action: "reissue"})
            .then(result => this.afterWebfaceChange(result, "Can't issue a certificate: "));
    }

    /**
     * Shared ending for installing and reissuing: report what happened and show what is installed.
     */
    afterWebfaceChange(result, errorPrefix) {
        if (result === null) {
            // XMQ server is offline
            return;
        }

        const error = ControlAPI.apiError(result);
        if (error) {
            this.setState({message: errorPrefix + error});
            return;
        }

        // A description on a successful reply says what happened to the running interface: the
        // files are installed either way, and what is served may not have changed yet.
        const note = result.result && result.result.description ? result.result.description : "";
        this.setState({
            webfaceUploaded: {},
            webfaceChosenNames: {},
            message: note ? note : "The certificate is installed."
        });
        this.applyResult(result);
    }

    trustPeer() {
        if (!this.state.peerName || !this.state.peerCertificate) {
            errorWindow("Give the node a name and choose its certificate file.");
            return;
        }

        ControlAPI.asyncMakeAPICall("SSLKeysControl", {
            action: "trust-peer",
            peer: {name: this.state.peerName, certificate: this.state.peerCertificate}
        }).then(result => {
            if (result === null) {
                return;
            }
            const error = ControlAPI.apiError(result);
            if (error) {
                this.setState({message: "Can't trust that node: " + error});
                return;
            }
            this.setState({
                peerName: "", peerCertificate: "", peerFileName: "",
                message: "Links to that node are verified against its certificate from now on."
            });
            this.applyResult(result);
        });
    }

    async distrustPeer(name) {
        if (!await confirmationWindow("Stop trusting " + name + "?\n\n"
                            + "Bridge and cluster links to it stop being verifiable, and will "
                            + "fail if they are set to verify.")) {
            return;
        }

        ControlAPI.asyncMakeAPICall("SSLKeysControl", {
            action: "distrust-peer",
            peer: {name: name}
        }).then(result => {
            if (result === null) {
                return;
            }
            const error = ControlAPI.apiError(result);
            if (error) {
                this.setState({message: "Can't stop trusting that node: " + error});
                return;
            }
            this.setState({message: name + " is no longer trusted."});
            this.applyResult(result);
        });
    }

    onFileChosen(fieldName, fileName, fileContent) {
        this.setState({
            uploaded: {...this.state.uploaded, [fieldName]: fileContent},
            chosenNames: {...this.state.chosenNames, [fieldName]: fileName}
        });
    }

    onWebfaceFileChosen(fieldName, fileName, fileContent) {
        this.setState({
            webfaceUploaded: {...this.state.webfaceUploaded, [fieldName]: fileContent},
            webfaceChosenNames: {...this.state.webfaceChosenNames, [fieldName]: fileName}
        });
    }

    /**
     * Describes what will be installed for a key: the file just chosen, or what is installed
     * already, or nothing at all.
     */
    renderKeyState(fieldName, chosenNames, installed) {
        if (chosenNames[fieldName]) {
            return <span className="inputScreenNote">
                to install: {chosenNames[fieldName]}
            </span>;
        }
        if (installed[fieldName]) {
            return <span className="inputScreenNote">
                installed: {installed[fieldName]}
            </span>;
        }
        return <span className="inputScreenNote">not installed</span>;
    }

    renderSslKey(label, fieldName, helpKey = null) {
        return <div className="inputScreenRow">
            <label htmlFor={fieldName} className="inputScreenLabel">{label}:</label>
            <FileLoad name={fieldName} accept={fieldName === "psk_file" ? ".conf,.txt,.psk" : ".crt,.key,.pem,.cert,.crl"}
                      onLoad={(fileName, fileContent) =>
                          this.onFileChosen(fieldName, fileName, fileContent)}/>
            <HelpButton helpKey={helpKey}/>
            {this.renderKeyState(fieldName, this.state.chosenNames, this.state.installed)}
        </div>
    }

    renderWebfaceKey(label, fieldName, helpKey = null) {
        return <div className="inputScreenRow">
            <label htmlFor={"webface_" + fieldName} className="inputScreenLabel">{label}:</label>
            <FileLoad name={"webface_" + fieldName} accept=".crt,.key,.pem,.cert"
                      onLoad={(fileName, fileContent) =>
                          this.onWebfaceFileChosen(fieldName, fileName, fileContent)}/>
            <HelpButton helpKey={helpKey}/>
            {this.renderKeyState(fieldName, this.state.webfaceChosenNames, this.state.webface)}
        </div>
    }

    /**
     * The devices the shared table admits. Names only: a key is shown when it is typed and never
     * returned, so a page left open in a browser is not a list of credentials.
     */
    renderPskIdentities() {
        return <fieldset>
            <legend>Devices admitted by the shared table</legend>
            {this.state.pskIdentities.length === 0 &&
                <p className="inputScreenNote">No devices yet.</p>}
            {this.state.pskIdentities.length > 0 &&
                <table className="userManualTable">
                    <thead>
                    <tr>
                        <th>Identity</th>
                        <th>Enabled</th>
                        <th/>
                    </tr>
                    </thead>
                    <tbody>
                    {this.state.pskIdentities.map(entry =>
                        <tr key={entry.identity}>
                            <td><code>{entry.identity}</code></td>
                            <td>{entry.enabled === false ? "no" : "yes"}</td>
                            <td>
                                <button onClick={() => this.removePskIdentity(entry.identity)}>Remove</button>
                            </td>
                        </tr>)}
                    </tbody>
                </table>}
            <div className="inputScreenRow">
                <label htmlFor="new_psk_identity" className="inputScreenLabel">New identity:</label>
                <input name="new_psk_identity" style={{width: '180px'}}
                       value={this.state.newPskIdentity}
                       onChange={e => this.setState({newPskIdentity: e.target.value})}/>
                <label htmlFor="new_psk_key" className="inputScreenLabel">Key (hex):</label>
                <input name="new_psk_key" style={{width: '320px'}}
                       value={this.state.newPskKey}
                       onChange={e => this.setState({newPskKey: e.target.value})}/>
                <button onClick={() => this.addPskIdentity()}>Add key</button>
                <HelpButton helpKey="ssl_keys.psk_database"/>
            </div>
        </fieldset>
    }

    render() {
        return <div>
            <PageTitle>SSL Keys</PageTitle>

            <div className="inputScreenIntro">
                <p>
                    Certificates used by the MQTT+SSL listeners. Choosing a file uploads its
                    content to the server, which stores it in its own certificates directory:
                    /etc/xmq/certs on Linux, C:/ProgramData/xmq/certs on Windows.
                </p>
                <p>
                    A key left untouched keeps the file already installed. The previous file is
                    kept alongside the new one with an .old suffix.
                </p>
            </div>

            {this.renderSslKey("Server CA certificate", "cafile", "ssl_keys.cafile")}
            {this.renderSslKey("Server key", "keyfile", "ssl_keys.keyfile")}
            {this.renderSslKey("Server certificate", "certfile", "ssl_keys.certfile")}
            {this.renderSslKey("Client CRL bundle", "crlfile", "ssl_keys.crlfile")}
            {this.renderSslKey("Pre-shared key file", "psk_file", "ssl_keys.psk_file")}

            <div className="inputScreenRow">
                <label htmlFor="identity_field" className="inputScreenLabel">Client identity:</label>
                <select id="identity_field" value={this.state.identity_field}
                        onChange={e => this.setState({identity_field: e.target.value})}>
                    <option value="off">Off (password authentication only)</option>
                    <option value="cn">Subject CN</option>
                    <option value="san_uri">SAN URI</option>
                    <option value="san_email">SAN email</option>
                </select>
                <HelpButton helpKey="ssl_keys.identity_field"/>
            </div>

            <div className="inputScreenRow">
                <label htmlFor="psk_source" className="inputScreenLabel">Pre-shared keys from:</label>
                <select id="psk_source" value={this.state.psk_source}
                        onChange={e => this.setState({psk_source: e.target.value})}>
                    <option value="file">Key file only</option>
                    <option value="database">Shared database only</option>
                    <option value="both">Both</option>
                </select>
                <HelpButton helpKey="ssl_keys.psk_source"/>
            </div>

            {this.state.psk_source !== "file" && this.renderPskIdentities()}

            <div className="inputScreenRow">
                <label htmlFor="verify_depth" className="inputScreenLabel">Verify depth:</label>
                <input name="verify_depth" type="number" style={{width: '70px'}}
                       min={0} max={10}
                       value={this.state.verify_depth}
                       onChange={(e) => this.setState({verify_depth: e.target.value})}/>
                <HelpButton helpKey="ssl_keys.verify_depth"/>
            </div>

            <div className="inputScreenRow">
                <label htmlFor="tls_version" className="inputScreenLabel">Minimum TLS version:</label>
                <select id="tls_version" value={this.state.tls_version}
                        onChange={e => this.setState({tls_version: e.target.value})}>
                    <option value="">Library default</option>
                    <option value="1.2">TLS 1.2</option>
                    <option value="1.3">TLS 1.3</option>
                </select>
                <HelpButton helpKey="ssl_keys.tls_version"/>
            </div>

            <div className="inputScreenRow">
                <label htmlFor="ocsp_responder_url" className="inputScreenLabel">OCSP stapling responder:</label>
                <input name="ocsp_responder_url" type="text" style={{width: '320px'}}
                       placeholder="http://ocsp.example.com"
                       value={this.state.ocsp_responder_url}
                       onChange={e => this.setState({ocsp_responder_url: e.target.value})}/>
                <HelpButton helpKey="ssl_keys.ocsp_responder_url"/>
            </div>

            <div className="inputScreenRow">
                <label htmlFor="ocsp_url" className="inputScreenLabel">Client certificate OCSP check:</label>
                <input name="ocsp_url" type="text" style={{width: '320px'}}
                       placeholder="http://ocsp.example.com"
                       value={this.state.ocsp_url}
                       onChange={e => this.setState({ocsp_url: e.target.value})}/>
                <HelpButton helpKey="ssl_keys.ocsp_url"/>
            </div>

            <div className="inputScreenRow">
                <label htmlFor="crl_url" className="inputScreenLabel">Automatic CRL fetch:</label>
                <input name="crl_url" type="text" style={{width: '320px'}}
                       placeholder="http://crl.example.com/ca.crl or /path/to/ca.crl"
                       value={this.state.crl_url}
                       onChange={e => this.setState({crl_url: e.target.value})}/>
                <HelpButton helpKey="ssl_keys.crl_url"/>
            </div>

            <div className="inputScreenRow">
                <label htmlFor="ocsp_refresh_seconds" className="inputScreenLabel">Refresh interval (seconds):</label>
                <input name="ocsp_refresh_seconds" type="number" style={{width: '90px'}}
                       min={0}
                       value={this.state.ocsp_refresh_seconds}
                       onChange={e => this.setState({ocsp_refresh_seconds: e.target.value})}/>
                <HelpButton helpKey="ssl_keys.ocsp_refresh_seconds"/>
            </div>

            <div className="inputScreenRow">
                <label className="inputScreenLabel"/>
                <button className="inputScreenSaveButton" onClick={e => this.installKeys()}>
                    Apply
                </button>
            </div>

            <PageTitle>Configuration Interface Certificate</PageTitle>

            <div className="inputScreenIntro">
                <p>
                    The certificate this page itself is served with. It is not the broker's: the
                    two are reached under different names as often as not, so replacing one here
                    leaves the other alone.
                </p>
                <p>
                    Unless a certificate has been installed, the server issues one to itself, and
                    browsers warn about it on the first visit &mdash; the fingerprint below is what
                    that warning should be checked against. Installing a certificate from a
                    certificate authority the browsers already know removes the warning.
                </p>
                <p>
                    A new certificate is served to connections made from then on, without a
                    restart. This page keeps the one it opened with until it is reloaded, so
                    replacing a certificate never locks anyone out of the interface.
                </p>
            </div>

            {this.state.webface.description
                ? <div className="inputScreenRow">
                    <label className="inputScreenLabel">Serving:</label>
                    <span className="inputScreenNote" style={{wordBreak: "break-all"}}>
                        {this.state.webface.description}
                    </span>
                </div>
                : null}

            {this.renderWebfaceKey("Interface certificate", "certfile", "web_service.certfile")}
            {this.renderWebfaceKey("Interface key", "keyfile", "web_service.keyfile")}

            <div className="inputScreenRow">
                <label className="inputScreenLabel"/>
                <button className="inputScreenSaveButton" onClick={e => this.installWebfaceKeys()}>
                    Install Certificate
                </button>
                <button className="inputScreenSaveButton" style={{marginLeft: "10px"}}
                        onClick={e => this.reissueWebfaceCertificate()}>
                    Issue Self-Signed
                </button>
            </div>

            <PageTitle>Trusted Nodes</PageTitle>

            <div className="inputScreenIntro">
                <p>
                    Certificates of the other XMQ servers this one bridges or clusters to. Links
                    between brokers are between servers one administrator runs, so there is no
                    certificate authority in the picture and none is needed: each node holds the
                    certificates of the nodes it talks to, and a self-signed certificate vouches
                    for itself.
                </p>
                <p>
                    Without this a link can be encrypted and still be answered by whatever takes
                    the address. A bridge set to verify, with nothing here that vouches for the
                    far node, does not connect at all &mdash; which is the point.
                </p>
            </div>

            <div className="inputScreenRow">
                <label className="inputScreenLabel">
                    This node&apos;s {this.state.nodeName ? "(" + this.state.nodeName + ") " : ""}certificate:
                </label>
                <textarea readOnly rows={4} style={{width: "460px", fontFamily: "monospace",
                                                    fontSize: "11px"}}
                          value={this.state.nodeCertificate}
                          onFocus={e => e.target.select()}/>
                <span className="inputScreenNote">give this to the other nodes</span>
            </div>

            {this.state.peers.length === 0
                ? <div className="inputScreenRow">
                    <label className="inputScreenLabel"/>
                    <span className="inputScreenNote">No node is trusted yet.</span>
                </div>
                : this.state.peers.map(peer =>
                    <div className="inputScreenRow" key={peer.name}>
                        <label className="inputScreenLabel">{peer.name}:</label>
                        <span className="inputScreenNote" style={{wordBreak: "break-all",
                                                                  maxWidth: "520px"}}>
                            {peer.description}
                        </span>
                        <button className="inputScreenSaveButton" style={{marginLeft: "10px"}}
                                onClick={e => this.distrustPeer(peer.name)}>
                            Remove
                        </button>
                    </div>)}

            <div className="inputScreenRow">
                <label htmlFor="peer_name" className="inputScreenLabel">Trust node:</label>
                <input name="peer_name" type="text" style={{width: "160px"}}
                       placeholder="name"
                       value={this.state.peerName}
                       onChange={e => this.setState({peerName: e.target.value})}/>
                <FileLoad name="peer_certificate" accept=".crt,.pem,.cert"
                          onLoad={(fileName, fileContent) =>
                              this.setState({peerCertificate: fileContent, peerFileName: fileName})}/>
                <button className="inputScreenSaveButton" style={{marginLeft: "10px"}}
                        onClick={e => this.trustPeer()}>
                    Trust
                </button>
                {this.state.peerFileName
                    ? <span className="inputScreenNote">{this.state.peerFileName}</span>
                    : null}
            </div>

            {this.state.message
                ? <div className="inputScreenRow">
                    <label className="inputScreenLabel"/>
                    <span className="inputScreenNote" style={{whiteSpace: "pre-wrap"}}>
                        {this.state.message}
                    </span>
                </div>
                : null}
        </div>
    }
}
