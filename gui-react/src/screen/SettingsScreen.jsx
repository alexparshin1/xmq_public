import React from "react";
import ControlAPI from "../ControlAPI";
import PageTitle from "../components/PageTitle";
import PasswordInput from "../components/PasswordInput";
import {confirmationWindow} from "../components/MessageWindow";
import "./InputScreen.css";

const decode = value => decodeURIComponent(value || "");

export default class SettingsScreen extends React.Component {
    state = {values: null, busy: false, pending: false, message: "", error: "", interfaceUrl: ""};
    unmounted = false;

    componentDidMount() { this.read(); }
    componentWillUnmount() { this.unmounted = true; clearInterval(this.poll); }

    valuesFrom(settings) {
        const schemeOf = uri => {
            const separator = (uri || "").indexOf("://");
            return separator > 0 ? uri.slice(0, separator).toLowerCase() : "";
        };
        const scheme = schemeOf(settings.redis_uri);
        const persistenceType = scheme === "rediss" || scheme === "redis" ? "redis"
            : scheme === "postgresql" || scheme === "postgres" ? "postgresql"
            : scheme === "mysql" || scheme === "mariadb" ? "mysql"
            : scheme === "sqlite3" || scheme === "sqlite" ? "sqlite3" : "redis";
        const persistence = settings.redis_uri ? new URL(settings.redis_uri) : null;
        const persistencePortDefault = persistenceType === "mysql" ? 3306 : persistenceType === "postgresql" ? 5432 : 6379;
        const persistenceDatabase = persistenceType === "redis"
            ? (persistence?.pathname && /^\/[0-9]+$/.test(persistence.pathname) ? persistence.pathname.slice(1) : "0")
            : decode((persistence?.pathname || "").replace(/^\/+/, ""));
        const shared = settings.database_uri && !settings.database_uri.startsWith("sqlite");
        const database = shared ? new URL(settings.database_uri) : null;
        const persistedMode = settings.persistence_mode ||
            (settings.redis_uri ? "persistent" : "none");
        return {...settings,
            persistence_mode: ["none", "persistent", "durable"].includes(persistedMode) ? persistedMode : "persistent",
            persistence_type: persistenceType,
            redis_host: persistence?.hostname || "", redis_port: persistence?.port || persistencePortDefault,
            redis_database: persistenceDatabase,
            redis_user: decode(persistence?.username), redis_password: decode(persistence?.password),
            database_type: database ? database.protocol.slice(0, -1) : "sqlite",
            database_host: database?.hostname || "", database_port: database?.port || (database?.protocol === "mysql:" ? 3306 : 5432),
            database_name: database ? decode(database.pathname.slice(1)) : "",
            database_user: decode(database?.username), database_password: decode(database?.password)
        };
    }

    async read(polling = false) {
        const result = await ControlAPI.asyncMakeAPICall("SettingsControl", {action: "get"}, polling);
        if (this.unmounted) return;
        if (!result) {
            if (polling) {
                clearInterval(this.poll);
                this.setState({pending: false, message: "The interface may have moved or be restarting. Open the interface link below, or reload this page."});
            } else this.setState({error: "Could not read node settings."});
            return;
        }
        const error = ControlAPI.apiError(result);
        if (error) { this.setState({error, pending: false}); clearInterval(this.poll); return; }
        if (polling && !result.pending) {
            clearInterval(this.poll);
            const failed = (result.message || "").startsWith("Settings were not applied");
            this.setState({pending: false, error: failed ? result.message : "", message: failed ? "" : result.message,
                ...(!failed ? {values: this.valuesFrom(result.settings)} : {})});
        } else if (!polling) {
            this.setState({values: this.valuesFrom(result.settings), pending: !!result.pending, message: result.message || ""});
            if (result.pending) this.poll = setInterval(() => this.read(true), 1500);
        }
    }

    change = (field, value) => this.setState(state => ({values: {...state.values, [field]: value}, message: "", error: ""}));

