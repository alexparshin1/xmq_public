import React from 'react';
import ControlAPI from "../ControlAPI";
import HelpButton from "../components/HelpButton";
import "./InputScreen.css"
import BasicScreen from "./BasicScreen";
import PageTitle from "../components/PageTitle";
import PasswordInput from "../components/PasswordInput";
import {confirmationWindow, errorWindow, informationWindow} from "../components/MessageWindow";

const databaseLabels = {
    redis: "Redis",
    postgresql: "PostgreSQL",
    mysql: "MySQL",
    sqlite3: "SQLite (local)"
};

/**
 * Persistence settings screen.
 * The fields match the Persistence type in xmq.wsdl, that is the "persistence" section of the
 * server configuration. Persistent mode supports Redis, PostgreSQL, MySQL and SQLite; durable
 * mode (acknowledge after store) is Redis-only.
 */
export default class PersistenceScreen extends BasicScreen
{
    state = {
        enabled: false,
        clean_start: false,
        max_storage_connections: 2,
        max_queued_writes: 1000,
        mode: "persistent",
        loaded: false,
        busy: false,
        statusMessage: "",
        database_type: "redis",
        database_host: "localhost",
        database_port: 6379,
        database_name: "",
        database_username: "",
        database_password: "",
        // The URI and its parsed fields as loaded from the server. Keeping both lets an unchanged
        // URI (including masked or legacy credentials) pass through byte-for-byte.
        uri: "",
        uri_initial: null,
        uri_is_custom: false
    };

    /**
     * Returns a style object that hides the database parameters while persistence is disabled.
     * @return {Object} style object
     */
    displayPersistenceParameters()
    {
        return this.state.enabled ? {display: 'block'} : {display: 'none'};
    }

    databaseTypes(mode = this.state.mode)
    {
        return mode === "durable" ? ["redis"] : ["redis", "postgresql", "mysql", "sqlite3"];
    }

    defaultDatabaseFields(type)
    {
        if (type === "redis")
        {
            return {
                database_host: "localhost",
                database_port: 6379,
                database_name: "",
                database_username: "",
                database_password: ""
            };
        }
        if (type === "postgresql" || type === "mysql")
        {
            return {
                database_host: "",
                database_port: "",
                database_name: "xmq",
                database_username: "xmq",
                database_password: ""
            };
        }
        return {
            database_host: "",
            database_port: "",
            database_name: "",
            database_username: "",
            database_password: ""
        };
    }

    decodeCredential(value)
    {
        if (!value)
        {
            return "";
        }
        try
        {
            return decodeURIComponent(value);
        }
        catch
        {
            // Older versions wrote credentials into the URI without percent-encoding them.
            return value;
        }
    }

    schemeOf(uri)
    {
        const separator = (uri || "").indexOf("://");
        return separator > 0 ? uri.slice(0, separator).toLowerCase() : "";
    }