    changePersistenceMode(mode) {
        const v = this.state.values;
        const next = {persistence_mode: mode, message: "", error: ""};
        if (mode === "none") {
            next.clean_start = false;
        } else if (mode === "durable") {
            next.clean_start = false;
            if ((v.persistence_type || "redis") !== "redis") {
                Object.assign(next, {
                    persistence_type: "redis",
                    redis_host: v.redis_host || "localhost",
                    redis_port: 6379,
                    redis_database: "0"
                });
            }
        }
        this.setState({values: {...v, ...next}});
    }

    changePersistenceType(type) {
        const v = this.state.values;
        if ((v.persistence_mode || "none") === "durable" && type !== "redis") return;
        const next = {persistence_type: type, message: "", error: ""};
        if (type === "redis") {
            next.redis_host = v.redis_host || "localhost";
            next.redis_port = 6379;
            next.redis_database = /^(?:[0-9]|1[0-5])$/.test(String(v.redis_database || "")) ? String(v.redis_database) : "0";
            next.redis_user = v.redis_user || "";
            next.redis_password = v.redis_password || "";
        } else if (type === "postgresql" || type === "mysql") {
            next.redis_host = v.redis_host || "localhost";
            next.redis_port = type === "mysql" ? 3306 : 5432;
            next.redis_database = (v.persistence_type || "redis") === "redis" || !/^\w+$/.test(String(v.redis_database || "")) ? "xmq" : String(v.redis_database);
            next.redis_user = v.redis_user || "xmq";
            next.redis_password = v.redis_password || "";
        } else {
            next.redis_host = "";
            next.redis_port = "";
            next.redis_database = "";
            next.redis_user = "";
            next.redis_password = "";
        }
        this.setState({values: {...v, ...next}});
    }

    payload() {
        const v = this.state.values;
        const persistenceMode = v.persistence_mode || "none";
        const persistenceType = v.persistence_type || "redis";
        const persistenceHost = String(v.redis_host || "").trim();
        const persistenceDatabase = String(v.redis_database || "").trim();
        const persistenceEnabled = persistenceMode !== "none";
        const persistenceNetwork = persistenceEnabled && persistenceType !== "sqlite3" && !!persistenceHost;
        if (persistenceMode === "durable" && persistenceType !== "redis")
            throw new Error("Durable persistence requires Redis; select Redis as the database type or use persistent mode.");
        if (persistenceMode === "durable") {
            if (!persistenceHost) throw new Error("Enter the database host.");
            if (!/^(?:[0-9]|1[0-5])$/.test(persistenceDatabase))
                throw new Error("Choose a Redis database number between 0 and 15.");
            if (v.redis_user && !v.redis_password)
                throw new Error("Enter a Redis password with the username, or leave both credentials empty.");
        }
        if (persistenceEnabled && persistenceType === "redis" && !/^(?:[0-9]|1[0-5])$/.test(persistenceDatabase))
            throw new Error("Choose a Redis database number between 0 and 15.");
        if (persistenceEnabled && persistenceType !== "redis" && persistenceDatabase && !/^\w+$/.test(persistenceDatabase))
            throw new Error("Database name must contain only letters, digits and underscores.");
        if (persistenceEnabled && !persistenceDatabase)
            throw new Error("Enter the database name.");
        if (persistenceEnabled && persistenceType !== "sqlite3" && !persistenceHost)
            throw new Error("Enter the database host.");
        for (const port of [v.mqtt_port, v.mqtt_ssl_port, v.web_service_port,
            ...(persistenceNetwork ? [v.redis_port] : []), ...(v.database_type !== "sqlite" ? [v.database_port] : [])]) {
            if (!Number.isInteger(Number(port)) || Number(port) < 1 || Number(port) > 65535)
                throw new Error("Ports must be whole numbers between 1 and 65535.");
        }
        const credentials = (user, password) => user || password ?
            `${encodeURIComponent(user)}:${password === "*****" ? "*****" : encodeURIComponent(password)}@` : "";
        if (v.database_type !== "sqlite" && (!v.database_host.trim() || !v.database_name.trim()))
            throw new Error("Enter the user database host and database name.");
        let persistenceUri = "";
        if (persistenceEnabled && persistenceType === "redis") {
            persistenceUri = `redis://${credentials(v.redis_user || (v.redis_password ? "default" : ""), v.redis_password)}${persistenceHost}:${v.redis_port}/${Number(persistenceDatabase)}`;
        } else if (persistenceEnabled && (persistenceType === "postgresql" || persistenceType === "mysql")) {
            persistenceUri = `${persistenceType}://${credentials(v.redis_user, v.redis_password)}${persistenceHost}:${v.redis_port}/${encodeURIComponent(persistenceDatabase)}`;
        } else if (persistenceEnabled && persistenceType === "sqlite3") {
            persistenceUri = `sqlite3://localhost/${encodeURIComponent(persistenceDatabase)}`;
        }
        return {
            node_name: v.node_name, node_host: v.node_host,
            mqtt_port: Number(v.mqtt_port), mqtt_ssl_port: Number(v.mqtt_ssl_port), web_service_port: Number(v.web_service_port),
            persistence_mode: persistenceMode,
            clean_start: persistenceMode === "durable" ? false : v.clean_start === true,
            redis_uri: persistenceUri,
            database_uri: v.database_type === "sqlite" ? (v.database_uri?.startsWith("sqlite") ? v.database_uri : "")
                : `${v.database_type}://${credentials(v.database_user, v.database_password)}${v.database_host.trim()}:${v.database_port}/${encodeURIComponent(v.database_name.trim())}`
        };
    }

    async request(action) {
        if (this.state.busy || this.state.pending) return;
        let settings;
        try { settings = this.payload(); }
        catch (error) { this.setState({error: error.message}); return; }
        if (action === "set" && !await confirmationWindow(
            "Save these settings and restart MQTT? Clients will disconnect and reconnect. Other settings and accounts will be preserved." +
            (this.state.values.clean_start && settings.redis_uri
                ? "\n\nClean start is enabled: this node's persisted sessions and queued messages will be discarded on restart. Other nodes' data is preserved." : ""))) return;
        this.setState({busy: true, error: "", message: "Checking connections…"});
        const result = await ControlAPI.asyncMakeAPICall("SettingsControl", {action, settings});
        if (this.unmounted) return;
        const error = result ? ControlAPI.apiError(result) : "The interface did not answer. No successful save was confirmed.";
        if (error) { this.setState({busy: false, error, message: ""}); return; }
        const interfaceUrl = new URL(window.location.href);
        interfaceUrl.port = settings.web_service_port;
        interfaceUrl.pathname = "/settings";
        interfaceUrl.search = "";
        interfaceUrl.hash = "";
        this.setState({busy: false, pending: !!result.pending, message: result.message || "Settings queued.",
            interfaceUrl: action === "set" ? interfaceUrl.toString() : ""});
        if (action === "set") {
            clearInterval(this.poll);
            this.poll = setInterval(() => this.read(true), 1500);
        }
    }

    field(label, name, type = "text", extra = {}) {
        const v = this.state.values;
        const props = {id: name, name, value: v[name] ?? "", onChange: e => this.change(name, e.target.value), disabled: this.state.busy || this.state.pending, ...extra};
        return <div className="inputScreenRow" key={name}>
            <label className="inputScreenLabel" htmlFor={name}>{label}:</label>
            {type === "password" ? <PasswordInput {...props} autoComplete="new-password"/> : <input {...props} type={type}/>}
        </div>;
    }