    /**
     * Parses a structured persistence URI into the database fields.
     * Returns null for a URI that cannot be represented field by field; it is then edited as text.
     */
    parsePersistenceUri(uri)
    {
        if (!uri)
        {
            return null;
        }
        const separator = uri.indexOf("://");
        if (separator <= 0)
        {
            return null;
        }
        const scheme = uri.slice(0, separator).toLowerCase();
        const rest = uri.slice(separator + 3);

        if (scheme === "redis")
        {
            const matcher = /^((?<username>[^:@/]*)(:(?<password>[^@]*))?@)?(?<host>[\w.-]+)(?::(?<port>\d+))?(?:\/(?<database>\d+))?\/?$/;
            const result = matcher.exec(rest);
            if (!result)
            {
                return null;
            }
            return {
                database_type: "redis",
                database_host: result.groups.host,
                database_port: result.groups.port && result.groups.port.length ? parseInt(result.groups.port) : 6379,
                database_name: result.groups.database || "0",
                database_username: this.decodeCredential(result.groups.username),
                database_password: this.decodeCredential(result.groups.password),
                database_username_uri: result.groups.username || "",
                uri_scheme: "redis"
            };
        }

        if (scheme === "postgresql" || scheme === "mysql")
        {
            const matcher = /^((?<username>[^:@/]*)(:(?<password>[^@]*))?@)?(?<host>[^/?#]+)(?:\/(?<database>[^?#]*))?$/;
            const result = matcher.exec(rest);
            if (!result)
            {
                return null;
            }
            return {
                database_type: scheme,
                database_host: result.groups.host,
                database_port: "",
                database_name: this.decodeCredential(result.groups.database || ""),
                database_username: this.decodeCredential(result.groups.username),
                database_password: this.decodeCredential(result.groups.password),
                database_username_uri: result.groups.username || "",
                uri_scheme: scheme
            };
        }

        if (scheme === "sqlite3")
        {
            let authority = "";
            let path = rest;
            if (!rest.startsWith("/"))
            {
                const slash = rest.indexOf("/");
                if (slash === -1)
                {
                    return null;
                }
                authority = rest.slice(0, slash);
                path = rest.slice(slash);
            }
            if (authority && authority !== "localhost")
            {
                return null;
            }
            const filePath = path.startsWith("//") ? path.slice(1) : path;
            if (!filePath)
            {
                return null;
            }
            return {
                database_type: "sqlite3",
                database_host: "",
                database_port: "",
                database_name: this.decodeCredential(filePath),
                database_username: "",
                database_password: "",
                database_username_uri: "",
                uri_scheme: "sqlite3"
            };
        }
        return null;
    }

    stateFromPersistence(persistence, loaded)
    {
        const uri = persistence.uri || persistence.redis_uri || "";
        const parsed = this.parsePersistenceUri(uri);
        const mode = persistence.ack_after_store === true ? "durable" : "persistent";
        const scheme = this.schemeOf(uri);
        const type = parsed ? parsed.database_type :
            (scheme === "rediss" ? "redis" : (databaseLabels[scheme] ? scheme : "redis"));
        const state = {
            enabled: persistence.enabled === true,
            clean_start: persistence.clean_start === true,
            max_storage_connections: persistence.max_storage_connections ??
                persistence.max_redis_connections ?? 2,
            max_queued_writes: persistence.max_queued_writes ?? 1000,
            mode,
            database_type: type,
            uri,
            uri_initial: parsed,
            uri_is_custom: parsed === null,
            loaded
        };
        if (parsed)
        {
            Object.assign(state, parsed);
        }
        return state;
    }

    changeMode(mode)
    {
        const state = {
            mode,
            max_queued_writes: mode === "persistent" &&
                (!Number.isFinite(parseInt(this.state.max_queued_writes)) ||
                 parseInt(this.state.max_queued_writes) <= 0) ? 1000 : this.state.max_queued_writes
        };
        if (!this.databaseTypes(mode).includes(this.state.database_type))
        {
            Object.assign(state, this.defaultDatabaseFields("redis"), {
                database_type: "redis",
                uri_is_custom: false,
                uri_initial: null
            });
        }
        else if (mode === "durable" && this.state.uri_is_custom)
        {
            Object.assign(state, this.defaultDatabaseFields("redis"), {
                database_type: "redis",
                uri_is_custom: false,
                uri_initial: null
            });
        }
        this.setState(state);
    }

    changeDatabaseType(type)
    {
        if (!this.databaseTypes().includes(type))
        {
            return;
        }
        this.setState({
            ...this.defaultDatabaseFields(type),
            database_type: type,
            uri_is_custom: false,
            uri_initial: null
        });
    }

    encodeCredential(value, initial, initialValue)
    {
        if (initial && value === initialValue && value === "*****")
        {
            return "*****";
        }
        return encodeURIComponent(value || "");
    }

    /**
     * Builds the persistence database URI from the selected type and fields.
     * An unmodified URI, or a custom URI that could not be parsed, is passed through unchanged.
     */
    makePersistenceUri()
    {
        if (this.state.uri_is_custom)
        {
            return this.state.uri;
        }
        const initial = this.state.uri_initial;
        if (initial &&
            this.state.database_type === initial.database_type &&
            this.state.database_host === initial.database_host &&
            String(this.state.database_port) === String(initial.database_port) &&
            this.state.database_name === initial.database_name &&
            this.state.database_username === initial.database_username &&
            this.state.database_password === initial.database_password)
        {
            return this.state.uri;
        }

        const type = this.state.database_type;
        const username = this.state.database_username || "";
        const password = this.state.database_password || "";
        if (type === "redis")
        {
            let uri = "redis://";
            if (username || password)
            {
                const usernameRaw = initial && username === initial.database_username
                    ? initial.database_username_uri : encodeURIComponent(username || "default");
                uri += usernameRaw || "default";
                if (password)
                {
                    uri += ":" + this.encodeCredential(password, initial, initial ? initial.database_password : "");
                }
                uri += "@";
            }
            uri += this.state.database_host;
            if (this.state.database_port)
            {
                uri += ":" + this.state.database_port;
            }
            if (this.state.database_name)
            {
                uri += "/" + this.state.database_name;
            }
            return uri;
        }
        if (type === "postgresql" || type === "mysql")
        {
            const credentials = username || password
                ? encodeURIComponent(username) + ":" +
                  this.encodeCredential(password, initial, initial ? initial.database_password : "") + "@"
                : "";
            return `${type}://${credentials}${this.state.database_host}/${encodeURIComponent(this.state.database_name)}`;
        }
        const path = (this.state.database_name || "").trim();
        const absolute = path.startsWith("/") ? path : "/" + path;
        return "sqlite3://localhost/" + absolute;
    }

    /**
     * Saves the persistence settings, sending the fields defined by the Persistence type.
     */
    async savePersistence()
    {
        const durable = this.state.enabled && this.state.mode === "durable";
        const type = this.state.database_type;
        const databaseName = String(this.state.database_name || "").trim();
        if (type === "redis" && !/^(?:[0-9]|1[0-5])$/.test(databaseName))
        {
            await errorWindow("Choose a Redis database number between 0 and 15.");
            return;
        }
        if ((type === "postgresql" || type === "mysql") &&
            (!/^\w+$/.test(databaseName)))
        {
            await errorWindow("Database name must contain only letters, digits and underscores.");
            return;
        }
        const persistence = {
            uri: this.makePersistenceUri(),
            enabled: this.state.enabled,
            clean_start: this.state.clean_start,
            max_storage_connections: parseInt(this.state.max_storage_connections),
            max_queued_writes: durable ? 0 : Math.max(1, parseInt(this.state.max_queued_writes) || 1024),
            ack_after_store: durable
        };
        const explanation = !this.state.enabled
            ? "MQTT clients will disconnect while XMQ restarts with persistence disabled. Stored " +
              "sessions and queued messages will be left untouched; they will not be used until persistence " +
              "is enabled again."
            : durable
            ? "Durable mode is Redis-only. This changes the Redis configuration for the entire Redis server, " +
              "affecting every database and application using that server. MQTT clients will disconnect while " +
              "XMQ restarts. Each publish acknowledgement will wait for Redis to confirm a local AOF fsync. XMQ " +
              "will enable Redis appendonly and set appendfsync=always. Redis accepts the change without a Redis " +
              "restart; its config file must be writable so XMQ can save the setting. Stored sessions and queued " +
              "messages will be kept."
            : type === "redis"
            ? "This changes the Redis configuration for the entire Redis server, affecting every database and " +
              "application using that server. MQTT clients will disconnect while XMQ restarts. XMQ will write persistent delivery records " +
              "asynchronously with a 10 ms write-behind window. A publisher may receive its acknowledgement " +
              "before Redis stores a record; the queued-write limit bounds that broker-side window. XMQ will " +
              "disable Redis appendonly so AOF does not add write latency, and save the setting in Redis " +
              "configuration. Recovery after a Redis restart then depends on its RDB snapshots; without RDB, " +
              "Redis restart loses its data. Stored sessions and queued messages survive an XMQ restart while Redis remains up."
            : `MQTT clients will disconnect while XMQ restarts with ${databaseLabels[type]} persistence enabled. ` +
              "XMQ will write persistent delivery records asynchronously with a 10 ms write-behind window. " +
              "A publisher may receive its acknowledgement before the database commits the record; the " +
              "queued-write limit bounds that broker-side window, and a crash can lose writes still queued. " +
              "Stored sessions and queued messages survive an XMQ restart while the database remains available.";
        if (!await confirmationWindow(explanation, "Apply persistence mode and restart MQTT")) return;

        this.setState({busy: true, statusMessage: "Checking persistence database and restarting MQTT…"});
        try
        {
            let response = await ControlAPI.asyncMakeAPICall("PersistenceControl", {action: "apply", persistence});
            if (!response)
            {
                await errorWindow("The XMQ interface did not answer the persistence request.");
                return;
            }
            const requestError = ControlAPI.apiError(response);
            if (requestError)
            {
                await errorWindow("Persistence mode was not changed: " + requestError);
                return;
            }
            for (let attempt = 0; response.pending === true && attempt < 600; ++attempt)
            {
                await new Promise(resolve => window.setTimeout(resolve, 1000));
                const latest = await ControlAPI.asyncMakeAPICall("PersistenceControl", {action: "get"}, true);
                if (!latest) continue;
                response = latest;
                const error = ControlAPI.apiError(latest);
                if (error) throw new Error(error);
            }
            if (response.pending === true)
                throw new Error("The restart is still in progress. Check the Dashboard before trying again.");
            const message = response.message || "Persistence settings saved.";
            this.setState({statusMessage: message});
            if (message.startsWith("Persistence mode was not applied"))
                await errorWindow(message);
            else
            {
                if (response.persistence)
                    this.setState(this.stateFromPersistence(response.persistence, this.state.loaded));
                await informationWindow(message);
            }
        }
        catch (error)
        {
            await errorWindow("Persistence mode could not be applied: " + error.message);
        }
        finally
        {
            this.setState({busy: false});
        }
    }

    componentDidMount()
    {
        ControlAPI.asyncMakeAPICall("PersistenceControl", {action: "get"})
            .then(data =>
            {
                if (!data || !data.persistence)
                {
                    this.setState({loaded: true});
                    return;
                }
                this.setState(this.stateFromPersistence(data.persistence, true));
            });
    }

    renderDatabaseFields()
    {
        const type = this.state.database_type;
        if (type === "sqlite3")
        {
            return <div className="inputScreenRow">
                <label htmlFor="database_name" className="inputScreenLabel">Database file:</label>
                <input id="database_name" name="database_name" type="text" style={{width: '305px'}}
                       placeholder="/var/lib/xmq/xmq.db"
                       value={this.state.database_name}
                       onChange={(e) => this.setState({database_name: e.target.value})}/>
            </div>;
        }
        if (type === "redis")
        {
            return <div>
                <div className="inputScreenRow">
                    <label htmlFor="database_host" className="inputScreenLabel">Host:</label>
                    <input id="database_host" name="database_host" type="text" style={{width: '200px'}}
                           value={this.state.database_host}
                           onChange={(e) => this.setState({database_host: e.target.value})}/>
                    <label htmlFor="database_port" className="inputScreenLabel"
                           style={{width: '50px'}}>port:</label>
                    <input id="database_port" name="database_port" type="number" style={{width: '80px'}}
                           value={this.state.database_port}
                           onChange={(e) => this.setState({database_port: e.target.value})}/>
                    <HelpButton helpKey="persistence.redis_host"/>
                </div>
                <div className="inputScreenRow">
                    <label htmlFor="database_name" className="inputScreenLabel">Database:</label>
                    <input id="database_name" name="database_name" type="number" min="0" max="15"
                           style={{width: '80px'}} value={this.state.database_name}
                           onChange={(e) => this.setState({database_name: e.target.value})}/>
                </div>
                <div className="inputScreenRow">
                    <label htmlFor="database_username" className="inputScreenLabel">Username:</label>
                    <input id="database_username" name="database_username" type="text" style={{width: '200px'}}
                           value={this.state.database_username}
                           onChange={(e) => this.setState({database_username: e.target.value})}/>
                    <HelpButton helpKey="persistence.redis_username"/>
                </div>
                <div className="inputScreenRow">
                    <label htmlFor="database_password" className="inputScreenLabel">Password:</label>
                    <PasswordInput id="database_password" name="database_password" style={{width: '200px'}}
                                   value={this.state.database_password}
                                   onChange={(e) => this.setState({database_password: e.target.value})}/>
                </div>
            </div>;
        }
        return <div>
            <div className="inputScreenRow">
                <label htmlFor="database_host" className="inputScreenLabel">Database host:</label>
                <input id="database_host" name="database_host" type="text" style={{width: '200px'}}
                       placeholder="hostname[:port]" value={this.state.database_host}
                       onChange={(e) => this.setState({database_host: e.target.value})}/>
            </div>
            <div className="inputScreenRow">
                <label htmlFor="database_name" className="inputScreenLabel">Database:</label>
                <input id="database_name" name="database_name" type="text" style={{width: '160px'}}
                       value={this.state.database_name}
                       onChange={(e) => this.setState({database_name: e.target.value})}/>
            </div>
            <div className="inputScreenRow">
                <label htmlFor="database_username" className="inputScreenLabel">Database user:</label>
                <input id="database_username" name="database_username" type="text" style={{width: '200px'}}
                       autoComplete="off" value={this.state.database_username}
                       onChange={(e) => this.setState({database_username: e.target.value})}/>
            </div>
            <div className="inputScreenRow">
                <label htmlFor="database_password" className="inputScreenLabel">Database password:</label>
                <PasswordInput id="database_password" name="database_password" style={{width: '200px'}}
                               value={this.state.database_password}
                               onChange={(e) => this.setState({database_password: e.target.value})}/>
            </div>
        </div>;
    }

    renderPersistenceDatabase()
    {
        const types = this.databaseTypes();
        return <fieldset>
            <legend>Persistence Database</legend>
            <div className="inputScreenRow">
                <label htmlFor="persistence_database_type" className="inputScreenLabel">Persistence Database:</label>
                <select id="persistence_database_type" name="persistence_database_type"
                        aria-label="Persistence database type" className="inputScreenSelect"
                        value={this.state.database_type}
                        onChange={(e) => this.changeDatabaseType(e.target.value)}>
                    {types.map(type => <option key={type} value={type}>{databaseLabels[type]}</option>)}
                </select>
                <HelpButton helpKey="persistence.database_uri"/>
            </div>
            {this.state.mode === "durable" &&
                <p className="inputScreenHint">Durable mode requires Redis; SQL databases are available in Persistent mode only.</p>}
            {this.state.uri_is_custom
                ? <div className="inputScreenRow">
                    <label htmlFor="persistence_uri" className="inputScreenLabel">Database URI:</label>
                    <input id="persistence_uri" name="persistence_uri" type="text" style={{width: '305px'}}
                           value={this.state.uri}
                           onChange={(e) => this.setState({uri: e.target.value})}/>
                </div>
                : this.renderDatabaseFields()}
            {!this.state.uri_is_custom && this.state.database_type === "sqlite3" &&
                <p className="inputScreenHint">Absolute path on the broker host, for example /var/lib/xmq/xmq.db.</p>}
            {this.renderInput("Max storage connections", "max_storage_connections",
                              "persistence.max_storage_connections", "90px")}
        </fieldset>;
    }

    render()
    {
        return (
            <div>
                <PageTitle>Persistence</PageTitle>

                <div className="inputScreenIntro">
                    <p>
                        XMQ can keep client sessions, their subscriptions, retained messages and
                        undelivered QoS 1 and QoS 2 messages in a persistence database so that they
                        survive a server restart. Persistent mode supports Redis, PostgreSQL, MySQL
                        and SQLite; Durable mode is available with Redis only.
                    </p>
                    <p>
                        The database is a separate service and is not part of XMQ: install and start
                        it yourself. It can run on the same host as XMQ, or on a host of its own.
                    </p>
                    <p>
                        If XMQ cannot reach the persistence database at startup, it logs the error and
                        can keep running with in-memory storage. The server stays up, but nothing is
                        persisted, so it is worth checking the log after enabling persistence.
                    </p>
                </div>

                {this.renderCheckBox("Enabled", "enabled", "persistence.enabled")}

                <div style={this.displayPersistenceParameters()}>
                    <fieldset>
                        <legend>Persistence mode</legend>
                        <div className="inputScreenRow">
                            <label className="inputScreenLabel" htmlFor="persistence_mode">Mode:</label>
                            <select id="persistence_mode" value={this.state.mode} disabled={this.state.busy}
                                    onChange={event => this.changeMode(event.target.value)}>
                                <option value="persistent">Persistent — 10 ms write-behind</option>
                                <option value="durable">Durable — wait for storage commit (Redis only)</option>
                            </select>
                        </div>
                        {this.state.mode === "persistent" && <>
                            <p className="inputScreenHint">Mode changes restart the XMQ MQTT service. With Redis, XMQ also disables Redis AOF for this mode and reconfigures the entire Redis server; Redis must permit CONFIG SET and CONFIG REWRITE. A full queued-write window pauses publishers. After a Redis restart, recovery depends on Redis RDB snapshots; without RDB, Redis loses its data. PostgreSQL, MySQL and SQLite use write-behind only and do not change Redis settings.</p>
                            {this.renderInput("Max queued writes", "max_queued_writes",
                                              "persistence.max_queued_writes", "90px")}
                        </>}
                        {this.state.mode === "durable" &&
                            <p className="inputScreenHint">Durable mode is Redis-only and standalone only. XMQ enables Redis AOF with appendfsync=always, then verifies WAITAOF. Redis must permit CONFIG SET and CONFIG REWRITE; Redis itself does not restart.</p>}
                    </fieldset>

                    {this.renderPersistenceDatabase()}

                    <fieldset>
                        <legend>Other persistence settings</legend>
                        {this.renderCheckBox("Clean start", "clean_start", "persistence.clean_start")}
                    </fieldset>
                </div>

                <div className="inputScreenRow">
                    <label className="inputScreenLabel"/>
                    <button className="inputScreenSaveButton" disabled={this.state.busy || !this.state.loaded}
                            onClick={() => this.savePersistence()}>
                        {this.state.busy ? "Applying…" : !this.state.loaded ? "Loading…" : "Apply mode and restart MQTT"}
                    </button>
                </div>
                {this.state.statusMessage && <p role="status">{this.state.statusMessage}</p>}
            </div>
        );
    }
}