    render() {
        const {values: v, busy, pending, error, message, interfaceUrl} = this.state;
        return <form className="inputScreen" noValidate onSubmit={event => { event.preventDefault(); this.request("set"); }}>
            <PageTitle>Settings</PageTitle>
            <p>Edit this node's connections and ports. Accounts, cluster membership, certificates and other settings are preserved.
                Stored passwords are masked; leave the mask unchanged to retain a password.</p>
            {error && <p role="alert" style={{color: "#c62828"}}>{error}</p>}
            {message && <p role="status">{message}</p>}
            {interfaceUrl && <p>Configuration interface: <a href={interfaceUrl}>{interfaceUrl}</a></p>}
            {!v ? <p>Reading settings…</p> : <>
                <fieldset><legend>This Node</legend>
                    {this.field("Node name", "node_name")}{this.field("Node address", "node_host")}
                    <p className="inputScreenHint">The address is advertised to other nodes. Update its certificate on SSL Keys if the new address is not covered.</p>
                </fieldset>
                <fieldset><legend>Ports</legend>
                    {this.field("MQTT port", "mqtt_port", "number")}
                    {this.field("MQTT+SSL port", "mqtt_ssl_port", "number")}
                    {this.field("Web interface port", "web_service_port", "number")}
                </fieldset>
                <fieldset><legend>User Database</legend>
                    <div className="inputScreenRow"><label className="inputScreenLabel" htmlFor="database_type">Database type:</label>
                        <select id="database_type" value={v.database_type} disabled={busy || pending}
                            onChange={e => this.setState({values: {...v, database_type: e.target.value, database_port: e.target.value === "mysql" ? 3306 : 5432}, message: "", error: ""})}>
                            <option value="sqlite">Local SQLite</option><option value="postgresql">PostgreSQL</option><option value="mysql">MySQL</option>
                        </select></div>
                    {v.database_type !== "sqlite" && <>
                        {this.field("Database host", "database_host")}{this.field("Database port", "database_port", "number")}
                        {this.field("Database name", "database_name")}{this.field("Database user", "database_user")}
                        {this.field("Database password", "database_password", "password")}
                    </>}
                    <p className="inputScreenHint">The target database must already contain your administrator account with the same password.
                        Accounts are not copied or reset. Use Initial Setup to initialize an empty database.</p>
                </fieldset>
                <fieldset><legend>Persistence Database</legend>
                    <div className="inputScreenRow"><label className="inputScreenLabel" htmlFor="persistence_mode">Persistence mode:</label>
                        <select id="persistence_mode" name="persistence_mode" value={v.persistence_mode || "none"} disabled={busy || pending}
                            onChange={e => this.changePersistenceMode(e.target.value)}>
                            <option value="none">None</option>
                            <option value="persistent">Persistent</option>
                            <option value="durable">Durable (Redis only)</option>
                        </select></div>
                    {(v.persistence_mode || "none") !== "none" && <>
                        <div className="inputScreenRow"><label className="inputScreenLabel" htmlFor="persistence_type">Database Type:</label>
                            <select id="persistence_type" name="persistence_type" value={v.persistence_type || "redis"} disabled={busy || pending}
                                onChange={e => this.changePersistenceType(e.target.value)}>
                                {(v.persistence_mode || "none") === "durable"
                                    ? <option value="redis">Redis</option>
                                    : <>
                                        <option value="redis">Redis</option>
                                        <option value="postgresql">PostgreSQL</option>
                                        <option value="mysql">MySQL</option>
                                        <option value="sqlite3">SQLite (local)</option>
                                    </>}
                            </select></div>
                        {(v.persistence_type || "redis") !== "sqlite3" && <>
                            {this.field("Database host", "redis_host")}{this.field("Database port", "redis_port", "number")}
                        </>}
                        {this.field("Database name", "redis_database")}
                        {(v.persistence_type || "redis") !== "sqlite3" && <>
                            {this.field("Database user", "redis_user")}{this.field("Database password", "redis_password", "password")}
                        </>}
                        <div className="inputScreenRow">
                            <label className="inputScreenLabel" htmlFor="clean_start">Clean start:</label>
                            <input id="clean_start" name="clean_start" type="checkbox" checked={v.clean_start === true}
                                   disabled={busy || pending || (v.persistence_mode || "none") === "durable"}
                                   onChange={e => this.change("clean_start", e.target.checked)}/>
                        </div>
                        <p className="inputScreenHint">Changing storage does not migrate sessions or queues.
                            A clustered node must keep Redis storage and its current membership; leave the cluster before moving to different storage.</p>
                        <p className="inputScreenHint">Clean start discards this node's stored sessions and queued messages when the server starts.
                            The Dashboard's start window offers the same choice for one start without changing this setting.</p>
                    </>}
                    {(v.persistence_mode || "none") === "none" &&
                        <p className="inputScreenHint">Persistence is disabled; sessions and queued messages are kept in memory only.</p>}
                </fieldset>
                <button type="button" className="inputScreenSaveButton" disabled={busy || pending} onClick={() => this.request("test")}>Test connections</button>
                {" "}<button type="submit" className="inputScreenSaveButton" disabled={busy || pending}>
                    {pending ? "Applying…" : busy ? "Checking…" : "Save and restart MQTT"}
                </button>
            </>}
        </form>;
    }
}
